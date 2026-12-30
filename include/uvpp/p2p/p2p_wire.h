// uvpp - UVNP v2 wire formats: single common header, fixed Binder/Probe packets
// and a minimal built-in proto3 wire codec for P2P negotiation payloads.
//
// Design: docs/PLAN-P2P-UNIFIED-NEGOTIATION.md §2.3 / §9 / §10 (v4.07).
//
// Thread-safety: all value types are plain data; encoding/decoding is stateless.
// No libprotobuf / protoc dependency: only the proto3 wire subset needed by the
// frozen contract in docs/PROTOBUF.md is implemented, with hard limits on every
// length, varint and nesting step.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/p2p/p2p_negotiate.h>
#include <uvpp/core/result.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace uvpp {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

inline constexpr std::uint8_t kUvnpVersionLegacy = 1;  ///< v4.06 TLV body
inline constexpr std::uint8_t kUvnpVersion2 = 2;       ///< v4.07 Protobuf / fixed body
inline constexpr std::size_t kUvnpHeaderBytes = 20;
inline constexpr std::size_t kUvnpMaxBinderBytes = 64;
inline constexpr std::size_t kUvnpMinBinderBytes = 24;
inline constexpr std::size_t kUvnpBinderBodyBytes = 24;
inline constexpr std::size_t kUvnpMaxProbeBytes = 1200;
inline constexpr std::size_t kUvnpProbeFixedBytes = 40;
inline constexpr std::size_t kUvnpProbeMacBytes = 16;
inline constexpr std::size_t kUvnpMaxNegotiateBytes = 1200;
inline constexpr std::size_t kUvnpMaxSignalingBytes = 4096;
inline constexpr std::size_t kUvnpMaxDatagramBytes = 65507;
inline constexpr std::uint32_t kUvnpMaxPayloadField = 16u * 1024u * 1024u;

// Data plane prefix (KCP / QUIC payloads only): `0xA5 | type | payload`.
//
// The value 0xA5 is not arbitrary.  Standard STUN never starts a datagram above
// 0x3F (the message type's top two bits are 00), a QUIC short header always has
// 0x40 set with 0x80 clear (0x40..0x7F), and a QUIC long header has both set
// (0xC0..0xFF).  That leaves 0x80..0xBF - a band RFC 9000 declares invalid - as
// the only byte that can never collide with STUN, with raw QUIC, or with the 4
// byte "UVNP" control magic.  0xA5 falls inside it.
//
// The prefix deliberately carries nothing else: no version, no session id, no
// body length.  A UDP datagram's boundary is its length, and the inner protocol
// already owns the multiplexing key (KCP's 64-bit conv, QUIC's connection id)
// and its own length fields.  Keeping the prefix at two bytes is what buys the
// 18 bytes per datagram that the old 20-byte common header spent, and it makes
// the dispatcher a single byte compare instead of a header parse.
inline constexpr std::uint8_t kUvnpDataPrefix = 0xA5;
inline constexpr std::size_t kUvnpDataHeaderBytes = 2;

/// UDP private protocol message types (version=2).  Version=1 reinterpreted the
/// same byte as MessageType (1..6), so dispatch is version-aware.
enum class UvnpMsgType : std::uint8_t {
  kBinder = 0x01,
  kProbePing = 0x02,
  kP2pNegotiate = 0x03,
  kKcpPayload = 0x04,
  kQuicPayload = 0x05,
  kSignalingFirst = 0x20,
  kSignalingLast = 0x3F,
};

/// Header flag bits (version=2).  Version=1 uses kP2pMsgFlag* instead.
enum : std::uint16_t {
  kUvnpFlagProtobuf = 1u << 0,
  kUvnpFlagCritical = 1u << 1,
  kUvnpFlagResponse = 1u << 2,
  kUvnpFlagNomination = 1u << 3,
  kUvnpFlagRelay = 1u << 4,
  kUvnpFlagTrickle = 1u << 5,
  kUvnpFlagAuthenticated = 1u << 6,
  kUvnpFlagKnownMask = kUvnpFlagProtobuf | kUvnpFlagCritical | kUvnpFlagResponse |
                       kUvnpFlagNomination | kUvnpFlagRelay | kUvnpFlagTrickle |
                       kUvnpFlagAuthenticated,
};

