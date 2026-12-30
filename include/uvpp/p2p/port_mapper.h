// uvpp - unified port-mapping manager: protocol selection, retry, fallback,
// renewal and circuit breaking across PCP / NAT-PMP / UPnP IGD.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/core/timer.h>
#include <uvpp/p2p/nat.h>
#include <uvpp/p2p/nat_gateway.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace uvpp::nat {

/// 上层给 PortMapper 的映射请求（PLAN-PORT-MAPPING §4）。
/// PCP FILTER 的文本形态（`port_mapper_request::pcp_filters` 的元素）。
/// 只对 PCP 有效：远端对端前缀 + 端口白名单，语义与 `PcpFilter` 一一对应
/// （RFC 6887 §13.3）。`remote_host` 为空且 `prefix_length == 0` 表示"清空已有过滤器"。
struct PortMappingFilter {
  /// 远端公网地址文本（IPv4 `203.0.113.7` 或 IPv6 `2001:db8::1`）。`prefix_length == 0`
  /// 时忽略（留空即可）。
  std::string remote_host;
  /// 线上前缀长度：IPv6 0..128；IPv4 要写 `96 + 前缀位数`（96..128）。`0` = 清空。
  std::uint8_t prefix_length = 128;
  /// 远端源端口；0 = 任意端口。
  std::uint16_t remote_port = 0;
};

using port_mapping_filter [[deprecated("use PortMappingFilter")]] = PortMappingFilter;

/// 构造"原子替换过滤"的 `pcp_filters`：前面加一条清空项（`prefix_length == 0`），
/// 后面跟 `filters` 原样。RFC 6887 §13.3 的 FILTER 语义是按序叠加成并集，所以只发新
/// 过滤不会删掉旧过滤；要"换成这组"必须 `{清空, 新...}`。`filters` 为空时结果只有
/// 一条清空项 —— 语义就是"清掉全部过滤、回到不过滤的映射"。
UVPP_API std::vector<PortMappingFilter> BuildPcpFilterReplacement(
    const std::vector<PortMappingFilter>& filters);

struct PortMappingRequest {
  MappingProtocol preferred = MappingProtocol::kUnknown;  ///< kUnknown = 自动
  Protocol protocol = Protocol::kUdp;
  std::uint16_t internal_port = 0;            ///< 0 = 由下层填充（Socket 会填主端口）
  std::uint16_t suggested_external_port = 0;  ///< 0 = 网关分配/内部端口保持
  std::uint32_t lifetime_seconds = 7200;
  std::string description;

  // --- IPv6 防火墙针孔（IGDv2 WANIPv6FirewallControl，v5.36.0） --------------
  //
  // 针孔是端口映射在 IPv6 上的对等物，但语义不同：它不是"外部端口转给内网某台
  // 机器"，而是**放行入站**——本机本来就有全球单播地址，防火墙只是把某个
  // (来源地址, 来源端口 → 本机端口) 的入站流量放进来。因此：
  //   * 没有"外部端口"可协商，`suggested_external_port` 被忽略（外部端口 == 内部端口）；
  //   * 网关不返回外部地址，`MappingLease::external_endpoint` 保持为空——
  //     对端要拨的是本机自己的全球 IPv6 地址 + `internal_port`；
  //   * 只走 UPnP（`GatewayDevice::ipv6_firewall_control_url`），PCP 的 IPv6
  //     pinhole 走主 socket（`p2p::Socket`），不经过 PortMapper。
  bool ipv6_pinhole = false;
  std::string remote_host;        ///< 对端 IPv6 地址；空 = 通配（多数固件以 708 拒绝）
  std::uint16_t remote_port = 0;  ///< 0 = 通配
  /// 内网客户端 IPv6（必填）；空时取 `PortMapperOptions::upnp_ipv6_internal_client`。
  std::string internal_client;

  // --- PCP FILTER（RFC 6887 §13.3，v5.45.0） ---------------------------------
  //
  // 只放行来自这些远端前缀/端口的入站包。它只能由 PCP 表达：请求带了 `pcp_filters`
  // 后，协议顺序里只剩 PCP（不会悄悄回退到 NAT-PMP/UPnP 把过滤丢掉）；PCP 不可用
  // 或 `allow_pcp_filter` 没开就 `UV_ENOTSUP`/`UV_EACCES`，一个包都不发。
  // 续期沿用同一组过滤；`Release()` 的删除 MAP 不带 FILTER（RFC 禁止）。
  std::vector<PortMappingFilter> pcp_filters;
};

using port_mapping_request [[deprecated("use PortMappingRequest")]] = PortMappingRequest;

enum class MappingState : std::uint8_t {
  kIdle = 0,
  kDiscovering,
  kMapping,
  kActive,
  kRenewing,
  kFailed,
  kClosed,
};

using mapping_state [[deprecated("use MappingState")]] = MappingState;

struct MappingLease {
  MappingProtocol protocol = MappingProtocol::kUnknown;
  MappingState state = MappingState::kIdle;
  Mapping mapping;
  Endpoint external_endpoint;  ///< 可注入候选的外部地址:端口
  std::uint64_t granted_at_ns = 0;    ///< clock::uptime_ns()
  std::uint64_t expires_at_ns = 0;    ///< 0 = 永久租期（网关返回 lease 0）
  std::uint64_t renewal_at_ns = 0;    ///< 0 = 无需续期
  std::uint32_t requested_lifetime_seconds = 0;
  std::int32_t last_error = 0;
  std::uint32_t attempt_count = 0;
  bool from_cache = false;
  bool permanent_lease = false;       ///< UPnP 725 降级为永久租期
  /// true = 这份租约是 IPv6 防火墙针孔（`mapping.protocol` 仍是 `kUpnpIgd`）。
  bool pinhole = false;
  /// 网关分配的针孔 UniqueID（续期走 `UpdatePinhole`、释放走 `DeletePinhole`）。
  std::uint16_t pinhole_unique_id = 0;
};

using mapping_lease [[deprecated("use MappingLease")]] = MappingLease;

/// 租约丢失事件：续期失败、租约到期或网络变化导致当前映射失效。
struct MappingLostEvent {
  MappingProtocol protocol = MappingProtocol::kUnknown;
  int reason = 0;                 ///< libuv 负错误码（如 UV_ETIMEDOUT/UV_ENETUNREACH）
  bool expired = false;           ///< true 表示本地到期而非网关续期拒绝
  MappingLease lease;            ///< 丢失前的租约快照
};

using mapping_lost_event [[deprecated("use MappingLostEvent")]] = MappingLostEvent;

/// 结构化诊断事件类型；事件仅通过 `on_mapping_event` 回调交付，p2p 层不依赖 log 模块。
enum class MappingEventKind : std::uint8_t {
  kUnknown = 0,
  kGatewayDiscovered,
  kGatewayProbeFailed,
  kMappingAttempt,
  kMappingAdded,
  kMappingFailed,
  kMappingConflict,
  kMappingRenewed,
  kMappingRenewFailed,
  kMappingLost,
  kMappingRemoved,
  kMappingRemovedFailed,
  kFallback,
  kCircuitOpen,
};

using mapping_event_kind [[deprecated("use MappingEventKind")]] = MappingEventKind;

/// 稳定事件名（对应日志事件 `nat.gateway.*` / `nat.mapping.*`）。
UVPP_API const char* MappingEventName(MappingEventKind kind) noexcept;

/// 单条结构化端口映射诊断事件；字段按阶段填充，未涉及的保持 0/空。
struct MappingEvent {
  MappingEventKind kind = MappingEventKind::kUnknown;
  MappingProtocol mapper = MappingProtocol::kUnknown;  ///< 实际协议（PCP/NAT-PMP/UPnP）
  Protocol transport = Protocol::kUdp;                   ///< 请求的传输类型 UDP/TCP
  Endpoint gateway;                                      ///< 对应网关地址
  std::uint16_t internal_port = 0;
  std::uint16_t external_port = 0;
  std::uint32_t lifetime_seconds = 0;
  MappingLease lease;                                   ///< added/renewed/lost 时的租约快照
  int error = 0;                                         ///< libuv 负错误码
  std::uint64_t uptime_ms = 0;                           ///< clock::uptime_ns()/1e6
  std::uint64_t duration_ms = 0;                         ///< 所属 Map/Renew/Release 已耗时
  std::uint64_t network_generation = 0;                  ///< 网络变化代数（InvalidateOnNetworkChange 递增）
};

