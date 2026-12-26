// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_STORE_REDIS_REDIS_ERROR_H_
#define UVPP_STORE_REDIS_REDIS_ERROR_H_

/// @file redis_error.h
/// @brief Redis 错误行（`-ERR …` / `-MOVED slot host:port` / …）的分类与解析。
///
/// 两层错误不混（`PLAN-REDIS` §4-1）：传输/协议失败走 `Result::error() < 0`，连接随即不可用；
/// 而 Redis 的 `-…` 错误是**值**（`Reply::Type::kError`），拿到它时连接仍然是好的。
/// 本文件只负责把 `Reply::View()` 那行文本变成结构化的 `RedisError`。
///
/// 分类是**纯粹的前缀匹配**：不做正则、不做 locale、不查表。`MOVED`/`ASK` 是唯一需要解析
/// 参数的两类（`<slot> <host:port>`），解析失败时退回 `kGeneric` 并保留原文——绝不把
/// 一句畸形错误当成重定向去连一个来路不明的端点。

#include <cstdint>
#include <string>
#include <string_view>

#include <uvpp/core/export.h>

namespace uvpp {
namespace store {
namespace redis {

enum class ErrorKind {
  kGeneric,         ///< `-ERR ...` 以及一切未能归类的错误
  kAuth,            ///< `NOAUTH` / `WRONGPASS` / `NOPERM`
  kWrongType,       ///< `WRONGTYPE`
  kNoScript,        ///< `NOSCRIPT`
  kBusy,            ///< `BUSY` / `LOADING`
  kOom,             ///< `OOM`
  kReadOnly,        ///< `READONLY`
  kMoved,           ///< `MOVED <slot> <host:port>`
  kAsk,             ///< `ASK <slot> <host:port>`
  kTryAgain,        ///< `TRYAGAIN` / `CLUSTERDOWN`
  kCrossSlot,       ///< `CROSSSLOT`
  kUnknownCommand,  ///< `ERR unknown command ...`
};

/// 一条已分类的 Redis 错误。`text` 是去掉前导 `-` 的原始错误行（始终保留，便于日志排查）。
struct UVPP_API RedisError {
  ErrorKind kind = ErrorKind::kGeneric;
  std::uint16_t slot = 0;  ///< 仅 kMoved / kAsk 有效
  std::string endpoint;    ///< 仅 kMoved / kAsk 有效，原始 "host:port" 文本（不解析也不校验）
  std::string text;        ///< 原始错误行，不含前导 '-'
};

namespace detail {

/// 取首个空白之前的 token。`text` 非空时结果长度恒 >= 1。
inline std::string_view FirstErrorToken(std::string_view text) {
  const std::size_t pos = text.find(' ');
  return pos == std::string_view::npos ? text : text.substr(0, pos);
}

/// 读一个 0..16383 的规范十进制 slot（无 '+'、无前导零）。
inline bool ParseRedirectSlot(std::string_view text, std::uint16_t* slot) {
  if (text.empty() || text.size() > 5) return false;
  if (text.size() > 1 && text.front() == '0') return false;
  std::uint32_t value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    value = value * 10 + static_cast<std::uint32_t>(c - '0');
  }
  if (value > 16383) return false;
  *slot = static_cast<std::uint16_t>(value);
  return true;
}

/// 解析 `MOVED <slot> <host:port>` / `ASK <slot> <host:port>`；任何字段缺失或不合法都返回 false。
inline bool ParseRedirection(std::string_view text, std::uint16_t* slot, std::string* endpoint) {
  const std::size_t first = text.find(' ');
  if (first == std::string_view::npos) return false;
  std::string_view rest = text.substr(first + 1);
  while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
  const std::size_t second = rest.find(' ');
  if (second == std::string_view::npos) return false;
  const std::string_view slot_text = rest.substr(0, second);
  rest.remove_prefix(second + 1);
  while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
  const std::size_t third = rest.find(' ');
  const std::string_view endpoint_text =
      third == std::string_view::npos ? rest : rest.substr(0, third);
  if (endpoint_text.empty()) return false;
  if (!ParseRedirectSlot(slot_text, slot)) return false;
  endpoint->assign(endpoint_text.data(), endpoint_text.size());
  return true;
}

}  // namespace detail

/// 把一个 `-…` 错误行（可带也可不带前导 `-`）分类。
///
/// * `MOVED`/`ASK` 之后的 `<slot>` 必须是 0..16383 的十进制、`<host:port>` 必须非空，
///   否则整条归 `kGeneric`（`slot=0`、`endpoint` 为空），绝不半解析。
/// * 用 `text` 里首个空格之前的那段做前缀判定（`ERR unknown command` 特判为
///   `kUnknownCommand`）；其余未知文本一律 `kGeneric`。
///
/// header-only（与 `redis_resp.h` 一样）：协议层不产生任何库内符号，`UVPP_REDIS=OFF`
/// 的构型下测试也能直接链接到它。
inline RedisError Classify(std::string_view error_line) {
  RedisError error;
  if (!error_line.empty() && error_line.front() == '-') error_line.remove_prefix(1);
  error.text.assign(error_line.data(), error_line.size());

  const std::string_view token = detail::FirstErrorToken(error_line);

  if (token == "MOVED" || token == "ASK") {
    std::uint16_t slot = 0;
    std::string endpoint;
    if (detail::ParseRedirection(error_line, &slot, &endpoint)) {
      error.kind = token == "MOVED" ? ErrorKind::kMoved : ErrorKind::kAsk;
      error.slot = slot;
      error.endpoint = std::move(endpoint);
    }
    return error;
  }
  if (token == "WRONGTYPE") {
    error.kind = ErrorKind::kWrongType;
  } else if (token == "NOAUTH" || token == "WRONGPASS" || token == "NOPERM") {
    error.kind = ErrorKind::kAuth;
  } else if (token == "NOSCRIPT") {
    error.kind = ErrorKind::kNoScript;
  } else if (token == "BUSY" || token == "LOADING") {
    error.kind = ErrorKind::kBusy;
  } else if (token == "OOM") {
    error.kind = ErrorKind::kOom;
  } else if (token == "READONLY") {
    error.kind = ErrorKind::kReadOnly;
  } else if (token == "TRYAGAIN" || token == "CLUSTERDOWN") {
    error.kind = ErrorKind::kTryAgain;
  } else if (token == "CROSSSLOT") {
    error.kind = ErrorKind::kCrossSlot;
  } else if (token == "ERR" && error_line.size() > 4 &&
             error_line.compare(4, 15, "unknown command") == 0) {
    // Redis 6+: "ERR unknown command 'X', with args beginning with: ..."
    // Redis 5 : "ERR unknown command 'X'"
    error.kind = ErrorKind::kUnknownCommand;
  }
  return error;
}

}  // namespace redis
}  // namespace store
}  // namespace uvpp

#endif  // UVPP_STORE_REDIS_REDIS_ERROR_H_