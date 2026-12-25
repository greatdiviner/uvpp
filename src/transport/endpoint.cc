// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/endpoint.h>

#include <cstring>
#include <string>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace uvpp {
namespace {

bool IsDigits(const char* text, std::size_t length) {
  if (length == 0) {
    return false;
  }
  for (std::size_t i = 0; i < length; ++i) {
    if (text[i] < '0' || text[i] > '9') {
      return false;
    }
  }
  return true;
}

int ParsePort(const char* text, std::size_t length, unsigned short* out) {
  if (!IsDigits(text, length)) {
    return UV_EINVAL;
  }
  unsigned long value = 0;
  for (std::size_t i = 0; i < length; ++i) {
    value = value * 10 + static_cast<unsigned long>(text[i] - '0');
    if (value > 65535) {
      return UV_EINVAL;
    }
  }
  *out = static_cast<unsigned short>(value);
  return 0;
}

}  // namespace

int Endpoint::ParseIpv4(const char* ip, unsigned short port, Endpoint* out) noexcept {
  if (ip == nullptr || out == nullptr || ip[0] == '\0') {
    return UV_EINVAL;
  }
  sockaddr_in addr{};
  const int rc = uv_ip4_addr(ip, static_cast<int>(port), &addr);
  if (rc < 0) {
    return rc;
  }
  out->storage_ = sockaddr_storage{};
  std::memcpy(&out->storage_, &addr, sizeof(addr));
  out->length_ = sizeof(addr);
  return 0;
}

int Endpoint::ParseIpv6(const char* ip, unsigned short port, Endpoint* out) noexcept {
  if (ip == nullptr || out == nullptr || ip[0] == '\0') {
    return UV_EINVAL;
  }
  sockaddr_in6 addr{};
  const int rc = uv_ip6_addr(ip, static_cast<int>(port), &addr);
  if (rc < 0) {
    return rc;
  }
  out->storage_ = sockaddr_storage{};
  std::memcpy(&out->storage_, &addr, sizeof(addr));
  out->length_ = sizeof(addr);
  return 0;
}

int Endpoint::Parse(const char* text, unsigned short default_port, Endpoint* out) noexcept {
  if (text == nullptr || out == nullptr) {
    return UV_EINVAL;
  }

  std::string input(text);
  if (input.empty()) {
    return UV_EINVAL;
  }

  std::string host;
  unsigned short port = default_port;

  if (input[0] == '[') {
    // "[::1]" or "[::1]:80"
    const std::size_t close = input.find(']');
    if (close == std::string::npos) {
      return UV_EINVAL;
    }
    host = input.substr(1, close - 1);
    if (close + 1 < input.size()) {
      if (input[close + 1] != ':') {
        return UV_EINVAL;
      }
      const int rc = ParsePort(input.c_str() + close + 2, input.size() - close - 2, &port);
      if (rc < 0) {
        return rc;
      }
    }
    return ParseIpv6(host.c_str(), port, out);
  }

  const std::size_t colon = input.rfind(':');
  if (colon != std::string::npos && input.find(':') == colon) {
    // Exactly one ':' -> "host:port" (or ":port" for any address).
    host = input.substr(0, colon);
    const int rc = ParsePort(input.c_str() + colon + 1, input.size() - colon - 1, &port);
    if (rc < 0) {
      return rc;
    }
  } else if (colon != std::string::npos) {
    // More than one ':' and no brackets -> a bare IPv6 literal, no port.
    return ParseIpv6(input.c_str(), port, out);
  } else {
    host = input;
  }

  if (host.empty() || host == "0.0.0.0") {
    *out = AnyIpv4(port);
    return 0;
  }
  return ParseIpv4(host.c_str(), port, out);
}

Endpoint Endpoint::FromString(const char* text, unsigned short default_port) noexcept {
  Endpoint result;
  if (Parse(text, default_port, &result) != 0) {
    return Endpoint();
  }
  return result;
}

