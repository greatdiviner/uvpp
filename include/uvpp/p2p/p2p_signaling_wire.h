// uvpp - Protobuf signaling-channel messages (identity/token/candidate/schedule/
// resource-index/error/keepalive) carried in UVNP v2 type 0x20..0x3F, with
// <=4KB packet fragmentation, bounded reassembly, typed error receipts,
// keepalive ping/pong mapping and a framed stream session (v4.08 / v4.10).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/go.h>
#include <uvpp/p2p/p2p_metrics.h>
#include <uvpp/p2p/p2p_negotiate.h>
#include <uvpp/p2p/p2p_wire.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <atomic>
#include <chrono>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uvpp {

namespace signaling { class Keepalive; }

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_P2P_PROTOBUF_WIRE) && UVPP_HAS_P2P_PROTOBUF_WIRE

inline constexpr std::size_t kP2pSignalingMaxMessageBytes = 1024 * 1024;
inline constexpr std::size_t kP2pSignalingMaxFragments = 256;
inline constexpr std::size_t kP2pSignalingDefaultChunkBytes = 3500;
inline constexpr std::size_t kP2pSignalingDefaultMaxPending = 64;

enum class SignalingKind : std::uint8_t {
  kIdentity = 1,
  kToken = 2,
  kCandidate = 3,
  kSchedule = 4,
  kResourceIndex = 5,
  kError = 6,
  kKeepalive = 7,
  /// v4.09 adaptive mode switch request/ack (payload = 22-byte fixed binary
  /// ModeSwitchMessage; see p2p_transport.h).
  kModeSwitch = 8,
  kModeSwitchAck = 9,
};
using P2pSignalingKind [[deprecated("use SignalingKind")]] = SignalingKind;


/// One logical signaling message.  Candidate is used by kCandidate; peer_id by
/// kIdentity; token by kToken; resource_id/payload by kResourceIndex; payload
/// additionally carries schedule/error text.
struct UVPP_API SignalingMessage {
  SignalingKind kind = SignalingKind::kIdentity;
  std::uint64_t session_id = 0;
  std::string peer_id;
  std::string token;
  std::string resource_id;
  P2pCandidate candidate;
  bool has_candidate = false;
  std::vector<Tlv> extra_tlvs;
  std::string payload;
};
using P2pSignalingMessage [[deprecated("use SignalingMessage")]] = SignalingMessage;



/// Typed kError payload (12-byte fixed header + optional bounded UTF-8 detail).
inline constexpr std::size_t kP2pSignalingErrorFixedBytes = 12;
inline constexpr std::size_t kP2pSignalingErrorDetailMaxBytes = 512;

struct UVPP_API SignalingErrorPayload {
  std::uint8_t version = 1;
  std::int32_t error_code = 0;
  std::uint16_t reason = 0;
  std::string detail;
};
using P2pSignalingErrorPayload [[deprecated("use SignalingErrorPayload")]] = SignalingErrorPayload;


UVPP_API Result<std::string> EncodeP2pSignalingErrorPayload(
    const SignalingErrorPayload& payload);
UVPP_API Result<SignalingErrorPayload> DecodeP2pSignalingErrorPayload(
    std::span<const std::uint8_t> bytes);

enum class SignalingKeepaliveKind : std::uint8_t {
  kPing = 1,
  kPong = 2,
};
using P2pSignalingKeepaliveKind [[deprecated("use SignalingKeepaliveKind")]] = SignalingKeepaliveKind;


/// Typed kKeepalive payload: QUIC still relies on native idle timeout while
/// TCP uses this application ping/pong mapping to feed Keepalive.
inline constexpr std::size_t kP2pSignalingKeepalivePayloadBytes = 16;

