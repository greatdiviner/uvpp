// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_SCHEDULER_H_
#define UVPP_PCDN_SCHEDULER_H_

/// @file pcdn_scheduler.h
/// @brief 取片调度：**每片同时只有一个 owner**，慢源不拖住整体，P2P 全失败自动回源。
///
/// 这一层只做决定，不做 IO——与 `piece::Reader` 同一个理由：这些断言
/// （"同一片不会有两个 owner"、"排除了刚失败的源"、"超时的源被降权"）只有把决策
/// 从网络里拆出来，才能在单测里逐条验证。真正的 IO（KCP 流、HTTP Range）在 `pcdn::Server`
/// 与 `pcdn::Origin` 里，它们把结果交回 `OnResult`。
///
/// 五条规则：
///
/// 1. **一片一个 owner。** `Demand` 时若该片已在途，只记一次 `deduped_inflight`，
///    不再派发——重复派发是 PCDN 里最常见的带宽浪费（同一片从两个对端各下一遍）。
/// 2. **批次是连续的。** 一次派发带最多 `range_batch` 片**连续**的同一块分片：
///    P2P 上省掉 N 次往返，HTTP 上正好是一段 Range 请求。
/// 3. **失败换源，并排除刚失败的源。** 重排不是"再试一次同一个对端"——那只会再失败一次。
/// 排除表随片携带，直到成功或耗尽到只剩回源。
/// 4. **超时即失败，且源被降权。** `Tick(now)` 收回超过 `deadline_nanos` 的在途批次：
///    慢源占着槽位就是全局吞吐的瓶颈，收回它，让别人来。
/// 5. **P2P 全失败自动回源。** 所有对端都被排除（或尝试次数用尽）后，该片进入
///    "只回源"状态；回源也用批次 = 一段 Range。
///
/// 时间由调用方传入（`now` 纳秒，通常 `uvpp::MonotonicNanos()`）：调度器自己不看表，
/// 于是"两秒后超时"在用例里就是"传一个更大的数字"，不需要 sleep。
///
/// @code
/// #include <uvpp/pcdn/pcdn_scheduler.h>
///
/// uvpp::pcdn::Options options;
/// uvpp::pcdn::Scheduler scheduler(options);
/// scheduler.AddSource({.id = peer_id, .kind = uvpp::pcdn::SourceKind::kPeer, .base_score = 1.0});
/// scheduler.AddSource({.id = 0, .kind = uvpp::pcdn::SourceKind::kOrigin, .base_score = 0.8});
///
/// scheduler.Demand({group, index}, now);
/// while (auto dispatch = scheduler.Next(now)) {
///   // 按 dispatch->keys 去取（KCP 流或 HTTP Range），取完：
///   scheduler.OnResult(dispatch->token, /*ok=*/true, now);
/// }
/// scheduler.Tick(now);   // 收回超时的批次
/// @endcode

#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <uvpp/pcdn/piece.h>