struct UVPP_API UvnpHeader {
  std::uint8_t version = kUvnpVersion2;
  std::uint8_t type = 0;  ///< UvnpMsgType for v2, MessageType for v1.
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  std::uint32_t body_len = 0;
};

/// True when the first four bytes are the standard STUN magic cookie
/// (0x2112A442 in network byte order).  The UDP dispatcher checks this before
/// attempting to parse a private UVNP header.
UVPP_API bool UvnpIsStunMagic(std::span<const std::uint8_t> bytes) noexcept;
UVPP_API bool UvnpIsKnownMsgType(std::uint8_t type) noexcept;
UVPP_API bool UvnpIsSignalingMsgType(std::uint8_t type) noexcept;

/// Parses and validates the 20-byte common header.  Enforces magic, version,
/// version-specific flag masks, version-1 type range, and exact body length.
/// Unknown version / unknown flags fail closed with UV_ENOTSUP.
UVPP_API Result<UvnpHeader> ParseUvnpHeader(std::span<const std::uint8_t> bytes);

/// Encodes a version-2 private packet around |body|.  Enforces per-type size
/// limits.  Version-1 packets are produced by EncodeP2p* in p2p_negotiate.h.
UVPP_API Result<std::string> EncodeUvnpPacket(UvnpMsgType type, std::uint64_t session_id,
                                              std::uint16_t flags,
                                              std::span<const std::uint8_t> body);

// --- Data plane (2-byte prefix) --------------------------------------------

/// True for the message types that travel behind the 2-byte data prefix:
/// `kKcpPayload` and `kQuicPayload`.
UVPP_API bool UvnpIsDataPayloadType(std::uint8_t type) noexcept;

/// True when |bytes| starts with |kUvnpDataPrefix|.  Does not check the type
/// byte or a minimum body: callers that dispatch on it must do both.
UVPP_API bool UvnpIsDataPrefix(std::span<const std::uint8_t> bytes) noexcept;

/// Encodes `0xA5 | type | body` - the whole outer header of the data plane.
/// Rejects non-data types (use `EncodeUvnpPacket` for those), an empty body, and
/// anything that would exceed one datagram.
UVPP_API Result<std::string> EncodeUvnpDataPacket(UvnpMsgType type,
                                                  std::span<const std::uint8_t> body);

/// Fixed-binary hole-punching "binder" packet (24..64 bytes total, not Protobuf).
struct UVPP_API UvnpBinderMessage {
  std::uint64_t session_id = 0;
  std::uint16_t flags = 0;
  std::uint64_t txid = 0;
  std::uint64_t challenge = 0;
  std::uint32_t priority = 0;
  std::uint32_t nonce = 0;
};

UVPP_API Result<std::string> EncodeUvnpBinder(const UvnpBinderMessage& binder);
UVPP_API Result<UvnpBinderMessage> DecodeUvnpBinder(std::span<const std::uint8_t> packet);

/// Fixed-structure link probe (Ping; set kUvnpFlagResponse for Pong).  The
/// optional |payload| is opaque padding for PMTU probing so the whole packet
/// never exceeds 1200 bytes.  A trailing 16-byte MAC is required when the
/// authenticated flag is set.
struct UVPP_API UvnpProbeMessage {
  std::uint64_t session_id = 0;
  std::uint16_t flags = 0;
  std::uint32_t path_id = 0;
  std::uint64_t txid = 0;
  std::uint64_t challenge = 0;
  std::uint32_t priority = 0;
  std::uint32_t ttl_ms = 3000;
  std::uint32_t seq = 0;
  std::uint32_t sent_ms = 0;
  std::string payload;
  std::array<std::uint8_t, kUvnpProbeMacBytes> mac{};
  bool has_mac = false;
};

