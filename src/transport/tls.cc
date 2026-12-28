// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "uvpp/transport/tls.h"

#if defined(UVPP_HAS_TLS)

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cerrno>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "uvpp/core/buffer.h"
#include "uvpp/core/phases.h"
#include "uvpp/core/timer.h"
#include "uvpp/core/poll.h"

namespace uvpp {

namespace {

/// Plaintext pulled out of `SSL_read` at a time. One TLS record is ~16 KiB, so
/// this is one record per syscall in the common case.
constexpr std::size_t kPlaintextChunk = 16 * 1024;
/// Upper bound for what one borrowed read may drain into the plaintext buffer.
/// One `SSL_read` yields one record, so a pipelined peer needs several of them
/// in one contiguous view; 64 KiB covers 16 x 4 KiB frames without letting a
/// single connection's buffer grow without bound.
constexpr std::size_t kMaxPlainDrain = 64 * 1024;

/// Cycle-level accounting for the TLS glue, enabled only when `UVPP_TLS_PROF` is
/// set. TSC deltas are cheap enough (a few cycles) not to move the hot path on
/// their own, and every bucket prints as a share of one echo message, so a WSS
/// gap can be attributed without `perf` or hardware counters.
struct TlsProf {
  bool on = false;
  double ticks_per_us = 1.0;
  unsigned long long recv = 0;      // inner ReadInto (recv(2) + std::string append)
  unsigned long long bio_write = 0; // BIO_write ciphertext into rbio
  unsigned long long ssl_read = 0;  // SSL_read (decrypt)
  unsigned long long dst_append = 0;// plaintext handed to the caller
  unsigned long long pend = 0;      // BIO_ctrl_pending(rbio) probes
  unsigned long long err_clear = 0; // ERR_clear_error
  unsigned long long out_append = 0;// plaintext corked into out_plain
  unsigned long long ssl_write = 0; // SSL_write (encrypt)
  unsigned long long try_write = 0; // TryWrite of the finished record
  unsigned long long reset = 0;     // BIO_reset / memmove bookkeeping
  unsigned long long msgs = 0;      // echo messages observed (approx)
  unsigned long long n_read = 0;
  unsigned long long n_flush = 0;
  unsigned long long n_pump = 0;
};

TlsProf& Prof() {
  static TlsProf prof = [] {
    TlsProf p;
    if (::getenv("UVPP_TLS_PROF") == nullptr) return p;
    p.on = true;
    // Calibrate the TSC against wall clock once.
    struct timespec a{};
    struct timespec b{};
    clock_gettime(CLOCK_MONOTONIC, &a);
    const unsigned long long t0 = __builtin_ia32_rdtsc();
    ::usleep(20000);
    const unsigned long long t1 = __builtin_ia32_rdtsc();
    clock_gettime(CLOCK_MONOTONIC, &b);
    const double us = static_cast<double>(b.tv_sec - a.tv_sec) * 1e6 +
                      static_cast<double>(b.tv_nsec - a.tv_nsec) / 1e3;
    p.ticks_per_us = (us > 0.0) ? static_cast<double>(t1 - t0) / us : 3000.0;
    std::atexit([] {
      TlsProf& q = Prof();
      const double tp = q.ticks_per_us;
      std::fprintf(stderr, "[tlsprof] ssl_read_calls=%llu flush=%llu pump=%llu\n", q.n_read,
                   q.n_flush, q.n_pump);
      const double tot = static_cast<double>(q.recv + q.bio_write + q.ssl_read + q.dst_append +
                                            q.pend + q.err_clear + q.out_append + q.ssl_write +
                                            q.try_write + q.reset) / tp;
      auto line = [&](const char* name, unsigned long long c) {
        const double us = static_cast<double>(c) / tp;
        std::fprintf(stderr, "  %-11s %9.3f us total  %6.1f%%\n", name, us,
                     tot > 0.0 ? 100.0 * us / tot : 0.0);
      };
      line("recv", q.recv);
      line("BIO_write", q.bio_write);
      line("SSL_read", q.ssl_read);
      line("dst.append", q.dst_append);
      line("pending", q.pend);
      line("ERR_clear", q.err_clear);
      line("out.append", q.out_append);
      line("SSL_write", q.ssl_write);
      line("TryWrite", q.try_write);
      line("reset", q.reset);
      std::fprintf(stderr, "  %-11s %9.3f us total  accounted\n", "SUM", tot);
    });
    return p;
  }();
  return prof;
}

/// Gate for every timing probe: one predictable branch on the hot path when
/// profiling is off, instead of a function-local static guard per call site.
const bool kTlsProf = (::getenv("UVPP_TLS_PROF") != nullptr);

/// RAII TSC accumulator: `TlsProfTimer t(&Prof().ssl_read);` costs two rdtsc.
struct TlsProfTimer {
  unsigned long long* slot;
  unsigned long long start;
  explicit TlsProfTimer(unsigned long long* s) : slot(s), start(s != nullptr ? __builtin_ia32_rdtsc() : 0) {}
  ~TlsProfTimer() {
    if (slot != nullptr) *slot += __builtin_ia32_rdtsc() - start;
  }
};

#define UVPP_TLS_PROF_SCOPE(slot_name)                                        \
  const bool uvpp_prof_on_ = Prof().on;                                       \
  TlsProfTimer uvpp_prof_t_(uvpp_prof_on_ ? &Prof().slot_name : nullptr)

/// `SSL_get_error` -> libuv code. `WANT_READ`/`WANT_WRITE` never get here: the
/// callers retry those, so `UV_EAGAIN` is only a defensive fallback.
int MapSslError(int ssl_error) {
  switch (ssl_error) {
    case SSL_ERROR_ZERO_RETURN:
      return UV_EOF;
    case SSL_ERROR_SYSCALL:
      return UV_ECONNRESET;
    case SSL_ERROR_WANT_READ:
    case SSL_ERROR_WANT_WRITE:
      return UV_EAGAIN;
    case SSL_ERROR_SSL:
    default:
      return UV_EPROTO;
  }
}

int WireAlpnProtos(const std::vector<std::string>& protocols, std::string* out) {
  out->clear();
  for (const std::string& proto : protocols) {
    if (proto.empty() || proto.size() > 255) return UV_EINVAL;
    out->push_back(static_cast<char>(proto.size()));
    out->append(proto);
  }
  return 0;
}

/// Server side ALPN: the first entry of our preference list that the client also
/// offers wins, which is the opposite of "first offered" and the reason this is a
/// callback rather than a string compare.
int AlpnSelect(SSL* /*ssl*/, const unsigned char** out, unsigned char* outlen,
               const unsigned char* client, unsigned int client_len, void* arg) {
  const auto* prefs = static_cast<const std::vector<std::string>*>(arg);
  if (prefs == nullptr) return SSL_TLSEXT_ERR_NOACK;
  // Server preference wins, which is what a server wants (its own HTTP stack is
  // the constraint) and the opposite of simply taking the client's first entry.
  // The pointer handed back has to point into |client|: OpenSSL keeps it.
  for (const std::string& pref : *prefs) {
    const unsigned char* p = client;
    const unsigned char* end = client + client_len;
    while (p < end) {
      const unsigned int len = *p++;
      if (len == 0 || p + len > end) return SSL_TLSEXT_ERR_NOACK;
      if (len == pref.size() && std::string_view(reinterpret_cast<const char*>(p), len) == pref) {
        *out = p;
        *outlen = static_cast<unsigned char>(len);
        return SSL_TLSEXT_ERR_OK;
      }
      p += len;
    }
  }
  return SSL_TLSEXT_ERR_NOACK;
}

}  // namespace

// --- context ------------------------------------------------------------------

namespace {

/// Parses every certificate in a PEM string in order. The first certificate is
/// the leaf; the rest are intermediate certificates sent with it.
std::vector<X509*> ParsePemCerts(std::string_view pem) {
  std::vector<X509*> certs;
  BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  if (bio == nullptr) return certs;
  for (;;) {
    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    if (cert == nullptr) break;
    certs.push_back(cert);
  }
  BIO_free(bio);
  ERR_clear_error();
  return certs;
}

void FreeCerts(std::vector<X509*>& certs) {
  for (X509* cert : certs) X509_free(cert);
  certs.clear();
}

std::int64_t DaysFromCivil(int year, unsigned month, unsigned day) {
  const int y = year - (month <= 2 ? 1 : 0);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

std::int64_t NotAfterOf(const X509* cert) {
  if (cert == nullptr) {
    return 0;
  }
  struct tm tm_value {};
  if (ASN1_TIME_to_tm(X509_get0_notAfter(cert), &tm_value) != 1) {
    return 0;
  }
  const std::int64_t days =
      DaysFromCivil(tm_value.tm_year + 1900, static_cast<unsigned>(tm_value.tm_mon + 1),
                    static_cast<unsigned>(tm_value.tm_mday));
  return days * 86400 + tm_value.tm_hour * 3600 + tm_value.tm_min * 60 + tm_value.tm_sec;
}

std::string NormalizeSni(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (const char c : name) {
    if (c == '\0') {
      break;
    }
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  while (!out.empty() && out.back() == '.') {
    out.pop_back();
  }
  return out;
}

bool SniMatches(std::string_view pattern, std::string_view host) {
  if (pattern == host) {
    return true;
  }
  if (pattern.size() > 2 && pattern[0] == '*' && pattern[1] == '.') {
    const std::string_view suffix = pattern.substr(1);  // ".example.com"
    if (host.size() > suffix.size() &&
        host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0) {
      return host.find('.') == host.size() - suffix.size();
    }
  }
  return false;
}

}  // namespace

struct TlsContext::Impl {
  struct CertPair {
    std::string cert_pem;
    std::string key_pem;
  };

  TlsOptions options;
  SSL_CTX* ctx = nullptr;
  std::map<std::string, CertPair> sni_certs;
  std::int64_t not_after = 0;

  static int SelectCallback(SSL* ssl, void* arg);
};

int TlsContext::Impl::SelectCallback(SSL* ssl, void* arg) {
  auto* impl = static_cast<Impl*>(arg);
  if (impl == nullptr || impl->sni_certs.empty()) {
    return 1;
  }
  const char* raw = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  if (raw == nullptr || *raw == '\0') {
    return 1;
  }
  const std::string host = NormalizeSni(raw);
  const CertPair* selected = nullptr;
  auto exact = impl->sni_certs.find(host);
  if (exact != impl->sni_certs.end()) {
    selected = &exact->second;
  } else {
    for (const auto& [pattern, cert] : impl->sni_certs) {
      if (SniMatches(pattern, host)) {
        selected = &cert;
        break;
      }
    }
  }
  if (selected == nullptr) {
    return 1;
  }
  std::vector<X509*> certs = ParsePemCerts(selected->cert_pem);
  if (certs.empty()) return 0;
  const bool cert_ok = SSL_use_certificate(ssl, certs.front()) == 1;
  if (cert_ok) {
    SSL_clear_chain_certs(ssl);
    for (std::size_t i = 1; i < certs.size(); ++i) {
      if (SSL_add1_chain_cert(ssl, certs[i]) != 1) {
        FreeCerts(certs);
        return 0;
      }
    }
  }
  FreeCerts(certs);
  if (!cert_ok) return 0;
  BIO* key_bio = BIO_new_mem_buf(selected->key_pem.data(),
                                 static_cast<int>(selected->key_pem.size()));
  if (key_bio == nullptr) return 0;
  EVP_PKEY* key = PEM_read_bio_PrivateKey(key_bio, nullptr, nullptr, nullptr);
  BIO_free(key_bio);
  if (key == nullptr) return 0;
  const bool key_ok = SSL_use_PrivateKey(ssl, key) == 1;
  EVP_PKEY_free(key);
  return key_ok ? 1 : 0;
}

TlsContext::TlsContext(TlsOptions options, int* error) : impl_(new Impl) {
  impl_->options = std::move(options);
  impl_->ctx = SSL_CTX_new(impl_->options.role == TlsRole::kClient ? TLS_client_method()
                                                                 : TLS_server_method());
  if (impl_->ctx == nullptr) {
    if (error != nullptr) *error = UV_ENOMEM;
    return;
  }
  SSL_CTX_set_min_proto_version(impl_->ctx, TLS1_2_VERSION);
  // Deliberately *not* SSL_CTX_set_read_ahead: it only pays off when the read
  // BIO always holds a whole record (uSockets feeds it from a 512 KiB loop
  // buffer). Feeding it what one `recv` returned means a partial record costs a
  // second pass through the record layer, and it measured 1.28 -> 2.0 us of user
  // time per 64 B echo message.
  SSL_CTX_set_options(impl_->ctx, SSL_OP_NO_COMPRESSION);
#if defined(SSL_OP_NO_RENEGOTIATION)
  SSL_CTX_set_options(impl_->ctx, SSL_OP_NO_RENEGOTIATION);
#endif
  // No SSL_MODE_RELEASE_BUFFERS on the context either: it frees the read buffer
  // after every drained record, so each record pays a fresh allocation.
  // 默认只保留 AEAD 套件（TLS 1.2）：RC4 / 3DES / NULL / EXPORT / CBC 一律不可协商。
  // 调用方显式提供 cipher_list 时完全覆盖此列表。
  if (impl_->options.cipher_list.empty()) {
    static constexpr const char* kDefaultCipherList =
        "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
        "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
        "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305";
    if (SSL_CTX_set_cipher_list(impl_->ctx, kDefaultCipherList) != 1) {
      if (error != nullptr) *error = UV_EPROTO;
      return;
    }
  }
  SSL_CTX_set_session_cache_mode(
      impl_->ctx, impl_->options.role == TlsRole::kClient ? SSL_SESS_CACHE_CLIENT
                                                          : SSL_SESS_CACHE_SERVER);
  if (impl_->options.session_timeout_seconds > 0) {
    SSL_CTX_set_timeout(impl_->ctx, static_cast<long>(impl_->options.session_timeout_seconds));
  }
  if (impl_->options.role == TlsRole::kServer) {
    SSL_CTX_set_cert_cb(impl_->ctx, &TlsContext::Impl::SelectCallback, impl_.get());
  }
  if (!impl_->options.cipher_list.empty() || !impl_->options.ciphersuites.empty()) {
    const int cipher_rc =
        SetCipherSuites(impl_->options.cipher_list, impl_->options.ciphersuites);
    if (cipher_rc < 0) {
      if (error != nullptr) *error = cipher_rc;
      return;
    }
  }
  if (!impl_->options.alpn_protocols.empty()) {
    const int rc = SetAlpnProtocols(impl_->options.alpn_protocols);
    if (rc < 0) {
      if (error != nullptr) *error = rc;
      return;
    }
  }
  if (error != nullptr) *error = 0;
}

TlsContext::~TlsContext() {
  if (impl_ != nullptr && impl_->ctx != nullptr) SSL_CTX_free(impl_->ctx);
}

std::shared_ptr<TlsContext> TlsContext::Create(TlsOptions options, int* error) {
  int local_error = 0;
  std::shared_ptr<TlsContext> context(new TlsContext(std::move(options), &local_error));
  if (error != nullptr) *error = local_error;
  if (local_error != 0) return nullptr;
  return context;
}

const TlsOptions& TlsContext::options() const noexcept { return impl_->options; }

int TlsContext::UseCertificatePem(std::string_view certificate_pem,
                                  std::string_view private_key_pem) {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  if (certificate_pem.empty() || private_key_pem.empty()) return UV_EINVAL;

  std::vector<X509*> certs = ParsePemCerts(certificate_pem);
  if (certs.empty()) return UV_EINVAL;
  X509* leaf = certs.front();
  const std::int64_t not_after = NotAfterOf(leaf);

  BIO* key_bio = BIO_new_mem_buf(private_key_pem.data(),
                                 static_cast<int>(private_key_pem.size()));
  if (key_bio == nullptr) {
    FreeCerts(certs);
    return UV_ENOMEM;
  }
  EVP_PKEY* key = PEM_read_bio_PrivateKey(key_bio, nullptr, nullptr, nullptr);
  BIO_free(key_bio);
  if (key == nullptr) {
    FreeCerts(certs);
    return UV_EINVAL;
  }
  // Validate the pair before touching the live context. On a reload the
  // context still holds the previous certificate, so SSL_CTX_use_PrivateKey
  // called before SSL_CTX_use_certificate would compare the new key against
  // the old leaf and fail with "key values mismatch".
  if (X509_check_private_key(leaf, key) != 1) {
    EVP_PKEY_free(key);
    FreeCerts(certs);
    return UV_EPROTO;
  }
  if (SSL_CTX_use_certificate(impl_->ctx, leaf) != 1) {
    EVP_PKEY_free(key);
    FreeCerts(certs);
    return UV_EPROTO;
  }
  if (SSL_CTX_use_PrivateKey(impl_->ctx, key) != 1) {
    EVP_PKEY_free(key);
    FreeCerts(certs);
    return UV_EPROTO;
  }
  EVP_PKEY_free(key);
  // Reload path: drop the previous chain before installing the new one,
  // otherwise SSL_CTX_add_extra_chain_cert fails on a context that already
  // carries intermediates (certificate rotation returned -71).
  SSL_CTX_clear_extra_chain_certs(impl_->ctx);
  // Leaf is now referenced by the context; the rest are transferred to it as
  // the extra chain (SSL_CTX_add_extra_chain_cert takes ownership on success).
  X509_free(leaf);
  for (std::size_t i = 1; i < certs.size(); ++i) {
    if (SSL_CTX_add_extra_chain_cert(impl_->ctx, certs[i]) != 1) {
      X509_free(certs[i]);
      for (std::size_t j = i + 1; j < certs.size(); ++j) X509_free(certs[j]);
      return UV_EPROTO;
    }
  }
  if (SSL_CTX_check_private_key(impl_->ctx) != 1) {
    return UV_EPROTO;
  }
  impl_->not_after = not_after;
  return 0;
}

int TlsContext::AddCertificatePem(std::string_view server_name,
                                  std::string_view certificate_pem,
                                  std::string_view private_key_pem) {
  if (impl_ == nullptr || impl_->ctx == nullptr || impl_->options.role != TlsRole::kServer) {
    return UV_EINVAL;
  }
  const std::string name = NormalizeSni(server_name);
  if (name.empty() || certificate_pem.empty() || private_key_pem.empty()) {
    return UV_EINVAL;
  }
  std::vector<X509*> certs = ParsePemCerts(certificate_pem);
  if (certs.empty()) return UV_EINVAL;
  BIO* key_bio = BIO_new_mem_buf(private_key_pem.data(),
                                 static_cast<int>(private_key_pem.size()));
  if (key_bio == nullptr) {
    FreeCerts(certs);
    return UV_ENOMEM;
  }
  EVP_PKEY* key = PEM_read_bio_PrivateKey(key_bio, nullptr, nullptr, nullptr);
  BIO_free(key_bio);
  if (key == nullptr) {
    FreeCerts(certs);
    return UV_EINVAL;
  }
  const bool pair_ok = X509_check_private_key(certs.front(), key) == 1;
  EVP_PKEY_free(key);
  FreeCerts(certs);
  if (!pair_ok) {
    return UV_EPROTO;
  }
  impl_->sni_certs[name] = {std::string(certificate_pem), std::string(private_key_pem)};
  return 0;
}

std::int64_t TlsContext::NotAfterUnix() const noexcept {
  return impl_ != nullptr ? impl_->not_after : 0;
}

bool TlsContext::ExpiresWithin(int days, std::int64_t now_unix) const noexcept {
  if (impl_ == nullptr || impl_->not_after == 0) {
    return false;
  }
  return now_unix >= impl_->not_after - static_cast<std::int64_t>(days) * 86400;
}

bool TlsContext::ExpiringSoon(std::int64_t now_unix) const noexcept {
  return ExpiresWithin(impl_ != nullptr ? impl_->options.expiry_warning_days : 0, now_unix);
}

int TlsContext::SetCipherSuites(std::vector<std::string> cipher_list,
                                std::vector<std::string> ciphersuites) {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  if (!cipher_list.empty()) {
    std::string joined;
    for (const std::string& suite : cipher_list) {
      if (suite.empty()) return UV_EINVAL;
      if (!joined.empty()) joined.push_back(':');
      joined.append(suite);
    }
    if (SSL_CTX_set_cipher_list(impl_->ctx, joined.c_str()) != 1) {
      return UV_EPROTO;
    }
    impl_->options.cipher_list = std::move(cipher_list);
  }
  if (!ciphersuites.empty()) {
    std::string joined;
    for (const std::string& suite : ciphersuites) {
      if (suite.empty()) return UV_EINVAL;
      if (!joined.empty()) joined.push_back(':');
      joined.append(suite);
    }
    if (SSL_CTX_set_ciphersuites(impl_->ctx, joined.c_str()) != 1) {
      return UV_EPROTO;
    }
    impl_->options.ciphersuites = std::move(ciphersuites);
  }
  return 0;
}

int TlsContext::SetSessionTimeout(std::uint32_t seconds) {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  if (seconds == 0) return 0;
  SSL_CTX_set_timeout(impl_->ctx, static_cast<long>(seconds));
  impl_->options.session_timeout_seconds = seconds;
  return 0;
}

int TlsContext::AddTrustedCertificatePem(std::string_view ca_pem) {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  if (ca_pem.empty()) return UV_EINVAL;

  BIO* bio = BIO_new_mem_buf(ca_pem.data(), static_cast<int>(ca_pem.size()));
  if (bio == nullptr) return UV_ENOMEM;
  X509_STORE* store = SSL_CTX_get_cert_store(impl_->ctx);
  int added = 0;
  for (;;) {
    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    if (cert == nullptr) break;
    if (X509_STORE_add_cert(store, cert) == 1) {
      ++added;
    } else {
      // X509_R_CERT_ALREADY_IN_HASH_TABLE is success from a caller's point of
      // view: the root is trusted, just twice.
      const unsigned long e = ERR_peek_last_error();
      ERR_clear_error();
      if (ERR_GET_REASON(e) != X509_R_CERT_ALREADY_IN_HASH_TABLE) {
        X509_free(cert);
        BIO_free(bio);
        return added > 0 ? added : UV_EPROTO;
      }
    }
    X509_free(cert);
  }
  BIO_free(bio);
  ERR_clear_error();
  return added;
}

int TlsContext::UseDefaultTrustStore() {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  return SSL_CTX_set_default_verify_paths(impl_->ctx) == 1 ? 0 : UV_EPROTO;
}

int TlsContext::SetAlpnProtocols(std::vector<std::string> protocols) {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  impl_->options.alpn_protocols = std::move(protocols);
  if (impl_->options.alpn_protocols.empty()) {
    if (impl_->options.role == TlsRole::kServer) {
      SSL_CTX_set_alpn_select_cb(impl_->ctx, nullptr, nullptr);
    }
    return 0;
  }
  if (impl_->options.role == TlsRole::kClient) {
    std::string wire;
    const int rc = WireAlpnProtos(impl_->options.alpn_protocols, &wire);
    if (rc < 0) return rc;
    return SSL_CTX_set_alpn_protos(impl_->ctx,
                                   reinterpret_cast<const unsigned char*>(wire.data()),
                                   static_cast<unsigned int>(wire.size())) == 0
               ? 0
               : UV_EPROTO;
  }
  SSL_CTX_set_alpn_select_cb(impl_->ctx, &AlpnSelect, &impl_->options.alpn_protocols);
  return 0;
}

// --- stream -------------------------------------------------------------------

#if !defined(_WIN32)
namespace {

/// One-shot readiness wait on the poll handle, resumable from a coroutine.
class FdWaitAwaiter {
 public:
  FdWaitAwaiter(std::shared_ptr<Poll> poll, unsigned events)
      : poll_(std::move(poll)), events_(events) {}

  bool await_ready() const noexcept { return false; }

  void await_suspend(std::coroutine_handle<> handle) noexcept {
    handle_ = handle;
    const int rc = poll_->Start(events_, [this](int status, unsigned events) {
      status_ = status;
      fired_ = events;
      if (handle_ != nullptr) handle_.resume();
    });
    if (rc < 0) {
      status_ = rc;
      handle_.resume();
    }
  }

  Result<unsigned> await_resume() noexcept {
    if (poll_ != nullptr) poll_->Stop();
    if (status_ < 0) return Error(status_);
    return fired_;
  }

 private:
  std::shared_ptr<Poll> poll_;
  unsigned events_;
  std::coroutine_handle<> handle_{};
  int status_ = 0;
  unsigned fired_ = 0;
};

}  // namespace
#endif

namespace {

/// Per-connection ciphertext transport for OpenSSL, the same shape uSockets
/// uses: the BIO is the socket, not a buffer in front of it.
///
/// Only the read half is a transport BIO: it hands OpenSSL a view of the
/// ciphertext libuv just delivered, so a record is decrypted without first being
/// copied into a second buffer (`BIO_write` into a memory BIO was that copy).
///
/// The write half deliberately stays a memory BIO. uSockets writes each record
/// straight to the socket from its BIO write callback, but that gives up the one
/// thing that matters most here: the memory BIO merges the records of a
/// pipelined batch into a single `write`. Measured on this machine, sending per
/// record costs 1 `write` per message instead of 0.26 - about 6.5 us of syscall
/// each - and 19% of throughput. Zero copy on the write side is not worth a
/// syscall.
struct TlsBio {
  Stream* inner = nullptr;
  /// Ciphertext handed to OpenSSL but not read yet.
  const char* in = nullptr;
  std::size_t in_len = 0;
  std::size_t in_off = 0;
  std::size_t PendingIn() const { return in_len - in_off; }
};

int BioCreate(BIO* bio) {
  BIO_set_init(bio, 1);
  BIO_set_data(bio, nullptr);
  return 1;
}

int BioDestroy(BIO* bio) {
  // The state lives in the stream, not in the BIO: nothing to release here.
  BIO_set_data(bio, nullptr);
  BIO_set_init(bio, 0);
  return 1;
}

int BioRead(BIO* bio, char* dst, int length) {
  auto* state = static_cast<TlsBio*>(BIO_get_data(bio));
  if (state == nullptr || length <= 0) return 0;
  const std::size_t available = state->PendingIn();
  if (available == 0) {
    // "Would block", not EOF: EOF is what the inner stream says.
    BIO_set_flags(bio, BIO_FLAGS_SHOULD_RETRY | BIO_FLAGS_READ);
    return -1;
  }
  std::size_t take = static_cast<std::size_t>(length);
  if (take > available) take = available;
  std::memcpy(dst, state->in + state->in_off, take);
  state->in_off += take;
  return static_cast<int>(take);
}

long BioCtrl(BIO* bio, int cmd, long num, void* ptr) {
  (void)bio;
  (void)num;
  (void)ptr;
  switch (cmd) {
    case BIO_CTRL_FLUSH:
      return 1;
    case BIO_CTRL_DUP:
      return 1;
    default:
      // PENDING/WPENDING/EOF are never asked of us: the stream queries TlsBio
      // directly, and there is no buffer inside the BIO whose size it could
      // report.
      return 0;
  }
}

BIO_METHOD* CustomBioMethod() {
  static BIO_METHOD* method = [] {
    BIO_METHOD* made =
        BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "uvpp ciphertext transport");
    BIO_meth_set_read(made, BioRead);
    BIO_meth_set_ctrl(made, BioCtrl);
    BIO_meth_set_create(made, BioCreate);
    BIO_meth_set_destroy(made, BioDestroy);
    return made;
  }();
  return method;
}

}  // namespace

struct TlsStream::Impl {
  SSL* ssl = nullptr;
  BIO* rbio = nullptr;  // owned by `ssl` once SSL_set_bio ran
  BIO* wbio = nullptr;
  /// Ciphertext state for the custom BIO pair. Unused when `mem_rbio` is set.
  TlsBio bio;
  /// The read side of `direct_fd_io` keeps a memory BIO (that mode hands the
  /// read side to a socket BIO). It is opt-in and measured slower, so the fast
  /// path is not complicated for it.
  bool mem_rbio = false;

