// QUIC transport over msquic: `quic::Session` / `quic::Client` / `quic::Server`.
//
// The one architectural rule in this file: **every msquic handle is created,
// used and closed on the uvpp Loop thread**. msquic delivers its callbacks on
// its own worker threads; each callback copies what it needs (received bytes,
// a new stream handle, a status) and hops back with `Loop::Post`. State below
// the `// --- loop thread ---` markers is touched there and only there.
//
// Lifetime is a self-reference released at the end: a connection/stream
// context is handed to msquic as a raw pointer, pins itself in `pin` until
// `QUIC_*_EVENT_SHUTDOWN_COMPLETE` has been posted back, and that final task
// closes the msquic handle and drops the pin. Between the two ends the raw
// pointer msquic callbacks carry is alive by construction - a peer that
// disconnects mid-handshake or mid-stream cannot leave a callback firing into
// freed memory.
//
// SPDX-License-Identifier: MIT

#include "uvpp/transport/quic.h"

#if defined(UVPP_HAS_QUIC)

#include <uv.h>

#include <msquic.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uvpp {
namespace quic {

struct SessionImpl;

namespace {

using detail::ParkNode;

// msquic only declares the plaintext parameter under QUIC_API_ENABLE_INSECURE_FEATURES;
// the parameter id itself is API-stable. Using the number keeps the header out of
// the build's macro contract, and a libmsquic without the feature answers
// SetParam with NOT_SUPPORTED -> UV_ENOTSUP at runtime (see Dial / Listen).
#ifndef QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION
constexpr std::uint32_t kParamDisable1RttEncryption = 0x0500000F;
#else
constexpr std::uint32_t kParamDisable1RttEncryption = QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION;
#endif

int FromStatus(QUIC_STATUS status) noexcept {
  if (QUIC_SUCCEEDED(status)) return 0;
  switch (status) {
    case QUIC_STATUS_OUT_OF_MEMORY:
      return UV_ENOMEM;
    case QUIC_STATUS_INVALID_PARAMETER:
      return UV_EINVAL;
    case QUIC_STATUS_INVALID_STATE:
      return UV_EPERM;
    case QUIC_STATUS_NOT_SUPPORTED:
      return UV_ENOTSUP;
    case QUIC_STATUS_NOT_FOUND:
      return UV_ENOENT;
    case QUIC_STATUS_BUFFER_TOO_SMALL:
      return UV_EOVERFLOW;
    case QUIC_STATUS_HANDSHAKE_FAILURE:
      return UV_ECONNABORTED;
    case QUIC_STATUS_ABORTED:
      return UV_ECANCELED;
    case QUIC_STATUS_ADDRESS_IN_USE:
      return UV_EADDRINUSE;
    case QUIC_STATUS_CONNECTION_TIMEOUT:
      return UV_ETIMEDOUT;
    case QUIC_STATUS_CONNECTION_IDLE:
      return UV_ETIMEDOUT;
    default:
      break;
  }
  const int raw = static_cast<int>(status);
  // On POSIX QUIC_STATUS is the positive errno value.
  if (raw > 0 && raw < 4096) return -raw;
  return UV_EIO;
}

/// msquic is opened once and the registration stays open for the life of the
/// process: msquic's callback threads have no shutdown order relative to C++
/// static destructors, and closing the library underneath them is the one race
/// a library cannot win. The handles are reclaimed by the OS at exit.
struct Runtime {
  std::mutex mutex;
  const QUIC_API_TABLE* api = nullptr;
  HQUIC registration = nullptr;
};

Runtime& Rt() {
  static Runtime runtime;
  return runtime;
}

Result<HQUIC> AcquireRegistration() {
  Runtime& rt = Rt();
  std::lock_guard<std::mutex> lock(rt.mutex);
  if (rt.registration == nullptr) {
    const QUIC_API_TABLE* api = nullptr;
    QUIC_STATUS st = MsQuicOpen2(&api);
    if (QUIC_FAILED(st) || api == nullptr) return Error(UV_EIO);
    QUIC_REGISTRATION_CONFIG config{};
    config.AppName = "uvpp";
    config.ExecutionProfile = QUIC_EXECUTION_PROFILE_LOW_LATENCY;
    HQUIC registration = nullptr;
    st = api->RegistrationOpen(&config, &registration);
    if (QUIC_FAILED(st)) {
      MsQuicClose(api);
      return Error(FromStatus(st));
    }
    rt.api = api;
    rt.registration = registration;
  }
  return rt.registration;
}

/// A loop-lifetime gate. msquic's worker threads outlive a stopped uvpp loop
/// and keep firing callbacks at it, so every cross-thread hop goes through a
/// gate instead of a raw `Loop*`: the gate is registered as a `LoopChild`, and
/// `~Loop` flips it dead before the loop memory goes away. Once dead, `Post`
/// refuses without touching the pointer and `Hop` runs the finisher inline on
/// the calling thread (pure teardown: no wakeups, since the loop's suspended
/// coroutines are already gone).
struct LoopGate : detail::LoopChild {
  std::mutex mutex;
  Loop* loop = nullptr;
  std::atomic<bool> alive{false};
  /// Keeps the gate alive while it is registered with the loop; released by
  /// OnLoopShutdown (the loop discards its child list right after, so nobody
  /// may still be holding the raw child pointer).
  std::shared_ptr<LoopGate> self;

  void OnLoopShutdown() override {
    std::shared_ptr<LoopGate> hold;
    {
      std::lock_guard<std::mutex> lock(mutex);
      alive.store(false, std::memory_order_release);
      loop = nullptr;
      hold = std::move(self);
    }
    // |hold| dies here, after `this` is done being used.
  }

  bool Alive() const noexcept { return alive.load(std::memory_order_acquire); }

  bool Post(const Loop::Task& task) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!alive.load(std::memory_order_relaxed) || loop == nullptr) return false;
    return loop->Post(task);
  }

  bool IsLoopThread() {
    std::lock_guard<std::mutex> lock(mutex);
    return alive.load(std::memory_order_relaxed) && loop != nullptr && loop->IsLoopThread();
  }

  bool LoopPtr() {
    std::lock_guard<std::mutex> lock(mutex);
    return alive.load(std::memory_order_relaxed) && loop != nullptr;
  }
};

std::shared_ptr<LoopGate> AcquireLoopGate(Loop* loop) {
  if (loop == nullptr) return nullptr;
  static std::mutex mutex;
  static std::unordered_map<Loop*, std::weak_ptr<LoopGate>> gates;
  std::lock_guard<std::mutex> lock(mutex);
  auto it = gates.find(loop);
  if (it != gates.end()) {
    // Never reuse a dead gate: its Loop's memory may already be reused by a
    // new Loop at the same address while msquic still pins the old connection
    // state (and its gate) during teardown. Handing that gate to the new loop
    // would make every callback fall through to the inline teardown path and
    // the new loop would never be woken.
    if (auto existing = it->second.lock(); existing && existing->Alive()) return existing;
  }
  auto gate = std::make_shared<LoopGate>();
  gate->loop = loop;
  gate->self = gate;
  if (!detail::AttachLoopChild(loop, gate.get())) {
    gate->self.reset();
    return nullptr;
  }
  gate->alive.store(true, std::memory_order_release);
  if (gates.size() > 64) {
    for (auto iter = gates.begin(); iter != gates.end();) {
      if (iter->second.expired()) iter = gates.erase(iter);
      else ++iter;
    }
  }
  gates[loop] = gate;
  return gate;
}

/// Runs |fn| on the loop behind |gate|. Falls back to running it inline when
/// the loop is gone; the finisher must then tolerate "no live loop" (no wakes).
template <class Fn>
void Hop(const std::shared_ptr<LoopGate>& gate, Fn fn) {
  Loop::Task task(std::move(fn));
  if (gate && gate->Post(task)) return;
  task();
}

void WakeNode(const std::shared_ptr<ParkNode>& node, int code) noexcept {
  if (!node || node->done) return;
  node->Finish(code);
  node->Wake();
}

/// Wakes every parked node with |code|. The list is detached before any wake
/// because a resumed coroutine may park again immediately and must land in a
/// fresh list, not in the one being walked.
void WakeAll(std::vector<std::shared_ptr<ParkNode>>& nodes, int code) noexcept {
  detail::PruneNodes(nodes);
  auto pending = std::move(nodes);
  nodes.clear();
  for (auto& node : pending) {
    if (node->done) continue;
    node->Finish(code);
    node->Wake();
  }
}

/// One parked `Read()` on a node its owner already holds (same handshake as
/// KcpStream::Read: the node is published before suspension).
class ReaderAwaiter {
 public:
  ReaderAwaiter(std::shared_ptr<ParkNode> node, Loop* loop) noexcept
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
  std::shared_ptr<ParkNode> node_;
  Loop* loop_ = nullptr;
};

/// A parked waiter out of a list (drain / close / connect / stop), carrying
/// its own node so the cancellation hook can remove it.
class ListAwaiter {
 public:
  ListAwaiter(std::vector<std::shared_ptr<ParkNode>>* list, Loop* loop) noexcept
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

  std::shared_ptr<ParkNode> node() const noexcept { return node_; }

 private:
  std::vector<std::shared_ptr<ParkNode>>* list_;
  Loop* loop_ = nullptr;
  std::shared_ptr<ParkNode> node_ = std::make_shared<ParkNode>();
};

/// Cancellation hook: drop the node so the waker can never touch a dead frame,
/// then report UV_ECANCELED.
detail::HookRegistration HookCancel(std::vector<std::shared_ptr<ParkNode>>* list,
                                    const std::shared_ptr<ParkNode>& node,
                                    CancelToken& token) {
  if (!token.valid()) return {};
  return detail::HookRegistration(token.state(), [list, node]() {
    if (detail::DropNode(*list, node) && !node->done) {
      node->Finish(UV_ECANCELED);
      node->Wake();
    }
  });
}

Endpoint ToEndpoint(const QUIC_ADDR& addr) noexcept {
  Endpoint out;
  unsigned length = 0;
  if (addr.Ip.sa_family == AF_INET) {
    length = sizeof(sockaddr_in);
  } else if (addr.Ip.sa_family == AF_INET6) {
    length = sizeof(sockaddr_in6);
  } else {
    return out;
  }
  if (Endpoint::FromSockaddr(&addr.Ip, length, &out) != 0) return Endpoint{};
  return out;
}

QUIC_ADDR ToQuicAddr(const Endpoint& endpoint) noexcept {
  QUIC_ADDR addr{};
  if (endpoint.valid()) {
    std::memcpy(&addr, endpoint.raw(), endpoint.length());
  }
  return addr;
}

std::string HostString(const Endpoint& endpoint) {
  if (!endpoint.valid()) return std::string();
  char buffer[64] = {0};
  if (endpoint.family() == AF_INET) {
    const auto* v4 = reinterpret_cast<const sockaddr_in*>(endpoint.raw());
    if (uv_ip4_name(v4, buffer, sizeof(buffer)) == 0) return buffer;
  } else if (endpoint.family() == AF_INET6) {
    const auto* v6 = reinterpret_cast<const sockaddr_in6*>(endpoint.raw());
    if (uv_ip6_name(v6, buffer, sizeof(buffer)) == 0) return buffer;
  }
  return endpoint.ToString();
}

void ReadConnEndpoints(const QUIC_API_TABLE* api, HQUIC connection, Endpoint* local,
                       Endpoint* peer) noexcept {
  QUIC_ADDR addr{};
  std::uint32_t size = sizeof(addr);
  if (api->GetParam(connection, QUIC_PARAM_CONN_LOCAL_ADDRESS, &size, &addr) == 0) {
    *local = ToEndpoint(addr);
  }
  addr = {};
  size = sizeof(addr);
  if (api->GetParam(connection, QUIC_PARAM_CONN_REMOTE_ADDRESS, &size, &addr) == 0) {
    *peer = ToEndpoint(addr);
  }
}

void FillSettings(QUIC_SETTINGS& settings, const Options& options) noexcept {
  settings = {};
  settings.IsSet.IdleTimeoutMs = 1;
  settings.IdleTimeoutMs = options.idle_timeout_ms;
  settings.IsSet.HandshakeIdleTimeoutMs = 1;
  settings.HandshakeIdleTimeoutMs = options.handshake_timeout_ms;
  settings.IsSet.PeerBidiStreamCount = 1;
  settings.PeerBidiStreamCount =
      static_cast<std::uint16_t>(std::min<std::uint32_t>(options.max_bidi_streams, 65535));
  settings.IsSet.PeerUnidiStreamCount = 1;
  settings.PeerUnidiStreamCount =
      static_cast<std::uint16_t>(std::min<std::uint32_t>(options.max_uni_streams, 65535));
  // msquic queues sends without copying: the caller's buffers must stay alive
  // and untouched until SEND_COMPLETE (StreamSend may only reference them).
  // SendBufferingEnabled lets StreamSend accept a send larger than the current
  // congestion window instead of failing with BUFFER_TOO_SMALL.
  settings.IsSet.SendBufferingEnabled = 1;
  settings.SendBufferingEnabled = 1;
}

Result<HQUIC> OpenConfiguration(const QUIC_API_TABLE* api, HQUIC registration,
                                const Options& options, bool server) {
  if (options.alpn.empty() || options.alpn.size() > 255) return Error(UV_EINVAL);
  if (server && (options.cert_file.empty() || options.key_file.empty())) return Error(UV_EINVAL);

  QUIC_BUFFER alpn{};
  alpn.Buffer = reinterpret_cast<std::uint8_t*>(const_cast<char*>(options.alpn.data()));
  alpn.Length = static_cast<std::uint32_t>(options.alpn.size());

  QUIC_SETTINGS settings;
  FillSettings(settings, options);
  HQUIC configuration = nullptr;
  QUIC_STATUS st = api->ConfigurationOpen(registration, &alpn, 1, &settings, sizeof(settings),
                                          nullptr, &configuration);
  if (QUIC_FAILED(st)) return Error(FromStatus(st));

  QUIC_CERTIFICATE_FILE files{};
  files.CertificateFile = options.cert_file.c_str();
  files.PrivateKeyFile = options.key_file.c_str();

  QUIC_CREDENTIAL_CONFIG credential{};
  if (server) {
    credential.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
    credential.Flags = QUIC_CREDENTIAL_FLAG_NONE;
    credential.CertificateFile = &files;
  } else {
    credential.Type = QUIC_CREDENTIAL_TYPE_NONE;
    credential.Flags = QUIC_CREDENTIAL_FLAG_CLIENT;
    if (options.verify_peer) {
      if (!options.ca_file.empty()) {
        credential.Flags |= QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE;
        credential.CaCertificateFile = options.ca_file.c_str();
      }
    } else {
      credential.Flags |= QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    }
  }
  st = api->ConfigurationLoadCredential(configuration, &credential);
  if (QUIC_FAILED(st)) {
    api->ConfigurationClose(configuration);
    return Error(FromStatus(st));
  }
  return configuration;
}

}  // namespace

// ---------------------------------------------------------------------------
// SessionImpl
// ---------------------------------------------------------------------------

struct SessionImpl : std::enable_shared_from_this<SessionImpl> {
  Loop* loop = nullptr;
  std::shared_ptr<LoopGate> gate;
  const QUIC_API_TABLE* api = nullptr;
  HQUIC stream = nullptr;
  Session* owner = nullptr;
  bool server_side = false;
  bool plaintext = false;

  std::weak_ptr<struct ConnState> conn_state;
  std::weak_ptr<ServerImpl> server;

  /// Set by `Close()` from any thread; the loop-side work runs once.
  std::atomic<bool> close_requested{false};

  // --- loop thread state -------------------------------------------------
  bool local_closed = false;
  bool shutdown_complete = false;
  bool write_closed = false;
  bool send_shutdown_done = false;
  bool read_eof = false;
  bool peer_aborted = false;
  std::deque<std::string> rx;
  std::shared_ptr<ParkNode> reader;
  std::deque<std::size_t> send_sizes;
  // One entry per queued send, kept alive until msquic reports SEND_COMPLETE:
  // msquic holds on to both the `QUIC_BUFFER` descriptor and the bytes it
  // points at until the send has gone out, so neither can live on the stack.
  struct Outgoing {
    QUIC_BUFFER buffer{};
    std::shared_ptr<const void> keep;
  };
  std::deque<std::shared_ptr<Outgoing>> send_keeps;
  std::size_t send_queued = 0;
  std::vector<std::shared_ptr<ParkNode>> drain_waiters;
  std::vector<std::shared_ptr<ParkNode>> send_shutdown_waiters;
  std::vector<std::shared_ptr<ParkNode>> close_waiters;
  Endpoint local;
  Endpoint peer;

  // --- msquic thread owned ----------------------------------------------
  /// Self-reference while the msquic stream handle exists. Created before any
  /// callback can fire and moved into the SHUTDOWN_COMPLETE task by the msquic
  /// thread itself, so no other thread ever touches this pointer.
  std::shared_ptr<SessionImpl> pin;

  bool Open() const noexcept { return !local_closed && !shutdown_complete; }

  /// False once the owning loop has been destroyed: msquic callbacks still
  /// arrive, but there is nobody left to wake and the work is pure teardown.
  bool LoopAlive() const noexcept { return gate && gate->Alive(); }

  void WakeReader(int code) noexcept {
    auto node = std::move(reader);
    reader.reset();
    WakeNode(node, code);
  }

  // --- callbacks (loop thread, posted from StreamCallback) ----------------

  void OnRecv(std::string chunk, bool fin) noexcept {
    if (!LoopAlive() || local_closed || shutdown_complete) return;
    if (!chunk.empty()) rx.push_back(std::move(chunk));
    if (fin) read_eof = true;
    WakeReader(0);
  }

  void OnSendComplete() noexcept {
    if (!send_sizes.empty()) {
      const std::size_t done = send_sizes.front();
      send_sizes.pop_front();
      send_queued = done >= send_queued ? 0 : send_queued - done;
    }
    if (!send_keeps.empty()) send_keeps.pop_front();
    if (!LoopAlive()) return;
    if (!drain_waiters.empty()) WakeAll(drain_waiters, 0);
  }

  void OnSendShutdownComplete() noexcept {
    send_shutdown_done = true;
    if (!LoopAlive()) return;
    if (!send_shutdown_waiters.empty()) WakeAll(send_shutdown_waiters, 0);
  }

  void OnPeerFin() noexcept {
    if (!LoopAlive() || shutdown_complete) return;
    read_eof = true;
    WakeReader(0);
  }

  void OnPeerAbort() noexcept {
    if (!LoopAlive() || shutdown_complete) return;
    read_eof = true;
    peer_aborted = true;
    write_closed = true;
    send_shutdown_done = true;
    WakeReader(0);
    if (!drain_waiters.empty()) WakeAll(drain_waiters, UV_ECONNRESET);
    if (!send_shutdown_waiters.empty()) WakeAll(send_shutdown_waiters, 0);
  }

  void OnShutdownComplete() noexcept {
    if (stream != nullptr) {
      api->StreamClose(stream);
      stream = nullptr;
    }
    shutdown_complete = true;
    local_closed = true;
    write_closed = true;
    send_shutdown_done = true;
    read_eof = true;
    // No more SEND_COMPLETE will arrive: release whatever msquic never finished.
    send_sizes.clear();
    send_keeps.clear();
    send_queued = 0;
    if (!LoopAlive()) return;  // coroutines died with the loop; just drop state
    WakeReader(0);
    if (!drain_waiters.empty()) WakeAll(drain_waiters, 0);
    if (!send_shutdown_waiters.empty()) WakeAll(send_shutdown_waiters, 0);
    if (!close_waiters.empty()) WakeAll(close_waiters, 0);
  }

  // --- local close (defined after ConnState/ServerImpl: they are incomplete here) ---

  /// Loop thread. Idempotent.
  void BeginLocalClose() noexcept;

  /// Thread-safe. `Close()` and `~Session()` land here.
  void RequestClose() noexcept {
    if (close_requested.exchange(true)) return;
    std::shared_ptr<SessionImpl> self = shared_from_this();
    if (!LoopAlive()) {
      // The loop is gone: nobody is parked any more, just tell msquic to
      // wind the stream down so the handle reaches SHUTDOWN_COMPLETE.
      local_closed = true;
      write_closed = true;
      rx.clear();
      if (stream != nullptr && !shutdown_complete) {
        api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
      }
      return;
    }
    if (gate->IsLoopThread()) {
      BeginLocalClose();
      return;
    }
    Hop(gate, [self]() { self->BeginLocalClose(); });
  }

  /// Hard teardown for a session that was never handed to a handler (refused by
  /// the connection cap or arriving after the server closed). Loop thread.
  void AbortNow() noexcept {
    close_requested.store(true);
    local_closed = true;
    write_closed = true;
    read_eof = true;
    rx.clear();
    if (stream != nullptr && !shutdown_complete) {
      api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
    } else if (stream == nullptr) {
      shutdown_complete = true;
      if (!close_waiters.empty()) WakeAll(close_waiters, 0);
    }
  }

  /// Loop thread, server side: this stream was created inside the msquic
  /// connection callback, hand it to the server's registry.
  void AdoptOnServer();

