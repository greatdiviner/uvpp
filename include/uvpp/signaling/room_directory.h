// uvpp - 信令房间目录：谁在哪个房间的**跨节点**权威来源（PLAN-SIGNALING §14 L9 第十六片）。
//
// SPDX-License-Identifier: MIT
//
// 第十五片的 `RoomService` 把成员表放在进程内存里：单节点成立，多节点不成立——A 节点上的
// 连接进了房间，B 节点扇出时看不见它。这一片把"成员表"抽成 `RoomDirectory`：
//
//   * 内存实现 `MemoryRoomDirectory`：单节点的权威来源（也是单元测试与本地模式的实现）；
//   * Redis 实现 `RedisRoomDirectory`：`sig:room:{tenant}/{room}` 集合 + `sig:proom:{tenant}/{peer}`
//     反向集合，两个方向都写，因为"连接关闭按 peer 退房"要反查；
//   * 接口继承 `PushRoomMemberProvider`，于是 `PushCoordinator`（kRoom）可以直接用它展开目标，
//     不需要为跨节点房间另写一条发送路径。
//
// **键的形态**：`RoomMemberKey(tenant, room)` = `"{tenant}/{room}"`。`PushRoomMemberProvider`
// 的 `Members(room_id)` 拿到的就是这个复合键（`PushCoordinator::Push` 里 `target_id` 直接透传），
// 所以同一个 provider 能在多租户下按租户隔离房间号——不同租户的 `room-1` 是两个房间。
//
// **为什么分区写而不是一个全局哈希**：`SADD`/`SREM` 只碰一个键，天然落在同一个 slot；
// 反向集合也必须按 `{tenant}/{peer}` 分区，否则"某 peer 待了哪些房间"要 SCAN。
//
// **一致性**：两个集合的写不是原子的（没有 MULTI）。进程崩在两条 `SADD` 之间会留下"房间里有
// 这个 peer、peer 侧没有这个房间"的偏一条——扇出仍然正确（扇出只看房间侧），只有"连接关闭退房"
// 会漏掉这一条，靠成员表 TTL / 下次 join 覆盖。这条取舍写在 DESIGN 里，别自己加 MULTI。

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/push_delivery.h>

// `PlannedRedisCommand` / `ToCommand` 来自 `redis_media.h`：命令计划与执行是同一套形态，
// 不要再复制一份（`Plan*` 的用途就是让单测不依赖真 Redis 也能断言 argv）。
// 必须放在命名空间之外——`#include` 写在 namespace 里会把对方的类型嵌进当前命名空间。
#if UVPP_HAS_REDIS
#include <uvpp/signaling/redis_media.h>
#endif

#include <cstddef>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace signaling {

/// `PushRoomMemberProvider::Members()` 与 `PushCoordinator::Push()` 的 `target_id` 用的复合键。
UVPP_API std::string RoomMemberKey(std::string_view tenant_id, std::string_view room_id);

/// `sig:room:{tenant}/{room}` / `sig:proom:{tenant}/{peer}` 的键名生成。
///
/// `Members(room_id)` 收到的是**复合键**，所以 provider 侧用的是 `Prefixed(room_id)`
/// （`room_prefix` + 已经是 `tenant/room` 的字符串），而不是 `Room(tenant, room)`。
struct UVPP_API RoomDirectoryKeys {
  std::string room_prefix = "sig:room:";
  std::string peer_prefix = "sig:proom:";

  std::string Room(std::string_view tenant_id, std::string_view room_id) const;
  std::string Peer(std::string_view tenant_id, std::string_view peer_id) const;
  /// `room_prefix + room_id`（`room_id` 已经是 `RoomMemberKey()` 的复合键）。
  std::string Prefixed(std::string_view room_key) const;
};

/// 一次 join/leave 的结果。
struct UVPP_API RoomMembershipResult {
  /// `true` = 本次真的写进去了；`false` = 本来就（不）在，幂等返回。
  bool joined = false;
  /// 操作完成后的成员数；`members_known == false` 时未取（省一次 RTT）。
  std::size_t members = 0;
  bool members_known = false;
};

/// 房间成员表的权威来源。所有方法都是协程：内存实现立刻返回，Redis 实现一次/两次命令。
///
/// **为什么公开方法不是虚函数、而是"拷贝一层再转 `*Owned`"**：协程体在调用方 `co_await`
/// 之后才开始跑，而 `std::string_view` 参数指向的临时量在**调用语句结束**时就没了。写成
/// `Task<...> Join(std::string_view ...)` 的纯虚函数，把 `RoomMemberKey(tenant, room)` 这种
/// 临时直接传进来就会读到已释放内存（实测：`Members()` 对复合键稳定返回空）。
/// 所以公开层只做"调用点立刻拷贝"，协程只收 `std::string` 拥有型参数。
class UVPP_API RoomDirectory : public PushRoomMemberProvider {
 public:
  ~RoomDirectory() override = default;

  Task<Result<std::vector<std::string>>> Members(std::string_view room_id) final {
    return MembersOwned(std::string(room_id));
  }
  Task<Result<RoomMembershipResult>> Join(std::string_view tenant_id, std::string_view room_id,
                                          std::string_view peer_id) {
    return JoinOwned(std::string(tenant_id), std::string(room_id), std::string(peer_id));
  }
  Task<Result<RoomMembershipResult>> Leave(std::string_view tenant_id, std::string_view room_id,
                                           std::string_view peer_id) {
    return LeaveOwned(std::string(tenant_id), std::string(room_id), std::string(peer_id));
  }
  Task<Result<std::vector<std::string>>> RoomMembers(std::string_view tenant_id,
                                                    std::string_view room_id) {
    return RoomMembersOwned(std::string(tenant_id), std::string(room_id));
  }
  Task<Result<std::vector<std::string>>> PeerRooms(std::string_view tenant_id,
                                                   std::string_view peer_id) {
    return PeerRoomsOwned(std::string(tenant_id), std::string(peer_id));
  }

 protected:
  virtual Task<Result<std::vector<std::string>>> MembersOwned(std::string room_key) = 0;
  virtual Task<Result<RoomMembershipResult>> JoinOwned(std::string tenant_id,
                                                       std::string room_id,
                                                       std::string peer_id) = 0;
  virtual Task<Result<RoomMembershipResult>> LeaveOwned(std::string tenant_id,
                                                        std::string room_id,
                                                        std::string peer_id) = 0;
  virtual Task<Result<std::vector<std::string>>> RoomMembersOwned(std::string tenant_id,
                                                                 std::string room_id) = 0;
  virtual Task<Result<std::vector<std::string>>> PeerRoomsOwned(std::string tenant_id,
                                                                std::string peer_id) = 0;
};

/// 单节点内存实现。与 `LocalConnectionTable` 一致：只在 loop 线程内使用，没有内部锁。
///
/// 不做容量上限——上限是 `RoomService`（本地模式）与 `RoomRemote`（跨节点模式）的事，
/// 目录只负责"存了什么就返回什么"。
class UVPP_API MemoryRoomDirectory final : public RoomDirectory {
 public:
  std::size_t room_count() const noexcept { return rooms_.size(); }
  std::size_t peer_count() const noexcept { return peers_.size(); }
  std::size_t member_total() const noexcept { return member_total_; }
  void Clear();

 protected:
  Task<Result<std::vector<std::string>>> MembersOwned(std::string room_key) override;
  Task<Result<RoomMembershipResult>> JoinOwned(std::string tenant_id, std::string room_id,
                                               std::string peer_id) override;
  Task<Result<RoomMembershipResult>> LeaveOwned(std::string tenant_id, std::string room_id,
                                                std::string peer_id) override;
  Task<Result<std::vector<std::string>>> RoomMembersOwned(std::string tenant_id,
                                                          std::string room_id) override;
  Task<Result<std::vector<std::string>>> PeerRoomsOwned(std::string tenant_id,
                                                        std::string peer_id) override;