namespace uvpp {
namespace pcdn {

using Key = piece::Key;
using Group = piece::Group;
using Index = piece::Index;

/// 源的种类。回源与对端在调度上是**两种预算**：对端的槽位不该被回源占满，
/// 回源也不该因为对端"看起来快"而被无限推迟。
enum class SourceKind : std::uint8_t {
  kPeer = 0,    ///< P2P 对端（KCP 流，按片请求）
  kOrigin = 1,  ///< 回源（HTTP Range，成段取）
  kMirror = 2,  ///< 其它镜像/CDN 节点：介于两者之间，走同样的批次语义
};

const char* Name(SourceKind kind) noexcept;

struct SourceInfo {
  std::uint64_t id = 0;
  SourceKind kind = SourceKind::kPeer;
  /// 先验分数（目录/热度/地域给的），越高越优先；1.0 是中性值。
  double base_score = 1.0;
  /// 该源允许的并发在途批次上限。慢源给 1，快源给 4——这就是"慢源不拖住整体"的
  /// 第一道闸：不是等它超时，而是根本不把第二个批次交给它。
  std::uint32_t max_inflight = 4;
};

struct Options {
  /// 全局在途批次上限（所有源合计）。0 = 不限。
  std::uint32_t max_inflight = 32;
  /// 单次派发最多带几片（连续分片）。1 = 不组批。
  std::uint32_t range_batch = 4;
  /// 单片最多尝试几次（含换源）。用尽后只剩回源。
  std::uint32_t max_attempts = 4;
  /// 单次派发的超时（纳秒）。0 = 不超时。
  std::uint64_t deadline_nanos = 2ull * 1000 * 1000 * 1000;
  /// P2P 失败后是否允许回源。关掉它就是"宁可失败也不回源"（内网纯 P2P 部署）。
  bool origin_fallback = true;
  /// 源打分里成功率与负载的权重。分数 = base × (成功率 + α) / (1 + 在途 × β)。
  double success_weight = 1.0;
  double load_weight = 0.25;
};

struct Dispatch {
  /// 交回结果时用它认领（不靠"片列表相等"这种脆弱匹配）。
  std::uint64_t token = 0;
  std::vector<Key> keys;  ///< 连续分片，第一项是本次需求的片
  std::uint64_t source = 0;
  SourceKind kind = SourceKind::kPeer;
  /// 这批里最"老"的那片的尝试次数（用于观测重试深度）。
  std::uint32_t attempt = 0;
};

struct Stats {
  std::uint64_t demands = 0;            ///< `Demand` 次数（含重复）
  std::uint64_t deduped_inflight = 0;   ///< 已在途而合并的重复需求
  std::uint64_t deduped_queued = 0;     ///< 已在队列里而合并的重复需求
  std::uint64_t dispatched = 0;         ///< 派发批次数
  std::uint64_t pieces_dispatched = 0;  ///< 派发的片数（含批次展开）
  std::uint64_t completed = 0;          ///< 成功的片数
  std::uint64_t failed = 0;             ///< 失败的片数（含超时）
  std::uint64_t retries = 0;            ///< 因失败/超时而重排的次数
  std::uint64_t timeouts = 0;           ///< 被 `Tick` 收回的批次数
  std::uint64_t origin_dispatches = 0;  ///< 回源批次数
  std::uint64_t exhaustions = 0;        ///< 尝试次数用尽、只能回源的片数
  std::uint64_t dropped = 0;            ///< 没有任何可用源而丢回队列的次数
};

/// 取片调度器。非线程安全（与 `cache`/`piece::Cache` 同一约定）。
class Scheduler {
 public:
  explicit Scheduler(Options options = {}) : options_(options) {}

  const Options& options() const noexcept { return options_; }
  const Stats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = Stats{}; }

  /// 注册一个源。同 id 重复注册 = 更新（保留已学到的成功率）。
  void AddSource(const SourceInfo& info);
  /// 注销一个源；它手上的在途批次会被当失败收回（否则那些片永远等不到结果）。
  void RemoveSource(std::uint64_t id);

  std::size_t sources() const noexcept { return sources_.size(); }
  /// 源当前分数（观测/测试用）。不存在的源返回 0。
  double Score(std::uint64_t id) const;
  /// 源当前在途批次数。
  std::uint32_t Inflight(std::uint64_t id) const;

  /// 需求一片。已在途/已在队列的重复需求只记账，不再排队。
  void Demand(const Key& key, std::uint64_t now);
  /// 需求一段连续片（`count` 片，从 `first` 起）。等价于连续 `Demand`。
  void DemandRange(Group group, Index first, Index count, std::uint64_t now);

  /// 取出一个可派发的批次；没有可派的返回 `nullopt`。
  std::optional<Dispatch> Next(std::uint64_t now);

  /// 交回一个批次的结果。`ok` 为 false 时这些片会被重排（并排除该源）。
  void OnResult(std::uint64_t token, bool ok, std::uint64_t now);

  /// 收回超时的在途批次（当失败处理，源被降权）。返回收回的批次数。
  std::size_t Tick(std::uint64_t now);

  /// 队列里还有多少片没派发（含重排的）。
  std::size_t pending() const noexcept { return queued_count_; }
  /// 当前在途批次数。
  std::size_t inflight_batches() const noexcept { return inflight_.size(); }
  /// 这片是否还在调度器里（未完成）。
  bool Contains(const Key& key) const;

 private:
  struct KeyState {
    std::uint32_t attempts = 0;
    bool queued = false;
    bool inflight = false;
    bool origin_only = false;
    std::vector<std::uint64_t> excluded;  // 已失败过的源（小数组，线性查找足够）
  };

  struct Source {
    SourceInfo info;
    std::uint32_t inflight = 0;
    std::uint64_t successes = 0;
    std::uint64_t failures = 0;
    bool has_latency = false;
    double latency_ms = 0.0;  // EWMA，仅用于观测与同分时的次级排序
  };

