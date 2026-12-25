// uvpp - Protobuf signaling-channel messages (identity/token/candidate/schedule/
// resource-index/error/keepalive) carried in UVNP v2 type 0x20..0x3F, with
// <=4KB packet fragmentation and bounded reassembly (v4.08).

#pragma once

#include <uvpp/export.h>
#include <uvpp/p2p_negotiate.h>
#include <uvpp/p2p_wire.h>
#include <uvpp/result.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace uvpp {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_P2P_PROTOBUF_WIRE) && UVPP_HAS_P2P_PROTOBUF_WIRE

inline constexpr std::size_t kP2pSignalingMaxMessageBytes = 1024 * 1024;
inline constexpr std::size_t kP2pSignalingMaxFragments = 256;
inline constexpr std::size_t kP2pSignalingDefaultChunkBytes = 3500;
inline constexpr std::size_t kP2pSignalingDefaultMaxPending = 64;

enum class P2pSignalingKind : std::uint8_t {
  kIdentity = 1,
  kToken = 2,
  kCandidate = 3,
  kSchedule = 4,
  kResourceIndex = 5,
  kError = 6,
  kKeepalive = 7,
  /// v4.09 adaptive mode switch request/ack (payload = 22-byte fixed binary
  /// P2pModeSwitchMessage; see p2p_transport.h).
  kModeSwitch = 8,
  kModeSwitchAck = 9,
};

/// One logical signaling message.  Candidate is used by kCandidate; peer_id by
/// kIdentity; token by kToken; resource_id/payload by kResourceIndex; payload
/// additionally carries schedule/error text.
struct UVPP_API P2pSignalingMessage {
  P2pSignalingKind kind = P2pSignalingKind::kIdentity;
  std::uint64_t session_id = 0;
  std::string peer_id;
  std::string token;
  std::string resource_id;
  P2pCandidate candidate;
  bool has_candidate = false;
  std::vector<P2pTlv> extra_tlvs;
  std::string payload;
};

/// Encodes the inner SignalingMessage protobuf (without the outer envelope).
UVPP_API Result<std::string> EncodeP2pSignalingMessage(const P2pSignalingMessage& message);
UVPP_API Result<P2pSignalingMessage> DecodeP2pSignalingMessage(
    std::span<const std::uint8_t> bytes);

/// Encodes one UVNP v2 signaling packet (type 0x20, kUvnpFlagProtobuf, body
/// = SignalingEnvelope{message_id, fragment_index, fragment_count, chunk}).
/// The complete packet is guaranteed <= 4096 bytes; otherwise UV_E2BIG.
UVPP_API Result<std::string> EncodeP2pSignalingFragment(
    std::uint64_t session_id, std::uint32_t message_id, std::uint32_t fragment_index,
    std::uint32_t fragment_count, std::span<const std::uint8_t> chunk);

struct UVPP_API P2pSignalingFragmentOptions {
  /// 0 = automatically allocated monotonically increasing id.
  std::uint32_t message_id = 0;
  /// Maximum inner chunk bytes per fragment; the encoder still enforces the
  /// complete 4096-byte packet ceiling.
  std::size_t max_chunk_bytes = kP2pSignalingDefaultChunkBytes;
};

/// Serializes and fragments one logical message into complete UVNP packets.
UVPP_API Result<std::vector<std::string>> FragmentP2pSignalingMessage(
    std::uint64_t session_id, const P2pSignalingMessage& message,
    P2pSignalingFragmentOptions options = {});

/// Reassembles fragmented messages per (session_id, message_id).  Bounded:
/// max_message_bytes, max_fragments per message and max_pending messages.
class UVPP_API P2pSignalingReassembler {
 public:
  explicit P2pSignalingReassembler(
      std::size_t max_message_bytes = kP2pSignalingMaxMessageBytes,
      std::size_t max_fragments = kP2pSignalingMaxFragments,
      std::size_t max_pending = kP2pSignalingDefaultMaxPending);

  /// Feeds one complete UVNP signaling packet.  Returns the decoded message
  /// when the final fragment completed the set; std::nullopt while waiting.
  Result<std::optional<P2pSignalingMessage>> AddPacket(
      std::span<const std::uint8_t> packet);

  std::size_t pending() const noexcept { return pending_.size(); }

 private:
  struct Key {
    std::uint64_t session_id = 0;
    std::uint32_t message_id = 0;
    bool operator==(const Key& other) const noexcept {
      return session_id == other.session_id && message_id == other.message_id;
    }
  };
  struct KeyHash {
    std::size_t operator()(const Key& key) const noexcept {
      return static_cast<std::size_t>(key.session_id ^
                                      (static_cast<std::uint64_t>(key.message_id) << 32));
    }
  };
  struct Pending {
    std::uint32_t fragment_count = 0;
    std::uint32_t received = 0;
    std::size_t total_bytes = 0;
    std::vector<std::string> chunks;
  };

  std::size_t max_message_bytes_;
  std::size_t max_fragments_;
  std::size_t max_pending_;
  std::unordered_map<Key, Pending, KeyHash> pending_;
};

#endif  // UVPP_HAS_P2P_NEGOTIATION && UVPP_HAS_P2P_PROTOBUF_WIRE

}  // namespace uvpp
