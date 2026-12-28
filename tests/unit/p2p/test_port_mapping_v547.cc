// v5.47.0: PortMapper::ReplacePcpFilters —— 活动 PCP 租约上"整组换 FILTER"。
//
// 覆盖：
//   1. BuildPcpFilterReplacement()：前面补一条清空项（prefix 0，host 空、端口 0），
//      后面原样跟新过滤；空列表 = 只有清空项（清掉全部过滤）；
//   2. 闸门（全部在发现/发包之前，0 次 map 回调）：没有活动租约 → UV_ENOENT；
//      活动租约不是 PCP（NAT-PMP）→ UV_ENOTSUP；allow_pcp_filter=false → UV_EACCES；
//      坏前缀（IPv4 写 24）/坏地址 → UV_EINVAL；失败后旧租约仍 Active。
//   3. 重写：Replace 发出的 MAP 是"清空 + 新过滤"，沿用原内部端口/外部端口/租期；
//      Lease 更新为新过滤；后续 Renew 沿用新过滤；再 Replace({}) 清成只剩清空项；
//      Release 的删除 MAP 不带过滤；
//   4. p2p::Socket::ReplacePcpFilters：还没 MapPortAuto 过 → UV_ENOENT。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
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

LeaseOutcome RunReplace(LoopThread& thread, PortMapper* mapper,
                        std::vector<port_mapping_filter> filters) {
  uvpp_test::Cell<int> status{-9999};
  uvpp_test::Guarded<mapping_lease> lease;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](PortMapper* m, std::vector<port_mapping_filter> f,
                              uvpp_test::Guarded<mapping_lease>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await m->ReplacePcpFilters(std::move(f), uvpp::CancelToken{});
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](mapping_lease& slot) { slot = *result; });
      *st = 0;
    }(mapper, std::move(filters), &lease, &status));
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

struct State {
  std::mutex mutex;
  int map_calls = 0;
  struct Call {
    mapping_protocol protocol = mapping_protocol::kUnknown;
    std::uint32_t lifetime = 0;
    std::uint16_t suggested_external_port = 0;
    std::vector<PcpFilter> filters;
  };
  std::vector<Call> calls;
};

port_mapper_backend MakeBackend(std::shared_ptr<State> state, std::uint16_t external_port) {
  port_mapper_backend backend;
  backend.discover = [](const gateway_discovery_options&,
                        uvpp::CancelToken) -> Task<Result<std::vector<gateway_device>>> {
    co_return std::vector<gateway_device>{Device(mapping_protocol::kPcp),
                                          Device(mapping_protocol::kNatPmp)};
  };
  backend.map = [state, external_port](mapping_protocol protocol, const MappingRequest& request,
                                       uvpp::CancelToken) -> Task<Result<Mapping>> {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->map_calls++;
      state->calls.push_back(State::Call{protocol, request.lifetime_seconds,
                                         request.suggested_external_port, request.filters});
    }
    Mapping mapping;
    mapping.protocol = request.protocol;
    mapping.internal_port = request.internal_port;
    mapping.external_port = request.lifetime_seconds == 0
                                ? request.suggested_external_port
                                : (request.suggested_external_port != 0
                                       ? request.suggested_external_port
                                       : external_port);
    mapping.lifetime_seconds = request.lifetime_seconds == 0 ? 0 : 3600;
    mapping.external_address = Endpoint::FromString("203.0.113.5", 0);
    co_return mapping;
  };
  return backend;
}

port_mapping_request BaseRequest() {
  port_mapping_request request;
  request.protocol = Protocol::kUdp;
  request.internal_port = 51820;
  request.lifetime_seconds = 3600;
  return request;
}

port_mapping_filter V4Filter() {
  port_mapping_filter f;
  f.remote_host = "203.0.113.7";
  f.prefix_length = 120;
  f.remote_port = 3478;
  return f;
}

}  // namespace

UVPP_TEST(port_mapping_v547, replacement_builder_prepends_clear) {
  const auto cleared_all = BuildPcpFilterReplacement({});
  CHECK_EQ(cleared_all.size(), 1u);
  if (cleared_all.size() == 1u) {
    CHECK_EQ(cleared_all[0].prefix_length, 0u);
    CHECK_EQ(cleared_all[0].remote_port, 0u);
    CHECK_TRUE(cleared_all[0].remote_host.empty());
  }

  port_mapping_filter a = V4Filter();
  port_mapping_filter b;
  b.remote_host = "2001:db8::1";
  b.prefix_length = 64;
  b.remote_port = 0;
  const auto replaced = BuildPcpFilterReplacement({a, b});
  CHECK_EQ(replaced.size(), 3u);
  if (replaced.size() == 3u) {
    CHECK_EQ(replaced[0].prefix_length, 0u);
    CHECK_EQ(replaced[0].remote_port, 0u);
    CHECK_TRUE(replaced[0].remote_host.empty());
    CHECK_TRUE(replaced[1].remote_host == "203.0.113.7");
    CHECK_EQ(replaced[1].prefix_length, 120u);
    CHECK_EQ(replaced[1].remote_port, 3478u);
    CHECK_TRUE(replaced[2].remote_host == "2001:db8::1");
    CHECK_EQ(replaced[2].prefix_length, 64u);
  }
}

UVPP_TEST(port_mapping_v547, replace_gate_and_validation) {
  LoopThread thread("uvpp.port_mapping_v547.gate");
  CHECK_EQ(thread.Start(), 0);
  auto state = std::make_shared<State>();
  auto backend = MakeBackend(state, 40000);

  // 1. 没有活动租约 → UV_ENOENT，0 次 map 回调。
  port_mapper_options opts;
  opts.auto_renew = false;
  opts.allow_pcp_filter = true;
  auto created = PortMapper::Create(thread.loop(), opts, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> idle = *created;
  auto outcome = RunReplace(thread, idle.get(), {V4Filter()});
  CHECK_EQ(outcome.error, static_cast<int>(UV_ENOENT));
  CHECK_EQ(state->map_calls, 0);

  // 2. 活动 PCP 租约 + 闸门关闭 → UV_EACCES；旧租约仍 Active。
  port_mapper_options closed_opts;
  closed_opts.auto_renew = false;
  closed_opts.allow_pcp_filter = false;
  created = PortMapper::Create(thread.loop(), closed_opts, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> closed = *created;
  outcome = RunMap(thread, closed.get(), BaseRequest());
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.lease.protocol == mapping_protocol::kPcp);
  const int before = state->map_calls;
  outcome = RunReplace(thread, closed.get(), {V4Filter()});
  CHECK_EQ(outcome.error, static_cast<int>(UV_EACCES));
  CHECK_EQ(state->map_calls, before);
  CHECK_TRUE(closed->state() == mapping_state::kActive);

  // 3. 开了闸门：坏前缀 / 坏地址 → UV_EINVAL，0 次新调用，旧租约保持 Active。
  port_mapping_request with_filter = BaseRequest();
  with_filter.pcp_filters = {V4Filter()};
  outcome = RunMap(thread, idle.get(), with_filter);
  CHECK_EQ(outcome.error, 0);
  const int after_map = state->map_calls;
  port_mapping_filter bad_prefix = V4Filter();
  bad_prefix.prefix_length = 24;  // IPv4 必须写 96+位数
  outcome = RunReplace(thread, idle.get(), {bad_prefix});
  CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));
  port_mapping_filter bad_host = V4Filter();
  bad_host.remote_host = "not-an-address";
  outcome = RunReplace(thread, idle.get(), {bad_host});
  CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));
  CHECK_EQ(state->map_calls, after_map);
  CHECK_TRUE(idle->state() == mapping_state::kActive);

  // 4. 活动租约是 NAT-PMP → UV_ENOTSUP，不发包。
  port_mapper_options pmp_only;
  pmp_only.auto_renew = false;
  pmp_only.enable_pcp = false;
  pmp_only.allow_pcp_filter = true;
  created = PortMapper::Create(thread.loop(), pmp_only, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> pmp = *created;
  outcome = RunMap(thread, pmp.get(), BaseRequest());
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.lease.protocol == mapping_protocol::kNatPmp);
  const int before_pmp = state->map_calls;
  outcome = RunReplace(thread, pmp.get(), {V4Filter()});
  CHECK_EQ(outcome.error, static_cast<int>(UV_ENOTSUP));
  CHECK_EQ(state->map_calls, before_pmp);
}

UVPP_TEST(port_mapping_v547, replace_rewrites_filters_and_renew_release) {
  LoopThread thread("uvpp.port_mapping_v547.forward");
  CHECK_EQ(thread.Start(), 0);
  auto state = std::make_shared<State>();
  auto backend = MakeBackend(state, 40000);

  port_mapper_options opts;
  opts.auto_renew = false;
  opts.allow_pcp_filter = true;
  opts.preserve_internal_port = false;
  auto created = PortMapper::Create(thread.loop(), opts, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> mapper = *created;

  port_mapping_request initial = BaseRequest();
  initial.pcp_filters = {V4Filter()};
  auto mapped = RunMap(thread, mapper.get(), initial);
  CHECK_EQ(mapped.error, 0);
  CHECK_EQ(mapped.lease.mapping.external_port, 40000u);

  port_mapping_filter b;
  b.remote_host = "2001:db8::1";
  b.prefix_length = 64;
  b.remote_port = 3478;
  port_mapping_filter c = V4Filter();
  c.prefix_length = 128;
  c.remote_port = 0;
  auto replaced = RunReplace(thread, mapper.get(), {b, c});
  CHECK_EQ(replaced.error, 0);
  CHECK_TRUE(replaced.lease.protocol == mapping_protocol::kPcp);
  CHECK_TRUE(replaced.lease.state == mapping_state::kActive);
  CHECK_EQ(replaced.lease.mapping.external_port, 40000u);

  auto renewed = RunRenew(thread, mapper.get());
  CHECK_EQ(renewed.error, 0);
  CHECK_EQ(renewed.lease.mapping.external_port, 40000u);

  auto cleared = RunReplace(thread, mapper.get(), {});
  CHECK_EQ(cleared.error, 0);

  auto renewed_after_clear = RunRenew(thread, mapper.get());
  CHECK_EQ(renewed_after_clear.error, 0);

  CHECK_EQ(RunRelease(thread, mapper.get()), 0);

  std::vector<State::Call> calls;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    calls = state->calls;
  }
  CHECK_EQ(calls.size(), 6u);
  if (calls.size() == 6u) {
    // 0: 初始 Map —— 只带调用方那一条过滤
    CHECK_TRUE(calls[0].protocol == mapping_protocol::kPcp);
    CHECK_EQ(calls[0].filters.size(), 1u);
    if (calls[0].filters.size() == 1u) {
      CHECK_EQ(calls[0].filters[0].prefix_length, 120u);
      CHECK_EQ(calls[0].filters[0].remote_port, 3478u);
    }
    // 1: Replace —— 清空项 + 新两条；沿用外部端口与租期
    CHECK_TRUE(calls[1].protocol == mapping_protocol::kPcp);
    CHECK_EQ(calls[1].lifetime, 3600u);
    CHECK_EQ(calls[1].suggested_external_port, 40000u);
    CHECK_EQ(calls[1].filters.size(), 3u);
    if (calls[1].filters.size() == 3u) {
      CHECK_EQ(calls[1].filters[0].prefix_length, 0u);
      CHECK_EQ(calls[1].filters[0].remote_port, 0u);
      CHECK_TRUE(!calls[1].filters[0].remote.valid());
      CHECK_EQ(calls[1].filters[1].prefix_length, 64u);
      CHECK_EQ(calls[1].filters[1].remote_port, 3478u);
      CHECK_EQ(calls[1].filters[1].remote.ToString(), std::string("[2001:db8::1]:0"));
      CHECK_EQ(calls[1].filters[2].prefix_length, 128u);
      CHECK_EQ(calls[1].filters[2].remote_port, 0u);
      CHECK_TRUE(calls[1].filters[2].remote.family() == AF_INET);
    }
    // 2: Renew —— 沿用替换后的那一组
    CHECK_TRUE(calls[2].lifetime != 0u);
    CHECK_EQ(calls[2].suggested_external_port, 40000u);
    CHECK_EQ(calls[2].filters.size(), 3u);
    if (calls[2].filters.size() == 3u) {
      CHECK_EQ(calls[2].filters[0].prefix_length, 0u);
      CHECK_EQ(calls[2].filters[1].prefix_length, 64u);
      CHECK_EQ(calls[2].filters[2].prefix_length, 128u);
    }
    // 3: Replace({}) —— 只剩清空项
    CHECK_EQ(calls[3].filters.size(), 1u);
    if (calls[3].filters.size() == 1u) {
      CHECK_EQ(calls[3].filters[0].prefix_length, 0u);
      CHECK_EQ(calls[3].filters[0].remote_port, 0u);
    }
    CHECK_EQ(calls[3].suggested_external_port, 40000u);
    // 4: Renew —— 只剩清空项
    CHECK_EQ(calls[4].filters.size(), 1u);
    if (calls[4].filters.size() == 1u) {
      CHECK_EQ(calls[4].filters[0].prefix_length, 0u);
    }
    // 5: Release —— 删除 MAP 不带过滤
    CHECK_EQ(calls[5].lifetime, 0u);
    CHECK_TRUE(calls[5].filters.empty());
  }
}

UVPP_TEST(port_mapping_v547, socket_replace_before_map_is_enoent) {
  LoopThread thread("uvpp.port_mapping_v547.socket");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::p2p::Socket> socket;
  thread.RunInLoopSync([&]() {
    uvpp::p2p::P2pOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    auto created = uvpp::p2p::Socket::Create(thread.loop(), options);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) {
      socket = *created;
    }
  });
  CHECK_TRUE(socket != nullptr);
  if (socket == nullptr) {
    return;
  }
  uvpp_test::Cell<int> status{-9999};
  std::vector<port_mapping_filter> filters{V4Filter()};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> s,
                              std::vector<port_mapping_filter> f,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await s->ReplacePcpFilters(std::move(f), uvpp::CancelToken{});
      if (!result) {
        *st = result.error();
        co_return;
      }
      *st = 0;
    }(socket, std::move(filters), &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -9999; }, 5s));
  CHECK_EQ(status.get(), static_cast<int>(UV_ENOENT));
}
