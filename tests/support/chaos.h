// 测试专用故障注入工具（仅编进测试二进制，不进入 uvpp 库）。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <random>
#include <thread>
#include <string>
#include <string_view>
#include <vector>

namespace chaos {

enum class Fault : std::uint8_t { kPass, kDrop, kDuplicate, kCorrupt, kDelay };

struct Plan {
  double drop_rate = 0.0;
  double duplicate_rate = 0.0;
  double corrupt_rate = 0.0;
  double delay_rate = 0.0;
  std::chrono::milliseconds delay{0};
  std::uint64_t seed = 1;
};

struct Outcome {
  std::size_t offered = 0;
  std::size_t delivered = 0;
  std::size_t dropped = 0;
  std::size_t duplicated = 0;
  std::size_t corrupted = 0;
  std::size_t delayed = 0;
  std::uint64_t total_delay_ms = 0;
};

/// 确定性伪随机故障注入器：给定 seed 与 plan，对每条报文产出 0..N 份交付物。
class Injector {
 public:
  explicit Injector(Plan plan) : plan_(plan), rng_(plan.seed) {}

  struct Delivery {
    std::string payload;
    bool corrupted = false;
    std::chrono::milliseconds delay{0};
  };

  /// 施加故障，返回应交付的报文（dropped 时为空；duplicated 时 2 份）。
  std::vector<Delivery> Apply(std::string_view payload, Outcome* outcome) {
    ++outcome->offered;
    std::vector<Delivery> out;
    const double drop = Unit();
    if (drop < plan_.drop_rate) {
      ++outcome->dropped;
      return out;
    }
    auto make = [&]() {
      Delivery d;
      d.payload.assign(payload);
      if (Unit() < plan_.corrupt_rate) {
        if (!d.payload.empty()) {
          const std::uint8_t mask = static_cast<std::uint8_t>(0x5A ^ (rng_() & 0xFF));
          d.payload[d.payload.size() / 2] = static_cast<char>(d.payload[d.payload.size() / 2] ^ mask);
        }
        d.corrupted = true;
        ++outcome->corrupted;
      }
      if (Unit() < plan_.delay_rate) {
        d.delay = plan_.delay;
        ++outcome->delayed;
        outcome->total_delay_ms += static_cast<std::uint64_t>(plan_.delay.count());
      }
      return d;
    };
    out.push_back(make());
    if (Unit() < plan_.duplicate_rate && payload.size() >= 2) {
      out.push_back(make());
      ++outcome->duplicated;
    }
    outcome->delivered += out.size();
    return out;
  }

 private:
  double Unit() {
    return static_cast<double>(rng_() >> 11) / static_cast<double>(1ULL << 53);
  }

  Plan plan_;
  std::mt19937_64 rng_;
};

/// 在测试线程模拟一段延迟（chaos 的 delay 故障落地）。
inline void ApplyDelay(std::chrono::milliseconds delay) {
  if (delay.count() > 0) std::this_thread::sleep_for(delay);
}

}  // namespace chaos
