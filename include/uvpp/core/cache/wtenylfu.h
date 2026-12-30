// uvpp - cache: WTinyLfu (window + SLRU + frequency admission).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/cache/common.h>
#include <uvpp/core/cache/frequency_sketch.h>

#include <cstddef>
#include <functional>
#include <list>
#include <unordered_map>
#include <utility>

namespace uvpp {
namespace cache {

/// W-TinyLFU：新条目进 window（1%），出 window 时与主段（99%，内部仍是 SLRU）
/// 的受害者比频率，**赢的留下**。
///
/// 它想同时拿到三件事，而这在 LRU/LFU/SLRU 任一单独策略上都做不到：
///
/// | 负载 | 纯 LRU | 纯 LFU | SLRU | W-TinyLFU |
/// | --- | --- | --- | --- | --- |
/// | 稳定热点（Zipf） | 好 | 最好 | 好 | 最好（频率准入 + 窗口兜底） |
/// | 周期性全量扫描 | 崩（热点被冲掉） | 好 | 抗 | 抗（扫描条目的频率是 1，进不了主段） |
/// | 突然换热点 | 好（立刻适应） | 崩（旧热点霸占） | 好 | 好（window 立刻接住新 key，草图半衰） |
///
/// 代价是复杂度：三段链表 + 一个草图 + 一个准入判断。所以它**不是默认策略**——
/// 默认仍然是 `Slru`（简单、扫描抗性够用）。什么时候值得换：扫描与热点同时存在、
/// 且命中率是核心指标（PCDN 的分片索引、资源目录）。换之前先看
/// `benchmarks/cache_trace.cc` 在同一份 trace 上的对比数字（`docs/DESIGN.md` §17.47
/// 记录了实测结果）。
///
/// 准入的比较是**严格大于**，相等一律拒绝。这不等于"新 key 进不来"：被拒的 key
/// 会离开缓存，应用下次访问时重新 `Put`（草图再加一次），频率涨到超过受害者时
/// 自然通过——一刀切的"相等就放行"反而会让扫描流稳定地挤进主段（扫描 key 与受害者的
/// 频率都是 1，放行等于按 1/4 的概率污染主段）。
template <class Key, class Value, class Hash = std::hash<Key>, class Eq = std::equal_to<Key>>
class WTinyLfu {
 public:
  /// segment：0 = window，1 = probation，2 = protected。
  struct Node {
    Key key;
    Value value;
    std::uint64_t deadline = 0;
    std::uint8_t segment = 0;
  };

  explicit WTinyLfu(Options options = {}) : options_(std::move(options)) {
    if (!(options_.protected_share > 0.0)) {
      options_.protected_share = 0.8;
    } else if (options_.protected_share >= 1.0) {
      options_.protected_share = 0.999;
    }
    if (!(options_.window_share > 0.0)) {
      options_.window_share = 0.01;
    } else if (options_.window_share >= 0.5) {
      options_.window_share = 0.499;
    }
    sketch_.Resize(options_.capacity);
  }

  WTinyLfu(const WTinyLfu&) = delete;
  WTinyLfu& operator=(const WTinyLfu&) = delete;
  WTinyLfu(WTinyLfu&&) = default;
  WTinyLfu& operator=(WTinyLfu&&) = default;

  const Options& options() const noexcept { return options_; }
  const Stats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = Stats{}; }

  std::size_t size() const noexcept { return index_.size(); }
  bool empty() const noexcept { return index_.empty(); }
  bool full() const noexcept {
    return options_.capacity != 0 && index_.size() >= options_.capacity;
  }

  /// 诊断用：三段各自的条目数。window 长期顶满说明 `window_share` 偏小；
  /// protected 长期顶满说明 `protected_share` 偏小。
  std::size_t window_size() const noexcept { return window_.size(); }
  std::size_t probation_size() const noexcept { return probation_.size(); }
  std::size_t protected_size() const noexcept { return protected_.size(); }
  std::size_t sketch_width() const noexcept { return sketch_.width(); }

  bool Put(const Key& key, Value value, std::uint64_t now_nanos = 0) {
    return PutWithTtl(key, std::move(value), 0, now_nanos);
  }

  bool PutWithTtl(const Key& key, Value value, std::uint64_t ttl_nanos,
                  std::uint64_t now_nanos = 0) {
    const std::uint64_t deadline =
        detail::Deadline(now_nanos, detail::EffectiveTtl(options_, ttl_nanos));

    // 频率只由**命中**累积，写入不算。这条规则是 W-TinyLFU 与"单次扫描"之间的
    // 全部区别：扫描流每个 key 只写一次、命中零次，频率恒为 0，永远赢不了任何
    // 常驻受害者；而真正变热的 key 会被反复 `Find` 命中，频率 1、2、3… 涨起来，
    // 到超过受害者时自然被准入。若写入也计数，扫描 key 一进来就是 1，和受害者
    // 同分，准入就只能靠掷硬币，扫描流会稳定地污染主段（这正是 v3.39 首版
    // 被 `wtinylfu_resists_a_full_scan` 抓到的缺陷）。
    if (auto it = index_.find(key); it != index_.end()) {
      Node& node = *it->second;
      node.value = std::move(value);
      node.deadline = deadline;
      // 覆盖不改段位：一次写入不该被当成一次"证明"（否则 `Put` 循环就能把冷 key 顶进
      // protected）。
      std::list<Node>& list = ListOf(node.segment);
      list.splice(list.begin(), list, it->second);
      ++stats_.updates;
      return false;
    }

    window_.push_front(Node{key, std::move(value), deadline, 0});
    index_.emplace(key, window_.begin());
    ++stats_.inserts;
    OverflowWindow();
    EvictOverflow();
    return true;
  }

  Value* Find(const Key& key, std::uint64_t now_nanos = 0) {
    // 频率由**访问**累积：命中也算，未命中也算。未命中也必须算——一条被淘汰出去
    // 的热点，下次访问一定先是未命中（回源后再 `Put` 回来）；若未命中不喂频率，
    // 它的历史就被冻结在"被淘汰那一刻"，之后永远竞争不过受害者，等于被永久驱逐。
    // 实测：zipf trace 上漏掉这一句，命中率从 56% 掉到 51%。
    sketch_.Increment(Hash{}(key));
    auto it = index_.find(key);
    if (it == index_.end()) {
      ++stats_.misses;
      return nullptr;
    }
    if (detail::Expired(it->second->deadline, now_nanos)) {
      EraseIterator(it, /*expired=*/true);
      ++stats_.misses;
      return nullptr;
    }
    ++stats_.hits;
    Touch(it->second);
    return &it->second->value;
  }

  std::optional<Value> Get(const Key& key, std::uint64_t now_nanos = 0) {
    sketch_.Increment(Hash{}(key));  // 同 `Find`：未命中同样计入频率
    auto it = index_.find(key);
    if (it == index_.end()) {
      ++stats_.misses;
      return std::nullopt;
    }
    if (detail::Expired(it->second->deadline, now_nanos)) {
      EraseIterator(it, /*expired=*/true);
      ++stats_.misses;
      return std::nullopt;
    }
    ++stats_.hits;
    Touch(it->second);
    return it->second->value;
  }

  /// 只读查看：不改顺序、不计命中、**也不喂草图**（"看一眼"不该改变将来谁被淘汰）。
  const Value* Peek(const Key& key, std::uint64_t now_nanos = 0) const {
    auto it = index_.find(key);
    if (it == index_.end() || detail::Expired(it->second->deadline, now_nanos)) {
      return nullptr;
    }
    return &it->second->value;
  }

  bool Erase(const Key& key) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return false;
    }
    EraseIterator(it, /*expired=*/false);
    return true;
  }

  void Clear() noexcept {
    window_.clear();
    probation_.clear();
    protected_.clear();
    index_.clear();
    sketch_.Resize(options_.capacity);  // 清缓存等于清历史：留着草图只会让新 key 进不来
  }

  std::size_t SweepExpired(std::uint64_t now_nanos, std::size_t max_scan = 64) {
    std::size_t scanned = 0;
    std::size_t removed = 0;
    auto scan = [&](std::list<Node>& list) {
      for (auto it = list.begin(); it != list.end() && (max_scan == 0 || scanned < max_scan);) {
        auto next = std::next(it);
        ++scanned;
        if (detail::Expired(it->deadline, now_nanos)) {
          index_.erase(it->key);
          list.erase(it);
          ++stats_.expirations;
          ++removed;
        }
        it = next;
      }
    };
    scan(window_);
    if (max_scan == 0 || scanned < max_scan) {
      scan(probation_);
    }
    if (max_scan == 0 || scanned < max_scan) {
      scan(protected_);
    }
    return removed;
  }

 private:
  struct Entry {
    typename std::list<Node>::iterator node;
  };

  std::list<Node>& ListOf(std::uint8_t segment) noexcept {
    if (segment == 0) {
      return window_;
    }
    return segment == 1 ? probation_ : protected_;
  }

  std::size_t WindowCap() const noexcept {
    if (options_.capacity == 0) {
      return static_cast<std::size_t>(-1);
    }
    const double target = static_cast<double>(options_.capacity) * options_.window_share;
    std::size_t value = static_cast<std::size_t>(target);
    return value == 0 ? 1 : value;
  }

  std::size_t ProtectedCap() const noexcept {
    if (options_.capacity == 0) {
      return static_cast<std::size_t>(-1);
    }
    const std::size_t main = options_.capacity - WindowCap();
    const double target = static_cast<double>(main) * options_.protected_share;
    std::size_t value = static_cast<std::size_t>(target);
    return value == 0 ? 1 : value;
  }

  void Touch(typename std::list<Node>::iterator node) {
    if (node->segment == 2) {
      protected_.splice(protected_.begin(), protected_, node);
      return;
    }
    if (node->segment == 0) {
      window_.splice(window_.begin(), window_, node);
      return;
    }
    // probation 里被再次访问：升进 protected
    node->segment = 2;
    protected_.splice(protected_.begin(), probation_, node);
    ++stats_.promotions;
    Rebalance();
  }

  void Rebalance() {
    const std::size_t cap = ProtectedCap();
    while (protected_.size() > cap) {
      auto victim = std::prev(protected_.end());
      victim->segment = 1;
      probation_.splice(probation_.begin(), protected_, victim);
      ++stats_.demotions;
    }
  }

  /// window 超配额：队尾成为**候选**，交给准入判断（它可能进主段，也可能被丢）。
  void OverflowWindow() {
    const std::size_t cap = WindowCap();
    while (window_.size() > cap && !window_.empty()) {
      auto candidate = std::prev(window_.end());
      Node node = std::move(*candidate);
      window_.erase(candidate);
      // 注意：先摘掉索引，`Admit` 会根据结果决定是否重新插入。
      index_.erase(node.key);
      Admit(std::move(node));
    }
  }

  /// 准入：候选 vs 主段受害者（probation 队尾，空了才看 protected 队尾）。
  void Admit(Node candidate) {
    const std::size_t main_cap =
        options_.capacity == 0 ? static_cast<std::size_t>(-1)
                               : options_.capacity - WindowCap();
    const std::size_t main_size = probation_.size() + protected_.size();
    if (main_size < main_cap) {
      candidate.segment = 1;
      probation_.push_front(std::move(candidate));
      index_.emplace(probation_.front().key, probation_.begin());
      ++stats_.admissions;
      return;
    }

    std::list<Node>& victim_list = !probation_.empty() ? probation_ : protected_;
    if (victim_list.empty()) {
      // 理论上不可达（capacity > 0 时主段必然非空），保底：收下候选。
      candidate.segment = 1;
      probation_.push_front(std::move(candidate));
      index_.emplace(probation_.front().key, probation_.begin());
      ++stats_.admissions;
      return;
    }

    auto victim = std::prev(victim_list.end());
    const std::uint8_t candidate_freq = sketch_.Estimate(Hash{}(candidate.key));
    const std::uint8_t victim_freq = sketch_.Estimate(Hash{}(victim->key));

    if (candidate_freq > victim_freq) {
      index_.erase(victim->key);
      victim_list.erase(victim);
      candidate.segment = 1;
      probation_.push_front(std::move(candidate));
      index_.emplace(probation_.front().key, probation_.begin());
      ++stats_.admissions;
      ++stats_.evictions;
    } else {
      // 被拒的候选是"没有进缓存"，不是"把常驻条目淘汰了"：这两个计数混在一起，
      // 就再也分不清"容量不够"与"准入太严"。
      ++stats_.rejections;
    }
  }

  void EraseIterator(
      typename std::unordered_map<Key, typename std::list<Node>::iterator, Hash, Eq>::iterator it,
      bool expired) {
    ListOf(it->second->segment).erase(it->second);
    index_.erase(it);
    if (expired) {
      ++stats_.expirations;
    } else {
      ++stats_.erases;
    }
  }

  void EvictOverflow() {
    if (options_.capacity == 0) {
      return;
    }
    while (index_.size() > options_.capacity) {
      if (!probation_.empty()) {
        index_.erase(probation_.back().key);
        probation_.pop_back();
      } else if (!protected_.empty()) {
        index_.erase(protected_.back().key);
        protected_.pop_back();
      } else if (!window_.empty()) {
        index_.erase(window_.back().key);
        window_.pop_back();
      } else {
        break;
      }
      ++stats_.evictions;
    }
  }

  Options options_;
  Stats stats_;
  detail::FrequencySketch sketch_;
  std::list<Node> window_;     // 队首 = 最近插入/命中
  std::list<Node> probation_;  // 主段试用
  std::list<Node> protected_;  // 主段保护
  std::unordered_map<Key, typename std::list<Node>::iterator, Hash, Eq> index_;
};

}  // namespace cache
}  // namespace uvpp
