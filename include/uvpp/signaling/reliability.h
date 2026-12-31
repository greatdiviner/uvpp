// uvpp - 信令可靠性：上行幂等与序号窗口（任务书 v1.1 §12/§13；PLAN-SIGNALING §14 L8）。
//
// SPDX-License-Identifier: MIT
//
// L6 的 `PushAckLedger` 解决的是「下行 PushDeliver 的重投与去重」，本层解决**上行**的两件事：
//
// 1. `sig:processed:{client_msg_id}`（24 h）：同一条租户消息被重复投递（客户端重试、
//    网关重放、Access 与 Signaling 之间的重发）时只生效一次，重复请求回放上一次已提交
//    的结果，而不是重新执行业务逻辑。`Begin()` 占位、`Commit()` 落结果、`Abort()` 释放；
//    占位超过 `in_flight_ttl` 视为已放弃，下次 `Begin()` 重新占位。
// 2. `last_seq` 缺口判定：每个作用域（tenant/peer/room）维护「期望的下一个序号」与最近
//    `window_frames` 条的已收集合：
//      * `seq == expected`           → `kInOrder`，推进窗口；
//      * `seq` 在已收集合里           → `kDuplicate`（不重复生效）；
//      * `expected < seq <= expected+window` → `kGap`，返回缺失区间给上层补拉；
//      * `seq` 早于窗口下沿           → `kResyncRequired`（已超出可补拉范围，客户端必须
//        全量 resync，对应任务书 §18.1 第 6 条「窗口外 `resync_required`」）。
//
// 一条 `kResyncRequired` 之后该作用域**持续**返回 `kResyncRequired`，直到显式
// `ResetScope()`（客户端完成 resync 后调用）才恢复接收——避免「跳号一次之后又静默接续」
// 造成的永久空洞。
//
// 存储：本层只给内存参考实现（OFF 构型可测）；Redis 侧键名由 `ReliabilityKeys` 统一生成，
// `sig:processed:*` TTL 24 h、`sig:nonce:*` TTL 5 min（后者在 guard.h）由部署层写。
//
// 线程模型：纯数据 + `std::map`，无锁；调用方按连接/会话串行化（Access 每个连接一条
// 事件队列，天然串行）。
//

#pragma once

#include <uvpp/core/export.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 键名与默认参数
// ---------------------------------------------------------------------------

/// `sig:processed:{client_msg_id}` / `sig:nonce:{hex}` 的键名生成（与 §14.4 一致）。
struct UVPP_API ReliabilityKeys {
  std::string prefix = "sig";

  std::string Processed(std::string_view client_msg_id) const;
  std::string Nonce(std::string_view nonce_hex) const;
};

/// 24 h：重复 `client_msg_id` 在这个窗口内只生效一次。
inline constexpr std::chrono::seconds kProcessedDefaultTtl{24 * 60 * 60};
/// 占位超过这个时间仍未 `Commit()`/`Abort()`，视为原请求已放弃。
inline constexpr std::chrono::milliseconds kProcessedDefaultInFlightTtl{30 * 1000};
inline constexpr std::size_t kProcessedDefaultMaxEntries = 65536;
/// 序号窗口默认 1024 帧，作用域空闲 5 min 后回收。
inline constexpr std::uint64_t kSeqWindowDefaultFrames = 1024;
inline constexpr std::chrono::milliseconds kSeqWindowDefaultTtl{5 * 60 * 1000};

// ---------------------------------------------------------------------------
// 上行幂等
// ---------------------------------------------------------------------------

enum class IdempotencyState : std::uint8_t {
  kNew = 1,       ///< 首次出现，调用方应执行业务并 `Commit()`。
  kDuplicate = 2, ///< 已提交过，`result` 是上次的结果，**不要**重复执行。
  kInFlight = 3,  ///< 另一个请求正在处理中，稍后用同一 `client_msg_id` 重试。
};

const char* IdempotencyStateName(IdempotencyState state) noexcept;

struct UVPP_API IdempotencyDecision {
  IdempotencyState state = IdempotencyState::kNew;
  /// `kDuplicate` 时为上次 `Commit()` 的结果；其它状态为空。
  std::string result;
  /// 过期时间（绝对毫秒，调用方时钟）；0 表示未知。
  std::uint64_t expires_at_ms = 0;
  /// `kInFlight` 时的建议重试间隔。
  std::uint32_t retry_after_ms = 0;

  bool should_process() const noexcept { return state == IdempotencyState::kNew; }
  bool duplicate() const noexcept { return state == IdempotencyState::kDuplicate; }
  bool in_flight() const noexcept { return state == IdempotencyState::kInFlight; }
};

struct UVPP_API IdempotencyOptions {
  std::chrono::milliseconds ttl{kProcessedDefaultTtl};
  std::chrono::milliseconds in_flight_ttl{kProcessedDefaultInFlightTtl};
  std::size_t max_entries = kProcessedDefaultMaxEntries;
};

struct UVPP_API IdempotencyStats {
  std::uint64_t begun = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t in_flight = 0;
  std::uint64_t committed = 0;
  std::uint64_t aborted = 0;
  std::uint64_t expired = 0;
  std::uint64_t evicted = 0;
};

/// 上游幂等存储。时间一律由调用方传入（绝对毫秒），便于测试与统一时钟。
class UVPP_API IdempotencyStore {
 public:
  virtual ~IdempotencyStore() = default;

  /// 占位：`kNew` 时插入占位（`in_flight_ttl` 内有效），`kDuplicate` 回放结果，
  /// `kInFlight` 表示并发的另一个请求还在处理。
  virtual IdempotencyDecision Begin(std::string_view client_msg_id,
                                    std::uint64_t now_ms) = 0;
  /// 落结果并转成「已完成」（TTL 从此刻重新计 24 h）。
  virtual void Commit(std::string_view client_msg_id, std::string result,
                      std::uint64_t now_ms) = 0;
  /// 放弃占位（业务失败、可安全重试）。
  virtual void Abort(std::string_view client_msg_id) = 0;

