// uvpp::metrics 轻量无依赖指标框架（v3.62）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/observability/metrics.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::metrics::CoreCategory;
using uvpp::metrics::MetricSample;
using uvpp::metrics::Registry;
using uvpp::metrics::Reporter;
using uvpp::metrics::ReporterOptions;
using uvpp::metrics::ReportBatch;
using uvpp::metrics::Kind;

const MetricSample* FindSample(const ReportBatch& batch, const std::string& name) {
  for (const auto& sample : batch.samples) {
    if (sample.name == name) return &sample;
  }
  return nullptr;
}

}  // namespace

#if UVPP_HAS_METRICS

UVPP_TEST(metrics, core_four_domains_aggregate_events_and_snapshot) {
  Registry registry;
  CHECK_TRUE(registry.size() >= 20);
  const auto& core = registry.core();
  CHECK_TRUE(core.connections_created != nullptr);
  CHECK_TRUE(core.transport_rtt_ms != nullptr);
  CHECK_TRUE(core.cache_resident_bytes != nullptr);
  CHECK_TRUE(core.hole_punch_check_ms != nullptr);

  // 连接
  core.connections_created->Add(3);
  core.connections_active->Set(2);
  core.connections_closed->Inc();
  core.connections_failed->Inc();
  core.connections_timeout->Inc();
  // 传输
  core.transport_tx_bytes->Add(1500);
  core.transport_rx_bytes->Add(900);
  core.transport_tx_packets->Add(2);
  core.transport_rx_packets->Add(1);
  core.transport_rtt_ms->Observe(12.5);
  core.transport_rtt_ms->Observe(80.0);
  core.transport_jitter_ms->Observe(3.0);
  core.transport_retransmits->Inc();
  core.transport_packet_loss->Inc();
  core.transport_queue_depth->Set(4);
  // 缓存
  core.cache_hits->Add(7);
  core.cache_misses->Add(2);
  core.cache_evictions->Inc();
  core.cache_resident_bytes->Set(4096);
  // 打洞
  core.hole_punch_stun_requests->Add(5);
  core.hole_punch_pairs_succeeded->Add(2);
  core.hole_punch_pairs_failed->Inc();
  core.hole_punch_check_ms->Observe(35.0);
  core.hole_punch_relay_fallbacks->Inc();

  auto* custom_counter = registry.AddCounter("custom.requests", "business requests");
  auto* custom_gauge = registry.AddGauge("custom.workers", "worker count");
  auto* custom_hist = registry.AddHistogram("custom.latency_ms", {10.0, 100.0}, "custom latency");
  CHECK_TRUE(custom_counter != nullptr && custom_gauge != nullptr && custom_hist != nullptr);
  CHECK_TRUE(registry.AddCounter("custom.requests") == nullptr);  // 重名拒绝
  CHECK_TRUE(registry.AddHistogram("custom.bad_bounds", {10.0, 5.0}) == nullptr);
  custom_counter->Add(11);
  custom_gauge->Set(3);
  custom_hist->Observe(5.0);
  custom_hist->Observe(50.0);
  custom_hist->Observe(500.0);

  std::vector<ReportBatch> batches;
  ReporterOptions options;
  options.delta = true;
  options.callback = [&](const ReportBatch& batch) { batches.push_back(batch); };
  auto created = Reporter::Create(&registry, options);
  CHECK_TRUE(created);
  if (!created) return;
  auto reporter = std::move(*created);
  CHECK_EQ(reporter->ReportNow(), 0);
  CHECK_EQ(batches.size(), std::size_t{1});
  const ReportBatch& batch = batches[0];
  CHECK_EQ(batch.sequence, std::uint64_t{1});
  CHECK_TRUE(batch.delta);

  const MetricSample* created_sample = FindSample(batch, "uvpp.connections.created");
  CHECK_TRUE(created_sample != nullptr);
  if (created_sample != nullptr) {
    CHECK_EQ(created_sample->counter_value, std::uint64_t{3});
    CHECK_TRUE(created_sample->category == CoreCategory::kConnection);
    CHECK_TRUE(created_sample->kind == Kind::kCounter);
  }
  const MetricSample* active = FindSample(batch, "uvpp.connections.active");
  CHECK_TRUE(active != nullptr);
  if (active != nullptr) {
    CHECK_EQ(active->gauge_value, std::int64_t{2});
    CHECK_FALSE(active->is_delta);
  }
  const MetricSample* rtt = FindSample(batch, "uvpp.transport.rtt_ms");
  CHECK_TRUE(rtt != nullptr);
  if (rtt != nullptr) {
    CHECK_EQ(rtt->histogram_count, std::uint64_t{2});
    CHECK_TRUE(rtt->histogram_sum > 92.4 && rtt->histogram_sum < 92.6);
    CHECK_EQ(rtt->histogram_bounds.size(), std::size_t{9});
    CHECK_EQ(rtt->histogram_buckets.size(), std::size_t{10});
    if (rtt->histogram_buckets.size() == 10) {
      CHECK_EQ(rtt->histogram_buckets[3], std::uint64_t{1});  // 12.5 in (10, 20]
      CHECK_EQ(rtt->histogram_buckets[5], std::uint64_t{1});  // 80 in (50, 100]
    }
    CHECK_TRUE(rtt->category == CoreCategory::kTransport);
  }
  const MetricSample* resident = FindSample(batch, "uvpp.cache.resident_bytes");
  CHECK_TRUE(resident != nullptr);
  if (resident != nullptr) CHECK_EQ(resident->gauge_value, std::int64_t{4096});
  const MetricSample* pair_ok = FindSample(batch, "uvpp.hole_punch.pairs_succeeded");
  CHECK_TRUE(pair_ok != nullptr);
  if (pair_ok != nullptr) {
    CHECK_EQ(pair_ok->counter_value, std::uint64_t{2});
    CHECK_TRUE(pair_ok->category == CoreCategory::kHolePunch);
  }
  const MetricSample* custom_h = FindSample(batch, "custom.latency_ms");
  CHECK_TRUE(custom_h != nullptr);
  if (custom_h != nullptr) {
    CHECK_EQ(custom_h->histogram_count, std::uint64_t{3});
    if (custom_h->histogram_buckets.size() == 3) {
      CHECK_EQ(custom_h->histogram_buckets[0], std::uint64_t{1});  // 5 <= 10
      CHECK_EQ(custom_h->histogram_buckets[1], std::uint64_t{1});  // 50 in (10, 100]
      CHECK_EQ(custom_h->histogram_buckets[2], std::uint64_t{1});  // 500 > 100
    }
  }
  const auto metadata = registry.metadata();
  CHECK_EQ(metadata.size(), registry.size());
}

UVPP_TEST(metrics, deltas_and_cumulative_snapshots_are_exact) {
  Registry registry;
  auto* counter = registry.AddCounter("custom.counter");
  auto* gauge = registry.AddGauge("custom.gauge");
  auto* hist = registry.AddHistogram("custom.hist", {10.0, 100.0});
  CHECK_TRUE(counter != nullptr && gauge != nullptr && hist != nullptr);
  if (counter == nullptr || gauge == nullptr || hist == nullptr) return;

  std::vector<ReportBatch> batches;
  ReporterOptions options;
  options.delta = true;
  options.callback = [&](const ReportBatch& batch) { batches.push_back(batch); };
  auto created = Reporter::Create(&registry, options);
  CHECK_TRUE(created);
  if (!created) return;
  auto reporter = std::move(*created);

  counter->Add(5);
  gauge->Set(2);
  hist->Observe(5.0);
  hist->Observe(500.0);
  CHECK_EQ(reporter->ReportNow(), 0);

  counter->Add(2);
  gauge->Set(9);
  hist->Observe(20.0);
  CHECK_EQ(reporter->ReportNow(), 0);

  CHECK_EQ(reporter->ReportNow(), 0);  // 无变化：差量为 0

  CHECK_EQ(batches.size(), std::size_t{3});
  if (batches.size() == 3) {
    const auto* c0 = FindSample(batches[0], "custom.counter");
    const auto* h0 = FindSample(batches[0], "custom.hist");
    const auto* g0 = FindSample(batches[0], "custom.gauge");
    CHECK_TRUE(c0 != nullptr && h0 != nullptr && g0 != nullptr);
    if (c0 != nullptr) CHECK_EQ(c0->counter_value, std::uint64_t{5});
    if (g0 != nullptr) CHECK_EQ(g0->gauge_value, std::int64_t{2});
    if (h0 != nullptr) {
      CHECK_EQ(h0->histogram_count, std::uint64_t{2});
      CHECK_TRUE(h0->histogram_sum > 504.9 && h0->histogram_sum < 505.1);
      if (h0->histogram_buckets.size() == 3) {
        CHECK_EQ(h0->histogram_buckets[0], std::uint64_t{1});
        CHECK_EQ(h0->histogram_buckets[1], std::uint64_t{0});
        CHECK_EQ(h0->histogram_buckets[2], std::uint64_t{1});
      }
    }

    const auto* c1 = FindSample(batches[1], "custom.counter");
    const auto* h1 = FindSample(batches[1], "custom.hist");
    const auto* g1 = FindSample(batches[1], "custom.gauge");
    CHECK_TRUE(c1 != nullptr && h1 != nullptr && g1 != nullptr);
    if (c1 != nullptr) CHECK_EQ(c1->counter_value, std::uint64_t{2});
    if (g1 != nullptr) CHECK_EQ(g1->gauge_value, std::int64_t{9});
    if (h1 != nullptr) {
      CHECK_EQ(h1->histogram_count, std::uint64_t{1});
      CHECK_TRUE(h1->histogram_sum > 19.9 && h1->histogram_sum < 20.1);
      if (h1->histogram_buckets.size() == 3) {
        CHECK_EQ(h1->histogram_buckets[0], std::uint64_t{0});
        CHECK_EQ(h1->histogram_buckets[1], std::uint64_t{1});
        CHECK_EQ(h1->histogram_buckets[2], std::uint64_t{0});
      }
    }

    const auto* c2 = FindSample(batches[2], "custom.counter");
    const auto* h2 = FindSample(batches[2], "custom.hist");
    const auto* g2 = FindSample(batches[2], "custom.gauge");
    CHECK_TRUE(c2 != nullptr && h2 != nullptr && g2 != nullptr);
    if (c2 != nullptr) CHECK_EQ(c2->counter_value, std::uint64_t{0});
    if (g2 != nullptr) CHECK_EQ(g2->gauge_value, std::int64_t{9});
    if (h2 != nullptr) {
      CHECK_EQ(h2->histogram_count, std::uint64_t{0});
      CHECK_TRUE(h2->histogram_sum > -0.001 && h2->histogram_sum < 0.001);
    }
  }

  // 累计模式：不扣减历史值。
  Registry cumulative_registry;
  auto* cc = cumulative_registry.AddCounter("custom.total");
  cc->Add(7);
  ReporterOptions cumulative_options;
  cumulative_options.delta = false;
  ReportBatch cumulative_batch;
  cumulative_options.callback = [&](const ReportBatch& batch) { cumulative_batch = batch; };
  auto created2 = Reporter::Create(&cumulative_registry, cumulative_options);
  CHECK_TRUE(created2);
  if (!created2) return;
  auto reporter2 = std::move(*created2);
  CHECK_EQ(reporter2->ReportNow(), 0);
  cc->Add(3);
  CHECK_EQ(reporter2->ReportNow(), 0);
  const auto* total = FindSample(cumulative_batch, "custom.total");
  CHECK_TRUE(total != nullptr);
  if (total != nullptr) {
    CHECK_EQ(total->counter_value, std::uint64_t{10});
    CHECK_FALSE(total->is_delta);
  }
}

