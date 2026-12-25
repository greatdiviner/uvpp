// Metadata store factory and shared validation helpers.
//
// SPDX-License-Identifier: MIT

#include "detail/store_internal.h"

#include <uvpp/core/error.h>

#include <uv.h>

#include <chrono>
#include <limits>

namespace uvpp {
namespace store {
namespace detail {

int ValidateNamespace(std::string_view ns) noexcept {
  if (ns.empty() || ns.size() > kMaxNamespaceBytes ||
      ns.find('\0') != std::string_view::npos) {
    return UV_EINVAL;
  }
  return 0;
}

int ValidateKey(std::string_view key) noexcept {
  if (key.empty() || key.size() > kMaxKeyBytes || key.find('\0') != std::string_view::npos) {
    return UV_EINVAL;
  }
  return 0;
}

int ValidateValue(std::size_t bytes, const StoreOptions& options) noexcept {
  if (static_cast<std::uint64_t>(bytes) > options.max_value_bytes) {
    return UV_EMSGSIZE;
  }
  return 0;
}

int ValidateExpiry(std::int64_t expires_at_unix_ms) noexcept {
  if (expires_at_unix_ms < 0) {
    return UV_EINVAL;
  }
  return 0;
}

std::size_t EffectiveListLimit(std::size_t limit) noexcept {
  if (limit == 0) {
    return kDefaultListLimit;
  }
  return limit > kMaxListLimit ? kMaxListLimit : limit;
}

std::int64_t NowUnixMs() noexcept {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

bool IsExpired(std::int64_t expires_at_unix_ms, std::int64_t now_ms) noexcept {
  return expires_at_unix_ms > 0 && expires_at_unix_ms <= now_ms;
}

}  // namespace detail

Result<std::shared_ptr<MetadataStore>> OpenStore(const StoreOptions& options) {
#if defined(UVPP_HAS_STORE) && UVPP_HAS_STORE
  switch (options.backend) {
    case Backend::kAuto:
#if defined(UVPP_HAS_STORE_SQLCIPHER) && UVPP_HAS_STORE_SQLCIPHER
      return detail::OpenSqliteStore(options, Backend::kSqlCipher);
#elif defined(UVPP_HAS_STORE_SQLITE) && UVPP_HAS_STORE_SQLITE
      return detail::OpenSqliteStore(options, Backend::kSqlite);
#elif defined(UVPP_HAS_STORE_MEMORY) && UVPP_HAS_STORE_MEMORY
      return detail::OpenMemoryStore(options);
#else
      return Error(UV_ENOTSUP);
#endif
    case Backend::kMemory:
#if defined(UVPP_HAS_STORE_MEMORY) && UVPP_HAS_STORE_MEMORY
      return detail::OpenMemoryStore(options);
#else
      return Error(UV_ENOTSUP);
#endif
    case Backend::kSqlite:
#if defined(UVPP_HAS_STORE_SQLITE) && UVPP_HAS_STORE_SQLITE
      return detail::OpenSqliteStore(options, Backend::kSqlite);
#else
      return Error(UV_ENOTSUP);
#endif
    case Backend::kSqlCipher:
#if defined(UVPP_HAS_STORE_SQLCIPHER) && UVPP_HAS_STORE_SQLCIPHER
      return detail::OpenSqliteStore(options, Backend::kSqlCipher);
#else
      return Error(UV_ENOTSUP);
#endif
  }
  return Error(UV_EINVAL);
#else
  (void)options;
  return Error(UV_ENOTSUP);
#endif
}

}  // namespace store
}  // namespace uvpp