int Endpoint::FromSockaddr(const sockaddr* sa, unsigned len, Endpoint* out) noexcept {
  if (sa == nullptr || out == nullptr) {
    return UV_EINVAL;
  }
  if (sa->sa_family == AF_INET) {
    if (len < sizeof(sockaddr_in)) {
      return UV_EINVAL;
    }
    out->storage_ = sockaddr_storage{};
    std::memcpy(&out->storage_, sa, sizeof(sockaddr_in));
    out->length_ = sizeof(sockaddr_in);
    return 0;
  }
  if (sa->sa_family == AF_INET6) {
    if (len < sizeof(sockaddr_in6)) {
      return UV_EINVAL;
    }
    out->storage_ = sockaddr_storage{};
    std::memcpy(&out->storage_, sa, sizeof(sockaddr_in6));
    out->length_ = sizeof(sockaddr_in6);
    return 0;
  }
  (void)len;
  return UV_EINVAL;
}

Endpoint Endpoint::AnyIpv4(unsigned short port) noexcept {
  Endpoint endpoint;
  ParseIpv4("0.0.0.0", port, &endpoint);
  return endpoint;
}

Endpoint Endpoint::AnyIpv6(unsigned short port) noexcept {
  Endpoint endpoint;
  ParseIpv6("::", port, &endpoint);
  return endpoint;
}

Endpoint Endpoint::LoopbackIpv4(unsigned short port) noexcept {
  Endpoint endpoint;
  ParseIpv4("127.0.0.1", port, &endpoint);
  return endpoint;
}

Endpoint Endpoint::LoopbackIpv6(unsigned short port) noexcept {
  Endpoint endpoint;
  ParseIpv6("::1", port, &endpoint);
  return endpoint;
}

int Endpoint::family() const noexcept {
  if (length_ == 0) {
    return 0;
  }
  return reinterpret_cast<const sockaddr*>(&storage_)->sa_family;
}

unsigned short Endpoint::port() const noexcept {
  if (length_ == 0) {
    return 0;
  }
  const sockaddr* sa = reinterpret_cast<const sockaddr*>(&storage_);
  if (sa->sa_family == AF_INET) {
    return ntohs(reinterpret_cast<const sockaddr_in*>(&storage_)->sin_port);
  }
  if (sa->sa_family == AF_INET6) {
    return ntohs(reinterpret_cast<const sockaddr_in6*>(&storage_)->sin6_port);
  }
  return 0;
}

bool Endpoint::operator==(const Endpoint& other) const noexcept {
  if (length_ != other.length_) {
    return false;
  }
  if (length_ == 0) {
    return true;
  }
  if (family() != other.family()) {
    return false;
  }
  if (family() == AF_INET) {
    const auto* lhs = reinterpret_cast<const sockaddr_in*>(&storage_);
    const auto* rhs = reinterpret_cast<const sockaddr_in*>(&other.storage_);
    return lhs->sin_port == rhs->sin_port && lhs->sin_addr.s_addr == rhs->sin_addr.s_addr;
  }
  if (family() == AF_INET6) {
    const auto* lhs = reinterpret_cast<const sockaddr_in6*>(&storage_);
    const auto* rhs = reinterpret_cast<const sockaddr_in6*>(&other.storage_);
    return lhs->sin6_port == rhs->sin6_port && lhs->sin6_scope_id == rhs->sin6_scope_id &&
           std::memcmp(&lhs->sin6_addr, &rhs->sin6_addr, sizeof(lhs->sin6_addr)) == 0;
  }
  return false;
}

std::string Endpoint::ToString() const {
  if (length_ == 0) {
    return "?";
  }
  char buffer[64] = {0};
  const unsigned short port_number = port();

  if (family() == AF_INET) {
    if (uv_ip4_name(reinterpret_cast<const sockaddr_in*>(&storage_), buffer, sizeof(buffer)) != 0) {
      return "?";
    }
    return std::string(buffer) + ":" + std::to_string(port_number);
  }
  if (family() == AF_INET6) {
    if (uv_ip6_name(reinterpret_cast<const sockaddr_in6*>(&storage_), buffer, sizeof(buffer)) != 0) {
      return "?";
    }
    return std::string("[") + buffer + "]:" + std::to_string(port_number);
  }
  return "?";
}

}  // namespace uvpp
