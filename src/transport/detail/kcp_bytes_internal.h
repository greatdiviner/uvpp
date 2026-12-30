// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

// 小端字节与端点序列化的共用工具：只给 KCP 协议核心的几个 TU 用，不属于公开 API。
#pragma once

#include <uvpp/core/endpoint.h>
#include <uvpp/core/util/codec.h>
#include <uvpp/platform/random.h>

#include <cstdint>
#include <string>

namespace uvpp {
namespace detail {

constexpr std::uint8_t kFamilyNone = 0;
constexpr std::uint8_t kFamilyIpv4 = 4;
constexpr std::uint8_t kFamilyIpv6 = 6;

inline std::uint64_t LoadLe64(const std::uint8_t* p) { return util::codec::load_u64_le(p); }
inline void StoreLe64(std::uint8_t* p, std::uint64_t v) { util::codec::store_u64_le(p, v); }

inline void AppendEndpoint(std::string* out, const Endpoint& endpoint) {
  const sockaddr* sa = endpoint.raw();
  const unsigned family = endpoint.family();
  if (family == AF_INET) {
    out->push_back(static_cast<char>(kFamilyIpv4));
    const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&in->sin_addr);
    out->append(reinterpret_cast<const char*>(bytes), 4);
    std::uint8_t port[2];
    util::codec::store_u16_le(port, endpoint.port());
    out->append(reinterpret_cast<const char*>(port), 2);
    return;
  }
  if (family == AF_INET6) {
    out->push_back(static_cast<char>(kFamilyIpv6));
    const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
    out->append(reinterpret_cast<const char*>(in6->sin6_addr.s6_addr), 16);
    std::uint8_t port[2];
    util::codec::store_u16_le(port, endpoint.port());
    out->append(reinterpret_cast<const char*>(port), 2);
    return;
  }
  out->push_back(static_cast<char>(kFamilyNone));
}

inline bool EndpointIsValidForAad(const Endpoint& endpoint) {
  return endpoint.family() == AF_INET || endpoint.family() == AF_INET6;
}

inline void AppendLe16(std::string* out, std::uint16_t value) {
  std::uint8_t bytes[2];
  util::codec::store_u16_le(bytes, value);
  out->append(reinterpret_cast<const char*>(bytes), 2);
}
inline void AppendLe32(std::string* out, std::uint32_t value) {
  std::uint8_t bytes[4];
  util::codec::store_u32_le(bytes, value);
  out->append(reinterpret_cast<const char*>(bytes), 4);
}

inline std::uint64_t Random64() {
  std::uint64_t value = 0;
  if (RandomBytes(&value, sizeof(value)) != 0) return 0;
  return value;
}

}  // namespace detail
}  // namespace uvpp
