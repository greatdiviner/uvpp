// Tests for store::postgres Param / Query encoding (任务书 §11 / PG1).
//
// 纯本地编码逻辑：bytea 的 `\x` hex、bool 的 t/f、时间戳的 UTC 文本、`$n` 与参数个数的
// 一致性校验。不需要服务端。真正的绑定行为（含 NULL 位图）在 PG2/PG3 的真库用例里验。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/store/postgres/pg_param.h>

#include <array>
#include <string>
#include <vector>

namespace {

using uvpp::store::postgres::Param;
using uvpp::store::postgres::Query;

UVPP_TEST(pg_param, ScalarEncodingsAreTextFormat) {
  CHECK_TRUE(Param().is_null());
  CHECK_TRUE(Param::Null().is_null());
  CHECK_TRUE(Param::Null().encoded().empty());

  const Param text = Param::Text("hello");
  CHECK_TRUE(!text.is_null());
  CHECK_TRUE(text.encoded() == "hello");

  CHECK_TRUE(Param::Int(-42).encoded() == "-42");
  CHECK_TRUE(Param::Bool(true).encoded() == "t");
  CHECK_TRUE(Param::Bool(false).encoded() == "f");
  CHECK_TRUE(Param::Json("{\"a\":1}").encoded() == "{\"a\":1}");
}

UVPP_TEST(pg_param, BytesUseHexEscapeForEveryByte) {
  const std::string raw("\x00\x01\xfe\xff", 4);
  const Param bytes = Param::Bytes(raw);
  CHECK_TRUE(!bytes.is_null());
  CHECK_TRUE(bytes.encoded() == "\\x0001feff");

  // 空 batch 也是一个合法的 bytea 字面量，不能退化成 NULL。
  const Param empty = Param::Bytes("");
  CHECK_TRUE(!empty.is_null());
  CHECK_TRUE(empty.encoded() == "\\x");
}

UVPP_TEST(pg_param, TimestampIsUtcWithMicroseconds) {
  // 2023-11-14 22:13:20 UTC
  const Param stamp = Param::Timestamp(1700000000123456);
  CHECK_TRUE(stamp.encoded() == "2023-11-14 22:13:20.123456+00");

  const Param epoch = Param::Timestamp(0);
  CHECK_TRUE(epoch.encoded() == "1970-01-01 00:00:00.000000+00");
}

UVPP_TEST(pg_param, MakeRequiresPlaceholderCountToMatch) {
  const std::array<Param, 2> params = {Param::Int(1), Param::Text("x")};

  auto ok = Query::Make("SELECT * FROM t WHERE a = $1 AND b = $2", params);
  CHECK_TRUE(ok.has_value());
  CHECK_TRUE(ok.value().argc() == 2);
  CHECK_TRUE(ok.value().sql() == "SELECT * FROM t WHERE a = $1 AND b = $2");
  const char* const* values = ok.value().values();
  CHECK_TRUE(std::string(values[0]) == "1");
  CHECK_TRUE(std::string(values[1]) == "x");
  const int* lengths = ok.value().lengths();
  CHECK_EQ(lengths[0], 1);
  CHECK_EQ(lengths[1], 1);

  // 少于占位符 / 多于占位符 / $0 都是本地错误，不下发给服务端。
  CHECK_TRUE(!Query::Make("SELECT $1, $2", std::span<const Param>(params.data(), 1)).has_value());
  CHECK_TRUE(!Query::Make("SELECT $1", params).has_value());
  CHECK_TRUE(!Query::Make("SELECT $0", std::span<const Param>()).has_value());
  CHECK_TRUE(!Query::Make("", std::span<const Param>()).has_value());
}

UVPP_TEST(pg_param, MakeIgnoresDollarInsideQuotesAndComments) {
  // 引号与注释里的 $1 不算占位符，否则调用方会被迫多传参数。
  auto quoted = Query::Make("SELECT '$1' AS s, 1 AS n", std::span<const Param>());
  CHECK_TRUE(quoted.has_value());
  CHECK_EQ(quoted.value().argc(), 0);

  auto commented = Query::Make("SELECT 1 -- $1\n", std::span<const Param>());
  CHECK_TRUE(commented.has_value());

  // 占位符数量不匹配（1 个 `$1`，0 个参数）必须被挡住。
  CHECK_TRUE(!Query::Make("SELECT 1, $1", std::span<const Param>()).has_value());

  // 参数指针在每次 values() 调用时重建，拷贝 Query 之后仍然指向自己的参数。
  const std::array<Param, 1> long_params = {Param::Text(std::string(200, 'a'))};
  auto original = Query::Make("SELECT $1", long_params);
  CHECK_TRUE(original.has_value());
  Query copy = original.value();
  const char* const* copy_values = copy.values();
  CHECK_EQ(std::string(copy_values[0]).size(), 200u);
}

}  // namespace
