// uvpp - 跨节点 push 帧的传输与接收（PLAN-SIGNALING §14 L9 第十七片）。
//
// SPDX-License-Identifier: MIT
//
// `push_delivery.h` 的 `PushNodeTransport` 一直只有内存实现，所以第十六片的 `RoomRemote`
// 只能在单进程里跑：协调器把帧"发给 node-a"，实际落在同一个进程的数组里。这一片补真实那一半：
//
//   * `ClusterBusPushTransport`：把一批 `PushDeliver` 编成一帧，`PUBLISH sig:push:{node_id}`。
//     频道和 `sig:bus:{node_id}`（会话信封）分开——房间扇出的帧不该混进 `ClusterRouter` 的收件箱；
//   * `PushNodeInbox`：订阅本节点频道，解出批次，交给 `LocalPushDispatcher::DeliverBatch`，
//     背压/丢弃/离线口径与本地扇出完全一致（同一个 dispatcher）；
//   * `EncodePushNodeBatch` / `DecodePushNodeBatch`：批次编解码，带魔数与版本，二进制安全。
//
// **为什么走 pub/sub 而不是 RPC**：pub/sub 会丢（Redis 断、订阅方重启），但协调器本来就有
// `PushFallbackStore`（`sig:deliver:{node}` 兜底 + 重连 `ReplayFallback` + ACK 账本重发）。
// 传输层只要"尽量快、失败要能报错"，可靠性交给上面那两层——这不是妥协，是把两件事分开。
//
// **`Connected()` 是提示不是事实**：pub/sub 没有订阅者计数，拿不到"对方是否在听"。默认
// 恒 `true`（帧照发，丢的重连时兜底重放），需要更准的判断就注入 `presence`（例如读
// `sig:route:*` 里该节点是否还有会话）。
//
// 线程模型：与 `LocalConnectionTable` 一致，只在 loop 线程内使用。

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/signaling_cluster.h>
#include <uvpp/signaling/signaling_wire.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace signaling {

/// `sig:push:{node_id}`：跨节点 push 批次的 pub/sub 频道。
inline constexpr std::string_view kPushInboxChannelPrefix = "sig:push:";

/// 单帧批次上限；超过就拒绝发送（`UV_EMSGSIZE`），由协调器切片。
inline constexpr std::size_t kPushNodeMaxBatchBytes = 512 * 1024;
/// 单帧内 deliveries 条数上限（防解包时被恶意计数撑爆）。
inline constexpr std::size_t kPushNodeMaxBatchDeliveries = 4096;

UVPP_API std::string PushInboxChannel(std::string_view node_id);

/// 批次编码：`"UVPN"` 魔数 + u8 版本 + u16 保留 + u32 条数 + 每条 `u32 长度 + PushDeliver 字节`。
/// 全部小端；`PushDeliver` 本身由 `signaling_wire` 编解码，二进制安全（payload 里的 `\0` 不截断）。
UVPP_API Result<std::string> EncodePushNodeBatch(const std::vector<wire::PushDeliver>& batch);
/// 解包：魔数/版本不对 → `UV_EPROTO`；条数或长度越界 → `UV_EPROTO`；**末尾多余字节也算错**
/// （一个频道消息必须恰好一帧，多出来的字节说明发送方编码错了，静默忽略只会掩盖 bug）。
UVPP_API Result<std::vector<wire::PushDeliver>> DecodePushNodeBatch(std::string_view bytes);

struct UVPP_API ClusterBusPushOptions {
  std::size_t max_batch_bytes = kPushNodeMaxBatchBytes;
  /// 单帧最多塞多少条 delivery；0 = 用 `kPushNodeMaxBatchDeliveries`。
  std::size_t max_batch_deliveries = kPushNodeMaxBatchDeliveries;
  /// 在线判定（为空 = 恒在线）。协调器只把它当"提示"：返回 false 会让该节点的帧直接落
  /// fallback，而不是白等一次 ACK 超时。
  std::function<bool(std::string_view)> presence;
};

struct UVPP_API ClusterBusPushStats {
  std::uint64_t sent_batches = 0;
  std::uint64_t sent_frames = 0;
  std::uint64_t sent_bytes = 0;
  std::uint64_t oversize_batches = 0;
  std::uint64_t encode_failures = 0;
  std::uint64_t publish_failures = 0;
};

/// `PushNodeTransport` 的真实实现：一批帧 → 一条 `PUBLISH sig:push:{node}`。
class UVPP_API ClusterBusPushTransport final : public PushNodeTransport {
 public:
  static Result<std::shared_ptr<ClusterBusPushTransport>> Create(std::shared_ptr<ClusterBus> bus,
                                                                ClusterBusPushOptions options = {});

  bool Connected(std::string_view node_id) const override;
  Task<Result<void>> Send(std::string_view node_id,
                          const std::vector<wire::PushDeliver>& batch) override;

  const ClusterBusPushStats& stats() const noexcept { return stats_; }
  const ClusterBusPushOptions& options() const noexcept { return options_; }

 private:
  ClusterBusPushTransport(std::shared_ptr<ClusterBus> bus, ClusterBusPushOptions options);

  std::shared_ptr<ClusterBus> bus_;
  ClusterBusPushOptions options_;
  ClusterBusPushStats stats_;
};

struct UVPP_API PushNodeInboxStats {
  std::uint64_t batches = 0;
  std::uint64_t frames = 0;
  std::uint64_t malformed = 0;
  std::uint64_t delivered = 0;
  std::uint64_t dropped = 0;
  std::uint64_t offline = 0;
  std::uint64_t rejected = 0;
  std::uint64_t dispatch_failures = 0;
};

/// 订阅本节点频道，把批次交给 `LocalPushDispatcher`：本地扇出与跨节点扇出走同一条投递路径，
/// 所以背压、丢弃、离线口径不会分叉。
class UVPP_API PushNodeInbox final : public std::enable_shared_from_this<PushNodeInbox> {
 public:
  static Result<std::shared_ptr<PushNodeInbox>> Create(std::shared_ptr<ClusterBus> bus,
                                                       std::string node_id,
                                                       LocalPushDispatcher* dispatcher);

  /// 幂等：重复 Start 只订阅一次。
  void Start();
  void Stop();

  std::string_view node_id() const noexcept { return node_id_; }
  bool attached() const noexcept { return attached_; }
  const PushNodeInboxStats& stats() const noexcept { return stats_; }

 private:
  PushNodeInbox(std::shared_ptr<ClusterBus> bus, std::string node_id,
                LocalPushDispatcher* dispatcher);

  static Task<void> OnPayload(std::shared_ptr<PushNodeInbox> self, std::string_view payload);

  std::shared_ptr<ClusterBus> bus_;
  std::string node_id_;
  LocalPushDispatcher* dispatcher_ = nullptr;
  bool attached_ = false;
  PushNodeInboxStats stats_;
};

}  // namespace signaling
}  // namespace uvpp
