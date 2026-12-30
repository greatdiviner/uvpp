// uvpp - cache: Slru (segmented LRU).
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
// Slru：抗扫描的分段 LRU
// ---------------------------------------------------------------------------

/// 分段 LRU：新条目先进 probation（试用段），被**再次**访问才升进 protected（保护段）。
///
/// 它存在的唯一理由是抵抗扫描污染。纯 LRU 有一个众所周知的事故模式：一次全量扫描
/// （备份、巡检、审计、目录遍历）会把整张表冲一遍，真正的热点全部被淘汰，扫描结束后
/// 命中率需要很久才能恢复。Slru 的代价是新条目要"证明自己"两次，所以首次访问率高的
/// 负载（几乎每条只读一次）在它上面命中率会略低——这正是选择它的理由：
/// **它是为"有扫描 + 有稳定热点"的混合负载准备的**。
///
/// 段划分：protected 上限 = `capacity * protected_share`；protected 溢出时把它的队尾
/// 降级回 probation 队首（不是直接淘汰：刚被证明过的条目值得再给一次机会）。
/// 淘汰永远从 probation 队尾开始；probation 空了才动 protected。
template <class Key, class Value, class Hash = std::hash<Key>, class Eq = std::equal_to<Key>>
class Slru {
 public:
  struct Node {
    Key key;
    Value value;
    std::uint64_t deadline = 0;
    bool promoted = false;  ///< true = 在 protected 段
  };

  explicit Slru(Options options = {}) : options_(std::move(options)) {
    if (!(options_.protected_share > 0.0)) {
      options_.protected_share = 0.8;
    } else if (options_.protected_share >= 1.0) {
      options_.protected_share = 0.999;
    }
  }

  Slru(const Slru&) = delete;
  Slru& operator=(const Slru&) = delete;
  Slru(Slru&&) = default;
  Slru& operator=(Slru&&) = default;

  const Options& options() const noexcept { return options_; }
  const Stats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = Stats{}; }

  std::size_t size() const noexcept { return index_.size(); }
  bool empty() const noexcept { return index_.empty(); }
  bool full() const noexcept {
    return options_.capacity != 0 && index_.size() >= options_.capacity;
  }

  /// protected 段的条目数（诊断用：它长期顶满说明 protected_share 偏小）。
  std::size_t protected_size() const noexcept { return protected_.size(); }
  std::size_t probation_size() const noexcept { return probation_.size(); }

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
      node.deadline = deadline;
      // 覆盖不改段位：一次写入不该被当成一次"证明"。
      if (node.promoted) {
        protected_.splice(protected_.begin(), protected_, it->second);
      } else {
        probation_.splice(probation_.begin(), probation_, it->second);
      }
      ++stats_.updates;
      return false;
    }
    probation_.push_front(Node{key, std::move(value), deadline, false});
    index_.emplace(key, probation_.begin());
    ++stats_.inserts;
    Rebalance();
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
      EraseIterator(it, /*expired=*/true);
      ++stats_.misses;
      return nullptr;
    }
    ++stats_.hits;
    Touch(it->second);
    return &it->second->value;
  }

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
    Touch(it->second);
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
    EraseIterator(it, /*expired=*/false);
    return true;
  }

  void Clear() noexcept {
    probation_.clear();
    protected_.clear();
    index_.clear();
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
    scan(probation_);
    if (max_scan == 0 || scanned < max_scan) {
      scan(protected_);
    }
    return removed;
  }

 private:
  std::size_t ProtectedTarget() const noexcept {
    if (options_.capacity == 0) {
      // 无上限时不存在"段配额"，直接把 protected 当普通 LRU 用。
      return static_cast<std::size_t>(-1);
    }
    const double target = static_cast<double>(options_.capacity) * options_.protected_share;
    std::size_t value = static_cast<std::size_t>(target);
    return value == 0 ? 1 : value;
  }

  void Touch(typename std::list<Node>::iterator node) {
    if (node->promoted) {
      protected_.splice(protected_.begin(), protected_, node);
      return;
    }
    // probation 里被第二次访问：升进 protected（splice 的第二参数必须是**当前所在**的
    // 链表，否则是未定义行为——这条规则在 `std::list::splice` 的签名里不明显）
    node->promoted = true;
    protected_.splice(protected_.begin(), probation_, node);
    ++stats_.promotions;
    Rebalance();
  }

  void Rebalance() {
    const std::size_t target = ProtectedTarget();
    while (protected_.size() > target && !protected_.empty()) {
      auto victim = std::prev(protected_.end());
      victim->promoted = false;
      probation_.splice(probation_.begin(), protected_, victim);
      ++stats_.demotions;
    }
  }

  void EraseIterator(typename std::unordered_map<Key, typename std::list<Node>::iterator, Hash,
                                                Eq>::iterator it,
                     bool expired) {
    if (it->second->promoted) {
      protected_.erase(it->second);
    } else {
      probation_.erase(it->second);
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
    while (index_.size() > options_.capacity) {
      if (!probation_.empty()) {
        index_.erase(probation_.back().key);
        probation_.pop_back();
      } else if (!protected_.empty()) {
        index_.erase(protected_.back().key);
        protected_.pop_back();
      } else {
        break;
      }
      ++stats_.evictions;
    }
  }

  Options options_;
  Stats stats_;
  std::list<Node> probation_;  // 队首 = 试用段里最近使用
  std::list<Node> protected_;  // 队首 = 保护段里最近使用
  std::unordered_map<Key, typename std::list<Node>::iterator, Hash, Eq> index_;
};

}  // namespace cache
}  // namespace uvpp
