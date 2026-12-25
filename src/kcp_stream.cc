// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/kcp_stream.h>

#include <uvpp/detail/loop_child.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <utility>
#include <vector>

#include <uv.h>

#include <uvpp/clock.h>
#include <uvpp/random.h>
#include <uvpp/go.h>
#include <uvpp/timer.h>
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
#include <uvpp/kcp_conv.h>
#endif

#include <uvpp/detail/endian.h>

namespace uvpp {

namespace {

constexpr std::uint64_t kNanosPerMs = 1000000ull;
constexpr std::size_t kBatchBytes = 1u << 20;

std::uint32_t ReadConv(const std::uint8_t* data) { return uvpp_load_le32(data); }

/// A private FIN marker.
///
/// It is *8* bytes - conv + "uvpp" - and that length is the whole trick: every
/// real ikcp datagram is at least one 24 byte header, so no valid KCP packet can
/// ever be mistaken for it. (A 24 byte marker would not work: ikcp encodes an
/// ACK-only datagram as exactly 24 bytes, and its command byte 82 collides with
/// anything printable.)
constexpr std::uint8_t kFinMagic[4] = {0x75, 0x76, 0x70, 0x70};

std::string MakeFin(std::uint32_t conv) {
  std::string fin(8, '\0');
  auto* bytes = reinterpret_cast<std::uint8_t*>(fin.data());
  uvpp_store_le32(bytes, conv);
  std::memcpy(bytes + 4, kFinMagic, sizeof(kFinMagic));
  return fin;
}

bool IsFin(std::span<const std::uint8_t> datagram) {
  return datagram.size() == 8 && std::memcmp(datagram.data() + 4, kFinMagic, sizeof(kFinMagic)) == 0;
}

/// Wakes every parked node; |code| < 0 is an error, 0 is "try again".
void WakeAll(std::vector<std::shared_ptr<detail::ParkNode>>& nodes, int code) {
  detail::PruneNodes(nodes);
  for (auto& node : nodes) {
    if (node->done) continue;
    node->Finish(code);
    node->Wake();
  }
  nodes.clear();
}

/// One parked `Read()`, waiting on a node its owner already owns.
///
/// The node is created by the caller and handed over *before* the suspension, so
/// the waker can never see a half-built handshake, and `await_ready` reports a
/// wake that happened in that window.
class ReaderAwaiter {
 public:
  ReaderAwaiter(std::shared_ptr<detail::ParkNode> node, Loop* loop) noexcept
      : node_(std::move(node)), loop_(loop) {}

  bool await_ready() const noexcept { return node_->done; }

  bool await_suspend(std::coroutine_handle<> handle) {
    node_->waiter.Park(handle, loop_);
    return true;
  }

  Result<void> await_resume() const {
    return node_->error < 0 ? Result<void>(Error(node_->error)) : Result<void>{};
  }

 private:
  std::shared_ptr<detail::ParkNode> node_;
  Loop* loop_ = nullptr;
};

/// A parked waiter out of a list: `WaitClosed` and `Accept` may legitimately
/// have several waiters, so those two keep a vector (and prune it).
class ListAwaiter {
 public:
  ListAwaiter(std::vector<std::shared_ptr<detail::ParkNode>>* list, Loop* loop) noexcept
      : list_(list), loop_(loop) {}

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> handle) {
    list_->push_back(node_);
    node_->waiter.Park(handle, loop_);
    return true;
  }

  Result<void> await_resume() const {
    return node_->error < 0 ? Result<void>(Error(node_->error)) : Result<void>{};
  }

  std::shared_ptr<detail::ParkNode> node() const noexcept { return node_; }

 private:
  std::vector<std::shared_ptr<detail::ParkNode>>* list_;
  Loop* loop_ = nullptr;
  std::shared_ptr<detail::ParkNode> node_ = std::make_shared<detail::ParkNode>();
};

/// Cancellation hook for the parked waiters below: drop the node so the waker can
/// never touch a dead frame, then report UV_ECANCELED.
detail::HookRegistration HookCancel(std::vector<std::shared_ptr<detail::ParkNode>>* list,
                                    const std::shared_ptr<detail::ParkNode>& node,
                                    CancelToken& token) {
  if (!token.valid()) return {};
  return detail::HookRegistration(token.state(), [list, node]() {
    if (detail::DropNode(*list, node) && !node->done) {
      node->Finish(UV_ECANCELED);
      node->Wake();
    }
  });
}

}  // namespace

// ---------------------------------------------------------------------------
// KcpStream
// ---------------------------------------------------------------------------

struct KcpStream::Impl {
  Loop* loop = nullptr;
  std::shared_ptr<Udp> socket;
  /// When set, datagrams are sent through this callback instead of |socket|.
  KcpDatagramSendFn external_send;
  std::unique_ptr<KcpConn> conn;
  std::shared_ptr<Timer> timer;
  Endpoint peer;
  Endpoint local;
  std::uint32_t conv = 1;
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  std::shared_ptr<KcpMigrationState> migration;
  std::shared_ptr<KcpSessionRegistry> conv_registry;
  std::string peer_id;
  std::uint32_t session_tag = 0;
#endif
  bool owns_socket = false;
  /// A dialed socket is `uv_udp_connect`ed, and libuv refuses an explicit
  /// address on uv_udp_send for such a socket (UV_EISCONN). The flag picks the
  /// right send call instead of asking the kernel what it wants.
  bool connected = false;
  bool peer_known = true;
  bool closed = false;
  /// `Close()` asked for a shutdown while ikcp still held unacknowledged bytes.
  /// The stream keeps ticking - and keeps a second reference to itself - until the
  /// queue drains, the peer vanishes or the linger deadline passes, and only then
  /// sends the FIN and destroys the socket. Dropping the queue on `Close()` was a
  /// silent data loss, not a close.
  bool closing = false;
  std::uint64_t linger_deadline = 0;
  std::shared_ptr<KcpStream> keepalive;

  /// A lingering session owns itself, so `~Loop` has to be able to unwind it:
  /// loops stop their children *before* the coroutines are destroyed and the
  /// handles are closed, which is the only point where a self-reference can be
  /// dropped without leaking. Registered by StartClose, detached by FinishNow.
  struct Linger : detail::LoopChild {
    Impl* impl = nullptr;
    void OnLoopShutdown() override { impl->FinishAtTeardown(); }
  };
  std::unique_ptr<Linger> linger;
  bool write_closed = false;
  bool fin_sent = false;
  bool fin_received = false;
  /// A single datagram is not reliable - loopback UDP drops under load, and a
  /// lost FIN is a hang (KCP never retransmits it, because it is not KCP's).
  /// So the FIN is repeated until the peer's own FIN arrives.
  int fin_sends = 0;
  std::uint64_t fin_last_at = 0;
  std::string rx;
  std::uint64_t last_activity = 0;
  /// One ARQ tick. Waiting a tick is the cheapest correct way to wait for the
  /// queue to drain: KCP only makes progress on its tick, so anything finer is
  /// pure spin.
  std::chrono::milliseconds tick_interval{30};
  std::uint64_t idle_timeout = 0;
  /// Upper bound on the graceful-close drain. Long enough for a full window over
  /// a slow link, short enough that a dead peer cannot pin the object forever.
  std::uint64_t linger_max = 5ull * 1000 * kNanosPerMs;
  /// A `Stream` has one reader. One slot is the honest model - a second
  /// `Read()` is rejected with `UV_EBUSY` instead of queueing, and the wake path
  /// stays a single compare-and-reset rather than a list scan (that list is what
  /// used to lose its nodes on the second suspension).
  std::shared_ptr<detail::ParkNode> reader;
  std::vector<std::shared_ptr<detail::ParkNode>> close_waiters;

  KcpStream* owner = nullptr;

  void SendFin() {
    // `fin_received` must not gate this: the two directions are independent, and
    // a peer that half-closed first still needs our FIN to see its own EOF.
    if ((socket == nullptr && !external_send) || !peer_known) return;
    const std::string fin = MakeFin(conv);
    const int rc = SendDatagram(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(fin.data()), fin.size()));
    if (rc < 0) return;
    fin_sent = true;
    ++fin_sends;
    fin_last_at = MonotonicNanos();
  }

  int SendDatagram(std::span<const std::uint8_t> datagram) {
    if (closed || !peer_known || (socket == nullptr && !external_send)) {
      return UV_ENOTCONN;
    }
    int rc = 0;
    if (external_send) {
      rc = external_send(peer, datagram);
    } else {
      const std::string_view view(reinterpret_cast<const char*>(datagram.data()), datagram.size());
      rc = connected ? socket->Send(view) : socket->SendTo(peer, view);
    }
    if (rc < 0) return rc;
    last_activity = MonotonicNanos();
    return 0;
  }

  /// KCP business datagrams pass through the migration codec (seal or Tag)
  /// before hitting the socket; FIN is sent by SendFin() directly and stays
  /// compatible with the 8-byte raw marker.
  int SendKcpDatagram(std::span<const std::uint8_t> datagram) {
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
    if (migration) {
      auto encoded = migration->EncodeOutgoing(datagram);
      if (!encoded) return encoded.error();
      return SendDatagram(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(encoded->data()), encoded->size()));
    }
#endif
    return SendDatagram(datagram);
  }

  /// Moves everything ikcp holds for the reader into `rx`.
  ///
  /// The batch ceiling is checked *before* `Recv`, never after: `ikcp_recv` removes
  /// the message from the receive queue, so a limit applied afterwards is a silent
  /// data loss, not a pause. `PeekSize` is the size that is about to be consumed.
  void DrainRecv() {
    if (conn == nullptr) return;
    for (;;) {
      const std::ptrdiff_t size = conn->PeekSize();
      if (size <= 0) break;
      if (rx.size() + static_cast<std::size_t>(size) > kBatchBytes) break;
      std::vector<std::uint8_t> chunk(static_cast<std::size_t>(size));
      const std::ptrdiff_t got = conn->Recv(&chunk);
      if (got <= 0) break;
      rx.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(got));
    }
  }

  /// Same walk as `DrainRecv`, but the bytes are thrown away: after `Close()` no
  /// reader will ever see them, and holding them would grow without bound.
  void DiscardRecv() {
    if (conn == nullptr) return;
    std::vector<std::uint8_t> sink;
    for (;;) {
      const std::ptrdiff_t size = conn->PeekSize();
      if (size <= 0) break;
      sink.resize(static_cast<std::size_t>(size));
      if (conn->Recv(&sink) <= 0) break;
    }
    rx.clear();
  }

  /// The one teardown: sockets, timer, waiters. Idempotent, and the last thing it
  /// does is drop the linger reference - which may destroy |this|, so nothing may
  /// touch the Impl afterwards.
  void FinishNow() noexcept {
    if (closed) return;
    closed = true;
    closing = false;
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
    if (conv_registry) {
      conv_registry->ReleaseConv(conv);
      conv_registry.reset();
    }
#endif
    rx.clear();
    // A parked reader is released here as well as in StartClose(): Abort() skips
    // StartClose, and a session torn down by the listener must not leave one
    // hanging on a slot nobody will ever wake.
    WakeReaders(UV_EOF);
    if (timer) {
      timer->Stop();
      timer->Close();
      timer.reset();
    }
    if (owns_socket && socket) {
      socket->RecvStop();
      socket->Close();
      socket.reset();
    }
    external_send = nullptr;
    WakeAll(close_waiters, 0);
    if (linger) {
      detail::DetachLoopChild(loop, linger.get());
      linger.reset();
    }
    std::shared_ptr<KcpStream> self = std::move(keepalive);
    keepalive.reset();
    self.reset();  // may run ~KcpStream: nothing below this line
  }

  /// ~Loop is running: the loop is still valid, but the suspended frames are
  /// about to be destroyed and the handles closed right after. So: no waking
  /// (resuming user code on a dying loop is worse than dropping it), just close
  /// what we own and drop the self-reference - which may destroy |this|, so this
  /// returns without touching the Impl again.
  void FinishAtTeardown() noexcept {
    if (closed) return;
    closed = true;
    closing = false;
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
    if (conv_registry) {
      conv_registry->ReleaseConv(conv);
      conv_registry.reset();
    }
#endif
    rx.clear();
    linger.reset();  // the loop is discarding its child list anyway
    if (timer) {
      timer->Stop();
      timer->Close();
      timer.reset();
    }
    if (owns_socket && socket) {
      socket->RecvStop();
      socket->Close();
      socket.reset();
    }
    external_send = nullptr;
    std::shared_ptr<KcpStream> self = std::move(keepalive);
    keepalive.reset();
    self.reset();
  }

  /// `Stream::Close()`: stop accepting reads, then either tear down at once (the
  /// queue is empty - every test and every idle session) or linger until the
  /// ARQ has actually handed the queued bytes to the peer.
  void StartClose() {
    if (closed || closing) return;
    write_closed = true;
    rx.clear();
    WakeReaders(UV_EOF);
    const bool queued = conn != nullptr && conn->Waitsnd() > 0;
    if (queued && (socket != nullptr || external_send) && timer != nullptr &&
        !conn->Stats().dead) {
      closing = true;
      linger_deadline = MonotonicNanos() + linger_max;
      // weak_from_this(), not shared_from_this(): Close() is noexcept and a
      // bad_weak_ptr from a stray object would be a terminate.
      if (owner != nullptr) keepalive = owner->weak_from_this().lock();
      linger = std::make_unique<Linger>();
      linger->impl = this;
      if (detail::AttachLoopChild(loop, linger.get())) return;
      // ~Loop is already running, so no tick will ever come: lingering here would
      // only keep the object alive for nobody. Fall through to the hard close.
      linger.reset();
      keepalive.reset();
      closing = false;
    }
    if (!fin_sent && conn != nullptr) SendFin();
    FinishNow();
  }

  /// Hard close: the queue is dropped, the FIN is best effort. This is what the
  /// listener and the timeout paths use - a session they own is going away with
  /// the socket under it, so lingering would only leak handles.
  void Abort() noexcept {
    if (closed) return;
    write_closed = true;
    if (!fin_sent && conn != nullptr && socket != nullptr) SendFin();
    FinishNow();
  }

  void WakeReaders(int code) {
    auto node = std::move(reader);
    reader.reset();
    if (!node || node->done) return;
    node->Finish(code);
    node->Wake();
  }

  void Finish(int code) {
    WakeReaders(code);
    if (code != 0) {
      WakeAll(close_waiters, 0);
    }
  }

  void Tick() {
    if (closed) return;
    const std::uint64_t now = MonotonicNanos();
    conn->Update(now);

    constexpr std::uint64_t kFinRetry = 200ull * kNanosPerMs;
    constexpr int kFinMaxTries = 20;    // ~4 s: enough for a loaded loopback
    constexpr int kCloseFinTries = 3;  // ~0.6 s of FIN repeats before letting go

    if (closing) {
      // Nothing will be read again; new bytes are dropped, not buffered. The
      // only thing still running is the ARQ pushing the tail of the send queue.
      DiscardRecv();
      const bool dead = conn->Stats().dead;
      const bool expired = now >= linger_deadline;
      if (dead || expired) {
        FinishNow();
        return;
      }
      if (!fin_sent) {
        // The FIN goes out only after the last byte is acknowledged: sending it
        // earlier is exactly the truncation this lingering exists to avoid.
        if (conn->Waitsnd() == 0) SendFin();
        return;
      }
      if (fin_sends < kCloseFinTries && now - fin_last_at >= kFinRetry) {
        SendFin();
        return;
      }
      if (fin_sends >= kCloseFinTries) FinishNow();
      return;
    }

    DrainRecv();
    if (!rx.empty()) {
      last_activity = now;
      WakeReaders(0);
    }
    if (fin_sent && fin_sends < kFinMaxTries && now - fin_last_at >= kFinRetry) {
      SendFin();
    }
    if (conn->Stats().dead) {
      // dead_link: the peer is gone for good. Stop pretending and tear down, so
      // the coroutines waiting on this session make progress.
      fin_received = true;
      Finish(UV_EOF);
      Abort();
      return;
    }
    if (idle_timeout != 0 && now - last_activity > idle_timeout) {
      Finish(UV_EOF);
      Abort();
    }
  }
};

KcpStream::KcpStream(std::shared_ptr<Udp> socket, Endpoint peer, const KcpOptions& config,
                     std::uint32_t conv, bool owns_socket)
    : impl_(new Impl) {
  impl_->owner = this;
  // Read the loop *before* the move: reading it through the parameter afterwards
  // yields nullptr, and a null `loop()` silently breaks every `UVPP_GO(stream->loop(), ...)`.
  impl_->loop = socket != nullptr ? socket->loop() : nullptr;
  impl_->socket = std::move(socket);
  impl_->peer = std::move(peer);
  impl_->conv = conv;
  impl_->owns_socket = owns_socket;
  impl_->peer_known = impl_->peer.valid();
  impl_->last_activity = MonotonicNanos();

  KcpOptions cfg = config;
  cfg.conv = conv;
  int error = 0;
  impl_->conn = KcpConn::Create(cfg, &error);
  if (!impl_->conn) return;
  impl_->conn->SetStreamMode(cfg.stream_mode);
  Impl* impl = impl_.get();
  impl_->conn->SetOutput([impl](std::span<const std::uint8_t> datagram) {
    return impl->SendKcpDatagram(datagram);
  });
}

KcpStream::KcpStream(Loop* loop, Endpoint local, Endpoint peer, const KcpOptions& config,
                     std::uint32_t conv, KcpDatagramSendFn send)
    : impl_(new Impl) {
  impl_->owner = this;
  impl_->loop = loop;
  impl_->external_send = std::move(send);
  impl_->local = std::move(local);
  impl_->peer = std::move(peer);
  impl_->conv = conv;
  impl_->owns_socket = false;
  impl_->connected = false;
  impl_->peer_known = impl_->peer.valid();
  impl_->last_activity = MonotonicNanos();

  KcpOptions cfg = config;
  cfg.conv = conv;
  int error = 0;
  impl_->conn = KcpConn::Create(cfg, &error);
  if (!impl_->conn) return;
  impl_->conn->SetStreamMode(cfg.stream_mode);
  Impl* impl = impl_.get();
  impl_->conn->SetOutput([impl](std::span<const std::uint8_t> datagram) {
    return impl->SendKcpDatagram(datagram);
  });
}

KcpStream::~KcpStream() = default;

Result<std::shared_ptr<KcpStream>> KcpStream::StartDialed(
    Loop* loop, std::shared_ptr<Udp> socket, const Endpoint& remote,
    const KcpOptions& config, std::uint32_t conv) {
  if (loop == nullptr || socket == nullptr || !remote.valid()) return Error(UV_EINVAL);
  std::shared_ptr<KcpStream> stream(new KcpStream(socket, remote, config, conv, true));
  if (!stream->impl_->conn) return Error(UV_ENOMEM);
  stream->impl_->local = socket->Local();
  stream->impl_->connected = true;
  std::weak_ptr<KcpStream> weak = stream;
  const int rc = socket->RecvStart([weak](int status, const Endpoint& from, std::string_view data) {
    if (status < 0 && status != UV_EMSGSIZE) return;
    if (auto self = weak.lock()) {
      self->Feed(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(data.data()),
                                               data.size()),
                 from);
    }
  });
  if (rc < 0) return Error(rc);

  // One repeating tick drives ikcp. The interval is kcptun's `interval`: the
  // finest granularity KCP can retransmit at.
  const std::uint64_t interval_ms = static_cast<std::uint64_t>(std::max(config.interval_ms, 10));
  stream->impl_->tick_interval = std::chrono::milliseconds(interval_ms);
  int error = 0;
  auto timer = Timer::Create(loop, &error);
  if (!timer) return Error(error);
  Impl* impl = stream->impl_.get();
  if (auto trc = timer->Start(std::chrono::milliseconds(interval_ms),
                              std::chrono::milliseconds(interval_ms),
                              [impl]() { impl->Tick(); });
      trc < 0) {
    return Error(trc);
  }
  stream->impl_->timer = std::move(timer);
  return stream;
}

Result<std::shared_ptr<KcpStream>> KcpStream::Dial(Loop* loop, const Endpoint& remote,
                                                   const KcpOptions& config,
                                                   const SocketOptions& options) {
  if (loop == nullptr || !remote.valid()) return Error(UV_EINVAL);
  int error = 0;
  auto socket = Udp::Create(loop, &error);
  if (!socket) return Error(error);
  if (auto rc = socket->Connect(remote); rc < 0) return Error(rc);
  if (auto rc = socket->SetOptions(options); rc < 0) return Error(rc);

  // A demultiplexing listener keys its sessions by conv, so every client needs
  // a fresh one - `KcpOptions::conv` is the server-side key, not the client's.
  std::uint64_t raw = 0;
  if (RandomUInt64(&raw) < 0) raw = MonotonicNanos();
  std::uint32_t conv = static_cast<std::uint32_t>(raw);
  if (conv == 0) conv = 1;
  return StartDialed(loop, std::move(socket), remote, config, conv);
}

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
Task<Result<std::shared_ptr<KcpStream>>> KcpStream::DialNegotiated(
    Loop* loop, const Endpoint& remote, KcpNegotiatedDialOptions options,
    CancelToken token) {
  if (loop == nullptr || !remote.valid() || options.negotiator == nullptr ||
      !options.negotiator->options().enable_conv_negotiation ||
      options.peer_id.empty() || options.session_token.empty() ||
      options.retry_interval.count() <= 0 || options.max_attempts <= 0) {
    co_return Error(UV_EINVAL);
  }
  if (options.migration.payload_auth && options.provider == nullptr) {
    co_return Error(UV_EINVAL);
  }
  if (token.cancelled()) co_return Error(UV_ECANCELED);

  int error = 0;
  auto socket = Udp::Create(loop, &error);
  if (!socket) co_return Error(error);
  if (auto rc = socket->Connect(remote); rc < 0) co_return Error(rc);
  if (auto rc = socket->SetOptions(options.socket_options); rc < 0) co_return Error(rc);

  auto inbox = std::make_shared<Channel<std::string>>(8);
  const int recv_rc = socket->RecvStart(
      [inbox](int status, const Endpoint&, std::string_view data) {
        if (status != 0) return;
        (void)inbox->TrySend(std::string(data));
      });
  if (recv_rc < 0) co_return Error(recv_rc);

  auto ping = options.negotiator->BeginInitiator(
      options.peer_id, options.session_token, MonotonicNanos() / kNanosPerMs);
  if (!ping) {
    socket->RecvStop();
    co_return Error(ping.error());
  }
  auto ping_decoded = DecodeKcpControl(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(ping->data()), ping->size()));
  if (!ping_decoded || (*ping_decoded).type != KcpControlMessage::Type::kPing) {
    socket->RecvStop();
    co_return Error(UV_EPROTO);
  }
  const std::uint16_t initiator_a = (*ping_decoded).a;
  struct PendingGuard {
    KcpConvNegotiator* negotiator;
    std::uint16_t a;
    bool armed = true;
    ~PendingGuard() {
      if (armed) negotiator->CancelInitiator(a);
    }
  } guard{options.negotiator.get(), initiator_a};

  auto timeout = options.negotiator->options().handshake_timeout;
  if (timeout.count() <= 0) timeout = std::chrono::milliseconds(1);
  Deadline total(loop, timeout, token);
  for (int attempt = 0; attempt < options.max_attempts; ++attempt) {
    if (token.cancelled()) {
      socket->RecvStop();
      co_return Error(UV_ECANCELED);
    }
    if (total.expired()) {
      socket->RecvStop();
      co_return Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
    }
    if (auto sent = socket->Send(*ping); sent < 0) {
      socket->RecvStop();
      co_return Error(sent);
    }
    Deadline step(loop, options.retry_interval, total.Token());
    while (!step.expired()) {
      auto datagram = co_await inbox->Recv(step.Token());
      if (!datagram) break;  // retry window elapsed or overall handshake cancelled
      const auto* bytes = reinterpret_cast<const std::uint8_t*>(datagram->data());
      const std::span<const std::uint8_t> span(bytes, datagram->size());
      if (!IsKcpControl(span)) continue;
      auto decoded = DecodeKcpControl(span);
      const bool is_pong = decoded && (*decoded).type == KcpControlMessage::Type::kPong;
      auto reply = options.negotiator->HandleControl(
          span, MonotonicNanos() / kNanosPerMs);
      if (reply.send_control && !reply.control_datagram.empty()) {
        (void)socket->Send(reply.control_datagram);
      }
      if (!is_pong) continue;
      if (reply.established) {
        if (auto configured = options.negotiator->registry()->FindActive(reply.conv);
            !configured) {
          // Should not happen after a successful handshake, but fail closed rather
          // than creating a session without its negotiated identity.
          options.negotiator->registry()->ReleaseConv(reply.conv);
          socket->RecvStop();
          co_return Error(UV_ENOENT);
        }
        socket->RecvStop();
        auto stream = StartDialed(loop, socket, remote, options.config, reply.conv);
        if (!stream) {
          options.negotiator->registry()->ReleaseConv(reply.conv);
          co_return Error(stream.error());
        }
        guard.armed = false;
        (*stream)->AttachConvRegistry(options.negotiator->registry());
        if (auto rc = (*stream)->ConfigureMigration(options.peer_id, options.session_token,
                                                     reply.session_tag, options.migration,
                                                     options.provider);
            !rc) {
          (*stream)->Abort();
          co_return Error(rc.error());
        }
        co_return *stream;
      }
      // A refusal / auth failure / conflict is terminal for this handshake; a
      // stray or mismatched Pong is ignored so retries can still succeed.
      if (reply.status == UV_ECONNREFUSED || reply.status == UV_EACCES ||
          reply.status == UV_EPROTO || reply.status == UV_EEXIST ||
          reply.status == UV_EBUSY || reply.status == UV_EADDRINUSE) {
        socket->RecvStop();
        co_return Error(reply.status);
      }
    }
  }
  socket->RecvStop();
  co_return Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
}
#endif

std::shared_ptr<KcpStream> KcpStream::Adopt(std::shared_ptr<Udp> socket, const Endpoint& peer,
                                            const KcpOptions& config, std::uint32_t conv) {
  if (socket == nullptr) return nullptr;
  std::uint32_t id = conv;
  if (id == 0) {
    std::uint64_t raw = 0;
    if (RandomUInt64(&raw) < 0) raw = MonotonicNanos();
    id = static_cast<std::uint32_t>(raw);
    if (id == 0) id = 1;
  }
  std::shared_ptr<KcpStream> stream(new KcpStream(socket, peer, config, id, false));
  if (!stream->impl_->conn) return nullptr;
  stream->impl_->local = socket->Local();

  int error = 0;
  auto timer = Timer::Create(socket->loop(), &error);
  if (!timer) return nullptr;
  Impl* impl = stream->impl_.get();
  const std::uint64_t interval_ms = static_cast<std::uint64_t>(std::max(config.interval_ms, 10));
  stream->impl_->tick_interval = std::chrono::milliseconds(interval_ms);
  if (auto rc = timer->Start(std::chrono::milliseconds(interval_ms),
                             std::chrono::milliseconds(interval_ms), [impl]() { impl->Tick(); });
      rc < 0) {
    return nullptr;
  }
  stream->impl_->timer = std::move(timer);
  return stream;
}

Result<std::shared_ptr<KcpStream>> KcpStream::AdoptDatagramTransport(
    Loop* loop, Endpoint local, Endpoint peer, const KcpOptions& config,
    std::uint32_t conv, KcpDatagramSendFn send) {
  if (loop == nullptr || !local.valid() || !peer.valid() || conv == 0 || !send) {
    return Error(UV_EINVAL);
  }
  std::shared_ptr<KcpStream> stream(
      new KcpStream(loop, std::move(local), std::move(peer), config, conv, std::move(send)));
  if (!stream->impl_->conn) return Error(UV_ENOMEM);
  int error = 0;
  auto timer = Timer::Create(loop, &error);
  if (!timer) return Error(error);
  Impl* impl = stream->impl_.get();
  const std::uint64_t interval_ms = static_cast<std::uint64_t>(std::max(config.interval_ms, 10));
  stream->impl_->tick_interval = std::chrono::milliseconds(interval_ms);
  if (auto rc = timer->Start(std::chrono::milliseconds(interval_ms),
                             std::chrono::milliseconds(interval_ms), [impl]() { impl->Tick(); });
      rc < 0) {
    return Error(rc);
  }
  stream->impl_->timer = std::move(timer);
  return stream;
}

Loop* KcpStream::loop() const noexcept { return impl_->loop; }

bool KcpStream::IsOpen() const noexcept { return !impl_->closed && !impl_->closing; }

std::string KcpStream::LocalName() const {
  return impl_->local.valid() ? impl_->local.ToString() : std::string("kcp:?:?");
}

std::string KcpStream::PeerName() const {
  return impl_->peer.valid() ? impl_->peer.ToString() : std::string("kcp:?:?");
}

KcpStats KcpStream::Stats() const { return impl_->conn ? impl_->conn->Stats() : KcpStats{}; }

std::uint32_t KcpStream::conv() const noexcept { return impl_->conv; }

Endpoint KcpStream::peer_endpoint() const { return impl_->peer; }

Endpoint KcpStream::local_endpoint() const { return impl_->local; }

bool KcpStream::PeerFinished() const noexcept { return impl_->fin_received; }

std::size_t KcpStream::WriteQueueSize() const noexcept {
  return impl_->conn ? impl_->conn->Waitsnd() : 0;
}

void KcpStream::SetIdleTimeout(std::chrono::milliseconds timeout) noexcept {
  impl_->idle_timeout =
      timeout.count() <= 0 ? 0 : static_cast<std::uint64_t>(timeout.count()) * kNanosPerMs;
}

int KcpStream::Feed(std::span<const std::uint8_t> datagram, const Endpoint& from) {
  if (impl_->closed || impl_->conn == nullptr) return 0;
  if (!impl_->peer_known) {
    impl_->peer = from;
    impl_->peer_known = true;
  }
  if (IsFin(datagram)) {
    impl_->last_activity = MonotonicNanos();
    impl_->fin_received = true;
    impl_->DrainRecv();
    if (impl_->closing) return 0;
    // The bytes already acknowledged stay readable; the EOF is what follows.
    if (impl_->rx.empty()) {
      impl_->Finish(UV_EOF);
    } else {
      impl_->WakeReaders(0);
    }
    return 0;
  }

  std::span<const std::uint8_t> payload = datagram;
  std::string decoded;
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  if (impl_->migration) {
    auto incoming = impl_->migration->HandleIncoming(
        datagram, from, MonotonicNanos() / kNanosPerMs);
    if (!incoming.deliver) return incoming.status;
    if (incoming.migrated) {
      impl_->peer = impl_->migration->primary_remote();
      impl_->peer_known = true;
    }
    decoded = std::move(incoming.kcp_payload);
    payload = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(decoded.data()), decoded.size());
  }
#endif
  impl_->last_activity = MonotonicNanos();
  const int rc = impl_->conn->Input(payload);
  if (impl_->closing) {
    // The ACKs in this datagram are what the lingering close is waiting for; the
    // payload it carries is no longer anyone's.
    impl_->DiscardRecv();
    return rc;
  }
  impl_->DrainRecv();
  if (!impl_->rx.empty()) impl_->WakeReaders(0);
  return rc;
}

Task<Result<std::string>> KcpStream::ReadChunk(CancelToken token) {
  for (;;) {
    if (!impl_->rx.empty()) {
      std::string out = std::move(impl_->rx);
      impl_->rx.clear();
      co_return out;
    }
    if (impl_->closed || impl_->closing || impl_->fin_received) co_return Error(UV_EOF);
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    if (impl_->reader) {
      // Two coroutines reading one Stream is a bug in the caller; saying so beats
      // parking the second one on a slot that no longer exists.
      co_return Error(UV_EBUSY);
    }
    auto node = std::make_shared<detail::ParkNode>();
    impl_->reader = node;
    detail::HookRegistration hook;
    if (token.valid()) {
      Impl* impl = impl_.get();
      hook = detail::HookRegistration(token.state(), [impl, node]() {
        if (impl->reader == node) {
          impl->reader.reset();
          if (!node->done) {
            node->Finish(UV_ECANCELED);
            node->Wake();
          }
        }
      });
    }
    ReaderAwaiter awaiter(node, impl_->loop);
    auto waited = co_await awaiter;
    hook.Reset();
    if (impl_->reader == node) impl_->reader.reset();
    if (!waited) co_return Error(waited.error());
  }
}

Task<Result<std::size_t>> KcpStream::WriteV(std::span<const std::string_view> parts,
                                            CancelToken token) {
  if (impl_->closed) co_return Error(UV_EBADF);
  if (impl_->write_closed || impl_->closing) co_return Error(UV_EPIPE);

  std::size_t total = 0;
  for (const std::string_view part : parts) total += part.size();
  if (total == 0) co_return std::size_t{0};

  std::string payload;
  payload.reserve(total);
  for (const std::string_view part : parts) payload.append(part.data(), part.size());

  std::size_t offset = 0;
  while (offset < payload.size()) {
    if (impl_->closed) co_return Error(UV_EBADF);
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    const auto span = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(payload.data()) + offset, payload.size() - offset);
    auto accepted = impl_->conn->Send(span);
    if (!accepted) co_return Error(accepted.error());
    if (*accepted > 0) {
      offset += *accepted;
      continue;
    }
    // The ARQ queue is full. The bytes already accepted sit in ikcp's queue, so
    // the only thing left to do is wait for a tick to move the window.
    co_await SleepFor(impl_->tick_interval, token);
  }
  co_return total;
}

Task<Result<std::size_t>> KcpStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                 std::string_view slice,
                                                 CancelToken token) {
  if (owner == nullptr) co_return Error(UV_EINVAL);
  const std::string_view whole = owner->View();
  const std::string_view view = slice.empty() ? whole : slice;
  const auto base = reinterpret_cast<std::uintptr_t>(whole.data());
  const auto at = reinterpret_cast<std::uintptr_t>(view.data());
  if (whole.empty() || at < base || at - base > whole.size() ||
      view.size() > whole.size() - (at - base)) {
    co_return Error(UV_EINVAL);
  }
  const std::string_view parts[1] = {view};
  co_return co_await WriteV(std::span<const std::string_view>(parts, 1), std::move(token));
}

Task<Result<void>> KcpStream::Drain(std::size_t low, CancelToken token) {
  // Polling the watermark once per tick is not a shortcut, it is the honest
  // model: nothing moves between ticks, so a wake-up list would only add latency
  // and a second source of truth for "is the queue low".
  for (;;) {
    if (impl_->closed) co_return Error(UV_EBADF);
    if (WriteQueueSize() <= low) co_return Result<void>{};
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    co_await SleepFor(impl_->tick_interval, token);
  }
}

Task<Result<void>> KcpStream::Shutdown(CancelToken token) {
  if (impl_->closed) co_return Error(UV_EBADF);
  if (impl_->write_closed) co_return Result<void>{};
  impl_->write_closed = true;
  // Push what is queued, then say goodbye: the FIN is our own, because ikcp has
  // no control segment for "no more data".
  auto drained = co_await Drain(0, token);
  if (!drained && drained.error() != UV_EBADF) co_return drained;
  if (impl_->fin_sent || impl_->conn == nullptr || impl_->closed) co_return Result<void>{};
  impl_->SendFin();
  co_return Result<void>{};
}

Task<Result<void>> KcpStream::WaitClosed(CancelToken token) {
  if (impl_->closed) co_return Result<void>{};
  if (token.cancelled()) co_return Error(UV_ECANCELED);
  ListAwaiter awaiter(&impl_->close_waiters, impl_->loop);
  auto hook = HookCancel(&impl_->close_waiters, awaiter.node(), token);
  auto waited = co_await awaiter;
  hook.Reset();
  detail::DropNode(impl_->close_waiters, awaiter.node());
  co_return waited;
}

void KcpStream::Close() noexcept { impl_->StartClose(); }

void KcpStream::Abort() noexcept { impl_->Abort(); }

bool KcpStream::IsClosing() const noexcept { return impl_->closing; }

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
void KcpStream::AttachConvRegistry(std::shared_ptr<KcpSessionRegistry> registry) {
  impl_->conv_registry = std::move(registry);
}

Result<void> KcpStream::ConfigureMigration(std::string peer_id, std::string session_token,
                                           std::uint32_t session_tag,
                                           KcpMigrationOptions options,
                                           std::shared_ptr<KcpAuthProvider> provider) {
  if (impl_->closed) return Error(UV_EBADF);
  KcpMigrationContext context;
  context.conv = impl_->conv;
  context.peer_id = std::move(peer_id);
  context.session_token = std::move(session_token);
  context.session_tag = session_tag;
  context.primary_remote = impl_->peer;
  auto state = KcpMigrationState::Create(std::move(context), options, std::move(provider));
  if (!state) return Error(state.error());
  impl_->migration = std::move(*state);
  impl_->peer_id = impl_->migration->peer_id();
  impl_->session_tag = session_tag;
  return Result<void>{};
}

Endpoint KcpStream::primary_remote() const {
  if (impl_->migration) return impl_->migration->primary_remote();
  return impl_->peer;
}

std::string KcpStream::peer_id() const { return impl_->peer_id; }

std::uint32_t KcpStream::session_tag() const noexcept { return impl_->session_tag; }

KcpMigrationStats KcpStream::migration_stats() const {
  return impl_->migration ? impl_->migration->stats() : KcpMigrationStats{};
}
#endif

int KcpStream::SetMtu(int mtu) { return impl_->conn->SetMtu(mtu); }

int KcpStream::Mtu() const { return impl_->conn->Mtu(); }

void KcpStream::SetLingerTimeout(std::chrono::milliseconds timeout) noexcept {
  impl_->linger_max =
      timeout.count() <= 0 ? 0 : static_cast<std::uint64_t>(timeout.count()) * kNanosPerMs;
}

// ---------------------------------------------------------------------------
// KcpListener
// ---------------------------------------------------------------------------

struct KcpListener::Impl {
  Loop* loop = nullptr;
  std::shared_ptr<Udp> socket;
  Endpoint local;
  KcpOptions config;
  std::size_t backlog = 128;
  bool closed = false;
  std::unordered_map<std::uint32_t, std::shared_ptr<KcpStream>> sessions;
  std::deque<std::shared_ptr<Stream>> ready;
  std::vector<std::shared_ptr<detail::ParkNode>> acceptors;
  std::uint64_t idle_timeout = 0;
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  std::shared_ptr<KcpConvNegotiator> negotiator;
  bool migration_enabled = false;
  KcpMigrationOptions migration_options;
  std::shared_ptr<KcpAuthProvider> migration_provider;
#endif

  std::shared_ptr<KcpStream> Lookup(std::uint32_t conv) const {
    auto it = sessions.find(conv);
    return it == sessions.end() ? nullptr : it->second;
  }

  void Reap() {
    for (auto it = sessions.begin(); it != sessions.end();) {
      // A lingering session looks closed to the world but still needs its ACKs:
      // erasing it here would orphan the retransmit pump.
      if (!it->second->IsOpen() && !it->second->IsClosing()) {
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
        if (negotiator) negotiator->registry()->ReleaseConv(it->first);
#endif
        it = sessions.erase(it);
      } else {
        ++it;
      }
    }
  }

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  bool ApplyMigration(const std::shared_ptr<KcpStream>& session, std::uint32_t conv) {
    if (!migration_enabled) return true;
    if (!negotiator) return false;
    auto info = negotiator->registry()->FindActive(conv);
    if (!info) return false;
    auto rc = session->ConfigureMigration(info->peer_id, info->session_token, info->session_tag,
                                          migration_options, migration_provider);
    return static_cast<bool>(rc);
  }
#endif

  void OnDatagram(const Endpoint& from, std::string_view data) {
    if (closed) return;
    auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data());
    const auto datagram = std::span<const std::uint8_t>(bytes, data.size());
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
    if (negotiator && IsKcpControl(datagram)) {
      auto reply = negotiator->HandleControl(datagram, MonotonicNanos() / kNanosPerMs);
      if (reply.send_control && !reply.control_datagram.empty()) {
        (void)socket->SendTo(from, reply.control_datagram);
      }
      return;
    }
#endif
    // 8 bytes is the FIN; a real header needs 24. Anything shorter is junk.
    if (data.size() < 8) return;
    const std::uint32_t conv = ReadConv(bytes);
    if (auto session = Lookup(conv)) {
      session->Feed(datagram, from);
      return;
    }
    if (IsFin(datagram)) return;             // a FIN for a session we already forgot
    if (data.size() < KcpStream::kHeaderSize) return;  // truncated: not a header
    if (sessions.size() >= backlog) return;  // backlog full: drop, the peer retries
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
    if (negotiator && !negotiator->registry()->IsActive(conv)) return;
#endif

    // A new conversation: the conv in the header is the session key, so the
    // answer to the very first datagram already routes correctly.
    auto session = KcpStream::Adopt(socket, from, config, conv);
    if (!session) return;
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
    if (negotiator) session->AttachConvRegistry(negotiator->registry());
    if (!ApplyMigration(session, conv)) {
      session->Abort();
      return;
    }
#endif
    if (idle_timeout != 0) session->SetIdleTimeout(std::chrono::milliseconds(idle_timeout));
    (void)session->Feed(datagram, from);
    sessions.emplace(conv, session);
    ready.push_back(session);
    WakeAll(acceptors, 0);
  }
};

KcpListener::KcpListener(std::shared_ptr<Udp> socket, Endpoint local, const KcpOptions& config,
                         std::size_t backlog)
    : impl_(new Impl) {
  impl_->socket = std::move(socket);
  impl_->local = std::move(local);
  impl_->config = config;
  impl_->backlog = backlog == 0 ? 128 : backlog;
  impl_->loop = impl_->socket != nullptr ? impl_->socket->loop() : nullptr;
}

KcpListener::~KcpListener() = default;

Result<std::shared_ptr<KcpListener>> KcpListener::Listen(Loop* loop, const Endpoint& local,
                                                         const KcpOptions& config,
                                                         const SocketOptions& options,
                                                         ListenOptions listen) {
  const std::size_t backlog = listen.backlog > 0 ? static_cast<std::size_t>(listen.backlog) : 1;
  if (loop == nullptr || !local.valid()) return Error(UV_EINVAL);
  int error = 0;
  auto socket = Udp::Create(loop, &error);
  if (!socket) return Error(error);
  // Bind first: an unbound uv_udp_t has no descriptor yet (libuv creates it
  // lazily), so setsockopt() on it fails with EBADF. The reuse flags are the
  // exception - libuv wants them as bind flags, not as a later call.
  unsigned flags = 0;
  if (options.reuse_address.value_or(false) || options.reuse_port.value_or(false)) {
    flags |= UV_UDP_REUSEADDR;
  }
  if (auto rc = socket->Bind(local, flags); rc < 0) return Error(rc);
  if (auto rc = socket->SetOptions(options); rc < 0) return Error(rc);

  std::shared_ptr<KcpListener> listener(
      new KcpListener(socket, socket->Local(), config, backlog));
  Impl* impl = listener->impl_.get();
  const int rc = socket->RecvStart(
      [impl](int status, const Endpoint& from, std::string_view data) {
        if (status < 0 && status != UV_EMSGSIZE) return;
        impl->OnDatagram(from, data);
      });
  if (rc < 0) return Error(rc);
  return listener;
}

Loop* KcpListener::loop() const noexcept { return impl_->loop; }

bool KcpListener::IsOpen() const noexcept { return !impl_->closed; }

Endpoint KcpListener::local_endpoint() const { return impl_->local; }

std::size_t KcpListener::connection_count() const noexcept {
  std::size_t live = 0;
  for (const auto& entry : impl_->sessions) {
    if (entry.second->IsOpen() || entry.second->IsClosing()) ++live;
  }
  return live;
}

void KcpListener::SetIdleTimeout(std::chrono::milliseconds timeout) noexcept {
  impl_->idle_timeout = timeout.count() <= 0 ? 0 : static_cast<std::uint64_t>(timeout.count());
  for (auto& entry : impl_->sessions) {
    entry.second->SetIdleTimeout(timeout);
  }
}

Task<Result<std::shared_ptr<Stream>>> KcpListener::Accept(CancelToken token) {
  for (;;) {
    if (impl_->closed) co_return Error(UV_EBADF);
    impl_->Reap();
    // A session can be reaped between the datagram that queued it and this call
    // (idle timeout, dead_link, the peer's FIN). Handing out a closed session
    // would make the caller's first Read an EOF it cannot explain.
    while (!impl_->ready.empty()) {
      std::shared_ptr<Stream> next = std::move(impl_->ready.front());
      impl_->ready.pop_front();
      if (next->IsOpen()) co_return next;
    }
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    ListAwaiter awaiter(&impl_->acceptors, impl_->loop);
    auto hook = HookCancel(&impl_->acceptors, awaiter.node(), token);
    auto waited = co_await awaiter;
    hook.Reset();
    detail::DropNode(impl_->acceptors, awaiter.node());
    if (!waited) co_return Error(waited.error());
  }
}

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
Result<void> KcpListener::AttachConvNegotiator(std::shared_ptr<KcpConvNegotiator> negotiator) {
  if (impl_->closed) return Error(UV_EBADF);
  if (negotiator == nullptr || !negotiator->options().enable_conv_negotiation) {
    return Error(UV_EINVAL);
  }
  impl_->negotiator = std::move(negotiator);
  return Result<void>{};
}

std::shared_ptr<KcpSessionRegistry> KcpListener::conv_registry() const {
  return impl_->negotiator ? impl_->negotiator->registry() : nullptr;
}

Result<void> KcpListener::ConfigureMigration(KcpMigrationOptions options,
                                             std::shared_ptr<KcpAuthProvider> provider) {
  if (impl_->closed) return Error(UV_EBADF);
  if (impl_->negotiator == nullptr) return Error(UV_EINVAL);
  if (options.payload_auth && provider == nullptr) return Error(UV_EINVAL);
  impl_->migration_options = options;
  impl_->migration_provider = std::move(provider);
  impl_->migration_enabled = true;
  return Result<void>{};
}
#endif

void KcpListener::Close() noexcept {
  if (impl_->closed) return;
  impl_->closed = true;
  for (auto& entry : impl_->sessions) {
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
    if (impl_->negotiator) impl_->negotiator->registry()->ReleaseConv(entry.first);
#endif
    entry.second->Abort();
  }
  impl_->sessions.clear();
  impl_->ready.clear();
  if (impl_->socket) {
    impl_->socket->RecvStop();
    impl_->socket->Close();
    impl_->socket.reset();
  }
  WakeAll(impl_->acceptors, UV_EBADF);
}

}  // namespace uvpp
