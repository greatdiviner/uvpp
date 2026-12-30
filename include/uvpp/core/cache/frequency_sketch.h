// uvpp - cache: detail::FrequencySketch (count-min sketch).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace uvpp {
namespace cache {

namespace detail {

/// 4 行 × 1 字节计数器的 count-min sketch（饱和在 15，语义上就是 4 bit）。
///
/// 为什么不是"每个 key 一份计数器"（那正是 `Lfu` 的做法）：LFU 在扫描型负载上会
/// 给每个只出现一次的 key 分配一份状态，容量之外的 key 也在吃内存；而 W-TinyLFU 只需要
/// **估计**"这个 key 过去有多热"，一个固定大小的草图就够了——它的内存是 `O(4 × 2^k)`，
/// 与 key 的数量无关。
///
/// 用 1 字节而不是真的位打包：省下的是 4 倍内存，付出的是每次读写一次掩码。
/// 草图很小（容量 1024 时 4 KB），不值得为它写位运算。
class FrequencySketch {
 public:
  void Resize(std::size_t capacity) {
    // 宽度下限 64：容量很小时（单测里常见 8、16）草图太小会让所有 key 的估计值
    // 一起饱和，"频率准入"退化成随机准入。4×64 = 256 字节，没有省的必要。
    std::size_t width = 64;
    while (width < capacity && width < (std::size_t{1} << 16)) {
      width <<= 1;
    }
    width_ = width;
    counters_.assign(4 * width_, 0);
    total_ = 0;
    sample_size_ = capacity == 0 ? 0 : 10 * capacity;
  }

  void Increment(std::uint64_t hash) noexcept {
    if (counters_.empty()) {
      return;
    }
    const std::uint64_t mixed = Mix(hash);
    for (int row = 0; row < 4; ++row) {
      const std::size_t index = Index(mixed, row);
      if (counters_[index] < kMaxCount) {
        ++counters_[index];
      }
    }
    if (sample_size_ != 0 && ++total_ >= sample_size_) {
      Age();
    }
  }

  std::uint8_t Estimate(std::uint64_t hash) const noexcept {
    if (counters_.empty()) {
      return 0;
    }
    const std::uint64_t mixed = Mix(hash);
    std::uint8_t minimum = kMaxCount;
    for (int row = 0; row < 4; ++row) {
      const std::uint8_t value = counters_[Index(mixed, row)];
      if (value < minimum) {
        minimum = value;
      }
    }
    return minimum;
  }

  std::size_t width() const noexcept { return width_; }

  static std::uint64_t Mix(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
  }

 private:
  static constexpr std::uint8_t kMaxCount = 15;

  std::size_t Index(std::uint64_t mixed, int row) const noexcept {
    const std::size_t mask = width_ - 1;
    return static_cast<std::size_t>(row) * width_ +
           static_cast<std::size_t>((mixed >> (row * 16)) & mask);
  }

  /// 半衰：每个 key 的历史频率整体除以二。没有它，草图会被"很久以前热过"的 key
  /// 永久占据——缓存的价值是"现在的热度"，不是"历史热度"。
  void Age() noexcept {
    for (auto& counter : counters_) {
      counter = static_cast<std::uint8_t>(counter >> 1);
    }
    total_ >>= 1;
  }

  std::vector<std::uint8_t> counters_;
  std::size_t width_ = 0;
  std::uint64_t total_ = 0;
  std::uint64_t sample_size_ = 0;
};

}  // namespace detail

}  // namespace cache
}  // namespace uvpp
