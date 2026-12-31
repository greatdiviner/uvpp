// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_KCP

#include <uvpp/core/export.h>

#include <cstddef>
#include <cstdint>
#include <span>

namespace uvpp {

/// The only KCP wire header: 29 bytes little-endian
/// (conv64 | ctrl | cmd | frg | wnd | ts | sn | una | len).
///
/// This header is the single source of truth for the on-the-wire layout. The ARQ
/// engine (`kcp.h`), the encrypted frame codec (`kcp_frame.h`) and the demux
/// (`kcp_session.h`) all speak it through this file, so a layout change happens
/// in exactly one place.
///
///   0..7   conv64     conversation id, nonzero
///   8      ctrl       bits 5..4 = key phase (0..3); every other bit is reserved (0)
///   9      cmd        KCP command
///   10     frg
///   11..12 wnd
///   13..16 ts
///   17..20 sn
///   21..24 una
///   25..28 len        payload length, excludes the 16-byte AEAD tag
///
/// Plaintext frame  : header(29) || payload(len)
/// Ciphertext frame : header(29) || AEAD(key[phase], nonce=sn,
///                    AAD=header||src||dst, plaintext=payload) || tag(16)
///
/// The header itself is never encrypted. A received ciphertext MUST pass AEAD
/// verification before its sequence window, path state, RTT or KCP input are
/// touched -- see KcpDemux::OnDatagram().
inline constexpr std::size_t kKcpWireHeaderSize = 29;
/// AEAD tag appended to a ciphertext frame; it is not part of `len`.
inline constexpr std::size_t kKcpFrameTagSize = 16;
/// A datagram smaller than this cannot be a KCP frame at all.
inline constexpr std::size_t kKcpMinFrameSize = kKcpWireHeaderSize;

/// Control frames are fixed-layout and do NOT use the 29-byte data header.
///   magic "UVK2" | ver(1)=1 | cmd(1) | len(2) | payload(len)
/// This keeps the control/data split unambiguous after the 64-bit conv lookup
/// fails, without parsing a guessed header version.
inline constexpr std::uint8_t kKcpControlMagic[4] = {0x55, 0x56, 0x4B, 0x32};
inline constexpr std::uint8_t kKcpControlVersion = 1;
inline constexpr std::size_t kKcpControlHeaderSize = 8;
inline constexpr std::size_t kKcpControlMaxPayload = 512;

inline constexpr std::uint8_t kKcpCmdPing = 0xC1;
inline constexpr std::uint8_t kKcpCmdPong = 0xC2;
inline constexpr std::uint8_t kKcpCmdConfirm = 0xC3;
/// Path-validation extension commands (control frames, random 16-byte nonce).
inline constexpr std::uint8_t kKcpCmdPathChallenge = 0xC4;
inline constexpr std::uint8_t kKcpCmdPathResponse = 0xC5;

inline constexpr std::uint8_t kKcpKeyPhaseMask = 0x30;
inline constexpr std::uint8_t kKcpKeyPhaseShift = 4;

struct KcpWireHeader {
  std::uint64_t conv = 0;
  std::uint8_t ctrl = 0;
  std::uint8_t cmd = 0;
  std::uint8_t frg = 0;
  std::uint16_t wnd = 0;
  std::uint32_t ts = 0;
  std::uint32_t sn = 0;
  std::uint32_t una = 0;
  std::uint32_t len = 0;

  constexpr std::uint8_t key_phase() const noexcept {
    return static_cast<std::uint8_t>((ctrl & kKcpKeyPhaseMask) >> kKcpKeyPhaseShift);
  }
  void set_key_phase(std::uint8_t phase) noexcept {
    ctrl = static_cast<std::uint8_t>((ctrl & ~kKcpKeyPhaseMask) |
                                     ((phase & 0x03u) << kKcpKeyPhaseShift));
  }
};

/// Serializes exactly 29 bytes. Caller must ensure payload size == header.len.
UVPP_API void EncodeKcpWireHeader(const KcpWireHeader& header, std::uint8_t* out29) noexcept;
/// Decodes exactly 29 bytes. Returns false when |in| is shorter than 29 bytes.
UVPP_API bool DecodeKcpWireHeader(std::span<const std::uint8_t> in, KcpWireHeader* out) noexcept;
/// Returns true when |in| begins with a valid control frame header.
UVPP_API bool IsKcpControlFrame(std::span<const std::uint8_t> in) noexcept;

}  // namespace uvpp

#endif  // UVPP_HAS_KCP
