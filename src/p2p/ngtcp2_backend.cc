// uvpp - ngtcp2 backend: a pure QUIC state machine, no socket, no event loop.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/ngtcp2_backend.h>

#if UVPP_HAS_NGTCP2

#include <uvpp/core/go.h>  // detail::ParkNode: the parking shape every awaiter uses
#include <uvpp/core/timer.h>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_picotls.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <picotls.h>
#include <picotls/openssl.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace uvpp {
namespace p2p {
namespace {

using std::uint8_t;
using std::uint64_t;

/// RFC 9000 §14.1: a client MUST pad its first Initial datagram to at least
/// 1200 bytes.  A backend may therefore never be handed a smaller cap - asking
/// a stack to stay under 1200 makes the handshake impossible.
constexpr std::size_t kMinQuicDatagramBytes = 1200;

/// One datagram's worth of scratch space.  The inner ceiling is 1200 (see
/// kP2pQuicMaxDatagramBytes), so anything above that is already out of contract.
constexpr std::size_t kMaxInboundDatagramBytes = 1280;

/// Cap on our own send queue.  ngtcp2 keeps no per-stream buffer (that is the
/// application's job), so this is the only backpressure point.
constexpr std::size_t kMaxQueuedOutBytes = 4u * 1024 * 1024;

std::uint64_t NowNanos() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void FillRandom(void* dest, std::size_t length) {
  ptls_openssl_random_bytes(dest, length);
}

/// Maps an ngtcp2 negative return code onto the uvpp error space.
int MapNgtcp2Error(int code) {
  switch (code) {
    case NGTCP2_ERR_NOMEM:
      return UV_ENOMEM;
    case NGTCP2_ERR_CLOSING:
    case NGTCP2_ERR_DRAINING:
      return UV_ECONNRESET;
    case NGTCP2_ERR_HANDSHAKE_TIMEOUT:
      return UV_ETIMEDOUT;
    case NGTCP2_ERR_STREAM_NOT_FOUND:
    case NGTCP2_ERR_STREAM_SHUT_WR:
      return UV_EPIPE;
    case NGTCP2_ERR_INVALID_ARGUMENT:
      return UV_EINVAL;
    default:
      return UV_EIO;
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Ngtcp2Stream
// ---------------------------------------------------------------------------

struct Ngtcp2Stream::Impl {
  Ngtcp2Backend* owner = nullptr;
  Loop* loop = nullptr;
  std::uint64_t stream_id = 0;

  std::string inbound;     ///< bytes ngtcp2 handed up, not yet read
  std::size_t offset = 0;  ///< consumed prefix of |inbound|
  std::vector<std::shared_ptr<detail::ParkNode>> readers;
  std::vector<std::shared_ptr<detail::ParkNode>> close_waiters;

  bool peer_fin = false;  ///< peer sent FIN: EOF once |inbound| drains
  bool closed = false;
  int error = 0;  ///< negative code delivered to parked and future reads

  std::size_t ReadableSize() const noexcept { return inbound.size() - offset; }
};

namespace {

/// One parked `Ngtcp2Stream::Read()`.  A heap node plus a cancellation hook, so
/// a cancelled frame cannot be resumed later with stale bytes.
class ReadAwaiter {
 public:
  ReadAwaiter(Ngtcp2Stream::Impl* impl, CancelToken token) noexcept
      : impl_(impl), loop_(impl->loop), token_(std::move(token)) {}

  ReadAwaiter(ReadAwaiter&& other) noexcept
      : impl_(other.impl_), loop_(other.loop_), token_(std::move(other.token_)),
        node_(std::move(other.node_)), hook_(std::move(other.hook_)), code_(other.code_) {}

  ReadAwaiter(const ReadAwaiter&) = delete;
  ReadAwaiter& operator=(const ReadAwaiter&) = delete;

  ~ReadAwaiter() {
    hook_.Reset();
    if (node_ && !node_->done) {
      node_->done = true;
      node_->error = UV_ECANCELED;
      node_->waiter.handle = {};
      detail::DropNode(impl_->readers, node_);
    }
  }

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (token_.cancelled()) {
      code_ = UV_ECANCELED;
      return false;
    }
    if (node_ && node_->done) return false;
    auto node = std::make_shared<detail::ParkNode>();
    node->waiter.Park(handle, loop_);
    node_ = node;
    impl_->readers.push_back(node);
    if (token_.valid()) {
      auto* impl = impl_;
      hook_ = detail::HookRegistration(token_.state(), [impl, node]() {
        if (detail::DropNode(impl->readers, node) && !node->done) {
          node->Finish(UV_ECANCELED);
          node->Wake();
        }
      });
    }
    return true;
  }

  Result<void> await_resume() {
    hook_.Reset();
    const int code = node_ ? node_->error : code_;
    return code < 0 ? Result<void>(Error(code)) : Result<void>{};
  }

 private:
  Ngtcp2Stream::Impl* impl_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::ParkNode> node_;
  detail::HookRegistration hook_;
  int code_ = 0;
};

void WakeReaders(Ngtcp2Stream::Impl* impl, int code) {
  auto waiters = std::move(impl->readers);
  impl->readers.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(code);
    node->Wake();
  }
}

void WakeCloseWaiters(Ngtcp2Stream::Impl* impl) {
  auto waiters = std::move(impl->close_waiters);
  impl->close_waiters.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(impl->error);
    node->Wake();
  }
}

}  // namespace

Ngtcp2Stream::Ngtcp2Stream(Ngtcp2Backend* owner, Loop* loop,
                                 std::uint64_t stream_id) noexcept
    : owner_(owner), impl_(std::make_unique<Impl>()) {
  impl_->owner = owner;
  impl_->loop = loop;
  impl_->stream_id = stream_id;
}

Ngtcp2Stream::~Ngtcp2Stream() {
  WakeReaders(impl_.get(), UV_EOF);
  WakeCloseWaiters(impl_.get());
}

Loop* Ngtcp2Stream::loop() const noexcept { return impl_ ? impl_->loop : nullptr; }

bool Ngtcp2Stream::IsOpen() const noexcept {
  return impl_ && !impl_->closed && owner_ != nullptr;
}

std::string Ngtcp2Stream::LocalName() const {
  return impl_ ? "quic:stream/" + std::to_string(impl_->stream_id) : std::string("quic:?");
}

std::string Ngtcp2Stream::PeerName() const {
  if (owner_ == nullptr) return "quic:?";
  const Endpoint peer = const_cast<Ngtcp2Backend*>(owner_)->peer_endpoint();
  return peer.valid() ? peer.ToString() : std::string("quic:?");
}

std::size_t Ngtcp2Stream::ReadableSize() const noexcept {
  return impl_ ? impl_->ReadableSize() : 0;
}

Task<Result<std::string>> Ngtcp2Stream::ReadChunk(CancelToken token) {
  Impl* d = impl_.get();
  if (d == nullptr) co_return Error(UV_EINVAL);
  for (;;) {
    if (d->ReadableSize() != 0) {
      std::string chunk = d->inbound.substr(d->offset);
      d->inbound.clear();
      d->offset = 0;
      co_return chunk;
    }
    if (d->closed || d->peer_fin) {
      co_return Error(d->closed && d->error < 0 ? d->error : UV_EOF);
    }
    const auto parked = co_await ReadAwaiter(d, token);
    if (!parked) co_return Error(parked.error());
  }
}

Task<Result<std::size_t>> Ngtcp2Stream::WriteV(std::span<const std::string_view> parts,
                                                  CancelToken token) {
  (void)token;
  if (owner_ == nullptr || impl_ == nullptr) co_return Error(UV_EBADF);
  if (impl_->closed) co_return Error(UV_EPIPE);
  std::size_t total = 0;
  for (const std::string_view part : parts) {
    if (part.empty()) continue;
    const int rc = owner_->QueueStreamData(impl_->stream_id, part, false);
    if (rc < 0) co_return Error(rc);
    total += part.size();
  }
  co_return total;
}

Task<Result<std::size_t>> Ngtcp2Stream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                       std::string_view slice,
                                                       CancelToken token) {
  if (!owner) co_return Error(UV_EINVAL);
  const std::string_view view = slice.empty() ? owner->View() : slice;
  co_return co_await WriteV(std::span<const std::string_view>(&view, 1), std::move(token));
}

