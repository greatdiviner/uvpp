// 测试专用 chaos 故障注入工具的确定性用例（v3.60，仅测试二进制）。
//
// SPDX-License-Identifier: MIT

#include <string>

#include <uvpp/uvpp.h>

#include "chaos.h"
#include "test_framework.h"

UVPP_TEST(chaos, deterministic_faults_are_reproducible_and_bounded) {
  chaos::Plan plan;
  plan.drop_rate = 0.25;
  plan.duplicate_rate = 0.20;
  plan.corrupt_rate = 0.10;
  plan.delay_rate = 0.30;
  plan.delay = std::chrono::milliseconds(5);
  plan.seed = 4242;
  chaos::Outcome first;
  chaos::Injector injector(plan);
  for (int i = 0; i < 200; ++i) {
    const std::string payload = "packet-" + std::to_string(i);
    auto deliveries = injector.Apply(payload, &first);
    for (const auto& d : deliveries) {
      if (d.corrupted && d.payload == payload) {
        CHECK_TRUE(false);
      }
    }
  }
  CHECK_EQ(first.offered, std::size_t{200});
  CHECK_EQ(first.delivered, first.offered - first.dropped + first.duplicated);
  CHECK_TRUE(first.dropped > 0);
  CHECK_TRUE(first.duplicated > 0);
  CHECK_TRUE(first.corrupted > 0);
  CHECK_TRUE(first.delayed > 0);
  CHECK_EQ(first.total_delay_ms, first.delayed * 5);

  // 同一 seed 重放得到逐项一致的结果。
  chaos::Outcome second;
  chaos::Injector replay(plan);
  for (int i = 0; i < 200; ++i) {
    (void)replay.Apply("packet-" + std::to_string(i), &second);
  }
  CHECK_EQ(second.delivered, first.delivered);
  CHECK_EQ(second.dropped, first.dropped);
  CHECK_EQ(second.duplicated, first.duplicated);
  CHECK_EQ(second.corrupted, first.corrupted);
  CHECK_EQ(second.delayed, first.delayed);

  // 零故障配置必须 100% 原样交付。
  chaos::Plan clean;
  chaos::Outcome clean_out;
  chaos::Injector clean_injector(clean);
  auto delivered = clean_injector.Apply("hello", &clean_out);
  CHECK_EQ(delivered.size(), std::size_t{1});
  CHECK_EQ(delivered[0].payload, std::string("hello"));
  CHECK_EQ(clean_out.dropped, std::size_t{0});
  CHECK_EQ(clean_out.corrupted, std::size_t{0});
}
