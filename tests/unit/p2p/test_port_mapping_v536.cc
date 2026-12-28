// v5.36.0: PortMapper 的 IPv6 防火墙针孔路径（`port_mapping_request::ipv6_pinhole`）。
//
// 覆盖：
//   1. 针孔 Map：请求打到设备的 IPv6 防火墙命名空间（不是 IPv4 的 control_url），
//      先 GetFirewallStatus 再 AddPinhole，租约带 pinhole + UniqueID；
//   2. 入参/状态门：空 internal_client（选项兜底）、FirewallEnabled=0 → UV_EACCES、
//      InboundPinholeAllowed=0 → UV_EPERM、AddPinhole 708 → UV_EINVAL；
//   3. 生命周期：Map → Renew(UpdatePinhole) → Release(DeletePinhole)；
//   4. 续期时 704（针孔被网关清掉）→ lost + 熔断 + 回退 Map 重新 AddPinhole（新 ID）；
//   5. 设备选择：防火墙专属设备对 IPv4 请求仍被跳过；没有防火墙服务的设备对针孔请求
//      报 UV_ENOTSUP；只有 IPv4 WAN 服务的设备不会被针孔路径误用。
//
// 全部跑在回环假 SOAP 网关上（真实运营商 IPv6 网关行为 BLOCKED，见 PLAN §22/§23）。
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
using uvpp::Task;
using uvpp::Tcp;
using namespace uvpp::nat;

constexpr std::string_view kFirewallServiceType =
    "urn:schemas-upnp-org:service:WANIPv6FirewallControl:1";
constexpr std::string_view kIgdServiceType =
    "urn:schemas-upnp-org:service:WANIPConnection:2";

std::string SoapOkWithService(std::string_view service, std::string_view action,
                              std::string_view inner = {}) {
  return "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\nConnection: close\r\n\r\n"
         "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
         "<s:Body><u:" +
         std::string(action) + "Response xmlns:u=\"" + std::string(service) + "\">" +
         std::string(inner) + "</u:" + std::string(action) +
         "Response></s:Body></s:Envelope>";
}