Task<Result<void>> Ngtcp2Stream::Shutdown(CancelToken token) {
  (void)token;
  if (owner_ != nullptr && impl_ != nullptr && !impl_->closed) {
    owner_->QueueStreamData(impl_->stream_id, {}, true);
  }
  co_return Result<void>{};
}

Task<Result<void>> Ngtcp2Stream::WaitClosed(CancelToken token) {
  Impl* d = impl_.get();
  if (d == nullptr) co_return Error(UV_EINVAL);
  if (d->closed) co_return Result<void>{};
  const auto parked = co_await ReadAwaiter(d, token);  // any wake re-checks state
  if (!parked && !d->closed) co_return Error(parked.error());
  co_return Result<void>{};
}

void Ngtcp2Stream::Close() noexcept {
  if (impl_ == nullptr || impl_->closed) return;
  impl_->closed = true;
  impl_->error = UV_EOF;
  WakeReaders(impl_.get(), UV_EOF);
  WakeCloseWaiters(impl_.get());
}

// ---------------------------------------------------------------------------
// Server-side ALPN hook
// ---------------------------------------------------------------------------

/// picotls asks the context which of the client's protocols to accept.  We accept
/// exactly the one the owner configured, and answer no_application_protocol for
/// anything else instead of silently picking one.  The callback receives only
/// `self`, so the hook is embedded first in the struct we cast back from.
struct Ngtcp2AlpnSelector {
  ptls_on_client_hello_t super;
  void* backend = nullptr;  ///< Ngtcp2Backend::Impl
};

// ---------------------------------------------------------------------------
// Ngtcp2Backend::Impl
// ---------------------------------------------------------------------------

struct Ngtcp2Backend::Impl {
  Ngtcp2Backend* owner = nullptr;
  Loop* loop = nullptr;
  Ngtcp2Options options{};
  QuicBackendContext ctx{};
  bool attached = false;
  bool server_side = false;
  bool ready = false;       ///< TLS handshake completed
  bool confirmed = false;   ///< handshake confirmed (RFC 9001 §4.1.2): migration is legal
  bool closed = false;

  // TLS: one picotls context per role, built once at Create().  picotls is the
  // only TLS implementation the QUIC code has, so a process that also serves
  // TLS-TCP still holds exactly one TLS stack and one set of libcrypto
  // primitives.
  ptls_context_t client_tls{};
  ptls_context_t server_tls{};
  ptls_openssl_sign_certificate_t sign_cert{};
  ptls_openssl_verify_certificate_t verify_cert{};
  X509_STORE* store = nullptr;
  bool have_sign_cert = false;
  Ngtcp2AlpnSelector* alpn_selector = nullptr;  ///< server-side ALPN hook, owned
  ptls_iovec_t alpn_iovec{};
  std::string alpn_storage;  ///< backs |alpn_iovec|; never reallocated in place

  ngtcp2_conn* conn = nullptr;
  ptls_t* tls = nullptr;
  ngtcp2_crypto_picotls_ctx cptls{};
  /// picotls walks handshake_properties.additional_extensions until it sees a
  /// UINT16_MAX type, and ngtcp2 fills slot 0 with the QUIC transport
  /// parameters.  So the array needs two slots, the second pre-set as the
  /// terminator; the payload inside slot 0 is allocated and freed by ngtcp2's
  /// picotls glue, the array itself stays ours.
  ptls_raw_extension_t extensions[2] = {{UINT16_MAX, {nullptr, 0}}, {UINT16_MAX, {nullptr, 0}}};
  ngtcp2_crypto_conn_ref conn_ref{};
  ngtcp2_path_storage path{};  ///< local + current remote, the stack's own view

  std::shared_ptr<Timer> timer;
  std::shared_ptr<Ngtcp2Stream> stream;
  std::uint64_t stream_id = 0;
  bool stream_bound = false;
  bool stream_opened = false;
  unsigned local_nonces = 0;  ///< synthetic local ports for distinct migration paths

  Endpoint peer{};
  Endpoint old_peer{};

  // Send queue.  ngtcp2 hands back how many stream bytes it consumed
  // (`pdatalen`); whatever it did not take stays here for the next pump.
  std::string out;
  std::size_t out_off = 0;
  bool out_fin = false;    ///< caller asked for FIN
  bool fin_sent = false;   ///< FIN frame is on the wire
  bool stream_blocked = false;  ///< flow-control blocked; wait for an ACK

  std::size_t send_cap = kMinQuicDatagramBytes;
  std::uint64_t datagrams_out = 0;
  std::uint64_t datagrams_in = 0;
  std::uint64_t dropped_in = 0;
  std::size_t largest_out = 0;
  std::uint64_t migrations = 0;
  std::uint64_t rollbacks = 0;
  std::uint64_t path_validated = 0;
  std::uint64_t path_failed = 0;
  int last_error = 0;

  bool pumping = false;
  bool draining = false;
  bool pump_again = false;

  /// One datagram handed to us by the shared socket while we are already busy.
  /// The recursion trap: `send` feeds the peer, the peer pumps, its `send` feeds
  /// us back.  Queue + iterative drain keeps the frame depth constant and
  /// batches a receive burst into one send burst.
  struct Inbound {
    Endpoint from{};
    std::size_t length = 0;
    std::uint8_t bytes[kMaxInboundDatagramBytes]{};
  };
  static constexpr std::size_t kMaxQueuedIn = 1024;
  std::deque<Inbound> inbound{};

  std::uint64_t Now() const { return NowNanos(); }
};

namespace {

// ---------------------------------------------------------------------------
// TLS plumbing
// ---------------------------------------------------------------------------

ngtcp2_conn* GetConn(ngtcp2_crypto_conn_ref* ref) {
  auto* d = static_cast<Ngtcp2Backend::Impl*>(ref->user_data);
  return d != nullptr ? d->conn : nullptr;
}

namespace {
int SelectAlpn(ptls_on_client_hello_t* self, ptls_t* tls,
               ptls_on_client_hello_parameters_t* params) {
  auto* sel = reinterpret_cast<Ngtcp2AlpnSelector*>(self);
  auto* d = static_cast<Ngtcp2Backend::Impl*>(sel->backend);
  if (d == nullptr) return 0;
  const std::string& want = d->alpn_storage;
  // picotls never picks a protocol by itself: whatever the application records
  // here is exactly what it echoes back in EncryptedExtensions.
  for (std::size_t i = 0; i < params->negotiated_protocols.count; ++i) {
    const ptls_iovec_t& offered = params->negotiated_protocols.list[i];
    if (offered.len == want.size() &&
        (want.empty() || std::memcmp(offered.base, want.data(), offered.len) == 0)) {
      return ptls_set_negotiated_protocol(tls, reinterpret_cast<const char*>(offered.base),
                                          offered.len);
    }
  }
  return PTLS_ALERT_NO_APPLICATION_PROTOCOL;
}
}  // namespace

/// Reads |file| as a PEM private key.  Returns null on any failure; callers map
/// that to UV_EINVAL so a bad path fails at Create() rather than mid-handshake.
EVP_PKEY* LoadPrivateKey(const std::string& file) {
  if (file.empty()) return nullptr;
  BIO* bio = BIO_new_file(file.c_str(), "rb");
  if (bio == nullptr) return nullptr;
  EVP_PKEY* key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  return key;
}

/// X509_STORE built from one PEM bundle.  Only used when verify_peer is on.
X509_STORE* LoadStore(const std::string& file) {
  X509_STORE* store = X509_STORE_new();
  if (store == nullptr) return nullptr;
  if (X509_STORE_load_locations(store, file.c_str(), nullptr) != 1) {
    X509_STORE_free(store);
    return nullptr;
  }
  return store;
}

// ---------------------------------------------------------------------------
// Path helpers
// ---------------------------------------------------------------------------

/// The local address ngtcp2 must see.  We do not own the socket, so the owner
/// tells us where it is bound; without that, a same-family wildcard is the only
/// honest answer.
void LocalSockaddr(const Ngtcp2Backend::Impl& d, const Endpoint& like, sockaddr_storage* out,
                   unsigned* length, unsigned port_override = 0) {
  if (d.options.local.valid()) {
    std::memcpy(out, d.options.local.raw(), d.options.local.length());
    *length = static_cast<unsigned>(d.options.local.length());
    if (port_override != 0) {
      auto* sa = reinterpret_cast<sockaddr*>(out);
      if (sa->sa_family == AF_INET6) {
        reinterpret_cast<sockaddr_in6*>(out)->sin6_port = htons(static_cast<unsigned short>(port_override));
      } else if (sa->sa_family == AF_INET) {
        reinterpret_cast<sockaddr_in*>(out)->sin_port = htons(static_cast<unsigned short>(port_override));
      }
    }
    return;
  }
  const sockaddr* peer = like.valid() ? like.raw() : nullptr;
  const unsigned short port = static_cast<unsigned short>(port_override);
  if (peer != nullptr && peer->sa_family == AF_INET6) {
    sockaddr_in6 any{};
    any.sin6_family = AF_INET6;
    any.sin6_port = htons(port);
    std::memcpy(out, &any, sizeof(any));
    *length = sizeof(any);
  } else {
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_port = htons(port);
    std::memcpy(out, &any, sizeof(any));
    *length = sizeof(any);
  }
}

bool InitPath(ngtcp2_path_storage* ps, const Ngtcp2Backend::Impl& d, const Endpoint& remote,
              unsigned local_port_override = 0) {
  if (!remote.valid()) return false;
  sockaddr_storage local{};
  unsigned local_len = 0;
  LocalSockaddr(d, remote, &local, &local_len, local_port_override);
  ngtcp2_path_storage_init(ps, reinterpret_cast<const ngtcp2_sockaddr*>(&local), local_len,
                           reinterpret_cast<const ngtcp2_sockaddr*>(remote.raw()),
                           static_cast<ngtcp2_socklen>(remote.length()), nullptr);
  return true;
}

Endpoint EndpointOf(const ngtcp2_addr& addr) {
  Endpoint ep;
  if (addr.addr == nullptr || addr.addrlen == 0) return ep;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(addr.addr),
                             static_cast<socklen_t>(addr.addrlen), &ep) != 0) {
    return Endpoint{};
  }
  return ep;
}

/// ngtcp2 keys a migration on the *local* address changing: on a real socket a
/// NAT rebinding moves both ends of the path, and it rejects a path whose local
/// address is untouched (NGTCP2_ERR_INVALID_ARGUMENT from its precheck).  This
/// adapter owns no socket -- the owner's socket does the sending -- so the local
/// address is bookkeeping only.  When the computed local address would collide
/// with the current one, synthesise a distinct port so ngtcp2 sees a genuinely
/// new path.  Nothing is ever bound to it and PATH_CHALLENGE still leaves through
/// the owner's socket, so the synthetic port never reaches the wire.
bool SameLocalAddr(const ngtcp2_path_storage& a, const ngtcp2_path_storage& b) {
  return a.path.local.addrlen == b.path.local.addrlen &&
         (a.path.local.addrlen == 0 ||
          std::memcmp(a.path.local.addr, b.path.local.addr, a.path.local.addrlen) == 0);
}