  /// Ciphertext bytes handed to OpenSSL but not yet read.
  std::size_t PendingIn() {
    if (mem_rbio) return rbio != nullptr ? static_cast<std::size_t>(BIO_ctrl_pending(rbio)) : 0;
    return bio.PendingIn();
  }
  /// Ciphertext produced by OpenSSL but not yet on the wire.
  ///
  /// The write side stays a memory BIO on purpose: it is what merges the
  /// records of a pipelined batch into a single `write`, and on this machine one
  /// syscall (about 6.5 us) is worth far more than the 4 KiB copy it costs.
  /// Sending each record inside `SSL_write` measured 1 `write` per message
  /// instead of 0.26, and -19% throughput.
  std::size_t PendingOut() {
    return wbio != nullptr ? static_cast<std::size_t>(BIO_ctrl_pending(wbio)) : 0;
  }
  /// Reused between records. A TLS record for a 4 KiB write used to allocate a
  /// fresh string per flush, which at 70k messages/s is 70k mallocs/s for no
  /// reason; the buffer keeps its capacity across records.
  std::string flush_buf;
  /// Reused merge buffer for `WriteV` (head + body become one record).
  std::string merge_buf;
  /// Plaintext awaiting encryption. Each `SSL_write` opens its own record and
  /// pays the full AEAD setup, so encrypting per WebSocket frame cost about a
  /// thousand cycles per message more than merging the batch first (uWS writes
  /// 7.2 messages per record; we wrote one). The batch is encrypted once, at
  /// flush time.
  std::string out_plain;
  /// Reused plaintext buffer for `ReadChunk`. A 4 KiB message used to allocate
  /// and zero 16 KiB here on every read, which is a large share of why encrypted
  /// throughput lagged plaintext by 40%: the buffer keeps its capacity, so a read
  /// is one decrypt and no allocation. `ReadInto()` skips it entirely.
  std::string plain_buf;
  /// Reused ciphertext buffer for `PumpCiphertext`: the inner stream appends
  /// straight into it (see `Stream::ReadInto`), then one `BIO_write` takes it.
  std::string cipher_buf;
  /// Deferred flush ("cork"). A pipelined peer sends 8 messages in one segment;
  /// encrypting and writing each reply straight away costs 8 `write()` calls for
  /// 8 records that could leave in one. The flush is therefore postponed to the
  /// first point where it is actually needed: just before the read path blocks
  /// on the socket, at the end of the event-loop iteration, and on Close.
  std::shared_ptr<Timer> flush_timer;
  bool flush_armed = false;
  /// Direct-descriptor mode: the read BIO is a socket BIO on |fd| and readiness
  /// comes from |poll_handle|. Writes keep the memory BIO so batching survives.
  std::shared_ptr<Poll> poll_handle;
  int fd = -1;
  bool fd_mode = false;
};

TlsStream::TlsStream(std::shared_ptr<Stream> inner, std::shared_ptr<TlsContext> context,
                     int* error, std::string_view server_name_override)
    : impl_(new Impl), inner_(std::move(inner)), context_(std::move(context)) {
  if (inner_ == nullptr || context_ == nullptr || context_->impl_ == nullptr ||
      context_->impl_->ctx == nullptr) {
    if (error != nullptr) *error = UV_EINVAL;
    return;
  }
  impl_->ssl = SSL_new(context_->impl_->ctx);
  if (impl_->ssl == nullptr) {
    if (error != nullptr) *error = UV_ENOMEM;
    return;
  }
  impl_->mem_rbio = context_->options().direct_fd_io;
  if (impl_->mem_rbio) {
    impl_->rbio = BIO_new(BIO_s_mem());
    impl_->wbio = BIO_new(BIO_s_mem());
    if (impl_->rbio == nullptr || impl_->wbio == nullptr) {
      if (impl_->rbio != nullptr) BIO_free(impl_->rbio);
      if (impl_->wbio != nullptr) BIO_free(impl_->wbio);
      impl_->rbio = nullptr;
      impl_->wbio = nullptr;
      SSL_free(impl_->ssl);
      impl_->ssl = nullptr;
      if (error != nullptr) *error = UV_ENOMEM;
      return;
    }
    // An empty read BIO must read as "would block", not as EOF: EOF is what the
    // inner stream says, never the buffer we have not filled yet.
    BIO_set_mem_eof_return(impl_->rbio, -1);
  } else {
    impl_->bio.inner = inner_.get();
    impl_->rbio = BIO_new(CustomBioMethod());
    impl_->wbio = BIO_new(BIO_s_mem());
    if (impl_->rbio == nullptr || impl_->wbio == nullptr) {
      if (impl_->rbio != nullptr) BIO_free(impl_->rbio);
      if (impl_->wbio != nullptr) BIO_free(impl_->wbio);
      impl_->rbio = nullptr;
      impl_->wbio = nullptr;
      SSL_free(impl_->ssl);
      impl_->ssl = nullptr;
      if (error != nullptr) *error = UV_ENOMEM;
      return;
    }
    BIO_set_data(impl_->rbio, &impl_->bio);
  }
  SSL_set_bio(impl_->ssl, impl_->rbio, impl_->wbio);
  // Deliberately not SSL_MODE_RELEASE_BUFFERS: that frees the read buffer once a
  // record is drained, so the next record pays a fresh ~17 KiB malloc. uWS does
  // not set it either.
  SSL_set_mode(impl_->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

  const TlsOptions& options = context_->options();
  if (options.role == TlsRole::kClient) {
    SSL_set_connect_state(impl_->ssl);
    // A per-stream override (the host actually dialed) wins over the shared
    // context value: a client reusing one TlsContext across hosts still needs
    // the right SNI and hostname verification for each connection.
    const std::string server_name = !server_name_override.empty()
                                        ? std::string(server_name_override)
                                        : options.server_name;
    if (!server_name.empty()) {
      // An IP literal is verified against the certificate's IP SAN and is never
      // sent as SNI (RFC 6066 §3 forbids it); a name is verified as a host name.
      unsigned char address[16];
      const bool is_ip = uv_inet_pton(AF_INET, server_name.c_str(), address) == 0 ||
                         uv_inet_pton(AF_INET6, server_name.c_str(), address) == 0;
      if (is_ip) {
        X509_VERIFY_PARAM* param = SSL_get0_param(impl_->ssl);
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        X509_VERIFY_PARAM_set1_ip_asc(param, server_name.c_str());
      } else {
        SSL_set_tlsext_host_name(impl_->ssl, server_name.c_str());
        // Hostname check inside the handshake rather than after it: a mismatch
        // must abort before any application byte is exchanged.
        SSL_set1_host(impl_->ssl, server_name.c_str());
      }
    }
    SSL_set_verify(impl_->ssl, options.verify_peer ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, nullptr);
  } else {
    SSL_set_accept_state(impl_->ssl);
    int mode = SSL_VERIFY_NONE;
    if (options.require_client_certificate) {
      mode = SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
    } else if (options.verify_peer) {
      mode = SSL_VERIFY_PEER;
    }
    SSL_set_verify(impl_->ssl, mode, nullptr);
  }

#if !defined(_WIN32)
  // Opt-in direct-descriptor read path. Only taken when the transport really
  // exposes a descriptor and no active read owns it yet: libuv returns UV_EEXIST
  // from uv_poll_init in that case, and we then keep the memory BIO. The write
  // side always stays on the memory BIO, so batching is unaffected.
  if (context_->options().direct_fd_io) {
    const int fd = inner_->NativeFd();
    if (fd >= 0) {
      int poll_error = 0;
      std::shared_ptr<Poll> poll_handle = Poll::FromFd(loop(), fd, &poll_error);
      if (poll_handle != nullptr) {
        BIO* socket_bio = BIO_new_socket(fd, BIO_NOCLOSE);
        if (socket_bio != nullptr) {
          // SSL_set_bio drops the old read BIO; the write BIO has to be kept.
          BIO_up_ref(impl_->wbio);
          SSL_set_bio(impl_->ssl, socket_bio, impl_->wbio);
          impl_->rbio = socket_bio;
          impl_->poll_handle = std::move(poll_handle);
          impl_->fd = fd;
          impl_->fd_mode = true;
        }
      }
    }
  }
#endif
  if (error != nullptr) *error = 0;
}

Task<Result<unsigned>> TlsStream::AwaitFd(unsigned events) {
#if !defined(_WIN32)
  if (impl_ == nullptr || impl_->poll_handle == nullptr) co_return Error(UV_EBADF);
  auto ready = co_await FdWaitAwaiter(impl_->poll_handle, events);
  co_return ready;
#else
  (void)events;
  co_return Error(UV_ENOSYS);
#endif
}

TlsStream::~TlsStream() {
  // The deferred-flush hook captures `this`; it must be inert before the members
  // below go away.
  if (impl_ != nullptr && impl_->flush_timer != nullptr) {
    impl_->flush_timer->Stop();
    impl_->flush_timer.reset();
  }
  if (impl_ != nullptr && impl_->ssl != nullptr) SSL_free(impl_->ssl);  // frees both BIOs
}

std::shared_ptr<TlsStream> TlsStream::Create(std::shared_ptr<Stream> inner,
                                             std::shared_ptr<TlsContext> context,
                                             int* error, std::string server_name) {
  std::shared_ptr<TlsStream> stream(new TlsStream(std::move(inner), std::move(context), error,
                                                  server_name));
  if (error != nullptr && *error != 0) return nullptr;
  return stream;
}

Task<Result<void>> TlsStream::FlushPending(CancelToken token) {
  if (!FlushPlainBuffered()) co_return Error(UV_EIO);
#if !defined(_WIN32)
  if (impl_->fd_mode) {
    // Direct descriptor: the record goes to the socket with write(2). libuv is
    // deliberately not involved here - `uv_try_write` on the inner handle would
    // arm EPOLLOUT on the very descriptor uv_poll owns.
    for (;;) {
      char* raw = nullptr;
      const long available = BIO_get_mem_data(impl_->wbio, &raw);
      if (available <= 0) co_return Result<void>{};
      const ssize_t sent = ::write(impl_->fd, raw, static_cast<std::size_t>(available));
      if (sent > 0) {
        BUF_MEM* mem = nullptr;
        if (BIO_get_mem_ptr(impl_->wbio, &mem) != 1 || mem == nullptr) co_return Result<void>{};
        const std::size_t n = static_cast<std::size_t>(sent);
        if (n >= mem->length) {
          (void)BIO_reset(impl_->wbio);
          continue;
        }
        const std::size_t left = mem->length - n;
        std::memmove(mem->data, mem->data + n, left);
        mem->length = left;
        continue;
      }
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        auto ready = co_await AwaitFd(UV_WRITABLE);
        if (!ready) co_return Error(ready.error());
        continue;
      }
      if (sent == 0) co_return Result<void>{};
      co_return Error(UV_EIO);
    }
  }
#endif
  for (;;) {
    const std::size_t pending = static_cast<std::size_t>(BIO_ctrl_pending(impl_->wbio));
    if (pending == 0) co_return Result<void>{};

    // Zero copy: a memory BIO keeps its bytes in one contiguous buffer, so the
    // record can be handed to `uv_try_write` where it already sits. Copying it
    // into `flush_buf` first cost one 4 KiB memcpy per encrypted message - a
    // measurable share of the WSS gap. Going through WriteV() here also cost
    // ~4 us per encrypted message (a uv_write_t and an event-loop turn).
    char* raw = nullptr;
    const long available = BIO_get_mem_data(impl_->wbio, &raw);
    if (available > 0) {
      const std::string_view record(raw, static_cast<std::size_t>(available));
      const int tried = inner_->TryWrite(record);
      if (tried == available) {
        // Everything went out; drop the bytes without copying them anywhere.
        (void)BIO_reset(impl_->wbio);
        continue;
      }
      if (tried < 0 && tried != UV_EAGAIN && tried != UV_ENOSYS) {
        co_return Error(tried);
      }
      // Slow path: take the whole record out of the BIO (a partial synchronous
      // write must not be re-sent), then queue what is left.
      std::string& out = impl_->flush_buf;
      if (out.size() < pending) out.resize(pending);
      const int n = BIO_read(impl_->wbio, out.data(), static_cast<int>(pending));
      if (n <= 0) co_return Result<void>{};
      const std::size_t already = tried > 0 ? static_cast<std::size_t>(tried) : 0;
      if (already >= static_cast<std::size_t>(n)) continue;
      const std::string_view rest(out.data() + already, static_cast<std::size_t>(n) - already);
      auto written = co_await inner_->Write(rest, token);
      if (!written) co_return Error(written.error());
      continue;
    }

    // Not a memory BIO (an inner transport that wraps its own): fall back.
    std::string& out = impl_->flush_buf;
    if (out.size() < pending) out.resize(pending);
    const int n = BIO_read(impl_->wbio, out.data(), static_cast<int>(pending));
    if (n <= 0) co_return Result<void>{};
    auto written = co_await inner_->Write(std::string_view(out.data(), static_cast<std::size_t>(n)),
                                          token);
    if (!written) co_return Error(written.error());
  }
}

void TlsStream::PinCiphertext() {
  if (impl_ == nullptr || impl_->mem_rbio) return;
  TlsBio& bio = impl_->bio;
  if (bio.in == nullptr || bio.PendingIn() == 0) {
    bio.in = nullptr;
    bio.in_len = 0;
    bio.in_off = 0;
    return;
  }
  // The view is about to be invalidated by the next read on the inner stream;
  // whatever the record layer has not taken yet has to move into our own buffer.
  impl_->cipher_buf.assign(bio.in + bio.in_off, bio.PendingIn());
  bio.in = impl_->cipher_buf.data();
  bio.in_len = impl_->cipher_buf.size();
  bio.in_off = 0;
}

Task<Result<void>> TlsStream::PumpCiphertext(CancelToken token) {
  // Read straight into the reused ciphertext buffer, then hand it to the read
  // BIO in one memcpy: no per-chunk `std::string` and no growth churn.
  std::string& in = impl_->cipher_buf;
  const bool prof_on = Prof().on;
  if (prof_on) ++Prof().n_pump;
  const unsigned long long t_recv = prof_on ? __builtin_ia32_rdtsc() : 0;
  // Borrowed, not appended: the record layer reads the ciphertext where libuv
  // put it, so a 4 KiB record no longer pays an extra copy before decryption.
  auto viewed = co_await inner_->ReadBorrowed(token);
  if (prof_on) Prof().recv += __builtin_ia32_rdtsc() - t_recv;
  if (!viewed) co_return Error(viewed.error());
  if (viewed->empty()) co_return Result<void>{};
  if (!impl_->mem_rbio) {
    // No copy: the read BIO reads straight out of this buffer, and it stays
    // alive until the next pump (nothing is retained past `PendingIn() == 0`).
    impl_->bio.in = viewed->data();
    impl_->bio.in_len = viewed->size();
    impl_->bio.in_off = 0;
    co_return Result<void>{};
  }
  in.assign(viewed->data(), viewed->size());
  const int wrote = BIO_write(impl_->rbio, in.data(), static_cast<int>(in.size()));
  if (wrote <= 0) {
    co_return Error(UV_ENOMEM);
  }
  co_return Result<void>{};
}

bool TlsStream::FlushPendingNow() {
  if (!FlushPlainBuffered()) return false;
  if (impl_ == nullptr || impl_->wbio == nullptr) return true;
#if !defined(_WIN32)
  if (impl_->fd_mode) {
    for (;;) {
      char* raw = nullptr;
      const long available = BIO_get_mem_data(impl_->wbio, &raw);
      if (available <= 0) return true;
      const ssize_t sent = ::write(impl_->fd, raw, static_cast<std::size_t>(available));
      if (sent > 0) {
        BUF_MEM* mem = nullptr;
        if (BIO_get_mem_ptr(impl_->wbio, &mem) != 1 || mem == nullptr) return false;
        const std::size_t n = static_cast<std::size_t>(sent);
        if (n >= mem->length) {
          (void)BIO_reset(impl_->wbio);
          continue;
        }
        const std::size_t left = mem->length - n;
        std::memmove(mem->data, mem->data + n, left);
        mem->length = left;
        continue;
      }
      return false;
    }
  }
#endif
  for (;;) {
    const long available = BIO_get_mem_data(impl_->wbio, nullptr);
    if (available <= 0) return true;
    char* raw = nullptr;
    if (BIO_get_mem_data(impl_->wbio, &raw) <= 0 || raw == nullptr) return true;
    int tried = 0;
    {
      const bool p = kTlsProf;
      TlsProfTimer t(p ? &Prof().try_write : nullptr);
      tried = inner_->TryWrite(std::string_view(raw, static_cast<std::size_t>(available)));
    }
    if (tried == available) {
      const bool p = kTlsProf;
      TlsProfTimer t(p ? &Prof().reset : nullptr);
      (void)BIO_reset(impl_->wbio);
      continue;
    }
    if (tried < 0 && tried != UV_EAGAIN && tried != UV_ENOSYS) return false;
    if (tried <= 0) return false;  // socket full: retry on the next loop turn
    // Consume exactly what left, in place: no copy of the unsent tail.
    BUF_MEM* mem = nullptr;
    if (BIO_get_mem_ptr(impl_->wbio, &mem) != 1 || mem == nullptr) return false;
    const std::size_t sent = static_cast<std::size_t>(tried);
    if (sent >= mem->length) {
      (void)BIO_reset(impl_->wbio);
      continue;
    }
    const std::size_t left = mem->length - sent;
    std::memmove(mem->data, mem->data + sent, left);
    mem->length = left;
  }
}

/// The `Stream::FlushBatchNow` contract: put the buffered plaintext on the wire
/// without suspending. Succeeding also disarms the zero-delay timer, because the
/// timer is exactly the cost this exists to dodge - `uv_timer_start` refreshes
/// the loop clock and adds a loop phase per read event.
bool TlsStream::FlushBatchNow() {
  if (impl_ == nullptr) return true;
  const bool nothing_pending =
      impl_->out_plain.empty() && impl_->PendingOut() == 0;
  if (nothing_pending) return true;
  if (!FlushPendingNow()) return false;
  if (impl_->flush_armed) {
    impl_->flush_armed = false;
    if (impl_->flush_timer != nullptr) impl_->flush_timer->Stop();
  }
  return true;
}

void TlsStream::ArmFlush(std::chrono::milliseconds delay) {
  if (impl_ == nullptr || impl_->flush_armed) return;
  auto arm = [this] { OnFlushCheck(); };
  if (impl_->flush_timer == nullptr) {
    int error = 0;
    impl_->flush_timer = Timer::Create(loop(), &error);
    if (impl_->flush_timer == nullptr) return;
  }
  impl_->flush_armed = true;
  (void)impl_->flush_timer->Start(delay, arm);
}

void TlsStream::ScheduleFlush() { ArmFlush(std::chrono::milliseconds(0)); }

void TlsStream::OnFlushCheck() {
  if (impl_ == nullptr) return;
  impl_->flush_armed = false;
  if (impl_->flush_timer != nullptr) impl_->flush_timer->Stop();
  // A zero-delay timer wakes the poll, a `uv_check` does not: a corked record
  // armed on an idle loop used to sit in `out_plain` forever, which deadlocked a
  // pipelined WSS echo (both ends asleep, empty kernel queues) at payloads large
  // enough that the peer stops sending before the reply leaves.
  // If the socket was full, retry on a short timer instead of a 0 ms one so a
  // saturated socket cannot turn this into a spin.
  if (!FlushPendingNow()) ArmFlush(std::chrono::milliseconds(1));
}

/// Nothing may be left corked while this coroutine goes to the socket to wait:
/// the peer that is waiting for the reply will not send more first.
void TlsStream::FlushBeforeWait() {
  if (impl_ == nullptr) return;
  if (impl_->out_plain.empty() && (impl_->wbio == nullptr || BIO_ctrl_pending(impl_->wbio) <= 0)) {
    return;
  }
  if (!FlushPendingNow()) ScheduleFlush();
}

Task<Result<void>> TlsStream::Handshake(CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (handshake_done_) co_return Result<void>{};

  std::unique_ptr<Deadline> deadline;
  CancelToken work = token;
  const std::chrono::milliseconds timeout = context_->options().handshake_timeout;
  if (timeout.count() > 0) {
    deadline = std::make_unique<Deadline>(loop(), timeout, token);
    work = deadline->Token();
  }
  auto map_failure = [&](int error) -> Result<void> {
    // Caller cancellation wins over the internal handshake timeout: the
    // derived Deadline is also marked cancelled when its parent token is, so
    // checking expired() first would misreport a caller deadline as ETIMEDOUT.
    if (token.cancelled()) return Error(UV_ECANCELED);
    if (deadline && deadline->expired()) return Error(UV_ETIMEDOUT);
    if (work.cancelled()) return Error(UV_ECANCELED);
    return Error(error);
  };

  for (;;) {
    ERR_clear_error();
    const int rc = SSL_do_handshake(impl_->ssl);
    PinCiphertext();
    if (rc == 1) break;
    const int ssl_error = SSL_get_error(impl_->ssl, rc);
    if (ssl_error == SSL_ERROR_WANT_WRITE) {
      auto flushed = co_await FlushPending(work);
      if (!flushed) co_return map_failure(flushed.error());
      continue;
    }
    if (ssl_error == SSL_ERROR_WANT_READ) {
      auto flushed = co_await FlushPending(work);
      if (!flushed) co_return map_failure(flushed.error());
      if (impl_->fd_mode) {
        auto ready = co_await AwaitFd(UV_READABLE);
        if (!ready) co_return map_failure(ready.error());
        continue;
      }
      // Only go back to the socket when OpenSSL has nothing buffered, otherwise
      // the remaining records are already in hand.
      if (impl_->PendingIn() == 0) {
        auto pumped = co_await PumpCiphertext(work);
        if (!pumped) co_return map_failure(pumped.error());
      }
      continue;
    }
    const int mapped = MapSslError(ssl_error);
    // Only a real failure can leave an entry behind; clearing here keeps the
    // queue empty so the next SSL_get_error still attributes correctly, and the
    // hot path pays nothing (uWS does the same).
    ERR_clear_error();
    co_return Error(mapped);
  }

  auto flushed = co_await FlushPending(work);
  if (!flushed) co_return map_failure(flushed.error());

  if (context_->options().role == TlsRole::kClient && context_->options().verify_peer &&
      SSL_get_verify_result(impl_->ssl) != X509_V_OK) {
    co_return Error(UV_EPROTO);
  }

  const unsigned char* proto = nullptr;
  unsigned int proto_len = 0;
  SSL_get0_alpn_selected(impl_->ssl, &proto, &proto_len);
  if (proto != nullptr && proto_len > 0) {
    alpn_.assign(reinterpret_cast<const char*>(proto), proto_len);
  }

  handshake_done_ = true;
  co_return Result<void>{};
}

Task<Result<std::string>> TlsStream::ReadChunk(CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (!handshake_done_) co_return Error(UV_EPROTO);

  // Reused plaintext buffer: allocated and zeroed once per stream, then resized
  // back up on demand. A WANT_READ retry reuses it as-is.
  std::string& plain = impl_->plain_buf;
  if (plain.size() < kPlaintextChunk) plain.resize(kPlaintextChunk);
  for (;;) {
    const int n = SSL_read(impl_->ssl, plain.data(), static_cast<int>(kPlaintextChunk));
    PinCiphertext();
    if (n > 0) {
      // Key update / session ticket traffic can be pending after a read; it must
      // not sit in the BIO until the next write.
      // Post-read traffic (key update, session tickets) must not sit in the BIO
      // until the next write, but it does not need a synchronous write either:
      // arming the hook lets it leave with the next batch.
      if (impl_->PendingOut() > 0) ScheduleFlush();
      co_return std::string(plain.data(), static_cast<std::size_t>(n));
    }
    const int ssl_error = SSL_get_error(impl_->ssl, n);
    if (ssl_error == SSL_ERROR_WANT_WRITE) {
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      continue;
    }
    if (ssl_error == SSL_ERROR_WANT_READ) {
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      if (impl_->fd_mode) {
        FlushBeforeWait();
        auto ready = co_await AwaitFd(UV_READABLE);
        if (!ready) co_return Error(ready.error());
      } else {
        FlushBeforeWait();
        auto pumped = co_await PumpCiphertext(token);
        if (!pumped) co_return Error(pumped.error());
      }
      continue;
    }
    const int mapped = MapSslError(ssl_error);
    // Only a real failure can leave an entry behind; clearing here keeps the
    // queue empty so the next SSL_get_error still attributes correctly, and the
    // hot path pays nothing (uWS does the same).
    ERR_clear_error();
    co_return Error(mapped);
  }
}

Task<Result<std::size_t>> TlsStream::ReadInto(std::string& dst, CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (!handshake_done_) co_return Error(UV_EPROTO);

  std::string& plain = impl_->plain_buf;
  if (plain.size() < kPlaintextChunk) plain.resize(kPlaintextChunk);
  const std::size_t before = dst.size();
  for (;;) {
    // No ERR_clear_error() here: every failure path below clears the queue, so
    // it is already empty on entry. Clearing it once per record cost 0.036 us
    // per echo message - 3.6% of the WSS user time - for nothing.
    int n = 0;
    {
      const bool p = kTlsProf;
      TlsProfTimer t(p ? &Prof().ssl_read : nullptr);
      n = SSL_read(impl_->ssl, plain.data(), static_cast<int>(kPlaintextChunk));
      if (p) ++Prof().n_read;
    }
    PinCiphertext();
    if (n > 0) {
      {
        const bool p = kTlsProf;
        TlsProfTimer t(p ? &Prof().dst_append : nullptr);
        dst.append(plain.data(), static_cast<std::size_t>(n));
      }
      // Drain every record already sitting in the read BIO. `SSL_read` returns
      // one record at a time, so a pipelined peer that sent 8 messages in one
      // TCP segment would otherwise cost 8 full await round-trips to the caller
      // while plain TCP hands all 32 KiB over in a single `ReadInto`. Draining
      // here adds no latency: it only consumes ciphertext that has already
      // arrived, and stops as soon as the BIO is empty.
      for (;;) {
        long avail = 0;
        {
          const bool p = kTlsProf;
          TlsProfTimer t(p ? &Prof().pend : nullptr);
          avail = static_cast<long>(impl_->PendingIn());
        }
        if (avail <= 0) break;
        int more = 0;
        {
          const bool p = kTlsProf;
          TlsProfTimer t(p ? &Prof().ssl_read : nullptr);
          more = SSL_read(impl_->ssl, plain.data(), static_cast<int>(kPlaintextChunk));
          if (p) ++Prof().n_read;
        }
        PinCiphertext();
        if (more <= 0) break;  // WANT_READ/WANT_WRITE: the next call resumes.
        {
          const bool p = kTlsProf;
          TlsProfTimer t(p ? &Prof().dst_append : nullptr);
          dst.append(plain.data(), static_cast<std::size_t>(more));
        }
      }
      if (impl_->PendingOut() > 0 || !impl_->out_plain.empty()) ScheduleFlush();
      co_return dst.size() - before;
    }
    const int ssl_error = SSL_get_error(impl_->ssl, n);
    if (ssl_error == SSL_ERROR_WANT_WRITE) {
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      continue;
    }
    if (ssl_error == SSL_ERROR_WANT_READ) {
      // Never park the reader inside a write: the pending bytes here are only
      // incidental outbound traffic (key update, tickets) and the reply to what
      // was just read. `FlushPending` suspends on a partial `TryWrite`, and a
      // pipelined peer that is blocked writing its next message is not reading -
      // the two then wait for each other forever. Best effort now, timer later.
      FlushBeforeWait();
      if (impl_->fd_mode) {
        auto ready = co_await AwaitFd(UV_READABLE);
        if (!ready) co_return Error(ready.error());
      } else {
        auto pumped = co_await PumpCiphertext(token);
        if (!pumped) co_return Error(pumped.error());
      }
      continue;
    }
    const int mapped = MapSslError(ssl_error);
    // Only a real failure can leave an entry behind; clearing here keeps the
    // queue empty so the next SSL_get_error still attributes correctly, and the
    // hot path pays nothing (uWS does the same).
    ERR_clear_error();
    co_return Error(mapped);
  }
}

Task<Result<std::string_view>> TlsStream::ReadBorrowed(CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (!handshake_done_) co_return Error(UV_EPROTO);

  std::string& plain = impl_->plain_buf;
  if (plain.size() < kPlaintextChunk) plain.resize(kPlaintextChunk);
  // A view into |plain| is only safe while nothing reallocates it, and the
  // caller may hold it across a write (never across a read). Growth is done
  // here, before anything is handed out, so a returned view stays put for the
  // whole life of this call's frame.
  for (;;) {
    int n = 0;
    {
      const bool p = kTlsProf;
      TlsProfTimer t(p ? &Prof().ssl_read : nullptr);
      n = SSL_read(impl_->ssl, plain.data(), static_cast<int>(plain.size()));
      if (p) ++Prof().n_read;
    }
    PinCiphertext();
    if (n > 0) {
      std::size_t total = static_cast<std::size_t>(n);
      // Drain whatever else is already decrypted-able in the read BIO, so a
      // pipelined peer's 8 frames arrive as one view instead of 8 round trips.
      // Stops the moment the BIO is empty, so it adds no latency.
      for (;;) {
        if (impl_->PendingIn() <= 0) break;
        if (total + kPlaintextChunk > plain.size()) {
          const std::size_t next = std::min(kMaxPlainDrain, plain.size() * 2);
          if (next <= plain.size() || total >= next) break;  // drain cap reached
          plain.resize(next);
        }
        const int more = SSL_read(impl_->ssl, plain.data() + total,
                                  static_cast<int>(plain.size() - total));
        PinCiphertext();
        if (more <= 0) break;  // WANT_READ/WANT_WRITE: the next call resumes.
        total += static_cast<std::size_t>(more);
      }
      if (impl_->PendingOut() > 0 || !impl_->out_plain.empty()) ScheduleFlush();
      co_return std::string_view(plain.data(), total);
    }
    const int ssl_error = SSL_get_error(impl_->ssl, n);
    if (ssl_error == SSL_ERROR_WANT_WRITE) {
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      continue;
    }
    if (ssl_error == SSL_ERROR_WANT_READ) {
      // Same rule as `ReadInto()`: never park the reader inside a write.
      FlushBeforeWait();
      if (impl_->fd_mode) {
        auto ready = co_await AwaitFd(UV_READABLE);
        if (!ready) co_return Error(ready.error());
      } else {
        auto pumped = co_await PumpCiphertext(token);
        if (!pumped) co_return Error(pumped.error());
      }
      continue;
    }
    const int mapped = MapSslError(ssl_error);
    ERR_clear_error();
    co_return Error(mapped);
  }
}

Task<Result<std::size_t>> TlsStream::WriteSome(const char* data, std::size_t size,
                                               CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (!handshake_done_) co_return Error(UV_EPROTO);

  if (!impl_->out_plain.empty()) {
    auto flushed = co_await FlushPending(token);
    if (!flushed) co_return Error(flushed.error());
  }

  std::size_t offset = 0;
  while (offset < size) {
    const std::size_t remaining = size - offset;
    const int chunk = static_cast<int>(std::min<std::size_t>(remaining, 1u << 30));
    const int n = SSL_write(impl_->ssl, data + offset, chunk);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      // Cork: with pipelining the peer sends N messages in one segment and each
      // reply is encrypted into its own record. Flushing per record costs one
      // write() and possibly one loop turn per message; holding them until the
      // read path blocks, the loop turn ends, or the buffer crosses the eager
      // threshold turns N writes into one.
      if (impl_->PendingOut() >= kEagerFlushBytes) {
        auto flushed = co_await FlushPending(token);
        if (!flushed) co_return Error(flushed.error());
      } else {
        ScheduleFlush();
      }
      continue;
    }
    const int ssl_error = SSL_get_error(impl_->ssl, n);
    if (ssl_error == SSL_ERROR_WANT_WRITE) {
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      continue;
    }
    if (ssl_error == SSL_ERROR_WANT_READ) {
      // Renegotiation / key update in the middle of a write.
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      if (impl_->fd_mode) {
        auto ready = co_await AwaitFd(UV_READABLE);
        if (!ready) co_return Error(ready.error());
      } else {
        auto pumped = co_await PumpCiphertext(token);
        if (!pumped) co_return Error(pumped.error());
      }
      continue;
    }
    const int mapped = MapSslError(ssl_error);
    // Only a real failure can leave an entry behind; clearing here keeps the
    // queue empty so the next SSL_get_error still attributes correctly, and the
    // hot path pays nothing (uWS does the same).
    ERR_clear_error();
    co_return Error(mapped);
  }
  co_return offset;
}

Task<Result<std::size_t>> TlsStream::WriteV(std::span<const std::string_view> parts,
                                            CancelToken token) {
  auto writable = co_await AwaitWritable(token);
  if (!writable) co_return Error(writable.error());

  std::size_t total = 0;
  for (const std::string_view part : parts) total += part.size();
  if (total == 0) co_return std::size_t{0};

  // One record for head + body: two SSL_write calls would emit two TLS records
  // (+29 bytes of header each) and two socket writes. The merge buffer is kept
  // across calls; `WriteSome` consumes it synchronously up to the first suspend.
  std::string& merged = impl_->merge_buf;
  merged.clear();
  if (merged.capacity() < total) merged.reserve(total);
  for (const std::string_view part : parts) merged.append(part.data(), part.size());
  auto awaited = co_await WriteSome(merged.data(), merged.size(), token);
  co_return awaited;
}

int TlsStream::TryAppendParts(std::span<const std::string_view> parts) {
  if (impl_ == nullptr || impl_->ssl == nullptr) return UV_EINVAL;
  if (!handshake_done_) return UV_EPROTO;
  std::size_t total = 0;
  for (const std::string_view part : parts) total += part.size();
  if (total == 0) return 0;
  const std::size_t held = impl_->PendingOut();
  if (held + total >= kEagerFlushBytes) return UV_EAGAIN;

  // Two segments must still become one TLS record: two SSL_write calls would add
  // a record header and tag each (+29 bytes) and cost a second encrypt. The merge
  // buffer is the same one WriteV uses, so capacity is already there.
  // Only buffer here: the flush encrypts the whole batch as one record, which
  // is what uWebSockets does with its cork buffer. Encrypting per frame opened
  // a record per message (+29 bytes) and repeated the AEAD setup 8 times.
  std::string& plan = impl_->out_plain;
  if (plan.size() + total >= kEagerFlushBytes) return UV_EAGAIN;
  {
    const bool p = kTlsProf;
    TlsProfTimer t(p ? &Prof().out_append : nullptr);
    for (const std::string_view part : parts) plan.append(part.data(), part.size());
  }
  ScheduleFlush();
  return static_cast<int>(total);
}

bool TlsStream::FlushPlainBuffered() {
  std::string& plan = impl_->out_plain;
  if (plan.empty()) return true;
  std::size_t done = 0;
  while (done < plan.size()) {
    int n = 0;
    {
      const bool p = kTlsProf;
      TlsProfTimer t(p ? &Prof().ssl_write : nullptr);
      n = SSL_write(impl_->ssl, plan.data() + done, static_cast<int>(plan.size() - done));
      if (p) ++Prof().n_flush;
    }
    if (n <= 0) {
      ERR_clear_error();
      // Keep whatever is left corked; the caller retries on the flush timer.
      plan.erase(0, done);
      return false;
    }
    // A TLS record carries at most 2^14 bytes of plaintext, and with
    // SSL_MODE_ENABLE_PARTIAL_WRITE set `SSL_write` returns that cap instead of
    // writing everything. Ignoring the return value (and clearing the buffer)
    // silently dropped the tail of the corked batch: one record's worth left the
    // process, the rest of the message never did, and the peer saw a truncated
    // frame. Everything at or above 16 KiB in flight hit it.
    done += static_cast<std::size_t>(n);
  }
  plan.clear();
  return true;
}

Task<Result<std::size_t>> TlsStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                 std::string_view slice, CancelToken token) {
  if (owner == nullptr) co_return Error(UV_EINVAL);
  auto writable = co_await AwaitWritable(token);
  if (!writable) co_return Error(writable.error());

  const std::string_view whole = owner->View();
  std::string_view view = slice.empty() ? whole : slice;
  const auto base = reinterpret_cast<std::uintptr_t>(whole.data());
  const auto at = reinterpret_cast<std::uintptr_t>(view.data());
  if (whole.empty() || at < base || at - base > whole.size() ||
      view.size() > whole.size() - (at - base)) {
    co_return Error(UV_EINVAL);
  }
  auto awaited = co_await WriteSome(view.data(), view.size(), token);
  co_return awaited;
}

