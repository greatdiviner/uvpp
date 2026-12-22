
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/stun.h>

#include <uvpp/error.h>
#include <uvpp/go.h>
#include <uvpp/loop.h>
#include <uvpp/random.h>
#include <uvpp/udp.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <utility>

namespace uvpp {
namespace stun {
namespace {

constexpr std::uint8_t kCookieBytes[4] = {0x21, 0x12, 0xA4, 0x42};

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

/// The value of MAPPED-ADDRESS / XOR-MAPPED-ADDRESS / RESPONSE-ORIGIN / OTHER-ADDRESS:
/// reserved byte, family, port, address - with port and address optionally XORed
/// against the magic cookie (and the transaction id, for IPv6).
///
/// An empty string means "do not write this attribute" (invalid endpoint).
std::string EncodeAddress(const Endpoint& endpoint, bool xored, const TransactionId& id) {
  const int family = endpoint.family();
  if (family != AF_INET && family != AF_INET6) {
    return std::string();
  }
  std::uint8_t address[16] = {};
  std::size_t length = 0;
  if (family == AF_INET) {
    const auto* in = reinterpret_cast<const sockaddr_in*>(endpoint.raw());
    std::memcpy(address, &in->sin_addr, 4);
    length = 4;
  } else {
    const auto* in6 = reinterpret_cast<const sockaddr_in6*>(endpoint.raw());
    std::memcpy(address, &in6->sin6_addr, 16);
    length = 16;
  }

  std::uint16_t port = endpoint.port();
  if (xored) {
    port = static_cast<std::uint16_t>(port ^ (kMagicCookie >> 16));
    for (std::size_t i = 0; i < 4; ++i) {
      address[i] ^= kCookieBytes[i];
    }
    for (std::size_t i = 0; i < kTransactionIdSize; ++i) {
      address[4 + i] ^= id[i];
    }
  }

  std::string out;
  out.push_back(0);
  out.push_back(static_cast<char>(family == AF_INET ? 0x01 : 0x02));
  PutU16(out, port);
  out.append(reinterpret_cast<const char*>(address), length);
  return out;
}

std::optional<Endpoint> DecodeAddress(std::string_view value, bool xored, const TransactionId& id) {
  if (value.size() < 4) {
    return std::nullopt;
  }
  const std::uint8_t family = static_cast<std::uint8_t>(value[1]);
  std::uint16_t port = GetU16(value, 2);
  if (xored) {
    port = static_cast<std::uint16_t>(port ^ (kMagicCookie >> 16));
  }

  if (family == 0x01) {
    if (value.size() < 8) {
      return std::nullopt;
    }
    std::uint8_t address[4];
    for (std::size_t i = 0; i < 4; ++i) {
      address[i] = static_cast<std::uint8_t>(value[4 + i]);
    }
    if (xored) {
      for (std::size_t i = 0; i < 4; ++i) {
        address[i] ^= kCookieBytes[i];
      }
    }
    sockaddr_in in{};
    in.sin_family = AF_INET;
    in.sin_port = htons(port);
    std::memcpy(&in.sin_addr, address, 4);
    Endpoint out;
    if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in), sizeof(in), &out) < 0) {
      return std::nullopt;
    }
    return out;
  }

  if (family == 0x02) {
    if (value.size() < 20) {
      return std::nullopt;
    }
    std::uint8_t address[16];
    for (std::size_t i = 0; i < 16; ++i) {
      address[i] = static_cast<std::uint8_t>(value[4 + i]);
    }
    if (xored) {
      for (std::size_t i = 0; i < 4; ++i) {
        address[i] ^= kCookieBytes[i];
      }
      for (std::size_t i = 0; i < kTransactionIdSize; ++i) {
        address[4 + i] ^= id[i];
      }
    }
    sockaddr_in6 in6{};
    in6.sin6_family = AF_INET6;
    in6.sin6_port = htons(port);
    std::memcpy(&in6.sin6_addr, address, 16);
    Endpoint out;
    if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in6), sizeof(in6), &out) < 0) {
      return std::nullopt;
    }
    return out;
  }

  return std::nullopt;
}

/// The same address with another port - what RESPONSE-PORT asks for.
Endpoint WithPort(const Endpoint& endpoint, std::uint16_t port) {
  Endpoint out;
  if (endpoint.family() == AF_INET) {
    sockaddr_in in{};
    std::memcpy(&in, endpoint.raw(), sizeof(in));
    in.sin_port = htons(port);
    (void)Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in), sizeof(in), &out);
  } else if (endpoint.family() == AF_INET6) {
    sockaddr_in6 in6{};
    std::memcpy(&in6, endpoint.raw(), sizeof(in6));
    in6.sin6_port = htons(port);
    (void)Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in6), sizeof(in6), &out);
  }
  return out;
}

/// 96 bits from the platform CSPRNG; the fallback keeps `Encode` usable even if
/// `uv_random` fails (a weak transaction id weakens correlation, not memory safety).
TransactionId NewTransaction() {
  TransactionId id{};
  std::uint64_t words[2] = {0, 0};
  const int first = RandomUInt64(&words[0]);
  const int second = RandomUInt64(&words[1]);
  if (first < 0 || second < 0) {
    static std::atomic<std::uint64_t> counter{0};
    const auto now =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    words[0] = now;
    words[1] = counter.fetch_add(1, std::memory_order_relaxed);
  }
  std::memcpy(id.data(), words, kTransactionIdSize);
  return id;
}

}  // namespace

// --- Message -----------------------------------------------------------------

Result<Message> Message::Decode(std::string_view bytes) {
  if (bytes.size() < 20) {
    return Error(UV_EINVAL);
  }
  const std::uint16_t length = GetU16(bytes, 2);
  if (GetU32(bytes, 4) != kMagicCookie) {
    return Error(UV_EINVAL);
  }
  if (static_cast<std::size_t>(length) + 20 > bytes.size()) {
    return Error(UV_EINVAL);
  }

  Message message;
  message.type_ = static_cast<MessageType>(GetU16(bytes, 0));
  std::memcpy(message.transaction_.data(), bytes.data() + 8, kTransactionIdSize);

  const std::size_t end = 20 + length;
  std::size_t offset = 20;
  while (offset + 4 <= end) {
    const std::uint16_t type = GetU16(bytes, offset);
    const std::uint16_t size = GetU16(bytes, offset + 2);
    offset += 4;
    if (offset + size > end) {
      return Error(UV_EINVAL);
    }
    message.attributes_.push_back(Attr{type, std::string(bytes.substr(offset, size))});
    offset += (static_cast<std::size_t>(size) + 3u) & ~std::size_t{3};
  }
  return message;
}

std::string Message::Encode() const {
  std::string body;
  for (const Attr& attr : attributes_) {
    PutU16(body, attr.type);
    PutU16(body, static_cast<std::uint16_t>(attr.value.size()));
    body.append(attr.value);
    while (body.size() % 4 != 0) {
      body.push_back('\0');
    }
  }

  std::string out;
  out.reserve(20 + body.size());
  PutU16(out, static_cast<std::uint16_t>(type_));
  PutU16(out, static_cast<std::uint16_t>(body.size()));
  PutU32(out, kMagicCookie);
  out.append(reinterpret_cast<const char*>(transaction_.data()), transaction_.size());
  out.append(body);
  return out;
}

const Message::Attr* Message::Find(std::uint16_t type) const noexcept {
  for (const Attr& attr : attributes_) {
    if (attr.type == type) {
      return &attr;
    }
  }
  return nullptr;
}

bool Message::has(Attribute type) const noexcept { return Find(static_cast<std::uint16_t>(type)) != nullptr; }

std::optional<std::string_view> Message::raw(Attribute type) const noexcept {
  const Attr* attr = Find(static_cast<std::uint16_t>(type));
  if (attr == nullptr) {
    return std::nullopt;
  }
  return std::string_view(attr->value);
}

void Message::SetRawAttribute(std::uint16_t type, std::string value) {
  // Not Set(): that helper treats an empty value as "remove", which would make a
  // zero-length attribute (USE-CANDIDATE) impossible to express.
  Remove(static_cast<Attribute>(type));
  attributes_.push_back(Attr{type, std::move(value)});
}

void Message::Remove(Attribute type) {
  const auto wanted = static_cast<std::uint16_t>(type);
  attributes_.erase(std::remove_if(attributes_.begin(), attributes_.end(),
                                   [wanted](const Attr& attr) { return attr.type == wanted; }),
                    attributes_.end());
}

void Message::Set(std::uint16_t type, std::string value) {
  Remove(static_cast<Attribute>(type));
  if (!value.empty()) {
    attributes_.push_back(Attr{type, std::move(value)});
  }
}

std::optional<Endpoint> Message::Address(std::uint16_t type, bool xored) const {
  const Attr* attr = Find(type);
  if (attr == nullptr) {
    return std::nullopt;
  }
  return DecodeAddress(attr->value, xored, transaction_);
}

std::optional<Endpoint> Message::mapped_address() const {
  return Address(static_cast<std::uint16_t>(Attribute::kMappedAddress), false);
}

Result<Endpoint> Message::xor_mapped_address() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kXorMappedAddress));
  if (attr == nullptr) {
    return Error(UV_EPROTO);
  }
  std::optional<Endpoint> address = DecodeAddress(attr->value, true, transaction_);
  if (!address) {
    return Error(UV_EPROTO);
  }
  return *address;
}

std::optional<Endpoint> Message::other_address() const {
  return Address(static_cast<std::uint16_t>(Attribute::kOtherAddress), false);
}

std::optional<Endpoint> Message::response_origin() const {
  return Address(static_cast<std::uint16_t>(Attribute::kResponseOrigin), false);
}

std::optional<std::string> Message::software() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kSoftware));
  if (attr == nullptr) {
    return std::nullopt;
  }
  return attr->value;
}

std::optional<Message::ChangeRequest> Message::change_request() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kChangeRequest));
  if (attr == nullptr || attr->value.size() < 4) {
    return std::nullopt;
  }
  const std::uint32_t flags = GetU32(attr->value, 0);
  ChangeRequest change;
  change.change_ip = (flags & 0x04u) != 0;
  change.change_port = (flags & 0x02u) != 0;
  return change;
}

std::optional<std::uint16_t> Message::response_port() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kResponsePort));
  if (attr == nullptr || attr->value.size() < 2) {
    return std::nullopt;
  }
  return GetU16(attr->value, 0);
}

std::optional<Message::ErrorInfo> Message::error() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kErrorCode));
  if (attr == nullptr || attr->value.size() < 4) {
    return std::nullopt;
  }
  ErrorInfo info;
  const auto value = [&attr](std::size_t index) {
    return static_cast<std::uint8_t>(attr->value[index]);
  };
  info.code = static_cast<int>((value(2) & 0x07u) * 100u + value(3));
  info.reason.assign(attr->value, 4, std::string::npos);
  return info;
}

void Message::SetMappedAddress(const Endpoint& address) {
  Set(static_cast<std::uint16_t>(Attribute::kMappedAddress), EncodeAddress(address, false, transaction_));
}

void Message::SetXorMappedAddress(const Endpoint& address) {
  Set(static_cast<std::uint16_t>(Attribute::kXorMappedAddress),
      EncodeAddress(address, true, transaction_));
}

void Message::SetOtherAddress(const Endpoint& address) {
  Set(static_cast<std::uint16_t>(Attribute::kOtherAddress), EncodeAddress(address, false, transaction_));
}

void Message::SetResponseOrigin(const Endpoint& address) {
  Set(static_cast<std::uint16_t>(Attribute::kResponseOrigin),
      EncodeAddress(address, false, transaction_));
}

void Message::SetChangeRequest(bool change_ip, bool change_port) {
  std::uint32_t flags = 0;
  if (change_ip) {
    flags |= 0x04u;
  }
  if (change_port) {
    flags |= 0x02u;
  }
  if (flags == 0) {
    Remove(Attribute::kChangeRequest);
    return;
  }
  std::string value;
  PutU32(value, flags);
  Set(static_cast<std::uint16_t>(Attribute::kChangeRequest), std::move(value));
}

