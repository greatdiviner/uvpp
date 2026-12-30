// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/security_profile.h
/// @brief TLS / mTLS policy profiles with certificate rotation and expiry checks.
///
/// `SecurityProfile` wraps a `TlsContext` behind a scenario-oriented value:
/// client TLS verification, server TLS, server-to-server mutual TLS
/// (`require_client_certificate`), trusted roots/ALPN/cipher suites, hot
/// certificate rotation (new connections pick up the rotated context; existing
/// streams keep their old one) and expiry reporting.  When `UVPP_TLS` is off,
/// `Create()` returns `UV_ENOTSUP` while the profile/config types stay visible.
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class TlsContext;

namespace transport {

enum class SecurityMode : std::uint8_t {
  kTlsClient = 0,   ///< client verifies server (and optional hostname)
  kTlsServer = 1,   ///< server presents its certificate
  kMtlsClient = 2,  ///< client also presents a certificate
  kMtlsServer = 3,  ///< server requires and verifies a client certificate
};
UVPP_API const char* SecurityModeName(SecurityMode mode) noexcept;

struct SecurityProfileOptions {
  SecurityMode mode = SecurityMode::kTlsClient;
  /// Client: verify the server certificate and hostname.  Server: optional
  /// client certificate check (mTLS modes always verify/require one).
  bool verify_peer = true;
  /// Client SNI / hostname check target.  Empty uses the dialed name when the
  /// caller supplies one through TlsOptions.
  std::string server_name;
  std::vector<std::string> alpn_protocols;
  /// PEM certificate chain + private key: server certificate in server modes,
  /// client certificate in mTLS client mode.
  std::string certificate_pem;
  std::string private_key_pem;
  /// PEM roots used to verify the peer.  Empty + `use_default_trust_store`
  /// false is rejected for client/mTLS modes that verify a peer.
  std::string ca_pem;
  bool use_default_trust_store = false;
  int expiry_warning_days = 30;
  std::vector<std::string> cipher_list;
  std::vector<std::string> ciphersuites;

  static SecurityProfileOptions TlsClient(std::string server_name = {},
                                          std::string ca_pem = {});
  static SecurityProfileOptions TlsServer(std::string certificate_pem,
                                          std::string private_key_pem);
  static SecurityProfileOptions MutualTlsClient(std::string certificate_pem,
                                                std::string private_key_pem,
                                                std::string ca_pem,
                                                std::string server_name = {});
  static SecurityProfileOptions MutualTlsServer(std::string certificate_pem,
                                                std::string private_key_pem,
                                                std::string client_ca_pem);
};

struct SecurityReport {
  bool tls_available = false;
  bool cert_loaded = false;
  std::int64_t not_after_unix = 0;
  std::int64_t days_remaining = 0;
  bool expiring_soon = false;
  int warning_days = 30;
};

class UVPP_API SecurityProfile final
    : public std::enable_shared_from_this<SecurityProfile> {
 public:
  static Result<std::shared_ptr<SecurityProfile>> Create(
      SecurityProfileOptions options);

  SecurityProfile(const SecurityProfile&) = delete;
  SecurityProfile& operator=(const SecurityProfile&) = delete;
  ~SecurityProfile();

  const SecurityProfileOptions& options() const noexcept;
  bool requires_client_certificate() const noexcept;
  bool verifies_peer() const noexcept;
  bool HasContext() const noexcept;
  [[deprecated("use HasContext")]] bool has_context() const noexcept { return HasContext(); }

  /// Thread-safe snapshot of the current TLS context (null when unavailable).
  std::shared_ptr<TlsContext> context() const noexcept;

  /// Build a fresh context with |certificate_pem| + |private_key_pem| and swap
  /// it in for new connections.  On failure the old context is kept intact.
  Result<void> RotateCertificate(std::string certificate_pem,
                                 std::string private_key_pem);

  /// Certificate expiry report.  |warning_days_override| <= 0 uses the profile
  /// setting; |now_unix| == 0 uses the wall clock (tests may inject time).
  Result<SecurityReport> CheckExpiry(int warning_days_override = -1,
                                     std::int64_t now_unix = 0) const;

 private:
  struct Impl;
  explicit SecurityProfile(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace transport
}  // namespace uvpp
