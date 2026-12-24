// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/export.h>
#include <uvpp/result.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

namespace uvpp {

/// 4-byte session tag negotiated during the KCP Ping/Pong handshake.
/// Plaintext auto-migration (v4.04) uses this tag; ciphertext sessions keep it
/// bound to the context but never carry it on the wire.
constexpr std::size_t kKcpSessionTagSize = 4;

/// One active KCP session record kept by the node-wide registry.
struct KcpSessionInfo {
  std::uint32_t conv = 0;
  std::string peer_id;
  std::uint32_t session_tag = 0;
  /// Short-lived signaling token received in Ping; kept in memory for the
  /// session lifetime so KcpAuthProvider can derive the data-plane key.
  std::string session_token;
};

struct KcpConvStats {
  std::uint64_t initiator_allocated = 0;
  std::uint64_t responder_offered = 0;
  std::uint64_t confirmed = 0;
  std::uint64_t activated = 0;
  std::uint64_t released = 0;
  std::uint64_t exhausted = 0;
  std::uint64_t conflicts_peer = 0;
  std::uint64_t conflicts_pending = 0;
  std::uint64_t reconnects = 0;
  std::uint64_t expired = 0;
  std::size_t active_count = 0;
  std::size_t pending_count = 0;
};

enum class KcpConvOfferStatus {
  kReserved,          ///< conv reserved in pending_conv
  kReconnectSamePeer, ///< conv already active and peer_id matches (business decides reconnect)
  kConflictPeer,      ///< conv already active with a different peer_id
  kPending,           ///< conv already reserved by another handshake
};

struct KcpConvOffer {
  KcpConvOfferStatus status = KcpConvOfferStatus::kConflictPeer;
  std::uint16_t b = 0;
  std::uint32_t conv = 0;
};

/// Node-wide conv allocator and active/pending tables.
///
/// The invariant is intentionally narrow: each node never allocates an `a` that
/// matches an active/pending conv high 16 bits, and never allocates a `b` that
/// matches an active/pending conv low 16 bits. Cross-node collisions are caught
/// by the handshake peer_id lookup.
class UVPP_API KcpSessionRegistry final
    : public std::enable_shared_from_this<KcpSessionRegistry> {
 public:
  static Result<std::shared_ptr<KcpSessionRegistry>> Create();

  KcpSessionRegistry(const KcpSessionRegistry&) = delete;
  KcpSessionRegistry& operator=(const KcpSessionRegistry&) = delete;

  /// Increments next_a, skips active_high16 and pending high 16 values, and
  /// reserves the component in pending_a. Scans at most 65536 candidates.
  Result<std::uint16_t> AllocateInitiator(std::uint64_t now_ms, std::uint64_t timeout_ms);

  /// Releases a pending initiator `a` (handshake failed before Confirm).
  void ReleaseInitiator(std::uint16_t a);

  /// Initiator receives PONG(accept=1): computes `(a << 16) | b`, checks active
  /// and pending tables, and reserves the full conv in pending_conv.
  Result<KcpConvOffer> ConfirmInitiator(std::uint16_t a, std::uint16_t b, std::string peer_id,
                                        std::uint64_t now_ms);

  /// Responder receives Ping: selects next free b (at most 65536 candidates),
  /// checks active_low16 / pending lows / full conv, and reserves pending_conv.
  Result<KcpConvOffer> OfferResponder(std::uint16_t a, std::string peer_id,
                                      std::uint64_t now_ms, std::uint64_t timeout_ms);

  /// Moves a pending conv into the active set and records peer_id/session_tag
  /// (plus the signaling token for data-plane key derivation when provided).
  Result<void> Activate(std::uint32_t conv, std::string peer_id, std::uint32_t session_tag,
                        std::string session_token = {});

  /// Activates a conv agreed out-of-band (e.g. UVNP P2P commit) without a KCP
  /// handshake reservation. Rejects component or full-conv collisions with any
  /// active/pending session; an identical active conv+peer is idempotent.
  Result<void> ActivateNegotiated(std::uint32_t conv, std::string peer_id,
                                  std::uint32_t session_tag, std::string session_token = {});

  /// Idempotent release: removes conv from active/pending sets and both 16-bit
  /// component sets so the tag/components can never be reused by the dead session.
  void ReleaseConv(std::uint32_t conv);

  /// Removes every active and pending entry (used when a node/listener shuts down).
  void ReleaseAll();

  /// Expires pending handshakes older than timeout_ms. timeout_ms == 0 disables.
  std::size_t SweepExpired(std::uint64_t now_ms, std::uint64_t timeout_ms);

  bool IsActive(std::uint32_t conv) const;
  bool IsPending(std::uint32_t conv) const;
  bool HasActiveHigh(std::uint16_t a) const;
  bool HasActiveLow(std::uint16_t b) const;
  std::size_t ActiveCount() const;
  std::size_t PendingCount() const;
  std::optional<KcpSessionInfo> FindActive(std::uint32_t conv) const;
  KcpConvStats stats() const;

 private:
  KcpSessionRegistry() = default;

  struct PendingRecord {
    std::uint16_t a = 0;
    std::uint16_t b = 0;
    std::string peer_id;
    std::uint64_t created_ms = 0;
  };
  struct ActiveRecord {
    std::string peer_id;
    std::uint32_t session_tag = 0;
    std::string session_token;
  };

  mutable std::mutex mu_;
  std::unordered_set<std::uint32_t> active_conv_;
  std::unordered_set<std::uint16_t> active_high16_;
  std::unordered_set<std::uint16_t> active_low16_;
  std::unordered_map<std::uint32_t, PendingRecord> pending_conv_;
  std::unordered_set<std::uint16_t> pending_high16_;
  std::unordered_set<std::uint16_t> pending_low16_;
  std::unordered_map<std::uint16_t, std::uint64_t> pending_a_;
  std::unordered_map<std::uint32_t, ActiveRecord> active_;
  std::uint16_t next_a_ = 1;
  std::uint16_t next_b_ = 1;
  KcpConvStats stats_;

  std::size_t SweepExpiredLocked(std::uint64_t now_ms, std::uint64_t timeout_ms);
};

/// KCP handshake control datagram (Ping/Pong), distinct from ikcp datagrams and
/// the 8-byte `conv + "uvpp"` FIN marker.
struct UVPP_API KcpControlMessage {
  enum class Type : std::uint8_t { kPing = 1, kPong = 2 };

  Type type = Type::kPing;
  bool accept = false;
  std::uint16_t a = 0;
  std::uint16_t b = 0;
  /// Raw 4-byte tag as a little-endian uint32; every 32-bit value (including 0)
  /// is legal because the field is binary.
  std::uint32_t session_tag = 0;
  std::uint64_t challenge = 0;
  std::string peer_id;
  std::string session_token;
  std::string signature;
};

bool IsKcpControl(std::span<const std::uint8_t> datagram) noexcept;
Result<std::string> EncodeKcpControl(const KcpControlMessage& message);
Result<KcpControlMessage> DecodeKcpControl(std::span<const std::uint8_t> datagram);

/// Optional signature/MAC provider for Ping/Pong. Null provider means the legacy
/// "no signaling signature configured" path; when present, Sign and Verify are
/// both required and any failure drops the control datagram.
class UVPP_API KcpControlAuthenticator {
 public:
  virtual ~KcpControlAuthenticator() = default;
  virtual Result<void> Sign(KcpControlMessage* message) const = 0;
  virtual Result<void> Verify(const KcpControlMessage& message) const = 0;
};

struct KcpConvOptions {
  /// New handshake must be explicitly opt-in so raw legacy peers keep working.
  bool enable_conv_negotiation = false;
  std::chrono::milliseconds handshake_timeout{3000};
  std::shared_ptr<KcpControlAuthenticator> authenticator;
};

/// Result of feeding one control datagram to a negotiator (or of an internal step).
struct KcpHandshakeReply {
  bool send_control = false;
  std::string control_datagram;
  bool established = false;
  bool reconnect = false;
  std::uint32_t conv = 0;
  std::uint32_t session_tag = 0;
  /// 0 on success/ignored duplicate, negative libuv-style error otherwise.
  int status = 0;
  std::string peer_id;
};

/// Socket-agnostic Ping/Pong state machine. The caller only sends the encoded
/// `control_datagram` back to the source address; no allocation or file I/O is
/// performed here. All handshake state is bounded by handshake_timeout.
class UVPP_API KcpConvNegotiator final
    : public std::enable_shared_from_this<KcpConvNegotiator> {
 public:
  static Result<std::shared_ptr<KcpConvNegotiator>> Create(
      std::shared_ptr<KcpSessionRegistry> registry, KcpConvOptions options = {});

  KcpConvNegotiator(const KcpConvNegotiator&) = delete;
  KcpConvNegotiator& operator=(const KcpConvNegotiator&) = delete;

  /// Initiator step 1: allocate `a`, draw a CSPRNG 4-byte session_tag and
  /// challenge, build Ping. Returns the encoded Ping datagram.
  Result<std::string> BeginInitiator(std::string peer_id, std::string session_token,
                                     std::uint64_t now_ms);

  /// Handles one Ping or Pong control datagram. Malformed/unknown/auth-failed
  /// datagrams are dropped with a negative status and send_control=false.
  KcpHandshakeReply HandleControl(std::span<const std::uint8_t> datagram, std::uint64_t now_ms);

  /// Expires pending initiator handshakes and registry pending entries.
  std::size_t SweepExpired(std::uint64_t now_ms);

  /// Aborts the pending initiator handshake identified by `a` and releases its
  /// registry component. Used by dial timeouts/cancellation; idempotent.
  void CancelInitiator(std::uint16_t a);

  std::shared_ptr<KcpSessionRegistry> registry() const noexcept { return registry_; }
  const KcpConvOptions& options() const noexcept { return options_; }
  KcpConvStats stats() const;

 private:
  KcpConvNegotiator(std::shared_ptr<KcpSessionRegistry> registry, KcpConvOptions options);

  struct PendingInit {
    std::uint16_t a = 0;
    std::uint32_t session_tag = 0;
    std::string peer_id;
    std::string session_token;
    std::uint64_t deadline_ms = 0;
  };

  std::uint64_t TimeoutMs() const noexcept;
  KcpHandshakeReply HandlePing(const KcpControlMessage& ping, std::uint64_t now_ms);
  KcpHandshakeReply HandlePong(const KcpControlMessage& pong, std::uint64_t now_ms);
  Result<void> Authenticate(KcpControlMessage* message, bool sign) const;

  std::shared_ptr<KcpSessionRegistry> registry_;
  KcpConvOptions options_;
  mutable std::mutex mu_;
  std::unordered_map<std::uint64_t, PendingInit> pending_;
};

}  // namespace uvpp

#endif  // UVPP_HAS_KCP_CONV_MIGRATION
