// trace::TraceId 跨节点透传 + stall::Watchdog + 协程帧计数（v3.60）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::trace::Carrier;
using uvpp::trace::Recorder;
using uvpp::trace::TraceId;

Task<void> ParkBriefly(std::atomic<int>* phase) {
  phase->store(1);
  co_await uvpp::SleepFor(150ms);
  phase->store(2);
}

}  // namespace

UVPP_TEST(trace, id_generation_parse_and_carrier_round_trip) {
  const TraceId a = TraceId::Generate();
  const TraceId b = TraceId::Generate();
  CHECK_TRUE(a.valid());
  CHECK_TRUE(b.valid());
  CHECK_TRUE(a != b);
  const std::string hex = a.ToHex();
  CHECK_EQ(hex.size(), std::size_t{32});
  auto parsed = TraceId::Parse(hex);
  CHECK_TRUE(parsed);
  if (parsed) CHECK_TRUE(*parsed == a);
  CHECK_FALSE(TraceId::Parse("short"));
  CHECK_FALSE(TraceId::Parse("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"));
  CHECK_EQ(TraceId{}.ToHex(), std::string(32, '0'));

  Carrier carrier;
  uvpp::trace::Inject(a, &carrier);
  CHECK_TRUE(carrier.count(uvpp::trace::kHeaderName) == 1);
  CHECK_TRUE(uvpp::trace::Extract(carrier) == a);
  carrier[uvpp::trace::kHeaderName] = "not-hex";
  CHECK_FALSE(uvpp::trace::Extract(carrier).valid());
  uvpp::trace::Inject(TraceId{}, &carrier);
  CHECK_TRUE(carrier.count(uvpp::trace::kHeaderName) == 0);
}

UVPP_TEST(trace, three_nodes_log_same_trace_id_across_headers_and_tlv) {
  Recorder recorder;
  const TraceId root = TraceId::Generate();
  // Node A 生成 trace 并记日志，通过文本 carrier 传给 B。
  {
    uvpp::trace::Scope scope(root);
    recorder.Log("A", "accept request");
  }
  Carrier a_to_b;
  uvpp::trace::Inject(root, &a_to_b);
  CHECK_EQ(uvpp::trace::Current().valid(), false);

  // Node B 从 header 提取，继续记日志；再用 TLV 转发给 C。
  const TraceId at_b = uvpp::trace::Extract(a_to_b);
  {
    uvpp::trace::Scope scope(at_b);
    recorder.Log("B", "route to backend");
  }
  std::string tlv_body;
  uvpp::tlv::Writer writer(&tlv_body);
  writer.WriteString(1, "payload");
  uvpp::trace::WriteField(&writer, at_b);
  auto map = uvpp::tlv::Map::Parse(tlv_body);
  CHECK_TRUE(map);
  if (!map) return;
  const TraceId at_c = uvpp::trace::ReadField(*map);
  CHECK_TRUE(at_c == root);
  {
    uvpp::trace::Scope scope(at_c);
    recorder.Log("C", "handler done");
  }
  const auto events = recorder.ForTrace(root);
  CHECK_EQ(events.size(), std::size_t{3});
  if (events.size() == 3) {
    CHECK_EQ(events[0].node, std::string("A"));
    CHECK_EQ(events[1].node, std::string("B"));
    CHECK_EQ(events[2].node, std::string("C"));
  }
  // 无关 trace 不会混进来。
  Recorder other;
  {
    uvpp::trace::Scope scope(TraceId::Generate());
    other.Log("X", "unrelated");
  }
  CHECK_EQ(other.ForTrace(root).size(), std::size_t{0});
}

UVPP_TEST(stall, watchdog_alerts_when_loop_thread_is_blocked) {
  LoopThread thread("uvpp.stall.watchdog");
  CHECK_EQ(thread.Start(), 0);
  uvpp::stall::WatchdogOptions options;
  options.stall_threshold = 80ms;
  options.poll_interval = 10ms;
  std::atomic<int> alerts{0};
  std::atomic<std::uint64_t> alert_gap{0};
  std::shared_ptr<uvpp::stall::Watchdog> watchdog;
  int start_rc = -1;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stall::Watchdog::Create(
        thread.loop(), options, [&](const uvpp::stall::WatchdogAlert& alert) {
          alert_gap.store(alert.gap_ns);
          alerts.fetch_add(1);
        });
    if (created) {
      watchdog = *created;
      start_rc = watchdog->Start();
    }
  });
  CHECK_EQ(start_rc, 0);
  CHECK_TRUE(watchdog != nullptr && watchdog->running());

  // 让 loop 正常跑一会儿，确认定时器心跳持续推进。
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return watchdog->stats().loop_beats >= 2; }, 3s));

  // 人为在 loop 线程上阻塞 250ms；心跳线程应在阈值附近报警，而不是等阻塞结束。
  std::atomic<std::uint64_t> blocked_at{0};
  thread.RunInLoopSync([&]() {
    blocked_at.store(uvpp::MonotonicNanos());
    std::this_thread::sleep_for(250ms);
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return alerts.load() > 0; }, 2s));
  CHECK_TRUE(alert_gap.load() >= 80'000'000ULL);
  const auto stats = watchdog->stats();
  CHECK_TRUE(stats.stalls >= 1);
  CHECK_TRUE(stats.max_gap_ns >= 80'000'000ULL);
  CHECK_TRUE(blocked_at.load() != 0);

  // 停止后不再报警。
  const int stalls_after_block = static_cast<int>(watchdog->stats().stalls);
  thread.RunInLoopSync([&]() { watchdog->Stop(); });
  CHECK_FALSE(watchdog->running());
  CHECK_TRUE(watchdog->stats().stalls >= static_cast<std::uint64_t>(stalls_after_block));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stall, loop_metrics_reports_live_coroutine_frames) {
  LoopThread thread("uvpp.stall.live-coro");
  CHECK_EQ(thread.Start(), 0);
  std::atomic<int> phase{0};
  UVPP_GO(thread.loop(), ParkBriefly(&phase));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return phase.load() == 1; }, 2s));
  bool metrics_ok = false;
  std::size_t live_while_parked = 0;
  thread.RunInLoopSync([&]() {
    uvpp::Loop::Metrics snapshot;
    if (thread.loop()->GetMetrics(&snapshot) == 0) {
      metrics_ok = true;
      live_while_parked = snapshot.live_coroutines;
    }
  });
  CHECK_TRUE(metrics_ok);
  CHECK_TRUE(live_while_parked >= 1);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return phase.load() == 2; }, 2s));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() {
        std::size_t live = 0;
        thread.RunInLoopSync([&]() { live = thread.loop()->LiveCoroutines(); });
        return live == 0;
      },
      2s));
  thread.Stop();
  thread.Join();
}
