// uvpp::metrics 轻量指标聚合与定时批量上报演示（v3.62）。
//
// SPDX-License-Identifier: MIT

#include <iostream>
#include <vector>

#include <uvpp/observability/metrics.h>
#include <uvpp/uvpp.h>

int main() {
  uvpp::metrics::Registry registry;
  auto& core = registry.core();
  core.connections_created->Add(2);
  core.connections_active->Set(1);
  core.transport_tx_bytes->Add(4096);
  core.transport_rtt_ms->Observe(18.0);
  core.cache_hits->Add(9);
  core.hole_punch_pairs_succeeded->Inc();
  auto* custom = registry.AddCounter("demo.requests");
  custom->Add(3);

  std::vector<uvpp::metrics::MetricSample> captured;
  uvpp::metrics::ReporterOptions options;
  options.delta = true;
  options.sample = uvpp::metrics::sampling::All();
  options.callback = [&](const uvpp::metrics::ReportBatch& batch) {
    captured = batch.samples;
    std::cout << "batch=" << batch.sequence << " samples=" << batch.samples.size() << "\n";
  };
  auto created = uvpp::metrics::Reporter::Create(&registry, options);
  if (!created) {
    std::cerr << "reporter create failed\n";
    return 1;
  }
  auto reporter = std::move(*created);
  reporter->ReportNow();
  for (const auto& sample : captured) {
    if (sample.kind == uvpp::metrics::Kind::kCounter) {
      std::cout << "  counter " << sample.name << "=" << sample.counter_value << "\n";
    } else if (sample.kind == uvpp::metrics::Kind::kGauge) {
      std::cout << "  gauge   " << sample.name << "=" << sample.gauge_value << "\n";
    } else {
      std::cout << "  hist    " << sample.name << " count=" << sample.histogram_count
                << " sum=" << sample.histogram_sum << "\n";
    }
  }
  return captured.size() == registry.size() ? 0 : 1;
}
