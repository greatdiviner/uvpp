// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

/// @file cache_trace.cc
/// @brief 缓存策略的**命中率**对比（离线合成 trace，不进测试套件）。
///
/// 这个程序回答一个具体问题：`cache.h` 里六个策略在真实访问模式下谁更强，
/// 以及"默认用哪个"。它不测吞吐——吞吐由哈希表和链表决定，六个策略差不到
/// 一个数量级，而命中率能差 20 个点，那才是选型的依据。
///
/// 四类 trace（全部确定性生成，同样的输入永远得到同样的输出）：
///
/// | trace | 形状 | 现实对应 |
/// | --- | --- | --- |
/// | `zipf` | 幂律分布，热点长期稳定 | 资源目录、静态分片表、DNS |
/// | `zipf+scan` | 幂律 + 每 4096 次一次全量顺序扫描 | 夜间备份、巡检、审计（最常见的事故源） |
/// | `shift` | 幂律，但热点集合分三段整体漂移 | 灰度切换、热门资源换季、peer 画像偏移 |
/// | `uniform` | 均匀随机，全部 key 等概率 | 全部冷数据、无热点可言（缓存本身没用） |
///
/// 用法：
///   ./uvpp_bench_cache_trace            # 默认：capacity 1024 / 400k 次访问
///   ./uvpp_bench_cache_trace 4096 800000
///
/// 命中率 = hits / (hits + misses)；`Find` 未命中才 `Put`，与真实用法一致
/// （先查、未命中再回源并写入）。

#include <uvpp/core/cache.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using Trace = std::vector<std::uint64_t>;

/// splitmix64：短、确定性、分布够好（不用 `<random>` 的引擎，避免实现差异
/// 让"同一份 trace"在不同标准库上跑出不同的命中率）。
class Rng {
 public:
  explicit Rng(std::uint64_t seed) : state_(seed) {}

  std::uint64_t Next() {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }

  /// [0, bound)，用乘法取模消除取模偏差。
  std::uint64_t Bounded(std::uint64_t bound) {
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(Next()) * bound) >> 64);
  }

  double Unit() { return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0); }

 private:
  std::uint64_t state_;
};

/// Zipf(s) 采样：逆变换用"预计算前缀和 + 二分"，比每次调和级数求和快得多。
class Zipf {
 public:
  Zipf(std::uint64_t n, double s) : cdf_(n, 0.0) {
    double sum = 0.0;
    for (std::uint64_t i = 0; i < n; ++i) {
      sum += 1.0 / std::pow(static_cast<double>(i) + 1.0, s);
      cdf_[i] = sum;
    }
    for (double& value : cdf_) {
      value /= sum;
    }
  }

  std::uint64_t Sample(Rng& rng) const {
    const double u = rng.Unit();
    std::size_t lo = 0;
    std::size_t hi = cdf_.size();
    while (lo + 1 < hi) {
      const std::size_t mid = lo + (hi - lo) / 2;
      if (cdf_[mid] < u) {
        lo = mid;
      } else {
        hi = mid;
      }
    }
    return lo;
  }

 private:
  std::vector<double> cdf_;
};

/// 幂律：热点稳定。
Trace MakeZipf(std::uint64_t keys, std::size_t length, double s, std::uint64_t seed) {
  Rng rng(seed);
  Zipf zipf(keys, s);
  Trace trace;
  trace.reserve(length);
  for (std::size_t i = 0; i < length; ++i) {
    trace.push_back(zipf.Sample(rng));
  }
  return trace;
}

/// 幂律 + 周期性全量扫描：每 `period` 次访问插一段把所有 key 顺序走一遍。
/// 这是 SLRU / W-TinyLFU 存在的理由：纯 LRU 会被这一段冲干净。
Trace MakeZipfWithScan(std::uint64_t keys, std::size_t length, double s, std::size_t period,
                       std::uint64_t seed) {
  Rng rng(seed);
  Zipf zipf(keys, s);
  Trace trace;
  trace.reserve(length + length / period * keys);
  for (std::size_t i = 0; i < length; ++i) {
    if (i != 0 && i % period == 0) {
      for (std::uint64_t k = 0; k < keys; ++k) {
        trace.push_back(k);  // 顺序全量扫描
      }
    }
    trace.push_back(zipf.Sample(rng));
  }
  return trace;
}

/// 热点漂移：三段，每段热点集合换成下一段（旧热点完全不再出现）。
Trace MakeShift(std::uint64_t keys, std::size_t length, double s, std::uint64_t seed) {
  Rng rng(seed);
  Zipf zipf(keys, s);
  Trace trace;
  trace.reserve(length);
  const std::size_t segment = length / 3;
  for (std::size_t i = 0; i < length; ++i) {
    const std::uint64_t phase = static_cast<std::uint64_t>(i / segment);
    const std::uint64_t hot = zipf.Sample(rng) % (keys / 8 + 1);  // 每段只有 1/8 的 key 是热的
    trace.push_back((hot + phase * (keys / 8 + 1)) % keys);
  }
  return trace;
}

/// 均匀随机：没有热点，任何"按历史预测未来"的策略都不占便宜。
Trace MakeUniform(std::uint64_t keys, std::size_t length, std::uint64_t seed) {
  Rng rng(seed);
  Trace trace;
  trace.reserve(length);
  for (std::size_t i = 0; i < length; ++i) {
    trace.push_back(rng.Bounded(keys));
  }
  return trace;
}

template <class Cache>
double HitRate(const Trace& trace, std::size_t capacity) {
  uvpp::cache::Options options;
  options.capacity = capacity;
  Cache cache(options);
  for (const std::uint64_t key : trace) {
    if (cache.Find(key) == nullptr) {
      cache.Put(key, std::uint32_t{1});
    }
  }
  const double hits = static_cast<double>(cache.stats().hits);
  const double misses = static_cast<double>(cache.stats().misses);
  return hits + misses == 0.0 ? 0.0 : hits / (hits + misses);
}

struct Row {
  const char* name;
  double value;
};

void PrintRow(const char* trace_name, std::size_t length, std::size_t capacity,
              const std::vector<Row>& rows) {
  std::printf("%-11s len=%-7zu cap=%-5zu", trace_name, length, capacity);
  for (const Row& row : rows) {
    std::printf("  %s=%.2f%%", row.name, row.value * 100.0);
  }
  std::printf("\n");
}

void RunTrace(const char* name, const Trace& trace, std::size_t capacity) {
  const std::vector<Row> rows = {
      {"lru", HitRate<uvpp::cache::Lru<std::uint64_t, std::uint32_t>>(trace, capacity)},
      {"fifo", HitRate<uvpp::cache::Fifo<std::uint64_t, std::uint32_t>>(trace, capacity)},
      {"lfu", HitRate<uvpp::cache::Lfu<std::uint64_t, std::uint32_t>>(trace, capacity)},
      {"slru", HitRate<uvpp::cache::Slru<std::uint64_t, std::uint32_t>>(trace, capacity)},
      {"wtlfu", HitRate<uvpp::cache::WTinyLfu<std::uint64_t, std::uint32_t>>(trace, capacity)},
      {"arc", HitRate<uvpp::cache::Arc<std::uint64_t, std::uint32_t>>(trace, capacity)},
  };
  PrintRow(name, trace.size(), capacity, rows);
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t capacity = 1024;
  std::size_t length = 400'000;
  if (argc > 1) {
    capacity = static_cast<std::size_t>(std::strtoull(argv[1], nullptr, 10));
  }
  if (argc > 2) {
    length = static_cast<std::size_t>(std::strtoull(argv[2], nullptr, 10));
  }
  const std::uint64_t keys = 20'000;

  std::printf("cache trace benchmark  capacity=%zu  ops=%zu  keys=%llu\n", capacity, length,
              static_cast<unsigned long long>(keys));
  std::printf("hit rate = hits / (hits + misses), Find-miss-then-Put\n\n");

  RunTrace("zipf", MakeZipf(keys, length, 0.9, 0x51ed270b), capacity);
  RunTrace("zipf+scan", MakeZipfWithScan(keys, length / 4, 0.9, 4096, 0x2b1c9f3d), capacity);
  RunTrace("shift", MakeShift(keys, length, 0.9, 0x77aa33cc), capacity);
  RunTrace("uniform", MakeUniform(keys, length, 0x1234abcd), capacity);
  return 0;
}