using mapping_event [[deprecated("use MappingEvent")]] = MappingEvent;

struct PortMapperStats {
  std::uint64_t discoveries = 0;
  std::uint64_t attempts = 0;
  std::uint64_t map_success = 0;
  std::uint64_t map_failures = 0;
  std::uint64_t renewals = 0;
  std::uint64_t renew_success = 0;
  std::uint64_t renew_failures = 0;
  std::uint64_t fallbacks = 0;
  std::uint64_t deletes = 0;
  std::uint64_t delete_failures = 0;
  std::uint64_t conflict_retries = 0;
  std::uint64_t circuit_opens = 0;
  std::uint64_t auto_renew_ticks = 0;
  std::uint64_t lost_events = 0;
  std::int32_t last_error = 0;
};

using port_mapper_stats [[deprecated("use PortMapperStats")]] = PortMapperStats;

struct PortMapperOptions {
  bool enable_pcp = true;
  bool enable_natpmp = true;
  bool enable_upnp = true;
  GatewayDiscoveryOptions discovery;

  /// UPnP 端口冲突重试范围（默认 49152–65535）与次数上限。
  std::uint16_t external_port_min = 49152;
  std::uint16_t external_port_max = 65535;
  int max_port_conflicts = 8;

  /// UPnP AddPortMapping 的 NewInternalClient（局域网 IPv4）；为空时 UPnP 会失败。
  std::string upnp_internal_client;
  /// IPv6 针孔的默认 NewInternalClient（内网 IPv6）；`PortMappingRequest::internal_client`
  /// 为空时用它。为空且请求也没给 → 针孔请求直接 `UV_EINVAL`，不发包。
  std::string upnp_ipv6_internal_client;
  int upnp_timeout_ms = 2000;

  /// `Socket::LocalIpv6()` 的探测目标（只用来借路由表挑源地址，**不发包**）：
  /// 默认 `2001:4860:4860::8888` + 53（Google DNS 的 IPv6 地址）。需要走内网/运营商自己的
  /// 出口判断时换成可达的 IPv6 目标；给空串则跳过 1 号探测点。
  Endpoint ipv6_probe_target;

  /// 725 OnlyPermanentLeasesSupported 时是否降级 lease=0 重试。
  bool allow_permanent_lease = true;

  /// 端口保持：请求未指定外部端口时优先请求 internal_port（对称 NAT 可预测候选）。
  bool preserve_internal_port = true;

  /// PCP FILTER 闸门（默认关闭）：`PortMappingRequest::pcp_filters` 非空时必须为
  /// true，否则 `Map()` 直接 `UV_EACCES`，不发现、不发包。
  bool allow_pcp_filter = false;

  /// 后台自动续期（默认开启）：按 lease.renewal_at_ns 起一次性定时器；续期成功后
  /// 重新排程，失败触发 on_mapping_lost 并走回退。关闭后由调用方手动 Renew()。
  bool auto_renew = true;
  /// 续期时刻夹取参数（ns）；默认 30 s .. 1800 s，测试可缩短。
  std::uint64_t min_renewal_ns = 30ULL * 1000000000ULL;
  std::uint64_t max_renewal_ns = 1800ULL * 1000000000ULL;

  /// 映射成功/续期成功后的更新通知（供上层刷新候选）；仅捕捉无状态 lambda/函数。
  std::function<void(const MappingLease&)> on_mapping_updated;
  /// 租约丢失通知（续期失败/到期/网络变化）。
  std::function<void(const MappingLostEvent&)> on_mapping_lost;
  /// 结构化诊断事件回调（可选；用于对接日志/指标/探针示例）。在 loop 线程同步调用。
  std::function<void(const MappingEvent&)> on_mapping_event;

