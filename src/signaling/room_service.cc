// uvpp - 信令房间服务实现（PLAN-SIGNALING §14 L9 第十五片）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/room_service.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace uvpp {
namespace signaling {

bool IsRoomControlMsgType(std::string_view type) {
  return type == kRoomJoinMsgType || type == kRoomLeaveMsgType || type == kRoomFanoutMsgType;
}

std::string RoomIdOf(const wire::TenantPacket& packet) {
  const auto it = packet.header.ext.find(std::string(kRoomIdExtKey));
  if (it == packet.header.ext.end()) return std::string();
  return it->second;
}

std::string RoomActionResult::Describe() const {
  std::string text = "room=";
  text += room_id.empty() ? std::string("-") : room_id;
  text += " members=" + std::to_string(members);
  text += " delivered=" + std::to_string(delivered);
  text += " dropped=" + std::to_string(dropped);
  text += " offline=" + std::to_string(offline);
  text += " rejected=" + std::to_string(rejected);
  text += " over_cap=" + std::to_string(over_cap);
  return text;
}

RoomService::RoomService(const LocalConnectionTable* connections, RoomServiceOptions options)
    : connections_(connections), options_(std::move(options)), dispatcher_(connections) {
  if (options_.max_rooms == 0) options_.max_rooms = 1;
  if (options_.max_members_per_room == 0) options_.max_members_per_room = 1;
  if (options_.max_rooms_per_peer == 0) options_.max_rooms_per_peer = 1;
  if (options_.max_fanout_per_message == 0) options_.max_fanout_per_message = 1;
}

Result<std::shared_ptr<RoomService>> RoomService::Create(const LocalConnectionTable* connections,
                                                        RoomServiceOptions options) {
  if (connections == nullptr) return Error(UV_EINVAL);
  return std::shared_ptr<RoomService>(new RoomService(connections, std::move(options)));
}

Result<RoomActionResult> RoomService::Join(std::string_view room_id, std::string_view peer_id) {
  if (room_id.empty() || peer_id.empty()) return Error(UV_EINVAL);

  RoomActionResult out;
  out.room_id = std::string(room_id);

  auto room_it = rooms_.find(std::string(room_id));
  if (room_it != rooms_.end()) {
    out.members = room_it->second.size();
    if (room_it->second.count(std::string(peer_id)) != 0) {
      ++stats_.joins;
      ++stats_.join_duplicates;
      return out;
    }
    if (room_it->second.size() >= options_.max_members_per_room) {
      ++stats_.join_rejected;
      return Error(UV_ENOSPC);
    }
  } else if (rooms_.size() >= options_.max_rooms) {
    ++stats_.join_rejected;
    return Error(UV_ENOSPC);
  }

  auto peer_it = peers_.find(std::string(peer_id));
  if (peer_it != peers_.end() && peer_it->second.size() >= options_.max_rooms_per_peer) {
    ++stats_.join_rejected;
    return Error(UV_ENOSPC);
  }

  room_it = rooms_.try_emplace(std::string(room_id)).first;
  room_it->second.insert(std::string(peer_id));
  peers_[std::string(peer_id)].insert(std::string(room_id));
  ++member_total_;
  ++stats_.joins;
  out.members = room_it->second.size();
  return out;
}

Result<RoomActionResult> RoomService::Leave(std::string_view room_id, std::string_view peer_id) {
  if (room_id.empty() || peer_id.empty()) return Error(UV_EINVAL);

  RoomActionResult out;
  out.room_id = std::string(room_id);

  auto room_it = rooms_.find(std::string(room_id));
  if (room_it == rooms_.end() || room_it->second.erase(std::string(peer_id)) == 0) {
    ++stats_.leave_misses;
    return out;
  }
  --member_total_;
  ++stats_.leaves;
  auto peer_it = peers_.find(std::string(peer_id));
  if (peer_it != peers_.end()) {
    peer_it->second.erase(std::string(room_id));
    if (peer_it->second.empty()) peers_.erase(peer_it);
  }
  out.members = room_it->second.size();
  EraseEmptyRoom(room_it);
  return out;
}

Result<RoomActionResult> RoomService::Announce(std::string_view room_id, std::string_view sender_peer,
                                              std::string_view tenant_id, std::string_view app_id,
                                              std::string_view tenant_packet,
                                              std::uint64_t now_ms) {
  if (room_id.empty() || tenant_packet.empty()) return Error(UV_EINVAL);

  RoomActionResult out;
  out.room_id = std::string(room_id);
  ++stats_.broadcasts;

  const auto room_it = rooms_.find(std::string(room_id));
  if (room_it == rooms_.end()) return out;  // 空房间：0 投递，但仍是成功的一次 announce。
  out.members = room_it->second.size();

  std::vector<wire::PushDeliver> batch;
  batch.reserve(std::min(room_it->second.size(), options_.max_fanout_per_message));
  for (const auto& peer : room_it->second) {
    if (!sender_peer.empty() && peer == sender_peer) continue;
    if (batch.size() >= options_.max_fanout_per_message) {
      ++out.over_cap;
      continue;
    }
    wire::PushDeliver deliver;
    deliver.push_id = "room-" + std::to_string(next_push_id_++);
    deliver.tenant_id = std::string(tenant_id);
    deliver.app_id = std::string(app_id);
    deliver.target_peer_id = peer;
    deliver.tenant_packet = std::string(tenant_packet);
    deliver.flags = options_.deliver_flags;
    if (options_.deliver_ttl.count() > 0) {
      deliver.expire_at_ms = now_ms + static_cast<std::uint64_t>(options_.deliver_ttl.count());
    }
    batch.push_back(std::move(deliver));
  }

  stats_.over_cap += out.over_cap;
  if (!batch.empty()) {
    auto delivered = dispatcher_.DeliverBatch(batch);
    if (!delivered) return Error(delivered.error());
    out.delivered = delivered->accepted;
    out.dropped = delivered->dropped_new + delivered->dropped_oldest;
    out.offline = delivered->not_online;
    out.rejected = delivered->rejected + delivered->malformed;
    stats_.fanout_frames += delivered->total;
    stats_.delivered += out.delivered;
    stats_.dropped += out.dropped;
    stats_.offline += out.offline;
    stats_.rejected += out.rejected;
  }
  return out;
}

std::size_t RoomService::DropPeer(std::string_view peer_id) {
  const auto peer_it = peers_.find(std::string(peer_id));
  if (peer_it == peers_.end()) return 0;
  std::size_t removed = 0;
  for (const auto& room_id : peer_it->second) {
    const auto room_it = rooms_.find(room_id);
    if (room_it == rooms_.end()) continue;
    if (room_it->second.erase(std::string(peer_id)) == 0) continue;
    --member_total_;
    ++removed;
    EraseEmptyRoom(room_it);
  }
  peers_.erase(peer_it);
  stats_.evicted_on_close += removed;
  return removed;
}

std::size_t RoomService::members(std::string_view room_id) const {
  const auto it = rooms_.find(std::string(room_id));
  if (it == rooms_.end()) return 0;
  return it->second.size();
}

bool RoomService::joined(std::string_view room_id, std::string_view peer_id) const {
  const auto it = rooms_.find(std::string(room_id));
  if (it == rooms_.end()) return false;
  return it->second.count(std::string(peer_id)) != 0;
}

void RoomService::EraseEmptyRoom(std::map<std::string, MemberSet>::iterator room_it) {
  if (room_it->second.empty()) rooms_.erase(room_it);
}

}  // namespace signaling
}  // namespace uvpp
