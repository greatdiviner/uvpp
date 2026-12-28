// v5.45.0: PortMapper 接通 PCP FILTER（`port_mapping_request::pcp_filters`）。
//
// 覆盖：
//   1. 编码载具：`PcpEncodeMap()` 见到 `request.filters` 走带 FILTER 的 84 字节 MAP；
//      lifetime 0 / 非法 FILTER 返回空串，空 filters 仍是 60 字节普通 MAP；
//   2. 闸门（全部在 Discover 之前，0 个包、0 次 map 回调）：默认 `allow_pcp_filter=false`
//      → `UV_EACCES`；坏前缀（IPv4 写 24）、坏地址、prefix 128 + 空 host → `UV_EINVAL`；
//      filters + ipv6_pinhole → `UV_EINVAL`；PCP 被关但 NAT-PMP 开着 → `UV_ENOTSUP`
//      且绝不回退 NAT-PMP（不静默丢过滤）；
//   3. 转发与生命周期：Map 收到的 `MappingRequest::filters` 已转成 `PcpFilter`
//      （清空项 + IPv6 /64 + 端口），Renew 沿用同一组，Release 的删除 MAP 不带 FILTER；
//   4. `Pcp::Map(request{filters})` 与 `MapFiltered` 同一条闸门，绕不过去；打开
//      `allow_filter` 后走回环假网关发出 84 字节带 FILTER 的 MAP。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/p2p/port_mapper.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::Udp;
using namespace uvpp::nat;

struct LeaseOutcome {
  int error = 0;
  mapping_lease lease;
};

LeaseOutcome RunMap(LoopThread& thread, PortMapper* mapper, port_mapping_request request) {
  uvpp_test::Cell<int> status{-9999};
  uvpp_test::Guarded<mapping_lease> lease;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](PortMapper* m, port_mapping_request r,
                              uvpp_test::Guarded<mapping_lease>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await m->Map(std::move(r));
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](mapping_lease& slot) { slot = *result; });
      *st = 0;
    }(mapper, std::move(request), &lease, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -9999; }, 5s));
  LeaseOutcome outcome;
  outcome.error = status.get();
  if (outcome.error == 0) {
    outcome.lease = lease.with([](const mapping_lease& l) { return l; });
  }
  return outcome;
}

LeaseOutcome RunRenew(LoopThread& thread, PortMapper* mapper) {
  uvpp_test::Cell<int> status{-9999};
  uvpp_test::Guarded<mapping_lease> lease;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](PortMapper* m, uvpp_test::Guarded<mapping_lease>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await m->Renew();
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](mapping_lease& slot) { slot = *result; });
      *st = 0;
    }(mapper, &lease, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -9999; }, 5s));
  LeaseOutcome outcome;
  outcome.error = status.get();
  if (outcome.error == 0) {
    outcome.lease = lease.with([](const mapping_lease& l) { return l; });
  }
  return outcome;
}

int RunRelease(LoopThread& thread, PortMapper* mapper) {
  uvpp_test::Cell<int> status{-9999};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](PortMapper* m, uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await m->Release();
      *st = result ? 0 : result.error();
    }(mapper, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -9999; }, 5s));
  return status.get();
}

gateway_device Device(mapping_protocol protocol) {
  gateway_device device;
  device.protocol = protocol;
  device.usable = true;
  device.priority = protocol == mapping_protocol::kNatPmp ? 10 : 20;
  return device;
}

std::string MakeMapReply(const std::string& request_wire, std::uint16_t external_port,
                         std::uint8_t result = 0) {
  std::string reply = request_wire;
  reply[1] = static_cast<char>(static_cast<std::uint8_t>(reply[1]) | 0x80);
  reply[3] = static_cast<char>(result);
  if (result == 0) {
    const std::string external = std::string("\0\0\0\0\0\0\0\0\0\0\xff\xff\xc6\x33\x64\x28", 16);
    reply.replace(44, 16, external);
    reply[42] = static_cast<char>((external_port >> 8) & 0xFF);
    reply[43] = static_cast<char>(external_port & 0xFF);
  }
  return reply;
}

}  // namespace

UVPP_TEST(port_mapping_v545, pcp_encode_map_carries_request_filters) {
  const Endpoint client = Endpoint::LoopbackIpv4(51820);
  const std::string nonce(12, '\x21');
  MappingRequest request;
  request.protocol = Protocol::kUdp;
  request.internal_port = 51820;
  request.suggested_external_port = 40000;
  request.lifetime_seconds = 3600;

  // 空 filters：仍是 60 字节普通 MAP。
  CHECK_EQ(PcpEncodeMap(request, nonce, client).size(), 60u);

  PcpFilter clear;
  clear.prefix_length = 0;
  PcpFilter host;
  host.remote = Endpoint::FromString("2001:db8::1", 0);
  host.prefix_length = 64;
  host.remote_port = 3478;
  request.filters = {clear, host};
  const std::string wire = PcpEncodeMap(request, nonce, client);
  CHECK_EQ(wire.size(), 60u + 24u * 2u);
  auto decoded = PcpDecodeMapFilters(wire);
  CHECK_TRUE(decoded.has_value());
  if (decoded.has_value()) {
    CHECK_EQ(decoded->size(), 2u);
    CHECK_EQ((*decoded)[0].prefix_length, 0u);
    CHECK_EQ((*decoded)[1].prefix_length, 64u);
    CHECK_EQ((*decoded)[1].remote_port, 3478u);
    CHECK_EQ((*decoded)[1].remote.ToString(), std::string("[2001:db8::1]:3478"));
  }

  // lifetime 0 的删除 MAP 不能带 FILTER → 空串。
  MappingRequest del = request;
  del.lifetime_seconds = 0;
  CHECK_TRUE(PcpEncodeMap(del, nonce, client).empty());

  // 非法 FILTER（IPv4 写 IPC 前缀 24 而不是线上 96+24=120）→ 空串。
  MappingRequest bad = request;
  PcpFilter bad_v4;
  bad_v4.remote = Endpoint::FromString("203.0.113.7", 0);
  bad_v4.prefix_length = 24;
  bad.filters = {bad_v4};
  CHECK_TRUE(PcpEncodeMap(bad, nonce, client).empty());

  // prefix 0 但带端口 → 非法。
  MappingRequest bad_clear = request;
  PcpFilter clear_port;
  clear_port.prefix_length = 0;
  clear_port.remote_port = 80;
  bad_clear.filters = {clear_port};
  CHECK_TRUE(PcpEncodeMap(bad_clear, nonce, client).empty());
}