void Message::SetResponsePort(std::uint16_t port) {
  std::string value;
  PutU16(value, port);
  Set(static_cast<std::uint16_t>(Attribute::kResponsePort), std::move(value));
}

void Message::SetSoftware(std::string_view software) {
  Set(static_cast<std::uint16_t>(Attribute::kSoftware), std::string(software));
}

void Message::SetError(int code, std::string_view reason) {
  const int clamped = std::clamp(code, 300, 699);
  std::string value;
  value.push_back(0);
  value.push_back(0);
  value.push_back(static_cast<char>(clamped / 100));
  value.push_back(static_cast<char>(clamped % 100));
  value.append(reason);
  Set(static_cast<std::uint16_t>(Attribute::kErrorCode), std::move(value));
}

// --- classification ----------------------------------------------------------

Mapping ClassifyMapping(const MappingProbe& probe) {
  if (!probe.to_primary.valid() || !probe.to_alternate_ip.valid() ||
      !probe.to_alternate_port.valid()) {
    return Mapping::kUnknown;
  }
  const bool same_ip = probe.to_primary == probe.to_alternate_ip;
  const bool same_port = probe.to_alternate_ip == probe.to_alternate_port;
  if (same_ip) {
    // Different address AND different port still map to one port: nothing is
    // destination dependent. The X1==X2, X2!=X3 case (depends on port only) is not
    // in RFC 5780's taxonomy; it is bucketed with the strictest behaviour because
    // the peer still has to be told which port to aim at.
    return same_port ? Mapping::kEndpointIndependent : Mapping::kAddressAndPortDependent;
  }
  // Different destination IP already produced a different port.
  return same_port ? Mapping::kAddressDependent : Mapping::kAddressAndPortDependent;
}

Filtering ClassifyFiltering(const FilteringProbe& probe) {
  if (!probe.change_ip_probed) {
    return Filtering::kUnknown;
  }
  if (probe.change_ip_answered) {
    return Filtering::kEndpointIndependent;
  }
  if (!probe.change_port_probed) {
    return Filtering::kUnknown;
  }
  return probe.change_port_answered ? Filtering::kAddressDependent
                                    : Filtering::kAddressAndPortDependent;
}

// --- client ------------------------------------------------------------------

namespace {

/// One datagram as the receive callback saw it.
struct Inbox {
  Endpoint from;
  std::string payload;
};

}  // namespace

struct Client::Impl {
  /// One bound socket per address family, created on first use. All probes of the
  /// same family share it, which is what makes three destinations observe one
  /// mapping.
  struct Family {
    std::shared_ptr<Udp> socket;
    std::shared_ptr<Channel<Inbox>> inbox;
  };

  Result<std::shared_ptr<Family>> Open(int family);

  Loop* loop = nullptr;
  ClientOptions options;
  std::shared_ptr<Family> v4;
  std::shared_ptr<Family> v6;
};

Result<std::shared_ptr<Client::Impl::Family>> Client::Impl::Open(int family) {
  auto opened = std::make_shared<Family>();
  opened->inbox = std::make_shared<Channel<Inbox>>(64);

  int rc = 0;
  opened->socket = Udp::Create(loop, &rc);
  if (!opened->socket) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  rc = opened->socket->Bind(family == AF_INET6 ? Endpoint::AnyIpv6(0) : Endpoint::AnyIpv4(0));
  if (rc < 0) {
    return Error(rc);
  }

  std::weak_ptr<Channel<Inbox>> weak = opened->inbox;
  rc = opened->socket->RecvStart([weak](int status, const Endpoint& from, std::string_view data) {
    if (status != 0) {
      return;
    }
    auto inbox = weak.lock();
    if (!inbox) {
      return;
    }
    (void)inbox->TrySend(Inbox{from, std::string(data)});
  });
  if (rc < 0) {
    return Error(rc);
  }
  return opened;
}

