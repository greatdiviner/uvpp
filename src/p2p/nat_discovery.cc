// uvpp - NAT discovery cache, reporting and candidate policy.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/nat_discovery.h>

#include <algorithm>

#include <cstring>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace uvpp::p2p {
namespace {

NatFamilyStrategy EvaluateFamily(const std::optional<NatProfile>& profile, bool local_ok,
                                   bool ipv6) {
  NatFamilyStrategy out;
  if (!local_ok) {
    return out;
  }
  if (!profile) {
    out.usable = true;
    out.hole_punching = true;
    out.priority = 120;
    return out;
  }
  const NatLabel label = profile->label;
  if (label == NatLabel::kUdpBlocked) {
    out.udp_blocked = true;
    return out;
  }
  out.usable = true;
  switch (label) {
    case NatLabel::kOpenInternet:
      out.direct_public = true;
      out.priority = 400;
      break;
    case NatLabel::kFullCone:
      out.priority = 320;
      break;
    case NatLabel::kRestrictedCone:
      out.priority = 300;
      break;
    case NatLabel::kPortRestrictedCone:
      out.priority = 280;
      break;
    case NatLabel::kNat66:
      out.demoted = true;
      out.priority = 200;
      break;
    case NatLabel::kSymmetric:
      out.symmetric = true;
      out.priority = 80;
      break;
    case NatLabel::kUnknown:
      out.demoted = true;
      out.priority = 60;
      break;
    case NatLabel::kUdpBlocked:
      out.usable = false;
      out.udp_blocked = true;
      break;
  }
  out.hole_punching = out.usable && !out.direct_public;
  (void)ipv6;
  return out;
}

}  // namespace

const char* Name(NatReprobeReason reason) noexcept {
  switch (reason) {
    case NatReprobeReason::kNone:
      return "NONE";
    case NatReprobeReason::kNoCache:
      return "NO_CACHE";
    case NatReprobeReason::kExpired:
      return "EXPIRED";
    case NatReprobeReason::kNetworkChanged:
      return "NETWORK_CHANGED";
    case NatReprobeReason::kConsecutiveFailures:
      return "CONSECUTIVE_FAILURES";
  }
  return "UNKNOWN";
}

NatProfileCache::NatProfileCache(NatCacheOptions options) : options_(options) {
  if (options_.failure_threshold == 0) {
    options_.failure_threshold = kNatReprobeFailureThreshold;
  }
  if (options_.failure_window_ns == 0) {
    options_.failure_window_ns = kNatReprobeFailureWindowNs;
  }
}

void NatProfileCache::Store(const NatProfile& profile, std::uint64_t now_ns) {
  std::lock_guard<std::mutex> lock(mutex_);
  const bool ipv6 = profile.family == AF_INET6 || (profile.family == 0 && profile.ipv6);
  Slot& slot = ipv6 ? v6_ : v4_;
  slot.profile = profile;
  slot.stored_at_ns = now_ns;
  slot.invalidated = false;
  ResetFailuresLocked();
}

std::optional<NatProfile> NatProfileCache::Lookup(bool ipv6, std::uint64_t now_ns) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const Slot& slot = ipv6 ? v6_ : v4_;
  if (!slot.profile || slot.invalidated) {
    return std::nullopt;
  }
  if (now_ns < slot.stored_at_ns || now_ns - slot.stored_at_ns >= options_.ttl_ns) {
    return std::nullopt;
  }
  return slot.profile;
}

void NatProfileCache::InvalidateOnNetworkChange(std::uint64_t now_ns) {
  std::lock_guard<std::mutex> lock(mutex_);
  v4_.invalidated = true;
  v6_.invalidated = true;
  v4_.profile.reset();
  v6_.profile.reset();
  ++generation_;
  last_invalidation_ns_ = now_ns;
  ResetFailuresLocked();
}

void NatProfileCache::ResetFailuresLocked() {
  consecutive_failures_ = 0;
  failure_window_start_ns_ = 0;
  last_failure_ns_ = 0;
}

