// uvpp - transport: TCP Stream/Listener adapters and connect/accept awaiters.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/coro_io.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/tcp.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {

// --- connect ------------------------------------------------------------------

/// `co_await ConnectTo(tcp, Endpoint::FromString("127.0.0.1:80"))`.
///
/// The first argument stays explicit (the Tcp owns the socket; the awaiter only
/// borrows it). Loop and cancellation token are injected by the promise.
class UVPP_API TcpConnectAwaiter {
 public:
  TcpConnectAwaiter(Tcp* tcp, Endpoint remote) noexcept;
  TcpConnectAwaiter(Tcp* tcp, Endpoint remote, CancelToken token) noexcept;
  ~TcpConnectAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() const noexcept { return tcp_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<void> await_resume() const noexcept;

 private:
  Tcp* tcp_ = nullptr;
  Loop* loop_ = nullptr;
  Endpoint remote_;
  CancelToken token_;
  std::shared_ptr<detail::StatusSlot> slot_;
  detail::HookRegistration hook_;
};

inline TcpConnectAwaiter ConnectTo(Tcp* tcp, Endpoint remote) noexcept {
  return TcpConnectAwaiter(tcp, std::move(remote));
}

/// Same, with an explicit token: needed when one operation has to obey two sources
/// of cancellation (the caller's and a per-attempt deadline), which is what a
/// Happy Eyeballs race does. The promise only injects its own token when the
/// awaiter has none, so the explicit one wins.
inline TcpConnectAwaiter ConnectTo(Tcp* tcp, Endpoint remote, CancelToken token) noexcept {
  // A prvalue return: the awaiter is deliberately not copyable or movable.
  return TcpConnectAwaiter(tcp, std::move(remote), std::move(token));
}

// --- accept -------------------------------------------------------------------

/// `co_await Accept(server)` - the next connection of a Listen(backlog) server.
///
///     for (;;) {
///       auto accepted = co_await Accept(server.get());
///       if (!accepted) break;                 // UV_ECANCELED / UV_EOF
///       UVPP_GO(loop, Serve((*accepted).get()));
///     }
class UVPP_API AcceptAwaiter {
 public:
  explicit AcceptAwaiter(Tcp* server) noexcept : server_(server) {}
  ~AcceptAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept {
    if (!token_.valid()) {
      token_ = std::move(token);
    }
  }

  bool await_ready() const noexcept { return server_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::shared_ptr<Tcp>> await_resume() noexcept;

 private:
  Tcp* server_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::AcceptSlot> slot_;
  detail::HookRegistration hook_;
};

inline AcceptAwaiter Accept(Tcp* server) noexcept { return AcceptAwaiter(server); }

// --- TCP ----------------------------------------------------------------------

/// `Tcp` seen as a `Stream`.
class Check;

class UVPP_API TcpStream final : public Stream {
 public:
  static std::shared_ptr<TcpStream> Create(std::shared_ptr<Tcp> tcp);

  /// Wraps a connected descriptor into a stream on |loop|. This is the second
  /// half of moving a connection between loops: the accepting loop `dup()`s the
  /// descriptor, posts the duplicate here, and this adopts it (`uv_tcp_open`,
  /// `TCP_NODELAY` on). On failure the descriptor stays unowned - close it.
  static std::shared_ptr<TcpStream> Adopt(Loop* loop, int fd, int* error = nullptr);

  /// The wrapped handle, for socket options and the raw-descriptor escape hatch.
  Tcp* handle() const noexcept { return tcp_.get(); }

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  int NativeFd() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;
  Endpoint local_endpoint() const override;
  Endpoint peer_endpoint() const override;

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  /// Reads straight into |dst| through the read slot's sink: libuv's buffer is
  /// appended to the caller's, with no intermediate `std::string`.
  Task<Result<std::size_t>> ReadInto(std::string& dst, CancelToken token = {}) override;
  /// Borrows libuv's read buffer directly: no copy, valid until the next read.
  Task<Result<std::string_view>> ReadBorrowed(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;

  /// Straight to `uv_try_write`: no request object, no copy, no event-loop trip.
  int TryWrite(std::string_view data) override;
  int TryAppendParts(std::span<const std::string_view> parts) override;
  bool FlushBatchNow() override;

  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;
  /// Sends |length| bytes from |in_fd| starting at |offset| with the kernel's
  /// zero-copy path: `sendfile(2)` on Linux, which hands page-cache bytes to the
  /// socket without ever mapping them into this process. EAGAIN parks the
  /// coroutine on a poll handle and resumes when the socket is writable again.
  ///
  /// Use this **instead of** `Fs::SendFile` for socket output: `uv_fs_sendfile`
  /// runs on libuv's thread pool, and the cross-thread hop costs more than the
  /// copy it saves at every size we measured (1 KB: 82k vs 136k QPS; 64 KB:
  /// 5.2 vs 19.4 GB/s). Returns UV_ENOSYS where the platform has no equivalent.
  Task<Result<std::size_t>> SendFile(int in_fd, std::int64_t offset, std::size_t length,
                                     CancelToken token = {}) override;
  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override;
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;
  ~TcpStream() override;

 private:
  explicit TcpStream(std::shared_ptr<Tcp> tcp) noexcept;

  /// The plain `writev`-first path, with no holding back. `WriteV` is the corked
  /// facade, and it calls this one when the buffer crosses the eager threshold,
  /// when the caller wrote something too large to copy, and from every flush.
  Task<Result<std::size_t>> WriteVUncorked(std::span<const std::string_view> parts,
                                           CancelToken token);

  /// Hands as much of `out_buf_` to the kernel as `uv_try_write` will take.
  /// Returns true once the buffer is empty; false means "socket full, retry
  /// later". Best effort: it never suspends, so it is safe from `Close`.
  bool FlushBuffered();
  /// Drains `out_buf_` through the real write path, which does suspend.
  Task<Result<void>> FlushBufferedAsync(CancelToken token);
  void ScheduleFlush();
  void OnFlushCheck();

  /// Above this size the buffer goes out at once instead of waiting for the
  /// next read: a large response must not sit in a holding buffer that nobody
  /// is going to drain.
  static constexpr std::size_t kEagerFlushBytes = 64 * 1024;

  std::shared_ptr<Tcp> tcp_;
  /// Bytes accepted by `WriteV` and not yet handed to the kernel. Batching the
  /// replies of one pipelined read burst into a single `writev` is worth ~2 us
  /// of system time per message on a WebSocket echo (1.00 -> ~0.15 write(2)
  /// calls per message), the same win `TlsStream` gets from its record cork.
  std::string out_buf_;
  std::shared_ptr<Check> flush_check_;
  bool flush_armed_ = false;
};

/// A listening socket seen as a `Listener`.
///
///     auto listener = TcpListener::Listen(Endpoint::AnyIpv4(8080));
///     for (;;) {
///       auto accepted = co_await (*listener)->Accept();
///       if (!accepted) break;                       // closed
///       UVPP_GO(loop, Serve(**accepted, token));    // Stream& - transport agnostic
///     }
class UVPP_API TcpListener final : public Listener {
 public:
  /// Creates, binds and starts queueing accepts on |loop|.
  ///
  /// Explicit `loop` is the canonical form - same parameter order as
  /// `KcpListener::Listen` and `http::Server::Listen` - and it is the only form
  /// that works from a thread that is not the loop thread.
  static Result<std::shared_ptr<TcpListener>> Listen(Loop* loop, const Endpoint& local,
                                                     ListenOptions options = {});
  /// Same, on `Loop::Current()`; `UV_EBADF` when called off a loop thread.
  static Result<std::shared_ptr<TcpListener>> Listen(const Endpoint& local, int backlog = 1024);
  /// Wraps a `Tcp` that is already bound and listening in queue mode.
  static std::shared_ptr<TcpListener> Create(std::shared_ptr<Tcp> server);

  Tcp* handle() const noexcept { return server_.get(); }

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  Task<Result<std::shared_ptr<Stream>>> Accept(CancelToken token = {}) override;
  void Close() noexcept override;
  Endpoint local_endpoint() const override;

 private:
  explicit TcpListener(std::shared_ptr<Tcp> server) noexcept;

  std::shared_ptr<Tcp> server_;
};


}  // namespace uvpp
