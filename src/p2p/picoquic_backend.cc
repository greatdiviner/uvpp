// uvpp - picoquic backend: datagrams in, datagrams out, no socket.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/picoquic_backend.h>

#if defined(UVPP_HAS_PICOQUIC) && UVPP_HAS_PICOQUIC

#include <uvpp/core/go.h>  // detail::ParkNode: the parking shape every awaiter uses
#include <uvpp/core/timer.h>

#include <picoquic.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <random>
#include <vector>

namespace uvpp {
namespace p2p {
namespace {

using std::uint8_t;
using std::uint64_t;

/// RFC 9000 §14.1: a client MUST pad its first Initial datagram to at least
/// 1200 bytes, and every compliant stack emits exactly that.  Our adapter may
/// therefore never hand the backend a smaller cap - asking a stack to stay under
/// 1200 makes the handshake impossible, it does not make the packet smaller.
constexpr std::size_t kMinQuicDatagramBytes = 1200;

}  // namespace

// ---------------------------------------------------------------------------
// P2pPicoquicStream
// ---------------------------------------------------------------------------

struct P2pPicoquicStream::Impl {
  P2pPicoquicBackend* owner = nullptr;
  Loop* loop = nullptr;
  std::uint64_t stream_id = 0;

  std::string inbound;      ///< bytes picoquic handed up, not yet read
  std::size_t offset = 0;   ///< consumed prefix of |inbound|
  std::vector<std::shared_ptr<detail::ParkNode>> readers;
  std::vector<std::shared_ptr<detail::ParkNode>> close_waiters;

  bool peer_fin = false;  ///< peer sent FIN: EOF once |inbound| drains
  bool closed = false;
  int error = 0;          ///< negative code delivered to parked and future reads

  std::size_t ReadableSize() const noexcept {
    return inbound.size() - offset;
  }
};

namespace {

/// One parked `P2pPicoquicStream::Read()`.  Same shape as MockStream's reader:
/// a heap node plus a cancellation hook, so a cancelled frame cannot be resumed
/// later with stale bytes.
class ReadAwaiter {
 public:
  ReadAwaiter(P2pPicoquicStream::Impl* impl, CancelToken token) noexcept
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
  P2pPicoquicStream::Impl* impl_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::ParkNode> node_;
  detail::HookRegistration hook_;
  int code_ = 0;
};

/// Wakes every parked reader.  Callers must have data to hand over, or have
/// decided the reader should see EOF/error.
void WakeReaders(P2pPicoquicStream::Impl* impl, int code) {
  auto waiters = std::move(impl->readers);
  impl->readers.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(code);
    node->Wake();
  }
}

void WakeCloseWaiters(P2pPicoquicStream::Impl* impl) {
  auto waiters = std::move(impl->close_waiters);
  impl->close_waiters.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(impl->error);
    node->Wake();
  }
}

}  // namespace

P2pPicoquicStream::P2pPicoquicStream(P2pPicoquicBackend* owner, Loop* loop,
                                     std::uint64_t stream_id) noexcept
    : owner_(owner), impl_(std::make_unique<Impl>()) {
  impl_->owner = owner;
  impl_->loop = loop;
  impl_->stream_id = stream_id;
}

P2pPicoquicStream::~P2pPicoquicStream() {
  // Parked frames hold a pointer into |impl_|; the destructor cannot run while
  // one is parked (the frame owns a reference to this object), but be explicit.
  WakeReaders(impl_.get(), UV_EOF);
  WakeCloseWaiters(impl_.get());
}

Loop* P2pPicoquicStream::loop() const noexcept { return impl_ ? impl_->loop : nullptr; }

bool P2pPicoquicStream::IsOpen() const noexcept {
  return impl_ && !impl_->closed && owner_ != nullptr;
}

std::string P2pPicoquicStream::LocalName() const {
  return impl_ ? "quic:stream/" + std::to_string(impl_->stream_id) : std::string("quic:?");
}

std::string P2pPicoquicStream::PeerName() const {
  if (owner_ == nullptr) return "quic:?";
  const Endpoint peer = const_cast<P2pPicoquicBackend*>(owner_)->peer_endpoint();
  return peer.valid() ? peer.ToString() : std::string("quic:?");
}

