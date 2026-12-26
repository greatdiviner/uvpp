// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_RESOURCE_CATALOG_H_
#define UVPP_PCDN_RESOURCE_CATALOG_H_

/// @file catalog.h
/// @brief 权威资源目录（任务书 §5、T3）：`ResourceCatalog` 接口 + 内存实现 + PostgreSQL 实现。
///
/// 分工是这份头文件最重要的约定：
///
/// * **PostgreSQL 是权威**。`file_id`、原始 `source_url`（含 query）、部署任务、
///   投票历史、副本状态只在这里。Redis 丢了可以从这里重建，反过来不行。
/// * 原始 URL **只出现在 `resource_catalog.source_url` 一列**。block 表里没有 URL，
///   副本表里也没有——这不是洁癖：一旦 URL 有第二份拷贝，Redis 明文扫描用例就守不住了。
/// * `source_url` 之所以必须完整保留，是因为 `file_id` 里既没有 scheme 也没有 query
///   （§2.2 的归一化把它们都丢了），而回源下载恰恰需要这两样。
///
/// 本库**不带** libpq：`uvpp` core 不实现 PCDN 业务，PG 客户端按 `PLAN-PCDN` §7.4-9
/// 独立交付（最小集：二进制参数、单语句、无游标服务端、TLS）。这里只钉住
/// "语句文本 + 文本格式参数 → 文本格式行"的契约，于是 SQL、映射与重建算法
/// 都能在没有数据库的环境里被验证。
///
/// 内存实现存在的唯一理由是本地测试与 MVP。它丢数据：进程重启即失去 source URL、
/// 部署任务与投票历史，只能重新接入资源。**不能当生产持久化**（§7.5-5）。

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/layout.h>
#include <uvpp/pcdn/resource/redis_index.h>

namespace uvpp {
namespace pcdn {
namespace resource {

// ---------------------------------------------------------------------------
// 行模型（与 §5 的表一一对应）
// ---------------------------------------------------------------------------

/// `resource_catalog` 一行。
struct UVPP_API CatalogEntry {
  Digest file_id_sha256{};        ///< 主键
  std::string file_id;         ///< 审计与接入查询用，**不写 Redis**
  std::string source_url;      ///< 完整回源 URL，含必要 query
  std::uint64_t total_size = 0;
  std::uint64_t block_size = kBlockSize;
  std::uint64_t piece_size = kPieceSize;
  std::uint64_t block_count = 0;
  FileStatus status = FileStatus::kPending;
  std::optional<std::uint64_t> created_at;  ///< Unix 秒
  std::optional<std::uint64_t> updated_at;
};

/// 资源接入的输入。`total_size` 必须来自源站探测（§6.1），不能由调用方瞎填。
struct UVPP_API ResourceRegistration {
  std::string source_url;
  std::uint64_t total_size = 0;
};

/// 一次接入的结果：新接入还是命中已有条目。
struct UVPP_API RegistrationResult {
  CatalogEntry entry;
  bool created = false;  ///< false = 同 `file_id_sha256` 已存在，本次只更新大小/URL
};

/// `block_index_authority` 一行。
struct UVPP_API BlockAuthority {
  Digest file_id_sha256{};
  std::uint32_t block_id = 0;
  Digest block_sha256{};       ///< 落盘原始字节的 SHA-256（§7.4-6）
  std::uint64_t total_size = 0;
  std::uint64_t block_length = 0;  ///< PG 里显式存；Redis 侧由布局算，不存
  BlockStatus status = BlockStatus::kPendingVerification;
  std::optional<std::uint64_t> confirmed_at;
  std::optional<std::uint64_t> created_at;
  std::optional<std::uint64_t> updated_at;
};

/// `deployment_task` 一行。`task_id` 是 32 字节随机标识，按原始字节存。
struct UVPP_API DeployTaskRow {
  std::string task_id;
  Digest file_id_sha256{};
  std::uint32_t block_id = 0;
  std::string source_url;
  FileStatus status = FileStatus::kDeploying;
  std::optional<std::uint64_t> created_at;
  std::optional<std::uint64_t> updated_at;
};

/// `block_vote` 一行。
struct UVPP_API VoteRow {
  std::string task_id;
  Digest file_id_sha256{};
  std::uint32_t block_id = 0;
  std::string node_id;
  Digest reported_hash{};
  std::uint64_t actual_length = 0;
  std::optional<std::uint64_t> created_at;
};

/// `block_replica` 一行。
struct UVPP_API ReplicaRow {
  Digest file_id_sha256{};
  std::uint32_t block_id = 0;
  std::string node_id;
  std::string endpoint_ref;
  ReplicaState state = ReplicaState::kUnknown;
  std::optional<Digest> reported_hash;
  std::optional<std::uint64_t> last_report_at;
  std::optional<std::uint32_t> load;
  std::optional<std::uint32_t> weight;
};

/// `block_vote` 的唯一约束是 `(task_id, node_id)`：重复上报返回 `false`，
/// 不覆盖历史投票——投票一旦可被覆盖，"多数表决"就成了"最后一次上报说了算"。
struct UVPP_API VoteInsert {
  bool inserted = false;  ///< false = 该节点已为该任务投过票，本次忽略
};

// ---------------------------------------------------------------------------
// 接口
// ---------------------------------------------------------------------------

/// 权威资源目录。
///
/// 所有方法都是协程：PG 调用必须异步（§7.4-9 禁止在主 IO 路径同步阻塞数据库）。
class UVPP_API ResourceCatalog {
 public:
  virtual ~ResourceCatalog();
  ResourceCatalog(const ResourceCatalog&) = delete;
  ResourceCatalog& operator=(const ResourceCatalog&) = delete;