Client::Client(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Client::~Client() = default;

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, ClientOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  if (options.attempts < 1) {
    options.attempts = 1;
  }
  if (options.timeout.count() <= 0) {
    options.timeout = std::chrono::milliseconds(1);
  }
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->options = options;
  return std::shared_ptr<Client>(new Client(std::move(impl)));
}

Loop* Client::loop() const noexcept { return impl_->loop; }

const ClientOptions& Client::options() const noexcept { return impl_->options; }

void Client::set_options(ClientOptions options) noexcept {
  if (options.attempts < 1) {
    options.attempts = 1;
  }
  if (options.timeout.count() <= 0) {
    options.timeout = std::chrono::milliseconds(1);
  }
  impl_->options = options;
}

Endpoint Client::local_endpoint() const {
  if (impl_->v4) {
    return impl_->v4->socket->Local();
  }
  if (impl_->v6) {
    return impl_->v6->socket->Local();
  }
  return Endpoint();
}

Udp* Client::socket(int family) const {
  if (family == AF_INET6) {
    return impl_->v6 ? impl_->v6->socket.get() : nullptr;
  }
  if (family == AF_INET) {
    return impl_->v4 ? impl_->v4->socket.get() : nullptr;
  }
  return nullptr;
}

Task<Result<Reply>> Client::Exchange(const Endpoint& to, const Message& request, CancelToken token) {
  if (!to.valid()) {
    co_return Error(UV_EINVAL);
  }
  const int family = to.family() == AF_INET6 ? AF_INET6 : AF_INET;
  std::shared_ptr<Impl::Family>* slot = family == AF_INET6 ? &impl_->v6 : &impl_->v4;
  if (!*slot) {
    UVPP_TRY(opened, impl_->Open(family));
    *slot = std::move(*opened);
  }
  Impl::Family& transport = **slot;

  const std::string wire = request.Encode();
  Result<Reply> last = Error(UV_ETIMEDOUT);
  for (int attempt = 0; attempt < impl_->options.attempts; ++attempt) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    const int sent = transport.socket->TrySend(to, wire);
    if (sent < 0) {
      co_return Error(sent);
    }

    Deadline deadline(impl_->loop, impl_->options.timeout, token);
    for (;;) {
      Result<Inbox> datagram = co_await transport.inbox->Recv(deadline.Token());
      if (!datagram) {
        last = Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
        break;  // another attempt, or out of attempts
      }
      Result<Message> decoded = Message::Decode((*datagram).payload);
      if (!decoded) {
        continue;  // garbage: still waiting for ours
      }
      // The transaction id is the correlation, not the source address: a filtering
      // probe *expects* the answer to come from somewhere else.
      if ((*decoded).transaction() != request.transaction()) {
        continue;
      }
      if ((*decoded).type() == MessageType::kBindingRequest) {
        continue;  // someone else's request, not an answer
      }
      co_return Reply{(*datagram).from, std::move(*decoded)};
    }
    if (last.error() == UV_ECANCELED) {
      co_return last;
    }
  }
  co_return last;
}

Task<Result<Endpoint>> Client::BindAt(const Endpoint& target, CancelToken token) {
  Message request(MessageType::kBindingRequest, NewTransaction());
  request.SetSoftware("uvpp-stun");
  UVPP_TRY(reply, co_await Exchange(target, request, std::move(token)));
  if ((*reply).message.type() == MessageType::kBindingError) {
    co_return Error(UV_EPROTO);
  }
  if (auto mapped = (*reply).message.xor_mapped_address(); mapped) {
    co_return *mapped;
  }
  if (auto mapped = (*reply).message.mapped_address(); mapped) {
    co_return *mapped;
  }
  co_return Error(UV_EPROTO);
}

Task<Result<Endpoint>> Client::Bind(const Server& server, CancelToken token) {
  const Endpoint& target = server.primary.valid() ? server.primary : server.alternate_ip;
  if (!target.valid()) {
    co_return Error(UV_EINVAL);
  }
  co_return co_await BindAt(target, std::move(token));
}

