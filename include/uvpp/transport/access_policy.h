// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/access_policy.h
/// @brief Inbound admission control: ACL, per-IP/global rate limit, per-tag quota.
///
/// `AccessPolicy` is a loop-affine value owned through a shared_ptr.  It does
/// not own sockets: a listener calls `Acquire()` before accepting a connection
/// (or `Admit()` + `Release()`), and releases the slot when the connection
/// closes.  Rejections use stable error codes:
///   * ACL denied                     -> `UV_EACCES`
///   * per-tag / total quota exceeded -> `UV_EMFILE`
///   * per-IP / global rate exceeded  -> `UV_EAGAIN`
/// Default options allow everything; `StrictClient()` and `ServerToServer()`
/// provide ready-made profiles for the two sides of the unified transport.
#include <uvpp/core/clock.h>
#include <uvpp/core/export.h>
#include <uvpp/resilience/rate_limit.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/address.h>
#include <uvpp/transport/context.h>

#include <array>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uvpp {
namespace transport {

/// An IPv4/IPv6 CIDR prefix.  `Parse()` accepts "10.0.0.0/8", "2001:db8::/32"
/// and bare addresses (host prefix assumed).  Invalid input returns `UV_EINVAL`.
struct UVPP_API Cidr {
  int family = 0;  ///< AF_INET / AF_INET6, 0 when invalid
  std::uint8_t address[16] = {};
  std::uint8_t prefix = 0;

  static Result<Cidr> Parse(std::string_view text);
  bool Valid() const noexcept;
  bool Matches(const Endpoint& endpoint) const noexcept;
  bool Matches(const Address& address) const noexcept;
  std::string ToString() const;
};

struct AccessPolicyOptions {
  /// What happens when no allow/deny rule matches (except an explicit deny).
  bool default_allow = true;
  /// Deny list is checked first: a matching deny always wins.
  std::vector<Cidr> allowlist;
  std::vector<Cidr> denylist;

  /// Active connection caps indexed by ConnectionTag (kUnknown=0, kClient=1,
  /// kP2pPeer=2, kServerToServer=3).  0 = unlimited.
  std::array<std::uint32_t, 4> max_connections_by_tag = {0, 0, 0, 0};
  /// Active connection cap across all tags.  0 = unlimited.
  std::uint32_t max_total_connections = 0;

  /// Per-source-IP admission token bucket (1 token per connection attempt).
  /// 0 disables the check.  A non-positive burst defaults to max(rate, 1).
  double per_ip_rate_per_second = 0.0;
  double per_ip_burst = 0.0;
  /// Global admission token bucket shared by all sources.  0 disables it.
  double global_rate_per_second = 0.0;
  double global_burst = 0.0;
  /// Bound on tracked source buckets (oldest idle entries are evicted).
  std::size_t max_tracked_peers = 1024;

  /// Allow everything (the default; no rate or quota limits).
  static AccessPolicyOptions Default();
  /// Tight defaults for terminal client listeners.
  static AccessPolicyOptions StrictClient();
  /// Loose defaults for cluster/server-to-server listeners.
  static AccessPolicyOptions ServerToServer();
  /// Default-deny; only addresses in `allowlist` pass.
  static AccessPolicyOptions AllowlistOnly();
};

struct AccessRequest {
  Address remote;
  ConnectionTag tag = ConnectionTag::kClient;
  std::string tenant;
};

struct AccessPolicyStats {
  std::uint64_t admitted = 0;
  std::uint64_t released = 0;
  std::uint64_t acl_denied = 0;
  std::uint64_t rate_limited = 0;
  std::uint64_t global_rate_limited = 0;
  std::uint64_t quota_rejected = 0;
  std::uint64_t active_total = 0;
  std::array<std::uint64_t, 4> active_by_tag = {0, 0, 0, 0};
};

class AccessPolicy;

/// RAII slot returned by `AccessPolicy::Acquire()`.  Destruction (or `Reset()`)
/// releases the per-tag quota exactly once; moving transfers ownership.
class UVPP_API AccessLease {
 public:
  AccessLease() = default;
  AccessLease(AccessLease&& other) noexcept;
  AccessLease& operator=(AccessLease&& other) noexcept;
  AccessLease(const AccessLease&) = delete;
  AccessLease& operator=(const AccessLease&) = delete;
  ~AccessLease();

  void Reset() noexcept;
  bool active() const noexcept { return active_; }
  ConnectionTag tag() const noexcept { return tag_; }

 private:
  friend class AccessPolicy;
  AccessLease(std::shared_ptr<AccessPolicy> policy, ConnectionTag tag);

  std::shared_ptr<AccessPolicy> policy_;
  ConnectionTag tag_ = ConnectionTag::kUnknown;
  bool active_ = false;
};

class UVPP_API AccessPolicy final
    : public std::enable_shared_from_this<AccessPolicy> {
 public:
  static Result<std::shared_ptr<AccessPolicy>> Create(AccessPolicyOptions options = {});

  AccessPolicy(const AccessPolicy&) = delete;
  AccessPolicy& operator=(const AccessPolicy&) = delete;
  ~AccessPolicy();

  /// ACL-only check (no rate token, no quota slot).  0 / `UV_EACCES`.
  Result<void> CheckAcl(const Address& remote) const;

  /// Admit one inbound connection, consuming rate tokens and one quota slot.
  /// On success the caller must call `Release(tag)` when the connection ends.
  Result<void> Admit(const AccessRequest& request,
                     std::uint64_t now_nanos = 0);
  /// RAII form of Admit(); releases the slot automatically.
  Result<AccessLease> Acquire(const AccessRequest& request,
                              std::uint64_t now_nanos = 0);
  void Release(ConnectionTag tag);

  std::uint64_t ActiveTotal() const noexcept;
  std::uint64_t Active(ConnectionTag tag) const noexcept;
  AccessPolicyStats Stats() const;
  const AccessPolicyOptions& options() const noexcept;
  /// Clear active counts, buckets and stats (use only when no lease is live).
  void Reset();

 private:
  struct Impl;
  explicit AccessPolicy(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace transport
}  // namespace uvpp
