// uvpp - PCDN 目录的 PostgreSQL 适配层实现（`PgCommandPort` → `Pool`）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/pg_port.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/core/error.h>
#include <uvpp/store/postgres/pg_param.h>

#include <optional>
#include <utility>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace resource {

namespace {

using store::postgres::Lease;
using store::postgres::Param;
using store::postgres::Query;
using store::postgres::QueryResult;
using store::postgres::ResultSet;
using store::postgres::Value;

Result<Query> BuildQuery(std::string_view sql, std::span<const std::string_view> params) {
  std::vector<Param> converted;
  converted.reserve(params.size());
  for (const std::string_view& param : params) {
    if (param.data() == nullptr) {
      converted.push_back(Param::Null());
    } else {
      converted.push_back(Param::Text(param));
    }
  }
  return Query::Make(sql, converted);
}

Result<PgResult> MapResult(const QueryResult& result) {
  if (result.size() > 1) return Error(UV_EPROTO);
  PgResult mapped;
  if (result.empty()) return Result<PgResult>(std::move(mapped));
  const ResultSet& set = result.At(0);
  // 只有命令结果集（INSERT/UPDATE/DELETE…）才有"受影响行数"；行结果集（SELECT…）
  // 的 CommandComplete 标签里带的是行数，不是 affected，固定填 0 避免误读。
  if (set.is_command()) {
    mapped.affected_rows = set.affected_rows();
  } else {
    mapped.rows.reserve(set.rows());
    for (std::size_t row = 0; row < set.rows(); ++row) {
      std::vector<std::optional<std::string>> cells;
      cells.reserve(set.cols());
      for (std::size_t col = 0; col < set.cols(); ++col) {
        const Value value = set.At(row, col);
        if (value.IsNull()) {
          cells.emplace_back(std::nullopt);
        } else {
          cells.emplace_back(std::string(value.RawText()));
        }
      }
      mapped.rows.push_back(std::move(cells));
    }
  }
  return Result<PgResult>(std::move(mapped));
}

}  // namespace

PgPoolPort::~PgPoolPort() = default;

Task<Result<PgResult>> PgPoolPort::Query(std::string_view sql,
                                        std::span<const std::string_view> params) {
  auto built = BuildQuery(sql, params);
  if (!built) co_return Error(built.error());
  // 限定名：成员函数名 `Query` 会遮蔽同名类型。
  store::postgres::Query query = std::move(built.value());

  auto acquired = co_await pool_.Acquire();
  if (!acquired) co_return Error(acquired.error());
  Lease lease = std::move(acquired.value());
  auto executed = co_await lease.conn().Execute(query);

  int error = 0;
  PgResult mapped;
  if (!executed) {
    error = executed.error();
  } else {
    auto converted = MapResult(executed.value());
    if (!converted) {
      error = converted.error();
    } else {
      mapped = std::move(converted.value());
    }
  }
  // 归还（SQL 错误下连接仍健康 → 回池；传输/超时错误已被连接层 Poison → 丢弃）。
  auto released = co_await lease.Release();
  if (error == 0 && !released) error = released.error();
  if (error != 0) co_return Error(error);
  co_return Result<PgResult>(std::move(mapped));
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES
