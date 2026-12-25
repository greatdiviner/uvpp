// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_HEAT_H_
#define UVPP_HEAT_H_

/// @file heat.h
/// @brief 热度统计：谁在被要、要多热、现在还算不算热。
///
/// PCDN 里"热度"要回答三个不同的问题，而它们经常被混成一个"访问计数"：
///
///   1. **谁最热**（TopK）——决定预热哪些分片、哪些资源值得放到边缘；
///   2. **某个 key 有多热**（estimate）——决定一次请求走 P2P 还是回源、给多少并发；
///   3. **现在还热吗**（decay）——决定"上周的热点"要不要继续占着预算。
///
/// 一个 `std::unordered_map<Key, uint64_t>` 三个都答不好：它无界（key 空间由对端决定）、
/// 不衰减（历史永久有效）、也没法下发（几百万条 key 的 map 没法塞进一条信令消息）。
/// 本文件用两个经典结构分别回答它们：
///
/// | 结构 | 回答 | 代价 |
/// | --- | --- | --- |
/// | count-min 草图（4 行 × width，32 位计数） | 任意 key 的热度**上界估计** | 固定 `4 * width * 8` 字节，与 key 数量无关 |
/// | Space-Saving 候选集（`candidates` 条） | TopK 与**误差界** | 固定 `candidates` 条 key，可整体快照下发 |
///
/// 两个结构都按 `window_nanos` 做**指数半衰**：每过一个窗口，所有计数右移一位。
/// 衰减是惰性的（每个计数器带 epoch，读的时候才移位），所以 `Advance` 是 O(1)，
/// 不需要"每秒遍历全表"。
///
/// @code
/// #include <uvpp/pcdn/heat.h>
///
/// uvpp::heat::Options options;               // candidates 256 / width 1024 / 窗口 60s
/// uvpp::heat::Counter<std::string> heat(options);
///
/// heat.Record(key, uvpp::MonotonicNanos());  // 每次被请求记一次（可带权重）
/// const std::uint64_t hot = heat.Estimate(key);        // 上界估计，没出现过通常是 0
/// for (const auto& entry : heat.TopK(8)) {             // 已按热度降序
///   Use(entry.key, entry.count, entry.error);          // count - error 是下界
/// }
/// std::string snapshot;
/// heat.Snapshot(snapshot);                   // 一条消息就能下发给对端
/// @endcode
///
/// 三个刻意的约束：
///
/// * **单线程值类型**（与 `cache::`、`TokenBucket` 同一约定）：不做内置锁，分片是使用者的选择；
/// * **时间是外部注入的**（`now_nanos`）：衰减于是纯函数，可以完全单测，不需要 sleep；
/// * **估计只给上界**：count-min 与 Space-Saving 都只会高估、不会低估。这一点对调度
///   很重要——"以为很热其实很冷"会导致无效预热，而"以为很冷其实很热"只是少预热一次。

#include <uv.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uvpp {
namespace heat {

/// 参数。默认值对应"边缘节点一条链路的热度表"：256 条候选（够 TopK 用）、
/// 1024 宽的草图（4 KiB 计数器）、60 秒半衰一次。
struct Options {
  /// Space-Saving 候选集大小；0 表示不做候选集（此时 `TopK` 恒为空）。
  std::size_t candidates = 256;
  /// 草图宽度（内部夹到 2 的幂，下限 64，上限 65536）。
  std::size_t width = 1024;
  /// 衰减窗口（纳秒）。0 表示不衰减（历史永久有效，只在"热度不随时间变化"时合理）。
  std::uint64_t window_nanos = 60'000'000'000ull;
};

/// TopK 的一项。`count` 是**上界**，`error` 是"最多高估多少"：
/// `count - error` 是这个 key 的真值下界（Space-Saving 的经典保证）。
template <class Key>
struct Entry {
  Key key;
  std::uint64_t count = 0;
  std::uint64_t error = 0;
};

namespace detail {

/// count-min 的一格：计数 + 写入时的 epoch（用于惰性衰减）。
struct Cell {
  std::uint32_t count = 0;
  std::uint32_t epoch = 0;
};

/// 32 位混合：草图行索引用高位、列索引用低位，保证同一 key 的四行落在不同列。
inline std::uint64_t Mix64(std::uint64_t x) noexcept {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdull;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ull;
  return x ^ (x >> 33);
}

inline std::size_t NextPowerOfTwo(std::size_t value) noexcept {
  std::size_t width = 64;
  while (width < value && width < (std::size_t{1} << 16)) {
    width <<= 1;
  }
  return width;
}

/// 把 64 位整数写进字符串（小端）。快照只在同架构族之间下发，但字节序显式写死，
/// 免得"今天能读、换台机器读不了"。
inline void AppendU32(std::string& out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<char>((value >> (i * 8)) & 0xFFu));
  }
}

