// uvpp - 跨节点房间：目录（成员表的权威来源）+ 扇出协调器（PLAN-SIGNALING §14 L9 第十六片）。
//
// SPDX-License-Identifier: MIT
//
// 第十五片的 `RoomService` 是**单节点**实现：成员表在进程内存里，扇出只走
// `LocalPushDispatcher`。它的前提是"所有成员都连在我这条 loop 上"，多节点下不成立。
//
// 这一片补跨节点那一半，做法是**不新写发送路径**：
//
//   * 成员表换成 `RoomDirectory`（内存 / Redis 两实现），`Join/Leave` 走它；
//   * 扇出交给 `PushCoordinator::Push(kRoom)`：它本来就干"按房间展开成员 → 批量解析
//     peer→node 路由 → 按节点聚合 → 每节点批量发送 → 断连节点落 fallback"这四步，
//     而且 `target_id` 直接透传给 `PushRoomMemberProvider`，所以目录天然就是它的成员源；
//   * "不回给发送者"用 `PushRequest::exclude_peers`，"一次最多扇出多少"用
//     `PushRequest::max_targets`——两个都在协调器里，不用在房间层再过滤一遍。
//
// **和 `RoomService` 的关系**：两者互斥，不做双向镜像。单节点用 `RoomService`（同步、零 I/O、
// 扇出延迟 ~2 ms）；跨节点用 `RoomRemote`（每 join 一次 Redis 往返、扇出多一次 SMEMBERS）。
// 同时开两个会让"谁在房间里"有两个真相，比慢更糟。
//
// **计数口径**（`RoomActionResult` 的字段怎么来）：
//   members   = 目录里的成员数（含调用者自己）
//   delivered = `PushResponse::deliveries_sent`（真写进某节点发送队列的帧）
//   offline   = `PushResponse::offline_targets`（没有路由 = 连接已断）
//   dropped   = `PushResponse::dropped`（发送队列高位丢新帧）
//   rejected  = `PushResponse::failed`（编码失败 / 批量被拒）
//   over_cap  = `PushResponse::over_cap_targets`（超 `max_fanout_per_message`）

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/room_directory.h>
#include <uvpp/signaling/room_service.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {
namespace signaling {

struct UVPP_API RoomRemoteOptions {
  /// 单房间成员上限；**写入后复查**（目录返回成员数），超了立刻回滚退房并回 `UV_ENOSPC`。
  /// 并发下可能瞬时超出——跨节点没有全局锁，这是刻意的取舍。
  std::size_t max_members_per_room = 8192;
  /// 单条 announce 最多扇出多少帧；超出只计 `over_cap`。
  std::size_t max_fanout_per_message = 8192;
  /// 扇出帧是否要求对端 ACK（`kPushFlagAckRequired`）。房间广播默认不要：一条 announce
  /// 要收几百个 ACK，账本与重发成本远大于"偶发丢一帧"。
  bool ack_required = false;
  /// 扇出帧是否可丢（`kPushFlagDroppable`）。
  bool droppable = true;
  /// `PushDeliver.expire_at_ms` 的 TTL；0 = 不过期。
  std::chrono::milliseconds deliver_ttl{0};
};

struct UVPP_API RoomRemoteStats {
  std::uint64_t joins = 0;
  std::uint64_t join_duplicates = 0;
  std::uint64_t join_rejected = 0;
  std::uint64_t leaves = 0;
  std::uint64_t leave_misses = 0;
  std::uint64_t broadcasts = 0;
  std::uint64_t fanout_frames = 0;
  std::uint64_t delivered = 0;
  std::uint64_t dropped = 0;
  std::uint64_t offline = 0;
  std::uint64_t rejected = 0;
  std::uint64_t over_cap = 0;
  std::uint64_t excluded = 0;
  std::uint64_t aggregated_nodes = 0;
};

/// 跨节点房间门面。所有方法都是协程：目录与协调器都可能真的在等 I/O。
class UVPP_API RoomRemote final {
 public:
  /// `directory` 是成员表的权威来源，`push` 是扇出协调器（两者都必须非空，否则 `UV_EINVAL`）。
  static Result<std::shared_ptr<RoomRemote>> Create(std::shared_ptr<RoomDirectory> directory,
                                                    std::shared_ptr<PushCoordinator> push,
                                                    RoomRemoteOptions options = {});

  // 与 `RoomDirectory` 同一套理由：公开层在**调用点**把 `string_view` 拷成拥有型参数，
  // 协程体（`*Owned`）只收 `std::string`。否则 `RoomIdOf(packet)` 这类临时量会在协程体
  // 真正跑起来之前就销毁。

  /// 进房；重复进房幂等成功（`join_duplicates` 计数）。
  Task<Result<RoomActionResult>> Join(std::string_view tenant_id, std::string_view room_id,
                                      std::string_view peer_id) {
    return JoinOwned(std::string(tenant_id), std::string(room_id), std::string(peer_id));
  }
  Task<Result<RoomActionResult>> Leave(std::string_view tenant_id, std::string_view room_id,
                                       std::string_view peer_id) {
    return LeaveOwned(std::string(tenant_id), std::string(room_id), std::string(peer_id));
  }

  /// 把 `tenant_packet`（序列化后的 `TenantPacket` 原字节）扇出给房间里除 `sender_peer`
  /// 之外的所有成员——本节点与其他节点一视同仁（协调器按路由分派）。
  Task<Result<RoomActionResult>> Announce(std::string_view tenant_id, std::string_view room_id,
                                          std::string_view sender_peer, std::string_view app_id,
                                          std::string_view tenant_packet, std::uint64_t now_ms) {
    return AnnounceOwned(std::string(tenant_id), std::string(room_id), std::string(sender_peer),
                         std::string(app_id), std::string(tenant_packet), now_ms);
  }

  /// 连接关闭按 peer 退房：反查目录里的房间列表，逐个 `Leave`。返回退出的房间数。
  Task<Result<std::size_t>> DropPeer(std::string_view tenant_id, std::string_view peer_id) {
    return DropPeerOwned(std::string(tenant_id), std::string(peer_id));
  }

  const RoomRemoteStats& stats() const noexcept { return stats_; }
  const RoomRemoteOptions& options() const noexcept { return options_; }
  const std::shared_ptr<RoomDirectory>& directory() const noexcept { return directory_; }
  const std::shared_ptr<PushCoordinator>& push() const noexcept { return push_; }

 private:
  RoomRemote(std::shared_ptr<RoomDirectory> directory, std::shared_ptr<PushCoordinator> push,
             RoomRemoteOptions options);

  Task<Result<RoomActionResult>> JoinOwned(std::string tenant_id, std::string room_id,
                                           std::string peer_id);
  Task<Result<RoomActionResult>> LeaveOwned(std::string tenant_id, std::string room_id,
                                            std::string peer_id);
  Task<Result<RoomActionResult>> AnnounceOwned(std::string tenant_id, std::string room_id,
                                               std::string sender_peer, std::string app_id,
                                               std::string tenant_packet, std::uint64_t now_ms);
  Task<Result<std::size_t>> DropPeerOwned(std::string tenant_id, std::string peer_id);

  std::shared_ptr<RoomDirectory> directory_;
  std::shared_ptr<PushCoordinator> push_;
  RoomRemoteOptions options_;
  RoomRemoteStats stats_;
  std::uint64_t next_push_id_ = 1;
};

}  // namespace signaling
}  // namespace uvpp
