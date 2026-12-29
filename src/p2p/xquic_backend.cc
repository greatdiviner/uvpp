// uvpp - xquic backend: engine owns the connection, packets are pushed in and
// pulled out through callbacks.  No socket, no event loop of its own.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/xquic_backend.h>

#if defined(UVPP_HAS_XQUIC) && UVPP_HAS_XQUIC

#include <uvpp/core/go.h>  // detail::ParkNode: the parking shape every awaiter uses
#include <uvpp/core/timer.h>

#include <xquic/xquic.h>
#include <xquic/xquic_typedef.h>
// xqc_client_connect() is not in the public header set: xquic's own HTTP/3 layer
// calls it exactly the same way, and it is the only entry point that takes the
// peer address as an argument instead of a socket.  The header has no
// `extern "C"` guard of its own while the definition lives in a .c file, so the
// include is wrapped here - otherwise the reference comes out C++-mangled and the
// link fails.
extern "C" {
#include "transport/xqc_client.h"
}

#include <sys/time.h>

#include <cstdio>
#include <cstdlib>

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
/// 1200 bytes.  A backend may therefore never be handed a smaller cap.
constexpr std::size_t kMinQuicDatagramBytes = 1200;

/// One datagram's worth of scratch space.  The inner ceiling is 1200 (see
/// kP2pQuicMaxDatagramBytes), so anything above that is already out of contract.
constexpr std::size_t kMaxInboundDatagramBytes = 1280;

/// Cap on our own stream write queue.  xquic buffers stream data internally but
/// answers -XQC_EAGAIN when its send window is full, so the leftover lives here.
constexpr std::size_t kMaxQueuedOutBytes = 4u * 1024 * 1024;

/// xquic's own clock is gettimeofday() (see src/common/xqc_time.c): every
/// timestamp it takes from the application - recv_time, and the wake_after it
/// hands to set_event_timer - is on that wall clock, so the adapter must use it
/// too or its timers come out ~50 years early.
std::uint64_t WallMicros() {
  timeval tv{};
  ::gettimeofday(&tv, nullptr);
  return static_cast<std::uint64_t>(tv.tv_sec) * 1000000ull +
         static_cast<std::uint64_t>(tv.tv_usec);
}

/// Maps an xquic negative return code onto the uvpp error space.  xquic uses the
/// `-XQC_E*` convention, which happens to line up with errno's names but not
/// with its values.
int MapXqcError(xqc_int_t code) {
  if (code >= 0) return 0;
  switch (-code) {
    case XQC_EMALLOC:
      return UV_ENOMEM;
    case XQC_ENOBUF:
      return UV_ENOBUFS;
    case XQC_EAGAIN:
      return UV_EAGAIN;
    case XQC_EPARAM:
      return UV_EINVAL;
    case XQC_EPROTO:
    case XQC_ESTATE:
    case XQC_ESTREAM_ST:
    case XQC_ESTREAM_RESET:
      return UV_EPROTO;
    case XQC_ECONN_BLOCKED:
    case XQC_ESTREAM_BLOCKED:
      return UV_EAGAIN;
    case XQC_EALPN_NOT_SUPPORTED:
    case XQC_EALPN_NOT_REGISTERED:
      return UV_EPROTONOSUPPORT;
    default:
      return UV_EIO;
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// P2pXquicStream
// ---------------------------------------------------------------------------

struct P2pXquicStream::Impl {
  P2pXquicBackend* owner = nullptr;
  Loop* loop = nullptr;
  std::uint64_t stream_id = 0;

  std::string inbound;     ///< bytes xquic handed up, not yet read
  std::size_t offset = 0;  ///< consumed prefix of |inbound|
  std::vector<std::shared_ptr<detail::ParkNode>> readers;
  std::vector<std::shared_ptr<detail::ParkNode>> close_waiters;

  bool peer_fin = false;  ///< peer sent FIN: EOF once |inbound| drains
  bool closed = false;
  int error = 0;  ///< negative code delivered to parked and future reads

  std::size_t ReadableSize() const noexcept { return inbound.size() - offset; }
};

namespace {

/// One parked `P2pXquicStream::ReadChunk()`.  Same shape as the other QUIC
/// backends': a heap node plus a cancellation hook, so a cancelled frame cannot
/// be resumed later with stale bytes.
class ReadAwaiter {
 public:
  ReadAwaiter(P2pXquicStream::Impl* impl, CancelToken token) noexcept
      : impl_(impl), loop_(impl->loop), token_(std::move(token)) {}

  ReadAwaiter(ReadAwaiter&& other) noexcept
      : impl_(other.impl_),
        loop_(other.loop_),
        token_(std::move(other.token_)),
        node_(std::move(other.node_)),
        hook_(std::move(other.hook_)),
        code_(other.code_) {}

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
  P2pXquicStream::Impl* impl_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::ParkNode> node_;
  detail::HookRegistration hook_;
  int code_ = 0;
};

void WakeReaders(P2pXquicStream::Impl* impl, int code) {
  auto waiters = std::move(impl->readers);
  impl->readers.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(code);
    node->Wake();
  }
}

void WakeCloseWaiters(P2pXquicStream::Impl* impl) {
  auto waiters = std::move(impl->close_waiters);
  impl->close_waiters.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(impl->error);
    node->Wake();
  }
}

}  // namespace

P2pXquicStream::P2pXquicStream(P2pXquicBackend* owner, Loop* loop,
                               std::uint64_t stream_id) noexcept
    : owner_(owner), impl_(std::make_unique<Impl>()) {
  impl_->owner = owner;
  impl_->loop = loop;
  impl_->stream_id = stream_id;
}