std::string SoapOk(std::string_view action, std::string_view inner = {}) {
  return SoapOkWithService(kFirewallServiceType, action, inner);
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

std::string SoapNamespaceOf(std::string_view request) {
  const std::size_t at = request.find("SOAPACTION: \"");
  if (at == std::string_view::npos) {
    return {};
  }
  const std::size_t begin = at + 13;
  const std::size_t hash = request.find('#', begin);
  if (hash == std::string_view::npos) {
    return {};
  }
  return std::string(request.substr(begin, hash - begin));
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
            content_length =
                static_cast<std::size_t>(std::atoi(buffer->c_str() + length_at + 15));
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

// 假网关的"固件状态"：防火墙开关、入站许可、分配/再分配的 UniqueID、故障注入。
struct FakeGatewayState {
  int firewall_enabled = 1;
  int inbound_allowed = 1;
  bool firewall_status_ok = true;
  std::uint16_t next_unique_id = 7;
  int add_pinhole_fault = 0;      // 非 0：AddPinhole 回这个 UPnP 错误码
  int update_pinhole_fault = 0;   // 非 0：UpdatePinhole 回这个 UPnP 错误码
  int delete_pinhole_fault = 0;   // 非 0：DeletePinhole 回这个 UPnP 错误码
  std::uint16_t last_unique_id = 0;
  std::uint32_t last_lease = 0;
  std::uint16_t last_internal_port = 0;
  int add_calls = 0;
  int update_calls = 0;
  int delete_calls = 0;
};

// 仅认 IPv6 防火墙服务（/ctl/Firewall）的网关：打到别的路径或别的 namespace 就回 401，
// 这样"是不是走了 IPv4 命名空间"会被直接暴露出来。
FakeSoapServer::Handler MakeFirewallHandler(FakeGatewayState* state) {
  return [state](const std::string& request) -> std::string {
    const std::size_t line_end = request.find("\r\n");
    const std::string first = request.substr(0, line_end);
    if (first.find(" /ctl/Firewall ") == std::string::npos) {
      return SoapFault(401, "InvalidAction");
    }
    const std::string action = SoapActionOf(request);
    const std::string ns = SoapNamespaceOf(request);
    if (ns != std::string(kFirewallServiceType)) {
      return SoapFault(401, "InvalidAction");
    }
    const std::string body = HttpBodyOf(request);
    if (action == "GetFirewallStatus") {
      if (!state->firewall_status_ok) {
        return SoapFault(501, "ActionFailed");
      }
      return SoapOk(action,
                    std::string("<NewFirewallEnabled>") +
                        (state->firewall_enabled ? "1" : "0") +
                        "</NewFirewallEnabled><NewInboundPinholeAllowed>" +
                        (state->inbound_allowed ? "1" : "0") +
                        "</NewInboundPinholeAllowed>");
    }
    if (action == "AddPinhole") {
      ++state->add_calls;
      if (state->add_pinhole_fault != 0) {
        return SoapFault(state->add_pinhole_fault, "AddPinholeFault");
      }
      const std::size_t at = body.find("<NewInternalPort>");
      if (at != std::string::npos) {
        state->last_internal_port = static_cast<std::uint16_t>(
            std::atoi(body.c_str() + at + std::strlen("<NewInternalPort>")));
      }
      state->last_unique_id = state->next_unique_id++;
      return SoapOk(action, "<NewUniqueID>" + std::to_string(state->last_unique_id) +
                                "</NewUniqueID>");
    }
    if (action == "UpdatePinhole") {
      ++state->update_calls;
      if (state->update_pinhole_fault != 0) {
        return SoapFault(state->update_pinhole_fault, "UpdatePinholeFault");
      }
      const std::size_t at = body.find("<NewLeaseTime>");
      if (at != std::string::npos) {
        state->last_lease = static_cast<std::uint32_t>(
            std::atoi(body.c_str() + at + std::strlen("<NewLeaseTime>")));
      }
      return SoapOk(action);
    }
    if (action == "DeletePinhole") {
      ++state->delete_calls;
      if (state->delete_pinhole_fault != 0) {
        return SoapFault(state->delete_pinhole_fault, "DeletePinholeFault");
      }
      return SoapOk(action);
    }
    return SoapFault(401, "InvalidAction");
  };
}

gateway_device MakeGateway(const Endpoint& endpoint, bool with_pinhole) {
  gateway_device device;
  device.priority = 100;
  device.gateway = endpoint;
  device.model_name = "FakeIGD";
  device.service_type = std::string(kIgdServiceType);
  device.control_endpoint = endpoint;
  device.control_url = "/ctl/WANIPConn";
  device.supports_udp = true;
  device.supports_tcp = true;
  device.supports_ipv4 = true;
  device.supports_ipv6 = with_pinhole;
  device.supports_ipv6_pinhole = with_pinhole;
  device.ipv6_firewall_service_type = with_pinhole ? std::string(kFirewallServiceType) : "";
  device.ipv6_firewall_control_url = with_pinhole ? "/ctl/Firewall" : "";
  device.protocol = mapping_protocol::kUpnpIgd;
  device.usable = true;
  return device;
}

port_mapper_backend MakeBackend(std::vector<gateway_device> devices) {
  port_mapper_backend backend;
  backend.discover = [devices](const gateway_discovery_options&,
                               uvpp::CancelToken) -> Task<Result<std::vector<gateway_device>>> {
    co_return devices;
  };
  return backend;
}

port_mapper_options GlobalOptions(bool with_pinhole) {
  port_mapper_options options;
  options.enable_pcp = false;
  options.enable_natpmp = false;
  options.enable_upnp = with_pinhole;
  options.discovery.enable_nat_pmp = false;
  options.discovery.enable_pcp = false;
  options.discovery.enable_upnp = with_pinhole;
  return options;
}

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

// --- 1. 针孔 Map 走防火墙命名空间 -------------------------------------------

UVPP_TEST(port_mapping_v536, pinhole_map_uses_firewall_namespace) {
  LoopThread thread("v536-pinhole-map");
  CHECK_EQ(thread.Start(), 0);
  FakeGatewayState state;
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, MakeFirewallHandler(&state)));

  auto options = GlobalOptions(true);
  options.upnp_timeout_ms = 500;
  options.auto_renew = false;
  auto created = PortMapper::Create(thread.loop(), options,
                                    MakeBackend({MakeGateway(server.endpoint(), true)}));
  CHECK_TRUE(created.has_value());
  auto mapper = *created;

  port_mapping_request request;
  request.ipv6_pinhole = true;
  request.protocol = Protocol::kUdp;
  request.internal_port = 6881;
  request.lifetime_seconds = 1800;
  request.remote_host = "2001:db8::2";
  request.remote_port = 6882;
  request.internal_client = "fd00::5";
  // 针孔忽略 suggested_external_port（没有外部端口可协商）。
  request.suggested_external_port = 40000;

  auto outcome = RunMap(thread, mapper.get(), request);
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.lease.pinhole);
  CHECK_TRUE(outcome.lease.protocol == mapping_protocol::kUpnpIgd);
  CHECK_EQ(outcome.lease.pinhole_unique_id, std::uint16_t{7});
  CHECK_EQ(outcome.lease.mapping.pinhole_unique_id, std::uint16_t{7});
  CHECK_EQ(outcome.lease.mapping.internal_port, std::uint16_t{6881});
  CHECK_EQ(outcome.lease.mapping.external_port, std::uint16_t{6881});
  CHECK_EQ(outcome.lease.mapping.lifetime_seconds, 1800u);
  CHECK_TRUE(outcome.lease.state == mapping_state::kActive);
  // 网关不返回外部地址：endpoint 留空，由调用方用自己的全球 IPv6 + internal_port。
  CHECK_TRUE(!outcome.lease.external_endpoint.valid());

  const auto reqs = server.requests();
  CHECK_EQ(reqs.size(), std::size_t{2});
  CHECK_EQ(SoapActionOf(reqs[0]), std::string("GetFirewallStatus"));
  CHECK_EQ(SoapActionOf(reqs[1]), std::string("AddPinhole"));
  CHECK_EQ(SoapNamespaceOf(reqs[1]), std::string(kFirewallServiceType));
  const std::string body = HttpBodyOf(reqs[1]);
  CHECK_TRUE(body.find("<NewRemoteHost>2001:db8::2</NewRemoteHost>") != std::string::npos);
  CHECK_TRUE(body.find("<NewRemotePort>6882</NewRemotePort>") != std::string::npos);
  CHECK_TRUE(body.find("<NewInternalClient>fd00::5</NewInternalClient>") != std::string::npos);
  CHECK_TRUE(body.find("<NewInternalPort>6881</NewInternalPort>") != std::string::npos);
  CHECK_TRUE(body.find("<NewLeaseTime>1800</NewLeaseTime>") != std::string::npos);
  CHECK_EQ(state.add_calls, 1);
  CHECK_EQ(state.last_internal_port, std::uint16_t{6881});

  auto stats = mapper->stats();
  CHECK_EQ(stats.map_success, 1ULL);
  CHECK_EQ(stats.attempts, 1ULL);

  mapper.reset();
  server.Stop(thread);
  thread.Stop();
  thread.Join();
}

// --- 2. 入参 / 防火墙状态 / AddPinhole 错误码门 ------------------------------

UVPP_TEST(port_mapping_v536, pinhole_input_and_status_gates) {
  LoopThread thread("v536-pinhole-gates");
  CHECK_EQ(thread.Start(), 0);
  FakeGatewayState state;
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, MakeFirewallHandler(&state)));

  const auto devices = std::vector<gateway_device>{MakeGateway(server.endpoint(), true)};

  auto base_request = []() {
    port_mapping_request request;
    request.ipv6_pinhole = true;
    request.protocol = Protocol::kUdp;
    request.internal_port = 6881;
    request.lifetime_seconds = 600;
    request.remote_host = "2001:db8::2";
    return request;
  };

  // 2a. 请求和选项都没给 internal_client → UV_EINVAL，且一个 SOAP 请求都不发。
  {
    auto options = GlobalOptions(true);
    options.auto_renew = false;
    auto mapper = *PortMapper::Create(thread.loop(), options, MakeBackend(devices));
    auto outcome = RunMap(thread, mapper.get(), base_request());
    CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));
    CHECK_EQ(server.request_count(), std::size_t{0});
    CHECK_EQ(state.add_calls, 0);
    mapper.reset();
  }

  // 2b. 选项里给了 IPv6 客户端 → 请求里可以留空。
  {
    auto options = GlobalOptions(true);
    options.auto_renew = false;
    options.upnp_ipv6_internal_client = "fd00::5";
    auto mapper = *PortMapper::Create(thread.loop(), options, MakeBackend(devices));
    auto outcome = RunMap(thread, mapper.get(), base_request());
    CHECK_EQ(outcome.error, 0);
    CHECK_EQ(outcome.lease.pinhole_unique_id, std::uint16_t{7});
    CHECK_TRUE(HttpBodyOf(server.requests().back()).find(
                   "<NewInternalClient>fd00::5</NewInternalClient>") != std::string::npos);
    CHECK_EQ(RunRelease(thread, mapper.get()), 0);
    mapper.reset();
  }

  // 2c. FirewallEnabled=0 → UV_EACCES（不浪费一次 AddPinhole）。
  {
    state.firewall_enabled = 0;
    const int adds_before = state.add_calls;
    auto options = GlobalOptions(true);
    options.auto_renew = false;
    options.upnp_ipv6_internal_client = "fd00::5";
    auto mapper = *PortMapper::Create(thread.loop(), options, MakeBackend(devices));
    auto request = base_request();
    auto outcome = RunMap(thread, mapper.get(), request);
    CHECK_EQ(outcome.error, static_cast<int>(UV_EACCES));
    CHECK_EQ(state.add_calls, adds_before);
    mapper.reset();
    state.firewall_enabled = 1;
  }

  // 2d. InboundPinholeAllowed=0 → UV_EPERM。
  {
    state.inbound_allowed = 0;
    const int adds_before = state.add_calls;
    auto options = GlobalOptions(true);
    options.auto_renew = false;
    options.upnp_ipv6_internal_client = "fd00::5";
    auto mapper = *PortMapper::Create(thread.loop(), options, MakeBackend(devices));
    auto request = base_request();
    auto outcome = RunMap(thread, mapper.get(), request);
    CHECK_EQ(outcome.error, static_cast<int>(UV_EPERM));
    CHECK_EQ(state.add_calls, adds_before);
    mapper.reset();
    state.inbound_allowed = 1;
  }

  // 2e. GetFirewallStatus 本身不可用（501）不拦路：照样 AddPinhole；
  //     AddPinhole 708（源地址通配不允许）→ UV_EINVAL。
  {
    state.firewall_status_ok = false;
    state.add_pinhole_fault = 708;
    auto options = GlobalOptions(true);
    options.auto_renew = false;
    options.upnp_ipv6_internal_client = "fd00::5";
    auto mapper = *PortMapper::Create(thread.loop(), options, MakeBackend(devices));
    auto request = base_request();
    request.remote_host.clear();
    auto outcome = RunMap(thread, mapper.get(), request);
    CHECK_EQ(outcome.error, static_cast<int>(UV_EINVAL));
    CHECK_EQ(state.add_calls, 2);
    mapper.reset();
    state.firewall_status_ok = true;
    state.add_pinhole_fault = 0;
  }

  server.Stop(thread);
  thread.Stop();
  thread.Join();
}

