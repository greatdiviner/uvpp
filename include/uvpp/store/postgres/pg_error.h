// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file postgres/pg_error.h
/// @brief SQL 执行失败的结构化表示与 SQLSTATE 分类。
///
/// 三层错误不混（`PLAN-POSTGRES` §4-1）：
///
/// | 层 | 载体 | 备注 |
/// | --- | --- | --- |
/// | 传输 / 建连 / 超时 | `Result::error() < 0` | `UV_EPIPE` / `UV_ETIMEDOUT` / … |
/// | SQL 执行失败 | `SqlError`（是**值**） | 五字符 SQLSTATE，连接仍可用 |
/// | 行 / 列级 | `Value::Kind::kNull` / `kRaw` | 不是错误，是数据形态 |
///
/// 本头文件**不 include `libpq-fe.h`**：`PGresult` 在 libpq 里是
/// `typedef struct pg_result PGresult;`，这里用同名的 tag 前置声明，两边是同一个
/// 类型，`UVPP_POSTGRES=OFF` 的消费者也不会被拖进 libpq 的头。

#include <cstdint>
#include <string>
#include <string_view>

#include <uvpp/core/export.h>

/// libpq 的 `PGresult` 就是 `struct pg_result`；前置声明即可，不引 libpq 头。
struct pg_result;

namespace uvpp {
namespace store {
namespace postgres {

/// libpq 的 `PGresult`（同 `::pg_result`）。
using PgResult = ::pg_result;

/// SQL 错误的语义分类。`kRetryable` 只表示"整事务可以安全重来"，**客户端从不自动重试**。
enum class ErrorKind {
  kSql,          ///< 语法 / 未定义对象 / 类型不匹配
  kSchema,       ///< `42P01` undefined_table、`42703` undefined_column
  kConstraint,   ///< not_null / check / foreign_key
  kConflict,     ///< `23505` unique_violation（upsert 与幂等投票的常态）
  kRetryable,    ///< `40001` / `40P01` / `55P03`
  kCanceled,     ///< `57014` query_canceled（自己取消的，不是故障）
  kAuth,         ///< `28P01` / `28000`
  kConfig,       ///< `3D000` / `53300`
  kTransport,    ///< `08xxx` / `57P01`：连接作废，不归还池
  kUnavailable,  ///< `25006` read_only_sql_transaction
};

/// 稳定名字（日志 / 指标标签用），永不为 null。
UVPP_API const char* ErrorKindName(ErrorKind kind) noexcept;

/// 一条 SQL 执行失败的快照。`sqlstate` 是五字符 + NUL，`00000` 表示"没有 SQLSTATE"。
struct SqlError {
  char sqlstate[6] = {};
  ErrorKind kind = ErrorKind::kSql;
  std::string message;  ///< `PG_DIAG_MESSAGE_PRIMARY`
  std::string detail;   ///< 可空
  std::string hint;     ///< 可空

  /// 五字符 SQLSTATE（无 SQLSTATE 时为空串）。
  std::string_view SqlState() const noexcept {
    return std::string_view(sqlstate, sqlstate[0] == '\0' ? 0 : 5);
  }
};

/// 从 SQLSTATE 分类；未知码归 `kSql`，不抛、不崩。
///
/// 空串（没有 SQLSTATE，即连接级失败）归 `kTransport`。分类按 §12.2 的表做前缀/精确匹配
/// （`235xx` → `kConstraint`，`08xxx` → `kTransport`，`28xxx` → `kAuth`），认不出的归 `kSql`。
UVPP_API ErrorKind ClassifySqlState(std::string_view sqlstate) noexcept;

/// `Execute` 因 SQL 执行失败（`SqlError`）返回时 `Result::error()` 的取值：按 `ErrorKind`
/// 映射到最近的 libuv 错误码。它**不是** SQLSTATE 的载体——细节一律读
/// `Connection::last_sql_error()`（或 `Execute` 的 `SqlError*` out 参数）。
///
/// | kind | 码 | | kind | 码 |
/// |---|---|---|---|---|
/// | kSql / kConstraint | `UV_EINVAL` | | kCanceled | `UV_ECANCELED` |
/// | kSchema | `UV_ENOENT` | | kAuth | `UV_EACCES` |
/// | kConflict | `UV_EEXIST` | | kConfig | `UV_ECONNREFUSED` |
/// | kRetryable | `UV_EAGAIN` | | kTransport | `UV_EPIPE` |
/// | kUnavailable | `UV_EROFS` | | | |
UVPP_API int SqlErrorCode(ErrorKind kind) noexcept;

/// 从 `PQerrorMessage` 文本归类**建连阶段**的失败（此时没有 `PGresult`，也就没有
/// SQLSTATE）。只认几条稳定子串，认不出统一 `UV_ECONNREFUSED`——"连不上"这个
/// 事实本身，不猜更细；原文留在 `Connection::last_error()` 里给日志。
UVPP_API int ConnectErrorFromMessage(std::string_view message) noexcept;

/// 从一条出错的 `PGresult` 提取 `SqlError`。
///
/// `res == nullptr` 返回空 SQLSTATE 的 `kSql`；`res` 非空但 `PQresultErrorField(SQLSTATE)`
/// 为 NULL / 空串（连接级失败）归 `kTransport`（§19.3-3）。
UVPP_API SqlError Classify(PgResult* res);

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
