// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "uvpp/platform/dns.h"

#include "uvpp/core/coro_io.h"

#include <algorithm>
#include <utility>

namespace uvpp {

#if defined(UVPP_HAS_DNS)

namespace {

std::string ServiceOf(const ResolveOptions& options) { return options.service; }

}  // namespace

bool IsNameError(int code) noexcept {
  switch (code) {
    case UV_EAI_NONAME:
    case UV_EAI_NODATA:
    case UV_EAI_FAIL:
      return true;
    default:
      return false;
  }
}

DnsCache::DnsCache(DnsCacheOptions options, int* error) : options_(options) {
  if (options_.max_entries == 0) {
    if (error != nullptr) {
      *error = UV_EINVAL;
    }
    return;
  }
  if (error != nullptr) {
    *error = 0;
  }
}

std::shared_ptr<DnsCache> DnsCache::Create(DnsCacheOptions options, int* error) {
  auto cache = std::shared_ptr<DnsCache>(new DnsCache(options, error));
  if (error != nullptr && *error != 0) {
    return nullptr;
  }
  return cache;
}

std::shared_ptr<DnsCache> DnsCache::Default() {
  static const std::shared_ptr<DnsCache> cache = Create({}, nullptr);
  return cache;
}

std::string DnsCache::KeyOf(std::string_view host, std::string_view service, int family) const {
  std::string key;
  key.reserve(host.size() + service.size() + 8);
  key.append(host);
  key.push_back('\0');
  key.append(service);
  key.push_back('\0');
  key.append(std::to_string(family));
  return key;
}

bool DnsCache::Lookup(std::string_view host, std::string_view service, int family,
                      std::vector<Address>* addresses, bool* negative) {
  const std::string key = KeyOf(host, service, family);
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = entries_.find(key);
  if (it == entries_.end()) {
    ++stats_.misses;
    return false;
  }
  if (it->second.expires <= std::chrono::steady_clock::now()) {
    entries_.erase(it);
    ++stats_.expired;
    ++stats_.misses;
    return false;
  }
  if (it->second.negative) {
    ++stats_.negative_hits;
    if (negative != nullptr) {
      *negative = true;
    }
    if (addresses != nullptr) {
      addresses->clear();
    }
    return true;
  }
  ++stats_.hits;
  if (negative != nullptr) {
    *negative = false;
  }
  if (addresses != nullptr) {
    *addresses = it->second.addresses;
  }
  return true;
}

void DnsCache::EvictOneLocked() {
  if (entries_.empty()) {
    return;
  }
  auto victim = entries_.begin();
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (it->second.expires < victim->second.expires) {
      victim = it;
    }
  }
  entries_.erase(victim);
  ++stats_.evicted;
}

void DnsCache::Store(std::string_view host, std::string_view service, int family,
                     std::vector<Address> addresses, std::chrono::milliseconds ttl) {
  const auto lifetime = ttl.count() > 0 ? ttl : options_.ttl;
  std::lock_guard<std::mutex> lock(mutex_);
  Entry entry;
  entry.addresses = std::move(addresses);
  entry.negative = false;
  entry.expires = std::chrono::steady_clock::now() + lifetime;
  entries_[KeyOf(host, service, family)] = std::move(entry);
  ++stats_.stores;
  while (entries_.size() > options_.max_entries) {
    EvictOneLocked();
  }
}

void DnsCache::StoreNegative(std::string_view host, std::string_view service, int family,
                             std::chrono::milliseconds ttl) {
  const auto lifetime = ttl.count() > 0 ? ttl : options_.negative_ttl;
  std::lock_guard<std::mutex> lock(mutex_);
  Entry entry;
  entry.negative = true;
  entry.expires = std::chrono::steady_clock::now() + lifetime;
  entries_[KeyOf(host, service, family)] = std::move(entry);
  ++stats_.stores;
  while (entries_.size() > options_.max_entries) {
    EvictOneLocked();
  }
}

std::size_t DnsCache::Invalidate(std::string_view host) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::size_t removed = 0;
  for (auto it = entries_.begin(); it != entries_.end();) {
    const std::string& key = it->first;
    if (key.size() > host.size() && key.compare(0, host.size(), host) == 0 &&
        key[host.size()] == '\0') {
      it = entries_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  return removed;
}

void DnsCache::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  entries_.clear();
}

std::size_t DnsCache::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.size();
}

std::size_t DnsCache::Trim() {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(mutex_);
  std::size_t removed = 0;
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->second.expires <= now) {
      it = entries_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  return removed;
}

DnsCacheStats DnsCache::Snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_;
}

DnsCacheOptions DnsCache::options() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return options_;
}

void DnsCache::SetOptions(DnsCacheOptions options) {
  std::lock_guard<std::mutex> lock(mutex_);
  options_ = options;
  while (entries_.size() > options_.max_entries) {
    EvictOneLocked();
  }
}

Task<Result<DnsLookupResult>> ResolveWithCache(Resolver* resolver, std::shared_ptr<DnsCache> cache,
                                               std::string host, ResolveOptions options,
                                               CancelToken token) {
  if (host.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::string service = ServiceOf(options);
  DnsLookupResult result;
  if (cache) {
    std::vector<Address> cached;
    bool negative = false;
    if (cache->Lookup(host, service, options.family, &cached, &negative)) {
      if (negative) {
        result.negative = true;
        co_return result;  // a cached failure: same answer, no traffic
      }
      result.addresses = std::move(cached);
      result.from_cache = true;
      co_return result;
    }
  }
  if (resolver == nullptr) {
    co_return Error(UV_EINVAL);
  }

  ResolveAwaiter awaiter(resolver, host, options);
  awaiter.OnToken(token);
  auto looked = co_await awaiter;
  if (!looked) {
    if (cache && IsNameError(looked.error())) {
      cache->StoreNegative(host, service, options.family);
    }
    co_return Error(looked.error());
  }
  result.addresses = std::move(*looked);
  if (cache && !result.addresses.empty()) {
    cache->Store(host, service, options.family, result.addresses);
  }
  co_return result;
}

#endif  // UVPP_HAS_DNS

}  // namespace uvpp
