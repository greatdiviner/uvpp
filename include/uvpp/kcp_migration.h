// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/endpoint.h>
#include <uvpp/export.h>
#include <uvpp/result.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

namespace uvpp {

/// Fixed plaintext business-packet prefix: outer conv (4) + session_tag (4).
/// The outer conv keeps `KcpListener`/`p2p::Socket` demultiplexing unchanged;
/// the tag is the negotiated 4-byte value and never changes during migration.
inline constexpr std::size_t kKcpPlainTagHeaderSize = 8;

/// Fixed ciphertext envelope prefix: outer conv (4) + "UVKE" (4) +
/// version (1) + flags (1) + reserved (2), followed by provider-sealed bytes.
inline constexpr std::size_t kKcpEncryptedHeaderSize = 12;

/// Configuration for KCP data-plane authentication and optional plaintext
/// Tag-based auto-migration. Ciphertext is always preferred when `payload_auth`
/// is true; `kcp_plain_auto_migrate` applies only when `payload_auth` is false.
struct KcpMigrationOptions {
  /// Public networks MUST keep this false. Plaintext Tag migration only guards
  /// against accidental conv collisions/scanners; it is not authentication.
  bool kcp_plain_auto_migrate = false;
  /// Minimum interval between two successful address migrations on one session.
  std::chrono::milliseconds migrate_min_interval{2000};
  /// True: outgoing KCP datagrams are sealed by the provider and incoming raw
  /// datagrams/plaintext Tag packets cannot migrate. False: plaintext mode.
  bool payload_auth = true;
  /// Bind the authenticated peer_id into the provider AAD (ciphertext path).
  bool peer_id_as_aad = true;
  /// Sliding anti-replay / receive-window size in KCP sequence numbers.
  std::uint32_t replay_window = 1024;
};

/// Authentication/encryption adapter. Implementations normally wrap AEAD
/// (AES-GCM/ChaCha20-Poly1305) or HMAC-SHA256; uvpp keeps the KCP core free of
/// TLS/OpenSSL dependencies and fails closed when this provider is missing.
///
/// `DeriveKey(session_token)` is called once at session setup. `Seal`/`Open`
/// must authenticate `aad`; `Open` returns the original KCP datagram bytes on
/// success and a negative UV error on any tampering/truncation.
class UVPP_API KcpAuthProvider {
 public:
  virtual ~KcpAuthProvider() = default;
  virtual Result<std::string> DeriveKey(std::string_view session_token) const = 0;
  virtual Result<std::string> Seal(std::span<const std::uint8_t> plaintext,
                                   std::string_view key, std::string_view aad) const = 0;
  virtual Result<std::string> Open(std::span<const std::uint8_t> sealed,
                                   std::string_view key, std::string_view aad) const = 0;
};

struct KcpMigrationStats {
  std::uint64_t secure_packets = 0;
  std::uint64_t tag_packets = 0;
  std::uint64_t plain_packets = 0;
  std::uint64_t encrypt_failed = 0;
  std::uint64_t auth_failed = 0;
  std::uint64_t malformed = 0;
  std::uint64_t window_rejected = 0;
  std::uint64_t replay_rejected = 0;
  std::uint64_t rate_limited = 0;
  /// Successful migrations by path.
  std::uint64_t migrate_secure = 0;
  std::uint64_t migrate_tag = 0;
  /// Refusals that operators need to distinguish from bad tags.
  std::uint64_t migrate_refused_plain = 0;
  std::uint64_t migrate_invalid_tag = 0;
};

/// Session identity needed by the migration state machine.
struct KcpMigrationContext {
  std::uint32_t conv = 0;
  std::string peer_id;
  std::string session_token;
  std::uint32_t session_tag = 0;
  Endpoint primary_remote;
};

/// Sliding anti-replay / receive window over KCP segment sequence numbers.
///
/// Normal traffic from the primary address is *observed* (duplicates are fine:
/// KCP retransmits the same segment when an ACK is lost). A datagram claiming a
/// new address must be *fresh*: inside [max_sn - window + 1, max_sn + window - 1]
/// and not seen before.
class UVPP_API KcpSequenceWindow {
 public:
  enum class Status { kFresh, kDuplicate, kTooOld, kTooFar };

  explicit KcpSequenceWindow(std::uint32_t window = 1024) noexcept;

  Status Check(std::uint32_t sn) const noexcept;
  void Observe(std::uint32_t sn) noexcept;
  bool CommitFresh(std::uint32_t sn) noexcept;