  /// 与 NAT 重测计数联动（可选）：映射成功/续期成功回调 `(true, now_ns)`，映射最终
  /// 失败与租约丢失回调 `(false, now_ns)`。p2p 层不引入 `nat_discovery.h`（它已经
  /// 包含本头，反向包含会成环），调用方用 `NatProfileCache::connect_result_sink()`
  /// 直接桥接即可：`options.on_connect_result = cache.connect_result_sink();`
  std::function<void(bool success, std::uint64_t now_ns)> on_connect_result;

  /// 熔断时长：不支持/拒绝走长熔断，超时走短熔断，其余中等。
  std::uint64_t circuit_unsupported_ns = 30ULL * 60ULL * 1000000000ULL;
  std::uint64_t circuit_timeout_ns = 30ULL * 1000000000ULL;
  std::uint64_t circuit_other_ns = 60ULL * 1000000000ULL;
};

using port_mapper_options [[deprecated("use PortMapperOptions")]] = PortMapperOptions;

/// 主 socket 线协议回调（NAT-PMP/PCP 必须从数据 socket 发出；UPnP 由
/// PortMapper 自己通过 HTTP SOAP 控制面完成）。
struct PortMapperBackend {
  /// 发现设备；为空时使用 DiscoverGatewaysCached(loop, options.discovery, cache)。
  std::function<Task<Result<std::vector<GatewayDevice>>>(
      const GatewayDiscoveryOptions&, CancelToken)>
      discover;
  /// 在主 socket 上发 MAP 请求；lifetime_seconds == 0 表示删除映射。
  std::function<Task<Result<Mapping>>(MappingProtocol, const MappingRequest&, CancelToken)> map;
  /// 补查外部地址（NAT-PMP MAP 应答不带地址）。
  std::function<Task<Result<Endpoint>>(MappingProtocol, CancelToken)> external_address;
};

using port_mapper_backend [[deprecated("use PortMapperBackend")]] = PortMapperBackend;

/// 统一端口映射状态机：Discovering → Mapping → Active → Renewing → Active；
/// 失败协议进入熔断表并按 PCP > NAT-PMP > UPnP 顺序回退；网络变化清空缓存/熔断。
class UVPP_API PortMapper final : public std::enable_shared_from_this<PortMapper> {
 public:
  static Result<std::shared_ptr<PortMapper>> Create(Loop* loop,
                                                    PortMapperOptions options = {},
                                                    PortMapperBackend backend = {});

  PortMapper(const PortMapper&) = delete;
  PortMapper& operator=(const PortMapper&) = delete;
  ~PortMapper();

  const PortMapperOptions& options() const noexcept { return options_; }
  const PortMapperStats& stats() const noexcept { return stats_; }
  MappingState state() const noexcept { return state_; }
  MappingLease lease() const noexcept { return lease_; }

  /// 完成一次映射（发现/熔断过滤/按序尝试/UPnP 718 换端口、725 降级）。
  /// 成功后 lease_ 为 Active 且 external_endpoint 尽量填好。
  Task<Result<MappingLease>> Map(PortMappingRequest request, CancelToken token = {});

  /// 续期当前租期（按原协议/原外部端口）。失败时标记旧协议失败并回退到 Map()。
  Task<Result<MappingLease>> Renew(CancelToken token = {});

  /// 把当前活动租约的 PCP FILTER 整组换掉（RFC 6887 §13.3）：发一条同内部端口、同
  /// 外部端口的 PCP MAP，`pcp_filters = BuildPcpFilterReplacement(filters)`（先清空再
  /// 叠加新过滤），租期沿用当前请求值。`filters` 为空 = 清掉全部过滤。
  ///   * 没有活动租约 → `UV_ENOENT`；活动租约不是 PCP（NAT-PMP/UPnP/针孔）→ `UV_ENOTSUP`；
  ///   * `allow_pcp_filter == false` → `UV_EACCES`；过滤文本/前缀非法 → `UV_EINVAL`；
  ///   * 上述拒绝都发生在任何发现/发包之前；成功返回新租约并更新过滤，`Renew()` 沿用新过滤。
  Task<Result<MappingLease>> ReplacePcpFilters(std::vector<PortMappingFilter> filters,
                                                CancelToken token = {});

  /// 删除当前映射（失败尽力而为，lease_ 进入 Closed）。
  Task<Result<void>> Release(CancelToken token = {});

  /// 网络变化：清空发现缓存、熔断表与活动租约（不自动发删除，由调用方 Release）。
  void InvalidateOnNetworkChange(std::uint64_t now_ns = 0);

 private:
  struct CircuitEntry {
    std::uint64_t until_ns = 0;
    std::int32_t error = 0;
  };

  PortMapper(Loop* loop, PortMapperOptions options, PortMapperBackend backend);

  bool Enabled(MappingProtocol protocol) const noexcept;
  bool CircuitOpen(MappingProtocol protocol, std::uint64_t now_ns) const noexcept;
  void OpenCircuit(MappingProtocol protocol, int error, std::uint64_t now_ns) noexcept;
  std::vector<MappingProtocol> ProtocolOrder(const PortMappingRequest& request) const;
  const GatewayDevice* FindDevice(const std::vector<GatewayDevice>& devices,
                                   MappingProtocol protocol) const noexcept;
  /// 选一台支持 IGDv2 IPv6 防火墙控制的设备（`supports_ipv6_pinhole` +
  /// `ipv6_firewall_control_url` 非空）；没有则 `nullptr`。
  const GatewayDevice* FindPinholeDevice(
      const std::vector<GatewayDevice>& devices) const noexcept;

  Task<Result<std::vector<GatewayDevice>>> Discover(CancelToken token);
  Task<Result<Mapping>> MapWire(MappingProtocol protocol, const MappingRequest& request,
                                 CancelToken token);
  Task<Result<Mapping>> MapUpnp(const GatewayDevice& device,
                                const PortMappingRequest& request, CancelToken token,
                                std::uint64_t started_ns);
  /// IPv6 防火墙针孔：GetFirewallStatus（仅作诊断，失败不拦）→ AddPinhole →
  /// `Mapping::pinhole_unique_id` = NewUniqueID。
  Task<Result<Mapping>> MapUpnpPinhole(const GatewayDevice& device,
                                       const PortMappingRequest& request, CancelToken token,
                                       std::uint64_t started_ns);
  /// 针孔续期：UpdatePinhole(unique_id, lease)；704 → 针孔已被网关清掉 → 与
  /// 普通续期失败同一条路径（EmitLost → 熔断 → 回退 `Map()` 重新 AddPinhole）。
  Task<Result<MappingLease>> RenewPinhole(const PortMappingRequest& request, CancelToken token,
                                           std::uint64_t started_ns);
  Task<Result<Mapping>> MapWithProtocol(MappingProtocol protocol, const GatewayDevice& device,
                                        const PortMappingRequest& request, CancelToken token,
                                        std::uint64_t started_ns);
  Task<Result<void>> ReleaseCurrent(CancelToken token);
  void ScheduleAutoRenew();
  void CancelAutoRenew();
  void EmitLost(int reason, bool expired);
  void ReportConnectResult(bool success) const;
  void EmitEvent(MappingEvent event) const;
  static Task<void> AutoRenewTask(std::shared_ptr<PortMapper> self);

  Loop* loop_ = nullptr;
  PortMapperOptions options_;
  PortMapperBackend backend_;
  GatewayDiscoveryCache discovery_cache_;
  std::vector<GatewayDevice> devices_;
  std::map<MappingProtocol, CircuitEntry> circuit_;
  MappingState state_ = MappingState::kIdle;
  MappingLease lease_;
  PortMappingRequest active_request_;
  GatewayDevice active_device_;
  PortMapperStats stats_;
  std::uint64_t network_generation_ = 0;
  std::shared_ptr<Timer> renew_timer_;
};

}  // namespace uvpp::nat