Loop* TlsStream::loop() const noexcept { return inner_->loop(); }

bool TlsStream::IsOpen() const noexcept { return inner_->IsOpen(); }

std::string TlsStream::LocalName() const { return inner_->LocalName(); }

std::string TlsStream::PeerName() const { return inner_->PeerName(); }

// TLS wraps a transport, it does not have an address of its own: the endpoints
// are the ones underneath, so protocol code above TLS sees the same answer.
Endpoint TlsStream::local_endpoint() const { return inner_->local_endpoint(); }

Endpoint TlsStream::peer_endpoint() const { return inner_->peer_endpoint(); }

std::size_t TlsStream::WriteQueueSize() const noexcept {
  // Corked records count as queued: a watermark check that ignored them would
  // report an empty queue while up to kEagerFlushBytes are still held back.
  std::size_t held = 0;
  if (impl_ != nullptr && impl_->wbio != nullptr) {
    const long pending = BIO_ctrl_pending(impl_->wbio);
    if (pending > 0) held = static_cast<std::size_t>(pending);
  }
  if (impl_ != nullptr) held += impl_->out_plain.size();
  return inner_->WriteQueueSize() + held;
}

Task<Result<void>> TlsStream::Drain(std::size_t low, CancelToken token) {
  // Records held back by the deferred flush are not in the inner queue yet, so
  // draining the inner stream alone would return while replies are still corked.
  auto flushed = co_await FlushPending(token);
  if (!flushed) co_return Error(flushed.error());
  auto awaited = co_await inner_->Drain(low, token);
  co_return awaited;
}

