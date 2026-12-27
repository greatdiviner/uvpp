// Tests for store::postgres Param / Query encoding (任务书 §11 / §19.2).
//
// 纯本地编码逻辑：bytea 的 `\x` hex、bool 的 t/f、时间戳的 UTC 文本、`$n` 与参数个数的
// 一致性校验。不需要服务端。真正的绑定行为（含 NULL 位图）在 §19.4 的真库用例里验。
//
// §19.2 的八组用例：字节空/全 0x00/含特殊字符（Bytes*）、整数边界（IntBounds*）、
// 时间戳含负数（TimestampHandlesNegativeMicros）、NULL 是 nullptr（NullParamIsNullPtr）、
// 占位符缺号/越界（PlaceholderContinuityIsEnforced）、复用合法（ReusedPlaceholderIsValid）、
// 块注释跳过（MakeSkipsBlockComments）。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/store/postgres/pg_param.h>

#include <array>
#include <cstdint>
#include <limits>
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


UVPP_TEST(pg_param, BytesAllZeroBatchIsHexNotTruncated) {
  const std::string zeros(32, '\0');
  const Param param = Param::Bytes(zeros);
  const std::string expected = "\\x" + std::string(64, '0');
  CHECK_TRUE(param.encoded() == expected);
  CHECK_EQ(param.encoded().size(), 66u);  // `\x` + 64 hex
}

UVPP_TEST(pg_param, BytesSpecialCharsOnlyAffectHex) {
  // `\` `'` `\n` 这些在文本形态下会被转义/拼接的字符，走 bytea 只影响 hex 数字。
  const std::string raw("\\'\n", 3);
  const Param param = Param::Bytes(raw);
  CHECK_TRUE(param.encoded() == "\\x5c270a");
  // 整个编码里只有 `\x` + [0-9a-f]，没有别的引号或反斜杠。
  CHECK_EQ(param.encoded().find('\''), std::string::npos);
  CHECK_EQ(param.encoded().find('\n'), std::string::npos);
  CHECK_EQ(param.encoded().find('\\', 1), std::string::npos);
}

UVPP_TEST(pg_param, IntBoundsAndSigns) {
  CHECK_TRUE(Param::Int(0).encoded() == "0");
  CHECK_TRUE(Param::Int(-1).encoded() == "-1");
  CHECK_TRUE(Param::Int(std::numeric_limits<std::int64_t>::max()).encoded() ==
             "9223372036854775807");
  CHECK_TRUE(Param::Int(std::numeric_limits<std::int64_t>::min()).encoded() ==
             "-9223372036854775808");
}

UVPP_TEST(pg_param, TimestampHandlesNegativeMicros) {
  // 纪元前 1 µs：二进制补码的 -1 必须向下取整拆成 1969-12-31 23:59:59.999999，
  // 不能是 1970-01-01 00:00:00.-00001。
  CHECK_TRUE(Param::Timestamp(-1).encoded() == "1969-12-31 23:59:59.999999+00");
  CHECK_TRUE(Param::Timestamp(-1000000).encoded() == "1969-12-31 23:59:59.000000+00");
  CHECK_TRUE(Param::Timestamp(-1500000).encoded() == "1969-12-31 23:59:58.500000+00");
  // 对照：2025-01-01 00:00:00.123456 UTC。
  CHECK_TRUE(Param::Timestamp(1735689600123456).encoded() == "2025-01-01 00:00:00.123456+00");
}

UVPP_TEST(pg_param, NullParamIsNullPtrInValues) {
  const std::array<Param, 2> params = {Param::Null(), Param::Int(7)};
  auto query = Query::Make("SELECT $1, $2", params);
  CHECK_TRUE(query.has_value());
  const char* const* values = query.value().values();
  CHECK_TRUE(values[0] == nullptr);  // libpq 的 NULL 就是参数值指针为空
  CHECK_TRUE(std::string(values[1]) == "7");
}

UVPP_TEST(pg_param, PlaceholderContinuityIsEnforced) {
  const std::array<Param, 3> three = {Param::Int(1), Param::Int(2), Param::Int(3)};
  const std::array<Param, 2> two = {Param::Int(1), Param::Int(2)};
  const std::array<Param, 1> one = {Param::Int(1)};

  // 缺号：`$2` 出现但 `$1` 缺席。
  CHECK_TRUE(!Query::Make("SELECT $2", three).has_value());
  CHECK_TRUE(!Query::Make("SELECT $1, $3", three).has_value());
  // `$0` 不是合法编号。
  CHECK_TRUE(!Query::Make("SELECT $0", one).has_value());
  // 编号超过参数个数。
  CHECK_TRUE(!Query::Make("SELECT $99", two).has_value());
  CHECK_TRUE(!Query::Make("SELECT $3", two).has_value());
  // 合法：连续 1..n。
  auto ok = Query::Make("SELECT $1, $2, $3", three);
  CHECK_TRUE(ok.has_value());
  CHECK_EQ(ok.value().argc(), 3);
}

UVPP_TEST(pg_param, ReusedPlaceholderIsValid) {
  const std::array<Param, 1> one = {Param::Int(5)};
  auto reused = Query::Make("SELECT $1, $1 + $1", one);
  CHECK_TRUE(reused.has_value());
  CHECK_EQ(reused.value().argc(), 1);
  CHECK_TRUE(std::string(reused.value().values()[0]) == "5");
}

UVPP_TEST(pg_param, MakeSkipsBlockComments) {
  // 块注释里的 `$1` 不是占位符。
  auto plain = Query::Make("SELECT /* $1 */ 1", std::span<const Param>());
  CHECK_TRUE(plain.has_value());
  CHECK_EQ(plain.value().argc(), 0);

  // PostgreSQL 的块注释可以嵌套。
  auto nested = Query::Make("SELECT /* outer /* $1 */ $2 */ 1", std::span<const Param>());
  CHECK_TRUE(nested.has_value());

  // 注释里的 `$9` 不参与编号，注释外的 `$1` 才计数。
  const std::array<Param, 1> one = {Param::Int(1)};
  auto mixed = Query::Make("SELECT /* $9 */ $1", one);
  CHECK_TRUE(mixed.has_value());
  CHECK_EQ(mixed.value().argc(), 1);
  // 反过来：注释外缺号仍拒。
  CHECK_TRUE(!Query::Make("SELECT /* $1 */ $2", one).has_value());
}

}  // namespace
