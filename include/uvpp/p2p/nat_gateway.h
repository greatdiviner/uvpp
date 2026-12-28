// uvpp - port-mapping gateway discovery across NAT-PMP, PCP and UPnP IGD.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/endpoint.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace uvpp::nat {

enum class mapping_protocol : std::uint8_t {
  kUnknown = 0,
  kNatPmp = 1,
  kPcp = 2,
  kUpnpIgd = 3,
};

/// Stable lowercase name: "unknown", "nat_pmp", "pcp", "upnp_igd".
UVPP_API const char* MappingProtocolName(mapping_protocol protocol) noexcept;

/// One discovered gateway / mapping service.  The same physical gateway may
/// appear more than once (e.g. NAT-PMP and UPnP both answered).
struct gateway_device {
  int priority = 0;                     ///< lower is preferred (PMP 10, PCP 20, UPnP 100)
  Endpoint gateway;                     ///< gateway address (UPnP: description host:port)
  std::string model_name;               ///< UPnP modelName / protocol label
  std::string service_type;             ///< UPnP serviceType or "nat-pmp"/"pcp"
  Endpoint control_endpoint;            ///< UPnP HTTP control host:port; others = gateway
  std::string control_url;              ///< UPnP absolute path (+query) for SOAP POST
  bool supports_udp = false;
  bool supports_tcp = false;
  bool supports_ipv4 = true;
  bool supports_ipv6 = false;
  mapping_protocol protocol = mapping_protocol::kUnknown;
  bool usable = false;                  ///< a probe answered / a WAN service was parsed
  std::uint64_t discovered_at_ns = 0;   ///< clock::uptime_ns() at discovery
};

struct gateway_discovery_options {
  /// Total discovery budget.  All probes run concurrently under this token.
  int timeout_ms = 1500;
  /// Default gateway for NAT-PMP/PCP probes; empty means FindDefaultGatewayIpv4().
  /// Tests point this at a fake gateway on loopback.
  Endpoint gateway_override;
  /// SSDP target; the default is the standard IPv4 multicast group.  Tests pass
  /// a unicast responder endpoint.
  Endpoint ssdp_target = Endpoint::FromString("239.255.255.250:1900");
  /// Optional bind address for the temporary SSDP socket (port 0 = ephemeral).
  Endpoint ssdp_bind;
  bool enable_nat_pmp = true;
  bool enable_pcp = true;
  bool enable_upnp = true;
  /// When true, fetch LOCATION over HTTP and parse the description XML to fill
  /// model/service/control endpoint.  With it false the UPnP probe only proves
  /// SSDP reachability and yields an unusable entry.
  bool fetch_upnp_description = true;
  std::size_t max_gateways = 8;
};

/// Probe the IPv4 default gateway and/or SSDP concurrently.  Never throws;
/// returned devices are sorted by `usable` then ascending `priority`.
UVPP_API Task<Result<std::vector<gateway_device>>> DiscoverGateways(
    Loop* loop, gateway_discovery_options options = {}, CancelToken token = {});

struct gateway_cache_options {
  /// Positive discovery cache TTL (default 30 min; all timestamps are
  /// clock::uptime_ns() and reset on network change).
  std::uint64_t positive_ttl_ns = 30ULL * 60ULL * 1000000000ULL;
  /// Per-protocol negative cache after a failed probe (default 5 min), so every
  /// connect attempt does not repeat SSDP / handshake-less probes.
  std::uint64_t negative_ttl_ns = 5ULL * 60ULL * 1000000000ULL;
};

/// In-memory gateway discovery cache: positive device list with TTL, per-protocol
/// negative cache and network-change invalidation (generation counter).
class UVPP_API GatewayDiscoveryCache {
 public:
  explicit GatewayDiscoveryCache(gateway_cache_options options = {});

  const gateway_cache_options& options() const noexcept { return options_; }

  /// True and copies devices on a fresh positive hit.
  bool Lookup(std::uint64_t now_ns, std::vector<gateway_device>* out) const;
  /// True while a failed protocol probe is still negatively cached.
  bool HasRecentFailure(mapping_protocol protocol, std::uint64_t now_ns) const;
  /// Stores a non-empty positive result and refreshes its TTL.
  void Store(std::vector<gateway_device> devices, std::uint64_t now_ns);
  /// Clears one protocol's negative marker after a successful probe.
  void RecordSuccess(mapping_protocol protocol) noexcept;
  /// Marks a protocol probe as failed at |now_ns| (negative cache).
  void RecordFailure(mapping_protocol protocol, std::uint64_t now_ns) noexcept;
  /// Drops cached positives and negatives and increments network_generation().
  void InvalidateOnNetworkChange(std::uint64_t now_ns) noexcept;
  /// Drops cached positives/negatives without changing the generation counter.
  void Clear() noexcept;

  std::uint64_t network_generation() const noexcept { return network_generation_; }
  std::uint64_t last_invalidation_ns() const noexcept { return last_invalidation_ns_; }

 private:
  static std::size_t FailureSlot(mapping_protocol protocol) noexcept;

  gateway_cache_options options_;
  std::vector<gateway_device> devices_;
  std::uint64_t stored_at_ns_ = 0;
  bool positive_valid_ = false;
  std::array<std::uint64_t, 4> failure_ns_{};
  std::uint64_t network_generation_ = 0;
  std::uint64_t last_invalidation_ns_ = 0;
};

/// Cached discovery: returns a fresh positive cache entry without probing,
/// skips protocols with a fresh negative marker, stores positive results and
/// records per-protocol failures.  Network invalidation goes through
/// GatewayDiscoveryCache::InvalidateOnNetworkChange().
UVPP_API Task<Result<std::vector<gateway_device>>> DiscoverGatewaysCached(
    Loop* loop, gateway_discovery_options options, GatewayDiscoveryCache& cache,
    CancelToken token = {});

}  // namespace uvpp::nat
