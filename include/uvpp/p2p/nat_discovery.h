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
enum class NatReprobeReason : std::uint8_t {
  kNone = 0,
  kNoCache,
  kExpired,
  kNetworkChanged,
  kConsecutiveFailures,
};

using nat_reprobe_reason [[deprecated("use NatReprobeReason")]] = NatReprobeReason;

UVPP_API const char* Name(NatReprobeReason reason) noexcept;

struct NatCacheOptions {
  std::uint64_t ttl_ns = kNatProfileCacheTtlNs;
  std::uint64_t failure_window_ns = kNatReprobeFailureWindowNs;
  std::uint32_t failure_threshold = kNatReprobeFailureThreshold;
};

using nat_cache_options [[deprecated("use NatCacheOptions")]] = NatCacheOptions;

/// Thread-safe per-family cache for NatProfile plus failure-driven re-probe
/// accounting.  Callers pass an explicit `now_ns` sampled from
/// `clock::uptime_ns()` so the logic is deterministic in unit tests.
class UVPP_API NatProfileCache {
 public:
  explicit NatProfileCache(NatCacheOptions options = {});
  NatProfileCache(const NatProfileCache&) = delete;
  NatProfileCache& operator=(const NatProfileCache&) = delete;

  /// Store a completed profile (including degraded/udp_blocked results).  A
  /// completed probe clears the consecutive-failure trigger.
  void Store(const NatProfile& profile, std::uint64_t now_ns);
  /// Fresh profile for the family, or nullopt when missing/expired/invalidated.
  std::optional<NatProfile> Lookup(bool ipv6, std::uint64_t now_ns) const;
  /// Invalidate both families immediately (network change / route change).
  /// A subsequent probe result for a family restores only that family.
  void InvalidateOnNetworkChange(std::uint64_t now_ns);
  /// Record one P2P connect outcome.  Consecutive failures are grouped into
  /// windows starting at the first failure; success resets the streak.
  void RecordConnectResult(bool success, std::uint64_t now_ns);
  /// Active consecutive failure count at |now_ns| (0 after success/window expiry).
  std::uint32_t consecutive_failures(std::uint64_t now_ns) const;
  /// 把 `RecordConnectResult` 绑成回调，供 `PortMapperOptions::on_connect_result`
  /// 使用，让端口映射失败/丢失直接计入本缓存的连续失败计数（不新增第二套账）。
  /// 返回值持有 `this`，缓存必须先于回调的使用者存活。
  std::function<void(bool, std::uint64_t)> connect_result_sink();
  /// Reason a caller should re-probe this family; kNone means cache is fresh.
  NatReprobeReason ReprobeReason(bool ipv6, std::uint64_t now_ns) const;
  bool NeedsReprobe(bool ipv6, std::uint64_t now_ns) const;
  std::uint64_t network_generation() const;
  std::uint64_t last_invalidation_ns() const;
  const NatCacheOptions& options() const noexcept { return options_; }

 private:
  struct Slot {
    std::optional<NatProfile> profile;
    std::uint64_t stored_at_ns = 0;
    bool invalidated = false;
  };
  bool FailureTriggerActiveLocked(std::uint64_t now_ns) const;
  void ResetFailuresLocked();

