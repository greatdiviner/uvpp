// uvpp - optional DTLS 1.2 datagram security session over OpenSSL.
// SPDX-License-Identifier: MIT

#include <uvpp/transport/dtls.h>

#if defined(UVPP_HAS_DTLS) && UVPP_HAS_DTLS

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <uvpp/core/go.h>
#include <uvpp/core/timer.h>

namespace uvpp {

namespace {

constexpr std::uint32_t kMinDatagramBytes = 256;
constexpr std::uint32_t kMaxDatagramBytes = 16384;
constexpr std::size_t kMaxInboundQueue = 1024;
constexpr std::size_t kMaxPskKey = 256;
constexpr std::size_t kMaxOutboundQueue = 1024;
constexpr std::uint32_t kMaxHandshakeTimeoutMs = 600000;

int MapSslError(int ssl_error, SSL* ssl) {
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
      if (ssl != nullptr && SSL_get_verify_result(ssl) != X509_V_OK) {
        return UV_EACCES;
      }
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

int AlpnSelect(SSL* /*ssl*/, const unsigned char** out, unsigned char* outlen,
               const unsigned char* client, unsigned int client_len, void* arg) {
  const auto* prefs = static_cast<const std::vector<std::string>*>(arg);
  if (prefs == nullptr) return SSL_TLSEXT_ERR_NOACK;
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

const std::string& PskDefaultCipherList() {
  static const std::string kList = "PSK-AES128-GCM-SHA256:PSK-AES256-GCM-SHA384";
  return kList;
}

const std::string& CertDefaultCipherList() {
  static const std::string kList = "HIGH:!aNULL:!MD5:!RC4";
  return kList;
}

int ContextExIndex() {
  static const int kIndex =
      CRYPTO_get_ex_new_index(CRYPTO_EX_INDEX_SSL, 0, nullptr, nullptr, nullptr, nullptr);
  return kIndex;
}

unsigned int PskClientCallback(SSL* ssl, const char* /*hint*/, char* identity,
                               unsigned int max_identity_len, unsigned char* psk,
                               unsigned int max_psk_len) {
  auto* ctx = static_cast<DtlsContext*>(SSL_get_ex_data(ssl, ContextExIndex()));
  if (ctx == nullptr || !ctx->has_psk()) return 0;
  const DtlsPsk& cred = ctx->options().psk;
  if (cred.identity.size() + 1 > max_identity_len || cred.key.size() > max_psk_len) {
    return 0;
  }
  std::memcpy(identity, cred.identity.data(), cred.identity.size());
  identity[cred.identity.size()] = '\0';
  std::memcpy(psk, cred.key.data(), cred.key.size());
  return static_cast<unsigned int>(cred.key.size());
}

unsigned int PskServerCallback(SSL* ssl, const char* identity, unsigned char* psk,
                               unsigned int max_psk_len) {
  auto* ctx = static_cast<DtlsContext*>(SSL_get_ex_data(ssl, ContextExIndex()));
  if (ctx == nullptr || !ctx->has_psk() || identity == nullptr) return 0;
  const DtlsPsk& cred = ctx->options().psk;
  const std::string_view got(identity);
  if (got.size() != cred.identity.size() ||
      CRYPTO_memcmp(got.data(), cred.identity.data(), got.size()) != 0) {
    return 0;
  }
  if (cred.key.size() > max_psk_len) return 0;
  std::memcpy(psk, cred.key.data(), cred.key.size());
  return static_cast<unsigned int>(cred.key.size());
}

// --- custom datagram BIO ------------------------------------------------------

struct DtlsBioState {
  std::deque<std::vector<std::uint8_t>> inbound;
  std::deque<std::vector<std::uint8_t>> outbound;
  std::size_t max_inbound = 64;
  long mtu = 1200;
};

int BioCreate(BIO* b) {
  BIO_set_init(b, 1);
  BIO_set_data(b, nullptr);
  BIO_set_flags(b, 0);
  return 1;
}

int BioDestroy(BIO* b) {
  if (b == nullptr) return 0;
  BIO_set_data(b, nullptr);
  BIO_set_init(b, 0);
  return 1;
}

int BioRead(BIO* b, char* out, int outl) {
  auto* state = static_cast<DtlsBioState*>(BIO_get_data(b));
  BIO_clear_retry_flags(b);
  if (state == nullptr || out == nullptr || outl <= 0 || state->inbound.empty()) {
    BIO_set_retry_read(b);
    return -1;
  }
  std::vector<std::uint8_t> datagram = std::move(state->inbound.front());
  state->inbound.pop_front();
  const std::size_t n = std::min<std::size_t>(datagram.size(), static_cast<std::size_t>(outl));
  std::memcpy(out, datagram.data(), n);
  return static_cast<int>(n);
}

int BioWrite(BIO* b, const char* in, int inl) {
  auto* state = static_cast<DtlsBioState*>(BIO_get_data(b));
  BIO_clear_retry_flags(b);
  if (state == nullptr || inl < 0 || (inl > 0 && in == nullptr)) return -1;
  if (inl == 0) return 0;
  if (state->outbound.size() >= kMaxOutboundQueue) {
    BIO_set_retry_write(b);
    return -1;
  }
  state->outbound.emplace_back(reinterpret_cast<const std::uint8_t*>(in),
                               reinterpret_cast<const std::uint8_t*>(in) + inl);
  return inl;
}

long BioCtrl(BIO* b, int cmd, long num, void* /*ptr*/) {
  auto* state = static_cast<DtlsBioState*>(BIO_get_data(b));
  switch (cmd) {
    case BIO_CTRL_FLUSH:
      return 1;
    case BIO_CTRL_DGRAM_QUERY_MTU:
    case BIO_CTRL_DGRAM_GET_MTU:
      return state != nullptr ? state->mtu : 0;
    case BIO_CTRL_DGRAM_SET_MTU:
      if (state != nullptr && num > 0) state->mtu = num;
      return 1;
    case BIO_CTRL_DGRAM_GET_FALLBACK_MTU:
      return state != nullptr ? state->mtu : 0;
    case BIO_CTRL_PENDING:
    case BIO_CTRL_WPENDING:
    case BIO_CTRL_DGRAM_GET_PEER:
    case BIO_CTRL_DGRAM_SET_PEER:
    case BIO_CTRL_DGRAM_SET_CONNECTED:
    default:
      return 0;
  }
}

BIO_METHOD* DatagramBioMethod() {
  static BIO_METHOD* method = []() -> BIO_METHOD* {
    BIO_METHOD* m = BIO_meth_new(BIO_TYPE_SOURCE_SINK, "uvpp_dtls_datagram");
    if (m == nullptr) return nullptr;
    BIO_meth_set_create(m, &BioCreate);
    BIO_meth_set_destroy(m, &BioDestroy);
    BIO_meth_set_read(m, &BioRead);
    BIO_meth_set_write(m, &BioWrite);
    BIO_meth_set_ctrl(m, &BioCtrl);
    return m;
  }();
  return method;
}

}  // namespace

// --- context ------------------------------------------------------------------

struct DtlsContext::Impl {
  DtlsOptions options;
  SSL_CTX* ctx = nullptr;
  int init_error = 0;
  bool has_certificate = false;
  bool has_psk = false;
};

DtlsContext::DtlsContext(DtlsOptions options) : impl_(new Impl) {
  impl_->options = std::move(options);
  impl_->has_psk = !impl_->options.psk.identity.empty();
  impl_->ctx = SSL_CTX_new(impl_->options.role == DtlsRole::kClient ? DTLS_client_method()
                                                                   : DTLS_server_method());
  if (impl_->ctx == nullptr) {
    impl_->init_error = UV_ENOMEM;
    return;
  }
  SSL_CTX_set_min_proto_version(impl_->ctx, DTLS1_2_VERSION);
  SSL_CTX_set_max_proto_version(impl_->ctx, DTLS1_2_VERSION);
  SSL_CTX_set_options(impl_->ctx, SSL_OP_NO_COMPRESSION);
  SSL_CTX_set_mode(impl_->ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_RELEASE_BUFFERS);

  int verify_mode = SSL_VERIFY_NONE;
  if (impl_->options.role == DtlsRole::kClient) {
    if (impl_->options.verify_peer && !impl_->has_psk) verify_mode = SSL_VERIFY_PEER;
  } else {
    if (impl_->options.verify_peer || impl_->options.require_client_certificate) {
      verify_mode = SSL_VERIFY_PEER;
    }
    if (impl_->options.require_client_certificate) {
      verify_mode |= SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
    }
  }
  SSL_CTX_set_verify(impl_->ctx, verify_mode, nullptr);

  if (!impl_->options.alpn_protocols.empty()) {
    if (impl_->options.role == DtlsRole::kClient) {
      std::string wire;
      const int rc = WireAlpnProtos(impl_->options.alpn_protocols, &wire);
      if (rc < 0) {
        impl_->init_error = rc;
        return;
      }
      if (SSL_CTX_set_alpn_protos(impl_->ctx,
                                  reinterpret_cast<const unsigned char*>(wire.data()),
                                  static_cast<unsigned int>(wire.size())) != 0) {
        impl_->init_error = UV_EPROTO;
        return;
      }
    } else {
      SSL_CTX_set_alpn_select_cb(impl_->ctx, &AlpnSelect, &impl_->options.alpn_protocols);
    }
  }

  if (impl_->has_psk) {
    SSL_CTX_set_psk_client_callback(impl_->ctx, &PskClientCallback);
    SSL_CTX_set_psk_server_callback(impl_->ctx, &PskServerCallback);
    const std::string& list =
        impl_->options.cipher_list.empty() ? PskDefaultCipherList() : impl_->options.cipher_list;
    if (SSL_CTX_set_cipher_list(impl_->ctx, list.c_str()) != 1) {
      impl_->init_error = UV_EPROTO;
      return;
    }
  } else {
    const std::string& list = impl_->options.cipher_list.empty() ? CertDefaultCipherList()
                                                                 : impl_->options.cipher_list;
    if (SSL_CTX_set_cipher_list(impl_->ctx, list.c_str()) != 1) {
      impl_->init_error = UV_EPROTO;
      return;
    }
  }
}

Result<std::shared_ptr<DtlsContext>> DtlsContext::Create(DtlsOptions options) {
  if (options.max_datagram_bytes < kMinDatagramBytes ||
      options.max_datagram_bytes > kMaxDatagramBytes) {
    return Error(UV_EINVAL);
  }
  if (options.handshake_timeout_ms == 0 || options.handshake_timeout_ms > kMaxHandshakeTimeoutMs) {
    return Error(UV_EINVAL);
  }
  if (options.max_inbound_queue == 0 || options.max_inbound_queue > kMaxInboundQueue) {
    return Error(UV_EINVAL);
  }
  const bool identity_empty = options.psk.identity.empty();
  const bool key_empty = options.psk.key.empty();
  if (identity_empty != key_empty) return Error(UV_EINVAL);
  if (!key_empty && options.psk.key.size() > kMaxPskKey) return Error(UV_EINVAL);
  if (options.role == DtlsRole::kClient && !options.psk.identity.empty() &&
      options.psk.identity.size() > 255) {
    return Error(UV_EINVAL);
  }
  if (options.role == DtlsRole::kClient && options.verify_peer &&
      options.psk.identity.empty() && options.server_name.empty()) {
    return Error(UV_EINVAL);
  }
  std::shared_ptr<DtlsContext> context(new DtlsContext(std::move(options)));
  if (context->impl_->init_error < 0) return Error(context->impl_->init_error);
  if (context->impl_->ctx == nullptr) return Error(UV_ENOMEM);
  return context;
}

DtlsContext::~DtlsContext() {
  if (impl_ != nullptr && impl_->ctx != nullptr) {
    SSL_CTX_free(impl_->ctx);
    impl_->ctx = nullptr;
  }
}

const DtlsOptions& DtlsContext::options() const noexcept { return impl_->options; }
bool DtlsContext::has_certificate() const noexcept {
  return impl_ != nullptr && impl_->has_certificate;
}
bool DtlsContext::has_psk() const noexcept { return impl_ != nullptr && impl_->has_psk; }

int DtlsContext::UseCertificatePem(std::string_view certificate_pem,
                                   std::string_view private_key_pem) {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  if (certificate_pem.empty() || private_key_pem.empty()) return UV_EINVAL;
  BIO* cert_bio = BIO_new_mem_buf(certificate_pem.data(),
                                  static_cast<int>(certificate_pem.size()));
  if (cert_bio == nullptr) return UV_ENOMEM;
  X509* leaf = PEM_read_bio_X509(cert_bio, nullptr, nullptr, nullptr);
  if (leaf == nullptr) {
    BIO_free(cert_bio);
    return UV_EINVAL;
  }
  BIO* key_bio = BIO_new_mem_buf(private_key_pem.data(),
                                 static_cast<int>(private_key_pem.size()));
  if (key_bio == nullptr) {
    X509_free(leaf);
    BIO_free(cert_bio);
    return UV_ENOMEM;
  }
  EVP_PKEY* key = PEM_read_bio_PrivateKey(key_bio, nullptr, nullptr, nullptr);
  BIO_free(key_bio);
  if (key == nullptr) {
    X509_free(leaf);
    BIO_free(cert_bio);
    return UV_EINVAL;
  }
  if (X509_check_private_key(leaf, key) != 1) {
    EVP_PKEY_free(key);
    X509_free(leaf);
    BIO_free(cert_bio);
    return UV_EPROTO;
  }
  const bool cert_ok = SSL_CTX_use_certificate(impl_->ctx, leaf) == 1;
  const bool key_ok = cert_ok && SSL_CTX_use_PrivateKey(impl_->ctx, key) == 1;
  const bool pair_ok = key_ok && SSL_CTX_check_private_key(impl_->ctx) == 1;
  EVP_PKEY_free(key);
  X509_free(leaf);
  if (!pair_ok) {
    BIO_free(cert_bio);
    return UV_EPROTO;
  }
  // Any additional certificates in the PEM are intermediate chain certs;
  // SSL_CTX_add_extra_chain_cert takes ownership on success.
  for (;;) {
    X509* extra = PEM_read_bio_X509(cert_bio, nullptr, nullptr, nullptr);
    if (extra == nullptr) break;
    if (SSL_CTX_add_extra_chain_cert(impl_->ctx, extra) != 1) {
      X509_free(extra);
      BIO_free(cert_bio);
      ERR_clear_error();
      return UV_EPROTO;
    }
  }
  BIO_free(cert_bio);
  ERR_clear_error();
  impl_->has_certificate = true;
  return 0;
}

int DtlsContext::AddTrustedCertificatePem(std::string_view ca_pem) {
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

int DtlsContext::UseDefaultTrustStore() {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  return SSL_CTX_set_default_verify_paths(impl_->ctx) == 1 ? 0 : UV_EPROTO;
}

int DtlsContext::SetCipherList(std::string cipher_list) {
  if (impl_ == nullptr || impl_->ctx == nullptr) return UV_EINVAL;
  if (cipher_list.empty()) {
    cipher_list = impl_->has_psk ? PskDefaultCipherList() : CertDefaultCipherList();
  }
  if (SSL_CTX_set_cipher_list(impl_->ctx, cipher_list.c_str()) != 1) return UV_EPROTO;
  impl_->options.cipher_list = std::move(cipher_list);
  return 0;
}

// --- session ------------------------------------------------------------------

struct DtlsSession::Impl {
  std::unique_ptr<DtlsBioState> bio_state;
  SSL* ssl = nullptr;
  BIO* rbio = nullptr;  // owned by ssl after SSL_set_bio
  BIO* wbio = nullptr;
  DtlsOutputFn output;
  Event wake;
  std::shared_ptr<Timer> timer;
  std::string alpn;
  DtlsStats stats;
  bool handshake_done = false;
  bool closed = false;
  bool peer_closed = false;
  bool close_notify_sent = false;
  int init_error = 0;
};

DtlsSession::DtlsSession(Loop* loop, std::shared_ptr<DtlsContext> context, DtlsOutputFn output)
    : impl_(new Impl), loop_(loop), context_(std::move(context)) {
  impl_->output = std::move(output);
}

Result<std::shared_ptr<DtlsSession>> DtlsSession::Create(
    Loop* loop, std::shared_ptr<DtlsContext> context, DtlsOutputFn output) {
  if (loop == nullptr || context == nullptr || context->impl_ == nullptr ||
      context->impl_->ctx == nullptr || !output) {
    return Error(UV_EINVAL);
  }
  std::shared_ptr<DtlsSession> session(
      new DtlsSession(loop, std::move(context), std::move(output)));
  auto& st = *session->impl_;
  const DtlsOptions& opts = session->context_->impl_->options;

  st.bio_state = std::make_unique<DtlsBioState>();
  st.bio_state->max_inbound = opts.max_inbound_queue;
  st.bio_state->mtu = static_cast<long>(opts.max_datagram_bytes);

  st.ssl = SSL_new(session->context_->impl_->ctx);
  if (st.ssl == nullptr) return Error(UV_ENOMEM);
  BIO_METHOD* method = DatagramBioMethod();
  if (method == nullptr) {
    SSL_free(st.ssl);
    st.ssl = nullptr;
    return Error(UV_ENOMEM);
  }
  st.rbio = BIO_new(method);
  st.wbio = BIO_new(method);
  if (st.rbio == nullptr || st.wbio == nullptr) {
    if (st.rbio != nullptr) BIO_free(st.rbio);
    if (st.wbio != nullptr) BIO_free(st.wbio);
    SSL_free(st.ssl);
    st.ssl = nullptr;
    return Error(UV_ENOMEM);
  }
  BIO_set_data(st.rbio, st.bio_state.get());
  BIO_set_data(st.wbio, st.bio_state.get());
  SSL_set_bio(st.ssl, st.rbio, st.wbio);
  SSL_set_ex_data(st.ssl, ContextExIndex(), session->context_.get());
  SSL_set_options(st.ssl, SSL_OP_NO_QUERY_MTU);
  SSL_set_mtu(st.ssl, static_cast<long>(opts.max_datagram_bytes));
  SSL_set_mode(st.ssl, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_RELEASE_BUFFERS);

  if (opts.role == DtlsRole::kClient) {
    SSL_set_connect_state(st.ssl);
    if (!opts.server_name.empty()) {
      if (SSL_set_tlsext_host_name(st.ssl, opts.server_name.c_str()) != 1) {
        return Error(UV_EPROTO);
      }
      if (opts.verify_peer && !session->context_->has_psk()) {
        X509_VERIFY_PARAM* param = SSL_get0_param(st.ssl);
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (X509_VERIFY_PARAM_set1_host(param, opts.server_name.data(),
                                        opts.server_name.size()) != 1) {
          return Error(UV_EINVAL);
        }
      }
    }
  } else {
    SSL_set_accept_state(st.ssl);
  }

  int timer_error = 0;
  auto timer = Timer::Create(loop, &timer_error);
  if (!timer) return Error(timer_error < 0 ? timer_error : UV_ENOMEM);
  st.timer = std::move(timer);
  return session;
}

DtlsSession::~DtlsSession() {
  if (impl_ == nullptr) return;
  if (impl_->timer) impl_->timer->Stop();
  if (impl_->ssl != nullptr) {
    SSL_free(impl_->ssl);  // frees rbio/wbio
    impl_->ssl = nullptr;
    impl_->rbio = nullptr;
    impl_->wbio = nullptr;
  }
}

Loop* DtlsSession::loop() const noexcept { return loop_; }
bool DtlsSession::handshake_done() const noexcept {
  return impl_ != nullptr && impl_->handshake_done;
}
bool DtlsSession::closed() const noexcept { return impl_ != nullptr && impl_->closed; }
const std::string& DtlsSession::AlpnProtocol() const noexcept { return impl_->alpn; }
DtlsStats DtlsSession::stats() const noexcept { return impl_->stats; }
std::size_t DtlsSession::pending_output() const noexcept {
  return impl_->bio_state != nullptr ? impl_->bio_state->outbound.size() : 0;
}

void DtlsSession::FlushOutput() {
  if (impl_ == nullptr || impl_->bio_state == nullptr) return;
  auto& st = *impl_;
  std::deque<std::vector<std::uint8_t>> pending;
  pending.swap(st.bio_state->outbound);
  while (!pending.empty()) {
    std::vector<std::uint8_t> datagram = std::move(pending.front());
    pending.pop_front();
    if (st.output) st.output(datagram);
    ++st.stats.datagrams_out;
  }
}

int DtlsSession::ArmRetransmitTimer(long wait_ms) {
  if (impl_ == nullptr || wait_ms <= 0) return 0;
  auto& st = *impl_;
  if (!st.timer) return UV_EINVAL;
  std::weak_ptr<DtlsSession> weak = shared_from_this();
  return st.timer->Start(std::chrono::milliseconds(wait_ms), [weak]() {
    auto locked = weak.lock();
    if (!locked) return;
    auto& state = *locked->impl_;
    if (state.closed) return;
    ++state.stats.timer_events;
    if (state.ssl != nullptr && !state.handshake_done) {
      ERR_clear_error();
      if (DTLSv1_handle_timeout(state.ssl) == 1) {
        ++state.stats.handshake_retransmits;
      }
    }
    state.wake.Set();
  });
}

int DtlsSession::FeedDatagram(std::span<const std::uint8_t> datagram) {
  if (impl_ == nullptr || impl_->bio_state == nullptr) return UV_EINVAL;
  if (impl_->closed) return UV_EOF;
  if (datagram.empty() || datagram.size() > kMaxDatagramBytes) {
    ++impl_->stats.dropped_oversize;
    return UV_EMSGSIZE;
  }
  if (impl_->bio_state->inbound.size() >= impl_->bio_state->max_inbound) {
    ++impl_->stats.dropped_queue_full;
    return UV_ENOBUFS;
  }
  impl_->bio_state->inbound.emplace_back(datagram.begin(), datagram.end());
  ++impl_->stats.datagrams_in;
  impl_->wake.Set();
  return 0;
}

Task<Result<void>> DtlsSession::Handshake(CancelToken token) {
  auto self = shared_from_this();
  (void)self;
  auto& st = *impl_;
  if (st.closed) co_return Error(UV_EOF);
  if (st.handshake_done) co_return Result<void>{};
  if (st.ssl == nullptr) co_return Error(UV_EINVAL);

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(context_->options().handshake_timeout_ms);

  for (;;) {
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    if (st.closed) co_return Error(UV_EOF);
    FlushOutput();

    ERR_clear_error();
    const int rc = SSL_do_handshake(st.ssl);
    FlushOutput();
    if (rc == 1) {
      st.handshake_done = true;
      const unsigned char* proto = nullptr;
      unsigned int proto_len = 0;
      SSL_get0_alpn_selected(st.ssl, &proto, &proto_len);
      if (proto != nullptr && proto_len > 0) {
        st.alpn.assign(reinterpret_cast<const char*>(proto), proto_len);
      }
      co_return Result<void>{};
    }
    const int ssl_error = SSL_get_error(st.ssl, rc);
    if (ssl_error != SSL_ERROR_WANT_READ && ssl_error != SSL_ERROR_WANT_WRITE) {
      co_return Error(MapSslError(ssl_error, st.ssl));
    }

    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) co_return Error(UV_ETIMEDOUT);
    auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    long wait_ms = static_cast<long>(std::max<std::int64_t>(remaining_ms, 1));
    struct timeval tv {};
    if (DTLSv1_get_timeout(st.ssl, &tv) == 1) {
      const long long retransmit_ms =
          static_cast<long long>(tv.tv_sec) * 1000LL + (tv.tv_usec + 999) / 1000;
      if (retransmit_ms > 0 && retransmit_ms < wait_ms) {
        wait_ms = static_cast<long>(retransmit_ms);
      }
    }

    st.wake.Reset();
    const int timer_rc = ArmRetransmitTimer(wait_ms);
    if (timer_rc < 0) co_return Error(timer_rc);
    auto waited = co_await st.wake.Wait(token);
    st.timer->Stop();
    if (!waited) {
      co_return Error(waited.error());
    }
  }
}

Task<Result<std::vector<std::uint8_t>>> DtlsSession::ReadDatagram(CancelToken token) {
  auto self = shared_from_this();
  (void)self;
  auto& st = *impl_;
  if (st.closed || st.peer_closed) co_return Error(UV_EOF);
  if (!st.handshake_done) co_return Error(UV_EPROTO);
  if (st.ssl == nullptr) co_return Error(UV_EINVAL);

  for (;;) {
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    if (st.closed || st.peer_closed) co_return Error(UV_EOF);
    FlushOutput();

    std::vector<std::uint8_t> buffer(static_cast<std::size_t>(context_->options().max_datagram_bytes));
    ERR_clear_error();
    const int rc = SSL_read(st.ssl, buffer.data(), static_cast<int>(buffer.size()));
    FlushOutput();
    if (rc > 0) {
      buffer.resize(static_cast<std::size_t>(rc));
      ++st.stats.app_datagrams_in;
      co_return buffer;
    }
    const int ssl_error = SSL_get_error(st.ssl, rc);
    if (ssl_error == SSL_ERROR_ZERO_RETURN ||
        (SSL_get_shutdown(st.ssl) & SSL_RECEIVED_SHUTDOWN) != 0) {
      st.peer_closed = true;
      ++st.stats.close_notifies;
      co_return Error(UV_EOF);
    }
    if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) {
      long wait_ms = 0;
      struct timeval tv {};
      if (DTLSv1_get_timeout(st.ssl, &tv) == 1) {
        const long long retransmit_ms =
            static_cast<long long>(tv.tv_sec) * 1000LL + (tv.tv_usec + 999) / 1000;
        wait_ms = static_cast<long>(std::max<long long>(retransmit_ms, 1));
      }
      st.wake.Reset();
      if (wait_ms > 0) {
        const int timer_rc = ArmRetransmitTimer(wait_ms);
        if (timer_rc < 0) co_return Error(timer_rc);
      }
      auto waited = co_await st.wake.Wait(token);
      if (wait_ms > 0) st.timer->Stop();
      if (!waited) co_return Error(waited.error());
      continue;
    }
    ++st.stats.decrypt_errors;
    co_return Error(MapSslError(ssl_error, st.ssl));
  }
}

Task<Result<void>> DtlsSession::WriteDatagram(std::span<const std::uint8_t> datagram,
                                              CancelToken token) {
  auto self = shared_from_this();
  (void)self;
  auto& st = *impl_;
  if (token.cancelled()) co_return Error(UV_ECANCELED);
  if (st.closed) co_return Error(UV_EOF);
  if (!st.handshake_done) co_return Error(UV_EPROTO);
  if (st.ssl == nullptr) co_return Error(UV_EINVAL);
  constexpr std::size_t kDtlsRecordOverhead = 64;
  if (datagram.size() + kDtlsRecordOverhead > context_->options().max_datagram_bytes) {
    co_return Error(UV_EMSGSIZE);
  }
  if (datagram.empty()) co_return Result<void>{};

  ERR_clear_error();
  const int rc = SSL_write(st.ssl, datagram.data(), static_cast<int>(datagram.size()));
  FlushOutput();
  if (rc > 0 && static_cast<std::size_t>(rc) == datagram.size()) {
    ++st.stats.app_datagrams_out;
    co_return Result<void>{};
  }
  const int ssl_error = SSL_get_error(st.ssl, rc);
  if (ssl_error == SSL_ERROR_WANT_WRITE || ssl_error == SSL_ERROR_WANT_READ) {
    co_return Error(UV_EAGAIN);
  }
  co_return Error(MapSslError(ssl_error, st.ssl));
}

int DtlsSession::Close() {
  if (impl_ == nullptr) return UV_EINVAL;
  if (impl_->closed) return 0;
  impl_->closed = true;  // set first so a reentrant output callback sees closed
  if (impl_->timer) impl_->timer->Stop();
  if (impl_->ssl != nullptr && impl_->handshake_done && !impl_->close_notify_sent) {
    ERR_clear_error();
    const int rc = SSL_shutdown(impl_->ssl);
    (void)rc;
    FlushOutput();
    impl_->close_notify_sent = true;
    ++impl_->stats.close_notifies;
  }
  impl_->wake.Set();
  return 0;
}

#endif  // UVPP_HAS_DTLS

}  // namespace uvpp
