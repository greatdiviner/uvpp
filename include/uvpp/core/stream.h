// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/coro_io.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/buffer.h>
#include <uvpp/core/export.h>
#include <uvpp/core/go.h>
#include <uvpp/transport/pipe.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {

/// A byte stream you can read, write and shut down - the transport half of the
/// "write the protocol once" story.
///
/// `Tcp` and `Pipe` both talk to a `uv_stream_t`, but their C++ classes are
/// separate types with separate read/write plumbing, so anything above them
/// (framing, HTTP, a proxy, a test double) would have to be a template or be
/// written twice. This interface is that missing seam: protocol code takes a
/// `Stream&` and does not know whether the bytes travel over TCP or a Unix
/// domain socket - and a `MockStream` can take its place in a unit test without a
/// kernel in sight.
///
/// Semantics, chosen to match the rest of the library rather than to hide it:
///
///  * `Read()` returns **one chunk**, whatever the transport delivered. It is not
///    "read to EOF": that would buffer an unbounded amount of data, and back
///    pressure has to stay in the caller's hands. `UV_EOF` is the error code for
///    "the peer finished", exactly like Go's `io.EOF`.
///  * `Write()` takes the **whole buffer** (looping over partial writes) so
///    callers never have to re-implement that loop.
///  * `WriteV()` coalesces segments into **one** `uv_write`, so a header and a
///    body cost one request and one `writev()`, not two.
///  * `WriteShared()` is the zero-copy variant: libuv never copies, it keeps your
///    pointer, so the bytes are owned by a `shared_ptr<ByteBuffer>` that the request
///    holds until the last byte is out. Cancellation and handle teardown then
///    cannot free memory libuv is still writing.
///  * Back pressure is explicit but on by default: a write waits while more than
///    `WriteHighWatermark()` bytes sit in libuv's queue, and `Drain()` is that
///    wait as an awaitable. A peer that stops reading stops the writer instead of
///    growing the queue forever (Go gets this from a blocking socket write; a
///    `uv_write` queue needs the watermark to say the same thing).
///  * Every operation takes an optional `CancelToken`; without one it observes
///    the frame's own token, so `JoinHandle::Cancel()` still works.
///  * The object is loop-affine: create, use and close it on its loop thread
///    (`Close()` is the usual exception and is safe from any thread).
///
///     Task<Result<void>> Serve(Stream& stream) {
///       UVPP_DEFER(stream.Close());
///       for (;;) {
///         auto line = co_await stream.ReadUntil("\n");
///         if (!line) {
///           if (IsError(line, UV_EOF)) co_return Result<void>{};   // peer left
///           co_return Error(line.error());
///         }
///         UVPP_TRY_VOID(co_await stream.Write(*line));
///       }
///     }
class UVPP_API Stream {
 public:
  /// Read-until-delimiter ceiling: a peer that never sends the delimiter must not
  /// be able to grow the buffer without bound.
  static constexpr std::size_t kDefaultLimit = 64 * 1024;

  virtual ~Stream() = default;

  Stream(const Stream&) = delete;
  Stream& operator=(const Stream&) = delete;

  virtual Loop* loop() const noexcept = 0;
  /// The underlying file descriptor, or -1 when the transport has none yet (a
  /// handle that is not open, or one that is not a socket/pipe). Exposed so a
  /// caller can use a socket option or a syscall the generic `Write`/`WriteV`
  /// surface does not cover -- `MSG_ZEROCOPY`, `TCP_CORK`, `SO_ZEROCOPY`.
  virtual int NativeFd() const noexcept { return -1; }

  /// Sends |length| bytes of |in_fd| starting at |offset|. The base
  /// implementation reads and writes (correct for TLS, pipes, and any platform
  /// without a zero-copy path); `TcpStream` overrides it with `sendfile(2)`.
  /// Either way the caller sees the same thing: bytes out of the socket, or an
  /// error.
  virtual Task<Result<std::size_t>> SendFile(int in_fd, std::int64_t offset,
                                             std::size_t length, CancelToken token = {});
  /// True while the underlying handle is open (false once a close completed).
  virtual bool IsOpen() const noexcept = 0;
  /// Human-readable addresses for logs: "127.0.0.1:52731", a pipe name, ...
  virtual std::string LocalName() const = 0;
  virtual std::string PeerName() const = 0;

  /// Canonical 3.23 spelling; `LocalName()` / `PeerName()` stay as the 3.x
  /// names, so this is an addition rather than a rename.
  std::string local_name() const { return LocalName(); }
  std::string peer_name() const { return PeerName(); }

  /// The local / peer **address**, when the transport has one.
  ///
  /// Empty for a transport that has a name instead of an address (a pipe) and
  /// before a connection is up, so protocol code can ask unconditionally - the
  /// same answer `StreamServer::local_endpoint()` and `DatagramServer` give one
  /// layer up. Returned by value: `Endpoint` is a small value type, and a
  /// reference into a handle that can close under you is a trap.
  virtual Endpoint local_endpoint() const { return Endpoint{}; }
  virtual Endpoint peer_endpoint() const { return Endpoint{}; }

  /// One chunk. Serves bytes buffered by ReadExactly/ReadAtMost/ReadUntil before
  /// reading the transport. `UV_EOF` when the peer closed its side.
  Task<Result<std::string>> Read(CancelToken token = {});

  /// One chunk appended to |dst|; returns how many bytes were appended.
  ///
  /// The same contract as `Read()`, but the bytes land in the caller's buffer
  /// instead of an owned string: on a transport with a read slot (TCP, pipe) the
  /// read callback appends libuv's buffer straight into |dst|, so a chunk costs
  /// one copy instead of a malloc plus two. That is worth ~0.6 us per 4 KiB
  /// message, which is a fifth of the gap to uWebSockets on a WebSocket echo.
  ///
  /// `dst` must outlive the call and must not be a buffer the stream itself
  /// owns. `UV_EOF` when the peer closed; |dst| is untouched in that case.
  virtual Task<Result<std::size_t>> ReadInto(std::string& dst, CancelToken token = {});

  /// One chunk handed over as a view, with no copy at all.
  ///
  /// The view is valid until this stream reads again - the next read call, or
  /// an arriving chunk - so it must be consumed before the caller suspends.
  /// That makes a transport-to-transport hand-over free: the TLS record layer
  /// takes the ciphertext straight out of libuv's buffer, a frame parser reads
  /// the plaintext in place.
  ///
  /// The returned span is empty only when the peer sent nothing at all. A
  /// transport that cannot lend its buffer answers with a copy into a per-stream
  /// scratch buffer, so callers never need to check for support.
  virtual Task<Result<std::string_view>> ReadBorrowed(CancelToken token = {});

  /// Writes |parts| in order as one write. Returns the total number of bytes.
  ///
  /// Segments are coalesced into a pooled buffer (one copy, one `uv_write`, one
  /// `writev()` syscall): the win is that N buffers cost 1 request instead of N,
  /// which is what header + body, or a batch of framed messages, actually need.
  virtual Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                           CancelToken token = {}) = 0;

  /// Zero-copy write of |owner| (or the |slice| of it). The buffer is kept alive
  /// by the in-flight request, so it is safe to drop every other reference right
  /// after the call - and a cancelled or abandoned write still leaves libuv
  /// writing into live memory.
  ///
  ///     auto buffer = pool->Acquire(64 * 1024);
  ///     buffer->Append(payload);
  ///     co_await stream->WriteShared(buffer);
  /// Best-effort **synchronous** write, the transport's `uv_try_write`.
  ///
  /// Returns the number of bytes the kernel accepted (which may be fewer than
  /// `data.size()`), or a negative libuv code. `UV_EAGAIN` means "the socket is
  /// full: use WriteV()", `UV_ENOSYS` means this transport has no sync path.
  /// Nothing is queued and nothing is retained: on a short write the caller owns
  /// the remainder. TLS uses this so that a record produced by `SSL_write()` can
  /// reach the socket without a trip through the event loop, which is what made
  /// encrypted throughput ~40% lower than plaintext in the frame benchmark.
  virtual int TryWrite(std::string_view data) {
    (void)data;
    return UV_ENOSYS;
  }

  /// Synchronous best-effort append of small framing parts into the transport's
  /// batch buffer: no request object, no pooled buffer, and no coroutine frame.
  /// Returns the bytes accepted, or a negative libuv code.
  ///
  /// `UV_ENOSYS` means this transport has no batch; `UV_EAGAIN` means the batch
  /// is (or would grow past) its ceiling and the caller must use `WriteV()`,
  /// which does suspend and handles backpressure. A WebSocket frame is two tiny
  /// parts, so the whole frame path avoids three coroutine frames this way.
  virtual int TryAppendParts(std::span<const std::string_view> parts) {
    (void)parts;
    return UV_ENOSYS;
  }

  /// Synchronous "put whatever `TryAppendParts` buffered on the wire now".
  ///
  /// Why this exists: a WebSocket echo appends every reply of one read event into
  /// the batch buffer and then parks on the socket again. Whatever the transport
  /// defers - a `uv_check` turn for plaintext, a zero-delay timer for TLS - costs
  /// a handle start/stop and a loop phase per read event, and uWS pays neither
  /// because it corks around the whole `on_data` callback. Flushing right before
  /// the await is the equivalent of that uncork, without a loop phase.
  ///
  /// Returns false when bytes are still buffered (socket full); the deferred
  /// flush stays armed, so this is purely an optimisation, never a correctness
  /// requirement.
  virtual bool FlushBatchNow() { return true; }

  virtual Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                std::string_view slice = {},
                                                CancelToken token = {}) = 0;

  /// The whole buffer or an error; returns how many bytes went out.
  ///
  /// Convenience on top of `WriteV()` - one segment - so every transport inherits
  /// the same "loop over partial writes" behaviour without re-implementing it.
  Task<Result<std::size_t>> Write(std::string_view data, CancelToken token = {}) {
    const std::string_view parts[1] = {data};
    auto awaited = co_await WriteV(std::span<const std::string_view>(parts, 1), std::move(token));
    co_return awaited;
  }

  /// Zero-copy write of a chained buffer view: each segment is handed to
  /// `WriteShared()` in order while the chain keeps every owning buffer alive.
  Task<Result<std::size_t>> WriteChain(const BufferChain& chain, CancelToken token = {}) {
    std::size_t total = 0;
    for (const auto& segment : chain.Segments()) {
      const auto view = segment.View();
      if (view.empty()) {
        continue;
      }
      auto written = co_await WriteShared(segment.buffer, view, token);
      if (!written) {
        co_return Error(written.error());
      }
      total += *written;
    }
    co_return total;
  }

  /// Bytes queued by `uv_write` that the kernel has not accepted yet. Growing
  /// without bound is the "peer is not reading" signal; the watermark acts on it.
  virtual std::size_t WriteQueueSize() const noexcept { return 0; }

  /// Waits until at most |low| bytes are still queued. Event driven on the real
  /// transports (woken by write completions); the default implementation yields to
  /// the loop, which is fine for a transport whose queue is always empty.
  virtual Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {});

  /// Bytes allowed in the write queue before a write waits (default 1 MiB).
  /// `0` disables the watermark - only do that if the producer is trusted to
  /// bound itself. The wait resumes at a quarter of the watermark.
  void SetWriteHighWatermark(std::size_t bytes) noexcept { write_high_watermark_ = bytes; }
  std::size_t WriteHighWatermark() const noexcept { return write_high_watermark_; }

  /// The pool coalesced writes copy into (null = `ByteBufferPool::Default()`). Give
  /// each loop its own pool to keep that mutex off every write.
  virtual void SetWritePool(std::shared_ptr<ByteBufferPool> pool) { (void)pool; }

  /// Half close: sends FIN, the peer sees `UV_EOF`, we can still read.
  virtual Task<Result<void>> Shutdown(CancelToken token = {}) = 0;
  /// Waits until a requested close actually completed (the `uv_close` callback
  /// ran), yielding to the loop meanwhile instead of blocking it.
  virtual Task<Result<void>> WaitClosed(CancelToken token = {}) = 0;
  /// Idempotent, safe from any thread; pending operations fail.
  virtual void Close() noexcept = 0;

  // --- framing helpers, written once on top of Read() ------------------------

  /// Exactly |bytes| bytes, or an error (`UV_EOF` if the peer closed first).
  /// Bytes read past the boundary are kept for the next call, never dropped.
  Task<Result<std::string>> ReadExactly(std::size_t bytes, CancelToken token = {});

  /// One chunk of at most |max_bytes| bytes; surplus from the transport chunk is
  /// kept in the internal pending buffer for the next read.  `max_bytes == 0`
  /// returns an empty string immediately (no I/O).  `UV_EOF` when closed.
  Task<Result<std::string>> ReadAtMost(std::size_t max_bytes, CancelToken token = {});

  /// Up to and including |delimiter|. `UV_EMSGSIZE` once |limit| bytes arrived
  /// without one (the buffer is kept, so the caller may retry with a bigger
  /// limit or treat it as a protocol error).
  ///
  /// On `UV_EOF` with a partially received tail, the tail is returned as a
  /// success and the *next* call reports `UV_EOF` - a trailing unterminated line
  /// is still data, and losing it would truncate the last message.
  Task<Result<std::string>> ReadUntil(std::string_view delimiter, std::size_t limit = kDefaultLimit,
                                      CancelToken token = {});

  static constexpr std::size_t kDefaultWriteHighWatermark = 1024 * 1024;

 protected:
  Stream() = default;

  /// Transport-level single chunk read; derived classes implement this.  Public
  /// callers use Read(), which first drains `pending_` so framing helpers and
  /// Read() compose without losing surplus bytes.
  virtual Task<Result<std::string>> ReadChunk(CancelToken token = {}) = 0;

  /// Applies the watermark. Transports call this at the top of `WriteV()` /
  /// `WriteShared()`: it returns immediately unless the queue is over the
  /// watermark, and otherwise awaits `Drain()` down to a quarter of it.
  Task<Result<void>> AwaitWritable(CancelToken token);

  /// Bytes already read from the transport but not yet handed to the caller.
  std::string pending_;
  /// Copy target for `ReadBorrowed()` on a transport that cannot lend its read
  /// buffer. Kept per stream so a borrowed read never allocates.
  std::string borrow_scratch_;
  std::size_t write_high_watermark_ = kDefaultWriteHighWatermark;
};

/// The tuning knobs every listening socket has, wherever the transport comes from.
///
/// It exists so that `TcpListener::Listen`, `PipeListener::Listen` and
/// `KcpListener::Listen` take the same tail: `(loop, target, own-options,
/// ListenOptions)`. A bare `int backlog` at the end of one of them and not the
/// other is exactly the kind of drift that makes a library feel arbitrary.
struct ListenOptions {
  /// Also caps the accept queue: beyond it a new connection is closed at once
  /// instead of being queued (a full queue must push back).
  ///
  /// 1024 rather than 128: at 128 a burst of connects overflows the kernel SYN
  /// queue and 1 s retransmit turns into a hard ceiling of a few hundred
  /// connections per second - measured 216/s against 3600/s for the same
  /// workload on nginx (R-13).
  int backlog = 1024;

  /// Accepted connections get `TCP_NODELAY`. See `Tcp::SetAcceptNoDelay`.
  bool tcp_no_delay = true;

  /// Bind with `UV_TCP_REUSEPORT` so several loops (or processes) may listen on
  /// the same address:port and let the **kernel** distribute connections - the
  /// shape `LoopPool` is meant to be used with: one listener per worker, no
  /// user-space dispatcher, nothing ever crossing a loop boundary.
  ///
  /// POSIX only (libuv 1.49+). On Windows the bind is rejected; a caller that
  /// must run there should fall back to a single accepting loop. See
  /// `Tcp::Bind(local, flags)` for the Linux detail: a socket *without* the flag
  /// can still bind, and only `listen()` refuses to join the group.
  bool reuse_port = false;
};

/// The accepting half: "give me the next connection, whatever the transport is".
class UVPP_API Listener {
 public:
  virtual ~Listener() = default;

  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;

