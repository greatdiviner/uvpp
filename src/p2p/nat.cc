// NAT-PMP (RFC 6886) and PCP (RFC 6887) clients, plus default-gateway discovery.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/nat.h>

#include <uvpp/core/cancel.h>
#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>
#include <uvpp/platform/random.h>
#include <uvpp/transport/udp.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>

#if defined(_WIN32)
#include <iphlpapi.h>
#elif defined(__APPLE__)
#include <net/if_dl.h>
#include <net/route.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#endif

namespace uvpp {
namespace {

void PutU16(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

void PutU32(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24) & 0xFF));
  out.push_back(static_cast<char>((value >> 16) & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

std::uint16_t GetU16(std::string_view bytes, std::size_t offset) {
  return static_cast<std::uint16_t>((static_cast<std::uint8_t>(bytes[offset]) << 8) |
                                    static_cast<std::uint8_t>(bytes[offset + 1]));
}

std::uint32_t GetU32(std::string_view bytes, std::size_t offset) {
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset])) << 24) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 2])) << 8) |
         static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 3]));
}

/// An IPv4 endpoint from four network-order bytes.
Endpoint Ipv4FromBytes(const std::uint8_t* bytes, std::uint16_t port) {
  sockaddr_in in{};
  in.sin_family = AF_INET;
  in.sin_port = htons(port);
  std::memcpy(&in.sin_addr, bytes, 4);
  Endpoint out;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in), sizeof(in), &out) < 0) {
    return Endpoint();
  }
  return out;
}

/// An IPv6 endpoint from sixteen network-order bytes (scope id is not carried on
/// the wire; link-local gateways need the OS-provided scope before the wire call).
Endpoint Ipv6FromBytes(const std::uint8_t* bytes, std::uint16_t port) {
  sockaddr_in6 in6{};
  in6.sin6_family = AF_INET6;
  in6.sin6_port = htons(port);
  std::memcpy(&in6.sin6_addr, bytes, 16);
  Endpoint out;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in6), sizeof(in6), &out) < 0) {
    return Endpoint();
  }
  return out;
}

/// True when |bytes| is the IPv4-mapped prefix ::ffff:0:0/96.
bool IsIpv4Mapped(const std::uint8_t* bytes) {
  for (int i = 0; i < 10; ++i) {
    if (bytes[i] != 0) {
      return false;
    }
  }
  return bytes[10] == 0xFF && bytes[11] == 0xFF;
}

/// The four address bytes of an IPv4 endpoint, or all zero for anything else.
std::array<std::uint8_t, 4> Ipv4Bytes(const Endpoint& endpoint) {
  std::array<std::uint8_t, 4> out{};
  if (!endpoint.valid() || endpoint.family() != AF_INET) {
    return out;
  }
  const auto* in = reinterpret_cast<const sockaddr_in*>(endpoint.raw());
  std::memcpy(out.data(), &in->sin_addr, 4);
  return out;
}

/// The same address on a different port. `Endpoint` deliberately has no mutator, so
/// the address is rebuilt from its raw form.
Endpoint WithPort(const Endpoint& endpoint, std::uint16_t port) {
  if (!endpoint.valid()) {
    return Endpoint();
  }
  if (endpoint.family() == AF_INET6) {
    sockaddr_in6 in6 = *reinterpret_cast<const sockaddr_in6*>(endpoint.raw());
    in6.sin6_port = htons(port);
    Endpoint out;
    (void)Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in6), sizeof(in6), &out);
    return out;
  }
  sockaddr_in in = *reinterpret_cast<const sockaddr_in*>(endpoint.raw());
  in.sin_port = htons(port);
  Endpoint out;
  (void)Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in), sizeof(in), &out);
  return out;
}

/// One datagram as the receive callback saw it.
struct Inbox {
  Endpoint from;
  std::string payload;
};

/// The socket plus retransmission schedule shared by both protocols.
///
/// Both RFCs describe the same client behaviour: send, wait, double the wait, up to
/// nine times, accepting a reply only from the gateway address. Keeping that in one
/// place is what stops the two protocols from drifting apart in how they give up.
///
/// The socket is `Connect()`-ed to the gateway for two reasons: the kernel then drops
/// datagrams from anyone else before they reach us, and `Local()` answers with the
/// source address the kernel picked - which is exactly what PCP has to put in its
/// "client IP" field.
struct Session {
  Loop* loop = nullptr;
  Endpoint gateway;
  std::chrono::milliseconds initial_timeout{250};
  int attempts = 9;
  /// PCP adds up to 1/8 of the current window as random jitter to avoid a
  /// synchronised retransmission storm; NAT-PMP keeps its strict schedule.
  bool jitter_retransmit = false;

  std::shared_ptr<Udp> socket;
  std::shared_ptr<Channel<Inbox>> inbox;
  Endpoint local;

  Result<void> Open() {
    if (loop == nullptr || !gateway.valid()) {
      return Error(UV_EINVAL);
    }
    int rc = 0;
    socket = Udp::Create(loop, &rc);
    if (!socket) {
      return Error(rc != 0 ? rc : UV_ENOMEM);
    }
    rc = socket->Connect(gateway);
    if (rc < 0) {
      return Error(rc);
    }
    local = socket->Local();

    inbox = std::make_shared<Channel<Inbox>>(32);
    std::weak_ptr<Channel<Inbox>> weak = inbox;
    rc = socket->RecvStart([weak](int status, const Endpoint& from, std::string_view data) {
      if (status != 0) {
        return;  // ICMP errors and truncation are not answers
      }
      auto channel = weak.lock();
      if (!channel) {
        return;
      }
      (void)channel->TrySend(Inbox{from, std::string(data)});
    });
    if (rc < 0) {
      return Error(rc);
    }
    return Result<void>();
  }

  /// Sends |request| and waits for a datagram |accept| takes. Anything else - a stray
  /// datagram, a reply to a different request - is skipped without restarting the
  /// attempt: it costs time inside the same window, not a retransmission.
  template <class Accept>
  Task<Result<std::string>> RoundTrip(std::string_view request, CancelToken token, Accept accept) {
    int last = UV_ETIMEDOUT;
    auto window = initial_timeout;
    for (int attempt = 0; attempt < attempts; ++attempt) {
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      const int sent = socket->TrySend(request);
      if (sent == UV_EAGAIN) {
        // One datagram fits almost always; when the buffer is momentarily full, queue
        // a copy rather than treat that as a failure.
        const int queued = socket->Send(request);
        if (queued < 0) {
          co_return Error(queued);
        }
      } else if (sent < 0) {
        co_return Error(sent);
      }

      auto wait = window;
      if (jitter_retransmit && window.count() > 0) {
        std::uint64_t random = 0;
        if (RandomUInt64(&random) == 0) {
          const auto span = static_cast<std::uint64_t>(window.count() / 8);
          wait += std::chrono::milliseconds(static_cast<std::int64_t>(random % (span + 1)));
        }
      }
      Deadline deadline(loop, wait, token);
      for (;;) {
        Result<Inbox> datagram = co_await inbox->Recv(deadline.Token());
        if (!datagram) {
          last = token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT;
          break;
        }
        if (!accept((*datagram).from, (*datagram).payload)) {
          continue;
        }
        co_return std::move((*datagram).payload);
      }
      if (last == UV_ECANCELED) {
        co_return Error(UV_ECANCELED);
      }
      // RFC 6886 §3.1 / RFC 6887 §8.1.1: double the interval. Capped, so a long
      // attempt list cannot turn into an hour of sleeping on a network that is simply
      // gone.
      if (window < std::chrono::seconds(30)) {
        window *= 2;
      }
    }
    co_return Error(last);
  }
};

/// NAT-PMP result codes (RFC 6886 §3.5) to libuv errors.
int PmpError(std::uint16_t code) {
  switch (code) {
    case 0:
      return 0;
    case 1:
    case 5:
      return UV_ENOTSUP;  // unsupported version / unsupported opcode
    case 2:
      return UV_EACCES;  // not authorized, or refused by policy
    case 3:
      return UV_ENETUNREACH;  // network failure
    case 4:
      return UV_ENOSPC;  // out of resources (no free external port)
    default:
      return UV_EPROTO;
  }
}

/// PCP result codes (RFC 6887 §7.4) to libuv errors.
int PcpError(std::uint8_t code) {
  switch (code) {
    case 0:
      return 0;
    case 1:   // UNSUPP_VERSION
    case 4:   // UNSUPP_OPCODE
    case 5:   // UNSUPP_OPTION
    case 9:   // UNSUPP_PROTOCOL
      return UV_ENOTSUP;
    case 2:  // NOT_AUTHORIZED
      return UV_EACCES;
    case 3:  // MALFORMED_REQUEST
    case 6:  // MALFORMED_OPTION
      return UV_EPROTO;
    case 7:  // NETWORK_FAILURE
      return UV_ENETUNREACH;
    case 8:   // NO_RESOURCES
    case 13:  // EXCESSIVE_REMOTE_PEERS
      return UV_ENOSPC;
    case 10:  // USER_EX_QUOTA
      // libuv has no EDQUOT; the portable reading of "your quota is used up" is
      // "no space left".
      return UV_ENOSPC;
    case 11:  // CANNOT_PROVIDE_EXTERNAL
    case 12:  // ADDRESS_MISMATCH
      return UV_EADDRNOTAVAIL;
    default:
      return UV_EPROTO;
  }
}

// --- NAT-PMP wire format (RFC 6886 §3) ----------------------------------------

constexpr std::uint8_t kPmpVersion = 0;
constexpr std::size_t kPmpHeaderSize = 8;         // version, opcode, result, epoch
constexpr std::size_t kPmpAddressReplySize = 12;  // + 4-byte external address
constexpr std::size_t kPmpMapReplySize = 16;      // + ports and lifetime

std::uint8_t PmpOpcode(nat::Protocol protocol) {
  return protocol == nat::Protocol::kTcp ? 2 : 1;
}

/// True when |payload| is a NAT-PMP reply to |opcode| from the gateway.
bool PmpAccepts(const Endpoint& gateway, std::uint8_t opcode, const Endpoint& from,
                std::string_view payload) {
  return from == gateway && nat::IsPmpReply(payload, opcode);
}

// --- PCP wire format (RFC 6887 §7.2) ------------------------------------------

constexpr std::uint8_t kPcpVersion = 2;
constexpr std::uint8_t kPcpOpcodeMap = 1;
constexpr std::size_t kPcpHeaderSize = 24;
constexpr std::size_t kPcpNonceSize = 12;
constexpr std::size_t kPcpMapSize = 60;

/// The client address in PCP's "client IP" field: 16 bytes, IPv4-mapped for IPv4.
std::string PcpClientAddress(const Endpoint& local) {
  std::string out(16, '\0');
  if (!local.valid()) {
    return out;
  }
  if (local.family() == AF_INET) {
    out[10] = static_cast<char>(0xFF);
    out[11] = static_cast<char>(0xFF);
    const auto bytes = Ipv4Bytes(local);
    std::memcpy(out.data() + 12, bytes.data(), 4);
  } else if (local.family() == AF_INET6) {
    const auto* in6 = reinterpret_cast<const sockaddr_in6*>(local.raw());
    std::memcpy(out.data(), &in6->sin6_addr, 16);
  }
  return out;
}

/// Build an Endpoint from a 16-byte PCP address field. IPv4-mapped values become
/// IPv4 endpoints; otherwise the result is IPv6. All-zero yields an invalid endpoint.
Endpoint PcpAddressFromBytes(const std::uint8_t* bytes, std::uint16_t port) {
  bool all_zero = true;
  for (int i = 0; i < 16; ++i) {
    if (bytes[i] != 0) {
      all_zero = false;
      break;
    }
  }
  if (all_zero) {
    return Endpoint();
  }
  if (IsIpv4Mapped(bytes)) {
    return Ipv4FromBytes(bytes + 12, port);
  }
  return Ipv6FromBytes(bytes, port);
}

std::array<std::uint8_t, 16> PcpAddressBytes(const Endpoint& endpoint) {
  std::array<std::uint8_t, 16> out{};
  if (!endpoint.valid()) {
    return out;
  }
  if (endpoint.family() == AF_INET) {
    out[10] = 0xFF;
    out[11] = 0xFF;
    const auto bytes = Ipv4Bytes(endpoint);
    std::memcpy(out.data() + 12, bytes.data(), 4);
  } else if (endpoint.family() == AF_INET6) {
    const auto* in6 = reinterpret_cast<const sockaddr_in6*>(endpoint.raw());
    std::memcpy(out.data(), &in6->sin6_addr, 16);
  }
  return out;
}

// --- PCP FILTER option (RFC 6887 §13.3) ------------------------------------

constexpr std::uint8_t kPcpOptionFilter = 3;
constexpr std::size_t kPcpFilterOptionSize = 24;  // 4-byte TLV header + 20-byte body

/// True when one FILTER can go on the wire. The prefix length is the *wire* value:
/// IPv6 0..128; IPv4-mapped addresses only 96..128 (the `::ffff:0:0/96` base plus
/// the IPv4 prefix length). Prefix length 0 means "clear existing filters", and
/// then the address is ignored and the port must be 0.
bool PcpFilterValidWire(const nat::PcpFilter& filter) {
  if (filter.prefix_length == 0) {
    return filter.remote_port == 0;
  }
  if (!filter.remote.valid()) {
    return false;
  }
  if (filter.remote.family() == AF_INET) {
    return filter.prefix_length >= 96 && filter.prefix_length <= 128;
  }
  if (filter.remote.family() == AF_INET6) {
    return filter.prefix_length <= 128;
  }
  return false;
}

/// One FILTER option, 24 bytes: `code=3 | reserved | length=20` then
/// `reserved | prefix_len | port(2)` then the 128-bit remote peer address
/// (IPv4 in its IPv4-mapped form).
std::string EncodePcpFilterOption(const nat::PcpFilter& filter) {
  std::string out;
  out.reserve(kPcpFilterOptionSize);
  out.push_back(static_cast<char>(kPcpOptionFilter));
  out.push_back(0);  // reserved
  PutU16(out, 20);   // option length: 4 bytes of fields + 16 bytes of address
  out.push_back(0);  // reserved
  out.push_back(static_cast<char>(filter.prefix_length));
  PutU16(out, filter.remote_port);
  const auto address = PcpAddressBytes(filter.remote);  // all-zero when remote is invalid
  out.append(reinterpret_cast<const char*>(address.data()), address.size());
  return out;
}

std::string PcpEncodeMapWire(const nat::MappingRequest& request, std::string_view nonce,
                             const Endpoint& local,
                             const std::vector<nat::PcpFilter>& filters) {
  std::string out;
  out.push_back(static_cast<char>(kPcpVersion));
  out.push_back(static_cast<char>(kPcpOpcodeMap));  // R = 0
  out.push_back(0);                                // reserved
  out.push_back(0);                                // result code: unused in requests
  PutU32(out, request.lifetime_seconds);
  out.append(PcpClientAddress(local));

  out.append(nonce);
  out.push_back(static_cast<char>(request.protocol == nat::Protocol::kTcp ? 6 : 17));
  out.append(3, '\0');  // reserved
  PutU16(out, request.internal_port);
  PutU16(out, request.suggested_external_port);
  out.append(16, '\0');  // suggested external IP: "you pick"
  for (const nat::PcpFilter& filter : filters) {
    out.append(EncodePcpFilterOption(filter));
  }
  return out;
}

struct PcpReplyInternal {
  std::uint8_t result = 0;
  std::uint32_t lifetime = 0;
  std::uint16_t internal_port = 0;
  std::uint16_t external_port = 0;
  Endpoint external_address;
};

