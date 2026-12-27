// Tests for store::postgres Value / ResultSet / QueryResult (任务书 §10 / §19.1).
//
// 这些用例不需要 postgres 服务端：`ResultSet::FromText` 用纯文本手工构造元组结果集，
// 走与 `Adopt`（libpq）完全相同的 OID 解码表。§19.1 的十二组逐条对应如下：
//   G1  bool t/f                  → BoolDecodesTrueFalseOnly
//   G2  int2/int4/int8 正负边界   → IntFamilyDecodesSignedBoundaries
//   G3  int8 溢出 → kRaw          → IntFamilyDecodesSignedBoundaries（尾段）
//   G4  bytea `\x` hex           → ByteaDecodesHexPrefixAndEveryByte
//   G5  bytea 畸形 → kRaw + 计数  → ByteaRejectsMalformedHexAndCounts
//   G6  float8 特殊值             → FloatSpecialsAndOrdinaryValues
//   G7  timestamptz / timestamp   → TimestampsDecodeToUtcMicros
//   G8  date                      → DateDecodesToUtcMidnight
//   G9  text/varchar UTF-8 + NUL  → TextBearingTypesKeepUtf8AndEmbeddedNul
//   G10 NULL                      → NullsAreRealNullsNotEmptyStrings
//   G11 numeric → kRaw + oid      → NumericFallsBackToRawWithOid
//   G12 越界返回 Null + 计数      → OutOfBoundsReturnsNullAndCountsExactly
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/store/postgres/pg_result.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

using uvpp::store::postgres::OobAccessCount;
using uvpp::store::postgres::Oid;
using uvpp::store::postgres::QueryResult;
using uvpp::store::postgres::RawFallbackCount;
using uvpp::store::postgres::ResultSet;
using uvpp::store::postgres::Value;
namespace oid = uvpp::store::postgres::oid;

/// 单列单行结果集的简写。
ResultSet OneCell(Oid type, std::string raw) {
  std::vector<std::vector<std::string>> rows(1);
  rows[0].push_back(std::move(raw));
  return ResultSet::FromText({type}, std::move(rows));
}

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


// ---------------------------------------------------------------- §19.1 G1

UVPP_TEST(pg_result, BoolDecodesTrueFalseOnly) {
  CHECK_TRUE(OneCell(oid::kBool, "t").At(0, 0).kind() == Value::Kind::kBool);
  CHECK_TRUE(OneCell(oid::kBool, "t").At(0, 0).AsBool());
  CHECK_TRUE(OneCell(oid::kBool, "f").At(0, 0).kind() == Value::Kind::kBool);
  CHECK_TRUE(!OneCell(oid::kBool, "f").At(0, 0).AsBool());

  // 只有 `t`/`f` 两个合法文本形态（PostgreSQL 的 boolout）；别的一律 kRaw，不猜。
  const std::uint64_t before = RawFallbackCount();
  CHECK_TRUE(OneCell(oid::kBool, "true").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kBool, "1").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_EQ(RawFallbackCount(), before + 2);
  // 原文仍然可读。
  CHECK_TRUE(OneCell(oid::kBool, "t").At(0, 0).RawText() == "t");
}

// ---------------------------------------------------------------- §19.1 G2 / G3

