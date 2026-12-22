// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "uvpp/tls.h"

#if defined(UVPP_HAS_TLS)

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "uvpp/buffer.h"

namespace uvpp {

namespace {

/// Plaintext pulled out of `SSL_read` at a time. One TLS record is ~16 KiB, so
/// this is one record per syscall in the common case.
constexpr std::size_t kPlaintextChunk = 16 * 1024;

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

struct TlsContext::Impl {
  TlsOptions options;
  SSL_CTX* ctx = nullptr;
};

TlsContext::TlsContext(TlsOptions options, int* error) : impl_(new Impl) {
  impl_->options = std::move(options);
  impl_->ctx = SSL_CTX_new(impl_->options.role == TlsRole::kClient ? TLS_client_method()
                                                                 : TLS_server_method());
  if (impl_->ctx == nullptr) {
    if (error != nullptr) *error = UV_ENOMEM;
    return;
  }
  SSL_CTX_set_min_proto_version(impl_->ctx, TLS1_2_VERSION);
  SSL_CTX_set_options(impl_->ctx, SSL_OP_NO_COMPRESSION);
  SSL_CTX_set_mode(impl_->ctx, SSL_MODE_RELEASE_BUFFERS);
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
  std::shared_ptr<TlsContext> context(new TlsContext(std::move(options), error));
  if (error != nullptr && *error != 0) return nullptr;
  return context;
}

const TlsOptions& TlsContext::options() const noexcept { return impl_->options; }

int TlsContext::UseCertificatePem(std::string_view certificate_pem,
                                  std::string_view private_key_pem) {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  if (certificate_pem.empty() || private_key_pem.empty()) return UV_EINVAL;

  BIO* cert_bio = BIO_new_mem_buf(certificate_pem.data(),
                                  static_cast<int>(certificate_pem.size()));
  if (cert_bio == nullptr) return UV_ENOMEM;
  X509* cert = PEM_read_bio_X509(cert_bio, nullptr, nullptr, nullptr);
  BIO_free(cert_bio);
  if (cert == nullptr) return UV_EINVAL;
  const int cert_rc = SSL_CTX_use_certificate(impl_->ctx, cert) == 1 ? 0 : UV_EPROTO;
  X509_free(cert);
  if (cert_rc < 0) return cert_rc;

  BIO* key_bio = BIO_new_mem_buf(private_key_pem.data(),
                                 static_cast<int>(private_key_pem.size()));
  if (key_bio == nullptr) return UV_ENOMEM;
  EVP_PKEY* key = PEM_read_bio_PrivateKey(key_bio, nullptr, nullptr, nullptr);
  BIO_free(key_bio);
  if (key == nullptr) return UV_EINVAL;
  const int key_rc = SSL_CTX_use_PrivateKey(impl_->ctx, key) == 1 ? 0 : UV_EPROTO;
  EVP_PKEY_free(key);
  if (key_rc < 0) return key_rc;

  return SSL_CTX_check_private_key(impl_->ctx) == 1 ? 0 : UV_EPROTO;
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

struct TlsStream::Impl {
  SSL* ssl = nullptr;
  BIO* rbio = nullptr;  // owned by `ssl` once SSL_set_bio ran
  BIO* wbio = nullptr;
};

TlsStream::TlsStream(std::shared_ptr<Stream> inner, std::shared_ptr<TlsContext> context,
                     int* error)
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
  SSL_set_bio(impl_->ssl, impl_->rbio, impl_->wbio);
  SSL_set_mode(impl_->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER |
                               SSL_MODE_RELEASE_BUFFERS);

  const TlsOptions& options = context_->options();
  if (options.role == TlsRole::kClient) {
    SSL_set_connect_state(impl_->ssl);
    if (!options.server_name.empty()) {
      // An IP literal is verified against the certificate's IP SAN and is never
      // sent as SNI (RFC 6066 §3 forbids it); a name is verified as a host name.
      unsigned char address[16];
      const bool is_ip = uv_inet_pton(AF_INET, options.server_name.c_str(), address) == 0 ||
                         uv_inet_pton(AF_INET6, options.server_name.c_str(), address) == 0;
      if (is_ip) {
        X509_VERIFY_PARAM* param = SSL_get0_param(impl_->ssl);
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        X509_VERIFY_PARAM_set1_ip_asc(param, options.server_name.c_str());
      } else {
        SSL_set_tlsext_host_name(impl_->ssl, options.server_name.c_str());
        // Hostname check inside the handshake rather than after it: a mismatch
        // must abort before any application byte is exchanged.
        SSL_set1_host(impl_->ssl, options.server_name.c_str());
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
  if (error != nullptr) *error = 0;
}

TlsStream::~TlsStream() {
  if (impl_ != nullptr && impl_->ssl != nullptr) SSL_free(impl_->ssl);  // frees both BIOs
}

std::shared_ptr<TlsStream> TlsStream::Create(std::shared_ptr<Stream> inner,
                                             std::shared_ptr<TlsContext> context,
                                             int* error) {
  std::shared_ptr<TlsStream> stream(
      new TlsStream(std::move(inner), std::move(context), error));
  if (error != nullptr && *error != 0) return nullptr;
  return stream;
}

Task<Result<void>> TlsStream::FlushPending(CancelToken token) {
  for (;;) {
    const std::size_t pending = static_cast<std::size_t>(BIO_ctrl_pending(impl_->wbio));
    if (pending == 0) co_return Result<void>{};
    std::string out(pending, '\0');
    const int n = BIO_read(impl_->wbio, out.data(), static_cast<int>(pending));
    if (n <= 0) co_return Result<void>{};
    out.resize(static_cast<std::size_t>(n));
    auto written = co_await inner_->Write(out, token);
    if (!written) co_return Error(written.error());
  }
}

Task<Result<void>> TlsStream::PumpCiphertext(CancelToken token) {
  auto chunk = co_await inner_->Read(token);
  if (!chunk) co_return Error(chunk.error());
  if (chunk->empty()) co_return Result<void>{};
  if (BIO_write(impl_->rbio, chunk->data(), static_cast<int>(chunk->size())) <= 0) {
    co_return Error(UV_ENOMEM);
  }
  co_return Result<void>{};
}

Task<Result<void>> TlsStream::Handshake(CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (handshake_done_) co_return Result<void>{};

  for (;;) {
    ERR_clear_error();
    const int rc = SSL_do_handshake(impl_->ssl);
    if (rc == 1) break;
    const int ssl_error = SSL_get_error(impl_->ssl, rc);
    if (ssl_error == SSL_ERROR_WANT_WRITE) {
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      continue;
    }
    if (ssl_error == SSL_ERROR_WANT_READ) {
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      // Only go back to the socket when OpenSSL has nothing buffered, otherwise
      // the remaining records are already in hand.
      if (BIO_ctrl_pending(impl_->rbio) == 0) {
        auto pumped = co_await PumpCiphertext(token);
        if (!pumped) co_return Error(pumped.error());
      }
      continue;
    }
    co_return Error(MapSslError(ssl_error));
  }

  auto flushed = co_await FlushPending(token);
  if (!flushed) co_return Error(flushed.error());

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

Task<Result<std::string>> TlsStream::Read(CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (!handshake_done_) co_return Error(UV_EPROTO);

  // Hoisted: a WANT_READ retry must not allocate (and zero) 16 KiB again.
  std::string chunk(kPlaintextChunk, '\0');
  for (;;) {
    ERR_clear_error();
    const int n = SSL_read(impl_->ssl, chunk.data(), static_cast<int>(chunk.size()));
    if (n > 0) {
      chunk.resize(static_cast<std::size_t>(n));
      // Key update / session ticket traffic can be pending after a read; it must
      // not sit in the BIO until the next write.
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
      co_return chunk;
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
      auto pumped = co_await PumpCiphertext(token);
      if (!pumped) co_return Error(pumped.error());
      continue;
    }
    co_return Error(MapSslError(ssl_error));
  }
}

Task<Result<std::size_t>> TlsStream::WriteSome(const char* data, std::size_t size,
                                               CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
  if (!handshake_done_) co_return Error(UV_EPROTO);

  std::size_t offset = 0;
  while (offset < size) {
    const std::size_t remaining = size - offset;
    const int chunk = static_cast<int>(std::min<std::size_t>(remaining, 1u << 30));
    ERR_clear_error();
    const int n = SSL_write(impl_->ssl, data + offset, chunk);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      auto flushed = co_await FlushPending(token);
      if (!flushed) co_return Error(flushed.error());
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
      auto pumped = co_await PumpCiphertext(token);
      if (!pumped) co_return Error(pumped.error());
      continue;
    }
    co_return Error(MapSslError(ssl_error));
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

  std::string merged;
  merged.reserve(total);
  for (const std::string_view part : parts) merged.append(part.data(), part.size());
  co_return co_await WriteSome(merged.data(), merged.size(), token);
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
  co_return co_await WriteSome(view.data(), view.size(), token);
}

Loop* TlsStream::loop() const noexcept { return inner_->loop(); }

bool TlsStream::IsOpen() const noexcept { return inner_->IsOpen(); }

std::string TlsStream::LocalName() const { return inner_->LocalName(); }

std::string TlsStream::PeerName() const { return inner_->PeerName(); }

// TLS wraps a transport, it does not have an address of its own: the endpoints
// are the ones underneath, so protocol code above TLS sees the same answer.
Endpoint TlsStream::local_endpoint() const { return inner_->local_endpoint(); }

Endpoint TlsStream::peer_endpoint() const { return inner_->peer_endpoint(); }

std::size_t TlsStream::WriteQueueSize() const noexcept { return inner_->WriteQueueSize(); }

Task<Result<void>> TlsStream::Drain(std::size_t low, CancelToken token) {
  co_return co_await inner_->Drain(low, token);
}

Task<Result<void>> TlsStream::Shutdown(CancelToken token) {
  if (impl_ == nullptr || impl_->ssl == nullptr) co_return Error(UV_EINVAL);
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
        co_return Error(MapSslError(ssl_error));
      }
    }
    // `rc == 0` means our close_notify is queued but the peer has not answered;
    // sending it now and closing the transport is the graceful half close.
    auto flushed = co_await FlushPending(token);
    if (!flushed) co_return Error(flushed.error());
  }
  co_return co_await inner_->Shutdown(token);
}

Task<Result<void>> TlsStream::WaitClosed(CancelToken token) {
  co_return co_await inner_->WaitClosed(token);
}

void TlsStream::Close() noexcept { inner_->Close(); }

}  // namespace uvpp

#endif  // UVPP_HAS_TLS
