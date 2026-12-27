// uvpp - PCDN 目录的 PostgreSQL 适配层：`PgCommandPort` → `store::postgres::Pool`。
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file pg_port.h
/// @brief 把 P3 的 `PgCommandPort`（单语句、文本参数、无事务、无 `CancelToken`）接到
/// `store::postgres::Pool`（`PLAN-POSTGRES` §3 的 PG6）。
///
/// 归属：适配层放 `pcdn/resource/`，`store` 层不得反向依赖 `pcdn`。只有
/// `UVPP_POSTGRES=ON`（`UVPP_HAS_POSTGRES=1`）时这个类才存在；OFF 构型下头文件可包含，
/// 但不声明任何符号，也不会把 libpq 拖进公共头。
///
/// 语义约定（与 `PgCatalog` 的 SQL 对应）：
///
/// * **每条 `Query` 借一条池连接**（`Pool::Acquire`），执行后 `Release()` 归还；不跨语句
///   保持事务。需要多语句原子性的调用方直接用 `store::postgres::Transaction`，不经
///   `PgCatalog`。
/// * **参数**：文本形态原样透传（`Param::Text`）；`string_view().data() == nullptr` 视为
///   SQL NULL（`Param::Null()`）。`$n` 校验失败（`Query::Make` 返回 `UV_EINVAL`）在
///   借用连接之前就返回。
/// * **结果**：只接受单条结果集（`QueryResult::size() > 1` → `UV_EPROTO`，多语句不走
///   参数化端口）；行单元取 `Value::RawText()`（NULL → `nullopt`）；`command_tag` 留空；
///   命令结果（`is_command()`）`rows` 为空、`affected_rows = ResultSet::affected_rows()`；
///   行结果 `rows` 逐格文本、`affected_rows` 固定 0（SELECT 标签里的行数不算 affected）。
/// * **失败**：`Result::error()` 原样透传（传输 / 超时 / 取消是负错误码；SQLSTATE 错误是
///   `SqlErrorCode(kind)` 映射码，细节看 `Connection::last_sql_error()`）；SQLSTATE 类
///   连接错误已被连接层 `Poison()`，归还路径会丢弃该连接而不是放回池。

#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/catalog.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/core/export.h>
#include <uvpp/store/postgres/pg_pool.h>

#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace pcdn {
namespace resource {

class UVPP_API PgPoolPort final : public PgCommandPort {
 public:
  explicit PgPoolPort(store::postgres::Pool& pool) noexcept : pool_(pool) {}
  ~PgPoolPort() override;

  Task<Result<PgResult>> Query(std::string_view sql,
                               std::span<const std::string_view> params) override;

 private:
  store::postgres::Pool& pool_;
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES
