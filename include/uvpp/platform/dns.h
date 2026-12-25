// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/platform/resolve.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uvpp {

#if defined(UVPP_HAS_DNS)

/// How long a resolved answer is reused, and how big the table may get.
struct UVPP_API DnsCacheOptions {
  /// Used when the answer does not carry its own TTL. There is no portable way to
  /// read the TTL out of getaddrinfo()/GetAddrInfoExW(), so the cache errs on the
  /// side of "short": a minute is longer than a dial burst and far shorter than a
  /// DNS record's real TTL.
  std::chrono::milliseconds ttl{60'000};
  /// Negative answers ("this name does not exist") are cached for much less time:
  /// the reason to cache them is to stop a retry loop from hammering the resolver,
  /// not to hide a name that was just created.
  std::chrono::milliseconds negative_ttl{5'000};
  /// Hard cap; the entry that expires first is evicted when it is reached.
  std::size_t max_entries = 256;
};

struct UVPP_API DnsCacheStats {
  std::size_t hits = 0;
  std::size_t misses = 0;
  std::size_t negative_hits = 0;
  std::size_t expired = 0;
  std::size_t evicted = 0;
  std::size_t stores = 0;
};

/// A TTL table from (host, service, family) to a resolved address list.
///
/// Why it exists: `net.Dial` on a busy process shows that name resolution, not
/// connect, is the expensive half - every dial otherwise pays a getaddrinfo()
/// round trip (and a thread-pool thread, see resolve.h) for a name that has not
/// changed. The cache is deliberately small and dumb: no background refresh, no
/// prefetch, no indirection through a resolver object. It stores values, so it
/// can outlive a Loop and be shared by several.
///
/// Threading: every method is mutex protected; the coroutine helper below only
/// calls it from the loop thread.
class UVPP_API DnsCache {
 public:
  static std::shared_ptr<DnsCache> Create(DnsCacheOptions options = {}, int* error = nullptr);

  /// The process-wide cache used by Dialer when the caller does not supply one.
  static std::shared_ptr<DnsCache> Default();

  DnsCache(const DnsCache&) = delete;
  DnsCache& operator=(const DnsCache&) = delete;

  /// True when a live entry was found. A cached *failure* reports true with
  /// |negative| set and |addresses| empty, so callers must check both.
  bool Lookup(std::string_view host, std::string_view service, int family,
              std::vector<Address>* addresses, bool* negative);

  /// |ttl| == 0 means DnsCacheOptions::ttl.
  void Store(std::string_view host, std::string_view service, int family,
             std::vector<Address> addresses, std::chrono::milliseconds ttl = {});

  /// |ttl| == 0 means DnsCacheOptions::negative_ttl.
  void StoreNegative(std::string_view host, std::string_view service, int family,
                     std::chrono::milliseconds ttl = {});

  /// Drops every (service, family) variant of |host|. Returns how many went.
  std::size_t Invalidate(std::string_view host);

  void Clear();
  /// Number of entries, expired ones included.
  std::size_t size() const;
  /// Drops expired entries now; returns how many were removed.
  std::size_t Trim();

  DnsCacheStats Snapshot() const;
  DnsCacheOptions options() const;
  void SetOptions(DnsCacheOptions options);

 private:
  DnsCache(DnsCacheOptions options, int* error);

  struct Entry {
    std::vector<Address> addresses;
    bool negative = false;
    std::chrono::steady_clock::time_point expires{};
  };

  std::string KeyOf(std::string_view host, std::string_view service, int family) const;
  void EvictOneLocked();

  mutable std::mutex mutex_;
  std::unordered_map<std::string, Entry> entries_;
  DnsCacheOptions options_;
  DnsCacheStats stats_;
};

/// "The name does not exist" - the answers worth remembering as failures.
UVPP_API bool IsNameError(int code) noexcept;

struct UVPP_API DnsLookupResult {
  std::vector<Address> addresses;
  bool from_cache = false;
  bool negative = false;
};

/// `co_await ResolveWithCache(resolver, cache, "example.com", "443", options)`.
///
/// Cache hit -> no resolver traffic. Miss -> one Resolve() and a store. Name
/// errors are stored as negative entries; transient failures (UV_EAI_AGAIN and
/// friends) are not, because caching "the network was down" hides the recovery.
///
/// |cache| may be null, which makes this exactly `Lookup()` plus error
/// classification.
UVPP_API Task<Result<DnsLookupResult>> ResolveWithCache(Resolver* resolver,
                                                       std::shared_ptr<DnsCache> cache,
                                                       std::string host, ResolveOptions options,
                                                       CancelToken token = {});

#endif  // UVPP_HAS_DNS

}  // namespace uvpp