  struct Batch {
    std::uint64_t token = 0;
    std::vector<Key> keys;
    std::uint64_t source = 0;
    std::uint64_t started = 0;
  };

  bool Excluded(const KeyState& state, std::uint64_t source) const;
  Source* FindSource(std::uint64_t id);
  const Source* FindSource(std::uint64_t id) const;
  /// 为某片挑源；返回 nullptr 表示当前没有可用源（排队等，不是失败）。
  Source* SelectSource(const KeyState& state, std::uint64_t now);
  /// 全局槽位是否已满。
  bool GlobalFull() const;
  void Requeue(const Key& key, KeyState* state, std::uint64_t failed_source, bool timed_out);
  void ApplyOutcome(Source* source, bool ok, double latency_ms);
  void RollbackInflight(std::uint64_t source_id);

  Options options_;
  Stats stats_;
  std::deque<Key> queue_;
  std::size_t queued_count_ = 0;
  std::unordered_map<Key, KeyState, piece::KeyHash> keys_;
  std::vector<Source> sources_;
  std::unordered_map<std::uint64_t, Batch> inflight_;
  std::uint64_t next_token_ = 1;
};

// ---------------------------------------------------------------------------
// 实现（header-only：这一层没有平台代码，也没有 IO，放进 .cc 只会多一个导出符号）
// ---------------------------------------------------------------------------

/// "没有具体源"的哨兵：`Requeue` 用它区分"失败于某个源"与"内部收回"。
inline constexpr std::uint64_t kNoSource = (std::numeric_limits<std::uint64_t>::max)();

inline const char* Name(SourceKind kind) noexcept {
  switch (kind) {
    case SourceKind::kPeer:
      return "peer";
    case SourceKind::kOrigin:
      return "origin";
    case SourceKind::kMirror:
      return "mirror";
  }
  return "unknown";
}

inline bool Scheduler::Excluded(const KeyState& state, std::uint64_t source) const {
  for (const std::uint64_t id : state.excluded) {
    if (id == source) {
      return true;
    }
  }
  return false;
}

inline Scheduler::Source* Scheduler::FindSource(std::uint64_t id) {
  for (auto& source : sources_) {
    if (source.info.id == id) {
      return &source;
    }
  }
  return nullptr;
}

inline const Scheduler::Source* Scheduler::FindSource(std::uint64_t id) const {
  for (const auto& source : sources_) {
    if (source.info.id == id) {
      return &source;
    }
  }
  return nullptr;
}

inline double Scheduler::Score(std::uint64_t id) const {
  const Source* source = FindSource(id);
  if (source == nullptr) {
    return 0.0;
  }
  const double total = static_cast<double>(source->successes + source->failures);
  // 没有历史时按成功率 1.0 处理：新源不该因为"还没成功过"被判死。
  const double rate = total > 0.0 ? static_cast<double>(source->successes) / total : 1.0;
  const double shaped = rate * options_.success_weight + (1.0 - options_.success_weight);
  const double load = 1.0 + options_.load_weight * static_cast<double>(source->inflight);
  return source->info.base_score * shaped / load;
}

inline std::uint32_t Scheduler::Inflight(std::uint64_t id) const {
  const Source* source = FindSource(id);
  return source == nullptr ? 0 : source->inflight;
}

inline void Scheduler::AddSource(const SourceInfo& info) {
  for (auto& source : sources_) {
    if (source.info.id == info.id) {
      // 只换描述，不擦掉已学到的成败历史：重新注册不是"洗白"。
      source.info = info;
      return;
    }
  }
  Source fresh;
  fresh.info = info;
  sources_.push_back(std::move(fresh));
}

inline void Scheduler::RemoveSource(std::uint64_t id) {
  std::vector<std::uint64_t> tokens;
  for (const auto& item : inflight_) {
    if (item.second.source == id) {
      tokens.push_back(item.first);
    }
  }
  for (const std::uint64_t token : tokens) {
    const auto it = inflight_.find(token);
    if (it == inflight_.end()) {
      continue;
    }
    Batch batch = std::move(it->second);
    inflight_.erase(it);
    Source* source = FindSource(id);
    if (source != nullptr && source->inflight > 0) {
      --source->inflight;
    }
    for (const Key& key : batch.keys) {
      auto kit = keys_.find(key);
      if (kit == keys_.end()) {
        continue;
      }
      kit->second.inflight = false;
      ++stats_.retries;
      Requeue(key, &kit->second, id, false);
    }
  }
  for (auto it = sources_.begin(); it != sources_.end(); ++it) {
    if (it->info.id == id) {
      sources_.erase(it);
      break;
    }
  }
}

inline bool Scheduler::GlobalFull() const {
  return options_.max_inflight != 0 && inflight_.size() >= options_.max_inflight;
}

inline Scheduler::Source* Scheduler::SelectSource(const KeyState& state, std::uint64_t now) {
  (void)now;
  Source* best = nullptr;
  double best_score = 0.0;
  std::uint32_t best_inflight = 0;
  for (auto& source : sources_) {
    if (Excluded(state, source.info.id)) {
      continue;
    }
    if (state.origin_only && source.info.kind == SourceKind::kPeer) {
      continue;  // 尝试用尽/对端全排除：只回源
    }
    if (!options_.origin_fallback && source.info.kind == SourceKind::kOrigin) {
      continue;  // 关掉回源：宁可失败
    }
    if (source.info.max_inflight != 0 && source.inflight >= source.info.max_inflight) {
      continue;  // 该源满了：慢源不该继续接活
    }
    const double score = Score(source.info.id);
    const bool better = best == nullptr || score > best_score ||
                        (score == best_score && source.inflight < best_inflight) ||
                        (score == best_score && source.inflight == best_inflight &&
                         source.info.id < best->info.id);
    if (better) {
      best = &source;
      best_score = score;
      best_inflight = source.inflight;
    }
  }
  return best;
}

inline void Scheduler::Demand(const Key& key, std::uint64_t now) {
  (void)now;
  ++stats_.demands;
  auto it = keys_.find(key);
  if (it == keys_.end()) {
    KeyState state;
    state.queued = true;
    keys_.emplace(key, std::move(state));
    queue_.push_back(key);
    ++queued_count_;
    return;
  }
  if (it->second.inflight) {
    ++stats_.deduped_inflight;
    return;
  }
  if (it->second.queued) {
    ++stats_.deduped_queued;
    return;
  }
  it->second.queued = true;
  queue_.push_back(key);
  ++queued_count_;
}

inline void Scheduler::DemandRange(Group group, Index first, Index count, std::uint64_t now) {
  for (Index offset = 0; offset < count; ++offset) {
    const std::uint64_t index = static_cast<std::uint64_t>(first) + offset;
    if (index > 0xFFFFFFFFull) {
      break;
    }
    Demand(Key{group, static_cast<Index>(index)}, now);
  }
}

inline bool Scheduler::Contains(const Key& key) const {
  return keys_.find(key) != keys_.end();
}

inline std::optional<Dispatch> Scheduler::Next(std::uint64_t now) {
  if (GlobalFull()) {
    return std::nullopt;
  }
  const std::size_t scan = queue_.size();
  for (std::size_t i = 0; i < scan; ++i) {
    const Key key = queue_.front();
    queue_.pop_front();
    auto it = keys_.find(key);
    if (it == keys_.end() || it->second.inflight || !it->second.queued) {
      continue;  // 过期条目（已成功/已被别的批次带走）
    }
    KeyState& state = it->second;
    Source* source = SelectSource(state, now);
    if (source == nullptr) {
      queue_.push_back(key);  // 暂时没有可用源：留在队里，给别人让路
      ++stats_.dropped;
      continue;
    }

    Dispatch dispatch;
    dispatch.source = source->info.id;
    dispatch.kind = source->info.kind;
    dispatch.attempt = state.attempts;
    dispatch.keys.push_back(key);
    state.queued = false;
    --queued_count_;
    ++source->inflight;
    ++stats_.dispatched;
    if (source->info.kind == SourceKind::kOrigin) {
      ++stats_.origin_dispatches;
    }

    // 组批：只取**紧邻**且同样选到这个源的片。遇到缺口就停——HTTP Range 与
    // "连续分片"的语义都要求连续，跨缺口会让一次请求多取不该现在取的数据。
    const std::uint32_t batch_limit = options_.range_batch == 0 ? 1 : options_.range_batch;
    for (std::uint32_t step = 1; step < batch_limit; ++step) {
      const std::uint64_t ahead = static_cast<std::uint64_t>(key.index) + step;
      if (ahead > 0xFFFFFFFFull) {
        break;
      }
      const Key candidate{key.group, static_cast<Index>(ahead)};
      auto cit = keys_.find(candidate);
      if (cit == keys_.end() || cit->second.inflight || !cit->second.queued) {
        break;
      }
      Source* candidate_source = SelectSource(cit->second, now);
      if (candidate_source == nullptr || candidate_source->info.id != source->info.id) {
        break;
      }
      cit->second.queued = false;
      --queued_count_;
      dispatch.keys.push_back(candidate);
    }

    dispatch.token = next_token_++;
    stats_.pieces_dispatched += dispatch.keys.size();
    Batch batch;
    batch.token = dispatch.token;
    batch.keys = dispatch.keys;
    batch.source = dispatch.source;
    batch.started = now;
    for (const Key& piece : batch.keys) {
      auto kit = keys_.find(piece);
      if (kit != keys_.end()) {
        kit->second.inflight = true;
      }
    }
    inflight_.emplace(batch.token, std::move(batch));
    return dispatch;
  }
  return std::nullopt;
}

inline void Scheduler::Requeue(const Key& key, KeyState* state, std::uint64_t failed_source,
                               bool timed_out) {
  (void)timed_out;
  if (failed_source != kNoSource && !Excluded(*state, failed_source)) {
    state->excluded.push_back(failed_source);
  }
  ++state->attempts;

  bool origin_only = false;
  if (options_.max_attempts != 0 && state->attempts >= options_.max_attempts) {
    origin_only = true;
  } else {
    bool peer_left = false;
    for (const auto& source : sources_) {
      if (source.info.kind != SourceKind::kPeer) {
        continue;
      }
      if (!Excluded(*state, source.info.id)) {
        peer_left = true;
        break;
      }
    }
    origin_only = !peer_left;
  }
  if (origin_only && !state->origin_only) {
    state->origin_only = true;
    ++stats_.exhaustions;
  }

  state->queued = true;
  queue_.push_back(key);
  ++queued_count_;
}

inline void Scheduler::ApplyOutcome(Source* source, bool ok, double latency_ms) {
  if (ok) {
    ++source->successes;
    if (latency_ms > 0.0) {
      source->latency_ms = source->has_latency ? source->latency_ms * 0.8 + latency_ms * 0.2
                                               : latency_ms;
      source->has_latency = true;
    }
  } else {
    ++source->failures;
  }
}

inline void Scheduler::OnResult(std::uint64_t token, bool ok, std::uint64_t now) {
  const auto it = inflight_.find(token);
  if (it == inflight_.end()) {
    return;  // 已超时收回 / 重复回调：幂等忽略
  }
  Batch batch = std::move(it->second);
  inflight_.erase(it);
  Source* source = FindSource(batch.source);
  if (source != nullptr) {
    if (source->inflight > 0) {
      --source->inflight;
    }
    const double latency_ms =
        now > batch.started ? static_cast<double>(now - batch.started) / 1.0e6 : 0.0;
    ApplyOutcome(source, ok, latency_ms);
  }
  for (const Key& key : batch.keys) {
    auto kit = keys_.find(key);
    if (kit == keys_.end()) {
      continue;
    }
    kit->second.inflight = false;
    if (ok) {
      keys_.erase(kit);
      ++stats_.completed;
    } else {
      ++stats_.failed;
      ++stats_.retries;
      Requeue(key, &kit->second, batch.source, false);
    }
  }
}

inline std::size_t Scheduler::Tick(std::uint64_t now) {
  if (options_.deadline_nanos == 0) {
    return 0;
  }
  std::vector<std::uint64_t> expired;
  for (const auto& item : inflight_) {
    if (now > item.second.started && now - item.second.started >= options_.deadline_nanos) {
      expired.push_back(item.first);
    }
  }
  for (const std::uint64_t token : expired) {
    const auto it = inflight_.find(token);
    if (it == inflight_.end()) {
      continue;
    }
    Batch batch = std::move(it->second);
    inflight_.erase(it);
    Source* source = FindSource(batch.source);
    if (source != nullptr) {
      if (source->inflight > 0) {
        --source->inflight;
      }
      // 超时按"慢"处理：一次超时的代价不小于一次失败（占着槽位的时间也算成本）。
      ApplyOutcome(source, false, static_cast<double>(options_.deadline_nanos) / 1.0e6);
    }
    ++stats_.timeouts;
    for (const Key& key : batch.keys) {
      auto kit = keys_.find(key);
      if (kit == keys_.end()) {
        continue;
      }
      kit->second.inflight = false;
      ++stats_.failed;
      ++stats_.retries;
      Requeue(key, &kit->second, batch.source, true);
    }
  }
  return expired.size();
}

}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_PCDN_SCHEDULER_H_
