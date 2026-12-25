// Internal helpers shared by MetadataStore implementations.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/store.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace uvpp {
namespace store {
namespace detail {

constexpr int kOk = 0;

int ValidateNamespace(std::string_view ns) noexcept;
int ValidateKey(std::string_view key) noexcept;
int ValidateValue(std::size_t bytes, const StoreOptions& options) noexcept;
int ValidateExpiry(std::int64_t expires_at_unix_ms) noexcept;
std::size_t EffectiveListLimit(std::size_t limit) noexcept;
std::int64_t NowUnixMs() noexcept;
bool IsExpired(std::int64_t expires_at_unix_ms, std::int64_t now_ms) noexcept;

#if defined(UVPP_HAS_STORE_MEMORY) && UVPP_HAS_STORE_MEMORY
Result<std::shared_ptr<MetadataStore>> OpenMemoryStore(const StoreOptions& options);
#endif

#if (defined(UVPP_HAS_STORE_SQLITE) && UVPP_HAS_STORE_SQLITE) || \
    (defined(UVPP_HAS_STORE_SQLCIPHER) && UVPP_HAS_STORE_SQLCIPHER)
Result<std::shared_ptr<MetadataStore>> OpenSqliteStore(const StoreOptions& options,
                                                       Backend backend);
#endif

}  // namespace detail
}  // namespace store
}  // namespace uvpp