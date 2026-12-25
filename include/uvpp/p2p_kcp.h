// uvpp - KCP data plane over the shared UdpMainSocket (TYPE_KCP_PAYLOAD),
// AEAD / PlainTag migration, per-conv demultiplexing and optional built-in
// KCP FEC group protection (UVNP v4.08).

#pragma once

#include <uvpp/export.h>
#include <uvpp/kcp_stream.h>
#include <uvpp/p2p_udp.h>
#include <uvpp/result.h>
#include <uvpp/stream.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uvpp {
namespace p2p {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

/// Optional KCP built-in FEC layer.  It lives inside the KCP data plane
/// (between the KCP session and the v2 TYPE_KCP_PAYLOAD envelope), is enabled
/// per session strictly with ciphertext payload_auth, and never filters the
/// shared UDP socket below KCP/QUIC.
struct UVPP_API P2pKcpFecOptions {
  bool enabled = false;
  /// 2..8 data shards per group; one XOR parity shard recovers any single loss.
  std::uint16_t data_shards = 4;
  std::uint16_t parity_shards = 1;  ///< only 1 supported (fail closed otherwise)
  /// Maximum padded shard plaintext size (including the 2-byte length prefix).
  std::uint16_t max_shard_bytes = 1400;
  /// Flush a partially filled group after this idle interval (>=1ms).
  std::chrono::milliseconds flush_interval{20};
};

struct UVPP_API P2pKcpFecStats {
  std::uint64_t groups_sent = 0;
  std::uint64_t shards_sent = 0;
  std::uint64_t shards_received = 0;      ///< after AEAD authentication only
  std::uint64_t auth_failed = 0;          ///< rejected before FEC decoder
  std::uint64_t malformed = 0;
  std::uint64_t replay_dropped = 0;
  std::uint64_t groups_delivered = 0;
  std::uint64_t shards_recovered = 0;
};

struct UVPP_API P2pKcpOptions {
  /// Primary remote endpoint of this KCP session.
  Endpoint peer;
  std::string peer_id;
  /// Non-empty when migration.payload_auth is true (bound into KCP key).
  std::string session_token;
  std::uint32_t conv = 0;  ///< 0 = fresh random conv
  std::uint32_t session_tag = 0;
  /// session_id carried in the outer TYPE_KCP_PAYLOAD UVNP header (0 allowed).
  std::uint64_t udp_session_id = 0;
  KcpOptions config{};
  KcpMigrationOptions migration{};
  std::shared_ptr<KcpAuthProvider> provider;
  /// Optional existing KcpSessionRegistry; when set, the committed
  /// conv/peer_id/session_tag/session_token are activated in it and the stream
  /// releases the conv on teardown.
  std::shared_ptr<KcpSessionRegistry> registry;
  P2pKcpFecOptions fec{};
};

struct UVPP_API P2pKcpHubStats {
  std::uint64_t datagrams = 0;
  std::uint64_t malformed = 0;
  std::uint64_t unknown_conv = 0;
  std::uint64_t delivered = 0;
};

/// Encodes one group of migration-encoded KCP datagrams into AEAD-protected
/// FEC shard bodies (each body starts with LE32 conv + "UFEC").  Data shard
/// plaintext is `u16 data_len || data || zero padding`; parity plaintext is
/// `u16 shard_size || XOR(padded data shards)`.  Every shard is sealed with the
/// provider key derived from session_token; the outer header fields are bound
/// as AAD.  Returns data shards followed by the parity shard.
UVPP_API Result<std::vector<std::string>> EncodeP2pKcpFecGroup(
    std::uint32_t conv, std::uint32_t group_id, const P2pKcpFecOptions& options,
    const std::shared_ptr<KcpAuthProvider>& provider, std::string_view session_token,
    std::span<const std::string_view> payloads);

/// Bounded per-session FEC decoder.  AddBody authenticates the envelope with
/// AEAD before any FEC state is touched; tampered bodies return UV_EACCES and
/// never enter the XOR recovery state.
class UVPP_API P2pKcpFecDecoder {
 public:
  static Result<std::unique_ptr<P2pKcpFecDecoder>> Create(
      std::uint32_t conv, const P2pKcpFecOptions& options,
      std::shared_ptr<KcpAuthProvider> provider, std::string_view session_token);
  ~P2pKcpFecDecoder();

  P2pKcpFecDecoder(const P2pKcpFecDecoder&) = delete;
  P2pKcpFecDecoder& operator=(const P2pKcpFecDecoder&) = delete;

  /// Feeds one authenticated shard body from |from|.  Returns the ordered
  /// payloads when the group completes (all data shards present, or one parity
  /// plus data_shards-1 data shards); returns an empty vector while waiting.
  Result<std::vector<std::string>> AddBody(const Endpoint& from,
                                           std::span<const std::uint8_t> body);

  P2pKcpFecStats stats() const noexcept;
  std::size_t pending_groups() const noexcept;

  struct Group;
  struct Impl;

 private:
  explicit P2pKcpFecDecoder(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

class P2pKcpTransport;
class UVPP_API P2pKcpHub;

/// One KCP session attached to a shared UdpMainSocket.  The stream's outbound
/// datagrams are wrapped as version-2 TYPE_KCP_PAYLOAD packets and sent through
/// the same socket; all datagrams received on that type are demultiplexed by
/// the leading 4-byte conv and fed into KcpStream::Feed().
class UVPP_API P2pKcpTransport final : public std::enable_shared_from_this<P2pKcpTransport> {
 public:
  ~P2pKcpTransport();

  P2pKcpTransport(const P2pKcpTransport&) = delete;
  P2pKcpTransport& operator=(const P2pKcpTransport&) = delete;

  const std::shared_ptr<KcpStream>& stream() const noexcept { return stream_; }
  std::uint32_t conv() const noexcept;
  Endpoint peer_endpoint() const;
  KcpMigrationStats migration_stats() const;
  P2pKcpFecStats fec_stats() const noexcept;
  bool fec_enabled() const noexcept { return fec_decoder_ != nullptr; }
  std::size_t WriteQueueSize() const noexcept;

 private:
  friend class P2pKcpHub;
  P2pKcpTransport(std::shared_ptr<P2pKcpHub> hub, std::shared_ptr<KcpStream> stream)
      : hub_(std::move(hub)), stream_(std::move(stream)) {}
  void Feed(const Endpoint& from, std::span<const std::uint8_t> datagram);
  Result<std::vector<std::string>> FeedFec(const Endpoint& from,
                                           std::span<const std::uint8_t> body);

  std::shared_ptr<P2pKcpHub> hub_;
  std::shared_ptr<KcpStream> stream_;
  std::uint64_t udp_session_id_ = 0;
  bool fec_enabled_ = false;
  P2pKcpFecOptions fec_options_{};
  std::shared_ptr<KcpAuthProvider> fec_provider_;
  std::string fec_session_token_;
  std::unique_ptr<P2pKcpFecDecoder> fec_decoder_;
  std::vector<std::string> fec_pending_;
  std::uint32_t fec_next_group_id_ = 1;
  std::uint64_t fec_pending_since_ns_ = 0;
  P2pKcpFecStats fec_out_stats_{};
};

/// Owns the TYPE_KCP_PAYLOAD sink of one UdpMainSocket and multiple sessions.
class UVPP_API P2pKcpHub final : public std::enable_shared_from_this<P2pKcpHub> {
 public:
  static Result<std::shared_ptr<P2pKcpHub>> Create(Loop* loop,
                                                   std::shared_ptr<UdpMainSocket> socket);
  ~P2pKcpHub();

  P2pKcpHub(const P2pKcpHub&) = delete;
  P2pKcpHub& operator=(const P2pKcpHub&) = delete;

  /// Opens one authenticated/PlainTag KCP session on the shared socket.
  Result<std::shared_ptr<P2pKcpTransport>> Open(P2pKcpOptions options);

  std::size_t session_count() const noexcept;
  Loop* loop() const noexcept { return loop_; }
  P2pKcpHubStats stats() const noexcept { return stats_; }

 private:
  friend class P2pKcpTransport;
  P2pKcpHub(Loop* loop, std::shared_ptr<UdpMainSocket> socket)
      : loop_(loop), socket_(std::move(socket)) {}
  void Feed(const Endpoint& from, std::span<const std::uint8_t> packet);
  int SendKcpDatagram(std::uint32_t conv, const Endpoint& to,
                      std::span<const std::uint8_t> datagram);
  void FlushFec(P2pKcpTransport& transport, const Endpoint& to);
  void FlushAllFec();
  int EnsureFecTimer();

  Loop* loop_ = nullptr;
  std::shared_ptr<UdpMainSocket> socket_;
  struct TimerOpaque;
  std::shared_ptr<TimerOpaque> fec_timer_;
  std::unordered_map<std::uint32_t, std::weak_ptr<P2pKcpTransport>> sessions_;
  P2pKcpHubStats stats_{};
};

#endif  // UVPP_HAS_P2P_NEGOTIATION && UVPP_HAS_P2P_UDP && UVPP_HAS_KCP

}  // namespace p2p
}  // namespace uvpp
