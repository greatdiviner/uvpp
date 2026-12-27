// uvpp - store::postgres SQLSTATE classification.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_error.h>

#include <uv.h>

// libpq 头只出现在 src/store/postgres/ 里；这里是唯一 include 的地方，用来做版本断言
// 与（后续批次）字段读取。
//
// `libpq-fe.h` 本身不带 `PG_VERSION_NUM`（它只在 `pg_config.h` 里，Ubuntu 14.25 的
// libpq 不转手），所以显式带上 pg_config.h 再断言；拿不到版本号的工具链宁可编译失败，
// 也不要悄悄用上一个不认识的 libpq。
#include <libpq-fe.h>

#if defined(__has_include)
#if __has_include(<pg_config.h>)
#include <pg_config.h>
#endif
#endif

#if !defined(PG_VERSION_NUM)
#error "uvpp: store::postgres cannot determine the libpq version (pg_config.h / PG_VERSION_NUM missing)"
#elif PG_VERSION_NUM < 140000
#error "uvpp: store::postgres needs libpq 14 or newer (PG_VERSION_NUM >= 140000)"
#endif

#include <cstring>
#include <string_view>

namespace uvpp {
namespace store {
namespace postgres {

const char* ErrorKindName(ErrorKind kind) noexcept {
  switch (kind) {
    case ErrorKind::kSql:
      return "sql";
    case ErrorKind::kSchema:
      return "schema";
    case ErrorKind::kConstraint:
      return "constraint";
    case ErrorKind::kConflict:
      return "conflict";
    case ErrorKind::kRetryable:
      return "retryable";
    case ErrorKind::kCanceled:
      return "canceled";
    case ErrorKind::kAuth:
      return "auth";
    case ErrorKind::kConfig:
      return "config";
    case ErrorKind::kTransport:
      return "transport";
    case ErrorKind::kUnavailable:
      return "unavailable";
  }
  return "sql";
}

namespace {

bool HasPrefix(std::string_view text, std::string_view prefix) noexcept {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

}  // namespace

// 分类表（任务书 §12.2）。只做精确码与前缀匹配，不猜：
//   23505 → kConflict；其余 23xxx（23502 / 23503 / 23514 …）→ kConstraint
//   40001 / 40P01 / 55P03 → kRetryable
//   57014 → kCanceled
//   08xxx / 57P01 → kTransport
//   28xxx → kAuth（28P01 / 28000）
//   3D000 / 53300 → kConfig
//   25006 → kUnavailable
//   42P01 / 42703 → kSchema（42601 / 42883 与其它未知码归 kSql）
ErrorKind ClassifySqlState(std::string_view sqlstate) noexcept {
  if (sqlstate.empty()) return ErrorKind::kTransport;
  const std::string_view code = sqlstate.substr(0, sqlstate.size() < 5 ? sqlstate.size() : 5);
  if (code == "23505") return ErrorKind::kConflict;
  if (HasPrefix(code, "23")) return ErrorKind::kConstraint;
  if (code == "40001" || code == "40P01" || code == "55P03") return ErrorKind::kRetryable;
  if (code == "57014") return ErrorKind::kCanceled;
  if (HasPrefix(code, "08") || code == "57P01") return ErrorKind::kTransport;
  if (HasPrefix(code, "28")) return ErrorKind::kAuth;
  if (code == "3D000" || code == "53300") return ErrorKind::kConfig;
  if (code == "25006") return ErrorKind::kUnavailable;
  if (code == "42P01" || code == "42703") return ErrorKind::kSchema;
  return ErrorKind::kSql;
}

int SqlErrorCode(ErrorKind kind) noexcept {
  switch (kind) {
    case ErrorKind::kSql:
    case ErrorKind::kConstraint:
      return UV_EINVAL;
    case ErrorKind::kSchema:
      return UV_ENOENT;
    case ErrorKind::kConflict:
      return UV_EEXIST;
    case ErrorKind::kRetryable:
      return UV_EAGAIN;
    case ErrorKind::kCanceled:
      return UV_ECANCELED;
    case ErrorKind::kAuth:
      return UV_EACCES;
    case ErrorKind::kConfig:
      return UV_ECONNREFUSED;
    case ErrorKind::kTransport:
      return UV_EPIPE;
    case ErrorKind::kUnavailable:
      return UV_EROFS;
  }
  return UV_EINVAL;
}

int ConnectErrorFromMessage(std::string_view message) noexcept {
  auto has = [message](std::string_view needle) {
    return message.find(needle) != std::string_view::npos;
  };
  // 建连阶段没有 PGresult、没有 SQLSTATE，只能从 libpq 的英文报文里认几条稳定子串。
  // 认不出的统一 UV_ECONNREFUSED：原文在 Connection::last_error() 里，不在这里猜细节。
  if (has("Connection refused")) return UV_ECONNREFUSED;
  if (has("timeout expired") || has("timeout")) return UV_ETIMEDOUT;
  if (has("password authentication failed") || has("authentication failed") ||
      has("no pg_hba.conf entry") || has("role \"")) {
    return UV_EACCES;
  }
  if (has("could not translate host name") || has("Name or service not known") ||
      has("Temporary failure in name resolution") || has("unknown host")) {
    return UV_EAI_NONAME;
  }
  if (has("server does not support SSL") || has("SSL error") ||
      has("could not establish SSL connection") || has("certificate verify failed")) {
    return UV_EPROTO;
  }
  return UV_ECONNREFUSED;
}

SqlError Classify(PgResult* res) {
  SqlError error;
  if (res == nullptr) return error;
  const char* state = PQresultErrorField(res, PG_DIAG_SQLSTATE);
  if (state == nullptr || state[0] == '\0') {
    // 有 PGresult 却没有 SQLSTATE：libpq 只在连接级失败（服务端断连 / 协议错）时这样产出。
    error.kind = ErrorKind::kTransport;
    state = nullptr;
  } else {
    std::strncpy(error.sqlstate, state, sizeof(error.sqlstate) - 1);
    error.sqlstate[sizeof(error.sqlstate) - 1] = '\0';
    error.kind = ClassifySqlState(std::string_view(error.sqlstate, std::strlen(error.sqlstate)));
  }
  const char* message = PQresultErrorField(res, PG_DIAG_MESSAGE_PRIMARY);
  if (message != nullptr) error.message = message;
  const char* detail = PQresultErrorField(res, PG_DIAG_MESSAGE_DETAIL);
  if (detail != nullptr) error.detail = detail;
  const char* hint = PQresultErrorField(res, PG_DIAG_MESSAGE_HINT);
  if (hint != nullptr) error.hint = hint;
  return error;
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
