// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/buffer.h>
#include <uvpp/core/clock.h>
#include <uvpp/core/export.h>
#include <uvpp/resilience/rate_limit.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <array>
#include <deque>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {

namespace throttle {

// ---------------------------------------------------------------------------
// 为什么"限速"和"优先级"必须是同一个对象
// ---------------------------------------------------------------------------
//
// 分成两个模块（一个令牌桶 + 一个优先级队列）看起来更干净，但那样每一层都要自己
// 决定"现在该轮到谁"，于是出现两种典型的坏结果：
//
//   * 令牌桶先按字节扣，优先级队列随后重排——高优流量被一个已经花掉的额度挡住，
//     "抢占"只是个空话；
//   * 优先级队列先排，令牌桶后扣——后台预取排进了队首，把实时分片的额度吃光。
//
// 所以这里只有**一个** `Limiter`：它同时持有每一档的额度、以及"谁能借谁的"。合并
// 之后才有那条关键的性质：**高优可以借用低优的闲置额度，低优永远借不到高优的**。
// 这条单向性就是"预取不给实时流量添堵"的全部内容，它无法用两个独立模块表达。
//
// 时间一律由调用方注入（`MonotonicNanos()`），与 `TokenBucket` 同一套约定：测试
// 用假时钟驱动，一个 tick 里整形 N 条流读一次时钟，各档预算在同一时刻是自洽的。

/// 三档。数字有意义：越小越优先，也用于"只能向更大的数字借"。
enum class Priority : std::uint8_t {
  kHigh = 0,        ///< 实时分片、信令、控制帧
  kNormal = 1,      ///< 普通业务流
  kBackground = 2,  ///< 预取、回源补块、日志
};

constexpr std::size_t kPriorities = 3;

inline constexpr std::size_t PriorityIndex(Priority priority) noexcept {
  return static_cast<std::size_t>(priority);
}

struct UVPP_API Options {
  /// 整个组的总速率（字节/秒）。组内所有档共享这一个预算。
  double rate_per_second = 1024.0 * 1024.0;
  /// 总突发深度（字节）。0 = 自动取 100ms 的额度（下限 64 KiB）。
  double burst = 0.0;
  /// 每一档的最小保证份额，按档求和必须 ≤ 1。剩下的部分不预留给谁——谁先来谁用。
  std::array<double, kPriorities> share{0.70, 0.25, 0.05};
  /// 后台档能否借用（默认不能）。打开它等于放弃"预取不添堵"，只有纯后台链路才该开。
  bool background_borrows = false;
};

struct UVPP_API Stats {
  std::array<std::uint64_t, kPriorities> served{};  ///< 各档实际放行的字节
  std::uint64_t waits = 0;                          ///< 因额度不足挂起的次数
  std::uint64_t waited_ns = 0;                      ///< 累计挂起时长
  std::uint64_t borrows = 0;                        ///< 从低优借到的字节
  std::uint64_t refunds = 0;                        ///< 取消时退回的字节
};

/// 一个组共用的整形器：每档一个 `TokenBucket`，加上单向借用规则。
///
/// 值类型、线程受限（和 `TokenBucket` 一样）。要被多条流共享时，把同一个
/// `std::shared_ptr<Limiter>` 交给多个 `RateLimitedStream`——**不要在多个 loop 之间
/// 共享**，那需要一把锁，而整形路径上的一把锁比多给 5% 带宽贵得多。
class UVPP_API Limiter {
 public:
  /// 非法参数（速率/突发 ≤ 0、份额越界、份额之和 > 1）返回 `UV_EINVAL`。
  static Result<Limiter> Create(Options options, std::uint64_t now_nanos = MonotonicNanos());

  /// 现在最多能放行多少字节（会**扣掉**放行的额度）。`want` 通常是一整条消息、
  /// 一个分片；返回小于 `want` 表示"只凑到这么多，剩下的等"。
  std::size_t TryTake(Priority priority, std::size_t want,
                      std::uint64_t now_nanos = MonotonicNanos());

  /// 还要等多久才可能凑够 `want`（会按可达上限夹取，所以永远不会返回"无限"，
  /// 除非该档的速率为 0）。0 = 现在就能走。
  std::uint64_t NanosUntil(Priority priority, std::size_t want,
                           std::uint64_t now_nanos = MonotonicNanos()) const;

  /// 把已扣掉的额度还回去。**取消路径必须调用**：否则一次取消会白白吃掉一个
  /// 突发额度，而取消在弱网里是常态。
  void Refund(Priority priority, std::size_t bytes, std::uint64_t now_nanos = MonotonicNanos());

  /// 记录一次"因额度不足而挂起"（`RateLimitedStream` 用它填统计）。
  void NoteWait(std::uint64_t nanos);

  /// 该档能一次性拿到的最多字节（自己的桶容量 + 可借用的低优桶容量）。
  std::size_t reachable_capacity(Priority priority) const noexcept;

  const Options& options() const noexcept { return options_; }
  const Stats& stats() const noexcept { return stats_; }
  Stats TakeStats() noexcept;  ///< 读走并清零（监控采样用）
  double rate_per_second() const noexcept { return options_.rate_per_second; }

 private:
  Limiter(Options options, std::uint64_t now_nanos);

  bool MayBorrowFrom(Priority from, Priority to) const noexcept;
  double ReachableRate(Priority priority) const noexcept;

  Options options_;
  /// `mutable`：`Available()` 会顺手补账，而"还要等多久"是查询，不该把整形器变成
  /// 非 const——那会逼着调用方到处拿非 const 引用。
  mutable std::array<TokenBucket, kPriorities> buckets_;
  Stats stats_;
};

// ---------------------------------------------------------------------------
// 流装饰器：把额度检查放在写之前，用挂起表达背压
// ---------------------------------------------------------------------------

/// 一个在写路径上等待额度的 `Stream`。
///
/// 它和 `filter::StreamFilter` 是同一个套路（转发一切、只接管写），但**不能**写成
/// 一个 `StreamFilter`：那层的 `Encode` 是同步的，而"等额度"必须挂起。用 `SleepFor`
/// 挂起而不是自旋，意味着整形不占 CPU，也不阻塞 loop 上别的连接——背压由协程栈
/// 表达，而不是由队列长度表达。
///
/// 语义上的三个决定：
///
///  * **先付后写。** 一整次 `WriteV` 会先凑够它需要的全部额度再交给内核，所以
///    "写出去一半、然后卡住"不会发生；代价是一次大写的延迟等于它的传输时间
///    （这正是限速的定义，不是缺陷）。
///  * **取消立刻生效，且退额度。** 挂起期间 `CancelToken` 被触发 → `UV_ECANCELED`，
///    已扣的额度原样退回，对端一个字节都收不到。
///  * **等待精度 1ms。** `SleepFor` 的粒度是毫秒；要求更细的整形应该由更高层的
///    调度器（`p2p::Socket` 的发送队列）按 tick 驱动。
class UVPP_API RateLimitedStream final : public Stream {
 public:
  /// 共享一个组的预算。
  static Result<std::shared_ptr<RateLimitedStream>> Create(std::shared_ptr<Stream> inner,
                                                          std::shared_ptr<Limiter> limiter);
  /// 这条流自己一个预算（单流限速）。
  static Result<std::shared_ptr<RateLimitedStream>> Create(std::shared_ptr<Stream> inner,
                                                          Options options);

  std::shared_ptr<Stream> inner() const noexcept { return inner_; }
  Limiter& limiter() noexcept { return *limiter_; }
  const Limiter& limiter() const noexcept { return *limiter_; }

  /// 切换本条流的档位（PCDN 里一个块从"预取"变成"用户正在等"时就这么切）。
  void SetPriority(Priority priority) noexcept { priority_ = priority; }
  Priority priority() const noexcept { return priority_; }

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;
  Endpoint local_endpoint() const override;
  Endpoint peer_endpoint() const override;

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;

  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override;
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

 private:
  RateLimitedStream(std::shared_ptr<Stream> inner, std::shared_ptr<Limiter> limiter);

  /// 凑够 |bytes| 的额度；失败时把已扣的退回去。
  Task<Result<void>> Reserve(std::size_t bytes, CancelToken token);