  /// 资源接入：输入完整 source URL 与探测到的大小，返回 `file_id_sha256`。
  ///
  /// 同一 `file_id_sha256` 再次接入不报错也不产生第二行：只刷新 `total_size` / `source_url`
  /// 与 `updated_at`（签名 URL 会变，这正是要把 URL 留在 PG 的原因）。
  /// `total_size` 变小是不可接受的（同一个 `file_id` 指向了不同长度的内容）→ `UV_EINVAL`。
  virtual Task<Result<RegistrationResult>> RegisterResource(ResourceRegistration registration,
                                                            std::uint64_t now) = 0;
  virtual Task<Result<std::optional<CatalogEntry>>> FindResource(const Digest& file_id_sha256) = 0;
  /// 按 `file_id_sha256` 字节序分页。用于重建索引与运维全量扫描。
  virtual Task<Result<std::vector<CatalogEntry>>> ListResources(std::uint64_t offset,
                                                               std::uint64_t limit) = 0;
  virtual Task<Result<void>> UpdateResourceStatus(const Digest& file_id_sha256, FileStatus status,
                                                  std::uint64_t now) = 0;

  virtual Task<Result<void>> PutBlockAuthority(BlockAuthority authority) = 0;
  virtual Task<Result<std::optional<BlockAuthority>>> GetBlockAuthority(const Digest& file_id_sha256,
                                                                       std::uint32_t block_id) = 0;
  /// 按 `block_id` 升序分页。
  virtual Task<Result<std::vector<BlockAuthority>>> ListBlockAuthority(const Digest& file_id_sha256,
                                                                      std::uint64_t offset,
                                                                      std::uint64_t limit) = 0;

  virtual Task<Result<void>> PutDeployTask(DeployTaskRow task) = 0;
  virtual Task<Result<std::optional<DeployTaskRow>>> GetDeployTask(
      std::string_view task_id) = 0;
  virtual Task<Result<void>> UpdateDeployTaskStatus(std::string_view task_id, FileStatus status,
                                                   std::uint64_t now) = 0;

  virtual Task<Result<VoteInsert>> RecordVote(VoteRow vote) = 0;
  virtual Task<Result<std::vector<VoteRow>>> ListVotes(std::string_view task_id) = 0;

  virtual Task<Result<void>> PutReplica(ReplicaRow replica) = 0;
  virtual Task<Result<std::vector<ReplicaRow>>> ListReplicas(const Digest& file_id_sha256,
                                                            std::uint32_t block_id) = 0;
  virtual Task<Result<void>> DeleteReplica(const Digest& file_id_sha256, std::uint32_t block_id,
                                           std::string_view node_id) = 0;

 protected:
  ResourceCatalog() = default;
};

// ---------------------------------------------------------------------------
// 内存实现（仅本地测试 / MVP）
// ---------------------------------------------------------------------------

/// 全内存目录。**丢数据**：`source_url`、部署任务、投票历史只在进程内。
class UVPP_API MemoryCatalog : public ResourceCatalog {
 public:
  MemoryCatalog();
  ~MemoryCatalog() override;

  Task<Result<RegistrationResult>> RegisterResource(ResourceRegistration registration,
                                                    std::uint64_t now) override;
  Task<Result<std::optional<CatalogEntry>>> FindResource(const Digest& file_id_sha256) override;
  Task<Result<std::vector<CatalogEntry>>> ListResources(std::uint64_t offset,
                                                        std::uint64_t limit) override;
  Task<Result<void>> UpdateResourceStatus(const Digest& file_id_sha256, FileStatus status,
                                          std::uint64_t now) override;

  Task<Result<void>> PutBlockAuthority(BlockAuthority authority) override;
  Task<Result<std::optional<BlockAuthority>>> GetBlockAuthority(const Digest& file_id_sha256,
                                                                std::uint32_t block_id) override;
  Task<Result<std::vector<BlockAuthority>>> ListBlockAuthority(const Digest& file_id_sha256,
                                                               std::uint64_t offset,
                                                               std::uint64_t limit) override;

  Task<Result<void>> PutDeployTask(DeployTaskRow task) override;
  Task<Result<std::optional<DeployTaskRow>>> GetDeployTask(std::string_view task_id) override;
  Task<Result<void>> UpdateDeployTaskStatus(std::string_view task_id, FileStatus status,
                                            std::uint64_t now) override;

  Task<Result<VoteInsert>> RecordVote(VoteRow vote) override;
  Task<Result<std::vector<VoteRow>>> ListVotes(std::string_view task_id) override;

  Task<Result<void>> PutReplica(ReplicaRow replica) override;
  Task<Result<std::vector<ReplicaRow>>> ListReplicas(const Digest& file_id_sha256,
                                                     std::uint32_t block_id) override;
  Task<Result<void>> DeleteReplica(const Digest& file_id_sha256, std::uint32_t block_id,
                                   std::string_view node_id) override;

  std::size_t resource_count() const noexcept { return resources_.size(); }

 private:
  using Key = std::string;  ///< 32 字节 digest 的原始字节
  std::map<Key, CatalogEntry> resources_;
  std::map<std::pair<Key, std::uint32_t>, BlockAuthority> blocks_;
  std::map<std::string, DeployTaskRow> tasks_;
  std::map<std::string, std::vector<VoteRow>> votes_;
  std::map<std::pair<Key, std::uint32_t>, std::map<std::string, ReplicaRow>> replicas_;
};

// ---------------------------------------------------------------------------
// PostgreSQL 实现
// ---------------------------------------------------------------------------

/// 一行查询结果：每个字段是文本格式（PG 默认），`nullopt` = SQL NULL。
struct UVPP_API PgResult {
  std::vector<std::vector<std::optional<std::string>>> rows;
  std::string command_tag;         ///< `INSERT 0 1` / `SELECT 2` / ...
  std::uint64_t affected_rows = 0; ///< 从 `command_tag` 尾部解析
  bool HasRows() const noexcept { return !rows.empty(); }
};

/// PG 执行口。参数是**文本格式**加显式类型转换（`$1::bytea`），
/// 因为二进制参数格式在 libpq 里要走 `PQexecParams` 的 format 数组，
/// 把它写进接口会让假实现（测试）必须懂二进制编码。
class UVPP_API PgCommandPort {
 public:
  virtual ~PgCommandPort();
  PgCommandPort(const PgCommandPort&) = delete;
  PgCommandPort& operator=(const PgCommandPort&) = delete;

  /// 单条参数化语句，不带结果游标（§7.4-9 的最小集）。
  virtual Task<Result<PgResult>> Query(std::string_view sql,
                                       std::span<const std::string_view> params) = 0;

 protected:
  PgCommandPort() = default;
};

/// §5.1–§5.3 的建表语句 + 重建/分页需要的索引。幂等（`IF NOT EXISTS`）。
UVPP_API std::string_view PgSchemaSql();

/// bytea 文本格式（`\x` + 小写十六进制）。`nullopt` 用 SQL NULL 表示，不走这个函数。
UVPP_API std::string PgEncodeBytea(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> PgEncodeBytea(const Digest& digest);
/// 解析 `\x...`（也接受 32 字节原始字节，便于假实现直接返回二进制）。
UVPP_API Result<std::string> PgDecodeBytea(std::string_view text);
UVPP_API Result<Digest> PgDecodeDigest(std::string_view text);

class UVPP_API PgCatalog : public ResourceCatalog {
 public:
  explicit PgCatalog(PgCommandPort& port);
  ~PgCatalog() override;

  Task<Result<RegistrationResult>> RegisterResource(ResourceRegistration registration,
                                                    std::uint64_t now) override;
  Task<Result<std::optional<CatalogEntry>>> FindResource(const Digest& file_id_sha256) override;
  Task<Result<std::vector<CatalogEntry>>> ListResources(std::uint64_t offset,
                                                        std::uint64_t limit) override;
  Task<Result<void>> UpdateResourceStatus(const Digest& file_id_sha256, FileStatus status,
                                          std::uint64_t now) override;

  Task<Result<void>> PutBlockAuthority(BlockAuthority authority) override;
  Task<Result<std::optional<BlockAuthority>>> GetBlockAuthority(const Digest& file_id_sha256,
                                                                std::uint32_t block_id) override;
  Task<Result<std::vector<BlockAuthority>>> ListBlockAuthority(const Digest& file_id_sha256,
                                                               std::uint64_t offset,
                                                               std::uint64_t limit) override;

  Task<Result<void>> PutDeployTask(DeployTaskRow task) override;
  Task<Result<std::optional<DeployTaskRow>>> GetDeployTask(std::string_view task_id) override;
  Task<Result<void>> UpdateDeployTaskStatus(std::string_view task_id, FileStatus status,
                                            std::uint64_t now) override;

  Task<Result<VoteInsert>> RecordVote(VoteRow vote) override;
  Task<Result<std::vector<VoteRow>>> ListVotes(std::string_view task_id) override;

  Task<Result<void>> PutReplica(ReplicaRow replica) override;
  Task<Result<std::vector<ReplicaRow>>> ListReplicas(const Digest& file_id_sha256,
                                                     std::uint32_t block_id) override;
  Task<Result<void>> DeleteReplica(const Digest& file_id_sha256, std::uint32_t block_id,
                                   std::string_view node_id) override;

 private:
  PgCommandPort& port_;
};

// ---------------------------------------------------------------------------
// 从权威目录重建 Redis 索引
// ---------------------------------------------------------------------------

struct UVPP_API RebuildOptions {
  std::uint64_t resources_per_page = 32;
  std::uint64_t blocks_per_page = 256;
  /// true = 先 `DeleteFile` 再写（用于"Redis 被清空/串味"后的彻底重建）。
  bool purge_first = false;
  /// 只重建这些状态的文件；默认只重建 ready/partial（deploying 的写了也会被短 TTL 收掉）。
  bool include_in_progress = false;
};

struct UVPP_API RebuildReport {
  std::uint64_t resources = 0;
  std::uint64_t pages = 0;
  std::uint64_t blocks_written = 0;
  std::uint64_t blocks_skipped_no_hash = 0;  ///< 权威表里 hash 为空（不该出现）→ 跳过
  std::uint64_t replicas_attached = 0;
};

/// 按权威目录重建 Redis 索引：`resource_catalog` → `file-meta`，`block_index_authority`
/// + `block_replica` → block value。
///
/// 不做的事（刻意的）：
/// * 不猜 `block_sha256`：权威表里没有就跳过并计数，绝不用"全零哈希"顶替。
/// * 不给 `deploying` 之前的条目写长 TTL：状态不是 ready/partial 的按短 TTL 写。
/// * 不在重建时改权威表：这是单向的 PG → Redis，失败只影响缓存。
UVPP_API Task<Result<RebuildReport>> RebuildRedisIndex(ResourceCatalog& catalog, RedisIndex& index,
                                                       RebuildOptions options);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_PCDN_RESOURCE_CATALOG_H_
