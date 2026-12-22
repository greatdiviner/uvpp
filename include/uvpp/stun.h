// STUN (RFC 5389) and NAT behaviour discovery (RFC 5780).
//
// A peer behind a NAT cannot learn its own public address, and cannot know whether
// an inbound packet from a third party will be dropped at the door. Both answers
// come from a STUN service, and both decide whether hole punching is worth trying
// at all. This header is the "what am I behind" half; an ICE agent would be the
// "get through it" half.
//
// Scope, deliberately narrow:
//
//   * Binding requests and bindings responses only. No TURN allocation, no
//     authentication (MESSAGE-INTEGRITY), no STUN over TCP/TLS. Answering a
//     binding request needs none of it, and a public STUN service is the right
//     place to get that answer anyway.
//   * `Responder` exists because RFC 5780 needs a service with **two IPs and two
//     ports**, which no public STUN server offers - and because a client half that
//     can only be tested against the internet is a client half nobody tests.
//   * Everything runs on the loop, in coroutines, cancellable, with a deadline per
//     probe. Nothing blocks, nothing throws.
//
// Naming: accessors and knobs are snake_case (what 3.23 decided for new surface),
// factories and probe entry points keep the verb form the rest of the library uses
// (`Create`, `Decode`, `Bind`, `Discover`).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/cancel.h>
#include <uvpp/endpoint.h>
#include <uvpp/export.h>
#include <uvpp/result.h>
#include <uvpp/task.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;
class Udp;

namespace stun {

/// 0x2112A442 - present in every RFC 5389 message, and what separates it from the
/// pre-cookie RFC 3489 layout that shares the same 20-byte header.
inline constexpr std::uint32_t kMagicCookie = 0x2112A442u;

inline constexpr std::size_t kTransactionIdSize = 12;
using TransactionId = std::array<std::uint8_t, kTransactionIdSize>;

/// The message type field: method (binding) plus class (request/response).
enum class MessageType : std::uint16_t {
  kBindingRequest = 0x0001,
  kBindingSuccess = 0x0101,
  kBindingError = 0x0111,
};

/// The attributes this library reads or writes. Any other attribute is carried
/// through `Decode`/`Encode` untouched: the codec is not a whitelist.
enum class Attribute : std::uint16_t {
  kMappedAddress = 0x0001,
  kChangeRequest = 0x0003,
  kErrorCode = 0x0009,
  kXorMappedAddress = 0x0020,
  kResponsePort = 0x0027,
  kSoftware = 0x8022,
  kFingerprint = 0x8028,
  kResponseOrigin = 0x802B,
  kOtherAddress = 0x802C,
};

/// One STUN message.
///
///     stun::Message request(stun::MessageType::kBindingRequest, transaction);
///     std::string wire = request.Encode();
///     auto reply = stun::Message::Decode(wire);
///
/// Attributes are kept as raw bytes and parsed on access, so an attribute this
/// header does not know about survives a decode/encode round trip. Accessors
/// return `std::optional`/`Result` instead of throwing: a missing
/// XOR-MAPPED-ADDRESS is a protocol error, not a crash.
class UVPP_API Message {
 public:
  Message() = default;
  explicit Message(MessageType type, TransactionId transaction = {}) noexcept
      : type_(type), transaction_(transaction) {}

  /// Parses a datagram. `UV_EINVAL` for anything that is not a well formed
  /// RFC 5389 message: short header, wrong cookie, length past the end, a
  /// truncated attribute.
  static Result<Message> Decode(std::string_view bytes);

  /// The wire form: 20-byte header (type, length, cookie, transaction) followed by
  /// 4-byte aligned attributes.
  std::string Encode() const;

  MessageType type() const noexcept { return type_; }
  void set_type(MessageType type) noexcept { type_ = type; }

  const TransactionId& transaction() const noexcept { return transaction_; }
  void set_transaction(const TransactionId& transaction) noexcept { transaction_ = transaction; }

  /// Attributes present, in wire order (`kMappedAddress`, `kSoftware`, ...).
  std::size_t size() const noexcept { return attributes_.size(); }
  bool has(Attribute type) const noexcept;
  /// Raw value of the first |type| attribute; empty optional when absent.
  std::optional<std::string_view> raw(Attribute type) const noexcept;

  /// MAPPED-ADDRESS: the plain (unobfuscated) mapping. RFC 5389 deprecates it in
  /// favour of the XOR form, RFC 3489 servers only send this one.
  std::optional<Endpoint> mapped_address() const;
  /// XOR-MAPPED-ADDRESS. `UV_EPROTO` when the attribute is missing (a binding
  /// success without it is not usable) or its address family is unknown.
  Result<Endpoint> xor_mapped_address() const;
  /// OTHER-ADDRESS: the alternate pair a RFC 5780 server offers.
  std::optional<Endpoint> other_address() const;
  /// RESPONSE-ORIGIN: the address this response was actually sent from. What makes
  /// a behaviour probe checkable - "the answer came from the alternate address".
  std::optional<Endpoint> response_origin() const;
  std::optional<std::string> software() const;

  /// CHANGE-REQUEST: which of source IP / source port the responder should flip.
  struct ChangeRequest {
    bool change_ip = false;
    bool change_port = false;

    bool any() const noexcept { return change_ip || change_port; }
  };
  std::optional<ChangeRequest> change_request() const;
  /// RESPONSE-PORT: answer to this port of the request's source address instead.
  std::optional<std::uint16_t> response_port() const;

  struct ErrorInfo {
    /// 300..699, the class*100+number encoding of the attribute.
    int code = 0;
    std::string reason;
  };
  std::optional<ErrorInfo> error() const;

  void SetMappedAddress(const Endpoint& address);
  void SetXorMappedAddress(const Endpoint& address);
  void SetOtherAddress(const Endpoint& address);
  void SetResponseOrigin(const Endpoint& address);
  void SetChangeRequest(bool change_ip, bool change_port);
  void SetResponsePort(std::uint16_t port);
  void SetSoftware(std::string_view software);
  void SetError(int code, std::string_view reason);

  /// Removes every attribute of that type.
  /// Appends an attribute this header has no named setter for.
  ///
  /// The codec is not a whitelist on the way in (unknown attributes survive
  /// `Decode`/`Encode`), so it cannot be one on the way out either: ICE's
  /// PRIORITY / USE-CANDIDATE / ICE-CONTROLLING and every future extension are
  /// exactly this case. |value| is copied verbatim - **including an empty one**,
  /// because a zero-length attribute is legal and load-bearing (USE-CANDIDATE is
  /// exactly that). The named setters keep their "empty means remove" meaning.
  /// Ordering is preserved, which matters because MESSAGE-INTEGRITY must follow
  /// everything it protects.
  void SetRawAttribute(std::uint16_t type, std::string value);

  void Remove(Attribute type);

 private:
  struct Attr {
    std::uint16_t type = 0;
    std::string value;
  };

  const Attr* Find(std::uint16_t type) const noexcept;
  void Set(std::uint16_t type, std::string value);
  std::optional<Endpoint> Address(std::uint16_t type, bool xored) const;