void NatProfileCache::RecordConnectResult(bool success, std::uint64_t now_ns) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (success) {
    ResetFailuresLocked();
    return;
  }
  if (consecutive_failures_ == 0 || now_ns < failure_window_start_ns_ ||
      now_ns - failure_window_start_ns_ > options_.failure_window_ns) {
    consecutive_failures_ = 0;
    failure_window_start_ns_ = now_ns;
  }
  if (consecutive_failures_ < 0xFFFFFFFFu) {
    ++consecutive_failures_;
  }
  last_failure_ns_ = now_ns;
}

bool NatProfileCache::FailureTriggerActiveLocked(std::uint64_t now_ns) const {
  if (consecutive_failures_ < options_.failure_threshold || consecutive_failures_ == 0) {
    return false;
  }
  if (now_ns < failure_window_start_ns_) {
    return false;
  }
  return now_ns - failure_window_start_ns_ <= options_.failure_window_ns;
}

std::function<void(bool, std::uint64_t)> NatProfileCache::connect_result_sink() {
  return [this](bool success, std::uint64_t now_ns) {
    RecordConnectResult(success, now_ns);
  };
}

std::uint32_t NatProfileCache::consecutive_failures(std::uint64_t now_ns) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (consecutive_failures_ == 0 || now_ns < failure_window_start_ns_ ||
      now_ns - failure_window_start_ns_ > options_.failure_window_ns) {
    return 0;
  }
  return consecutive_failures_;
}

NatReprobeReason NatProfileCache::ReprobeReason(bool ipv6, std::uint64_t now_ns) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (FailureTriggerActiveLocked(now_ns)) {
    return NatReprobeReason::kConsecutiveFailures;
  }
  const Slot& slot = ipv6 ? v6_ : v4_;
  if (slot.invalidated) {
    return NatReprobeReason::kNetworkChanged;
  }
  if (!slot.profile) {
    return NatReprobeReason::kNoCache;
  }
  if (now_ns < slot.stored_at_ns || now_ns - slot.stored_at_ns >= options_.ttl_ns) {
    return NatReprobeReason::kExpired;
  }
  return NatReprobeReason::kNone;
}

bool NatProfileCache::NeedsReprobe(bool ipv6, std::uint64_t now_ns) const {
  return ReprobeReason(ipv6, now_ns) != NatReprobeReason::kNone;
}

std::uint64_t NatProfileCache::network_generation() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return generation_;
}

std::uint64_t NatProfileCache::last_invalidation_ns() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return last_invalidation_ns_;
}

NatDiscoveryReport BuildNatReport(const NatProfile& profile, const LocalIpCapability& local,
                                    bool dual_stack) {
  NatDiscoveryReport report;
  report.family = profile.family != 0 ? profile.family : (profile.ipv6 ? AF_INET6 : AF_INET);
  report.dual_stack = dual_stack;
  report.label = profile.label;
  report.mapping = profile.behavior.mapping;
  report.filtering = profile.behavior.filtering;
  report.behavior = profile.behavior;
  report.failure = profile.failure;
  report.mode = profile.mode;
  report.mapped_equals_local = profile.mapped_equals_local;
  report.udp_blocked = profile.udp_blocked;
  report.invalid = !profile.valid;
  report.rtt_ms = profile.rtt_ms != 0 ? profile.rtt_ms : profile.p0.rtt_ms;
  report.v6_class = local.strongest_v6;
  report.nat64_env = local.nat64_environment;
  report.v6_only_network = local.v6_only_network;
  report.metered = local.metered;
  report.metered_known = local.metered_known;
  report.generated_at_ns = profile.probed_at_ns;
  return report;
}

