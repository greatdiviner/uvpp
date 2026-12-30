// uvpp - pcdn::resource::PgIndexStore：资源索引的权威存储（PostgreSQL）。
//
// SPDX-License-Identifier: MIT
//
// 表（`docs/sql/0002_pcdn_services.sql` 的 S3 部分 + 0001 的 `block_replica`）：
//
//   file_stat(file_id_sha256 pk, total_size, block_count, created_at, updated_at)
//   block_replica(... , lease_expire, block_sha256, hash_algo, block_length)
//   node_load(node_id pk, zone, load, priority, weight, heat, updated_at)
//
// 三条与语义层对齐的硬约束：
//   1. `UpsertFile` 把 `file_stat` 与全部副本行放在**一个事务**里：一次 announce
//      要么整份可见，要么一行都不可见。
//   2. 副本行复用 0001 的 `block_replica`（同主键），announce **不覆写**目录侧的
//      `endpoint_ref` 与其它列——索引与目录在同一张表上各管各的列。
//   3. `lease_expire IS NULL`（目录侧写入、没有租约）的行读路径按"不在租"过滤，
//      绝不能被当成永不过期。
//
// 只在 `UVPP_HAS_POSTGRES=1` 时可见/编译。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/index_service.h>
#include <uvpp/store/postgres/pg_pool.h>

#include <span>
#include <string_view>

namespace uvpp {
namespace pcdn {
namespace resource {

class UVPP_API PgIndexStore final : public IndexStore {
 public:
  explicit PgIndexStore(store::postgres::Pool& pool) noexcept : pool_(pool) {}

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

 private:
  store::postgres::Pool& pool_;
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES