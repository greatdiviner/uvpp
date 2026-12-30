// uvpp - unified port-mapping manager.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/port_mapper.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>
#include <uvpp/p2p/nat_upnp.h>

#include <algorithm>
#include <chrono>

namespace uvpp::nat {
namespace {

constexpr std::uint32_t kMaxRenewSeconds = 1800;
constexpr std::uint32_t kMinRenewSeconds = 30;

std::uint64_t SecToNs(std::uint64_t seconds) { return seconds * 1000000000ULL; }

std::uint64_t RenewalAt(std::uint64_t now_ns, std::uint32_t granted_seconds,
                        const PortMapperOptions& options) {
  if (granted_seconds == 0) {
    return 0;  // permanent lease: no renewal needed
  }
  const std::uint64_t granted_ns = SecToNs(granted_seconds);
  const std::uint64_t half_ns = granted_ns / 2;
  const std::uint64_t max_ns =
      options.max_renewal_ns != 0 ? options.max_renewal_ns : SecToNs(kMaxRenewSeconds);
  const std::uint64_t min_ns =
      options.min_renewal_ns != 0 ? options.min_renewal_ns : SecToNs(kMinRenewSeconds);
  std::uint64_t delay = std::min(half_ns, max_ns);
  if (delay < min_ns) {
    delay = std::min<std::uint64_t>(min_ns, std::max<std::uint64_t>(half_ns, static_cast<std::uint64_t>(1000000000ULL)));
  }
  if (delay == 0) {
    delay = 1000000000ULL;
  }
  return now_ns + delay;
}

Endpoint ExternalEndpoint(const Endpoint& address, std::uint16_t port) {
  if (!address.valid()) {
    return {};
  }
  std::string host = address.ToString();
  const std::size_t colon = host.rfind(':');
  if (colon != std::string::npos) {
    host.resize(colon);
  }
  if (host.find(':') != std::string::npos && (host.empty() || host.front() != '[')) {
    host = "[" + host + "]";
  }
  return Endpoint::FromString((host + ":" + std::to_string(port)).c_str(), 0);
}

/// `PortMappingFilter`（文本）→ `PcpFilter`（地址），逐条按 RFC 6887 §13.3 校验。
/// 文本解析或前缀长度不合法都 `UV_EINVAL`，不静默改写（IPv4 的 24 不会被当成 120）。
Result<std::vector<PcpFilter>> ConvertPcpFilters(const std::vector<PortMappingFilter>& in) {
  std::vector<PcpFilter> out;
  out.reserve(in.size());
  for (const PortMappingFilter& item : in) {
    PcpFilter filter;
    filter.prefix_length = item.prefix_length;
    filter.remote_port = item.remote_port;
    if (item.prefix_length != 0) {
      if (item.remote_host.empty() || item.remote_host == "0.0.0.0" || item.remote_host == "::") {
        return Error(UV_EINVAL);
      }
      filter.remote = Endpoint::FromString(item.remote_host.c_str(), 0);
      if (!filter.remote.valid()) {
        return Error(UV_EINVAL);
      }
    }
    if (!PcpFilterValid(filter)) {
      return Error(UV_EINVAL);
    }
    out.push_back(filter);
  }
  return out;
}

std::uint64_t ElapsedMs(std::uint64_t started_ns) {
  const std::uint64_t now_ns = clock::uptime_ns().value_or(0);
  return now_ns > started_ns ? (now_ns - started_ns) / 1000000ULL : 0;
}

MappingEvent MakeEvent(MappingEventKind kind, MappingProtocol mapper,
                        const GatewayDevice* device, const PortMappingRequest& request,
                        int error = 0, std::uint64_t started_ns = 0) {
  MappingEvent event;
  event.kind = kind;
  event.mapper = mapper;
  event.transport = request.protocol;
  if (device != nullptr) {
    event.gateway = device->gateway;
  }
  event.internal_port = request.internal_port;
  event.external_port = request.suggested_external_port;
  event.lifetime_seconds = request.lifetime_seconds;
  event.error = error;
  if (started_ns != 0) {
    event.duration_ms = ElapsedMs(started_ns);
  }
  return event;
}

// 针孔客户端：走设备的 IPv6 防火墙命名空间（service_type + ipv6_firewall_control_url），
// 不是给 IPv4 AddPortMapping 用的 control_url。缺 service_type 时退回标准 IGDv2 服务名。
Result<std::shared_ptr<UpnpIgd>> MakePinholeClient(Loop* loop, const GatewayDevice& device,
                                                   const PortMapperOptions& options) {
  UpnpIgdOptions igd_options;
  igd_options.control_endpoint = device.control_endpoint;
  igd_options.control_url =
      device.ipv6_firewall_control_url.empty() ? "/" : device.ipv6_firewall_control_url;
  igd_options.service_type = device.ipv6_firewall_service_type.empty()
                                 ? std::string(kUpnpIpv6FirewallSearchTarget)
                                 : device.ipv6_firewall_service_type;
  igd_options.timeout_ms = options.upnp_timeout_ms;
  return UpnpIgd::Create(loop, igd_options);
}

}  // namespace

std::vector<PortMappingFilter> BuildPcpFilterReplacement(
    const std::vector<PortMappingFilter>& filters) {
  std::vector<PortMappingFilter> out;
  out.reserve(filters.size() + 1);
  PortMappingFilter clear;
  clear.prefix_length = 0;
  clear.remote_port = 0;
  out.push_back(std::move(clear));
  out.insert(out.end(), filters.begin(), filters.end());
  return out;
}


const char* MappingEventName(MappingEventKind kind) noexcept {
  switch (kind) {
    case MappingEventKind::kGatewayDiscovered:
      return "nat.gateway.discovered";
    case MappingEventKind::kGatewayProbeFailed:
      return "nat.gateway.probe_failed";
    case MappingEventKind::kMappingAttempt:
      return "nat.mapping.attempt";
    case MappingEventKind::kMappingAdded:
      return "nat.mapping.added";
    case MappingEventKind::kMappingFailed:
      return "nat.mapping.failed";
    case MappingEventKind::kMappingConflict:
      return "nat.mapping.conflict";
    case MappingEventKind::kMappingRenewed:
      return "nat.mapping.renewed";
    case MappingEventKind::kMappingRenewFailed:
      return "nat.mapping.renew_failed";
    case MappingEventKind::kMappingLost:
      return "nat.mapping.lost";
    case MappingEventKind::kMappingRemoved:
      return "nat.mapping.removed";
    case MappingEventKind::kMappingRemovedFailed:
      return "nat.mapping.removed_failed";
    case MappingEventKind::kFallback:
      return "nat.mapping.fallback";
    case MappingEventKind::kCircuitOpen:
      return "nat.mapping.circuit_open";
    default:
      return "nat.unknown";
  }
}

PortMapper::PortMapper(Loop* loop, PortMapperOptions options, PortMapperBackend backend)
    : loop_(loop),
      options_(std::move(options)),
      backend_(std::move(backend)),
      discovery_cache_() {}

PortMapper::~PortMapper() {
  if (renew_timer_) {
    renew_timer_->Stop();
    renew_timer_.reset();
  }
}

void PortMapper::CancelAutoRenew() {
  if (renew_timer_) {
    renew_timer_->Stop();
  }
}

void PortMapper::EmitEvent(MappingEvent event) const {
  if (!options_.on_mapping_event) {
    return;
  }
  event.uptime_ms = clock::uptime_ns().value_or(0) / 1000000ULL;
  event.network_generation = network_generation_;
  options_.on_mapping_event(event);
}

void PortMapper::ReportConnectResult(bool success) const {
  if (!options_.on_connect_result) {
    return;
  }
  options_.on_connect_result(success, clock::uptime_ns().value_or(0));
}

void PortMapper::EmitLost(int reason, bool expired) {
  ++stats_.lost_events;
  ReportConnectResult(false);
  MappingLostEvent event;
  event.protocol = lease_.protocol;
  event.reason = reason;
  event.expired = expired;
  event.lease = lease_;
  MappingEvent mapped;
  mapped.kind = MappingEventKind::kMappingLost;
  mapped.mapper = lease_.protocol;
  mapped.transport = active_request_.protocol;
  mapped.gateway = active_device_.gateway;
  mapped.internal_port = active_request_.internal_port;
  mapped.external_port = lease_.mapping.external_port;
  mapped.lifetime_seconds = lease_.mapping.lifetime_seconds;
  mapped.lease = lease_;
  mapped.error = reason;
  EmitEvent(mapped);
  if (options_.on_mapping_lost) {
    options_.on_mapping_lost(event);
  }
}

void PortMapper::ScheduleAutoRenew() {
  if (!options_.auto_renew) {
    return;
  }
  if (state_ != MappingState::kActive || lease_.permanent_lease || lease_.renewal_at_ns == 0) {
    return;
  }
  if (!renew_timer_) {
    int error = 0;
    renew_timer_ = Timer::Create(loop_, &error);
    if (!renew_timer_) {
      return;
    }
  }
  const std::uint64_t now_ns = clock::uptime_ns().value_or(0);
  const std::uint64_t due_ns =
      lease_.renewal_at_ns > now_ns ? lease_.renewal_at_ns - now_ns : 0;
  std::int64_t delay_ms = static_cast<std::int64_t>((due_ns + 999999ULL) / 1000000ULL);
  if (delay_ms < 1) {
    delay_ms = 1;
  }
  std::weak_ptr<PortMapper> weak = shared_from_this();
  renew_timer_->Start(std::chrono::milliseconds(delay_ms), [weak]() {
    auto self = weak.lock();
    if (!self) {
      return;
    }
    UVPP_GO(self->loop_, PortMapper::AutoRenewTask(self));
  });
}

Task<void> PortMapper::AutoRenewTask(std::shared_ptr<PortMapper> self) {
  if (!self || self->state_ != MappingState::kActive) {
    co_return;
  }
  const std::uint64_t now_ns = clock::uptime_ns().value_or(0);
  if (self->lease_.expires_at_ns != 0 && now_ns >= self->lease_.expires_at_ns) {
    self->stats_.auto_renew_ticks++;
    const int reason = UV_ETIMEDOUT;
    self->EmitLost(reason, true);
    self->lease_.state = MappingState::kFailed;
    self->lease_.last_error = reason;
    self->state_ = MappingState::kFailed;
    co_return;
  }
  if (self->lease_.renewal_at_ns != 0 && now_ns + 1'000'000ULL < self->lease_.renewal_at_ns) {
    self->ScheduleAutoRenew();
    co_return;
  }
  self->stats_.auto_renew_ticks++;
  (void)co_await self->Renew();
  co_return;
}

Result<std::shared_ptr<PortMapper>> PortMapper::Create(Loop* loop, PortMapperOptions options,
                                                       PortMapperBackend backend) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  if (options.external_port_min == 0) {
    options.external_port_min = 49152;
  }
  if (options.external_port_max < options.external_port_min) {
    options.external_port_max = options.external_port_min;
  }
  if (options.max_port_conflicts < 0) {
    options.max_port_conflicts = 0;
  }
  if (options.upnp_timeout_ms <= 0) {
    options.upnp_timeout_ms = 2000;
  }
  if (options.min_renewal_ns == 0) {
    options.min_renewal_ns = 30ULL * 1000000000ULL;
  }
  if (options.max_renewal_ns < options.min_renewal_ns) {
    options.max_renewal_ns = options.min_renewal_ns;
  }
  return std::shared_ptr<PortMapper>(new PortMapper(loop, std::move(options), std::move(backend)));
}

bool PortMapper::Enabled(MappingProtocol protocol) const noexcept {
  switch (protocol) {
    case MappingProtocol::kPcp:
      return options_.enable_pcp;
    case MappingProtocol::kNatPmp:
      return options_.enable_natpmp;
    case MappingProtocol::kUpnpIgd:
      return options_.enable_upnp;
    default:
      return false;
  }
}

bool PortMapper::CircuitOpen(MappingProtocol protocol, std::uint64_t now_ns) const noexcept {
  const auto it = circuit_.find(protocol);
  return it != circuit_.end() && now_ns < it->second.until_ns;
}

void PortMapper::OpenCircuit(MappingProtocol protocol, int error, std::uint64_t now_ns) noexcept {
  std::uint64_t ttl = options_.circuit_other_ns;
  if (error == UV_ENOTSUP || error == UV_ENOSYS || error == UV_EACCES) {
    ttl = options_.circuit_unsupported_ns;
  } else if (error == UV_ETIMEDOUT) {
    ttl = options_.circuit_timeout_ns;
  }
  circuit_[protocol] = CircuitEntry{now_ns + ttl, error};
  ++stats_.circuit_opens;
  MappingEvent event;
  event.kind = MappingEventKind::kCircuitOpen;
  event.mapper = protocol;
  event.error = error;
  EmitEvent(event);
}

