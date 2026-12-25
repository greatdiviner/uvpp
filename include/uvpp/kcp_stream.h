// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/export.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include <uvpp/endpoint.h>
#include <uvpp/kcp.h>
#include <uvpp/loop.h>
#include <uvpp/result.h>
#include <uvpp/socket_options.h>
#include <uvpp/stream.h>
#include <uvpp/task.h>
#include <uvpp/udp.h>

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
#include <uvpp/kcp_conv.h>
#include <uvpp/kcp_migration.h>
#endif

namespace uvpp {

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
/// Inputs for the coroutine `KcpStream::DialNegotiated()` / `p2p::Socket::DialKcpNegotiated()`
/// convenience entry points. The default security policy is authenticated
/// (`payload_auth=true`), so a `KcpAuthProvider` is required unless the caller
/// explicitly opts into plain text (`payload_auth=false`).
struct KcpNegotiatedDialOptions {
  /// Local identity asserted in Ping and bound into the session context.
  std::string peer_id;
  /// Short-lived token delivered by signaling; used to derive the session key.
  std::string session_token;
  /// Negotiation state machine whose registry allocates the conv. For
  /// `p2p::Socket::DialKcpNegotiated()` the socket must also have attached the
  /// same negotiator via `AttachKcpConvNegotiator()`.
  std::shared_ptr<KcpConvNegotiator> negotiator;
  /// ARQ parameters for the resulting session.
  KcpOptions config;
  /// Data-plane security/migration settings applied before any business bytes.
  KcpMigrationOptions migration;
  /// Required when `migration.payload_auth` is true (fail closed otherwise).
  std::shared_ptr<KcpAuthProvider> provider;
  /// Options for the client's own UDP socket (`KcpStream::DialNegotiated` only).
  SocketOptions socket_options;
  /// Ping retransmit interval while waiting for Pong.
  std::chrono::milliseconds retry_interval{200};
  /// Maximum Ping attempts within the negotiator's `handshake_timeout`.
  int max_attempts = 3;
};
#endif

class KcpConvNegotiator;
class KcpSessionRegistry;

/// Sends one already encoded KCP datagram to |peer| through a shared transport
/// (for example p2p::UdpMainSocket's TYPE_KCP_PAYLOAD wrapper).  Returns 0 on
/// success or a negative libuv error code.
using KcpDatagramSendFn = std::function<int(const Endpoint& peer,
                                           std::span<const std::uint8_t> datagram)>;

/// One KCP session, exposed as an ordinary `Stream`.
///
/// `KcpConn` is the ARQ core and knows nothing about sockets; this class is the
/// socket glue: one `Udp` (owned for a dialed session, lent by the listener for
/// an accepted one), one repeating `Timer` that drives `Update()`, and the byte
/// queue a `Stream` reader expects.
///
/// Client:
///
///     auto dialed = KcpStream::Dial(loop, Endpoint::Parse("1.2.3.4:9000"),
///                                   KcpOptions::Preset(KcpMode::kFast2));
///     if (!dialed) co_return Error(dialed.error());   // Dial is synchronous:
///     std::shared_ptr<KcpStream> stream = *dialed;    // bind/connect are instant
///     co_await stream->WriteV(parts);
///
/// Server: see `KcpListener`.
///
/// Stream semantics on top of a datagram ARQ:
///  * the session runs in ikcp *stream* mode, like kcptun, so `Read()` returns
///    whatever bytes are buffered and never a half segment;
///  * `Shutdown()` flushes the send queue and then sends one uvpp-private FIN
///    datagram (8 bytes: conv + "uvpp") so the peer sees `UV_EOF` immediately
///    instead of waiting for `dead_link` to trip;
///  * `Close()` never throws away bytes you already wrote. If the ARQ still holds
///    unacknowledged data, the session enters a *lingering* close: reads are done
///    (`UV_EOF`), writes are refused (`UV_EPIPE`), the tick keeps pushing the
///    queue, and the FIN goes out once the last byte is acknowledged. The linger
///    is bounded by `SetLingerTimeout` (5 s by default) so a dead peer cannot pin
///    the object. An empty queue closes immediately, which is the common case.
///  * `Abort()` is the hard close - queue dropped - used when the socket under
///    the session is going away anyway (`KcpListener::Close()`).
class UVPP_API KcpStream final : public Stream, public std::enable_shared_from_this<KcpStream> {
 public:
  /// Creates its own `Udp` and connects it to |remote|. The socket is closed by
  /// `Close()`.
  ///
  /// `KcpOptions::conv` is ignored here: a `KcpListener` keys its sessions by
  /// conv, so a dialer must use a fresh one per connection (it picks a random
  /// value). Only `KcpListener`/`Adopt` care about the field.
  static Result<std::shared_ptr<KcpStream>> Dial(Loop* loop, const Endpoint& remote,
                                                 const KcpOptions& config = {},
                                                 const SocketOptions& options = {});

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  /// Coroutine entry point: runs the UVKC Ping/Pong handshake on the same UDP
  /// socket, uses the negotiated conv, installs `KcpAuthProvider` (or the
  /// explicitly enabled plaintext Tag policy), and returns a ready `KcpStream`.
  /// The handshake is bounded by `negotiator->options().handshake_timeout`;
  /// Ping is retried up to `max_attempts` times at `retry_interval`. No plain
  /// fallback is attempted on auth failure.
  static Task<Result<std::shared_ptr<KcpStream>>> DialNegotiated(
      Loop* loop, const Endpoint& remote, KcpNegotiatedDialOptions options = {},
      CancelToken token = {});
#endif

  /// Server-side session over a listener's socket. The socket is *lent*: its
  /// lifetime stays with whoever passed it (`KcpListener`), and `Close()` on the
  /// session never closes it.
  static std::shared_ptr<KcpStream> Adopt(std::shared_ptr<Udp> socket, const Endpoint& peer,
                                          const KcpOptions& config, std::uint32_t conv = 0);
  /// Adopts an external datagram transport owned by the caller (e.g. a shared
  /// UdpMainSocket).  Owns no UDP handle; inbound datagrams are delivered with
  /// Feed(), outbound ones go through |send|.  Starts the KCP tick timer.
  static Result<std::shared_ptr<KcpStream>> AdoptDatagramTransport(
      Loop* loop, Endpoint local, Endpoint peer, const KcpOptions& config,
      std::uint32_t conv, KcpDatagramSendFn send);

  ~KcpStream() override;

  KcpStream(const KcpStream&) = delete;
  KcpStream& operator=(const KcpStream&) = delete;

  // --- Stream -------------------------------------------------------------
  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;
  /// One chunk of the ARQ's byte stream; `UV_EOF` after the peer's FIN.
  ///
  /// One reader at a time: a second concurrent `Read` returns `UV_EBUSY` instead
  /// of parking behind a slot that does not exist. Buffered bytes are handed out
  /// before the EOF is reported, so a FIN never truncates what already arrived.
  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice,
                                        CancelToken token = {}) override;
  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  /// Resolves once the session is really gone - after a lingering close too.
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  /// Graceful: see the class comment. Returns immediately; the drain continues on
  /// the loop and may keep the session (and its socket) alive for up to the linger
  /// timeout.
  void Close() noexcept override;
  /// Hard close: drops the send queue and closes at once. Used by the listener and
  /// by the dead-link / idle-timeout paths.
  void Abort() noexcept;
  /// True between `Close()` and the actual teardown. `IsOpen()` is already false
  /// by then - a closing session accepts neither reads nor writes.
  bool IsClosing() const noexcept;
  /// Upper bound on a graceful close (default 5 s). 0 disables the wait.
  void SetLingerTimeout(std::chrono::milliseconds timeout) noexcept;

  // --- KCP specific -------------------------------------------------------
  KcpStats Stats() const;
  std::uint32_t conv() const noexcept;
  /// The peer address. Value, not reference: it is the same accessor every other
  /// `Stream` has (`Stream::peer_endpoint()`), so protocol code never has to know
  /// it is talking to KCP.
  Endpoint peer_endpoint() const override;
  /// The local address this session's socket is bound to.
  Endpoint local_endpoint() const override;
  /// True once the peer's FIN arrived (or the ARQ gave up).
  bool PeerFinished() const noexcept;
  /// Feeds one datagram from the demultiplexing socket; returns the `Input()`
  /// code (0 for "consumed", including duplicate / stale segments).
  int Feed(std::span<const std::uint8_t> datagram, const Endpoint& from);
  /// Reaps the session when nothing has moved in either direction for |timeout|;
  /// the reader gets `UV_EOF` and the session closes itself. 0 (the default)
  /// disables it: a KCP session has no keepalive of its own, so the idle rule is
  /// the application's call.
  void SetIdleTimeout(std::chrono::milliseconds timeout) noexcept;

  /// 运行时调整本会话的 KCP MTU（字节，含 KCP 头）；负值/过小被库钳位，
  /// 返回 0 成功或 libuv/ikcp 错误码。用于 `net::PathMtu` 探测后动态收敛。
  int SetMtu(int mtu);
  /// 当前会话 MTU。
  int Mtu() const;

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  // --- Conv negotiation / migration ----------------------------------------
  /// Enables data-plane authentication and optional plaintext Tag migration on
  /// this session. Must be called before exchanging business datagrams. With
  /// `payload_auth=true` a non-null KcpAuthProvider and non-empty session_token
  /// are required (fail closed); with it false and `kcp_plain_auto_migrate`
  /// true outgoing datagrams carry the negotiated 4-byte session_tag.
  Result<void> ConfigureMigration(std::string peer_id, std::string session_token,
                                  std::uint32_t session_tag,
                                  KcpMigrationOptions options = {},
                                  std::shared_ptr<KcpAuthProvider> provider = nullptr);
  /// Binds this session's lifetime to its negotiated conv: teardown calls
  /// `registry->ReleaseConv(conv)` exactly once (idempotent with listener cleanup).
  void AttachConvRegistry(std::shared_ptr<KcpSessionRegistry> registry);
  /// Current send/retransmit/ACK target (updated when a packet migrates).
  Endpoint primary_remote() const;
  std::string peer_id() const;
  std::uint32_t session_tag() const noexcept;
  KcpMigrationStats migration_stats() const;
#endif

  /// A FIN is an 8 byte datagram - conv + "uvpp" - which no valid ikcp datagram
  /// (>= 24 bytes) can be confused with.
  static constexpr std::size_t kFinSize = 8;
  static constexpr std::size_t kHeaderSize = 24;

 private:
  KcpStream(std::shared_ptr<Udp> socket, Endpoint peer, const KcpOptions& config,
            std::uint32_t conv, bool owns_socket);
  KcpStream(Loop* loop, Endpoint local, Endpoint peer, const KcpOptions& config,
            std::uint32_t conv, KcpDatagramSendFn send);
  static Result<std::shared_ptr<KcpStream>> StartDialed(
      Loop* loop, std::shared_ptr<Udp> socket, const Endpoint& remote,
      const KcpOptions& config, std::uint32_t conv);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// A KCP server: one socket, one session per peer, demultiplexed by `conv`.
///
///     auto listener = co_await KcpListener::Listen(loop, Endpoint::AnyIpv4(9000),
///                                                 KcpOptions::Preset(KcpMode::kFast));
///     for (;;) {
///       auto conn = co_await listener->Accept();
///       if (!conn) break;
///       UVPP_GO(loop, Echo(std::move(*conn)));
///     }
class UVPP_API KcpListener final : public Listener,
                                   public std::enable_shared_from_this<KcpListener> {
 public:
  /// Same tail as every other listener: `(loop, local, own-options,
  /// socket-options, ListenOptions)`.
  static Result<std::shared_ptr<KcpListener>> Listen(Loop* loop, const Endpoint& local,
                                                     const KcpOptions& config = {},
                                                     const SocketOptions& options = {},
                                                     ListenOptions listen = {});

  ~KcpListener() override;

  KcpListener(const KcpListener&) = delete;
  KcpListener& operator=(const KcpListener&) = delete;

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  Task<Result<std::shared_ptr<Stream>>> Accept(CancelToken token = {}) override;
  void Close() noexcept override;

  Endpoint local_endpoint() const override;
  /// Sessions currently open on this listener - the same count, under the same
  /// name, as `StreamServer::connection_count()` and
  /// `http::Server::connection_count()`.
  std::size_t connection_count() const noexcept;
  /// 3.22 spelling; kept so call sites written against it keep compiling.
  std::size_t SessionCount() const noexcept { return connection_count(); }
  /// Reaps sessions silent for longer than |timeout|; 0 disables.
  void SetIdleTimeout(std::chrono::milliseconds timeout) noexcept;
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
  /// Opt-in: route Ping/Pong control datagrams through |negotiator| and admit
  /// only conv values the registry marked active. Raw KCP stays default when
  /// no negotiator is attached.
  Result<void> AttachConvNegotiator(std::shared_ptr<KcpConvNegotiator> negotiator);
  std::shared_ptr<KcpSessionRegistry> conv_registry() const;
  /// Applies data-plane auth/migration settings to sessions admitted through an
  /// attached negotiator. Requires AttachConvNegotiator() first; accepted
  /// sessions inherit peer_id/session_token/session_tag from KcpSessionRegistry.
  Result<void> ConfigureMigration(KcpMigrationOptions options = {},
                                  std::shared_ptr<KcpAuthProvider> provider = nullptr);
#endif

 private:
  KcpListener(std::shared_ptr<Udp> socket, Endpoint local, const KcpOptions& config,
              std::size_t backlog);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace uvpp
