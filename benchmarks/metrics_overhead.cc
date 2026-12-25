// uvpp::metrics 热路径微基准：Counter::Inc / Histogram::Observe 每次调用耗时。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <iostream>

#include <uvpp/observability/metrics.h>

int main() {
  uvpp::metrics::Registry registry;
  auto* counter = registry.AddCounter("bench.counter");
  auto* histogram = registry.AddHistogram("bench.histogram_ms", {1.0, 5.0, 10.0, 50.0, 100.0, 500.0});
  if (counter == nullptr || histogram == nullptr) return 1;

  constexpr std::uint64_t kIterations = 2000000;
  const auto begin = std::chrono::steady_clock::now();
  for (std::uint64_t i = 0; i < kIterations; ++i) counter->Inc();
  const auto mid = std::chrono::steady_clock::now();
  for (std::uint64_t i = 0; i < kIterations; ++i) histogram->Observe(static_cast<double>(i % 1000) / 10.0);
  const auto end = std::chrono::steady_clock::now();

  const double counter_ns =
      std::chrono::duration<double, std::nano>(mid - begin).count() / static_cast<double>(kIterations);
  const double histogram_ns =
      std::chrono::duration<double, std::nano>(end - mid).count() / static_cast<double>(kIterations);
  std::cout << "counter_inc_ns=" << counter_ns << " histogram_observe_ns=" << histogram_ns
            << " counter=" << counter->value() << " hist_count=" << histogram->count() << "\n";
  return 0;
}
