// uvpp - cache: Lfu (least frequently used, O(1) buckets).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/cache/common.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <unordered_map>
#include <utility>

namespace uvpp {
namespace cache {

// ---------------------------------------------------------------------------
// Lfu：O(1) 频率桶
// ---------------------------------------------------------------------------

/// 最少使用。淘汰频次最低的那条，同频次内按"最久没被访问"。
///
/// 实现是 O(1) 的（不是每次淘汰都遍历）：`levels_` 是 `频次 -> 桶内 LRU 链表`，
/// 每个桶内部按访问先后排列，于是"最低频次里最旧的那个"就是
/// `levels_.begin()->second.back()`。命中时只把节点从 freq 桶挪到 freq+1 桶。
///
/// 频率会饱和：一条被访问过一万次的老热点在它变冷之后会长期压制真正的热数据，
/// 这是 LFU 的固有缺陷（不是实现问题）。所以提供 `Decay()`：把每个频次减半，
/// 让"过去的热度"随时间掉价。调用时机交给使用者（例如每 N 次访问、每次巡检）。
template <class Key, class Value, class Hash = std::hash<Key>, class Eq = std::equal_to<Key>>
class Lfu {
 public:
  struct Node {
    Key key;
    Value value;
    std::uint64_t deadline = 0;
  };

  explicit Lfu(Options options = {}) : options_(std::move(options)) {}

  Lfu(const Lfu&) = delete;
  Lfu& operator=(const Lfu&) = delete;
  Lfu(Lfu&&) = default;
  Lfu& operator=(Lfu&&) = default;

  const Options& options() const noexcept { return options_; }
  const Stats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = Stats{}; }

  std::size_t size() const noexcept { return index_.size(); }
  bool empty() const noexcept { return index_.empty(); }
  bool full() const noexcept {
    return options_.capacity != 0 && index_.size() >= options_.capacity;
  }

  bool Put(const Key& key, Value value, std::uint64_t now_nanos = 0) {
    return PutWithTtl(key, std::move(value), 0, now_nanos);
  }

  bool PutWithTtl(const Key& key, Value value, std::uint64_t ttl_nanos,
                  std::uint64_t now_nanos = 0) {
    const std::uint64_t deadline =
        detail::Deadline(now_nanos, detail::EffectiveTtl(options_, ttl_nanos));
    if (auto it = index_.find(key); it != index_.end()) {
      Entry& entry = it->second;
      entry.node->value = std::move(value);
      entry.node->deadline = deadline;
      ++stats_.updates;
      return false;
    }
    // 新条目从频次 1 起步：与"访问 0 次的候选"区分开，淘汰时不会先把刚放进去的丢掉。
    auto& bucket = levels_[1];
    bucket.push_front(Node{key, std::move(value), deadline});
    index_.emplace(key, Entry{1, bucket.begin()});
    ++stats_.inserts;
    EvictOverflow();
    return true;
  }

