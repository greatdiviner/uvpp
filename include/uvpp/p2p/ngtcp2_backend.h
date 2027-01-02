// uvpp - ngtcp2 backend for the single-socket P2P data plane.
//
// SPDX-License-Identifier: MIT
//
// The only QUIC backend in the tree (docs/PLAN-SIGNALING.md 14.8): ngtcp2 is a
// pure state machine that never touches a socket and never touches TLS by
// itself, which is exactly the shape the shared UdpMainSocket wants, and it is
// where the widest set of congestion controllers lives (Reno, CUBIC, BBR,
// BBRv2 and custom ones).  It stays behind QuicBackend so callers never see
// which stack is underneath.
//
// TLS: ngtcp2 ships crypto/picotls - picotls built on the OpenSSL 3 UVPP_TLS
// uses.  One TLS stack, one libcrypto.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/p2p/p2p_transport.h>

#if UVPP_HAS_NGTCP2

#include <uvpp/core/loop.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/endpoint.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>
#include <string>
#include <string_view>

namespace uvpp {
namespace p2p {

struct UVPP_API Ngtcp2Options {
  /// Server certificate and key, PEM.  Empty (the default) creates a client-only
  /// context: it can start connections but cannot accept them.
  std::string cert_file;
  std::string key_file;
  /// ALPN offered and accepted.  Both ends must agree or the TLS handshake fails.
  std::string alpn = "uvpp";
  /// SNI the client sends.  Empty means "uvpp.local".
  std::string sni;
  /// Verify the peer chain against `cert_root_file`.  Off by default: P2P peers
  /// are self-signed and the identity that matters is the punched path plus the
  /// TLS 1.3 handshake.
  bool verify_peer = false;
  std::string cert_root_file;
  /// Congestion controller: empty takes ngtcp2's default (CUBIC).  Recognised
  /// values are "reno", "cubic", "bbr", "bbr2"; anything else is rejected at
  /// Create() time rather than silently falling back.
  std::string cc_algo;
  /// Minimum number of received ack-eliciting packets before an immediate ACK
  /// is sent.  Default 16; 0 keeps ngtcp2's own default of 2.  On the 16 MiB
  /// single-stream bench raising it from 2 to 16 cut standalone ACK datagrams
  /// (22 442 -> 16 012), wire/pay 1.070 -> 1.045 and cpu-ms/MiB 11.2 -> 7.7.
  /// The trade-off is a slower ACK signal under loss: small-packet or lossy
  /// links can set it back to 2.
  std::size_t ack_thresh = 16;
  /// Where the shared UdpMainSocket is bound.  ngtcp2 records a local address in
  /// every read/write call; we do not own a socket to ask, so the owner tells
  /// us.  Empty means "same family as the peer, port 0".
  Endpoint local{};
};


class Ngtcp2Backend;

class Ngtcp2Stream;


/// A QUIC stream (one stream id) exposed as a uvpp `Stream`, so HTTP/3, framing
/// or any protocol code above the P2P data plane keeps working unchanged.
class UVPP_API Ngtcp2Stream final : public Stream {
 public:
  ~Ngtcp2Stream() override;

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

  /// Bytes handed up by ngtcp2's stream callback and not read yet.
  std::size_t ReadableSize() const noexcept;

  struct Impl;

 private:
  friend class Ngtcp2Backend;
  Ngtcp2Stream(Ngtcp2Backend* owner, Loop* loop, std::uint64_t stream_id) noexcept;

  Ngtcp2Backend* owner_ = nullptr;  ///< reset to null when the backend dies
  std::unique_ptr<Impl> impl_;
};

/// The ngtcp2-backed `QuicBackend`.
///
///     auto be = Ngtcp2Backend::Create(loop, {.cert_file = "cert.pem",
///                                               .key_file  = "key.pem",
///                                               .cc_algo   = "bbr"});
///     auto qt = QuicDataTransport::Create(loop, udp_main, opts, *be);
///     co_await qt->Connect();
///
/// Ownership: the backend never opens a socket.  With a loop it arms one timer
/// for ngtcp2's retransmission deadlines; with a null loop it is purely driven
/// by its owner (`Pump()`), which is what the unit tests do.
class UVPP_API Ngtcp2Backend final : public QuicBackend {
 public:
  static Result<std::shared_ptr<Ngtcp2Backend>> Create(Loop* loop, Ngtcp2Options options);
  ~Ngtcp2Backend() override;

  Result<void> Attach(QuicBackendContext context) override;
  Task<Result<void>> Connect(const Endpoint& peer, CancelToken token = {}) override;
  int FeedDatagram(const Endpoint& from, std::span<const std::uint8_t> datagram) override;
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Rollback() noexcept override;
  std::shared_ptr<Stream> stream() const override;
  Endpoint peer_endpoint() const override;
  QuicBackendStats stats() const override;
  LinkMetrics link_metrics() const override;
  void Close() override;

  /// Drains everything ngtcp2 wants to send and hands it to `Attach().send`.
  /// Called by every entry point (Connect, FeedDatagram, stream write, timer);
  /// reentrant calls - a `send` callback that feeds the peer, which pumps back
  /// into us - are coalesced into one extra pass.
  int Pump();

  /// Absolute time in microseconds at which ngtcp2 next wants to run.  0 means
  /// "nothing pending".
  std::uint64_t NextWakeTimeUs() const;

  /// 0 until the TLS 1.3 handshake completes.
  bool ready() const noexcept;

  /// True once the connection is torn down (peer CONNECTION_CLOSE, local Close()).
  ///
  /// 上层路由表要靠它判活：**不能**用 `stream() == nullptr` 当"已关"，因为 QUIC 的
  /// 流由对端开，握手刚完成、对端还没开口时流本来就不存在。
  bool is_closed() const noexcept;

  /// The negotiated ALPN, or an empty string before the handshake.
  std::string negotiated_alpn() const;

  /// The connection IDs this backend currently answers to (its own source CIDs).
  ///
  /// A server-side listener needs them to route the *next* datagram: the peer
  /// addresses its packets to one of our CIDs, and only the owner of that CID may
  /// parse them.  Empty before a connection exists, and it changes when ngtcp2
  /// retires/episodes a new CID (so ask again, do not cache).
  std::vector<std::string> local_cids() const;

  Ngtcp2Options& options() noexcept;

  /// Queues |data| on the bound QUIC stream.  ngtcp2 keeps no per-stream send
  /// buffer of its own (that is the app's job), so this appends to the backend's
  /// queue and pumps.  Returns 0, or UV_EAGAIN when the queue is full / the
  /// connection is not usable yet.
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
  explicit Ngtcp2Backend(std::unique_ptr<Impl> impl) noexcept;
  void ArmTimer();
  void OnTimer();
  int PumpAndFeed(const Endpoint& from, std::span<const std::uint8_t> datagram);
  int ProcessInbound(const Endpoint& from, const std::uint8_t* bytes, std::size_t length);
  void DrainInbound();
  /// Creates the server-side connection from an incoming Initial packet.
  int AcceptServerConn(const Endpoint& from, const std::uint8_t* bytes, std::size_t length);
  /// Produces at most one datagram: 1 sent, 0 nothing pending, <0 error.
  int WriteOne();
  Task<Result<void>> DoConnect(Endpoint peer, CancelToken token);
  Task<Result<void>> DoMigrate(Endpoint new_peer, CancelToken token);

  std::unique_ptr<Impl> impl_;
};

}  // namespace p2p
}  // namespace uvpp

#endif  // UVPP_HAS_NGTCP2
