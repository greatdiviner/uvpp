// uvpp - KCP data-plane authentication/encryption provider interface.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_KCP

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#if UVPP_HAS_KCP_CONV_MIGRATION

namespace uvpp {

/// Authentication/encryption adapter for KCP data-plane payloads. uvpp keeps the
/// KCP core free of TLS/OpenSSL dependencies and fails closed when a required
/// provider is missing.
///
/// `DeriveKey(session_token)` is called once at session setup. `Seal`/`Open`
/// must authenticate `aad`: `Open` returns the original plaintext on success and
/// a negative UV error on tampering/truncation.
class UVPP_API KcpAuthProvider {
 public:
  virtual ~KcpAuthProvider() = default;
  virtual Result<std::string> DeriveKey(std::string_view session_token) const = 0;
  virtual Result<std::string> Seal(std::span<const std::uint8_t> plaintext,
                                   std::string_view key, std::string_view aad) const = 0;
  virtual Result<std::string> Open(std::span<const std::uint8_t> sealed,
                                   std::string_view key, std::string_view aad) const = 0;
};

}  // namespace uvpp

#endif  // UVPP_HAS_KCP_CONV_MIGRATION

#endif  // UVPP_HAS_KCP
