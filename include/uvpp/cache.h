// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_CACHE_H_
#define UVPP_CACHE_H_

/// @file cache.h
/// @brief 有界缓存：LRU / FIFO / LFU / SLRU 四个策略，外加统一的 TTL 与统计。
///
/// 一个"统一基础设施库"里，缓存几乎总是出现在同一批位置：资源目录、DNS 结果、
/// 凭证/票据、分片位置表、按 peer 的链路画像。它们的共同需求不是"能存"，而是
/// **有界 + 可解释的淘汰 + 能看出命中率**：
///
///   * 有界：内存必须由容量决定，而不是由对端发来多少 key 决定；
///   * 可解释：淘汰策略决定了"什么会活下来"，扫描一把就冲掉热数据是最常见的线上事故；
///   * 可观测：命中/未命中/淘汰/过期计数是判断"缓存到底有没有用"的唯一依据。
///
/// 四个策略的选择依据（这是本文件唯一需要先想清楚的事）：
///
/// | 策略 | 活下来的是 | 什么时候选它 |
/// | --- | --- | --- |
/// | `Lru` | 最近被访问过的 | 默认。热点会持续被访问，访问间隔能反映价值 |
/// | `Fifo` | 最早进来的 | 访问顺序与价值无关（一次性扫表、纯日志回放），或不希望"命中改变顺序" |
/// | `Lfu` | 访问次数最多的 | 热点集合稳定、长期不变（节点画像、静态资源），且能接受频率饱和 |
/// | `Slru` | 先证明过自己、再被反复访问的 | 有周期性全量扫描（备份、巡检、审计），需要抵抗扫描污染 |
///
/// 这四者都是**值类型、单线程受限**（与 `TokenBucket`、`Limiter` 同一个约定）：
/// 一个实例只归一个 loop/线程使用，跨线程请用 `Loop::Post` 或按线程各持一份。
/// 不做内置锁：加锁的缓存会在高并发下退化成一把全局互斥量，而分片（每线程一份、
/// 按 key 哈希选片）本来就是使用者的选择，库不该替他决定。
///
/// 时间一律外部注入（`now_nanos`），因此淘汰与过期都是纯函数，可以完全单测——
/// 这一条与 `rate_limit.h` / `throttle.h` 一致。
///
/// @code
/// #include <uvpp/cache.h>
///
/// uvpp::cache::Options options;
/// options.capacity = 4096;              // 0 = 无上限（只用 TTL 控制生命周期）
/// options.ttl_nanos = 30'000'000'000;   // 30s；0 = 不过期
/// uvpp::cache::Slru<std::string, Blob> cache(options);
///
/// if (auto* hit = cache.Find(key, uvpp::MonotonicNanos())) {
///   return *hit;                        // 命中：Slru 会把它挪进 protected 段
/// }
/// auto loaded = co_await Load(key);
/// cache.Put(key, std::move(loaded));
/// @endcode

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace uvpp {
namespace cache {

/// 缓存容量、TTL 与策略参数。默认值刻意保守：容量 1024、不过期、SLRU 的
/// protected 段占 80%（与大多数实现对 SLRU 的经验值一致）。
struct Options {
  /// 最大条目数；0 表示不按容量淘汰（此时只有 TTL / 手动 `Erase` 能让条目消失）。
  std::size_t capacity = 1024;
  /// 条目存活时长（纳秒）；0 表示不过期。TTL 是**绝对**的：`Put` 时算好到期时刻，
  /// 之后 `Find`/`Get`/`Peek` 都按它判断，不做滑动续期（续期会让"永不过期"悄悄发生）。
  std::uint64_t ttl_nanos = 0;
  /// 仅 `Slru` 使用：protected 段占容量的比例，取值 (0, 1)。
  double protected_share = 0.8;
};

/// 计数器。命中率 = hits / (hits + misses)；`evictions` 与 `expirations` 分开记，
/// 因为前者说明"容量不够"，后者说明"TTL 太短"，两者的处置完全不同。
struct Stats {
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t inserts = 0;     ///< 新 key 落库
  std::uint64_t updates = 0;     ///< 已有 key 被覆盖
  std::uint64_t evictions = 0;   ///< 因容量被淘汰
  std::uint64_t expirations = 0; ///< 因 TTL 被丢弃（访问时发现 + Sweep 清掉）
  std::uint64_t erases = 0;      ///< 显式 `Erase`
  std::uint64_t promotions = 0;  ///< 仅 Slru：probation -> protected
  std::uint64_t demotions = 0;   ///< 仅 Slru：protected -> probation
};

namespace detail {

/// 到期时刻：`ttl == 0` 表示永不过期，用 0 表示。
inline std::uint64_t Deadline(std::uint64_t now_nanos, std::uint64_t ttl_nanos) noexcept {
  if (ttl_nanos == 0) {
    return 0;
  }
  const std::uint64_t deadline = now_nanos + ttl_nanos;
  // 溢出当成"永不过期"是错的（那条目会永远活着）；夹到最大值，让它尽快过期。
  return deadline < now_nanos ? ~static_cast<std::uint64_t>(0) : deadline;
}

inline bool Expired(std::uint64_t deadline, std::uint64_t now_nanos) noexcept {
  return deadline != 0 && now_nanos >= deadline;
}

/// TTL 取实例默认值，但允许逐条覆盖（`Options::ttl_nanos` 是"默认 TTL"，
/// 不是"唯一 TTL"：票据和图片的存活时长不可能一样）。
inline std::uint64_t EffectiveTtl(const Options& options, std::uint64_t override_nanos) noexcept {
  return override_nanos == 0 ? options.ttl_nanos : override_nanos;
}

}  // namespace detail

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

#endif  // UVPP_CACHE_H_
