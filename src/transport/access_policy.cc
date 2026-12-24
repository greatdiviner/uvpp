// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/access_policy.h>

#include <uv.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

namespace uvpp {
namespace transport {
namespace {

std::string_view Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\n' || text.front() == '\r')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                           text.back() == '\n' || text.back() == '\r')) {
    text.remove_suffix(1);
  }
  return text;
}

bool ParsePrefix(std::string_view text, int max_prefix, int* out) {
  if (text.empty() || out == nullptr) return false;
  int value = 0;
  for (char ch : text) {
    if (ch < '0' || ch > '9') return false;
    value = value * 10 + (ch - '0');
    if (value > max_prefix) return false;
  }
  *out = value;
  return true;
}

std::size_t TagIndex(ConnectionTag tag) noexcept {
  const auto raw = static_cast<std::size_t>(tag);
  return raw < 4 ? raw : 0;
}

std::string EndpointIpText(const Endpoint& endpoint) {
  if (!endpoint.valid()) return {};
  char buffer[64] = {};
  if (endpoint.family() == AF_INET) {
    if (uv_ip4_name(reinterpret_cast<const sockaddr_in*>(endpoint.raw()), buffer,
                    sizeof(buffer)) != 0) {
      return {};
    }
    return std::string(buffer);
  }
  if (endpoint.family() == AF_INET6) {
    if (uv_ip6_name(reinterpret_cast<const sockaddr_in6*>(endpoint.raw()), buffer,
                    sizeof(buffer)) != 0) {
      return {};
    }
    return std::string(buffer);
  }
  return {};
}

std::string PeerKey(const Address& remote) {
  if (remote.endpoint().valid()) {
    std::string ip = EndpointIpText(remote.endpoint());
    if (!ip.empty()) return ip;
  }
  if (remote.is_domain()) return std::string(remote.host());
  return "unknown";
}

double EffectiveBurst(double rate, double burst) {
  if (burst > 0.0) return burst;
  return std::max(rate, 1.0);
}

}  // namespace

Result<Cidr> Cidr::Parse(std::string_view text) {
  text = Trim(text);
  if (text.empty()) return Error(UV_EINVAL);

  std::string_view address_part = text;
  std::string_view prefix_part;
  const std::size_t slash = text.find('/');
  if (slash != std::string_view::npos) {
    if (text.find('/', slash + 1) != std::string_view::npos) return Error(UV_EINVAL);
    address_part = Trim(text.substr(0, slash));
    prefix_part = Trim(text.substr(slash + 1));
  }
  if (address_part.size() >= 2 && address_part.front() == '[' && address_part.back() == ']') {
    address_part = address_part.substr(1, address_part.size() - 2);
  }
  if (address_part.empty()) return Error(UV_EINVAL);

  const bool looks_v6 = address_part.find(':') != std::string_view::npos;
  Cidr result;
  result.family = looks_v6 ? AF_INET6 : AF_INET;
  std::string address(address_part);
  if (uv_inet_pton(result.family, address.c_str(), result.address) != 0) {
    return Error(UV_EINVAL);
  }
  const int max_prefix = result.family == AF_INET ? 32 : 128;
  if (prefix_part.empty()) {
    result.prefix = static_cast<std::uint8_t>(max_prefix);
  } else {
    int prefix = 0;
    if (!ParsePrefix(prefix_part, max_prefix, &prefix)) return Error(UV_EINVAL);
    result.prefix = static_cast<std::uint8_t>(prefix);
  }
  return result;
}

bool Cidr::Valid() const noexcept {
  const int max_prefix = family == AF_INET ? 32 : (family == AF_INET6 ? 128 : -1);
  return max_prefix >= 0 && static_cast<int>(prefix) <= max_prefix;
}

bool Cidr::Matches(const Endpoint& endpoint) const noexcept {
  if (!Valid() || !endpoint.valid() || endpoint.family() == 0) return false;
  const int endpoint_family = endpoint.family();
  const std::string text = EndpointIpText(endpoint);
  if (text.empty()) return false;
  std::uint8_t raw[16] = {};
  if (uv_inet_pton(endpoint_family, text.c_str(), raw) != 0) return false;

  const std::uint8_t* candidate = raw;
  int candidate_family = endpoint_family;
  if (candidate_family != family) {
    // IPv4-mapped IPv6 (::ffff:a.b.c.d) matches an IPv4 CIDR.
    if (family == AF_INET && candidate_family == AF_INET6) {
      bool mapped = true;
      for (int i = 0; i < 10; ++i) {
        if (raw[i] != 0) mapped = false;
      }
      if (raw[10] != 0xff || raw[11] != 0xff) mapped = false;
      if (!mapped) return false;
      candidate = raw + 12;
      candidate_family = AF_INET;
    } else {
      return false;
    }
  }
  (void)candidate_family;

  const unsigned full_bytes = prefix / 8;
  const unsigned remaining_bits = prefix % 8;
  for (unsigned i = 0; i < full_bytes; ++i) {
    if (address[i] != candidate[i]) return false;
  }
  if (remaining_bits != 0) {
    const std::uint8_t mask = static_cast<std::uint8_t>(0xFFu << (8u - remaining_bits));
    if ((address[full_bytes] & mask) != (candidate[full_bytes] & mask)) return false;
  }
  return true;
}

bool Cidr::Matches(const Address& address) const noexcept {
  const Endpoint& endpoint = address.endpoint();
  if (!endpoint.valid()) return false;
  return Matches(endpoint);
}

std::string Cidr::ToString() const {
  if (!Valid()) return {};
  char buffer[64] = {};
  if (uv_inet_ntop(family, address, buffer, sizeof(buffer)) != 0) return {};
  char prefix_buf[8] = {};
  std::snprintf(prefix_buf, sizeof(prefix_buf), "/%u", static_cast<unsigned>(prefix));
  return std::string(buffer) + prefix_buf;
}

AccessPolicyOptions AccessPolicyOptions::Default() { return {}; }

AccessPolicyOptions AccessPolicyOptions::StrictClient() {
  AccessPolicyOptions options;
  options.max_connections_by_tag = {16, 128, 64, 4096};
  options.max_total_connections = 2048;
  options.per_ip_rate_per_second = 20.0;
  options.per_ip_burst = 40.0;
  options.global_rate_per_second = 2000.0;
  options.global_burst = 4000.0;
  options.max_tracked_peers = 4096;
  return options;
}

AccessPolicyOptions AccessPolicyOptions::ServerToServer() {
  AccessPolicyOptions options;
  options.max_connections_by_tag = {0, 64, 512, 8192};
  options.max_total_connections = 16384;
  options.max_tracked_peers = 4096;
  return options;
}

AccessPolicyOptions AccessPolicyOptions::AllowlistOnly() {
  AccessPolicyOptions options;
  options.default_allow = false;
  return options;
}

struct AccessPolicy::Impl {
  struct PeerState {
    PeerState(double rate, double burst, std::uint64_t now)
        : bucket(rate, burst, now), last_seen(now) {}
    TokenBucket bucket;
    std::uint64_t last_seen = 0;
  };

  AccessPolicyOptions options;
  std::optional<TokenBucket> global_bucket;
  std::unordered_map<std::string, PeerState> peers;
  std::array<std::uint64_t, 4> active_by_tag = {0, 0, 0, 0};
  std::uint64_t active_total = 0;
  AccessPolicyStats stats;

  bool AclDenied(const Address& remote) const {
    for (const Cidr& cidr : options.denylist) {
      if (cidr.Matches(remote)) return true;
    }
    if (!options.allowlist.empty()) {
      for (const Cidr& cidr : options.allowlist) {
        if (cidr.Matches(remote)) return false;
      }
      return true;
    }
    return !options.default_allow;
  }

  PeerState& PeerBucket(const std::string& key, std::uint64_t now) {
    auto it = peers.find(key);
    if (it != peers.end()) {
      it->second.last_seen = now;
      return it->second;
    }
    if (peers.size() >= options.max_tracked_peers) {
      EvictOldestPeer();
    }
    const double burst = EffectiveBurst(options.per_ip_rate_per_second,
                                        options.per_ip_burst);
    auto inserted = peers.emplace(
        key, PeerState(options.per_ip_rate_per_second, burst, now));
    return inserted.first->second;
  }

  void EvictOldestPeer() {
    if (peers.empty()) return;
    auto oldest = peers.begin();
    for (auto it = peers.begin(); it != peers.end(); ++it) {
      if (it->second.last_seen < oldest->second.last_seen) oldest = it;
    }
    peers.erase(oldest);
  }

  void RefreshStatsActive() {
    stats.active_total = active_total;
    stats.active_by_tag = active_by_tag;
  }
};

AccessPolicy::AccessPolicy(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
AccessPolicy::~AccessPolicy() = default;

Result<std::shared_ptr<AccessPolicy>> AccessPolicy::Create(AccessPolicyOptions options) {
  if (!std::isfinite(options.per_ip_rate_per_second) || options.per_ip_rate_per_second < 0.0 ||
      !std::isfinite(options.per_ip_burst) || options.per_ip_burst < 0.0 ||
      !std::isfinite(options.global_rate_per_second) ||
      options.global_rate_per_second < 0.0 ||
      !std::isfinite(options.global_burst) || options.global_burst < 0.0) {
    return Error(UV_EINVAL);
  }
  if (options.per_ip_rate_per_second > 0.0 && options.max_tracked_peers == 0) {
    return Error(UV_EINVAL);
  }
  for (const Cidr& cidr : options.allowlist) {
    if (!cidr.Valid()) return Error(UV_EINVAL);
  }
  for (const Cidr& cidr : options.denylist) {
    if (!cidr.Valid()) return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->options = std::move(options);
  if (impl->options.global_rate_per_second > 0.0) {
    impl->global_bucket.emplace(
        impl->options.global_rate_per_second,
        EffectiveBurst(impl->options.global_rate_per_second,
                       impl->options.global_burst));
  }
  return std::shared_ptr<AccessPolicy>(new AccessPolicy(std::move(impl)));
}

Result<void> AccessPolicy::CheckAcl(const Address& remote) const {
  if (impl_->AclDenied(remote)) return Error(UV_EACCES);
  return Result<void>{};
}

Result<void> AccessPolicy::Admit(const AccessRequest& request,
                                 std::uint64_t now_nanos) {
  const std::uint64_t now = now_nanos != 0 ? now_nanos : MonotonicNanos();
  if (impl_->AclDenied(request.remote)) {
    ++impl_->stats.acl_denied;
    return Error(UV_EACCES);
  }
  const std::size_t index = TagIndex(request.tag);
  if (impl_->options.max_total_connections > 0 &&
      impl_->active_total >= impl_->options.max_total_connections) {
    ++impl_->stats.quota_rejected;
    return Error(UV_EMFILE);
  }
  const std::uint32_t tag_limit = impl_->options.max_connections_by_tag[index];
  if (tag_limit > 0 && impl_->active_by_tag[index] >= tag_limit) {
    ++impl_->stats.quota_rejected;
    return Error(UV_EMFILE);
  }

  if (impl_->global_bucket &&
      !impl_->global_bucket->TryTake(1.0, now)) {
    ++impl_->stats.global_rate_limited;
    return Error(UV_EAGAIN);
  }
  if (impl_->options.per_ip_rate_per_second > 0.0) {
    const std::string key = PeerKey(request.remote);
    auto& peer = impl_->PeerBucket(key, now);
    if (!peer.bucket.TryTake(1.0, now)) {
      if (impl_->global_bucket) impl_->global_bucket->Deposit(1.0, now);
      ++impl_->stats.rate_limited;
      return Error(UV_EAGAIN);
    }
    peer.last_seen = now;
  }

  ++impl_->active_by_tag[index];
  ++impl_->active_total;
  ++impl_->stats.admitted;
  impl_->RefreshStatsActive();
  return Result<void>{};
}

Result<AccessLease> AccessPolicy::Acquire(const AccessRequest& request,
                                          std::uint64_t now_nanos) {
  auto admitted = Admit(request, now_nanos);
  if (!admitted) return Error(admitted.error());
  return AccessLease(shared_from_this(), request.tag);
}

void AccessPolicy::Release(ConnectionTag tag) {
  const std::size_t index = TagIndex(tag);
  if (impl_->active_by_tag[index] > 0) {
    --impl_->active_by_tag[index];
    if (impl_->active_total > 0) --impl_->active_total;
    ++impl_->stats.released;
    impl_->RefreshStatsActive();
  }
}

std::uint64_t AccessPolicy::ActiveTotal() const noexcept {
  return impl_->active_total;
}

std::uint64_t AccessPolicy::Active(ConnectionTag tag) const noexcept {
  return impl_->active_by_tag[TagIndex(tag)];
}

AccessPolicyStats AccessPolicy::Stats() const { return impl_->stats; }
const AccessPolicyOptions& AccessPolicy::options() const noexcept {
  return impl_->options;
}

void AccessPolicy::Reset() {
  impl_->peers.clear();
  impl_->active_by_tag = {0, 0, 0, 0};
  impl_->active_total = 0;
  impl_->stats = AccessPolicyStats{};
  if (impl_->options.global_rate_per_second > 0.0) {
    impl_->global_bucket.emplace(
        impl_->options.global_rate_per_second,
        EffectiveBurst(impl_->options.global_rate_per_second,
                       impl_->options.global_burst));
  } else {
    impl_->global_bucket.reset();
  }
}

AccessLease::AccessLease(std::shared_ptr<AccessPolicy> policy, ConnectionTag tag)
    : policy_(std::move(policy)), tag_(tag), active_(policy_ != nullptr) {}

AccessLease::AccessLease(AccessLease&& other) noexcept
    : policy_(std::move(other.policy_)),
      tag_(other.tag_),
      active_(other.active_) {
  other.active_ = false;
  other.tag_ = ConnectionTag::kUnknown;
}

AccessLease& AccessLease::operator=(AccessLease&& other) noexcept {
  if (this != &other) {
    Reset();
    policy_ = std::move(other.policy_);
    tag_ = other.tag_;
    active_ = other.active_;
    other.active_ = false;
    other.tag_ = ConnectionTag::kUnknown;
  }
  return *this;
}

AccessLease::~AccessLease() { Reset(); }

void AccessLease::Reset() noexcept {
  if (active_ && policy_) {
    policy_->Release(tag_);
  }
  active_ = false;
  policy_.reset();
  tag_ = ConnectionTag::kUnknown;
}

}  // namespace transport
}  // namespace uvpp
