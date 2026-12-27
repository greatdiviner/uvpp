// uvpp - 测试专用：把 `PGTEST_DSN`（libpq URL 或 key=value）解析成 `ConnectionOptions`。
//
// 只有真库门控用例（PGTEST_DSN）用得到；本机未设 DSN 时调用方打印 SKIP 并直接返回。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/store/postgres/pg_connection.h>

#include <cstdint>
#include <cstdlib>
#include <string>

namespace uvpp_test {

/// 支持 libpq URL（`postgresql://user:pass@host:port/dbname?sslmode=disable`）与
/// key=value（`host=... port=... dbname=... user=... password=...`）两种写法。
/// 返回 false 时 `*error` 写原因。
inline bool ParseDsnForTest(const std::string& dsn,
                            uvpp::store::postgres::ConnectionOptions* out, std::string* error) {
  using uvpp::store::postgres::ConnectionOptions;
  ConnectionOptions options;
  options.sslmode = "disable";
  options.application_name = "uvpp-test";
  const auto scheme = dsn.find("://");
  if (scheme != std::string::npos) {
    std::string rest = dsn.substr(scheme + 3);
    std::string query;
    const auto qpos = rest.find('?');
    if (qpos != std::string::npos) {
      query = rest.substr(qpos + 1);
      rest = rest.substr(0, qpos);
    }
    std::string userinfo;
    const auto at = rest.rfind('@');
    if (at != std::string::npos) {
      userinfo = rest.substr(0, at);
      rest = rest.substr(at + 1);
    }
    if (!userinfo.empty()) {
      const auto colon = userinfo.find(':');
      if (colon == std::string::npos) {
        options.user = userinfo;
      } else {
        options.user = userinfo.substr(0, colon);
        options.password = userinfo.substr(colon + 1);
      }
    }
    const auto slash = rest.find('/');
    std::string hostport = slash == std::string::npos ? rest : rest.substr(0, slash);
    if (slash != std::string::npos) options.dbname = rest.substr(slash + 1);
    const auto colon = hostport.rfind(':');
    if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
      options.host = hostport.substr(0, colon);
      options.port = static_cast<std::uint16_t>(std::atoi(hostport.substr(colon + 1).c_str()));
    } else {
      options.host = hostport;
    }
    std::size_t start = 0;
    while (start < query.size()) {
      auto end = query.find('&', start);
      if (end == std::string::npos) end = query.size();
      const std::string pair = query.substr(start, end - start);
      const auto eq = pair.find('=');
      if (eq != std::string::npos && pair.substr(0, eq) == "sslmode") {
        options.sslmode = pair.substr(eq + 1);
      }
      start = end + 1;
    }
  } else {
    // key=value：按空白切 token（值里不含引号/空格，测试 DSN 足够）。
    std::size_t pos = 0;
    while (pos < dsn.size()) {
      while (pos < dsn.size() && dsn[pos] == ' ') ++pos;
      std::size_t end = pos;
      while (end < dsn.size() && dsn[end] != ' ') ++end;
      const std::string token = dsn.substr(pos, end - pos);
      pos = end + 1;
      const auto eq = token.find('=');
      if (eq == std::string::npos) continue;
      const std::string key = token.substr(0, eq);
      std::string value = token.substr(eq + 1);
      if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'') {
        value = value.substr(1, value.size() - 2);
      }
      if (key == "host") options.host = value;
      else if (key == "hostaddr") options.hostaddr = value;
      else if (key == "port") options.port = static_cast<std::uint16_t>(std::atoi(value.c_str()));
      else if (key == "dbname") options.dbname = value;
      else if (key == "user") options.user = value;
      else if (key == "password") options.password = value;
      else if (key == "sslmode") options.sslmode = value;
    }
  }
  if (options.host.empty() && options.hostaddr.empty()) {
    *error = "PGTEST_DSN: missing host";
    return false;
  }
  if (options.host.empty()) options.host = options.hostaddr;
  if (options.hostaddr.empty() && (options.host == "localhost" || options.host == "127.0.0.1")) {
    options.hostaddr = "127.0.0.1";
  }
  *out = std::move(options);
  return true;
}
}  // namespace uvpp_test
