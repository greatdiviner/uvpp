// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/detail/stream_state.h>

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include <uvpp/core/buffer.h>
#include <uvpp/transport/detail/accept_slot.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/handle.h>
#include <uvpp/platform/socket_options.h>

namespace uvpp {

/// uv_tcp_t wrapped for both roles.
///
/// Server
/// ------
///     int rc = 0;
///     auto server = Tcp::Create(loop, &rc);
///     rc = server->Bind(Endpoint::AnyIpv4(8080));
///     rc = server->Listen(128, [](int status, std::shared_ptr<Tcp> conn) {
///       if (status < 0) { /* accept failed */ return; }
///       conn->ReadStart([](int status, std::string_view data) { ... });
///     });
///
/// Client
/// ------
///     auto client = Tcp::Create(loop, &rc);
///     rc = client->Connect(Endpoint::Parse("127.0.0.1:8080"), [](int status) { ... });
///     client->Write("hello", [](int status) { ... });
///
/// Both roles then use ReadStart()/Write()/Shutdown().
///
/// Threading: everything except Close() must run on the loop thread. The read
/// buffer handed to the read callback is only valid for the duration of that
/// callback - copy it if you need to keep it.
class UVPP_API Tcp : public Handle {
 public:
  /// Called once per accepted connection, on the loop thread. |status| < 0 means
  /// the accept itself failed (|connection| is then null).
  using ConnectionCallback = std::function<void(int status, std::shared_ptr<Tcp> connection)>;
  /// |status| == 0: |data| holds the bytes that arrived (valid only during this
  /// call). UV_EOF: the peer closed its side. Other negative values: error.
  using ReadCallback = std::function<void(int status, std::string_view data)>;
  using WriteCallback = std::function<void(int status)>;
  using ConnectCallback = std::function<void(int status)>;

  /// Returns null and writes the negative libuv code to |error| on failure.
  static std::shared_ptr<Tcp> Create(Loop* loop, int* error = nullptr);

  // --- server ---------------------------------------------------------------

  /// Binds to |local|; port 0 asks the OS for an ephemeral port (see Local()).
  int Bind(const Endpoint& local);

  /// Same, with libuv bind flags:
  ///
  ///  * `UV_TCP_IPV6ONLY` - an IPv6 socket that does not also grab the v4 address.
  ///  * `UV_TCP_REUSEPORT` (libuv 1.49+, POSIX) - several sockets may bind the
  ///    same address:port and the **kernel** spreads incoming connections across
  ///    them. This is what lets N loops (or N processes) accept on one port with
  ///    no user-space dispatcher: pair it with `uvpp::LoopPool`, one listener per
  ///    worker. Windows has no SO_REUSEPORT: libuv rejects the bind there, while
  ///    Linux accepts the bind and only refuses the **listen** when a socket
  ///    without the flag tries to join the group - so check both returns and fall
  ///    back to a single accepting loop when either says no.
  int Bind(const Endpoint& local, unsigned flags);
  /// Starts accepting. uv_listen() only becomes effective after Bind().
  int Listen(int backlog, ConnectionCallback on_connection);

  /// Starts accepting in *queue* mode: no callback, connections wait for
  /// Accept()/TryAccept() instead (the whole point of the coroutine layer).
  ///
  /// Up to |backlog| connections are queued; beyond that a new connection is
  /// closed immediately - a full accept queue must push back, not grow without
  /// bound.
  int Listen(int backlog);

  /// Pops the oldest queued connection. False when the queue is empty.
  bool TryAccept(std::shared_ptr<Tcp>* out);

  /// Parks |slot| until a connection arrives, or hands it a queued one.
  /// The delivery is always posted to the loop, never run inside the call, so an
  /// awaiter may call this from await_suspend(). |slot| must be non-null.
  int Accept(const std::shared_ptr<detail::AcceptSlot>& slot);

  /// Removes |slot| from the parked list (cancellation). No-op when it is not
  /// parked - slot delivery already won the race in that case.
  void DropAccept(const std::shared_ptr<detail::AcceptSlot>& slot);

  /// Connections waiting in the queue plus parked Accept() calls.
  std::size_t PendingAccepts() const;

  // --- client ---------------------------------------------------------------

  /// Starts a non-blocking connect; |done| runs on the loop thread.
  int Connect(const Endpoint& remote, ConnectCallback done);

  /// Adopts an already-connected descriptor (or a listening one): this handle
  /// owns it from the moment `uv_tcp_open()` succeeds, and the loop that will
  /// run it must be the one calling this. `TCP_NODELAY` is turned on, which is
  /// what the accept path does for every incoming connection.
  ///
  /// This is the primitive behind moving a connection between loops (the
  /// accept-on-one-loop + round-robin shape): `dup()` in the accepting loop,
  /// close the original, then adopt the duplicate on the target loop. On failure
  /// the descriptor is **not** owned by anybody - the caller closes it.
  int Adopt(int fd);

  // --- both -----------------------------------------------------------------

  int ReadStart(ReadCallback on_read);
  void ReadStop();

  /// The stream-owned read slot. `ReadFrom()` uses it so a chunk does not
  /// allocate a slot and a heap-backed callback; null when the handle is gone.
  /// Not part of the transport contract: a transport without it simply keeps the
  /// allocating path.
  detail::ReadSlot* ReadSlotPtr() noexcept;

  /// Copies |data| and queues it; |done| runs after the whole buffer was written.
  int Write(std::string_view data, WriteCallback done = {});
  /// Same, but all segments go out as one write (one request, one writev()).
  int WriteV(std::span<const std::string_view> parts, WriteCallback done = {});
  /// Zero copy: |owner| is kept alive by the request until libuv finished, so a
  /// cancelled or abandoned write never frees memory libuv still points at.
  /// |slice| must be a view into |owner| (empty = the whole buffer).
  int WriteShared(std::shared_ptr<const ByteBuffer> owner, std::string_view slice = {},
                  WriteCallback done = {});
  /// Pool the coalescing writes copy into (null = the process-wide default).
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool);
  /// Writes what the socket accepts right now. Returns the number of bytes
  /// written (> 0), 0, or UV_EAGAIN when the kernel buffer is full.
  int TryWrite(std::string_view data);

  /// Zero-copy, zero-allocation write: one `uv_try_write` over the segments.
  /// Returns the bytes the kernel took, or a negative code (UV_EAGAIN when the
  /// socket has no room at all). Nothing is queued, so the buffers only have to
  /// live for the duration of the call.
  int TryWriteV(std::span<const std::string_view> parts);
  /// Half-closes the sending side (sends FIN). |done| runs when libuv finished.
  int Shutdown(WriteCallback done = {});

  int SetNoDelay(bool enable);

  /// Accepted connections get `TCP_NODELAY` (default on). Nagle plus the peer's
  /// delayed ACK costs a full 40 ms on every small response that is written as
  /// head then body - which is most HTTP responses. Servers that want Nagle
  /// back for bulk traffic can turn it off here; the listener must be created
  /// before the first accept.
  int SetAcceptNoDelay(bool enable);
  /// |delay_seconds| == 0 keeps the OS default.
  int SetKeepAlive(bool enable, unsigned delay_seconds = 0);

  /// Kernel socket buffer (SO_SNDBUF / SO_RCVBUF), *not* the uvpp read buffer.
  /// |bytes| == 0 asks the OS to go back to its default. The OS may round the
  /// value up (Linux/Windows both account for their own overhead), so read it
  /// back through uv_send_buffer_size()/uv_recv_buffer_size() when it matters.
  int SetKernelSendBufferSize(std::size_t bytes);
  int SetKernelRecvBufferSize(std::size_t bytes);

  /// Bytes that libuv queued but the kernel has not accepted yet
  /// (uv_stream_get_write_queue_size). A number that keeps growing is the
  /// backpressure signal - apply your own limit with Write().
  std::size_t WriteQueueSize() const;

  /// The raw socket, for setsockopt()/ioctl()/kqueue()-style calls.
  /// Returns 0 and stores it, or a negative code when the handle is gone/closing.
  int NativeSocket(uv_os_sock_t* socket) const noexcept;

  /// Applies |options| to the underlying socket (see uvpp/platform/socket_options.h).
  ///
  /// Needs the socket to exist, i.e. after Bind()/Connect(); before that the
  /// handle has no descriptor and this returns UV_EBADF. Options set on a
  /// *listening* socket are inherited by the connections it accepts, which is the
  /// cheap way to configure a whole server (`no_delay`, keep-alive tuning,
  /// buffers) instead of doing it per connection. Bind-time options
  /// (`reuse_address`/`reuse_port`/`ipv6_only`) belong to `Bind(ep, flags)`.
  ///
  /// Returns 0 when every requested option was applied; otherwise the first
  /// failure, with |report| carrying the per-option detail.
  int SetOptions(const SocketOptions& options, SocketOptionsReport* report = nullptr);

  Endpoint Local() const;
  Endpoint Remote() const;

  /// Size of the per-connection read buffer (default 16 KiB). Applies to future
  /// ReadStart() calls; must stay >= 1 KiB.
  void SetReadBufferSize(std::size_t bytes);

 private:
  Tcp(Loop* loop, int* error) noexcept;

  uv_tcp_t* raw_tcp() noexcept;
  static uv_stream_t* RawStream(uv_tcp_t* tcp);

  static void OnConnection(uv_stream_t* server, int status);
};

}  // namespace uvpp
