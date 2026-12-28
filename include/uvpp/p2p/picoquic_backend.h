// uvpp - picoquic backend for the single-socket P2P data plane.
//
// Why picoquic and not msquic: picoquic's data path is a pair of pure functions
// - picoquic_incoming_packet() takes one UDP payload, picoquic_prepare_next_packet()
// hands one back - and it never touches a socket.  That is exactly the shape
// P2pQuicBackend needs: `FeedDatagram()` in, `Attach().send` out.  msquic owns
// its own sockets (one per CPU unless partitioned), so it can only ever sit on a
// dedicated port; see docs/QUIC-SHARED-SOCKET.md.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/p2p/p2p_transport.h>

#if defined(UVPP_HAS_PICOQUIC) && UVPP_HAS_PICOQUIC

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

struct UVPP_API P2pPicoquicOptions {
  /// Server certificate and key, PEM.  Empty (the default) creates a client-only
  /// context: it can start connections but cannot accept them.
  std::string cert_file;
  std::string key_file;
  /// ALPN offered and accepted.  Both ends must agree or the handshake fails
  /// with no_application_protocol.
  std::string alpn = "uvpp";
  /// SNI the client sends.  Empty means "uvpp.local".
  std::string sni;
  /// Verify the peer certificate chain against `cert_root_file`.  Off by
  /// default: P2P peers present self-signed certificates and the identity that
  /// matters is the punched path plus the TLS 1.3 handshake.  Turn it on when a
  /// shared root exists - the flag is honest about what it does either way.
  bool verify_peer = false;
  std::string cert_root_file;
  /// Where the shared UdpMainSocket is bound.  picoquic wants a local address in
  /// every call (it records it as the path's local end and uses it as the source
  /// of a migration probe); we do not own a socket to ask, so the owner tells us.
  /// Empty means "same family as the peer, port 0".
  Endpoint local{};
};

class P2pPicoquicBackend;
class P2pPicoquicStream;

/// A QUIC stream (one stream id) exposed as a uvpp `Stream`, so HTTP/3, framing
/// or any protocol code above the P2P data plane keeps working unchanged.
class UVPP_API P2pPicoquicStream final : public Stream {
 public:
  ~P2pPicoquicStream() override;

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

  /// Bytes handed up by picoquic's stream_data callback and not read yet.
  std::size_t ReadableSize() const noexcept;

  struct Impl;

 private:
  friend class P2pPicoquicBackend;
  P2pPicoquicStream(P2pPicoquicBackend* owner, Loop* loop, std::uint64_t stream_id) noexcept;

  P2pPicoquicBackend* owner_ = nullptr;  ///< reset to null when the backend dies
  std::unique_ptr<Impl> impl_;
};

/// The picoquic-backed `P2pQuicBackend`.
///
///     auto be = P2pPicoquicBackend::Create(loop, {.cert_file = "cert.pem",
///                                                 .key_file  = "key.pem"});
///     auto qt = P2pQuicDataTransport::Create(loop, udp_main, opts, *be);
///     co_await qt->Connect();
///
/// Ownership: the backend never opens a socket.  On a loop it arms one timer to
/// honour picoquic's retransmission deadlines; with a null loop it is purely
/// driven by its owner (`Pump()`), which is what the unit tests do.
class UVPP_API P2pPicoquicBackend final : public P2pQuicBackend {
 public:
  static Result<std::shared_ptr<P2pPicoquicBackend>> Create(Loop* loop,
                                                           P2pPicoquicOptions options);
  ~P2pPicoquicBackend() override;

  Result<void> Attach(P2pQuicBackendContext context) override;
  Task<Result<void>> Connect(const Endpoint& peer, CancelToken token = {}) override;
  int FeedDatagram(const Endpoint& from, std::span<const std::uint8_t> datagram) override;
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Rollback() noexcept override;
  std::shared_ptr<Stream> stream() const override;
  Endpoint peer_endpoint() const override;
  P2pQuicBackendStats stats() const override;
  P2pLinkMetrics link_metrics() const override;
  void Close() override;

  /// Drains every packet picoquic currently wants to send and hands it to
  /// `Attach().send`.  Called by every entry point (Connect, FeedDatagram,
  /// stream write, timer); reentrant calls - a `send` callback that feeds the
  /// peer, which pumps back into us - are coalesced into one extra pass.
  int Pump();

  /// Absolute picoquic time (microseconds, the same clock `picoquic_get_quic_time`
  /// returns) at which the stack next wants to run.  0 means "nothing pending".
  std::uint64_t NextWakeTimeUs() const;

  /// 0 until the TLS 1.3 handshake completes, then picoquic's ready state.
  bool ready() const noexcept;

  /// The negotiated ALPN, or an empty string before the handshake.
  std::string negotiated_alpn() const;

  P2pPicoquicOptions& options() noexcept;

  /// Queues |data| on the bound QUIC stream.  Returns 0, or UV_EAGAIN when the
  /// connection is not ready yet or picoquic's stream queue refused it.  Public
  /// because the stream object and the tests both need it without a coroutine.
  int QueueStreamData(std::uint64_t stream_id, std::string_view data, bool fin);
  /// Binds a stream id (client: 0 for the first bidirectional stream; server:
  /// whatever the peer opened).  Called from the event callback.
  void BindStream(std::uint64_t stream_id);
  void DeliverStreamData(std::uint64_t stream_id, const std::uint8_t* bytes, std::size_t length,
                         bool fin);
  void MarkClosed(int code) noexcept;

  std::uint64_t bound_stream_id() const noexcept;
  /// Test/observer hook: incremented for every datagram handed to `ctx.send`.
  std::uint64_t datagrams_out() const noexcept;
  std::size_t largest_datagram_out() const noexcept;

  struct Impl;

 private:
  explicit P2pPicoquicBackend(std::unique_ptr<Impl> impl) noexcept;
  void ArmTimer();
  void OnTimer();
  /// Feed one datagram while not already inside a batch, then pump.
  int PumpAndFeed(const Endpoint& from, std::span<const std::uint8_t> datagram);
  /// Decode one datagram into picoquic; no sending.
  int ProcessInbound(const Endpoint& from, const std::uint8_t* bytes, std::size_t length);
  /// Digest every datagram parked by a reentrant FeedDatagram; no sending.
  void DrainInbound();
  /// The actual coroutines: by-value parameters, so a frame never keeps a
  /// reference into a caller's temporary.
  Task<Result<void>> DoConnect(Endpoint peer, CancelToken token);
  Task<Result<void>> DoMigrate(Endpoint new_peer, CancelToken token);

  std::unique_ptr<Impl> impl_;
};

}  // namespace p2p
}  // namespace uvpp

#endif  // UVPP_HAS_PICOQUIC
