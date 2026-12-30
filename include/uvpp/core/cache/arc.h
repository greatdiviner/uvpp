// uvpp - cache: Arc (adaptive replacement cache).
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
// Arc：自适应地决定"该保最近，还是该保高频"
// ---------------------------------------------------------------------------

/// ARC（Adaptive Replacement Cache）：T1 保"最近用过一次"，T2 保"至少用过两次"，
/// B1/B2 是它们被淘汰后的**影子列表**（只存 key）。影子命中说明"这个方向保少了"，
/// 于是把目标 `p` 往那边挪一格——这就是"自适应"的全部：没有频率草图，只有一个
/// 会移动的分界线。
///
/// 与 `WTinyLfu` 的取舍：
///
/// | | `Arc` | `WTinyLfu` |
/// | --- | --- | --- |
/// | 内存 | 影子列表存 key（额外一份 key 的开销） | 草图固定 4 KB 量级，与 key 无关 |
/// | 抗扫描 | 靠 `p` 自适应，滞后一拍 | 靠频率准入，扫描条目当场被拒 |
/// | 适应换热点 | 快（T1 直接接住） | 快（window + 草图半衰） |
/// | 可解释性 | `target()` 一个数字，运维看得懂 | 三段 + 草图，需要看三个计数 |
///
/// 经典 ARC 的一个容易踩的点：**命中 T1 不把条目搬进 T2**。T2 的入口只有"影子命中"，
/// 也就是"它曾被淘汰、现在又回来了"。这不是实现偷懒，而是设计：如果命中就升级，
/// 扫描一遍就能把整张表顶进 T2，抗扫描能力立刻消失。
template <class Key, class Value, class Hash = std::hash<Key>, class Eq = std::equal_to<Key>>
class Arc {
 public:
  struct Node {
    Key key;
    Value value;
    std::uint64_t deadline = 0;
  };

  explicit Arc(Options options = {}) : options_(std::move(options)) {}

  Arc(const Arc&) = delete;
  Arc& operator=(const Arc&) = delete;
  Arc(Arc&&) = default;
  Arc& operator=(Arc&&) = default;

  const Options& options() const noexcept { return options_; }
  const Stats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = Stats{}; }

  std::size_t size() const noexcept { return t1_.size() + t2_.size(); }
  bool empty() const noexcept { return size() == 0; }
  bool full() const noexcept {
    return options_.capacity != 0 && size() >= options_.capacity;
  }

  /// 四个列表的长度与自适应目标（诊断用：`target()` 长期贴 0 说明负载偏"高频"，
  /// 贴容量说明偏"最近"）。
  std::size_t t1_size() const noexcept { return t1_.size(); }
  std::size_t t2_size() const noexcept { return t2_.size(); }
  std::size_t b1_size() const noexcept { return b1_.size(); }
  std::size_t b2_size() const noexcept { return b2_.size(); }
  double target() const noexcept { return p_; }

  bool Put(const Key& key, Value value, std::uint64_t now_nanos = 0) {
    return PutWithTtl(key, std::move(value), 0, now_nanos);
  }

  bool PutWithTtl(const Key& key, Value value, std::uint64_t ttl_nanos,
                  std::uint64_t now_nanos = 0) {
    const std::uint64_t deadline =
        detail::Deadline(now_nanos, detail::EffectiveTtl(options_, ttl_nanos));

    if (auto it = index_.find(key); it != index_.end()) {
      Node& node = *it->second.node;
      node.value = std::move(value);
      node.deadline = deadline;
      if (it->second.in_t2) {
        t2_.splice(t2_.begin(), t2_, it->second.node);
      } else {
        t1_.splice(t1_.begin(), t1_, it->second.node);
      }
      ++stats_.updates;
      return false;
    }

    bool ghost_hit = false;
    bool ghost_in_b2 = false;
    if (auto ghost = ghosts_.find(key); ghost != ghosts_.end()) {
      ghost_hit = true;
      ghost_in_b2 = ghost->second.in_b2;
      if (ghost_in_b2) {
        b2_.erase(ghost->second.node);
      } else {
        b1_.erase(ghost->second.node);
      }
      ghosts_.erase(ghost);
      Adapt(ghost_in_b2);
    }

    MakeRoom(ghost_in_b2);
    if (ghost_hit) {
      t2_.push_front(Node{key, std::move(value), deadline});
      index_.emplace(key, Entry{t2_.begin(), true});
    } else {
      t1_.push_front(Node{key, std::move(value), deadline});
      index_.emplace(key, Entry{t1_.begin(), false});
    }
    ++stats_.inserts;
    TrimGhosts();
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
    if (it->second.in_t2) {
      t2_.splice(t2_.begin(), t2_, it->second.node);
    } else {
      t1_.splice(t1_.begin(), t1_, it->second.node);
    }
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
    if (it->second.in_t2) {
      t2_.splice(t2_.begin(), t2_, it->second.node);
    } else {
      t1_.splice(t1_.begin(), t1_, it->second.node);
    }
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
    t1_.clear();
    t2_.clear();
    b1_.clear();
    b2_.clear();
    index_.clear();
    ghosts_.clear();
    p_ = 0.0;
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
    scan(t1_);
    if (max_scan == 0 || scanned < max_scan) {
      scan(t2_);
    }
    return removed;
  }

 private:
  struct Entry {
    typename std::list<Node>::iterator node;
    bool in_t2 = false;
  };

  struct Ghost {
    typename std::list<Key>::iterator node;
    bool in_b2 = false;
  };

  std::size_t Capacity() const noexcept {
    return options_.capacity == 0 ? static_cast<std::size_t>(-1) : options_.capacity;
  }

  /// 影子命中 → 挪动分界线。挪多少？经典 ARC 用"另一侧影子长度之比"（至少 1），
  /// 这样在"只往一个方向错"的负载上会连续多挪几格，收敛更快。
  void Adapt(bool ghost_in_b2) {
    if (options_.capacity == 0) {
      return;
    }
    const double cap = static_cast<double>(options_.capacity);
    if (ghost_in_b2) {
      const double ratio = b2_.empty() ? 1.0 : static_cast<double>(b1_.size()) /
                                               static_cast<double>(b2_.size());
      p_ = std::max(0.0, p_ - std::max(1.0, ratio));
    } else {
      const double ratio = b1_.empty() ? 1.0 : static_cast<double>(b2_.size()) /
                                               static_cast<double>(b1_.size());
      p_ = std::min(cap, p_ + std::max(1.0, ratio));
    }
  }

  /// 腾出一个位置：T1 超目标就淘汰 T1 的 LRU，否则淘汰 T2 的 LRU；
  /// 被淘汰的进影子列表（这就是"下一次回来会被认出来"的全部机制）。
  void MakeRoom(bool ghost_in_b2) {
    if (options_.capacity == 0) {
      return;
    }
    p_ = std::min(p_, static_cast<double>(options_.capacity));
    while (size() >= options_.capacity) {
      const double t1_size = static_cast<double>(t1_.size());
      if (t1_size > 0.0 &&
          (t1_size > p_ || (ghost_in_b2 && t1_size == p_))) {
        Node victim = std::move(t1_.back());
        t1_.pop_back();
        index_.erase(victim.key);
        b1_.push_front(victim.key);
        ghosts_.emplace(victim.key, Ghost{b1_.begin(), false});
        ++stats_.evictions;
      } else if (!t2_.empty()) {
        Node victim = std::move(t2_.back());
        t2_.pop_back();
        index_.erase(victim.key);
        b2_.push_front(victim.key);
        ghosts_.emplace(victim.key, Ghost{b2_.begin(), true});
        ++stats_.evictions;
      } else {
        break;
      }
      TrimGhosts();
    }
  }

  void TrimGhosts() {
    const std::size_t cap = Capacity();
    while (b1_.size() > cap) {
      ghosts_.erase(b1_.back());
      b1_.pop_back();
    }
    while (b2_.size() > cap) {
      ghosts_.erase(b2_.back());
      b2_.pop_back();
    }
  }

  void EraseIterator(
      typename std::unordered_map<Key, Entry, Hash, Eq>::iterator it, bool expired) {
    if (it->second.in_t2) {
      t2_.erase(it->second.node);
    } else {
      t1_.erase(it->second.node);
    }
    index_.erase(it);
    if (expired) {
      ++stats_.expirations;
    } else {
      ++stats_.erases;
    }
  }

  Options options_;
  Stats stats_;
  std::list<Node> t1_;  // 队首 = 最近
  std::list<Node> t2_;  // 队首 = 最近
  std::list<Key> b1_;
  std::list<Key> b2_;
  std::unordered_map<Key, Entry, Hash, Eq> index_;
  std::unordered_map<Key, Ghost, Hash, Eq> ghosts_;
  double p_ = 0.0;
};


}  // namespace cache
}  // namespace uvpp