struct UVPP_API SignalingKeepalivePayload {
  std::uint8_t version = 1;
  SignalingKeepaliveKind kind = SignalingKeepaliveKind::kPing;
  std::uint16_t seq = 0;
  std::uint64_t nonce = 0;
};
using P2pSignalingKeepalivePayload [[deprecated("use SignalingKeepalivePayload")]] = SignalingKeepalivePayload;


UVPP_API Result<std::string> EncodeP2pSignalingKeepalivePayload(
    const SignalingKeepalivePayload& payload);
UVPP_API Result<SignalingKeepalivePayload> DecodeP2pSignalingKeepalivePayload(
    std::span<const std::uint8_t> bytes);

/// Encodes the inner SignalingMessage protobuf (without the outer envelope).
UVPP_API Result<std::string> EncodeP2pSignalingMessage(const SignalingMessage& message);
UVPP_API Result<SignalingMessage> DecodeP2pSignalingMessage(
    std::span<const std::uint8_t> bytes);

/// Encodes one UVNP v2 signaling packet (type 0x20, kUvnpFlagProtobuf, body
/// = SignalingEnvelope{message_id, fragment_index, fragment_count, chunk}).
/// The complete packet is guaranteed <= 4096 bytes; otherwise UV_E2BIG.
UVPP_API Result<std::string> EncodeP2pSignalingFragment(
    std::uint64_t session_id, std::uint32_t message_id, std::uint32_t fragment_index,
    std::uint32_t fragment_count, std::span<const std::uint8_t> chunk);

struct UVPP_API SignalingFragmentOptions {
  /// 0 = automatically allocated monotonically increasing id.
  std::uint32_t message_id = 0;
  /// Maximum inner chunk bytes per fragment; the encoder still enforces the
  /// complete 4096-byte packet ceiling.
  std::size_t max_chunk_bytes = kP2pSignalingDefaultChunkBytes;
};
using P2pSignalingFragmentOptions [[deprecated("use SignalingFragmentOptions")]] = SignalingFragmentOptions;


/// Serializes and fragments one logical message into complete UVNP packets.
UVPP_API Result<std::vector<std::string>> FragmentP2pSignalingMessage(
    std::uint64_t session_id, const SignalingMessage& message,
    SignalingFragmentOptions options = {});

/// Reassembles fragmented messages per (session_id, message_id).  Bounded:
/// max_message_bytes, max_fragments per message and max_pending messages.
class UVPP_API SignalingReassembler {
 public:
  explicit SignalingReassembler(
      std::size_t max_message_bytes = kP2pSignalingMaxMessageBytes,
      std::size_t max_fragments = kP2pSignalingMaxFragments,
      std::size_t max_pending = kP2pSignalingDefaultMaxPending);

