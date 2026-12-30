// uvpp - config::PostgresConfigStore：配置中心的权威存储（PG）。
//
// SPDX-License-Identifier: MIT
//
// 表（`docs/sql/0002_pcdn_services.sql` 的 S2 部分）：
//
//   config_release(ns, revision, note, updated_by, created_at)   -- revision 分配器 + 审计
//   config_doc(ns, key, revision, doc jsonb, schema_ver, updated_by, pk(ns,key,revision))
//   config_doc_tombstone(ns, key, revision, pk(ns,key,revision)) -- 删除也是追加
//   config_override(ns, key, selector, doc, schema_ver, revision, pk(ns,key))
//
// **两处与规划文本不同的地方，都是被"回滚必须可审计"逼出来的**：
//
// 1. 删除写成 tombstone 行，而不是 `DELETE FROM config_doc`。否则 `Rollback(ns, r)`
//    无法重建 r 时点的全集（被删掉的键已经没有历史行）。
// 2. `selector` 存行式文本而不是 jsonb：库不带 JSON 解析器，把选择器塞进 jsonb 只会
//    让读路径还得再引一个解析器。行式 `node_ids=a,b` 与 registry 的记录编码同构。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/task.h>
#include <uvpp/config/config.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/core/export.h>
#include <uvpp/store/postgres/pg_pool.h>

#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace config {

/// `ConfigStore` 的 PG 实现。`Append` / `Remove` 各在**一个事务**里写 release 行
/// 与全部内容行：读者要么看到旧 revision 的全集，要么看到新 revision 的全集。
class UVPP_API PgConfigStore final : public ConfigStore {
 public:
  explicit PgConfigStore(store::postgres::Pool& pool) noexcept : pool_(pool) {}

  Task<Result<std::uint64_t>> Append(std::string_view ns,
                                     std::span<const ConfigEntry> entries,
                                     const PublishOptions& options) override;
  Task<Result<std::uint64_t>> Remove(std::string_view ns, std::span<const std::string> keys,
                                     const PublishOptions& options) override;
  Task<Result<std::uint64_t>> Replace(std::string_view ns, std::span<const ConfigEntry> entries,
                                      std::span<const std::string> removed,
                                      const PublishOptions& options) override;
  Task<Result<std::uint64_t>> CurrentRevision(std::string_view ns) override;
  Task<Result<std::vector<ConfigEntry>>> Since(std::string_view ns, std::uint64_t since_revision,
                                               std::size_t limit) override;
  Task<Result<std::optional<ConfigEntry>>> Latest(std::string_view ns,
                                                  std::string_view key) override;
  Task<Result<std::vector<ConfigEntry>>> At(std::string_view ns, std::uint64_t revision) override;
  Task<Result<std::vector<std::string>>> Namespaces() override;
  Task<Result<void>> PutOverride(const ConfigOverride& override) override;
  Task<Result<void>> RemoveOverride(std::string_view ns, std::string_view key) override;
  Task<Result<std::vector<ConfigOverride>>> ListOverrides(std::string_view ns) override;

 private:
  Task<Result<std::uint64_t>> StartRelease(store::postgres::Transaction& tx, std::string_view ns,
                                           const PublishOptions& options);

  store::postgres::Pool& pool_;
};

/// 生产形态：PG 权威 + 语义层。Redis 缓存/通知由 `redis_cache.h` 单独叠加，
/// 拿不到 Redis 时只是少了快路径，不影响正确性。
UVPP_API Result<std::shared_ptr<ConfigService>> CreatePostgresConfig(
    store::postgres::Pool& pool);

}  // namespace config
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES
