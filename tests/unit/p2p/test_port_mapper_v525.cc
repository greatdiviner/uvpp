// v5.25.0: structured PortMapper diagnostic events (nat.gateway.* / nat.mapping.*).
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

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

GatewayDevice MakeDevice(MappingProtocol protocol, std::uint16_t port = 5351) {
  GatewayDevice device;
  device.protocol = protocol;
  device.gateway = Endpoint::LoopbackIpv4(port);
  device.control_endpoint = device.gateway;
  device.service_type = MappingProtocolName(protocol);
  device.supports_udp = true;
  device.supports_ipv4 = true;
  device.usable = true;
  device.priority = protocol == MappingProtocol::kPcp ? 20 : 10;
  return device;
}

bool HasEvent(const std::vector<MappingEvent>& events, MappingEventKind kind,
              MappingProtocol mapper) {
  for (const auto& event : events) {
    if (event.kind == kind && event.mapper == mapper) {
      return true;
    }
  }
  return false;
}

const MappingEvent* FindEvent(const std::vector<MappingEvent>& events, MappingEventKind kind,
                               MappingProtocol mapper) {
  for (const auto& event : events) {
    if (event.kind == kind && event.mapper == mapper) {
      return &event;
    }
  }
  return nullptr;
}

const MappingEvent* FindLastEvent(const std::vector<MappingEvent>& events,
                                   MappingEventKind kind, MappingProtocol mapper) {
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->kind == kind && it->mapper == mapper) {
      return &*it;
    }
  }
  return nullptr;
}

}  // namespace

UVPP_TEST(port_mapper_v525, event_lifecycle_and_network_generation) {
  LoopThread thread("uvpp.port_mapper_v525.lifecycle");
  CHECK_EQ(thread.Start(), 0);

  uvpp_test::Guarded<std::vector<MappingEvent>> events;
  PortMapperOptions options;
  options.enable_pcp = false;
  options.enable_upnp = false;
  options.auto_renew = false;
  options.on_mapping_event = [&events](const MappingEvent& event) {
    events.with([&](std::vector<MappingEvent>& list) { list.push_back(event); });
  };

  PortMapperBackend backend;
  backend.discover = [](const GatewayDiscoveryOptions&, uvpp::CancelToken)
      -> Task<Result<std::vector<GatewayDevice>>> {
    co_return std::vector<GatewayDevice>{MakeDevice(MappingProtocol::kNatPmp)};
  };
  backend.map = [](MappingProtocol, const MappingRequest& request, uvpp::CancelToken)
      -> Task<Result<Mapping>> {
    Mapping mapping;
    mapping.protocol = request.protocol;
    mapping.internal_port = request.internal_port;
    mapping.external_port = request.suggested_external_port;
    mapping.lifetime_seconds = request.lifetime_seconds == 0 ? 0 : 3600;
    if (mapping.lifetime_seconds != 0) {
      mapping.external_address = Endpoint::FromString("203.0.113.7:0", 0);
    }
    co_return mapping;
  };

  std::shared_ptr<PortMapper> mapper;
  thread.RunInLoopSync([&]() {
    auto created = PortMapper::Create(thread.loop(), options, backend);
    CHECK_TRUE(created.has_value());
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  uvpp_test::Cell<int> map_status{-1};
  uvpp_test::Cell<int> renew_status{-1};
  uvpp_test::Cell<int> release_status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      PortMappingRequest request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51820;
      request.lifetime_seconds = 3600;
      auto mapped = co_await m->Map(request);
      if (!mapped) {
        *st = mapped.error();
        co_return;
      }
      *st = 0;
    }(mapper, &map_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return map_status.get() != -1; }, 5s));
  CHECK_EQ(map_status.get(), 0);

  auto after_add = events.with([](const std::vector<MappingEvent>& v) { return v; });
  const MappingEvent* discovered =
      FindEvent(after_add, MappingEventKind::kGatewayDiscovered, MappingProtocol::kNatPmp);
  CHECK_TRUE(discovered != nullptr);
  if (discovered != nullptr) {
    CHECK_EQ(discovered->gateway.ToString(), std::string("127.0.0.1:5351"));
    CHECK_EQ(discovered->network_generation, 0u);
  }
  CHECK_TRUE(HasEvent(after_add, MappingEventKind::kMappingAttempt, MappingProtocol::kNatPmp));
  const MappingEvent* added =
      FindEvent(after_add, MappingEventKind::kMappingAdded, MappingProtocol::kNatPmp);
  CHECK_TRUE(added != nullptr);
  if (added != nullptr) {
    CHECK_EQ(std::string(MappingEventName(added->kind)), std::string("nat.mapping.added"));
    CHECK_EQ(added->gateway.ToString(), std::string("127.0.0.1:5351"));
    CHECK_TRUE(added->transport == Protocol::kUdp);
    CHECK_EQ(added->internal_port, 51820u);
    CHECK_EQ(added->external_port, 51820u);
    CHECK_EQ(added->lifetime_seconds, 3600u);
    CHECK_TRUE(added->lease.state == MappingState::kActive);
    CHECK_EQ(added->lease.external_endpoint.ToString(), std::string("203.0.113.7:51820"));
    CHECK_EQ(added->network_generation, 0u);
  }

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      auto renewed = co_await m->Renew();
      *st = renewed ? 0 : renewed.error();
    }(mapper, &renew_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return renew_status.get() != -1; }, 5s));
  CHECK_EQ(renew_status.get(), 0);
  auto after_renew = events.with([](const std::vector<MappingEvent>& v) { return v; });
  const MappingEvent* renewed =
      FindEvent(after_renew, MappingEventKind::kMappingRenewed, MappingProtocol::kNatPmp);
  CHECK_TRUE(renewed != nullptr);
  if (renewed != nullptr) {
    CHECK_EQ(std::string(MappingEventName(renewed->kind)), std::string("nat.mapping.renewed"));
    CHECK_EQ(renewed->external_port, 51820u);
    CHECK_TRUE(renewed->lease.state == MappingState::kActive);
  }

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      auto released = co_await m->Release();
      *st = released ? 0 : released.error();
    }(mapper, &release_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return release_status.get() != -1; }, 5s));
  CHECK_EQ(release_status.get(), 0);
  auto after_release = events.with([](const std::vector<MappingEvent>& v) { return v; });
  const MappingEvent* removed =
      FindEvent(after_release, MappingEventKind::kMappingRemoved, MappingProtocol::kNatPmp);
  CHECK_TRUE(removed != nullptr);
  if (removed != nullptr) {
    CHECK_EQ(std::string(MappingEventName(removed->kind)), std::string("nat.mapping.removed"));
    CHECK_EQ(removed->external_port, 51820u);
  }

  // Network change bumps generation; next Map reports it, and invalidation while
  // active emits a lost event carrying the new generation.
  map_status = -1;
  thread.RunInLoopSync([&]() {
    mapper->InvalidateOnNetworkChange();
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      PortMappingRequest request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51820;
      request.lifetime_seconds = 3600;
      auto mapped = co_await m->Map(request);
      *st = mapped ? 0 : mapped.error();
    }(mapper, &map_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return map_status.get() != -1; }, 5s));
  CHECK_EQ(map_status.get(), 0);
  auto after_second_map = events.with([](const std::vector<MappingEvent>& v) { return v; });
  const MappingEvent* second_added =
      FindLastEvent(after_second_map, MappingEventKind::kMappingAdded, MappingProtocol::kNatPmp);
  CHECK_TRUE(second_added != nullptr);
  if (second_added != nullptr) {
    CHECK_EQ(second_added->network_generation, 1u);
  }
  thread.RunInLoopSync([&]() { mapper->InvalidateOnNetworkChange(); });
  auto after_invalidate = events.with([](const std::vector<MappingEvent>& v) { return v; });
  const MappingEvent* lost =
      FindEvent(after_invalidate, MappingEventKind::kMappingLost, MappingProtocol::kNatPmp);
  CHECK_TRUE(lost != nullptr);
  if (lost != nullptr) {
    CHECK_EQ(lost->error, static_cast<int>(UV_ENETUNREACH));
    CHECK_EQ(lost->network_generation, 2u);
    CHECK_EQ(lost->external_port, 51820u);
  }

  thread.RunInLoopSync([&]() { mapper.reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapper_v525, event_conflict_fallback_and_probe_failures) {
  LoopThread thread("uvpp.port_mapper_v525.fallback");
  CHECK_EQ(thread.Start(), 0);

  uvpp_test::Guarded<std::vector<MappingEvent>> events;
  uvpp_test::Cell<int> pcp_calls{0};
  uvpp_test::Cell<bool> discover_fail{false};
  uvpp_test::Cell<bool> release_fail{false};

  PortMapperOptions options;
  options.enable_upnp = false;
  options.auto_renew = false;
  options.on_mapping_event = [&events](const MappingEvent& event) {
    events.with([&](std::vector<MappingEvent>& list) { list.push_back(event); });
  };

  PortMapperBackend backend;
  backend.discover = [&discover_fail](const GatewayDiscoveryOptions&, uvpp::CancelToken)
      -> Task<Result<std::vector<GatewayDevice>>> {
    if (discover_fail.get()) {
      co_return Error(UV_EACCES);
    }
    co_return std::vector<GatewayDevice>{MakeDevice(MappingProtocol::kPcp),
                                          MakeDevice(MappingProtocol::kNatPmp)};
  };
  backend.map = [&pcp_calls, &release_fail](MappingProtocol protocol,
                                            const MappingRequest& request, uvpp::CancelToken)
      -> Task<Result<Mapping>> {
    if (request.lifetime_seconds == 0) {
      if (release_fail.get()) {
        co_return Error(UV_EIO);
      }
      Mapping removed;
      removed.protocol = request.protocol;
      removed.internal_port = request.internal_port;
      removed.external_port = request.suggested_external_port;
      removed.lifetime_seconds = 0;
      co_return removed;
    }
    if (protocol == MappingProtocol::kPcp) {
      const int call = pcp_calls.get() + 1;
      pcp_calls = call;
      if (call == 1) {
        co_return Error(UV_EADDRINUSE);
      }
      if (call == 2) {
        Mapping mapping;
        mapping.protocol = request.protocol;
        mapping.internal_port = request.internal_port;
        mapping.external_port = request.suggested_external_port;
        mapping.lifetime_seconds = 1800;
        mapping.external_address = Endpoint::FromString("203.0.113.8:0", 0);
        co_return mapping;
      }
      co_return Error(UV_ETIMEDOUT);  // renewal fails -> circuit + fallback
    }
    Mapping mapping;
    mapping.protocol = request.protocol;
    mapping.internal_port = request.internal_port;
    mapping.external_port = request.suggested_external_port;
    mapping.lifetime_seconds = 1800;
    mapping.external_address = Endpoint::FromString("203.0.113.9:0", 0);
    co_return mapping;
  };

  std::shared_ptr<PortMapper> mapper;
  thread.RunInLoopSync([&]() {
    auto created = PortMapper::Create(thread.loop(), options, backend);
    CHECK_TRUE(created.has_value());
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      PortMappingRequest request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51820;
      request.lifetime_seconds = 1800;
      auto mapped = co_await m->Map(request);
      if (!mapped) {
        *st = mapped.error();
        co_return;
      }
      auto renewed = co_await m->Renew();  // PCP renew fails, fallback to NAT-PMP
      if (!renewed) {
        *st = renewed.error();
        co_return;
      }
      *st = renewed->protocol == MappingProtocol::kNatPmp ? 0 : -2;
    }(mapper, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);

  auto snapshot = events.with([](const std::vector<MappingEvent>& v) { return v; });
  const MappingEvent* conflict =
      FindEvent(snapshot, MappingEventKind::kMappingConflict, MappingProtocol::kPcp);
  CHECK_TRUE(conflict != nullptr);
  if (conflict != nullptr) {
    CHECK_EQ(std::string(MappingEventName(conflict->kind)), std::string("nat.mapping.conflict"));
    CHECK_EQ(conflict->error, static_cast<int>(UV_EADDRINUSE));
    CHECK_EQ(conflict->external_port, 51821u);
  }
  CHECK_TRUE(HasEvent(snapshot, MappingEventKind::kMappingAdded, MappingProtocol::kPcp));
  const MappingEvent* renew_failed =
      FindEvent(snapshot, MappingEventKind::kMappingRenewFailed, MappingProtocol::kPcp);
  CHECK_TRUE(renew_failed != nullptr);
  if (renew_failed != nullptr) {
    CHECK_EQ(renew_failed->error, static_cast<int>(UV_ETIMEDOUT));
  }
  const MappingEvent* lost =
      FindEvent(snapshot, MappingEventKind::kMappingLost, MappingProtocol::kPcp);
  CHECK_TRUE(lost != nullptr);
  if (lost != nullptr) {
    CHECK_EQ(lost->error, static_cast<int>(UV_ETIMEDOUT));
  }
  CHECK_TRUE(HasEvent(snapshot, MappingEventKind::kCircuitOpen, MappingProtocol::kPcp));
  CHECK_TRUE(HasEvent(snapshot, MappingEventKind::kFallback, MappingProtocol::kPcp));
  CHECK_TRUE(HasEvent(snapshot, MappingEventKind::kMappingAdded, MappingProtocol::kNatPmp));
  // UPnP is enabled? disabled in options, so no probe failure for it.
  CHECK_FALSE(HasEvent(snapshot, MappingEventKind::kGatewayProbeFailed,
                       MappingProtocol::kUpnpIgd));

  // Release failure emits a removed_failed event.
  release_fail = true;
  status = -1;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      auto released = co_await m->Release();
      *st = released ? 0 : released.error();
    }(mapper, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), static_cast<int>(UV_EIO));
  auto after_release = events.with([](const std::vector<MappingEvent>& v) { return v; });
  const MappingEvent* removed_failed =
      FindEvent(after_release, MappingEventKind::kMappingRemovedFailed,
                MappingProtocol::kNatPmp);
  CHECK_TRUE(removed_failed != nullptr);
  if (removed_failed != nullptr) {
    CHECK_EQ(removed_failed->error, static_cast<int>(UV_EIO));
  }

  // Probe failure for an enabled protocol missing from discovery, plus total
  // discovery failure reporting the underlying error.
  options.enable_upnp = true;
  options.on_mapping_event = [&events](const MappingEvent& event) {
    events.with([&](std::vector<MappingEvent>& list) { list.push_back(event); });
  };
  std::shared_ptr<PortMapper> mapper2;
  thread.RunInLoopSync([&]() {
    auto created = PortMapper::Create(thread.loop(), options, backend);
    CHECK_TRUE(created.has_value());
    if (created) {
      mapper2 = *created;
    }
  });
  CHECK_TRUE(mapper2 != nullptr);
  status = -1;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      PortMappingRequest request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51820;
      request.lifetime_seconds = 60;
      request.preferred = MappingProtocol::kUpnpIgd;
      auto mapped = co_await m->Map(request);
      *st = mapped ? 0 : mapped.error();
    }(mapper2, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);
  auto with_upnp = events.with([](const std::vector<MappingEvent>& v) { return v; });
  const MappingEvent* probe_failed =
      FindEvent(with_upnp, MappingEventKind::kGatewayProbeFailed, MappingProtocol::kUpnpIgd);
  CHECK_TRUE(probe_failed != nullptr);
  if (probe_failed != nullptr) {
    CHECK_EQ(probe_failed->error, static_cast<int>(UV_ENOENT));
    CHECK_EQ(std::string(MappingEventName(probe_failed->kind)),
             std::string("nat.gateway.probe_failed"));
  }

  discover_fail = true;
  status = -1;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      PortMappingRequest request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51820;
      auto mapped = co_await m->Map(request);
      *st = mapped ? 0 : mapped.error();
    }(mapper2, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), static_cast<int>(UV_EACCES));
  auto failure_events = events.with([](const std::vector<MappingEvent>& v) { return v; });
  bool saw_eacces_probe = false;
  for (const auto& event : failure_events) {
    if (event.kind == MappingEventKind::kGatewayProbeFailed &&
        event.error == static_cast<int>(UV_EACCES)) {
      saw_eacces_probe = true;
    }
  }
  CHECK_TRUE(saw_eacces_probe);

  thread.RunInLoopSync([&]() {
    mapper.reset();
    mapper2.reset();
  });
  thread.Stop();
  thread.Join();
}
