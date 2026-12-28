// Port-mapping diagnostics: discover gateways, request/renew/remove a mapping,
// and print structured nat.gateway.* / nat.mapping.* events.
//
//     uvpp_example_port_mapping_probe --discover
//     uvpp_example_port_mapping_probe --map udp:51820 [--gateway 192.168.1.1]
//         [--upnp-client 192.168.1.20] [--lifetime 120]
//
// The standalone probe uses temporary protocol sockets (Pmp/Pcp), which is fine
// for diagnostics; production P2P code should use p2p::Socket::MapPortAuto so
// NAT-PMP/PCP requests leave from the main data socket.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using namespace uvpp::nat;

bool WaitFor(const std::function<bool()>& predicate, std::chrono::seconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    uv_sleep(5);
  }
  return true;
}

const char* TransportName(Protocol protocol) {
  return protocol == Protocol::kTcp ? "tcp" : "udp";
}

bool ParseTransport(const std::string& text, Protocol* out) {
  if (text == "udp") {
    *out = Protocol::kUdp;
    return true;
  }
  if (text == "tcp") {
    *out = Protocol::kTcp;
    return true;
  }
  return false;
}

void PrintEvent(const mapping_event& event) {
  std::printf("event %-26s mapper=%-8s transport=%s internal=%u external=%u lifetime=%u "
              "error=%d uptime_ms=%llu duration_ms=%llu network_gen=%llu\n",
              MappingEventName(event.kind), MappingProtocolName(event.mapper),
              TransportName(event.transport), static_cast<unsigned>(event.internal_port),
              static_cast<unsigned>(event.external_port),
              static_cast<unsigned>(event.lifetime_seconds), event.error,
              static_cast<unsigned long long>(event.uptime_ms),
              static_cast<unsigned long long>(event.duration_ms),
              static_cast<unsigned long long>(event.network_generation));
}

std::chrono::milliseconds ProbeTimeout(int timeout_ms) {
  if (timeout_ms <= 0) {
    timeout_ms = 500;
  }
  return std::chrono::milliseconds(timeout_ms / 3 > 50 ? timeout_ms / 3 : 50);
}

}  // namespace

int main(int argc, char** argv) {
  bool do_discover = false;
  bool do_map = false;
  std::string gateway_text;
  std::string upnp_client;
  Protocol transport = Protocol::kUdp;
  std::uint16_t internal_port = 51820;
  std::uint32_t lifetime_seconds = 120;
  int timeout_ms = 1500;

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--discover") == 0) {
      do_discover = true;
    } else if (std::strcmp(argv[i], "--map") == 0 && i + 1 < argc) {
      std::string value = argv[++i];
      const std::size_t colon = value.find(':');
      if (!ParseTransport(colon == std::string::npos ? value : value.substr(0, colon),
                          &transport)) {
        std::fprintf(stderr, "--map wants udp[:PORT] or tcp[:PORT]\n");
        return 1;
      }
      if (colon != std::string::npos) {
        internal_port = static_cast<std::uint16_t>(std::atoi(value.c_str() + colon + 1));
        if (internal_port == 0) {
          std::fprintf(stderr, "--map needs a non-zero port\n");
          return 1;
        }
      }
      do_map = true;
    } else if (std::strcmp(argv[i], "--gateway") == 0 && i + 1 < argc) {
      gateway_text = argv[++i];
    } else if (std::strcmp(argv[i], "--upnp-client") == 0 && i + 1 < argc) {
      upnp_client = argv[++i];
    } else if (std::strcmp(argv[i], "--lifetime") == 0 && i + 1 < argc) {
      lifetime_seconds = static_cast<std::uint32_t>(std::atoi(argv[++i]));
    } else if (std::strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
      timeout_ms = std::atoi(argv[++i]);
    } else {
      std::fprintf(stderr,
                   "usage: %s [--discover] [--map udp|tcp[:port]] [--gateway host[:port]] "
                   "[--upnp-client ipv4] [--lifetime seconds] [--timeout ms]\n",
                   argv[0]);
      return 1;
    }
  }
  if (!do_discover && !do_map) {
    do_discover = true;
  }

  gateway_discovery_options discovery;
  discovery.timeout_ms = timeout_ms;
  if (!gateway_text.empty()) {
    discovery.gateway_override = Endpoint::FromString(gateway_text.c_str(), 5351);
    if (!discovery.gateway_override.valid()) {
      std::fprintf(stderr, "cannot parse gateway %s\n", gateway_text.c_str());
      return 1;
    }
  }

  LoopThread thread("uvpp.example.port_mapping_probe");
  if (thread.Start() != 0) {
    std::fprintf(stderr, "loop thread failed\n");
    return 1;
  }

  Loop* loop = thread.loop();
  std::vector<gateway_device> devices;
  GatewayDiscoveryCache cache;
  {
    std::atomic<int> status{-1};
    std::mutex guard;
    thread.RunInLoopSync([&]() {
      UVPP_GO(thread.loop(), [](Loop* loop, gateway_discovery_options opts,
                                GatewayDiscoveryCache* cache_ptr, std::atomic<int>* done,
                                std::mutex* lock, std::vector<gateway_device>* out) -> Task<void> {
        auto found = co_await DiscoverGatewaysCached(loop, opts, *cache_ptr);
        if (!found) {
          done->store(found.error());
          co_return;
        }
        {
          std::lock_guard<std::mutex> held(*lock);
          *out = std::move(*found);
        }
        done->store(0);
      }(thread.loop(), discovery, &cache, &status, &guard, &devices));
    });
    if (!WaitFor([&] { return status.load() != -1; }, 10s)) {
      std::fprintf(stderr, "discovery timed out\n");
      thread.Stop();
      thread.Join();
      return 2;
    }
    if (status.load() != 0) {
      std::printf("discover: %s\n", uvpp::StrError(status.load()).c_str());
    }
  }

  std::map<mapping_protocol, Endpoint> gateways;
  for (const auto& device : devices) {
    if (device.protocol != mapping_protocol::kUnknown) {
      gateways[device.protocol] = device.gateway.valid() ? device.gateway : Endpoint{};
    }
    std::printf("gateway protocol=%-8s usable=%s address=%s service=%s model=%s "
                "udp=%s tcp=%s ipv4=%s ipv6=%s\n",
                MappingProtocolName(device.protocol), device.usable ? "yes" : "no",
                device.gateway.ToString().c_str(),
                device.service_type.c_str(), device.model_name.c_str(),
                device.supports_udp ? "yes" : "no", device.supports_tcp ? "yes" : "no",
                device.supports_ipv4 ? "yes" : "no", device.supports_ipv6 ? "yes" : "no");
  }
  std::printf("discover: %zu device(s)\n", devices.size());

  if (do_map) {
    port_mapper_options options;
    options.discovery = discovery;
    options.auto_renew = false;  // probe renews explicitly below
    options.upnp_internal_client = upnp_client;
    options.on_mapping_event = [](const mapping_event& event) { PrintEvent(event); };
    options.on_mapping_lost = [](const mapping_lost_event& event) {
      std::printf("lost protocol=%s reason=%d expired=%s\n",
                  MappingProtocolName(event.protocol), event.reason,
                  event.expired ? "yes" : "no");
    };

    const int probe_timeout = timeout_ms;
    port_mapper_backend backend;
    backend.map = [gateways, probe_timeout, loop](mapping_protocol protocol,
                                                  const MappingRequest& request,
                                                  CancelToken token) -> Task<Result<Mapping>> {
      Endpoint gateway;
      const auto it = gateways.find(protocol);
      if (it != gateways.end()) {
        gateway = it->second;
      }
      const auto wait = ProbeTimeout(probe_timeout);
      if (protocol == mapping_protocol::kNatPmp) {
        PmpOptions pmp_options;
        pmp_options.gateway = gateway;
        pmp_options.initial_timeout = wait;
        pmp_options.attempts = 3;
        auto pmp = Pmp::Create(loop, pmp_options);
        if (!pmp) {
          co_return Error(pmp.error());
        }
        co_return co_await (*pmp)->Map(request, token);
      }
      if (protocol == mapping_protocol::kPcp) {
        PcpOptions pcp_options;
        pcp_options.gateway = gateway;
        pcp_options.initial_timeout = wait;
        pcp_options.attempts = 3;
        auto pcp = Pcp::Create(loop, pcp_options);
        if (!pcp) {
          co_return Error(pcp.error());
        }
        co_return co_await (*pcp)->Map(request, token);
      }
      co_return Error(UV_ENOTSUP);
    };
    backend.external_address = [gateways, probe_timeout, loop](
                                   mapping_protocol protocol,
                                   CancelToken token) -> Task<Result<Endpoint>> {
      if (protocol != mapping_protocol::kNatPmp) {
        co_return Error(UV_ENOTSUP);
      }
      Endpoint gateway;
      const auto it = gateways.find(mapping_protocol::kNatPmp);
      if (it != gateways.end()) {
        gateway = it->second;
      }
      PmpOptions pmp_options;
      pmp_options.gateway = gateway;
      pmp_options.initial_timeout = ProbeTimeout(probe_timeout);
      pmp_options.attempts = 3;
      auto pmp = Pmp::Create(loop, pmp_options);
      if (!pmp) {
        co_return Error(pmp.error());
      }
      co_return co_await (*pmp)->ExternalAddress(token);
    };

    std::shared_ptr<PortMapper> mapper;
    std::atomic<int> create_status{-1};
    thread.RunInLoopSync([&]() {
      auto created = PortMapper::Create(thread.loop(), options, backend);
      create_status.store(created ? 0 : created.error());
      if (created) {
        mapper = *created;
      }
    });
    if (create_status.load() != 0 || mapper == nullptr) {
      std::printf("map: create failed (%s)\n", uvpp::StrError(create_status.load()).c_str());
    } else {
      std::atomic<int> map_status{-1};
      std::mutex guard;
      mapping_lease lease;
      thread.RunInLoopSync([&]() {
        UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, Protocol proto,
                                  std::uint16_t port, std::uint32_t lifetime,
                                  std::atomic<int>* done, std::mutex* lock,
                                  mapping_lease* out) -> Task<void> {
          port_mapping_request request;
          request.protocol = proto;
          request.internal_port = port;
          request.lifetime_seconds = lifetime;
          auto mapped = co_await m->Map(request);
          if (!mapped) {
            done->store(mapped.error());
            co_return;
          }
          {
            std::lock_guard<std::mutex> held(*lock);
            *out = *mapped;
          }
          done->store(0);
        }(mapper, transport, internal_port, lifetime_seconds, &map_status, &guard, &lease));
      });
      if (!WaitFor([&] { return map_status.load() != -1; }, 15s)) {
        std::printf("map: timed out\n");
      } else if (map_status.load() != 0) {
        std::printf("map: no mapping (%s)\n", uvpp::StrError(map_status.load()).c_str());
      } else {
        std::printf("map: ok protocol=%s transport=%s internal=%u external=%s port=%u "
                    "lifetime=%u permanent=%s\n",
                    MappingProtocolName(lease.protocol), TransportName(transport),
                    static_cast<unsigned>(lease.mapping.internal_port),
                    lease.external_endpoint.ToString().c_str(),
                    static_cast<unsigned>(lease.mapping.external_port),
                    static_cast<unsigned>(lease.mapping.lifetime_seconds),
                    lease.permanent_lease ? "yes" : "no");
        if (!lease.permanent_lease) {
          std::atomic<int> renew_status{-1};
          thread.RunInLoopSync([&]() {
            UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, std::atomic<int>* done)
                        -> Task<void> {
              auto renewed = co_await m->Renew();
              done->store(renewed ? 0 : renewed.error());
            }(mapper, &renew_status));
          });
          WaitFor([&] { return renew_status.load() != -1; }, 15s);
          std::printf("renew: %s\n", renew_status.load() == 0
                                          ? "ok"
                                          : uvpp::StrError(renew_status.load()).c_str());
        }
      }
      const bool mapped_ok = map_status.load() == 0;
      if (!mapped_ok) {
        std::printf("release: skipped (no active mapping)\n");
      } else {
      std::atomic<int> release_status{-1};
      thread.RunInLoopSync([&]() {
        UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, std::atomic<int>* done)
                    -> Task<void> {
          auto released = co_await m->Release();
          done->store(released ? 0 : released.error());
        }(mapper, &release_status));
      });
      WaitFor([&] { return release_status.load() != -1; }, 10s);
      std::printf("release: %s\n", release_status.load() == 0
                                        ? "ok"
                                        : uvpp::StrError(release_status.load()).c_str());
      }
      const auto stats = mapper->stats();
      std::printf("stats: discoveries=%llu attempts=%llu added=%llu failures=%llu "
                  "renewals=%llu renew_ok=%llu conflicts=%llu circuit_opens=%llu "
                  "lost=%llu deletes=%llu delete_failures=%llu last_error=%d\n",
                  static_cast<unsigned long long>(stats.discoveries),
                  static_cast<unsigned long long>(stats.attempts),
                  static_cast<unsigned long long>(stats.map_success),
                  static_cast<unsigned long long>(stats.map_failures),
                  static_cast<unsigned long long>(stats.renewals),
                  static_cast<unsigned long long>(stats.renew_success),
                  static_cast<unsigned long long>(stats.conflict_retries),
                  static_cast<unsigned long long>(stats.circuit_opens),
                  static_cast<unsigned long long>(stats.lost_events),
                  static_cast<unsigned long long>(stats.deletes),
                  static_cast<unsigned long long>(stats.delete_failures), stats.last_error);
      thread.RunInLoopSync([&]() { mapper.reset(); });
    }
  }

  thread.Stop();
  thread.Join();
  return 0;
}
