// uvpp - xquic backend for the single-socket P2P data plane.
//
// Why a third QUIC backend: xquic is Alibaba's engineering-grade stack (the one
// behind XQUIC/QUIC in production CDNs).  Its shape is the exact opposite of
// picoquic's: an *engine* owns the connection table and every packet is pushed
// into it with the addresses supplied by the caller
// (`xqc_engine_packet_process`), while output leaves through a write callback.
// There is no socket anywhere in its API, which is what UdpMainSocket needs.
//
// TLS: xquic only speaks BoringSSL (or babassl).  uvpp already links OpenSSL
// 3.0.2 (TLS module) + picotls + libcrypto, and BoringSSL exports the same
// `SSL_*` / `CRYPTO_*` / `EVP_*` names, so two copies in one process would
// silently interpose on each other.  The isolation is done at *build* time:
// BoringSSL is compiled with `BORINGSSL_PREFIX=UVPP_BSL`, which renames every
// public symbol to `UVPP_BSL_*` (checked-in `openssl/prefix_symbols.h`), and
// xquic is compiled against that prefixed build.  Nothing is hidden behind a
// separate .so or dlopen, so the whole stack still links statically into
// libuvpp and behaves like any other backend.
//
// Capability difference worth knowing before choosing it: xquic's migration
// model is *reactive* (a path is validated when traffic arrives on it), it has
// no "probe this new path now" primitive, so Migrate() is UV_ENOTSUP here.  See
// docs/QUIC-SHARED-SOCKET.md.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/p2p/p2p_transport.h>

#if defined(UVPP_HAS_XQUIC) && UVPP_HAS_XQUIC

#include <uvpp/core/loop.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/endpoint.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace p2p {

struct UVPP_API P2pXquicOptions {
  /// Server certificate and key, PEM.  Required when `server` is true.
  std::string cert_file;
  std::string key_file;
  /// ALPN offered and accepted.  Both ends must agree or the TLS handshake fails.
  std::string alpn = "uvpp";
  /// SNI the client sends.  Empty means "uvpp.local".
  std::string sni;
  /// Accept self-signed peer certificates.  On by default for the same reason as
  /// the picoquic and ngtcp2 backends: P2P peers are self-signed and the identity
  /// that matters is the punched path plus the TLS 1.3 handshake.
  bool allow_self_signed = true;
  /// Engine role.  xquic fixes the role when the engine is created, so unlike
  /// ngtcp2 this cannot be inferred from "did anyone call Connect()".
  bool server = false;
  /// Congestion controller: empty takes xquic's default (CUBIC).  Recognised
  /// values are "cubic", "bbr", "bbr2", "copa", "reno"; anything else is
  /// rejected at Create() time rather than silently falling back.
  std::string cc_algo;
  /// Where the shared UdpMainSocket is bound.  xquic records a local address in
  /// every read call; we do not own a socket to ask, so the owner tells us.
  /// Empty means "same family as the peer, port 0".
  Endpoint local{};
  /// xquic's own packet ceiling.  Must be >= 1200 (the RFC 9000 Initial-padding
  /// floor); the adapter refuses a smaller Attach() cap outright.
  std::size_t max_packet_size = kP2pQuicMaxDatagramBytes;
  /// How many ack-eliciting packets may arrive before an ACK is emitted; 0 keeps
  /// xquic's own default (2).  The bench on 16 MiB single-stream transfers
  /// shows 8-16 as where the curve flattens: 8 cuts ACK datagrams by ~25% and
  /// CPU by ~19% (34.5 -> 27.9 cpu-ms/MiB) against 2.  The cost of raising it is
  /// a slower loss signal: a lost packet is still ACKed by the ACK timer when
  /// traffic pauses, so interactive traffic can leave this at 0 if it wants.
  std::uint32_t ack_frequency = 8;
};

class P2pXquicBackend;
class P2pXquicStream;

/// A QUIC stream (one stream id) exposed as a uvpp `Stream`.
class UVPP_API P2pXquicStream final : public Stream {
 public:
  ~P2pXquicStream() override;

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
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

  /// Bytes handed up by xquic's read callback and not read yet.
  std::size_t ReadableSize() const noexcept;

  struct Impl;

 private:
  friend class P2pXquicBackend;
  P2pXquicStream(P2pXquicBackend* owner, Loop* loop, std::uint64_t stream_id) noexcept;

  P2pXquicBackend* owner_ = nullptr;  ///< reset to null when the backend dies
  std::unique_ptr<Impl> impl_;
};

/// The xquic-backed `P2pQuicBackend`.
///
///     auto be = P2pXquicBackend::Create(loop, {.cert_file = "cert.pem",
///                                              .key_file  = "key.pem",
///                                              .server    = true});
///     auto qt = P2pQuicDataTransport::Create(loop, udp_main, opts, *be);
///     co_await qt->Connect();
///
/// Ownership: the backend never opens a socket.  With a loop it arms one timer
/// for xquic's next wakeup; with a null loop it is purely driven by its owner
/// (`Pump()`), which is what the unit tests do.
class UVPP_API P2pXquicBackend final : public P2pQuicBackend {
 public:
  static Result<std::shared_ptr<P2pXquicBackend>> Create(Loop* loop, P2pXquicOptions options);
  ~P2pXquicBackend() override;

  Result<void> Attach(P2pQuicBackendContext context) override;
  Task<Result<void>> Connect(const Endpoint& peer, CancelToken token = {}) override;
  int FeedDatagram(const Endpoint& from, std::span<const std::uint8_t> datagram) override;
  /// xquic validates a path reactively (when traffic arrives on it); it exposes
  /// no "probe this path now" primitive, so this returns UV_ENOTSUP and leaves
  /// the current path untouched.
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Rollback() noexcept override;
  std::shared_ptr<Stream> stream() const override;
  Endpoint peer_endpoint() const override;
  P2pQuicBackendStats stats() const override;
  P2pLinkMetrics link_metrics() const override;
  void Close() override;

  /// Runs one engine turn: retransmissions, ACKs, pending sends.  Called by
  /// every entry point (Connect, FeedDatagram, stream write, timer); reentrant
  /// calls - a `send` callback that feeds the peer, which pumps back into us -
  /// are coalesced into one extra pass.
  int Pump();

  /// Absolute time in microseconds (wall clock, the same clock xquic uses) at
  /// which the engine next wants to run.  0 means "nothing pending".
  std::uint64_t NextWakeTimeUs() const;

  /// True once the TLS 1.3 handshake completed.
  bool ready() const noexcept;

  /// The negotiated ALPN.  xquic offers only what the engine registered, so a
  /// completed handshake implies `options().alpn`; before that it is empty.
  std::string negotiated_alpn() const;

  P2pXquicOptions& options() noexcept;

  /// Queues |data| on the bound stream, opening a client-initiated bidi stream on
  /// first use.  Returns 0, UV_EAGAIN while the write queue is full, or a
  /// negative uvpp code.
  int QueueStreamData(std::uint64_t stream_id, std::string_view data, bool fin);
  void BindStream(std::uint64_t stream_id);
  void DeliverStreamData(std::uint64_t stream_id, const std::uint8_t* bytes, std::size_t length,
                         bool fin);
  void MarkClosed(int code) noexcept;

  std::uint64_t bound_stream_id() const noexcept;
  std::uint64_t datagrams_out() const noexcept;
  std::size_t largest_datagram_out() const noexcept;

  struct Impl;

 private:
  explicit P2pXquicBackend(std::unique_ptr<Impl> impl) noexcept;
  void ArmTimer();
  void OnTimer();
  int ProcessInbound(const Endpoint& from, const std::uint8_t* bytes, std::size_t length);
  /// Hands whatever is queued to xquic's stream, opening the client-initiated
  /// bidi stream on first use.  Returns 0 when the queue is drained or blocked on
  /// the peer's window (xquic's write_notify resumes it).
  int FlushOut();

  std::unique_ptr<Impl> impl_;
};

}  // namespace p2p
}  // namespace uvpp

#endif  // UVPP_HAS_XQUIC
