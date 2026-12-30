// uvpp - UPnP IGD discovery codecs: SSDP M-SEARCH / response parsing and
// description XML parsing.  Pure, synchronous, no network and no exceptions.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/platform/url.h>
#include <uvpp/p2p/nat.h>
#include <uvpp/transport/tcp_stream.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp::nat {

inline constexpr std::string_view kSsdpMulticastIpv4 = "239.255.255.250";
inline constexpr std::string_view kSsdpMulticastIpv6 = "ff02::c";
inline constexpr std::uint16_t kSsdpPort = 1900;
inline constexpr std::string_view kUpnpIgdSearchTarget =
    "urn:schemas-upnp-org:device:InternetGatewayDevice:1";
/// 同一台设备在 IPv6 上以这个 service 类型宣告 IGDv2 防火墙穿透能力（§5.A.2）。
inline constexpr std::string_view kUpnpIpv6FirewallSearchTarget =
    "urn:schemas-upnp-org:service:WANIPv6FirewallControl:1";

/// Build an SSDP M-SEARCH datagram.  `host_header` is what goes into HOST: the
/// IPv4 group by default, or `[ff02::c]:1900` for the IPv6 probe (the header
/// must carry the brackets - an IPv6 literal without them is not a valid host).
UVPP_API std::string SsdpBuildMSearch(std::string_view search_target = kUpnpIgdSearchTarget,
                                      int mx_seconds = 1, std::string_view host_header = {});

struct SsdpResponse {
  int status_code = 0;
  std::string location;
  std::string st;
  std::string usn;
  std::string cache_control;
  bool valid = false;  ///< status 200 and a non-empty LOCATION
};

using ssdp_response [[deprecated("use SsdpResponse")]] = SsdpResponse;

/// Parse an SSDP response (`HTTP/1.1 200 OK` + headers).  Returns UV_EPROTO for
/// a malformed status line/oversized payload; a non-200 or LOCATION-less reply
/// is returned with `valid == false` so callers can count it.
UVPP_API Result<SsdpResponse> ParseSsdpResponse(std::string_view payload);

struct UpnpService {
  std::string service_type;
  std::string service_id;
  std::string control_url;
  std::string event_sub_url;
  std::string scpd_url;
};

using upnp_service [[deprecated("use UpnpService")]] = UpnpService;

struct UpnpDescription {
  std::string device_type;
  std::string friendly_name;
  std::string model_name;
  std::vector<UpnpService> services;
};

using upnp_description [[deprecated("use UpnpDescription")]] = UpnpDescription;

struct UpnpParseLimits {
  std::size_t max_bytes = 64 * 1024;
  std::size_t max_elements = 256;
  std::size_t max_depth = 32;
};

using upnp_parse_limits [[deprecated("use UpnpParseLimits")]] = UpnpParseLimits;

/// Parse an UPnP device description XML.  Rejects DOCTYPE/ENTITY declarations,
/// oversized input, excessive nesting/element counts and unbalanced tags.
UVPP_API Result<UpnpDescription> ParseUpnpDescription(
    std::string_view xml, UpnpParseLimits limits = {});

/// True for `urn:schemas-upnp-org:service:WANIPConnection:*` and
/// `WANPPPConnection:*` service types.
UVPP_API bool IsWanConnectionServiceType(std::string_view service_type) noexcept;

/// Pick the preferred WAN connection service: WANIPConnection:2 >
/// WANIPConnection:1 > WANPPPConnection:1.  Returns nullptr when absent.
UVPP_API const UpnpService* SelectWanConnectionService(const UpnpDescription& desc) noexcept;

/// Resolve a service `controlURL` against the description's LOCATION.  Only
/// plain HTTP is accepted here; the resolved URL must keep the same host as
/// LOCATION (no cross-host SSRF).
UVPP_API Result<Url> ResolveUpnpControlUrl(std::string_view location,
                                           std::string_view control_url);

/// True for `urn:schemas-upnp-org:service:WANIPv6FirewallControl:*` (IGDv2 §5.A.2).
UVPP_API bool IsWanIpv6FirewallServiceType(std::string_view service_type) noexcept;

/// Pick the IPv6 firewall control service.  Returns nullptr when the device has
/// no `WANIPv6FirewallControl` service at all - which is the normal case for
/// IGDv1 and for routers whose IPv6 firewall cannot be driven remotely.
UVPP_API const UpnpService* SelectWanIpv6FirewallService(
    const UpnpDescription& desc) noexcept;

// --- SOAP 编解码与 IGD 客户端（PLAN-PORT-MAPPING v5.23.0） --------------------

/// UPnP IGD / UPnP Device Architecture 常见错误码。数值就是 SOAP fault 中的
/// `<errorCode>`；`kNone` 表示没有错误。
enum class UpnpErrorCode : std::uint16_t {
  kNone = 0,
  kInvalidAction = 401,
  kInvalidArgs = 402,
  kActionFailed = 501,
  kNoSuchEntryInArray = 714,
  kConflictInMappingEntry = 718,
  kOnlyPermanentLeasesSupported = 725,
  kRemoteHostOnlySupportsWildcard = 726,
  kNoPortMapsAvailable = 728,
  kConflictWithOtherMechanisms = 729,
  kWildCardNotPermittedInSrcIp = 732,
  kConflictInMappingEntryOther = 733,
  // IGDv2 §5.A.2 防火墙控制（WANIPv6FirewallControl）
  kPinholeSpaceExhausted = 701,
  kFirewallDisabled = 702,
  kInboundPinholeNotAllowed = 703,
  kNoSuchEntry = 704,
  kProtocolNotSupported = 705,
  kInternalPortWildcardingNotAllowed = 706,
  kProtocolWildcardingNotAllowed = 707,
  kWildcardNotPermittedInSrcAddr = 708,
};

using upnp_error_code [[deprecated("use UpnpErrorCode")]] = UpnpErrorCode;

/// "InvalidAction"/"ConflictInMappingEntry"... 的稳定名称（未知码返回 "Unknown"）。
UVPP_API const char* UpnpErrorName(std::uint16_t code) noexcept;

/// UPnP 错误码 → libuv 负错误码：
/// 718/728/729 → UV_EADDRINUSE；725 → UV_ENOTSUP；714 → UV_ENOENT；
/// 401/402/726/732 → UV_EINVAL / UV_ENOSYS；501 → UV_EIO。
UVPP_API int MapUpnpError(std::uint16_t code) noexcept;

struct UpnpPortMappingRequest {
  Protocol protocol = Protocol::kUdp;
  std::uint16_t external_port = 0;   ///< 0 由调用方挑选；AddPortMapping 需要非 0
  std::uint16_t internal_port = 0;
  std::string remote_host;          ///< 空 = 通配
  std::string internal_client;      ///< 主机的局域网 IPv4 字符串
  bool enabled = true;
  std::string description = "uvpp";
  /// 0 = permanent（部分网关只接受永久租期，见 725）。
  std::uint32_t lease_seconds = 3600;
};

using upnp_port_mapping_request [[deprecated("use UpnpPortMappingRequest")]] = UpnpPortMappingRequest;

struct UpnpMappingEntry {
  Protocol protocol = Protocol::kUdp;
  std::string remote_host;
  std::uint16_t external_port = 0;
  std::uint16_t internal_port = 0;
  std::string internal_client;
  bool enabled = true;
  std::string description;
  std::uint32_t lease_seconds = 0;
};

using upnp_mapping_entry [[deprecated("use UpnpMappingEntry")]] = UpnpMappingEntry;

/// 生成 SOAPAction 头值（不含外层引号）：`<service_type>#<action>`。
UVPP_API std::string UpnpSoapActionValue(std::string_view service_type,
                                         std::string_view action);
/// 生成 SOAP envelope（`<s:Envelope>...<u:action xmlns:u="service_type">args`）。
UVPP_API std::string UpnpBuildSoapEnvelope(std::string_view service_type,
                                           std::string_view action,
                                           std::string_view args_xml);
/// 生成各 action 的 args XML（不做 HTTP/SOAP 包装，便于单测逐字段断言）。
UVPP_API std::string UpnpBuildAddPortMappingArgs(const UpnpPortMappingRequest& request);
UVPP_API std::string UpnpBuildDeletePortMappingArgs(Protocol protocol,
                                                    std::uint16_t external_port,
                                                    std::string_view remote_host = {});
UVPP_API std::string UpnpBuildGetSpecificPortMappingArgs(Protocol protocol,
                                                         std::uint16_t external_port,
                                                         std::string_view remote_host = {});
UVPP_API std::string UpnpBuildGetGenericPortMappingArgs(std::uint32_t index);

struct UpnpSoapFault {
  int error = 0;                     ///< 0 = 没有 fault；否则为 MapUpnpError 后的负码
  std::uint16_t upnp_code = 0;       ///< `<errorCode>` 原值
  std::string description;           ///< `<errorDescription>`（若有）
};

using upnp_soap_fault [[deprecated("use UpnpSoapFault")]] = UpnpSoapFault;

/// 识别 SOAP Fault（HTTP 500/200 都可能携带）；没有 fault 时返回全零结构。
UVPP_API UpnpSoapFault ParseUpnpSoapFault(std::string_view response_xml);

/// 解析 GetExternalIPAddress 应答的 `<NewExternalIPAddress>`。返回 endpoint 端口 0。
UVPP_API Result<Endpoint> ParseUpnpExternalIpResponse(std::string_view response_xml);
/// 解析 GetSpecificPortMappingEntry / GetGenericPortMappingEntry 应答。
UVPP_API Result<UpnpMappingEntry> ParseUpnpMappingEntryResponse(std::string_view response_xml);

// --- IGDv2 IPv6 防火墙控制（WANIPv6FirewallControl，v5.35.0） ---------------

/// 一次 AddPinhole 请求：在路由器的 IPv6 防火墙上开一个入站针孔。
/// 注意语义与 IPv4 端口映射不同——针孔是**按来源地址+端口**放行，不是把端口
/// 转给内网某台机器，所以 `remote_host` 为空只表示"任意来源"（多数固件要求
/// 显式给出，否则 708 `WildcardNotPermittedInSrcAddr`）。
struct UpnpPinholeRequest {
  std::string remote_host;          ///< 远端 IPv6 地址（空 = 通配，常被拒）
  std::uint16_t remote_port = 0;    ///< 0 = 通配（要求 707 允许）
  std::string internal_client;      ///< 内网 IPv6 地址（必填）
  std::uint16_t internal_port = 0;  ///< 0 = 通配（要求 706 允许）
  Protocol protocol = Protocol::kUdp;
  /// 0 = permanent（IGDv2 允许永久针孔）；非 0 到点自动失效。
  std::uint32_t lease_seconds = 3600;
};

using upnp_pinhole_request [[deprecated("use UpnpPinholeRequest")]] = UpnpPinholeRequest;

struct UpnpFirewallStatus {
  bool firewall_enabled = false;        ///< FirewallEnabled
  bool inbound_pinhole_allowed = false; ///< InboundPinholeAllowed
};

using upnp_firewall_status [[deprecated("use UpnpFirewallStatus")]] = UpnpFirewallStatus;

UVPP_API std::string UpnpBuildAddPinholeArgs(const UpnpPinholeRequest& request);
UVPP_API std::string UpnpBuildUpdatePinholeArgs(std::uint16_t unique_id,
                                               std::uint32_t lease_seconds);
UVPP_API std::string UpnpBuildDeletePinholeArgs(std::uint16_t unique_id);
UVPP_API std::string UpnpBuildGetPinholePacketsArgs(std::uint16_t unique_id);
UVPP_API std::string UpnpBuildCheckPinholeWorkingArgs(std::uint16_t unique_id);

/// 解析 GetFirewallStatus 应答。
UVPP_API Result<UpnpFirewallStatus> ParseUpnpFirewallStatus(std::string_view response_xml);
/// 解析 AddPinhole 应答的 `<NewUniqueID>`。
UVPP_API Result<std::uint16_t> ParseUpnpAddPinholeResponse(std::string_view response_xml);
/// 解析 GetPinholePackets 应答的 `<NewPinholePackets>`。
UVPP_API Result<std::uint32_t> ParseUpnpPinholePackets(std::string_view response_xml);
/// 解析 CheckPinholeWorking 应答的 `<NewIsWorking>`。
UVPP_API Result<bool> ParseUpnpPinholeWorking(std::string_view response_xml);

struct UpnpIgdOptions {
  Endpoint control_endpoint;  ///< HTTP control host:port（来自发现结果）
  /// control URL 路径（来自 GatewayDevice::control_url），相对 control_endpoint 解析。
  std::string control_url = "/";
  /// 服务类型，同时也是 SOAP namespace：WANIPConnection:2 / :1 / WANPPPConnection:1。
  std::string service_type = "urn:schemas-upnp-org:service:WANIPConnection:2";
  int timeout_ms = 2000;
  std::size_t max_response_bytes = 64 * 1024;
};

using upnp_igd_options [[deprecated("use UpnpIgdOptions")]] = UpnpIgdOptions;

/// 极简 UPnP IGD SOAP 客户端：POST 到网关 controlURL，使用 `Tcp`/`TcpStream`，
/// 不依赖 web 模块；不跟随跨主机重定向，响应限制大小并拒绝 DOCTYPE/ENTITY。
class UVPP_API UpnpIgd final : public std::enable_shared_from_this<UpnpIgd> {
 public:
  static Result<std::shared_ptr<UpnpIgd>> Create(Loop* loop, UpnpIgdOptions options);

  UpnpIgd(const UpnpIgd&) = delete;
  UpnpIgd& operator=(const UpnpIgd&) = delete;
  ~UpnpIgd();

  const UpnpIgdOptions& options() const noexcept { return options_; }
  Loop* loop() const noexcept { return loop_; }

  Task<Result<Endpoint>> GetExternalIPAddress(CancelToken token = {});
  Task<Result<void>> AddPortMapping(const UpnpPortMappingRequest& request,
                                    CancelToken token = {});
  Task<Result<void>> DeletePortMapping(Protocol protocol, std::uint16_t external_port,
                                       std::string remote_host = {}, CancelToken token = {});
  Task<Result<UpnpMappingEntry>> GetSpecificPortMappingEntry(
      Protocol protocol, std::uint16_t external_port, std::string remote_host = {},
      CancelToken token = {});
  Task<Result<UpnpMappingEntry>> GetGenericPortMappingEntry(std::uint32_t index,
                                                              CancelToken token = {});

  /// IGDv2 IPv6 防火墙控制。`options.service_type` 必须是
  /// `urn:schemas-upnp-org:service:WANIPv6FirewallControl:1`（见
  /// `SelectWanIpv6FirewallService`），否则网关回 401 InvalidAction。
  Task<Result<UpnpFirewallStatus>> GetFirewallStatus(CancelToken token = {});
  /// 成功返回网关分配的 UniqueID（用于 Update/Delete/查询计数）。
  Task<Result<std::uint16_t>> AddPinhole(const UpnpPinholeRequest& request,
                                         CancelToken token = {});
  Task<Result<void>> UpdatePinhole(std::uint16_t unique_id, std::uint32_t lease_seconds,
                                   CancelToken token = {});
  Task<Result<void>> DeletePinhole(std::uint16_t unique_id, CancelToken token = {});
  Task<Result<std::uint32_t>> GetPinholePackets(std::uint16_t unique_id,
                                                CancelToken token = {});
  Task<Result<bool>> CheckPinholeWorking(std::uint16_t unique_id, CancelToken token = {});

 private:
  UpnpIgd(Loop* loop, UpnpIgdOptions options, Url url);
  Task<Result<std::string>> PostSoap(std::string_view action, std::string_view args_xml,
                                     CancelToken token);
  Task<Result<Endpoint>> GetExternalIPAddressInternal(CancelToken token);
  Task<Result<void>> AddPortMappingInternal(const UpnpPortMappingRequest& request,
                                            CancelToken token);

  Loop* loop_ = nullptr;
  UpnpIgdOptions options_;
  Url url_;
};

}  // namespace uvpp::nat
