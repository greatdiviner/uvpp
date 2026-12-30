// SPDX-License-Identifier: MIT
// NAT port mapping over the gateway's own control protocol: NAT-PMP (RFC 6886)
// and PCP (RFC 6887).
//
// STUN (`uvpp/p2p/stun.h`) answers "what am I behind". This header answers the other
// half of the same question: "make the gateway open a hole for me". They are
// different tools for different situations:
//
//   * STUN tells you the shape of the NAT without asking for anything. It works
//     behind CGNAT, hotel Wi-Fi, and everything else that does not care about you.
//   * NAT-PMP/PCP ask *your own* gateway to forward a port, which only works when
//     the gateway speaks it - a home router, some CPE, a few VPS providers. When it
//     works it is better than hole punching: a stable, inbound-reachable mapping
//     that survives restarts and needs no peer cooperation.
//
// Scope, deliberately narrow:
//
//   * NAT-PMP (RFC 6886) and PCP (RFC 6887, opcodes MAP/ANNOUNCE/PEER, IPv4 and
//     IPv6 pinholes). UPnP/IGD lives in nat_upnp.h/nat_gateway.h. PCP `THIRD_PARTY`
//     and `FILTER` are opt-in only: both are refused by policy until the caller
//     turns them on (`PcpPeerPolicy`), and THIRD_PARTY additionally needs an
//     exact address/port allowlist hit.
//   * The gateway address is either given or read from the OS routing table
//     (`FindDefaultGatewayIpv4`). Nothing is sent until a call is made; nothing
//     blocks; nothing throws.
//   * Retransmission follows the RFC schedule (initial timeout doubling) and is
//     cancellable, so a gateway that silently drops the request costs one cancels,
//     not a hung thread.
//
// Naming: accessors and knobs are snake_case, factories and RPCs keep the verb form
// (`Create`, `ExternalAddress`, `Map`, `Unmap`) - the same split 3.23/3.24 settled on.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace uvpp {

/// The IPv4 default gateway this host would use, plus the interface that owns it.
///
/// `interface_name` is empty on Windows (the routing API there returns an index, and
/// translating it needs a second call that can fail for a route that is still
/// usable). It is informational: nothing in this library keys on it.
struct DefaultGateway {
  Endpoint gateway;
  std::string interface_name;
};

/// Reads the OS IPv4 routing table and returns the default route's next hop.
///
/// Linux/Android: `/proc/net/route`. macOS/iOS: the `PF_ROUTE` sysctl table.
/// Windows: `GetBestRoute`. Returns `UV_ENOENT` when there is no IPv4 default route
/// (a valid state: an isolated host, or IPv6-only), and the OS error otherwise.
///
/// This is a snapshot, not a subscription. A laptop that moves between networks must
/// call it again - `nat::Pmp`/`nat::Pcp` re-read it on every `Create`, so simply
/// making a new mapper after a network change is enough.
Result<DefaultGateway> FindDefaultGatewayIpv4();

namespace nat {

/// The transport the mapping is for. The numbers are the on-the-wire ones: IANA
/// protocol numbers for PCP, and the RFC 6886 opcode offset for NAT-PMP (UDP = 1,
/// TCP = 2 in both, which is a coincidence that the constants below can rely on only
/// because both specs chose it deliberately).
enum class Protocol : std::uint8_t {
  kUdp = 1,
  kTcp = 2,
};

/// What to ask the gateway for.
/// 一条 FILTER。RFC 6887 §13.3 的线上编码是 24 字节：
/// `code=3 | reserved | option_length=20` + `reserved | prefix_len | port(2)` + 16 字节地址。
struct PcpFilter {
  /// 远端公网地址（IPv4 在线上以 `::ffff:0:0/96` 映射格式编码）。`prefix_length == 0` 时忽略。
  Endpoint remote;
  /// 有效位长度，按 RFC 的**线上语义**：IPv6 为 0..128；IPv4 要写成 `96 + 前缀位数`
  /// （96..128，例如单主机 128、/24 子网 120）。`0` = 清空已有过滤器。
  std::uint8_t prefix_length = 128;
  /// 远端源端口；`0` = 该前缀的任意端口。
  std::uint16_t remote_port = 0;
};

struct MappingRequest {
  Protocol protocol = Protocol::kUdp;
  /// The port on *this* host that should become reachable.
  std::uint16_t internal_port = 0;
  /// The port to ask for on the outside. `0` lets the gateway pick, which is what
  /// you want unless a peer expects a fixed port.
  std::uint16_t suggested_external_port = 0;
  /// Seconds. `0` asks the gateway to *remove* the mapping (both RFCs define
  /// deletion this way, which is why `Unmap` is a convenience and not a wire op).
  /// A gateway may grant less than asked - read the answer, do not assume.
  std::uint32_t lifetime_seconds = 3600;
  /// Ignored by NAT-PMP and PCP (neither carries a description); UPnP uses it.
  std::string description;
  /// PCP FILTER 选项（RFC 6887 §13.3）。只对 PCP 的 MAP 有意义，NAT-PMP / UPnP 忽略；
  /// 空 = 普通 MAP。它由 `PcpEncodeMap()` 直接编进线上，所以它本身是**策略无关的
  /// 载具**：`Pcp::Map()` 见到非空 `filters` 会按 `MapFiltered()` 的规矩走
  /// `PcpPeerPolicy::allow_filter` 闸门（默认 `UV_EACCES`），`p2p::Socket` 的 PCP
  /// 通道则由 `PortMapperOptions::allow_pcp_filter` 把关。
  std::vector<PcpFilter> filters;
};

/// What the gateway granted.
struct Mapping {
  Protocol protocol = Protocol::kUdp;
  /// NAT-PMP does not return the external address in a mapping reply, so this is
  /// empty unless the caller filled it from `Pmp::ExternalAddress()`. PCP returns it.
  Endpoint external_address;
  std::uint16_t internal_port = 0;
  std::uint16_t external_port = 0;
  /// Granted lifetime. `0` means "not mapped" (a successful delete).
  std::uint32_t lifetime_seconds = 0;
  /// IGDv2 IPv6 防火墙针孔的唯一 ID（`AddPinhole` 的 `NewUniqueID`，续期/删除用）；
  /// `0` = 普通端口映射，不是针孔。
  std::uint16_t pinhole_unique_id = 0;