 private:
  using MemberSet = std::set<std::string>;
  using RoomSet = std::set<std::string>;

  std::map<std::string, MemberSet> rooms_;  // "tenant/room" -> peer_ids
  std::map<std::string, RoomSet> peers_;    // "tenant/peer" -> room_ids
  std::size_t member_total_ = 0;
};

// ---------------------------------------------------------------------------
// Redis 介质（仅 UVPP_HAS_REDIS=1）
// ---------------------------------------------------------------------------

#if UVPP_HAS_REDIS

/// `SADD sig:room:{t}/{r} {peer}` + `SADD sig:proom:{t}/{p} {r}`（join），
/// `SREM` 两条（leave），`SCARD` 只在真的写成功 / 真的删掉了之后才发（省 RTT）。
UVPP_API PlannedRedisCommand PlanRoomJoin(const RoomDirectoryKeys& keys,
                                          std::string_view tenant_id, std::string_view room_id,
                                          std::string_view peer_id);
UVPP_API PlannedRedisCommand PlanRoomPeerIndex(const RoomDirectoryKeys& keys,
                                               std::string_view tenant_id,
                                               std::string_view peer_id,
                                               std::string_view room_id);
UVPP_API PlannedRedisCommand PlanRoomLeave(const RoomDirectoryKeys& keys,
                                           std::string_view tenant_id, std::string_view room_id,
                                           std::string_view peer_id);
UVPP_API PlannedRedisCommand PlanRoomPeerIndexRemove(const RoomDirectoryKeys& keys,
                                                     std::string_view tenant_id,
                                                     std::string_view peer_id,
                                                     std::string_view room_id);
UVPP_API PlannedRedisCommand PlanRoomMembers(const RoomDirectoryKeys& keys,
                                             std::string_view tenant_id, std::string_view room_id);
UVPP_API PlannedRedisCommand PlanRoomCard(const RoomDirectoryKeys& keys,
                                          std::string_view tenant_id, std::string_view room_id);
UVPP_API PlannedRedisCommand PlanPeerRooms(const RoomDirectoryKeys& keys,
                                           std::string_view tenant_id, std::string_view peer_id);

class UVPP_API RedisRoomDirectory final : public RoomDirectory {
 public:
  static std::shared_ptr<RedisRoomDirectory> Create(std::shared_ptr<RedisCommandExecutor> executor,
                                                    RoomDirectoryKeys keys = {});
  static std::shared_ptr<RedisRoomDirectory> Create(std::shared_ptr<store::redis::Client> client,
                                                    RoomDirectoryKeys keys = {});

  const RoomDirectoryKeys& keys() const noexcept { return keys_; }

 protected:
  Task<Result<std::vector<std::string>>> MembersOwned(std::string room_key) override;
  Task<Result<RoomMembershipResult>> JoinOwned(std::string tenant_id, std::string room_id,
                                               std::string peer_id) override;
  Task<Result<RoomMembershipResult>> LeaveOwned(std::string tenant_id, std::string room_id,
                                                std::string peer_id) override;
  Task<Result<std::vector<std::string>>> RoomMembersOwned(std::string tenant_id,
                                                          std::string room_id) override;
  Task<Result<std::vector<std::string>>> PeerRoomsOwned(std::string tenant_id,
                                                        std::string peer_id) override;

 private:
  RedisRoomDirectory(std::shared_ptr<RedisCommandExecutor> executor, RoomDirectoryKeys keys);

  Task<Result<store::redis::Reply>> Exec(const PlannedRedisCommand& planned);
  Task<Result<std::vector<std::string>>> SMembers(const PlannedRedisCommand& planned);

  std::shared_ptr<RedisCommandExecutor> executor_;
  RoomDirectoryKeys keys_;
};

#endif  // UVPP_HAS_REDIS

}  // namespace signaling
}  // namespace uvpp