P2pXquicStream::~P2pXquicStream() {
  WakeReaders(impl_.get(), UV_EOF);
  WakeCloseWaiters(impl_.get());
}

Loop* P2pXquicStream::loop() const noexcept { return impl_ ? impl_->loop : nullptr; }

bool P2pXquicStream::IsOpen() const noexcept {
  return impl_ && !impl_->closed && owner_ != nullptr;
}

std::string P2pXquicStream::LocalName() const {
  return impl_ ? "quic:stream/" + std::to_string(impl_->stream_id) : std::string("quic:?");
}

std::string P2pXquicStream::PeerName() const {
  if (owner_ == nullptr) return "quic:?";
  const Endpoint peer = const_cast<P2pXquicBackend*>(owner_)->peer_endpoint();
  return peer.valid() ? peer.ToString() : std::string("quic:?");
}

std::size_t P2pXquicStream::ReadableSize() const noexcept {
  return impl_ ? impl_->ReadableSize() : 0;
}

Task<Result<std::string>> P2pXquicStream::ReadChunk(CancelToken token) {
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

Task<Result<std::size_t>> P2pXquicStream::WriteV(std::span<const std::string_view> parts,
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

Task<Result<std::size_t>> P2pXquicStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                      std::string_view slice,
                                                      CancelToken token) {
  if (!owner) co_return Error(UV_EINVAL);
  const std::string_view view = slice.empty() ? owner->View() : slice;
  co_return co_await WriteV(std::span<const std::string_view>(&view, 1), std::move(token));
}

Task<Result<void>> P2pXquicStream::Shutdown(CancelToken token) {
  (void)token;
  if (owner_ != nullptr && impl_ != nullptr && !impl_->closed) {
    owner_->QueueStreamData(impl_->stream_id, {}, true);
  }
  co_return Result<void>{};
}

Task<Result<void>> P2pXquicStream::WaitClosed(CancelToken token) {
  Impl* d = impl_.get();
  if (d == nullptr) co_return Error(UV_EINVAL);
  if (d->closed) co_return Result<void>{};
  const auto parked = co_await ReadAwaiter(d, token);  // any wake re-checks state
  if (!parked && !d->closed) co_return Error(parked.error());
  co_return Result<void>{};
}

void P2pXquicStream::Close() noexcept {
  if (impl_ == nullptr || impl_->closed) return;
  impl_->closed = true;
  impl_->error = UV_EOF;
  WakeReaders(impl_.get(), UV_EOF);
  WakeCloseWaiters(impl_.get());
}

// ---------------------------------------------------------------------------
// P2pXquicBackend::Impl
// ---------------------------------------------------------------------------

struct P2pXquicBackend::Impl {
  P2pXquicBackend* owner = nullptr;
  bool log_enabled = false;  ///< mirrored from UVPP_XQUIC_LOG in Create()
  Loop* loop = nullptr;
  P2pXquicOptions options{};
  P2pQuicBackendContext ctx{};
  bool attached = false;
  bool server_side = false;
  bool ready = false;   ///< TLS 1.3 handshake completed
  bool closed = false;

  // The three callback tables must outlive the engine, so they are members
  // rather than locals in Create().
  xqc_engine_callback_t engine_cbs{};
  xqc_transport_callbacks_t transport_cbs{};
  xqc_app_proto_callbacks_t app_cbs{};
  xqc_conn_settings_t conn_settings{};
  xqc_conn_ssl_config_t conn_ssl{};
  xqc_engine_ssl_config_t engine_ssl{};
  xqc_config_t config{};

  xqc_engine_t* engine = nullptr;
  xqc_connection_t* conn = nullptr;
  xqc_cid_t cid{};
  bool have_cid = false;

  /// Backs engine_ssl.cert_file / private_key_file, which are `char*`.
  std::string cert_file_storage;
  std::string key_file_storage;
  std::string alpn_storage;
  std::string sni_storage;

  /// Where the owner says the shared UdpMainSocket is bound.  xquic records a
  /// local address per packet; we never own a socket to ask.
  sockaddr_storage local_addr{};
  socklen_t local_len = 0;

  Endpoint peer{};
  Endpoint old_peer{};

  std::shared_ptr<Timer> timer;
  std::uint64_t deadline_us = 0;  ///< engine-requested next wakeup, wall clock
  bool timer_armed = false;

  std::shared_ptr<P2pXquicStream> stream;
  xqc_stream_t* xstream = nullptr;
  std::uint64_t stream_id = 0;
  bool stream_bound = false;
  bool stream_opened = false;

  std::string out;          ///< bytes xquic would not take (EAGAIN)
  std::size_t out_off = 0;
  bool out_fin = false;     ///< caller asked for FIN
  bool fin_sent = false;

  std::size_t send_cap = kMinQuicDatagramBytes;
  std::uint64_t datagrams_out = 0;
  std::uint64_t datagrams_in = 0;
  std::uint64_t dropped_in = 0;
  std::size_t largest_out = 0;
  std::uint64_t migrations = 0;
  std::uint64_t rollbacks = 0;
  int last_error = 0;

  bool pumping = false;
  bool pump_again = false;

  /// One datagram handed to us while we are already inside the engine.  The same
  /// recursion trap as the other backends: `send` feeds the peer, the peer pumps,
  /// its `send` feeds us back.  Queue + iterative drain keeps frame depth flat.
  struct Inbound {
    Endpoint from{};
    std::size_t length = 0;
    std::uint8_t bytes[kMaxInboundDatagramBytes]{};
  };
  static constexpr std::size_t kMaxQueuedIn = 1024;
  std::deque<Inbound> inbound{};

  std::vector<std::shared_ptr<detail::ParkNode>> connect_waiters;

  std::size_t QueuedOut() const noexcept { return out.size() - out_off; }
};

namespace {

using Impl = P2pXquicBackend::Impl;

// --- transport callbacks ---------------------------------------------------

ssize_t OnWrite(const unsigned char* buf, size_t size, const struct sockaddr* peer,
                socklen_t peer_len, void* user_data) {
  auto* d = static_cast<Impl*>(user_data);
  if (d == nullptr || !d->attached || !d->ctx.send) return XQC_SOCKET_ERROR;
  Endpoint to;
  if (peer == nullptr ||
      Endpoint::FromSockaddr(peer, static_cast<socklen_t>(peer_len), &to) != 0) {
    return XQC_SOCKET_ERROR;
  }
  const auto rc = d->ctx.send(to, std::span<const std::uint8_t>(buf, size));
  if (rc < 0) return XQC_SOCKET_ERROR;
  ++d->datagrams_out;
  d->largest_out = std::max(d->largest_out, size);
  return static_cast<ssize_t>(size);
}

ssize_t OnStatelessReset(const unsigned char* buf, size_t size, const struct sockaddr* peer,
                         socklen_t peer_len, const struct sockaddr* local,
                         socklen_t local_len, void* user_data) {
  (void)buf;
  (void)size;
  (void)peer;
  (void)peer_len;
  (void)local;
  (void)local_len;
  (void)user_data;
  // We never emit stateless resets: on an authenticated P2P path a stray reset is
  // indistinguishable from an off-path attack, and the adapter's own liveness
  // checks own that decision.
  return XQC_SOCKET_ERROR;
}

void OnSetTimer(xqc_usec_t wake_after, void* engine_user_data) {
  auto* d = static_cast<Impl*>(engine_user_data);
  if (d == nullptr) return;
  d->deadline_us = WallMicros() + static_cast<std::uint64_t>(wake_after);
  d->timer_armed = true;
}

/// xquic's own logger.  It is silent unless the engine was created with
/// UVPP_XQUIC_LOG set (see ParseLogLevel), so a production build pays nothing and
/// a failing integration test can be diagnosed without a debugger.
void OnLogWrite(xqc_log_level_t level, const void* buf, size_t size, void* user_data) {
  auto* d = static_cast<Impl*>(user_data);
  if (d == nullptr || !d->log_enabled || buf == nullptr || size == 0) return;
  static const char* kNames[] = {"ERR", "WARN", "INFO", "DEBUG"};
  const char* name = (level >= 0 && level < 4) ? kNames[level] : "LOG";
  std::fprintf(stderr, "[xquic %s] %.*s", name, static_cast<int>(size),
               static_cast<const char*>(buf));
}

void OnCidUpdate(xqc_connection_t* conn, const xqc_cid_t* retire_cid, const xqc_cid_t* new_cid,
                 void* conn_user_data) {
  (void)retire_cid;
  auto* d = static_cast<Impl*>(conn_user_data);
  if (d == nullptr || new_cid == nullptr) return;
  d->conn = conn;
  d->cid = *new_cid;
  d->have_cid = true;
}

int OnRetryCondition(xqc_engine_t* engine, xqc_connection_t* conn, const xqc_cid_t* cid,
                     void* user_data) {
  (void)engine;
  (void)conn;
  (void)cid;
  (void)user_data;
  // No address-validation retry: P2P peers are always behind NATs, and an extra
  // round trip before the handshake costs more than it protects.  xquic then
  // accepts the Initial without a token, exactly like its own demos do.
  return XQC_FALSE;
}

int OnServerAccept(xqc_engine_t* engine, xqc_connection_t* conn, const xqc_cid_t* cid,
                   void* user_data) {
  (void)engine;
  auto* d = static_cast<Impl*>(user_data);
  if (d == nullptr || conn == nullptr) return -1;
  d->conn = conn;
  if (cid != nullptr) {
    d->cid = *cid;
    d->have_cid = true;
  }
  xqc_conn_set_transport_user_data(conn, d);
  return 0;
}

void OnServerRefuse(xqc_engine_t* engine, xqc_connection_t* conn, const xqc_cid_t* cid,
                    void* user_data) {
  (void)engine;
  (void)conn;
  (void)cid;
  (void)user_data;
}

// --- application-protocol callbacks ---------------------------------------

int OnConnCreate(xqc_connection_t* conn, const xqc_cid_t* cid, void* conn_user_data,
                 void* conn_proto_data) {
  (void)conn_proto_data;
  auto* d = static_cast<Impl*>(conn_user_data);
  if (d == nullptr || conn == nullptr) return -1;
  d->conn = conn;
  if (cid != nullptr) {
    d->cid = *cid;
    d->have_cid = true;
  }
  xqc_conn_set_transport_user_data(conn, d);
  return 0;
}

int OnConnClose(xqc_connection_t* conn, const xqc_cid_t* cid, void* conn_user_data,
                void* conn_proto_data) {
  (void)conn;
  (void)cid;
  (void)conn_proto_data;
  auto* d = static_cast<Impl*>(conn_user_data);
  if (d != nullptr && d->owner != nullptr) d->owner->MarkClosed(UV_ECONNRESET);
  return 0;
}

void OnHandshakeFinished(xqc_connection_t* conn, void* conn_user_data, void* conn_proto_data) {
  (void)conn;
  (void)conn_proto_data;
  auto* d = static_cast<Impl*>(conn_user_data);
  if (d == nullptr) return;
  d->ready = true;
  auto waiters = std::move(d->connect_waiters);
  d->connect_waiters.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(0);
    node->Wake();
  }
}

int OnStreamRead(xqc_stream_t* xs, void* user_data) {
  auto* d = static_cast<Impl*>(user_data);
  if (d == nullptr || d->owner == nullptr || d->stream == nullptr) return 0;
  std::uint8_t scratch[kMaxInboundDatagramBytes];
  for (;;) {
    uint8_t fin = 0;
    const ssize_t n = xqc_stream_recv(xs, scratch, sizeof(scratch), &fin);
    if (n <= 0) break;
    d->owner->DeliverStreamData(d->stream_id, scratch, static_cast<std::size_t>(n), fin != 0);
  }
  return 0;
}

int OnStreamWrite(xqc_stream_t* xs, void* user_data) {
  (void)xs;
  auto* d = static_cast<Impl*>(user_data);
  if (d == nullptr || d->owner == nullptr) return 0;
  d->owner->Pump();
  return 0;
}

int OnStreamCreate(xqc_stream_t* xs, void* strm_user_data) {
  // The second argument is the *stream's* user data, which is null for a stream
  // the peer opened - only streams we created carry ours.  The connection's user
  // data is the one thing every stream can reach, so that is the source of truth;
  // setting it on the stream here is what later read/write/close callbacks get.
  auto* d = static_cast<Impl*>(strm_user_data);
  if (d == nullptr) d = static_cast<Impl*>(xqc_get_conn_user_data_by_stream(xs));
  if (d == nullptr || d->owner == nullptr) return 0;
  xqc_stream_set_user_data(xs, d);
  d->xstream = xs;
  d->stream_opened = true;
  const xqc_stream_id_t sid = xqc_stream_id(xs);
  d->stream_id = static_cast<std::uint64_t>(sid);
  d->owner->BindStream(d->stream_id);
  return 0;
}

int OnStreamClose(xqc_stream_t* xs, void* user_data) {
  auto* d = static_cast<Impl*>(user_data);
  if (d == nullptr) return 0;
  if (d->xstream == xs) d->xstream = nullptr;
  if (d->stream) d->stream->Close();
  return 0;
}

// xquic declares reno/bbr2/copa/unlimited behind XQC_ENABLE_* build flags that are
// OFF by default, and those macros are set while compiling xquic itself, not here.
// CMake probes libxquic-static.a at configure time and defines UVPP_XQUIC_CC_* for
// whichever controllers are actually in the archive; the declarations below are
// therefore spelled out rather than taken from the header.
#if defined(UVPP_XQUIC_CC_BBR2) || defined(UVPP_XQUIC_CC_RENO) || \
    defined(UVPP_XQUIC_CC_COPA) || defined(UVPP_XQUIC_CC_UNLIMITED)
extern "C" {
#endif
#if defined(UVPP_XQUIC_CC_BBR2)
extern const xqc_cong_ctrl_callback_t xqc_bbr2_cb;
#endif
#if defined(UVPP_XQUIC_CC_RENO)
extern const xqc_cong_ctrl_callback_t xqc_reno_cb;
#endif
#if defined(UVPP_XQUIC_CC_COPA)
extern const xqc_cong_ctrl_callback_t xqc_copa_cb;
#endif
#if defined(UVPP_XQUIC_CC_UNLIMITED)
extern const xqc_cong_ctrl_callback_t xqc_unlimited_cc_cb;
#endif
#if defined(UVPP_XQUIC_CC_BBR2) || defined(UVPP_XQUIC_CC_RENO) || \
    defined(UVPP_XQUIC_CC_COPA) || defined(UVPP_XQUIC_CC_UNLIMITED)
}
#endif

const xqc_cong_ctrl_callback_t* ResolveCc(const std::string& name) {
  if (name.empty() || name == "cubic") return &xqc_cubic_cb;
  if (name == "bbr") return &xqc_bbr_cb;
#if defined(UVPP_XQUIC_CC_BBR2)
  if (name == "bbr2") return &xqc_bbr2_cb;
#endif
#if defined(UVPP_XQUIC_CC_RENO)
  if (name == "reno") return &xqc_reno_cb;
#endif
#if defined(UVPP_XQUIC_CC_COPA)
  if (name == "copa") return &xqc_copa_cb;
#endif
#if defined(UVPP_XQUIC_CC_UNLIMITED)
  if (name == "unlimited") return &xqc_unlimited_cc_cb;
#endif
  return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// Create
// ---------------------------------------------------------------------------

Result<std::shared_ptr<P2pXquicBackend>> P2pXquicBackend::Create(Loop* loop,
                                                                 P2pXquicOptions options) {
  if (options.alpn.empty() || options.alpn.size() > 255) return Error(UV_EINVAL);
  if (options.max_packet_size < kMinQuicDatagramBytes) return Error(UV_EINVAL);
  if (options.server && (options.cert_file.empty() || options.key_file.empty())) {
    return Error(UV_EINVAL);
  }
  const xqc_cong_ctrl_callback_t* cc = ResolveCc(options.cc_algo);
  if (cc == nullptr) return Error(UV_EINVAL);

  auto impl = std::make_unique<Impl>();
  Impl& d = *impl;
  d.loop = loop;
  d.options = std::move(options);
  d.server_side = d.options.server;
  d.send_cap = d.options.max_packet_size;

  d.cert_file_storage = d.options.cert_file;
  d.key_file_storage = d.options.key_file;
  d.alpn_storage = d.options.alpn;
  d.sni_storage = d.options.sni.empty() ? std::string("uvpp.local") : d.options.sni;

  // Engine config: 8-byte CIDs match the rest of the data plane, and the packet
  // ceiling is what the adapter announced (never xquic's PMTUD guess: the outer
  // 2-byte prefix is added after this, so the stack must not grow packets).
  const xqc_engine_type_t role = d.server_side ? XQC_ENGINE_SERVER : XQC_ENGINE_CLIENT;
  if (xqc_engine_get_default_config(&d.config, role) < 0) return Error(UV_EIO);
  d.config.cid_len = 8;
  // UVPP_XQUIC_LOG=error|warn|info|debug is the only way to see xquic's own
  // diagnostics; the callback is installed either way and stays quiet when the
  // level is warn (the default).
  d.config.cfg_log_level = XQC_LOG_WARN;
  if (const char* env = std::getenv("UVPP_XQUIC_LOG"); env != nullptr) {
    if (std::strcmp(env, "error") == 0) {
      d.config.cfg_log_level = XQC_LOG_ERROR;
    } else if (std::strcmp(env, "info") == 0) {
      d.config.cfg_log_level = XQC_LOG_INFO;
    } else if (std::strcmp(env, "debug") == 0) {
      d.config.cfg_log_level = XQC_LOG_DEBUG;
    } else if (std::strcmp(env, "warn") == 0) {
      d.config.cfg_log_level = XQC_LOG_WARN;
    }
    d.log_enabled = true;
  }
  // xquic grows its packets to PMTUD otherwise; on the shared socket the outer
  // ceiling is ours to enforce (see kP2pQuicMaxOuterDatagramBytes).
  d.config.support_version_count = 1;
  d.config.support_version_list[0] = XQC_VERSION_V1;

  d.engine_ssl.session_timeout = 3600;
  if (d.server_side) {
    d.engine_ssl.cert_file = d.cert_file_storage.data();
    d.engine_ssl.private_key_file = d.key_file_storage.data();
  }

  d.engine_cbs.set_event_timer = OnSetTimer;
  d.engine_cbs.log_callbacks.xqc_log_write_err = OnLogWrite;
  d.engine_cbs.log_callbacks.xqc_log_write_stat = OnLogWrite;

  d.transport_cbs.server_accept = d.server_side ? OnServerAccept : nullptr;
  d.transport_cbs.server_refuse = d.server_side ? OnServerRefuse : nullptr;
  d.transport_cbs.write_socket = OnWrite;
  d.transport_cbs.stateless_reset = OnStatelessReset;
  d.transport_cbs.conn_update_cid_notify = OnCidUpdate;
  d.transport_cbs.conn_retry_packet_condition_check = OnRetryCondition;
  d.transport_cbs.conn_send_packet_before_accept = OnWrite;

  d.engine = xqc_engine_create(role, &d.config, &d.engine_ssl, &d.engine_cbs,
                               &d.transport_cbs, &d);
  if (d.engine == nullptr) return Error(UV_EIO);

  d.app_cbs.conn_cbs.conn_create_notify = OnConnCreate;
  d.app_cbs.conn_cbs.conn_close_notify = OnConnClose;
  d.app_cbs.conn_cbs.conn_handshake_finished = OnHandshakeFinished;
  d.app_cbs.stream_cbs.stream_read_notify = OnStreamRead;
  d.app_cbs.stream_cbs.stream_write_notify = OnStreamWrite;
  d.app_cbs.stream_cbs.stream_create_notify = OnStreamCreate;
  d.app_cbs.stream_cbs.stream_close_notify = OnStreamClose;

  // The last argument is `alp_ctx`, and xqc_engine_free_alpn_list() **frees it** on
  // xqc_engine_destroy().  Passing `&d` here would hand xquic the backend's own Impl:
  // the engine would free it at teardown, the connection's close notification would
  // then run against freed memory, and the destructor crashed.  Every callback we
  // install reads its context from the per-connection user_data instead (which xquic
  // never frees), so nullptr is both correct and the only safe choice.
  if (xqc_engine_register_alpn(d.engine, d.alpn_storage.c_str(), d.alpn_storage.size(), &d.app_cbs,
                               nullptr) != XQC_OK) {
    xqc_engine_destroy(d.engine);
    d.engine = nullptr;
    return Error(UV_EIO);
  }

  d.conn_settings = xqc_conn_get_conn_settings_template(XQC_CONN_SETTINGS_DEFAULT);
  d.conn_settings.cong_ctrl_callback = *cc;
  d.conn_settings.pacing_on = 1;
  d.conn_settings.spurious_loss_detect_on = 1;
  d.conn_settings.init_idle_time_out = 60000;
  d.conn_settings.idle_time_out = 30000;
  d.conn_settings.max_pkt_out_size = d.send_cap;
  if (d.options.ack_frequency != 0) d.conn_settings.ack_frequency = d.options.ack_frequency;
  if (d.server_side) {
    // Server-side defaults apply to every accepted connection; without them the
    // per-connection idle timer is armed with a zero interval and the first
    // Initial closes the connection instead of answering it.
    xqc_server_set_conn_settings(d.engine, &d.conn_settings);
  }

  d.conn_ssl.cert_verify_flag =
      d.options.allow_self_signed ? XQC_TLS_CERT_FLAG_ALLOW_SELF_SIGNED : 0;

  if (loop != nullptr) {
    int err = 0;
    d.timer = Timer::Create(loop, &err);
    if (!d.timer) return Error(err != 0 ? err : UV_ENOMEM);
  }

  return std::shared_ptr<P2pXquicBackend>(new P2pXquicBackend(std::move(impl)));
}

P2pXquicBackend::P2pXquicBackend(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {
  impl_->owner = this;
}

P2pXquicBackend::~P2pXquicBackend() {
  if (impl_ == nullptr) return;
  if (impl_->timer) impl_->timer->Stop();
  if (impl_->engine != nullptr) {
    // Connections own memory inside the engine, so the engine may only be torn
    // down after its last connection is gone; xqc_engine_destroy() requires that
    // from us.
    if (impl_->conn != nullptr && impl_->have_cid) {
      xqc_conn_close(impl_->engine, &impl_->cid);
      xqc_engine_main_logic(impl_->engine);
    }
    xqc_engine_destroy(impl_->engine);
    impl_->engine = nullptr;
  }
  if (impl_->stream) impl_->stream->owner_ = nullptr;
}

P2pXquicOptions& P2pXquicBackend::options() noexcept { return impl_->options; }

// ---------------------------------------------------------------------------
// Attach / Connect
// ---------------------------------------------------------------------------

Result<void> P2pXquicBackend::Attach(P2pQuicBackendContext context) {
  Impl& d = *impl_;
  if (!context.send) return Error(UV_EINVAL);
  if (context.max_datagram_bytes < kMinQuicDatagramBytes) {
    // Fail closed with a documented reason instead of silently clamping: a
    // smaller cap cannot be honoured by any RFC-compliant stack.
    return Error(UV_EINVAL);
  }
  d.ctx = std::move(context);
  d.attached = true;
  d.peer = d.ctx.peer;

  if (d.options.local.valid()) {
    std::memcpy(&d.local_addr, d.options.local.raw(), d.options.local.length());
    d.local_len = static_cast<socklen_t>(d.options.local.length());
  } else if (d.peer.valid()) {
    // Same family as the peer, unspecified address, port 0: we never bind, the
    // owner's socket carries every byte.
    if (d.peer.raw()->sa_family == AF_INET6) {
      sockaddr_in6 any{};
      any.sin6_family = AF_INET6;
      std::memcpy(&d.local_addr, &any, sizeof(any));
      d.local_len = sizeof(any);
    } else {
      sockaddr_in any{};
      any.sin_family = AF_INET;
      std::memcpy(&d.local_addr, &any, sizeof(any));
      d.local_len = sizeof(any);
    }
  } else {
    return Error(UV_EINVAL);
  }
  return Result<void>{};
}

Task<Result<void>> P2pXquicBackend::Connect(const Endpoint& peer, CancelToken token) {
  Impl& d = *impl_;
  if (!d.attached) co_return Error(UV_EINVAL);
  if (d.server_side) co_return Error(UV_ENOTSUP);  // a server never dials
  if (d.conn != nullptr) co_return Error(UV_EALREADY);
  (void)token;

  const sockaddr* sa = peer.valid() ? peer.raw() : nullptr;
  if (sa == nullptr) co_return Error(UV_EINVAL);

  // xquic keeps a copy of the dialled address and validates nothing about it:
  // the socket belongs to the owner, so this is bookkeeping only.
  d.conn = xqc_client_connect(d.engine, &d.conn_settings, nullptr, 0, d.sni_storage.c_str(), 0,
                              &d.conn_ssl, d.alpn_storage.c_str(), sa,
                              static_cast<socklen_t>(peer.length()), &d);
  if (d.conn == nullptr) co_return Error(UV_EIO);
  d.peer = peer;
  d.have_cid = true;

  Pump();
  if (d.closed) co_return Error(d.last_error != 0 ? d.last_error : UV_EIO);
  co_return Result<void>{};
}

// ---------------------------------------------------------------------------
// Datagrams
// ---------------------------------------------------------------------------

int P2pXquicBackend::ProcessInbound(const Endpoint& from, const std::uint8_t* bytes,
                                    std::size_t length) {
  Impl& d = *impl_;
  ++d.datagrams_in;
  if (d.engine == nullptr || d.closed) {
    ++d.dropped_in;
    return 0;
  }
  const sockaddr* peer = from.valid() ? from.raw() : nullptr;
  if (peer == nullptr || length == 0 || length > kMaxInboundDatagramBytes) {
    ++d.dropped_in;
    return 0;
  }
  if (d.conn == nullptr && !d.server_side) {
    // A client with no connection yet: nothing here can be for us.
    ++d.dropped_in;
    return 0;
  }
  // recv_time must be on xquic's own clock (wall clock microseconds); passing 0
  // arms every timer in 1970 and the connection is closed as idle immediately.
  const xqc_int_t rc = xqc_engine_packet_process(
      d.engine, bytes, length, reinterpret_cast<const sockaddr*>(&d.local_addr), d.local_len, peer,
      static_cast<socklen_t>(from.length()), WallMicros(), &d);
  if (rc < 0) {
    // Malformed, duplicate, or for a connection we no longer have.  Not an error
    // for the caller: the shared socket also carries STUN and KCP, and one bad
    // datagram must not stop the pump.
    ++d.dropped_in;
  }
  return 0;
}

int P2pXquicBackend::FeedDatagram(const Endpoint& from,
                                  std::span<const std::uint8_t> datagram) {
  Impl& d = *impl_;
  if (datagram.size() > kMaxInboundDatagramBytes || datagram.empty()) return 0;
  if (d.pumping) {
    if (d.inbound.size() >= Impl::kMaxQueuedIn) return 0;  // drop, do not recurse
    Impl::Inbound& slot = d.inbound.emplace_back();
    slot.from = from;
    slot.length = datagram.size();
    std::memcpy(slot.bytes, datagram.data(), datagram.size());
    d.pump_again = true;
    return 0;
  }
  d.pumping = true;
  ProcessInbound(from, datagram.data(), datagram.size());
  constexpr int kMaxRounds = 8;
  for (int round = 0; round < kMaxRounds && !d.inbound.empty(); ++round) {
    auto slot = std::move(d.inbound.front());
    d.inbound.pop_front();
    ProcessInbound(slot.from, slot.bytes, slot.length);
  }
  xqc_engine_main_logic(d.engine);
  d.pumping = false;
  ArmTimer();
  return 0;
}

// ---------------------------------------------------------------------------
// Pump / timer
// ---------------------------------------------------------------------------

int P2pXquicBackend::Pump() {
  Impl& d = *impl_;
  if (d.engine == nullptr || d.closed) return d.last_error;
  if (d.pumping) {
    d.pump_again = true;
    return 0;
  }
  d.pumping = true;
  d.pump_again = false;
  xqc_engine_main_logic(d.engine);
  // Hand whatever the application queued - or left over from a full window - to
  // xquic before the engine runs again: the stream write callback only lands
  // here as a Pump(), so without this a caller that queued more than one
  // window's worth in a single call would strand the tail in `out` forever.
  FlushOut();
  xqc_engine_main_logic(d.engine);
  // Any datagram that arrived while the engine was running is digested now, in
  // this same turn, instead of recursing back through FeedDatagram.
  constexpr int kMaxRounds = 8;
  for (int round = 0; round < kMaxRounds && !d.inbound.empty(); ++round) {
    auto slot = std::move(d.inbound.front());
    d.inbound.pop_front();
    ProcessInbound(slot.from, slot.bytes, slot.length);
    xqc_engine_main_logic(d.engine);
    FlushOut();
    xqc_engine_main_logic(d.engine);
  }
  d.pumping = false;
  ArmTimer();
  return d.last_error;
}

void P2pXquicBackend::ArmTimer() {
  Impl& d = *impl_;
  if (!d.timer) return;
  if (d.engine == nullptr || d.closed || !d.timer_armed) {
    d.timer->Stop();
    return;
  }
  const std::uint64_t now = WallMicros();
  const std::uint64_t delay_us = d.deadline_us > now ? d.deadline_us - now : 0;
  // uvpp's Timer takes milliseconds; round up so a sub-millisecond wakeup is
  // never turned into a zero-delay busy loop.
  const auto delay_ms = std::chrono::milliseconds((delay_us + 999) / 1000);
  d.timer->Stop();
  d.timer->Start(delay_ms, [this]() { OnTimer(); });
}

void P2pXquicBackend::OnTimer() {
  Impl& d = *impl_;
  d.timer_armed = false;
  if (d.engine == nullptr || d.closed) return;
  Pump();
}

std::uint64_t P2pXquicBackend::NextWakeTimeUs() const {
  const Impl& d = *impl_;
  if (!d.timer_armed || d.engine == nullptr || d.closed) return 0;
  return d.deadline_us;
}

bool P2pXquicBackend::ready() const noexcept { return impl_ && impl_->ready; }

std::string P2pXquicBackend::negotiated_alpn() const {
  // Only the configured ALPN is registered with the engine, so a completed
  // handshake means it was the one negotiated.
  const Impl& d = *impl_;
  return d.ready ? d.alpn_storage : std::string();
}

// ---------------------------------------------------------------------------
// Stream data
// ---------------------------------------------------------------------------

void P2pXquicBackend::BindStream(std::uint64_t stream_id) {
  Impl& d = *impl_;
  if (d.stream_bound && d.stream_id == stream_id && d.stream) return;
  d.stream_id = stream_id;
  d.stream_bound = true;
  if (!d.stream) {
    // std::make_shared is not a friend, so the façade is built here (inside a
    // member function of the class that *is* a friend) and wrapped afterwards.
    d.stream = std::shared_ptr<P2pXquicStream>(new P2pXquicStream(this, d.loop, stream_id));
  } else if (d.stream->impl_ != nullptr) {
    // The id is only known once xquic assigns it (the caller asks for "stream 0"
    // before the first stream exists), so the façade's label follows the binding.
    d.stream->impl_->stream_id = stream_id;
  }
}

void P2pXquicBackend::DeliverStreamData(std::uint64_t stream_id, const std::uint8_t* bytes,
                                        std::size_t length, bool fin) {
  Impl& d = *impl_;
  BindStream(stream_id);
  if (!d.stream) return;
  P2pXquicStream::Impl* s = d.stream->impl_.get();
  if (s == nullptr) return;
  if (length != 0) {
    if (s->offset != 0 && s->offset >= s->inbound.size()) {
      s->inbound.clear();
      s->offset = 0;
    }
    s->inbound.append(reinterpret_cast<const char*>(bytes), length);
    WakeReaders(s, 0);
  }
  if (fin && !s->peer_fin) {
    s->peer_fin = true;
    WakeReaders(s, UV_EOF);
  }
}

int P2pXquicBackend::QueueStreamData(std::uint64_t stream_id, std::string_view data, bool fin) {
  Impl& d = *impl_;
  if (d.engine == nullptr || d.closed) return UV_EPIPE;
  if (d.QueuedOut() + data.size() > kMaxQueuedOutBytes) return UV_EAGAIN;

  if (!d.stream_bound) BindStream(stream_id);
  if (d.stream_id != stream_id && d.stream_bound) {
    // One stream per backend, exactly like the other QUIC backends: a second id
    // means the caller is talking to the wrong connection.
    return UV_EPIPE;
  }

  if (!data.empty()) {
    if (d.out_off > 65536 && d.out_off >= d.out.size()) {
      d.out.clear();
      d.out_off = 0;
    }
    d.out.append(data);
  }
  if (fin) d.out_fin = true;
  return FlushOut();
}

int P2pXquicBackend::FlushOut() {
  Impl& d = *impl_;
  if (!d.ready || d.conn == nullptr || d.closed) {
    // Hold the bytes until the handshake lands: xquic has no stream to attach
    // them to yet, and 0/1-RTT keys do not exist before that point.
    return 0;
  }
  for (;;) {
    if (d.xstream == nullptr) {
      if (!d.stream_opened && !d.server_side) {
        xqc_stream_t* xs = xqc_stream_create_with_direction(d.conn, XQC_STREAM_BIDI, &d);
        if (xs == nullptr) return UV_EIO;
        d.xstream = xs;
        d.stream_opened = true;
        BindStream(static_cast<std::uint64_t>(xqc_stream_id(xs)));
      } else {
        // Server side: the peer opens the stream, the create callback binds it.
        return 0;
      }
    }
    const std::size_t pending = d.QueuedOut();
    if (pending == 0) {
      if (d.out_fin && !d.fin_sent) {
        const ssize_t rc = xqc_stream_send(d.xstream, nullptr, 0, 1);
        if (rc >= 0) d.fin_sent = true;
      }
      d.out.clear();
      d.out_off = 0;
      return 0;
    }
    const ssize_t rc = xqc_stream_send(
        d.xstream, reinterpret_cast<unsigned char*>(d.out.data() + d.out_off), pending, 0);
    if (rc < 0) {
      // -XQC_EAGAIN is the only "window full, try again later" code xquic reports
      // for stream writes; the write_notify callback wakes us to continue.
      if (-rc == XQC_EAGAIN) return 0;
      return MapXqcError(rc);
    }
    d.out_off += static_cast<std::size_t>(rc);
    if (d.out_off >= d.out.size()) {
      d.out.clear();
      d.out_off = 0;
    }
    if (static_cast<std::size_t>(rc) < pending) return 0;  // window full, wait for write_notify
  }
}

// ---------------------------------------------------------------------------
// Close / migration / observers
// ---------------------------------------------------------------------------

void P2pXquicBackend::MarkClosed(int code) noexcept {
  Impl& d = *impl_;
  if (d.closed) return;
  d.closed = true;
  d.last_error = code;
  d.timer_armed = false;
  if (d.timer) d.timer->Stop();
  if (d.stream) d.stream->Close();
  auto waiters = std::move(d.connect_waiters);
  d.connect_waiters.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(code);
    node->Wake();
  }
}

void P2pXquicBackend::Close() {
  Impl& d = *impl_;
  if (d.closed) return;
  if (d.engine != nullptr && d.conn != nullptr && d.have_cid) {
    xqc_conn_close(d.engine, &d.cid);
    xqc_engine_main_logic(d.engine);
  }
  MarkClosed(UV_EOF);
}

Task<Result<void>> P2pXquicBackend::Migrate(const Endpoint& new_peer, CancelToken token) {
  (void)new_peer;
  (void)token;
  // xquic validates a path reactively: when a packet arrives from a new address
  // it runs the RFC 9000 §9 path validation itself and moves the connection only
  // if that succeeds.  There is no "probe this path now" primitive to build a
  // proactive migration on, so this fails closed instead of pretending.
  co_return Error(UV_ENOTSUP);
}

void P2pXquicBackend::Rollback() noexcept {
  Impl& d = *impl_;
  ++d.rollbacks;
  // Nothing was ever moved: Migrate() cannot commit a path on this backend.
}

std::shared_ptr<Stream> P2pXquicBackend::stream() const { return impl_->stream; }

Endpoint P2pXquicBackend::peer_endpoint() const { return impl_->peer; }

P2pQuicBackendStats P2pXquicBackend::stats() const {
  const Impl& d = *impl_;
  P2pQuicBackendStats out{};
  // xquic answers path validation itself, so there is no PATH_CHALLENGE the
  // application sends or observes; the migration counters stay at zero and the
  // TLS bit is the only thing this backend can honestly report.
  out.path_challenges_sent = 0;
  out.path_responses_received = 0;
  out.migrations = d.migrations;
  out.rollbacks = d.rollbacks;
  out.tls13_verified = d.ready;
  return out;
}

P2pLinkMetrics P2pXquicBackend::link_metrics() const {
  P2pLinkMetrics out{};
  const Impl& d = *impl_;
  if (d.engine != nullptr && d.conn != nullptr && d.have_cid) {
    const xqc_usec_t rtt = xqc_conn_get_lastest_rtt(d.engine, &d.cid);
    if (rtt != 0 && rtt != (xqc_usec_t)-1) {
      out.rtt_ms = static_cast<double>(rtt) / 1000.0;
    }
  }
  return out;
}

std::uint64_t P2pXquicBackend::bound_stream_id() const noexcept { return impl_->stream_id; }

std::uint64_t P2pXquicBackend::datagrams_out() const noexcept { return impl_->datagrams_out; }

std::size_t P2pXquicBackend::largest_datagram_out() const noexcept { return impl_->largest_out; }

}  // namespace p2p
}  // namespace uvpp

#endif  // UVPP_HAS_XQUIC
