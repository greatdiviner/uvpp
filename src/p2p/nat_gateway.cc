// uvpp - port-mapping gateway discovery across NAT-PMP, PCP and UPnP IGD.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/nat_gateway.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/stream.h>
#include <uvpp/p2p/nat.h>
#include <uvpp/p2p/nat_upnp.h>
#include <uvpp/platform/random.h>
#include <uvpp/platform/url.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/transport/udp.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cstring>

namespace uvpp::nat {
namespace {

constexpr int kProbeBudgetMs = 400;
constexpr std::size_t kMaxDescriptionBytes = 64 * 1024;

struct Datagram {
  Endpoint from;
  std::string payload;
};

std::string Lower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char ch : text) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

std::string HostFromEndpoint(const Endpoint& endpoint) {
  if (!endpoint.valid()) {
    return {};
  }
  const std::string text = endpoint.ToString();
  if (text.empty()) {
    return {};
  }
  if (text[0] == '[') {
    const std::size_t close = text.find(']');
    return close == std::string::npos ? text : text.substr(0, close + 1);
  }
  const std::size_t colon = text.rfind(':');
  return colon == std::string::npos ? text : text.substr(0, colon);
}

Endpoint EndpointFromUrl(const Url& url) {
  const std::string authority = url.host + ":" + std::to_string(url.EffectivePort());
  return Endpoint::FromString(authority.c_str(), 0);
}

/// Strip CR/LF and surrounding spaces from a header line value.
std::string TrimHeader(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' || text[begin] == '\n')) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin &&
         (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
          text[end - 1] == '\n')) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

Result<std::size_t> ParseContentLength(std::string_view value) {
  std::size_t out = 0;
  const auto* first = value.data();
  const auto* last = value.data() + value.size();
  const auto parsed = std::from_chars(first, last, out);
  if (parsed.ec != std::errc() || parsed.ptr != last) {
    return Error(UV_EPROTO);
  }
  return out;
}

Task<Result<std::string>> HttpGetSmall(Loop* loop, const Url& url, std::size_t max_bytes,
                                       CancelToken token) {
  if (url.scheme != "http") {
    co_return Error(UV_ENOTSUP);
  }
  int rc = 0;
  auto tcp = Tcp::Create(loop, &rc);
  if (!tcp) {
    co_return Error(rc);
  }
  const Endpoint remote = EndpointFromUrl(url);
  if (!remote.valid()) {
    co_return Error(UV_EINVAL);
  }
  auto done = std::make_shared<Channel<int>>(1);
  std::weak_ptr<Channel<int>> weak_done = done;
  rc = tcp->Connect(remote, [weak_done](int status) {
    if (auto channel = weak_done.lock()) {
      (void)channel->TrySend(status);
    }
  });
  if (rc < 0) {
    co_return Error(rc);
  }
  Result<int> status = co_await done->Recv(token);
  if (!status) {
    co_return Error(status.error());
  }
  if (*status != 0) {
    co_return Error(*status != 0 ? *status : UV_ECONNREFUSED);
  }
  auto stream = TcpStream::Create(tcp);
  std::string request;
  request.reserve(256);
  request += "GET ";
  request += url.Target();
  request += " HTTP/1.1\r\nHost: ";
  request += url.Authority();
  request += "\r\nConnection: close\r\nUser-Agent: uvpp-nat/1.0\r\n\r\n";
  auto written = co_await stream->Write(request, token);
  if (!written) {
    co_return Error(written.error());
  }
  auto header = co_await stream->ReadUntil("\r\n\r\n", 16 * 1024, token);
  if (!header) {
    co_return Error(header.error());
  }
  const std::size_t line_end = (*header).find('\n');
  if (line_end == std::string::npos) {
    co_return Error(UV_EPROTO);
  }
  const std::string status_line = TrimHeader(std::string_view(*header).substr(0, line_end));
  const std::size_t first_space = status_line.find(' ');
  if (first_space == std::string::npos || status_line.compare(0, 5, "HTTP/") != 0) {
    co_return Error(UV_EPROTO);
  }
  int status_code = 0;
  {
    const std::string_view rest = std::string_view(status_line).substr(first_space + 1);
    if (rest.size() < 3 || std::isdigit(static_cast<unsigned char>(rest[0])) == 0 ||
        std::isdigit(static_cast<unsigned char>(rest[1])) == 0 ||
        std::isdigit(static_cast<unsigned char>(rest[2])) == 0) {
      co_return Error(UV_EPROTO);
    }
    status_code = (rest[0] - '0') * 100 + (rest[1] - '0') * 10 + (rest[2] - '0');
  }
  if (status_code != 200) {
    co_return Error(UV_EPROTO);
  }
  std::size_t content_length = 0;
  bool have_length = false;
  bool chunked = false;
  std::size_t pos = line_end + 1;
  while (pos < (*header).size()) {
    const std::size_t next = (*header).find('\n', pos);
    if (next == std::string::npos) {
      break;
    }
    const std::string line = TrimHeader(std::string_view(*header).substr(pos, next - pos));
    pos = next + 1;
    if (line.empty()) {
      break;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string key = Lower(TrimHeader(std::string_view(line).substr(0, colon)));
    const std::string value = TrimHeader(std::string_view(line).substr(colon + 1));
    if (key == "content-length") {
      auto parsed = ParseContentLength(value);
      if (!parsed) {
        co_return Error(parsed.error());
      }
      content_length = *parsed;
      have_length = true;
    } else if (key == "transfer-encoding" && Lower(value).find("chunked") != std::string::npos) {
      chunked = true;
    }
  }
  if (chunked) {
    co_return Error(UV_ENOTSUP);
  }
  if (have_length) {
    if (content_length > max_bytes) {
      co_return Error(UV_EMSGSIZE);
    }
    if (content_length == 0) {
      co_return std::string();
    }
    auto body = co_await stream->ReadExactly(content_length, token);
    if (!body) {
      co_return Error(body.error());
    }
    co_return std::move(*body);
  }
  std::string body;
  for (;;) {
    auto chunk = co_await stream->ReadAtMost(8192, token);
    if (!chunk) {
      if (chunk.error() == UV_EOF) {
        break;
      }
      co_return Error(chunk.error());
    }
    if (body.size() + chunk->size() > max_bytes) {
      co_return Error(UV_EMSGSIZE);
    }
    body.append(*chunk);
  }
  co_return body;
}

Task<gateway_device> ProbeNatPmp(Loop* loop, const Endpoint& gateway, CancelToken token) {
  gateway_device device;
  if (!gateway.valid()) {
    co_return device;
  }
  Deadline deadline(loop, std::chrono::milliseconds(kProbeBudgetMs), token);
  int rc = 0;
  auto socket = Udp::Create(loop, &rc);
  if (!socket) {
    co_return device;
  }
  rc = socket->Bind(Endpoint::AnyIpv4(0));
  if (rc < 0) {
    co_return device;
  }
  auto inbox = std::make_shared<Channel<Datagram>>(8);
  std::weak_ptr<Channel<Datagram>> weak_inbox = inbox;
  rc = socket->RecvStart([weak_inbox](int status, const Endpoint& from, std::string_view data) {
    if (status < 0) {
      return;
    }
    if (auto channel = weak_inbox.lock()) {
      (void)channel->TrySend(Datagram{from, std::string(data)});
    }
  });
  if (rc < 0) {
    co_return device;
  }
  if (socket->TrySend(gateway, PmpEncodeAddressQuery()) < 0) {
    co_return device;
  }
  for (;;) {
    auto datagram = co_await inbox->Recv(deadline.Token());
    if (!datagram) {
      co_return device;
    }
    if ((*datagram).from != gateway) {
      continue;
    }
    if (!IsPmpReply((*datagram).payload, 0)) {
      continue;
    }
    auto external = DecodePmpAddressReply((*datagram).payload);
    if (!external) {
      if (external.error() == UV_ENOTSUP) {
        co_return device;
      }
      continue;
    }
    device.priority = 10;
    device.gateway = gateway;
    device.control_endpoint = gateway;
    device.model_name = "NAT-PMP gateway";
    device.service_type = "nat-pmp";
    device.supports_udp = true;
    device.supports_tcp = true;
    device.supports_ipv4 = gateway.family() == AF_INET;
    device.supports_ipv6 = gateway.family() == AF_INET6;
    device.protocol = mapping_protocol::kNatPmp;
    device.usable = true;
    device.discovered_at_ns = clock::uptime_ns().value_or(0);
    co_return device;
  }
}

Task<gateway_device> ProbePcp(Loop* loop, const Endpoint& gateway, CancelToken token) {
  gateway_device device;
  if (!gateway.valid()) {
    co_return device;
  }
  Deadline deadline(loop, std::chrono::milliseconds(kProbeBudgetMs), token);
  int rc = 0;
  auto socket = Udp::Create(loop, &rc);
  if (!socket) {
    co_return device;
  }
  rc = socket->Bind(Endpoint::AnyIpv4(0));
  if (rc < 0) {
    co_return device;
  }
  auto inbox = std::make_shared<Channel<Datagram>>(8);
  std::weak_ptr<Channel<Datagram>> weak_inbox = inbox;
  rc = socket->RecvStart([weak_inbox](int status, const Endpoint& from, std::string_view data) {
    if (status < 0) {
      return;
    }
    if (auto channel = weak_inbox.lock()) {
      (void)channel->TrySend(Datagram{from, std::string(data)});
    }
  });
  if (rc < 0) {
    co_return device;
  }
  // PCP ANNOUNCE request: version 2, R=0 opcode=0, reserved, lifetime=0,
  // client IP = all zeros (the server echoes our mapped address back).
  std::string request(24, '\0');
  request[0] = static_cast<char>(2);
  if (socket->TrySend(gateway, request) < 0) {
    co_return device;
  }
  for (;;) {
    auto datagram = co_await inbox->Recv(deadline.Token());
    if (!datagram) {
      co_return device;
    }
    if ((*datagram).from != gateway) {
      continue;
    }
    const std::string& reply = (*datagram).payload;
    if (reply.size() < 24) {
      continue;
    }
    const auto flags = static_cast<unsigned char>(reply[1]);
    if (static_cast<unsigned char>(reply[0]) != 2 || (flags & 0x80) == 0 ||
        (flags & 0x7F) != 0) {
      continue;
    }
    const auto result_hi = static_cast<unsigned char>(reply[2]);
    const auto result_lo = static_cast<unsigned char>(reply[3]);
    if (result_hi != 0 || result_lo != 0) {
      co_return device;
    }
    bool echoed = false;
    for (std::size_t i = 8; i < 24; ++i) {
      if (reply[i] != 0) {
        echoed = true;
        break;
      }
    }
    if (!echoed) {
      continue;
    }
    device.priority = 20;
    device.gateway = gateway;
    device.control_endpoint = gateway;
    device.model_name = "PCP gateway";
    device.service_type = "pcp";
    device.supports_udp = true;
    device.supports_tcp = true;
    device.supports_ipv4 = gateway.family() == AF_INET;
    device.supports_ipv6 = gateway.family() == AF_INET6;
    device.protocol = mapping_protocol::kPcp;
    device.usable = true;
    device.discovered_at_ns = clock::uptime_ns().value_or(0);
    co_return device;
  }
}

Task<std::vector<gateway_device>> ProbeUpnp(Loop* loop, const gateway_discovery_options& options,
                                            CancelToken token) {
  std::vector<gateway_device> out;
  if (!options.ssdp_target.valid()) {
    co_return out;
  }
  Deadline deadline(loop, std::chrono::milliseconds(kProbeBudgetMs), token);
  int rc = 0;
  auto socket = Udp::Create(loop, &rc);
  if (!socket) {
    co_return out;
  }
  const Endpoint bind_addr = options.ssdp_bind.valid() ? options.ssdp_bind
                                                       : Endpoint::AnyIpv4(0);
  rc = socket->Bind(bind_addr);
  if (rc < 0) {
    co_return out;
  }
  auto inbox = std::make_shared<Channel<Datagram>>(16);
  std::weak_ptr<Channel<Datagram>> weak_inbox = inbox;
  rc = socket->RecvStart([weak_inbox](int status, const Endpoint& from, std::string_view data) {
    if (status < 0) {
      return;
    }
    if (auto channel = weak_inbox.lock()) {
      (void)channel->TrySend(Datagram{from, std::string(data)});
    }
  });
  if (rc < 0) {
    co_return out;
  }
  const std::string search = SsdpBuildMSearch();
  if (socket->TrySend(options.ssdp_target, search) < 0) {
    co_return out;
  }
  for (;;) {
    auto datagram = co_await inbox->Recv(deadline.Token());
    if (!datagram) {
      co_return out;
    }
    auto parsed = ParseSsdpResponse((*datagram).payload);
    if (!parsed || !(*parsed).valid) {
      continue;
    }
    auto location = Url::Parse((*parsed).location);
    if (!location || (*location).scheme != "http") {
      continue;
    }
    const std::string responder_host = Lower(HostFromEndpoint((*datagram).from));
    if (responder_host.empty() || Lower((*location).host) != responder_host) {
      continue;  // LOCATION must be on the same host that answered SSDP
    }
    const Endpoint http_endpoint = EndpointFromUrl(*location);
    if (!http_endpoint.valid()) {
      continue;
    }
    gateway_device device;
    device.priority = 100;
    device.gateway = http_endpoint;
    device.control_endpoint = http_endpoint;
    device.service_type = (*parsed).st;
    device.model_name = "UPnP IGD";
    device.supports_udp = true;
    device.supports_tcp = true;
    device.supports_ipv4 = http_endpoint.family() == AF_INET;
    device.supports_ipv6 = http_endpoint.family() == AF_INET6;
    device.protocol = mapping_protocol::kUpnpIgd;
    device.discovered_at_ns = clock::uptime_ns().value_or(0);
    if (!options.fetch_upnp_description) {
      device.usable = true;
      out.push_back(std::move(device));
      co_return out;
    }
    auto body = co_await HttpGetSmall(loop, *location, kMaxDescriptionBytes, deadline.Token());
    if (!body) {
      continue;
    }
    auto description = ParseUpnpDescription(*body);
    if (!description) {
      continue;
    }
    const upnp_service* service = SelectWanConnectionService(*description);
    if (service == nullptr) {
      continue;
    }
    auto control = ResolveUpnpControlUrl((*parsed).location, service->control_url);
    if (!control) {
      continue;
    }
    const Endpoint control_endpoint = EndpointFromUrl(*control);
    if (!control_endpoint.valid()) {
      continue;
    }
    device.service_type = service->service_type;
    device.control_endpoint = control_endpoint;
    device.control_url = (*control).Target();
    const std::string model = !(*description).model_name.empty()
                                  ? (*description).model_name
                                  : (*description).friendly_name;
    if (!model.empty()) {
      device.model_name = model;
    }
    device.usable = true;
    out.push_back(std::move(device));
    if (out.size() >= options.max_gateways) {
      co_return out;
    }
    // One answer is enough for gateway discovery; waiting for the full M-SEARCH
    // window on a healthy LAN would only delay the caller.
    co_return out;
  }
}


Task<void> RunNatPmpProbe(Loop* loop, Endpoint gateway, CancelToken token,
                          gateway_device* out) {
  *out = co_await ProbeNatPmp(loop, gateway, token);
}

Task<void> RunPcpProbe(Loop* loop, Endpoint gateway, CancelToken token, gateway_device* out) {
  *out = co_await ProbePcp(loop, gateway, token);
}

Task<void> RunUpnpProbe(Loop* loop, gateway_discovery_options options, CancelToken token,
                        std::vector<gateway_device>* out) {
  *out = co_await ProbeUpnp(loop, options, token);
}

}  // namespace

const char* MappingProtocolName(mapping_protocol protocol) noexcept {
  switch (protocol) {
    case mapping_protocol::kNatPmp:
      return "nat_pmp";
    case mapping_protocol::kPcp:
      return "pcp";
    case mapping_protocol::kUpnpIgd:
      return "upnp_igd";
    case mapping_protocol::kUnknown:
    default:
      return "unknown";
  }
}

Task<Result<std::vector<gateway_device>>> DiscoverGateways(Loop* loop,
                                                           gateway_discovery_options options,
                                                           CancelToken token) {
  if (loop == nullptr) {
    co_return Error(UV_EINVAL);
  }
  if (options.timeout_ms <= 0) {
    co_return Error(UV_EINVAL);
  }
  if (!options.enable_nat_pmp && !options.enable_pcp && !options.enable_upnp) {
    co_return std::vector<gateway_device>{};
  }
  Deadline total(loop, std::chrono::milliseconds(options.timeout_ms), token);
  std::vector<Endpoint> gateway_candidates;
  Endpoint gateway;
  if (options.gateway_override.valid()) {
    gateway = options.gateway_override;
  } else if (auto found = FindDefaultGatewayIpv4(); found) {
    gateway = (*found).gateway;
  }
  if (gateway.valid()) {
    gateway_candidates.push_back(gateway);
  }
  std::vector<gateway_device> pmp_devices;
  std::vector<gateway_device> pcp_devices;
  std::vector<gateway_device> upnp_devices;
  pmp_devices.reserve(gateway_candidates.size());
  pcp_devices.reserve(gateway_candidates.size());
  if (options.enable_nat_pmp) {
    pmp_devices.resize(gateway_candidates.size());
  }
  if (options.enable_pcp) {
    pcp_devices.resize(gateway_candidates.size());
  }

  TaskGroup group(loop);
  if (options.enable_nat_pmp && gateway.valid()) {
    group.Spawn(RunNatPmpProbe(loop, gateway, total.Token(), &pmp_devices[0]));
  }
  if (options.enable_pcp && gateway.valid()) {
    group.Spawn(RunPcpProbe(loop, gateway, total.Token(), &pcp_devices[0]));
  }
  if (options.enable_upnp) {
    group.Spawn(RunUpnpProbe(loop, options, total.Token(), &upnp_devices));
  }
  (void)co_await group;

  std::vector<gateway_device> results;
  for (const auto& device : pmp_devices) {
    if (device.usable) {
      results.push_back(device);
    }
  }
  for (const auto& device : pcp_devices) {
    if (device.usable) {
      results.push_back(device);
    }
  }
  for (const auto& device : upnp_devices) {
    if (device.usable) {
      results.push_back(device);
    }
  }
  std::sort(results.begin(), results.end(), [](const gateway_device& a, const gateway_device& b) {
    if (a.usable != b.usable) {
      return a.usable > b.usable;
    }
    if (a.priority != b.priority) {
      return a.priority < b.priority;
    }
    return a.gateway.ToString() < b.gateway.ToString();
  });
  if (results.size() > options.max_gateways) {
    results.resize(options.max_gateways);
  }
  co_return results;
}

GatewayDiscoveryCache::GatewayDiscoveryCache(gateway_cache_options options)
    : options_(options) {
  failure_ns_.fill(0);
}

std::size_t GatewayDiscoveryCache::FailureSlot(mapping_protocol protocol) noexcept {
  switch (protocol) {
    case mapping_protocol::kNatPmp:
      return 0;
    case mapping_protocol::kPcp:
      return 1;
    case mapping_protocol::kUpnpIgd:
      return 2;
    case mapping_protocol::kUnknown:
    default:
      return 3;
  }
}

bool GatewayDiscoveryCache::Lookup(std::uint64_t now_ns,
                                   std::vector<gateway_device>* out) const {
  if (!positive_valid_ || devices_.empty()) {
    return false;
  }
  if (now_ns < stored_at_ns_ || now_ns - stored_at_ns_ >= options_.positive_ttl_ns) {
    return false;
  }
  if (out != nullptr) {
    *out = devices_;
  }
  return true;
}

bool GatewayDiscoveryCache::HasRecentFailure(mapping_protocol protocol,
                                            std::uint64_t now_ns) const {
  if (options_.negative_ttl_ns == 0) {
    return false;
  }
  const std::uint64_t failed_at = failure_ns_[FailureSlot(protocol)];
  if (failed_at == 0 || now_ns < failed_at) {
    return false;
  }
  return now_ns - failed_at < options_.negative_ttl_ns;
}

void GatewayDiscoveryCache::Store(std::vector<gateway_device> devices,
                                  std::uint64_t now_ns) {
  devices_ = std::move(devices);
  stored_at_ns_ = now_ns;
  positive_valid_ = !devices_.empty();
}

void GatewayDiscoveryCache::RecordSuccess(mapping_protocol protocol) noexcept {
  failure_ns_[FailureSlot(protocol)] = 0;
}

void GatewayDiscoveryCache::RecordFailure(mapping_protocol protocol,
                                          std::uint64_t now_ns) noexcept {
  failure_ns_[FailureSlot(protocol)] = now_ns == 0 ? 1 : now_ns;
}

void GatewayDiscoveryCache::InvalidateOnNetworkChange(std::uint64_t now_ns) noexcept {
  devices_.clear();
  stored_at_ns_ = 0;
  positive_valid_ = false;
  failure_ns_.fill(0);
  network_generation_++;
  last_invalidation_ns_ = now_ns;
}

void GatewayDiscoveryCache::Clear() noexcept {
  devices_.clear();
  stored_at_ns_ = 0;
  positive_valid_ = false;
  failure_ns_.fill(0);
}

Task<Result<std::vector<gateway_device>>> DiscoverGatewaysCached(
    Loop* loop, gateway_discovery_options options, GatewayDiscoveryCache& cache,
    CancelToken token) {
  const std::uint64_t now_ns = clock::uptime_ns().value_or(0);
  std::vector<gateway_device> cached;
  if (cache.Lookup(now_ns, &cached)) {
    co_return cached;
  }
  const bool want_pmp = options.enable_nat_pmp;
  const bool want_pcp = options.enable_pcp;
  const bool want_upnp = options.enable_upnp;
  if (options.enable_nat_pmp && cache.HasRecentFailure(mapping_protocol::kNatPmp, now_ns)) {
    options.enable_nat_pmp = false;
  }
  if (options.enable_pcp && cache.HasRecentFailure(mapping_protocol::kPcp, now_ns)) {
    options.enable_pcp = false;
  }
  if (options.enable_upnp && cache.HasRecentFailure(mapping_protocol::kUpnpIgd, now_ns)) {
    options.enable_upnp = false;
  }
  if (!options.enable_nat_pmp && !options.enable_pcp && !options.enable_upnp) {
    co_return std::vector<gateway_device>{};
  }
  auto result = co_await DiscoverGateways(loop, options, token);
  if (!result) {
    co_return Error(result.error());
  }
  bool found_pmp = false;
  bool found_pcp = false;
  bool found_upnp = false;
  for (const auto& device : *result) {
    found_pmp = found_pmp || device.protocol == mapping_protocol::kNatPmp;
    found_pcp = found_pcp || device.protocol == mapping_protocol::kPcp;
    found_upnp = found_upnp || device.protocol == mapping_protocol::kUpnpIgd;
  }
  const std::uint64_t updated_ns = clock::uptime_ns().value_or(now_ns);
  if (want_pmp) {
    if (found_pmp) {
      cache.RecordSuccess(mapping_protocol::kNatPmp);
    } else {
      cache.RecordFailure(mapping_protocol::kNatPmp, updated_ns);
    }
  }
  if (want_pcp) {
    if (found_pcp) {
      cache.RecordSuccess(mapping_protocol::kPcp);
    } else {
      cache.RecordFailure(mapping_protocol::kPcp, updated_ns);
    }
  }
  if (want_upnp) {
    if (found_upnp) {
      cache.RecordSuccess(mapping_protocol::kUpnpIgd);
    } else {
      cache.RecordFailure(mapping_protocol::kUpnpIgd, updated_ns);
    }
  }
  if (!result->empty()) {
    cache.Store(*result, updated_ns);
  }
  co_return *result;
}

}  // namespace uvpp::nat