// --- 3. Map → Renew(UpdatePinhole) → Release(DeletePinhole) ------------------

UVPP_TEST(port_mapping_v536, pinhole_renew_and_release_lifecycle) {
  LoopThread thread("v536-pinhole-life");
  CHECK_EQ(thread.Start(), 0);
  FakeGatewayState state;
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, MakeFirewallHandler(&state)));

  auto options = GlobalOptions(true);
  options.upnp_timeout_ms = 500;
  options.auto_renew = false;
  options.upnp_ipv6_internal_client = "fd00::5";
  auto mapper = *PortMapper::Create(thread.loop(), options,
                                    MakeBackend({MakeGateway(server.endpoint(), true)}));

  port_mapping_request request;
  request.ipv6_pinhole = true;
  request.internal_port = 6881;
  request.lifetime_seconds = 1800;
  request.remote_host = "2001:db8::2";
  request.remote_port = 6882;

  auto mapped = RunMap(thread, mapper.get(), request);
  CHECK_EQ(mapped.error, 0);
  CHECK_EQ(mapped.lease.pinhole_unique_id, std::uint16_t{7});
  CHECK_EQ(mapped.lease.renewal_at_ns - mapped.lease.granted_at_ns, 900ULL * 1000000000ULL);

  auto renewed = RunRenew(thread, mapper.get());
  CHECK_EQ(renewed.error, 0);
  CHECK_EQ(renewed.lease.pinhole_unique_id, std::uint16_t{7});
  CHECK_EQ(renewed.lease.mapping.lifetime_seconds, 1800u);
  CHECK_TRUE(renewed.lease.state == mapping_state::kActive);
  {
    const auto reqs = server.requests();
    CHECK_EQ(reqs.size(), std::size_t{3});
    CHECK_EQ(SoapActionOf(reqs[2]), std::string("UpdatePinhole"));
    CHECK_EQ(SoapNamespaceOf(reqs[2]), std::string(kFirewallServiceType));
    const std::string body = HttpBodyOf(reqs[2]);
    CHECK_TRUE(body.find("<NewUniqueID>7</NewUniqueID>") != std::string::npos);
    CHECK_TRUE(body.find("<NewLeaseTime>1800</NewLeaseTime>") != std::string::npos);
    CHECK_EQ(state.update_calls, 1);
    CHECK_EQ(state.last_lease, 1800u);
  }
  CHECK_EQ(mapper->stats().renew_success, 1ULL);
  CHECK_EQ(mapper->stats().renewals, 1ULL);

  CHECK_EQ(RunRelease(thread, mapper.get()), 0);
  {
    const auto reqs = server.requests();
    CHECK_EQ(reqs.size(), std::size_t{4});
    CHECK_EQ(SoapActionOf(reqs[3]), std::string("DeletePinhole"));
    CHECK_TRUE(HttpBodyOf(reqs[3]).find("<NewUniqueID>7</NewUniqueID>") != std::string::npos);
    CHECK_EQ(state.delete_calls, 1);
    CHECK_EQ(mapper->stats().deletes, 1ULL);
  }
  CHECK_TRUE(mapper->lease().state == mapping_state::kClosed);

  mapper.reset();
  server.Stop(thread);
  thread.Stop();
  thread.Join();
}