Task<Result<Behavior>> Client::Discover(const Server& server, CancelToken token) {
  if (!server.primary.valid()) {
    co_return Error(UV_EINVAL);
  }

  Behavior behavior;
  UVPP_TRY(reflexive, co_await BindAt(server.primary, token));
  behavior.reflexive = *reflexive;

  MappingProbe mapping;
  mapping.to_primary = *reflexive;
  if (server.alternate_ip.valid()) {
    Result<Endpoint> seen = co_await BindAt(server.alternate_ip, token);
    if (seen) {
      mapping.to_alternate_ip = *seen;
    } else if (seen.error() == UV_ECANCELED) {
      co_return Error(seen.error());
    }
  }
  if (server.alternate_port.valid()) {
    Result<Endpoint> seen = co_await BindAt(server.alternate_port, token);
    if (seen) {
      mapping.to_alternate_port = *seen;
    } else if (seen.error() == UV_ECANCELED) {
      co_return Error(seen.error());
    }
  }
  behavior.mapping = ClassifyMapping(mapping);

  if (server.alternate_ip.valid() && server.alternate_port.valid()) {
    FilteringProbe filtering;
    filtering.change_ip_probed = true;
    {
      Message request(MessageType::kBindingRequest, NewTransaction());
      request.SetChangeRequest(true, false);
      Result<Reply> reply = co_await Exchange(server.primary, request, token);
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      filtering.change_ip_answered = reply &&
                                     (*reply).message.type() == MessageType::kBindingSuccess &&
                                     (*reply).from != server.primary;
    }
    if (!filtering.change_ip_answered) {
      filtering.change_port_probed = true;
      Message request(MessageType::kBindingRequest, NewTransaction());
      request.SetChangeRequest(true, true);
      Result<Reply> reply = co_await Exchange(server.primary, request, token);
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      filtering.change_port_answered = reply &&
                                       (*reply).message.type() == MessageType::kBindingSuccess &&
                                       (*reply).from != server.primary;
    }
    behavior.filtering = ClassifyFiltering(filtering);
  }

  co_return behavior;
}

// --- responder ---------------------------------------------------------------

struct Responder::Impl : std::enable_shared_from_this<Responder::Impl> {
  struct Slot {
    std::shared_ptr<Udp> socket;
    Endpoint bound;
    Endpoint advertised;
  };

  void OnDatagram(int index, const Endpoint& from, std::string_view data);

  Loop* loop = nullptr;
  ResponderSpec spec;
  ResponderOptions options;
  std::array<Slot, 3> slots;
  std::atomic<std::size_t> requests{0};
  std::atomic<std::size_t> answered{0};
  std::atomic<std::size_t> malformed{0};
  bool closed = false;
};

