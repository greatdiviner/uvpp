// SPDX-License-Identifier: MIT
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

#include <uvpp/core/cancel.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>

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
  kBindingIndication = 0x0011,
  kBindingSuccess = 0x0101,
  kBindingError = 0x0111,
};

/// The attributes this library reads or writes. Any other attribute is carried
/// through `Decode`/`Encode` untouched: the codec is not a whitelist.
enum class Attribute : std::uint16_t {
  kMappedAddress = 0x0001,
  kChangeRequest = 0x0003,
  kSourceAddress = 0x0004,
  kChangedAddress = 0x0005,
  kUsername = 0x0006,
  kMessageIntegrity = 0x0008,
  kErrorCode = 0x0009,
  kUnknownAttributes = 0x000A,
  kRealm = 0x0014,
  kNonce = 0x0015,
  kMessageIntegritySha256 = 0x001C,
  kPriority = 0x0024,
  kUseCandidate = 0x0025,
  kPadding = 0x0026,
  kXorMappedAddress = 0x0020,
  kXorRelayedAddress = 0x0016,
  kXorPeerAddress = 0x0012,
  kRequestedTransport = 0x0019,
  kRequestedAddressFamily = 0x0017,
  kChannelNumber = 0x000C,
  kLifetime = 0x000D,
  kData = 0x0013,
  kEvenPort = 0x0018,
  kDontFragment = 0x001A,
  kReservationToken = 0x0022,
  kResponsePort = 0x0027,
  kIceControlled = 0x8029,
  kIceControlling = 0x802A,
  kSoftware = 0x8022,
  kFingerprint = 0x8028,
  kCacheTimeout = 0x8027,
  kResponseOrigin = 0x802B,
  kOtherAddress = 0x802C,
};

// --- MESSAGE-INTEGRITY (RFC 5389 §15, RFC 8489 §14) ---------------------------

/// 两种完整性算法：`kSha1` 是 0x0008（RFC 5389），`kSha256` 是 0x001C（RFC 8489）。
enum class IntegrityAlgorithm : std::uint8_t {
  kSha1 = 0,
  kSha256 = 1,
};

/// 属性类型：0x0008 / 0x001C。
inline std::uint16_t IntegrityAttributeType(IntegrityAlgorithm algorithm) noexcept {
  return algorithm == IntegrityAlgorithm::kSha256 ? 0x001CU : 0x0008U;
}

/// 摘要长度：SHA-1 20 字节、SHA-256 32 字节（RFC 8489 不做截断）。
inline std::size_t IntegrityDigestSize(IntegrityAlgorithm algorithm) noexcept {
  return algorithm == IntegrityAlgorithm::kSha256 ? 32U : 20U;
}

inline const char* Name(IntegrityAlgorithm algorithm) noexcept {
  return algorithm == IntegrityAlgorithm::kSha256 ? "sha256" : "sha1";
}

/// 一把完整性密钥。
///
/// 短凭证（RFC 5389 §10.1.2）直接用口令当密钥；长期凭证要先算
/// MD5(`username ":" realm ":" password`)——那就是 `LongTermSecret()`。
///
/// @code
/// auto secret = uvpp::stun::LongTermSecret(user, realm, password);
/// uvpp::stun::IntegrityKey key{*secret, uvpp::stun::IntegrityAlgorithm::kSha1};
/// auto wire = request.EncodeWithIntegrity(key);
/// @endcode
struct IntegrityKey {
  std::string secret;
  IntegrityAlgorithm algorithm = IntegrityAlgorithm::kSha1;
};

/// 长期凭证密钥：MD5(`username ":" realm ":" password`)，16 字节二进制（不是 hex）。
///
/// 需要 OpenSSL 的摘要实现：无 TLS 构型返回 `UV_ENOTSUP`（与本库其它可选组件一致）。
UVPP_API Result<std::string> LongTermSecret(std::string_view username, std::string_view realm,
                                           std::string_view password);

/// 校验一条**原始报文**上的 MESSAGE-INTEGRITY。
///
/// 为什么要原始字节：校验要求把头部里的 length 改成"到 MESSAGE-INTEGRITY 结尾为止"
/// 再算 HMAC，而 `Decode` 之后那个数字已经不存在了。返回值是**实际验过的算法**
/// （两种属性都存在时优先 SHA-256，与 RFC 8489 的建议一致）。
///
/// 错误码：`UV_ENOENT` 没有这个属性；`UV_EPROTO` 报文畸形或摘要长度不对；
/// `UV_EACCES` 摘要不匹配；`UV_ENOTSUP` 没编 OpenSSL。
UVPP_API Result<IntegrityAlgorithm> VerifyIntegrity(std::string_view wire, std::string_view secret);

/// 把一个地址编码成 XOR-* 属性的值（`reserved, family, port^cookie, addr^cookie^(id)`）。
///
/// 库里原来只有解码方向是公开的：编解码器自己会写 XOR-MAPPED-ADDRESS，但 TURN 这类
/// "以客户端身份造属性"的代码需要显式编码，所以把它提出来。地址非法时 `UV_EINVAL`。
UVPP_API Result<std::string> EncodeXorAddress(const Endpoint& address, const TransactionId& id);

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
  /// 任意 XOR-* 地址属性（XOR-PEER-ADDRESS / XOR-RELAYED-ADDRESS / XOR-MAPPED-ADDRESS）。
  ///
  /// TURN 的 peer 与 relay 地址与 XOR-MAPPED-ADDRESS 是同一套混淆（cookie + transaction id），
  /// 所以解码只需把属性类型当参数传进来。缺属性或地址族未知是 `UV_EPROTO`。
  Result<Endpoint> xor_address(Attribute type) const;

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
  /// CACHE-TIMEOUT (RFC 5780 §7.1): how long the server's binding answer may be
  /// cached by the client before re-probing.
  std::optional<std::uint32_t> cache_timeout() const;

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
  void SetCacheTimeout(std::uint32_t seconds);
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

  /// 有没有 MESSAGE-INTEGRITY（0x0008）或 MESSAGE-INTEGRITY-SHA256（0x001C）。
  bool HasMessageIntegrity() const noexcept;
  [[deprecated("use HasMessageIntegrity")]] bool has_message_integrity() const noexcept { return HasMessageIntegrity(); }

  /// 算一遍 HMAC 并把 MESSAGE-INTEGRITY 追加到**最后一个属性**（FINGERPRINT 之前）。
  ///
  /// 为什么不是让 `Encode()` 自己算：`Encode()` 是 const 且不知道密钥，而 HMAC 的输入
  /// 依赖"头里的 length 已经算上了这个属性"——先把长度算准、再追加属性值，是唯一能
  /// 一次成功的顺序。这个方法会把报文改成"已签名"状态，之后 `Encode()` 直接可用。
  ///
  /// 已存在的 MI 会被替换；FINGERPRINT 存在时按新长度重算（它必须仍是最后一个）。
  /// 空密钥返回 `UV_EINVAL`；无 TLS 构型返回 `UV_ENOTSUP`。
  Result<void> SetMessageIntegrity(const IntegrityKey& key);

  /// `SetMessageIntegrity` + `Encode()` 的便捷组合（不修改 *this*）。
  Result<std::string> EncodeWithIntegrity(const IntegrityKey& key) const;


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
  /// A:P2 (same address as primary, second port). Optional; advertised by a
  /// 4-socket responder and needed to distinguish address-only filtering.
  Endpoint primary_alternate_port;

  bool complete() const noexcept {
    return primary.valid() && alternate_ip.valid() && alternate_port.valid();
  }
  bool complete_quad() const noexcept {
    return complete() && primary_alternate_port.valid();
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
using ClientPolicy [[deprecated("use ClientOptions")]] = ClientOptions;

/// What one exchange heard back: the message plus **who sent it**.
///
/// The source matters: a filtering probe is only answered when the reply comes from
/// the address we asked the server to use, so the probe has to look at `from`
/// rather than trust the message.
struct Reply {
  Endpoint from;
  Message message;
};

/// 主备重传的旋钮（RFC 5389 §7.2.1：首发 500 ms，逐次翻倍）。
///
/// "主备"的实际顺序是：**先把这个服务器打死**（`attempts_per_server` 次、RTO 翻倍），
/// 再换成列表里的下一个。反过来（每次换一个服务器）会让每个服务器都只收到一个包，
/// 而丢包恰恰是最常见的失败——那不是重传，是轮询。
struct FailoverOptions {
  std::chrono::milliseconds initial_rto{500};
  /// 每个服务器最多发几次（含首发）。`1` 表示不重传，超时就换下一个。
  int attempts_per_server = 3;
  /// 每次重传的 RTO 倍数；`2.0` 是 RFC 的指数退避。
  double backoff = 2.0;
  /// 单次 RTO 的上限，防止 `backoff` 把等待拉到分钟级。
  std::chrono::milliseconds max_rto{3000};
};

/// 一条原始数据报（`ReceiveRaw` 的返回值）。
struct RawDatagram {
  Endpoint from;
  std::string payload;
};

/// 主备重传的结果：应答本身 + **是谁答的** + 花了多少次。
struct FailoverReply {
  Reply reply;
  Endpoint server;           ///< 答话的服务器（列表里的那一个）
  std::size_t server_index = 0;
  int attempt = 1;           ///< 在这个服务器上的第几次发送（1 起）
  std::chrono::milliseconds rto{0};  ///< 成功那次的 RTO
};

/// 一个 STUN client：一个地址族一个绑定端口，所有探测共用。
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

  /// 主备重传：按顺序把每个服务器"打死"（RTO 翻倍）再换下一个，返回第一个应答。
  ///
  /// 与 `Exchange` 的差别是重传策略：`Exchange` 用 `ClientOptions::timeout/attempts`
  /// 对**一个**目标做固定 RTO 重发；这里对**一串**目标做指数退避 + 主备切换。
  /// 全部失败返回最后一个错误（通常是 `UV_ETIMEDOUT`，取消则是 `UV_ECANCELED`）。
  Task<Result<FailoverReply>> ExchangeAny(const std::vector<Endpoint>& servers, const Message& request,
                                         FailoverOptions options = {}, CancelToken token = {});

  /// 一条原始数据报：不解 STUN、不按 transaction 匹配。
  ///
  /// 存在的理由：TURN 的数据面（ChannelData、Data indication）和 STUN 响应走同一个
  /// 五元组，而 `Exchange` 只认自己那个 transaction。`family` 指定收哪个 socket 的收件箱
  /// （`AF_INET`/`AF_INET6`；那个族还没建 socket 时 `UV_ENOENT`）。
  ///
  /// **不要同时**在这儿和 `Exchange` 上等：它们共用一个收件箱，谁先拿到就是谁的。
  /// 控制面与数据面按阶段分开用。
  Task<Result<RawDatagram>> ReceiveRaw(int family, CancelToken token = {});

  /// The local address of the primary socket (0.0.0.0:0 before the first probe).
  Endpoint local_endpoint() const;

  /// The socket for one address family, created on demand (nullptr before that).
  Udp* socket(int family) const;

  /// 确保某个族的 socket 已经建好并返回它。给"自己要收发原始报文"的调用方用
  /// （`turn::Client` 的 TURN 控制面就是这种：事务匹配要自己做，所以不能走 `Exchange`）。
  Result<Udp*> EnsureSocket(int family);

  Loop* loop() const noexcept;
  const ClientOptions& options() const noexcept;
  void set_options(ClientOptions options) noexcept;

 private:
  struct Impl;
  explicit Client(std::unique_ptr<Impl> impl) noexcept;

  /// `Bind` against one concrete coordinate; `Discover` needs each of the three.
  Task<Result<Endpoint>> BindAt(const Endpoint& target, CancelToken token);

  /// 一次发送一次等待，RTO 由调用方给（`Exchange` 与 `ExchangeAny` 共用）。
  Task<Result<Reply>> ExchangeRto(const Endpoint& to, const Message& request,
                                  std::chrono::milliseconds rto, CancelToken token);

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
  LocalEndpoint primary;                  // A:P1
  LocalEndpoint alternate_ip;             // A2:P1 - same port, different address
  LocalEndpoint alternate_port;           // A2:P2 - different address and port
  /// A:P2 - same address, different port.  Optional so older three-socket
  /// callers keep working; when set, change-port-alone and the full 2x2 matrix
  /// become available.
  LocalEndpoint primary_alternate_port;

  /// Classic three coordinates (kept for compatibility).
  bool complete() const noexcept {
    return primary.valid() && alternate_ip.valid() && alternate_port.valid();
  }

  /// True when all four coordinates of the RFC 5780 2x2 matrix are present.
  bool complete_quad() const noexcept {
    return complete() && primary_alternate_port.valid();
  }
};