  /// Hands |len| bytes to msquic. |keep| owns the memory. The descriptor and
  /// the bytes stay alive until SEND_COMPLETE; the entry is recorded on success
  /// only, so a refused send frees them immediately.
  int SendRaw(const char* data, std::size_t len, std::shared_ptr<const void> keep) noexcept {
    if (stream == nullptr || local_closed || shutdown_complete) return UV_EPIPE;
    if (len > 0xFFFFFFFFu) return UV_EINVAL;
    auto block = std::make_shared<Outgoing>();
    block->buffer.Buffer = reinterpret_cast<std::uint8_t*>(const_cast<char*>(data));
    block->buffer.Length = static_cast<std::uint32_t>(len);
    block->keep = std::move(keep);
    const QUIC_STATUS st =
        api->StreamSend(stream, &block->buffer, 1, QUIC_SEND_FLAG_NONE, block.get());
    if (QUIC_FAILED(st)) return FromStatus(st);
    send_queued += len;
    send_sizes.push_back(len);
    send_keeps.push_back(std::move(block));
    return 0;
  }
};

// ---------------------------------------------------------------------------
// ConnState: one msquic connection
// ---------------------------------------------------------------------------

struct ConnState : std::enable_shared_from_this<ConnState> {
  Loop* loop = nullptr;
  std::shared_ptr<LoopGate> gate;
  const QUIC_API_TABLE* api = nullptr;
  HQUIC conn = nullptr;
  bool is_server = false;
  bool plaintext = false;

  // --- loop thread state -------------------------------------------------
  bool connected = false;
  bool shutdown_requested = false;
  bool complete = false;
  int fail_error = 0;
  std::weak_ptr<ServerImpl> server;
  std::shared_ptr<SessionImpl> session;  // client: the one stream Dial opened
  std::vector<std::shared_ptr<ParkNode>> conn_waiters;

  /// Self-reference until SHUTDOWN_COMPLETE is processed on the loop thread.
  /// Written on the loop thread only.
  std::shared_ptr<ConnState> pin;

  bool LoopAlive() const noexcept { return gate && gate->Alive(); }

  void OnConnected() noexcept {
    if (!LoopAlive() || complete) return;
    connected = true;
    // Read back the negotiated 1-RTT encryption setting: msquic disables
    // encryption only when BOTH ends asked for it, so a one-sided request stays
    // encrypted and `plaintext()` must report the negotiated truth.
    BOOLEAN negotiated = FALSE;
    std::uint32_t size = sizeof(negotiated);
    if (api->GetParam(conn, kParamDisable1RttEncryption, &size, &negotiated) == 0) {
      plaintext = negotiated != FALSE;
    } else {
      plaintext = false;
    }
    if (!conn_waiters.empty()) WakeAll(conn_waiters, 0);
  }

  void OnTransportShutdown(QUIC_STATUS status) noexcept {
    if (!LoopAlive() || connected || fail_error < 0) return;
    fail_error = FromStatus(status);
    if (fail_error == 0) fail_error = UV_ECONNRESET;
    if (!conn_waiters.empty()) WakeAll(conn_waiters, fail_error);
  }

  void OnPeerConnShutdown() noexcept {
    if (!LoopAlive() || connected || fail_error < 0) return;
    fail_error = UV_ECONNRESET;
    if (!conn_waiters.empty()) WakeAll(conn_waiters, fail_error);
  }

