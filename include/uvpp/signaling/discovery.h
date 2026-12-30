// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file discovery.h
/// @brief Generic cluster-side node discovery abstraction (v3.73, opt-in).
///
/// `Discovery` does not prescribe how nodes are found or load-balanced.  A
/// `NodeProvider` fetches a list (static config, DNS, a configuration centre,
/// or an application callback); `Discovery::Refresh()` validates and publishes
/// it as an immutable, versioned snapshot.  Failed or invalid refreshes keep
/// the last good snapshot so callers never observe a half-updated node list.

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/context.h>
#include <uvpp/transport/kind.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if defined(UVPP_HAS_DISCOVERY) && UVPP_HAS_DISCOVERY

namespace uvpp {

class Resolver;
class DnsCache;

namespace signaling {

/// One node as reported by a discovery provider.  `address` is a literal IP or
/// a host name; resolving/dialing is left to the transport layer.
struct UVPP_API DiscoveryNode {
  std::string id;              ///< unique, stable node id (required)
  std::string address;         ///< IP literal or host name (required)
  std::uint16_t port = 0;
  Kind transport = Kind::kTcp;
  ConnectionTag tag = ConnectionTag::kUnknown;
  std::string zone;            ///< optional region/group label

  bool operator==(const DiscoveryNode& other) const = default;
};

/// Immutable published node list.  `version` starts at 1 for the first
/// non-empty snapshot and increases only when the validated node set changes.
struct UVPP_API DiscoverySnapshot {
  std::uint64_t version = 0;
  std::uint64_t refreshed_at_ns = 0;  ///< monotonic timestamp (MonotonicNanos)
  std::vector<DiscoveryNode> nodes;

  bool empty() const noexcept { return nodes.empty(); }
  const DiscoveryNode* Find(std::string_view id) const noexcept;
};

struct UVPP_API DiscoveryOptions {
  /// Reject an empty provider result instead of publishing an empty list.
  bool reject_empty = true;
  /// Upper bound on nodes in one snapshot; overflow is rejected.
  std::size_t max_nodes = 4096;
};

struct UVPP_API DiscoveryStats {
  std::uint64_t refreshes = 0;              ///< Refresh() calls that reached the provider
  std::uint64_t refresh_failures = 0;       ///< provider errors
  std::uint64_t invalid_snapshots = 0;      ///< validation failures
  std::uint64_t published_snapshots = 0;    ///< changed, published snapshots
  std::uint64_t unchanged_snapshots = 0;    ///< valid but identical result
  std::uint64_t consecutive_failures = 0;
  std::uint64_t nodes_last = 0;             ///< node count of last published snapshot
};

/// Source of node lists.  Implementations must be cancellation-aware and must
/// not mutate shared state from another thread without their own locking.
class UVPP_API NodeProvider {
 public:
  virtual ~NodeProvider() = default;
  virtual std::string name() const = 0;
  virtual Task<Result<std::vector<DiscoveryNode>>> Fetch(CancelToken token = {}) = 0;
};

/// Static list provider: configuration-file style, no IO.
class UVPP_API StaticNodeProvider final : public NodeProvider {
 public:
  static std::shared_ptr<StaticNodeProvider> Create(std::vector<DiscoveryNode> nodes);
  std::string name() const override { return "static"; }
  Task<Result<std::vector<DiscoveryNode>>> Fetch(CancelToken token = {}) override;

 private:
  explicit StaticNodeProvider(std::vector<DiscoveryNode> nodes) : nodes_(std::move(nodes)) {}
  std::vector<DiscoveryNode> nodes_;
};

/// Application callback provider: bridge any external system (configuration
/// centre, file watcher, control plane) without uvpp depending on it.
class UVPP_API CallbackNodeProvider final : public NodeProvider {
 public:
  using FetchFn = std::function<Task<Result<std::vector<DiscoveryNode>>>(CancelToken)>;

  static Result<std::shared_ptr<CallbackNodeProvider>> Create(std::string name, FetchFn fetch);
  std::string name() const override { return name_; }
  Task<Result<std::vector<DiscoveryNode>>> Fetch(CancelToken token = {}) override;

 private:
  CallbackNodeProvider(std::string name, FetchFn fetch)
      : name_(std::move(name)), fetch_(std::move(fetch)) {}
  std::string name_;
  FetchFn fetch_;
};

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS
/// DNS-backed provider: resolves one host name through the existing uvpp DNS
/// pipeline and exposes every returned address as a node.  Requires DNS to be
/// compiled in; otherwise this class is not declared.
class UVPP_API DnsNodeProvider final : public NodeProvider {
 public:
  struct Options {
    std::string host;          ///< host name to resolve (required)
    std::uint16_t port = 0;
    Kind transport = Kind::kTcp;
    ConnectionTag tag = ConnectionTag::kServerToServer;
    std::string zone;
    int family = 0;            ///< AF_UNSPEC / AF_INET / AF_INET6 (0 = AF_UNSPEC)
  };

  static Result<std::shared_ptr<DnsNodeProvider>> Create(Resolver* resolver,
                                                         std::shared_ptr<DnsCache> cache,
                                                         Options options);
  std::string name() const override { return "dns"; }
  Task<Result<std::vector<DiscoveryNode>>> Fetch(CancelToken token = {}) override;

 private:
  DnsNodeProvider(Resolver* resolver, std::shared_ptr<DnsCache> cache, Options options)
      : resolver_(resolver), cache_(std::move(cache)), options_(std::move(options)) {}
  Resolver* resolver_;
  std::shared_ptr<DnsCache> cache_;
  Options options_;
};
#endif  // UVPP_HAS_DNS

/// Node-list refresher.  Loop-affine: `Refresh()` and snapshot reads happen on
/// one loop thread; published snapshots are immutable and may be shared.
class UVPP_API Discovery final : public std::enable_shared_from_this<Discovery> {
 public:
  using ChangeCallback = std::function<void(const std::shared_ptr<const DiscoverySnapshot>&)>;

  static Result<std::shared_ptr<Discovery>> Create(std::shared_ptr<NodeProvider> provider,
                                                   DiscoveryOptions options = {});

  Discovery(const Discovery&) = delete;
  Discovery& operator=(const Discovery&) = delete;

  /// Fetch, validate and (if changed) publish a new snapshot.  On failure the
  /// previous snapshot is kept and the error is returned.  Cancellation is
  /// forwarded to the provider and does not count as a provider failure.
  Task<Result<std::shared_ptr<const DiscoverySnapshot>>> Refresh(CancelToken token = {});

  /// Latest published snapshot (never null; initial snapshot is empty with
  /// version 0 and is not published to observers).
  std::shared_ptr<const DiscoverySnapshot> snapshot() const noexcept { return snapshot_; }
  const DiscoveryStats& stats() const noexcept { return stats_; }
  const std::shared_ptr<NodeProvider>& provider() const noexcept { return provider_; }

  /// Registers a synchronous observer invoked on the loop thread whenever a
  /// changed snapshot is published.  Empty callback is rejected with UV_EINVAL.
  Result<void> OnChange(ChangeCallback callback);

 private:
  Discovery(std::shared_ptr<NodeProvider> provider, DiscoveryOptions options);

  std::shared_ptr<NodeProvider> provider_;
  DiscoveryOptions options_;
  DiscoveryStats stats_;
  std::shared_ptr<const DiscoverySnapshot> snapshot_;
  std::vector<ChangeCallback> observers_;
};

}  // namespace signaling

// Compatibility aliases for the original (misplaced) transport namespace.
namespace transport {
using signaling::Discovery;
using signaling::DiscoveryNode;
using signaling::DiscoverySnapshot;
using signaling::DiscoveryOptions;
using signaling::DiscoveryStats;
using signaling::NodeProvider;
using signaling::StaticNodeProvider;
using signaling::CallbackNodeProvider;
using signaling::DnsNodeProvider;
}  // namespace transport
}  // namespace uvpp

#endif  // UVPP_HAS_DISCOVERY
