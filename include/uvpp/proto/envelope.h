// uvpp - shared Protobuf control-plane envelope (uvpp.v1, protobuf-lite).
//
// SPDX-License-Identifier: MIT
//
// One schema tree for every PCDN backend service and the signaling control
// plane: proto/uvpp/v1/{common,envelope}.proto. Two nested levels:
//
//   Envelope      { EnvelopeHeader header; bytes payload; }   // routing / reliability
//   ModulePacket  { ModuleHeader   header; bytes payload; }   // module / tenant / idempotency
//
// This header exposes the generated lite message types plus the shared
// validation/limit rules so every service enforces the same caps. See
// docs/PLAN-PROTOBUF.md §2/§4 for the contract.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/features.h>

#if UVPP_HAS_PROTOBUF
#include <uvpp/core/result.h>
#include <uvpp/v1/envelope.pb.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace proto {

// ---------------------------------------------------------------------------
// Wire contract constants (frozen together with proto/uvpp/v1/*.proto)
// ---------------------------------------------------------------------------
inline constexpr std::uint32_t kWireVersion = 1;
inline constexpr std::uint32_t kPayloadEncodingProtobuf = 0;
/// Per-frame hard cap shared by every control-plane message (4 MiB).
inline constexpr std::size_t kMaxEnvelopeBytes = 4u << 20;
/// Protobuf nesting cap (Envelope -> ModulePacket -> business message is depth 2).
inline constexpr int kMaxNestingDepth = 8;
inline constexpr std::size_t kMaxTraceIdBytes = 64;
inline constexpr std::size_t kMaxTenantIdBytes = 64;
inline constexpr std::size_t kMaxMsgNameBytes = 128;
inline constexpr std::size_t kMaxClientMsgIdBytes = 128;
inline constexpr std::size_t kMaxExtEntries = 256;
inline constexpr std::size_t kMaxExtKeyBytes = 64;
inline constexpr std::size_t kMaxExtValueBytes = 256;

/// EnvelopeHeader.flags bits (frozen).
namespace envelope_flags {
inline constexpr std::uint32_t kAckRequired = 0x01;
inline constexpr std::uint32_t kResponse = 0x02;
inline constexpr std::uint32_t kReliable = 0x04;
inline constexpr std::uint32_t kControl = 0x08;
}  // namespace envelope_flags

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------
/// Validate an L1 envelope header:
///   * wire_version != kWireVersion / payload_encoding != 0 / unknown enum -> UV_ENOTSUP
///   * MODULE_UNSPECIFIED / msg_type == 0                                   -> UV_EINVAL
///   * over-long trace_id or unknown flag bits are ignored (flags are open)
///   * over-long string / over-limit ext entries                            -> UV_EMSGSIZE
UVPP_API Result<void> Validate(const v1::EnvelopeHeader& header);

/// Validate an L2 module header:
///   * unknown enum -> UV_ENOTSUP, MODULE_UNSPECIFIED -> UV_EINVAL
///   * empty msg_name -> UV_EINVAL
///   * over-long tenant_id / msg_name / client_msg_id / ext -> UV_EMSGSIZE
UVPP_API Result<void> Validate(const v1::ModuleHeader& header);

// ---------------------------------------------------------------------------
// Encode / decode
// ---------------------------------------------------------------------------
/// Validate then serialize; total size > kMaxEnvelopeBytes -> UV_EMSGSIZE.
UVPP_API Result<std::string> Encode(const v1::Envelope& envelope);
UVPP_API Result<std::string> EncodeModulePacket(const v1::ModulePacket& packet);

/// Parse + validate. Input larger than kMaxEnvelopeBytes -> UV_EMSGSIZE,
/// malformed wire bytes -> UV_EPROTO, then header validation (see Validate).
/// Unknown fields survive decode -> Encode (protobuf-lite keeps them).
UVPP_API Result<v1::Envelope> Decode(std::span<const std::uint8_t> bytes);
UVPP_API Result<v1::ModulePacket> DecodeModulePacket(std::span<const std::uint8_t> bytes);

/// string/string_view convenience overloads.
UVPP_API Result<v1::Envelope> Decode(std::string_view bytes);
UVPP_API Result<v1::ModulePacket> DecodeModulePacket(std::string_view bytes);

}  // namespace proto
}  // namespace uvpp

#endif  // UVPP_HAS_PROTOBUF