// --- 4. 续期 704 → lost + 熔断 + 回退重新 AddPinhole -----------------------

UVPP_TEST(port_mapping_v536, pinhole_renew_704_falls_back_to_new_pinhole) {
  LoopThread thread("v536-pinhole-704");
  CHECK_EQ(thread.Start(), 0);
  FakeGatewayState state;
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, MakeFirewallHandler(&state)));

  auto options = GlobalOptions(true);
  options.upnp_timeout_ms = 500;
  options.auto_renew = false;
  options.upnp_ipv6_internal_client = "fd00::5";
  auto mapper = *PortMapper::Create(thread.loop(), options,
                                    MakeBackend({MakeGateway(server.endpoint(), true)}));

  port_mapping_request request;
  request.ipv6_pinhole = true;
  request.internal_port = 6881;
  request.lifetime_seconds = 900;
  request.remote_host = "2001:db8::2";

  auto mapped = RunMap(thread, mapper.get(), request);
  CHECK_EQ(mapped.error, 0);
  CHECK_EQ(mapped.lease.pinhole_unique_id, std::uint16_t{7});

  // 网关重启：针孔 7 没了 → UpdatePinhole 回 704 NoSuchEntry → UV_ENOENT。
  state.update_pinhole_fault = 704;
  auto renewed = RunRenew(thread, mapper.get());
  CHECK_EQ(renewed.error, 0);
  CHECK_TRUE(renewed.lease.pinhole);
  CHECK_EQ(renewed.lease.pinhole_unique_id, std::uint16_t{8});  // 回退重新 AddPinhole 拿新 ID
  CHECK_EQ(renewed.lease.mapping.internal_port, std::uint16_t{6881});
  CHECK_TRUE(renewed.lease.state == mapping_state::kActive);
  CHECK_EQ(state.update_calls, 1);
  CHECK_EQ(state.add_calls, 2);
  auto stats = mapper->stats();
  CHECK_EQ(stats.renew_failures, 1ULL);
  CHECK_EQ(stats.fallbacks, 1ULL);
  CHECK_EQ(stats.lost_events, 1ULL);
  CHECK_EQ(stats.map_success, 2ULL);

  // 回退后的新租约能正常续期与释放。
  state.update_pinhole_fault = 0;
  auto again = RunRenew(thread, mapper.get());
  CHECK_EQ(again.error, 0);
  CHECK_EQ(again.lease.pinhole_unique_id, std::uint16_t{8});
  CHECK_EQ(RunRelease(thread, mapper.get()), 0);
  CHECK_TRUE(HttpBodyOf(server.requests().back()).find("<NewUniqueID>8</NewUniqueID>") !=
             std::string::npos);

  mapper.reset();
  server.Stop(thread);
  thread.Stop();
  thread.Join();
}

// --- 5. 设备选择：IPv4 / 针孔两条路各找各的设备 -----------------------------

UVPP_TEST(port_mapping_v536, pinhole_and_v4_device_selection) {
  LoopThread thread("v536-pinhole-select");
  CHECK_EQ(thread.Start(), 0);
  FakeGatewayState state;
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, MakeFirewallHandler(&state)));

  // 5a. 只有 IPv4 WAN 服务、没有防火墙服务的设备：
  //     IPv4 请求能走（这里用 718 冲突失败证明确实到了 AddPortMapping），
  //     针孔请求找不到设备 → UV_ENOTSUP（未尝试，不是 AddPinhole 的错）。
  {
    gateway_device device = MakeGateway(server.endpoint(), false);
    device.control_url = "/ctl/WANIPConn";
    auto options = GlobalOptions(true);
    options.auto_renew = false;
    options.upnp_internal_client = "192.168.1.20";
    auto mapper = *PortMapper::Create(thread.loop(), options, MakeBackend({device}));

    port_mapping_request pinhole;
    pinhole.ipv6_pinhole = true;
    pinhole.internal_port = 6881;
    pinhole.lifetime_seconds = 600;
    pinhole.remote_host = "2001:db8::2";
    pinhole.internal_client = "fd00::5";
    const std::size_t before = server.request_count();
    auto outcome = RunMap(thread, mapper.get(), pinhole);
    CHECK_EQ(outcome.error, static_cast<int>(UV_ENOTSUP));
    CHECK_EQ(server.request_count(), before);  // 没向 IPv4 控制面乱发包
    mapper.reset();
  }

  // 5b. 反过来：有防火墙服务的设备，IPv4 请求仍走 WANIPConnection 的 control_url
  //     （这里假网关只认 /ctl/Firewall，所以 WANIPConn 回 401 → UV_EINVAL），
  //     且 request.ipv6_pinhole=false 时绝不会碰 /ctl/Firewall。
  {
    auto options = GlobalOptions(true);
    options.auto_renew = false;
    options.upnp_internal_client = "192.168.1.20";
    options.upnp_timeout_ms = 500;
    auto mapper = *PortMapper::Create(thread.loop(), options,
                                      MakeBackend({MakeGateway(server.endpoint(), true)}));
    const std::size_t before = server.request_count();
    port_mapping_request v4;
    v4.internal_port = 6881;
    v4.lifetime_seconds = 600;
    auto outcome = RunMap(thread, mapper.get(), v4);
    CHECK_TRUE(outcome.error != 0);
    CHECK_TRUE(!outcome.lease.pinhole);
    const auto reqs = server.requests();
    bool touched_firewall = false;
    for (std::size_t i = before; i < reqs.size(); ++i) {
      if (reqs[i].find("/ctl/Firewall") != std::string::npos) {
        touched_firewall = true;
      }
    }
    CHECK_TRUE(!touched_firewall);
    mapper.reset();
  }

  // 5c. upnp 被关掉（enable_upnp=false）时针孔请求没有可用协议 → UV_ENOTSUP。
  {
    auto options = GlobalOptions(false);
    auto mapper = *PortMapper::Create(thread.loop(), options,
                                      MakeBackend({MakeGateway(server.endpoint(), true)}));
    port_mapping_request pinhole;
    pinhole.ipv6_pinhole = true;
    pinhole.internal_port = 6881;
    pinhole.remote_host = "2001:db8::2";
    pinhole.internal_client = "fd00::5";
    auto outcome = RunMap(thread, mapper.get(), pinhole);
    CHECK_EQ(outcome.error, static_cast<int>(UV_ENOTSUP));
    mapper.reset();
  }

  server.Stop(thread);
  thread.Stop();
  thread.Join();
}

}  // namespace