NatLinkStrategy EvaluateNatLinkStrategy(const std::optional<NatProfile>& v4,
                                          const std::optional<NatProfile>& v6,
                                          const LocalIpCapability& local) {
  NatLinkStrategy strategy;
  const bool v4_local_ok = local.v4_socket_ok && local.v4_route_ok && local.has_v4_non_loopback;
  const bool v6_local_ok = local.v6_socket_ok && local.v6_route_ok &&
                           local.strongest_v6 == Ipv6AddressClass::kGlobalUnicast;
  strategy.ipv4 = EvaluateFamily(v4, v4_local_ok, false);
  strategy.ipv6 = EvaluateFamily(v6, v6_local_ok, true);
  if (!strategy.ipv6.usable) {
    strategy.ipv6.hole_punching = false;
    strategy.ipv6.direct_public = false;
  }
  strategy.prefer_ipv6 = strategy.ipv6.usable && !strategy.ipv4.direct_public &&
                         (!strategy.ipv4.usable ||
                          strategy.ipv6.priority > strategy.ipv4.priority);
  if (strategy.prefer_ipv6) {
    strategy.ipv6.priority += 500;
  }
  strategy.relay_fallback = !strategy.ipv4.direct_public && !strategy.ipv6.direct_public &&
                            (!strategy.ipv4.usable || strategy.ipv4.symmetric) &&
                            (!strategy.ipv6.usable || strategy.ipv6.symmetric);
  return strategy;
}

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
NatCandidateApplyResult ApplyNatPolicyToCandidates(const NatLinkStrategy& strategy,
                                                       std::vector<P2pCandidate>& candidates) {
  NatCandidateApplyResult result;
  std::size_t write = 0;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    P2pCandidate candidate = candidates[i];
    const NatFamilyStrategy* family = nullptr;
    if (candidate.endpoint.family() == AF_INET6) {
      family = &strategy.ipv6;
    } else if (candidate.endpoint.family() == AF_INET) {
      family = &strategy.ipv4;
    }
    if (family != nullptr) {
      if (!family->usable) {
        ++result.removed;
        continue;
      }
      const std::uint32_t existing = std::min<std::uint32_t>(candidate.priority, 999u);
      candidate.priority = family->priority * 1000u + existing;
    }
    candidates[write++] = candidate;
  }
  candidates.resize(write);
  result.kept = write;
  return result;
}
Result<P2pCandidate> BuildMappingCandidate(const nat::MappingLease& lease, std::uint16_t id,
                                            std::uint32_t priority) {
  if (id == 0 || lease.state != nat::MappingState::kActive || !lease.external_endpoint.valid() ||
      lease.external_endpoint.port() == 0) {
    return Error(UV_EINVAL);
  }
  P2pCandidate candidate;
  candidate.id = id;
  candidate.endpoint = lease.external_endpoint;
  candidate.reachability = Reachability::kDirectPublic;
  candidate.direct_public = true;
  candidate.priority = priority;
  std::uint8_t mask = static_cast<std::uint8_t>((1u << static_cast<unsigned>(Transport::kKcp)) |
                                                  (1u << static_cast<unsigned>(Transport::kQuic)));
  if (lease.mapping.protocol == nat::Protocol::kTcp) {
    mask = static_cast<std::uint8_t>(mask | (1u << static_cast<unsigned>(Transport::kTcp)));
  }
  candidate.transport_mask = mask;
  return candidate;
}

namespace {

/// 去重/覆盖规则（Build 之后的部分），针孔与普通映射共用：同 id 覆盖；同 (family, port)
/// 只保留优先级更高（数值更小）的候选。
bool UpsertBuiltCandidate(std::vector<P2pCandidate>& candidates, const P2pCandidate& incoming,
                          const nat::MappingLease& lease, MappingCandidateMeta* meta) {
  for (const P2pCandidate& existing : candidates) {
    if (existing.endpoint.family() == incoming.endpoint.family() &&
        existing.endpoint.port() == incoming.endpoint.port() && existing.id != incoming.id &&
        existing.priority <= incoming.priority) {
      return false;  // 同 (family, port) 已有不差于新候选的条目
    }
  }
  std::size_t write = 0;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const P2pCandidate& existing = candidates[i];
    const bool same_id = existing.id == incoming.id;
    const bool same_family_port = existing.endpoint.family() == incoming.endpoint.family() &&
                                  existing.endpoint.port() == incoming.endpoint.port();
    if (same_id || same_family_port) {
      continue;
    }
    candidates[write++] = existing;
  }
  candidates.resize(write);
  candidates.push_back(incoming);
  if (meta != nullptr) {
    meta->protocol = lease.protocol;
    meta->expires_at_ns = lease.expires_at_ns;
    meta->fixed_external_port = lease.mapping.external_port == lease.mapping.internal_port;
  }
  return true;
}