  /// Feeds one complete UVNP signaling packet.  Returns the decoded message
  /// when the final fragment completed the set; std::nullopt while waiting.
  Result<std::optional<SignalingMessage>> AddPacket(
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
using P2pSignalingReassembler [[deprecated("use SignalingReassembler")]] = SignalingReassembler;


struct UVPP_API SignalingChannelStats {
  std::uint64_t messages_sent = 0;
  std::uint64_t messages_received = 0;
  std::uint64_t fragments_sent = 0;
  std::uint64_t fragments_received = 0;
  std::uint64_t keepalive_pings_sent = 0;
  std::uint64_t keepalive_pongs_sent = 0;
  std::uint64_t keepalive_pongs_received = 0;
  std::uint64_t errors_sent = 0;
  std::uint64_t errors_received = 0;
  std::uint64_t malformed_packets = 0;
};
using P2pSignalingChannelStats [[deprecated("use SignalingChannelStats")]] = SignalingChannelStats;


struct UVPP_API SignalingChannelOptions {
  std::size_t max_chunk_bytes = kP2pSignalingDefaultChunkBytes;
  /// Automatically answer an inbound keepalive Ping with a Pong before
  /// returning control to Receive().
  bool auto_reply_keepalive = true;
  /// Touch (or OnPong, for Pong) the optional Keepalive on valid
  /// inbound control traffic.
  bool touch_keepalive = true;
  std::chrono::milliseconds keepalive_interval{15000};
  /// 0 lets the fragment encoder allocate a monotonically increasing id.
  std::uint32_t first_message_id = 0;
  EventCallback observer;
};
using P2pSignalingChannelOptions [[deprecated("use SignalingChannelOptions")]] = SignalingChannelOptions;


/// Framed signaling session over one already-secure stream (the winner of
/// QUIC-TLS / TCP-TLS racing).  On the byte stream every packet is framed by
/// the 20-byte UVNP common header (its body_len makes the stream boundary
/// unambiguous), and each logical SignalingMessage is split into <=4KB packets
/// using SignalingEnvelope and reassembled with SignalingReassembler.
class UVPP_API SignalingChannel final
    : public std::enable_shared_from_this<SignalingChannel> {
 public:
  static Result<std::shared_ptr<SignalingChannel>> Create(
      Loop* loop, std::shared_ptr<Stream> stream, std::uint64_t session_id,
      SignalingChannelOptions options = {});

  SignalingChannel(const SignalingChannel&) = delete;
  SignalingChannel& operator=(const SignalingChannel&) = delete;
  ~SignalingChannel();

  Loop* loop() const noexcept { return loop_; }
  std::uint64_t session_id() const noexcept { return session_id_; }
  const std::shared_ptr<Stream>& stream() const noexcept { return stream_; }
  const SignalingChannelStats& stats() const noexcept { return stats_; }

  /// Serializes and writes one logical message (safe for concurrent senders on
  /// the same loop; writes are serialized with a coroutine Mutex).
  Task<Result<void>> Send(const SignalingMessage& message, CancelToken token = {});
  /// Builds and sends a typed kError receipt (fixed 12B header + detail).
  Task<Result<void>> SendError(std::int32_t error_code, std::uint16_t reason = 0,
                               std::string_view detail = {}, CancelToken token = {});
  /// Sends a typed keepalive Ping/Pong and returns the payload that went out.
  Task<Result<SignalingKeepalivePayload>> SendKeepalive(
      SignalingKeepaliveKind kind, std::uint16_t seq, std::uint64_t nonce = 0,
      CancelToken token = {});
  /// Reads the next non-keepalive logical message.  Keepalive Ping/Pong is
  /// handled in place (Pong reply + Keepalive touch) and skipped;
  /// std::nullopt means the stream returned UV_EOF cleanly.
  Task<Result<std::optional<SignalingMessage>>> Receive(CancelToken token = {});
  /// Periodic application ping loop for TCP signalling; cancelled via token or
  /// Close().
  Task<Result<void>> RunKeepalive(CancelToken token = {});

  void SetKeepalive(std::shared_ptr<signaling::Keepalive> keepalive);
  void SetObserver(EventCallback observer);
  /// Idempotent; closes the underlying stream.
  void Close() noexcept;

 private:
  SignalingChannel(Loop* loop, std::shared_ptr<Stream> stream,
                      std::uint64_t session_id, SignalingChannelOptions options);
  static void Emit(const EventCallback& callback, ObservedEvent event);

  Loop* loop_ = nullptr;
  std::shared_ptr<Stream> stream_;
  std::uint64_t session_id_ = 0;
  SignalingChannelOptions options_;
  SignalingReassembler reassembler_;
  std::shared_ptr<Mutex> write_mutex_;
  std::shared_ptr<signaling::Keepalive> keepalive_;
  SignalingChannelStats stats_{};
  std::atomic<std::uint32_t> next_message_id_{1};
  std::atomic<bool> closed_{false};
};
using P2pSignalingChannel [[deprecated("use SignalingChannel")]] = SignalingChannel;



#endif  // UVPP_HAS_P2P_NEGOTIATION && UVPP_HAS_P2P_PROTOBUF_WIRE

}  // namespace uvpp
