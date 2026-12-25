// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_CIRCUIT_BREAKER_H_
#define UVPP_CIRCUIT_BREAKER_H_

/// @file circuit_breaker.h
/// @brief 熔断：**按 `(peer, transport)` 记住失败，到阈值就立刻拒绝，冷却后只放一次探测**。
///
/// 一个坏 peer 的杀伤力不在"它的请求失败"（那只是一个错误码），而在"所有人都在等它超时"：
/// 在 `pcdn::Scheduler` 里它是每个 piece 的一个候选源，在 `deploy::TaskManager` 里它是
/// 一批任务共用的分组。没有熔断，下游只能靠超时自己长出来，而超时是最贵的一种失败——
/// 它把"立刻失败"变成"等 3 秒再失败"。
///
/// 三条触发规则（谁先满足谁熔断，`Reason` 说明是哪一条）：
///
/// 1. **连续失败**（`consecutive_failures`）：最快的信号，5 次连续失败不需要统计；
/// 2. **超时率**（`timeout_ratio`）：超时单独一条线，因为它往往意味"链路通但很慢"，
///    与"连不上"是两种故障，混在一起会让慢链路把健康链路一起拖下水；
/// 3. **失败率**（`failure_ratio`）：`min_samples` 个样本之后才判，样本太少时
///    一次失败就是 100%，会让刚启动的 peer 永远进不了场。
///
/// 熔断后是**冷却**而不是等待：`open_nanos` 内 `Acquire` 直接拒绝（`Reason::kCooling`），
/// **且后续失败不延长冷却**——否则一个持续坏掉的 peer 会被自己的重试永久钉在熔断态，
/// 低频的错误反而更容易恢复，这不合直觉。
///
/// 冷却到期后进入**半开**：只放 `half_open_probes` 个并发探测。
/// 探测成功累计 `half_open_successes` 次才真正恢复（窗口清空、`reason` 归零）；
/// 任何一次探测失败立刻回到熔断并重新计时（`Reason::kProbeFailed`）——
/// 半开不是"逐渐放量"，是"一次受控的试错"。
///
/// 三条边界，都是踩过的坑：
///
/// - **键是 `(peer, transport)` 而不是 peer**：同一个 peer 的 TCP 与 KCP 健康度可以完全相反
///   （TCP 被中间设备重置、KCP 走得通）。按 peer 熔断会让一条坏链路关掉整个 peer 的所有通路。
/// - **人工阻断与熔断互不覆盖**：`signaling::SetPeerPolicy` 是运营动作，`SetManual()` 只加一道
///   "先拒"的闸，不动熔断状态、也不被 `Record` 改写；解除后按原熔断状态继续。
/// - **迟到回执不改状态**：熔断瞬间还在飞的请求会陆续回报失败，这些回执只计 `late_feedback`，
///   既不延长冷却也不改变半开计数——否则"熔断那一刻的在途量"会变成新的噪音源。
///
/// 时间：**全部由调用方传入**（单调纳秒）。本类没有定时器、没有线程、没有锁：
/// 状态迁移是惰性的（冷却到期在下次 `Acquire` 时才发现），所以单测里"5 秒后"就是一个数字。
///
/// @code
/// #include <uvpp/resilience/circuit_breaker.h>
///
/// uvpp::circuit::Breaker breaker;                       // 默认：20 样本 / 50% 失败率 / 5 次连续失败 / 冷却 5s
/// auto decision = breaker.Acquire(peer_id, "kcp", Now());
/// if (!decision.allowed) {
///   // decision.reason 说明为什么拒：kCooling / kProbing / kManual / ...
///   return uvpp::Error(UV_EAGAIN);
/// }
/// auto rc = DoTransfer(...);                            // 真去发
/// breaker.Record(peer_id, "kcp", rc ? uvpp::circuit::Outcome::kSuccess
///                                   : uvpp::circuit::Outcome::kTimeout, Now());
/// @endcode

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uv.h>

#include <uvpp/core/error.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace circuit {

/// 三态。`kHalfOpen` 只会由 `Acquire` 在冷却到期后带出来（惰性迁移）。
enum class State : std::uint8_t {
  kClosed = 0,   ///< 正常放行
  kOpen = 1,     ///< 熔断中：一律拒绝，冷却到期才进半开
  kHalfOpen = 2, ///< 半开：只放有限个探测
};

