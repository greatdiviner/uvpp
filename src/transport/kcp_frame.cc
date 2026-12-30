// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kcp_frame.h>

#include "detail/kcp_bytes_internal.h"

#include <uv.h>

#include <utility>

namespace uvpp {

std::string BuildKcpFrameAad(std::span<const std::uint8_t> wire_header,
                          const Endpoint& src, const Endpoint& dst) {
  std::string aad;
  aad.reserve(wire_header.size() + 2 * 24);
  aad.append(reinterpret_cast<const char*>(wire_header.data()), wire_header.size());
  detail::AppendEndpoint(&aad, src);
  detail::AppendEndpoint(&aad, dst);
  return aad;
}

Result<std::string> EncodeKcpFrame(const KcpWireHeader& header,
                                     std::span<const std::uint8_t> payload,
                                     const Endpoint& src, const Endpoint& dst,
                                     const KcpFrameOptions& config,
                                     std::uint8_t key_phase) {
  if (header.conv == 0) return Error(UV_EINVAL);
  if (!detail::EndpointIsValidForAad(src) || !detail::EndpointIsValidForAad(dst)) return Error(UV_EINVAL);
  if (payload.size() > std::numeric_limits<std::uint32_t>::max()) return Error(UV_E2BIG);
  if (key_phase > 3) return Error(UV_EINVAL);

  KcpWireHeader wire = header;
  if (key_phase > 3) return Error(UV_EINVAL);
  // Reserved control bits are zero on the wire; keyphase occupies bits 5..4.
  wire.ctrl = static_cast<std::uint8_t>((key_phase & 0x03u) << kKcpKeyPhaseShift);
  wire.len = static_cast<std::uint32_t>(payload.size());

  std::uint8_t header_bytes[kKcpWireHeaderSize];
  EncodeKcpWireHeader(wire, header_bytes);
  const auto header_span = std::span<const std::uint8_t>(header_bytes, sizeof(header_bytes));

  if (!config.ciphertext) {
    std::string out(kKcpWireHeaderSize + payload.size(), '\0');
    std::memcpy(out.data(), header_bytes, kKcpWireHeaderSize);
    if (!payload.empty()) {
      std::memcpy(out.data() + kKcpWireHeaderSize, payload.data(), payload.size());
    }
    return out;
  }

  if (config.provider == nullptr) return Error(UV_EACCES);
  const std::string& key = config.keys.key[key_phase];
  if (key.empty()) return Error(UV_EACCES);
  const std::string aad = BuildKcpFrameAad(header_span, src, dst);
  auto sealed = config.provider->Seal(payload, key, aad);
  if (!sealed) return Error(sealed.error());
  if (sealed->size() != payload.size() + kKcpFrameTagSize) return Error(UV_EPROTO);

  std::string out(kKcpWireHeaderSize + sealed->size(), '\0');
  std::memcpy(out.data(), header_bytes, kKcpWireHeaderSize);
  if (!sealed->empty()) {
    std::memcpy(out.data() + kKcpWireHeaderSize, sealed->data(), sealed->size());
  }
  return out;
}

Result<KcpDecodedFrame> DecodeKcpFrame(std::span<const std::uint8_t> datagram,
                                           const Endpoint& src, const Endpoint& dst,
                                           const KcpFrameOptions& config) {
  if (datagram.size() < kKcpWireHeaderSize) return Error(UV_EPROTO);
  KcpDecodedFrame result;
  if (!DecodeKcpWireHeader(datagram, &result.header)) return Error(UV_EPROTO);
  if ((result.header.ctrl & ~kKcpKeyPhaseMask) != 0) return Error(UV_EPROTO);
  if (result.header.conv == 0) return Error(UV_EPROTO);
  if (!detail::EndpointIsValidForAad(src) || !detail::EndpointIsValidForAad(dst)) return Error(UV_EPROTO);
  const std::uint64_t declared = result.header.len;
  if (declared > std::numeric_limits<std::size_t>::max() - kKcpWireHeaderSize) {
    return Error(UV_EPROTO);
  }

  if (!config.ciphertext) {
    if (datagram.size() != kKcpWireHeaderSize + static_cast<std::size_t>(declared)) {
      return Error(UV_EPROTO);
    }
    result.ciphertext = false;
    result.plaintext.assign(reinterpret_cast<const char*>(datagram.data() + kKcpWireHeaderSize),
                            static_cast<std::size_t>(declared));
    return result;
  }

  if (config.provider == nullptr) return Error(UV_EACCES);
  const std::uint8_t phase = result.header.key_phase();
  const std::string& key = config.keys.key[phase];
  if (key.empty()) return Error(UV_EACCES);
  const std::size_t expected =
      kKcpWireHeaderSize + static_cast<std::size_t>(declared) + kKcpFrameTagSize;
  if (datagram.size() != expected) return Error(UV_EPROTO);
  const std::string aad = BuildKcpFrameAad(datagram.first(kKcpWireHeaderSize), src, dst);
  const auto sealed = datagram.subspan(kKcpWireHeaderSize);
  auto opened = config.provider->Open(sealed, key, aad);
  if (!opened) return Error(opened.error());
  if (opened->size() != static_cast<std::size_t>(declared)) return Error(UV_EPROTO);
  result.ciphertext = true;
  result.plaintext = std::move(*opened);
  return result;
}

}  // namespace uvpp