UVPP_TEST(metrics, periodic_reporter_batches_and_stop_are_clean) {
  Registry registry;
  auto* counter = registry.AddCounter("custom.periodic");
  auto* hist = registry.AddHistogram("custom.periodic_hist", {1.0, 10.0});
  counter->Add(7);
  hist->Observe(0.5);
  hist->Observe(5.0);

  std::mutex mutex;
  std::uint64_t counter_sum = 0;
  std::uint64_t hist_count_sum = 0;
  std::atomic<int> batches{0};
  ReporterOptions options;
  options.interval = 20ms;
  options.delta = true;
  options.callback = [&](const ReportBatch& batch) {
    std::lock_guard<std::mutex> lock(mutex);
    ++batches;
    const auto* c = FindSample(batch, "custom.periodic");
    const auto* h = FindSample(batch, "custom.periodic_hist");
    if (c != nullptr) counter_sum += c->counter_value;
    if (h != nullptr) hist_count_sum += h->histogram_count;
  };
  auto created = Reporter::Create(&registry, options);
  CHECK_TRUE(created);
  if (!created) return;
  auto reporter = std::move(*created);
  CHECK_EQ(reporter->Start(), 0);
  CHECK_EQ(reporter->Start(), 0);  // 幂等
  CHECK_TRUE(reporter->running());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return batches.load() >= 2; }, 3s));
  counter->Add(3);
  hist->Observe(20.0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return batches.load() >= 4; }, 3s));
  reporter->Stop();
  CHECK_FALSE(reporter->running());
  const auto stats = reporter->stats();
  CHECK_TRUE(stats.reports >= 4);
  CHECK_TRUE(stats.emitted_samples > 0);
  {
    std::lock_guard<std::mutex> lock(mutex);
    CHECK_EQ(counter_sum, std::uint64_t{10});
    CHECK_EQ(hist_count_sum, std::uint64_t{3});
  }
  // 停止后不再产生新批次。
  const auto stopped_batches = batches.load();
  std::this_thread::sleep_for(70ms);
  CHECK_EQ(batches.load(), stopped_batches);
}

