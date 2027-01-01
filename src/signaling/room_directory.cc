// uvpp - 房间目录实现（内存 + Redis）。PLAN-SIGNALING §14 L9 第十六片。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/room_directory.h>

#include <utility>

#if UVPP_HAS_REDIS
#include <uvpp/signaling/redis_media.h>
#endif

namespace uvpp {
namespace signaling {

std::string RoomMemberKey(std::string_view tenant_id, std::string_view room_id) {
  std::string key(tenant_id);
  if (!tenant_id.empty()) {
    key.push_back('/');
  }
  key.append(room_id);
  return key;
}

std::string RoomDirectoryKeys::Room(std::string_view tenant_id, std::string_view room_id) const {
  return room_prefix + RoomMemberKey(tenant_id, room_id);
}

std::string RoomDirectoryKeys::Peer(std::string_view tenant_id, std::string_view peer_id) const {
  return peer_prefix + RoomMemberKey(tenant_id, peer_id);
}

std::string RoomDirectoryKeys::Prefixed(std::string_view room_key) const {
  return room_prefix + std::string(room_key);
}

// ---------------------------------------------------------------------------
// MemoryRoomDirectory
// ---------------------------------------------------------------------------

Task<Result<RoomMembershipResult>> MemoryRoomDirectory::JoinOwned(std::string tenant_id,
                                                                 std::string room_id,
                                                                 std::string peer_id) {
  if (room_id.empty() || peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::string room_key = RoomMemberKey(tenant_id, room_id);
  const std::string peer_key = RoomMemberKey(tenant_id, peer_id);

  RoomMembershipResult out;
  auto room_it = rooms_.find(room_key);
  if (room_it != rooms_.end()) {
    out.members = room_it->second.size();
    out.members_known = true;
    if (room_it->second.count(std::string(peer_id)) != 0) {
      co_return out;  // joined == false：已在房间里（幂等）
    }
  }
  room_it = rooms_.try_emplace(room_key).first;
  room_it->second.insert(std::string(peer_id));
  peers_[peer_key].insert(std::string(room_id));
  ++member_total_;
  out.joined = true;
  out.members = room_it->second.size();
  out.members_known = true;
  co_return out;
}

Task<Result<RoomMembershipResult>> MemoryRoomDirectory::LeaveOwned(std::string tenant_id,
                                                                  std::string room_id,
                                                                  std::string peer_id) {
  if (room_id.empty() || peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::string room_key = RoomMemberKey(tenant_id, room_id);
  const std::string peer_key = RoomMemberKey(tenant_id, peer_id);

  RoomMembershipResult out;
  auto room_it = rooms_.find(room_key);
  if (room_it == rooms_.end() || room_it->second.erase(std::string(peer_id)) == 0) {
    co_return out;  // 本来就不在：幂等
  }
  --member_total_;
  auto peer_it = peers_.find(peer_key);
  if (peer_it != peers_.end()) {
    peer_it->second.erase(std::string(room_id));
    if (peer_it->second.empty()) {
      peers_.erase(peer_it);
    }
  }
  out.members = room_it->second.size();
  out.members_known = true;
  if (room_it->second.empty()) {
    rooms_.erase(room_it);
  }
  co_return out;
}

Task<Result<std::vector<std::string>>> MemoryRoomDirectory::RoomMembersOwned(
    std::string tenant_id, std::string room_id) {
  co_return co_await MembersOwned(RoomMemberKey(tenant_id, room_id));
}

Task<Result<std::vector<std::string>>> MemoryRoomDirectory::MembersOwned(std::string room_key) {
  std::vector<std::string> out;
  if (room_key.empty()) {
    co_return Error(UV_EINVAL);
  }
  const auto it = rooms_.find(room_key);
  if (it == rooms_.end()) {
    co_return out;
  }
  out.reserve(it->second.size());
  for (const auto& peer : it->second) {
    out.push_back(peer);
  }
  co_return out;
}

Task<Result<std::vector<std::string>>> MemoryRoomDirectory::PeerRoomsOwned(std::string tenant_id,
                                                                           std::string peer_id) {
  std::vector<std::string> out;
  if (peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  const auto it = peers_.find(RoomMemberKey(tenant_id, peer_id));
  if (it == peers_.end()) {
    co_return out;
  }
  out.reserve(it->second.size());
  for (const auto& room : it->second) {
    out.push_back(room);
  }
  co_return out;
}

void MemoryRoomDirectory::Clear() {
  rooms_.clear();
  peers_.clear();
  member_total_ = 0;
}

// ---------------------------------------------------------------------------
// RedisRoomDirectory
// ---------------------------------------------------------------------------

#if UVPP_HAS_REDIS

PlannedRedisCommand PlanRoomJoin(const RoomDirectoryKeys& keys, std::string_view tenant_id,
                                 std::string_view room_id, std::string_view peer_id) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SADD");
  planned.argv.emplace_back(keys.Room(tenant_id, room_id));
  planned.argv.emplace_back(peer_id);
  return planned;
}

PlannedRedisCommand PlanRoomPeerIndex(const RoomDirectoryKeys& keys, std::string_view tenant_id,
                                      std::string_view peer_id, std::string_view room_id) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SADD");
  planned.argv.emplace_back(keys.Peer(tenant_id, peer_id));
  planned.argv.emplace_back(room_id);
  return planned;
}

PlannedRedisCommand PlanRoomLeave(const RoomDirectoryKeys& keys, std::string_view tenant_id,
                                  std::string_view room_id, std::string_view peer_id) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SREM");
  planned.argv.emplace_back(keys.Room(tenant_id, room_id));
  planned.argv.emplace_back(peer_id);
  return planned;
}

PlannedRedisCommand PlanRoomPeerIndexRemove(const RoomDirectoryKeys& keys,
                                            std::string_view tenant_id, std::string_view peer_id,
                                            std::string_view room_id) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SREM");
  planned.argv.emplace_back(keys.Peer(tenant_id, peer_id));
  planned.argv.emplace_back(room_id);
  return planned;
}

PlannedRedisCommand PlanRoomMembers(const RoomDirectoryKeys& keys, std::string_view tenant_id,
                                    std::string_view room_id) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SMEMBERS");
  planned.argv.emplace_back(keys.Room(tenant_id, room_id));
  return planned;
}