void Responder::Impl::OnDatagram(int index, const Endpoint& from, std::string_view data) {
  if (closed) {
    return;
  }
  requests.fetch_add(1, std::memory_order_relaxed);

  Result<Message> decoded = Message::Decode(data);
  if (!decoded) {
    malformed.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const Message& request = *decoded;
  if (request.type() != MessageType::kBindingRequest) {
    return;  // an answer to something else: not ours to answer again
  }

  // CHANGE-REQUEST picks the socket the answer must leave from - that is the whole
  // point of the attribute, and the only way a client can tell filtering apart.
  int target = index;
  if (auto change = request.change_request(); change && change->any()) {
    if (change->change_ip && change->change_port && slots[2].socket) {
      target = 2;
    } else if (change->change_ip && slots[1].socket) {
      target = 1;
    }
    // change-port alone: the classic 2x2 has no A:P2, so the attribute is ignored
    // and the answer leaves from the receiving socket (it then fails the client's
    // "different source" check, i.e. it counts as unanswered - honest).
  }

  Message reply(MessageType::kBindingSuccess, request.transaction());
  reply.SetMappedAddress(from);
  reply.SetXorMappedAddress(from);
  reply.SetResponseOrigin(slots[target].advertised);
  if (slots[2].socket) {
    reply.SetOtherAddress(slots[2].advertised);
  } else if (slots[1].socket) {
    reply.SetOtherAddress(slots[1].advertised);
  }
  if (!options.software.empty()) {
    reply.SetSoftware(options.software);
  }

  Endpoint to = from;
  if (auto port = request.response_port(); port) {
    to = WithPort(from, *port);
  }
  int rc = slots[target].socket->TrySend(to, reply.Encode());
  if (rc == UV_EAGAIN) {
    // The socket buffer is momentarily full: queue a copy instead of dropping the
    // answer (a dropped answer looks like packet loss to the client).
    rc = slots[target].socket->SendTo(to, reply.Encode());
  }
  if (rc >= 0) {
    answered.fetch_add(1, std::memory_order_relaxed);
  }
}

Responder::Responder(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Responder::~Responder() = default;

Result<std::shared_ptr<Responder>> Responder::Listen(Loop* loop, const ResponderSpec& spec,
                                                     ResponderOptions options) {
  if (loop == nullptr || !spec.primary.valid()) {
    return Error(UV_EINVAL);
  }

  auto impl = std::make_shared<Impl>();
  impl->loop = loop;
  impl->options = std::move(options);

  const LocalEndpoint* wanted[3] = {&spec.primary, &spec.alternate_ip, &spec.alternate_port};
  for (int i = 0; i < 3; ++i) {
    if (!wanted[i]->valid()) {
      continue;
    }
    int rc = 0;
    std::shared_ptr<Udp> socket = Udp::Create(loop, &rc);
    if (!socket) {
      return Error(rc != 0 ? rc : UV_ENOMEM);
    }
    rc = socket->Bind(wanted[i]->bind);
    if (rc < 0) {
      return Error(rc);
    }
    impl->slots[i].socket = std::move(socket);
    impl->slots[i].bound = impl->slots[i].socket->Local();
    impl->slots[i].advertised =
        wanted[i]->advertise.valid() ? wanted[i]->advertise : impl->slots[i].bound;
  }

  // Every bind succeeded: now start receiving. Doing it after the loop keeps a
  // failed Listen from leaving a half-open service behind.
  for (int i = 0; i < 3; ++i) {
    if (!impl->slots[i].socket) {
      continue;
    }
    std::weak_ptr<Impl> weak = impl;
    const int rc = impl->slots[i].socket->RecvStart(
        [weak, i](int status, const Endpoint& from, std::string_view data) {
          if (status != 0) {
            return;
          }
          if (auto self = weak.lock()) {
            self->OnDatagram(i, from, data);
          }
        });
    if (rc < 0) {
      return Error(rc);
    }
  }

  impl->spec.primary.bind = impl->slots[0].bound;
  impl->spec.primary.advertise = impl->slots[0].advertised;
  if (impl->slots[1].socket) {
    impl->spec.alternate_ip.bind = impl->slots[1].bound;
    impl->spec.alternate_ip.advertise = impl->slots[1].advertised;
  }
  if (impl->slots[2].socket) {
    impl->spec.alternate_port.bind = impl->slots[2].bound;
    impl->spec.alternate_port.advertise = impl->slots[2].advertised;
  }

  return std::shared_ptr<Responder>(new Responder(std::move(impl)));
}

void Responder::Close() noexcept {
  if (!impl_ || impl_->closed) {
    return;
  }
  impl_->closed = true;
  for (auto& slot : impl_->slots) {
    if (slot.socket) {
      slot.socket->RecvStop();
      slot.socket.reset();
    }
  }
}

const ResponderSpec& Responder::spec() const noexcept { return impl_->spec; }

std::size_t Responder::requests() const noexcept {
  return impl_->requests.load(std::memory_order_relaxed);
}

std::size_t Responder::answered() const noexcept {
  return impl_->answered.load(std::memory_order_relaxed);
}

std::size_t Responder::malformed() const noexcept {
  return impl_->malformed.load(std::memory_order_relaxed);
}

Loop* Responder::loop() const noexcept { return impl_->loop; }

}  // namespace stun
}  // namespace uvpp