  virtual Loop* loop() const noexcept = 0;
  virtual bool IsOpen() const noexcept = 0;
  /// Blocks (as a coroutine) until a connection arrives. `UV_EOF` once the
  /// listener was closed - the accept loop can then simply end.
  virtual Task<Result<std::shared_ptr<Stream>>> Accept(CancelToken token = {}) = 0;
  virtual void Close() noexcept = 0;

  /// Address / name this listener is bound to.
  ///
  /// The same pair every endpoint layer reports (`StreamServer`,
  /// `http::Server`, `DatagramServer`), available on the transport object so a
  /// caller that holds a bare `Listener` does not have to downcast to name its
  /// own port. One of the two is empty by construction: a socket has an address,
  /// a pipe has a name.
  virtual Endpoint local_endpoint() const { return Endpoint{}; }
  virtual std::string local_name() const { return {}; }

 protected:
  Listener() = default;
};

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

// --- pipes --------------------------------------------------------------------

/// `Pipe` seen as a `Stream`: a Unix domain socket or a Windows named pipe.
class UVPP_API PipeStream final : public Stream {
 public:
  static std::shared_ptr<PipeStream> Create(std::shared_ptr<Pipe> pipe);

  Pipe* handle() const noexcept { return pipe_.get(); }

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;
  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override;
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

 private:
  explicit PipeStream(std::shared_ptr<Pipe> pipe) noexcept;

  std::shared_ptr<Pipe> pipe_;
};

/// A listening pipe seen as a `Listener`.
///
/// `Pipe` only has the callback form of `Listen()`, so the queue is a `Channel`
/// here: the callback sends, `Accept()` receives, and a full queue closes the
/// connection instead of growing. Closing the listener closes the channel, which
/// fails every parked `Accept()` with `UV_EOF`.
class UVPP_API PipeListener final : public Listener {
 public:
  /// Creates, binds and starts listening on |loop|. A Unix socket file that
  /// already exists makes `Bind()` fail with `UV_EADDRINUSE`; pass a fresh name
  /// (or unlink it).
  static Result<std::shared_ptr<PipeListener>> Listen(Loop* loop, const std::string& name,
                                                      ListenOptions options = {});
  /// Same, on `Loop::Current()`; `UV_EBADF` when called off a loop thread.
  static Result<std::shared_ptr<PipeListener>> Listen(const std::string& name, int backlog = 128);

  Pipe* handle() const noexcept { return server_.get(); }

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  Task<Result<std::shared_ptr<Stream>>> Accept(CancelToken token = {}) override;
  void Close() noexcept override;
  std::string local_name() const override;

 private:
  PipeListener(std::shared_ptr<Pipe> server, int backlog);

  std::shared_ptr<Pipe> server_;
  std::shared_ptr<Channel<std::shared_ptr<Pipe>>> queue_;
};

// --- polymorphic I/O ----------------------------------------------------------
//
// `ReadFrom`/`WriteTo` in `coro_io.h` are templates over the concrete transport
// (they need `ReadStart`/`ReadStop`). Code that holds a `std::shared_ptr<Stream>` -
// what `Listener::Accept()` returns, what a session map or a filter chain stores -
// uses these overloads instead: `Read()`/`WriteV()` are already coroutines, so the
// spelling stays identical and the polymorphism is free.

inline Task<Result<std::string>> ReadFrom(Stream* stream) { return stream->Read(); }

inline Task<Result<std::string>> ReadFrom(Stream* stream, CancelToken token) {
  return stream->Read(std::move(token));
}

inline Task<Result<void>> WriteTo(Stream* stream, std::string_view payload) {
  const std::string_view parts[] = {payload};
  auto written = co_await stream->WriteV(parts);
  if (!written) {
    co_return Error(written.error());
  }
  co_return Result<void>{};
}

inline Task<Result<void>> WriteTo(Stream* stream, std::string_view payload, CancelToken token) {
  const std::string_view parts[] = {payload};
  auto written = co_await stream->WriteV(parts, std::move(token));
  if (!written) {
    co_return Error(written.error());
  }
  co_return Result<void>{};
}

}  // namespace uvpp