  MessageType type_ = MessageType::kBindingRequest;
  TransactionId transaction_{};
  std::vector<Attr> attributes_;
};

// --- NAT behaviour (RFC 5780) -------------------------------------------------

/// How the NAT allocates a public port for an outgoing packet.
enum class Mapping {
  /// Same public port no matter where the packet goes - hole punching works.
  kEndpointIndependent,
  /// Depends on the destination IP (same for all its ports).
  kAddressDependent,
  /// Depends on the destination IP and port - a different peer sees a different
  /// port, so a third party has to be told which port to aim at.
  kAddressAndPortDependent,
  /// Not measured: the probe set was incomplete or a probe failed.
  kUnknown,
};

/// Which inbound packets the NAT lets through for an established mapping.
enum class Filtering {
  /// Any source may send to the mapping once it exists - the easy case.
  kEndpointIndependent,
  /// Only sources at the same IP as something we sent to.
  kAddressDependent,
  /// Only the exact (IP, port) we sent to.
  kAddressAndPortDependent,
  kUnknown,
};

struct Behavior {
  Mapping mapping = Mapping::kUnknown;
  Filtering filtering = Filtering::kUnknown;
  /// The public address:port the primary server saw. Empty when the bind failed.
  Endpoint reflexive;
};

/// The three mapping probes of RFC 5780 §4.4, as measured addresses.
/// An empty endpoint means "not measured" (no alternate configured, or it timed
/// out), which makes the answer `kUnknown` rather than a guess.
struct MappingProbe {
  Endpoint to_primary;
  Endpoint to_alternate_ip;
  Endpoint to_alternate_port;
};

/// X1/X2/X3 -> behaviour. Pure, so the classification is testable without a NAT.
Mapping ClassifyMapping(const MappingProbe& probe);

/// The two filtering probes of RFC 5780 §4.3. `answered` means a *success*
/// response actually arrived from the changed source.
struct FilteringProbe {
  bool change_ip_probed = false;
  bool change_ip_answered = false;
  bool change_port_probed = false;
  bool change_port_answered = false;
};

Filtering ClassifyFiltering(const FilteringProbe& probe);

/// The coordinates of a STUN service as the client sees them.
///
///     // the classic 2x2: A:P1, A2:P1 and A2:P2
///     stun::Server server{.primary = Endpoint::FromString("1.2.3.4:3478"),
///                         .alternate_ip = Endpoint::FromString("5.6.7.8:3478"),
///                         .alternate_port = Endpoint::FromString("5.6.7.8:3479")};
///
/// `Bind` only needs `primary`. `Discover` needs all three: mapping classification
/// compares what three destinations see, filtering classification asks the server
/// to answer from a different address.
struct Server {
  Endpoint primary;
  Endpoint alternate_ip;
  Endpoint alternate_port;

  bool complete() const noexcept {
    return primary.valid() && alternate_ip.valid() && alternate_port.valid();
  }
};

// --- client ------------------------------------------------------------------

struct ClientOptions {
  /// Per probe, not per discovery: a `Discover` runs three to five probes.
  std::chrono::milliseconds timeout{500};
  /// Re-sends per probe. UDP is lossy and a probe is one datagram; 2 means one
  /// retry, which is what a public STUN service needs in practice.
  int attempts = 2;
};

/// 3.x spelling; `XxxOptions` is what every knob bag in the library is called.
using ClientPolicy = ClientOptions;

/// What one exchange heard back: the message plus **who sent it**.
///
/// The source matters: a filtering probe is only answered when the reply comes from
/// the address we asked the server to use, so the probe has to look at `from`
/// rather than trust the message.
struct Reply {
  Endpoint from;
  Message message;
};

/// A STUN client: one bound UDP port per address family, shared by every probe.
///
///     auto client = stun::Client::Create(loop);
///     auto mapped = co_await (*client)->Bind(server);      // my public address
///     auto behavior = co_await (*client)->Discover(server); // and my NAT's shape
///
/// All probes of one client share the same local port - that is the whole point of
/// a mapping: three destinations have to see the *same* socket.
class UVPP_API Client {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options = {});

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  ~Client();

  /// One binding request, one answer: the address:port the server saw. Falls back
  /// to MAPPED-ADDRESS when the server is RFC 3489 only.
  Task<Result<Endpoint>> Bind(const Server& server, CancelToken token = {});

  /// The full RFC 5780 picture. Runs `Bind` against every configured coordinate,
  /// then the change-request probes. Missing coordinates leave the corresponding
  /// half `kUnknown` - this reports what it measured, never a guess.
  Task<Result<Behavior>> Discover(const Server& server, CancelToken token = {});

