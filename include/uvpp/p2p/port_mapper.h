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
struct port_mapping_request {
  mapping_protocol preferred = mapping_protocol::kUnknown;  ///< kUnknown = 自动
  Protocol protocol = Protocol::kUdp;
  std::uint16_t internal_port = 0;            ///< 0 = 由下层填充（Socket 会填主端口）
  std::uint16_t suggested_external_port = 0;  ///< 0 = 网关分配/内部端口保持
  std::uint32_t lifetime_seconds = 7200;
  std::string description;
};

enum class mapping_state : std::uint8_t {
  kIdle = 0,
  kDiscovering,
  kMapping,
  kActive,
  kRenewing,
  kFailed,
  kClosed,
};

struct mapping_lease {
  mapping_protocol protocol = mapping_protocol::kUnknown;
  mapping_state state = mapping_state::kIdle;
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
};

/// 租约丢失事件：续期失败、租约到期或网络变化导致当前映射失效。
struct mapping_lost_event {
  mapping_protocol protocol = mapping_protocol::kUnknown;
  int reason = 0;                 ///< libuv 负错误码（如 UV_ETIMEDOUT/UV_ENETUNREACH）
  bool expired = false;           ///< true 表示本地到期而非网关续期拒绝
  mapping_lease lease;            ///< 丢失前的租约快照
};

struct port_mapper_stats {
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

struct port_mapper_options {
  bool enable_pcp = true;
  bool enable_natpmp = true;
  bool enable_upnp = true;
  gateway_discovery_options discovery;

  /// UPnP 端口冲突重试范围（默认 49152–65535）与次数上限。
  std::uint16_t external_port_min = 49152;
  std::uint16_t external_port_max = 65535;
  int max_port_conflicts = 8;

  /// UPnP AddPortMapping 的 NewInternalClient（局域网 IPv4）；为空时 UPnP 会失败。
  std::string upnp_internal_client;
  int upnp_timeout_ms = 2000;

  /// 725 OnlyPermanentLeasesSupported 时是否降级 lease=0 重试。
  bool allow_permanent_lease = true;

  /// 端口保持：请求未指定外部端口时优先请求 internal_port（对称 NAT 可预测候选）。
  bool preserve_internal_port = true;

  /// 后台自动续期（默认开启）：按 lease.renewal_at_ns 起一次性定时器；续期成功后
  /// 重新排程，失败触发 on_mapping_lost 并走回退。关闭后由调用方手动 Renew()。
  bool auto_renew = true;
  /// 续期时刻夹取参数（ns）；默认 30 s .. 1800 s，测试可缩短。
  std::uint64_t min_renewal_ns = 30ULL * 1000000000ULL;
  std::uint64_t max_renewal_ns = 1800ULL * 1000000000ULL;

  /// 映射成功/续期成功后的更新通知（供上层刷新候选）；仅捕捉无状态 lambda/函数。
  std::function<void(const mapping_lease&)> on_mapping_updated;
  /// 租约丢失通知（续期失败/到期/网络变化）。
  std::function<void(const mapping_lost_event&)> on_mapping_lost;

  /// 熔断时长：不支持/拒绝走长熔断，超时走短熔断，其余中等。
  std::uint64_t circuit_unsupported_ns = 30ULL * 60ULL * 1000000000ULL;
  std::uint64_t circuit_timeout_ns = 30ULL * 1000000000ULL;
  std::uint64_t circuit_other_ns = 60ULL * 1000000000ULL;
};

/// 主 socket 线协议回调（NAT-PMP/PCP 必须从数据 socket 发出；UPnP 由
/// PortMapper 自己通过 HTTP SOAP 控制面完成）。
struct port_mapper_backend {
  /// 发现设备；为空时使用 DiscoverGatewaysCached(loop, options.discovery, cache)。
  std::function<Task<Result<std::vector<gateway_device>>>(
      const gateway_discovery_options&, CancelToken)>
      discover;
  /// 在主 socket 上发 MAP 请求；lifetime_seconds == 0 表示删除映射。
  std::function<Task<Result<Mapping>>(mapping_protocol, const MappingRequest&, CancelToken)> map;
  /// 补查外部地址（NAT-PMP MAP 应答不带地址）。
  std::function<Task<Result<Endpoint>>(mapping_protocol, CancelToken)> external_address;
};

/// 统一端口映射状态机：Discovering → Mapping → Active → Renewing → Active；
/// 失败协议进入熔断表并按 PCP > NAT-PMP > UPnP 顺序回退；网络变化清空缓存/熔断。
class UVPP_API PortMapper final : public std::enable_shared_from_this<PortMapper> {
 public:
  static Result<std::shared_ptr<PortMapper>> Create(Loop* loop,
                                                    port_mapper_options options = {},
                                                    port_mapper_backend backend = {});

  PortMapper(const PortMapper&) = delete;
  PortMapper& operator=(const PortMapper&) = delete;
  ~PortMapper();

  const port_mapper_options& options() const noexcept { return options_; }
  const port_mapper_stats& stats() const noexcept { return stats_; }
  mapping_state state() const noexcept { return state_; }
  mapping_lease lease() const noexcept { return lease_; }

  /// 完成一次映射（发现/熔断过滤/按序尝试/UPnP 718 换端口、725 降级）。
  /// 成功后 lease_ 为 Active 且 external_endpoint 尽量填好。
  Task<Result<mapping_lease>> Map(port_mapping_request request, CancelToken token = {});

  /// 续期当前租期（按原协议/原外部端口）。失败时标记旧协议失败并回退到 Map()。
  Task<Result<mapping_lease>> Renew(CancelToken token = {});

  /// 删除当前映射（失败尽力而为，lease_ 进入 Closed）。
  Task<Result<void>> Release(CancelToken token = {});

  /// 网络变化：清空发现缓存、熔断表与活动租约（不自动发删除，由调用方 Release）。
  void InvalidateOnNetworkChange(std::uint64_t now_ns = 0);

 private:
  struct CircuitEntry {
    std::uint64_t until_ns = 0;
    std::int32_t error = 0;
  };

  PortMapper(Loop* loop, port_mapper_options options, port_mapper_backend backend);

  bool Enabled(mapping_protocol protocol) const noexcept;
  bool CircuitOpen(mapping_protocol protocol, std::uint64_t now_ns) const noexcept;
  void OpenCircuit(mapping_protocol protocol, int error, std::uint64_t now_ns) noexcept;
  std::vector<mapping_protocol> ProtocolOrder(const port_mapping_request& request) const;
  const gateway_device* FindDevice(const std::vector<gateway_device>& devices,
                                   mapping_protocol protocol) const noexcept;

  Task<Result<std::vector<gateway_device>>> Discover(CancelToken token);
  Task<Result<Mapping>> MapWire(mapping_protocol protocol, const MappingRequest& request,
                                 CancelToken token);
  Task<Result<Mapping>> MapUpnp(const gateway_device& device,
                                const port_mapping_request& request, CancelToken token);
  Task<Result<Mapping>> MapWithProtocol(mapping_protocol protocol, const gateway_device& device,
                                        const port_mapping_request& request, CancelToken token);
  Task<Result<void>> ReleaseCurrent(CancelToken token);
  void ScheduleAutoRenew();
  void CancelAutoRenew();
  void EmitLost(int reason, bool expired);
  static Task<void> AutoRenewTask(std::shared_ptr<PortMapper> self);

  Loop* loop_ = nullptr;
  port_mapper_options options_;
  port_mapper_backend backend_;
  GatewayDiscoveryCache discovery_cache_;
  std::vector<gateway_device> devices_;
  std::map<mapping_protocol, CircuitEntry> circuit_;
  mapping_state state_ = mapping_state::kIdle;
  mapping_lease lease_;
  port_mapping_request active_request_;
  gateway_device active_device_;
  port_mapper_stats stats_;
  std::shared_ptr<Timer> renew_timer_;
};

}  // namespace uvpp::nat