  bool active() const noexcept { return lifetime_seconds > 0; }
};

// --- NAT-PMP 线格式，给"映射必须从数据端口发出"的调用方 ------------------------
//
// `Pmp` 自带一个 UDP socket 并 `Connect(gateway)`：对"我只要开个映射"是对的，
// 对 P2P 节点是错的 —— 映射必须**从数据真正流的那个端口**发出去，否则网关映射的是
// 一个没人在听的端口（严格实现会直接按源端口校验并拒绝）。所以线格式公开出来，
// `p2p::Socket` 在自己的端口上发同一个请求；`Pmp` 也走这几个函数（一份编解码，两个调用方）。

/// `version=0, opcode=0`（"我的公网地址是什么"），2 字节。
UVPP_API std::string PmpEncodeAddressQuery();
/// `version=0, opcode=1|2, reserved, internal_port, suggested_external_port, lifetime`，12 字节。
UVPP_API std::string PmpEncodeMap(const MappingRequest& request);
/// 映射应答的 opcode：请求 opcode 置高位（RFC 6886 §3.2）。
UVPP_API std::uint8_t PmpReplyOpcode(Protocol protocol) noexcept;
/// 这条载荷是不是对 |opcode| 的 NAT-PMP 应答（**不看源地址**：源地址由调用方判）。
UVPP_API bool IsPmpReply(std::string_view payload, std::uint8_t request_opcode) noexcept;
/// 解映射应答；`internal_port` 用来确认"这是我们发的那个请求"（不对就 `UV_EPROTO`）。
UVPP_API Result<Mapping> DecodePmpMapReply(std::string_view payload, Protocol protocol,
                                           std::uint16_t internal_port);
/// 解"我的公网地址"应答（12 字节，带 4 字节外部地址）。
UVPP_API Result<Endpoint> DecodePmpAddressReply(std::string_view payload);

// --- PCP 线格式，给"映射必须从数据端口发出"的调用方 --------------------------
//
// 与上面 NAT-PMP 那组对称：PCP 应答绑定 96-bit nonce 和客户端地址，调用方持
// nonce/本地 IPv4 生成请求，再用同一组值校验并解析应答。

/// Structured PCP result codes (RFC 6887 §7.4). `PcpResultError()` still maps
/// these to portable libuv errors; this enum keeps the protocol-level meaning
/// available so callers can choose fallbacks without parsing strings.
enum class PcpCode : std::uint8_t {
  kSuccess = 0,
  kUnsupportedVersion = 1,
  kNotAuthorized = 2,
  kMalformedRequest = 3,
  kUnsupportedOpcode = 4,
  kUnsupportedOption = 5,
  kMalformedOption = 6,
  kNetworkFailure = 7,
  kNoResources = 8,
  kUnsupportedProtocol = 9,
  kUserExQuota = 10,
  kCannotProvideExternal = 11,
  kAddressMismatch = 12,
  kExcessiveRemotePeers = 13,
  kUnknown = 255,
};

using pcp_result_code [[deprecated("use PcpCode")]] = PcpCode;

UVPP_API PcpCode PcpResultCode(std::uint8_t raw) noexcept;
UVPP_API const char* PcpResultName(PcpCode code) noexcept;

struct PcpMapReply {
  std::uint8_t result = 0;      ///< RFC 6887 §7.4 result code (0 = success)
  PcpCode code = PcpCode::kSuccess;
  std::uint32_t lifetime = 0;   ///< granted lifetime in seconds
  std::uint16_t internal_port = 0;
  std::uint16_t external_port = 0;
  Endpoint external_address;    ///< valid only when result == 0 (IPv4 or IPv6 pinhole)
};

/// 生成 PCP MAP 请求（60 字节）。`nonce` 必须恰好 12 字节；`client` 用于填
/// "client IP" 16 字节字段（IPv4 映射为 ::ffff:a.b.c.d）。`request.filters` 非空时
/// 逐条追加 FILTER 选项（60 + 24*N 字节）；任一条非法或 `lifetime_seconds == 0`
/// （RFC：带 FILTER 的删除请求回 MALFORMED_OPTION）返回空串。
UVPP_API std::string PcpEncodeMap(const MappingRequest& request, std::string_view nonce,
                                  const Endpoint& client);
/// 校验并解析 MAP 应答；返回 nullopt 表示不是发给本次请求的应答（版本/opcode/
/// nonce/client IP 不匹配或尺寸不对）。`result != 0` 仍是合法应答。
UVPP_API std::optional<PcpMapReply> PcpDecodeMap(std::string_view nonce, const Endpoint& client,
                                                 std::string_view payload);

// --- PCP FILTER 选项（RFC 6887 §13.3），只对 MAP 请求有效 ----------------------
//
// FILTER 的意思是"只放行来自这个远端前缀/端口的入站包，其余丢在网关门口"：
// 对电池供电的 P2P 节点这是省电件——不用为了丢掉扫描包而把整机唤醒。同一个 MAP
// 请求里可以带多条 FILTER，按线上顺序叠加（并集）；`prefix_length == 0` 的一条
// 表示"先清空已有过滤器"，所以"换一条过滤"= `{prefix 0, 新 filter}` 两条。
//
// 和其它 PCP 扩展一样默认关闭：`PcpPeerPolicy::allow_filter` 不打开时
// `Pcp::MapFiltered()` 直接 `UV_EACCES`，一个包都不发。

/// 一条 FILTER 是否可上线：`prefix_length == 0` 时要求 `remote_port == 0`（地址忽略）；
/// 否则要求 `remote` 有效，IPv6 前缀 0..128、IPv4 前缀 96..128。
UVPP_API bool PcpFilterValid(const PcpFilter& filter) noexcept;
/// 生成单条 FILTER 选项（24 字节）。无效返回空串。
UVPP_API std::string PcpEncodeFilter(const PcpFilter& filter);
/// 生成带 0..N 条 FILTER 的 MAP 请求（60 + 24*N 字节）——用显式 `filters` 参数，
/// 不看 `request.filters`。任一条无效、`lifetime_seconds == 0`（RFC：带 FILTER 的
/// 删除请求回 MALFORMED_OPTION）、nonce 非 12 字节或 client 无效 → 空串。
UVPP_API std::string PcpEncodeMapFiltered(const MappingRequest& request, std::string_view nonce,
                                          const Endpoint& client,
                                          const std::vector<PcpFilter>& filters);
/// 从一条 MAP 请求/应答里按线上顺序抽出全部 FILTER 选项（其它选项跳过）。不是 MAP 报文、
/// 或选项 TLV 越界/长度不是 4 的倍数/`code=3` 但 `option_length != 20` → nullopt。
UVPP_API std::optional<std::vector<PcpFilter>> PcpDecodeMapFilters(std::string_view payload);
/// PCP result code → libuv 负错误码。
UVPP_API int PcpResultError(std::uint8_t result) noexcept;

/// PCP ANNOUNCE（opcode 0）：只公布/刷新映射生命周期，不创建新映射。请求 24 字节；
/// `lifetime_seconds == 0` 表示"正在关闭"。应答携带网关回显的外部地址。
struct PcpAnnounceReply {
  std::uint8_t result = 0;
  PcpCode code = PcpCode::kSuccess;
  std::uint32_t lifetime = 0;
  Endpoint external_address;
};

/// 生成 ANNOUNCE 请求（24 字节）；`nonce`/`client` 参数保持与 MAP 同一事务校验风格。
UVPP_API std::string PcpEncodeAnnounce(std::string_view nonce, const Endpoint& client,
                                       std::uint32_t lifetime_seconds = 0);
/// 校验并解析 ANNOUNCE 应答；不匹配返回 nullopt。
UVPP_API std::optional<PcpAnnounceReply> PcpDecodeAnnounce(std::string_view nonce,
                                                          const Endpoint& client,
                                                          std::string_view payload);

/// PCP PEER（opcode 2）：显式请求到某个对端地址:端口的映射。受策略白名单约束，
/// 默认关闭（`Pcp::Peer()` 返回 `UV_EACCES`）。
struct PcpPeerRequest {
  Protocol protocol = Protocol::kUdp;
  std::uint16_t internal_port = 0;
  std::uint16_t suggested_external_port = 0;
  std::uint32_t lifetime_seconds = 3600;
  Endpoint remote;                 ///< 对端公网地址（IPv4 或 IPv6）
  std::uint16_t remote_port = 0;   ///< 对端端口
};

struct PcpPeerReply {
  std::uint8_t result = 0;
  PcpCode code = PcpCode::kSuccess;
  std::uint32_t lifetime = 0;
  std::uint16_t internal_port = 0;
  std::uint16_t external_port = 0;
  Endpoint external_address;
  Endpoint remote_address;
  std::uint16_t remote_port = 0;
};

UVPP_API std::string PcpEncodePeer(const PcpPeerRequest& request, std::string_view nonce,
                                   const Endpoint& client);
UVPP_API std::optional<PcpPeerReply> PcpDecodePeer(std::string_view nonce,
                                                   const Endpoint& client,
                                                   std::string_view payload);

/// THIRD_PARTY：为**第三方**内部地址建映射（RFC 6887 §14.3）。默认拒绝；开启后
/// 仍要求第三方地址精确命中的白名单，避免本机被当作他人的打洞跳板。
struct PcpThirdPartyRequest {
  Protocol protocol = Protocol::kUdp;
  std::uint16_t internal_port = 0;
  std::uint16_t suggested_external_port = 0;
  std::uint32_t lifetime_seconds = 3600;
  Endpoint third_party;                ///< 第三方内部地址（IPv4 或 IPv6）
  std::uint16_t third_party_port = 0;  ///< 0 = 用 third_party.port()
};

struct PcpThirdPartyReply {
  std::uint8_t result = 0;
  PcpCode code = PcpCode::kSuccess;
  std::uint32_t lifetime = 0;
  std::uint16_t internal_port = 0;
  std::uint16_t external_port = 0;
  Endpoint external_address;
  Endpoint third_party;
  std::uint16_t third_party_port = 0;
};

UVPP_API std::string PcpEncodeThirdParty(const PcpThirdPartyRequest& request,
                                         std::string_view nonce, const Endpoint& client);
UVPP_API std::optional<PcpThirdPartyReply> PcpDecodeThirdParty(std::string_view nonce,
                                                              const Endpoint& client,
                                                              std::string_view payload);

/// PEER/THIRD_PARTY 的显式策略：默认全部关闭；开启后仍要求目标精确命中的白名单。
struct PcpPeerPolicy {
  bool allow_peer = false;
  std::vector<Endpoint> peer_allowlist;
  bool allow_filter = false;  ///< 打开后 `Pcp::MapFiltered()` 才发 FILTER 选项（默认拒绝）
  /// THIRD_PARTY：默认关闭（`ThirdParty()` 直接 `UV_EACCES`），开启后仍查白名单。
  bool allow_third_party = false;
  std::vector<Endpoint> third_party_allowlist;
};

using pcp_peer_policy [[deprecated("use PcpPeerPolicy")]] = PcpPeerPolicy;

/// Transport knobs shared by both protocols.
struct TransportOptions {
  /// Empty: `FindDefaultGatewayIpv4()` at `Create` time.
  Endpoint gateway;
  /// Used only when `gateway` names an address without a port. A gateway behind a
  /// port-forward of its own is a real case, so an explicit port wins.
  std::uint16_t gateway_port = 5351;
  /// First retransmission delay. The RFC schedule doubles it per attempt:
  /// 250ms, 500ms, 1s, ... A test wants 5ms; a real gateway wants the default.
  std::chrono::milliseconds initial_timeout{250};
  /// Total sends per request. RFC 6886 §3.1 uses 9, i.e. about two minutes of
  /// retries before giving up - long enough for a busy gateway, short enough that a
  /// gateway which does not speak the protocol is detected in reasonable time.
  int attempts = 9;
};

using PmpOptions = TransportOptions;
using PcpOptions = TransportOptions;

/// NAT-PMP client (RFC 6886).
///
///     auto mapper = uvpp::nat::Pmp::Create(loop);
///     auto public_ip = co_await (*mapper)->ExternalAddress();
///     auto mapping = co_await (*mapper)->Map({.protocol = Protocol::kUdp,
///                                             .internal_port = 51820});
///
/// One object == one gateway. Every call is one request/response exchange (with
/// retransmission); two calls from two coroutines share the socket and are matched
/// by opcode, so concurrent use is safe.
///
/// Renewal is the caller's job: the RFC tells you to renew at half the granted
/// lifetime, and only the caller knows whether the mapping still matters.
class UVPP_API Pmp final : public std::enable_shared_from_this<Pmp> {
 public:
  /// `options.gateway` empty means "read the routing table"; `UV_ENOENT` if there is
  /// no default route. No datagram is sent here - a gateway that does not exist is
  /// only discovered by the first call timing out.
  static Result<std::shared_ptr<Pmp>> Create(Loop* loop, PmpOptions options = {});