bool BuildMigrationPath(ngtcp2_path_storage* ps, Ngtcp2Backend::Impl& d, const Endpoint& remote) {
  if (!InitPath(ps, d, remote)) return false;
  if (d.conn != nullptr && SameLocalAddr(*ps, d.path)) {
    const unsigned port = 1 + (++d.local_nonces % 65534);
    if (!InitPath(ps, d, remote, port)) return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// ngtcp2 callbacks
// ---------------------------------------------------------------------------

int OnHandshakeCompleted(ngtcp2_conn* conn, void* user_data) {
  (void)conn;
  auto* d = static_cast<Ngtcp2Backend::Impl*>(user_data);
  if (d == nullptr) return 0;
  d->ready = true;
  return 0;
}

int OnRecvStreamData(ngtcp2_conn* conn, uint32_t flags, int64_t stream_id, uint64_t offset,
                     const uint8_t* data, std::size_t datalen, void* user_data,
                     void* stream_user_data) {
  (void)offset;
  (void)stream_user_data;
  auto* d = static_cast<Ngtcp2Backend::Impl*>(user_data);
  if (d == nullptr || d->owner == nullptr) return 0;
  const bool fin = (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0;
  d->owner->DeliverStreamData(static_cast<std::uint64_t>(stream_id), data, datalen, fin);
  // The bytes are already in the stream's own buffer, so the connection can
  // hand the same credit back immediately.  Without these two calls the peer
  // stops after the initial windows (256 KiB per stream / 1 MiB per
  // connection) and a bulk transfer stalls forever.
  if (conn != nullptr && datalen != 0) {
    ngtcp2_conn_extend_max_stream_offset(conn, stream_id, datalen);
    ngtcp2_conn_extend_max_offset(conn, datalen);
  }
  return 0;
}

int OnStreamOpen(ngtcp2_conn* conn, int64_t stream_id, void* user_data) {
  (void)conn;
  auto* d = static_cast<Ngtcp2Backend::Impl*>(user_data);
  if (d != nullptr && d->owner != nullptr) d->owner->BindStream(static_cast<std::uint64_t>(stream_id));
  return 0;
}

int OnStreamClose(ngtcp2_conn* conn, uint32_t flags, int64_t stream_id, uint64_t app_error_code,
                  void* user_data, void* stream_user_data) {
  (void)conn;
  (void)flags;
  (void)app_error_code;
  (void)stream_user_data;
  auto* d = static_cast<Ngtcp2Backend::Impl*>(user_data);
  if (d != nullptr && d->owner != nullptr) {
    d->owner->MarkClosed(app_error_code == 0 ? UV_EOF : UV_ECONNRESET);
    (void)stream_id;
  }
  return 0;
}

int OnStreamReset(ngtcp2_conn* conn, int64_t stream_id, uint64_t final_size,
                  uint64_t app_error_code, void* user_data, void* stream_user_data) {
  (void)conn;
  (void)stream_id;
  (void)final_size;
  (void)app_error_code;
  (void)stream_user_data;
  auto* d = static_cast<Ngtcp2Backend::Impl*>(user_data);
  if (d != nullptr && d->owner != nullptr) d->owner->MarkClosed(UV_ECONNRESET);
  return 0;
}

int OnAckedStreamDataOffset(ngtcp2_conn* conn, int64_t stream_id, uint64_t offset,
                            uint64_t datalen, void* user_data, void* stream_user_data) {
  (void)conn;
  (void)stream_id;
  (void)offset;
  (void)datalen;
  (void)stream_user_data;
  auto* d = static_cast<Ngtcp2Backend::Impl*>(user_data);
  if (d == nullptr) return 0;
  // An ACK freed flow-control window, so a stream that was blocked may now have
  // room: clear the flag and let the next pump retry the data.
  if (d->stream_blocked && d->owner != nullptr) {
    d->stream_blocked = false;
    d->owner->Pump();
  }
  return 0;
}

void OnRand(uint8_t* dest, std::size_t destlen, const ngtcp2_rand_ctx* rand_ctx) {
  (void)rand_ctx;
  FillRandom(dest, destlen);
}

int OnGetNewConnectionId(ngtcp2_conn* conn, ngtcp2_cid* cid, uint8_t* token, std::size_t cidlen,
                         void* user_data) {
  (void)conn;
  (void)user_data;
  if (cidlen > NGTCP2_MAX_CIDLEN) return NGTCP2_ERR_CALLBACK_FAILURE;
  cid->datalen = cidlen;
  FillRandom(cid->data, cidlen);
  FillRandom(token, NGTCP2_STATELESS_RESET_TOKENLEN);
  return 0;
}

int OnHandshakeConfirmed(ngtcp2_conn* conn, void* user_data) {
  (void)conn;
  auto* d = static_cast<Ngtcp2Backend::Impl*>(user_data);
  if (d != nullptr) d->confirmed = true;
  return 0;
}

int OnPathValidation(ngtcp2_conn* conn, uint32_t flags, const ngtcp2_path* path,
                     const ngtcp2_path* fallback_path, ngtcp2_path_validation_result res,
                     void* user_data) {
  (void)conn;
  (void)flags;
  (void)path;
  (void)fallback_path;
  auto* d = static_cast<Ngtcp2Backend::Impl*>(user_data);
  if (d == nullptr) return 0;
  if (res == NGTCP2_PATH_VALIDATION_RESULT_SUCCESS) {
    ++d->path_validated;
  } else {
    ++d->path_failed;
  }
  return 0;
}

/// Builds the callback table once per connection creation.  Everything crypto is
/// ngtcp2's own picotls glue; only the application-level hooks are ours.
ngtcp2_callbacks MakeCallbacks() {
  ngtcp2_callbacks cb{};
  cb.client_initial = ngtcp2_crypto_client_initial_cb;
  cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
  cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
  cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
  cb.encrypt = ngtcp2_crypto_encrypt;
  cb.decrypt = ngtcp2_crypto_decrypt;
  cb.hp_mask = ngtcp2_crypto_hp_mask;
  cb.update_key = ngtcp2_crypto_update_key_cb;
  cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
  cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
  cb.rand = OnRand;
  cb.get_new_connection_id = OnGetNewConnectionId;
  cb.handshake_completed = OnHandshakeCompleted;
  cb.handshake_confirmed = OnHandshakeConfirmed;
  cb.recv_stream_data = OnRecvStreamData;
  cb.stream_open = OnStreamOpen;
  cb.stream_close = OnStreamClose;
  cb.stream_reset = OnStreamReset;
  cb.acked_stream_data_offset = OnAckedStreamDataOffset;
  cb.path_validation = OnPathValidation;
  cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
  return cb;
}

ngtcp2_cc_algo ParseCcAlgo(const std::string& name, bool* ok) {
  *ok = true;
  if (name.empty() || name == "cubic") return NGTCP2_CC_ALGO_CUBIC;
  if (name == "reno") return NGTCP2_CC_ALGO_RENO;
  if (name == "bbr" || name == "bbr2") return NGTCP2_CC_ALGO_BBR;
  *ok = false;
  return NGTCP2_CC_ALGO_CUBIC;
}

}  // namespace

// ---------------------------------------------------------------------------
// Ngtcp2Backend
// ---------------------------------------------------------------------------

Ngtcp2Backend::Ngtcp2Backend(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {
  impl_->owner = this;
}

Ngtcp2Backend::~Ngtcp2Backend() {
  if (impl_ == nullptr) return;
  if (impl_->timer) {
    impl_->timer->Stop();
    impl_->timer.reset();
  }
  if (impl_->stream) {
    impl_->stream->owner_ = nullptr;
    impl_->stream->Close();
    impl_->stream.reset();
  }
  if (impl_->conn != nullptr) {
    ngtcp2_crypto_picotls_deconfigure_session(&impl_->cptls);
    ngtcp2_conn_del(impl_->conn);
    impl_->conn = nullptr;
  }
  if (impl_->tls != nullptr) {
    ptls_free(impl_->tls);
    impl_->tls = nullptr;
  }
  delete impl_->alpn_selector;
  impl_->alpn_selector = nullptr;
  if (impl_->have_sign_cert) ptls_openssl_dispose_sign_certificate(&impl_->sign_cert);
  if (impl_->client_tls.verify_certificate != nullptr) {
    ptls_openssl_dispose_verify_certificate(&impl_->verify_cert);
  }
  if (impl_->store != nullptr) {
    X509_STORE_free(impl_->store);
    impl_->store = nullptr;
  }
}

Result<std::shared_ptr<Ngtcp2Backend>> Ngtcp2Backend::Create(Loop* loop,
                                                                 Ngtcp2Options options) {
  if (!options.cert_file.empty() && options.key_file.empty()) return Error(UV_EINVAL);

  bool cc_ok = true;
  const ngtcp2_cc_algo cc_algo = ParseCcAlgo(options.cc_algo, &cc_ok);
  if (!cc_ok) return Error(UV_EINVAL);
  (void)cc_algo;  // validated here, re-parsed per connection in MakeSettings()

  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->options = std::move(options);
  impl->server_side = !impl->options.cert_file.empty();
  impl->conn_ref.get_conn = &GetConn;
  impl->conn_ref.user_data = impl.get();

  // ALPN must outlive every handshake property pointing at it.
  impl->alpn_storage = impl->options.alpn.empty() ? std::string("uvpp") : impl->options.alpn;
  impl->options.alpn = impl->alpn_storage;
  impl->alpn_iovec.base = reinterpret_cast<std::uint8_t*>(impl->alpn_storage.data());
  impl->alpn_iovec.len = impl->alpn_storage.size();

  if (impl->options.verify_peer && impl->options.cert_root_file.empty()) {
    // Fail closed instead of silently skipping verification.
    return Error(UV_EINVAL);
  }

  if (impl->options.verify_peer) {
    impl->store = LoadStore(impl->options.cert_root_file);
    if (impl->store == nullptr) return Error(UV_EINVAL);
    if (ptls_openssl_init_verify_certificate(&impl->verify_cert, impl->store) != 0) {
      return Error(UV_EIO);
    }
  }

  // Client context.
  impl->client_tls.random_bytes = ptls_openssl_random_bytes;
  impl->client_tls.key_exchanges = ptls_openssl_key_exchanges;
  impl->client_tls.cipher_suites = ptls_openssl_cipher_suites;
  impl->client_tls.verify_certificate =
      impl->options.verify_peer ? &impl->verify_cert.super : nullptr;
  if (ngtcp2_crypto_picotls_configure_client_context(&impl->client_tls) != 0) {
    return Error(UV_EIO);
  }

  // Server context: same suites plus the certificate chain and its key.
  impl->server_tls.random_bytes = ptls_openssl_random_bytes;
  impl->server_tls.key_exchanges = ptls_openssl_key_exchanges;
  impl->server_tls.cipher_suites = ptls_openssl_cipher_suites;
  {
    auto* sel = new Ngtcp2AlpnSelector{};
    sel->super.cb = &SelectAlpn;
    sel->backend = impl.get();
    impl->alpn_selector = sel;
    impl->server_tls.on_client_hello = &sel->super;
  }
  if (ngtcp2_crypto_picotls_configure_server_context(&impl->server_tls) != 0) {
    return Error(UV_EIO);
  }
  if (impl->server_side) {
    if (ptls_load_certificates(&impl->server_tls, impl->options.cert_file.c_str()) != 0) {
      return Error(UV_EINVAL);
    }
    EVP_PKEY* key = LoadPrivateKey(impl->options.key_file);
    if (key == nullptr) return Error(UV_EINVAL);
    const int rc = ptls_openssl_init_sign_certificate(&impl->sign_cert, key);
    EVP_PKEY_free(key);
    if (rc != 0) return Error(UV_EIO);
    impl->have_sign_cert = true;
    impl->server_tls.sign_certificate = &impl->sign_cert.super;
  }

  if (loop != nullptr) {
    int err = 0;
    impl->timer = Timer::Create(loop, &err);
    if (!impl->timer) return Error(err != 0 ? err : UV_ENOMEM);
  }

  return std::shared_ptr<Ngtcp2Backend>(new Ngtcp2Backend(std::move(impl)));
}

Ngtcp2Options& Ngtcp2Backend::options() noexcept { return impl_->options; }

Result<void> Ngtcp2Backend::Attach(QuicBackendContext context) {
  Impl& d = *impl_;
  if (!context.send) return Error(UV_EINVAL);
  if (context.max_datagram_bytes < kMinQuicDatagramBytes) {
    // A cap below the RFC 9000 Initial padding floor cannot be honoured by any
    // compliant stack, so refuse rather than clamp and then fail the handshake
    // in a much more confusing way.
    return Error(UV_EINVAL);
  }
  d.ctx = std::move(context);
  d.attached = true;
  d.peer = d.ctx.peer;
  d.send_cap = std::min(d.ctx.max_datagram_bytes, kMinQuicDatagramBytes);
  return Result<void>{};
}

namespace {

/// Settings/transport-params shared by client and server creation.
ngtcp2_settings MakeSettings(const Ngtcp2Backend::Impl& d, ngtcp2_cc_algo cc_algo) {
  ngtcp2_settings settings;
  ngtcp2_settings_default(&settings);
  settings.initial_ts = d.Now();
  settings.cc_algo = cc_algo;
  settings.max_tx_udp_payload_size = d.send_cap;
  // The 2-byte prefix is added outside this stack, so any PMTUD growth would push
  // past the path limit the owner already accounted for.  Keeping every datagram
  // at the inner ceiling is both correct and the fastest shape here.
  settings.no_tx_udp_payload_size_shaping = 1;
  // ngtcp2 defaults to acknowledging every 2nd ack-eliciting packet, which on a
  // bulk transfer means a standalone ACK datagram per couple of data packets -
  // each one a full write + feed pair through the owner's socket path.  The
  // default of 16 collapses most of those (see Ngtcp2Options::ack_thresh).
  if (d.options.ack_thresh != 0) settings.ack_thresh = d.options.ack_thresh;
  settings.initial_rtt = 100 * NGTCP2_MILLISECONDS;
  settings.handshake_timeout = 10 * NGTCP2_SECONDS;
  return settings;
}

ngtcp2_transport_params MakeTransportParams(const Ngtcp2Backend::Impl& d) {
  ngtcp2_transport_params params;
  ngtcp2_transport_params_default(&params);
  params.initial_max_stream_data_bidi_local = 256 * 1024;
  params.initial_max_stream_data_bidi_remote = 256 * 1024;
  params.initial_max_stream_data_uni = 256 * 1024;
  params.initial_max_data = 1024 * 1024;
  params.initial_max_streams_bidi = 8;
  params.initial_max_streams_uni = 3;
  params.max_idle_timeout = 30 * NGTCP2_SECONDS;
  params.max_udp_payload_size = NGTCP2_MAX_UDP_PAYLOAD_SIZE;
  params.active_connection_id_limit = 7;
  (void)d;
  return params;
}

ngtcp2_cc_algo CcAlgoOf(const Ngtcp2Backend::Impl& d) {
  bool ok = true;
  return ParseCcAlgo(d.options.cc_algo, &ok);
}

}  // namespace

Task<Result<void>> Ngtcp2Backend::Connect(const Endpoint& peer, CancelToken token) {
  // Not a coroutine itself on purpose: a coroutine frame stores parameters, and
  // a `const Endpoint&` parameter would then reference a caller temporary that
  // is gone once the call returns.  Copying before any suspension point is what
  // makes `Connect(Endpoint::FromString("1.2.3.4:5"))` safe.
  return DoConnect(Endpoint(peer), token);
}

Task<Result<void>> Ngtcp2Backend::DoConnect(Endpoint peer, CancelToken token) {
  (void)token;
  Impl& d = *impl_;
  if (!d.attached || !d.ctx.send) co_return Error(UV_EINVAL);
  if (!peer.valid()) co_return Error(UV_EINVAL);
  if (d.server_side) co_return Error(UV_EINVAL);  // a server context accepts, never dials
  if (d.conn != nullptr) co_return Error(UV_EINVAL);

  ngtcp2_cid dcid;
  dcid.datalen = NGTCP2_MAX_CIDLEN;
  FillRandom(dcid.data, dcid.datalen);
  ngtcp2_cid scid;
  scid.datalen = NGTCP2_MAX_CIDLEN;
  FillRandom(scid.data, scid.datalen);

  if (!InitPath(&d.path, d, peer)) co_return Error(UV_EINVAL);

  ngtcp2_callbacks cb = MakeCallbacks();
  ngtcp2_settings settings = MakeSettings(d, CcAlgoOf(d));
  ngtcp2_transport_params params = MakeTransportParams(d);
  const int rv = ngtcp2_conn_client_new(&d.conn, &dcid, &scid, &d.path.path, NGTCP2_PROTO_VER_V1, &cb,
                                       &settings, &params, nullptr, &d);
  if (rv != 0) {
    d.conn = nullptr;
    co_return Error(MapNgtcp2Error(rv));
  }

  d.tls = ptls_client_new(&d.client_tls);
  if (d.tls == nullptr) co_return Error(UV_EIO);
  const std::string sni = d.options.sni.empty() ? std::string("uvpp.local") : d.options.sni;
  if (ptls_set_server_name(d.tls, sni.c_str(), sni.size()) != 0) co_return Error(UV_EIO);

  ngtcp2_crypto_picotls_ctx_init(&d.cptls);
  d.cptls.ptls = d.tls;
  *ptls_get_data_ptr(d.tls) = &d.conn_ref;
  d.cptls.handshake_properties.additional_extensions = d.extensions;
  if (ngtcp2_crypto_picotls_configure_client_session(&d.cptls, d.conn) != 0) {
    co_return Error(UV_EIO);
  }
  d.cptls.handshake_properties.client.negotiated_protocols.list = &d.alpn_iovec;
  d.cptls.handshake_properties.client.negotiated_protocols.count = 1;
  ngtcp2_conn_set_tls_native_handle(d.conn, &d.cptls);

  d.peer = peer;
  // Stream 0 is what the Stream facade exposes; a client announces it lazily,
  // once the handshake has told it how many streams the peer allows (see
  // WriteOne), because opening earlier is rejected with STREAM_ID_BLOCKED.
  BindStream(0);

  const int pumped = Pump();
  if (pumped < 0) co_return Error(pumped);
  co_return Result<void>{};
}

int Ngtcp2Backend::AcceptServerConn(const Endpoint& from, const std::uint8_t* bytes,
                                       std::size_t length) {
  Impl& d = *impl_;
  ngtcp2_pkt_hd hd;
  if (ngtcp2_accept(&hd, bytes, length) != 0) return -1;

  ngtcp2_cid scid;
  scid.datalen = NGTCP2_MAX_CIDLEN;
  FillRandom(scid.data, scid.datalen);

  if (!InitPath(&d.path, d, from)) return -1;

  ngtcp2_callbacks cb = MakeCallbacks();
  ngtcp2_settings settings = MakeSettings(d, CcAlgoOf(d));
  ngtcp2_transport_params params = MakeTransportParams(d);
  // A server must echo the client's original DCID (the one it put in its first
  // Initial); ngtcp2 asserts on it and the client validates it on receipt.
  params.original_dcid = hd.dcid;
  params.original_dcid_present = 1;
  const int rv = ngtcp2_conn_server_new(&d.conn, &hd.scid, &scid, &d.path.path, hd.version, &cb,
                                       &settings, &params, nullptr, &d);
  if (rv != 0) {
    d.conn = nullptr;
    return -1;
  }

  d.tls = ptls_server_new(&d.server_tls);
  if (d.tls == nullptr) return -1;

  ngtcp2_crypto_picotls_ctx_init(&d.cptls);
  d.cptls.ptls = d.tls;
  *ptls_get_data_ptr(d.tls) = &d.conn_ref;
  d.cptls.handshake_properties.additional_extensions = d.extensions;
  if (ngtcp2_crypto_picotls_configure_server_session(&d.cptls) != 0) return -1;
  ngtcp2_conn_set_tls_native_handle(d.conn, &d.cptls);

  d.peer = from;
  return 0;
}

int Ngtcp2Backend::FeedDatagram(const Endpoint& from,
                                   std::span<const std::uint8_t> datagram) {
  Impl& d = *impl_;
  if (datagram.empty()) return 0;
  if (datagram.size() > kMaxInboundDatagramBytes) {
    ++d.dropped_in;
    return 0;
  }
  if (d.closed) {
    ++d.dropped_in;
    return 0;
  }

  if (d.pumping || d.draining) {
    if (d.inbound.size() >= Impl::kMaxQueuedIn) {
      ++d.dropped_in;
      return 0;
    }
    Impl::Inbound& slot = d.inbound.emplace_back();
    slot.from = from;
    slot.length = datagram.size();
    std::memcpy(slot.bytes, datagram.data(), datagram.size());
    d.pump_again = true;
    return 0;
  }

  const int pumped = PumpAndFeed(from, datagram);
  return pumped < 0 ? pumped : 0;
}

int Ngtcp2Backend::PumpAndFeed(const Endpoint& from,
                                  std::span<const std::uint8_t> datagram) {
  Impl& d = *impl_;
  Impl::Inbound& slot = d.inbound.emplace_back();
  slot.from = from;
  slot.length = datagram.size();
  std::memcpy(slot.bytes, datagram.data(), datagram.size());
  return Pump();
}

int Ngtcp2Backend::ProcessInbound(const Endpoint& from, const std::uint8_t* bytes,
                                     std::size_t length) {
  Impl& d = *impl_;
  ++d.datagrams_in;

  if (d.conn == nullptr) {
    if (!d.server_side) {
      // A client has no connection yet: nothing here can be for us.
      ++d.dropped_in;
      return 0;
    }
    if (AcceptServerConn(from, bytes, length) != 0) {
      ++d.dropped_in;
      return 0;
    }
  }

  ngtcp2_path_storage ps;
  if (!InitPath(&ps, d, from)) {
    ++d.dropped_in;
    return 0;
  }
  ngtcp2_pkt_info pi{};
  const int rc = ngtcp2_conn_read_pkt(d.conn, &ps.path, &pi, bytes, length, d.Now());
  if (rc != 0) {
    // Malformed, duplicate, or for a connection we no longer have.  Not an error
    // for the caller: the shared socket also carries STUN and KCP, and one bad
    // datagram must not stop the pump.
    ++d.dropped_in;
    if (rc == NGTCP2_ERR_DRAINING || rc == NGTCP2_ERR_CLOSING) {
      MarkClosed(UV_ECONNRESET);
    }
  }
  return 0;
}

void Ngtcp2Backend::DrainInbound() {
  Impl& d = *impl_;
  d.draining = true;
  constexpr std::size_t kMaxDrain = 4 * Impl::kMaxQueuedIn;
  std::size_t processed = 0;
  while (!d.inbound.empty() && processed < kMaxDrain) {
    Impl::Inbound item = std::move(d.inbound.front());
    d.inbound.pop_front();
    ++processed;
    ProcessInbound(item.from, item.bytes, item.length);
  }
  d.draining = false;
  if (!d.inbound.empty()) d.pump_again = true;
}

int Ngtcp2Backend::WriteOne() {
  Impl& d = *impl_;
  if (d.conn == nullptr || d.closed) return 0;

  const std::size_t pending = d.out.size() - d.out_off;
  if (!d.stream_opened && !d.server_side && d.ready) {
    int64_t sid = -1;
    if (ngtcp2_conn_open_bidi_stream(d.conn, &sid, nullptr) == 0) {
      d.stream_opened = true;
      d.stream_id = static_cast<std::uint64_t>(sid);
    }
  }
  const bool data_left = pending != 0 && d.stream_opened && !d.stream_blocked;
  const bool fin_left = d.out_fin && !d.fin_sent && d.stream_opened;
  if (!data_left && !fin_left) {
    // Nothing of ours to push; control frames (ACKs, handshake crypto) may still
    // be pending, so fall through with no stream attached.
  }

  for (int attempt = 0; attempt < 2; ++attempt) {
    std::uint8_t buffer[kMaxInboundDatagramBytes];
    ngtcp2_path_storage ps;
    if (!InitPath(&ps, d, d.peer)) return 0;
    ngtcp2_pkt_info pi{};

    const bool with_data = attempt == 0 && (data_left || fin_left);
    int64_t sid = -1;
    ngtcp2_vec vec{};
    std::size_t vec_cnt = 0;
    std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_NONE;
    if (with_data) {
      sid = static_cast<int64_t>(d.stream_id);
      if (pending != 0) {
        vec.base = reinterpret_cast<std::uint8_t*>(const_cast<char*>(d.out.data() + d.out_off));
        vec.len = pending;
        vec_cnt = 1;
      } else {
        flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;  // a pure FIN, nothing to carry
      }
    }

    ngtcp2_ssize datalen = 0;
    const ngtcp2_ssize n =
        ngtcp2_conn_writev_stream(d.conn, &ps.path, &pi, buffer, d.send_cap, &datalen, flags, sid,
                                  vec_cnt != 0 ? &vec : nullptr, vec_cnt, d.Now());
    if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
      // Flow control said no.  Remember it (an ACK will clear it) and retry this
      // same call without stream data so control frames still get out.
      d.stream_blocked = true;
      if (attempt == 0) continue;
      return 0;
    }
    if (n == NGTCP2_ERR_STREAM_SHUT_WR) {
      d.fin_sent = true;
      if (attempt == 0) continue;
      return 0;
    }
    if (n < 0) return MapNgtcp2Error(static_cast<int>(n));
    if (n == 0) return 0;

    if (with_data) {
      if (datalen > 0) {
        d.out_off += static_cast<std::size_t>(datalen);
        if (d.out_off == d.out.size()) {
          d.out.clear();
          d.out_off = 0;
        }
      }
      if ((flags & NGTCP2_WRITE_STREAM_FLAG_FIN) != 0 && d.out_off == d.out.size()) {
        d.fin_sent = true;
      }
    }

    Endpoint dest = EndpointOf(ps.path.remote);
    if (!dest.valid()) dest = d.peer;
    if (!d.ctx.send) return UV_EINVAL;
    const int sent = d.ctx.send(dest, std::span<const std::uint8_t>(buffer, static_cast<std::size_t>(n)));
    ++d.datagrams_out;
    d.largest_out = std::max(d.largest_out, static_cast<std::size_t>(n));
    if (sent != 0) return sent < 0 ? sent : UV_EIO;
    return 1;
  }
  return 0;
}

int Ngtcp2Backend::Pump() {
  Impl& d = *impl_;
  if (d.pumping) {
    d.pump_again = true;
    return 0;
  }
  d.pumping = true;

  int result = 0;
  constexpr int kMaxPasses = 512;
  for (int pass = 0; pass < 8; ++pass) {
    d.pump_again = false;
    // Receive first, send once: feeds that arrived while we were sending are
    // already queued, so the next round digests them in the same batch.
    DrainInbound();
    if (d.conn == nullptr) {
      if (!d.pump_again) break;
      continue;
    }
    for (int i = 0; i < kMaxPasses; ++i) {
      const int rc = WriteOne();
      if (rc < 0) {
        result = rc;
        break;
      }
      if (rc == 0) break;
    }
    if (result != 0 || !d.pump_again) break;
  }

  d.pumping = false;
  ArmTimer();
  return result;
}

void Ngtcp2Backend::ArmTimer() {
  Impl& d = *impl_;
  if (!d.timer) return;
  if (d.conn == nullptr || d.closed) {
    d.timer->Stop();
    return;
  }
  const std::uint64_t now = d.Now();
  const ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry(d.conn);
  std::uint64_t delay_ns = 0;
  if (expiry != UINT64_MAX) {
    delay_ns = expiry > now ? expiry - now : 0;
  } else {
    delay_ns = 1000ull * 1000ull;  // 1 ms: keep key-rotation / idle timers close
  }
  const auto delay = std::chrono::milliseconds((delay_ns + 999999) / 1000000);
  d.timer->Stop();
  d.timer->Start(delay, [this]() { OnTimer(); });
}

void Ngtcp2Backend::OnTimer() {
  if (impl_ == nullptr) return;
  Impl& d = *impl_;
  if (d.conn != nullptr && !d.closed) {
    const uint64_t now = d.Now();
    const ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry(d.conn);
    if (expiry != UINT64_MAX && expiry <= now) {
      const int rc = ngtcp2_conn_handle_expiry(d.conn, now);
      if (rc != 0) d.last_error = MapNgtcp2Error(rc);
    }
  }
  const int rc = Pump();
  if (rc < 0) d.last_error = rc;
}

std::uint64_t Ngtcp2Backend::NextWakeTimeUs() const {
  if (impl_->conn == nullptr) return 0;
  const ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry(impl_->conn);
  if (expiry == UINT64_MAX) return 0;
  return expiry / 1000;  // nanoseconds -> microseconds (QuicBackend's unit)
}

bool Ngtcp2Backend::is_closed() const noexcept { return impl_->closed; }

bool Ngtcp2Backend::ready() const noexcept { return impl_->ready; }

std::string Ngtcp2Backend::negotiated_alpn() const {
  if (impl_->tls == nullptr) return {};
  const char* alpn = ptls_get_negotiated_protocol(impl_->tls);
  return alpn != nullptr ? std::string(alpn) : std::string();
}

void Ngtcp2Backend::BindStream(std::uint64_t stream_id) {
  Impl& d = *impl_;
  d.stream_id = stream_id;
  d.stream_bound = true;
  // A server never announces streams itself: anything bound here arrived from
  // the peer and is already open on the wire.
  if (d.server_side) d.stream_opened = true;
  if (!d.stream) {
    d.stream = std::shared_ptr<Ngtcp2Stream>(new Ngtcp2Stream(this, d.loop, stream_id));
  }
}

void Ngtcp2Backend::DeliverStreamData(std::uint64_t stream_id, const std::uint8_t* bytes,
                                        std::size_t length, bool fin) {
  Impl& d = *impl_;
  if (!d.stream_bound || d.stream_id != stream_id) BindStream(stream_id);
  Ngtcp2Stream::Impl* s = d.stream->impl_.get();
  if (bytes != nullptr && length != 0) {
    if (s->offset != 0 && s->offset == s->inbound.size()) {
      s->inbound.clear();
      s->offset = 0;
    }
    s->inbound.append(reinterpret_cast<const char*>(bytes), length);
  }
  if (fin) s->peer_fin = true;
  WakeReaders(s, 0);
}

void Ngtcp2Backend::MarkClosed(int code) noexcept {
  Impl& d = *impl_;
  if (d.closed) return;
  d.closed = true;
  d.ready = false;
  if (d.timer) d.timer->Stop();
  if (d.stream) {
    Ngtcp2Stream::Impl* s = d.stream->impl_.get();
    s->closed = true;
    s->error = code < 0 ? code : UV_EOF;
    WakeReaders(s, s->error);
    WakeCloseWaiters(s);
  }
}

int Ngtcp2Backend::QueueStreamData(std::uint64_t stream_id, std::string_view data, bool fin) {
  Impl& d = *impl_;
  if (d.conn == nullptr) return UV_ENOTCONN;
  if (d.closed) return UV_EPIPE;
  if (d.fin_sent) return UV_EPIPE;
  const std::size_t queued = d.out.size() - d.out_off;
  if (queued + data.size() > kMaxQueuedOutBytes) return UV_EAGAIN;

  if (d.out_off != 0 && d.out_off >= 64 * 1024) {
    d.out.erase(0, d.out_off);
    d.out_off = 0;
  }
  if (!data.empty()) d.out.append(data.data(), data.size());
  if (fin) d.out_fin = true;

  if (!d.stream_bound) BindStream(stream_id);
  const int pumped = Pump();
  return pumped < 0 ? pumped : 0;
}

std::uint64_t Ngtcp2Backend::bound_stream_id() const noexcept {
  return impl_->stream_bound ? impl_->stream_id : 0;
}

std::vector<std::string> Ngtcp2Backend::local_cids() const {
  std::vector<std::string> out;
  if (impl_->conn == nullptr) return out;
  // 两次调用是 ngtcp2 的约定：dest 传 nullptr 只问条数，再把缓冲给足。
  const std::size_t n = ngtcp2_conn_get_scid(impl_->conn, nullptr);
  if (n == 0) return out;
  std::vector<ngtcp2_cid> cids(n);
  const std::size_t got = ngtcp2_conn_get_scid(impl_->conn, cids.data());
  out.reserve(got);
  for (std::size_t i = 0; i < got; ++i) {
    out.emplace_back(reinterpret_cast<const char*>(cids[i].data), cids[i].datalen);
  }
  return out;
}

std::uint64_t Ngtcp2Backend::datagrams_out() const noexcept { return impl_->datagrams_out; }

std::size_t Ngtcp2Backend::largest_datagram_out() const noexcept { return impl_->largest_out; }

Task<Result<void>> Ngtcp2Backend::Migrate(const Endpoint& new_peer, CancelToken token) {
  // Same reasoning as Connect(): hand the frame a value, not a reference.
  return DoMigrate(Endpoint(new_peer), token);
}

Task<Result<void>> Ngtcp2Backend::DoMigrate(Endpoint new_peer, CancelToken token) {
  (void)token;
  Impl& d = *impl_;
  if (d.conn == nullptr) co_return Error(UV_ENOTCONN);
  if (!new_peer.valid()) co_return Error(UV_EINVAL);
  if (!d.ready || !d.confirmed) co_return Error(UV_EAGAIN);

  ngtcp2_path_storage np;
  if (!BuildMigrationPath(&np, d, new_peer)) co_return Error(UV_EINVAL);
  const int rc = ngtcp2_conn_initiate_migration(d.conn, &np.path, d.Now());
  if (rc != 0) co_return Error(MapNgtcp2Error(rc));

  if (!d.old_peer.valid()) d.old_peer = d.peer;
  ngtcp2_path_storage_init(&d.path, np.path.local.addr, np.path.local.addrlen,
                           np.path.remote.addr, np.path.remote.addrlen, nullptr);
  d.peer = new_peer;
  ++d.migrations;
  const int pumped = Pump();
  if (pumped < 0) co_return Error(pumped);
  co_return Result<void>{};
}

void Ngtcp2Backend::Rollback() noexcept {
  Impl& d = *impl_;
  if (d.conn == nullptr || !d.old_peer.valid()) return;
  ngtcp2_path_storage np;
  if (!BuildMigrationPath(&np, d, d.old_peer)) return;
  if (ngtcp2_conn_initiate_migration(d.conn, &np.path, d.Now()) == 0) {
    ++d.rollbacks;
    d.peer = d.old_peer;
    d.old_peer = Endpoint{};
    Pump();
  }
}

std::shared_ptr<Stream> Ngtcp2Backend::stream() const {
  return impl_->stream ? std::static_pointer_cast<Stream>(impl_->stream) : nullptr;
}

Endpoint Ngtcp2Backend::peer_endpoint() const {
  // What Connect()/Migrate()/Attach() asked us to talk to.  ngtcp2 keeps its own
  // path internally and only switches after the PATH_CHALLENGE round trip, so
  // reporting its answer here would say "the old address" right after Migrate().
  return impl_->peer;
}

QuicBackendStats Ngtcp2Backend::stats() const {
  const Impl& d = *impl_;
  QuicBackendStats s;
  s.path_challenges_sent = d.migrations;
  s.path_responses_received = d.path_validated;
  s.migrations = d.migrations;
  s.rollbacks = d.rollbacks;
  s.tls13_verified = d.ready;
  return s;
}

LinkMetrics Ngtcp2Backend::link_metrics() const {
  Impl& d = *impl_;
  LinkMetrics m;
  if (d.conn != nullptr) {
    ngtcp2_conn_info info;
    ngtcp2_conn_get_conn_info(d.conn, &info);
    m.rtt_ms = static_cast<double>(info.smoothed_rtt) / 1'000'000.0;  // ns -> ms
  }
  return m;
}

void Ngtcp2Backend::Close() {
  Impl& d = *impl_;
  if (d.closed) return;
  if (d.conn != nullptr) {
    // Flush a CONNECTION_CLOSE so the peer learns immediately instead of waiting
    // for its idle timeout.  A failure here is not worth reporting: the local
    // side is closing either way.
    ngtcp2_path_storage ps;
    if (InitPath(&ps, d, d.peer)) {
      ngtcp2_ccerr ccerr;
      ngtcp2_ccerr_default(&ccerr);
      for (int i = 0; i < 2; ++i) {
        std::uint8_t buffer[kMaxInboundDatagramBytes];
        ngtcp2_pkt_info pi{};
        const ngtcp2_ssize n = ngtcp2_conn_write_connection_close(
            d.conn, &ps.path, &pi, buffer, d.send_cap, &ccerr, d.Now());
        if (n <= 0) break;
        if (!d.ctx.send) break;
        Endpoint dest = EndpointOf(ps.path.remote);
        if (!dest.valid()) dest = d.peer;
        if (d.ctx.send(dest, std::span<const std::uint8_t>(buffer, static_cast<std::size_t>(n))) != 0) {
          break;
        }
        ++d.datagrams_out;
        d.largest_out = std::max(d.largest_out, static_cast<std::size_t>(n));
      }
    }
  }
  if (d.timer) d.timer->Stop();
  MarkClosed(UV_EOF);
}

}  // namespace p2p
}  // namespace uvpp

#endif  // UVPP_HAS_NGTCP2
