// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file postgres/pg_result.h
/// @brief 结果集视图：一行一列取值、OID 解码、`kRaw` 逃生通道。
///
/// v1 只处理**文本格式**（`paramFormats = nullptr`），因此解码只需要认识一种文本形态；
/// 这依赖建连时钉死的五条 `SET`（`bytea_output='hex'`、`DateStyle='ISO, MDY'`、
/// `TimeZone='UTC'` 等，见 `PLAN-POSTGRES` §4-2）。
///
/// 两条不会崩的约定：
///
/// * `At()` 越界返回 `Value::Null()` 并递增 `pg.result.oob_access`，不抛、不发信号；
/// * 解析不了的值（`numeric`、奇数长度 hex、`int8` 溢出文本）一律落到 `Value::Kind::kRaw`，
///   原始字节留在 `Bytes()` 里，绝不静默返回 0。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/core/export.h>

struct pg_result;

namespace uvpp {
namespace store {
namespace postgres {

/// libpq 的 `PGresult`（同 `::pg_result`；与 `pg_error.h` 里的同名别名一致）。
using PgResult = ::pg_result;

/// libpq 的 `Oid`（`typedef unsigned int Oid;`）。
using Oid = unsigned int;

/// 常用 OID 常量（只登记解码表里真会走到的那些）。
namespace oid {
inline constexpr Oid kBool = 16;
inline constexpr Oid kBytea = 17;
inline constexpr Oid kChar = 18;
inline constexpr Oid kName = 19;
inline constexpr Oid kInt8 = 20;
inline constexpr Oid kInt2 = 21;
inline constexpr Oid kInt4 = 23;
inline constexpr Oid kText = 25;
inline constexpr Oid kOid = 26;
inline constexpr Oid kJson = 114;
inline constexpr Oid kFloat4 = 700;
inline constexpr Oid kFloat8 = 701;
inline constexpr Oid kUnknown = 705;
inline constexpr Oid kVarchar = 1043;
inline constexpr Oid kDate = 1082;
inline constexpr Oid kTimestamp = 1114;
inline constexpr Oid kTimestamptz = 1184;
inline constexpr Oid kNumeric = 1700;
inline constexpr Oid kUuid = 2950;
inline constexpr Oid kJsonb = 3802;
}  // namespace oid

/// 一个单元格的值。
///
/// `Value` **自带存储**（`std::string`），不是指向 `PGresult` 的视图：`ResultSet` 一析构
/// 底层缓冲就没了，视图语义会让"取出来存进 vector 再说"这种最自然的写法变成悬垂引用。
class UVPP_API Value {
 public:
  enum class Kind { kNull, kBool, kInt, kFloat, kText, kBytes, kTimestamp, kRaw };

  Value() noexcept = default;

  static Value Null() noexcept { return Value(); }
  static Value Bool(bool value) noexcept;
  static Value Int(std::int64_t value) noexcept;
  static Value Float(double value) noexcept;
  static Value Text(std::string_view text);
  static Value Bytes(std::string_view bytes);
  static Value Timestamp(std::int64_t epoch_micros) noexcept;
  /// 逃生通道：原始字节 + OID，不做任何解释。
  static Value Raw(Oid type, std::string_view bytes);

  Kind kind() const noexcept { return kind_; }
  bool IsNull() const noexcept { return kind_ == Kind::kNull; }
  [[deprecated("use IsNull")]] bool is_null() const noexcept { return IsNull(); }

  /// 非 `kInt` 时返回 0；调用方先用 `kind()` 判断。
  std::int64_t AsInt() const noexcept;
  bool AsBool() const noexcept;
  double AsFloat() const noexcept;
  /// `kText` 的原样字节；其它形态返回空。
  std::string_view Text() const noexcept;
  /// `kBytes` / `kRaw` 的字节；其它形态返回空。
  std::string_view Bytes() const noexcept;
  /// `kTimestamp` 的 UTC 微秒；其它形态返回 0。
  std::int64_t EpochMicros() const noexcept;
  /// `kRaw` 的 OID；其它形态返回 0。
  Oid raw_oid() const noexcept { return raw_oid_; }
  /// **任意非 NULL 列的原样文本**（`Value` 由 `ResultSet::At` 解出来时保留；手工构造的
  /// `Int()`/`Bool()`/… 没有原文，返回空）。`PgPoolPort` 这类"只透传文本"的适配层用它，
  /// 不必先解码再编码。
  std::string_view RawText() const noexcept;

