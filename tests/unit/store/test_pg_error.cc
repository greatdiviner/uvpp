// Tests for store::postgres SQLSTATE classification (任务书 §12 / PLAN-POSTGRES PG1).
//
// PG1 骨架阶段 `ClassifySqlState` 故意把所有码归到 kSql（分类表属 PG3），所以这里只断言
// 与批次无关的部分：ErrorKindName 全覆盖且稳定、SqlError::SqlState 的长度语义、
// 空 PGresult 不崩。分类表落地后本文件的用例会加码，不会冲突。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/store/postgres/pg_error.h>

#include <set>
#include <string>

namespace {

using uvpp::store::postgres::Classify;
using uvpp::store::postgres::ClassifySqlState;
using uvpp::store::postgres::ErrorKind;
using uvpp::store::postgres::ErrorKindName;
using uvpp::store::postgres::SqlError;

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
  // PG1：骨架期分类表未落地，未知码一律保守归 kSql；这里锁住"不抛、不崩"的契约。
  CHECK_TRUE(ClassifySqlState("23505") == ErrorKind::kSql);
  CHECK_TRUE(ClassifySqlState("") == ErrorKind::kSql);
  const SqlError error = Classify(nullptr);
  CHECK_TRUE(error.SqlState().empty());
  CHECK_TRUE(error.message.empty());
  CHECK_TRUE(error.kind == ErrorKind::kSql);
}

}  // namespace
