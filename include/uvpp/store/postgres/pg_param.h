// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file postgres/pg_param.h
/// @brief 参数编码与语句组装：全文本格式，`bytea` 走 `\x` hex。
///
/// 两条铁律（`PLAN-POSTGRES` §11）：
///
/// 1. **禁止把值拼进 SQL 字符串**：`Query::Make` 只接受完整 SQL + 参数数组。
/// 2. `paramTypes = nullptr` 依赖服务端按上下文推断类型，所以 `SELECT $1` 这类语句
///    必须由调用方显式 cast（`$1::bytea`）。`Query::Make` 不做 SQL 解析。
///
/// `Query::Make` 会做一次 `$n` 线性扫描：最大编号必须等于参数个数，否则提前返回
/// `UV_EINVAL`，而不是把 `08P01 protocol_violation` 留给服务端。

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace store {
namespace postgres {

/// 一个待绑定参数：只保留"已经编码好的文本形态"。
class UVPP_API Param {
 public:
  Param() = default;

  static Param Null();
  static Param Text(std::string_view value);
  static Param Int(std::int64_t value);
  static Param Bool(bool value);
  /// 原始字节 → `\x` + 小写 hex（与 `bytea_output` 无关，输入语法两套都接受）。
  static Param Bytes(std::string_view raw);
  /// UTC 微秒 → `2026-12-26 10:00:00.123456+00`。
  static Param Timestamp(std::int64_t epoch_micros);
  /// 与 `Text` 编码相同，只做语义标注（`json` / `jsonb` 走文本）。
  static Param Json(std::string_view raw);

  bool IsNull() const noexcept { return is_null_; }
  [[deprecated("use IsNull")]] bool is_null() const noexcept { return IsNull(); }
  /// 已编码的文本；`IsNull()` 为真时为空。
  std::string_view encoded() const noexcept { return encoded_; }

 private:
  bool is_null_ = true;
  std::string encoded_;
};

/// 一条参数化语句：SQL 与参数同源生成，`$n` 编号与 `values()` 一一对应。
class UVPP_API Query {
 public:
  Query() = default;

  /// `$n` 的最大编号必须等于 `params.size()`，否则 `UV_EINVAL`。
  static Result<Query> Make(std::string_view sql, std::span<const Param> params);

  std::string_view sql() const noexcept { return sql_; }
  int argc() const noexcept { return static_cast<int>(params_.size()); }
  /// 供 `PQsendQueryParams` 使用的指针数组；`NULL` 参数在其中是 `nullptr`。
  ///
  /// **每次调用都重建缓存**：`Query` 是可拷贝/可移动的值类型，缓存在构造期算好的指针会在
  /// 移动后指向旧对象（SSO 字符串尤其致命）。返回的指针在下一次调用前有效。
  const char* const* values() const noexcept;
  const int* lengths() const noexcept;
  const Param& param(std::size_t index) const noexcept { return params_[index]; }

 private:
  std::string sql_;
  std::vector<Param> params_;
  mutable std::vector<const char*> values_;
  mutable std::vector<int> lengths_;
};

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
