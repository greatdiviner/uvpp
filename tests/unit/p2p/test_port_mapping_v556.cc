// v5.56.0: `Socket::LocalIpv6()` —— 本机 IPv6 源地址自动挑选（针孔的"该拿哪个地址"问题），
// 以及 `Socket::MapPinholeAuto()` 一键针孔入口。
//
// 背景：v5.53.0 让针孔租约能产出直连候选了，但前提是调用方自己给出本机 IPv6
// （`request.internal_client` / `options.upnp_ipv6_internal_client`）。真实客户端并不知道
// "我这台机器该用哪个 IPv6"，让它自己遍历网卡是错误的做法——路由表才知道出口地址。
//
// 覆盖：
//   1. 显式绑定具体 IPv6（`[::1]:0`）时 `LocalIpv6()` 原样返回该地址（连回环也返回：
//      调用方显式选的路，库不替它否决）；
//   2. 未绑定（`0.0.0.0`）时走路由表探测：要么给出 `kGlobalUnicast`/`kUniqueLocal`，
//      要么以 libuv 负错误码失败——**绝不给链路本地/回环**（这种地址开针孔毫无意义）；
//   3. `MapPinholeAuto()` 尊重取消令牌（先查再动，`UV_ECANCELED`）；
//      探测目标给成 IPv4 → `UV_EAFNOSUPPORT`（`options.ipv6_probe_target` 生效）。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>
#include <uvpp/p2p/ip_capability.h>
#include <uvpp/p2p/port_mapper.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;
using namespace uvpp::nat;

struct Outcome {
  uvpp_test::Cell<int> status{-9999};
  uvpp_test::Cell<int> family{0};
  uvpp_test::Cell<int> address_class{0};
  uvpp_test::Cell<int> port{0};
};

}  // namespace

UVPP_TEST(port_mapping_v556, local_ipv6_returns_explicit_bind) {
  LoopThread thread("uvpp.port_mapping_v556.bind");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::p2p::Socket> socket;
  thread.RunInLoopSync([&]() {
    uvpp::p2p::P2pOptions options;
    options.bind = Endpoint::LoopbackIpv6(0);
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

  Outcome outcome;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> s, Outcome* out) -> Task<void> {
      auto local = co_await s->LocalIpv6(uvpp::CancelToken{});
      if (!local) {
        out->status = local.error();
        co_return;
      }
      out->status = 0;
      out->family = local->family();
      out->address_class = static_cast<int>(uvpp::p2p::ClassifyIpv6Address(*local));
      out->port = local->port();
    }(socket, &outcome));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return outcome.status.get() != -9999; }, 5s));
  CHECK_EQ(outcome.status.get(), 0);
  // 显式绑定 `[::1]:0` → 原样返回，端口仍是 0。
  CHECK_EQ(outcome.family.get(), static_cast<int>(AF_INET6));
  CHECK_EQ(outcome.address_class.get(),
           static_cast<int>(uvpp::p2p::ipv6_address_class::kLoopback));
  CHECK_EQ(outcome.port.get(), 0);

  thread.RunInLoopSync([&]() { socket.reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapping_v556, local_ipv6_probe_yields_usable_or_fails) {
  LoopThread thread("uvpp.port_mapping_v556.probe");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::p2p::Socket> socket;
  thread.RunInLoopSync([&]() {
    uvpp::p2p::P2pOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);  // 没绑具体 IPv6 → 走路由表探测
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

  Outcome outcome;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> s, Outcome* out) -> Task<void> {
      auto local = co_await s->LocalIpv6(uvpp::CancelToken{});
      if (!local) {
        out->status = local.error();
        co_return;
      }
      out->status = 0;
      out->family = local->family();
      out->address_class = static_cast<int>(uvpp::p2p::ClassifyIpv6Address(*local));
    }(socket, &outcome));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return outcome.status.get() != -9999; }, 5s));

  if (outcome.status.get() == 0) {
    CHECK_EQ(outcome.family.get(), static_cast<int>(AF_INET6));
    const auto cls = static_cast<uvpp::p2p::ipv6_address_class>(outcome.address_class.get());
    const bool usable = cls == uvpp::p2p::ipv6_address_class::kGlobalUnicast ||
                        cls == uvpp::p2p::ipv6_address_class::kUniqueLocal;
    CHECK_TRUE(usable);
  } else {
    // 这台机器没有 IPv6 出口时，必须是一个说得清的负错误码，不能静默给个不可用地址。
    CHECK_TRUE(outcome.status.get() < 0);
    const bool expected =
        outcome.status.get() == static_cast<int>(UV_EADDRNOTAVAIL) ||
        outcome.status.get() == static_cast<int>(UV_ENETUNREACH) ||
        outcome.status.get() == static_cast<int>(UV_EAFNOSUPPORT) ||
        outcome.status.get() == static_cast<int>(UV_ENETDOWN);
    CHECK_TRUE(expected);
  }

  thread.RunInLoopSync([&]() { socket.reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapping_v556, map_pinhole_auto_honors_cancel) {
  LoopThread thread("uvpp.port_mapping_v556.cancel");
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

  uvpp::CancelSource cancel_source(thread.loop());
  cancel_source.Cancel();
  const uvpp::CancelToken canceled = cancel_source.Token();
  Outcome outcome;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> s, uvpp::CancelToken token,
                              Outcome* out) -> Task<void> {
      port_mapper_options options;
      auto mapped = co_await s->MapPinholeAuto(std::move(options), token);
      if (!mapped) {
        out->status = mapped.error();
        co_return;
      }
      out->status = 0;
    }(socket, canceled, &outcome));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return outcome.status.get() != -9999; }, 5s));
  CHECK_EQ(outcome.status.get(), static_cast<int>(UV_ECANCELED));

  thread.RunInLoopSync([&]() { socket.reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapping_v556, map_pinhole_auto_probe_target_family_gate) {
  LoopThread thread("uvpp.port_mapping_v556.target");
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

  Outcome outcome;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::p2p::Socket> s, Outcome* out) -> Task<void> {
      port_mapper_options options;
      options.ipv6_probe_target = Endpoint::LoopbackIpv4(53);  // 故意给成 IPv4
      auto mapped = co_await s->MapPinholeAuto(std::move(options), uvpp::CancelToken{});
      if (!mapped) {
        out->status = mapped.error();
        co_return;
      }
      out->status = 0;
    }(socket, &outcome));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return outcome.status.get() != -9999; }, 5s));
  CHECK_EQ(outcome.status.get(), static_cast<int>(UV_EAFNOSUPPORT));
  // 探测都没通过，不该留下任何映射候选或在途 PortMapper。
  CHECK_FALSE(socket->port_mapping_candidate().has_value());

  thread.RunInLoopSync([&]() { socket.reset(); });
  thread.Stop();
  thread.Join();
}
