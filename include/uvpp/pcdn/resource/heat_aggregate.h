// uvpp - PCDN 热度汇聚服务（S4，`pcdn::heat::Aggregator`）。
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file heat_aggregate.h
/// @brief 节点热度增量的幂等上报、三窗口衰减滚动、TopN 投影与 PG 落库（PLAN-PCDN-SERVICES §3.4 / S4）。
///
/// 端侧 `heat::Counter`（`uvpp/pcdn/heat.h`）回答的是"这台机器上谁热"；本文件回答的是
/// **服务端**的问题："全网谁热、热到什么程度、过去 5 分钟各是多少"。
///
/// 三条硬语义写在最前面：
///
/// 1. **上报按 `(node_id, epoch, seq)` 幂等**。节点每 5 s 发一条增量；重试、网络重复
///    都带同一个 seq，第二次起 `Report` 直接回 `duplicate = true`，不改任何分数。
///    节点重启 `epoch` 变号，旧 epoch 去重键 300 s 后自然过期，不需要清理任务。
/// 2. **窗口衰减是整数右移，不是浮点**。每个窗口（60s / 300s / 3600s）的"一次 tick"就是
///    "过了一个半衰期"，`score >>= 1`；分数用 `kScoreScale = 1000` 的定点（1 hit = 1000 分），
///    十次半衰之后才会归零。滚动近似公式 `score = Σ w_i * 2^(-age/half_life)`（w_i = 该增量
///    的 hits），量化误差写在 §3.4 落地记录里。
/// 3. **单写者按分片加锁**（`lock:heat:{shard}`，PX 10 s）。多个 aggregator 实例同时 `Roll`
///    时只有一个拿到锁的分片会被推进；拿不到锁就跳过该分片（`shards_locked_out`），
///    不是错误。写者挂掉后锁过期，下一个写者接着推进（窗口按 `now - tick` 的 tick 数一次补齐）。
///
/// 热度键口径与既有模块一致，**不新增第三种**：
///
/// | kind | 键 | 文本形态 |
/// | --- | --- | --- |
/// | `kPiece` | `piece::Key{group, index}`（块哈希 + 片序号） | `p:<16 位小写 hex group>:<十进制 index>` |
/// | `kFile` | `resource::Digest`（`file_id_sha256`） | `f:<64 位小写 hex 摘要>` |
///
/// Redis 键规划见 `heat_redis_staging.h`；PG 表见 `docs/sql/0002_pcdn_services.sql`
/// 的 `heat_rollup` / `heat_delta`。
///
/// @code
/// auto staging = std::make_shared<uvpp::pcdn::heat::MemoryHeatStaging>();
/// auto rollup = std::make_shared<uvpp::pcdn::heat::MemoryHeatRollup>();
/// uvpp::pcdn::heat::AggregatorDeps deps;
/// deps.staging = staging; deps.rollup = rollup;
/// auto agg = uvpp::pcdn::heat::CreateHeatAggregator(std::move(deps)).value();
///
/// uvpp::pcdn::heat::HeatReport report;
/// report.node_id = "node-1"; report.epoch = 1; report.seq = 1;
/// report.deltas.push_back({uvpp::pcdn::heat::HeatKey::File(digest), 5, 4096});
/// co_await agg->Report(report);                 // 同 seq 再报一次 → duplicate = true
/// co_await agg->Roll(now_ms);                   // 排空暂存 → z60（到期的窗口顺手衰减 / 下滚）
/// auto top = co_await agg->Top(10);             // TopN 投影
/// @endcode

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/file_id.h>

namespace uvpp {
namespace pcdn {
namespace heat {

// ---------------------------------------------------------------------------
// 常量
// ---------------------------------------------------------------------------

/// 三个衰减窗口（60s / 300s / 3600s 半衰），顺序与 `HeatWindow` 取值一致。
inline constexpr std::size_t kWindowCount = 3;
inline constexpr std::uint32_t kDefaultShardCount = 16;
/// 热度分的定点比例：1 hit = `kScoreScale` 分。
inline constexpr std::uint64_t kScoreScale = 1000;
/// 单个窗口分数的上限（2^52）：Redis ZSET 的 score 是 IEEE double，超过 2^53 不再精确。
inline constexpr std::uint64_t kMaxWindowScore = std::uint64_t{1} << 52;
/// 去重键 TTL（300 s，与 PLAN §4.1 一致）。
inline constexpr std::uint32_t kDedupTtlMs = 300u * 1000u;
/// 暂存键 TTL（600 s = 2 × 窗口滚动间隔，写者挂掉后暂存不会永久残留）。
inline constexpr std::uint32_t kStagingTtlMs = 600u * 1000u;
/// 分片单写者锁的租约（PX 10 s）。
inline constexpr std::uint32_t kLockTtlMs = 10u * 1000u;
/// TopN 投影的重算间隔（60 s）。
inline constexpr std::uint64_t kTopProjectIntervalMs = 60u * 1000u;
/// 落库周期（5 min，PLAN §3.4）。
inline constexpr std::uint64_t kRollupPeriodMs = 300u * 1000u;
/// 每分片 TopN 容量（PLAN §3.4：每分片 2000）。
inline constexpr std::size_t kDefaultTopNPerShard = 2000;
/// 单条上报的 delta 条数上限。
inline constexpr std::size_t kDefaultMaxDeltasPerReport = 4096;

// ---------------------------------------------------------------------------
// 热度键
// ---------------------------------------------------------------------------

/// 热度键种类。只有两种（片、文件），不新增第三种。
enum class HeatKind : std::uint8_t {
  kPiece = 1,
  kFile = 2,
};

UVPP_API std::string_view KindName(HeatKind kind) noexcept;  ///< "piece" / "file"

/// 热度键。`kPiece` 用 `group + index`（`piece::Key` 的两字段），`kFile` 用 32 字节摘要。
struct UVPP_API HeatKey {
  HeatKind kind = HeatKind::kPiece;
  std::uint64_t group = 0;             ///< kPiece：块哈希
  std::uint32_t index = 0;             ///< kPiece：片序号
  resource::Digest file_id_sha256{};   ///< kFile：file_id 摘要

  static HeatKey Piece(std::uint64_t group, std::uint32_t index);
  static HeatKey File(const resource::Digest& sha256);

  bool operator==(const HeatKey& other) const noexcept;
  bool operator!=(const HeatKey& other) const noexcept { return !(*this == other); }
};

/// 规范文本键：`p:<16 位小写 hex group>:<十进制 index>` 或 `f:<64 位小写 hex 摘要>`。
UVPP_API std::string EncodeHeatKey(const HeatKey& key);
/// 严格反解（只接受规范形态）；不合法返回 `UV_EINVAL`。
UVPP_API Result<HeatKey> ParseHeatKey(std::string_view text);

// ---------------------------------------------------------------------------
// 窗口
// ---------------------------------------------------------------------------

enum class HeatWindow : std::uint8_t {
  k60s = 0,
  k300s = 1,
  k3600s = 2,
};

UVPP_API std::string_view WindowName(HeatWindow window) noexcept;  ///< "60s" / "300s" / "3600s"
UVPP_API std::uint64_t WindowHalfLifeMs(HeatWindow window) noexcept;  ///< 60000 / 300000 / 3600000

/// 分片 = FNV-1a 64(键文本) % shard_count。跨平台确定，不依赖 `std::hash`。
UVPP_API std::uint32_t ShardOf(std::string_view key_text, std::uint32_t shard_count);

/// 窗口衰减：`score >> ticks`（`ticks >= 63` 恒为 0）。一次 tick = 一个半衰期。
UVPP_API std::uint64_t DecayScore(std::uint64_t score, std::uint64_t ticks) noexcept;

// ---------------------------------------------------------------------------
// 上报与查询形状
// ---------------------------------------------------------------------------

struct UVPP_API HeatDelta {
  HeatKey key;
  std::uint64_t hits = 0;
  std::uint64_t bytes = 0;
};

/// 节点一条增量上报（每 5 s 一条；`seq` 在同一个 `(node, epoch)` 内单调）。
struct UVPP_API HeatReport {
  std::string node_id;
  std::uint64_t epoch = 0;
  std::uint64_t seq = 0;
  std::vector<HeatDelta> deltas;
  /// 服务端时间由调用方传入（测试可注入）；0 = 取系统时钟。
  std::uint64_t now_unix_ms = 0;
};

struct UVPP_API ReportResult {
  bool duplicate = false;    ///< 真 = `(node, epoch, seq)` 已处理过，本次什么都没改
  std::uint32_t accepted = 0;  ///< 本次接收的 delta 条数（duplicate 时恒为 0）
};

/// TopN / 投影的一条。`score` 的单位是 1/`kScoreScale` 次 hit（定点）。
struct UVPP_API TopEntry {
  HeatKey key;
  std::uint64_t score = 0;
};

/// `Roll` 一次的结果（可观测 + 单测断言）。
struct UVPP_API RollResult {
  std::uint32_t shards_rolled = 0;      ///< 拿到锁并推进的分片数
  std::uint32_t shards_locked_out = 0;  ///< 没拿到锁跳过的分片数
  std::uint64_t drained_deltas = 0;     ///< 排空的暂存条目数（按 key 去重后）
  std::uint64_t ticks_60s = 0;
  std::uint64_t ticks_300s = 0;
  std::uint64_t ticks_3600s = 0;
  bool top_projected = false;           ///< 本次是否重写过 TopN 投影
  bool rollup_written = false;          ///< 本次是否写过 PG 落库
  std::uint64_t rollup_rows = 0;
};

struct UVPP_API AggregatorStats {
  std::uint64_t reports = 0;          ///< 首次接收的上报条数（不含重复）
  std::uint64_t duplicates = 0;       ///< 被去重挡下的上报条数
  std::uint64_t deltas_accepted = 0;  ///< 接收的 delta 条数
  std::uint64_t roll_calls = 0;
  std::uint64_t top_projects = 0;     ///< TopN 投影重写次数
  std::uint64_t rollup_flushes = 0;   ///< 落库次数
  std::uint64_t rollup_rows = 0;      ///< 落库行数
  std::uint64_t stage_failures = 0;   ///< 暂存写失败（随后回滚了去重键）
};

// ---------------------------------------------------------------------------
// 介质端口
// ---------------------------------------------------------------------------

/// 暂存层读出来的一条（按 key 聚合后的增量）。
struct UVPP_API StagedDelta {
  std::string key_text;
  std::uint64_t hits = 0;
  std::uint64_t bytes = 0;
};

/// 窗口 / 投影里的一条（key 文本 + 非负分数）。
struct UVPP_API WindowItem {
  std::string key_text;
  std::uint64_t score = 0;
};

/// 窗口写入指令：`WindowAdd` 里 `delta > 0` 表示累加；`WindowSet` 里 `delta` 是**新分数**
/// （`0` 表示删除该成员）。
struct UVPP_API WindowDelta {
  std::string key_text;
  std::int64_t delta = 0;
};

/// 分片元数据（窗口 tick 时钟 + 投影 / 落库时间）。
struct UVPP_API ShardMeta {
  bool initialized = false;
  std::uint64_t tick_60s = 0;
  std::uint64_t tick_300s = 0;
  std::uint64_t tick_3600s = 0;
  std::uint64_t top_projected_at = 0;
  std::uint64_t rollup_flushed_at = 0;
};

/// 暂存 / 窗口 / 投影侧端口（生产实现是 Redis 池 C，测试用内存实现或假 Redis）。
class UVPP_API HeatStaging {
 public:
  virtual ~HeatStaging() = default;

  /// 去重：`(node_id, epoch, seq)` 首次出现返回 true（同时刷新 TTL），重复返回 false。
  virtual Task<Result<bool>> MarkReport(std::string_view node_id, std::uint64_t epoch,
                                        std::uint64_t seq, std::uint32_t ttl_ms,
                                        std::uint64_t now_unix_ms) = 0;
  /// 撤回去重标记（暂存写失败时回滚，保证重试能再次被接收）。
  virtual Task<Result<void>> UnmarkReport(std::string_view node_id, std::uint64_t epoch,
                                          std::uint64_t seq) = 0;

  /// 暂存：`in:{shard}:{key}` 的 hits / bytes 累加，并把 key 记进暂存索引。
  virtual Task<Result<void>> Stage(std::uint32_t shard, std::span<const StagedDelta> deltas,
                                   std::uint32_t ttl_ms, std::uint64_t now_unix_ms) = 0;
  /// 取走并清除某分片的全部暂存。
  virtual Task<Result<std::vector<StagedDelta>>> Drain(std::uint32_t shard) = 0;

  /// 读整张窗口 ZSET（按 key 升序返回，便于两实现逐项一致）。
  virtual Task<Result<std::vector<WindowItem>>> WindowAll(HeatWindow window,
                                                          std::uint32_t shard) = 0;
  /// 累加窗口分数（`delta > 0`）。
  virtual Task<Result<void>> WindowAdd(HeatWindow window, std::uint32_t shard,
                                       std::span<const WindowDelta> deltas) = 0;
  /// 写入窗口分数；`delta == 0` 表示删除成员。
  virtual Task<Result<void>> WindowSet(HeatWindow window, std::uint32_t shard,
                                       std::span<const WindowDelta> updates) = 0;

  /// 分片元数据（`initialized == false` 表示还没初始化过时钟）。
  virtual Task<Result<ShardMeta>> Meta(std::uint32_t shard) = 0;
  virtual Task<Result<void>> SetMeta(std::uint32_t shard, const ShardMeta& meta) = 0;

  /// TopN 投影：整张覆盖写 / 整张读（降序由调用方排）。
  virtual Task<Result<void>> SetTop(std::uint32_t shard,
                                    std::span<const WindowItem> entries) = 0;
  virtual Task<Result<std::vector<WindowItem>>> GetTop(std::uint32_t shard) = 0;

  /// 5 分钟桶的字节累计（`bytes` 不做衰减，只回答"这个桶传了多少字节"）。
  virtual Task<Result<void>> AddBucketBytes(std::uint32_t shard,
                                            std::span<const StagedDelta> deltas) = 0;
  /// 取走并清空桶字节累计。
  virtual Task<Result<std::vector<WindowItem>>> TakeBucketBytes(std::uint32_t shard) = 0;

  /// 分片单写者锁（`SET NX PX ttl_ms`）。
  virtual Task<Result<bool>> TryLock(std::uint32_t shard, std::uint32_t ttl_ms,
                                     std::uint64_t now_unix_ms) = 0;
  virtual Task<Result<void>> Unlock(std::uint32_t shard) = 0;
};

/// 一条落库记录（`heat_rollup` 的一行）。
struct UVPP_API RollupRecord {
  std::uint64_t bucket_ts_ms = 0;
  HeatKind kind = HeatKind::kPiece;
  std::string key_text;
  std::uint64_t score = 0;  ///< 该桶 z300 TopN 的快照分数（定点）
  std::uint64_t bytes = 0;  ///< 该桶内该 key 的字节累计（不衰减）
};

/// 落库侧端口（PG 权威）。
class UVPP_API HeatRollupStore {
 public:
  virtual ~HeatRollupStore() = default;