  std::shared_ptr<Stream> inner_;
  std::shared_ptr<Limiter> limiter_;
  Priority priority_ = Priority::kNormal;
};

// ---------------------------------------------------------------------------
// WeightedQueue: 片级加权发送队列 + 可选发送 pacing
// ---------------------------------------------------------------------------
//
// 与 `Limiter`（按流限速）互补：`Limiter` 决定一条流平均能拿多少字节，这里决定
// 同一个发送口上**多档之间谁先出队**。用 WFQ（虚拟完成时间）而不是固定优先级：
// 每片按 `bytes / weight[priority]` 累计虚拟时间，每次弹最小完成时间的队首。
// 权重 4:1 时高优吞吐约 4 倍；低优只会在自己那一片的完成时间轮到后出队，**不会
// 被饿死**，也不需要靠"每隔 N 片插队一片"的硬编码保底。
//
// pacing 可选：配置 `pacing_rate_per_second > 0` 后，`TryPop` 需要从令牌桶扣出
// 整片字节数才放行，否则返回 false 且队列不变；调用方用 `NanosUntilNext()` 得到
// 下一次可发送的等待时间（或直接轮询 TryPop）。不配 pacing 时 TryPop 总是立即可弹。
struct UVPP_API WeightedQueueOptions {
  /// 各档权重（kHigh/kNormal/kBackground），必须全部 > 0（否则低优会被饿死）。
  std::array<double, kPriorities> weights{4.0, 1.0, 1.0};
  /// 单档在 1:1 权重下的名义片字节数，仅用于计算默认 burst 与文档参考。
  std::size_t quantum_bytes = 1200;
  /// 队列中待发送字节上限（含所有档）；超过时 Push 返回 `UV_ENOBUFS` 并计数。
  std::size_t max_queued_bytes = 4 * 1024 * 1024;
  /// 发送 pacing 速率（字节/秒）；0 = 关闭 pacing。
  double pacing_rate_per_second = 0.0;
  /// pacing 令牌桶容量（字节）；<= 0 时取 `max(rate * 0.01, 1.0)`。
  double pacing_burst = 0.0;
};

struct UVPP_API WeightedQueueStats {
  std::array<std::uint64_t, kPriorities> dequeued_slices{};
  std::array<std::uint64_t, kPriorities> dequeued_bytes{};
  std::uint64_t enqueued_slices = 0;
  std::uint64_t queue_cap_rejections = 0;
  std::uint64_t pacing_waits = 0;
  std::size_t queued_slices = 0;
  std::size_t queued_bytes = 0;
};

class UVPP_API WeightedQueue {
 public:
  /// 校验选项并创建队列；非法权重/零上限/负 pacing 速率返回 `UV_EINVAL`。
  static Result<WeightedQueue> Create(WeightedQueueOptions options = {});

  WeightedQueue(WeightedQueue&&) noexcept = default;
  WeightedQueue& operator=(WeightedQueue&&) noexcept = default;
  WeightedQueue(const WeightedQueue&) = delete;
  WeightedQueue& operator=(const WeightedQueue&) = delete;

  /// 入队一片（`BufferChain` 只复制 shared_ptr 段视图，不复制载荷）。
  /// 空片忽略并返回成功；超过 `max_queued_bytes` 返回 `UV_ENOBUFS`。
  Result<void> Push(Priority priority, BufferChain slice);

  /// 非阻塞弹出一片。队列空、或启用 pacing 但额度不足时返回 false，
  /// 后者 `*out` 不变且 `pacing_waits` 加一。
  bool TryPop(BufferChain* out, std::uint64_t now_nanos = MonotonicNanos());

  /// 距下一片可以发送还需等待的纳秒数；队列空或未启用 pacing 返回 0。
  std::uint64_t NanosUntilNext(std::uint64_t now_nanos = MonotonicNanos());

  bool Empty() const noexcept { return queued_slices_ == 0; }
  std::size_t QueuedSlices() const noexcept { return queued_slices_; }
  std::size_t QueuedBytes() const noexcept { return queued_bytes_; }
  const WeightedQueueOptions& options() const noexcept { return options_; }
  const WeightedQueueStats& stats() const noexcept { return stats_; }
  WeightedQueueStats TakeStats() noexcept;

 private:
  struct Entry {
    BufferChain chain;
    double finish = 0.0;
  };

  WeightedQueue() = default;
  std::optional<std::size_t> NextPriority() const noexcept;

  WeightedQueueOptions options_;
  std::array<std::deque<Entry>, kPriorities> queues_;
  std::array<double, kPriorities> vtime_{0.0, 0.0, 0.0};
  double virtual_now_ = 0.0;
  std::optional<TokenBucket> pace_;
  WeightedQueueStats stats_;
  std::size_t queued_slices_ = 0;
  std::size_t queued_bytes_ = 0;
};

}  // namespace throttle
}  // namespace uvpp