std::vector<MappingProtocol> PortMapper::ProtocolOrder(
    const PortMappingRequest& request) const {
  std::vector<MappingProtocol> order;
  if (request.ipv6_pinhole) {
    // IPv6 针孔在 PortMapper 里只有 UPnP 一条路（IGDv2 WANIPv6FirewallControl）；
    // PCP 的 IPv6 FILTER/pinhole 走主 socket（p2p::Socket），不在这里。
    if (Enabled(MappingProtocol::kUpnpIgd)) {
      order.push_back(MappingProtocol::kUpnpIgd);
    }
    return order;
  }
  if (!request.pcp_filters.empty()) {
    // FILTER 只有 PCP 能表达：带了过滤就只试 PCP，绝不回退到会把过滤悄悄丢掉的
    // NAT-PMP/UPnP（"过滤没生效的映射"比"没有映射"更危险）。
    if (Enabled(MappingProtocol::kPcp)) {
      order.push_back(MappingProtocol::kPcp);
    }
    return order;
  }
  if (request.preferred != MappingProtocol::kUnknown && Enabled(request.preferred)) {
    order.push_back(request.preferred);
  }
  for (MappingProtocol candidate :
       {MappingProtocol::kPcp, MappingProtocol::kNatPmp, MappingProtocol::kUpnpIgd}) {
    if (!Enabled(candidate)) {
      continue;
    }
    if (std::find(order.begin(), order.end(), candidate) == order.end()) {
      order.push_back(candidate);
    }
  }
  return order;
}

const GatewayDevice* PortMapper::FindDevice(const std::vector<GatewayDevice>& devices,
                                             MappingProtocol protocol) const noexcept {
  for (const auto& device : devices) {
    if (!device.usable || device.protocol != protocol) {
      continue;
    }
    if (protocol == MappingProtocol::kUpnpIgd &&
        (!device.control_endpoint.valid() || device.control_url.empty())) {
      continue;
    }
    // A firewall-only device (IGDv2 `WANIPv6FirewallControl`, no WAN connection
    // service) cannot serve AddPortMapping.  Skipping it here keeps the IPv4 MAP
    // path from probing a namespace that would only answer 401 InvalidAction.
    if (protocol == MappingProtocol::kUpnpIgd && device.supports_ipv6_pinhole &&
        device.ipv6_firewall_service_type == device.service_type) {
      continue;
    }
    return &device;
  }
  return nullptr;
}

const GatewayDevice* PortMapper::FindPinholeDevice(
    const std::vector<GatewayDevice>& devices) const noexcept {
  for (const auto& device : devices) {
    if (!device.usable || device.protocol != MappingProtocol::kUpnpIgd) {
      continue;
    }
    if (!device.supports_ipv6_pinhole || !device.control_endpoint.valid()) {
      continue;
    }
    if (device.ipv6_firewall_control_url.empty()) {
      continue;  // 没有 controlURL 就没法发 SOAP（SelectWanIpv6FirewallService 已跳过）
    }
    return &device;
  }
  return nullptr;
}

Task<Result<std::vector<GatewayDevice>>> PortMapper::Discover(CancelToken token) {
  ++stats_.discoveries;
  if (backend_.discover) {
    co_return co_await backend_.discover(options_.discovery, token);
  }
  co_return co_await DiscoverGatewaysCached(loop_, options_.discovery, discovery_cache_, token);
}

Task<Result<Mapping>> PortMapper::MapWire(MappingProtocol protocol,
                                          const MappingRequest& request, CancelToken token) {
  if (!backend_.map) {
    co_return Error(UV_ENOTSUP);
  }
  auto mapped = co_await backend_.map(protocol, request, token);
  if (!mapped) {
    co_return Error(mapped.error());
  }
  Mapping mapping = *mapped;
  mapping.protocol = request.protocol;
  if (mapping.internal_port == 0) {
    mapping.internal_port = request.internal_port;
  }
  if (mapping.active() && !mapping.external_address.valid() &&
      backend_.external_address && protocol == MappingProtocol::kNatPmp) {
    auto address = co_await backend_.external_address(protocol, token);
    if (address) {
      mapping.external_address = *address;
    } else if (address.error() == UV_ECANCELED) {
      co_return Error(UV_ECANCELED);
    }
  }
  co_return mapping;
}

Task<Result<Mapping>> PortMapper::MapUpnp(const GatewayDevice& device,
                                          const PortMappingRequest& request,
                                          CancelToken token, std::uint64_t started_ns) {
  const std::string& client = options_.upnp_internal_client;
  if (client.empty()) {
    co_return Error(UV_EINVAL);
  }
  UpnpIgdOptions igd_options;
  igd_options.control_endpoint = device.control_endpoint;
  igd_options.control_url = device.control_url.empty() ? "/" : device.control_url;
  igd_options.service_type =
      device.service_type.empty()
          ? "urn:schemas-upnp-org:service:WANIPConnection:2"
          : device.service_type;
  igd_options.timeout_ms = options_.upnp_timeout_ms;
  auto igd_result = UpnpIgd::Create(loop_, igd_options);
  if (!igd_result) {
    co_return Error(igd_result.error());
  }
  std::shared_ptr<UpnpIgd> igd = *igd_result;

  UpnpPortMappingRequest upnp;
  upnp.protocol = request.protocol;
  upnp.internal_port = request.internal_port;
  upnp.internal_client = client;
  upnp.description = request.description.empty() ? "uvpp" : request.description;
  upnp.lease_seconds = request.lifetime_seconds;
  upnp.enabled = true;

  std::uint16_t external_port = request.suggested_external_port;
  if (external_port == 0) {
    external_port = request.internal_port;
  }
  if (external_port < options_.external_port_min || external_port > options_.external_port_max) {
    external_port = options_.external_port_min;
  }
  bool permanent = false;
  bool permanent_tried = false;
  int conflicts = 0;
  int last_error = UV_EIO;
  for (;;) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (external_port == 0) {
      co_return Error(UV_ENOSPC);
    }
    upnp.external_port = external_port;
    auto added = co_await igd->AddPortMapping(upnp, token);
    if (added) {
      Mapping mapping;
      mapping.protocol = request.protocol;
      mapping.internal_port = request.internal_port;
      mapping.external_port = external_port;
      mapping.lifetime_seconds = permanent ? 0 : upnp.lease_seconds;
      auto external = co_await igd->GetExternalIPAddress(token);
      if (external) {
        mapping.external_address = *external;
      } else if (external.error() == UV_ECANCELED) {
        co_return Error(UV_ECANCELED);
      }
      co_return mapping;
    }
    last_error = added.error();
    if (last_error == UV_ENOTSUP && !permanent_tried && options_.allow_permanent_lease &&
        upnp.lease_seconds != 0) {
      // 725 OnlyPermanentLeasesSupported: retry same port with lease 0.
      permanent_tried = true;
      permanent = true;
      upnp.lease_seconds = 0;
      continue;
    }
    if (last_error == UV_EADDRINUSE && conflicts < options_.max_port_conflicts) {
      ++conflicts;
      ++stats_.conflict_retries;
      if (external_port >= options_.external_port_max || external_port == 65535) {
        co_return Error(UV_ENOSPC);
      }
      ++external_port;
      MappingEvent conflict = MakeEvent(MappingEventKind::kMappingConflict,
                                         MappingProtocol::kUpnpIgd, &device, request,
                                         last_error, started_ns);
      conflict.external_port = external_port;
      EmitEvent(conflict);
      continue;
    }
    co_return Error(last_error);
  }
}

Task<Result<Mapping>> PortMapper::MapUpnpPinhole(const GatewayDevice& device,
                                                 const PortMappingRequest& request,
                                                 CancelToken token, std::uint64_t started_ns) {
  (void)started_ns;
  const std::string& client = request.internal_client.empty()
                                  ? options_.upnp_ipv6_internal_client
                                  : request.internal_client;
  if (client.empty()) {
    co_return Error(UV_EINVAL);
  }
  auto igd_result = MakePinholeClient(loop_, device, options_);
  if (!igd_result) {
    co_return Error(igd_result.error());
  }
  std::shared_ptr<UpnpIgd> igd = *igd_result;

  // 先问防火墙状态。这一步只是"把话说清楚"：关着 / 禁止入站针孔时直接给
  // UV_EACCES / UV_EPERM（与 AddPinhole 的 702/703 同义），省掉一次必败的
  // AddPinhole；固件没实现 GetFirewallStatus（非取消错误）则不当拦路虎，
  // 继续 AddPinhole，让网关自己的 702/703 走 MapUpnpError 映射。
  auto status = co_await igd->GetFirewallStatus(token);
  if (status) {
    if (!status->firewall_enabled) {
      co_return Error(UV_EACCES);
    }
    if (!status->inbound_pinhole_allowed) {
      co_return Error(UV_EPERM);
    }
  } else if (status.error() == UV_ECANCELED) {
    co_return Error(UV_ECANCELED);
  }

  UpnpPinholeRequest pinhole;
  pinhole.remote_host = request.remote_host;
  pinhole.remote_port = request.remote_port;
  pinhole.internal_client = client;
  pinhole.internal_port = request.internal_port;
  pinhole.protocol = request.protocol;
  pinhole.lease_seconds = request.lifetime_seconds;

  auto added = co_await igd->AddPinhole(pinhole, token);
  if (!added) {
    co_return Error(added.error());
  }
  Mapping mapping;
  mapping.protocol = request.protocol;
  mapping.internal_port = request.internal_port;
  // 针孔没有端口重写：放行的是"到本机 internal_port 的入站"，外部端口就是它。
  mapping.external_port = request.internal_port;
  // AddPinhole 应答只带 NewUniqueID，不带租期；租期按请求值记（到期由 UpdatePinhole 续）。
  mapping.lifetime_seconds = request.lifetime_seconds;
  mapping.pinhole_unique_id = *added;
  co_return mapping;
}

