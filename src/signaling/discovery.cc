// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/discovery.h>

#if defined(UVPP_HAS_DISCOVERY) && UVPP_HAS_DISCOVERY

#include <uvpp/core/clock.h>
#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS
#include <uvpp/platform/dns.h>
#include <uvpp/platform/resolve.h>
#endif

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace uvpp {
namespace transport {

const DiscoveryNode* DiscoverySnapshot::Find(std::string_view id) const noexcept {
  for (const auto& node : nodes) {
    if (node.id == id) {
      return &node;
    }
  }
  return nullptr;
}

std::shared_ptr<StaticNodeProvider> StaticNodeProvider::Create(std::vector<DiscoveryNode> nodes) {
  return std::shared_ptr<StaticNodeProvider>(new StaticNodeProvider(std::move(nodes)));
}

Task<Result<std::vector<DiscoveryNode>>> StaticNodeProvider::Fetch(CancelToken token) {
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  co_return nodes_;
}

Result<std::shared_ptr<CallbackNodeProvider>> CallbackNodeProvider::Create(std::string name,
                                                                           FetchFn fetch) {
  if (!fetch) {
    return Error(UV_EINVAL);
  }
  if (name.empty()) {
    name = "callback";
  }
  return std::shared_ptr<CallbackNodeProvider>(
      new CallbackNodeProvider(std::move(name), std::move(fetch)));
}

Task<Result<std::vector<DiscoveryNode>>> CallbackNodeProvider::Fetch(CancelToken token) {
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  if (!fetch_) {
    co_return Error(UV_ENOTSUP);
  }
  co_return co_await fetch_(token);
}

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS
Result<std::shared_ptr<DnsNodeProvider>> DnsNodeProvider::Create(
    Resolver* resolver, std::shared_ptr<DnsCache> cache, Options options) {
  if (resolver == nullptr || options.host.empty()) {
    return Error(UV_EINVAL);
  }
  if (options.family != 0 && options.family != AF_UNSPEC && options.family != AF_INET &&
      options.family != AF_INET6) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<DnsNodeProvider>(
      new DnsNodeProvider(resolver, std::move(cache), std::move(options)));
}

Task<Result<std::vector<DiscoveryNode>>> DnsNodeProvider::Fetch(CancelToken token) {
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  if (resolver_ == nullptr) {
    co_return Error(UV_EINVAL);
  }
  ResolveOptions resolve_options;
  resolve_options.service = std::to_string(options_.port);
  resolve_options.family = options_.family == 0 ? AF_UNSPEC : options_.family;
  auto looked = co_await ResolveWithCache(resolver_, cache_, options_.host, resolve_options, token);
  if (!looked) {
    co_return Error(looked.error());
  }
  if (looked->negative || looked->addresses.empty()) {
    co_return Error(UV_ENOENT);
  }
  std::vector<DiscoveryNode> nodes;
  nodes.reserve(looked->addresses.size());
  for (const auto& address : looked->addresses) {
    DiscoveryNode node;
    node.address = address.ip;
    node.port = options_.port != 0 ? options_.port : address.port;
    node.transport = options_.transport;
    node.tag = options_.tag;
    node.zone = options_.zone;
    node.id = options_.host + "/" + node.address + ":" + std::to_string(node.port);
    nodes.push_back(std::move(node));
  }
  co_return nodes;
}
#endif  // UVPP_HAS_DNS

Discovery::Discovery(std::shared_ptr<NodeProvider> provider, DiscoveryOptions options)
    : provider_(std::move(provider)), options_(options) {
  auto initial = std::make_shared<DiscoverySnapshot>();
  snapshot_ = std::move(initial);
}

Result<std::shared_ptr<Discovery>> Discovery::Create(std::shared_ptr<NodeProvider> provider,
                                                     DiscoveryOptions options) {
  if (!provider || options.max_nodes == 0) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<Discovery>(new Discovery(std::move(provider), options));
}

Result<void> Discovery::OnChange(ChangeCallback callback) {
  if (!callback) {
    return Error(UV_EINVAL);
  }
  observers_.push_back(std::move(callback));
  return Result<void>{};
}

Task<Result<std::shared_ptr<const DiscoverySnapshot>>> Discovery::Refresh(CancelToken token) {
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  ++stats_.refreshes;
  auto fetched = co_await provider_->Fetch(token);
  if (!fetched) {
    const int code = fetched.error();
    // A caller-requested cancellation is not a provider outage; do not poison
    // the consecutive-failure counter with it.
    if (!(code == UV_ECANCELED && token.cancelled())) {
      ++stats_.refresh_failures;
      ++stats_.consecutive_failures;
    }
    co_return Error(code);
  }
  auto& nodes = *fetched;
  if (nodes.size() > options_.max_nodes) {
    ++stats_.invalid_snapshots;
    ++stats_.consecutive_failures;
    co_return Error(UV_EMSGSIZE);
  }
  if (options_.reject_empty && nodes.empty()) {
    ++stats_.invalid_snapshots;
    ++stats_.consecutive_failures;
    co_return Error(UV_ENOENT);
  }
  std::unordered_set<std::string_view> ids;
  ids.reserve(nodes.size());
  for (const auto& node : nodes) {
    if (node.id.empty() || node.address.empty() || !ids.insert(node.id).second) {
      ++stats_.invalid_snapshots;
      ++stats_.consecutive_failures;
      co_return Error(UV_EPROTO);
    }
  }

  const bool unchanged = !snapshot_->nodes.empty() || snapshot_->version != 0
                             ? snapshot_->nodes == nodes
                             : false;
  if (unchanged) {
    ++stats_.unchanged_snapshots;
    stats_.consecutive_failures = 0;
    co_return snapshot_;
  }

  auto next = std::make_shared<DiscoverySnapshot>();
  next->version = snapshot_->version + 1;
  next->refreshed_at_ns = MonotonicNanos();
  next->nodes = std::move(nodes);
  std::shared_ptr<const DiscoverySnapshot> published = next;
  snapshot_ = published;
  ++stats_.published_snapshots;
  stats_.consecutive_failures = 0;
  stats_.nodes_last = next->nodes.size();

  // Copy observers so a callback that registers another observer is safe.
  const auto observers = observers_;
  for (const auto& observer : observers) {
    observer(published);
  }
  co_return published;
}

}  // namespace transport
}  // namespace uvpp

#endif  // UVPP_HAS_DISCOVERY