/// Parses a MAP reply that already came from the server. nullopt means "not ours"
/// (wrong version or opcode, a nonce we did not send, or a client-address echo of
/// somebody else's address); a populated reply with a non-zero `result` is a *valid*
/// answer saying "no".
std::optional<PcpReplyInternal> PcpDecodeMapWire(std::string_view nonce, const Endpoint& local,
                                                  std::string_view payload) {
  if (payload.size() < kPcpMapSize) {
    return std::nullopt;
  }
  if (static_cast<std::uint8_t>(payload[0]) != kPcpVersion) {
    return std::nullopt;
  }
  const auto flags = static_cast<std::uint8_t>(payload[1]);
  if ((flags & 0x80) == 0 || (flags & 0x7F) != kPcpOpcodeMap) {
    return std::nullopt;  // not a response to MAP
  }
  // The reply echoes the client's address; a mismatch means it answers someone else
  // (RFC 6887 §8.2 - verify before believing anything about the mapping).
  const std::string expected_client = PcpClientAddress(local);
  if (std::memcmp(payload.data() + 8, expected_client.data(), expected_client.size()) != 0) {
    return std::nullopt;
  }
  if (std::memcmp(payload.data() + kPcpHeaderSize, nonce.data(), nonce.size()) != 0) {
    return std::nullopt;
  }

  PcpReplyInternal reply;
  reply.result = static_cast<std::uint8_t>(payload[3]);
  reply.lifetime = GetU32(payload, 4);
  reply.internal_port = GetU16(payload, 40);
  reply.external_port = GetU16(payload, 42);
  if (reply.result == 0) {
    const auto* external = reinterpret_cast<const std::uint8_t*>(payload.data()) + 44;
    if (local.valid() && local.family() == AF_INET) {
      if (!IsIpv4Mapped(external)) {
        return std::nullopt;  // IPv4 client got an IPv6 assignment: protocol mismatch
      }
      reply.external_address = Ipv4FromBytes(external + 12, reply.external_port);
    } else {
      reply.external_address = PcpAddressFromBytes(external, reply.external_port);
      if (!reply.external_address.valid()) {
        return std::nullopt;
      }
    }
  }
  return reply;
}

// --- PCP ANNOUNCE / PEER wire format (same simplified 24-byte common header) ---

constexpr std::uint8_t kPcpOpcodeAnnounce = 0;
constexpr std::uint8_t kPcpOpcodePeer = 2;
constexpr std::size_t kPcpPeerSize = 80;

std::string PcpEncodeAnnounceWire(std::string_view nonce, const Endpoint& local,
                                  std::uint32_t lifetime) {
  if (nonce.size() != kPcpNonceSize || !local.valid()) {
    return {};
  }
  std::string out;
  out.push_back(static_cast<char>(kPcpVersion));
  out.push_back(0);  // R=0, opcode=ANNOUNCE
  out.push_back(0);
  out.push_back(0);
  PutU32(out, lifetime);
  out.append(PcpClientAddress(local));
  return out;
}

std::optional<nat::PcpAnnounceReply> PcpDecodeAnnounceWire(const Endpoint& local,
                                                       std::string_view payload) {
  if (payload.size() < kPcpHeaderSize) {
    return std::nullopt;
  }
  if (static_cast<std::uint8_t>(payload[0]) != kPcpVersion) {
    return std::nullopt;
  }
  const auto flags = static_cast<std::uint8_t>(payload[1]);
  if ((flags & 0x80) == 0 || (flags & 0x7F) != kPcpOpcodeAnnounce) {
    return std::nullopt;
  }
  bool echoed = false;
  for (std::size_t i = 8; i < 24; ++i) {
    if (payload[i] != 0) {
      echoed = true;
      break;
    }
  }
  if (!echoed) {
    return std::nullopt;
  }
  nat::PcpAnnounceReply reply;
  reply.result = static_cast<std::uint8_t>(payload[3]);
  reply.code = nat::PcpResultCode(reply.result);
  reply.lifetime = GetU32(payload, 4);
  if (local.valid() && local.family() == AF_INET) {
    const auto* external = reinterpret_cast<const std::uint8_t*>(payload.data()) + 8;
    if (!IsIpv4Mapped(external)) {
      return std::nullopt;
    }
    reply.external_address = Ipv4FromBytes(external + 12, local.port());
  } else {
    const auto* external = reinterpret_cast<const std::uint8_t*>(payload.data()) + 8;
    reply.external_address = PcpAddressFromBytes(external, local.port());
  }
  return reply;
}

std::string PcpEncodePeerWire(const nat::PcpPeerRequest& request, std::string_view nonce,
                              const Endpoint& local) {
  if (nonce.size() != kPcpNonceSize || !local.valid() || !request.remote.valid() ||
      request.internal_port == 0) {
    return {};
  }
  std::string out;
  out.push_back(static_cast<char>(kPcpVersion));
  out.push_back(static_cast<char>(kPcpOpcodePeer));  // R=0
  out.push_back(0);
  out.push_back(0);
  PutU32(out, request.lifetime_seconds);
  out.append(PcpClientAddress(local));
  out.append(nonce);
  out.push_back(static_cast<char>(request.protocol == nat::Protocol::kTcp ? 6 : 17));
  out.append(3, '\0');
  PutU16(out, request.internal_port);
  PutU16(out, request.suggested_external_port);
  out.append(16, '\0');  // suggested external IP: gateway picks
  const auto remote = PcpAddressBytes(request.remote);
  out.append(reinterpret_cast<const char*>(remote.data()), remote.size());
  PutU16(out, request.remote_port == 0 ? request.remote.port() : request.remote_port);
  out.append(2, '\0');
  return out;
}

std::optional<nat::PcpPeerReply> PcpDecodePeerWire(std::string_view nonce, const Endpoint& local,
                                               std::string_view payload) {
  if (nonce.size() != kPcpNonceSize || payload.size() < kPcpPeerSize) {
    return std::nullopt;
  }
  if (static_cast<std::uint8_t>(payload[0]) != kPcpVersion) {
    return std::nullopt;
  }
  const auto flags = static_cast<std::uint8_t>(payload[1]);
  if ((flags & 0x80) == 0 || (flags & 0x7F) != kPcpOpcodePeer) {
    return std::nullopt;
  }
  const std::string expected_client = PcpClientAddress(local);
  if (std::memcmp(payload.data() + 8, expected_client.data(), expected_client.size()) != 0) {
    return std::nullopt;
  }
  if (std::memcmp(payload.data() + kPcpHeaderSize, nonce.data(), nonce.size()) != 0) {
    return std::nullopt;
  }
  nat::PcpPeerReply reply;
  reply.result = static_cast<std::uint8_t>(payload[3]);
  reply.code = nat::PcpResultCode(reply.result);
  reply.lifetime = GetU32(payload, 4);
  reply.internal_port = GetU16(payload, 40);
  reply.external_port = GetU16(payload, 42);
  reply.remote_port = GetU16(payload, 76);
  if (reply.result == 0) {
    const auto* external = reinterpret_cast<const std::uint8_t*>(payload.data()) + 44;
    const auto* remote = reinterpret_cast<const std::uint8_t*>(payload.data()) + 60;
    if (local.valid() && local.family() == AF_INET) {
      if (!IsIpv4Mapped(external) || !IsIpv4Mapped(remote)) {
        return std::nullopt;
      }
      reply.external_address = Ipv4FromBytes(external + 12, reply.external_port);
      reply.remote_address = Ipv4FromBytes(remote + 12, reply.remote_port);
    } else {
      reply.external_address = PcpAddressFromBytes(external, reply.external_port);
      reply.remote_address = PcpAddressFromBytes(remote, reply.remote_port);
      if (!reply.external_address.valid() || !reply.remote_address.valid()) {
        return std::nullopt;
      }
    }
  }
  return reply;
}

// --- PCP THIRD_PARTY (opcode 3): PEER's layout, but the last address is the
// *third party's* internal address. Only emitted under an explicit policy (see
// `Pcp::ThirdParty`); the wire helper itself stays policy-free so tests can drive
// a fake gateway.

constexpr std::uint8_t kPcpOpcodeThirdParty = 3;
constexpr std::size_t kPcpThirdPartySize = 80;

std::string PcpEncodeThirdPartyWire(const nat::PcpThirdPartyRequest& request,
                                    std::string_view nonce, const Endpoint& local) {
  if (nonce.size() != kPcpNonceSize || !local.valid() || !request.third_party.valid() ||
      request.internal_port == 0) {
    return {};
  }
  std::string out;
  out.push_back(static_cast<char>(kPcpVersion));
  out.push_back(static_cast<char>(kPcpOpcodeThirdParty));  // R=0
  out.push_back(0);
  out.push_back(0);
  PutU32(out, request.lifetime_seconds);
  out.append(PcpClientAddress(local));
  out.append(nonce);
  out.push_back(static_cast<char>(request.protocol == nat::Protocol::kTcp ? 6 : 17));
  out.append(3, '\0');
  PutU16(out, request.internal_port);
  PutU16(out, request.suggested_external_port);
  out.append(16, '\0');  // suggested external IP: gateway picks
  const auto third = PcpAddressBytes(request.third_party);
  out.append(reinterpret_cast<const char*>(third.data()), third.size());
  PutU16(out, request.third_party_port == 0 ? request.third_party.port()
                                            : request.third_party_port);
  out.append(2, '\0');
  return out;
}

