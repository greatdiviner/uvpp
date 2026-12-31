// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_KCP

#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/kcp_auth.h>
#include <uvpp/transport/kcp_wire.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

#if UVPP_HAS_KCP_CONV_MIGRATION

namespace uvpp {

/// Key material for the four key phases. Empty keys fail closed.
struct KcpFrameKeys {
  std::array<std::string, 4> key;
};

/// Encrypted/plaintext frame configuration. Ciphertext always requires a
/// KcpAuthProvider and a non-empty key for the selected phase.
struct KcpFrameOptions {
  bool ciphertext = true;
  KcpFrameKeys keys;
  std::shared_ptr<KcpAuthProvider> provider;
  bool peer_id_as_aad = false;
  std::string peer_id;
};


/// Deterministic AAD: 29-byte wire header || canonical src endpoint ||
/// canonical dst endpoint. Canonical endpoint = family(1) | address bytes |
/// port(2 LE); IPv4 uses 4 address bytes, IPv6 uses 16.
UVPP_API std::string BuildKcpFrameAad(std::span<const std::uint8_t> wire_header,
                                      const Endpoint& src, const Endpoint& dst);

struct KcpDecodedFrame {
  KcpWireHeader header;
  std::string plaintext;
  bool ciphertext = false;
};

UVPP_API Result<std::string> EncodeKcpFrame(const KcpWireHeader& header,
                                             std::span<const std::uint8_t> payload,
                                             const Endpoint& src, const Endpoint& dst,
                                             const KcpFrameOptions& config,
                                             std::uint8_t key_phase = 0);

UVPP_API Result<KcpDecodedFrame> DecodeKcpFrame(std::span<const std::uint8_t> datagram,
                                                 const Endpoint& src, const Endpoint& dst,
                                                 const KcpFrameOptions& config);

}  // namespace uvpp

#endif  // UVPP_HAS_KCP_CONV_MIGRATION

#endif  // UVPP_HAS_KCP
