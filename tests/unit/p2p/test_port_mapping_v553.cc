// v5.53.0: IPv6 针孔租约 → 直连候选（`BuildPinholeCandidate` / `UpsertPinholeCandidate`），
// 以及 `p2p::Socket::MapPortAuto` 针孔路径的本地地址收口。
//
// 背景：IGDv2 `AddPinhole` 只放行"本机 IPv6 + 内部端口"，网关**不返回外部端点**，
// 所以 `mapping_lease::external_endpoint` 为空、`BuildMappingCandidate()` 必然 `UV_EINVAL`，
// 针孔租约过去一个候选都产不出来 —— P2P 侧拿到针孔却无从注入。
//
// 覆盖：
//   1. 成功路径：global unicast `2606:4700:4700::1111` 与 ULA `fd00::1` 都可建候选，
//      端点 = {本机 IPv6, internal_port}，`kDirectPublic` / `direct_public` /
//      默认优先级 / KCP+QUIC（TCP 映射再加 TCP）；
//   2. 地址闸门：回环 `::1`、链路本地 `fe80::1`、文档前缀 `2001:db8::1`（分类是 kOther）、
//      IPv4、空端点 → `UV_EADDRNOTAVAIL`，不产出"看起来公网其实不可达"的候选；
//   3. 租约闸门：非 pinhole / 非 Active / internal_port 0 / id 0 → `UV_EINVAL`；
//   4. Upsert 规则与普通映射一致：同 id 覆盖，同 (family, port) 只留更优优先级；
//   5. `Socket::MapPortAuto`：针孔请求没有本机 IPv6 客户端 → 发现/发包之前就 `UV_EINVAL`；
//      客户端给成 IPv4 → 同样 `UV_EINVAL`。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/p2p/nat_discovery.h>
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

constexpr const char* kGlobalV6 = "2606:4700:4700::1111";
constexpr const char* kUlaV6 = "fd00::1";

mapping_lease MakePinholeLease() {
  mapping_lease lease;
  lease.protocol = mapping_protocol::kUpnpIgd;
  lease.state = mapping_state::kActive;
  lease.pinhole = true;
  lease.pinhole_unique_id = 0x1234;
  lease.mapping.protocol = Protocol::kUdp;
  lease.mapping.internal_port = 51820;
  lease.mapping.external_port = 0;  // 针孔没有外部端口
  lease.mapping.lifetime_seconds = 3600;
  lease.expires_at_ns = 987654;
  return lease;
}

}  // namespace

UVPP_TEST(port_mapping_v553, pinhole_candidate_from_global_and_ula) {
  const mapping_lease lease = MakePinholeLease();
  const Endpoint local = Endpoint::FromString(kGlobalV6, 0);
  CHECK_TRUE(local.valid());
  CHECK_TRUE(local.family() == AF_INET6);

  auto built = uvpp::p2p::BuildPinholeCandidate(lease, local, 7);
  CHECK_TRUE(built.has_value());
  if (built) {
    CHECK_EQ(built->id, 7);
    CHECK_TRUE(built->endpoint.family() == AF_INET6);
    CHECK_EQ(built->endpoint.port(), 51820);
    CHECK_EQ(built->endpoint.ToString(), std::string("[") + kGlobalV6 + "]:51820");
    CHECK_TRUE(built->reachability == uvpp::P2pReachability::kDirectPublic);
    CHECK_TRUE(built->direct_public);
    CHECK_EQ(built->priority, uvpp::p2p::kDirectMappingCandidatePriority);
    CHECK_TRUE((built->transport_mask & (1u << static_cast<unsigned>(uvpp::P2pTransport::kKcp))) != 0);
    CHECK_TRUE((built->transport_mask & (1u << static_cast<unsigned>(uvpp::P2pTransport::kQuic))) != 0);
    CHECK_TRUE((built->transport_mask & (1u << static_cast<unsigned>(uvpp::P2pTransport::kTcp))) == 0);
  }

  // ULA 也可以直连打洞（优先级由调用方压），地址族分类走 kUniqueLocal。
  auto ula = uvpp::p2p::BuildPinholeCandidate(lease, Endpoint::FromString(kUlaV6, 0), 8, 60);
  CHECK_TRUE(ula.has_value());
  if (ula) {
    CHECK_EQ(ula->endpoint.port(), 51820);
    CHECK_EQ(ula->priority, 60u);
  }

  // TCP 映射的候选额外带 TCP 传输位。
  mapping_lease tcp = lease;
  tcp.mapping.protocol = Protocol::kTcp;
  auto tcp_built = uvpp::p2p::BuildPinholeCandidate(tcp, local, 9);
  CHECK_TRUE(tcp_built.has_value());
  if (tcp_built) {
    CHECK_TRUE((tcp_built->transport_mask & (1u << static_cast<unsigned>(uvpp::P2pTransport::kTcp))) != 0);
  }
}