  Pmp(const Pmp&) = delete;
  Pmp& operator=(const Pmp&) = delete;
  ~Pmp();

  /// The gateway's idea of this host's public address.
  ///
  /// Returns `UV_ENOTSUP` when the gateway answers "unsupported version" - the
  /// honest reading is "this box does not speak NAT-PMP", and a caller that gets
  /// that once should stop asking rather than retry.
  Task<Result<Endpoint>> ExternalAddress(CancelToken token = {});

  /// Asks for a mapping. `request.lifetime_seconds == 0` deletes it.
  ///
  /// `external_address` in the answer is empty by design (the protocol does not
  /// carry it); pair this with `ExternalAddress()` when the caller needs the address
  /// too. `UV_ETIMEDOUT` after `attempts` sends; `UV_EACCES` when the gateway
  /// refuses; `UV_EPROTO` for a reply that does not match the request.
  Task<Result<Mapping>> Map(const MappingRequest& request, CancelToken token = {});

  /// `Map()` with `lifetime_seconds = 0`.
  Task<Result<Mapping>> Unmap(Protocol protocol, std::uint16_t internal_port,
                              CancelToken token = {});

  /// The address requests are sent to (never empty after a successful `Create`).
  Endpoint gateway() const;
  Loop* loop() const noexcept;
  const PmpOptions& options() const noexcept;
  void set_options(PmpOptions options) noexcept;

 private:
  struct Impl;
  explicit Pmp(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

/// PCP client (RFC 6887): `MAP` (IPv4/IPv6 pinholes), `ANNOUNCE`, controlled `PEER`.
///
///     auto mapper = uvpp::nat::Pcp::Create(loop);
///     auto mapping = co_await (*mapper)->Map({.internal_port = 51820});
///     // mapping.external_address / external_port / lifetime_seconds
///
/// Differences from `Pmp` that the API does not hide:
///
///   * PCP has no "what is my address" opcode: the `MAP` reply *is* the answer
///     (`Mapping::external_address` is filled). There is therefore no
///     `ExternalAddress()` here - a method that would always fail is worse than no
///     method.
///   * The reply is tied to a 96-bit nonce chosen by the client and to the client's
///     own source address, so a stray UDP datagram cannot be mistaken for an answer.
///   * `Create` accepts IPv4 and IPv6 gateways; the gateway family selects the
///     address family of the client-IP field (IPv4 is IPv4-mapped) and of the
///     returned external address / IPv6 pinhole.
class UVPP_API Pcp final : public std::enable_shared_from_this<Pcp> {
 public:
  static Result<std::shared_ptr<Pcp>> Create(Loop* loop, PcpOptions options = {});

  Pcp(const Pcp&) = delete;
  Pcp& operator=(const Pcp&) = delete;
  ~Pcp();

  /// `request.lifetime_seconds == 0` deletes the mapping (RFC 6887 §11).
  /// `request.filters` 非空时等价于 `MapFiltered(request, request.filters, token)`
  /// （同样受 `allow_filter` 闸门约束）。
  Task<Result<Mapping>> Map(const MappingRequest& request, CancelToken token = {});

  /// `Map()` with `lifetime_seconds = 0`.
  Task<Result<Mapping>> Unmap(Protocol protocol, std::uint16_t internal_port,
                              CancelToken token = {});

  /// 带 FILTER 选项的 MAP（RFC 6887 §13.3，受控）：只有在 `peer_policy().allow_filter`
  /// 打开时才发；`filters` 为空、任一条 `PcpFilterValid()` 为假、`lifetime_seconds == 0`
  /// 或 `internal_port == 0` 都 `UV_EINVAL`。`filters` 按值收：它是协程参数，引用会在
  /// 调用方临时量析构后悬空。
  Task<Result<Mapping>> MapFiltered(const MappingRequest& request,
                                    std::vector<PcpFilter> filters, CancelToken token = {});

  /// ANNOUNCE（opcode 0）：能力/生命周期公告，不创建映射。
  Task<Result<PcpAnnounceReply>> Announce(std::uint32_t lifetime_seconds = 0,
                                          CancelToken token = {});

  /// 受控 PEER（opcode 2）：仅在 `peer_policy().allow_peer` 且 `request.remote`
  /// 精确命中白名单时发出；否则返回 `UV_EACCES`。
  Task<Result<PcpPeerReply>> Peer(const PcpPeerRequest& request, CancelToken token = {});

  /// THIRD_PARTY（受控）：默认 `UV_EACCES`；仅 `allow_third_party` 且第三方地址/端口
  /// 命中 `third_party_allowlist` 时发包。
  Task<Result<PcpThirdPartyReply>> ThirdParty(const PcpThirdPartyRequest& request,
                                              CancelToken token = {});

  void SetPeerPolicy(PcpPeerPolicy policy) noexcept;
  const PcpPeerPolicy& peer_policy() const noexcept;

  Endpoint gateway() const;
  Loop* loop() const noexcept;
  const PcpOptions& options() const noexcept;
  void set_options(PcpOptions options) noexcept;

 private:
  struct Impl;
  explicit Pcp(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace nat
}  // namespace uvpp
