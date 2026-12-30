// uvpp - cache: Lru (least recently used).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/cache/common.h>

#include <cstddef>
#include <functional>
#include <list>
#include <unordered_map>
#include <utility>

namespace uvpp {
namespace cache {

// ---------------------------------------------------------------------------
// Lru：最常用的一档
// ---------------------------------------------------------------------------

/// 最近最少使用。命中即提到队首，淘汰队尾。
///
/// 用 `std::list` + `unordered_map<K, iterator>`：命中是 O(1) 且**不失效指针**，
/// 所以 `Find` 可以安全地返回 `Value*`（下一次 `Put`/`Erase` 之前有效）。
/// 指针稳定这一条很重要：调用方常常要在命中后原地更新 value，而不是再 `Put` 一次
/// （后者会被记成一次 `updates`，还会把条目重新排到队首）。
template <class Key, class Value, class Hash = std::hash<Key>, class Eq = std::equal_to<Key>>
class Lru {
 public:
  struct Node {
    Key key;
    Value value;
    std::uint64_t deadline = 0;
  };

  explicit Lru(Options options = {}) : options_(std::move(options)) {}

  Lru(const Lru&) = delete;
  Lru& operator=(const Lru&) = delete;
  Lru(Lru&&) = default;
  Lru& operator=(Lru&&) = default;

  const Options& options() const noexcept { return options_; }
  const Stats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = Stats{}; }

  std::size_t size() const noexcept { return index_.size(); }
  bool empty() const noexcept { return index_.empty(); }
  bool full() const noexcept { return options_.capacity != 0 && index_.size() >= options_.capacity; }

  /// 插入或覆盖。新 key 返回 true，覆盖已有 key 返回 false。
  bool Put(const Key& key, Value value, std::uint64_t now_nanos = 0) {
    return PutWithTtl(key, std::move(value), 0, now_nanos);
  }

  /// 逐条覆盖 TTL（纳秒）；0 表示用实例默认值。
  bool PutWithTtl(const Key& key, Value value, std::uint64_t ttl_nanos,
                  std::uint64_t now_nanos = 0) {
    const std::uint64_t deadline =
        detail::Deadline(now_nanos, detail::EffectiveTtl(options_, ttl_nanos));
    if (auto it = index_.find(key); it != index_.end()) {
      Node& node = *it->second;
      node.value = std::move(value);
      node.deadline = deadline;
      order_.splice(order_.begin(), order_, it->second);
      ++stats_.updates;
      return false;
    }
    order_.push_front(Node{key, std::move(value), deadline});
    index_.emplace(key, order_.begin());
    ++stats_.inserts;
    EvictOverflow();
    return true;
  }

  /// 命中则提到队首并返回指针；未命中/已过期返回 nullptr。
  Value* Find(const Key& key, std::uint64_t now_nanos = 0) {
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
    order_.splice(order_.begin(), order_, it->second);
    return &it->second->value;
  }

  /// 命中返回副本，不改变顺序（用于"看一眼"）。
  std::optional<Value> Get(const Key& key, std::uint64_t now_nanos = 0) {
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
    order_.splice(order_.begin(), order_, it->second);
    return it->second->value;
  }

  /// 只读查看，不计命中、不改顺序；已过期视为不存在。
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
    order_.clear();
    index_.clear();
  }

  /// 有界清扫：最多看 |max_scan| 条，返回真正清掉的条数。
  /// LRU 的顺序是"访问顺序"，不是"到期顺序"，所以一次扫完整张表才能保证干净；
  /// 这里的取舍是把握在调用方手里（每 tick 扫 64 条，还是扫全表）。
  std::size_t SweepExpired(std::uint64_t now_nanos, std::size_t max_scan = 64) {
    std::size_t scanned = 0;
    std::size_t removed = 0;
    for (auto it = order_.begin(); it != order_.end() && (max_scan == 0 || scanned < max_scan);) {
      auto next = std::next(it);
      ++scanned;
      if (detail::Expired(it->deadline, now_nanos)) {
        index_.erase(it->key);
        order_.erase(it);
        ++stats_.expirations;
        ++removed;
      }
      it = next;
    }
    return removed;
  }

 private:
  void EraseIterator(typename std::unordered_map<Key, typename std::list<Node>::iterator, Hash,
                                                Eq>::iterator it,
                     bool expired) {
    order_.erase(it->second);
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
    while (index_.size() > options_.capacity && !order_.empty()) {
      index_.erase(order_.back().key);
      order_.pop_back();
      ++stats_.evictions;
    }
  }

  Options options_;
  Stats stats_;
  std::list<Node> order_;  // 队首 = 最近使用
  std::unordered_map<Key, typename std::list<Node>::iterator, Hash, Eq> index_;
};

}  // namespace cache
}  // namespace uvpp