  mutable std::mutex mutex_;
  NatCacheOptions options_;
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

struct NatDiscoveryReport {
  int family = 0;
  bool dual_stack = false;
  NatLabel label = NatLabel::kUnknown;
  stun::Mapping mapping = stun::Mapping::kUnknown;
  stun::Filtering filtering = stun::Filtering::kUnknown;
  stun::Behavior behavior;
  FailureAttribution failure = FailureAttribution::kNone;
  ProbeMode mode = ProbeMode::kUnknown;
  bool mapped_equals_local = false;
  bool udp_blocked = false;
  bool invalid = false;
  std::uint32_t rtt_ms = 0;
  Ipv6AddressClass v6_class = Ipv6AddressClass::kNone;
  bool nat64_env = false;
  bool v6_only_network = false;
  bool metered = false;
  bool metered_known = false;
  std::uint64_t generated_at_ns = 0;
};

using nat_discovery_report [[deprecated("use NatDiscoveryReport")]] = NatDiscoveryReport;

/// Build the structured report consumed by the scheduler/diagnostics layer:
/// both raw axes, derived label, failure attribution and local capability.
UVPP_API NatDiscoveryReport BuildNatReport(const NatProfile& profile,
                                             const LocalIpCapability& local,
                                             bool dual_stack = false);

// ---------------------------------------------------------------------------
// Local NAT/address-family strategy and P2P candidate ranking (§10.1)
// ---------------------------------------------------------------------------

struct NatFamilyStrategy {
  bool usable = false;
  bool direct_public = false;
  bool hole_punching = false;
  bool symmetric = false;
  bool demoted = false;  ///< nat66 / unknown: still usable, lower priority
  bool udp_blocked = false;
  std::uint32_t priority = 0;
};

using nat_family_strategy [[deprecated("use NatFamilyStrategy")]] = NatFamilyStrategy;

struct NatLinkStrategy {
  NatFamilyStrategy ipv4;
  NatFamilyStrategy ipv6;
  bool prefer_ipv6 = false;
  /// IPv4 is symmetric/unusable and IPv6 is symmetric/unusable (or link-local /
  /// ULA only): keep a relay fallback ready instead of burning punch budget.
  bool relay_fallback = false;
};

using nat_link_strategy [[deprecated("use NatLinkStrategy")]] = NatLinkStrategy;

/// Pure strategy from the optional per-family profiles and local capability.
UVPP_API NatLinkStrategy EvaluateNatLinkStrategy(const std::optional<NatProfile>& v4,
                                                   const std::optional<NatProfile>& v6,
                                                   const LocalIpCapability& local);

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

struct NatCandidateApplyResult {
  std::size_t kept = 0;
  std::size_t removed = 0;
};

using nat_candidate_apply_result [[deprecated("use NatCandidateApplyResult")]] = NatCandidateApplyResult;

/// Filter out candidates whose family is not usable (e.g. IPv6 link-local /
/// ULA / UDP blocked) and fold the family strategy into candidate priorities.
/// Existing per-candidate relative priority is preserved inside a family.
UVPP_API NatCandidateApplyResult ApplyNatPolicyToCandidates(
    const NatLinkStrategy& strategy, std::vector<P2pCandidate>& candidates);

/// 端口映射候选的附加元信息（不改变现有 P2pCandidate 线格式）。
struct MappingCandidateMeta {
  nat::MappingProtocol protocol = nat::MappingProtocol::kUnknown;
  std::uint64_t expires_at_ns = 0;
  bool fixed_external_port = false;
};

using mapping_candidate_meta [[deprecated("use MappingCandidateMeta")]] = MappingCandidateMeta;

/// 映射成功注入候选的默认优先级（数值越小越优先；高于 STUN 反射候选）。
inline constexpr std::uint32_t kDirectMappingCandidatePriority = 50;

/// 将活动 MappingLease 转成 kDirectPublic 候选；无效/非 Active 返回 UV_EINVAL。
UVPP_API Result<P2pCandidate> BuildMappingCandidate(
    const nat::MappingLease& lease, std::uint16_t id,
    std::uint32_t priority = kDirectMappingCandidatePriority);

/// 注入/更新映射候选：同一 id 覆盖；同 (family, port) 只保留优先级更高（数值更小）
/// 的候选，已有更优候选时返回 false 且不改动列表。
UVPP_API bool UpsertMappingCandidate(std::vector<P2pCandidate>& candidates,
                                     const nat::MappingLease& lease, std::uint16_t id,
                                     MappingCandidateMeta* meta = nullptr);

/// IPv6 防火墙针孔（IGDv2 `AddPinhole`）租约的直连候选：针孔**没有外部端点**
/// （`MappingLease::external_endpoint` 为空——网关不返回外部地址，放行的就是本机自己的
/// 全球 IPv6 + 内部端口），所以 `BuildMappingCandidate()` 对它必然 `UV_EINVAL`。
/// 这里改由调用方给出本机 IPv6 地址（`local_ipv6`，通常是 `request.internal_client`），
/// 候选端点 = `{local_ipv6, lease.mapping.internal_port}`。
///
/// 地址口径：只接受 `kGlobalUnicast` 与 `kUniqueLocal`（ULA 可打洞、优先级由调用方压）；
/// 回环 / `fe80::/10` 链路本地 / IPv4-mapped / 文档前缀（`2001:db8::/32` 是 `kOther`）/
/// IPv4 / 空 → `UV_EADDRNOTAVAIL`，不产出"看起来很公网其实不可达"的候选。
/// `lease` 非 Active、非针孔、`internal_port == 0` 或 `id == 0` → `UV_EINVAL`。
UVPP_API Result<P2pCandidate> BuildPinholeCandidate(
    const nat::MappingLease& lease, const Endpoint& local_ipv6, std::uint16_t id,
    std::uint32_t priority = kDirectMappingCandidatePriority);

/// 同 `UpsertMappingCandidate()`，但用于针孔租约（去重/覆盖规则一致）。
UVPP_API bool UpsertPinholeCandidate(std::vector<P2pCandidate>& candidates,
                                     const nat::MappingLease& lease, const Endpoint& local_ipv6,
                                     std::uint16_t id, MappingCandidateMeta* meta = nullptr);

/// 按 id 撤回映射候选。
UVPP_API bool RemoveMappingCandidate(std::vector<P2pCandidate>& candidates, std::uint16_t id);

#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace uvpp::p2p
