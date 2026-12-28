// v5.23.0: UPnP IGD SOAP client, unified PortMapper state machine and
// p2p::Socket::MapPortAuto / ReleasePortMapping on the main UDP socket.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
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
using uvpp::Result;
using uvpp::Error;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::Udp;
using namespace uvpp::nat;

std::string SoapOk(std::string_view action, std::string_view inner = {}) {
  const std::string service = "urn:schemas-upnp-org:service:WANIPConnection:2";
  return "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\nConnection: close\r\n\r\n"
         "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
         "<s:Body><u:" +
         std::string(action) + "Response xmlns:u=\"" + service + "\">" + std::string(inner) +
         "</u:" + std::string(action) + "Response></s:Body></s:Envelope>";
}

std::string SoapFault(int code, std::string_view description = "Error") {
  return "HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/xml\r\nConnection: close\r\n\r\n"
         "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
         "<s:Body><s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring>"
         "<detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>" +
         std::to_string(code) + "</errorCode><errorDescription>" + std::string(description) +
         "</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>";
}

std::string SoapActionOf(std::string_view request) {
  const std::size_t at = request.find("SOAPACTION:");
  if (at == std::string_view::npos) {
    return {};
  }
  const std::size_t hash = request.find('#', at);
  if (hash == std::string_view::npos) {
    return {};
  }
  const std::size_t quote = request.find('"', hash);
  if (quote == std::string_view::npos) {
    return {};
  }
  return std::string(request.substr(hash + 1, quote - hash - 1));
}

std::string HttpBodyOf(std::string_view request) {
  const std::size_t end = request.find("\r\n\r\n");
  return end == std::string_view::npos ? std::string() : std::string(request.substr(end + 4));
}

class FakeSoapServer {
 public:
  using Handler = std::function<std::string(const std::string& request)>;

  bool Start(LoopThread& thread, Handler handler) {
    handler_ = std::move(handler);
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
      listener_ = listener;
      endpoint_ = listener->Local();
      const int accepted = listener->Listen(16, [this](int status, std::shared_ptr<Tcp> conn) {
        if (status < 0 || !conn) {
          return;
        }
        {
          std::lock_guard<std::mutex> lock(mutex_);
          connections_.push_back(conn);
        }
        auto buffer = std::make_shared<std::string>();
        std::weak_ptr<Tcp> weak = conn;
        conn->ReadStart([this, weak, buffer](int read_status, std::string_view data) {
          auto connection = weak.lock();
          if (!connection || read_status < 0) {
            return;
          }
          buffer->append(data);
          const std::size_t end = buffer->find("\r\n\r\n");
          if (end == std::string::npos) {
            return;
          }
          std::size_t content_length = 0;
          const std::size_t length_at = buffer->find("Content-Length:");
          if (length_at != std::string::npos) {
            content_length = static_cast<std::size_t>(std::atoi(buffer->c_str() + length_at + 15));
          }
          if (buffer->size() < end + 4 + content_length) {
            return;
          }
          connection->ReadStop();
          {
            std::lock_guard<std::mutex> lock(mutex_);
            requests_.push_back(*buffer);
          }
          const std::string response = handler_ ? handler_(*buffer) : std::string();
          if (!response.empty()) {
            connection->Write(response, [connection](int) { connection->Close(); });
          }
        });
      });
      if (accepted >= 0) {
        ok = true;
      }
    });
    return ok;
  }

  Endpoint endpoint() const { return endpoint_; }
  std::vector<std::string> requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
  }
  std::size_t request_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_.size();
  }

  void Stop(LoopThread& thread) {
    thread.RunInLoopSync([this]() {
      std::lock_guard<std::mutex> lock(mutex_);
      connections_.clear();
      listener_.reset();
    });
  }

 private:
  mutable std::mutex mutex_;
  Handler handler_;
  std::shared_ptr<Tcp> listener_;
  Endpoint endpoint_;
  std::vector<std::shared_ptr<Tcp>> connections_;
  std::vector<std::string> requests_;
};

struct LeaseOutcome {
  int error = 0;
  mapping_lease lease;
};

LeaseOutcome RunMap(LoopThread& thread, PortMapper* mapper, port_mapping_request request) {
  uvpp_test::Cell<int> status{-1};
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
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  LeaseOutcome outcome;
  outcome.error = status.get();
  if (outcome.error == 0) {
    outcome.lease = lease.with([](const mapping_lease& l) { return l; });
  }
  return outcome;
}

LeaseOutcome RunRenew(LoopThread& thread, PortMapper* mapper) {
  uvpp_test::Cell<int> status{-1};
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
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  LeaseOutcome outcome;
  outcome.error = status.get();
  if (outcome.error == 0) {
    outcome.lease = lease.with([](const mapping_lease& l) { return l; });
  }
  return outcome;
}

int RunRelease(LoopThread& thread, PortMapper* mapper) {
  uvpp_test::Cell<int> status{-2};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](PortMapper* m, uvpp_test::Cell<int>* st) -> Task<void> {
      auto result = co_await m->Release();
      *st = result ? 0 : result.error();
    }(mapper, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -2; }, 5s));
  return status.get();
}

gateway_device Device(mapping_protocol protocol, Endpoint gateway = {}) {
  gateway_device device;
  device.protocol = protocol;
  device.usable = true;
  device.gateway = gateway;
  device.priority = protocol == mapping_protocol::kNatPmp ? 10
                    : protocol == mapping_protocol::kPcp  ? 20
                                                          : 100;
  return device;
}

struct FakeMapState {
  std::mutex mutex;
  int pcp_calls = 0;
  int pmp_calls = 0;
  std::uint16_t last_internal_port = 0;
  std::uint32_t last_lifetime = 0;
  std::vector<std::uint32_t> lifetimes;
};

}  // namespace

UVPP_TEST(port_mapper, upnp_soap_codecs_and_fault_mapping) {
  CHECK_TRUE(std::string(UpnpErrorName(718)) == "ConflictInMappingEntry");
  CHECK_TRUE(std::string(UpnpErrorName(725)) == "OnlyPermanentLeasesSupported");
  CHECK_EQ(MapUpnpError(718), UV_EADDRINUSE);
  CHECK_EQ(MapUpnpError(725), UV_ENOTSUP);
  CHECK_EQ(MapUpnpError(714), UV_ENOENT);
  CHECK_EQ(MapUpnpError(401), UV_ENOSYS);
  CHECK_EQ(MapUpnpError(501), UV_EIO);

  const std::string service = "urn:schemas-upnp-org:service:WANIPConnection:2";
  CHECK_TRUE(UpnpSoapActionValue(service, "AddPortMapping") == service + "#AddPortMapping");
  upnp_port_mapping_request req;
  req.protocol = Protocol::kTcp;
  req.external_port = 40000;
  req.internal_port = 51820;
  req.internal_client = "192.168.1.20";
  req.remote_host = "";
  req.description = "a & b <p2p>";
  req.lease_seconds = 3600;
  const std::string args = UpnpBuildAddPortMappingArgs(req);
  CHECK_TRUE(args.find("<NewProtocol>TCP</NewProtocol>") != std::string::npos);
  CHECK_TRUE(args.find("<NewExternalPort>40000</NewExternalPort>") != std::string::npos);
  CHECK_TRUE(args.find("<NewInternalPort>51820</NewInternalPort>") != std::string::npos);
  CHECK_TRUE(args.find("<NewInternalClient>192.168.1.20</NewInternalClient>") != std::string::npos);
  CHECK_TRUE(args.find("a &amp; b &lt;p2p&gt;") != std::string::npos);
  CHECK_TRUE(args.find("<NewLeaseDuration>3600</NewLeaseDuration>") != std::string::npos);
  const std::string envelope = UpnpBuildSoapEnvelope(service, "AddPortMapping", args);
  CHECK_TRUE(envelope.find("<u:AddPortMapping xmlns:u=\"" + service + "\">") !=
             std::string::npos);
  CHECK_TRUE(envelope.find(args) != std::string::npos);
  CHECK_TRUE(UpnpBuildDeletePortMappingArgs(Protocol::kUdp, 40000, "")
                 .find("<NewProtocol>UDP</NewProtocol>") != std::string::npos);
  CHECK_TRUE(UpnpBuildGetGenericPortMappingArgs(7)
                 .find("<NewPortMappingIndex>7</NewPortMappingIndex>") != std::string::npos);

  const std::string fault = SoapFault(718, "ConflictInMappingEntry");
  const upnp_soap_fault parsed = ParseUpnpSoapFault(fault);
  CHECK_EQ(parsed.error, UV_EADDRINUSE);
  CHECK_EQ(parsed.upnp_code, 718);
  CHECK_TRUE(parsed.description == "ConflictInMappingEntry");
  CHECK_EQ(ParseUpnpSoapFault(SoapOk("AddPortMapping")).error, 0);

  auto ip = ParseUpnpExternalIpResponse(
      SoapOk("GetExternalIPAddress", "<NewExternalIPAddress>203.0.113.7</NewExternalIPAddress>"));
  CHECK_TRUE(ip.has_value());
  CHECK_TRUE((*ip).ToString() == "203.0.113.7:0");
  CHECK_TRUE(!ParseUpnpExternalIpResponse("<x><NewExternalIPAddress>nope</NewExternalIPAddress></x>")
                  .has_value());
  auto entry = ParseUpnpMappingEntryResponse(
      "<r><NewRemoteHost></NewRemoteHost><NewExternalPort>40000</NewExternalPort>"
      "<NewProtocol>TCP</NewProtocol><NewInternalPort>51820</NewInternalPort>"
      "<NewInternalClient>192.168.1.20</NewInternalClient><NewEnabled>1</NewEnabled>"
      "<NewPortMappingDescription>uvpp</NewPortMappingDescription>"
      "<NewLeaseDuration>3600</NewLeaseDuration></r>");
  CHECK_TRUE(entry.has_value());
  CHECK_TRUE(entry->protocol == Protocol::kTcp);
  CHECK_EQ(entry->external_port, 40000);
  CHECK_EQ(entry->internal_port, 51820);
  CHECK_EQ(entry->lease_seconds, 3600u);
  CHECK_TRUE(entry->enabled);
  CHECK_TRUE(!ParseUpnpMappingEntryResponse("<r><NewProtocol>TCP</NewProtocol></r>").has_value());
}