  /// 幂等写入一个桶（同 `(bucket_ts, kind, key)` 覆盖）。
  virtual Task<Result<void>> WriteBucket(std::uint64_t bucket_ts_ms,
                                         std::span<const RollupRecord> rows) = 0;
  /// 某个桶某 kind 的 TopN（score 降序，同分 key 升序）。
  virtual Task<Result<std::vector<RollupRecord>>> TopAt(std::uint64_t bucket_ts_ms,
                                                        HeatKind kind, std::size_t limit) = 0;
  /// 某 key 在 `[from_bucket_ms, to_bucket_ms]` 内的历史（按桶升序）。
  virtual Task<Result<std::vector<RollupRecord>>> History(HeatKind kind,
                                                          std::string_view key_text,
                                                          std::uint64_t from_bucket_ms,
                                                          std::uint64_t to_bucket_ms) = 0;
};

// ---------------------------------------------------------------------------
// 配置
// ---------------------------------------------------------------------------

struct UVPP_API AggregatorOptions {
  std::uint32_t shard_count = kDefaultShardCount;
  std::uint32_t dedup_ttl_ms = kDedupTtlMs;
  std::uint32_t staging_ttl_ms = kStagingTtlMs;
  std::uint32_t lock_ttl_ms = kLockTtlMs;
  std::size_t max_deltas_per_report = kDefaultMaxDeltasPerReport;
  std::uint64_t top_project_interval_ms = kTopProjectIntervalMs;
  std::uint64_t rollup_period_ms = kRollupPeriodMs;
  std::size_t top_n_per_shard = kDefaultTopNPerShard;
  /// Redis 键前缀（`<prefix>:in:...`、`<prefix>:z:...`）。
  std::string key_prefix = "uvpp:heat";
  /// 分片单写者锁前缀（`<lock_prefix>:<shard>`）。
  std::string lock_prefix = "lock:heat";

  Result<void> Validate() const;
};

// ---------------------------------------------------------------------------
// 服务（语义层）
// ---------------------------------------------------------------------------

class UVPP_API Aggregator {
 public:
  virtual ~Aggregator() = default;

  /// 接收一条节点增量上报。整条请求的错误只有：`UV_EINVAL`（空 node_id / 某条 delta
  /// 的 hits 与 bytes 同时为 0）、`UV_EMSGSIZE`（delta 条数超过上限）、
  /// 以及暂存写失败的错误码（此时去重键已回滚，调用方按原 seq 重试）。
  virtual Task<Result<ReportResult>> Report(const HeatReport& report) = 0;

  /// 单写者滚动：逐分片抢锁 → 到期窗口衰减 / 下滚 → 排空暂存进 z60 → 到期重算 TopN 投影 →
  /// 到期写 PG 落库。`now_unix_ms == 0` 取系统时钟。拿不到锁的分片跳过，不算失败。
  virtual Task<Result<RollResult>> Roll(std::uint64_t now_unix_ms) = 0;

  /// 读 TopN 投影（跨分片合并：score 降序，同分 key 升序）。
  virtual Task<Result<std::vector<TopEntry>>> Top(std::size_t limit) = 0;

  virtual AggregatorStats Stats() const = 0;
};

/// 构造参数（`staging` 必填；`rollup` 为空 = 不落库，桶字节也不累计）。
struct UVPP_API AggregatorDeps {
  std::shared_ptr<HeatStaging> staging;
  std::shared_ptr<HeatRollupStore> rollup;
  AggregatorOptions options;
};

UVPP_API Result<std::shared_ptr<Aggregator>> CreateHeatAggregator(AggregatorDeps deps);

/// 单进程内存实现（内存暂存 + 内存落库；测试与嵌入用）。
UVPP_API Result<std::shared_ptr<Aggregator>> CreateInMemoryHeatAggregator(
    AggregatorOptions options = {});

// ---------------------------------------------------------------------------
// 内存介质实现（测试与嵌入；也是 Redis/PG 路径的语义参照）
// ---------------------------------------------------------------------------

class UVPP_API MemoryHeatStaging final : public HeatStaging {
 public:
  explicit MemoryHeatStaging(std::uint32_t shard_count = kDefaultShardCount);

  Task<Result<bool>> MarkReport(std::string_view node_id, std::uint64_t epoch,
                                std::uint64_t seq, std::uint32_t ttl_ms,
                                std::uint64_t now_unix_ms) override;
  Task<Result<void>> UnmarkReport(std::string_view node_id, std::uint64_t epoch,
                                  std::uint64_t seq) override;
  Task<Result<void>> Stage(std::uint32_t shard, std::span<const StagedDelta> deltas,
                           std::uint32_t ttl_ms, std::uint64_t now_unix_ms) override;
  Task<Result<std::vector<StagedDelta>>> Drain(std::uint32_t shard) override;
  Task<Result<std::vector<WindowItem>>> WindowAll(HeatWindow window, std::uint32_t shard) override;
  Task<Result<void>> WindowAdd(HeatWindow window, std::uint32_t shard,
                               std::span<const WindowDelta> deltas) override;
  Task<Result<void>> WindowSet(HeatWindow window, std::uint32_t shard,
                               std::span<const WindowDelta> updates) override;
  Task<Result<ShardMeta>> Meta(std::uint32_t shard) override;
  Task<Result<void>> SetMeta(std::uint32_t shard, const ShardMeta& meta) override;
  Task<Result<void>> SetTop(std::uint32_t shard, std::span<const WindowItem> entries) override;
  Task<Result<std::vector<WindowItem>>> GetTop(std::uint32_t shard) override;
  Task<Result<void>> AddBucketBytes(std::uint32_t shard,
                                    std::span<const StagedDelta> deltas) override;
  Task<Result<std::vector<WindowItem>>> TakeBucketBytes(std::uint32_t shard) override;
  Task<Result<bool>> TryLock(std::uint32_t shard, std::uint32_t ttl_ms,
                             std::uint64_t now_unix_ms) override;
  Task<Result<void>> Unlock(std::uint32_t shard) override;

  /// 测试辅助：某窗口某分片里某 key 的分数（无则 nullopt）。
  std::optional<std::uint64_t> ScoreOf(HeatWindow window, std::uint32_t shard,
                                       std::string_view key_text) const;
  /// 测试辅助：某分片当前暂存 key 数。
  std::size_t StagedCount(std::uint32_t shard) const;
  /// 测试辅助：某分片当前是否被锁住（按逻辑时间）。
  bool IsLocked(std::uint32_t shard, std::uint64_t now_unix_ms) const;

 private:
  bool ValidShard(std::uint32_t shard) const noexcept { return shard < shard_count_; }

  std::uint32_t shard_count_ = kDefaultShardCount;
  /// 去重键：`node\x1fepoch\x1fseq` → 过期时间（ms）。
  std::vector<std::pair<std::string, std::uint64_t>> dedup_;
  /// 暂存：[shard] key → (hits, bytes)。
  std::vector<std::vector<std::pair<std::string, std::pair<std::uint64_t, std::uint64_t>>>>
      staged_;
  /// 窗口：[window][shard] key → score。
  std::array<std::vector<std::vector<std::pair<std::string, std::uint64_t>>>, kWindowCount>
      windows_;
  std::vector<ShardMeta> meta_;
  std::vector<std::vector<WindowItem>> top_;
  std::vector<std::vector<WindowItem>> bucket_bytes_;
  std::vector<std::uint64_t> lock_expire_;  ///< 0 = 未锁
};

class UVPP_API MemoryHeatRollup final : public HeatRollupStore {
 public:
  MemoryHeatRollup() = default;

  Task<Result<void>> WriteBucket(std::uint64_t bucket_ts_ms,
                                 std::span<const RollupRecord> rows) override;
  Task<Result<std::vector<RollupRecord>>> TopAt(std::uint64_t bucket_ts_ms, HeatKind kind,
                                                std::size_t limit) override;
  Task<Result<std::vector<RollupRecord>>> History(HeatKind kind, std::string_view key_text,
                                                  std::uint64_t from_bucket_ms,
                                                  std::uint64_t to_bucket_ms) override;

  /// 测试辅助：当前全部行（按写入顺序去重后的最终态）。
  const std::vector<RollupRecord>& rows() const noexcept { return rows_; }
  void Clear() { rows_.clear(); }

 private:
  std::vector<RollupRecord> rows_;
};

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp