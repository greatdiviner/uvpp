// uvpp - cache: Fifo (first in, first out).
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
// Fifo：命中不改变顺序
// ---------------------------------------------------------------------------

/// 先进先出。新条目入队尾，淘汰队首，命中**不**调整顺序。
///
/// 什么时候它比 LRU 更好：当"访问"和"价值"无关的时候。典型例子是一次全量回放
/// （每条只读一次，LRU 的命中重排纯属浪费 CPU），或者希望缓存行为可以离线复现
/// （FIFO 的淘汰序列只取决于插入序，压测结果完全确定）。
template <class Key, class Value, class Hash = std::hash<Key>, class Eq = std::equal_to<Key>>
class Fifo {
 public:
  struct Node {
    Key key;
    Value value;
    std::uint64_t deadline = 0;
  };

  explicit Fifo(Options options = {}) : options_(std::move(options)) {}

  Fifo(const Fifo&) = delete;
  Fifo& operator=(const Fifo&) = delete;
  Fifo(Fifo&&) = default;
  Fifo& operator=(Fifo&&) = default;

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
      Node& node = *it->second;
      node.value = std::move(value);
      node.deadline = deadline;  // 覆盖值不动队列位置：FIFO 的序只由插入决定
      ++stats_.updates;
      return false;
    }
    order_.push_back(Node{key, std::move(value), deadline});
    index_.emplace(key, std::prev(order_.end()));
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
    if (detail::Expired(it->second->deadline, now_nanos)) {
      index_.erase(it);
      order_.erase(it->second);
      ++stats_.expirations;
      ++stats_.misses;
      return nullptr;
    }
    ++stats_.hits;
    return &it->second->value;
  }

  std::optional<Value> Get(const Key& key, std::uint64_t now_nanos = 0) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      ++stats_.misses;
      return std::nullopt;
    }
    if (detail::Expired(it->second->deadline, now_nanos)) {
      index_.erase(it);
      order_.erase(it->second);
      ++stats_.expirations;
      ++stats_.misses;
      return std::nullopt;
    }
    ++stats_.hits;
    return it->second->value;
  }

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
    order_.erase(it->second);
    index_.erase(it);
    ++stats_.erases;
    return true;
  }

  void Clear() noexcept {
    order_.clear();
    index_.clear();
  }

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
  void EvictOverflow() {
    if (options_.capacity == 0) {
      return;
    }
    while (index_.size() > options_.capacity && !order_.empty()) {
      index_.erase(order_.front().key);
      order_.pop_front();
      ++stats_.evictions;
    }
  }

  Options options_;
  Stats stats_;
  std::list<Node> order_;  // 队首 = 最早插入
  std::unordered_map<Key, typename std::list<Node>::iterator, Hash, Eq> index_;
};

}  // namespace cache
}  // namespace uvpp
