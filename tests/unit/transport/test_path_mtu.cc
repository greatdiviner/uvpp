// uvpp::net::PathMtu —— DF 探测控制器、阶梯回退与闲时门控（v3.59）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
#if UVPP_HAS_KCP
using uvpp::KcpOptions;
#if UVPP_HAS_KCP
using uvpp::KcpStream;
#endif  // UVPP_HAS_KCP
#endif  // UVPP_HAS_KCP
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::Udp;
using uvpp::net::PathMtu;
using uvpp::net::PathMtuOptions;

#if UVPP_HAS_KCP
Task<void> DialAndApply(Loop* loop, Endpoint peer, const PathMtu* mtu, int* applied_mtu,
                        int* apply_rc, int* done) {
  auto dialed = KcpStream::Dial(loop, peer, KcpOptions{});
  if (!dialed) {
    *apply_rc = dialed.error();
    *applied_mtu = -1;
    *done = 1;
    co_return;
  }
  auto stream = *dialed;
  *apply_rc = mtu->Apply(*stream);
  *applied_mtu = stream->Mtu();
  auto raised = stream->SetMtu(1300);
  (void)raised;
  stream->Close();
  *done = 1;
}
#endif  // UVPP_HAS_KCP

}  // namespace

UVPP_TEST(path_mtu, stepped_fallback_1500_to_1420_and_idle_gate) {
  PathMtuOptions options;
  options.initial_mtu = 1500;
  options.min_mtu = 576;
  options.step = 20;
  options.idle_gate_nanos = 1000;
  options.probe_interval_nanos = 100;
  auto created = PathMtu::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto& mtu = *created;
  CHECK_TRUE(mtu.current_mtu() == 1500);
  CHECK_TRUE(mtu.confirmed_mtu() == 0);
  CHECK_FALSE(mtu.converged());

  // 有业务流量时被门控，并计入 idle_deferred。
  mtu.OnActivity(500);
  CHECK_FALSE(mtu.NextProbe(1000).has_value());
  CHECK_TRUE(mtu.stats().idle_deferred >= 1);
  CHECK_FALSE(mtu.Idle(1499));

  // 空闲满门控后放行第一档 1500。
  auto first = mtu.NextProbe(1500);
  CHECK_TRUE(first.has_value() && *first == 1500);
  // 探测最小间隔：同一时刻再取被节流。
  CHECK_FALSE(mtu.NextProbe(1550).has_value());
  mtu.OnProbeResult(1500, false, 1500);
  CHECK_TRUE(mtu.blackhole_detected());
  CHECK_TRUE(mtu.current_mtu() == 1480);
  CHECK_TRUE(mtu.stats().fallback_steps == 1);
  CHECK_FALSE(mtu.converged());

  std::uint64_t now = 1600;
  std::size_t expected = 1480;
  while (expected > 1420) {
    // 没有新业务流量时门控通过；间隔正好满足。
    auto probe = mtu.NextProbe(now);
    CHECK_TRUE(probe.has_value());
    if (!probe) return;
    CHECK_TRUE(*probe == expected);
    mtu.OnProbeResult(*probe, false, now);
    expected -= 20;
    now += 100;
  }
  CHECK_TRUE(mtu.current_mtu() == 1420);
  auto good = mtu.NextProbe(now);
  CHECK_TRUE(good.has_value() && *good == 1420);
  mtu.OnProbeResult(1420, true, now);
  CHECK_TRUE(mtu.converged());
  CHECK_TRUE(mtu.confirmed_mtu() == 1420);
  CHECK_TRUE(mtu.current_mtu() == 1420);
  CHECK_FALSE(mtu.NextProbe(now + 100000).has_value());
  CHECK_TRUE(mtu.stats().probes_succeeded == 1);
  CHECK_TRUE(mtu.stats().probes_failed == 4);
  CHECK_TRUE(mtu.stats().blackholes == 4);
}

UVPP_TEST(path_mtu, floor_min_mtu_converges_after_failure) {
  PathMtuOptions options;
  options.initial_mtu = 600;
  options.min_mtu = 576;
  options.step = 20;
  options.idle_gate_nanos = 10;
  options.probe_interval_nanos = 5;
  auto created = PathMtu::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto& mtu = *created;
  std::uint64_t now = 100;
  auto p1 = mtu.NextProbe(now);
  CHECK_TRUE(p1.has_value() && *p1 == 600);
  mtu.OnProbeResult(600, false, now);
  CHECK_TRUE(mtu.current_mtu() == 580);
  now += 5;
  auto p2 = mtu.NextProbe(now);
  CHECK_TRUE(p2.has_value() && *p2 == 580);
  mtu.OnProbeResult(580, false, now);
  CHECK_TRUE(mtu.current_mtu() == 576);
  now += 5;
  auto p3 = mtu.NextProbe(now);
  CHECK_TRUE(p3.has_value() && *p3 == 576);
  mtu.OnProbeResult(576, false, now);
  CHECK_TRUE(mtu.converged());
  CHECK_TRUE(mtu.current_mtu() == 576);

  PathMtuOptions bad;
  bad.initial_mtu = 500;
  bad.min_mtu = 576;
  CHECK_FALSE(static_cast<bool>(PathMtu::Create(bad)));
}

#if UVPP_HAS_KCP
UVPP_TEST(path_mtu, apply_to_kcp_stream_and_set_dont_fragment) {
  PathMtuOptions options;
  options.initial_mtu = 1500;
  options.step = 20;
  auto created = PathMtu::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto& mtu = *created;
  mtu.OnProbeResult(1500, false);
  mtu.OnProbeResult(1480, false);
  mtu.OnProbeResult(1460, false);
  mtu.OnProbeResult(1440, false);
  mtu.OnProbeResult(1420, true);
  CHECK_TRUE(mtu.current_mtu() == 1420);

  LoopThread thread("uvpp.pathmtu.kcp");
  CHECK_EQ(thread.Start(), 0);
  int applied_mtu = 0;
  int apply_rc = -999;
  int done = 0;
  UVPP_GO(thread.loop(), DialAndApply(thread.loop(), Endpoint::LoopbackIpv4(19), &mtu,
                                      &applied_mtu, &apply_rc, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done == 1; }, 5s));
  CHECK_EQ(apply_rc, 0);
  CHECK_EQ(applied_mtu, 1420);

  int df_rc = -1;
  thread.RunInLoopSync([&]() {
    int error = 0;
    auto socket = Udp::Create(thread.loop(), &error);
    if (socket != nullptr) {
      const int bound = socket->Bind(Endpoint::LoopbackIpv4(0), 0);
      if (bound >= 0) {
        df_rc = uvpp::net::SetDontFragment(*socket, true);
        const int restored = uvpp::net::SetDontFragment(*socket, false);
        CHECK_EQ(restored, 0);
      }
    }
  });
  // Linux 支持 IP_MTU_DISCOVER；其它平台允许如实返回 ENOTSUP。
  CHECK_TRUE(df_rc == 0 || df_rc == UV_ENOTSUP);
  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_KCP