UVPP_TEST(port_mapping_v545, port_mapper_filter_gate_and_validation) {
  LoopThread thread("uvpp.port_mapping_v545.gate");
  CHECK_EQ(thread.Start(), 0);

  struct State {
    std::mutex mutex;
    int discover_calls = 0;
    int map_calls = 0;
  };
  auto state = std::make_shared<State>();
  port_mapper_backend backend;
  backend.discover = [state](const gateway_discovery_options&,
                             uvpp::CancelToken) -> Task<Result<std::vector<gateway_device>>> {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->discover_calls++;
    }
    co_return std::vector<gateway_device>{Device(mapping_protocol::kPcp),
                                          Device(mapping_protocol::kNatPmp)};
  };
  backend.map = [state](mapping_protocol protocol, const MappingRequest& request,
                        uvpp::CancelToken) -> Task<Result<Mapping>> {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->map_calls++;
    }
    Mapping mapping;
    mapping.protocol = request.protocol;
    mapping.internal_port = request.internal_port;
    mapping.external_port = 40000;
    mapping.lifetime_seconds = 3600;
    co_return mapping;
  };

  port_mapping_request base;
  base.protocol = Protocol::kUdp;
  base.internal_port = 51820;
  base.lifetime_seconds = 3600;
  port_mapping_filter good;
  good.remote_host = "203.0.113.7";
  good.prefix_length = 120;  // IPv4 /24 的线上写法
  good.remote_port = 3478;

  // 1. 默认 allow_pcp_filter=false → EACCES，未发现未发包。
  port_mapper_options opts;
  opts.auto_renew = false;
  auto created = PortMapper::Create(thread.loop(), opts, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> mapper = *created;
  port_mapping_request request = base;
  request.pcp_filters = {good};
  auto outcome = RunMap(thread, mapper.get(), request);
  CHECK_EQ(outcome.error, static_cast<int>(UV_EACCES));
  CHECK_EQ(state->discover_calls, 0);
  CHECK_EQ(state->map_calls, 0);

  // 2. 打开闸门后逐项校验（都 EINVAL、0 调用）。
  opts.allow_pcp_filter = true;
  created = PortMapper::Create(thread.loop(), opts, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> open = *created;

  port_mapping_request bad = base;
  port_mapping_filter wrong_prefix = good;
  wrong_prefix.prefix_length = 24;  // IPv4 应写 96+24
  bad.pcp_filters = {wrong_prefix};
  outcome = RunMap(thread, open.get(), bad);
  CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));

  bad = base;
  port_mapping_filter bad_host = good;
  bad_host.remote_host = "not-an-address";
  bad.pcp_filters = {bad_host};
  outcome = RunMap(thread, open.get(), bad);
  CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));

  bad = base;
  port_mapping_filter empty_host = good;
  empty_host.remote_host.clear();
  empty_host.prefix_length = 128;
  bad.pcp_filters = {empty_host};
  outcome = RunMap(thread, open.get(), bad);
  CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));

  bad = base;
  port_mapping_filter wildcard = good;
  wildcard.remote_host = "0.0.0.0";
  wildcard.prefix_length = 120;
  bad.pcp_filters = {wildcard};
  outcome = RunMap(thread, open.get(), bad);
  CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));

  // prefix 0 清空项：host 必须为空/可忽略，端口必须 0。
  bad = base;
  port_mapping_filter clear_bad_port;
  clear_bad_port.prefix_length = 0;
  clear_bad_port.remote_port = 53;
  bad.pcp_filters = {clear_bad_port};
  outcome = RunMap(thread, open.get(), bad);
  CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));

  // 针孔请求表达不了 PCP FILTER → EINVAL。
  bad = base;
  bad.ipv6_pinhole = true;
  bad.internal_client = "2001:db8::2";
  bad.pcp_filters = {good};
  outcome = RunMap(thread, open.get(), bad);
  CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));

  CHECK_EQ(state->discover_calls, 0);
  CHECK_EQ(state->map_calls, 0);

  // 3. 带了 filters 但 PCP 被关（NAT-PMP 开着）：ENOTSUP，绝不回退 NAT-PMP。
  port_mapper_options pmp_only;
  pmp_only.auto_renew = false;
  pmp_only.enable_pcp = false;
  pmp_only.allow_pcp_filter = true;
  created = PortMapper::Create(thread.loop(), pmp_only, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> no_pcp = *created;
  outcome = RunMap(thread, no_pcp.get(), request);
  CHECK_EQ(outcome.error, static_cast<int>(UV_ENOTSUP));
  CHECK_EQ(state->discover_calls, 0);
  CHECK_EQ(state->map_calls, 0);

  // 不带 filters 的普通请求在 pmp_only 下照常回退 NAT-PMP（对照）。
  outcome = RunMap(thread, no_pcp.get(), base);
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.lease.protocol == mapping_protocol::kNatPmp);
  CHECK_EQ(state->map_calls, 1);
}