Task<Result<Mapping>> PortMapper::MapWithProtocol(MappingProtocol protocol,
                                                  const GatewayDevice& device,
                                                  const PortMappingRequest& request,
                                                  CancelToken token,
                                                  std::uint64_t started_ns) {
  if (request.ipv6_pinhole) {
    co_return co_await MapUpnpPinhole(device, request, token, started_ns);
  }
  if (protocol == MappingProtocol::kUpnpIgd) {
    co_return co_await MapUpnp(device, request, token, started_ns);
  }
  MappingRequest wire;
  wire.protocol = request.protocol;
  wire.internal_port = request.internal_port;
  wire.suggested_external_port = request.suggested_external_port;
  wire.lifetime_seconds = request.lifetime_seconds;
  wire.description = request.description.empty() ? "uvpp" : request.description;
  if (protocol == MappingProtocol::kPcp && !request.pcp_filters.empty()) {
    auto filters = ConvertPcpFilters(request.pcp_filters);
    if (!filters) {
      co_return Error(filters.error());
    }
    wire.filters = std::move(*filters);
  }

  // NAT-PMP/PCP conflict retry: try subsequent external ports on port-unavailable codes.
  int conflicts = 0;
  for (;;) {
    auto mapped = co_await MapWire(protocol, wire, token);
    if (mapped) {
      co_return *mapped;
    }
    const int error = mapped.error();
    if ((error == UV_EADDRINUSE || error == UV_ENOSPC || error == UV_EADDRNOTAVAIL) &&
        conflicts < options_.max_port_conflicts) {
      ++conflicts;
      ++stats_.conflict_retries;
      std::uint16_t candidate = wire.suggested_external_port;
      if (candidate == 0) {
        candidate = request.internal_port != 0 ? request.internal_port : options_.external_port_min;
      }
      if (candidate < options_.external_port_min || candidate > options_.external_port_max) {
        candidate = options_.external_port_min;
      }
      if (candidate >= options_.external_port_max || candidate == 65535) {
        co_return Error(error);
      }
      wire.suggested_external_port = static_cast<std::uint16_t>(candidate + 1);
      MappingEvent conflict = MakeEvent(MappingEventKind::kMappingConflict, protocol,
                                         &device, request, error, started_ns);
      conflict.external_port = wire.suggested_external_port;
      EmitEvent(conflict);
      continue;
    }
    co_return Error(error);
  }
}

