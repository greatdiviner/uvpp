// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/security_profile.h>

#include <uvpp/transport/tls.h>

#include <chrono>
#include <mutex>
#include <utility>

namespace uvpp {
namespace transport {

const char* SecurityModeName(SecurityMode mode) noexcept {
  switch (mode) {
    case SecurityMode::kTlsClient: return "tls_client";
    case SecurityMode::kTlsServer: return "tls_server";
    case SecurityMode::kMtlsClient: return "mtls_client";
    case SecurityMode::kMtlsServer: return "mtls_server";
  }
  return "tls_client";
}

SecurityProfileOptions SecurityProfileOptions::TlsClient(std::string server_name,
                                                         std::string ca_pem) {
  SecurityProfileOptions options;
  options.mode = SecurityMode::kTlsClient;
  options.verify_peer = true;
  options.server_name = std::move(server_name);
  options.ca_pem = std::move(ca_pem);
  // With no explicit roots, fall back to the platform trust store.
  options.use_default_trust_store = options.ca_pem.empty();
  return options;
}

SecurityProfileOptions SecurityProfileOptions::TlsServer(
    std::string certificate_pem, std::string private_key_pem) {
  SecurityProfileOptions options;
  options.mode = SecurityMode::kTlsServer;
  options.verify_peer = false;
  options.certificate_pem = std::move(certificate_pem);
  options.private_key_pem = std::move(private_key_pem);
  return options;
}

SecurityProfileOptions SecurityProfileOptions::MutualTlsClient(
    std::string certificate_pem, std::string private_key_pem,
    std::string ca_pem, std::string server_name) {
  SecurityProfileOptions options;
  options.mode = SecurityMode::kMtlsClient;
  options.verify_peer = true;
  options.server_name = std::move(server_name);
  options.certificate_pem = std::move(certificate_pem);
  options.private_key_pem = std::move(private_key_pem);
  options.ca_pem = std::move(ca_pem);
  return options;
}

SecurityProfileOptions SecurityProfileOptions::MutualTlsServer(
    std::string certificate_pem, std::string private_key_pem,
    std::string client_ca_pem) {
  SecurityProfileOptions options;
  options.mode = SecurityMode::kMtlsServer;
  options.verify_peer = true;
  options.certificate_pem = std::move(certificate_pem);
  options.private_key_pem = std::move(private_key_pem);
  options.ca_pem = std::move(client_ca_pem);
  return options;
}

namespace {

Result<std::shared_ptr<TlsContext>> BuildContext(const SecurityProfileOptions& options) {
#if defined(UVPP_HAS_TLS)
  const bool server = options.mode == SecurityMode::kTlsServer ||
                      options.mode == SecurityMode::kMtlsServer;
  const bool mtls = options.mode == SecurityMode::kMtlsClient ||
                    options.mode == SecurityMode::kMtlsServer;
  const bool needs_cert = server || mtls;
  const bool has_cert = !options.certificate_pem.empty();
  const bool has_key = !options.private_key_pem.empty();
  if (has_cert != has_key) return Error(UV_EINVAL);
  if (needs_cert && !has_cert) return Error(UV_EINVAL);
  if (options.expiry_warning_days < 0) return Error(UV_EINVAL);

  const bool verifies_peer = server ? (mtls || options.verify_peer) : options.verify_peer;
  if (verifies_peer && options.ca_pem.empty() && !options.use_default_trust_store) {
    return Error(UV_EINVAL);
  }

  TlsOptions tls;
  tls.role = server ? TlsRole::kServer : TlsRole::kClient;
  tls.verify_peer = verifies_peer;
  tls.server_name = server ? std::string() : options.server_name;
  tls.alpn_protocols = options.alpn_protocols;
  tls.require_client_certificate = options.mode == SecurityMode::kMtlsServer;
  tls.expiry_warning_days = options.expiry_warning_days;
  tls.cipher_list = options.cipher_list;
  tls.ciphersuites = options.ciphersuites;

  int error = 0;
  auto context = TlsContext::Create(std::move(tls), &error);
  if (!context) return Error(error != 0 ? error : UV_ENOMEM);
  if (has_cert) {
    const int rc = context->UseCertificatePem(options.certificate_pem,
                                              options.private_key_pem);
    if (rc < 0) return Error(rc);
  }
  if (!options.ca_pem.empty()) {
    const int added = context->AddTrustedCertificatePem(options.ca_pem);
    if (added < 1) return Error(added < 0 ? added : UV_EPROTO);
  }
  if (options.use_default_trust_store) {
    const int rc = context->UseDefaultTrustStore();
    if (rc < 0) return Error(rc);
  }
  return context;
#else
  (void)options;
  return Error(UV_ENOTSUP);
#endif
}

}  // namespace

struct SecurityProfile::Impl {
  mutable std::mutex mutex;
  SecurityProfileOptions options;
  std::shared_ptr<TlsContext> context;
};

SecurityProfile::SecurityProfile(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SecurityProfile::~SecurityProfile() = default;

Result<std::shared_ptr<SecurityProfile>> SecurityProfile::Create(
    SecurityProfileOptions options) {
  auto built = BuildContext(options);
  if (!built) return Error(built.error());
  auto impl = std::make_unique<Impl>();
  impl->options = std::move(options);
  impl->context = std::move(*built);
  return std::shared_ptr<SecurityProfile>(new SecurityProfile(std::move(impl)));
}

const SecurityProfileOptions& SecurityProfile::options() const noexcept {
  return impl_->options;
}

bool SecurityProfile::requires_client_certificate() const noexcept {
  return impl_->options.mode == SecurityMode::kMtlsServer;
}

bool SecurityProfile::verifies_peer() const noexcept {
  const auto mode = impl_->options.mode;
  if (mode == SecurityMode::kMtlsClient || mode == SecurityMode::kMtlsServer) return true;
  if (mode == SecurityMode::kTlsServer) return impl_->options.verify_peer;
  return impl_->options.verify_peer;
}

bool SecurityProfile::has_context() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->context != nullptr;
}

std::shared_ptr<TlsContext> SecurityProfile::context() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->context;
}

Result<void> SecurityProfile::RotateCertificate(std::string certificate_pem,
                                                std::string private_key_pem) {
  if (certificate_pem.empty() || private_key_pem.empty()) return Error(UV_EINVAL);
  SecurityProfileOptions updated;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    updated = impl_->options;
  }
  updated.certificate_pem = std::move(certificate_pem);
  updated.private_key_pem = std::move(private_key_pem);
  auto built = BuildContext(updated);
  if (!built) return Error(built.error());
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->options = std::move(updated);
  impl_->context = std::move(*built);
  return Result<void>{};
}

Result<SecurityReport> SecurityProfile::CheckExpiry(int warning_days_override,
                                                    std::int64_t now_unix) const {
#if !defined(UVPP_HAS_TLS)
  (void)warning_days_override;
  (void)now_unix;
  return Error(UV_ENOTSUP);
#else
  auto context = this->context();
  if (!context) return Error(UV_ENOTSUP);
  SecurityReport report;
  report.tls_available = true;
  report.warning_days = warning_days_override > 0
                            ? warning_days_override
                            : impl_->options.expiry_warning_days;
  const std::int64_t not_after = context->NotAfterUnix();
  report.not_after_unix = not_after;
  report.cert_loaded = not_after != 0;
  if (not_after == 0) return report;

  const std::int64_t now =
      now_unix != 0
          ? now_unix
          : std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
  const std::int64_t diff = not_after - now;
  report.days_remaining =
      diff >= 0 ? diff / 86400 : -((-diff + 86399) / 86400);
  report.expiring_soon =
      context->ExpiresWithin(report.warning_days, now);
  return report;
#endif
}

}  // namespace transport
}  // namespace uvpp