UVPP_TEST(port_mapping_v545, port_mapper_forwards_filters_renew_release) {
  LoopThread thread("uvpp.port_mapping_v545.forward");
  CHECK_EQ(thread.Start(), 0);

  struct Observed {
    mapping_protocol protocol = mapping_protocol::kUnknown;
    std::uint32_t lifetime = 0;
    std::vector<PcpFilter> filters;
  };
  struct State {
    std::mutex mutex;
    std::vector<Observed> calls;
  };
  auto state = std::make_shared<State>();
  port_mapper_backend backend;
  backend.discover = [](const gateway_discovery_options&,
                        uvpp::CancelToken) -> Task<Result<std::vector<gateway_device>>> {
    co_return std::vector<gateway_device>{Device(mapping_protocol::kPcp)};
  };
  backend.map = [state](mapping_protocol protocol, const MappingRequest& request,
                        uvpp::CancelToken) -> Task<Result<Mapping>> {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->calls.push_back(Observed{protocol, request.lifetime_seconds, request.filters});
    }
    Mapping mapping;
    mapping.protocol = request.protocol;
    mapping.internal_port = request.internal_port;
    mapping.external_port = request.lifetime_seconds == 0 ? request.suggested_external_port
                                                          : 40000;
    mapping.lifetime_seconds = request.lifetime_seconds == 0 ? 0 : 3600;
    mapping.external_address = Endpoint::FromString("203.0.113.5", 0);
    co_return mapping;
  };

  port_mapper_options opts;
  opts.auto_renew = false;
  opts.allow_pcp_filter = true;
  auto created = PortMapper::Create(thread.loop(), opts, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> mapper = *created;

  port_mapping_request request;
  request.protocol = Protocol::kUdp;
  request.internal_port = 51820;
  request.lifetime_seconds = 3600;
  port_mapping_filter clear;
  clear.prefix_length = 0;
  port_mapping_filter v6;
  v6.remote_host = "2001:db8::1";
  v6.prefix_length = 64;
  v6.remote_port = 3478;
  port_mapping_filter v4;
  v4.remote_host = "203.0.113.7";
  v4.prefix_length = 120;
  v4.remote_port = 0;
  request.pcp_filters = {clear, v6, v4};

  auto mapped = RunMap(thread, mapper.get(), request);
  CHECK_EQ(mapped.error, 0);
  CHECK_TRUE(mapped.lease.protocol == mapping_protocol::kPcp);

  auto renewed = RunRenew(thread, mapper.get());
  CHECK_EQ(renewed.error, 0);
  CHECK_EQ(renewed.lease.mapping.external_port, 40000u);

  CHECK_EQ(RunRelease(thread, mapper.get()), 0);

  std::vector<Observed> calls;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    calls = state->calls;
  }
  CHECK_EQ(calls.size(), 3u);
  if (calls.size() == 3u) {
    // Map
    CHECK_TRUE(calls[0].protocol == mapping_protocol::kPcp);
    CHECK_EQ(calls[0].lifetime, 3600u);
    CHECK_EQ(calls[0].filters.size(), 3u);
    if (calls[0].filters.size() == 3u) {
      CHECK_EQ(calls[0].filters[0].prefix_length, 0u);
      CHECK_EQ(calls[0].filters[0].remote_port, 0u);
      CHECK_TRUE(!calls[0].filters[0].remote.valid());
      CHECK_EQ(calls[0].filters[1].prefix_length, 64u);
      CHECK_EQ(calls[0].filters[1].remote_port, 3478u);
      CHECK_EQ(calls[0].filters[1].remote.ToString(), std::string("[2001:db8::1]:0"));
      CHECK_EQ(calls[0].filters[2].prefix_length, 120u);
      CHECK_EQ(calls[0].filters[2].remote_port, 0u);
      CHECK_EQ(calls[0].filters[2].remote.family(), AF_INET);
      CHECK_TRUE(PcpFilterValid(calls[0].filters[2]));
      CHECK_TRUE(PcpFilterValid(calls[0].filters[1]));
      CHECK_TRUE(PcpFilterValid(calls[0].filters[0]));
    }
    // Renew 沿用同一组过滤
    CHECK_TRUE(calls[1].lifetime != 0u);
    CHECK_EQ(calls[1].filters.size(), 3u);
    if (calls[1].filters.size() == 3u) {
      CHECK_EQ(calls[1].filters[1].prefix_length, 64u);
      CHECK_EQ(calls[1].filters[1].remote_port, 3478u);
      CHECK_EQ(calls[1].filters[2].prefix_length, 120u);
    }
    // Release 的删除 MAP 不带 FILTER（RFC 禁止）
    CHECK_EQ(calls[2].lifetime, 0u);
    CHECK_TRUE(calls[2].filters.empty());
  }
}

UVPP_TEST(port_mapping_v545, pcp_map_with_request_filters_uses_same_gate) {
  uvpp_test::Guarded<std::string> last_wire;
  std::atomic<int> datagrams{0};
  uvpp_test::Cell<int> status{-9999};
  uvpp_test::Cell<int> denied{0};
  uvpp_test::Guarded<Mapping> mapped;

  LoopThread thread("uvpp.port_mapping_v545.pcp");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<Udp> gateway;
  thread.RunInLoopSync([&]() {
    int rc = 0;
    gateway = Udp::Create(thread.loop(), &rc);
    CHECK_TRUE(gateway != nullptr);
    if (gateway) {
      CHECK_EQ(gateway->Bind(Endpoint::LoopbackIpv4(0)), 0);
    }
  });
  CHECK_TRUE(gateway != nullptr);
  std::weak_ptr<Udp> weak_gateway = gateway;
  uvpp_test::Guarded<std::string>* wire_slot = &last_wire;
  std::atomic<int>* count_slot = &datagrams;
  CHECK_EQ(gateway->RecvStart([weak_gateway, wire_slot, count_slot](int cb_status,
                                                                   const Endpoint& from,
                                                                   std::string_view data) {
    if (cb_status != 0) {
      return;
    }
    auto gw = weak_gateway.lock();
    if (!gw) {
      return;
    }
    count_slot->fetch_add(1, std::memory_order_acq_rel);
    const std::string request(data);
    wire_slot->with([&](std::string& slot) { slot = request; });
    if (request.size() < 60) {
      return;
    }
    const auto* b = reinterpret_cast<const unsigned char*>(request.data());
    if (b[0] != 2 || (b[1] & 0x7F) != 1) {
      return;
    }
    (void)gw->TrySend(from, MakeMapReply(request, 40000));
  }), 0);

  std::shared_ptr<Pcp> client;
  PcpOptions options;
  options.gateway = gateway->Local();
  options.initial_timeout = 20ms;
  options.attempts = 2;
  thread.RunInLoopSync([&]() {
    auto created = Pcp::Create(thread.loop(), options);
    CHECK_TRUE(created.has_value());
    if (created) {
      client = *created;
    }
  });
  CHECK_TRUE(client != nullptr);

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Pcp> pcp, uvpp_test::Cell<int>* st,
                              uvpp_test::Cell<int>* deny, uvpp_test::Guarded<Mapping>* out)
               -> Task<void> {
      MappingRequest request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51820;
      request.suggested_external_port = 40000;
      request.lifetime_seconds = 3600;
      PcpFilter filter;
      filter.remote = Endpoint::FromString("203.0.113.7", 0);
      filter.prefix_length = 128;
      filter.remote_port = 3478;
      request.filters = {filter};

      // 默认 allow_filter=false：Map() 也不能绕闸门。
      auto blocked = co_await pcp->Map(request);
      *deny = blocked ? 0 : blocked.error();

      pcp_peer_policy policy;
      policy.allow_filter = true;
      pcp->SetPeerPolicy(policy);
      auto ok = co_await pcp->Map(request);
      if (!ok) {
        *st = ok.error();
        co_return;
      }
      out->with([&](Mapping& slot) { slot = *ok; });
      *st = 0;
    }(client, &status, &denied, &mapped));
  });

  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -9999; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(denied.get(), static_cast<int>(UV_EACCES));
  CHECK_EQ(datagrams.load(std::memory_order_acquire), 1);
  const std::string observed = last_wire.with([](const std::string& v) { return v; });
  CHECK_EQ(observed.size(), 84u);
  auto filters = PcpDecodeMapFilters(observed);
  CHECK_TRUE(filters.has_value());
  if (filters.has_value()) {
    CHECK_EQ(filters->size(), 1u);
    CHECK_EQ((*filters)[0].remote_port, 3478u);
  }
  const Mapping lease = mapped.with([](const Mapping& v) { return v; });
  CHECK_EQ(lease.external_port, 40000u);
}
