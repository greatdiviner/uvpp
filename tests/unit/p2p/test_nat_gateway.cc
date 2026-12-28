// Gateway discovery (NAT-PMP, PCP, SSDP/UPnP) and UPnP discovery codecs.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::Udp;
using uvpp::nat::gateway_device;
using uvpp::nat::gateway_discovery_options;
using uvpp::nat::mapping_protocol;
using uvpp::nat::ParseSsdpResponse;
using uvpp::nat::ParseUpnpDescription;
using uvpp::nat::ResolveUpnpControlUrl;
using uvpp::nat::SelectWanConnectionService;
using uvpp::nat::SsdpBuildMSearch;

std::string MakeUpnpDescription(std::string_view control_url = "/upnp/control/WANIPConn1",
                                std::string_view service_type =
                                    "urn:schemas-upnp-org:service:WANIPConnection:2",
                                std::string_view model_name = "FakeRouter") {
  std::string xml =
      "<?xml version=\"1.0\"?>\n"
      "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
      "  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
      "  <device>\n"
      "    <deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>\n"
      "    <friendlyName>Home &amp; Lab Gateway</friendlyName>\n"
      "    <modelName>" +
      std::string(model_name) +
      "</modelName>\n"
      "    <serviceList>\n"
      "      <service>\n"
      "        <serviceType>urn:schemas-upnp-org:service:Layer3Forwarding:1</serviceType>\n"
      "        <serviceId>urn:upnp-org:serviceId:L3Forwarding1</serviceId>\n"
      "        <controlURL>/ctl/L3F</controlURL>\n"
      "      </service>\n"
      "      <service>\n"
      "        <serviceType>" +
      std::string(service_type) +
      "</serviceType>\n"
      "        <serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId>\n"
      "        <controlURL>" +
      std::string(control_url) +
      "</controlURL>\n"
      "        <eventSubURL>/evt/WANIPConn1</eventSubURL>\n"
      "        <SCPDURL>/scpd/WANIPConn1.xml</SCPDURL>\n"
      "      </service>\n"
      "    </serviceList>\n"
      "  </device>\n"
      "</root>\n";
  return xml;
}

class FakeGatewayUdp {
 public:
  bool Start(LoopThread& thread) {
    bool ok = false;
    thread.RunInLoopSync([&]() {
      int rc = 0;
      auto socket = Udp::Create(thread.loop(), &rc);
      if (!socket) {
        return;
      }
      if (socket->Bind(Endpoint::LoopbackIpv4(0)) < 0) {
        return;
      }
      socket_ = socket;
      local_ = socket->Local();
      const int started =
          socket->RecvStart([this](int status, const Endpoint& from, std::string_view data) {
            if (status != 0 || !socket_) {
              return;
            }
            std::string reply;
            if (data.size() == 2 && static_cast<unsigned char>(data[0]) == 0 &&
                static_cast<unsigned char>(data[1]) == 0) {
              // NAT-PMP address reply: version 0, opcode 0x80, result 0, epoch, IP.
              static const unsigned char pmp[] = {0x00, 0x80, 0x00, 0x00, 0x00, 0x00,
                                                  0x00, 0x01, 203,  0,    113,  7};
              reply.assign(reinterpret_cast<const char*>(pmp), sizeof(pmp));
              pmp_requests_.fetch_add(1);
            } else if (data.size() >= 24 && static_cast<unsigned char>(data[0]) == 2 &&
                       static_cast<unsigned char>(data[1]) == 0) {
              // PCP ANNOUNCE response: version 2, R=1 opcode=0, result 0,
              // lifetime 0, IPv4-mapped client address 127.0.0.1.
              reply.assign(24, '\0');
              reply[0] = static_cast<char>(2);
              reply[1] = static_cast<char>(0x80);
              reply[10] = static_cast<char>(0xFF);
              reply[11] = static_cast<char>(0xFF);
              reply[12] = 127;
              reply[15] = 1;
              pcp_requests_.fetch_add(1);
            }
            if (!reply.empty()) {
              (void)socket_->TrySend(from, reply);
            }
          });
      if (started == 0) {
        ok = true;
      }
    });
    return ok;
  }
  void Stop(LoopThread& thread) {
    thread.RunInLoopSync([&]() {
      if (socket_) {
        socket_->RecvStop();
        socket_.reset();
      }
    });
  }
  Endpoint endpoint() const { return local_; }
  int pmp_requests() const { return pmp_requests_.load(); }
  int pcp_requests() const { return pcp_requests_.load(); }

 private:
  std::shared_ptr<Udp> socket_;
  Endpoint local_;
  std::atomic<int> pmp_requests_{0};
  std::atomic<int> pcp_requests_{0};
};

struct HttpServerState {
  std::shared_ptr<Tcp> listener;
  std::shared_ptr<Tcp> connection;
  std::string response;
  std::string request;
  int requests = 0;
};

class FakeDescriptionServer {
 public:
  bool Start(LoopThread& thread, std::string body, std::shared_ptr<HttpServerState>* out) {
    state_ = std::make_shared<HttpServerState>();
    state_->response = "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    bool ok = false;
    thread.RunInLoopSync([&]() {
      int rc = 0;
      auto listener = Tcp::Create(thread.loop(), &rc);
      if (!listener) {
        return;
      }
      if (listener->Bind(Endpoint::LoopbackIpv4(0)) < 0) {
        return;
      }
      if (listener->Listen(8, [state = state_](int status,
                                               std::shared_ptr<Tcp> conn) {
            if (status < 0 || !conn) {
              return;
            }
            state->connection = conn;  // keep the accepted handle alive until Stop()
            std::weak_ptr<Tcp> weak = conn;
            auto buffer = std::make_shared<std::string>();
            conn->ReadStart([state, weak, buffer](int read_status, std::string_view data) {
              if (read_status < 0) {
                return;
              }
              buffer->append(data);
              if (buffer->find("\r\n\r\n") == std::string::npos) {
                return;
              }
              state->request = *buffer;
              state->requests++;
              auto locked = weak.lock();
              if (!locked) {
                return;
              }
              locked->ReadStop();
              locked->Write(state->response, [weak](int) {
                if (auto done = weak.lock()) {
                  done->Close();
                }
              });
            });
          }) < 0) {
        return;
      }
      state_->listener = listener;
      ok = true;
    });
    if (out != nullptr) {
      *out = state_;
    }
    return ok;
  }
  Endpoint endpoint() const {
    return state_ && state_->listener ? state_->listener->Local() : Endpoint{};
  }
  void Stop(LoopThread& thread) {
    thread.RunInLoopSync([&]() {
      if (state_) {
        state_->connection.reset();
        state_->listener.reset();
      }
    });
  }

 private:
  std::shared_ptr<HttpServerState> state_;
};

class FakeSsdpServer {
 public:
  bool Start(LoopThread& thread, std::string location) {
    bool ok = false;
    thread.RunInLoopSync([&]() {
      int rc = 0;
      auto socket = Udp::Create(thread.loop(), &rc);
      if (!socket) {
        return;
      }
      if (socket->Bind(Endpoint::LoopbackIpv4(0)) < 0) {
        return;
      }
      socket_ = socket;
      local_ = socket->Local();
      const std::string reply =
          "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\nLOCATION: " + location +
          "\r\nST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
          "USN: uuid:test::urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
      const int started =
          socket->RecvStart([this, reply](int status, const Endpoint& from,
                                          std::string_view data) {
            if (status != 0 || !socket_) {
              return;
            }
            if (data.find("M-SEARCH") != std::string_view::npos) {
              requests_.fetch_add(1);
              (void)socket_->TrySend(from, reply);
            }
          });
      if (started == 0) {
        ok = true;
      }
    });
    return ok;
  }
  void Stop(LoopThread& thread) {
    thread.RunInLoopSync([&]() {
      if (socket_) {
        socket_->RecvStop();
        socket_.reset();
      }
    });
  }
  Endpoint endpoint() const { return local_; }
  int requests() const { return requests_.load(); }

 private:
  std::shared_ptr<Udp> socket_;
  Endpoint local_;
  std::atomic<int> requests_{0};
};

}  // namespace

UVPP_TEST(nat_gateway, upnp_codecs_xml_limits_and_service_selection) {
  const std::string msearch = SsdpBuildMSearch();
  CHECK_TRUE(msearch.find("M-SEARCH * HTTP/1.1\r\n") == 0);
  CHECK_TRUE(msearch.find("HOST: 239.255.255.250:1900\r\n") != std::string::npos);
  CHECK_TRUE(msearch.find("MAN: \"ssdp:discover\"\r\n") != std::string::npos);
  CHECK_TRUE(msearch.find("ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n") !=
             std::string::npos);

  auto ssdp = ParseSsdpResponse(
      "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\n"
      "location: http://192.168.1.1:5000/desc.xml\r\n"
      "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
      "USN: uuid:1234\r\n\r\n");
  CHECK_TRUE(ssdp.has_value());
  CHECK_TRUE(ssdp->valid);
  CHECK_EQ(ssdp->status_code, 200);
  CHECK_TRUE(ssdp->location == "http://192.168.1.1:5000/desc.xml");
  auto bad_status = ParseSsdpResponse("HTTP/1.1 404 Not Found\r\nLOCATION: http://x/\r\n\r\n");
  CHECK_TRUE(bad_status.has_value());
  CHECK_TRUE(!bad_status->valid);
  auto no_location = ParseSsdpResponse("HTTP/1.1 200 OK\r\nST: x\r\n\r\n");
  CHECK_TRUE(no_location.has_value());
  CHECK_TRUE(!no_location->valid);
  CHECK_TRUE(!ParseSsdpResponse("NOT HTTP\r\n").has_value());
  CHECK_TRUE(!ParseSsdpResponse("HTTP/1.1 200 OK\r\nBrokenHeader\r\n\r\n").has_value());

  auto xml = MakeUpnpDescription("/upnp/control/WANIPConn1",
                                 "urn:schemas-upnp-org:service:WANIPConnection:2");
  auto parsed = ParseUpnpDescription(xml);
  CHECK_TRUE(parsed.has_value());
  CHECK_TRUE(parsed->friendly_name == "Home & Lab Gateway");
  CHECK_TRUE(parsed->model_name == "FakeRouter");
  CHECK_EQ(parsed->services.size(), std::size_t{2});
  const auto* service = SelectWanConnectionService(*parsed);
  CHECK_TRUE(service != nullptr);
  CHECK_TRUE(service->control_url == "/upnp/control/WANIPConn1");
  auto control = ResolveUpnpControlUrl("http://192.168.1.1:5000/desc.xml", service->control_url);
  CHECK_TRUE(control.has_value());
  CHECK_TRUE((*control).scheme == "http");
  CHECK_TRUE((*control).host == "192.168.1.1");
  CHECK_EQ((*control).EffectivePort(), 5000);
  CHECK_TRUE((*control).Target() == "/upnp/control/WANIPConn1");
  CHECK_TRUE(!ResolveUpnpControlUrl("http://192.168.1.1:5000/desc.xml",
                                    "http://10.0.0.2:5000/ctl")
                  .has_value());
  CHECK_TRUE(!ResolveUpnpControlUrl("http://192.168.1.1:5000/desc.xml",
                                    "https://192.168.1.1:5001/ctl")
                  .has_value());

  // WANIPConnection:2 outranks WANIPConnection:1 / WANPPPConnection:1 even when
  // the latter appear earlier in the service list.
  auto mixed = ParseUpnpDescription(
      "<root><device><modelName>R</modelName><serviceList>"
      "<service><serviceType>urn:schemas-upnp-org:service:WANPPPConnection:1</serviceType>"
      "<controlURL>/ppp</controlURL></service>"
      "<service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
      "<controlURL>/ip1</controlURL></service>"
      "<service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:2</serviceType>"
      "<controlURL>/ip2</controlURL></service>"
      "</serviceList></device></root>");
  CHECK_TRUE(mixed.has_value());
  CHECK_TRUE(SelectWanConnectionService(*mixed) != nullptr);
  CHECK_TRUE(SelectWanConnectionService(*mixed)->control_url == "/ip2");

  // Security / parser limits: DOCTYPE/ENTITY, DTD, unbalanced tags, depth and size.
  CHECK_TRUE(!ParseUpnpDescription(
                  "<!DOCTYPE root [<!ENTITY xxe SYSTEM \"file:///etc/passwd\">]><root/>")
                  .has_value());
  CHECK_TRUE(!ParseUpnpDescription("<root><device></root>").has_value());
  CHECK_TRUE(!ParseUpnpDescription("<root><a><b></a></b></root>").has_value());
  CHECK_TRUE(!ParseUpnpDescription(std::string(65 * 1024, 'x')).has_value());
  uvpp::nat::upnp_parse_limits tight;
  tight.max_depth = 4;
  CHECK_TRUE(!ParseUpnpDescription("<a><b><c><d><e/></d></c></b></a>", tight).has_value());
  tight = {};
  tight.max_elements = 2;
  CHECK_TRUE(!ParseUpnpDescription("<a><b/><c/></a>", tight).has_value());
}

UVPP_TEST(nat_gateway, discover_nat_pmp_and_pcp_concurrently) {
  LoopThread thread("uvpp.gateway.nat");
  CHECK_EQ(thread.Start(), 0);
  FakeGatewayUdp gateway;
  CHECK_TRUE(gateway.Start(thread));

  gateway_discovery_options options;
  options.gateway_override = gateway.endpoint();
  options.enable_upnp = false;
  options.timeout_ms = 1000;

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<std::vector<gateway_device>> devices;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](LoopThread& loop_thread, gateway_discovery_options opts,
                              uvpp_test::Guarded<std::vector<gateway_device>>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await uvpp::nat::DiscoverGateways(loop_thread.loop(), opts);
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](std::vector<gateway_device>& slot) { slot = std::move(*result); });
      *st = 0;
    }(thread, options, &devices, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);
  const auto found = devices.with([](const std::vector<gateway_device>& v) { return v; });
  CHECK_EQ(found.size(), std::size_t{2});
  CHECK_TRUE(found[0].protocol == mapping_protocol::kNatPmp);
  CHECK_EQ(found[0].priority, 10);
  CHECK_TRUE(found[0].usable);
  CHECK_TRUE(found[0].supports_udp && found[0].supports_tcp);
  CHECK_TRUE(found[0].gateway == gateway.endpoint());
  CHECK_TRUE(found[0].discovered_at_ns > 0);
  CHECK_TRUE(found[1].protocol == mapping_protocol::kPcp);
  CHECK_EQ(found[1].priority, 20);
  CHECK_TRUE(found[1].usable);
  CHECK_TRUE(found[1].gateway == gateway.endpoint());
  CHECK_TRUE(std::string(uvpp::nat::MappingProtocolName(found[0].protocol)) == "nat_pmp");
  CHECK_TRUE(std::string(uvpp::nat::MappingProtocolName(found[1].protocol)) == "pcp");
  CHECK_TRUE(std::string(uvpp::nat::MappingProtocolName(mapping_protocol::kUpnpIgd)) ==
             "upnp_igd");
  CHECK_EQ(gateway.pmp_requests(), 1);
  CHECK_EQ(gateway.pcp_requests(), 1);

  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat_gateway, discover_ssdp_upnp_fetches_description_and_validates_location) {
  LoopThread thread("uvpp.gateway.upnp");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<HttpServerState> http_state;
  FakeDescriptionServer http;
  CHECK_TRUE(http.Start(thread, MakeUpnpDescription(), &http_state));
  CHECK_TRUE(http_state != nullptr);
  const Endpoint http_ep = http.endpoint();
  CHECK_TRUE(http_ep.valid());

  FakeSsdpServer ssdp;
  const std::string location =
      "http://127.0.0.1:" + std::to_string(http_ep.port()) + "/desc.xml";
  CHECK_TRUE(ssdp.Start(thread, location));

  gateway_discovery_options options;
  options.enable_nat_pmp = false;
  options.enable_pcp = false;
  options.enable_upnp = true;
  options.ssdp_target = ssdp.endpoint();
  options.timeout_ms = 1500;

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<std::vector<gateway_device>> devices;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](LoopThread& loop_thread, gateway_discovery_options opts,
                              uvpp_test::Guarded<std::vector<gateway_device>>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await uvpp::nat::DiscoverGateways(loop_thread.loop(), opts);
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](std::vector<gateway_device>& slot) { slot = std::move(*result); });
      *st = 0;
    }(thread, options, &devices, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);
  const auto found = devices.with([](const std::vector<gateway_device>& v) { return v; });
  CHECK_EQ(found.size(), std::size_t{1});
  CHECK_TRUE(found[0].protocol == mapping_protocol::kUpnpIgd);
  CHECK_EQ(found[0].priority, 100);
  CHECK_TRUE(found[0].usable);
  CHECK_TRUE(found[0].model_name == "FakeRouter");
  CHECK_TRUE(found[0].service_type == "urn:schemas-upnp-org:service:WANIPConnection:2");
  CHECK_TRUE(found[0].control_endpoint.port() == http_ep.port());
  CHECK_TRUE(found[0].control_url == "/upnp/control/WANIPConn1");
  CHECK_EQ(ssdp.requests(), 1);
  CHECK_TRUE(http_state->request.find("GET /desc.xml HTTP/1.1\r\n") == 0);
  CHECK_EQ(http_state->requests, 1);

  // Cross-host LOCATION must be rejected without even contacting the other host.
  const Endpoint old_endpoint = ssdp.endpoint();
  ssdp.Stop(thread);
  FakeSsdpServer evil;
  CHECK_TRUE(evil.Start(thread, "http://localhost:" + std::to_string(http_ep.port()) + "/x"));
  gateway_discovery_options reject_options = options;
  reject_options.ssdp_target = evil.endpoint();
  reject_options.timeout_ms = 1500;
  uvpp_test::Cell<int> reject_status{-1};
  uvpp_test::Guarded<std::vector<gateway_device>> rejected;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](LoopThread& loop_thread, gateway_discovery_options opts,
                              uvpp_test::Guarded<std::vector<gateway_device>>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await uvpp::nat::DiscoverGateways(loop_thread.loop(), opts);
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](std::vector<gateway_device>& slot) { slot = std::move(*result); });
      *st = 0;
    }(thread, reject_options, &rejected, &reject_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return reject_status.get() != -1; }, 5s));
  CHECK_EQ(reject_status.get(), 0);
  const auto none = rejected.with([](const std::vector<gateway_device>& v) { return v; });
  CHECK_EQ(none.size(), std::size_t{0});
  CHECK_EQ(http_state->requests, 1);  // rejected before HTTP GET
  (void)old_endpoint;

  evil.Stop(thread);
  http.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat_gateway, discovery_validates_arguments_and_handles_no_probes) {
  LoopThread thread("uvpp.gateway.args");
  CHECK_EQ(thread.Start(), 0);
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<std::vector<gateway_device>> devices;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](LoopThread& loop_thread,
                              uvpp_test::Guarded<std::vector<gateway_device>>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto bad_timeout = co_await uvpp::nat::DiscoverGateways(
          loop_thread.loop(), gateway_discovery_options{.timeout_ms = 0});
      if (bad_timeout || bad_timeout.error() != UV_EINVAL) {
        *st = bad_timeout ? -1 : bad_timeout.error();
        co_return;
      }
      gateway_discovery_options none;
      none.enable_nat_pmp = false;
      none.enable_pcp = false;
      none.enable_upnp = false;
      auto result = co_await uvpp::nat::DiscoverGateways(loop_thread.loop(), none);
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](std::vector<gateway_device>& slot) { slot = std::move(*result); });
      *st = 0;
    }(thread, &devices, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(devices.with([](const std::vector<gateway_device>& v) { return v.size(); }),
           std::size_t{0});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat_gateway, cache_ttl_negative_and_network_invalidation) {
  using uvpp::nat::GatewayDiscoveryCache;
  using uvpp::nat::gateway_cache_options;
  using uvpp::nat::DiscoverGatewaysCached;

  gateway_cache_options cache_opts;
  cache_opts.positive_ttl_ns = 1000;
  cache_opts.negative_ttl_ns = 500;
  GatewayDiscoveryCache cache(cache_opts);
  CHECK_EQ(cache.options().positive_ttl_ns, std::uint64_t{1000});
  const std::uint64_t t0 = 10'000;
  std::vector<gateway_device> out;
  CHECK_TRUE(!cache.Lookup(t0, &out));

  cache.RecordFailure(mapping_protocol::kNatPmp, t0);
  CHECK_TRUE(cache.HasRecentFailure(mapping_protocol::kNatPmp, t0 + 1));
  CHECK_TRUE(cache.HasRecentFailure(mapping_protocol::kNatPmp, t0 + 499));
  CHECK_TRUE(!cache.HasRecentFailure(mapping_protocol::kNatPmp, t0 + 500));
  CHECK_TRUE(!cache.HasRecentFailure(mapping_protocol::kPcp, t0 + 1));
  cache.RecordSuccess(mapping_protocol::kNatPmp);
  CHECK_TRUE(!cache.HasRecentFailure(mapping_protocol::kNatPmp, t0 + 1));

  gateway_device dev;
  dev.protocol = mapping_protocol::kNatPmp;
  dev.priority = 10;
  dev.usable = true;
  cache.Store({dev}, t0);
  CHECK_TRUE(cache.Lookup(t0 + 999, &out));
  CHECK_EQ(out.size(), std::size_t{1});
  CHECK_TRUE(out[0].protocol == mapping_protocol::kNatPmp);
  CHECK_TRUE(!cache.Lookup(t0 + 1000, &out));

  cache.RecordFailure(mapping_protocol::kUpnpIgd, t0 + 10);
  cache.InvalidateOnNetworkChange(t0 + 20);
  CHECK_EQ(cache.network_generation(), std::uint64_t{1});
  CHECK_EQ(cache.last_invalidation_ns(), t0 + 20);
  CHECK_TRUE(!cache.Lookup(t0 + 21, &out));
  CHECK_TRUE(!cache.HasRecentFailure(mapping_protocol::kUpnpIgd, t0 + 21));
  cache.Store({dev}, t0 + 30);
  cache.Clear();
  CHECK_TRUE(!cache.Lookup(t0 + 31, &out));

  // End-to-end cached discovery: second call is a cache hit; invalidation
  // forces a fresh round of probes.
  LoopThread thread("uvpp.gateway.cache");
  CHECK_EQ(thread.Start(), 0);
  FakeGatewayUdp gateway;
  CHECK_TRUE(gateway.Start(thread));
  gateway_discovery_options options;
  options.gateway_override = gateway.endpoint();
  options.enable_upnp = false;
  options.timeout_ms = 1000;
  GatewayDiscoveryCache live_cache;
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<int> sizes;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](LoopThread& loop_thread, gateway_discovery_options opts,
                              GatewayDiscoveryCache* cache_ptr,
                              uvpp_test::Guarded<int>* size_out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto r1 = co_await DiscoverGatewaysCached(loop_thread.loop(), opts, *cache_ptr);
      if (!r1) {
        *st = r1.error();
        co_return;
      }
      auto r2 = co_await DiscoverGatewaysCached(loop_thread.loop(), opts, *cache_ptr);
      if (!r2) {
        *st = r2.error();
        co_return;
      }
      const std::uint64_t now = uvpp::clock::uptime_ns().value_or(0);
      cache_ptr->InvalidateOnNetworkChange(now);
      auto r3 = co_await DiscoverGatewaysCached(loop_thread.loop(), opts, *cache_ptr);
      if (!r3) {
        *st = r3.error();
        co_return;
      }
      size_out->with([&](int& slot) {
        slot = (r1->size() == 2 && r2->size() == 2 && r3->size() == 2) ? 2 : -1;
      });
      *st = 0;
    }(thread, options, &live_cache, &sizes, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(sizes.with([](const int& v) { return v; }), 2);
  CHECK_EQ(gateway.pmp_requests(), 2);
  CHECK_EQ(gateway.pcp_requests(), 2);
  CHECK_EQ(live_cache.network_generation(), std::uint64_t{1});
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}
