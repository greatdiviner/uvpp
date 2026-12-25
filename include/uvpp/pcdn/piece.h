// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PIECE_H_
#define UVPP_PIECE_H_

/// @file piece.h
/// @brief 分片缓存与预读调度：PCDN 里"这一片在不在、接下来要不要多拿几片"。
///
/// 两个组件，边界刻意分得很清楚：
///
/// | 组件 | 管什么 | 不管什么 |
/// | --- | --- | --- |
/// | `piece::Cache` | 有界存储（条数 + 字节双预算）、按块（`Group`）级联删除、命中/淘汰记账 | 不发起 IO、不做线程、不判断"值不值得预读" |
/// | `piece::Reader` | 顺序检测、预读窗口、在途去重、IO 并发上限、随机访问退让 | **不做 IO**：它只回答"该取哪些片"，取回来的数据由调用方 `OnFetched` 交回来 |
///
/// 为什么 Reader 不做 IO：一次取数在这个库里是 `co_await` 一条协程链（Dial 或 HTTP Range），
/// 而"该不该预读"是一段纯决策逻辑。把两者绑在一起，就没法在单测里验证"随机访问不触发预读"
/// 这句断言——那需要真的发一次网络请求。分开之后，Reader 的每条判断都是纯函数，
/// 有一个确定性的 `Plan` 可以断言。
///
/// @code
/// #include <uvpp/pcdn/piece.h>
///
/// uvpp::piece::CacheOptions cache_options;
/// cache_options.pieces = 4096;                       // 条数预算
/// cache_options.bytes = 64ull << 20;                 // 字节预算（64 MiB）
/// uvpp::piece::Cache cache(cache_options);
/// uvpp::piece::Reader reader(cache);
///
/// // 应用侧：先问 Reader 要一个计划
/// auto plan = reader.Begin(block, index);
/// if (plan.data != nullptr) { /* 命中，直接用 */ }
/// for (const auto& key : plan.fetch) {                // 需求 + 预读，逐条去取
///   // ... co_await 取 key.group / key.index 这一片 ...
///   reader.OnFetched(key.group, key.index, bytes);    // 成功：交回缓存
///   // reader.OnFailed(key.group, key.index);         // 失败：摘在途，不推进游标
/// }
/// @endcode
///
/// 注意 `plan.fetch` 是**必须逐条回执**的清单：只回执需求片、把预读片丢掉，
/// 那些预读片会永远留在在途表里（`max_inflight` 迟早被占满，预读彻底停摆）。