std::optional<nat::PcpThirdPartyReply> PcpDecodeThirdPartyWire(std::string_view nonce,
                                                              const Endpoint& local,
                                                              std::string_view payload) {
  if (nonce.size() != kPcpNonceSize || payload.size() < kPcpThirdPartySize) {
    return std::nullopt;
  }
  if (static_cast<std::uint8_t>(payload[0]) != kPcpVersion) {
    return std::nullopt;
  }
  const auto flags = static_cast<std::uint8_t>(payload[1]);
  if ((flags & 0x80) == 0 || (flags & 0x7F) != kPcpOpcodeThirdParty) {
    return std::nullopt;
  }
  const std::string expected_client = PcpClientAddress(local);
  if (std::memcmp(payload.data() + 8, expected_client.data(), expected_client.size()) != 0) {
    return std::nullopt;
  }
  if (std::memcmp(payload.data() + kPcpHeaderSize, nonce.data(), nonce.size()) != 0) {
    return std::nullopt;
  }
  nat::PcpThirdPartyReply reply;
  reply.result = static_cast<std::uint8_t>(payload[3]);
  reply.code = nat::PcpResultCode(reply.result);
  reply.lifetime = GetU32(payload, 4);
  reply.internal_port = GetU16(payload, 40);
  reply.external_port = GetU16(payload, 42);
  reply.third_party_port = GetU16(payload, 76);
  if (reply.result == 0) {
    const auto* external = reinterpret_cast<const std::uint8_t*>(payload.data()) + 44;
    const auto* third = reinterpret_cast<const std::uint8_t*>(payload.data()) + 60;
    if (local.valid() && local.family() == AF_INET) {
      if (!IsIpv4Mapped(external) || !IsIpv4Mapped(third)) {
        return std::nullopt;
      }
      reply.external_address = Ipv4FromBytes(external + 12, reply.external_port);
      reply.third_party = Ipv4FromBytes(third + 12, reply.third_party_port);
    } else {
      reply.external_address = PcpAddressFromBytes(external, reply.external_port);
      reply.third_party = PcpAddressFromBytes(third, reply.third_party_port);
      if (!reply.external_address.valid() || !reply.third_party.valid()) {
        return std::nullopt;
      }
    }
  }
  return reply;
}

std::string MakePcpNonce() {
  std::uint64_t first = 0;
  std::uint64_t second = 0;
  if (RandomUInt64(&first) != 0 || RandomUInt64(&second) != 0) {
    return {};
  }
  std::string nonce(kPcpNonceSize, '\0');
  for (std::size_t i = 0; i < 8; ++i) {
    nonce[i] = static_cast<char>((first >> (8 * i)) & 0xFF);
  }
  for (std::size_t i = 0; i < 4; ++i) {
    nonce[8 + i] = static_cast<char>((second >> (8 * i)) & 0xFF);
  }
  return nonce;
}

Task<Result<nat::PcpAnnounceReply>> PcpAnnounce(Session& session, std::uint32_t lifetime,
                                                CancelToken token) {
  const std::string nonce = MakePcpNonce();
  if (nonce.empty()) {
    co_return Error(UV_EIO);
  }
  const Endpoint gateway = session.gateway;
  const Endpoint local = session.local;
  const std::string wire = PcpEncodeAnnounceWire(nonce, local, lifetime);
  std::string_view nonce_view(nonce);
  auto accept = [gateway, local](const Endpoint& from, std::string_view payload) {
    return from == gateway && PcpDecodeAnnounceWire(local, payload).has_value();
  };
  Result<std::string> answer = co_await session.RoundTrip(wire, token, accept);
  UVPP_TRY(reply, std::move(answer));
  std::optional<nat::PcpAnnounceReply> decoded = PcpDecodeAnnounceWire(local, *reply);
  if (!decoded.has_value()) {
    co_return Error(UV_EPROTO);
  }
  const int error = nat::PcpResultError((*decoded).result);
  if (error != 0) {
    co_return Error(error);
  }
  co_return *decoded;
}

Task<Result<nat::PcpPeerReply>> PcpPeer(Session& session, const nat::PcpPeerRequest& request,
                                        CancelToken token) {
  const std::string nonce = MakePcpNonce();
  if (nonce.empty()) {
    co_return Error(UV_EIO);
  }
  const Endpoint gateway = session.gateway;
  const Endpoint local = session.local;
  const std::string wire = PcpEncodePeerWire(request, nonce, local);
  if (wire.empty()) {
    co_return Error(UV_EINVAL);
  }
  std::string_view nonce_view(nonce);
  auto accept = [gateway, local, nonce_view](const Endpoint& from, std::string_view payload) {
    return from == gateway && PcpDecodePeerWire(nonce_view, local, payload).has_value();
  };
  Result<std::string> answer = co_await session.RoundTrip(wire, token, accept);
  UVPP_TRY(reply, std::move(answer));
  std::optional<nat::PcpPeerReply> decoded = PcpDecodePeerWire(nonce, local, *reply);
  if (!decoded.has_value()) {
    co_return Error(UV_EPROTO);
  }
  const int error = nat::PcpResultError((*decoded).result);
  if (error != 0) {
    co_return Error(error);
  }
  if ((*decoded).internal_port != request.internal_port) {
    co_return Error(UV_EPROTO);
  }
  co_return *decoded;
}

Task<Result<nat::PcpThirdPartyReply>> PcpThirdParty(Session& session,
                                                      const nat::PcpThirdPartyRequest& request,
                                                      CancelToken token) {
  const std::string nonce = MakePcpNonce();
  if (nonce.empty()) {
    co_return Error(UV_EIO);
  }
  const Endpoint gateway = session.gateway;
  const Endpoint local = session.local;
  const std::string wire = PcpEncodeThirdPartyWire(request, nonce, local);
  if (wire.empty()) {
    co_return Error(UV_EINVAL);
  }
  std::string_view nonce_view(nonce);
  auto accept = [gateway, local, nonce_view](const Endpoint& from, std::string_view payload) {
    return from == gateway && PcpDecodeThirdPartyWire(nonce_view, local, payload).has_value();
  };
  Result<std::string> answer = co_await session.RoundTrip(wire, token, accept);
  UVPP_TRY(reply, std::move(answer));
  std::optional<nat::PcpThirdPartyReply> decoded =
      PcpDecodeThirdPartyWire(nonce, local, *reply);
  if (!decoded.has_value()) {
    co_return Error(UV_EPROTO);
  }
  const int error = nat::PcpResultError((*decoded).result);
  if (error != 0) {
    co_return Error(error);
  }
  if ((*decoded).internal_port != request.internal_port) {
    co_return Error(UV_EPROTO);
  }
  co_return *decoded;
}