UVPP_TEST(metrics, sampling_policy_is_controlled_by_business) {
  Registry registry;
  auto* keep = registry.AddCounter("custom.keep");
  auto* drop = registry.AddCounter("custom.drop");
  auto* gauge = registry.AddGauge("custom.gauge");
  keep->Add(10);
  drop->Add(99);
  gauge->Set(42);

  std::vector<ReportBatch> batches;
  ReporterOptions options;
  options.sample = [](const MetricSample& sample) {
    // 业务自定义：只采名字含 keep 的计数器和值大于 100 的指标（“只采异常”示例）。
    if (sample.kind == Kind::kCounter && sample.name.find("keep") != std::string::npos) return true;
    return sample.kind == Kind::kGauge && sample.gauge_value > 100;
  };
  options.callback = [&](const ReportBatch& batch) { batches.push_back(batch); };
  auto created = Reporter::Create(&registry, options);
  CHECK_TRUE(created);
  if (!created) return;
  auto reporter = std::move(*created);
  CHECK_EQ(reporter->ReportNow(), 0);
  CHECK_EQ(batches.size(), std::size_t{1});
  if (!batches.empty()) {
    CHECK_TRUE(FindSample(batches[0], "custom.keep") != nullptr);
    CHECK_TRUE(FindSample(batches[0], "custom.drop") == nullptr);
    CHECK_TRUE(FindSample(batches[0], "custom.gauge") == nullptr);  // 42 不算异常
    CHECK_EQ(batches[0].samples.size(), std::size_t{1});
  }
  const auto stats = reporter->stats();
  CHECK_EQ(stats.emitted_samples, std::uint64_t{1});
  CHECK_TRUE(stats.filtered_samples > 0);

  // 内置辅助策略：None / Probability / MaxKeys。
  ReporterOptions none_options;
  none_options.sample = uvpp::metrics::sampling::None();
  ReportBatch none_batch;
  none_options.callback = [&](const ReportBatch& batch) { none_batch = batch; };
  auto none_reporter_result = Reporter::Create(&registry, none_options);
  CHECK_TRUE(none_reporter_result);
  if (none_reporter_result) {
    auto none_reporter = std::move(*none_reporter_result);
    CHECK_EQ(none_reporter->ReportNow(), 0);
    CHECK_TRUE(none_batch.samples.empty());
  }

  ReporterOptions max_options;
  max_options.sample = uvpp::metrics::sampling::MaxKeys(3);
  ReportBatch max_batch;
  max_options.callback = [&](const ReportBatch& batch) { max_batch = batch; };
  auto max_result = Reporter::Create(&registry, max_options);
  CHECK_TRUE(max_result);
  if (max_result) {
    auto max_reporter = std::move(*max_result);
    CHECK_EQ(max_reporter->ReportNow(), 0);
    CHECK_EQ(max_batch.samples.size(), std::size_t{3});
  }

  ReporterOptions prob_options;
  prob_options.sample = uvpp::metrics::sampling::Probability(1.0);
  ReportBatch prob_batch;
  prob_options.callback = [&](const ReportBatch& batch) { prob_batch = batch; };
  auto prob_result = Reporter::Create(&registry, prob_options);
  CHECK_TRUE(prob_result);
  if (prob_result) {
    auto prob_reporter = std::move(*prob_result);
    CHECK_EQ(prob_reporter->ReportNow(), 0);
    CHECK_EQ(prob_batch.samples.size(), registry.size());
  }
}

