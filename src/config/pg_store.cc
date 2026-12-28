// uvpp - config::PgConfigStore 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/config/pg_store.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/config/options.h>

#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace config {
namespace {

using store::postgres::Param;
using store::postgres::Query;
using store::postgres::QueryResult;
using store::postgres::Transaction;

bool IsDigits(std::string_view text) {
  if (text.empty()) return false;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return false;
  }
  return true;
}

ConfigEntry EntryFromRow(std::int64_t revision, std::string_view key, std::string_view doc,
                         std::string_view schema_ver) {
  ConfigEntry entry;
  entry.key.assign(key);
  entry.doc.assign(doc);
  entry.revision = static_cast<std::uint64_t>(revision);
  entry.schema_ver = IsDigits(schema_ver) ? static_cast<std::uint32_t>(std::stoul(std::string(schema_ver)))
                                          : 1u;
  return entry;
}

}  // namespace

Task<Result<std::uint64_t>> PgConfigStore::StartRelease(Transaction& tx, std::string_view ns,
                                                        const PublishOptions& options) {
  // `INSERT ... SELECT` 在一条语句里完成"读当前最大值 + 分配下一个"，依赖
  // `config_release` 上的 (ns, revision) 主键与行锁：并发发布时后到者会阻塞在
  // 同一条索引记录上，因此 revision 不会撞号。
  static constexpr std::string_view kSql =
      "INSERT INTO config_release(ns, revision, note, updated_by)"
      " SELECT $1::text, COALESCE(MAX(revision), 0) + 1, $2::text, $3::text"
      " FROM config_release WHERE ns = $1::text RETURNING revision";
  const Param params[] = {Param::Text(ns), Param::Text(options.note),
                          Param::Text(options.updated_by)};
  auto query = Query::Make(kSql, params);
  if (!query) co_return Error(query.error());
  auto result = co_await tx.Execute(query.value());
  if (!result) co_return Error(result.error());
  const auto& set = result.value().Single();
  if (set.rows() == 0) co_return Error(UV_EIO);
  co_return static_cast<std::uint64_t>(set.At(0, 0).AsInt());
}

Task<Result<std::uint64_t>> PgConfigStore::Append(std::string_view ns,
                                                 std::span<const ConfigEntry> entries,
                                                 const PublishOptions& options) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  auto revision = co_await StartRelease(tx.value(), ns, options);
  if (!revision) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(revision.error());
  }

  static constexpr std::string_view kInsert =
      "INSERT INTO config_doc(ns, key, revision, doc, schema_ver, updated_by)"
      " VALUES ($1::text, $2::text, $3::bigint, $4::jsonb, $5::int, $6::text)";
  for (const auto& entry : entries) {
    const Param params[] = {Param::Text(ns), Param::Text(entry.key),
                            Param::Int(static_cast<std::int64_t>(revision.value())),
                            Param::Json(entry.doc),
                            Param::Int(static_cast<std::int64_t>(entry.schema_ver)),
                            Param::Text(options.updated_by)};
    auto query = Query::Make(kInsert, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto inserted = co_await tx.value().Execute(query.value());
    if (!inserted) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(inserted.error());
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return revision.value();
}

Task<Result<std::uint64_t>> PgConfigStore::Remove(std::string_view ns,
                                                 std::span<const std::string> keys,
                                                 const PublishOptions& options) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  auto revision = co_await StartRelease(tx.value(), ns, options);
  if (!revision) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(revision.error());
  }

  static constexpr std::string_view kTombstone =
      "INSERT INTO config_doc_tombstone(ns, key, revision)"
      " VALUES ($1::text, $2::text, $3::bigint)"
      " ON CONFLICT (ns, key, revision) DO NOTHING";
  for (const auto& key : keys) {
    const Param params[] = {Param::Text(ns), Param::Text(key),
                            Param::Int(static_cast<std::int64_t>(revision.value()))};
    auto query = Query::Make(kTombstone, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto inserted = co_await tx.value().Execute(query.value());
    if (!inserted) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(inserted.error());
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return revision.value();
}

Task<Result<std::uint64_t>> PgConfigStore::Replace(std::string_view ns,
                                                  std::span<const ConfigEntry> entries,
                                                  std::span<const std::string> removed,
                                                  const PublishOptions& options) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  auto revision = co_await StartRelease(tx.value(), ns, options);
  if (!revision) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(revision.error());
  }

  static constexpr std::string_view kInsert =
      "INSERT INTO config_doc(ns, key, revision, doc, schema_ver, updated_by)"
      " VALUES ($1::text, $2::text, $3::bigint, $4::jsonb, $5::int, $6::text)";
  for (const auto& entry : entries) {
    const Param params[] = {Param::Text(ns), Param::Text(entry.key),
                            Param::Int(static_cast<std::int64_t>(revision.value())),
                            Param::Json(entry.doc),
                            Param::Int(static_cast<std::int64_t>(entry.schema_ver)),
                            Param::Text(options.updated_by)};
    auto query = Query::Make(kInsert, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto inserted = co_await tx.value().Execute(query.value());
    if (!inserted) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(inserted.error());
    }
  }

  static constexpr std::string_view kTombstone =
      "INSERT INTO config_doc_tombstone(ns, key, revision)"
      " VALUES ($1::text, $2::text, $3::bigint)"
      " ON CONFLICT (ns, key, revision) DO NOTHING";
  for (const auto& key : removed) {
    const Param params[] = {Param::Text(ns), Param::Text(key),
                            Param::Int(static_cast<std::int64_t>(revision.value()))};
    auto query = Query::Make(kTombstone, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto inserted = co_await tx.value().Execute(query.value());
    if (!inserted) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(inserted.error());
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return revision.value();
}

Task<Result<std::uint64_t>> PgConfigStore::CurrentRevision(std::string_view ns) {
  static constexpr std::string_view kSql =
      "SELECT COALESCE(MAX(revision), 0) FROM config_release WHERE ns = $1::text";
  const Param params[] = {Param::Text(ns)};
  auto query = Query::Make(kSql, params);
  if (!query) co_return Error(query.error());
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto result = co_await lease.value().conn().Execute(query.value());
  auto released = co_await lease.value().Release();
  static_cast<void>(released);
  if (!result) co_return Error(result.error());
  const auto& set = result.value().Single();
  if (set.rows() == 0) co_return std::uint64_t{0};
  co_return static_cast<std::uint64_t>(set.At(0, 0).AsInt());
}

Task<Result<std::vector<ConfigEntry>>> PgConfigStore::Since(std::string_view ns,
                                                            std::uint64_t since_revision,
                                                            std::size_t limit) {
  // 同键取最新版本；tombstone 行把 `doc` 置 NULL，读出来跳过。
  static constexpr std::string_view kSql =
      "SELECT DISTINCT ON (key) key, revision, doc, schema_ver FROM ("
      "  SELECT key, revision, doc, schema_ver FROM config_doc"
      "   WHERE ns = $1::text AND revision > $2::bigint"
      "  UNION ALL"
      "  SELECT key, revision, NULL::text AS doc, 0 AS schema_ver FROM config_doc_tombstone"
      "   WHERE ns = $1::text AND revision > $2::bigint"
      ") rows ORDER BY key, revision DESC LIMIT $3::bigint";
  const Param params[] = {Param::Text(ns), Param::Int(static_cast<std::int64_t>(since_revision)),
                          Param::Int(static_cast<std::int64_t>(limit))};
  auto query = Query::Make(kSql, params);
  if (!query) co_return Error(query.error());
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto result = co_await lease.value().conn().Execute(query.value());
  auto released = co_await lease.value().Release();
  static_cast<void>(released);
  if (!result) co_return Error(result.error());
  const auto& set = result.value().Single();
  std::vector<ConfigEntry> out;
  out.reserve(set.rows());
  for (std::size_t row = 0; row < set.rows(); ++row) {
    const auto doc = set.At(row, 2);
    if (doc.IsNull()) continue;
    auto entry = EntryFromRow(set.At(row, 1).AsInt(), set.At(row, 0).RawText(), doc.RawText(),
                              set.At(row, 3).RawText());
    entry.ns.assign(ns);
    out.push_back(std::move(entry));
  }
  co_return out;
}

Task<Result<std::optional<ConfigEntry>>> PgConfigStore::Latest(std::string_view ns,
                                                              std::string_view key) {
  static constexpr std::string_view kSql =
      "SELECT DISTINCT ON (key) key, revision, doc, schema_ver FROM ("
      "  SELECT key, revision, doc, schema_ver FROM config_doc"
      "   WHERE ns = $1::text AND key = $2::text"
      "  UNION ALL"
      "  SELECT key, revision, NULL::text AS doc, 0 AS schema_ver FROM config_doc_tombstone"
      "   WHERE ns = $1::text AND key = $2::text"
      ") rows ORDER BY key, revision DESC LIMIT 1";
  const Param params[] = {Param::Text(ns), Param::Text(key)};
  auto query = Query::Make(kSql, params);
  if (!query) co_return Error(query.error());
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto result = co_await lease.value().conn().Execute(query.value());
  auto released = co_await lease.value().Release();
  static_cast<void>(released);
  if (!result) co_return Error(result.error());
  const auto& set = result.value().Single();
  if (set.rows() == 0) co_return std::optional<ConfigEntry>{};
  if (set.At(0, 2).IsNull()) co_return std::optional<ConfigEntry>{};  // 已被删除
  auto entry = EntryFromRow(set.At(0, 1).AsInt(), set.At(0, 0).RawText(), set.At(0, 2).RawText(),
                            set.At(0, 3).RawText());
  entry.ns.assign(ns);
  co_return std::optional<ConfigEntry>{std::move(entry)};
}

Task<Result<std::vector<ConfigEntry>>> PgConfigStore::At(std::string_view ns,
                                                         std::uint64_t revision) {
  static constexpr std::string_view kSql =
      "SELECT DISTINCT ON (key) key, revision, doc, schema_ver FROM ("
      "  SELECT key, revision, doc, schema_ver FROM config_doc"
      "   WHERE ns = $1::text AND revision <= $2::bigint"
      "  UNION ALL"
      "  SELECT key, revision, NULL::text AS doc, 0 AS schema_ver FROM config_doc_tombstone"
      "   WHERE ns = $1::text AND revision <= $2::bigint"
      ") rows ORDER BY key, revision DESC";
  const Param params[] = {Param::Text(ns), Param::Int(static_cast<std::int64_t>(revision))};
  auto query = Query::Make(kSql, params);
  if (!query) co_return Error(query.error());
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto result = co_await lease.value().conn().Execute(query.value());
  auto released = co_await lease.value().Release();
  static_cast<void>(released);
  if (!result) co_return Error(result.error());
  const auto& set = result.value().Single();

  std::vector<ConfigEntry> out;
  out.reserve(set.rows());
  for (std::size_t row = 0; row < set.rows(); ++row) {
    if (set.At(row, 2).IsNull()) continue;
    auto entry = EntryFromRow(set.At(row, 1).AsInt(), set.At(row, 0).RawText(),
                              set.At(row, 2).RawText(), set.At(row, 3).RawText());
    entry.ns.assign(ns);
    out.push_back(std::move(entry));
  }
  // 该 ns 从未有过发布时没有 release 行：交给语义层判 `UV_ENOENT`。
  static constexpr std::string_view kExists =
      "SELECT 1 FROM config_release WHERE ns = $1::text AND revision = $2::bigint";
  const Param exists_params[] = {Param::Text(ns), Param::Int(static_cast<std::int64_t>(revision))};
  auto exists_query = Query::Make(kExists, exists_params);
  if (!exists_query) co_return Error(exists_query.error());
  auto exists_lease = co_await pool_.Acquire();
  if (!exists_lease) co_return Error(exists_lease.error());
  auto exists = co_await exists_lease.value().conn().Execute(exists_query.value());
  auto exists_released = co_await exists_lease.value().Release();
  static_cast<void>(exists_released);
  if (!exists) co_return Error(exists.error());
  if (exists.value().Single().rows() == 0) co_return Error(UV_ENOENT);
  co_return out;
}

Task<Result<std::vector<std::string>>> PgConfigStore::Namespaces() {
  static constexpr std::string_view kSql = "SELECT DISTINCT ns FROM config_release ORDER BY ns";
  auto query = Query::Make(kSql, std::span<const Param>());
  if (!query) co_return Error(query.error());
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto result = co_await lease.value().conn().Execute(query.value());
  auto released = co_await lease.value().Release();
  static_cast<void>(released);
  if (!result) co_return Error(result.error());
  const auto& set = result.value().Single();
  std::vector<std::string> out;
  out.reserve(set.rows());
  for (std::size_t row = 0; row < set.rows(); ++row) out.emplace_back(set.At(row, 0).RawText());
  co_return out;
}

Task<Result<void>> PgConfigStore::PutOverride(const ConfigOverride& override) {
  static constexpr std::string_view kSql =
      "INSERT INTO config_override(ns, key, selector, doc, schema_ver, revision)"
      " VALUES ($1::text, $2::text, $3::text, $4::jsonb, $5::int,"
      "         (SELECT COALESCE(MAX(revision), 0) FROM config_release WHERE ns = $1::text))"
      " ON CONFLICT (ns, key) DO UPDATE SET selector = EXCLUDED.selector,"
      " doc = EXCLUDED.doc, schema_ver = EXCLUDED.schema_ver, revision = EXCLUDED.revision";
  const auto selector = EncodeSelector(override.selector);
  const Param params[] = {Param::Text(override.entry.ns), Param::Text(override.entry.key),
                          Param::Text(selector), Param::Json(override.entry.doc),
                          Param::Int(static_cast<std::int64_t>(override.entry.schema_ver))};
  auto query = Query::Make(kSql, params);
  if (!query) co_return Error(query.error());
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto result = co_await lease.value().conn().Execute(query.value());
  auto released = co_await lease.value().Release();
  static_cast<void>(released);
  if (!result) co_return Error(result.error());
  co_return Result<void>{};
}

Task<Result<void>> PgConfigStore::RemoveOverride(std::string_view ns, std::string_view key) {
  static constexpr std::string_view kSql =
      "DELETE FROM config_override WHERE ns = $1::text AND key = $2::text";
  const Param params[] = {Param::Text(ns), Param::Text(key)};
  auto query = Query::Make(kSql, params);
  if (!query) co_return Error(query.error());
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto result = co_await lease.value().conn().Execute(query.value());
  auto released = co_await lease.value().Release();
  static_cast<void>(released);
  if (!result) co_return Error(result.error());
  if (result.value().Single().affected_rows() == 0) co_return Error(UV_ENOENT);
  co_return Result<void>{};
}

Task<Result<std::vector<ConfigOverride>>> PgConfigStore::ListOverrides(std::string_view ns) {
  static constexpr std::string_view kSql =
      "SELECT key, selector, doc, schema_ver, revision FROM config_override"
      " WHERE ns = $1::text ORDER BY revision, key";
  const Param params[] = {Param::Text(ns)};
  auto query = Query::Make(kSql, params);
  if (!query) co_return Error(query.error());
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto result = co_await lease.value().conn().Execute(query.value());
  auto released = co_await lease.value().Release();
  static_cast<void>(released);
  if (!result) co_return Error(result.error());
  const auto& set = result.value().Single();
  std::vector<ConfigOverride> out;
  out.reserve(set.rows());
  for (std::size_t row = 0; row < set.rows(); ++row) {
    auto selector = DecodeSelector(set.At(row, 1).RawText());
    if (!selector) continue;  // 坏行跳过：一条脏覆盖不该让整个 ns 不可读
    ConfigOverride override;
    override.entry.ns.assign(ns);
    override.entry.key.assign(set.At(row, 0).RawText());
    override.entry.doc.assign(set.At(row, 2).RawText());
    override.entry.revision = static_cast<std::uint64_t>(set.At(row, 4).AsInt());
    const auto schema = set.At(row, 3).RawText();
    override.entry.schema_ver =
        IsDigits(schema) ? static_cast<std::uint32_t>(std::stoul(std::string(schema))) : 1u;
    override.selector = std::move(selector.value());
    out.push_back(std::move(override));
  }
  co_return out;
}

Result<std::shared_ptr<ConfigService>> CreatePostgresConfig(store::postgres::Pool& pool) {
  return CreateConfigWithStore(std::make_shared<PgConfigStore>(pool));
}

}  // namespace config
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES
