// uvpp - 信令安全与限流护栏（任务书 v1.1 §13/§15；PLAN-SIGNALING §14 L8）。
//
// SPDX-License-Identifier: MIT
//
// 横切三件事，都是 §18.1 验收第 8/9 条的直接来源：
//
// 1. **三档限流**：连接档（单连接上行速率）、租户档（租户总速率）、服务端档（节点总速率）。
//    任一档不足即回 `Error{code = RATE_LIMITED(4001), retry_after_ms = …}`，`retry_after_ms`
//    由令牌桶缺口除以补充速率得出（向上取整，最小 1 ms），客户端按它退避后重试。三档按
//    「服务端 → 连接 → 租户」顺序扣减：前面被拒就不动后面的桶，避免级联扣减。
// 2. **nonce 防重放**：Register / 关键写请求的 nonce 在 ±5 min 窗口内只能出现一次；
//    重放回 `kReplay`，时间戳超窗回 `kExpired`，长度不合法回 `kInvalid`。
//    对应键 `sig:nonce:{hex}`（TTL 5 min，Redis 侧由部署层写）。
// 3. **日志脱敏与 `trace_id` 贯穿**：核心日志只允许出 `peer#<hash>`、`sess#<hash>`、包类型 /
//    字节数 / `trace_id`，**禁止 payload 明文**；`TraceIds` 负责生成 / 解析 / 格式化
//    `trace_id + span_id`（含 W3C `traceparent`），让一次请求在全链路上串得起来。
//
// `SignalingGuard` 把上面三件事 + `reliability.h` 的幂等/序号窗口组合成一条准入流水线，
// 给出「是否处理 / 回什么错误 / 是否要补拉或 resync」的单次判定，调用方只需接线。
//

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/signaling/reliability.h>
#include <uvpp/signaling/signaling_wire.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 三档限流
// ---------------------------------------------------------------------------

enum class GuardTier : std::uint8_t {
  kConnection = 1,
  kTenant = 2,
  kServer = 3,
};

const char* GuardTierName(GuardTier tier) noexcept;

struct UVPP_API TierRateLimit {
  /// 每秒补充的令牌数。
  double rate_per_second = 20.0;
  /// 桶容量（允许的瞬时突发）。
  double burst = 40.0;
};

struct UVPP_API ThreeTierRateLimitOptions {
  TierRateLimit connection{20.0, 40.0};
  TierRateLimit tenant{200.0, 400.0};
  TierRateLimit server{10000.0, 20000.0};
  /// 键表上限（防止被随机 key 撑爆内存），超出后淘汰最久未用的桶。
  std::size_t max_connection_keys = 65536;
  std::size_t max_tenant_keys = 4096;
};

struct UVPP_API RateDecision {
  bool allowed = true;
  /// 被拒时是哪一档拒的；允许时为最后扣减通过的档（`kServer`）。
  GuardTier tier = GuardTier::kServer;
  /// 建议重试间隔（毫秒，向上取整，最小 1）；允许时为 0。
  std::uint32_t retry_after_ms = 0;
  /// 被拒那一档的剩余令牌数。
  double remaining = 0.0;
  /// 直接可用的 wire 错误码：允许时 `kUnspecified`，被拒时 `kRateLimited`。
  wire::ErrorCode code = wire::ErrorCode::kUnspecified;

  bool limited() const noexcept { return !allowed; }
};

struct UVPP_API RateLimitStats {
  std::uint64_t allowed = 0;
  std::uint64_t limited_connection = 0;
  std::uint64_t limited_tenant = 0;
  std::uint64_t limited_server = 0;
  std::uint64_t evicted = 0;
};

/// 令牌桶三档限流器；时间由调用方传入（绝对毫秒）。
class UVPP_API ThreeTierRateLimiter {
 public:
  ThreeTierRateLimiter() = default;
  explicit ThreeTierRateLimiter(ThreeTierRateLimitOptions options);

  /// 一次完整的三档判定。空 key 表示该档不跟踪（例如服务端档没有 key）。
  RateDecision Allow(std::string_view connection_key, std::string_view tenant_key,
                     std::uint64_t now_ms);
  RateDecision AllowConnection(std::string_view connection_key, std::uint64_t now_ms);
  RateDecision AllowTenant(std::string_view tenant_key, std::uint64_t now_ms);
  RateDecision AllowServer(std::uint64_t now_ms);

  /// 桶满血复活（测试 / 配置热更）。
  void Reset();
  std::size_t connection_key_count() const noexcept { return connections_.size(); }
  std::size_t tenant_key_count() const noexcept { return tenants_.size(); }
  const ThreeTierRateLimitOptions& options() const noexcept { return options_; }
  const RateLimitStats& stats() const noexcept { return stats_; }

 private:
  struct Bucket {
    double tokens = 0.0;
    std::uint64_t last_ms = 0;
    std::uint64_t last_used_ms = 0;
  };
  struct Denial {
    bool limited = false;
    std::uint32_t retry_after_ms = 0;
    double remaining = 0.0;
  };

  static double Refill(const TierRateLimit& limit, Bucket* bucket, std::uint64_t now_ms);
  static Denial Consume(const TierRateLimit& limit, Bucket* bucket, std::uint64_t now_ms,
                        double cost);
  void EvictIfNeeded();

  ThreeTierRateLimitOptions options_{};
  Bucket server_{};
  std::map<std::string, Bucket, std::less<>> connections_;
  std::map<std::string, Bucket, std::less<>> tenants_;
  RateLimitStats stats_{};
};

// ---------------------------------------------------------------------------
// nonce 防重放（±5 min）
// ---------------------------------------------------------------------------

enum class NonceState : std::uint8_t {
  kFresh = 1,   ///< 首次出现，已登记。
  kReplay = 2,  ///< 窗口内重复。
  kExpired = 3, ///< 请求时间戳超出 ±window。
  kInvalid = 4, ///< 空 / 长度不在 [min_length, max_length]。
};

const char* NonceStateName(NonceState state) noexcept;

struct UVPP_API NonceDecision {
  NonceState state = NonceState::kInvalid;
  std::uint64_t expires_at_ms = 0;
  /// `kReplay` 时给出距原登记过期还有多久（便于回 `retry_after_ms`）。
  std::uint32_t retry_after_ms = 0;

  bool accepted() const noexcept { return state == NonceState::kFresh; }
  bool replay() const noexcept { return state == NonceState::kReplay; }
};

struct UVPP_API NonceGuardOptions {
  /// ±5 min：请求时间戳与本地时间的允许偏差，同时是 nonce 的记忆窗口。
  std::chrono::milliseconds window{5 * 60 * 1000};
  std::size_t max_entries = 65536;
  std::size_t min_length = 16;
  std::size_t max_length = 64;
};

struct UVPP_API NonceGuardStats {
  std::uint64_t fresh = 0;
  std::uint64_t replays = 0;
  std::uint64_t expired = 0;
  std::uint64_t invalid = 0;
  std::uint64_t purged = 0;
};

class UVPP_API NonceReplayGuard {
 public:
  NonceReplayGuard() = default;
  explicit NonceReplayGuard(NonceGuardOptions options);

  /// 只有本地时钟：登记 `now_ms + window` 过期。
  NonceDecision Check(std::string_view nonce, std::uint64_t now_ms);
  /// 带请求时间戳：`|request_time_ms - now_ms| > window` → `kExpired`，否则同 `Check()`。
  NonceDecision CheckAt(std::string_view nonce, std::uint64_t request_time_ms,
                        std::uint64_t now_ms);

  /// 清理过期项，返回条数。
  std::size_t PurgeExpired(std::uint64_t now_ms);
  void Reset();
  std::size_t size() const noexcept { return entries_.size(); }
  const NonceGuardOptions& options() const noexcept { return options_; }
  const NonceGuardStats& stats() const noexcept { return stats_; }

 private:
  NonceGuardOptions options_{};
  std::map<std::string, std::uint64_t, std::less<>> entries_;  // nonce -> expires_at_ms
  NonceGuardStats stats_{};
};

// ---------------------------------------------------------------------------
// trace_id 贯穿
// ---------------------------------------------------------------------------

struct UVPP_API TraceContext {
  std::string trace_id;  // 32 hex
  std::string span_id;   // 16 hex
  std::uint8_t flags = 1;  // W3C sampled 位

  bool empty() const noexcept { return trace_id.empty(); }
};

/// 生成 / 解析 / 格式化 trace 上下文。
class UVPP_API TraceIds {
 public:
  /// 由种子生成确定性 `trace_id`/`span_id`（测试与本地链路用）。
  static TraceContext New(std::uint64_t seed);
  /// 接受三种输入：`<trace>/<span>`、`<trace>,<span>`、
  /// W3C `traceparent`（`00-<32hex>-<16hex>-<2hex>`）；非法返回 `std::nullopt`。
  static std::optional<TraceContext> Parse(std::string_view text);
  /// `trace_id=<32hex>,span_id=<16hex>`；空上下文返回空串。
  static std::string Format(const TraceContext& trace);
  /// W3C `traceparent` 形式。
  static std::string ToTraceparent(const TraceContext& trace);
  /// 只补缺：`trace` 为空时用 `fallback` 填，`span_id` 为空时由它派生一个。
  static TraceContext Ensure(const TraceContext& trace, const TraceContext& fallback);
};

// ---------------------------------------------------------------------------
// 日志脱敏
// ---------------------------------------------------------------------------

/// 核心日志脱敏器：`peer_id` / `session_id` 走加盐哈希，包只出类型/字节数/租户/trace，
/// **不出 payload 明文**。
class UVPP_API LogRedactor {
 public:
  LogRedactor() = default;
  explicit LogRedactor(std::string salt);

  /// `peer#<16 hex>`；空串返回 `peer#-`。
  std::string Peer(std::string_view peer_id) const;
  /// `sess#<16 hex>`。
  std::string Session(std::string_view session_id) const;
  /// `type=TenantMessage tenant=t1 bytes=42 trace_id=…,span_id=…`（不含 payload）。
  std::string PacketSummary(const wire::Packet& packet) const;
  std::string TenantPacketSummary(const wire::TenantPacket& packet) const;

  const std::string& salt() const noexcept { return salt_; }

 private:
  std::string Hash(std::string_view value) const;
  std::string salt_;
};

// ---------------------------------------------------------------------------
// 组合准入流水线
// ---------------------------------------------------------------------------

struct UVPP_API GuardOptions {
  ThreeTierRateLimitOptions rate_limit{};
  NonceGuardOptions nonce{};
  IdempotencyOptions idempotency{};
  SeqWindowOptions seq{};
  std::string redaction_salt;
};

/// 连接面准入结果（Register / 关键写）：限流 + nonce。
struct UVPP_API GuardAdmission {
  bool allowed = false;
  /// 被拒时可直接回的 wire 错误（`kRateLimited` 带 `retry_after_ms`）。
  wire::Error error;
  RateDecision rate;
  NonceDecision nonce_decision;

  bool rate_limited() const noexcept { return !rate.allowed; }
  bool nonce_replayed() const noexcept {
    return nonce_decision.state == NonceState::kReplay ||
           nonce_decision.state == NonceState::kExpired ||
           nonce_decision.state == NonceState::kInvalid;
  }
};

/// 上行租户包判定：幂等 + 序号窗口。
struct UVPP_API TenantGuardOutcome {
  /// true 才执行业务；false 时按下面的原因回 ACK / 触发补拉 / 要求 resync。
  bool process = false;
  IdempotencyDecision idempotency;
  SeqAdvance seq;
  /// `false` 且 `idempotency.duplicate()` 时可直接回放 `idempotency.result`。
  bool duplicate = false;
  bool gap = false;
  bool resync_required = false;

  wire::Error error;  // gap/resync 时由上层决定是回 ACK 还是 Error
};

class UVPP_API SignalingGuard {
 public:
  SignalingGuard() : SignalingGuard(GuardOptions{}) {}
  explicit SignalingGuard(GuardOptions options);

  /// 连接建立 / 每帧上行前的三档限流。
  RateDecision AdmitConnection(std::string_view connection_key, std::string_view tenant_key,
                               std::uint64_t now_ms);
  /// Register：限流通过后再校验 nonce（顺序固定，避免被重放打满桶）。
  GuardAdmission AdmitRegister(std::string_view connection_key, std::string_view tenant_key,
                               std::string_view nonce, std::uint64_t request_time_ms,
                               std::uint64_t now_ms);

  /// 上行租户包：先幂等、再序号；幂等命中/缺口/resync 都不执行业务。
  TenantGuardOutcome OnTenantPacket(std::string_view scope, const wire::TenantPacket& packet,
                                    std::uint64_t now_ms);
  /// 只跑序号窗口这一段（幂等层交给别的实现时用）。
  ///
  /// 与 `OnTenantPacket` 的序号段语义完全一致，但**不**动幂等键：调用方拿到
  /// `!process` 的结果后自己决定 `Abort` 还是保留。同步路径的 `OnTenantPacket`
  /// 也是走这个函数，两边的 gap/resync/duplicate 判定因此不会漂移。
  TenantGuardOutcome ObserveTenantSeq(std::string_view scope, std::uint64_t tenant_seq,
                                      std::uint64_t now_ms);
  /// 业务成功后的收尾：落幂等结果。
  void CompleteTenantPacket(std::string_view client_msg_id, std::string result,
                            std::uint64_t now_ms);
  /// 业务失败且可安全重试：释放占位。
  void FailTenantPacket(std::string_view client_msg_id);

  /// 客户端 resync 完成后重置序号窗口。
  void ResyncScope(std::string_view scope, std::uint64_t next_seq);
  bool RequiresResync(std::string_view scope) const;

  ThreeTierRateLimiter& rate_limiter() noexcept { return limiter_; }
  NonceReplayGuard& nonce_guard() noexcept { return nonce_; }
  IdempotencyStore& idempotency() noexcept { return *idempotency_; }
  SeqWindow& seq_window() noexcept { return seq_; }
  const LogRedactor& redactor() const noexcept { return redactor_; }

 private:
  ThreeTierRateLimiter limiter_;
  NonceReplayGuard nonce_;
  std::unique_ptr<IdempotencyStore> idempotency_;
  SeqWindow seq_;
  LogRedactor redactor_;
};

}  // namespace signaling
}  // namespace uvpp