UVPP_TEST(port_mapper, upnp_igd_client_actions_and_timeout) {
  LoopThread thread("uvpp.port_mapper.upnp");
  CHECK_EQ(thread.Start(), 0);
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, [](const std::string& request) -> std::string {
    const std::string action = SoapActionOf(request);
    if (action == "GetExternalIPAddress") {
      return SoapOk(action, "<NewExternalIPAddress>203.0.113.7</NewExternalIPAddress>");
    }
    if (action == "GetSpecificPortMappingEntry") {
      return SoapOk(action,
                    "<NewInternalPort>51820</NewInternalPort>"
                    "<NewInternalClient>192.168.1.20</NewInternalClient>"
                    "<NewEnabled>1</NewEnabled><NewPortMappingDescription>uvpp</NewPortMappingDescription>"
                    "<NewLeaseDuration>1800</NewLeaseDuration>");
    }
    if (action == "GetGenericPortMappingEntry") {
      return SoapOk(action,
                    "<NewRemoteHost></NewRemoteHost><NewExternalPort>40001</NewExternalPort>"
                    "<NewProtocol>UDP</NewProtocol><NewInternalPort>51820</NewInternalPort>"
                    "<NewInternalClient>192.168.1.20</NewInternalClient><NewEnabled>1</NewEnabled>"
                    "<NewPortMappingDescription>uvpp</NewPortMappingDescription>"
                    "<NewLeaseDuration>1800</NewLeaseDuration>");
    }
    return SoapOk(action);
  }));

  upnp_igd_options options;
  options.control_endpoint = server.endpoint();
  options.control_url = "/ctl/WANIPConnection";
  options.timeout_ms = 500;
  std::shared_ptr<UpnpIgd> igd;
  thread.RunInLoopSync([&]() {
    auto created = UpnpIgd::Create(thread.loop(), options);
    CHECK_TRUE(created.has_value());
    if (created) {
      igd = *created;
    }
  });
  CHECK_TRUE(igd != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<Endpoint> external;
  uvpp_test::Guarded<upnp_mapping_entry> generic;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<UpnpIgd> client,
                              uvpp_test::Guarded<Endpoint>* ext,
                              uvpp_test::Guarded<upnp_mapping_entry>* gen,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto ip = co_await client->GetExternalIPAddress();
      if (!ip) {
        *st = ip.error();
        co_return;
      }
      ext->with([&](Endpoint& slot) { slot = *ip; });
      upnp_port_mapping_request req;
      req.protocol = Protocol::kUdp;
      req.external_port = 40000;
      req.internal_port = 51820;
      req.internal_client = "192.168.1.20";
      req.description = "uvpp";
      req.lease_seconds = 1800;
      auto added = co_await client->AddPortMapping(req);
      if (!added) {
        *st = added.error();
        co_return;
      }
      auto specific = co_await client->GetSpecificPortMappingEntry(Protocol::kUdp, 40000);
      if (!specific) {
        *st = specific.error();
        co_return;
      }
      auto got = co_await client->GetGenericPortMappingEntry(0);
      if (!got) {
        *st = got.error();
        co_return;
      }
      gen->with([&](upnp_mapping_entry& slot) { slot = *got; });
      auto deleted = co_await client->DeletePortMapping(Protocol::kUdp, 40000);
      if (!deleted) {
        *st = deleted.error();
        co_return;
      }
      *st = 0;
    }(igd, &external, &generic, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_TRUE(external.with([](const Endpoint& e) { return e.ToString(); }) == "203.0.113.7:0");
  CHECK_EQ(generic.with([](const upnp_mapping_entry& e) { return e.external_port; }), 40001);
  const auto requests = server.requests();
  CHECK_EQ(requests.size(), std::size_t{5});
  CHECK_TRUE(requests[0].find("POST /ctl/WANIPConnection HTTP/1.1\r\n") == 0);
  CHECK_TRUE(requests[0].find("SOAPACTION: \"urn:schemas-upnp-org:service:WANIPConnection:2#"
                              "GetExternalIPAddress\"") != std::string::npos);
  CHECK_TRUE(requests[1].find("<NewExternalPort>40000</NewExternalPort>") != std::string::npos);
  CHECK_TRUE(requests[1].find("<NewInternalClient>192.168.1.20</NewInternalClient>") !=
             std::string::npos);
  CHECK_TRUE(requests[2].find("<u:GetSpecificPortMappingEntry") != std::string::npos);
  CHECK_TRUE(requests[3].find("<NewPortMappingIndex>0</NewPortMappingIndex>") != std::string::npos);
  CHECK_TRUE(requests[4].find("<u:DeletePortMapping") != std::string::npos);

  // SOAP fault mapping and malformed reply rejection.
  FakeSoapServer faults;
  int fault_kind = 0;
  CHECK_TRUE(faults.Start(thread, [&](const std::string& request) -> std::string {
    const std::string action = SoapActionOf(request);
    if (fault_kind == 0) {
      return SoapFault(718, "ConflictInMappingEntry");
    }
    if (fault_kind == 1) {
      return SoapFault(401, "InvalidAction");
    }
    if (fault_kind == 2) {
      return "<not-a-fault>";
    }
    return SoapOk(action);
  }));
  upnp_igd_options fault_opts = options;
  fault_opts.control_endpoint = faults.endpoint();
  std::shared_ptr<UpnpIgd> fault_client;
  thread.RunInLoopSync([&]() {
    auto created = UpnpIgd::Create(thread.loop(), fault_opts);
    if (created) {
      fault_client = *created;
    }
  });
  CHECK_TRUE(fault_client != nullptr);
  for (int kind = 0; kind < 3; ++kind) {
    fault_kind = kind;
    uvpp_test::Cell<int> err{-1};
    thread.RunInLoopSync([&]() {
      UVPP_GO(thread.loop(), [](std::shared_ptr<UpnpIgd> client, uvpp_test::Cell<int>* st) -> Task<void> {
        upnp_port_mapping_request req;
        req.external_port = 40000;
        req.internal_port = 51820;
        req.internal_client = "127.0.0.1";
        auto res = co_await client->AddPortMapping(req);
        *st = res ? 0 : res.error();
      }(fault_client, &err));
    });
    CHECK_TRUE(uvpp_test::WaitFor([&] { return err.get() != -1; }, 5s));
    if (kind == 0) {
      CHECK_EQ(err.get(), UV_EADDRINUSE);
    } else if (kind == 1) {
      CHECK_EQ(err.get(), UV_ENOSYS);
    } else {
      CHECK_EQ(err.get(), UV_EPROTO);
    }
  }

  // Silent server: the request times out at the configured budget.
  FakeSoapServer silent;
  CHECK_TRUE(silent.Start(thread, [](const std::string&) -> std::string { return {}; }));
  upnp_igd_options timeout_opts = options;
  timeout_opts.control_endpoint = silent.endpoint();
  timeout_opts.timeout_ms = 80;
  std::shared_ptr<UpnpIgd> timeout_client;
  thread.RunInLoopSync([&]() {
    auto created = UpnpIgd::Create(thread.loop(), timeout_opts);
    if (created) {
      timeout_client = *created;
    }
  });
  uvpp_test::Cell<int> timeout_err{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<UpnpIgd> client, uvpp_test::Cell<int>* st) -> Task<void> {
      auto ip = co_await client->GetExternalIPAddress();
      *st = ip ? 0 : ip.error();
    }(timeout_client, &timeout_err));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return timeout_err.get() != -1; }, 5s));
  CHECK_EQ(timeout_err.get(), UV_ETIMEDOUT);

  igd.reset();
  fault_client.reset();
  timeout_client.reset();
  server.Stop(thread);
  faults.Stop(thread);
  silent.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapper, fallback_circuit_breaker_renewal_and_release) {
  LoopThread thread("uvpp.port_mapper.state");
  CHECK_EQ(thread.Start(), 0);
  auto state = std::make_shared<FakeMapState>();
  bool pcp_fail = true;
  bool pmp_fail = false;
  bool renew_fail = false;
  port_mapper_backend backend;
  backend.discover = [](const gateway_discovery_options&,
                        uvpp::CancelToken) -> Task<Result<std::vector<gateway_device>>> {
    std::vector<gateway_device> devices;
    gateway_device pcp = Device(mapping_protocol::kPcp);
    gateway_device pmp = Device(mapping_protocol::kNatPmp);
    devices.push_back(pcp);
    devices.push_back(pmp);
    co_return devices;
  };
  backend.map = [state, &pcp_fail, &pmp_fail, &renew_fail](
                    mapping_protocol protocol, const MappingRequest& request,
                    uvpp::CancelToken) -> Task<Result<Mapping>> {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->lifetimes.push_back(request.lifetime_seconds);
    state->last_internal_port = request.internal_port;
    state->last_lifetime = request.lifetime_seconds;
    if (protocol == mapping_protocol::kPcp) {
      state->pcp_calls++;
      if (pcp_fail) {
        co_return Error(UV_ENOTSUP);
      }
    } else {
      state->pmp_calls++;
      if (pmp_fail) {
        co_return Error(UV_ETIMEDOUT);
      }
      if (renew_fail && request.lifetime_seconds != 0 && state->pmp_calls > 1 &&
          request.suggested_external_port != 0) {
        co_return Error(UV_ECONNREFUSED);
      }
    }
    if (request.lifetime_seconds == 0) {
      Mapping deleted;
      deleted.protocol = request.protocol;
      deleted.internal_port = request.internal_port;
      deleted.external_port = request.suggested_external_port;
      deleted.lifetime_seconds = 0;
      co_return deleted;
    }
    Mapping mapping;
    mapping.protocol = request.protocol;
    mapping.internal_port = request.internal_port;
    mapping.external_port = request.suggested_external_port == 0 ? 41000 : request.suggested_external_port;
    mapping.lifetime_seconds = 3600;
    if (protocol == mapping_protocol::kPcp) {
      mapping.external_address = Endpoint::FromString("203.0.113.5", 0);
    }
    co_return mapping;
  };
  backend.external_address = [](mapping_protocol, uvpp::CancelToken) -> Task<Result<Endpoint>> {
    co_return Endpoint::FromString("203.0.113.9", 0);
  };

  auto created = PortMapper::Create(thread.loop(), port_mapper_options{}, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> mapper = *created;

  port_mapping_request request;
  request.protocol = Protocol::kUdp;
  request.internal_port = 51820;
  request.lifetime_seconds = 3600;
  auto outcome = RunMap(thread, mapper.get(), request);
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.lease.protocol == mapping_protocol::kNatPmp);  // PCP fell back
  CHECK_TRUE(outcome.lease.state == mapping_state::kActive);
  CHECK_TRUE(outcome.lease.external_endpoint.valid());
  CHECK_EQ(outcome.lease.external_endpoint.port(), 51820);
  CHECK_TRUE(outcome.lease.mapping.external_address.ToString() == "203.0.113.9:0");
  CHECK_EQ(outcome.lease.requested_lifetime_seconds, 3600u);
  CHECK_TRUE(outcome.lease.expires_at_ns > outcome.lease.granted_at_ns);
  // renewal_at = granted + min(max(lease/2,30s),1800s) = granted + 1800s
  CHECK_EQ(outcome.lease.renewal_at_ns - outcome.lease.granted_at_ns, 1800ULL * 1000000000ULL);
  CHECK_EQ(mapper->stats().map_success, 1ULL);
  CHECK_EQ(mapper->stats().circuit_opens, 1ULL);
  CHECK_EQ(state->pcp_calls, 1);
  CHECK_EQ(state->pmp_calls, 1);
  CHECK_EQ(state->last_internal_port, 51820);

  // Renew succeeds on the same protocol/external port.
  auto renewed = RunRenew(thread, mapper.get());
  CHECK_EQ(renewed.error, 0);
  CHECK_TRUE(renewed.lease.protocol == mapping_protocol::kNatPmp);
  CHECK_EQ(renewed.lease.mapping.external_port, 51820);
  CHECK_EQ(mapper->stats().renewals, 1ULL);
  CHECK_EQ(mapper->stats().renew_success, 1ULL);
  CHECK_EQ(state->pmp_calls, 2);

  // Second PCP attempt is skipped while its circuit is open.
  outcome = RunMap(thread, mapper.get(), request);
  CHECK_EQ(outcome.error, 0);
  CHECK_EQ(state->pcp_calls, 1);  // never touched PCP again

  // Renewal failure falls back through Map() to another protocol (PMP is broken now).
  renew_fail = true;
  pmp_fail = true;
  pcp_fail = false;  // PCP still circuit-open from earlier, so probe PCP? open circuit skips it
  auto failed_renew = RunRenew(thread, mapper.get());
  CHECK_EQ(failed_renew.error, UV_ETIMEDOUT);
  CHECK_EQ(mapper->stats().renew_failures, 1ULL);
  CHECK_EQ(mapper->stats().fallbacks, 1ULL);
  CHECK_TRUE(mapper->state() == mapping_state::kFailed);

  // Network change clears circuits and invalidated lease; PCP becomes usable again.
  mapper->InvalidateOnNetworkChange();
  CHECK_EQ(mapper->stats().circuit_opens, 2ULL);
  CHECK_TRUE(mapper->state() == mapping_state::kIdle);
  outcome = RunMap(thread, mapper.get(), request);
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.lease.protocol == mapping_protocol::kPcp);
  CHECK_TRUE(outcome.lease.external_endpoint.ToString() == "203.0.113.5:51820");

  // Release sends lifetime=0 on the active protocol.
  const int released = RunRelease(thread, mapper.get());
  CHECK_EQ(released, 0);
  CHECK_EQ(mapper->stats().deletes, 1ULL);
  CHECK_TRUE(mapper->state() == mapping_state::kClosed);
  CHECK_TRUE(state->lifetimes.back() == 0u);

  // Default order with PCP disabled still maps through NAT-PMP.
  pcp_fail = false;
  pmp_fail = false;
  renew_fail = false;
  port_mapper_options pmp_only;
  pmp_only.enable_pcp = false;
  pmp_only.enable_upnp = false;
  auto second_result = PortMapper::Create(thread.loop(), pmp_only, backend);
  CHECK_TRUE(second_result.has_value());
  std::shared_ptr<PortMapper> second = *second_result;
  auto second_outcome = RunMap(thread, second.get(), request);
  CHECK_EQ(second_outcome.error, 0);
  CHECK_TRUE(second_outcome.lease.protocol == mapping_protocol::kNatPmp);

  mapper.reset();
  second.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapper, upnp_success_conflict_725_permanent_and_delete) {
  LoopThread thread("uvpp.port_mapper.upnp_map");
  CHECK_EQ(thread.Start(), 0);
  int mode = 0;  // 0 success, 1 conflict then success, 2 725 permanent
  int add_attempts = 0;
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, [&](const std::string& request) -> std::string {
    const std::string action = SoapActionOf(request);
    if (action == "GetExternalIPAddress") {
      return SoapOk(action, "<NewExternalIPAddress>198.51.100.8</NewExternalIPAddress>");
    }
    if (action == "AddPortMapping") {
      ++add_attempts;
      if (mode == 1 && add_attempts == 1) {
        return SoapFault(718, "ConflictInMappingEntry");
      }
      if (mode == 2) {
        const std::string body = HttpBodyOf(request);
        if (body.find("<NewLeaseDuration>0</NewLeaseDuration>") == std::string::npos) {
          return SoapFault(725, "OnlyPermanentLeasesSupported");
        }
      }
      return SoapOk(action);
    }
    return SoapOk(action);
  }));
  gateway_device upnp = Device(mapping_protocol::kUpnpIgd);
  upnp.control_endpoint = server.endpoint();
  upnp.control_url = "/ctl/WANIPConn";
  upnp.service_type = "urn:schemas-upnp-org:service:WANIPConnection:2";

  port_mapper_backend backend;
  backend.discover = [upnp](const gateway_discovery_options&,
                            uvpp::CancelToken) -> Task<Result<std::vector<gateway_device>>> {
    co_return std::vector<gateway_device>{upnp};
  };
  port_mapper_options options;
  options.enable_pcp = false;
  options.enable_natpmp = false;
  options.upnp_internal_client = "192.168.1.20";
  options.upnp_timeout_ms = 500;
  options.external_port_min = 40000;
  options.external_port_max = 40100;
  auto created = PortMapper::Create(thread.loop(), options, backend);
  CHECK_TRUE(created.has_value());
  std::shared_ptr<PortMapper> mapper = *created;

  port_mapping_request request;
  request.protocol = Protocol::kUdp;
  request.internal_port = 51820;
  request.lifetime_seconds = 3600;
  auto outcome = RunMap(thread, mapper.get(), request);
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.lease.protocol == mapping_protocol::kUpnpIgd);
  CHECK_EQ(outcome.lease.mapping.external_port, 40000);
  CHECK_TRUE(outcome.lease.external_endpoint.ToString() == "198.51.100.8:40000");
  CHECK_TRUE(!outcome.lease.permanent_lease);
  CHECK_EQ(outcome.lease.renewal_at_ns - outcome.lease.granted_at_ns, 1800ULL * 1000000000ULL);
  {
    const auto reqs = server.requests();
    CHECK_EQ(reqs.size(), std::size_t{2});
    CHECK_TRUE(reqs[0].find("<NewInternalClient>192.168.1.20</NewInternalClient>") !=
               std::string::npos);
    CHECK_TRUE(reqs[0].find("<NewExternalPort>40000</NewExternalPort>") != std::string::npos);
  }
  CHECK_EQ(RunRelease(thread, mapper.get()), 0);
  {
    const auto reqs = server.requests();
    CHECK_TRUE(reqs.back().find("DeletePortMapping") != std::string::npos);
    CHECK_TRUE(reqs.back().find("<NewExternalPort>40000</NewExternalPort>") != std::string::npos);
  }
  CHECK_EQ(mapper->stats().deletes, 1ULL);

  // 718 conflict: alternate external port succeeds.
  const std::size_t upnp_success_requests = server.request_count();
  mode = 1;
  add_attempts = 0;
  auto conflict_result = PortMapper::Create(thread.loop(), options, backend);
  CHECK_TRUE(conflict_result.has_value());
  std::shared_ptr<PortMapper> conflict = *conflict_result;
  outcome = RunMap(thread, conflict.get(), request);
  CHECK_EQ(outcome.error, 0);
  CHECK_EQ(outcome.lease.mapping.external_port, 40001);
  CHECK_EQ(conflict->stats().conflict_retries, 1ULL);
  CHECK_EQ(add_attempts, 2);

  // 725 only-permanent lease: retry same port with lease 0.
  mode = 2;
  add_attempts = 0;
  auto permanent_result = PortMapper::Create(thread.loop(), options, backend);
  CHECK_TRUE(permanent_result.has_value());
  std::shared_ptr<PortMapper> permanent = *permanent_result;
  outcome = RunMap(thread, permanent.get(), request);
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.lease.permanent_lease);
  CHECK_EQ(outcome.lease.mapping.lifetime_seconds, 0u);
  CHECK_EQ(outcome.lease.renewal_at_ns, 0ULL);
  CHECK_TRUE(outcome.lease.external_endpoint.valid());
  CHECK_EQ(add_attempts, 2);
  const auto all_requests = server.requests();
  CHECK_TRUE(all_requests.size() > upnp_success_requests + 2);
  CHECK_TRUE(all_requests[all_requests.size() - 3].find(
                 "<NewLeaseDuration>3600</NewLeaseDuration>") != std::string::npos);
  CHECK_TRUE(all_requests[all_requests.size() - 2].find("<NewLeaseDuration>0</NewLeaseDuration>") !=
             std::string::npos);

  mapper.reset();
  conflict.reset();
  permanent.reset();
  server.Stop(thread);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapper, upnp_refusal_timeout_and_circuit) {
  LoopThread thread("uvpp.port_mapper.upnp_fail");
  CHECK_EQ(thread.Start(), 0);
  int behavior = 0;  // 0 = 501 refusal; 1 = silent timeout
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, [&](const std::string&) -> std::string {
    if (behavior == 0) {
      return SoapFault(501, "ActionFailed");
    }
    return {};
  }));
  gateway_device upnp = Device(mapping_protocol::kUpnpIgd);
  upnp.control_endpoint = server.endpoint();
  upnp.control_url = "/ctl";
  port_mapper_backend backend;
  backend.discover = [upnp](const gateway_discovery_options&,
                            uvpp::CancelToken) -> Task<Result<std::vector<gateway_device>>> {
    co_return std::vector<gateway_device>{upnp};
  };
  port_mapper_options options;
  options.enable_pcp = false;
  options.enable_natpmp = false;
  options.upnp_internal_client = "192.168.1.20";
  options.upnp_timeout_ms = 80;
  auto created = PortMapper::Create(thread.loop(), options, backend);
  std::shared_ptr<PortMapper> mapper = *created;
  port_mapping_request request;
  request.internal_port = 51820;
  request.lifetime_seconds = 3600;

  auto outcome = RunMap(thread, mapper.get(), request);
  CHECK_EQ(outcome.error, UV_EIO);
  CHECK_TRUE(mapper->state() == mapping_state::kFailed);
  CHECK_EQ(mapper->stats().map_failures, 1ULL);
  const std::size_t attempts_after_refusal = server.request_count();
  // Circuit is open: a second Map does not hit the server again.
  outcome = RunMap(thread, mapper.get(), request);
  CHECK_EQ(outcome.error, UV_EIO);
  CHECK_EQ(server.request_count(), attempts_after_refusal);

  // Timeout path (fresh mapper, fresh circuit).
  behavior = 1;
  auto timeout_result = PortMapper::Create(thread.loop(), options, backend);
  CHECK_TRUE(timeout_result.has_value());
  std::shared_ptr<PortMapper> timeout_mapper = *timeout_result;
  outcome = RunMap(thread, timeout_mapper.get(), request);
  CHECK_EQ(outcome.error, UV_ETIMEDOUT);
  CHECK_TRUE(timeout_mapper->state() == mapping_state::kFailed);

  mapper.reset();
  timeout_mapper.reset();
  server.Stop(thread);
  thread.Stop();
  thread.Join();
}

namespace {

class FakeUpnpUdpGateway {
 public:
  bool Start(LoopThread& thread) {
    bool ok = false;
    thread.RunInLoopSync([&]() {
      int error = 0;
      auto socket = Udp::Create(thread.loop(), &error);
      if (!socket) {
        return;
      }
      if (socket->Bind(Endpoint::LoopbackIpv4(0)) < 0) {
        return;
      }
      socket_ = socket;
      endpoint_ = socket->Local();
      const int started =
          socket->RecvStart([this](int status, const Endpoint& from, std::string_view data) {
            if (status != 0 || !socket_) {
              return;
            }
            const auto* b = reinterpret_cast<const unsigned char*>(data.data());
            std::string reply;
            if (data.size() == 2 && b[0] == 0 && b[1] == 0) {
              // NAT-PMP address reply
              static const unsigned char pmp[] = {0x00, 0x80, 0x00, 0x00, 0x00, 0x00,
                                                  0x00, 0x01, 203,  0,    113,  7};
              reply.assign(reinterpret_cast<const char*>(pmp), sizeof(pmp));
            } else if (data.size() >= 24 && b[0] == 2 && (b[1] & 0x7F) == 0) {
              // PCP ANNOUNCE response
              reply.assign(24, '\0');
              reply[0] = 2;
              reply[1] = static_cast<char>(0x80);
              reply[10] = static_cast<char>(0xFF);
              reply[11] = static_cast<char>(0xFF);
              reply[12] = 127;
              reply[15] = 1;
              std::lock_guard<std::mutex> lock(mutex_);
              pcp_announces_++;
            } else if (data.size() >= 60 && b[0] == 2 && (b[1] & 0x7F) == 1) {
              // PCP MAP response
              {
                std::lock_guard<std::mutex> lock(mutex_);
                source_ports_.push_back(from.port());
              }
              reply.assign(60, '\0');
              reply[0] = 2;
              reply[1] = static_cast<char>(0x81);
              std::memcpy(&reply[4], &data[4], 4);  // lifetime echo
              std::memcpy(&reply[8], &data[8], 16);  // client IP echo
              std::memcpy(&reply[24], &data[24], 12);  // nonce echo
              std::memcpy(&reply[40], &data[40], 2);  // internal port echo
              const unsigned char ext[2] = {0x9C, 0x40};  // 40000
              std::memcpy(&reply[42], ext, 2);
              reply[44 + 10] = static_cast<char>(0xFF);
              reply[44 + 11] = static_cast<char>(0xFF);
              reply[44 + 12] = 203;
              reply[44 + 13] = 0;
              reply[44 + 14] = 113;
              reply[44 + 15] = 7;
              const std::uint32_t lifetime = (static_cast<std::uint32_t>(b[4]) << 24) |
                                             (static_cast<std::uint32_t>(b[5]) << 16) |
                                             (static_cast<std::uint32_t>(b[6]) << 8) |
                                             b[7];
              std::lock_guard<std::mutex> lock(mutex_);
              if (lifetime == 0) {
                pcp_deletes_++;
              } else {
                pcp_maps_++;
              }
            } else if (data.size() >= 12 && b[0] == 0 && (b[1] & 0x7F) == 1) {
              // NAT-PMP map reply
              {
                std::lock_guard<std::mutex> lock(mutex_);
                source_ports_.push_back(from.port());
              }
              reply.assign(16, '\0');
              reply[0] = 0;
              reply[1] = static_cast<char>(0x80 | 1);
              reply[4] = 0;
              reply[5] = 0;
              reply[6] = 0;
              reply[7] = 1;  // epoch
              std::memcpy(&reply[8], &data[4], 2);  // internal port echo
              const unsigned char ext[2] = {0x9C, 0x41};  // 40001
              std::memcpy(&reply[10], ext, 2);
              const std::uint32_t lifetime = (static_cast<std::uint32_t>(b[8]) << 24) |
                                             (static_cast<std::uint32_t>(b[9]) << 16) |
                                             (static_cast<std::uint32_t>(b[10]) << 8) |
                                             b[11];
              reply[12] = static_cast<char>((lifetime >> 24) & 0xFF);
              reply[13] = static_cast<char>((lifetime >> 16) & 0xFF);
              reply[14] = static_cast<char>((lifetime >> 8) & 0xFF);
              reply[15] = static_cast<char>(lifetime & 0xFF);
              std::lock_guard<std::mutex> lock(mutex_);
              if (lifetime == 0) {
                pmp_deletes_++;
              } else {
                pmp_maps_++;
              }
            }
            if (!reply.empty()) {
              (void)socket_->TrySend(from, reply);
            }
          });
      ok = started == 0;
    });
    return ok;
  }

  void Stop(LoopThread& thread) {
    thread.RunInLoopSync([this]() {
      if (socket_) {
        socket_->RecvStop();
        socket_.reset();
      }
    });
  }

  Endpoint endpoint() const { return endpoint_; }
  std::vector<std::uint16_t> source_ports() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return source_ports_;
  }
  int pcp_maps() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pcp_maps_;
  }
  int pcp_deletes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pcp_deletes_;
  }
  int pmp_maps() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pmp_maps_;
  }
  int pmp_deletes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pmp_deletes_;
  }

 private:
  mutable std::mutex mutex_;
  std::shared_ptr<Udp> socket_;
  Endpoint endpoint_;
  std::vector<std::uint16_t> source_ports_;
  int pcp_announces_ = 0;
  int pcp_maps_ = 0;
  int pcp_deletes_ = 0;
  int pmp_maps_ = 0;
  int pmp_deletes_ = 0;
};

}  // namespace

UVPP_TEST(port_mapper, socket_map_port_auto_pcp_and_natpmp_use_main_socket) {
  LoopThread thread("uvpp.port_mapper.socket");
  CHECK_EQ(thread.Start(), 0);
  FakeUpnpUdpGateway gateway;
  CHECK_TRUE(gateway.Start(thread));

  uvpp::p2p::P2pOptions socket_options;
  socket_options.bind = Endpoint::LoopbackIpv4(0);
  socket_options.gateway = gateway.endpoint();
  std::shared_ptr<uvpp::p2p::Socket> socket;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::p2p::Socket::Create(thread.loop(), socket_options);
    CHECK_TRUE(created.has_value());
    if (created) {
      socket = *created;
    }
  });
  CHECK_TRUE(socket != nullptr);
  const std::uint16_t main_port = socket->port();

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<mapping_lease> first_lease;
  uvpp_test::Cell<int> release_status{-99};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> sock,
                              uvpp_test::Guarded<mapping_lease>* out,
                              uvpp_test::Cell<int>* st,
                              uvpp_test::Cell<int>* release_out) -> Task<void> {
      port_mapping_request request;
      request.preferred = mapping_protocol::kPcp;
      request.internal_port = sock->port();
      request.suggested_external_port = 40000;
      request.lifetime_seconds = 1800;
      port_mapper_options options;
      options.enable_upnp = false;
      options.enable_natpmp = false;
      // Discovery uses the gateway override supplied via P2pOptions.
      auto mapped = co_await sock->MapPortAuto(request, options);
      if (!mapped) {
        *st = mapped.error();
        co_return;
      }
      out->with([&](mapping_lease& slot) { slot = *mapped; });
      const auto candidate = sock->port_mapping_candidate();
      if (!candidate.has_value() || candidate->reachability != uvpp::P2pReachability::kDirectPublic ||
          !candidate->direct_public || candidate->endpoint.ToString() != "203.0.113.7:40000" ||
          candidate->id != 1) {
        *release_out = -7777;
        *st = 0;
        co_return;
      }
      auto released = co_await sock->ReleasePortMapping();
      if (!released) {
        *release_out = released.error();
        *st = 0;
        co_return;
      }
      if (sock->port_mapping_candidate().has_value()) {
        *release_out = -7778;
        *st = 0;
        co_return;
      }
      *release_out = 0;
      *st = 0;
    }(socket, &first_lease, &status, &release_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);
  const mapping_lease lease = first_lease.with([](const mapping_lease& l) { return l; });
  CHECK_TRUE(lease.protocol == mapping_protocol::kPcp);
  CHECK_EQ(lease.mapping.external_port, 40000);
  CHECK_EQ(lease.external_endpoint.ToString(), std::string("203.0.113.7:40000"));
  CHECK_EQ(release_status.get(), 0);
  CHECK_EQ(gateway.pcp_maps(), 1);
  CHECK_EQ(gateway.pcp_deletes(), 1);
  const auto ports = gateway.source_ports();
  CHECK_TRUE(!ports.empty());
  for (std::uint16_t port : ports) {
    CHECK_EQ(port, main_port);
  }

  // NAT-PMP path through the same main socket (PCP disabled at mapper level).
  uvpp_test::Cell<int> pmp_status{-1};
  uvpp_test::Guarded<mapping_lease> pmp_lease;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> sock,
                              uvpp_test::Guarded<mapping_lease>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      port_mapping_request request;
      request.preferred = mapping_protocol::kNatPmp;
      request.internal_port = sock->port();
      request.lifetime_seconds = 1800;
      port_mapper_options options;
      options.enable_pcp = false;
      options.enable_natpmp = true;
      options.enable_upnp = false;
      options.auto_renew = false;
      auto mapped = co_await sock->MapPortAuto(request, options);
      if (!mapped) {
        *st = mapped.error();
        co_return;
      }
      out->with([&](mapping_lease& slot) { slot = *mapped; });
      *st = 0;
    }(socket, &pmp_lease, &pmp_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return pmp_status.get() != -1; }, 5s));
  CHECK_EQ(pmp_status.get(), 0);
  const mapping_lease pmp = pmp_lease.with([](const mapping_lease& l) { return l; });
  CHECK_TRUE(pmp.protocol == mapping_protocol::kNatPmp);
  CHECK_EQ(pmp.mapping.external_port, 40001);
  CHECK_EQ(pmp.external_endpoint.ToString(), std::string("203.0.113.7:40001"));
  CHECK_EQ(gateway.pmp_maps(), 1);
  const auto ports_after = gateway.source_ports();
  for (std::uint16_t port : ports_after) {
    CHECK_EQ(port, main_port);
  }

  // ReleasePortMapping returns a Task; run it inside the loop via a tiny coroutine.
  uvpp_test::Cell<int> final_release{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> sock,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto res = co_await sock->ReleasePortMapping();
      *st = res ? 0 : res.error();
    }(socket, &final_release));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return final_release.get() != -1; }, 5s));
  CHECK_EQ(final_release.get(), 0);
  CHECK_EQ(gateway.pmp_deletes(), 1);

  thread.RunInLoopSync([&]() { socket.reset(); });
  gateway.Stop(thread);
  thread.Stop();
  thread.Join();
}