 private:
  Kind kind_ = Kind::kNull;
  bool bool_ = false;
  std::int64_t int_ = 0;
  double float_ = 0.0;
  Oid raw_oid_ = 0;
  std::string bytes_{};   ///< kText 原文 / kBytes 解码后的字节 / kRaw 原样字节
  std::string raw_{};     ///< 解码型（kInt/kFloat/kBool/kTimestamp/kBytes）的原文

  friend class ResultSet;
  friend struct ResultAccess;
};

/// `pg.result.oob_access` 的进程内计数：越界 / 列名找不到各计一次。
///
/// PG3 起同时写入 `ClientOptions::sink`；这个计数保留下来给单测断言（不依赖指标后端）。
UVPP_API std::uint64_t OobAccessCount() noexcept;

/// `pg.decode.raw_fallback` 的进程内计数：解码失败 / 未登记 OID 落到 `kRaw` 时各计一次。
/// 它们应当只在 `numeric` 这类"故意不解码"的列上出现；出现在别的列上说明该补解码器了。
UVPP_API std::uint64_t RawFallbackCount() noexcept;

/// 一个 `PGresult` 的所有权视图（`ResultSet` 析构即 `PQclear`）。
class UVPP_API ResultSet {
 public:
  ResultSet() noexcept = default;
  ~ResultSet();
  ResultSet(const ResultSet&) = delete;
  ResultSet& operator=(const ResultSet&) = delete;
  ResultSet(ResultSet&& other) noexcept;
  ResultSet& operator=(ResultSet&& other) noexcept;

  /// 从 `PGresult` 接管所有权（`res == nullptr` 得到一个空集合）。
  static ResultSet Adopt(PgResult* res) noexcept;

  /// **仅供测试**（不经过 libpq）：用纯文本手工构造一个元组结果集，走与 `Adopt` 完全
  /// 相同的解码路径（`At` / `column_type` / 越界计数）。
  ///
  /// * `column_types`：每列的 OID，列数 = `size()`；
  /// * `rows`：每行是每列的文本形态（与 `PQgetvalue` 一致）；
  /// * `nulls`：可空。为空表示没有 NULL；非空时 `nulls[r][c] == true` 即该格为 SQL NULL
  ///   （`nulls` 可以比 `rows` 短，缺的部分按非 NULL 处理）。
  ///
  /// 这种结果集 `IsCommand()` 恒为 false、`affected_rows()` 恒为 0、列名恒为空。
  static ResultSet FromText(std::vector<Oid> column_types,
                            std::vector<std::vector<std::string>> rows,
                            std::vector<std::vector<bool>> nulls = {});

  bool IsCommand() const noexcept;
  [[deprecated("use IsCommand")]] bool is_command() const noexcept { return IsCommand(); }
  std::uint64_t affected_rows() const noexcept;
  std::size_t rows() const noexcept;
  std::size_t cols() const noexcept;
  std::string_view column_name(std::size_t col) const noexcept;
  Oid column_type(std::size_t col) const noexcept;

  /// 越界返回 `Value::Null()` 且 `pg.result.oob_access` 计一次。
  Value At(std::size_t row, std::size_t col) const;
  /// 按列名查；列名不存在返回 `Value::Null()`（同样计数）。
  Value At(std::size_t row, std::string_view col) const;

  /// 底层句柄（只读用途；所有权仍在本对象）。
  PgResult* handle() const noexcept;

 private:
  struct TextData;

  PgResult* res_ = nullptr;
  std::shared_ptr<TextData> text_;  ///< 非空时走 `FromText` 的纯文本路径（测试用）
};

/// 一次 `Execute` 的结果：`PQsendQueryParams` 可能产生多个结果集，按服务端顺序排列。
class UVPP_API QueryResult {
 public:
  QueryResult() noexcept = default;
  explicit QueryResult(std::vector<ResultSet> sets) noexcept : sets_(std::move(sets)) {}

  std::size_t size() const noexcept { return sets_.size(); }
  bool empty() const noexcept { return sets_.empty(); }
  const ResultSet& At(std::size_t index) const;
  /// 只有一条结果集时的便捷入口；条数不为 1 时返回一个空集合。
  const ResultSet& Single() const noexcept;
  const std::vector<ResultSet>& sets() const noexcept { return sets_; }

 private:
  std::vector<ResultSet> sets_;
  static const ResultSet& Empty() noexcept;
};

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
