// uvpp - PCDN 资源索引服务（S3，`pcdn::resource::IndexService`）。
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file index_service.h
/// @brief 资源索引的更新（announce / withdraw）与查询（lookup），外加租约清扫与投影修复。
///
/// 语义层 `IndexService` 与两层介质分离，三条硬语义写在最前面：
///
/// 1. **PG 是权威，Redis 是投影**。`IndexStore` 是权威存储（PG 或内存），`IndexCache`
///    是 `idx:*` 投影。投影可以整份丢、可以落后，任何读都不允许只凭投影里"有这个节点"
///    就返回——投影只决定"哪些节点是候选"，`LeaseExpire()` 与权威租约才是最终判据。
/// 2. **一次 announce 一个事务**。`UpsertFile(file_stat, replicas)` 把所有行写在一个事务里；
///    投影在提交之后写，写失败只把 `Announced.projected` 置 false 并计数，**不回报错**。
///    调用方重试 announce 是幂等的（upsert）。
/// 3. **租约到期是读时行为**。`Lookup` 永远按 `lease_expire_unix_ms > now` 过滤；`SweepExpiredLeases`
///    只是把过期成员从投影里清掉，不是"清掉了才不算"。清扫停了，过期副本也不会被选中。
///
/// 键计划（`IndexOptions::key_prefix` 默认 `uvpp:index`，与 PLAN §4.1 的 `idx:*` 一一对应）：
///
/// | 键 | 类型 | 用途 |
/// | --- | --- | --- |
/// | `<prefix>:b:{group}` | SET | 该 group 的副本节点（group = `XXH64("<file_hex>.<block_id>")` 16 位小写 hex，与 `block::GroupOf` 同一算法） |
/// | `<prefix>:bf:{file_hex}` | HASH | `block_id -> group`（文件的块→组映射，带 TTL） |
/// | `<prefix>:lease:{node_id}` | ZSET | member = bid（`<file_hex>.<block_id>`），score = 租约到期 Unix 毫秒 |
/// | `<prefix>:miss:{file_hex}` | STRING | 负缓存（默认 TTL 1 s） |
///
/// 不加 hash tag：`idx:b:{group}` 被所有文件共用，加 `{file}` 会把副本集按文件撕碎。
/// 批量读因此一律逐 key（pipeline），不做跨 key 的 `SUNION`/`MGET`——沿用 PLAN-REDIS 的先例。
///
/// @code
/// auto store = std::make_shared<uvpp::pcdn::resource::MemoryIndexStore>();
/// auto cache = std::make_shared<uvpp::pcdn::resource::MemoryIndexCache>();
/// uvpp::pcdn::resource::IndexServiceDeps deps;
/// deps.store = store; deps.cache = cache;
/// auto index = uvpp::pcdn::resource::CreateIndexService(std::move(deps)).value();
///
/// uvpp::pcdn::resource::AnnounceRequest req;
/// req.node_id = "node-1"; req.file_id_sha256 = digest; req.total_size = 64ull << 20;
/// req.blocks.push_back({0, block_sha, BlockHashAlgo::kSha256, 64ull << 20});
/// req.lease_expire_unix_ms = now + 60'000;
/// auto ann = co_await index->Announce(req);
/// @endcode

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
#include <uvpp/pcdn/resource/query.h>