/// 一次请求的结局。`kTimeout` 与 `kFailure` 都算"不成功"，但分两条线统计
/// （超时率单独设阈值），因为"连不上"和"很慢"要用不同的办法治。
enum class Outcome : std::uint8_t {
  kSuccess = 0,
  kFailure = 1,
  kTimeout = 2,
};

/// 被拒（或熔断）的原因。`kNone` 表示放行或健康。
enum class Reason : std::uint8_t {
  kNone = 0,                 ///< 放行，且没有历史包袱
  kFailureRatio = 1,         ///< 失败率越过 `failure_ratio`
  kTimeoutRatio = 2,         ///< 超时率越过 `timeout_ratio`
  kConsecutiveFailures = 3,  ///< 连续失败达到 `consecutive_failures`
  kProbeFailed = 4,          ///< 半开探测失败，重新熔断
  kCooling = 5,              ///< 冷却中，拒绝
  kProbing = 6,              ///< 半开但探测名额已满，拒绝
  kManual = 7,               ///< 人工阻断（`SetManual`），与熔断状态无关
  kInvalidKey = 8,           ///< peer 或 transport 为空
};

inline const char* Name(State state) noexcept {
  switch (state) {
    case State::kClosed:
      return "closed";
    case State::kOpen:
      return "open";
    case State::kHalfOpen:
      return "half-open";
  }
  return "unknown";
}

inline const char* Name(Outcome outcome) noexcept {
  switch (outcome) {
    case Outcome::kSuccess:
      return "success";
    case Outcome::kFailure:
      return "failure";
    case Outcome::kTimeout:
      return "timeout";
  }
  return "unknown";
}

inline const char* Name(Reason reason) noexcept {
  switch (reason) {
    case Reason::kNone:
      return "none";
    case Reason::kFailureRatio:
      return "failure-ratio";
    case Reason::kTimeoutRatio:
      return "timeout-ratio";
    case Reason::kConsecutiveFailures:
      return "consecutive-failures";
    case Reason::kProbeFailed:
      return "probe-failed";
    case Reason::kCooling:
      return "cooling";
    case Reason::kProbing:
      return "probing";
    case Reason::kManual:
      return "manual";
    case Reason::kInvalidKey:
      return "invalid-key";
  }
  return "unknown";
}

/// 阈值与上限。所有字段都有默认值，用哪一个由调用方的 trace 决定（见
/// `docs/PLAN-HARDENING.md` §7.2：阈值不许凭直觉写）。
struct Options {
  /// 滑动窗口的样本数（不是时间窗）。用样本数而不是时间窗，是为了让"窗口内失败率"
  /// 与调用频率解耦：低频链路不会因为"最近 30 秒只有 2 个请求"就被判死刑。
  std::size_t window = 20;

  /// 失败率与超时率至少要这么多样本才判。样本不足时只看连续失败。
  std::size_t min_samples = 10;

  /// 失败率阈值（含超时，0～1）。`>=` 触发。
  double failure_ratio = 0.5;

  /// 超时率阈值（0～1）。`>=` 触发；设 0 或负数即关闭这条规则。
  double timeout_ratio = 0.3;

  /// 连续失败达到这个数立刻熔断，不看样本数。设 0 关闭这条规则。
  std::uint32_t consecutive_failures = 5;

  /// 冷却时长（纳秒）。冷却期内一律拒绝，且**不因后续失败而延长**。
  std::uint64_t open_nanos = 5'000'000'000ull;

  /// 半开时允许的并发探测数（>= 1）。
  std::uint32_t half_open_probes = 1;

  /// 半开时要累计多少次成功才恢复（>= 1）。
  std::uint32_t half_open_successes = 1;

  /// 键表上限。超出后按 `last_used` 淘汰最久没碰过的键（防止被随机 peer 撑爆内存）。
  std::size_t max_keys = 4096;

  /// 校验并顺手夹取明显不合理的值（`window` 为 0、`min_samples > window` 等）。
  /// 返回 false 时 `*why` 里是第一条问题；即使返回 true，字段也可能已被夹到合法范围。
  bool Validate(std::string* why = nullptr) const {
    auto fail = [why](const char* text) {
      if (why != nullptr) *why = text;
      return false;
    };
    if (window == 0) return fail("window must be >= 1");
    if (min_samples > window) return fail("min_samples must be <= window");
    if (failure_ratio < 0.0 || failure_ratio > 1.0) return fail("failure_ratio must be in [0, 1]");
    if (timeout_ratio > 1.0) return fail("timeout_ratio must be in [0, 1]");
    if (half_open_probes == 0) return fail("half_open_probes must be >= 1");
    if (half_open_successes == 0) return fail("half_open_successes must be >= 1");
    if (max_keys == 0) return fail("max_keys must be >= 1");
    return true;
  }
};

/// 累计统计（单调递增，不清零；`Clear()` 也不动它）。
struct Stats {
  std::uint64_t allowed = 0;         ///< 放行次数（含探测）
  std::uint64_t denied = 0;          ///< 拒绝次数（所有原因）
  std::uint64_t probes = 0;          ///< 半开探测放行次数
  std::uint64_t recorded = 0;        ///< `Record` 成功记账次数
  std::uint64_t orphan_records = 0;  ///< 键不存在（或已被淘汰）的 `Record`
  std::uint64_t late_feedback = 0;   ///< 熔断后到达的回执，只记账不改状态
  std::uint64_t invalid_keys = 0;    ///< 空 peer / 空 transport
  std::uint64_t opened = 0;          ///< 进入熔断的次数（含探测失败重熔）
  std::uint64_t half_opened = 0;     ///< 冷却到期进入半开的次数
  std::uint64_t recovered = 0;       ///< 半开成功累计达标、恢复关闭的次数
  std::uint64_t manual_denied = 0;   ///< 因人工阻断被拒的次数
  std::uint64_t evicted_keys = 0;    ///< 因 `max_keys` 被淘汰的键数
};

/// 单个键的状态快照（只读视图，可安全存下来打日志）。
struct Snapshot {
  State state = State::kClosed;
  Reason reason = Reason::kNone;
  std::size_t samples = 0;             ///< 当前窗口内的样本数
  std::uint64_t failures = 0;          ///< 窗口内的失败数（含超时）
  std::uint64_t timeouts = 0;          ///< 窗口内的超时数
  std::uint32_t consecutive_failures = 0;
  std::uint32_t probes_inflight = 0;   ///< 半开时在飞的探测数
  std::uint32_t half_open_successes = 0;
  std::uint32_t opens = 0;             ///< 这个键累计熔断次数
  std::uint64_t opened_at = 0;         ///< 最近一次熔断的纳秒时间戳
  std::uint64_t opened_until = 0;      ///< 冷却结束的纳秒时间戳
  bool manual = false;                 ///< 是否被人工阻断
};

/// 一个被熔断的键（`OpenKeys()` 的返回元素，给"坏连接自动剔除"用）。
struct Key {
  std::string peer;
  std::string transport;

  friend bool operator==(const Key& lhs, const Key& rhs) {
    return lhs.peer == rhs.peer && lhs.transport == rhs.transport;
  }
};

/// 一次准入判决。
struct Decision {
  bool allowed = false;      ///< true 才该真去发
  bool probe = false;        ///< 这次放行是半开探测
  State state = State::kClosed;
  Reason reason = Reason::kNone;  ///< 被拒的原因；放行时为 `kNone`
};

/// 熔断器。**非线程安全**：按 loop 线程（或上层自己的锁）使用。
class Breaker {
 public:
  Breaker() { Normalize(); }
  explicit Breaker(Options options) : options_(options) { Normalize(); }

  /// 问"现在能不能对这个 `(peer, transport)` 发请求"。
  ///
  /// 返回的 `Decision` 是**唯一的准入依据**：`allowed == false` 时调用方必须立刻失败，
  /// 不要"再试一次"——熔断的全部意义就是把"等超时"换成"立刻失败"。
  Decision Acquire(std::string_view peer, std::string_view transport, std::uint64_t now_nanos);

  /// 回报一次结局。未知键（从没 `Acquire` 过，或已被 `max_keys` 淘汰）返回 `UV_ENOENT`。
  ///
  /// 注意：`Record` 不检查"这次是否被放行过"。熔断瞬间的在途请求、半开探测的回执都必须能记账，
  /// 否则半开永远恢复不了。真正的护栏是 `seq` 级别的调用方责任，不是这里。
  Result<void> Record(std::string_view peer, std::string_view transport, Outcome outcome,
                      std::uint64_t now_nanos);

