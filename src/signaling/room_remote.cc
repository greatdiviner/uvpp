// uvpp - 跨节点房间实现。PLAN-SIGNALING §14 L9 第十六片。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/room_remote.h>

#include <utility>

namespace uvpp {
namespace signaling {

RoomRemote::RoomRemote(std::shared_ptr<RoomDirectory> directory,
                       std::shared_ptr<PushCoordinator> push, RoomRemoteOptions options)
    : directory_(std::move(directory)),
      push_(std::move(push)),
      options_(std::move(options)) {
  if (options_.max_members_per_room == 0) options_.max_members_per_room = 1;
  if (options_.max_fanout_per_message == 0) options_.max_fanout_per_message = 1;
}

Result<std::shared_ptr<RoomRemote>> RoomRemote::Create(std::shared_ptr<RoomDirectory> directory,
                                                       std::shared_ptr<PushCoordinator> push,
                                                       RoomRemoteOptions options) {
  if (!directory || !push) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<RoomRemote>(
      new RoomRemote(std::move(directory), std::move(push), std::move(options)));
}

Task<Result<RoomActionResult>> RoomRemote::JoinOwned(std::string tenant_id, std::string room_id,
                                                    std::string peer_id) {
  if (room_id.empty() || peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  RoomActionResult out;
  out.room_id = room_id;

  auto joined = co_await directory_->Join(tenant_id, room_id, peer_id);
  if (!joined) {
    co_return Error(joined.error());
  }
  ++stats_.joins;
  if (!joined->joined) {
    ++stats_.join_duplicates;
    out.members = joined->members_known ? joined->members : 0;
    co_return out;
  }

  // 上限是"写完复查"：目录不知道上限（那是策略不是存储），超了立刻回滚退房。
  // 并发进房时可能瞬时超出上限，靠这里的回滚与下一次复查收口。
  if (joined->members_known && joined->members > options_.max_members_per_room) {
    auto reverted = co_await directory_->Leave(tenant_id, room_id, peer_id);
    (void)reverted;
    ++stats_.join_rejected;
    co_return Error(UV_ENOSPC);
  }
  out.members = joined->members_known ? joined->members : 0;
  co_return out;
}

Task<Result<RoomActionResult>> RoomRemote::LeaveOwned(std::string tenant_id, std::string room_id,
                                                     std::string peer_id) {
  if (room_id.empty() || peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  RoomActionResult out;
  out.room_id = room_id;

  auto left = co_await directory_->Leave(tenant_id, room_id, peer_id);
  if (!left) {
    co_return Error(left.error());
  }
  // 目录只在"真的删掉了"的时候才回成员数（`members_known`），据此区分 leave 与 miss。
  if (left->members_known) {
    ++stats_.leaves;
  } else {
    ++stats_.leave_misses;
  }
  out.members = left->members;
  co_return out;
}

Task<Result<RoomActionResult>> RoomRemote::AnnounceOwned(std::string tenant_id,
                                                        std::string room_id,
                                                        std::string sender_peer, std::string app_id,
                                                        std::string tenant_packet,
                                                        std::uint64_t now_ms) {
  if (room_id.empty() || tenant_packet.empty()) {
    co_return Error(UV_EINVAL);
  }
  RoomActionResult out;
  out.room_id = room_id;
  ++stats_.broadcasts;

  auto members = co_await directory_->RoomMembers(tenant_id, room_id);
  if (!members) {
    co_return Error(members.error());
  }
  out.members = members->size();
  if (members->empty()) {
    co_return out;  // 空房间：0 投递，但仍是成功的一次 announce。
  }

  PushRequest request;
  request.target = PushTargetKind::kRoom;
  // 先算复合键再 move：`RoomMemberKey` 还要读 tenant_id。
  request.target_id = RoomMemberKey(tenant_id, room_id);
  request.tenant_id = std::move(tenant_id);
  request.app_id = std::move(app_id);
  request.push_id = "room-" + std::to_string(next_push_id_++);
  request.tenant_packet = std::move(tenant_packet);
  request.ack_required = options_.ack_required;
  request.droppable = options_.droppable;
  request.max_targets = options_.max_fanout_per_message;
  if (options_.deliver_ttl.count() > 0) {
    request.expire_at_ms = now_ms + static_cast<std::uint64_t>(options_.deliver_ttl.count());
  }
  if (!sender_peer.empty()) {
    request.exclude_peers.emplace_back(sender_peer);
  }

  auto pushed = co_await push_->Push(std::move(request), now_ms);
  if (!pushed) {
    co_return Error(pushed.error());
  }
  out.delivered = pushed->deliveries_sent;
  out.dropped = pushed->dropped;
  out.offline = pushed->offline_targets;
  out.rejected = pushed->failed;
  out.over_cap = pushed->over_cap_targets;

  stats_.delivered += out.delivered;
  stats_.dropped += out.dropped;
  stats_.offline += out.offline;
  stats_.rejected += out.rejected;
  stats_.over_cap += out.over_cap;
  stats_.excluded += pushed->excluded_targets;
  stats_.aggregated_nodes += pushed->aggregated_nodes;
  stats_.fanout_frames += out.delivered + out.dropped + out.rejected;
  co_return out;
}

Task<Result<std::size_t>> RoomRemote::DropPeerOwned(std::string tenant_id,
                                                   std::string peer_id) {
  if (peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  auto rooms = co_await directory_->PeerRooms(tenant_id, peer_id);
  if (!rooms) {
    co_return Error(rooms.error());
  }
  std::size_t removed = 0;
  for (const auto& room_id : rooms.value()) {
    auto left = co_await directory_->Leave(tenant_id, room_id, peer_id);
    if (!left) {
      co_return Error(left.error());
    }
    ++removed;
  }
  co_return removed;
}

}  // namespace signaling
}  // namespace uvpp