namespace uvpp {
namespace pcdn {
namespace resource {

// ---------------------------------------------------------------------------
// 常量与枚举
// ---------------------------------------------------------------------------

/// 单条 announce 的块上限。超出返回 `UV_EMSGSIZE`，调用方分片提交（PLAN §3.3 不可协商项）。
inline constexpr std::size_t kMaxBlocksPerAnnounce = 512;
/// 候选上限 = `need * kCandidateFactor`（PLAN §3.3 不可协商项）。
inline constexpr std::uint32_t kCandidateFactor = 3;
/// 负缓存 TTL（1 s）。
inline constexpr std::uint32_t kMissCacheTtlMs = 1000;
/// 回填投影的 TTL 上限（5 min）：租约剩余时间更长也只缓存这么久。
inline constexpr std::uint32_t kFileIndexTtlMaxMs = 5 * 60 * 1000;
/// 投影修复的抽样阈值：差异比例 > 1‰（0.1%）时 `RepairReport::threshold_exceeded`。
inline constexpr std::uint32_t kRepairThresholdPermille = 1;
/// 单次 Lookup 的块数上限。
inline constexpr std::uint32_t kMaxLookupBlocks = 1024;

/// 块哈希算法白名单（PLAN-PCDN §2.6）。其它算法一律按块拒绝，不是整请求失败。
enum class BlockHashAlgo : std::uint8_t {
  kSha256 = 1,
  kBlake3 = 2,
};

UVPP_API std::string_view HashAlgoName(BlockHashAlgo algo) noexcept;
UVPP_API Result<BlockHashAlgo> ParseHashAlgo(std::string_view name);

/// 单块被拒的原因（逐条回给调用方，便于定位是哪块数据有问题）。
enum class AnnounceRejectReason : std::uint8_t {
  kUnsupportedHashAlgo = 0,  ///< 不在白名单
  kZeroHash = 1,             ///< block_sha256 全 0
  kBlockIdOutOfRange = 2,    ///< block_id >= ceil(total_size / BLOCK_SIZE)
  kDuplicateBlock = 3,       ///< 同一次请求里重复的 block_id（保留第一条）
};

UVPP_API const char* RejectReasonName(AnnounceRejectReason reason) noexcept;

// ---------------------------------------------------------------------------
// 记录形状
// ---------------------------------------------------------------------------

/// 一个块宣告：块号、哈希（含算法）、块长。
struct UVPP_API BlockAnnounce {
  std::uint32_t block_id = 0;
  Digest block_sha256{};
  BlockHashAlgo hash_algo = BlockHashAlgo::kSha256;
  std::uint64_t block_length = 0;
};

struct UVPP_API RejectedBlock {
  std::uint32_t block_id = 0;
  AnnounceRejectReason reason = AnnounceRejectReason::kUnsupportedHashAlgo;
};

/// 节点向索引宣告"我持有这些块"。
struct UVPP_API AnnounceRequest {
  std::string node_id;
  Digest file_id_sha256{};
  /// 文件总大小（决定 `block_count = ceil(total_size / BLOCK_SIZE)`，与 `BlockLayout` 同口径）。
  std::uint64_t total_size = 0;
  std::vector<BlockAnnounce> blocks;
  /// 本次宣告的副本租约到期时间（Unix 毫秒）。0 = 用 `IndexOptions::default_lease_ms`；
  /// 显式给了但 `<= now` 整请求 `UV_EINVAL`（"我现在过期的租约"是调用方 bug，不逐块拒）。
  std::uint64_t lease_expire_unix_ms = 0;
  /// 服务端时间由调用方传入（测试可注入）；0 = 取系统时钟。
  std::uint64_t now_unix_ms = 0;
};

struct UVPP_API AnnounceResult {
  std::uint32_t accepted = 0;
  std::vector<RejectedBlock> rejected;
  std::uint64_t lease_expire_unix_ms = 0;
  std::uint64_t block_count = 0;
  /// 投影是否写成功。false = 投影失败/未接投影，权威已写入，读路径会回源。
  bool projected = false;
};

/// 节点主动撤回自己持有的块（节点下线、块被删）。
struct UVPP_API WithdrawRequest {
  std::string node_id;
  Digest file_id_sha256{};
  /// 空 = 该节点在这个文件上的全部副本。
  std::vector<std::uint32_t> block_ids;
  std::uint64_t now_unix_ms = 0;
};

struct UVPP_API LookupRequest {
  Digest file_id_sha256{};
  /// 空 = 文件全部块（有投影走投影的块集，回源走 `file_stat.block_count`）。
  std::vector<std::uint32_t> block_ids;
  /// 每个块回几个候选（`>= 1`）。
  std::uint32_t need = 3;
  /// 请求方 zone（地域亲和打分用；空 = 不做地域加分）。
  std::string zone;
  /// 实测 RTT 样本（`query.h` 的 `RttHint`，按 node_id 查；没样本的排后面）。
  std::vector<RttHint> rtts;
  /// 票据绑定用（可空）。
  std::string client_id;
  std::uint64_t now_unix_ms = 0;
};

struct UVPP_API LookupBlock {
  std::uint32_t block_id = 0;
  /// 是否可调度：有 ≥ 1 个在租候选。候选为空时调用方决定回 404 还是触发部署。
  bool schedulable = false;
  /// 候选节点（≤ `need`，已按分数降序）。只有 node_id：endpoint 等属性由调用方结合
  /// registry 补全（投影里本来就只有 node_id）。
  std::vector<std::string> nodes;
};

struct UVPP_API LookupResult {
  Digest file_id_sha256{};
  std::vector<LookupBlock> blocks;
  /// 真 = 候选来自投影（没有回源权威）；假 = 回源了权威并（在能回填时）回填投影。
  bool cache_hit = false;
  /// 真 = 命中负缓存（`idx:miss`，TTL 1 s），本次没有查任何权威。
  bool negative_hit = false;
  /// 服务端签的票据（`IndexServiceDeps::signer` 为空或没有可调度块时为空）。
  std::string ticket;
  std::int64_t ticket_expire_at = 0;
};

/// 投影修复的抽样报告。
struct UVPP_API RepairReport {
  std::size_t sampled = 0;   ///< 抽样文件数
  std::size_t divergent = 0; ///< 投影与权威不一致的文件数
  std::size_t repaired = 0;  ///< 已按权威重投影的文件数
  /// 差异比例 > `IndexOptions::repair_threshold_permille`（默认 1‰）。
  bool threshold_exceeded = false;
};

struct UVPP_API IndexStats {
  std::uint64_t announces = 0;
  std::uint64_t withholds = 0;  ///< withdraw 次数
  std::uint64_t blocks_accepted = 0;
  std::uint64_t blocks_rejected = 0;
  std::uint64_t lookups = 0;
  std::uint64_t lookup_hits = 0;     ///< 走投影命中
  std::uint64_t lookup_misses = 0;   ///< 回源权威
  std::uint64_t negative_hits = 0;   ///< 命中负缓存
  std::uint64_t backfills = 0;       ///< 回源后回填投影的次数
  std::uint64_t sweeps = 0;          ///< 清扫调用次数
  std::uint64_t cache_failures = 0;  ///< 投影读写失败（只降级，已计数）
  std::uint64_t repairs = 0;         ///< Repair 调用次数
};

// ---------------------------------------------------------------------------
// 键计划（纯函数，单测直接断言字符串）
// ---------------------------------------------------------------------------

/// group = `XXH64("<64 位小写 hex file_id_sha256>.<block_id 十进制>")` 的 16 位小写 hex。
/// 与 `block::GroupOf(bid)` 同一算法、同一 bid 文本（`block::BlockKey::ToBid()` 格式）。
UVPP_API std::string BlockGroupHex(const Digest& file_id_sha256, std::uint32_t block_id);

/// 租约 ZSET 的 member：`<64 位小写 hex file_id_sha256>.<block_id>`（与 `bid` 同形）。
UVPP_API std::string LeaseMember(const Digest& file_id_sha256, std::uint32_t block_id);

/// 反解 `LeaseMember`（清扫时由 member 反推 group）。严格：64 位小写 hex + `.` + 无前导零十进制。
UVPP_API Result<std::pair<Digest, std::uint32_t>> ParseLeaseMember(std::string_view member);

UVPP_API std::string BlockSetKey(std::string_view key_prefix, std::string_view group_hex);
UVPP_API std::string FileIndexKey(std::string_view key_prefix, std::string_view file_hex);
UVPP_API std::string LeaseKey(std::string_view key_prefix, std::string_view node_id);
UVPP_API std::string MissKey(std::string_view key_prefix, std::string_view file_hex);

// ---------------------------------------------------------------------------
// 打分（纯函数，全整数，跨平台一致）
// ---------------------------------------------------------------------------

/// 节点画像（来自 `node_load` 表 / registry）。缺省值 = 没报过。
struct UVPP_API NodeProfile {
  std::uint32_t load = 0;      ///< 0（闲）..1000（满）
  std::uint32_t priority = 0;  ///< 越大越优先
  std::uint32_t weight = 0;    ///< 容量权重（只作稳定 tie-break 之外的展示字段）
  std::uint32_t heat = 0;      ///< 热度权重提示 0..1000（S4 回写；S3 可由调用方填）
  std::string zone;
};

struct UVPP_API CandidateWeights {
  std::uint32_t rtt = 4;
  std::uint32_t load = 2;
  std::uint32_t zone = 3;
  std::uint32_t heat = 1;
  std::uint32_t priority = 2;
};

struct UVPP_API CandidateView {
  std::string node_id;
  std::uint32_t rtt_us = kUnknownRtt;  ///< 没样本 = `kUnknownRtt`（0 分，不抢占）
  std::uint32_t load = 0;
  std::uint32_t heat = 0;
  std::uint32_t priority = 0;
  bool same_zone = false;
};

/// 0..1000 的桶求和：`score = Σ bucket_i * w_i`。
/// * rtt：`max(0, (500 ms - rtt)/500)`，≥500 ms 或未知得 0；
/// * load：`1000 - min(load, 1000)`；
/// * zone：同 zone 得 1000；
/// * heat：`min(heat, 1000)`；
/// * priority：`min(priority, 1000)`。
UVPP_API std::uint64_t ScoreCandidate(const CandidateView& view, const CandidateWeights& weights = {});

/// 排序：score 降序 → priority 降序 → rtt 升序（未知排最后）→ load 升序 → node_id 升序。
/// 最后的 `node_id` 是稳定终判：同分节点的顺序两次查询必须一致。
UVPP_API void RankCandidates(std::vector<CandidateView>* candidates,
                             const CandidateWeights& weights = {});

// ---------------------------------------------------------------------------
// 介质端口
// ---------------------------------------------------------------------------

/// 一条副本（权威形状）。
struct UVPP_API ReplicaRecord {
  Digest file_id_sha256{};
  std::uint32_t block_id = 0;
  std::string node_id;
  Digest block_sha256{};
  BlockHashAlgo hash_algo = BlockHashAlgo::kSha256;
  std::uint64_t block_length = 0;
  std::uint64_t lease_expire_unix_ms = 0;
};

struct UVPP_API FileStatRecord {
  Digest file_id_sha256{};
  std::uint64_t total_size = 0;
  std::uint32_t block_count = 0;
};

/// 权威存储端口（PG 或内存）。
class UVPP_API IndexStore {
 public:
  virtual ~IndexStore() = default;

  /// 一个事务里 upsert `file_stat` 与全部 `replicas`。幂等。
  virtual Task<Result<void>> UpsertFile(const FileStatRecord& file,
                                        std::span<const ReplicaRecord> replicas) = 0;
  /// 删除某节点在某文件上的副本（`block_ids` 空 = 全部）。返回删除行数。
  virtual Task<Result<std::size_t>> DeleteReplicas(const Digest& file_id_sha256,
                                                   std::string_view node_id,
                                                   std::span<const std::uint32_t> block_ids) = 0;
  /// 读副本，`block_ids` 空 = 该文件全部块。**包含已过期行**：调用方按 now 过滤。
  virtual Task<Result<std::vector<ReplicaRecord>>> Replicas(
      const Digest& file_id_sha256, std::span<const std::uint32_t> block_ids) = 0;
  /// 文件统计；文件不存在返回 `nullopt`。
  virtual Task<Result<std::optional<FileStatRecord>>> FileStat(const Digest& file_id_sha256) = 0;
  /// 删掉租约已过期的副本行（每日任务）。返回删除行数。
  virtual Task<Result<std::size_t>> DeleteExpired(std::uint64_t now_unix_ms, std::size_t limit) = 0;
  /// 抽样文件（repair 用），最多 `limit` 个。
  virtual Task<Result<std::vector<Digest>>> SampleFiles(std::size_t limit) = 0;
  /// 批量读节点画像；未知节点返回默认画像（`load = 0`、空 zone）。
  virtual Task<Result<std::vector<NodeProfile>>> LoadProfiles(
      std::span<const std::string> node_ids) = 0;
};

/// 投影的一条（已通过校验的块）。
struct UVPP_API ProjectItem {
  std::uint32_t block_id = 0;
  std::string group_hex;
};

/// Redis 投影端口（`idx:*`）。所有方法都可能失败——调用方一律只降级、不报错。
class UVPP_API IndexCache {
 public:
  virtual ~IndexCache() = default;

  /// `SADD b:{group} node` + `HSET bf:{file} block->group` + `ZADD lease:{node} expire bid`；
  /// `bf:{file}` 的 TTL 由 `file_index_ttl_ms` 给。
  virtual Task<Result<void>> Project(std::string_view node_id, const Digest& file,
                                     std::span<const ProjectItem> items,
                                     std::uint64_t lease_expire_unix_ms,
                                     std::uint32_t file_index_ttl_ms,
                                     std::uint64_t now_unix_ms) = 0;
  /// `SREM b:{group} node` + `ZREM lease:{node} bid`（withdraw / 清扫）。
  virtual Task<Result<void>> Remove(std::string_view node_id, const Digest& file,
                                    std::span<const std::uint32_t> block_ids) = 0;
  /// 读 `bf:{file}`：`block_id -> group_hex`。`now` 超过 TTL 视为未命中（返回空）。
  virtual Task<Result<std::vector<std::pair<std::uint32_t, std::string>>>> BlockGroups(
      const Digest& file, std::uint64_t now_unix_ms) = 0;
  /// 读 `b:{group}` 的节点集合。
  virtual Task<Result<std::vector<std::string>>> GroupNodes(std::string_view group_hex) = 0;
  /// 读 `lease:{node}` 里某 bid 的分数（到期 Unix 毫秒）。
  virtual Task<Result<std::optional<std::uint64_t>>> LeaseExpire(std::string_view node_id,
                                                                 const Digest& file,
                                                                 std::uint32_t block_id) = 0;
  /// 负缓存写入（TTL = `ttl_ms`）。
  virtual Task<Result<void>> MarkMiss(const Digest& file, std::uint32_t ttl_ms,
                                      std::uint64_t now_unix_ms) = 0;
  virtual Task<Result<bool>> IsMiss(const Digest& file, std::uint64_t now_unix_ms) = 0;
  /// 清 `lease:{node}` 里 `score <= now` 的成员（每批 `batch`），同时 `SREM` 对应 group 集合。
  /// 返回清理条数。
  virtual Task<Result<std::size_t>> SweepExpired(std::string_view node_id,
                                                 std::uint64_t now_unix_ms, std::size_t batch) = 0;
};

/// 节点租约端口：announce 前问"这个节点还活着吗"。适配 `registry::Registry` 见 `index_registry.h`。
class UVPP_API NodeLeasePort {
 public:
  virtual ~NodeLeasePort() = default;
  virtual Task<Result<bool>> IsAlive(std::string_view node_id) = 0;
};

// ---------------------------------------------------------------------------
// 配置
// ---------------------------------------------------------------------------

struct UVPP_API IndexOptions {
  /// `AnnounceRequest::lease_expire_unix_ms == 0` 时的默认租约（毫秒）。
  std::uint32_t default_lease_ms = 60 * 1000;
  /// 票据有效期（秒）。
  std::uint32_t ticket_ttl_sec = 60;
  /// 无投影时 Lookup 的块数上限之外的兜底上限（`block_ids` 为空时按 file 全块，超过报错）。
  std::uint32_t max_lookup_blocks = kMaxLookupBlocks;
  /// 候选倍数（`need * candidate_factor`，上限 `kCandidateFactor`）。
  std::uint32_t candidate_factor = kCandidateFactor;
  /// 负缓存 TTL。
  std::uint32_t miss_ttl_ms = kMissCacheTtlMs;
  /// 回填投影的 TTL 上限。
  std::uint32_t file_index_ttl_max_ms = kFileIndexTtlMaxMs;
  /// 投影修补阈值（‰）。
  std::uint32_t repair_threshold_permille = kRepairThresholdPermille;
  /// 键前缀。键形如 `<key_prefix>:b:<group>`。
  std::string key_prefix = "uvpp:index";
  CandidateWeights weights{};

  Result<void> Validate() const;
};

// ---------------------------------------------------------------------------
// 服务
// ---------------------------------------------------------------------------

class UVPP_API IndexService {
 public:
  virtual ~IndexService() = default;

  /// 节点宣告自己持有的块。校验失败逐块回 `rejected[]`；整请求错误只有：
  /// `UV_EINVAL`（空 node_id / total_size=0 / 显式租约已过期 / 空 file 摘要）、
  /// `UV_EMSGSIZE`（块数 > 512）、`UV_EPERM`（`NodeLeasePort` 说节点不在租约内）、
  /// 以及权威写失败的错误码。
  virtual Task<Result<AnnounceResult>> Announce(const AnnounceRequest& request) = 0;

  /// 节点撤回副本。返回被删的副本行数。
  virtual Task<Result<std::size_t>> Withdraw(const WithdrawRequest& request) = 0;

  /// 查询某文件的块候选。`UV_ENOENT` = 权威里没有这个文件（且投影未命中）。
  virtual Task<Result<LookupResult>> Lookup(const LookupRequest& request) = 0;

  /// 按节点清扫过期投影成员（单写者按 `lease:{node}` 的 ZSET 范围扫）。返回清理条数。
  virtual Task<Result<std::size_t>> SweepExpiredLeases(std::string_view node_id,
                                                       std::uint64_t now_unix_ms,
                                                       std::size_t batch = 200) = 0;

  /// 抽样对比投影与权威；不一致的文件整份重投影；差异比例超阈值置 `threshold_exceeded`。
  /// 无投影时返回 `UV_EINVAL`。
  virtual Task<Result<RepairReport>> Repair(std::size_t sample_size, std::uint64_t now_unix_ms) = 0;