  Value* Find(const Key& key, std::uint64_t now_nanos = 0) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      ++stats_.misses;
      return nullptr;
    }
    if (detail::Expired(it->second.node->deadline, now_nanos)) {
      EraseIterator(it, /*expired=*/true);
      ++stats_.misses;
      return nullptr;
    }
    ++stats_.hits;
    Promote(it->second);
    return &it->second.node->value;
  }

  std::optional<Value> Get(const Key& key, std::uint64_t now_nanos = 0) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      ++stats_.misses;
      return std::nullopt;
    }
    if (detail::Expired(it->second.node->deadline, now_nanos)) {
      EraseIterator(it, /*expired=*/true);
      ++stats_.misses;
      return std::nullopt;
    }
    ++stats_.hits;
    Promote(it->second);
    return it->second.node->value;
  }

  const Value* Peek(const Key& key, std::uint64_t now_nanos = 0) const {
    auto it = index_.find(key);
    if (it == index_.end() || detail::Expired(it->second.node->deadline, now_nanos)) {
      return nullptr;
    }
    return &it->second.node->value;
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
    levels_.clear();
    index_.clear();
  }

  /// 频次整体减半（向下取整，最低到 1）。用来让"过去的流行度"掉价。
  void Decay() noexcept {
    if (levels_.empty()) {
      return;
    }
    std::map<std::uint64_t, std::list<Node>> decayed;
    for (auto& [freq, bucket] : levels_) {
      const std::uint64_t target = freq > 2 ? freq / 2 : 1;
      auto& into = decayed[target];
      // splice 保序：桶内"最久没被访问"的顺序必须原样保留，否则淘汰顺序会变。
      into.splice(into.end(), bucket);
    }
    levels_.swap(decayed);
    for (auto& [freq, bucket] : levels_) {
      (void)freq;
      for (auto it = bucket.begin(); it != bucket.end(); ++it) {
        index_[it->key].freq = freq;
      }
    }
  }

  /// 最高频次（诊断用：它一直被顶在容量上限说明该 `Decay()` 了）。
  std::uint64_t max_freq() const noexcept {
    return levels_.empty() ? 0 : levels_.rbegin()->first;
  }

  std::size_t SweepExpired(std::uint64_t now_nanos, std::size_t max_scan = 64) {
    std::size_t scanned = 0;
    std::size_t removed = 0;
    for (auto& [freq, bucket] : levels_) {
      (void)freq;
      for (auto it = bucket.begin(); it != bucket.end() && (max_scan == 0 || scanned < max_scan);) {
        auto next = std::next(it);
        ++scanned;
        if (detail::Expired(it->deadline, now_nanos)) {
          index_.erase(it->key);
          it = bucket.erase(it);
          ++stats_.expirations;
          ++removed;
        }
        it = next;
      }
      if (max_scan != 0 && scanned >= max_scan) {
        break;
      }
    }
    return removed;
  }

 private:
  struct Entry {
    std::uint64_t freq = 1;
    typename std::list<Node>::iterator node;
  };

  void Promote(Entry& entry) {
    // 饱和上限：频次再涨也不会改变排序（同频次内按访问先后），不如不涨，
    // 免得 uint64 在极端长跑里溢出，也免得 Decay 的除二变得没有意义。
    constexpr std::uint64_t kMaxFreq = std::uint64_t{1} << 40;
    if (entry.freq >= kMaxFreq) {
      auto& bucket = levels_[entry.freq];
      bucket.splice(bucket.begin(), bucket, entry.node);
      return;
    }
    const std::uint64_t from = entry.freq;
    const std::uint64_t to = from + 1;
    auto target = levels_.find(to);
    if (target == levels_.end()) {
      target = levels_.emplace(to, std::list<Node>{}).first;
    }
    target->second.splice(target->second.begin(), levels_[from], entry.node);
    if (levels_[from].empty()) {
      levels_.erase(from);
    }
    entry.freq = to;
  }

  void EraseIterator(
      typename std::unordered_map<Key, Entry, Hash, Eq>::iterator it, bool expired) {
    const std::uint64_t freq = it->second.freq;
    auto bucket = levels_.find(freq);
    bucket->second.erase(it->second.node);
    if (bucket->second.empty()) {
      levels_.erase(bucket);
    }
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
    while (index_.size() > options_.capacity && !levels_.empty()) {
      auto lowest = levels_.begin();
      Node& victim = lowest->second.back();
      index_.erase(victim.key);
      lowest->second.pop_back();
      if (lowest->second.empty()) {
        levels_.erase(lowest);
      }
      ++stats_.evictions;
    }
  }

  Options options_;
  Stats stats_;
  std::map<std::uint64_t, std::list<Node>> levels_;  // 频次升序；桶首 = 桶内最近使用
  std::unordered_map<Key, Entry, Hash, Eq> index_;
};

}  // namespace cache
}  // namespace uvpp