/// 同一地址换端口（sockaddr 级拷贝，避免走字符串往返）。
Endpoint EndpointWithPort(const Endpoint& base, std::uint16_t port) {
  Endpoint out;
  if (base.family() == AF_INET) {
    sockaddr_in in{};
    std::memcpy(&in, base.raw(), sizeof(in));
    in.sin_port = htons(port);
    Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in), sizeof(in), &out);
  } else if (base.family() == AF_INET6) {
    sockaddr_in6 in6{};
    std::memcpy(&in6, base.raw(), sizeof(in6));
    in6.sin6_port = htons(port);
    Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in6), sizeof(in6), &out);
  }
  return out;
}

std::uint8_t MappingTransportMask(const nat::MappingLease& lease) {
  std::uint8_t mask = static_cast<std::uint8_t>((1u << static_cast<unsigned>(Transport::kKcp)) |
                                                (1u << static_cast<unsigned>(Transport::kQuic)));
  if (lease.mapping.protocol == nat::Protocol::kTcp) {
    mask = static_cast<std::uint8_t>(mask | (1u << static_cast<unsigned>(Transport::kTcp)));
  }
  return mask;
}

}  // namespace

bool UpsertMappingCandidate(std::vector<P2pCandidate>& candidates, const nat::MappingLease& lease,
                            std::uint16_t id, MappingCandidateMeta* meta) {
  auto built = BuildMappingCandidate(lease, id);
  if (!built) {
    return false;
  }
  return UpsertBuiltCandidate(candidates, *built, lease, meta);
}

Result<P2pCandidate> BuildPinholeCandidate(const nat::MappingLease& lease,
                                           const Endpoint& local_ipv6, std::uint16_t id,
                                           std::uint32_t priority) {
  if (id == 0 || lease.state != nat::MappingState::kActive || !lease.pinhole ||
      lease.mapping.internal_port == 0) {
    return Error(UV_EINVAL);
  }
  if (!local_ipv6.valid() || local_ipv6.family() != AF_INET6) {
    return Error(UV_EADDRNOTAVAIL);
  }
  const Ipv6AddressClass cls = ClassifyIpv6Address(local_ipv6);
  if (cls != Ipv6AddressClass::kGlobalUnicast && cls != Ipv6AddressClass::kUniqueLocal) {
    return Error(UV_EADDRNOTAVAIL);
  }
  P2pCandidate candidate;
  candidate.id = id;
  candidate.endpoint = EndpointWithPort(local_ipv6, lease.mapping.internal_port);
  candidate.reachability = Reachability::kDirectPublic;
  candidate.direct_public = true;
  candidate.priority = priority;
  candidate.transport_mask = MappingTransportMask(lease);
  return candidate;
}

bool UpsertPinholeCandidate(std::vector<P2pCandidate>& candidates, const nat::MappingLease& lease,
                            const Endpoint& local_ipv6, std::uint16_t id,
                            MappingCandidateMeta* meta) {
  auto built = BuildPinholeCandidate(lease, local_ipv6, id);
  if (!built) {
    return false;
  }
  return UpsertBuiltCandidate(candidates, *built, lease, meta);
}

bool RemoveMappingCandidate(std::vector<P2pCandidate>& candidates, std::uint16_t id) {
  const std::size_t before = candidates.size();
  candidates.erase(
      std::remove_if(candidates.begin(), candidates.end(),
                     [id](const P2pCandidate& c) { return c.id == id; }),
      candidates.end());
  return candidates.size() != before;
}
#endif

}  // namespace uvpp::p2p