#include <uvpp/observability/metrics.h>

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace uvpp {
namespace piece {

/// 一个块的标识（PCDN 里通常是块内容哈希）。
using Group = std::uint64_t;

/// 分片在块内的序号。
using Index = std::uint32_t;

/// (块, 序号) 是分片的唯一身份。**不用"分片哈希"当唯一键**：同一片内容可能出现在多个块里，
/// 级联删除必须按块走，否则删一个块会误删别的块里同内容的片。
struct Key {
  Group group = 0;
  Index index = 0;

  bool operator==(const Key& other) const noexcept {
    return group == other.group && index == other.index;
  }
  bool operator!=(const Key& other) const noexcept { return !(*this == other); }
};

struct KeyHash {
  std::size_t operator()(const Key& key) const noexcept {
    // 两个 64/32 位字段拼一个混合值：块哈希本身已经是均匀的，这里只做一次混合。
    std::uint64_t mixed = key.group ^ (static_cast<std::uint64_t>(key.index) * 0x9E3779B97F4A7C15ull);
    mixed ^= mixed >> 33;
    mixed *= 0xff51afd7ed558ccdull;
    mixed ^= mixed >> 29;
    return static_cast<std::size_t>(mixed);
  }
};

/// 一片的数据。用 `std::vector<std::byte>` 而不是 `std::string`：分片是二进制，
/// 用 string 会让"有没有 `\0`"变成一类需要小心的事。
using Blob = std::vector<std::byte>;

struct CacheOptions {
  /// 条数预算；0 表示不按条数淘汰（只按字节）。
  std::size_t pieces = 4096;
  /// 字节预算；0 表示不按字节淘汰（只按条数）。
  std::uint64_t bytes = 64ull << 20;
  /// 单片的字节上限：超过就直接拒收（不进缓存，也不淘汰别人）。
  /// 理由是"进不来的一片"不该引发一次全局淘汰风暴。
  std::uint64_t max_piece_bytes = 8ull << 20;
  /// 可选的核心指标句柄（传 `&registry.core()`）；Registry 须比 Cache 活得久。
  /// 仅做预注册句柄的原子累加，不做 map 查找；默认 nullptr 时热路径无额外分支。
  const metrics::CoreMetrics* metrics = nullptr;
};

struct CacheStats {
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t inserts = 0;
  std::uint64_t updates = 0;
  std::uint64_t evictions = 0;        ///< 因为条数或字节预算被淘汰
  std::uint64_t evicted_bytes = 0;
  std::uint64_t rejected_too_large = 0;  ///< 单片超过 `max_piece_bytes`
  std::uint64_t group_erases = 0;     ///< `EraseGroup` 调用次数
  std::uint64_t pieces_erased = 0;    ///< `EraseGroup` + `Erase` 删掉的片数
  std::uint64_t bytes_resident = 0;   ///< 当前占用字节（便于和 `options().bytes` 对照）
};

/// 有界分片缓存：条数 + 字节双预算，LRU 淘汰，按块级联删除。
///
/// 为什么不直接套 `cache::Slru`：分片缓存多了三件 `cache::` 刻意不做的事——
/// 按**字节**预算淘汰、按 `Group` **级联**删除、淘汰时**回调记账**（要算 evicted_bytes 与
/// 让 Reader 知道"这片没了"）。这些是"块存储索引"的语义，不是"有界容器"的语义。
/// `cache::` 仍然是资源目录、DNS、票据的正确选择。
class Cache {
 public:
  explicit Cache(CacheOptions options = {}) : options_(options) {}

  const CacheOptions& options() const noexcept { return options_; }
  const CacheStats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = CacheStats{}; }

  std::size_t size() const noexcept { return index_.size(); }
  std::uint64_t bytes() const noexcept { return stats_.bytes_resident; }
  bool empty() const noexcept { return index_.empty(); }
  /// 某个块当前还有多少片在缓存里（级联删除后应为 0）。
  std::size_t GroupSize(Group group) const noexcept {
    auto it = groups_.find(group);
    return it == groups_.end() ? 0 : it->second.size();
  }

  /// 写入一片。返回 false 表示**没收下**（超单片上限，或预算为 0），
  /// 此时缓存内容不变。覆盖同一片返回 true 并记 `updates`。
  bool Put(const Key& key, std::span<const std::byte> data) {
    if (options_.max_piece_bytes != 0 && data.size() > options_.max_piece_bytes) {
      ++stats_.rejected_too_large;
      return false;
    }
    // 两个预算都为 0 等于"这个缓存是关着的"：一律拒收，计数落在 rejected_too_large 上，
    // 当一个可观测的配置错误信号（比静默吞掉写入好排查）。
    if (options_.pieces == 0 && options_.bytes == 0) {
      ++stats_.rejected_too_large;
      return false;
    }
    auto it = index_.find(key);
    if (it != index_.end()) {
      Node& node = *it->second;
      stats_.bytes_resident -= node.data.size();
      node.data.assign(data.begin(), data.end());
      stats_.bytes_resident += node.data.size();
      order_.splice(order_.begin(), order_, it->second);
      ++stats_.updates;
      MetricResident();
      return true;
    }
    Node node;
    node.key = key;
    node.data.assign(data.begin(), data.end());
    order_.push_front(std::move(node));
    index_.emplace(key, order_.begin());
    groups_[key.group].push_back(key);
    stats_.bytes_resident += order_.front().data.size();
    ++stats_.inserts;
    EvictUntilWithinBudget();
    MetricResident();
    return true;
  }

  /// 命中返回稳定指针（在下一次结构变更前有效），并把该片提为最近使用。
  const Blob* Find(const Key& key) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      ++stats_.misses;
      MetricMiss();
      return nullptr;
    }
    order_.splice(order_.begin(), order_, it->second);
    ++stats_.hits;
    MetricHit();
    return &it->second->data;
  }

  /// 只读查看：不改 LRU 顺序、不计命中（"确认一下在不在"不该影响将来谁被淘汰）。
  const Blob* Peek(const Key& key) const {
    auto it = index_.find(key);
    return it == index_.end() ? nullptr : &it->second->data;
  }

  bool Erase(const Key& key) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return false;
    }
    EraseIterator(it->second);
    ++stats_.pieces_erased;
    MetricResident();
    return true;
  }

  /// 按块级联删除：一个块被封/被隔离之后，它下面的片必须一起消失。
  /// 返回删掉的片数。
  std::size_t EraseGroup(Group group) {
    ++stats_.group_erases;
    auto it = groups_.find(group);
    if (it == groups_.end()) {
      return 0;
    }
    // 先把 key 列表拷出来：删除过程中会修改 groups_。
    const std::vector<Key> keys = std::move(it->second);
    groups_.erase(it);
    std::size_t removed = 0;
    for (const Key& key : keys) {
      auto node = index_.find(key);
      if (node == index_.end()) {
        continue;
      }
      EraseIterator(node->second);
      ++removed;
    }
    stats_.pieces_erased += removed;
    MetricResident();
    return removed;
  }

  void Clear() noexcept {
    order_.clear();
    index_.clear();
    groups_.clear();
    stats_.bytes_resident = 0;
    MetricResident();
  }

 private:
  struct Node {
    Key key{};
    Blob data;
  };

  void MetricHit() noexcept {
#if UVPP_HAS_METRICS
    if (options_.metrics != nullptr && options_.metrics->cache_hits != nullptr) {
      options_.metrics->cache_hits->Inc();
    }
#endif
  }
  void MetricMiss() noexcept {
#if UVPP_HAS_METRICS
    if (options_.metrics != nullptr && options_.metrics->cache_misses != nullptr) {
      options_.metrics->cache_misses->Inc();
    }
#endif
  }
  void MetricEviction() noexcept {
#if UVPP_HAS_METRICS
    if (options_.metrics != nullptr && options_.metrics->cache_evictions != nullptr) {
      options_.metrics->cache_evictions->Inc();
    }
#endif
  }
  void MetricResident() noexcept {
#if UVPP_HAS_METRICS
    if (options_.metrics != nullptr && options_.metrics->cache_resident_bytes != nullptr) {
      options_.metrics->cache_resident_bytes->Set(
          static_cast<std::int64_t>(stats_.bytes_resident));
    }
#endif
  }

  void EraseIterator(typename std::list<Node>::iterator node) {
    const Key key = node->key;
    stats_.bytes_resident -= node->data.size();
    auto group = groups_.find(key.group);
    if (group != groups_.end()) {
      auto& keys = group->second;
      for (std::size_t i = 0; i < keys.size(); ++i) {
        if (keys[i] == key) {
          keys[i] = keys.back();
          keys.pop_back();
          break;
        }
      }
      if (keys.empty()) {
        groups_.erase(group);
      }
    }
    index_.erase(key);
    order_.erase(node);
  }

  void EvictUntilWithinBudget() {
    while (!order_.empty() &&
           ((options_.pieces != 0 && index_.size() > options_.pieces) ||
            (options_.bytes != 0 && stats_.bytes_resident > options_.bytes))) {
      auto victim = std::prev(order_.end());
      const std::size_t bytes = victim->data.size();
      EraseIterator(victim);
      ++stats_.evictions;
      stats_.evicted_bytes += bytes;
      MetricEviction();
    }
  }

  CacheOptions options_;
  CacheStats stats_;
  std::list<Node> order_;  // 队首 = 最近使用
  std::unordered_map<Key, typename std::list<Node>::iterator, KeyHash> index_;
  std::unordered_map<Group, std::vector<Key>> groups_;
};

struct ReaderOptions {
  /// 顺序访问时的预读窗口（片数）。0 = 不预读。
  std::uint32_t preread = 4;
  /// 同时在途的取数上限（含预读）。预读永远给需求让路。
  std::uint32_t max_inflight = 4;
  /// 连续多少次"非顺序"访问后进入随机模式（随机模式下不预读）。0 = 一次就进入。
  std::uint32_t random_after = 2;
};

struct ReaderStats {
  std::uint64_t demand = 0;            ///< 需求请求数
  std::uint64_t preread = 0;           ///< 因此发出的预读取数
  std::uint64_t deduped = 0;           ///< 命中在途表、没有重复发起的需求
  std::uint64_t preread_suppressed = 0;  ///< 随机模式下被抑制的预读
  std::uint64_t preread_dropped = 0;   ///< 在途已满而放弃的预读
  std::uint64_t failures = 0;          ///< `OnFailed` 次数
};

/// 预读调度器。它只回答"该取哪些片"，不发起任何 IO。
///
/// 三条规则，都是为了"预读只帮忙、不添乱"：
///
/// 1. **只有顺序访问才预读。** 判据是"这次要的正好是上次的后一片"。随机访问预读等于
///    把带宽扔进一个不用的窗口——这是 PCDN 里最常见的浪费（播放器 seek 一次，预读四片全废）。
/// 2. **预读让路给需求。** 在途总数封顶 `max_inflight`，需求一定排进去，预读只能排进剩下的空位。
/// 3. **连续随机就退出预读模式。** 一次 seek 不代表"以后都随机"，所以需要 `random_after` 次
///    连续的非顺序访问才切模式；一旦恢复顺序访问立刻切回来。
class Reader {
 public:
  struct Plan {
    /// 命中时非空，指向缓存里的数据（有效期到下 一次结构变更）。
    const Blob* data = nullptr;
    /// 需要调用方去取的片：第一项恒为本次需求，其余为预读。
    std::vector<Key> fetch;
    /// 是否进入了随机模式（不预读）。暴露出来是为了让用例/监控能断言。
    bool random_mode = false;
  };

  explicit Reader(Cache& cache, ReaderOptions options = {})
      : cache_(cache), options_(options) {}

  const ReaderOptions& options() const noexcept { return options_; }
  const ReaderStats& stats() const noexcept { return stats_; }
  bool random_mode() const noexcept { return random_mode_; }
  std::size_t inflight() const noexcept { return inflight_.size(); }

  /// 请求一片。返回计划：`data != nullptr` 表示命中；否则按 `fetch` 去取，取完调用 `OnFetched`。
  Plan Begin(Group group, Index index) {
    Plan plan;
    plan.random_mode = random_mode_;
    const Key key{group, index};

    if (const Blob* hit = cache_.Find(key)) {
      plan.data = hit;
      inflight_.erase(key);  // 命中即视为在途结束（可能是一次失败后的重试）
      Track(group, index);
      return plan;
    }

    Track(group, index);
    ++stats_.demand;

    plan.random_mode = random_mode_;
    if (inflight_.insert(key).second) {
      plan.fetch.push_back(key);
    } else {
      ++stats_.deduped;
    }

    if (options_.preread == 0 || random_mode_) {
      if (random_mode_ && options_.preread != 0) {
        ++stats_.preread_suppressed;
      }
      return plan;
    }
    for (std::uint32_t step = 1; step <= options_.preread; ++step) {
      if (options_.max_inflight != 0 && inflight_.size() >= options_.max_inflight) {
        ++stats_.preread_dropped;
        break;
      }
      // 序号是 uint32：窗口不越过 2^32-1（跨过末片就该换块，而不是回绕到第 0 片）。
      const std::uint64_t ahead_index = static_cast<std::uint64_t>(index) + step;
      if (ahead_index > 0xFFFFFFFFull) {
        break;
      }
      const Key ahead{group, static_cast<Index>(ahead_index)};
      if (cache_.Peek(ahead) != nullptr) {
        continue;  // 已经在缓存里，不必再取
      }
      if (inflight_.insert(ahead).second) {
        plan.fetch.push_back(ahead);
        ++stats_.preread;
      }
    }
    return plan;
  }

  /// 取回来的数据交回缓存。返回 false 表示缓存拒收（超单片上限）。
  bool OnFetched(Group group, Index index, std::span<const std::byte> data) {
    const Key key{group, index};
    inflight_.erase(key);
    return cache_.Put(key, data);
  }

  /// 取数失败：把它从在途表里摘掉，并且**不推进**顺序游标——
  /// 下次重试同一片仍然算顺序访问，预读窗口不会因为一次超时被打乱。
  void OnFailed(Group group, Index index) {
    inflight_.erase(Key{group, index});
    ++stats_.failures;
  }

  /// 显式复位游标（例如开始播放一个新块）：下一次访问一定按"非顺序"处理。
  void Reset() noexcept {
    have_cursor_ = false;
    random_mode_ = false;
    random_streak_ = 0;
  }

 private:
  /// 推进"顺序游标"，并据此维护随机模式。命中与未命中都要走这一步：
  /// 命中也是访问，它同样说明"用户还在顺序读"。
  void Track(Group group, Index index) {
    const bool sequential = have_cursor_ && group == cursor_group_ && index == cursor_index_;
    if (sequential) {
      random_mode_ = false;
      random_streak_ = 0;
    } else {
      ++random_streak_;
      if (options_.random_after == 0 || random_streak_ >= options_.random_after) {
        random_mode_ = true;
      }
    }
    cursor_group_ = group;
    cursor_index_ = index + 1;
    have_cursor_ = true;
  }

  Cache& cache_;
  ReaderOptions options_;
  ReaderStats stats_;
  std::unordered_set<Key, KeyHash> inflight_;
  Group cursor_group_ = 0;
  Index cursor_index_ = 0;
  bool have_cursor_ = false;
  bool random_mode_ = false;
  std::uint32_t random_streak_ = 0;
};

}  // namespace piece
}  // namespace uvpp

#endif  // UVPP_PIECE_H_