  virtual bool Lookup(std::string_view client_msg_id, IdempotencyDecision* out) const = 0;
  /// 清理过期项，返回清理条数。
  virtual std::size_t PurgeExpired(std::uint64_t now_ms) = 0;
  virtual std::size_t size() const noexcept = 0;
};

/// 进程内参考实现：单 map，按 `max_entries` 淘汰最早过期项。
class UVPP_API MemoryIdempotencyStore final : public IdempotencyStore {
 public:
  MemoryIdempotencyStore() = default;
  explicit MemoryIdempotencyStore(IdempotencyOptions options);

  IdempotencyDecision Begin(std::string_view client_msg_id, std::uint64_t now_ms) override;
  void Commit(std::string_view client_msg_id, std::string result,
              std::uint64_t now_ms) override;
  void Abort(std::string_view client_msg_id) override;
  bool Lookup(std::string_view client_msg_id, IdempotencyDecision* out) const override;
  std::size_t PurgeExpired(std::uint64_t now_ms) override;
  std::size_t size() const noexcept override;

  const IdempotencyOptions& options() const noexcept { return options_; }
  const IdempotencyStats& stats() const noexcept { return stats_; }
  void Clear();

 private:
  struct Entry {
    bool committed = false;
    std::string result;
    std::uint64_t expires_at_ms = 0;
  };

  void EvictIfNeeded();

  IdempotencyOptions options_{};
  std::map<std::string, Entry, std::less<>> entries_;
  IdempotencyStats stats_{};
};

// ---------------------------------------------------------------------------
// 序号窗口 / 缺口判定
// ---------------------------------------------------------------------------

enum class SeqEvent : std::uint8_t {
  kInOrder = 1,        ///< 正好是期望的序号，已生效。
  kDuplicate = 2,      ///< 窗口内重复，忽略。
  kGap = 3,            ///< 超前，窗口内缺帧，调用方按 `missing_from/count` 补拉。
  kResyncRequired = 4, ///< 早于窗口下沿或作用域已处于 resync 状态，必须全量 resync。
  kInvalid = 5,        ///< `seq == 0` 等非法值。
};

const char* SeqEventName(SeqEvent event) noexcept;

struct UVPP_API SeqAdvance {
  SeqEvent event = SeqEvent::kInOrder;
  /// 本次 `Observe()` 是否被窗口接受（只有 `kInOrder` 为 true）。
  bool accepted = false;
  std::uint64_t seq = 0;
  /// 处理前的 `last_delivered` / 处理后的期望序号（`kInOrder` 时已推进）。
  std::uint64_t last_delivered = 0;
  std::uint64_t expected = 0;
  /// `kGap` 时的缺失区间：`[missing_from, missing_from + missing_count)`。
  std::uint64_t missing_from = 0;
  std::uint64_t missing_count = 0;
  /// 该作用域是否要求 resync（一旦置位，后续所有 `Observe()` 都返回它）。
  bool resync_required = false;
};

struct UVPP_API SeqWindowOptions {
  /// 可补拉的最大窗口（同时是重复判定的去重集合长度）。
  std::uint64_t window_frames = kSeqWindowDefaultFrames;
  /// 作用域空闲回收时间。
  std::chrono::milliseconds ttl{kSeqWindowDefaultTtl};
  /// 首次 `Observe()` 时期望的序号（默认 1，与租户 `tenant_seq` 起点一致）。
  std::uint64_t first_seq = 1;
};

struct UVPP_API SeqScopeStats {
  std::uint64_t received = 0;
  std::uint64_t in_order = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t gaps = 0;
  std::uint64_t resync_required = 0;
  std::uint64_t last_delivered = 0;
};

/// 每个作用域一个窗口；`scope` 由调用方给定（例如 `tenant_id + "/" + peer_id`）。
class UVPP_API SeqWindow {
 public:
  SeqWindow() = default;
  explicit SeqWindow(SeqWindowOptions options);

  /// 记录一次收到的序号并返回判定；`now_ms` 用于窗口 TTL 回收。
  SeqAdvance Observe(std::string_view scope, std::uint64_t seq, std::uint64_t now_ms);
  /// 最近一次成功交付的序号；未知作用域返回 false。
  bool LastDelivered(std::string_view scope, std::uint64_t* out) const;
  bool RequiresResync(std::string_view scope) const;
  bool Stats(std::string_view scope, SeqScopeStats* out) const;

  /// 客户端完成 resync 后重置该作用域（清空 resync 标志、把期望序号设为 `next_seq`）。
  void ResetScope(std::string_view scope, std::uint64_t next_seq);
  /// 删除该作用域（连接关停、房间解散）。
  bool RemoveScope(std::string_view scope);
  void Clear();
  std::size_t scope_count() const noexcept { return scopes_.size(); }

  const SeqWindowOptions& options() const noexcept { return options_; }

 private:
  struct Scope {
    std::uint64_t expected = 0;
    std::uint64_t last_delivered = 0;
    bool resync = false;
    std::deque<std::uint64_t> recent;  // 窗口内已成功交付的序号（升序）
    std::uint64_t last_touch_ms = 0;
    SeqScopeStats stats{};
  };

  void PurgeExpired(std::uint64_t now_ms);
  std::uint64_t Floor(const Scope& scope) const;

  SeqWindowOptions options_{};
  std::map<std::string, Scope, std::less<>> scopes_;
};

}  // namespace signaling
}  // namespace uvpp