Task<Result<void>> TlsStream::Shutdown(CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (!FlushPlainBuffered()) co_return Error(UV_EIO);
  if (handshake_done_) {
    ERR_clear_error();
    const int rc = SSL_shutdown(impl_->ssl);
    if (rc < 0) {
      const int ssl_error = SSL_get_error(impl_->ssl, rc);
      // A peer that vanished (or a half close that still owes us its close_notify)
      // is not worth failing the shutdown for: the FIN below is what the caller
      // asked for, and a peer that broke the connection is already gone.
      const bool tolerated = ssl_error == SSL_ERROR_WANT_READ ||
                             ssl_error == SSL_ERROR_WANT_WRITE ||
                             ssl_error == SSL_ERROR_SYSCALL ||
                             ssl_error == SSL_ERROR_ZERO_RETURN;
      if (!tolerated) {
        auto flushed = co_await FlushPending(token);
        if (!flushed) co_return Error(flushed.error());
        const int mapped = MapSslError(ssl_error);
    // Only a real failure can leave an entry behind; clearing here keeps the
    // queue empty so the next SSL_get_error still attributes correctly, and the
    // hot path pays nothing (uWS does the same).
    ERR_clear_error();
    co_return Error(mapped);
      }
    }
    // `rc == 0` means our close_notify is queued but the peer has not answered;
    // sending it now and closing the transport is the graceful half close.
    auto flushed = co_await FlushPending(token);
    if (!flushed) co_return Error(flushed.error());
  }
  auto inner_result = co_await inner_->Shutdown(token);
  co_return inner_result;
}

Task<Result<void>> TlsStream::WaitClosed(CancelToken token) {
  auto awaited = co_await inner_->WaitClosed(token);
  co_return awaited;
}

void TlsStream::Close() noexcept {
  // Anything still corked has to leave now: Close cannot suspend, so this is a
  // best-effort TryWrite of whatever the write BIO holds.
  (void)FlushPendingNow();
  inner_->Close();
}

}  // namespace uvpp

#endif  // UVPP_HAS_TLS