struct ResponderOptions {
  /// Goes into the SOFTWARE attribute. Empty omits it.
  std::string software{"uvpp-stun"};
  /// CACHE-TIMEOUT value advertised in binding responses, in seconds. 0 omits it.
  std::uint32_t cache_timeout_seconds = 600;
  /// Per-source-IP token bucket (packets per second and burst). <= 0 disables.
  double per_source_pps = 50.0;
  double per_source_burst = 100.0;
  /// Global token bucket across all sources. <= 0 disables.
  double global_pps = 20000.0;
  /// Re-send the cached response when the same transaction id arrives from the
  /// same source within the RFC 5780 retransmission window (5 s).
  bool dedup = true;
  /// Bind-time flag: pass UV_UDP_REUSEADDR to the listener sockets (libuv sets
  /// SO_REUSEPORT as well on Linux), which is what lets several workers bind
  /// the same address/port set. Off by default; single-instance behaviour is
  /// unchanged.
  bool reuse_addr = false;
  /// When non-empty every Binding request must carry a valid MESSAGE-INTEGRITY
  /// (HMAC-SHA1/SHA256 keyed with this secret); replies are signed with the
  /// algorithm the request verified under. Missing or bad integrity is dropped
  /// silently (no error packet -> no reflection amplification) and counted in
  /// `unauthorized()`. Needs OpenSSL: without UVPP_HAS_TLS `Listen` returns
  /// UV_ENOTSUP.
  std::string integrity_secret;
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
  /// Datagrams dropped by admission control (per-source or global bucket).
  std::size_t rate_limited() const noexcept;
  /// Datagrams dropped because MESSAGE-INTEGRITY was missing or invalid.
  std::size_t unauthorized() const noexcept;
  /// Successful answers split by the mapped address family (v4/v6).
  std::size_t answered_ipv4() const noexcept;
  std::size_t answered_ipv6() const noexcept;

  Loop* loop() const noexcept;

 private:
  struct Impl;
  explicit Responder(std::shared_ptr<Impl> impl) noexcept;

  std::shared_ptr<Impl> impl_;
};

}  // namespace stun
}  // namespace uvpp