/// One MAP request/response exchange, shared by `Map`, `MapFiltered` and `Unmap`.
/// `filters` is by value on purpose: the coroutine frame owns it, so a caller's
/// temporary vector cannot dangle across a suspension.
Task<Result<nat::Mapping>> PcpMap(Session& session, const nat::MappingRequest& request,
                                  std::vector<nat::PcpFilter> filters, CancelToken token) {
  std::uint64_t first = 0;
  std::uint64_t second = 0;
  std::string nonce(kPcpNonceSize, '\0');
  const bool random_ok = RandomUInt64(&first) == 0 && RandomUInt64(&second) == 0;
  if (!random_ok) {
    // A zero nonce is legal on the wire, but then a reply to a *different* request
    // from this client would be indistinguishable. A dead CSPRNG is worth reporting.
    co_return Error(UV_EIO);
  }
  for (std::size_t i = 0; i < 8; ++i) {
    nonce[i] = static_cast<char>((first >> (8 * i)) & 0xFF);
  }
  for (std::size_t i = 0; i < 4; ++i) {
    nonce[8 + i] = static_cast<char>((second >> (8 * i)) & 0xFF);
  }

  const Endpoint gateway = session.gateway;
  const Endpoint local = session.local;
  const std::string wire = PcpEncodeMapWire(request, nonce, local, filters);
  // Captures are trivially copyable (the nonce as a view), and the lambda is a named
  // local: a temporary argument whose type owns memory is not safe to hand to a
  // coroutine under GCC 11 (DESIGN.md §17.27).
  const std::string_view nonce_view(nonce);
  auto accept = [gateway, local, nonce_view](const Endpoint& from, std::string_view payload) {
    return from == gateway && PcpDecodeMapWire(nonce_view, local, payload).has_value();
  };

  Result<std::string> answer = co_await session.RoundTrip(wire, token, accept);
  UVPP_TRY(reply, std::move(answer));

  const std::optional<PcpReplyInternal> decoded = PcpDecodeMapWire(nonce, local, *reply);
  if (!decoded.has_value()) {
    co_return Error(UV_EPROTO);
  }
  const int error = PcpError((*decoded).result);
  if (error != 0) {
    co_return Error(error);
  }
  if ((*decoded).internal_port != request.internal_port) {
    co_return Error(UV_EPROTO);
  }

  nat::Mapping mapping;
  mapping.protocol = request.protocol;
  mapping.external_address = (*decoded).external_address;
  mapping.internal_port = request.internal_port;
  mapping.external_port = (*decoded).external_port;
  mapping.lifetime_seconds = (*decoded).lifetime;
  co_return mapping;
}

}  // namespace

// --- default gateway ----------------------------------------------------------

#if defined(_WIN32)

Result<DefaultGateway> FindDefaultGatewayIpv4() {
  MIB_IPFORWARD_ROW2 row{};
  SOCKADDR_INET destination{};
  destination.si_family = AF_INET;  // 0.0.0.0: "anywhere"
  const NETIO_STATUS status = ::GetBestRoute2(nullptr, 0, nullptr, &destination, 0, &row, nullptr);
  if (status == ERROR_NOT_FOUND) {
    return Error(UV_ENOENT);
  }
  if (status != NO_ERROR) {
    return Error(UV_EIO);
  }
  if (row.NextHop.si_family != AF_INET || row.NextHop.Ipv4.sin_addr.s_addr == 0) {
    return Error(UV_ENOENT);
  }
  Endpoint gateway;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&row.NextHop.Ipv4),
                             sizeof(row.NextHop.Ipv4), &gateway) < 0) {
    return Error(UV_ENOENT);
  }
  // Translating the LUID to a name takes another API that can fail for a route that is
  // still perfectly usable; the name is informational, so an empty one will do.
  return DefaultGateway{gateway, std::string()};
}

#elif defined(__APPLE__)

namespace {

/// Reads `name` out of the AF_LINK address of an interface (sockaddr_dl).
std::string LinkName(const sockaddr* address) {
  if (address->sa_family != AF_LINK) {
    return std::string();
  }
  const auto* link = reinterpret_cast<const sockaddr_dl*>(address);
  if (link->sdl_nlen == 0) {
    return std::string();
  }
  return std::string(link->sdl_data, link->sdl_nlen);
}

}  // namespace

Result<DefaultGateway> FindDefaultGatewayIpv4() {
  int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_DUMP, 0};
  std::size_t needed = 0;
  if (::sysctl(mib, 6, nullptr, &needed, nullptr, 0) != 0) {
    return Error(uv_translate_sys_error(errno));
  }
  if (needed == 0) {
    return Error(UV_ENOENT);
  }

  std::string buffer(needed, '\0');
  if (::sysctl(mib, 6, buffer.data(), &needed, nullptr, 0) != 0) {
    return Error(uv_translate_sys_error(errno));
  }

  const char* cursor = buffer.data();
  const char* end = cursor + needed;
  while (cursor + sizeof(rt_msghdr) <= end) {
    const auto* header = reinterpret_cast<const rt_msghdr*>(cursor);
    if (header->rtm_msglen < sizeof(rt_msghdr) || cursor + header->rtm_msglen > end) {
      break;
    }
    const bool usable = header->rtm_type == RTM_GET && (header->rtm_flags & RTF_UP) != 0 &&
                        (header->rtm_flags & RTF_GATEWAY) != 0 && header->rtm_addrs != 0;
    if (usable) {
      Endpoint destination;
      Endpoint gateway;
      std::string interface_name;
      const char* sa = cursor + sizeof(rt_msghdr);
      const char* sa_end = cursor + header->rtm_msglen;
      for (int index = 0; index < RTAX_MAX && sa + sizeof(sockaddr) <= sa_end; ++index) {
        if ((header->rtm_addrs & (1 << index)) == 0) {
          continue;
        }
        const auto* address = reinterpret_cast<const sockaddr*>(sa);
        if (address->sa_len == 0) {
          break;
        }
        if (index == RTAX_DST) {
          (void)Endpoint::FromSockaddr(address, address->sa_len, &destination);
        } else if (index == RTAX_GATEWAY) {
          (void)Endpoint::FromSockaddr(address, address->sa_len, &gateway);
        } else if (index == RTAX_IFP) {
          interface_name = LinkName(address);
        }
        sa += (address->sa_len + 3) & ~static_cast<std::size_t>(3);
      }
      const bool is_default = destination.valid() && destination.family() == AF_INET &&
                              Ipv4Bytes(destination) == std::array<std::uint8_t, 4>{};
      if (is_default && gateway.valid() && gateway.family() == AF_INET) {
        // macOS exposes no per-route metric here; the first default route the kernel
        // lists is the one it uses.
        return DefaultGateway{gateway, std::move(interface_name)};
      }
    }
    cursor += header->rtm_msglen;
  }
  return Error(UV_ENOENT);
}

#else

Result<DefaultGateway> FindDefaultGatewayIpv4() {
  // /proc/net/route is the one IPv4 routing table that exists on every Linux and
  // Android device without a netlink socket - and it is what `ip route` reads too.
  std::FILE* file = std::fopen("/proc/net/route", "r");
  if (file == nullptr) {
    return Error(uv_translate_sys_error(errno));
  }

  DefaultGateway best;
  unsigned long best_metric = 0;
  bool have_best = false;
  bool header = true;
  char line[512];
  while (std::fgets(line, sizeof(line), file) != nullptr) {
    if (header) {
      header = false;  // the first line holds the column names
      continue;
    }
    char interface_name[64] = {};
    unsigned long destination = 0;
    unsigned long gateway = 0;
    unsigned long flags = 0;
    unsigned long ref_count = 0;
    unsigned long use = 0;
    unsigned long metric = 0;
    unsigned long mask = 0;
    const int fields = std::sscanf(line, "%63s %lx %lx %lx %lu %lu %lu %lx", interface_name,
                                   &destination, &gateway, &flags, &ref_count, &use, &metric, &mask);
    if (fields < 8) {
      continue;
    }
    constexpr unsigned long kRouteUp = 0x0001;
    constexpr unsigned long kRouteGateway = 0x0002;
    if (destination != 0 || gateway == 0 || (flags & kRouteUp) == 0 ||
        (flags & kRouteGateway) == 0) {
      continue;
    }
    if (have_best && metric >= best_metric) {
      continue;
    }
    // The file prints the address as a host-order integer of the network-order bytes,
    // so the value has to be byte-swapped back before it becomes an address.
    const std::uint32_t bits = static_cast<std::uint32_t>(gateway);
    const std::array<std::uint8_t, 4> bytes = {
        static_cast<std::uint8_t>(bits & 0xFF), static_cast<std::uint8_t>((bits >> 8) & 0xFF),
        static_cast<std::uint8_t>((bits >> 16) & 0xFF),
        static_cast<std::uint8_t>((bits >> 24) & 0xFF)};
    best.gateway = Ipv4FromBytes(bytes.data(), 0);
    best.interface_name = interface_name;
    best_metric = metric;
    have_best = true;
  }
  std::fclose(file);

  if (!have_best) {
    return Error(UV_ENOENT);
  }
  return best;
}

#endif

// --- NAT-PMP client -----------------------------------------------------------

namespace nat {

namespace {

PmpOptions Normalize(PmpOptions options) {
  if (options.attempts < 1) {
    options.attempts = 1;
  }
  if (options.initial_timeout.count() <= 0) {
    options.initial_timeout = std::chrono::milliseconds(1);
  }
  return options;
}

/// Fills in the gateway (routing table) and, when the caller named no port, the
/// protocol's well-known one. An address that already carries a port keeps it: a
/// gateway reachable through a forward of its own is a real case, and silently
/// rewriting 5351 over the caller's port would make it unreachable.
Result<Endpoint> ResolveGateway(Endpoint gateway, std::uint16_t port) {
  if (!gateway.valid()) {
    Result<DefaultGateway> found = FindDefaultGatewayIpv4();
    if (!found) {
      return Error(found.error());
    }
    gateway = (*found).gateway;
  }
  if (!gateway.valid()) {
    return Error(UV_ENOENT);
  }
  if (gateway.port() != 0) {
    return gateway;
  }
  return WithPort(gateway, port);
}

}  // namespace

struct Pmp::Impl {
  PmpOptions options;
  Session session;
};

Pmp::Pmp(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Pmp::~Pmp() = default;

Result<std::shared_ptr<Pmp>> Pmp::Create(Loop* loop, PmpOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  options = Normalize(options);
  Result<Endpoint> gateway = ResolveGateway(options.gateway, options.gateway_port);
  if (!gateway) {
    return Error(gateway.error());
  }
  options.gateway = *gateway;

  auto impl = std::make_unique<Impl>();
  impl->options = options;
  impl->session.loop = loop;
  impl->session.gateway = options.gateway;
  impl->session.initial_timeout = options.initial_timeout;
  impl->session.attempts = options.attempts;

  auto mapper = std::shared_ptr<Pmp>(new Pmp(std::move(impl)));
  const Result<void> opened = mapper->impl_->session.Open();
  if (!opened) {
    return Error(opened.error());
  }
  return mapper;
}

Endpoint Pmp::gateway() const { return impl_->session.gateway; }

Loop* Pmp::loop() const noexcept { return impl_->session.loop; }

const PmpOptions& Pmp::options() const noexcept { return impl_->options; }

void Pmp::set_options(PmpOptions options) noexcept {
  options = Normalize(options);
  if (options.gateway.valid()) {
    if (options.gateway.port() == 0) {
      options.gateway = WithPort(options.gateway, options.gateway_port);
    }
    impl_->session.gateway = options.gateway;
  }
  impl_->options = options;
  impl_->session.initial_timeout = options.initial_timeout;
  impl_->session.attempts = options.attempts;
}


// --- NAT-PMP wire format: the public half (see nat.h) -------------------------

std::uint8_t PmpReplyOpcode(Protocol protocol) noexcept {
  return static_cast<std::uint8_t>(PmpOpcode(protocol) | 0x80);
}

bool IsPmpReply(std::string_view payload, std::uint8_t request_opcode) noexcept {
  if (payload.size() < kPmpHeaderSize) {
    return false;
  }
  if (static_cast<std::uint8_t>(payload[0]) != kPmpVersion) {
    return false;
  }
  // A reply carries the request opcode with the high bit set (RFC 6886 §3.2).
  return static_cast<std::uint8_t>(payload[1]) == static_cast<std::uint8_t>(request_opcode | 0x80);
}

std::string PmpEncodeMap(const MappingRequest& request) {
  std::string out;
  out.push_back(static_cast<char>(kPmpVersion));
  out.push_back(static_cast<char>(PmpOpcode(request.protocol)));
  PutU16(out, 0);  // reserved
  PutU16(out, request.internal_port);
  PutU16(out, request.suggested_external_port);
  PutU32(out, request.lifetime_seconds);
  return out;
}

std::string PmpEncodeAddressQuery() {
  std::string out;
  out.push_back(static_cast<char>(kPmpVersion));
  out.push_back(0x00);  // opcode 0: "what is my external address"
  return out;
}

Result<Mapping> DecodePmpMapReply(std::string_view payload, Protocol protocol,
                                 std::uint16_t internal_port) {
  if (internal_port == 0) {
    return Error(UV_EINVAL);
  }
  if (payload.size() < kPmpMapReplySize) {
    return Error(UV_EPROTO);
  }
  if (static_cast<std::uint8_t>(payload[1]) != PmpReplyOpcode(protocol)) {
    return Error(UV_EPROTO);
  }
  const int error = PmpError(GetU16(payload, 2));
  if (error != 0) {
    return Error(error);
  }
  if (GetU16(payload, 8) != internal_port) {
    // 回显的内部端口不是我们的：这是别人的应答（或者网关串了），不能当成自己的映射。
    return Error(UV_EPROTO);
  }
  Mapping mapping;
  mapping.protocol = protocol;
  mapping.internal_port = internal_port;
  mapping.external_port = GetU16(payload, 10);
  mapping.lifetime_seconds = GetU32(payload, 12);
  return mapping;
}

Result<Endpoint> DecodePmpAddressReply(std::string_view payload) {
  if (payload.size() < kPmpAddressReplySize) {
    return Error(UV_EPROTO);
  }
  const int error = PmpError(GetU16(payload, 2));
  if (error != 0) {
    return Error(error);
  }
  const auto* address = reinterpret_cast<const std::uint8_t*>(payload.data()) + kPmpHeaderSize;
  Endpoint endpoint = Ipv4FromBytes(address, 0);
  if (!endpoint.valid()) {
    return Error(UV_EPROTO);
  }
  return endpoint;
}

Task<Result<Endpoint>> Pmp::ExternalAddress(CancelToken token) {
  const Endpoint gateway = impl_->session.gateway;
  const std::string query = PmpEncodeAddressQuery();
  auto accept = [gateway](const Endpoint& from, std::string_view payload) {
    return PmpAccepts(gateway, 0x00, from, payload);
  };
  Result<std::string> answer = co_await impl_->session.RoundTrip(query, token, accept);
  UVPP_TRY(wire, std::move(answer));
  if ((*wire).size() < kPmpAddressReplySize) {
    co_return Error(UV_EPROTO);
  }
  const int error = PmpError(GetU16(*wire, 2));
  if (error != 0) {
    co_return Error(error);
  }
  const auto* address = reinterpret_cast<const std::uint8_t*>((*wire).data()) + kPmpHeaderSize;
  Endpoint endpoint = Ipv4FromBytes(address, 0);
  if (!endpoint.valid()) {
    co_return Error(UV_EPROTO);
  }
  co_return endpoint;
}

Task<Result<Mapping>> Pmp::Map(const MappingRequest& request, CancelToken token) {
  if (request.internal_port == 0) {
    co_return Error(UV_EINVAL);
  }
  const Endpoint gateway = impl_->session.gateway;
  const std::uint8_t opcode = PmpOpcode(request.protocol);
  const std::uint16_t internal_port = request.internal_port;
  const std::string query = PmpEncodeMap(request);

  // The reply echoes the internal port. A different one is an answer to a request we
  // did not make, and believing it would hand the caller somebody else's mapping -
  // so it is rejected as "not ours" here, inside the window, and the retransmission
  // schedule keeps running (the same contract as a STUN transaction id mismatch).
  auto accept = [gateway, opcode, internal_port](const Endpoint& from, std::string_view payload) {
    if (!PmpAccepts(gateway, opcode, from, payload)) {
      return false;
    }
    if (payload.size() < kPmpMapReplySize) {
      return true;  // malformed: let the caller turn it into UV_EPROTO
    }
    if (GetU16(payload, 2) != 0) {
      return true;  // a refusal answers this request whatever port it echoes
    }
    return GetU16(payload, 8) == internal_port;
  };
  Result<std::string> answer = co_await impl_->session.RoundTrip(query, token, accept);
  UVPP_TRY(wire, std::move(answer));
  if ((*wire).size() < kPmpMapReplySize) {
    co_return Error(UV_EPROTO);
  }

  const int error = PmpError(GetU16(*wire, 2));
  if (error != 0) {
    co_return Error(error);
  }

  Mapping mapping;
  mapping.protocol = request.protocol;
  mapping.internal_port = internal_port;
  mapping.external_port = GetU16(*wire, 10);
  mapping.lifetime_seconds = GetU32(*wire, 12);
  co_return mapping;
}

Task<Result<Mapping>> Pmp::Unmap(Protocol protocol, std::uint16_t internal_port,
                                 CancelToken token) {
  MappingRequest request;
  request.protocol = protocol;
  request.internal_port = internal_port;
  request.suggested_external_port = 0;
  request.lifetime_seconds = 0;
  co_return co_await Map(request, token);
}

// --- PCP client ---------------------------------------------------------------

struct Pcp::Impl {
  PcpOptions options;
  Session session;
  pcp_peer_policy policy;
};

Pcp::Pcp(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Pcp::~Pcp() = default;

Result<std::shared_ptr<Pcp>> Pcp::Create(Loop* loop, PcpOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  options = Normalize(options);
  Result<Endpoint> gateway = ResolveGateway(options.gateway, options.gateway_port);
  if (!gateway) {
    return Error(gateway.error());
  }
  options.gateway = *gateway;
  if (options.gateway.family() != AF_INET && options.gateway.family() != AF_INET6) {
    return Error(UV_ENOTSUP);
  }

  auto impl = std::make_unique<Impl>();
  impl->options = options;
  impl->session.loop = loop;
  impl->session.gateway = options.gateway;
  impl->session.initial_timeout = options.initial_timeout;
  impl->session.attempts = options.attempts;
  impl->session.jitter_retransmit = true;

  auto mapper = std::shared_ptr<Pcp>(new Pcp(std::move(impl)));
  const Result<void> opened = mapper->impl_->session.Open();
  if (!opened) {
    return Error(opened.error());
  }
  return mapper;
}

Endpoint Pcp::gateway() const { return impl_->session.gateway; }

Loop* Pcp::loop() const noexcept { return impl_->session.loop; }

const PcpOptions& Pcp::options() const noexcept { return impl_->options; }

void Pcp::set_options(PcpOptions options) noexcept {
  options = Normalize(options);
  if (options.gateway.valid()) {
    if (options.gateway.port() == 0) {
      options.gateway = WithPort(options.gateway, options.gateway_port);
    }
    impl_->session.gateway = options.gateway;
  }
  impl_->options = options;
  impl_->session.initial_timeout = options.initial_timeout;
  impl_->session.attempts = options.attempts;
}

Task<Result<Mapping>> Pcp::Map(const MappingRequest& request, CancelToken token) {
  if (request.internal_port == 0) {
    co_return Error(UV_EINVAL);
  }
  if (!request.filters.empty()) {
    // The filters field is a wire carrier; sending it is still gated by the same
    // allow_filter policy as MapFiltered (a request with filters is never "plain").
    co_return co_await MapFiltered(request, request.filters, token);
  }
  co_return co_await PcpMap(impl_->session, request, {}, token);
}

Task<Result<Mapping>> Pcp::MapFiltered(const MappingRequest& request,
                                       std::vector<PcpFilter> filters, CancelToken token) {
  // Off by default, same reason as THIRD_PARTY: the FILTER option changes what the
  // gateway lets through, which is a policy decision the caller has to own.
  if (!impl_->policy.allow_filter) {
    co_return Error(UV_EACCES);
  }
  if (request.internal_port == 0 || request.lifetime_seconds == 0 || filters.empty()) {
    co_return Error(UV_EINVAL);
  }
  for (const PcpFilter& filter : filters) {
    if (!PcpFilterValidWire(filter)) {
      co_return Error(UV_EINVAL);
    }
  }
  co_return co_await PcpMap(impl_->session, request, std::move(filters), token);
}

Task<Result<Mapping>> Pcp::Unmap(Protocol protocol, std::uint16_t internal_port,
                                 CancelToken token) {
  MappingRequest request;
  request.protocol = protocol;
  request.internal_port = internal_port;
  request.suggested_external_port = 0;
  request.lifetime_seconds = 0;
  co_return co_await PcpMap(impl_->session, request, {}, token);
}

Task<Result<PcpAnnounceReply>> Pcp::Announce(std::uint32_t lifetime_seconds,
                                             CancelToken token) {
  co_return co_await PcpAnnounce(impl_->session, lifetime_seconds, token);
}

void Pcp::SetPeerPolicy(pcp_peer_policy policy) noexcept { impl_->policy = std::move(policy); }

const pcp_peer_policy& Pcp::peer_policy() const noexcept { return impl_->policy; }

namespace {

/// Rebuild an endpoint named by an IP-only `Endpoint` plus a port.  `Endpoint`
/// carries the port in its own field, but a "bare address" from config may come
/// with port 0; the caller's explicit port then wins.
Endpoint WithPort(const Endpoint& address, std::uint16_t port) {
  if (address.port() != 0) {
    return address;
  }
  std::string host = address.ToString();
  const std::size_t colon = host.rfind(':');
  if (colon != std::string::npos) {
    host.resize(colon);
  }
  if (host.find(':') != std::string::npos) {
    host = "[" + host + "]";
  }
  return Endpoint::FromString((host + ":" + std::to_string(port)).c_str(), 0);
}

/// Exact IP + port membership.  A whitelist entry with port 0 means "any port".
bool Allowlisted(const std::vector<Endpoint>& allowlist, const Endpoint& target) {
  if (!target.valid()) {
    return false;
  }
  const std::string target_text = target.ToString();
  const std::size_t tcol = target_text.rfind(':');
  const std::string target_bare =
      tcol == std::string::npos ? target_text : target_text.substr(0, tcol);
  for (const Endpoint& candidate : allowlist) {
    if (!candidate.valid() || candidate.family() != target.family()) {
      continue;
    }
    if (candidate.port() != 0 && candidate.port() != target.port()) {
      continue;
    }
    const std::string candidate_text = candidate.ToString();
    const std::size_t ccol = candidate_text.rfind(':');
    const std::string candidate_bare =
        ccol == std::string::npos ? candidate_text : candidate_text.substr(0, ccol);
    if (candidate_bare == target_bare) {
      return true;
    }
  }
  return false;
}

}  // namespace

Task<Result<PcpPeerReply>> Pcp::Peer(const PcpPeerRequest& request, CancelToken token) {
  if (!impl_->policy.allow_peer) {
    co_return Error(UV_EACCES);
  }
  if (!request.remote.valid() || request.remote_port == 0 || request.internal_port == 0) {
    co_return Error(UV_EINVAL);
  }
  Endpoint target = request.remote;
  if (target.port() == 0) {
    // Endpoint carries only an IP; build the endpoint with the requested port.
    const std::string host = target.ToString();
    const std::size_t colon = host.rfind(':');
    const std::string bare = colon == std::string::npos ? host : host.substr(0, colon);
    target = Endpoint::FromString((bare + ":" + std::to_string(request.remote_port)).c_str(), 0);
    if (!target.valid()) {
      co_return Error(UV_EINVAL);
    }
  }
  bool allowed = false;
  for (const Endpoint& candidate : impl_->policy.peer_allowlist) {
    if (!candidate.valid()) {
      continue;
    }
    if (candidate.family() != target.family()) {
      continue;
    }
    if (candidate.port() != 0 && candidate.port() != request.remote_port) {
      continue;
    }
    // Compare addresses by formatting with a common port.
    const std::string candidate_host = candidate.ToString();
    const std::size_t ccol = candidate_host.rfind(':');
    const std::string cand_bare = ccol == std::string::npos ? candidate_host : candidate_host.substr(0, ccol);
    const std::string target_host = target.ToString();
    const std::size_t tcol = target_host.rfind(':');
    const std::string target_bare = tcol == std::string::npos ? target_host : target_host.substr(0, tcol);
    if (cand_bare == target_bare) {
      allowed = true;
      break;
    }
  }
  if (!allowed) {
    co_return Error(UV_EACCES);
  }
  co_return co_await PcpPeer(impl_->session, request, token);
}

Task<Result<PcpThirdPartyReply>> Pcp::ThirdParty(const PcpThirdPartyRequest& request,
                                                    CancelToken token) {
  // Off by default: a gateway mapping on behalf of a third party is exactly the
  // primitive a NAT-traversal amplifier needs, so it takes an explicit opt-in plus
  // an exact address/port whitelist hit.
  if (!impl_->policy.allow_third_party) {
    co_return Error(UV_EACCES);
  }
  if (!request.third_party.valid() || request.internal_port == 0) {
    co_return Error(UV_EINVAL);
  }
  const std::uint16_t port =
      request.third_party_port == 0 ? request.third_party.port() : request.third_party_port;
  if (port == 0) {
    co_return Error(UV_EINVAL);
  }
  const Endpoint target = WithPort(request.third_party, port);
  if (!target.valid() || !Allowlisted(impl_->policy.third_party_allowlist, target)) {
    co_return Error(UV_EACCES);
  }
  co_return co_await PcpThirdParty(impl_->session, request, token);
}

pcp_result_code PcpResultCode(std::uint8_t raw) noexcept {
  switch (raw) {
    case 0: return pcp_result_code::kSuccess;
    case 1: return pcp_result_code::kUnsupportedVersion;
    case 2: return pcp_result_code::kNotAuthorized;
    case 3: return pcp_result_code::kMalformedRequest;
    case 4: return pcp_result_code::kUnsupportedOpcode;
    case 5: return pcp_result_code::kUnsupportedOption;
    case 6: return pcp_result_code::kMalformedOption;
    case 7: return pcp_result_code::kNetworkFailure;
    case 8: return pcp_result_code::kNoResources;
    case 9: return pcp_result_code::kUnsupportedProtocol;
    case 10: return pcp_result_code::kUserExQuota;
    case 11: return pcp_result_code::kCannotProvideExternal;
    case 12: return pcp_result_code::kAddressMismatch;
    case 13: return pcp_result_code::kExcessiveRemotePeers;
    default: return pcp_result_code::kUnknown;
  }
}

const char* PcpResultName(pcp_result_code code) noexcept {
  switch (code) {
    case pcp_result_code::kSuccess: return "SUCCESS";
    case pcp_result_code::kUnsupportedVersion: return "UNSUPP_VERSION";
    case pcp_result_code::kNotAuthorized: return "NOT_AUTHORIZED";
    case pcp_result_code::kMalformedRequest: return "MALFORMED_REQUEST";
    case pcp_result_code::kUnsupportedOpcode: return "UNSUPP_OPCODE";
    case pcp_result_code::kUnsupportedOption: return "UNSUPP_OPTION";
    case pcp_result_code::kMalformedOption: return "MALFORMED_OPTION";
    case pcp_result_code::kNetworkFailure: return "NETWORK_FAILURE";
    case pcp_result_code::kNoResources: return "NO_RESOURCES";
    case pcp_result_code::kUnsupportedProtocol: return "UNSUPP_PROTOCOL";
    case pcp_result_code::kUserExQuota: return "USER_EX_QUOTA";
    case pcp_result_code::kCannotProvideExternal: return "CANNOT_PROVIDE_EXTERNAL";
    case pcp_result_code::kAddressMismatch: return "ADDRESS_MISMATCH";
    case pcp_result_code::kExcessiveRemotePeers: return "EXCESSIVE_REMOTE_PEERS";
    default: return "UNKNOWN";
  }
}

int PcpResultError(std::uint8_t result) noexcept { return PcpError(result); }

std::string PcpEncodeAnnounce(std::string_view nonce, const Endpoint& client,
                              std::uint32_t lifetime_seconds) {
  return PcpEncodeAnnounceWire(nonce, client, lifetime_seconds);
}

std::optional<PcpAnnounceReply> PcpDecodeAnnounce(std::string_view nonce,
                                                  const Endpoint& client,
                                                  std::string_view payload) {
  if (nonce.size() != kPcpNonceSize || !client.valid()) {
    return std::nullopt;
  }
  return PcpDecodeAnnounceWire(client, payload);
}

std::string PcpEncodePeer(const PcpPeerRequest& request, std::string_view nonce,
                          const Endpoint& client) {
  return PcpEncodePeerWire(request, nonce, client);
}

std::optional<PcpPeerReply> PcpDecodePeer(std::string_view nonce, const Endpoint& client,
                                          std::string_view payload) {
  if (!client.valid()) {
    return std::nullopt;
  }
  return PcpDecodePeerWire(nonce, client, payload);
}

std::string PcpEncodeThirdParty(const PcpThirdPartyRequest& request, std::string_view nonce,
                                const Endpoint& client) {
  return PcpEncodeThirdPartyWire(request, nonce, client);
}

std::optional<PcpThirdPartyReply> PcpDecodeThirdParty(std::string_view nonce,
                                                      const Endpoint& client,
                                                      std::string_view payload) {
  return PcpDecodeThirdPartyWire(nonce, client, payload);
}

std::string PcpEncodeMap(const MappingRequest& request, std::string_view nonce,
                         const Endpoint& client) {
  if (nonce.size() != 12 || !client.valid() ||
      (client.family() != AF_INET && client.family() != AF_INET6)) {
    return {};
  }
  if (!request.filters.empty()) {
    if (request.lifetime_seconds == 0) {
      return {};  // a delete MAP must not carry FILTER (RFC 6887 §13.3)
    }
    for (const PcpFilter& filter : request.filters) {
      if (!PcpFilterValidWire(filter)) {
        return {};
      }
    }
  }
  return PcpEncodeMapWire(request, nonce, client, request.filters);
}

bool PcpFilterValid(const PcpFilter& filter) noexcept { return PcpFilterValidWire(filter); }

std::string PcpEncodeFilter(const PcpFilter& filter) {
  if (!PcpFilterValidWire(filter)) {
    return {};
  }
  return EncodePcpFilterOption(filter);
}

std::string PcpEncodeMapFiltered(const MappingRequest& request, std::string_view nonce,
                                 const Endpoint& client, const std::vector<PcpFilter>& filters) {
  if (nonce.size() != 12 || !client.valid() ||
      (client.family() != AF_INET && client.family() != AF_INET6)) {
    return {};
  }
  // RFC 6887 §13.3: a lifetime-0 MAP carrying FILTER is a MALFORMED_OPTION on the
  // server side, so refuse to build one instead of sending a request that can only
  // be rejected.
  if (request.lifetime_seconds == 0) {
    return {};
  }
  for (const PcpFilter& filter : filters) {
    if (!PcpFilterValidWire(filter)) {
      return {};
    }
  }
  return PcpEncodeMapWire(request, nonce, client, filters);
}

std::optional<std::vector<PcpFilter>> PcpDecodeMapFilters(std::string_view payload) {
  if (payload.size() < kPcpMapSize || static_cast<std::uint8_t>(payload[0]) != kPcpVersion ||
      (static_cast<std::uint8_t>(payload[1]) & 0x7F) != kPcpOpcodeMap) {
    return std::nullopt;
  }
  std::vector<PcpFilter> filters;
  std::size_t offset = kPcpMapSize;
  while (offset < payload.size()) {
    if (payload.size() - offset < 4) {
      return std::nullopt;  // truncated TLV header
    }
    const std::uint8_t code = static_cast<std::uint8_t>(payload[offset]);
    const std::uint16_t length = GetU16(payload, offset + 2);
    if (length % 4 != 0 || payload.size() - offset - 4 < length) {
      return std::nullopt;
    }
    if (code == kPcpOptionFilter) {
      if (length != 20) {
        return std::nullopt;
      }
      PcpFilter filter;
      filter.prefix_length = static_cast<std::uint8_t>(payload[offset + 5]);
      filter.remote_port = GetU16(payload, offset + 6);
      const auto* address = reinterpret_cast<const std::uint8_t*>(payload.data()) + offset + 8;
      filter.remote = PcpAddressFromBytes(address, filter.remote_port);
      filters.push_back(filter);
    }
    offset += 4 + static_cast<std::size_t>(length);
  }
  return filters;
}

std::optional<PcpMapReply> PcpDecodeMap(std::string_view nonce, const Endpoint& client,
                                        std::string_view payload) {
  if (nonce.size() != 12 || !client.valid() ||
      (client.family() != AF_INET && client.family() != AF_INET6)) {
    return std::nullopt;
  }
  const std::optional<PcpReplyInternal> internal = PcpDecodeMapWire(nonce, client, payload);
  if (!internal.has_value()) {
    return std::nullopt;
  }
  PcpMapReply reply;
  reply.result = (*internal).result;
  reply.code = nat::PcpResultCode(reply.result);
  reply.lifetime = (*internal).lifetime;
  reply.internal_port = (*internal).internal_port;
  reply.external_port = (*internal).external_port;
  reply.external_address = (*internal).external_address;
  return reply;
}

}  // namespace nat
}  // namespace uvpp
