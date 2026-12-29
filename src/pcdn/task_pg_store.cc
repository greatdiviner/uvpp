// uvpp - pcdn::deploy::PgTaskStore 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/task_pg_store.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uv.h>

#include <uvpp/core/error.h>
#include <uvpp/store/postgres/pg_param.h>
#include <uvpp/store/postgres/pg_result.h>

#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace deploy {
namespace {

using store::postgres::Param;
using store::postgres::Pool;
using store::postgres::Query;
using store::postgres::QueryResult;
using store::postgres::ResultSet;
using store::postgres::Transaction;
using store::postgres::Value;

constexpr std::string_view kInsertTaskSql =
    "INSERT INTO task (task_id, target_node, group_hash, spec, state, priority, deadline,"
    " attempts, lease_misses, detail, created_at, updated_at)"
    " VALUES ($1::text, $2::text, $3::bigint, $4::jsonb, $5::smallint, $6::integer,"
    " to_timestamp($7::bigint / 1000.0), $8::integer, $9::integer, $10::text,"
    " to_timestamp($11::bigint / 1000.0), to_timestamp($12::bigint / 1000.0))"
    " ON CONFLICT (task_id) DO NOTHING";

constexpr std::string_view kSelectTaskSql = "SELECT task_id, target_node, group_hash,"
    " spec::text, state, priority, COALESCE((EXTRACT(EPOCH FROM deadline) * 1000)::bigint, 0),"
    " attempts, lease_misses, detail,"
    " COALESCE((EXTRACT(EPOCH FROM created_at) * 1000)::bigint, 0),"
    " COALESCE((EXTRACT(EPOCH FROM updated_at) * 1000)::bigint, 0)"
    " FROM task WHERE task_id = $1::text";

constexpr std::string_view kUpdateTaskSql =
    "UPDATE task SET state = $2::smallint, attempts = $3::integer, lease_misses = $4::integer,"
    " detail = $5::text, updated_at = to_timestamp($6::bigint / 1000.0)"
    " WHERE task_id = $1::text";

constexpr std::string_view kInsertEventSql =
    "INSERT INTO task_event (task_id, ts, kind, detail) VALUES ($1::text,"
    " to_timestamp($2::bigint / 1000.0), $3::text, $4::jsonb)"
    " ON CONFLICT (task_id, ts, kind) DO NOTHING";

constexpr std::string_view kDeadLetterSql =
    "INSERT INTO task_dead_letter (task_id, reason, moved_at) VALUES ($1::text, $2::text,"
    " to_timestamp($3::bigint / 1000.0)) ON CONFLICT (task_id) DO UPDATE SET"
    " reason = EXCLUDED.reason, moved_at = EXCLUDED.moved_at";

constexpr std::string_view kListActiveSql =
    "SELECT task_id, target_node, group_hash, spec::text, state, priority,"
    " COALESCE((EXTRACT(EPOCH FROM deadline) * 1000)::bigint, 0), attempts, lease_misses,"
    " detail, COALESCE((EXTRACT(EPOCH FROM created_at) * 1000)::bigint, 0),"
    " COALESCE((EXTRACT(EPOCH FROM updated_at) * 1000)::bigint, 0)"
    " FROM task WHERE state IN (1, 2) ORDER BY priority DESC, created_at ASC, task_id ASC"
    " LIMIT $1::integer";

/// 单条 SQL 一个事务：成功提交，失败回滚。
Task<Result<QueryResult>> RunTx(Pool& pool, std::string_view sql,
                                std::span<const Param> params) {
  auto lease = co_await pool.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());
  auto query = Query::Make(sql, params);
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
  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<QueryResult>(std::move(result.value()));
}