UVPP_TEST(metrics, concurrent_hot_path_operations_are_exact_and_lock_free) {
  Registry registry;
  auto* counter = registry.AddCounter("custom.concurrent_counter");
  auto* hist = registry.AddHistogram("custom.concurrent_hist", {1.0, 10.0, 100.0});
  constexpr int kThreads = 4;
  constexpr int kIterations = 50000;
  std::vector<std::thread> workers;
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      for (int i = 0; i < kIterations; ++i) {
        counter->Inc();
        hist->Observe((t == 0) ? 0.5 : (t == 1 ? 5.0 : (t == 2 ? 50.0 : 500.0)));
      }
    });
  }
  for (auto& worker : workers) worker.join();
  CHECK_EQ(counter->value(), std::uint64_t{kThreads * kIterations});
  CHECK_EQ(hist->count(), std::uint64_t{kThreads * kIterations});
  const auto buckets = hist->buckets();
  CHECK_EQ(buckets.size(), std::size_t{4});
  if (buckets.size() == 4) {
    CHECK_EQ(buckets[0], std::uint64_t{kIterations});
    CHECK_EQ(buckets[1], std::uint64_t{kIterations});
    CHECK_EQ(buckets[2], std::uint64_t{kIterations});
    CHECK_EQ(buckets[3], std::uint64_t{kIterations});
  }
  const double expected_sum = static_cast<double>(kIterations) * (0.5 + 5.0 + 50.0 + 500.0);
  CHECK_TRUE(hist->sum() > expected_sum - 1.0 && hist->sum() < expected_sum + 1.0);
}

UVPP_TEST(metrics, bridge_sink_maps_core_events_and_counts_unmapped) {
  Registry registry;
  uvpp::metrics::BridgeSink bridge(&registry);
  const auto& core = registry.core();

  uvpp::metrics::EmitCounter(&bridge, "transport.dial.attempts", 2.0, "kind=tcp", "count");
  uvpp::metrics::EmitCounter(&bridge, "transport.dial.success", 1.0, "kind=tcp", "count");
  uvpp::metrics::EmitCounter(&bridge, "transport.dial.failures", 1.0, "kind=kcp", "count");
  uvpp::metrics::EmitCounter(&bridge, "transport.dial.timeouts", 1.0);
  uvpp::metrics::EmitCounter(&bridge, "transport.bytes_written", 128.0, "kind=tcp", "bytes");
  uvpp::metrics::EmitCounter(&bridge, "transport.bytes_read", 64.0, "kind=tcp", "bytes");
  uvpp::metrics::EmitCounter(&bridge, "cache.hits", 9.0);
  uvpp::metrics::EmitCounter(&bridge, "cache.misses", 3.0);
  uvpp::metrics::EmitCounter(&bridge, "cache.evictions", 2.0);
  uvpp::metrics::EmitCounter(&bridge, "holepunch.stun.requests", 7.0);
  uvpp::metrics::EmitCounter(&bridge, "holepunch.pairs.succeeded", 4.0);
  uvpp::metrics::EmitCounter(&bridge, "holepunch.pairs.failed", 2.0);
  uvpp::metrics::EmitCounter(&bridge, "holepunch.relay.fallbacks", 1.0);
  uvpp::metrics::EmitGauge(&bridge, "transport.queue_depth", 5.0);
  uvpp::metrics::EmitGauge(&bridge, "cache.resident_bytes", 4096.0);
  uvpp::metrics::EmitHistogram(&bridge, "transport.rtt_ms", 12.0);
  uvpp::metrics::EmitHistogram(&bridge, "transport.jitter_ms", 3.0);
  uvpp::metrics::EmitHistogram(&bridge, "holepunch.check_ms", 25.0);
  uvpp::metrics::EmitEvent(&bridge, "transport.closed", "kind=tcp", "local close");
  // 再关一次也不能把活跃连接减成负数。
  uvpp::metrics::EmitEvent(&bridge, "transport.closed", "kind=tcp", "duplicate");
  uvpp::metrics::EmitCounter(&bridge, "unknown.metric", 1.0);
  uvpp::metrics::EmitEvent(&bridge, "unknown.event");

  CHECK_EQ(core.connections_attempts->value(), std::uint64_t{2});
  CHECK_EQ(core.connections_created->value(), std::uint64_t{1});
  CHECK_EQ(core.connections_failed->value(), std::uint64_t{1});
  CHECK_EQ(core.connections_timeout->value(), std::uint64_t{1});
  CHECK_EQ(core.connections_closed->value(), std::uint64_t{2});
  CHECK_EQ(core.connections_active->value(), std::int64_t{0});
  CHECK_EQ(core.transport_tx_bytes->value(), std::uint64_t{128});
  CHECK_EQ(core.transport_rx_bytes->value(), std::uint64_t{64});
  CHECK_EQ(core.cache_hits->value(), std::uint64_t{9});
  CHECK_EQ(core.cache_misses->value(), std::uint64_t{3});
  CHECK_EQ(core.cache_evictions->value(), std::uint64_t{2});
  CHECK_EQ(core.cache_resident_bytes->value(), std::int64_t{4096});
  CHECK_EQ(core.hole_punch_stun_requests->value(), std::uint64_t{7});
  CHECK_EQ(core.hole_punch_pairs_succeeded->value(), std::uint64_t{4});
  CHECK_EQ(core.hole_punch_pairs_failed->value(), std::uint64_t{2});
  CHECK_EQ(core.hole_punch_relay_fallbacks->value(), std::uint64_t{1});
  CHECK_EQ(core.transport_queue_depth->value(), std::int64_t{5});
  CHECK_EQ(core.transport_rtt_ms->count(), std::uint64_t{1});
  CHECK_EQ(core.transport_jitter_ms->count(), std::uint64_t{1});
  CHECK_EQ(core.hole_punch_check_ms->count(), std::uint64_t{1});
  const auto stats = bridge.stats();
  CHECK_EQ(stats.mapped, std::uint64_t{20});
  CHECK_EQ(stats.unmapped, std::uint64_t{2});

  uvpp::metrics::BridgeSink detached(nullptr);
  uvpp::metrics::EmitCounter(&detached, "transport.bytes_written", 1.0);
  CHECK_EQ(detached.stats().unmapped, std::uint64_t{1});
}

#endif  // UVPP_HAS_METRICS