std::size_t P2pPicoquicStream::ReadableSize() const noexcept {
  return impl_ ? impl_->ReadableSize() : 0;
}

Task<Result<std::string>> P2pPicoquicStream::ReadChunk(CancelToken token) {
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

Task<Result<std::size_t>> P2pPicoquicStream::WriteV(std::span<const std::string_view> parts,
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

Task<Result<std::size_t>> P2pPicoquicStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                         std::string_view slice,
                                                         CancelToken token) {
  if (!owner) co_return Error(UV_EINVAL);
  const std::string_view view = slice.empty() ? owner->View() : slice;
  co_return co_await WriteV(std::span<const std::string_view>(&view, 1), std::move(token));
}

Task<Result<void>> P2pPicoquicStream::Shutdown(CancelToken token) {
  (void)token;
  if (owner_ != nullptr && impl_ != nullptr && !impl_->closed) {
    owner_->QueueStreamData(impl_->stream_id, {}, true);
  }
  co_return Result<void>{};
}

Task<Result<void>> P2pPicoquicStream::WaitClosed(CancelToken token) {
  Impl* d = impl_.get();
  if (d == nullptr) co_return Error(UV_EINVAL);
  if (d->closed) co_return Result<void>{};
  const auto parked = co_await ReadAwaiter(d, token);  // any wake re-checks state
  if (!parked && !d->closed) co_return Error(parked.error());
  co_return Result<void>{};
}

void P2pPicoquicStream::Close() noexcept {
  if (impl_ == nullptr || impl_->closed) return;
  impl_->closed = true;
  impl_->error = UV_EOF;
  WakeReaders(impl_.get(), UV_EOF);
  WakeCloseWaiters(impl_.get());
}

// ---------------------------------------------------------------------------
// P2pPicoquicBackend::Impl
// ---------------------------------------------------------------------------

struct P2pPicoquicBackend::Impl {
  P2pPicoquicBackend* owner = nullptr;
  Loop* loop = nullptr;
  P2pPicoquicOptions options{};
  P2pQuicBackendContext ctx{};
  bool attached = false;

  picoquic_quic_t* quic = nullptr;
  picoquic_cnx_t* cnx = nullptr;
  bool server_side = false;
  bool ready = false;
  bool closed = false;

  std::shared_ptr<Timer> timer;
  std::shared_ptr<P2pPicoquicStream> stream;
  std::uint64_t stream_id = 0;
  bool stream_bound = false;

  Endpoint peer{};
  Endpoint old_peer{};

  std::size_t send_cap = kMinQuicDatagramBytes;  ///< inner datagram ceiling
  std::uint64_t datagrams_out = 0;
  std::uint64_t datagrams_in = 0;
  std::uint64_t dropped_in = 0;
  std::size_t largest_out = 0;
  std::uint64_t migrations = 0;
  std::uint64_t rollbacks = 0;
  std::uint64_t path_available = 0;
  int last_error = 0;

  bool pumping = false;   ///< inside Pump(): reentrant feeds only enqueue
  bool draining = false;  ///< inside DrainInbound(): same rule
  bool pump_again = false;

  /// One datagram handed to us by the shared socket while we are already busy.
  ///
  /// Recursion is the trap here: `send` feeds the peer, the peer's backend
  /// pumps, its `send` feeds us back, and every hop would add two stack frames.
  /// Parking the copy in a queue and draining it iteratively keeps the depth
  /// constant and, as a bonus, batches a receive burst into one send burst.
  struct Inbound {
    Endpoint from{};
    std::size_t length = 0;
    std::uint8_t bytes[PICOQUIC_MAX_PACKET_SIZE]{};
  };
  static constexpr std::size_t kMaxQueuedIn = 1024;
  std::deque<Inbound> inbound{};

  std::uint64_t Now() const { return quic != nullptr ? picoquic_get_quic_time(quic) : 0; }
};

namespace {

int OnPicoquicEvent(picoquic_cnx_t* cnx, std::uint64_t stream_id, std::uint8_t* bytes,
                    std::size_t length, picoquic_call_back_event_t event, void* callback_ctx,
                    void* stream_ctx);

/// Copies |ep| into |out|.  Returns false for an empty endpoint.
bool ToSockaddr(const Endpoint& ep, sockaddr_storage* out, unsigned* length) {
  if (!ep.valid()) return false;
  std::memcpy(out, ep.raw(), ep.length());
  *length = ep.length();
  return true;
}

/// A same-family all-zero address, for the cases where picoquic insists on a
/// local address and the owner did not tell us one.
void MakeWildcardLike(const sockaddr* like, sockaddr_storage* out) {
  if (like != nullptr && like->sa_family == AF_INET6) {
    sockaddr_in6 any{};
    any.sin6_family = AF_INET6;
    std::memcpy(out, &any, sizeof(any));
  } else {
    sockaddr_in any{};
    any.sin_family = AF_INET;
    std::memcpy(out, &any, sizeof(any));
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// P2pPicoquicBackend
// ---------------------------------------------------------------------------

P2pPicoquicBackend::P2pPicoquicBackend(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {
  impl_->owner = this;
}

P2pPicoquicBackend::~P2pPicoquicBackend() {
  if (impl_ == nullptr) return;
  if (impl_->timer) {
    impl_->timer->Stop();
    impl_->timer.reset();
  }
  if (impl_->stream) {
    impl_->stream->owner_ = nullptr;  // parked readers must not call back into us
    impl_->stream->Close();
    impl_->stream.reset();
  }
  if (impl_->quic != nullptr) {
    picoquic_free(impl_->quic);
    impl_->quic = nullptr;
    impl_->cnx = nullptr;
  }
}

Result<std::shared_ptr<P2pPicoquicBackend>> P2pPicoquicBackend::Create(
    Loop* loop, P2pPicoquicOptions options) {
  if (!options.cert_file.empty() && options.key_file.empty()) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->options = std::move(options);
  impl->server_side = !impl->options.cert_file.empty();

  const char* cert = impl->options.cert_file.empty() ? nullptr : impl->options.cert_file.c_str();
  const char* key = impl->options.key_file.empty() ? nullptr : impl->options.key_file.c_str();
  const char* root = impl->options.verify_peer && !impl->options.cert_root_file.empty()
                         ? impl->options.cert_root_file.c_str()
                         : nullptr;
  const char* alpn = impl->options.alpn.empty() ? nullptr : impl->options.alpn.c_str();

  std::uint8_t reset_seed[PICOQUIC_RESET_SECRET_SIZE];
  std::random_device rd;
  for (auto& byte : reset_seed) {
    byte = static_cast<std::uint8_t>(rd() & 0xFF);
  }

  impl->quic = picoquic_create(
      /*max_nb_connections=*/4, cert, key, root, alpn,
      /*default_callback_fn=*/&OnPicoquicEvent, /*default_callback_ctx=*/impl.get(),
      /*cnx_id_callback=*/nullptr, /*cnx_id_callback_data=*/nullptr, reset_seed,
      picoquic_current_time(), /*p_simulated_time=*/nullptr,
      /*ticket_file_name=*/nullptr, /*ticket_encryption_key=*/nullptr,
      /*ticket_encryption_key_length=*/0);
  if (impl->quic == nullptr) {
    return Error(UV_EIO);
  }

  // 1200 is the QUIC floor, not a preference: Initial datagrams are padded to
  // exactly this.  Blocking PMTUD keeps the stack from probing its way past it,
  // because on the shared socket the 2-byte prefix is added outside and the
  // outer ceiling (1232 on the smallest real IPv6 path) is not picoquic's to
  // discover.
  picoquic_set_mtu_max(impl->quic, static_cast<std::uint32_t>(kMinQuicDatagramBytes));
  picoquic_set_default_pmtud_policy(impl->quic, picoquic_pmtud_blocked);
  picoquic_disable_port_blocking(impl->quic, 1);
  picoquic_set_client_cert_verification_policy(impl->quic, impl->options.verify_peer ? 1 : 0);
  picoquic_set_default_idle_timeout(impl->quic, 30000);

  if (loop != nullptr) {
    int err = 0;
    impl->timer = Timer::Create(loop, &err);
    if (!impl->timer) return Error(err != 0 ? err : UV_ENOMEM);
  }

  return std::shared_ptr<P2pPicoquicBackend>(new P2pPicoquicBackend(std::move(impl)));
}

P2pPicoquicOptions& P2pPicoquicBackend::options() noexcept { return impl_->options; }

Result<void> P2pPicoquicBackend::Attach(P2pQuicBackendContext context) {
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
  d.send_cap = std::min(d.ctx.max_datagram_bytes, kMinQuicDatagramBytes);
  picoquic_set_mtu_max(d.quic, static_cast<std::uint32_t>(d.send_cap));
  return Result<void>{};
}

Task<Result<void>> P2pPicoquicBackend::Connect(const Endpoint& peer, CancelToken token) {
  // Not a coroutine itself on purpose: a coroutine stores its parameters in the
  // frame, and a `const Endpoint&` parameter would then be a reference the
  // caller's temporary no longer backs once this returns.  Copying to a value
  // here - before any suspension point exists - is what makes
  // `Connect(Endpoint::FromString("1.2.3.4:5"))` safe.
  return DoConnect(Endpoint(peer), token);
}

Task<Result<void>> P2pPicoquicBackend::DoConnect(Endpoint peer, CancelToken token) {
  (void)token;
  Impl& d = *impl_;
  if (!d.attached || !d.ctx.send) co_return Error(UV_EINVAL);
  if (!peer.valid()) co_return Error(UV_EINVAL);
  if (d.server_side) co_return Error(UV_EINVAL);  // a server context accepts, never dials

  sockaddr_storage peer_sa{};
  unsigned peer_len = 0;
  if (!ToSockaddr(peer, &peer_sa, &peer_len)) co_return Error(UV_EINVAL);

  const char* sni = d.options.sni.empty() ? "uvpp.local" : d.options.sni.c_str();
  const char* alpn = d.options.alpn.empty() ? nullptr : d.options.alpn.c_str();
  // picoquic_create_client_cnx already calls picoquic_start_client_cnx
  // internally (quicctx.c: `ret = picoquic_start_client_cnx(cnx);`, and it
  // deletes the connection when that fails), so calling it again here would hit
  // the "called twice" guard and return -1.
  d.cnx = picoquic_create_client_cnx(d.quic, reinterpret_cast<sockaddr*>(&peer_sa), d.Now(),
                                     /*preferred_version=*/0, sni, alpn, &OnPicoquicEvent, &d);
  if (d.cnx == nullptr) co_return Error(UV_EIO);

  // The first client-initiated bidirectional stream is id 0.  Bind it up front so
  // `stream()` is usable the moment the handshake completes.
  BindStream(0);

  d.peer = peer;

  const int pumped = Pump();
  if (pumped < 0) co_return Error(pumped);
  co_return Result<void>{};
}

int P2pPicoquicBackend::FeedDatagram(const Endpoint& from, std::span<const std::uint8_t> datagram) {
  Impl& d = *impl_;
  if (d.quic == nullptr) return UV_EINVAL;
  if (datagram.empty()) return 0;
  if (datagram.size() > PICOQUIC_MAX_PACKET_SIZE) {
    ++d.dropped_in;
    return 0;
  }

  if (d.pumping || d.draining) {
    // We are mid-batch already: park the copy and let the outer loop pick it up.
    // Bounded, because a peer that floods us must not grow this without limit.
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

/// One datagram, processed on the spot, then one pump.  Split out so the queue
/// path and the direct path share the same decoding code.
int P2pPicoquicBackend::ProcessInbound(const Endpoint& from, const std::uint8_t* bytes,
                                       std::size_t length) {
  Impl& d = *impl_;

  sockaddr_storage from_sa{};
  unsigned from_len = 0;
  if (!ToSockaddr(from, &from_sa, &from_len)) {
    ++d.dropped_in;
    return 0;
  }

  sockaddr_storage to_sa{};
  unsigned to_len = 0;
  if (!ToSockaddr(d.options.local, &to_sa, &to_len)) {
    MakeWildcardLike(reinterpret_cast<const sockaddr*>(&from_sa), &to_sa);
    to_len = from_sa.ss_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
  }
  (void)to_len;

  // picoquic may rewrite the buffer in place (header protection removal), so it
  // needs a mutable copy: the caller's datagram belongs to the socket's read
  // buffer and is still in use.
  std::uint8_t scratch[PICOQUIC_MAX_PACKET_SIZE];
  std::memcpy(scratch, bytes, length);

  ++d.datagrams_in;
  const int rc = picoquic_incoming_packet(d.quic, scratch, length,
                                          reinterpret_cast<sockaddr*>(&from_sa),
                                          reinterpret_cast<sockaddr*>(&to_sa), /*if_index_to=*/0,
                                          /*received_ecn=*/0, d.Now());
  if (rc != 0) {
    // Malformed, duplicate, or for a connection we do not have.  Not an error
    // for the caller: the shared socket carries other protocols too, and one bad
    // datagram must not stop the pump.
    ++d.dropped_in;
  }
  return 0;
}

int P2pPicoquicBackend::PumpAndFeed(const Endpoint& from, std::span<const std::uint8_t> datagram) {
  Impl& d = *impl_;
  // Not busy: pump first (it drains nothing yet), then digest the datagram and
  // pump again for the response.  Both go through Pump() so the drain and the
  // prepare burst always run under the same guard.
  Impl::Inbound& slot = d.inbound.emplace_back();
  slot.from = from;
  slot.length = datagram.size();
  std::memcpy(slot.bytes, datagram.data(), datagram.size());
  return Pump();
}

/// Digests everything parked in `inbound` without sending.  Sending happens in
/// Pump's prepare burst, so a burst of N received datagrams becomes one write
/// burst instead of N - which is exactly what the shared socket wants.
void P2pPicoquicBackend::DrainInbound() {
  Impl& d = *impl_;
  d.draining = true;
  // Bounded so a peer that keeps feeding us cannot livelock this call.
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

int P2pPicoquicBackend::Pump() {
  Impl& d = *impl_;
  if (d.quic == nullptr) return UV_EINVAL;
  if (d.pumping) {
    // Reentrancy: a `send` callback that feeds the peer, which pumps straight
    // back into this backend.  Coalesce and let the outer loop have another pass.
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
    for (int i = 0; i < kMaxPasses; ++i) {
      std::uint8_t buffer[PICOQUIC_MAX_PACKET_SIZE];
      std::size_t length = 0;
      sockaddr_storage to{};
      sockaddr_storage from{};
      int if_index = 0;
      picoquic_connection_id_t log_cid{};
      picoquic_cnx_t* last_cnx = nullptr;

      const int rc = picoquic_prepare_next_packet(
          d.quic, d.Now(), buffer, d.send_cap, &length, &to, &from, &if_index, &log_cid,
          &last_cnx);
      if (rc != 0) {
        result = rc;
        break;
      }
      if (length == 0) break;
      if (!d.ctx.send) {
        result = UV_EINVAL;
        break;
      }

      Endpoint destination;
      Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&to), sizeof(to), &destination);
      const int sent = d.ctx.send(destination, std::span<const std::uint8_t>(buffer, length));
      ++d.datagrams_out;
      d.largest_out = std::max(d.largest_out, length);
      if (sent != 0) {
        result = sent;
        break;
      }
    }
    if (!d.pump_again || result != 0) break;
  }

  d.pumping = false;
  ArmTimer();
  return result;
}

void P2pPicoquicBackend::ArmTimer() {
  Impl& d = *impl_;
  if (!d.timer) return;
  const std::uint64_t now = d.Now();
  std::uint64_t wake = picoquic_get_next_wake_time(d.quic, now);
  if (wake == 0 || wake <= now) {
    wake = now + 1000;  // 1 ms: close retransmission / rotation timers
  }
  const std::uint64_t delay_us = wake - now;
  const auto delay_ms = std::chrono::milliseconds((delay_us + 999) / 1000);
  d.timer->Stop();
  d.timer->Start(delay_ms, [this]() { OnTimer(); });
}

void P2pPicoquicBackend::OnTimer() {
  if (impl_ == nullptr) return;
  const int rc = Pump();
  if (rc < 0) impl_->last_error = rc;
}

std::uint64_t P2pPicoquicBackend::NextWakeTimeUs() const {
  if (impl_->quic == nullptr) return 0;
  return picoquic_get_next_wake_time(impl_->quic, impl_->Now());
}

bool P2pPicoquicBackend::ready() const noexcept { return impl_->ready; }

std::string P2pPicoquicBackend::negotiated_alpn() const {
  if (impl_->cnx == nullptr) return {};
  const char* alpn = picoquic_tls_get_negotiated_alpn(impl_->cnx);
  return alpn != nullptr ? std::string(alpn) : std::string();
}

void P2pPicoquicBackend::BindStream(std::uint64_t stream_id) {
  Impl& d = *impl_;
  d.stream_id = stream_id;
  d.stream_bound = true;
  if (!d.stream) {
    d.stream = std::shared_ptr<P2pPicoquicStream>(
        new P2pPicoquicStream(this, d.loop, stream_id));
  }
}

void P2pPicoquicBackend::DeliverStreamData(std::uint64_t stream_id, const std::uint8_t* bytes,
                                           std::size_t length, bool fin) {
  Impl& d = *impl_;
  if (!d.stream_bound || d.stream_id != stream_id) BindStream(stream_id);
  P2pPicoquicStream::Impl* s = d.stream->impl_.get();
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

void P2pPicoquicBackend::MarkClosed(int code) noexcept {
  Impl& d = *impl_;
  d.closed = true;
  d.ready = false;
  if (d.stream) {
    P2pPicoquicStream::Impl* s = d.stream->impl_.get();
    s->closed = true;
    s->error = code < 0 ? code : UV_EOF;
    WakeReaders(s, s->error);
    WakeCloseWaiters(s);
  }
}

int P2pPicoquicBackend::QueueStreamData(std::uint64_t stream_id, std::string_view data, bool fin) {
  Impl& d = *impl_;
  if (d.cnx == nullptr) return UV_ENOTCONN;
  if (d.closed) return UV_EPIPE;
  const int rc = picoquic_add_to_stream(
      d.cnx, stream_id, data.empty() ? nullptr : reinterpret_cast<const std::uint8_t*>(data.data()),
      data.size(), fin ? 1 : 0);
  if (rc != 0) return UV_EAGAIN;
  const int pumped = Pump();
  return pumped < 0 ? pumped : 0;
}

std::uint64_t P2pPicoquicBackend::bound_stream_id() const noexcept {
  return impl_->stream_bound ? impl_->stream_id : 0;
}

std::uint64_t P2pPicoquicBackend::datagrams_out() const noexcept { return impl_->datagrams_out; }

std::size_t P2pPicoquicBackend::largest_datagram_out() const noexcept {
  return impl_->largest_out;
}

Task<Result<void>> P2pPicoquicBackend::Migrate(const Endpoint& new_peer, CancelToken token) {
  // Same reasoning as Connect(): hand the frame a value, not a reference.
  return DoMigrate(Endpoint(new_peer), token);
}

Task<Result<void>> P2pPicoquicBackend::DoMigrate(Endpoint new_peer, CancelToken token) {
  (void)token;
  Impl& d = *impl_;
  if (d.cnx == nullptr) co_return Error(UV_ENOTCONN);
  if (!new_peer.valid()) co_return Error(UV_EINVAL);
  if (!d.ready) co_return Error(UV_EAGAIN);

  sockaddr_storage peer_sa{};
  unsigned peer_len = 0;
  if (!ToSockaddr(new_peer, &peer_sa, &peer_len)) co_return Error(UV_EINVAL);

  sockaddr* local = nullptr;
  picoquic_get_local_addr(d.cnx, &local);
  const int rc = picoquic_probe_new_path(d.cnx, reinterpret_cast<sockaddr*>(&peer_sa), local,
                                         d.Now());
  if (rc != 0) co_return Error(UV_EINVAL);

  if (!d.old_peer.valid()) d.old_peer = d.peer;
  d.peer = new_peer;
  ++d.migrations;
  const int pumped = Pump();
  if (pumped < 0) co_return Error(pumped);
  co_return Result<void>{};
}

void P2pPicoquicBackend::Rollback() noexcept {
  Impl& d = *impl_;
  if (d.cnx == nullptr || !d.old_peer.valid()) return;
  sockaddr_storage peer_sa{};
  unsigned peer_len = 0;
  if (!ToSockaddr(d.old_peer, &peer_sa, &peer_len)) return;
  sockaddr* local = nullptr;
  picoquic_get_local_addr(d.cnx, &local);
  if (picoquic_probe_new_path(d.cnx, reinterpret_cast<sockaddr*>(&peer_sa), local, d.Now()) == 0) {
    ++d.rollbacks;
    d.peer = d.old_peer;
    d.old_peer = Endpoint{};
    Pump();
  }
}

std::shared_ptr<Stream> P2pPicoquicBackend::stream() const {
  return impl_->stream ? std::static_pointer_cast<Stream>(impl_->stream) : nullptr;
}

Endpoint P2pPicoquicBackend::peer_endpoint() const {
  Impl& d = *impl_;
  // What Connect()/Migrate()/Attach() asked us to talk to.  picoquic only moves
  // its own primary address once a path probe has been validated, so reporting
  // its answer here would keep saying "the old address" right after Migrate().
  if (d.peer.valid()) return d.peer;
  if (d.cnx != nullptr) {
    sockaddr* peer = nullptr;
    picoquic_get_peer_addr(d.cnx, &peer);
    Endpoint ep;
    if (peer != nullptr &&
        Endpoint::FromSockaddr(peer, peer->sa_family == AF_INET6 ? sizeof(sockaddr_in6)
                                                                 : sizeof(sockaddr_in),
                               &ep) == 0 &&
        ep.valid()) {
      return ep;
    }
  }
  return d.peer;
}

P2pQuicBackendStats P2pPicoquicBackend::stats() const {
  const Impl& d = *impl_;
  P2pQuicBackendStats s;
  s.path_challenges_sent = d.migrations;   // one probe per Migrate()
  s.path_responses_received = d.path_available;
  s.migrations = d.migrations;
  s.rollbacks = d.rollbacks;
  s.tls13_verified = d.ready;
  return s;
}

P2pLinkMetrics P2pPicoquicBackend::link_metrics() const {
  Impl& d = *impl_;
  P2pLinkMetrics m;
  if (d.cnx != nullptr) {
    const std::uint64_t rtt_us = picoquic_get_rtt(d.cnx);
    m.rtt_ms = static_cast<double>(rtt_us) / 1000.0;
  }
  return m;
}

void P2pPicoquicBackend::Close() {
  Impl& d = *impl_;
  if (d.closed) return;
  if (d.cnx != nullptr) {
    picoquic_close(d.cnx, 0);
    const int pumped = Pump();  // flush the CONNECTION_CLOSE frame
    if (pumped < 0) d.last_error = pumped;
  }
  if (d.timer) d.timer->Stop();
  MarkClosed(UV_EOF);
}

// ---------------------------------------------------------------------------
// Event callback
// ---------------------------------------------------------------------------

namespace {

int OnPicoquicEvent(picoquic_cnx_t* cnx, std::uint64_t stream_id, std::uint8_t* bytes,
                    std::size_t length, picoquic_call_back_event_t event, void* callback_ctx,
                    void* stream_ctx) {
  (void)stream_ctx;
  auto* d = static_cast<P2pPicoquicBackend::Impl*>(callback_ctx);
  if (d == nullptr || d->owner == nullptr) return 0;

  // A server never calls picoquic_create_client_cnx: its connection is created
  // inside picoquic_incoming_packet, and this callback is the only place that
  // hands us the handle.  Adopting it here is what makes QueueStreamData() and
  // the link metrics work on the accepting side too.
  if (d->cnx == nullptr) d->cnx = cnx;

  switch (event) {
    case picoquic_callback_stream_data:
      d->owner->DeliverStreamData(stream_id, bytes, length, /*fin=*/false);
      break;
    case picoquic_callback_stream_fin:
      d->owner->DeliverStreamData(stream_id, bytes, length, /*fin=*/true);
      break;
    case picoquic_callback_stream_reset:
      d->owner->MarkClosed(UV_ECONNRESET);
      break;
    case picoquic_callback_almost_ready:
      break;
    case picoquic_callback_ready:
      d->ready = true;
      if (!d->stream_bound) d->owner->BindStream(stream_id);
      break;
    case picoquic_callback_close:
    case picoquic_callback_application_close:
    case picoquic_callback_stateless_reset:
      d->ready = false;
      d->owner->MarkClosed(UV_ECONNRESET);
      break;
    case picoquic_callback_path_available:
      ++d->path_available;
      break;
    default:
      // prepare_to_send, datagram, pacing and the rest: this backend sends from
      // its own queue (picoquic_add_to_stream) and does not use QUIC datagrams.
      break;
  }
  return 0;
}

}  // namespace

}  // namespace p2p
}  // namespace uvpp

#endif  // UVPP_HAS_PICOQUIC