Task<Result<MappingLease>> PortMapper::Map(PortMappingRequest request, CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  if (request.lifetime_seconds == 0) {
    request.lifetime_seconds = 7200;
  }
  if (request.internal_port == 0) {
    co_return Error(UV_EINVAL);
  }
  if (!request.pcp_filters.empty()) {
    // PCP FILTER 闸门：没开 allow_pcp_filter 就一个包都不发；针孔请求只走 UPnP，
    // 表达不了 PCP 过滤，同样拒绝。
    if (!options_.allow_pcp_filter) {
      co_return Error(UV_EACCES);
    }
    if (request.ipv6_pinhole) {
      co_return Error(UV_EINVAL);
    }
    auto filters = ConvertPcpFilters(request.pcp_filters);
    if (!filters) {
      co_return Error(filters.error());
    }
    if (!Enabled(MappingProtocol::kPcp)) {
      // PCP 被配置关闭：过滤没有别的协议能表达，直接 ENOTSUP——不发现、不发包、
      // 也不回退到 NAT-PMP/UPnP（那等于把过滤悄悄丢掉）。
      co_return Error(UV_ENOTSUP);
    }
  }
  if (!request.ipv6_pinhole && request.suggested_external_port == 0 &&
      options_.preserve_internal_port) {
    request.suggested_external_port = request.internal_port;
  }
  const std::uint64_t started_ns = clock::uptime_ns().value_or(0);
  state_ = MappingState::kDiscovering;
  auto discovered = co_await Discover(token);
  if (!discovered) {
    for (MappingProtocol each :
         {MappingProtocol::kPcp, MappingProtocol::kNatPmp, MappingProtocol::kUpnpIgd}) {
      if (!Enabled(each)) {
        continue;
      }
      MappingEvent failed;
      failed.kind = MappingEventKind::kGatewayProbeFailed;
      failed.mapper = each;
      failed.transport = request.protocol;
      failed.gateway = options_.discovery.gateway_override;
      failed.internal_port = request.internal_port;
      failed.error = discovered.error();
      failed.duration_ms = ElapsedMs(started_ns);
      EmitEvent(failed);
    }
    state_ = MappingState::kFailed;
    lease_.state = MappingState::kFailed;
    lease_.last_error = discovered.error();
    stats_.last_error = discovered.error();
    co_return Error(discovered.error());
  }
  devices_ = std::move(*discovered);
  if (backend_.discover) {
    // Injected discovery still goes through the cache's generation/TTL semantics
    // only for real discovery; remember the list for this call.
  }
  for (const GatewayDevice& device : devices_) {
    if (!device.usable) {
      continue;
    }
    MappingEvent found = MakeEvent(MappingEventKind::kGatewayDiscovered, device.protocol,
                                    &device, request, 0, started_ns);
    found.gateway = device.gateway;
    EmitEvent(found);
  }
  for (MappingProtocol each :
       {MappingProtocol::kPcp, MappingProtocol::kNatPmp, MappingProtocol::kUpnpIgd}) {
    if (!Enabled(each)) {
      continue;
    }
    // 针孔请求只看"设备有没有 IPv6 防火墙服务"，不是看有没有 IPv4 WAN 连接服务。
    const bool present = request.ipv6_pinhole
                             ? (each == MappingProtocol::kUpnpIgd &&
                                FindPinholeDevice(devices_) != nullptr)
                             : FindDevice(devices_, each) != nullptr;
    if (present) {
      continue;
    }
    MappingEvent failed;
    failed.kind = MappingEventKind::kGatewayProbeFailed;
    failed.mapper = each;
    failed.transport = request.protocol;
    failed.gateway = options_.discovery.gateway_override;
    failed.internal_port = request.internal_port;
    failed.error = UV_ENOENT;
    failed.duration_ms = ElapsedMs(started_ns);
    EmitEvent(failed);
  }
  std::vector<MappingProtocol> order = ProtocolOrder(request);
  int last_error = UV_ENOTSUP;
  const std::uint64_t now0 = clock::uptime_ns().value_or(0);
  for (MappingProtocol protocol : order) {
    if (CircuitOpen(protocol, now0)) {
      const auto it = circuit_.find(protocol);
      last_error = it != circuit_.end() ? it->second.error : UV_ENOTSUP;
      continue;
    }
    const GatewayDevice* device =
        request.ipv6_pinhole ? FindPinholeDevice(devices_) : FindDevice(devices_, protocol);
    if (device == nullptr) {
      continue;  // protocol not discovered; keep the last meaningful error
    }
    state_ = MappingState::kMapping;
    ++stats_.attempts;
    MappingEvent attempt = MakeEvent(MappingEventKind::kMappingAttempt, protocol, device,
                                      request, 0, started_ns);
    attempt.gateway = device->gateway;
    EmitEvent(attempt);
    auto mapped = co_await MapWithProtocol(protocol, *device, request, token, started_ns);
    if (!mapped) {
      last_error = mapped.error();
      stats_.last_error = last_error;
      MappingEvent failed = MakeEvent(MappingEventKind::kMappingFailed, protocol, device,
                                       request, last_error, started_ns);
      failed.gateway = device->gateway;
      EmitEvent(failed);
      if (last_error != UV_ECANCELED) {
        ++stats_.map_failures;
        OpenCircuit(protocol, last_error, clock::uptime_ns().value_or(0));
      }
      if (last_error == UV_ECANCELED) {
        state_ = MappingState::kFailed;
        lease_.state = MappingState::kFailed;
        lease_.last_error = last_error;
        co_return Error(last_error);
      }
      continue;
    }
    const std::uint64_t granted_ns = clock::uptime_ns().value_or(0);
    MappingLease lease;
    lease.protocol = protocol;
    lease.state = MappingState::kActive;
    lease.mapping = *mapped;
    lease.requested_lifetime_seconds = request.lifetime_seconds;
    lease.permanent_lease = (*mapped).lifetime_seconds == 0;
    lease.granted_at_ns = granted_ns;
    if (lease.permanent_lease) {
      lease.expires_at_ns = 0;
      lease.renewal_at_ns = 0;
    } else {
      lease.expires_at_ns = granted_ns + SecToNs((*mapped).lifetime_seconds);
      lease.renewal_at_ns = RenewalAt(granted_ns, (*mapped).lifetime_seconds, options_);
    }
    lease.attempt_count = static_cast<std::uint32_t>(stats_.attempts);
    lease.pinhole = request.ipv6_pinhole;
    lease.pinhole_unique_id = (*mapped).pinhole_unique_id;
    if ((*mapped).external_address.valid() && (*mapped).external_port != 0) {
      lease.external_endpoint = ExternalEndpoint((*mapped).external_address, (*mapped).external_port);
    } else if ((*mapped).external_address.valid()) {
      lease.external_endpoint = (*mapped).external_address;
    }
    lease_ = lease;
    active_request_ = request;
    if (!request.ipv6_pinhole && (*mapped).external_port != 0) {
      active_request_.suggested_external_port = (*mapped).external_port;
    }
    active_device_ = *device;
    state_ = MappingState::kActive;
    ++stats_.map_success;
    stats_.last_error = 0;
    if (!backend_.discover) {
      discovery_cache_.RecordSuccess(protocol);
    }
    MappingEvent added = MakeEvent(MappingEventKind::kMappingAdded, protocol, device,
                                    request, 0, started_ns);
    added.gateway = device->gateway;
    added.internal_port = lease_.mapping.internal_port != 0 ? lease_.mapping.internal_port
                                                             : request.internal_port;
    added.external_port = lease_.mapping.external_port;
    added.lifetime_seconds = lease_.mapping.lifetime_seconds;
    added.lease = lease_;
    EmitEvent(added);
    ReportConnectResult(true);
    ScheduleAutoRenew();
    if (options_.on_mapping_updated) {
      options_.on_mapping_updated(lease_);
    }
    co_return lease_;
  }
  state_ = MappingState::kFailed;
  lease_.state = MappingState::kFailed;
  lease_.last_error = last_error;
  stats_.last_error = last_error;
  MappingEvent failed = MakeEvent(MappingEventKind::kMappingFailed,
                                   MappingProtocol::kUnknown, nullptr, request, last_error,
                                   started_ns);
  EmitEvent(failed);
  ReportConnectResult(false);
  co_return Error(last_error);
}

Task<Result<MappingLease>> PortMapper::RenewPinhole(const PortMappingRequest& request,
                                                     CancelToken token,
                                                     std::uint64_t started_ns) {
  int error = 0;
  auto igd_result = MakePinholeClient(loop_, active_device_, options_);
  if (!igd_result) {
    error = igd_result.error();
  } else {
    const std::uint32_t lease_seconds = request.lifetime_seconds;
    auto updated =
        co_await (*igd_result)->UpdatePinhole(lease_.pinhole_unique_id, lease_seconds, token);
    if (updated) {
      const std::uint64_t now_ns = clock::uptime_ns().value_or(0);
      lease_.mapping.lifetime_seconds = lease_seconds;
      lease_.requested_lifetime_seconds = lease_seconds;
      lease_.permanent_lease = lease_seconds == 0;
      lease_.granted_at_ns = now_ns;
      if (lease_.permanent_lease) {
        lease_.expires_at_ns = 0;
        lease_.renewal_at_ns = 0;
      } else {
        lease_.expires_at_ns = now_ns + SecToNs(lease_seconds);
        lease_.renewal_at_ns = RenewalAt(now_ns, lease_seconds, options_);
      }
      lease_.state = MappingState::kActive;
      lease_.last_error = 0;
      lease_.attempt_count += 1;
      state_ = MappingState::kActive;
      ++stats_.renew_success;
      stats_.last_error = 0;
      MappingEvent renewed_event = MakeEvent(MappingEventKind::kMappingRenewed,
                                              lease_.protocol, &active_device_, request, 0,
                                              started_ns);
      renewed_event.gateway = active_device_.gateway;
      renewed_event.internal_port = lease_.mapping.internal_port;
      renewed_event.external_port = lease_.mapping.external_port;
      renewed_event.lifetime_seconds = lease_.mapping.lifetime_seconds;
      renewed_event.lease = lease_;
      EmitEvent(renewed_event);
      ReportConnectResult(true);
      ScheduleAutoRenew();
      if (options_.on_mapping_updated) {
        options_.on_mapping_updated(lease_);
      }
      co_return lease_;
    }
    error = updated.error();
  }
  ++stats_.renew_failures;
  stats_.last_error = error;
  lease_.last_error = error;
  MappingEvent renew_failed = MakeEvent(MappingEventKind::kMappingRenewFailed,
                                         lease_.protocol, &active_device_, request, error,
                                         started_ns);
  renew_failed.gateway = active_device_.gateway;
  renew_failed.external_port = lease_.mapping.external_port;
  renew_failed.lifetime_seconds = lease_.mapping.lifetime_seconds;
  EmitEvent(renew_failed);
  if (error == UV_ECANCELED) {
    lease_.state = MappingState::kFailed;
    state_ = MappingState::kFailed;
    co_return Error(error);
  }
  // 704 NoSuchEntry（UV_ENOENT）：针孔已被网关回收/重启清空。与普通续期失败同路——
  // 通知丢失 → 熔断 → 回退 Map() 重新 AddPinhole（新 UniqueID）。
  EmitLost(error, false);
  const MappingProtocol failed = lease_.protocol;
  // 704（UV_ENOENT）是"这一条针孔没了"，不是映射器坏了：不熔断。否则 UPnP 是针孔
  // 唯一的协议，一熔断下面回退的 Map() 根本走不到 AddPinhole，等于永远救不回来。
  if (error != UV_ENOENT) {
    OpenCircuit(failed, error, clock::uptime_ns().value_or(0));
  }
  ++stats_.fallbacks;
  MappingEvent fallback = MakeEvent(MappingEventKind::kFallback, failed, &active_device_,
                                     request, error, started_ns);
  EmitEvent(fallback);
  PortMappingRequest retry = active_request_;
  retry.preferred = MappingProtocol::kUnknown;
  co_return co_await Map(std::move(retry), token);
}

Task<Result<MappingLease>> PortMapper::Renew(CancelToken token) {
  if (lease_.state != MappingState::kActive || lease_.protocol == MappingProtocol::kUnknown) {
    co_return Error(UV_EINVAL);
  }
  if (lease_.permanent_lease) {
    co_return lease_;
  }
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  const std::uint64_t started_ns = clock::uptime_ns().value_or(0);
  ++stats_.renewals;
  state_ = MappingState::kRenewing;
  lease_.state = MappingState::kRenewing;
  PortMappingRequest request = active_request_;
  request.lifetime_seconds =
      lease_.requested_lifetime_seconds != 0 ? lease_.requested_lifetime_seconds : request.lifetime_seconds;
  request.suggested_external_port = lease_.mapping.external_port;
  if (lease_.pinhole) {
    co_return co_await RenewPinhole(request, token, started_ns);
  }
  auto renewed = co_await MapWithProtocol(lease_.protocol, active_device_, request, token,
                                          started_ns);
  if (renewed) {
    const std::uint64_t now_ns = clock::uptime_ns().value_or(0);
    lease_.mapping = *renewed;
    lease_.requested_lifetime_seconds = request.lifetime_seconds;
    lease_.permanent_lease = (*renewed).lifetime_seconds == 0;
    lease_.granted_at_ns = now_ns;
    if (lease_.permanent_lease) {
      lease_.expires_at_ns = 0;
      lease_.renewal_at_ns = 0;
    } else {
      lease_.expires_at_ns = now_ns + SecToNs((*renewed).lifetime_seconds);
      lease_.renewal_at_ns = RenewalAt(now_ns, (*renewed).lifetime_seconds, options_);
    }
    if ((*renewed).external_address.valid() && (*renewed).external_port != 0) {
      lease_.external_endpoint = ExternalEndpoint((*renewed).external_address, (*renewed).external_port);
    } else if ((*renewed).external_address.valid()) {
      lease_.external_endpoint = (*renewed).external_address;
    }
    lease_.state = MappingState::kActive;
    lease_.last_error = 0;
    lease_.attempt_count += 1;
    state_ = MappingState::kActive;
    ++stats_.renew_success;
    stats_.last_error = 0;
    if (!backend_.discover) {
      discovery_cache_.RecordSuccess(lease_.protocol);
    }
    MappingEvent renewed_event = MakeEvent(MappingEventKind::kMappingRenewed,
                                            lease_.protocol, &active_device_, request, 0,
                                            started_ns);
    renewed_event.gateway = active_device_.gateway;
    renewed_event.internal_port = lease_.mapping.internal_port;
    renewed_event.external_port = lease_.mapping.external_port;
    renewed_event.lifetime_seconds = lease_.mapping.lifetime_seconds;
    renewed_event.lease = lease_;
    EmitEvent(renewed_event);
    ReportConnectResult(true);
    ScheduleAutoRenew();
    if (options_.on_mapping_updated) {
      options_.on_mapping_updated(lease_);
    }
    co_return lease_;
  }
  const int error = renewed.error();
  ++stats_.renew_failures;
  stats_.last_error = error;
  lease_.last_error = error;
  MappingEvent renew_failed = MakeEvent(MappingEventKind::kMappingRenewFailed,
                                         lease_.protocol, &active_device_, request, error,
                                         started_ns);
  renew_failed.gateway = active_device_.gateway;
  renew_failed.external_port = lease_.mapping.external_port;
  renew_failed.lifetime_seconds = lease_.mapping.lifetime_seconds;
  EmitEvent(renew_failed);
  if (error == UV_ECANCELED) {
    lease_.state = MappingState::kFailed;
    state_ = MappingState::kFailed;
    co_return Error(error);
  }
  EmitLost(error, false);
  const MappingProtocol failed = lease_.protocol;
  OpenCircuit(failed, error, clock::uptime_ns().value_or(0));
  ++stats_.fallbacks;
  MappingEvent fallback = MakeEvent(MappingEventKind::kFallback, failed, &active_device_,
                                     request, error, started_ns);
  EmitEvent(fallback);
  // Fallback: re-run Map with the original request (preferred reset so other
  // protocols still on the wire can be chosen if this one is now broken).
  PortMappingRequest retry = active_request_;
  retry.preferred = MappingProtocol::kUnknown;
  co_return co_await Map(std::move(retry), token);
}

Task<Result<void>> PortMapper::Release(CancelToken token) {
  const std::uint64_t started_ns = clock::uptime_ns().value_or(0);
  CancelAutoRenew();
  if (lease_.state == MappingState::kIdle || lease_.state == MappingState::kClosed) {
    co_return Result<void>{};
  }
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  auto result = co_await ReleaseCurrent(token);
  lease_.state = MappingState::kClosed;
  state_ = MappingState::kClosed;
  if (!result) {
    lease_.last_error = result.error();
    ++stats_.delete_failures;
    stats_.last_error = result.error();
    MappingEvent failed = MakeEvent(MappingEventKind::kMappingRemovedFailed,
                                     lease_.protocol, &active_device_, active_request_,
                                     result.error(), started_ns);
    failed.gateway = active_device_.gateway;
    failed.external_port = lease_.mapping.external_port;
    EmitEvent(failed);
    co_return Error(result.error());
  }
  ++stats_.deletes;
  MappingEvent removed = MakeEvent(MappingEventKind::kMappingRemoved, lease_.protocol,
                                    &active_device_, active_request_, 0, started_ns);
  removed.gateway = active_device_.gateway;
  removed.external_port = lease_.mapping.external_port;
  EmitEvent(removed);
  co_return Result<void>{};
}

Task<Result<MappingLease>> PortMapper::ReplacePcpFilters(
    std::vector<PortMappingFilter> filters, CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  if (lease_.state != MappingState::kActive || lease_.protocol == MappingProtocol::kUnknown) {
    co_return Error(UV_ENOENT);
  }
  if (lease_.protocol != MappingProtocol::kPcp || lease_.pinhole) {
    co_return Error(UV_ENOTSUP);
  }
  if (!options_.allow_pcp_filter) {
    co_return Error(UV_EACCES);
  }
  // 先校验新过滤（含前缀/地址），任何非法都 UV_EINVAL 且一个包都不发。
  auto converted = ConvertPcpFilters(filters);
  if (!converted) {
    co_return Error(converted.error());
  }
  PortMappingRequest next = active_request_;
  next.preferred = MappingProtocol::kPcp;
  next.ipv6_pinhole = false;
  next.pcp_filters = BuildPcpFilterReplacement(filters);
  if (lease_.mapping.external_port != 0) {
    next.suggested_external_port = lease_.mapping.external_port;
  }
  if (lease_.requested_lifetime_seconds != 0) {
    next.lifetime_seconds = lease_.requested_lifetime_seconds;
  }
  // 同 internal_port + 同 external_port 的 PCP MAP 是"更新现有映射"，网关按新 FILTER
  // 列表替换过滤；走 Map() 复用熔断/事件/自动续期表，且带过滤时协议顺序只剩 PCP。
  co_return co_await Map(std::move(next), token);
}

Task<Result<void>> PortMapper::ReleaseCurrent(CancelToken token) {
  const MappingProtocol protocol = lease_.protocol;
  const uint16_t external_port = lease_.mapping.external_port;
  if (lease_.pinhole) {
    auto igd = MakePinholeClient(loop_, active_device_, options_);
    if (!igd) {
      co_return Error(igd.error());
    }
    co_return co_await (*igd)->DeletePinhole(lease_.pinhole_unique_id, token);
  }
  if (protocol == MappingProtocol::kUpnpIgd) {
    UpnpIgdOptions igd_options;
    igd_options.control_endpoint = active_device_.control_endpoint;
    igd_options.control_url = active_device_.control_url.empty() ? "/" : active_device_.control_url;
    igd_options.service_type =
        active_device_.service_type.empty()
            ? "urn:schemas-upnp-org:service:WANIPConnection:2"
            : active_device_.service_type;
    igd_options.timeout_ms = options_.upnp_timeout_ms;
    auto igd = UpnpIgd::Create(loop_, igd_options);
    if (!igd) {
      co_return Error(igd.error());
    }
    co_return co_await (*igd)->DeletePortMapping(active_request_.protocol, external_port, {}, token);
  }
  MappingRequest wire;
  wire.protocol = active_request_.protocol;
  wire.internal_port = active_request_.internal_port;
  wire.suggested_external_port = external_port;
  wire.lifetime_seconds = 0;
  wire.description = active_request_.description;
  if (!backend_.map) {
    co_return Error(UV_ENOTSUP);
  }
  auto deleted = co_await backend_.map(protocol, wire, token);
  if (!deleted) {
    co_return Error(deleted.error());
  }
  co_return Result<void>{};
}

void PortMapper::InvalidateOnNetworkChange(std::uint64_t now_ns) {
  if (now_ns == 0) {
    now_ns = clock::uptime_ns().value_or(0);
  }
  CancelAutoRenew();
  ++network_generation_;
  discovery_cache_.InvalidateOnNetworkChange(now_ns);
  circuit_.clear();
  devices_.clear();
  if (lease_.state == MappingState::kActive || lease_.state == MappingState::kRenewing) {
    EmitLost(UV_ENETUNREACH, false);
    lease_.state = MappingState::kIdle;
  }
  state_ = MappingState::kIdle;
}

}  // namespace uvpp::nat
