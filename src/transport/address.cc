// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/address.h>

#include <uvpp/p2p/ice.h>

#include <charconv>
#include <cctype>
#include <string>
#include <utility>

namespace uvpp {
namespace transport {
namespace {

bool HostLooksValid(std::string_view host) noexcept {
  if (host.empty()) return false;
  for (unsigned char ch : host) {
    if (ch <= 0x20 || ch == 0x7f || ch == ':' || ch == '/' || ch == '\\' ||
        ch == '@' || ch == '[' || ch == ']') {
      return false;
    }
  }
  return true;
}

bool ParsePort(std::string_view text, std::uint16_t* out) noexcept {
  if (text.empty()) return false;
  unsigned value = 0;
  const char* first = text.data();
  const char* last = text.data() + text.size();
  auto parsed = std::from_chars(first, last, value);
  if (parsed.ec != std::errc{} || parsed.ptr != last || value > 65535u) return false;
  *out = static_cast<std::uint16_t>(value);
  return true;
}

}  // namespace

const char* AddressKindName(AddressKind kind) noexcept {
  switch (kind) {
    case AddressKind::kIp: return "ip";
    case AddressKind::kDomain: return "domain";
    case AddressKind::kReflexive: return "reflexive";
    case AddressKind::kRelay: return "relay";
    case AddressKind::kCandidate: return "candidate";
  }
  return "unknown";
}

const char* CandidateOriginName(CandidateOrigin origin) noexcept {
  switch (origin) {
    case CandidateOrigin::kHost: return "host";
    case CandidateOrigin::kServerReflexive: return "srflx";
    case CandidateOrigin::kPeerReflexive: return "prflx";
    case CandidateOrigin::kRelay: return "relay";
  }
  return "unknown";
}

Address Address::FromEndpoint(const Endpoint& endpoint) {
  Address address;
  address.kind_ = AddressKind::kIp;
  address.endpoint_ = endpoint;
  return address;
}

Address Address::FromDomain(std::string host, std::uint16_t port) {
  Address address;
  address.kind_ = AddressKind::kDomain;
  address.host_ = std::move(host);
  address.domain_port_ = port;
  return address;
}

Address Address::FromReflexive(const Endpoint& reflexive, const Endpoint& base) {
  Address address;
  address.kind_ = AddressKind::kReflexive;
  address.endpoint_ = reflexive;
  address.base_ = base;
  return address;
}

Address Address::FromRelay(const Endpoint& relay, std::string via) {
  Address address;
  address.kind_ = AddressKind::kRelay;
  address.endpoint_ = relay;
  address.via_ = std::move(via);
  return address;
}

Address Address::FromCandidate(const ice::Candidate& candidate) {
  Address address;
  address.kind_ = AddressKind::kCandidate;
  address.endpoint_ = candidate.address;
  address.base_ = candidate.base;
  address.foundation_ = candidate.foundation;
  switch (candidate.type) {
    case ice::CandidateType::kHost:
      address.origin_ = CandidateOrigin::kHost;
      break;
    case ice::CandidateType::kServerReflexive:
      address.origin_ = CandidateOrigin::kServerReflexive;
      break;
    case ice::CandidateType::kPeerReflexive:
      address.origin_ = CandidateOrigin::kPeerReflexive;
      break;
    case ice::CandidateType::kRelay:
      address.origin_ = CandidateOrigin::kRelay;
      break;
  }
  return address;
}

bool Address::valid() const noexcept {
  if (kind_ == AddressKind::kDomain) return HostLooksValid(host_);
  return endpoint_.valid();
}

std::uint16_t Address::port() const noexcept {
  if (kind_ == AddressKind::kDomain) return domain_port_;
  return endpoint_.port();
}

Result<Endpoint> Address::ToEndpoint() const {
  if (kind_ == AddressKind::kDomain) return Error(UV_EAI_NONAME);
  if (!endpoint_.valid()) return Error(UV_EINVAL);
  return endpoint_;
}

std::string Address::ToString() const {
  switch (kind_) {
    case AddressKind::kIp:
      return endpoint_.ToString();
    case AddressKind::kDomain: {
      std::string out;
      if (host_.find(':') != std::string::npos) {
        out.push_back('[');
        out += host_;
        out.push_back(']');
      } else {
        out = host_;
      }
      out.push_back(':');
      out += std::to_string(domain_port_);
      return out;
    }
    case AddressKind::kReflexive: {
      std::string out = "srflx(" + endpoint_.ToString();
      if (base_.valid()) out += ", base=" + base_.ToString();
      out.push_back(')');
      return out;
    }
    case AddressKind::kRelay: {
      std::string out = "relay(" + endpoint_.ToString();
      if (!via_.empty()) out += ", via=" + via_;
      out.push_back(')');
      return out;
    }
    case AddressKind::kCandidate: {
      std::string out = "candidate(";
      out += CandidateOriginName(origin_);
      out += ", ";
      out += endpoint_.ToString();
      if (!foundation_.empty()) out += ", foundation=" + foundation_;
      out.push_back(')');
      return out;
    }
  }
  return "?";
}

bool Address::operator==(const Address& other) const noexcept {
  return kind_ == other.kind_ && endpoint_ == other.endpoint_ && base_ == other.base_ &&
         host_ == other.host_ && via_ == other.via_ && foundation_ == other.foundation_ &&
         domain_port_ == other.domain_port_ && origin_ == other.origin_;
}

Result<Address> ParseAddress(std::string_view text, std::uint16_t default_port) {
  if (text.empty()) return Error(UV_EINVAL);
  // Trim a single trailing NUL if a caller passed a C string's length by mistake.
  while (!text.empty() && text.back() == '\0') text.remove_suffix(1);
  if (text.empty()) return Error(UV_EINVAL);

  // libuv's parser turns ":80" into 0.0.0.0:80; an address with no host is not a
  // valid routing input, so reject that shape before asking the numeric parser.
  if (text.front() == ':' && text.find(':', 1) == std::string_view::npos) {
    return Error(UV_EINVAL);
  }
  // Bracketed IPv6 literal: "[::1]" or "[::1]:port" / "[::1]:service".
  if (text.front() == '[') {
    const std::size_t close = text.find(']');
    if (close == std::string_view::npos || close <= 1) return Error(UV_EINVAL);
    const std::string_view host = text.substr(1, close - 1);
    const std::string_view rest = text.substr(close + 1);
    std::uint16_t port = default_port;
    if (!rest.empty()) {
      if (rest.front() != ':' || !ParsePort(rest.substr(1), &port)) {
        return Error(UV_EINVAL);
      }
    }
    std::string owned_host(host);
    Endpoint v6;
    if (Endpoint::Parse(owned_host.c_str(), port, &v6) == 0 && v6.valid()) {
      return Address::FromEndpoint(v6);
    }
    return Error(UV_EINVAL);
  }
  std::string owned(text);
  Endpoint numeric;
  if (Endpoint::Parse(owned.c_str(), default_port, &numeric) == 0 && numeric.valid()) {
    return Address::FromEndpoint(numeric);
  }

  std::uint16_t port = default_port;
  std::string_view host = text;
  const std::size_t colon = text.rfind(':');
  if (colon != std::string_view::npos) {
    host = text.substr(0, colon);
    if (!ParsePort(text.substr(colon + 1), &port)) return Error(UV_EINVAL);
  }
  if (!HostLooksValid(host)) return Error(UV_EINVAL);
  return Address::FromDomain(std::string(host), port);
}

}  // namespace transport
}  // namespace uvpp
