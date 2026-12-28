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

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp::nat {

inline constexpr std::string_view kSsdpMulticastIpv4 = "239.255.255.250";
inline constexpr std::uint16_t kSsdpPort = 1900;
inline constexpr std::string_view kUpnpIgdSearchTarget =
    "urn:schemas-upnp-org:device:InternetGatewayDevice:1";

/// Build an SSDP M-SEARCH datagram.  The HOST header is always the standard
/// IPv4 multicast address/port; a caller probing a unicast test endpoint still
/// sends the same M-SEARCH payload.
UVPP_API std::string SsdpBuildMSearch(std::string_view search_target = kUpnpIgdSearchTarget,
                                      int mx_seconds = 1);

struct ssdp_response {
  int status_code = 0;
  std::string location;
  std::string st;
  std::string usn;
  std::string cache_control;
  bool valid = false;  ///< status 200 and a non-empty LOCATION
};

/// Parse an SSDP response (`HTTP/1.1 200 OK` + headers).  Returns UV_EPROTO for
/// a malformed status line/oversized payload; a non-200 or LOCATION-less reply
/// is returned with `valid == false` so callers can count it.
UVPP_API Result<ssdp_response> ParseSsdpResponse(std::string_view payload);

struct upnp_service {
  std::string service_type;
  std::string service_id;
  std::string control_url;
  std::string event_sub_url;
  std::string scpd_url;
};

struct upnp_description {
  std::string device_type;
  std::string friendly_name;
  std::string model_name;
  std::vector<upnp_service> services;
};

struct upnp_parse_limits {
  std::size_t max_bytes = 64 * 1024;
  std::size_t max_elements = 256;
  std::size_t max_depth = 32;
};

/// Parse an UPnP device description XML.  Rejects DOCTYPE/ENTITY declarations,
/// oversized input, excessive nesting/element counts and unbalanced tags.
UVPP_API Result<upnp_description> ParseUpnpDescription(
    std::string_view xml, upnp_parse_limits limits = {});

/// True for `urn:schemas-upnp-org:service:WANIPConnection:*` and
/// `WANPPPConnection:*` service types.
UVPP_API bool IsWanConnectionServiceType(std::string_view service_type) noexcept;

/// Pick the preferred WAN connection service: WANIPConnection:2 >
/// WANIPConnection:1 > WANPPPConnection:1.  Returns nullptr when absent.
UVPP_API const upnp_service* SelectWanConnectionService(const upnp_description& desc) noexcept;

/// Resolve a service `controlURL` against the description's LOCATION.  Only
/// plain HTTP is accepted here; the resolved URL must keep the same host as
/// LOCATION (no cross-host SSRF).
UVPP_API Result<Url> ResolveUpnpControlUrl(std::string_view location,
                                           std::string_view control_url);

// --- SOAP 编解码与 IGD 客户端（PLAN-PORT-MAPPING v5.23.0） --------------------

/// UPnP IGD / UPnP Device Architecture 常见错误码。数值就是 SOAP fault 中的
/// `<errorCode>`；`kNone` 表示没有错误。
enum class upnp_error_code : std::uint16_t {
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
};

/// "InvalidAction"/"ConflictInMappingEntry"... 的稳定名称（未知码返回 "Unknown"）。
UVPP_API const char* UpnpErrorName(std::uint16_t code) noexcept;

/// UPnP 错误码 → libuv 负错误码：
/// 718/728/729 → UV_EADDRINUSE；725 → UV_ENOTSUP；714 → UV_ENOENT；
/// 401/402/726/732 → UV_EINVAL / UV_ENOSYS；501 → UV_EIO。
UVPP_API int MapUpnpError(std::uint16_t code) noexcept;

struct upnp_port_mapping_request {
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

struct upnp_mapping_entry {
  Protocol protocol = Protocol::kUdp;
  std::string remote_host;
  std::uint16_t external_port = 0;
  std::uint16_t internal_port = 0;
  std::string internal_client;
  bool enabled = true;
  std::string description;
  std::uint32_t lease_seconds = 0;
};

/// 生成 SOAPAction 头值（不含外层引号）：`<service_type>#<action>`。
UVPP_API std::string UpnpSoapActionValue(std::string_view service_type,
                                         std::string_view action);
/// 生成 SOAP envelope（`<s:Envelope>...<u:action xmlns:u="service_type">args`）。
UVPP_API std::string UpnpBuildSoapEnvelope(std::string_view service_type,
                                           std::string_view action,
                                           std::string_view args_xml);
/// 生成各 action 的 args XML（不做 HTTP/SOAP 包装，便于单测逐字段断言）。
UVPP_API std::string UpnpBuildAddPortMappingArgs(const upnp_port_mapping_request& request);
UVPP_API std::string UpnpBuildDeletePortMappingArgs(Protocol protocol,
                                                    std::uint16_t external_port,
                                                    std::string_view remote_host = {});
UVPP_API std::string UpnpBuildGetSpecificPortMappingArgs(Protocol protocol,
                                                         std::uint16_t external_port,
                                                         std::string_view remote_host = {});
UVPP_API std::string UpnpBuildGetGenericPortMappingArgs(std::uint32_t index);

struct upnp_soap_fault {
  int error = 0;                     ///< 0 = 没有 fault；否则为 MapUpnpError 后的负码
  std::uint16_t upnp_code = 0;       ///< `<errorCode>` 原值
  std::string description;           ///< `<errorDescription>`（若有）
};

/// 识别 SOAP Fault（HTTP 500/200 都可能携带）；没有 fault 时返回全零结构。
UVPP_API upnp_soap_fault ParseUpnpSoapFault(std::string_view response_xml);

/// 解析 GetExternalIPAddress 应答的 `<NewExternalIPAddress>`。返回 endpoint 端口 0。
UVPP_API Result<Endpoint> ParseUpnpExternalIpResponse(std::string_view response_xml);
/// 解析 GetSpecificPortMappingEntry / GetGenericPortMappingEntry 应答。
UVPP_API Result<upnp_mapping_entry> ParseUpnpMappingEntryResponse(std::string_view response_xml);

struct upnp_igd_options {
  Endpoint control_endpoint;  ///< HTTP control host:port（来自发现结果）
  /// control URL 路径（来自 gateway_device::control_url），相对 control_endpoint 解析。
  std::string control_url = "/";
  /// 服务类型，同时也是 SOAP namespace：WANIPConnection:2 / :1 / WANPPPConnection:1。
  std::string service_type = "urn:schemas-upnp-org:service:WANIPConnection:2";
  int timeout_ms = 2000;
  std::size_t max_response_bytes = 64 * 1024;
};

/// 极简 UPnP IGD SOAP 客户端：POST 到网关 controlURL，使用 `Tcp`/`TcpStream`，
/// 不依赖 web 模块；不跟随跨主机重定向，响应限制大小并拒绝 DOCTYPE/ENTITY。
class UVPP_API UpnpIgd final : public std::enable_shared_from_this<UpnpIgd> {
 public:
  static Result<std::shared_ptr<UpnpIgd>> Create(Loop* loop, upnp_igd_options options);

  UpnpIgd(const UpnpIgd&) = delete;
  UpnpIgd& operator=(const UpnpIgd&) = delete;
  ~UpnpIgd();

  const upnp_igd_options& options() const noexcept { return options_; }
  Loop* loop() const noexcept { return loop_; }

  Task<Result<Endpoint>> GetExternalIPAddress(CancelToken token = {});
  Task<Result<void>> AddPortMapping(const upnp_port_mapping_request& request,
                                    CancelToken token = {});
  Task<Result<void>> DeletePortMapping(Protocol protocol, std::uint16_t external_port,
                                       std::string remote_host = {}, CancelToken token = {});
  Task<Result<upnp_mapping_entry>> GetSpecificPortMappingEntry(
      Protocol protocol, std::uint16_t external_port, std::string remote_host = {},
      CancelToken token = {});
  Task<Result<upnp_mapping_entry>> GetGenericPortMappingEntry(std::uint32_t index,
                                                              CancelToken token = {});

 private:
  UpnpIgd(Loop* loop, upnp_igd_options options, Url url);
  Task<Result<std::string>> PostSoap(std::string_view action, std::string_view args_xml,
                                     CancelToken token);
  Task<Result<Endpoint>> GetExternalIPAddressInternal(CancelToken token);
  Task<Result<void>> AddPortMappingInternal(const upnp_port_mapping_request& request,
                                            CancelToken token);

  Loop* loop_ = nullptr;
  upnp_igd_options options_;
  Url url_;
};

}  // namespace uvpp::nat