  /// A raw request/response: build a `Message`, get the reply and its source.
  /// This is the escape hatch for behaviour probes this header does not know and
  /// for tests that want to see the attributes directly. The reply is matched by
  /// transaction id, so it is accepted from any source (that is how a filtering
  /// probe sees an answer from the alternate address).
  Task<Result<Reply>> Exchange(const Endpoint& to, const Message& request, CancelToken token = {});

  /// The local address of the primary socket (0.0.0.0:0 before the first probe).
  Endpoint local_endpoint() const;

  /// The socket for one address family, created on demand (nullptr before that).
  Udp* socket(int family) const;

  Loop* loop() const noexcept;
  const ClientOptions& options() const noexcept;
  void set_options(ClientOptions options) noexcept;

 private:
  struct Impl;
  explicit Client(std::unique_ptr<Impl> impl) noexcept;

  /// `Bind` against one concrete coordinate; `Discover` needs each of the three.
  Task<Result<Endpoint>> BindAt(const Endpoint& target, CancelToken token);

  std::unique_ptr<Impl> impl_;
};

// --- responder ----------------------------------------------------------------

/// Where to listen, and what to claim when answering.
///
/// `bind` is what the socket binds to; `advertise` is what goes into
/// RESPONSE-ORIGIN/OTHER-ADDRESS. They differ when the listener sits behind a port
/// forward or binds 0.0.0.0 - a NATed or wildcard-bound socket cannot report its own
/// reachable address honestly, so the operator says it. Empty `advertise` means
/// "same as bind".
struct LocalEndpoint {
  Endpoint bind;
  Endpoint advertise;

  bool valid() const noexcept { return bind.valid(); }
  Endpoint advertised() const noexcept { return advertise.valid() ? advertise : bind; }
};

/// The listening side of the 2x2. `primary` is required; the two alternates are what
/// make behaviour discovery possible (a responder with only a primary still answers
/// `Bind`, and reports `kUnknown` filtering through `Discover`).
struct ResponderSpec {
  LocalEndpoint primary;         // A:P1
  LocalEndpoint alternate_ip;    // A2:P1 - same port, different address
  LocalEndpoint alternate_port;  // A2:P2 - different address and port

  bool complete() const noexcept {
    return primary.valid() && alternate_ip.valid() && alternate_port.valid();
  }
};

struct ResponderOptions {
  /// Goes into the SOFTWARE attribute. Empty omits it.
  std::string software{"uvpp-stun"};
};

/// A STUN responder: answers binding requests, and honours CHANGE-REQUEST by
/// answering from the alternate socket.
///
/// Starts receiving at `Listen` - there is no state machine to drive, so there is
/// nothing for a `Serve()` to own. Every answer is built from the request plus the
/// socket it arrived on; the responder keeps no per-client state, which is what
/// makes it a service rather than a session.
class UVPP_API Responder {
 public:
  static Result<std::shared_ptr<Responder>> Listen(Loop* loop, const ResponderSpec& spec,
                                                   ResponderOptions options = {});

  Responder(const Responder&) = delete;
  Responder& operator=(const Responder&) = delete;
  ~Responder();

  /// Stops receiving and closes every socket. Idempotent.
  void Close() noexcept;

  /// The spec, with every `bind` replaced by the address actually bound (so a
  /// `:0` port is filled in). Read it to learn which ports to probe.
  const ResponderSpec& spec() const noexcept;

  std::size_t requests() const noexcept;
  std::size_t answered() const noexcept;
  std::size_t malformed() const noexcept;

  Loop* loop() const noexcept;

 private:
  struct Impl;
  explicit Responder(std::shared_ptr<Impl> impl) noexcept;

  std::shared_ptr<Impl> impl_;
};

}  // namespace stun
}  // namespace uvpp