  /// 读快照。未知键返回 `UV_ENOENT`。**不触发**惰性迁移：冷却到期后 `state` 仍是 `kOpen`，
  /// 下一次 `Acquire` 才会变成 `kHalfOpen`。
  Result<Snapshot> Get(std::string_view peer, std::string_view transport) const;

  /// 人工阻断/解除（与 `signaling` 的 peer policy 是同一层意思）。
  /// 阻断时 `Acquire` 一律拒（`kManual`），但 `Record` 照常记账，熔断状态不被改写。
  Result<void> SetManual(std::string_view peer, std::string_view transport, bool blocked);

  /// 忘掉一个键（peer 离场、或运营手动清账）。返回是否真的删掉了。
  bool Forget(std::string_view peer, std::string_view transport);

  /// 列出当前处于 `kOpen` 的键，供上层"把坏连接关掉"。
  std::vector<Key> OpenKeys() const;

  std::size_t size() const noexcept { return entries_.size(); }
  bool empty() const noexcept { return entries_.empty(); }

  /// 清空所有键（含人工阻断标记）。`stats()` 保留，方便"清了之后还在涨"这种排查。
  void Clear() noexcept { entries_.clear(); }

  const Stats& stats() const noexcept { return stats_; }
  const Options& options() const noexcept { return options_; }

 private:
  using MapKey = std::pair<std::string, std::string>;

  struct Entry {
    std::deque<std::uint8_t> samples;  ///< 0 成功 / 1 失败 / 2 超时
    std::uint64_t failures = 0;
    std::uint64_t timeouts = 0;
    std::uint32_t consecutive = 0;
    State state = State::kClosed;
    Reason reason = Reason::kNone;
    std::uint32_t probes_inflight = 0;
    std::uint32_t half_successes = 0;
    std::uint32_t opens = 0;
    std::uint64_t opened_at = 0;
    std::uint64_t opened_until = 0;
    std::uint64_t last_used = 0;
    bool manual = false;
  };

  void Normalize() noexcept;
  Entry& Touch(const MapKey& key, std::uint64_t now);
  Entry* Find(const MapKey& key) noexcept;
  const Entry* Find(const MapKey& key) const noexcept;
  static void PushSample(Entry& entry, Outcome outcome, std::size_t window);
  static void ResetWindow(Entry& entry) noexcept;
  void Trip(Entry& entry, std::uint64_t now, Reason reason) noexcept;

  Options options_{};
  MapKey scratch_{};  ///< 复用的查找键：避免每次 `Acquire` 都构造两个 std::string
  std::map<MapKey, Entry> entries_;
  Stats stats_{};
};

// ---------------------------------------------------------------------------
// 实现（header-only）
// ---------------------------------------------------------------------------

inline void Breaker::Normalize() noexcept {
  if (options_.window == 0) options_.window = 1;
  if (options_.min_samples > options_.window) options_.min_samples = options_.window;
  if (options_.failure_ratio < 0.0) options_.failure_ratio = 0.0;
  if (options_.failure_ratio > 1.0) options_.failure_ratio = 1.0;
  if (options_.timeout_ratio > 1.0) options_.timeout_ratio = 1.0;
  if (options_.half_open_probes == 0) options_.half_open_probes = 1;
  if (options_.half_open_successes == 0) options_.half_open_successes = 1;
  if (options_.max_keys == 0) options_.max_keys = 1;
}

inline Breaker::Entry* Breaker::Find(const MapKey& key) noexcept {
  auto it = entries_.find(key);
  return it == entries_.end() ? nullptr : &it->second;
}

inline const Breaker::Entry* Breaker::Find(const MapKey& key) const noexcept {
  auto it = entries_.find(key);
  return it == entries_.end() ? nullptr : &it->second;
}

inline Breaker::Entry& Breaker::Touch(const MapKey& key, std::uint64_t now) {
  auto it = entries_.find(key);
  if (it != entries_.end()) {
    it->second.last_used = now;
    return it->second;
  }
  // 满表先淘汰最久没碰过的键。用线性扫描（不是 LRU 链表）有两个理由：
  // 键表的量级是"在线 peer 数"，最坏几千；而淘汰是一次性成本，不值得为它加一层链表。
  while (entries_.size() >= options_.max_keys) {
    auto victim = entries_.begin();
    for (auto scan = entries_.begin(); scan != entries_.end(); ++scan) {
      if (scan->second.last_used < victim->second.last_used) victim = scan;
    }
    entries_.erase(victim);
    ++stats_.evicted_keys;
  }
  Entry fresh{};
  fresh.last_used = now;
  return entries_.emplace(key, std::move(fresh)).first->second;
}

inline void Breaker::PushSample(Entry& entry, Outcome outcome, std::size_t window) {
  const std::uint8_t code = outcome == Outcome::kSuccess ? 0 : (outcome == Outcome::kTimeout ? 2 : 1);
  entry.samples.push_back(code);
  if (code == 1) ++entry.failures;
  if (code == 2) {
    ++entry.timeouts;
    ++entry.failures;  // 超时也是失败，只是另有单独阈值
  }
  while (entry.samples.size() > window) {
    const std::uint8_t old = entry.samples.front();
    entry.samples.pop_front();
    if (old == 1) {
      if (entry.failures > 0) --entry.failures;
    } else if (old == 2) {
      if (entry.timeouts > 0) --entry.timeouts;
      if (entry.failures > 0) --entry.failures;
    }
  }
}

inline void Breaker::ResetWindow(Entry& entry) noexcept {
  entry.samples.clear();
  entry.failures = 0;
  entry.timeouts = 0;
  entry.consecutive = 0;
  entry.probes_inflight = 0;
  entry.half_successes = 0;
  entry.reason = Reason::kNone;
}

inline void Breaker::Trip(Entry& entry, std::uint64_t now, Reason reason) noexcept {
  entry.state = State::kOpen;
  entry.reason = reason;
  entry.opened_at = now;
  entry.opened_until = now + options_.open_nanos;
  entry.probes_inflight = 0;
  entry.half_successes = 0;
  ++entry.opens;
  ++stats_.opened;
}

inline Decision Breaker::Acquire(std::string_view peer, std::string_view transport,
                                          std::uint64_t now_nanos) {
  Decision decision;
  if (peer.empty() || transport.empty()) {
    ++stats_.invalid_keys;
    decision.reason = Reason::kInvalidKey;
    return decision;
  }
  scratch_.first.assign(peer);
  scratch_.second.assign(transport);
  Entry& entry = Touch(scratch_, now_nanos);
  decision.state = entry.state;

  if (entry.manual) {
    ++stats_.denied;
    ++stats_.manual_denied;
    decision.reason = Reason::kManual;
    return decision;
  }

  if (entry.state == State::kOpen) {
    if (now_nanos < entry.opened_until) {
      ++stats_.denied;
      decision.reason = Reason::kCooling;
      return decision;
    }
    // 冷却到期：惰性进半开，清掉上一轮的探测名额与成功计数。
    entry.state = State::kHalfOpen;
    entry.probes_inflight = 0;
    entry.half_successes = 0;
    ++stats_.half_opened;
    decision.state = State::kHalfOpen;
  }

  if (entry.state == State::kHalfOpen) {
    if (entry.probes_inflight >= options_.half_open_probes) {
      ++stats_.denied;
      decision.reason = Reason::kProbing;
      return decision;
    }
    ++entry.probes_inflight;
    ++stats_.probes;
    ++stats_.allowed;
    decision.allowed = true;
    decision.probe = true;
    decision.reason = Reason::kNone;
    return decision;
  }

  ++stats_.allowed;
  decision.allowed = true;
  decision.reason = Reason::kNone;
  return decision;
}

inline Result<void> Breaker::Record(std::string_view peer, std::string_view transport,
                                    Outcome outcome, std::uint64_t now_nanos) {
  if (peer.empty() || transport.empty()) {
    ++stats_.invalid_keys;
    return Error(UV_EINVAL);
  }
  scratch_.first.assign(peer);
  scratch_.second.assign(transport);
  Entry* found = Find(scratch_);
  if (found == nullptr) {
    ++stats_.orphan_records;
    return Error(UV_ENOENT);
  }
  Entry& entry = *found;
  entry.last_used = now_nanos;
  ++stats_.recorded;

  if (entry.state == State::kHalfOpen) {
    if (entry.probes_inflight > 0) --entry.probes_inflight;
    if (outcome == Outcome::kSuccess) {
      // 半开期间只累加成功数，成功样本不进窗口：窗口是"熔断前的历史"，恢复时要整段丢掉。
      ++entry.half_successes;
      if (entry.half_successes >= options_.half_open_successes) {
        entry.state = State::kClosed;
        ResetWindow(entry);
        ++stats_.recovered;
      }
      return Result<void>{};
    }
    // 探测失败：立刻重新熔断并重新计时，不进入"再累计几个样本"的慢路径。
    Trip(entry, now_nanos, Reason::kProbeFailed);
    return Result<void>{};
  }

  if (entry.state == State::kOpen) {
    // 熔断那一刻还在飞的请求会陆续回报失败。这些回执不延长冷却、不改状态，
    // 否则"在途量"会变成第二个持续加压的输入。
    ++stats_.late_feedback;
    return Result<void>{};
  }

  PushSample(entry, outcome, options_.window);
  if (outcome == Outcome::kSuccess) {
    entry.consecutive = 0;
  } else {
    ++entry.consecutive;
  }

  if (options_.consecutive_failures != 0 && entry.consecutive >= options_.consecutive_failures) {
    Trip(entry, now_nanos, Reason::kConsecutiveFailures);
    return Result<void>{};
  }
  if (entry.samples.size() >= options_.min_samples) {
    const double total = static_cast<double>(entry.samples.size());
    if (options_.timeout_ratio > 0.0 && entry.timeouts != 0 &&
        static_cast<double>(entry.timeouts) / total >= options_.timeout_ratio) {
      Trip(entry, now_nanos, Reason::kTimeoutRatio);
      return Result<void>{};
    }
    if (options_.failure_ratio > 0.0 &&
        static_cast<double>(entry.failures) / total >= options_.failure_ratio) {
      Trip(entry, now_nanos, Reason::kFailureRatio);
      return Result<void>{};
    }
  }
  return Result<void>{};
}

inline Result<Snapshot> Breaker::Get(std::string_view peer, std::string_view transport) const {
  if (peer.empty() || transport.empty()) return Error(UV_EINVAL);
  const MapKey key{std::string(peer), std::string(transport)};
  const Entry* found = Find(key);
  if (found == nullptr) return Error(UV_ENOENT);
  Snapshot snapshot;
  snapshot.state = found->state;
  snapshot.reason = found->reason;
  snapshot.samples = found->samples.size();
  snapshot.failures = found->failures;
  snapshot.timeouts = found->timeouts;
  snapshot.consecutive_failures = found->consecutive;
  snapshot.probes_inflight = found->probes_inflight;
  snapshot.half_open_successes = found->half_successes;
  snapshot.opens = found->opens;
  snapshot.opened_at = found->opened_at;
  snapshot.opened_until = found->opened_until;
  snapshot.manual = found->manual;
  return snapshot;
}

inline Result<void> Breaker::SetManual(std::string_view peer, std::string_view transport,
                                       bool blocked) {
  if (peer.empty() || transport.empty()) return Error(UV_EINVAL);
  MapKey key{std::string(peer), std::string(transport)};
  auto it = entries_.find(key);
  if (it == entries_.end()) {
    if (!blocked) return Result<void>{};  // 解除一个不存在的阻断是幂等成功
    Entry fresh{};
    it = entries_.emplace(std::move(key), std::move(fresh)).first;
  }
  it->second.manual = blocked;
  return Result<void>{};
}

inline bool Breaker::Forget(std::string_view peer, std::string_view transport) {
  if (peer.empty() || transport.empty()) return false;
  const MapKey key{std::string(peer), std::string(transport)};
  return entries_.erase(key) != 0;
}

inline std::vector<Key> Breaker::OpenKeys() const {
  std::vector<Key> keys;
  for (const auto& item : entries_) {
    if (item.second.state != State::kOpen) continue;
    keys.push_back(Key{item.first.first, item.first.second});
  }
  return keys;
}

}  // namespace circuit
}  // namespace uvpp

#endif  // UVPP_CIRCUIT_BREAKER_H_