inline void AppendU64(std::string& out, std::uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((value >> (i * 8)) & 0xFFu));
  }
}

inline bool ReadU32(std::string_view& in, std::uint32_t& value) {
  if (in.size() < 4) {
    return false;
  }
  value = 0;
  for (int i = 0; i < 4; ++i) {
    value |= static_cast<std::uint32_t>(static_cast<unsigned char>(in[i])) << (i * 8);
  }
  in.remove_prefix(4);
  return true;
}

inline bool ReadU64(std::string_view& in, std::uint64_t& value) {
  if (in.size() < 8) {
    return false;
  }
  value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[i])) << (i * 8);
  }
  in.remove_prefix(8);
  return true;
}

}  // namespace detail

/// key 的快照编解码。默认只提供两种：字符串与 64 位整数——
/// "能下发的热度表"只需要这两类 key（分片哈希、资源 ID）。
struct StringKeyCodec {
  static bool Encode(const std::string& key, std::string& out) {
    detail::AppendU32(out, static_cast<std::uint32_t>(key.size()));
    out.append(key);
    return true;
  }
  static bool Decode(std::string_view& in, std::string& key) {
    std::uint32_t length = 0;
    if (!detail::ReadU32(in, length) || in.size() < length) {
      return false;
    }
    key.assign(in.data(), length);
    in.remove_prefix(length);
    return true;
  }
};

struct Uint64KeyCodec {
  static bool Encode(std::uint64_t key, std::string& out) {
    detail::AppendU64(out, key);
    return true;
  }
  static bool Decode(std::string_view& in, std::uint64_t& key) { return detail::ReadU64(in, key); }
};

/// 热度计数器。`Codec` 决定快照怎么编 key（默认按 `Key` 的形态自动选）。
template <class Key, class Hash = std::hash<Key>, class Codec = StringKeyCodec>
class Counter {
 public:
  explicit Counter(Options options = {}, Codec codec = Codec{})
      : options_(options), codec_(std::move(codec)), width_(detail::NextPowerOfTwo(options.width)) {
    sketch_.assign(width_ * kDepth, detail::Cell{});
    nodes_.reserve(options_.candidates);
    heap_.reserve(options_.candidates);
  }

  const Options& options() const noexcept { return options_; }
  std::size_t sketch_width() const noexcept { return width_; }
  std::size_t candidate_count() const noexcept { return nodes_.size(); }
  std::uint64_t epoch() const noexcept { return epoch_; }

  /// 推进衰减到 `now_nanos`。O(1)（跨多个窗口也只改一个计数），
  /// 但跨窗口后要重建一次大小为 `candidates` 的堆——这与窗口数无关，只与候选集大小有关。
  void Advance(std::uint64_t now_nanos) {
    if (options_.window_nanos == 0) {
      return;
    }
    const std::uint64_t index = now_nanos / options_.window_nanos;
    if (index <= window_index_) {
      return;
    }
    const std::uint64_t delta = index - window_index_;
    window_index_ = index;
    epoch_ += delta > 0xFF ? 0xFF : delta;
    RebuildHeap();
  }