  std::uint32_t window() const noexcept { return window_; }
  std::uint32_t max_sn() const noexcept { return max_sn_; }
  bool initialized() const noexcept { return initialized_; }

 private:
  bool Bit(std::uint32_t age) const noexcept;
  void SetBit(std::uint32_t age) noexcept;
  void ShiftLeft(std::uint32_t delta) noexcept;

  std::uint32_t window_ = 1024;
  std::uint32_t max_sn_ = 0;
  bool initialized_ = false;
  std::vector<std::uint64_t> bits_;
};

/// Result of decoding one inbound business datagram.
struct KcpIncomingPacket {
  bool deliver = false;
  bool migrated = false;
  bool secure = false;
  bool tagged = false;
  std::uint32_t sn = 0;
  /// Unwrapped KCP datagram handed to `KcpConn::Input`.
  std::string kcp_payload;
  /// 0 when consumed (even if intentionally dropped), negative error otherwise.
  int status = 0;
};

/// Session-local data-plane codec + migration state machine.
///
/// Wire formats (all start with the 4-byte outer conv for existing listener
/// demux; the inner KCP datagram carries its own conv too):
///   raw:       <conv> <ikcp datagram>
///   plaintext: <conv> <session_tag LE32> <ikcp datagram>   (plain_auto_migrate)
///   ciphertext:<conv> "UVKE" version=1 flags=0 rsvd=0 <provider-sealed bytes>
///
/// Ciphertext never carries `session_tag` inside the authenticated payload;
/// authentication is the trust root. AAD includes protocol version, conv,
/// flags and (when `peer_id_as_aad`) peer_id. Missing provider/key fails closed.
/// Single-loop-thread use; public methods are not internally synchronized.
class UVPP_API KcpMigrationState final
    : public std::enable_shared_from_this<KcpMigrationState> {
 public:
  static Result<std::shared_ptr<KcpMigrationState>> Create(
      KcpMigrationContext context, KcpMigrationOptions options = {},
      std::shared_ptr<KcpAuthProvider> provider = nullptr);

  KcpMigrationState(const KcpMigrationState&) = delete;
  KcpMigrationState& operator=(const KcpMigrationState&) = delete;

  /// Encodes one KCP datagram for the wire (seal or prepend Tag, else copy).
  Result<std::string> EncodeOutgoing(std::span<const std::uint8_t> kcp_datagram);

  /// Decodes/authenticates one inbound datagram and applies the migration
  /// policy. `from` is compared to `primary_remote()`; `now_ms` is monotonic ms.
  KcpIncomingPacket HandleIncoming(std::span<const std::uint8_t> datagram,
                                   const Endpoint& from, std::uint64_t now_ms);

  std::uint32_t conv() const noexcept { return conv_; }
  const std::string& peer_id() const noexcept { return peer_id_; }
  std::uint32_t session_tag() const noexcept { return session_tag_; }
  const Endpoint& primary_remote() const noexcept { return primary_remote_; }
  bool payload_auth() const noexcept { return options_.payload_auth; }
  bool plain_auto_migrate() const noexcept { return options_.kcp_plain_auto_migrate; }
  bool has_migrated() const noexcept { return has_migrated_; }
  std::uint64_t migrate_last_time() const noexcept { return migrate_last_time_; }
  const KcpMigrationOptions& options() const noexcept { return options_; }
  KcpMigrationStats stats() const noexcept { return stats_; }
  const KcpSequenceWindow& rx_window() const noexcept { return rx_window_; }

 private:
  KcpMigrationState(KcpMigrationContext context, KcpMigrationOptions options,
                    std::shared_ptr<KcpAuthProvider> provider, std::string key);

  std::string BuildAad(std::uint8_t flags) const;
  bool ParseKcpHeader(std::span<const std::uint8_t> payload, std::uint32_t* sn) const noexcept;

  KcpMigrationContext context_;
  KcpMigrationOptions options_;
  std::shared_ptr<KcpAuthProvider> provider_;
  std::string session_key_;
  std::uint32_t conv_ = 0;
  std::string peer_id_;
  std::uint32_t session_tag_ = 0;
  Endpoint primary_remote_;
  bool has_migrated_ = false;
  std::uint64_t migrate_last_time_ = 0;
  KcpSequenceWindow rx_window_;
  KcpMigrationStats stats_;
};

}  // namespace uvpp

#endif  // UVPP_HAS_KCP_CONV_MIGRATION