/// 读取一行 12 列（`task_id, target_node, group_hash, spec, state, priority, deadline_ms,
/// attempts, lease_misses, detail, created_ms, updated_ms`）。
Result<TaskRecord> ReadTaskRow(const std::vector<Value>& row) {
  if (row.size() < 12) return Error(UV_EPROTO);
  TaskRecord record;
  record.task_id = row[0].Text();
  record.target_node = row[1].Text();
  record.group = static_cast<std::uint64_t>(row[2].AsInt());
  std::vector<std::string> sources;
  if (!DecodeTaskSpec(row[3].Text(), &sources)) return Error(UV_EPROTO);
  record.source_nodes = std::move(sources);
  const std::int64_t state = row[4].AsInt();
  if (state < 0 || state > 5) return Error(UV_EPROTO);
  record.state = static_cast<DispatchState>(state);
  record.priority = static_cast<std::int32_t>(row[5].AsInt());
  record.deadline_unix_ms = static_cast<std::uint64_t>(row[6].AsInt());
  record.attempts = static_cast<std::uint32_t>(row[7].AsInt());
  record.lease_misses = static_cast<std::uint32_t>(row[8].AsInt());
  record.detail = row[9].Text();
  record.created_unix_ms = static_cast<std::uint64_t>(row[10].AsInt());
  record.updated_unix_ms = static_cast<std::uint64_t>(row[11].AsInt());
  return Result<TaskRecord>(std::move(record));
}

Result<TaskRecord> ReadTaskSet(const ResultSet& set) {
  if (set.rows() == 0) return Error(UV_ENOENT);
  std::vector<Value> row;
  row.reserve(set.cols());
  for (std::size_t c = 0; c < set.cols(); ++c) row.push_back(set.At(0, c));
  return ReadTaskRow(row);
}

}  // namespace

std::string EncodeTaskSpec(const std::vector<std::string>& source_nodes) {
  std::string out = "{\"source_nodes\":[";
  for (std::size_t i = 0; i < source_nodes.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.push_back('"');
    for (char c : source_nodes[i]) {
      if (c == '"' || c == '\\') out.push_back('\\');
      out.push_back(c);
    }
    out.push_back('"');
  }
  out += "]}";
  return out;
}

bool DecodeTaskSpec(std::string_view spec_json, std::vector<std::string>* source_nodes) {
  if (source_nodes == nullptr) return false;
  source_nodes->clear();
  // 只接受固定形状：{"source_nodes":["a","b"]}（允许空白；除该键外不允许多余成员）。
  std::size_t pos = 0;
  auto skip_ws = [&spec_json, &pos]() {
    while (pos < spec_json.size() && (spec_json[pos] == ' ' || spec_json[pos] == '\n' ||
                                      spec_json[pos] == '\t' || spec_json[pos] == '\r')) {
      ++pos;
    }
  };
  auto consume = [&spec_json, &pos](char expected) {
    if (pos >= spec_json.size() || spec_json[pos] != expected) return false;
    ++pos;
    return true;
  };
  skip_ws();
  if (!consume('{')) return false;
  skip_ws();
  constexpr std::string_view kKey = "\"source_nodes\"";
  if (spec_json.substr(pos, kKey.size()) != kKey) return false;
  pos += kKey.size();
  skip_ws();
  if (!consume(':')) return false;
  skip_ws();
  if (!consume('[')) return false;
  skip_ws();
  if (pos < spec_json.size() && spec_json[pos] == ']') {
    ++pos;
  } else {
    while (true) {
      skip_ws();
      if (!consume('"')) return false;
      std::string item;
      bool closed = false;
      while (pos < spec_json.size()) {
        const char c = spec_json[pos++];
        if (c == '\\') {
          if (pos >= spec_json.size()) return false;
          item.push_back(spec_json[pos++]);
        } else if (c == '"') {
          closed = true;
          break;
        } else {
          item.push_back(c);
        }
      }
      if (!closed) return false;
      source_nodes->push_back(std::move(item));
      skip_ws();
      if (pos >= spec_json.size()) return false;
      if (spec_json[pos] == ',') {
        ++pos;
        continue;
      }
      if (spec_json[pos] == ']') {
        ++pos;
        break;
      }
      return false;
    }
  }
  skip_ws();
  if (!consume('}')) return false;
  skip_ws();
  return pos == spec_json.size();
}

Task<Result<bool>> PgTaskStore::Insert(const TaskRecord& record) {
  const std::string group = std::to_string(record.group);
  const std::string spec = EncodeTaskSpec(record.source_nodes);
  const std::string state = std::to_string(static_cast<int>(record.state));
  const std::string priority = std::to_string(record.priority);
  const std::string deadline = std::to_string(record.deadline_unix_ms);
  const std::string attempts = std::to_string(record.attempts);
  const std::string misses = std::to_string(record.lease_misses);
  const std::string created = std::to_string(record.created_unix_ms);
  const std::string updated = std::to_string(record.updated_unix_ms);
  const Param params[] = {Param::Text(record.task_id), Param::Text(record.target_node),
                          Param::Text(group),          Param::Text(spec),
                          Param::Text(state),          Param::Text(priority),
                          Param::Text(deadline),       Param::Text(attempts),
                          Param::Text(misses),         Param::Text(record.detail),
                          Param::Text(created),        Param::Text(updated)};
  auto result = co_await RunTx(pool_, kInsertTaskSql, params);
  if (!result) co_return Error(result.error());
  co_return result.value().Single().affected_rows() > 0;
}

Task<Result<std::optional<TaskRecord>>> PgTaskStore::Get(std::string_view task_id) {
  const Param params[] = {Param::Text(std::string(task_id))};
  auto result = co_await RunTx(pool_, kSelectTaskSql, params);
  if (!result) co_return Error(result.error());
  const ResultSet& set = result.value().Single();
  if (set.rows() == 0) co_return std::optional<TaskRecord>{};
  auto record = ReadTaskSet(set);
  if (!record) co_return Error(record.error());
  co_return std::optional<TaskRecord>(std::move(*record));
}

Task<Result<void>> PgTaskStore::Save(const TaskRecord& record) {
  const std::string state = std::to_string(static_cast<int>(record.state));
  const std::string attempts = std::to_string(record.attempts);
  const std::string misses = std::to_string(record.lease_misses);
  const std::string updated = std::to_string(record.updated_unix_ms);
  const Param params[] = {Param::Text(record.task_id), Param::Text(state),
                          Param::Text(attempts),       Param::Text(misses),
                          Param::Text(record.detail),  Param::Text(updated)};
  auto result = co_await RunTx(pool_, kUpdateTaskSql, params);
  if (!result) co_return Error(result.error());
  if (result.value().Single().affected_rows() == 0) co_return Error(UV_ENOENT);
  co_return Result<void>{};
}

Task<Result<void>> PgTaskStore::AppendEvent(std::string_view task_id, std::string_view kind,
                                            std::string_view detail_json,
                                            std::uint64_t ts_ms) {
  const std::string ts = std::to_string(ts_ms);
  const Param params[] = {Param::Text(std::string(task_id)), Param::Text(ts),
                          Param::Text(std::string(kind)), Param::Text(std::string(detail_json))};
  auto result = co_await RunTx(pool_, kInsertEventSql, params);
  if (!result) co_return Error(result.error());
  co_return Result<void>{};
}

Task<Result<void>> PgTaskStore::DeadLetter(std::string_view task_id,
                                           std::string_view reason, std::uint64_t ts_ms) {
  const std::string ts = std::to_string(ts_ms);
  const Param params[] = {Param::Text(std::string(task_id)), Param::Text(std::string(reason)),
                          Param::Text(ts)};
  auto result = co_await RunTx(pool_, kDeadLetterSql, params);
  if (!result) co_return Error(result.error());
  co_return Result<void>{};
}

Task<Result<std::vector<TaskRecord>>> PgTaskStore::ListActive(std::size_t limit) {
  const std::string lim = std::to_string(limit == 0 ? 256 : limit);
  const Param params[] = {Param::Text(lim)};
  auto result = co_await RunTx(pool_, kListActiveSql, params);
  if (!result) co_return Error(result.error());
  const ResultSet& set = result.value().Single();
  std::vector<TaskRecord> out;
  out.reserve(set.rows());
  for (std::size_t r = 0; r < set.rows(); ++r) {
    std::vector<Value> row;
    row.reserve(set.cols());
    for (std::size_t c = 0; c < set.cols(); ++c) row.push_back(set.At(r, c));
    auto record = ReadTaskRow(row);
    if (!record) co_return Error(record.error());
    out.push_back(std::move(*record));
  }
  co_return out;
}

}  // namespace deploy
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES