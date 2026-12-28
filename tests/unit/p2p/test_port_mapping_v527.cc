// v5.27.0: IPv6 SSDP discovery ([ff02::c]:1900 + WANIPv6FirewallControl ST) and
// the IGDv2 IPv6 firewall pinhole client (Add/Update/Delete/Get/Check).
//
// Everything below runs against a loopback fake SOAP endpoint; the on-wire IPv6
// multicast probe itself is BLOCKED here (see docs/PLAN-PORT-MAPPING.md §22).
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

std::string SoapOk(std::string_view action, std::string_view inner = {}) {
  const std::string service(kFirewallServiceType);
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

std::shared_ptr<UpnpIgd> MakeClient(LoopThread& thread, const Endpoint& endpoint,
                                    std::string_view service_type, bool* ok) {
  upnp_igd_options options;
  options.control_endpoint = endpoint;
  options.control_url = "/ctl/Firewall";
  options.service_type = std::string(service_type);
  options.timeout_ms = 500;
  std::shared_ptr<UpnpIgd> igd;
  thread.RunInLoopSync([&]() {
    auto created = UpnpIgd::Create(thread.loop(), options);
    if (created) {
      igd = *created;
    }
  });
  *ok = igd != nullptr;
  return igd;
}

// --- 1. IPv6 M-SEARCH 头部 ---------------------------------------------------

UVPP_TEST(nat_v527, ssdp_msearch_ipv6_host_header) {
  const std::string ipv4 = SsdpBuildMSearch();
  CHECK_TRUE(ipv4.find("HOST: 239.255.255.250:1900\r\n") != std::string::npos);
  CHECK_TRUE(ipv4.find(std::string(kUpnpIgdSearchTarget)) != std::string::npos);
  // 默认（第三参为空）必须和 v5.22 的线格式逐字节一致。
  CHECK_EQ(ipv4, SsdpBuildMSearch(kUpnpIgdSearchTarget, 1));

  const std::string ipv6 =
      SsdpBuildMSearch(kUpnpIpv6FirewallSearchTarget, 2, "[ff02::c]:1900");
  CHECK_TRUE(ipv6.find("HOST: [ff02::c]:1900\r\n") != std::string::npos);
  CHECK_TRUE(ipv6.find(std::string(kUpnpIpv6FirewallSearchTarget)) != std::string::npos);
  CHECK_TRUE(ipv6.find("MX: 2\r\n") != std::string::npos);
  CHECK_TRUE(ipv6.find("MAN: \"ssdp:discover\"\r\n") != std::string::npos);
  // 不带方括号的 IPv6 字面量不是合法 HOST，这里只确认我们用的是带括号形式。
  CHECK_TRUE(ipv6.find("HOST: ff02::c") == std::string::npos);

  // IPv6 组播地址与端口常量，供发现层拼 HOST 头用。
  CHECK_EQ(std::string(kSsdpMulticastIpv6), std::string("ff02::c"));
  CHECK_EQ(static_cast<int>(kSsdpPort), 1900);
  CHECK_EQ(std::string(kUpnpIpv6FirewallSearchTarget),
           std::string("urn:schemas-upnp-org:service:WANIPv6FirewallControl:1"));
}

// --- 2. 防火墙服务识别与选择 -------------------------------------------------

UVPP_TEST(nat_v527, ipv6_firewall_service_selection) {
  CHECK_TRUE(IsWanIpv6FirewallServiceType(kFirewallServiceType));
  CHECK_TRUE(IsWanIpv6FirewallServiceType(
      "urn:schemas-upnp-org:service:WANIPv6FirewallControl:2"));
  CHECK_FALSE(IsWanIpv6FirewallServiceType(
      "urn:schemas-upnp-org:service:WANIPConnection:2"));
  CHECK_FALSE(IsWanIpv6FirewallServiceType(""));

  upnp_description desc;
  upnp_service wan;
  wan.service_type = "urn:schemas-upnp-org:service:WANIPConnection:2";
  wan.service_id = "urn:upnp-org:serviceId:WANIPConn1";
  wan.control_url = "/ctl/IPConn";
  upnp_service firewall;
  firewall.service_type = std::string(kFirewallServiceType);
  firewall.service_id = "urn:upnp-org:serviceId:WANIPv6FC1";
  firewall.control_url = "/ctl/IPv6FC";
  desc.services.push_back(wan);
  desc.services.push_back(firewall);

  const upnp_service* fw = SelectWanIpv6FirewallService(desc);
  CHECK_TRUE(fw != nullptr);
  if (fw != nullptr) {
    CHECK_EQ(fw->control_url, std::string("/ctl/IPv6FC"));
    CHECK_EQ(fw->service_id, std::string("urn:upnp-org:serviceId:WANIPv6FC1"));
  }
  // IPv4 端口映射仍选 WANIPConnection，两者互不干扰。
  const upnp_service* ipv4 = SelectWanConnectionService(desc);
  CHECK_TRUE(ipv4 != nullptr);
  if (ipv4 != nullptr) {
    CHECK_EQ(ipv4->control_url, std::string("/ctl/IPConn"));
  }

  // 没有 controlURL 的服务不可用；只有 IGDv1 设备时返回 nullptr。
  upnp_description no_url;
  upnp_service broken = firewall;
  broken.control_url.clear();
  no_url.services.push_back(broken);
  CHECK_TRUE(SelectWanIpv6FirewallService(no_url) == nullptr);

  upnp_description only_v1;
  only_v1.services.push_back(wan);
  CHECK_TRUE(SelectWanIpv6FirewallService(only_v1) == nullptr);
}

// --- 3. 针孔参数的线格式与应答解析 -------------------------------------------

UVPP_TEST(nat_v527, pinhole_codecs_and_parsers) {
  upnp_pinhole_request request;
  request.remote_host = "2001:db8::1";
  request.remote_port = 443;
  request.internal_client = "2001:db8::10";
  request.internal_port = 51820;
  request.protocol = Protocol::kUdp;
  request.lease_seconds = 3600;
  const std::string args = UpnpBuildAddPinholeArgs(request);
  CHECK_TRUE(args.find("<NewRemoteHost>2001:db8::1</NewRemoteHost>") != std::string::npos);
  CHECK_TRUE(args.find("<NewRemotePort>443</NewRemotePort>") != std::string::npos);
  CHECK_TRUE(args.find("<NewInternalClient>2001:db8::10</NewInternalClient>") !=
             std::string::npos);
  CHECK_TRUE(args.find("<NewInternalPort>51820</NewInternalPort>") != std::string::npos);
  CHECK_TRUE(args.find("<NewProtocol>UDP</NewProtocol>") != std::string::npos);
  CHECK_TRUE(args.find("<NewLeaseTime>3600</NewLeaseTime>") != std::string::npos);
  // 字段顺序是协议要求的一部分（IGDv2 §5.A.2.1），首尾顺序要对上。
  CHECK_TRUE(args.rfind("<NewRemoteHost>", 0) == 0);
  CHECK_TRUE(args.find("</NewLeaseTime>") == args.size() - std::string("</NewLeaseTime>").size());

  upnp_pinhole_request wildcard;
  wildcard.internal_client = "2001:db8::10";
  const std::string wildcard_args = UpnpBuildAddPinholeArgs(wildcard);
  CHECK_TRUE(wildcard_args.find("<NewRemoteHost></NewRemoteHost>") != std::string::npos);
  CHECK_TRUE(wildcard_args.find("<NewRemotePort>0</NewRemotePort>") != std::string::npos);
  CHECK_TRUE(wildcard_args.find("<NewInternalPort>0</NewInternalPort>") != std::string::npos);
  CHECK_TRUE(wildcard_args.find("<NewLeaseTime>3600</NewLeaseTime>") != std::string::npos);

  CHECK_TRUE(UpnpBuildUpdatePinholeArgs(7, 120).find("<NewUniqueID>7</NewUniqueID>") == 0);
  CHECK_TRUE(UpnpBuildUpdatePinholeArgs(7, 120).find("<NewLeaseTime>120</NewLeaseTime>") !=
             std::string::npos);
  CHECK_EQ(UpnpBuildDeletePinholeArgs(4097), std::string("<NewUniqueID>4097</NewUniqueID>"));
  CHECK_EQ(UpnpBuildGetPinholePacketsArgs(3), std::string("<NewUniqueID>3</NewUniqueID>"));
  CHECK_EQ(UpnpBuildCheckPinholeWorkingArgs(3), std::string("<NewUniqueID>3</NewUniqueID>"));

  auto status = ParseUpnpFirewallStatus(
      "<NewFirewallEnabled>1</NewFirewallEnabled>"
      "<NewInboundPinholeAllowed>0</NewInboundPinholeAllowed>");
  CHECK_TRUE(status.has_value());
  if (status) {
    CHECK_TRUE(status->firewall_enabled);
    CHECK_FALSE(status->inbound_pinhole_allowed);
  }
  CHECK_FALSE(ParseUpnpFirewallStatus("<NewFirewallEnabled>maybe</NewFirewallEnabled>").has_value());
  // 不认识的应答（两个字段都缺）按 EPROTO 处理，不能当成"防火墙关着"。
  CHECK_FALSE(ParseUpnpFirewallStatus("<X/>").has_value());
  // 省略 `New` 前缀的固件也能解析，缺的那一项保持默认 false。
  auto unprefixed = ParseUpnpFirewallStatus("<InboundPinholeAllowed>1</InboundPinholeAllowed>");
  CHECK_TRUE(unprefixed.has_value());
  if (unprefixed) {
    CHECK_FALSE(unprefixed->firewall_enabled);
    CHECK_TRUE(unprefixed->inbound_pinhole_allowed);
  }

  auto id = ParseUpnpAddPinholeResponse("<NewUniqueID>4097</NewUniqueID>");
  CHECK_TRUE(id.has_value());
  if (id) {
    CHECK_EQ(static_cast<int>(*id), 4097);
  }
  CHECK_FALSE(ParseUpnpAddPinholeResponse("<NewUniqueID></NewUniqueID>").has_value());
  CHECK_FALSE(ParseUpnpAddPinholeResponse("<X/>").has_value());

  auto packets = ParseUpnpPinholePackets("<NewPinholePackets>42</NewPinholePackets>");
  CHECK_TRUE(packets.has_value());
  if (packets) {
    CHECK_EQ(static_cast<unsigned>(*packets), 42u);
  }
  CHECK_FALSE(ParseUpnpPinholePackets("<X/>").has_value());

  auto working = ParseUpnpPinholeWorking("<NewIsWorking>1</NewIsWorking>");
  CHECK_TRUE(working.has_value());
  if (working) {
    CHECK_TRUE(*working);
  }
  auto stopped = ParseUpnpPinholeWorking("<NewIsWorking>false</NewIsWorking>");
  CHECK_TRUE(stopped.has_value());
  if (stopped) {
    CHECK_FALSE(*stopped);
  }
  CHECK_FALSE(ParseUpnpPinholeWorking("<NewIsWorking>2</NewIsWorking>").has_value());
}

// --- 4. 针孔客户端端到端（假 SOAP 网关） -------------------------------------

UVPP_TEST(nat_v527, pinhole_client_end_to_end) {
  LoopThread thread;
  thread.Start();
  FakeSoapServer server;
  CHECK_TRUE(server.Start(thread, [](const std::string& request) -> std::string {
    const std::string action = SoapActionOf(request);
    if (action == "GetFirewallStatus") {
      return SoapOk(action,
                    "<NewFirewallEnabled>1</NewFirewallEnabled>"
                    "<NewInboundPinholeAllowed>1</NewInboundPinholeAllowed>");
    }
    if (action == "AddPinhole") {
      return SoapOk(action, "<NewUniqueID>4097</NewUniqueID>");
    }
    if (action == "GetPinholePackets") {
      return SoapOk(action, "<NewPinholePackets>17</NewPinholePackets>");
    }
    if (action == "CheckPinholeWorking") {
      return SoapOk(action, "<NewIsWorking>1</NewIsWorking>");
    }
    return SoapOk(action);
  }));

  bool ok = false;
  auto client = MakeClient(thread, server.endpoint(), kFirewallServiceType, &ok);
  CHECK_TRUE(ok);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<upnp_firewall_status> firewall;
  uvpp_test::Guarded<std::uint16_t> unique_id;
  uvpp_test::Guarded<std::uint32_t> packets;
  uvpp_test::Guarded<bool> working;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<UpnpIgd> igd,
                              uvpp_test::Guarded<upnp_firewall_status>* fw,
                              uvpp_test::Guarded<std::uint16_t>* uid,
                              uvpp_test::Guarded<std::uint32_t>* pkts,
                              uvpp_test::Guarded<bool>* wk,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto fw_status = co_await igd->GetFirewallStatus();
      if (!fw_status) {
        *st = fw_status.error();
        co_return;
      }
      fw->with([&](upnp_firewall_status& slot) { slot = *fw_status; });

      // 空 internal_client 属于调用方 bug，必须在发包前拦下。
      upnp_pinhole_request invalid;
      auto rejected = co_await igd->AddPinhole(invalid);
      if (rejected || rejected.error() != UV_EINVAL) {
        *st = rejected ? -1 : rejected.error();
        co_return;
      }

      upnp_pinhole_request request;
      request.remote_host = "2001:db8::1";
      request.remote_port = 443;
      request.internal_client = "2001:db8::10";
      request.internal_port = 51820;
      request.protocol = Protocol::kUdp;
      request.lease_seconds = 3600;
      auto added = co_await igd->AddPinhole(request);
      if (!added) {
        *st = added.error();
        co_return;
      }
      const std::uint16_t id = *added;
      uid->with([&](std::uint16_t& slot) { slot = id; });

      auto updated = co_await igd->UpdatePinhole(id, 120);
      if (!updated) {
        *st = updated.error();
        co_return;
      }
      auto counts = co_await igd->GetPinholePackets(id);
      if (!counts) {
        *st = counts.error();
        co_return;
      }
      pkts->with([&](std::uint32_t& slot) { slot = *counts; });

      auto alive = co_await igd->CheckPinholeWorking(id);
      if (!alive) {
        *st = alive.error();
        co_return;
      }
      wk->with([&](bool& slot) { slot = *alive; });

      auto deleted = co_await igd->DeletePinhole(id);
      if (!deleted) {
        *st = deleted.error();
        co_return;
      }
      *st = 0;
    }(client, &firewall, &unique_id, &packets, &working, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);

  const upnp_firewall_status fw = firewall.with([](const upnp_firewall_status& s) { return s; });
  CHECK_TRUE(fw.firewall_enabled);
  CHECK_TRUE(fw.inbound_pinhole_allowed);
  CHECK_EQ(static_cast<int>(unique_id.with([](const std::uint16_t& v) { return v; })), 4097);
  CHECK_EQ(static_cast<unsigned>(packets.with([](const std::uint32_t& v) { return v; })), 17u);
  CHECK_TRUE(working.with([](const bool& v) { return v; }));

  // 请求序列与 SOAP 载荷：Add 里必须带全六个参数，Update/Delete 只带 UniqueID(+租期)。
  const std::vector<std::string> requests = server.requests();
  CHECK_TRUE(requests.size() >= 5);
  std::vector<std::string> actions;
  for (const std::string& raw : requests) {
    actions.push_back(SoapActionOf(raw));
  }
  CHECK_EQ(actions.size() >= 5 ? actions[0] : std::string(), std::string("GetFirewallStatus"));
  CHECK_EQ(actions.size() >= 5 ? actions[1] : std::string(), std::string("AddPinhole"));
  CHECK_EQ(actions.size() >= 5 ? actions[2] : std::string(), std::string("UpdatePinhole"));
  CHECK_EQ(actions.size() >= 5 ? actions[3] : std::string(), std::string("GetPinholePackets"));
  CHECK_EQ(actions.size() >= 5 ? actions[4] : std::string(), std::string("CheckPinholeWorking"));
  if (requests.size() >= 2) {
    const std::string add_body = HttpBodyOf(requests[1]);
    CHECK_TRUE(add_body.find("<NewRemoteHost>2001:db8::1</NewRemoteHost>") != std::string::npos);
    CHECK_TRUE(add_body.find("<NewInternalClient>2001:db8::10</NewInternalClient>") !=
               std::string::npos);
    // SOAPACTION 头里带的是防火墙服务的命名空间，不是 WANIPConnection。
    CHECK_TRUE(requests[1].find("\"" + std::string(kFirewallServiceType) + "#AddPinhole\"") !=
               std::string::npos);
  }
  if (requests.size() >= 3) {
    const std::string update_body = HttpBodyOf(requests[2]);
    CHECK_TRUE(update_body.find("<NewUniqueID>4097</NewUniqueID>") != std::string::npos);
    CHECK_TRUE(update_body.find("<NewLeaseTime>120</NewLeaseTime>") != std::string::npos);
  }

  server.Stop(thread);
  thread.Stop();
  thread.Join();
}

// --- 5. 错误码映射 + 发现选项默认值 ------------------------------------------

UVPP_TEST(nat_v527, pinhole_fault_codes_and_gateway_options) {
  LoopThread thread;
  thread.Start();

  struct Case {
    int code;
    int expected;
  };
  const Case cases[] = {
      {701, UV_ENOSPC},  // PinholeSpaceExhausted -> 换设备/等回收
      {702, UV_EACCES},  // FirewallDisabled -> 用户去开防火墙
      {703, UV_EPERM},   // InboundPinholeNotAllowed -> 策略禁止
      {704, UV_ENOENT},  // NoSuchEntry -> 针孔已被对端清掉
      {705, UV_EINVAL},  // ProtocolNotSupported
      {708, UV_EINVAL},  // WildcardNotPermittedInSrcAddr
  };
  for (const Case& one : cases) {
    FakeSoapServer server;
    const int code = one.code;
    CHECK_TRUE(server.Start(thread, [code](const std::string& request) -> std::string {
      const std::string action = SoapActionOf(request);
      if (action == "AddPinhole" || action == "GetFirewallStatus") {
        return SoapFault(code);
      }
      return SoapOk(action);
    }));
    bool ok = false;
    auto client = MakeClient(thread, server.endpoint(), kFirewallServiceType, &ok);
    CHECK_TRUE(ok);
    uvpp_test::Cell<int> status{-9999};
    thread.RunInLoopSync([&]() {
      UVPP_GO(thread.loop(), [](std::shared_ptr<UpnpIgd> igd, uvpp_test::Cell<int>* st)
                                  -> Task<void> {
        upnp_pinhole_request request;
        request.internal_client = "2001:db8::10";
        request.internal_port = 51820;
        auto added = co_await igd->AddPinhole(request);
        *st = added ? 0 : added.error();
      }(client, &status));
    });
    // UV_ENOENT 正好是 -2，所以这里用一个不可能出现的哨兵值。
    CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -9999; }, 5s));
    CHECK_EQ(status.get(), one.expected);
    server.Stop(thread);
  }
  thread.Stop();
  thread.Join();

  // 发现选项：IPv6 探测默认开启，目标是 [ff02::c]:1900；关掉后不参与早退判断。
  gateway_discovery_options defaults;
  CHECK_TRUE(defaults.enable_upnp_ipv6);
  CHECK_EQ(defaults.ssdp_target_ipv6.ToString(), std::string("[ff02::c]:1900"));
  CHECK_EQ(defaults.ssdp_target_ipv6.family(), AF_INET6);
  CHECK_FALSE(defaults.ssdp_bind_ipv6.valid());
  CHECK_EQ(defaults.ssdp_ipv6_interface[0], '\0');

  gateway_device device;
  CHECK_FALSE(device.supports_ipv6_pinhole);
  CHECK_TRUE(device.ipv6_firewall_service_type.empty());
  CHECK_TRUE(device.ipv6_firewall_control_url.empty());
}

}  // namespace