UVPP_TEST(port_mapping_v553, pinhole_candidate_address_gates) {
  const mapping_lease lease = MakePinholeLease();
  struct Case {
    const char* address;
    int expected;
  };
  const Case cases[] = {
      {"::1", UV_EADDRNOTAVAIL},          // 回环
      {"fe80::1", UV_EADDRNOTAVAIL},      // 链路本地
      {"2001:db8::1", UV_EADDRNOTAVAIL},  // 文档前缀，分类 kOther
      {"::ffff:192.168.1.5", UV_EADDRNOTAVAIL},  // IPv4-mapped
      {"ff02::1", UV_EADDRNOTAVAIL},      // 组播
  };
  for (const Case& item : cases) {
    const Endpoint local = Endpoint::FromString(item.address, 0);
    CHECK_TRUE(local.valid());
    auto built = uvpp::p2p::BuildPinholeCandidate(lease, local, 1);
    CHECK_FALSE(built.has_value());
    if (!built) {
      CHECK_EQ(built.error(), item.expected);
    }
  }

  // IPv4 / 空端点都不接受。
  auto v4 = uvpp::p2p::BuildPinholeCandidate(lease, Endpoint::FromString("192.168.1.5:0", 0), 1);
  CHECK_FALSE(v4.has_value());
  if (!v4) {
    CHECK_EQ(v4.error(), static_cast<int>(UV_EADDRNOTAVAIL));
  }
  auto empty = uvpp::p2p::BuildPinholeCandidate(lease, Endpoint{}, 1);
  CHECK_FALSE(empty.has_value());
  if (!empty) {
    CHECK_EQ(empty.error(), static_cast<int>(UV_EADDRNOTAVAIL));
  }
}

UVPP_TEST(port_mapping_v553, pinhole_candidate_lease_gates) {
  const Endpoint local = Endpoint::FromString(kGlobalV6, 0);
  const mapping_lease base = MakePinholeLease();

  mapping_lease not_pinhole = base;
  not_pinhole.pinhole = false;
  auto a = uvpp::p2p::BuildPinholeCandidate(not_pinhole, local, 1);
  CHECK_FALSE(a.has_value());
  if (!a) {
    CHECK_EQ(a.error(), static_cast<int>(UV_EINVAL));
  }

  mapping_lease inactive = base;
  inactive.state = mapping_state::kFailed;
  auto b = uvpp::p2p::BuildPinholeCandidate(inactive, local, 1);
  CHECK_FALSE(b.has_value());
  if (!b) {
    CHECK_EQ(b.error(), static_cast<int>(UV_EINVAL));
  }

  mapping_lease no_port = base;
  no_port.mapping.internal_port = 0;
  auto c = uvpp::p2p::BuildPinholeCandidate(no_port, local, 1);
  CHECK_FALSE(c.has_value());
  if (!c) {
    CHECK_EQ(c.error(), static_cast<int>(UV_EINVAL));
  }

  auto d = uvpp::p2p::BuildPinholeCandidate(base, local, 0);
  CHECK_FALSE(d.has_value());
  if (!d) {
    CHECK_EQ(d.error(), static_cast<int>(UV_EINVAL));
  }
}

UVPP_TEST(port_mapping_v553, pinhole_upsert_dedup_and_replace) {
  const mapping_lease lease = MakePinholeLease();
  const Endpoint local = Endpoint::FromString(kGlobalV6, 0);

  std::vector<uvpp::P2pCandidate> candidates;
  uvpp::p2p::mapping_candidate_meta meta;
  CHECK_TRUE(uvpp::p2p::UpsertPinholeCandidate(candidates, lease, local, 1, &meta));
  CHECK_EQ(candidates.size(), 1u);
  CHECK_TRUE(meta.protocol == mapping_protocol::kUpnpIgd);
  CHECK_EQ(meta.expires_at_ns, 987654ULL);
  // 针孔没有外部端口，external_port(0) != internal_port(51820)，不算固定外部端口。
  CHECK_FALSE(meta.fixed_external_port);

  // 同 id 再来一次 → 覆盖（不是新增）。
  CHECK_TRUE(uvpp::p2p::UpsertPinholeCandidate(candidates, lease, local, 1));
  CHECK_EQ(candidates.size(), 1u);

  // 同 (family, port) 已有更优优先级 → 拒绝且列表不变。
  uvpp::P2pCandidate better;
  better.id = 2;
  const std::string bracketed = std::string("[") + kGlobalV6 + "]:51820";
  better.endpoint = Endpoint::FromString(bracketed.c_str(), 0);
  better.priority = 5;
  better.reachability = uvpp::P2pReachability::kDirectPublic;
  candidates.push_back(better);
  CHECK_FALSE(uvpp::p2p::UpsertPinholeCandidate(candidates, lease, local, 1));
  CHECK_EQ(candidates.size(), 2u);

  // 更优的针孔请求（优先级 3）替换同 id 与同 (family, port) 两个条目。
  auto stronger = uvpp::p2p::BuildPinholeCandidate(lease, local, 1, 3);
  CHECK_TRUE(stronger.has_value());
  std::vector<uvpp::P2pCandidate> one{*stronger};
  uvpp::P2pCandidate other;
  other.id = 9;
  other.endpoint = Endpoint::FromString("[2001:db8::9]:5000", 0);
  other.priority = 100;
  one.push_back(other);
  CHECK_TRUE(uvpp::p2p::UpsertPinholeCandidate(one, lease, local, 1));
  CHECK_EQ(one.size(), 2u);
  for (const auto& candidate : one) {
    if (candidate.id == 1) {
      CHECK_EQ(candidate.priority, uvpp::p2p::kDirectMappingCandidatePriority);
    }
  }

  // 坏地址时 Upsert 返回 false 且不动列表（保持"注入失败不破坏现有候选"语义）。
  std::vector<uvpp::P2pCandidate> untouched{*stronger};
  CHECK_FALSE(uvpp::p2p::UpsertPinholeCandidate(untouched, lease, Endpoint::FromString("fe80::1", 0), 1));
  CHECK_EQ(untouched.size(), 1u);
}

UVPP_TEST(port_mapping_v553, socket_pinhole_requires_local_ipv6) {
  LoopThread thread("uvpp.port_mapping_v553.socket");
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
    thread.Stop();
    thread.Join();
    return;
  }

  struct Outcome {
    uvpp_test::Cell<int> status{-9999};
  };
  // 1) 针孔请求 + 两个客户端字段都空 → 早退 UV_EINVAL（不做网关发现）。
  // 2) 针孔请求 + 客户端给成 IPv4 → 同样 UV_EINVAL。
  const char* clients[] = {"", "192.168.1.5"};
  for (const char* client : clients) {
    Outcome outcome;
    const std::string text = client;
    thread.RunInLoopSync([&]() {
      UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> s, std::string text,
                                uvpp_test::Cell<int>* st) -> Task<void> {
        port_mapping_request request;
        request.protocol = Protocol::kUdp;
        request.internal_port = s->port();
        request.ipv6_pinhole = true;
        request.internal_client = text;
        port_mapper_options options;
        options.discovery.gateway_override = Endpoint::LoopbackIpv4(1);
        auto result = co_await s->MapPortAuto(std::move(request), std::move(options),
                                              uvpp::CancelToken{});
        if (!result) {
          *st = result.error();
          co_return;
        }
        *st = 0;
      }(socket, text, &outcome.status));
    });
    CHECK_TRUE(uvpp_test::WaitFor([&] { return outcome.status.get() != -9999; }, 5s));
    CHECK_EQ(outcome.status.get(), static_cast<int>(UV_EINVAL));
  }
  // 早退路径不该留下 PortMapper / 候选。
  CHECK_FALSE(socket->port_mapping_candidate().has_value());

  thread.RunInLoopSync([&]() { socket.reset(); });
  thread.Stop();
  thread.Join();
}