  /// 记一次访问（`weight` 便于"一次请求代表 N 个分片"这类聚合）。
  void Record(const Key& key, std::uint64_t now_nanos = 0, std::uint64_t weight = 1) {
    Advance(now_nanos);
    IncrementSketch(key, weight);
    if (options_.candidates == 0 || weight == 0) {
      return;
    }
    auto it = nodes_.find(key);
    if (it != nodes_.end()) {
      Node& node = it->second;
      node.count += weight;
      SiftDown(node.heap_pos);
      return;
    }
    if (nodes_.size() < options_.candidates) {
      Node node;
      node.key = key;
      node.count = weight;
      node.error = 0;
      node.epoch = epoch_;
      const std::size_t pos = heap_.size();
      nodes_.emplace(node.key, node);
      heap_.push_back(key);
      nodes_.at(key).heap_pos = pos;
      SiftDown(pos);
      return;
    }
    // 候选集满：顶掉当前最冷的那条（Space-Saving）。新条目的计数 = 被顶掉者的计数 + 权重，
    // 误差 = 被顶掉者的计数——"我至少被要过这么多次，可能还替别人背了一部分"。
    const std::uint64_t victim_count = EffectiveCount(heap_.front());
    const Key victim = heap_.front();
    auto victim_it = nodes_.find(victim);
    Node node;
    node.key = key;
    node.count = victim_count + weight;
    node.error = victim_count;
    node.epoch = epoch_;
    node.heap_pos = victim_it->second.heap_pos;
    nodes_.erase(victim_it);
    nodes_.emplace(node.key, node);
    heap_[node.heap_pos] = key;
    SiftDown(node.heap_pos);
  }

  /// 上界估计（衰减后）。没出现过的 key **通常**是 0，但可能因为列冲突被高估——
  /// 这正是 count-min 的契约（只高估、不低估）：它给的是"至多这么热"。
  /// 判断"冷热"时用这个值，判断"到底几次"时用 `TopK()` 里的 `count - error`。
  std::uint64_t Estimate(const Key& key) const {
    const std::uint64_t hash = detail::Mix64(Hash{}(key));
    std::uint64_t estimate = ~static_cast<std::uint64_t>(0);
    for (std::size_t row = 0; row < kDepth; ++row) {
      const detail::Cell& cell = sketch_[row * width_ + Column(hash, row)];
      const std::uint64_t decayed = Decay(cell);
      estimate = std::min(estimate, decayed);
    }
    return estimate == ~static_cast<std::uint64_t>(0) ? 0 : estimate;
  }

  /// 按热度降序取前 `count` 条。`count == 0` 表示全部候选。
  std::vector<Entry<Key>> TopK(std::size_t count = 0) const {
    std::vector<Entry<Key>> entries;
    entries.reserve(nodes_.size());
    for (const auto& pair : nodes_) {
      Entry<Key> entry;
      entry.key = pair.first;
      entry.count = EffectiveCount(pair.first);
      entry.error = pair.second.error;
      entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end(), [](const Entry<Key>& lhs, const Entry<Key>& rhs) {
      if (lhs.count != rhs.count) {
        return lhs.count > rhs.count;
      }
      return lhs.key < rhs.key;  // 同分时按 key 排，保证输出确定（快照 / 用例都好写）
    });
    if (count != 0 && entries.size() > count) {
      entries.resize(count);
    }
    return entries;
  }

  /// 清空（衰减状态也一起清：清空之后的历史不该再影响将来）。
  void Clear() noexcept {
    for (detail::Cell& cell : sketch_) {
      cell = detail::Cell{};
    }
    nodes_.clear();
    heap_.clear();
    epoch_ = 0;
    window_index_ = 0;
  }

