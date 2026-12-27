// Tests for store::postgres Value / ResultSet / QueryResult (任务书 §10 / PG1).
//
// 这些用例不需要 postgres 服务端：`ResultSet` 的 nullptr 形态与 `Value` 的值语义是纯本地
// 逻辑。解码表（int4/bytea/timestamp…）随 PG3 落地时在这里加用例。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/store/postgres/pg_result.h>

#include <string>

namespace {

using uvpp::store::postgres::OobAccessCount;
using uvpp::store::postgres::QueryResult;
using uvpp::store::postgres::ResultSet;
using uvpp::store::postgres::Value;

UVPP_TEST(pg_result, EmptyResultSetIsWellBehaved) {
  const ResultSet set;
  CHECK_EQ(set.rows(), 0u);
  CHECK_EQ(set.cols(), 0u);
  CHECK_TRUE(!set.is_command());
  CHECK_EQ(set.affected_rows(), 0u);
  CHECK_TRUE(set.handle() == nullptr);
  CHECK_TRUE(set.column_name(0).empty());
  CHECK_EQ(set.column_type(0), 0u);
  CHECK_TRUE(set.At(0, 0).IsNull());
  CHECK_TRUE(set.At(0, "id").IsNull());
}

UVPP_TEST(pg_result, OutOfBoundsAccessIsCountedNotFatal) {
  const std::uint64_t before = OobAccessCount();
  const ResultSet set;
  CHECK_TRUE(set.At(3, 7).IsNull());
  CHECK_TRUE(set.At(0, "missing").IsNull());
  CHECK_TRUE(OobAccessCount() >= before);

  // QueryResult 的越界同样是"空集合"，不是崩溃。
  const QueryResult result;
  CHECK_TRUE(result.empty());
  CHECK_EQ(result.size(), 0u);
  CHECK_EQ(result.At(5).rows(), 0u);
  CHECK_EQ(result.Single().rows(), 0u);
}

UVPP_TEST(pg_result, ValueOwnsItsBytes) {
  // Value 自带存储：源串消失后仍可读（视图语义在这里会变成悬垂引用）。
  Value text = Value::Text(std::string("block:abc"));
  Value bytes = Value::Bytes(std::string("\x00\x01\x02", 3));
  CHECK_TRUE(text.kind() == Value::Kind::kText);
  CHECK_TRUE(text.Text() == "block:abc");
  CHECK_TRUE(bytes.kind() == Value::Kind::kBytes);
  CHECK_EQ(bytes.Bytes().size(), 3u);

  Value raw = Value::Raw(1700, "12.34");
  CHECK_TRUE(raw.kind() == Value::Kind::kRaw);
  CHECK_EQ(raw.raw_oid(), 1700u);
  CHECK_TRUE(raw.Bytes() == "12.34");
  // kRaw 不是文本：Text() 只对 kText 开放，避免把未解码字节当字符串用。
  CHECK_TRUE(raw.Text().empty());
}

UVPP_TEST(pg_result, ValueAccessorsDoNotCoerceSilently) {
  const Value null_value;
  CHECK_TRUE(null_value.IsNull());
  CHECK_EQ(null_value.AsInt(), 0);
  CHECK_TRUE(!null_value.AsBool());
  CHECK_EQ(null_value.AsFloat(), 0.0);
  CHECK_EQ(null_value.EpochMicros(), 0);

  const Value text = Value::Text("42");
  // 文本不会自动变成整数：调用方必须显式走解码，避免静默把 "42" 当 42。
  CHECK_EQ(text.AsInt(), 0);
  CHECK_EQ(text.AsFloat(), 0.0);

  const Value integer = Value::Int(-7);
  CHECK_EQ(integer.AsInt(), -7);
  CHECK_EQ(integer.AsFloat(), -7.0);

  const Value stamp = Value::Timestamp(1700000000000000);
  CHECK_EQ(stamp.EpochMicros(), 1700000000000000);
  CHECK_TRUE(stamp.Text().empty());
}

}  // namespace
