// uvpp - NAT discovery options, result cache, reporting and candidate policy.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/p2p/ip_capability.h>

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
#include <uvpp/p2p/p2p_negotiate.h>
#include <uvpp/p2p/port_mapper.h>
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace uvpp::p2p {

/// Knobs for Socket::DiscoverNatProfile().  Defaults follow the RFC 5780
/// single-node profile: 400 ms per probe, one retry, 1500 ms total budget,
/// and an early exit when P0 proves the socket's own address is its mapping.
struct NatProbeOptions {
  std::chrono::milliseconds per_probe_timeout{400};
  /// Per probe attempt count (1 = no retry, 2 = one retry).
  int attempts = 2;
  std::chrono::milliseconds total_budget{1500};
  bool early_stop_open = true;
  /// Optional additional STUN server primary endpoints for mode B (multi-node
  /// mapping-only measurement when the primary server has no alternates).
  std::vector<Endpoint> alternative_nodes;
};

// ---------------------------------------------------------------------------
// NAT profile cache and re-probe triggers (PLAN-IP-NAT-DISCOVERY §9.1/§13)
// ---------------------------------------------------------------------------

/// Default result TTL aligned with the STUN CACHE-TIMEOUT attribute (600 s).
inline constexpr std::uint64_t kNatProfileCacheTtlNs = 600ULL * 1'000'000'000ULL;
/// Consecutive P2P failures are counted inside this uptime window.
inline constexpr std::uint64_t kNatReprobeFailureWindowNs = 60ULL * 1'000'000'000ULL;
/// Three consecutive failures inside the window request a fresh probe.
inline constexpr std::uint32_t kNatReprobeFailureThreshold = 3;

/// Why a fresh NAT probe should run.  All times are from `clock::uptime_ns()`
/// (the network does not exist while the device sleeps, so cache age freezes
/// with uptime rather than advancing on the continuous clock).
enum class nat_reprobe_reason : std::uint8_t {
  kNone = 0,
  kNoCache,
  kExpired,
  kNetworkChanged,
  kConsecutiveFailures,
};

UVPP_API const char* Name(nat_reprobe_reason reason) noexcept;

struct nat_cache_options {
  std::uint64_t ttl_ns = kNatProfileCacheTtlNs;
  std::uint64_t failure_window_ns = kNatReprobeFailureWindowNs;
  std::uint32_t failure_threshold = kNatReprobeFailureThreshold;
};

/// Thread-safe per-family cache for nat_profile plus failure-driven re-probe
/// accounting.  Callers pass an explicit `now_ns` sampled from
/// `clock::uptime_ns()` so the logic is deterministic in unit tests.
class UVPP_API NatProfileCache {
 public:
  explicit NatProfileCache(nat_cache_options options = {});
  NatProfileCache(const NatProfileCache&) = delete;
  NatProfileCache& operator=(const NatProfileCache&) = delete;

  /// Store a completed profile (including degraded/udp_blocked results).  A
  /// completed probe clears the consecutive-failure trigger.
  void Store(const nat_profile& profile, std::uint64_t now_ns);
  /// Fresh profile for the family, or nullopt when missing/expired/invalidated.
  std::optional<nat_profile> Lookup(bool ipv6, std::uint64_t now_ns) const;
  /// Invalidate both families immediately (network change / route change).
  /// A subsequent probe result for a family restores only that family.
  void InvalidateOnNetworkChange(std::uint64_t now_ns);
  /// Record one P2P connect outcome.  Consecutive failures are grouped into
  /// windows starting at the first failure; success resets the streak.
  void RecordConnectResult(bool success, std::uint64_t now_ns);
  /// Active consecutive failure count at |now_ns| (0 after success/window expiry).
  std::uint32_t consecutive_failures(std::uint64_t now_ns) const;
  /// 把 `RecordConnectResult` 绑成回调，供 `port_mapper_options::on_connect_result`
  /// 使用，让端口映射失败/丢失直接计入本缓存的连续失败计数（不新增第二套账）。
  /// 返回值持有 `this`，缓存必须先于回调的使用者存活。
  std::function<void(bool, std::uint64_t)> connect_result_sink();
  /// Reason a caller should re-probe this family; kNone means cache is fresh.
  nat_reprobe_reason ReprobeReason(bool ipv6, std::uint64_t now_ns) const;
  bool NeedsReprobe(bool ipv6, std::uint64_t now_ns) const;
  std::uint64_t network_generation() const;
  std::uint64_t last_invalidation_ns() const;
  const nat_cache_options& options() const noexcept { return options_; }

 private:
  struct Slot {
    std::optional<nat_profile> profile;
    std::uint64_t stored_at_ns = 0;
    bool invalidated = false;
  };
  bool FailureTriggerActiveLocked(std::uint64_t now_ns) const;
  void ResetFailuresLocked();

  mutable std::mutex mutex_;
  nat_cache_options options_;
  Slot v4_;
  Slot v6_;
  std::uint64_t generation_ = 0;
  std::uint64_t last_invalidation_ns_ = 0;
  std::uint32_t consecutive_failures_ = 0;
  std::uint64_t failure_window_start_ns_ = 0;
  std::uint64_t last_failure_ns_ = 0;
};

// ---------------------------------------------------------------------------
// Scheduling / diagnostics report (§10.2)
// ---------------------------------------------------------------------------

struct nat_discovery_report {
  int family = 0;
  bool dual_stack = false;
  nat_label label = nat_label::kUnknown;
  stun::Mapping mapping = stun::Mapping::kUnknown;
  stun::Filtering filtering = stun::Filtering::kUnknown;
  stun::Behavior behavior;
  failure_attribution failure = failure_attribution::kNone;
  probe_mode mode = probe_mode::kUnknown;
  bool mapped_equals_local = false;
  bool udp_blocked = false;
  bool invalid = false;
  std::uint32_t rtt_ms = 0;
  ipv6_address_class v6_class = ipv6_address_class::kNone;
  bool nat64_env = false;
  bool v6_only_network = false;
  bool metered = false;
  bool metered_known = false;
  std::uint64_t generated_at_ns = 0;
};

/// Build the structured report consumed by the scheduler/diagnostics layer:
/// both raw axes, derived label, failure attribution and local capability.
UVPP_API nat_discovery_report BuildNatReport(const nat_profile& profile,
                                             const local_ip_capability& local,
                                             bool dual_stack = false);

// ---------------------------------------------------------------------------
// Local NAT/address-family strategy and P2P candidate ranking (§10.1)
// ---------------------------------------------------------------------------

struct nat_family_strategy {
  bool usable = false;
  bool direct_public = false;
  bool hole_punching = false;
  bool symmetric = false;
  bool demoted = false;  ///< nat66 / unknown: still usable, lower priority
  bool udp_blocked = false;
  std::uint32_t priority = 0;
};

struct nat_link_strategy {
  nat_family_strategy ipv4;
  nat_family_strategy ipv6;
  bool prefer_ipv6 = false;
  /// IPv4 is symmetric/unusable and IPv6 is symmetric/unusable (or link-local /
  /// ULA only): keep a relay fallback ready instead of burning punch budget.
  bool relay_fallback = false;
};

/// Pure strategy from the optional per-family profiles and local capability.
UVPP_API nat_link_strategy EvaluateNatLinkStrategy(const std::optional<nat_profile>& v4,
                                                   const std::optional<nat_profile>& v6,
                                                   const local_ip_capability& local);

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

struct nat_candidate_apply_result {
  std::size_t kept = 0;
  std::size_t removed = 0;
};

/// Filter out candidates whose family is not usable (e.g. IPv6 link-local /
/// ULA / UDP blocked) and fold the family strategy into candidate priorities.
/// Existing per-candidate relative priority is preserved inside a family.
UVPP_API nat_candidate_apply_result ApplyNatPolicyToCandidates(
    const nat_link_strategy& strategy, std::vector<P2pCandidate>& candidates);

/// 端口映射候选的附加元信息（不改变现有 P2pCandidate 线格式）。
struct mapping_candidate_meta {
  nat::mapping_protocol protocol = nat::mapping_protocol::kUnknown;
  std::uint64_t expires_at_ns = 0;
  bool fixed_external_port = false;
};

/// 映射成功注入候选的默认优先级（数值越小越优先；高于 STUN 反射候选）。
inline constexpr std::uint32_t kDirectMappingCandidatePriority = 50;

/// 将活动 mapping_lease 转成 kDirectPublic 候选；无效/非 Active 返回 UV_EINVAL。
UVPP_API Result<P2pCandidate> BuildMappingCandidate(
    const nat::mapping_lease& lease, std::uint16_t id,
    std::uint32_t priority = kDirectMappingCandidatePriority);

/// 注入/更新映射候选：同一 id 覆盖；同 (family, port) 只保留优先级更高（数值更小）
/// 的候选，已有更优候选时返回 false 且不改动列表。
UVPP_API bool UpsertMappingCandidate(std::vector<P2pCandidate>& candidates,
                                     const nat::mapping_lease& lease, std::uint16_t id,
                                     mapping_candidate_meta* meta = nullptr);

/// IPv6 防火墙针孔（IGDv2 `AddPinhole`）租约的直连候选：针孔**没有外部端点**
/// （`mapping_lease::external_endpoint` 为空——网关不返回外部地址，放行的就是本机自己的
/// 全球 IPv6 + 内部端口），所以 `BuildMappingCandidate()` 对它必然 `UV_EINVAL`。
/// 这里改由调用方给出本机 IPv6 地址（`local_ipv6`，通常是 `request.internal_client`），
/// 候选端点 = `{local_ipv6, lease.mapping.internal_port}`。
///
/// 地址口径：只接受 `kGlobalUnicast` 与 `kUniqueLocal`（ULA 可打洞、优先级由调用方压）；
/// 回环 / `fe80::/10` 链路本地 / IPv4-mapped / 文档前缀（`2001:db8::/32` 是 `kOther`）/
/// IPv4 / 空 → `UV_EADDRNOTAVAIL`，不产出"看起来很公网其实不可达"的候选。
/// `lease` 非 Active、非针孔、`internal_port == 0` 或 `id == 0` → `UV_EINVAL`。
UVPP_API Result<P2pCandidate> BuildPinholeCandidate(
    const nat::mapping_lease& lease, const Endpoint& local_ipv6, std::uint16_t id,
    std::uint32_t priority = kDirectMappingCandidatePriority);

/// 同 `UpsertMappingCandidate()`，但用于针孔租约（去重/覆盖规则一致）。
UVPP_API bool UpsertPinholeCandidate(std::vector<P2pCandidate>& candidates,
                                     const nat::mapping_lease& lease, const Endpoint& local_ipv6,
                                     std::uint16_t id, mapping_candidate_meta* meta = nullptr);

/// 按 id 撤回映射候选。
UVPP_API bool RemoveMappingCandidate(std::vector<P2pCandidate>& candidates, std::uint16_t id);

#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace uvpp::p2p