PlannedRedisCommand PlanRoomCard(const RoomDirectoryKeys& keys, std::string_view tenant_id,
                                 std::string_view room_id) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SCARD");
  planned.argv.emplace_back(keys.Room(tenant_id, room_id));
  return planned;
}

PlannedRedisCommand PlanPeerRooms(const RoomDirectoryKeys& keys, std::string_view tenant_id,
                                  std::string_view peer_id) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SMEMBERS");
  planned.argv.emplace_back(keys.Peer(tenant_id, peer_id));
  return planned;
}

RedisRoomDirectory::RedisRoomDirectory(std::shared_ptr<RedisCommandExecutor> executor,
                                       RoomDirectoryKeys keys)
    : executor_(std::move(executor)), keys_(std::move(keys)) {}

std::shared_ptr<RedisRoomDirectory> RedisRoomDirectory::Create(
    std::shared_ptr<RedisCommandExecutor> executor, RoomDirectoryKeys keys) {
  if (!executor) {
    return nullptr;
  }
  return std::shared_ptr<RedisRoomDirectory>(
      new RedisRoomDirectory(std::move(executor), std::move(keys)));
}

std::shared_ptr<RedisRoomDirectory> RedisRoomDirectory::Create(
    std::shared_ptr<store::redis::Client> client, RoomDirectoryKeys keys) {
  if (!client) {
    return nullptr;
  }
  return Create(std::make_shared<ClientRedisExecutor>(std::move(client)), std::move(keys));
}

Task<Result<store::redis::Reply>> RedisRoomDirectory::Exec(const PlannedRedisCommand& planned) {
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  auto command = ToCommand(planned);
  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply.value().IsError()) {
    co_return Error(UV_EIO);
  }
  co_return reply.value();
}

Task<Result<std::vector<std::string>>> RedisRoomDirectory::SMembers(
    const PlannedRedisCommand& planned) {
  auto reply = co_await Exec(planned);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply.value().type() != store::redis::Reply::Type::kArray) {
    co_return Error(UV_EIO);
  }
  std::vector<std::string> out;
  for (const auto& item : reply.value().Items()) {
    if (item.type() == store::redis::Reply::Type::kBulk) {
      out.emplace_back(item.View());
    }
  }
  co_return out;
}

Task<Result<RoomMembershipResult>> RedisRoomDirectory::JoinOwned(std::string tenant_id,
                                                                std::string room_id,
                                                                std::string peer_id) {
  if (room_id.empty() || peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  RoomMembershipResult out;
  auto added = co_await Exec(PlanRoomJoin(keys_, tenant_id, room_id, peer_id));
  if (!added) {
    co_return Error(added.error());
  }
  if (added.value().type() != store::redis::Reply::Type::kInteger) {
    co_return Error(UV_EIO);
  }
  out.joined = added.value().AsInt() > 0;

  // 反向索引写失败不回滚正向：扇出只看房间侧，反向索引只服务"连接关闭退房"，
  // 下次同 peer 再 join 会把它补齐。回滚反而会让房间侧少一个合法成员。
  auto indexed = co_await Exec(PlanRoomPeerIndex(keys_, tenant_id, peer_id, room_id));
  if (!indexed) {
    co_return Error(indexed.error());
  }

  if (out.joined) {
    auto card = co_await Exec(PlanRoomCard(keys_, tenant_id, room_id));
    if (!card) {
      co_return Error(card.error());
    }
    if (card.value().type() == store::redis::Reply::Type::kInteger) {
      out.members = static_cast<std::size_t>(card.value().AsInt());
      out.members_known = true;
    }
  }
  co_return out;
}

Task<Result<RoomMembershipResult>> RedisRoomDirectory::LeaveOwned(std::string tenant_id,
                                                                 std::string room_id,
                                                                 std::string peer_id) {
  if (room_id.empty() || peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  RoomMembershipResult out;
  auto removed = co_await Exec(PlanRoomLeave(keys_, tenant_id, room_id, peer_id));
  if (!removed) {
    co_return Error(removed.error());
  }
  if (removed.value().type() != store::redis::Reply::Type::kInteger) {
    co_return Error(UV_EIO);
  }
  const bool was_member = removed.value().AsInt() > 0;

  auto unindexed = co_await Exec(PlanRoomPeerIndexRemove(keys_, tenant_id, peer_id, room_id));
  if (!unindexed) {
    co_return Error(unindexed.error());
  }

  if (was_member) {
    auto card = co_await Exec(PlanRoomCard(keys_, tenant_id, room_id));
    if (!card) {
      co_return Error(card.error());
    }
    if (card.value().type() == store::redis::Reply::Type::kInteger) {
      out.members = static_cast<std::size_t>(card.value().AsInt());
      out.members_known = true;
    }
  }
  co_return out;
}

Task<Result<std::vector<std::string>>> RedisRoomDirectory::RoomMembersOwned(std::string tenant_id,
                                                                           std::string room_id) {
  if (room_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  co_return co_await SMembers(PlanRoomMembers(keys_, tenant_id, room_id));
}

Task<Result<std::vector<std::string>>> RedisRoomDirectory::MembersOwned(std::string room_key) {
  if (room_key.empty()) {
    co_return Error(UV_EINVAL);
  }
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SMEMBERS");
  planned.argv.emplace_back(keys_.Prefixed(room_key));
  co_return co_await SMembers(planned);
}

Task<Result<std::vector<std::string>>> RedisRoomDirectory::PeerRoomsOwned(std::string tenant_id,
                                                                         std::string peer_id) {
  if (peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  co_return co_await SMembers(PlanPeerRooms(keys_, tenant_id, peer_id));
}

#endif  // UVPP_HAS_REDIS

}  // namespace signaling
}  // namespace uvpp