UVPP_TEST(pg_result, IntFamilyDecodesSignedBoundaries) {
  CHECK_EQ(OneCell(oid::kInt2, "0").At(0, 0).AsInt(), 0);
  CHECK_EQ(OneCell(oid::kInt2, "32767").At(0, 0).AsInt(), 32767);
  CHECK_EQ(OneCell(oid::kInt2, "-32768").At(0, 0).AsInt(), -32768);
  CHECK_TRUE(OneCell(oid::kInt2, "32768").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kInt2, "-32769").At(0, 0).kind() == Value::Kind::kRaw);

  CHECK_EQ(OneCell(oid::kInt4, "2147483647").At(0, 0).AsInt(), 2147483647ll);
  CHECK_EQ(OneCell(oid::kInt4, "-2147483648").At(0, 0).AsInt(), -2147483648ll);
  CHECK_TRUE(OneCell(oid::kInt4, "2147483648").At(0, 0).kind() == Value::Kind::kRaw);

  CHECK_EQ(OneCell(oid::kInt8, "9223372036854775807").At(0, 0).AsInt(),
           std::numeric_limits<std::int64_t>::max());
  CHECK_EQ(OneCell(oid::kInt8, "-9223372036854775808").At(0, 0).AsInt(),
           std::numeric_limits<std::int64_t>::min());

  // G3：int8 溢出（超 int64）与畸形文本 → kRaw + 计数，原文保留。
  const std::uint64_t before = RawFallbackCount();
  const Value overflow = OneCell(oid::kInt8, "99999999999999999999").At(0, 0);
  CHECK_TRUE(overflow.kind() == Value::Kind::kRaw);
  CHECK_EQ(overflow.raw_oid(), oid::kInt8);
  CHECK_TRUE(overflow.Bytes() == "99999999999999999999");
  CHECK_TRUE(OneCell(oid::kInt4, "12x").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kInt4, "").At(0, 0).kind() == Value::Kind::kRaw);
  // `+`/空格前缀不是 PostgreSQL 整数输出形态，拒收。
  CHECK_TRUE(OneCell(oid::kInt4, "+5").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kInt4, " 5").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_EQ(RawFallbackCount(), before + 5);

  // OID（无符号 32 位）解成 kInt；负数/超 2^32-1 接收不了。
  CHECK_EQ(OneCell(oid::kOid, "4294967295").At(0, 0).AsInt(), 4294967295ll);
  CHECK_TRUE(OneCell(oid::kOid, "-1").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kOid, "4294967296").At(0, 0).kind() == Value::Kind::kRaw);
  // 解码型保留原文。
  CHECK_TRUE(OneCell(oid::kInt8, "9223372036854775807").At(0, 0).RawText() ==
             "9223372036854775807");
}

// ---------------------------------------------------------------- §19.1 G4 / G5

UVPP_TEST(pg_result, ByteaDecodesHexPrefixAndEveryByte) {
  const Value zero = OneCell(oid::kBytea, "\\x00").At(0, 0);
  CHECK_TRUE(zero.kind() == Value::Kind::kBytes);
  CHECK_EQ(zero.Bytes().size(), 1u);
  CHECK_EQ(static_cast<unsigned char>(zero.Bytes()[0]), 0u);

  const Value dead = OneCell(oid::kBytea, "\\xDEADBEEF").At(0, 0);
  CHECK_TRUE(dead.kind() == Value::Kind::kBytes);
  CHECK_TRUE(dead.Bytes() == std::string("\xDE\xAD\xBE\xEF", 4));
  // 大小写 hex 等价。
  CHECK_TRUE(OneCell(oid::kBytea, "\\xdeadbeef").At(0, 0).Bytes() == dead.Bytes());
  // 空 batch：`\x` → 空 kBytes（不是 NULL，也不是 kRaw）。
  const Value empty = OneCell(oid::kBytea, "\\x").At(0, 0);
  CHECK_TRUE(empty.kind() == Value::Kind::kBytes);
  CHECK_TRUE(empty.Bytes().empty());
  // 内嵌 0x00 的连续字节不做 NUL 截断。
  const Value with_nuls = OneCell(oid::kBytea, "\\x00010000").At(0, 0);
  CHECK_EQ(with_nuls.Bytes().size(), 4u);
  CHECK_EQ(static_cast<unsigned char>(with_nuls.Bytes()[3]), 0u);
  // RawText 仍是 `\x...` 文本形态，kBytes 的 Bytes() 才是解码后的字节。
  CHECK_TRUE(dead.RawText() == "\\xDEADBEEF");
}

UVPP_TEST(pg_result, ByteaRejectsMalformedHexAndCounts) {
  const std::uint64_t before = RawFallbackCount();
  CHECK_TRUE(OneCell(oid::kBytea, "\\x0").At(0, 0).kind() == Value::Kind::kRaw);      // 奇数位
  CHECK_TRUE(OneCell(oid::kBytea, "\\xZZ").At(0, 0).kind() == Value::Kind::kRaw);     // 非 hex
  CHECK_TRUE(OneCell(oid::kBytea, "DEAD").At(0, 0).kind() == Value::Kind::kRaw);      // 缺 \x
  CHECK_TRUE(OneCell(oid::kBytea, "").At(0, 0).kind() == Value::Kind::kRaw);          // 空串
  CHECK_EQ(RawFallbackCount(), before + 4);
  const Value bad = OneCell(oid::kBytea, "\\x0").At(0, 0);
  CHECK_EQ(bad.raw_oid(), oid::kBytea);
  CHECK_TRUE(bad.Bytes() == "\\x0");
}

// ---------------------------------------------------------------- §19.1 G6

UVPP_TEST(pg_result, FloatSpecialsAndOrdinaryValues) {
  CHECK_TRUE(OneCell(oid::kFloat8, "1.5").At(0, 0).kind() == Value::Kind::kFloat);
  CHECK_TRUE(OneCell(oid::kFloat8, "1.5").At(0, 0).AsFloat() == 1.5);
  CHECK_TRUE(OneCell(oid::kFloat8, "-2.5e3").At(0, 0).AsFloat() == -2500.0);
  CHECK_TRUE(std::isnan(OneCell(oid::kFloat8, "NaN").At(0, 0).AsFloat()));
  CHECK_TRUE(std::isinf(OneCell(oid::kFloat8, "Infinity").At(0, 0).AsFloat()));
  CHECK_TRUE(OneCell(oid::kFloat8, "Infinity").At(0, 0).AsFloat() > 0);
  CHECK_TRUE(std::isinf(OneCell(oid::kFloat8, "-Infinity").At(0, 0).AsFloat()));
  CHECK_TRUE(OneCell(oid::kFloat8, "-Infinity").At(0, 0).AsFloat() < 0);
  // float4 走同一解码（double 表示）。
  CHECK_TRUE(OneCell(oid::kFloat4, "2.5").At(0, 0).AsFloat() == 2.5);

  const std::uint64_t before = RawFallbackCount();
  CHECK_TRUE(OneCell(oid::kFloat8, "abc").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kFloat8, "").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kFloat8, "1.5x").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_EQ(RawFallbackCount(), before + 3);
  CHECK_TRUE(OneCell(oid::kFloat8, "NaN").At(0, 0).RawText() == "NaN");
}

// ---------------------------------------------------------------- §19.1 G7

UVPP_TEST(pg_result, TimestampsDecodeToUtcMicros) {
  // 2026-12-26 10:00:00 UTC
  constexpr std::int64_t kBase = 1798279200000000ll;
  CHECK_EQ(OneCell(oid::kTimestamptz, "2026-12-26 10:00:00+00").At(0, 0).EpochMicros(), kBase);
  CHECK_EQ(OneCell(oid::kTimestamptz, "2026-12-26 18:00:00+08").At(0, 0).EpochMicros(), kBase);
  CHECK_EQ(OneCell(oid::kTimestamptz, "2026-12-26 05:00:00-05").At(0, 0).EpochMicros(), kBase);
  // 带微秒，含不足 6 位补零。
  CHECK_EQ(OneCell(oid::kTimestamptz, "2026-12-26 10:00:00.123456+00").At(0, 0).EpochMicros(),
           kBase + 123456);
  CHECK_EQ(OneCell(oid::kTimestamptz, "2026-12-26 10:00:00.12+00").At(0, 0).EpochMicros(),
           kBase + 120000);
  // 跨年。
  CHECK_EQ(OneCell(oid::kTimestamptz, "2025-12-31 23:59:59.999999+00").At(0, 0).EpochMicros(),
           1767225599999999ll);

  // timestamp without time zone：会话钉死 TimeZone=UTC，无偏移按 UTC 解释。
  CHECK_EQ(OneCell(oid::kTimestamp, "2026-12-26 10:00:00").At(0, 0).EpochMicros(), kBase);
  CHECK_EQ(OneCell(oid::kTimestamp, "2026-12-26 10:00:00.5").At(0, 0).EpochMicros(),
           kBase + 500000);
  CHECK_EQ(OneCell(oid::kTimestamp, "1970-01-01 00:00:00").At(0, 0).EpochMicros(), 0);
  CHECK_EQ(OneCell(oid::kTimestamp, "1969-12-31 23:59:59.999999").At(0, 0).EpochMicros(), -1);
  CHECK_TRUE(OneCell(oid::kTimestamptz, "2026-12-26 10:00:00+00").At(0, 0).kind() ==
             Value::Kind::kTimestamp);
  CHECK_TRUE(OneCell(oid::kTimestamptz, "2026-12-26 10:00:00+00").At(0, 0).RawText() ==
             "2026-12-26 10:00:00+00");

  // 非法日期 / 无穷 / 带 BC 后缀 → kRaw + 计数（不静默给 0）。
  const std::uint64_t before = RawFallbackCount();
  CHECK_TRUE(OneCell(oid::kTimestamp, "2026-13-01 00:00:00").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kTimestamp, "2026-02-30 00:00:00").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kTimestamptz, "infinity").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kTimestamptz, "-infinity").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kTimestamp, "2026-12-26 25:00:00").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_EQ(RawFallbackCount(), before + 5);
}

// ---------------------------------------------------------------- §19.1 G8

UVPP_TEST(pg_result, DateDecodesToUtcMidnight) {
  // 2026-12-26 00:00:00 UTC
  constexpr std::int64_t kDate = 1798243200000000ll;
  CHECK_EQ(OneCell(oid::kDate, "2026-12-26").At(0, 0).EpochMicros(), kDate);
  CHECK_TRUE(OneCell(oid::kDate, "2026-12-26").At(0, 0).kind() == Value::Kind::kTimestamp);
  CHECK_EQ(OneCell(oid::kDate, "1970-01-01").At(0, 0).EpochMicros(), 0);
  // 闰年 2 月 29 日合法，平年 2 月 29 日非法。
  CHECK_TRUE(OneCell(oid::kDate, "2024-02-29").At(0, 0).kind() == Value::Kind::kTimestamp);
  const std::uint64_t before = RawFallbackCount();
  CHECK_TRUE(OneCell(oid::kDate, "2026-02-29").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_TRUE(OneCell(oid::kDate, "2026-12-26 BC").At(0, 0).kind() == Value::Kind::kRaw);
  CHECK_EQ(RawFallbackCount(), before + 2);
}

// ---------------------------------------------------------------- §19.1 G9

UVPP_TEST(pg_result, TextBearingTypesKeepUtf8AndEmbeddedNul) {
  // UTF-8 多字节：原样保留，不按字符集转码。
  const Value utf8 = OneCell(oid::kText, "块-你好-🚀").At(0, 0);
  CHECK_TRUE(utf8.kind() == Value::Kind::kText);
  CHECK_TRUE(utf8.Text() == "块-你好-🚀");

  // 内嵌 0x00：文本形态就带 NUL，长度必须按 size 走（FromText 用 std::string）。
  std::string with_nul("ab");
  with_nul.push_back('\0');
  with_nul.append("cd");
  const Value nul = OneCell(oid::kText, with_nul).At(0, 0);
  CHECK_TRUE(nul.kind() == Value::Kind::kText);
  CHECK_EQ(nul.Text().size(), 5u);
  CHECK_TRUE(nul.Text() == with_nul);

  // 文本类 OID 全部走 kText：varchar / name / unknown / uuid（默认原样 36 字符）/ json / jsonb。
  const Oid text_like[] = {oid::kVarchar, oid::kName, oid::kUnknown, oid::kUuid, oid::kJson,
                           oid::kJsonb};
  for (Oid type : text_like) {
    const Value v = OneCell(type, "payload").At(0, 0);
    CHECK_TRUE(v.kind() == Value::Kind::kText);
    CHECK_TRUE(v.Text() == "payload");
  }
  const Value uuid = OneCell(oid::kUuid, "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11").At(0, 0);
  CHECK_TRUE(uuid.kind() == Value::Kind::kText);
  CHECK_EQ(uuid.Text().size(), 36u);
  // kText 的 RawText 与 Text 同源。
  CHECK_TRUE(utf8.RawText() == utf8.Text());
}

// ---------------------------------------------------------------- §19.1 G10

UVPP_TEST(pg_result, NullsAreRealNullsNotEmptyStrings) {
  std::vector<std::vector<std::string>> rows = {{"t", "7", ""}, {"f", "8", "x"}};
  std::vector<std::vector<bool>> nulls = {{false, true, false}, {false, false, true}};
  const ResultSet set = ResultSet::FromText({oid::kBool, oid::kInt4, oid::kText}, rows, nulls);

  const Value null_int = set.At(0, 1);
  CHECK_TRUE(null_int.IsNull());
  CHECK_TRUE(null_int.kind() == Value::Kind::kNull);
  CHECK_TRUE(null_int.Text().empty());
  CHECK_TRUE(null_int.RawText().empty());
  CHECK_EQ(null_int.AsInt(), 0);

  const Value null_text = set.At(1, 2);
  CHECK_TRUE(null_text.IsNull());
  CHECK_TRUE(null_text.RawText().empty());

  // 空字符串（非 NULL）仍是 kText，不是 NULL。
  const Value empty_text = set.At(0, 2);
  CHECK_TRUE(!empty_text.IsNull());
  CHECK_TRUE(empty_text.kind() == Value::Kind::kText);
  CHECK_TRUE(empty_text.Text().empty());

  // 非 NULL 的格子正常解码。
  CHECK_TRUE(set.At(0, 0).AsBool());
  CHECK_EQ(set.At(1, 1).AsInt(), 8);

  // nulls 比 rows 短：缺的部分按非 NULL 处理（不越界）。
  const ResultSet partial =
      ResultSet::FromText({oid::kInt4}, {{"1"}, {"2"}}, {{false}});
  CHECK_EQ(partial.At(1, 0).AsInt(), 2);
}

// ---------------------------------------------------------------- §19.1 G11

UVPP_TEST(pg_result, NumericFallsBackToRawWithOid) {
  const std::uint64_t before = RawFallbackCount();
  const Value numeric = OneCell(oid::kNumeric, "12.3400").At(0, 0);
  CHECK_TRUE(numeric.kind() == Value::Kind::kRaw);
  CHECK_EQ(numeric.raw_oid(), oid::kNumeric);
  CHECK_TRUE(numeric.Bytes() == "12.3400");
  CHECK_TRUE(numeric.RawText() == "12.3400");
  CHECK_EQ(RawFallbackCount(), before + 1);

  // 未登记的 OID（数组 / 自定义类型）同样走逃生通道，且只计一次。
  const Value unknown_oid = OneCell(1009, "{a,b}").At(0, 0);
  CHECK_TRUE(unknown_oid.kind() == Value::Kind::kRaw);
  CHECK_EQ(unknown_oid.raw_oid(), 1009u);
  CHECK_TRUE(unknown_oid.Bytes() == "{a,b}");

  // 列元信息：列名（FromText 恒空）/ 列类型 / 行列数 / is_command / affected_rows。
  const ResultSet set = ResultSet::FromText(
      {oid::kInt4, oid::kNumeric}, {{"1", "2.5"}, {"3", "4.5"}});
  CHECK_EQ(set.rows(), 2u);
  CHECK_EQ(set.cols(), 2u);
  CHECK_TRUE(!set.is_command());
  CHECK_EQ(set.affected_rows(), 0u);
  CHECK_EQ(set.column_type(1), oid::kNumeric);
  CHECK_EQ(set.column_type(9), 0u);
  CHECK_TRUE(set.column_name(0).empty());
  CHECK_TRUE(set.handle() == nullptr);
  CHECK_TRUE(set.At(1, "missing").IsNull());
}

// ---------------------------------------------------------------- §19.1 G12

UVPP_TEST(pg_result, OutOfBoundsReturnsNullAndCountsExactly) {
  const ResultSet set = ResultSet::FromText({oid::kInt4}, {{"42"}});
  const std::uint64_t before = OobAccessCount();
  CHECK_TRUE(set.At(1, 0).IsNull());   // 行越界
  CHECK_TRUE(set.At(0, 1).IsNull());   // 列越界
  CHECK_TRUE(set.At(0, "id").IsNull());  // FromText 无列名
  CHECK_EQ(set.At(0, 0).AsInt(), 42);
  CHECK_EQ(OobAccessCount(), before + 3);
}

}  // namespace