  /// 快照：只带候选集 + 衰减状态，不带草图。
  ///
  /// 草图是"本地近似"，几 MB 的量级不适合下发；而下游真正需要的恰恰是
  /// "谁最热"（用于预热/选路），候选集足够。这个取舍写在这里，而不是让使用者猜。
  void Snapshot(std::string& out) const {
    out.clear();
    out.push_back(static_cast<char>(kSnapshotVersion));
    detail::AppendU32(out, static_cast<std::uint32_t>(options_.candidates));
    detail::AppendU64(out, options_.window_nanos);
    detail::AppendU64(out, epoch_);
    detail::AppendU64(out, window_index_);
    std::vector<Entry<Key>> entries = TopK(0);
    detail::AppendU32(out, static_cast<std::uint32_t>(entries.size()));
    for (const Entry<Key>& entry : entries) {
      std::string key_bytes;
      if (!codec_.Encode(entry.key, key_bytes)) {
        continue;  // 编不出来的 key 宁可不进快照，也不要写半条
      }
      detail::AppendU32(out, static_cast<std::uint32_t>(key_bytes.size()));
      out.append(key_bytes);
      detail::AppendU64(out, entry.count);
      detail::AppendU64(out, entry.error);
    }
  }

  /// 从快照恢复。返回 0 成功，`UV_EINVAL` 参数不合法，`UV_EPROTO` 内容不合法。
  ///
  /// 容量按**本实例**的 `Options` 决定：快照里多于 `candidates` 的条目按热度降序截断，
  /// 而不是撑大实例——下发方与接收方的容量可以不同，这是刻意的。
  int Restore(std::string_view in) {
    if (in.empty() || static_cast<unsigned char>(in[0]) != kSnapshotVersion) {
      return UV_EPROTO;
    }
    in.remove_prefix(1);
    std::uint32_t candidates = 0;
    std::uint64_t window_nanos = 0;
    std::uint64_t epoch = 0;
    std::uint64_t window_index = 0;
    std::uint32_t total = 0;
    if (!detail::ReadU32(in, candidates) || !detail::ReadU64(in, window_nanos) ||
        !detail::ReadU64(in, epoch) || !detail::ReadU64(in, window_index) ||
        !detail::ReadU32(in, total)) {
      return UV_EPROTO;
    }
    if (total > kMaxSnapshotEntries) {
      return UV_EPROTO;
    }
    std::vector<Entry<Key>> entries;
    entries.reserve(total);
    for (std::uint32_t i = 0; i < total; ++i) {
      std::uint32_t key_length = 0;
      if (!detail::ReadU32(in, key_length) || in.size() < key_length) {
        return UV_EPROTO;
      }
      std::string_view key_bytes = in.substr(0, key_length);
      in.remove_prefix(key_length);
      Key key{};
      if (!codec_.Decode(key_bytes, key) || !key_bytes.empty()) {
        return UV_EPROTO;
      }
      Entry<Key> entry;
      entry.key = std::move(key);
      if (!detail::ReadU64(in, entry.count) || !detail::ReadU64(in, entry.error)) {
        return UV_EPROTO;
      }
      entries.push_back(std::move(entry));
    }
    if (!in.empty()) {
      return UV_EPROTO;  // 尾随垃圾说明两端对格式的理解不一致
    }
    if (options_.candidates == 0) {
      return 0;
    }
    Clear();
    options_.window_nanos = window_nanos;  // 远端与本地的窗口必须一致，否则衰减速度对不上
    epoch_ = epoch;
    window_index_ = window_index;
    for (Entry<Key>& entry : entries) {
      if (nodes_.size() >= options_.candidates) {
        break;  // 已在 TopK 里按热度降序，截断即"只要最热的那些"
      }
      Node node;
      node.key = entry.key;
      node.count = entry.count;
      node.error = entry.error;
      node.epoch = epoch_;
      const std::size_t pos = heap_.size();
      nodes_.emplace(node.key, node);
      heap_.push_back(node.key);
      nodes_.at(node.key).heap_pos = pos;
    }
    for (std::size_t i = heap_.size(); i > 0; --i) {
      SiftDown(i - 1);
    }
    return 0;
  }