  virtual IndexStats Stats() const = 0;
};

/// 构造参数（可空项表示"这一层没接"）。
struct UVPP_API IndexServiceDeps {
  std::shared_ptr<IndexStore> store;
  std::shared_ptr<IndexCache> cache;           ///< 空 = 无投影，每次 Lookup 回源
  std::shared_ptr<NodeLeasePort> node_lease;   ///< 空 = 不校验注册租约
  std::shared_ptr<TicketSignerPort> signer;    ///< 空 = 不签票据
  IndexOptions options;
};

UVPP_API Result<std::shared_ptr<IndexService>> CreateIndexService(IndexServiceDeps deps);

/// 单进程内存实现：内存权威 + 内存投影 + 默认选项（测试与嵌入用）。
UVPP_API Result<std::shared_ptr<IndexService>> CreateInMemoryIndex(IndexOptions options = {});

// ---------------------------------------------------------------------------
// 内存介质实现（测试与嵌入；也是 PG/Redis 路径的语义参照）
// ---------------------------------------------------------------------------

class UVPP_API MemoryIndexStore final : public IndexStore {
 public:
  MemoryIndexStore() = default;

  Task<Result<void>> UpsertFile(const FileStatRecord& file,
                                std::span<const ReplicaRecord> replicas) override;
  Task<Result<std::size_t>> DeleteReplicas(const Digest& file_id_sha256, std::string_view node_id,
                                           std::span<const std::uint32_t> block_ids) override;
  Task<Result<std::vector<ReplicaRecord>>> Replicas(
      const Digest& file_id_sha256, std::span<const std::uint32_t> block_ids) override;
  Task<Result<std::optional<FileStatRecord>>> FileStat(const Digest& file_id_sha256) override;
  Task<Result<std::size_t>> DeleteExpired(std::uint64_t now_unix_ms, std::size_t limit) override;
  Task<Result<std::vector<Digest>>> SampleFiles(std::size_t limit) override;
  Task<Result<std::vector<NodeProfile>>> LoadProfiles(
      std::span<const std::string> node_ids) override;

  /// 测试/嵌入：设置（或覆盖）节点画像。
  void SetProfile(std::string node_id, NodeProfile profile);

 private:
  struct FileState {
    FileStatRecord stat;
    /// (node_id, block_id) -> record
    std::vector<ReplicaRecord> replicas;
  };
  std::vector<FileState> files_;
  std::vector<std::pair<std::string, NodeProfile>> profiles_;
};

class UVPP_API MemoryIndexCache final : public IndexCache {
 public:
  MemoryIndexCache() = default;

  Task<Result<void>> Project(std::string_view node_id, const Digest& file,
                             std::span<const ProjectItem> items,
                             std::uint64_t lease_expire_unix_ms,
                             std::uint32_t file_index_ttl_ms,
                             std::uint64_t now_unix_ms) override;
  Task<Result<void>> Remove(std::string_view node_id, const Digest& file,
                            std::span<const std::uint32_t> block_ids) override;
  Task<Result<std::vector<std::pair<std::uint32_t, std::string>>>> BlockGroups(
      const Digest& file, std::uint64_t now_unix_ms) override;
  Task<Result<std::vector<std::string>>> GroupNodes(std::string_view group_hex) override;
  Task<Result<std::optional<std::uint64_t>>> LeaseExpire(std::string_view node_id,
                                                         const Digest& file,
                                                         std::uint32_t block_id) override;
  Task<Result<void>> MarkMiss(const Digest& file, std::uint32_t ttl_ms,
                              std::uint64_t now_unix_ms) override;
  Task<Result<bool>> IsMiss(const Digest& file, std::uint64_t now_unix_ms) override;
  Task<Result<std::size_t>> SweepExpired(std::string_view node_id, std::uint64_t now_unix_ms,
                                         std::size_t batch) override;

  /// 测试：模拟"投影整个没了"（Redis 清空）。
  void Clear();

 private:
  struct FileIndex {
    std::vector<std::pair<std::uint32_t, std::string>> blocks;
    std::uint64_t expire_at = 0;
  };
  std::vector<std::pair<std::string, std::vector<std::string>>> block_sets_;
  std::vector<std::pair<Digest, FileIndex>> file_index_;
  /// node_id -> (bid -> expire_ms)
  std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::uint64_t>>>> leases_;
  std::vector<std::pair<Digest, std::uint64_t>> miss_;
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp