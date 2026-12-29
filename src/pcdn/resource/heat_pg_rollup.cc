// uvpp - pcdn::heat::PgHeatRollup 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/heat_pg_rollup.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/core/error.h>
#include <uvpp/store/postgres/pg_param.h>
#include <uvpp/store/postgres/pg_result.h>

#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace heat {
namespace {

using store::postgres::Param;
using store::postgres::Query;
using store::postgres::Transaction;
using store::postgres::Value;

constexpr std::string_view kUpsertRollupSql =
    "INSERT INTO heat_rollup (bucket_ts, kind, key, score, bytes)"
    " VALUES (to_timestamp($1::bigint / 1000.0), $2::smallint, $3::text, $4::bigint, $5::bigint)"
    " ON CONFLICT (bucket_ts, kind, key) DO UPDATE SET score = EXCLUDED.score,"
    " bytes = EXCLUDED.bytes, updated_at = now()";

constexpr std::string_view kTopAtSql =
    "SELECT key, score, bytes FROM heat_rollup"
    " WHERE bucket_ts = to_timestamp($1::bigint / 1000.0) AND kind = $2::smallint"
    " ORDER BY score DESC, key ASC LIMIT $3::integer";

constexpr std::string_view kHistorySql =
    "SELECT (EXTRACT(EPOCH FROM bucket_ts) * 1000)::bigint, score, bytes FROM heat_rollup"
    " WHERE kind = $1::smallint AND key = $2::text"
    " AND bucket_ts >= to_timestamp($3::bigint / 1000.0)"
    " AND bucket_ts <= to_timestamp($4::bigint / 1000.0)"
    " ORDER BY bucket_ts";

HeatKind KindFromInt(std::int64_t value) noexcept {
  return value == static_cast<std::int64_t>(HeatKind::kFile) ? HeatKind::kFile : HeatKind::kPiece;
}

}  // namespace

Task<Result<void>> PgHeatRollup::WriteBucket(std::uint64_t bucket_ts_ms,
                                             std::span<const RollupRecord> rows) {
  if (rows.empty()) co_return Result<void>{};
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string bucket = std::to_string(bucket_ts_ms);
  for (const RollupRecord& row : rows) {
    const std::string kind = std::to_string(static_cast<std::int64_t>(row.kind));
    const std::string score = std::to_string(row.score);
    const std::string bytes = std::to_string(row.bytes);
    const Param params[] = {Param::Text(bucket),     Param::Text(kind), Param::Text(row.key_text),
                            Param::Text(score),      Param::Text(bytes)};
    auto query = Query::Make(kUpsertRollupSql, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto result = co_await tx.value().Execute(query.value());
    if (!result) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(result.error());
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<void>{};
}

Task<Result<std::vector<RollupRecord>>> PgHeatRollup::TopAt(std::uint64_t bucket_ts_ms,
                                                             HeatKind kind, std::size_t limit) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string bucket = std::to_string(bucket_ts_ms);
  const std::string kind_text = std::to_string(static_cast<std::int64_t>(kind));
  const std::string cap = std::to_string(limit);
  const Param params[] = {Param::Text(bucket), Param::Text(kind_text), Param::Text(cap)};
  auto query = Query::Make(kTopAtSql, params);
  if (!query) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(query.error());
  }
  auto result = co_await tx.value().Execute(query.value());
  if (!result) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(result.error());
  }

  std::vector<RollupRecord> out;
  if (result.value().size() > 0) {
    const auto& set = result.value().Single();
    out.reserve(set.rows());
    for (std::size_t r = 0; r < set.rows(); ++r) {
      const Value key_value = set.At(r, 0);
      RollupRecord record;
      record.bucket_ts_ms = bucket_ts_ms;
      record.kind = kind;
      record.key_text.assign(key_value.Text());
      record.score = static_cast<std::uint64_t>(set.At(r, 1).AsInt());
      record.bytes = static_cast<std::uint64_t>(set.At(r, 2).AsInt());
      out.push_back(std::move(record));
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<std::vector<RollupRecord>>(std::move(out));
}

Task<Result<std::vector<RollupRecord>>> PgHeatRollup::History(HeatKind kind,
                                                               std::string_view key_text,
                                                               std::uint64_t from_bucket_ms,
                                                               std::uint64_t to_bucket_ms) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string kind_text = std::to_string(static_cast<std::int64_t>(kind));
  const std::string from = std::to_string(from_bucket_ms);
  const std::string to = std::to_string(to_bucket_ms);
  const Param params[] = {Param::Text(kind_text), Param::Text(key_text), Param::Text(from),
                          Param::Text(to)};
  auto query = Query::Make(kHistorySql, params);
  if (!query) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(query.error());
  }
  auto result = co_await tx.value().Execute(query.value());
  if (!result) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(result.error());
  }

  std::vector<RollupRecord> out;
  if (result.value().size() > 0) {
    const auto& set = result.value().Single();
    out.reserve(set.rows());
    for (std::size_t r = 0; r < set.rows(); ++r) {
      RollupRecord record;
      record.bucket_ts_ms = static_cast<std::uint64_t>(set.At(r, 0).AsInt());
      record.kind = kind;
      record.key_text.assign(key_text);
      record.score = static_cast<std::uint64_t>(set.At(r, 1).AsInt());
      record.bytes = static_cast<std::uint64_t>(set.At(r, 2).AsInt());
      out.push_back(std::move(record));
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<std::vector<RollupRecord>>(std::move(out));
}

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES