// Tests for store::postgres SQLSTATE classification (任务书 §12 / §19.3).
//
// PG3 起 `ClassifySqlState` 是真分类表（§12 的 15 个码 + 未知码回落 kSql）；这里逐码锁住
// 映射，另外锁定 ErrorKindName 全覆盖、SqlState 长度语义、空 PGresult 不崩、
// `SqlErrorCode(kind)` 的 errno 映射表。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/store/postgres/pg_error.h>

#include <uv.h>

#include <set>
#include <string>

namespace {

using uvpp::store::postgres::Classify;
using uvpp::store::postgres::ClassifySqlState;
using uvpp::store::postgres::ErrorKind;
using uvpp::store::postgres::ErrorKindName;
using uvpp::store::postgres::SqlError;
using uvpp::store::postgres::SqlErrorCode;

UVPP_TEST(pg_error, KindNamesAreDistinctAndStable) {
  const ErrorKind kinds[] = {
      ErrorKind::kSql,      ErrorKind::kSchema,    ErrorKind::kConstraint, ErrorKind::kConflict,
      ErrorKind::kRetryable, ErrorKind::kCanceled, ErrorKind::kAuth,      ErrorKind::kConfig,
      ErrorKind::kTransport, ErrorKind::kUnavailable,
  };
  std::set<std::string> names;
  for (ErrorKind kind : kinds) {
    const char* name = ErrorKindName(kind);
    CHECK_TRUE(name != nullptr);
    CHECK_TRUE(name[0] != '\0');
    names.insert(name);
  }
  CHECK_EQ(names.size(), 10u);
  CHECK_TRUE(std::string(ErrorKindName(ErrorKind::kConflict)) == "conflict");
  CHECK_TRUE(std::string(ErrorKindName(ErrorKind::kRetryable)) == "retryable");
  CHECK_TRUE(std::string(ErrorKindName(ErrorKind::kTransport)) == "transport");
}

UVPP_TEST(pg_error, SqlStateViewHonoursFiveCharLayout) {
  SqlError error;
  CHECK_TRUE(error.SqlState().empty());
  CHECK_TRUE(error.kind == ErrorKind::kSql);

  error.sqlstate[0] = '2';
  error.sqlstate[1] = '3';
  error.sqlstate[2] = '5';
  error.sqlstate[3] = '0';
  error.sqlstate[4] = '5';
  CHECK_EQ(error.SqlState().size(), 5u);
  CHECK_TRUE(error.SqlState() == "23505");
}

UVPP_TEST(pg_error, ClassifySurvivesNullResult) {
  // 空指针（没有 PGresult 可取 SQLSTATE）→ 归 kSql、字段为空；空 SQLSTATE 字符串归
  // kTransport（连接层给的错没有 SQLSTATE 字段，说明链路本身出了问题，不是 SQL 被拒）。
  CHECK_TRUE(ClassifySqlState("23505") == ErrorKind::kConflict);
  CHECK_TRUE(ClassifySqlState("") == ErrorKind::kTransport);
  const SqlError error = Classify(nullptr);
  CHECK_TRUE(error.SqlState().empty());
  CHECK_TRUE(error.message.empty());
  CHECK_TRUE(error.kind == ErrorKind::kSql);
}

UVPP_TEST(pg_error, SqlStateTableMatchesTaskBook) {
  // §12.2 分类表逐条（15 个码）。
  struct Row {
    const char* state;
    ErrorKind kind;
  };
  const Row rows[] = {
      {"23505", ErrorKind::kConflict},   {"23503", ErrorKind::kConstraint},
      {"23502", ErrorKind::kConstraint}, {"23514", ErrorKind::kConstraint},
      {"40001", ErrorKind::kRetryable},  {"40P01", ErrorKind::kRetryable},
      {"55P03", ErrorKind::kRetryable},  {"57014", ErrorKind::kCanceled},
      {"08000", ErrorKind::kTransport},  {"08003", ErrorKind::kTransport},
      {"08006", ErrorKind::kTransport},  {"57P01", ErrorKind::kTransport},
      {"28P01", ErrorKind::kAuth},       {"28000", ErrorKind::kAuth},
      {"3D000", ErrorKind::kConfig},     {"53300", ErrorKind::kConfig},
      {"25006", ErrorKind::kUnavailable}, {"42P01", ErrorKind::kSchema},
      {"42703", ErrorKind::kSchema},     {"42601", ErrorKind::kSql},
      {"42883", ErrorKind::kSql},
  };
  for (const Row& row : rows) {
    const ErrorKind kind = ClassifySqlState(row.state);
    CHECK_TRUE(std::string(row.state) + " -> " + ErrorKindName(kind) ==
               std::string(row.state) + " -> " + ErrorKindName(row.kind));
  }
  // 前缀归类：其它 23xxx 归 kConstraint、08xxx 归 kTransport、28xxx 归 kAuth。
  CHECK_TRUE(ClassifySqlState("23000") == ErrorKind::kConstraint);
  CHECK_TRUE(ClassifySqlState("23502") == ErrorKind::kConstraint);
  CHECK_TRUE(ClassifySqlState("08001") == ErrorKind::kTransport);
  CHECK_TRUE(ClassifySqlState("28P01") == ErrorKind::kAuth);
  CHECK_TRUE(ClassifySqlState("28001") == ErrorKind::kAuth);
  // 25006 是特例：same name 只读事务 → kUnavailable（不是 kSql）。
  CHECK_TRUE(ClassifySqlState("25006") == ErrorKind::kUnavailable);
}

UVPP_TEST(pg_error, UnknownSqlStateFallsBackToSql) {
  // 未知码：保守归 kSql（不认成可重试，也不认成约束冲突，避免上层误重试/误报冲突）。
  CHECK_TRUE(ClassifySqlState("XX000") == ErrorKind::kSql);
  CHECK_TRUE(ClassifySqlState("99999") == ErrorKind::kSql);
  CHECK_TRUE(ClassifySqlState("P0001") == ErrorKind::kSql);
  // 非 5 字符输入不崩：按前缀走表，认不出就是 kSql。
  CHECK_TRUE(ClassifySqlState("42P01extra") == ErrorKind::kSchema);
}

UVPP_TEST(pg_error, SqlErrorCodeMapsEveryKind) {
  // 表在 pg_error.cc；这里锁住映射稳定、非零、且语义不同的种类不撞码。
  CHECK_EQ(SqlErrorCode(ErrorKind::kSql), UV_EINVAL);
  CHECK_EQ(SqlErrorCode(ErrorKind::kConstraint), UV_EINVAL);
  CHECK_EQ(SqlErrorCode(ErrorKind::kSchema), UV_ENOENT);
  CHECK_EQ(SqlErrorCode(ErrorKind::kConflict), UV_EEXIST);
  CHECK_EQ(SqlErrorCode(ErrorKind::kRetryable), UV_EAGAIN);
  CHECK_EQ(SqlErrorCode(ErrorKind::kCanceled), UV_ECANCELED);
  CHECK_EQ(SqlErrorCode(ErrorKind::kAuth), UV_EACCES);
  CHECK_EQ(SqlErrorCode(ErrorKind::kConfig), UV_ECONNREFUSED);
  CHECK_EQ(SqlErrorCode(ErrorKind::kTransport), UV_EPIPE);
  CHECK_EQ(SqlErrorCode(ErrorKind::kUnavailable), UV_EROFS);

  const ErrorKind kinds[] = {ErrorKind::kSql,      ErrorKind::kSchema,    ErrorKind::kConstraint,
                             ErrorKind::kConflict, ErrorKind::kRetryable, ErrorKind::kCanceled,
                             ErrorKind::kAuth,     ErrorKind::kConfig,    ErrorKind::kTransport,
                             ErrorKind::kUnavailable};
  for (ErrorKind kind : kinds) CHECK_TRUE(SqlErrorCode(kind) < 0);
}

}  // namespace