 private:
  static constexpr std::size_t kDepth = 4;
  static constexpr unsigned kSnapshotVersion = 1;
  static constexpr std::uint32_t kMaxSnapshotEntries = 1u << 20;

  struct Node {
    Key key{};
    std::uint64_t count = 0;
    std::uint64_t error = 0;
    std::uint64_t epoch = 0;
    std::size_t heap_pos = 0;
  };

  std::size_t Column(std::uint64_t hash, std::size_t row) const noexcept {
    return static_cast<std::size_t>((hash >> (row * 16)) & (width_ - 1));
  }

  /// 惰性衰减：单元格的计数只在自己被读/写时才按 epoch 差右移，
  /// 所以"衰减一整张草图"这个操作根本不存在。
  std::uint64_t Decay(const detail::Cell& cell) const noexcept {
    const std::uint64_t lag = epoch_ >= cell.epoch ? epoch_ - cell.epoch : 0;
    const std::uint64_t shift = lag > 31 ? 31 : lag;
    return static_cast<std::uint64_t>(cell.count) >> shift;
  }

  void IncrementSketch(const Key& key, std::uint64_t weight) {
    const std::uint64_t hash = detail::Mix64(Hash{}(key));
    for (std::size_t row = 0; row < kDepth; ++row) {
      detail::Cell& cell = sketch_[row * width_ + Column(hash, row)];
      // 先把这个单元格衰减到当前 epoch，再累加——否则老计数会以"未衰减"的身份复活。
      cell.count = static_cast<std::uint32_t>(Decay(cell));
      cell.epoch = static_cast<std::uint32_t>(epoch_);
      const std::uint64_t sum = static_cast<std::uint64_t>(cell.count) + weight;
      cell.count = sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(sum);
    }
  }

  std::uint64_t EffectiveCount(const Key& key) const {
    auto it = nodes_.find(key);
    if (it == nodes_.end()) {
      return 0;
    }
    const std::uint64_t lag = epoch_ >= it->second.epoch ? epoch_ - it->second.epoch : 0;
    const std::uint64_t shift = lag > 31 ? 31 : lag;
    return it->second.count >> shift;
  }

  void RebuildHeap() {
    for (std::size_t i = 0; i < heap_.size(); ++i) {
      nodes_.at(heap_[i]).heap_pos = i;
    }
    for (std::size_t i = heap_.size(); i > 0; --i) {
      SiftDown(i - 1);
    }
  }

  bool Less(std::size_t lhs, std::size_t rhs) const {
    const std::uint64_t a = EffectiveCount(heap_[lhs]);
    const std::uint64_t b = EffectiveCount(heap_[rhs]);
    if (a != b) {
      return a < b;
    }
    return heap_[lhs] < heap_[rhs];  // 同分按 key 定序，堆才是确定的
  }

  void SiftDown(std::size_t pos) {
    // 小顶堆：堆顶是当前最冷的候选，顶掉它代价最小。
    while (true) {
      const std::size_t left = pos * 2 + 1;
      const std::size_t right = left + 1;
      std::size_t best = pos;
      if (left < heap_.size() && Less(left, best)) {
        best = left;
      }
      if (right < heap_.size() && Less(right, best)) {
        best = right;
      }
      if (best == pos) {
        return;
      }
      Swap(pos, best);
      pos = best;
    }
  }

  void Swap(std::size_t lhs, std::size_t rhs) {
    std::swap(heap_[lhs], heap_[rhs]);
    nodes_.at(heap_[lhs]).heap_pos = lhs;
    nodes_.at(heap_[rhs]).heap_pos = rhs;
  }

  Options options_;
  Codec codec_;
  std::size_t width_;
  std::vector<detail::Cell> sketch_;
  std::unordered_map<Key, Node, Hash> nodes_;
  std::vector<Key> heap_;
  std::uint64_t epoch_ = 0;
  std::uint64_t window_index_ = 0;
};

}  // namespace heat
}  // namespace uvpp

#endif  // UVPP_HEAT_H_