  /// Loop thread. Starts ConnectionShutdown; SHUTDOWN_COMPLETE follows.
  void ShutdownConnection() noexcept {
    if (conn == nullptr || complete || shutdown_requested) return;
    shutdown_requested = true;
    api->ConnectionShutdown(conn, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
  }

  /// Like ShutdownConnection but no CONNECTION_CLOSE frame (dial gave up).
  void AbortSilently() noexcept {
    if (conn == nullptr || complete || shutdown_requested) return;
    shutdown_requested = true;
    api->ConnectionShutdown(conn, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
  }

  /// Loop thread. Server side: register with the listener owner.
  void RegisterOnServer();

  void OnShutdownComplete() noexcept;
};

// ---------------------------------------------------------------------------
// msquic callbacks (msquic worker threads)
// ---------------------------------------------------------------------------

QUIC_STATUS QUIC_API StreamCallback(HQUIC /*stream*/, void* context,
                                    QUIC_STREAM_EVENT* event) {
  auto* impl = static_cast<SessionImpl*>(context);
  switch (event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE: {
      const std::uint64_t total = event->RECEIVE.TotalBufferLength;
      std::string chunk;
      if (total > 0) {
        chunk.resize(static_cast<std::size_t>(total));
        std::size_t offset = 0;
        for (std::uint32_t i = 0; i < event->RECEIVE.BufferCount; ++i) {
          const QUIC_BUFFER& buffer = event->RECEIVE.Buffers[i];
          if (buffer.Length == 0) continue;
          if (offset + buffer.Length > chunk.size()) break;
          std::memcpy(chunk.data() + offset, buffer.Buffer, buffer.Length);
          offset += buffer.Length;
        }
        chunk.resize(offset);
      }
      const bool fin = (event->RECEIVE.Flags & QUIC_RECEIVE_FLAG_FIN) != 0;
      Hop(impl->gate, [impl, chunk = std::move(chunk), fin]() mutable {
        impl->OnRecv(std::move(chunk), fin);
      });
      // Returning SUCCESS consumes the whole buffer: never call
      // StreamReceiveComplete for data consumed this way.
      return QUIC_STATUS_SUCCESS;
    }
    case QUIC_STREAM_EVENT_SEND_COMPLETE:
      Hop(impl->gate, [impl]() { impl->OnSendComplete(); });
      break;
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
      Hop(impl->gate, [impl]() { impl->OnPeerFin(); });
      break;
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
    case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
      Hop(impl->gate, [impl]() { impl->OnPeerAbort(); });
      break;
    case QUIC_STREAM_EVENT_SEND_SHUTDOWN_COMPLETE:
      Hop(impl->gate, [impl]() { impl->OnSendShutdownComplete(); });
      break;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
      std::shared_ptr<SessionImpl> self = std::move(impl->pin);
      Hop(self->gate, [self]() { self->OnShutdownComplete(); });
      break;
    }
    default:
      break;
  }
  return QUIC_STATUS_SUCCESS;
}

/// Streams this wrapper never accepts (unidirectional peer streams): stop them
/// and close the handle when msquic reports shutdown complete.
QUIC_STATUS QUIC_API SinkStreamCallback(HQUIC stream, void* /*context*/,
                                        QUIC_STREAM_EVENT* event) {
  if (event->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE) {
    Rt().api->StreamClose(stream);
  }
  return QUIC_STATUS_SUCCESS;
}

QUIC_STATUS QUIC_API ConnCallback(HQUIC connection, void* context,
                                  QUIC_CONNECTION_EVENT* event) {
  auto* cs = static_cast<ConnState*>(context);
  switch (event->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED:
      Hop(cs->gate, [cs]() { cs->OnConnected(); });
      break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT: {
      const QUIC_STATUS status = event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status;
      Hop(cs->gate, [cs, status]() { cs->OnTransportShutdown(status); });
      break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
      Hop(cs->gate, [cs]() { cs->OnPeerConnShutdown(); });
      break;
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
      HQUIC stream = event->PEER_STREAM_STARTED.Stream;
      const bool unidirectional =
          (event->PEER_STREAM_STARTED.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL) != 0;
      if (unidirectional) {
        cs->api->SetCallbackHandler(stream, reinterpret_cast<void*>(&SinkStreamCallback),
                                    nullptr);
        cs->api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
        break;
      }
      // The callback handler has to be installed before this callback returns;
      // anything arriving before the loop task that adopts the session is
      // posted behind that task (Loop::Post is FIFO).
      auto impl = std::make_shared<SessionImpl>();
      impl->loop = cs->loop;
      impl->gate = cs->gate;
      impl->api = cs->api;
      impl->stream = stream;
      impl->server_side = true;
      impl->plaintext = cs->plaintext;
      impl->conn_state = cs->weak_from_this();
      impl->server = cs->server;
      ReadConnEndpoints(cs->api, connection, &impl->local, &impl->peer);
      impl->pin = impl;
      cs->api->SetCallbackHandler(stream, reinterpret_cast<void*>(&StreamCallback), impl.get());
      Hop(cs->gate, [impl]() { impl->AdoptOnServer(); });
      break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
      Hop(cs->gate, [cs]() { cs->OnShutdownComplete(); });
      break;
    default:
      break;
  }
  return QUIC_STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------
// SessionAccess (constructs the public Session around an impl)
// ---------------------------------------------------------------------------

struct SessionAccess {
  static std::shared_ptr<Session> Make(std::shared_ptr<SessionImpl> impl) {
    std::shared_ptr<Session> session(new Session(std::move(impl)));
    session->impl_->owner = session.get();
    return session;
  }
};

// ---------------------------------------------------------------------------
// ServerImpl
// ---------------------------------------------------------------------------

struct ServerImpl : std::enable_shared_from_this<ServerImpl> {
  Loop* loop = nullptr;
  std::shared_ptr<LoopGate> gate;
  const QUIC_API_TABLE* api = nullptr;
  HQUIC registration = nullptr;
  HQUIC configuration = nullptr;
  HQUIC listener = nullptr;
  ServerOptions options;
  Handler handler;
  Endpoint local;
  SessionSet sessions;

  std::atomic<bool> closed{false};
  std::atomic<bool> serving{false};
  bool listener_closed = false;
  bool destroying = false;

  // --- loop thread state -------------------------------------------------
  std::vector<struct ConnState*> connections;
  std::vector<std::shared_ptr<ParkNode>> stop_waiters;

  ~ServerImpl() {
    destroying = true;
    StopListening();
    if (configuration != nullptr) {
      api->ConfigurationClose(configuration);
      configuration = nullptr;
    }
  }

  /// Idempotent; blocks until in-flight listener callbacks have returned.
  void StopListening() noexcept {
    if (listener != nullptr && !listener_closed) {
      listener_closed = true;
      api->ListenerClose(listener);
      listener = nullptr;
    }
  }

  static QUIC_STATUS QUIC_API ListenerCallback(HQUIC /*listener*/, void* context,
                                               QUIC_LISTENER_EVENT* event) {
    auto* self = static_cast<ServerImpl*>(context);
    if (event->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION) return QUIC_STATUS_SUCCESS;
    if (self->closed.load()) {
      return QUIC_STATUS_ABORTED;  // 让 msquic 直接拒掉这次握手
    }
    HQUIC conn = event->NEW_CONNECTION.Connection;
    const QUIC_API_TABLE* api = self->api;

    auto cs = std::make_shared<ConnState>();
    cs->loop = self->loop;
    cs->gate = self->gate;
    cs->api = api;
    cs->conn = conn;
    cs->is_server = true;
    cs->plaintext = self->options.quic.allow_plaintext;
    cs->server = self->weak_from_this();
    cs->pin = cs;

    api->SetCallbackHandler(conn, reinterpret_cast<void*>(&ConnCallback), cs.get());
    if (cs->plaintext) {
      BOOLEAN on = TRUE;
      api->SetParam(conn, kParamDisable1RttEncryption, sizeof(on), &on);
    }
    const QUIC_STATUS st = api->ConnectionSetConfiguration(conn, self->configuration);
    if (QUIC_FAILED(st)) {
      api->ConnectionShutdown(conn, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
    }
    Hop(self->gate, [cs]() { cs->RegisterOnServer(); });
    return QUIC_STATUS_SUCCESS;
  }

  // --- loop thread --------------------------------------------------------

  void AddConnection(struct ConnState* connection) {
    connections.push_back(connection);
    if (closed.load()) connection->ShutdownConnection();
  }

  void ForgetConnection(struct ConnState* connection) {
    connections.erase(std::remove(connections.begin(), connections.end(), connection),
                      connections.end());
  }

  void AdoptSession(std::shared_ptr<SessionImpl> impl) {
    if (closed.load()) {
      impl->AbortNow();
      return;
    }
    if (sessions.size() >= options.max_connections) {
      impl->AbortNow();
      return;
    }
    std::shared_ptr<Session> session = SessionAccess::Make(std::move(impl));
    if (!sessions.Add(session)) {
      session->Close();
      return;
    }
    struct Runner {
      static Task<void> Run(std::shared_ptr<ServerImpl> server, std::shared_ptr<Stream> stream,
                            Handler handler) {
        if (handler) co_await handler(stream);
        server->sessions.Remove(stream.get());
        stream->Close();
      }
    };
    (void)Spawn(loop, Runner::Run(shared_from_this(), std::move(session), handler));
  }

  /// Loop thread. Hard stop.
  void CloseOnLoop() noexcept {
    if (closed.exchange(true)) return;
    serving.store(false);
    sessions.StopAccepting();
    StopListening();
    sessions.CloseAll();
    ShutdownConnections();
    if (!stop_waiters.empty()) WakeAll(stop_waiters, 0);
  }

  /// Graceful CONNECTION_CLOSE for every live connection. The ConnState pins
  /// themselves until their SHUTDOWN_COMPLETE task has run, so the raw pointers
  /// stay valid here.
  void ShutdownConnections() noexcept {
    for (struct ConnState* connection : connections) {
      if (connection != nullptr) connection->ShutdownConnection();
    }
  }
};

// --- out-of-line pieces that need the complete ConnState / ServerImpl -------

void ConnState::OnShutdownComplete() noexcept {
  if (complete) return;
  std::shared_ptr<ConnState> self = std::move(pin);
  complete = true;
  if (conn != nullptr) {
    api->ConnectionClose(conn);
    conn = nullptr;
  }
  if (!LoopAlive()) {
    // Loop torn down: its state is gone (or about to be freed on another
    // thread), so only the msquic handle is ours to release.
    conn_waiters.clear();
    return;
  }
  if (!connected) {
    if (fail_error == 0) fail_error = UV_ECONNRESET;
    if (!conn_waiters.empty()) WakeAll(conn_waiters, fail_error);
  }
  std::shared_ptr<ServerImpl> srv = server.lock();
  if (srv && is_server) srv->ForgetConnection(self.get());
  session.reset();
}

void ConnState::RegisterOnServer() {
  std::shared_ptr<ServerImpl> srv = server.lock();
  if (!srv) {
    AbortSilently();
    return;
  }
  srv->AddConnection(this);
}

void SessionImpl::BeginLocalClose() noexcept {
  // Note: `local_closed` may already be true because the stream itself reached
  // SHUTDOWN_COMPLETE (both FINs exchanged) before the caller called Close().
  // The client still owns the connection and must shut it down, otherwise the
  // server never sees CONNECTION_CLOSE and keeps the connection (and address)
  // alive until its idle timeout.
  if (!local_closed) {
    // 发送方向已经优雅关闭且 FIN 已走完（Shutdown() 等到 SEND_SHUTDOWN_COMPLETE 才返回）
    // 就只中止接收方向：再带 ABORT_SEND 会把已经发完的 FIN 变成 RESET。
    const bool graceful_done = write_closed && send_shutdown_done;
    local_closed = true;
    write_closed = true;
    rx.clear();
    WakeReader(UV_EOF);
    if (!drain_waiters.empty()) WakeAll(drain_waiters, UV_EBADF);
    if (stream == nullptr) {
      shutdown_complete = true;
      if (!close_waiters.empty()) WakeAll(close_waiters, 0);
    } else if (!shutdown_complete) {
      // peer 已经 FIN（read_eof）说明通用 Stream 代码"读完就 Close"的路径到了：
      // 此时发送方向仍开着，用 GRACEFUL 发 FIN 让对端读到干净的 EOF；只有对端还没
      // 结束时才是真中止（ABORT，对端看到 RESET_STREAM → ECONNRESET）。
      const bool finish_send = graceful_done || read_eof;
      api->StreamShutdown(stream,
                          graceful_done  ? QUIC_STREAM_SHUTDOWN_FLAG_ABORT_RECEIVE
                          : finish_send  ? QUIC_STREAM_SHUTDOWN_FLAG_GRACEFUL
                                         : QUIC_STREAM_SHUTDOWN_FLAG_ABORT,
                          0);
    }
  }
  if (!server_side) {
    if (auto conn = conn_state.lock()) conn->ShutdownConnection();
  }
}

void SessionImpl::AdoptOnServer() {
  if (!LoopAlive()) {
    // Loop torn down between the stream event and this task: unwind the
    // stream handle, there is no server or waiter left to hand it to.
    local_closed = true;
    write_closed = true;
    read_eof = true;
    rx.clear();
    if (stream != nullptr && !shutdown_complete) {
      api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
    }
    return;
  }
  auto srv = server.lock();
  if (!srv) {
    AbortNow();
    return;
  }
  srv->AdoptSession(shared_from_this());
}

// ---------------------------------------------------------------------------
// ClientImpl
// ---------------------------------------------------------------------------

struct ClientImpl {
  Loop* loop = nullptr;
  std::shared_ptr<LoopGate> gate;
  Options options;
  const QUIC_API_TABLE* api = nullptr;
  HQUIC registration = nullptr;
  HQUIC configuration = nullptr;

  ~ClientImpl() {
    if (configuration != nullptr) api->ConfigurationClose(configuration);
  }
};

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

Session::Session(std::shared_ptr<SessionImpl> impl) : impl_(std::move(impl)) {}

Session::~Session() {
  if (impl_) {
    impl_->owner = nullptr;
    impl_->RequestClose();
  }
}

Loop* Session::loop() const noexcept { return impl_->loop; }

bool Session::IsOpen() const noexcept { return impl_->Open(); }

std::string Session::LocalName() const { return impl_->local.ToString(); }

std::string Session::PeerName() const { return impl_->peer.ToString(); }

Endpoint Session::local_endpoint() const { return impl_->local; }

Endpoint Session::peer_endpoint() const { return impl_->peer; }

bool Session::plaintext() const noexcept {
  if (auto conn = impl_->conn_state.lock()) return conn->plaintext;
  return impl_->plaintext;
}

Task<Result<std::string>> Session::ReadChunk(CancelToken token) {
  auto impl = impl_;
  for (;;) {
    if (!impl->rx.empty()) {
      std::string out = std::move(impl->rx.front());
      impl->rx.pop_front();
      co_return out;
    }
    // EOF from the peer comes first: a peer RESET may be followed by msquic's
    // own SHUTDOWN_COMPLETE (local_closed), and the reset is the real reason.
    if (impl->read_eof) co_return Error(impl->peer_aborted ? UV_ECONNRESET : UV_EOF);
    if (impl->local_closed || impl->shutdown_complete) co_return Error(UV_EOF);
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    if (impl->reader) co_return Error(UV_EBUSY);

    auto node = std::make_shared<ParkNode>();
    impl->reader = node;
    detail::HookRegistration hook;
    if (token.valid()) {
      SessionImpl* raw = impl.get();
      hook = detail::HookRegistration(token.state(), [raw, node]() {
        if (raw->reader == node) {
          raw->reader.reset();
          WakeNode(node, UV_ECANCELED);
        }
      });
    }
    ReaderAwaiter awaiter(node, impl->loop);
    auto waited = co_await awaiter;
    hook.Reset();
    if (impl->reader == node) impl->reader.reset();
    if (!waited) co_return Error(waited.error());
  }
}

Task<Result<std::size_t>> Session::WriteV(std::span<const std::string_view> parts,
                                          CancelToken token) {
  auto impl = impl_;
  if (impl->local_closed || impl->shutdown_complete) co_return Error(UV_EBADF);
  if (impl->write_closed) co_return Error(UV_EPIPE);

  std::size_t total = 0;
  for (const std::string_view part : parts) total += part.size();
  if (total == 0) co_return std::size_t{0};

  auto writable = co_await AwaitWritable(token);
  if (!writable) co_return Error(writable.error());
  if (impl->local_closed || impl->shutdown_complete) co_return Error(UV_EBADF);
  if (impl->write_closed) co_return Error(UV_EPIPE);
  if (token.cancelled()) co_return Error(UV_ECANCELED);

  // Coalesce into one shared buffer: msquic keeps a pointer, not a copy, until
  // SEND_COMPLETE, so the bytes must outlive this frame.
  auto payload = std::make_shared<std::string>();
  payload->reserve(total);
  for (const std::string_view part : parts) payload->append(part.data(), part.size());

  const int rc = impl->SendRaw(payload->data(), payload->size(), payload);
  if (rc < 0) co_return Error(rc);
  co_return total;
}

Task<Result<std::size_t>> Session::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                               std::string_view slice, CancelToken token) {
  auto impl = impl_;
  if (owner == nullptr) co_return Error(UV_EINVAL);
  const std::string_view whole = owner->View();
  const std::string_view view = slice.empty() ? whole : slice;
  const auto base = reinterpret_cast<std::uintptr_t>(whole.data());
  const auto at = reinterpret_cast<std::uintptr_t>(view.data());
  if (whole.empty() || at < base || at - base > whole.size() ||
      view.size() > whole.size() - (at - base)) {
    co_return Error(UV_EINVAL);
  }
  if (impl->local_closed || impl->shutdown_complete) co_return Error(UV_EBADF);
  if (impl->write_closed) co_return Error(UV_EPIPE);
  if (view.empty()) co_return std::size_t{0};

  auto writable = co_await AwaitWritable(token);
  if (!writable) co_return Error(writable.error());
  if (impl->local_closed || impl->shutdown_complete) co_return Error(UV_EBADF);
  if (impl->write_closed) co_return Error(UV_EPIPE);
  if (token.cancelled()) co_return Error(UV_ECANCELED);

  // msquic reads the view asynchronously, so hand it the owner as the keepalive.
  const int rc = impl->SendRaw(view.data(), view.size(), std::move(owner));
  if (rc < 0) co_return Error(rc);
  co_return view.size();
}

std::size_t Session::WriteQueueSize() const noexcept { return impl_->send_queued; }

Task<Result<void>> Session::Drain(std::size_t low, CancelToken token) {
  auto impl = impl_;
  for (;;) {
    if (impl->local_closed || impl->shutdown_complete) co_return Error(UV_EBADF);
    if (impl->send_queued <= low) co_return Result<void>{};
    if (token.cancelled()) co_return Error(UV_ECANCELED);

    ListAwaiter awaiter(&impl->drain_waiters, impl->loop);
    auto hook = HookCancel(&impl->drain_waiters, awaiter.node(), token);
    auto waited = co_await awaiter;
    hook.Reset();
    detail::DropNode(impl->drain_waiters, awaiter.node());
    if (!waited) co_return Error(waited.error());
  }
}

Task<Result<void>> Session::Shutdown(CancelToken token) {
  auto impl = impl_;
  if (impl->local_closed || impl->shutdown_complete) co_return Error(UV_EBADF);
  if (impl->write_closed) co_return Result<void>{};

  // Let the bytes already queued reach msquic's completed list first, then FIN.
  auto drained = co_await Drain(0, token);
  if (!drained && drained.error() != UV_EBADF) co_return Error(drained.error());
  if (impl->local_closed || impl->shutdown_complete || impl->write_closed) {
    co_return Result<void>{};
  }
  if (impl->stream == nullptr) co_return Error(UV_EBADF);
  impl->write_closed = true;
  if (impl->send_shutdown_done) co_return Result<void>{};

  const QUIC_STATUS st = impl->api->StreamShutdown(
      impl->stream, QUIC_STREAM_SHUTDOWN_FLAG_GRACEFUL, 0);
  if (QUIC_FAILED(st)) co_return Error(FromStatus(st));

  for (;;) {
    if (impl->send_shutdown_done || impl->shutdown_complete) co_return Result<void>{};
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    if (impl->local_closed) co_return Error(UV_EBADF);

    ListAwaiter awaiter(&impl->send_shutdown_waiters, impl->loop);
    auto hook = HookCancel(&impl->send_shutdown_waiters, awaiter.node(), token);
    auto waited = co_await awaiter;
    hook.Reset();
    detail::DropNode(impl->send_shutdown_waiters, awaiter.node());
    if (!waited) co_return Error(waited.error());
  }
}

Task<Result<void>> Session::WaitClosed(CancelToken token) {
  auto impl = impl_;
  if (impl->shutdown_complete) co_return Result<void>{};
  if (token.cancelled()) co_return Error(UV_ECANCELED);

  ListAwaiter awaiter(&impl->close_waiters, impl->loop);
  auto hook = HookCancel(&impl->close_waiters, awaiter.node(), token);
  auto waited = co_await awaiter;
  hook.Reset();
  detail::DropNode(impl->close_waiters, awaiter.node());
  co_return waited;
}

void Session::Close() noexcept { impl_->RequestClose(); }

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

namespace {

Task<Result<std::shared_ptr<Session>>> DialImpl(std::shared_ptr<ClientImpl> impl,
                                                std::string host, unsigned short port,
                                                QUIC_ADDRESS_FAMILY family, CancelToken token) {
  const QUIC_API_TABLE* api = impl->api;
  const Options& options = impl->options;
  Loop* loop = impl->loop;

  auto cs = std::make_shared<ConnState>();
  cs->loop = loop;
  cs->gate = impl->gate;
  cs->api = api;
  cs->is_server = false;
  cs->plaintext = options.allow_plaintext;

  HQUIC connection = nullptr;
  QUIC_STATUS st = api->ConnectionOpen(impl->registration, &ConnCallback, cs.get(), &connection);
  if (QUIC_FAILED(st)) co_return Error(FromStatus(st));
  cs->conn = connection;
  cs->pin = cs;

  if (options.allow_plaintext) {
    BOOLEAN on = TRUE;
    st = api->SetParam(connection, kParamDisable1RttEncryption, sizeof(on), &on);
    if (QUIC_FAILED(st)) {
      cs->complete = true;
      api->ConnectionClose(connection);
      cs->conn = nullptr;
      cs->pin.reset();
      const int rc = FromStatus(st);
      co_return Error(rc == 0 ? UV_ENOTSUP : rc);
    }
  }

  st = api->ConnectionStart(connection, impl->configuration, family, host.c_str(), port);
  if (QUIC_FAILED(st)) {
    cs->complete = true;
    api->ConnectionClose(connection);
    cs->conn = nullptr;
    cs->pin.reset();
    co_return Error(FromStatus(st));
  }

  int wait_error = 0;
  {
    Deadline deadline(loop, std::chrono::milliseconds(options.handshake_timeout_ms), token);
    CancelToken wait_token = deadline.Token();
    for (;;) {
      if (cs->connected) break;
      if (cs->fail_error < 0) {
        wait_error = cs->fail_error;
        break;
      }
      if (wait_token.cancelled()) {
        wait_error = token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT;
        break;
      }
      ListAwaiter awaiter(&cs->conn_waiters, loop);
      auto hook = HookCancel(&cs->conn_waiters, awaiter.node(), wait_token);
      auto waited = co_await awaiter;
      hook.Reset();
      detail::DropNode(cs->conn_waiters, awaiter.node());
      if (!waited) {
        // The deadline's derived token reports UV_ECANCELED when it expires;
        // only the caller's own token means "cancelled".
        wait_error = (waited.error() == UV_ECANCELED && wait_token.cancelled() &&
                      !token.cancelled())
                         ? UV_ETIMEDOUT
                         : waited.error();
        break;
      }
    }
  }
  if (wait_error < 0) {
    cs->AbortSilently();
    co_return Error(wait_error);
  }

  // One bidirectional stream per dial.
  auto si = std::make_shared<SessionImpl>();
  si->loop = loop;
  si->gate = impl->gate;
  si->api = api;
  si->plaintext = options.allow_plaintext;
  si->conn_state = cs;
  HQUIC stream = nullptr;
  st = api->StreamOpen(connection, QUIC_STREAM_OPEN_FLAG_NONE, &StreamCallback, si.get(), &stream);
  if (QUIC_FAILED(st)) {
    cs->AbortSilently();
    co_return Error(FromStatus(st));
  }
  si->stream = stream;
  si->pin = si;
  st = api->StreamStart(stream, QUIC_STREAM_START_FLAG_IMMEDIATE);
  if (QUIC_FAILED(st)) {
    api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
    cs->AbortSilently();
    co_return Error(FromStatus(st));
  }
  ReadConnEndpoints(api, connection, &si->local, &si->peer);
  si->plaintext = cs->plaintext;
  cs->session = si;
  co_return SessionAccess::Make(std::move(si));
}

}  // namespace

Client::Client(std::shared_ptr<ClientImpl> impl) : impl_(std::move(impl)) {}

Client::~Client() = default;

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, Options options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  Result<HQUIC> registration = AcquireRegistration();
  if (!registration) return Error(registration.error());
  auto impl = std::make_shared<ClientImpl>();
  impl->loop = loop;
  impl->gate = AcquireLoopGate(loop);
  impl->options = std::move(options);
  impl->api = Rt().api;
  impl->registration = *registration;
  Result<HQUIC> configuration = OpenConfiguration(impl->api, impl->registration, impl->options, false);
  if (!configuration) return Error(configuration.error());
  impl->configuration = *configuration;
  return std::shared_ptr<Client>(new Client(std::move(impl)));
}

Loop* Client::loop() const noexcept { return impl_->loop; }

const Options& Client::options() const noexcept { return impl_->options; }

Task<Result<std::shared_ptr<Session>>> Client::Dial(std::string host, unsigned short port,
                                                    CancelToken token) {
  std::shared_ptr<Client> self = shared_from_this();
  co_return co_await DialImpl(self->impl_, std::move(host), port, QUIC_ADDRESS_FAMILY_UNSPEC,
                              token);
}

Task<Result<std::shared_ptr<Session>>> Client::DialEndpoint(Endpoint remote, CancelToken token) {
  std::shared_ptr<Client> self = shared_from_this();
  if (!remote.valid()) co_return Error(UV_EINVAL);
  const QUIC_ADDRESS_FAMILY family =
      remote.family() == AF_INET6 ? QUIC_ADDRESS_FAMILY_INET6 : QUIC_ADDRESS_FAMILY_INET;
  std::string host = HostString(remote);
  if (host.empty()) co_return Error(UV_EINVAL);
  co_return co_await DialImpl(self->impl_, std::move(host), remote.port(), family, token);
}

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------

Server::Server(std::shared_ptr<ServerImpl> impl) : impl_(std::move(impl)) {}

Server::~Server() { Close(); }

Result<std::shared_ptr<Server>> Server::Listen(Loop* loop, const Endpoint& local, Handler handler,
                                              ServerOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (local.family() != AF_INET && local.family() != AF_INET6) return Error(UV_EINVAL);
  Result<HQUIC> registration = AcquireRegistration();
  if (!registration) return Error(registration.error());

  auto impl = std::make_shared<ServerImpl>();
  impl->loop = loop;
  impl->gate = AcquireLoopGate(loop);
  impl->api = Rt().api;
  impl->registration = *registration;
  impl->options = std::move(options);
  impl->handler = std::move(handler);

  Result<HQUIC> configuration =
      OpenConfiguration(impl->api, impl->registration, impl->options.quic, true);
  if (!configuration) return Error(configuration.error());
  impl->configuration = *configuration;

  HQUIC listener = nullptr;
  QUIC_STATUS st = impl->api->ListenerOpen(impl->registration, &ServerImpl::ListenerCallback,
                                          impl.get(), &listener);
  if (QUIC_FAILED(st)) {
    impl->api->ConfigurationClose(impl->configuration);
    impl->configuration = nullptr;
    return Error(FromStatus(st));
  }
  impl->listener = listener;

  QUIC_ADDR addr = ToQuicAddr(local);
  QUIC_BUFFER alpn{};
  alpn.Buffer =
      reinterpret_cast<std::uint8_t*>(const_cast<char*>(impl->options.quic.alpn.data()));
  alpn.Length = static_cast<std::uint32_t>(impl->options.quic.alpn.size());
  st = impl->api->ListenerStart(listener, &alpn, 1, &addr);
  if (QUIC_FAILED(st)) {
    impl->StopListening();
    impl->api->ConfigurationClose(impl->configuration);
    impl->configuration = nullptr;
    return Error(FromStatus(st));
  }

  QUIC_ADDR bound{};
  std::uint32_t size = sizeof(bound);
  if (impl->api->GetParam(listener, QUIC_PARAM_LISTENER_LOCAL_ADDRESS, &size, &bound) == 0) {
    impl->local = ToEndpoint(bound);
  }
  if (!impl->local.valid()) impl->local = local;
  return std::shared_ptr<Server>(new Server(std::move(impl)));
}

Loop* Server::loop() const noexcept { return impl_->loop; }

Endpoint Server::local_endpoint() const noexcept { return impl_->local; }

std::size_t Server::connection_count() const noexcept { return impl_->connections.size(); }

bool Server::serving() const noexcept { return impl_->serving.load(); }

SessionSet& Server::sessions() noexcept { return impl_->sessions; }

const ServerOptions& Server::options() const noexcept { return impl_->options; }

Task<Result<void>> Server::Serve(CancelToken token) {
  std::shared_ptr<Server> self = shared_from_this();
  auto impl = self->impl_;
  if (impl->closed.load()) co_return Result<void>{};
  impl->serving.store(true);

  for (;;) {
    if (impl->closed.load()) break;
    if (token.cancelled()) break;
    ListAwaiter awaiter(&impl->stop_waiters, impl->loop);
    auto hook = HookCancel(&impl->stop_waiters, awaiter.node(), token);
    auto waited = co_await awaiter;
    hook.Reset();
    detail::DropNode(impl->stop_waiters, awaiter.node());
    if (!waited) break;
  }
  impl->serving.store(false);
  co_return Result<void>{};
}

Task<Result<StopReport>> Server::Shutdown(std::chrono::milliseconds grace, CancelToken token) {
  std::shared_ptr<Server> self = shared_from_this();
  auto impl = self->impl_;
  if (impl->closed.load()) co_return Error(UV_EBADF);

  StopReport report;
  report.sessions = impl->sessions.size();
  impl->closed.store(true);
  impl->serving.store(false);
  impl->sessions.StopAccepting();
  impl->StopListening();
  if (!impl->stop_waiters.empty()) WakeAll(impl->stop_waiters, 0);

  if (report.sessions > 0) {
    impl->sessions.ShutdownAll();
    Deadline deadline(impl->loop, grace, token);
    const auto drained = co_await impl->sessions.WaitEmpty(deadline.Token());
    if (!drained) {
      report.forced = impl->sessions.size();
      auto remaining = impl->sessions.Snapshot();
      impl->sessions.CloseAll();
      co_await SessionSet::WaitAllClosed(std::move(remaining));
      if (!deadline.expired()) co_return Error(token.valid() ? UV_ECANCELED : drained.error());
    }
  }
  impl->ShutdownConnections();
  co_return report;
}

void Server::Close() noexcept {
  if (!impl_) return;
  // impl_ (not shared_from_this()): ~Server() lands here too, where the
  // Server's own strong count is already zero.
  std::shared_ptr<ServerImpl> impl = impl_;
  if (impl->closed.load()) return;
  if (!impl->gate || !impl->gate->Alive()) {
    impl->StopListening();  // loop gone: just stop accepting
    return;
  }
  if (impl->gate->IsLoopThread()) {
    impl->CloseOnLoop();
    return;
  }
  Hop(impl->gate, [impl]() { impl->CloseOnLoop(); });
}

}  // namespace quic
}  // namespace uvpp

#endif  // UVPP_HAS_QUIC