UVPP_API Result<std::string> EncodeUvnpProbe(const UvnpProbeMessage& probe,
                                             std::span<const std::uint8_t> mac);
UVPP_API Result<UvnpProbeMessage> DecodeUvnpProbe(std::span<const std::uint8_t> packet);

/// Bytes covered by the k_path MAC: the complete packet up to, but excluding,
/// the trailing 16-byte MAC.  Works for both Ping and Pong packets.
UVPP_API Result<std::span<const std::uint8_t>> UvnpProbeMacInput(
    std::span<const std::uint8_t> packet) noexcept;

#if defined(UVPP_HAS_P2P_PROTOBUF_WIRE) && UVPP_HAS_P2P_PROTOBUF_WIRE

/// Minimal proto3 wire subset: varint, fixed32/64, length-delimited, unknown
/// field skipping.  Groups (wire types 3/4) and field number 0 are rejected.
enum class ProtoWireType : std::uint8_t {
  kVarint = 0,
  kFixed64 = 1,
  kLengthDelimited = 2,
  kFixed32 = 5,
};

class UVPP_API ProtoWriter {
 public:
  explicit ProtoWriter(std::size_t max_bytes = kUvnpMaxNegotiateBytes - kUvnpHeaderBytes);

  Result<void> WriteVarint(std::uint32_t field, std::uint64_t value);
  Result<void> WriteFixed32(std::uint32_t field, std::uint32_t value);
  Result<void> WriteFixed64(std::uint32_t field, std::uint64_t value);
  Result<void> WriteBytes(std::uint32_t field, std::span<const std::uint8_t> value);
  Result<void> WriteString(std::uint32_t field, std::string_view value);

  const std::string& bytes() const noexcept { return out_; }
  std::string TakeBytes() noexcept { return std::move(out_); }
  std::size_t size() const noexcept { return out_.size(); }

 private:
  Result<void> WriteTag(std::uint32_t field, ProtoWireType type);

  std::string out_;
  std::size_t max_bytes_;
};

class UVPP_API ProtoReader {
 public:
  explicit ProtoReader(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {}

  bool empty() const noexcept { return pos_ >= bytes_.size(); }
  std::size_t remaining() const noexcept { return bytes_.size() - pos_; }

  /// Reads the next tag.  Returns UV_EOF when the buffer is exhausted.
  Result<void> ReadTag(std::uint32_t* field, ProtoWireType* type);
  Result<std::uint64_t> ReadVarint();
  Result<std::uint32_t> ReadFixed32();
  Result<std::uint64_t> ReadFixed64();
  Result<std::span<const std::uint8_t>> ReadBytes();
  /// Skips the value of the current field according to |type|.
  Result<void> SkipField(ProtoWireType type);

 private:
  std::span<const std::uint8_t> bytes_;
  std::size_t pos_ = 0;
};

/// Encodes a negotiation message as a version-2 TYPE_P2P_NEGOTIATE packet
/// (Protobuf NegotiateEnvelope body, total <= 1200 bytes).
UVPP_API Result<std::string> EncodeUvnpNegotiationPacket(const NegotiationMessage& message,
                                                         std::uint16_t flags = 0);

/// Decodes a full UVNP packet carrying negotiation data: version 1 (v4.06 TLV,
/// delegated to DecodeP2pMessage) or version 2 (Protobuf).  Unknown version,
/// flags or a non-negotiation type fail closed.
UVPP_API Result<NegotiationMessage> DecodeUvnpNegotiationPacket(
    std::span<const std::uint8_t> packet);

/// Peeks the inner negotiation message type from a full v1 or v2 packet.
UVPP_API Result<MessageType> PeekUvnpNegotiationType(std::span<const std::uint8_t> packet);

#endif  // UVPP_HAS_P2P_PROTOBUF_WIRE

#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace uvpp