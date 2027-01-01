// uvpp - 信令房间（`room.*`）的成员表与进程内扇出（PLAN-SIGNALING §14 L9 第十五片）。
//
// SPDX-License-Identifier: MIT
//
// §14 L9 的非功能验收里有一项"房间扇出压测"，而在此之前进程外壳里根本没有房间：
// `push_delivery.h` 早就给了按房间展开目标的协调器与 `LocalPushDispatcher`，但没有任何东西
// 维护"谁在哪个房间"，也没有任何上行消息能触发一次扇出——于是压测工具无从下手。
//
// 这一片补的是这一层，只做三件事：
//
//   * 保留的租户消息类型 `room.join` / `room.leave` / `room.fanout`：由进程外壳自己处理，
//     **不进** `on_tenant_message` 业务钩子（业务只看得到自己的消息类型）；
//   * 成员表：`room_id -> peers` 与 `peer -> rooms` 双向索引，带房间数 / 单房间人数 /
//     单 peer 房间数三把上限（超限**拒绝**而不是静默丢，调用方回错误包）；
//   * 扇出：把上行的 `TenantPacket` **原字节**装进 `PushDeliver`，一次交给
//     `LocalPushDispatcher` 批量投递——背压、丢弃、离线判定全部沿用连接发送队列的既有口径。
//
// 为什么房间号放在 `TenantHeader.ext["room_id"]` 而不是 `app_id`：`app_id`/`tenant_id` 是
// 租户维度，一个租户下可以有任意多个房间；放在 ext 里不占协议字段号、不破坏
// `proto/signaling/v1` 的冻结 schema，客户端也能在 `tenant_msg_type` 之外单独表达"哪个房间"。
//
// 扇出**不回给发送者**：发送者已经知道自己发了什么，回显只会让压测把下行量算成两倍。
//
// 线程模型：与 `LocalConnectionTable` 一致——只在 loop 线程内使用，没有内部锁。

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/signaling/access.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/signaling_wire.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace uvpp {
namespace signaling {

/// 进程外壳保留的租户消息类型。命中它们时不调 `on_tenant_message`。
inline constexpr std::string_view kRoomJoinMsgType = "room.join";
inline constexpr std::string_view kRoomLeaveMsgType = "room.leave";
inline constexpr std::string_view kRoomFanoutMsgType = "room.fanout";

/// `TenantHeader.ext` 里的房间号键名。
inline constexpr std::string_view kRoomIdExtKey = "room_id";

/// `tenant_msg_type` 是否是 `room.*` 保留类型。
UVPP_API bool IsRoomControlMsgType(std::string_view type);

/// 从 `TenantHeader.ext["room_id"]` 取房间号；缺键返回空串（调用方据此回 `UV_EINVAL`）。
UVPP_API std::string RoomIdOf(const wire::TenantPacket& packet);

struct UVPP_API RoomServiceOptions {
  /// 同时存在的房间上限；满了新房间的 join 回 `UV_ENOSPC`。
  std::size_t max_rooms = 4096;
  /// 单房间成员上限；满了新成员回 `UV_ENOSPC`（已在内的一律幂等成功）。
  std::size_t max_members_per_room = 8192;
  /// 单个 peer 同时可待的房间数；满了回 `UV_ENOSPC`。
  std::size_t max_rooms_per_peer = 32;
  /// 单条 announce 最多扇出多少帧；超出部分只计数不投递（`over_cap`），不截断成员表。
  std::size_t max_fanout_per_message = 8192;
  /// `PushDeliver.flags`；默认带 `kPushFlagDroppable`，让连接队列高位时可以丢弃新帧。
  std::uint32_t deliver_flags = wire::kPushFlagDroppable;
  /// `PushDeliver.expire_at_ms` 的 TTL；0 = 不过期。
  std::chrono::milliseconds deliver_ttl{0};
};

struct UVPP_API RoomStats {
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
  std::uint64_t evicted_on_close = 0;
};

/// 一次房间操作的结果；`Describe()` 就是这个操作回给客户端的 `Ack.message`。
struct UVPP_API RoomActionResult {
  std::string room_id;
  /// 房间内成员数（含调用者自己）。
  std::size_t members = 0;
  /// 写进发送队列的帧数。
  std::size_t delivered = 0;
  /// 因为目标连接发送队列已到高位而丢弃的新帧。
  std::size_t dropped = 0;
  /// 成员已不在本节点（连接关闭/搬迁）。
  std::size_t offline = 0;
  /// 硬水位或编码失败被拒的帧。
  std::size_t rejected = 0;
  /// 超过 `max_fanout_per_message` 而未投递的成员数。
  std::size_t over_cap = 0;

  std::string Describe() const;
};

class UVPP_API RoomService {
 public:
  /// `connections` 必须是 `AccessServer::connections()` 的地址（与 Access 同寿命）。
  /// 为空返回 `UV_EINVAL`。
  static Result<std::shared_ptr<RoomService>> Create(const LocalConnectionTable* connections,
                                                     RoomServiceOptions options = {});

  /// 加入房间；重复加入幂等成功（`RoomStats::join_duplicates` 计数）。
  Result<RoomActionResult> Join(std::string_view room_id, std::string_view peer_id);
  Result<RoomActionResult> Leave(std::string_view room_id, std::string_view peer_id);

  /// 把 `tenant_packet`（序列化后的 `TenantPacket` 原字节）扇出给房间里除 `sender_peer`
  /// 之外的成员。
  Result<RoomActionResult> Announce(std::string_view room_id, std::string_view sender_peer,
                                    std::string_view tenant_id, std::string_view app_id,
                                    std::string_view tenant_packet, std::uint64_t now_ms);

  /// 连接关闭时按 peer 退房（同一 peer 若已被新连接接管，调用方要自己判掉）。
  /// 返回退出的房间数。
  std::size_t DropPeer(std::string_view peer_id);

  std::size_t members(std::string_view room_id) const;
  std::size_t member_total() const noexcept { return member_total_; }
  std::size_t room_count() const noexcept { return rooms_.size(); }
  std::size_t peer_count() const noexcept { return peers_.size(); }
  bool joined(std::string_view room_id, std::string_view peer_id) const;

  const RoomStats& stats() const noexcept { return stats_; }
  const RoomServiceOptions& options() const noexcept { return options_; }

 private:
  RoomService(const LocalConnectionTable* connections, RoomServiceOptions options);

  using MemberSet = std::set<std::string>;
  using RoomSet = std::set<std::string>;

  void EraseEmptyRoom(std::map<std::string, MemberSet>::iterator room_it);

  const LocalConnectionTable* connections_ = nullptr;
  RoomServiceOptions options_;
  LocalPushDispatcher dispatcher_;
  std::map<std::string, MemberSet> rooms_;   // room_id -> peer_ids
  std::map<std::string, RoomSet> peers_;     // peer_id -> room_ids
  std::size_t member_total_ = 0;
  std::uint64_t next_push_id_ = 1;
  RoomStats stats_;
};

}  // namespace signaling
}  // namespace uvpp
