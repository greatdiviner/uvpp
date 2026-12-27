// uvpp - store::postgres parameter encoding.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_param.h>

#include <uv.h>

#include <cstdio>
#include <ctime>

#include <uvpp/core/error.h>

namespace uvpp {
namespace store {
namespace postgres {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

void AppendHex(std::string* out, std::string_view raw) {
  out->push_back('\\');
  out->push_back('x');
  out->reserve(out->size() + raw.size() * 2);
  for (unsigned char byte : raw) {
    out->push_back(kHexDigits[byte >> 4]);
    out->push_back(kHexDigits[byte & 0x0F]);
  }
}

}  // namespace

Param Param::Null() { return Param(); }

Param Param::Text(std::string_view value) {
  Param param;
  param.is_null_ = false;
  param.encoded_.assign(value);
  return param;
}

Param Param::Int(std::int64_t value) {
  Param param;
  param.is_null_ = false;
  param.encoded_ = std::to_string(value);
  return param;
}

Param Param::Bool(bool value) {
  Param param;
  param.is_null_ = false;
  param.encoded_ = value ? "t" : "f";
  return param;
}

Param Param::Bytes(std::string_view raw) {
  Param param;
  param.is_null_ = false;
  AppendHex(&param.encoded_, raw);
  return param;
}

// 文本时间戳：`2026-12-26 10:00:00.123456+00`。`DateStyle='ISO, MDY'` 与
// `TimeZone='UTC'` 已在建连时钉死，所以这里不需要关心服务端会话的时区设置。
Param Param::Timestamp(std::int64_t epoch_micros) {
  Param param;
  param.is_null_ = false;
  // 向下取整拆秒：C++ 的 `/` 与 `%` 对负数向零截断，直接拆会把 -1 µs 拆成
  // `1970-01-01 00:00:00.-00001`（负的微秒字段）。
  std::int64_t seconds = epoch_micros / 1000000;
  std::int64_t micros = epoch_micros % 1000000;
  if (micros < 0) {
    micros += 1000000;
    --seconds;
  }
  const std::time_t t = static_cast<std::time_t>(seconds);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif
  char buffer[40];
  const int written = std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d.%06lld+00",
                                    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                                    tm.tm_min, tm.tm_sec, static_cast<long long>(micros));
  if (written > 0) param.encoded_.assign(buffer, static_cast<std::size_t>(written));
  return param;
}

Param Param::Json(std::string_view raw) { return Text(raw); }

// `$n` 线性扫描：跳过 `$$` / 引号 / 注释里的内容，最大编号必须等于参数个数。
// 不认识 `'...'` 里嵌套的 `''` 转义以外的东西——这是刻意的：SQL 解析不归这里管，
// 这里只挡住"参数个数与占位符不匹配"这一种低级错误，剩下的交给服务端。
Result<Query> Query::Make(std::string_view sql, std::span<const Param> params) {
  if (sql.empty()) return Error(UV_EINVAL);

  int max_index = 0;
  std::vector<bool> seen(1, false);  // seen[n] = 占位符 $n 出现过
  bool in_single = false;
  bool in_double = false;
  for (std::size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    if (in_single) {
      if (c == '\'') {
        if (i + 1 < sql.size() && sql[i + 1] == '\'') {
          ++i;  // 转义的引号
        } else {
          in_single = false;
        }
      }
      continue;
    }
    if (in_double) {
      if (c == '"') in_double = false;
      continue;
    }
    if (c == '\'') {
      in_single = true;
      continue;
    }
    if (c == '"') {
      in_double = true;
      continue;
    }
    if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
      while (i < sql.size() && sql[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
      // 块注释（PostgreSQL 允许嵌套 `/* /* */ */`）。
      int depth = 1;
      i += 2;
      while (i < sql.size()) {
        if (sql[i] == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
          ++depth;
          i += 2;
        } else if (sql[i] == '*' && i + 1 < sql.size() && sql[i + 1] == '/') {
          --depth;
          i += 2;
          if (depth == 0) break;
        } else {
          ++i;
        }
      }
      if (i > sql.size()) i = sql.size();
      if (depth == 0) --i;  // 外层循环的 ++i 会落到闭合 `/` 之后
      continue;
    }
    if (c != '$') continue;
    std::size_t j = i + 1;
    int index = 0;
    while (j < sql.size() && sql[j] >= '0' && sql[j] <= '9') {
      index = index * 10 + (sql[j] - '0');
      ++j;
    }
    if (j == i + 1) continue;  // 不是 $n（可能是 $$ 或标识符里的 $）
    if (index <= 0) return Error(UV_EINVAL);  // $0 不是合法参数编号
    if (index > max_index) max_index = index;
    if (static_cast<std::size_t>(index) >= seen.size()) {
      seen.resize(static_cast<std::size_t>(index) + 1, false);
    }
    seen[static_cast<std::size_t>(index)] = true;
    i = j - 1;
  }

  if (static_cast<std::size_t>(max_index) != params.size()) return Error(UV_EINVAL);
  // 编号必须覆盖 1..max（`$2` 在而 `$1` 缺席时服务端会报 08P01 / 42P02，提前拦下）。
  for (int n = 1; n <= max_index; ++n) {
    if (!seen[static_cast<std::size_t>(n)]) return Error(UV_EINVAL);
  }

  Query query;
  query.sql_.assign(sql);
  query.params_.assign(params.begin(), params.end());
  return query;
}

const char* const* Query::values() const noexcept {
  values_.clear();
  values_.reserve(params_.size());
  for (const Param& param : params_) {
    values_.push_back(param.is_null() ? nullptr : param.encoded().data());
  }
  return values_.data();
}

const int* Query::lengths() const noexcept {
  lengths_.clear();
  lengths_.reserve(params_.size());
  for (const Param& param : params_) {
    lengths_.push_back(param.is_null() ? 0 : static_cast<int>(param.encoded().size()));
  }
  return lengths_.data();
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
