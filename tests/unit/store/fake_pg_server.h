// uvpp - 假 PostgreSQL 服务端（测试专用：不需要真实 postgres，跨 POSIX/Windows 的阻塞
// socket 小实现）。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
// 用 `#if !defined` 而不是 `#ifndef`：`scripts/ci/check_include_guards.py` 把
// `#ifndef X` + `#define X` 当作头文件的宏包含保护，会误报。
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using FakePgSocket = SOCKET;
#define FAKE_PG_INVALID_SOCKET INVALID_SOCKET
#define FAKE_PG_CLOSE_SOCKET ::closesocket
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using FakePgSocket = int;
#define FAKE_PG_INVALID_SOCKET (-1)
#define FAKE_PG_CLOSE_SOCKET ::close
#endif

/// 只实现 libpq 客户端会用到的子集：SSLRequest（回 'N'）、Startup（回 AuthenticationOk +
/// ParameterStatus ×9 + BackendKeyData(4242, 987654321) + ReadyForQuery）、CancelRequest
/// （只记账）、Simple Query（按 `;` 拆条）、Extended Query（P/B/D/E/S/C/H）。
///
/// 应答由可替换的 `Handler(sql)` 决定；默认：会话初始化的五条 `SET` 回 `SET`，
/// `BEGIN`/`COMMIT`/`ROLLBACK` 回同名标签，其它语句回 `OK`（测试应显式设 handler）。
class FakePgServer {
 public:
  struct Column {
    std::string name;
    std::uint32_t type_oid = 23;  ///< int4
  };

  struct Result {
    enum class Kind { kRows, kCommand, kError, kSilent };
    Kind kind = Kind::kCommand;
    std::vector<Column> columns;
    std::vector<std::vector<std::optional<std::string>>> rows;
    std::string command_tag = "OK";
    std::string sqlstate = "XX000";
    std::string message = "fake error";

    static Result Rows(std::vector<Column> cols,
                       std::vector<std::vector<std::optional<std::string>>> data,
                       std::string tag = "") {
      Result result;
      result.kind = Kind::kRows;
      result.columns = std::move(cols);
      result.rows = std::move(data);
      result.command_tag = std::move(tag);
      return result;
    }
    static Result Command(std::string tag) {
      Result result;
      result.kind = Kind::kCommand;
      result.command_tag = std::move(tag);
      return result;
    }
    static Result Error(std::string state, std::string text) {
      Result result;
      result.kind = Kind::kError;
      result.sqlstate = std::move(state);
      result.message = std::move(text);
      return result;
    }
    /// 什么都不回（查询超时 / 取消用）。
    static Result Silent() {
      Result result;
      result.kind = Kind::kSilent;
      return result;
    }
  };

  using Handler = std::function<Result(const std::string& sql)>;

  /// 归还的 pid / secret 常量（BackendKeyData）；CancelRequest 应带上这两个值。
  static constexpr std::int32_t kBackendPid = 4242;
  static constexpr std::int32_t kBackendSecret = 987654321;

  FakePgServer() {
    EnsureSockets();
    listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_ == FAKE_PG_INVALID_SOCKET) return;
    int one = 1;
    ::setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one),
                 sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      CloseRaw(listen_);
      listen_ = FAKE_PG_INVALID_SOCKET;
      return;
    }
    if (::listen(listen_, 16) != 0) {
      CloseRaw(listen_);
      listen_ = FAKE_PG_INVALID_SOCKET;
      return;
    }
    sockaddr_in bound{};
#ifdef _WIN32
    int bound_len = sizeof(bound);
#else
    socklen_t bound_len = sizeof(bound);
#endif
    if (::getsockname(listen_, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
      CloseRaw(listen_);
      listen_ = FAKE_PG_INVALID_SOCKET;
      return;
    }
    port_ = ntohs(bound.sin_port);
    accept_thread_ = std::thread([this]() { AcceptLoop(); });
  }

  ~FakePgServer() { Stop(); }

  FakePgServer(const FakePgServer&) = delete;
  FakePgServer& operator=(const FakePgServer&) = delete;

  std::uint16_t port() const noexcept { return port_; }

  void SetHandler(Handler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    handler_ = std::move(handler);
  }

  /// 让 Startup 以 FATAL 错误拒绝（如 `53300` "sorry, too many clients already"）；
  /// 传空 state 取消拒绝。只影响之后的新连接。
  void SetStartupError(std::string sqlstate, std::string message) {
    std::lock_guard<std::mutex> lock(mutex_);
    startup_error_state_ = std::move(sqlstate);
    startup_error_message_ = std::move(message);
  }

  /// 已完成 Startup 握手的连接数（每次成功建连 +1；不随断开减少）。
  int connections() const { return connections_.load(std::memory_order_acquire); }

  /// 断开当前所有客户端连接（"杀连接"用）；下一个 accept 循环继续服务新连接。
  void DropClients() {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    for (FakePgSocket sock : clients_) {
#ifdef _WIN32
      ::shutdown(sock, SD_BOTH);
#else
      ::shutdown(sock, SHUT_RDWR);
#endif
    }
  }

  std::vector<std::string> Queries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queries_;
  }

  void ClearQueries() {
    std::lock_guard<std::mutex> lock(mutex_);
    queries_.clear();
  }

  /// 记录过的 SQL 里包含 `needle` 的条数。
  int CountQueries(const std::string& needle) const {
    std::lock_guard<std::mutex> lock(mutex_);
    int count = 0;
    for (const auto& sql : queries_) {
      if (sql.find(needle) != std::string::npos) ++count;
    }
    return count;
  }

  int cancel_requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancel_requests_;
  }

  std::int32_t last_cancel_pid() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_cancel_pid_;
  }

  std::int32_t last_cancel_secret() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_cancel_secret_;
  }

  /// 等 CancelRequest 到账（同时轮询 cancel_requests），超时返回 false。
  bool WaitCancelRequest(std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lock(mutex_);
    return cancel_cv_.wait_for(lock, timeout, [this]() { return cancel_requests_ > 0; });
  }

  void Stop() {
    if (stopped_.exchange(true)) return;
    if (listen_ != FAKE_PG_INVALID_SOCKET) {
      CloseRaw(listen_);
      listen_ = FAKE_PG_INVALID_SOCKET;
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    {
      std::lock_guard<std::mutex> lock(clients_mutex_);
      for (FakePgSocket sock : clients_) {
#ifdef _WIN32
        ::shutdown(sock, SD_BOTH);
#else
        ::shutdown(sock, SHUT_RDWR);
#endif
      }
    }
    std::vector<std::thread> workers;
    {
      std::lock_guard<std::mutex> lock(workers_mutex_);
      workers.swap(workers_);
    }
    for (auto& worker : workers) {
      if (worker.joinable()) worker.join();
    }
  }

 private:
  static void EnsureSockets() {
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, []() {
      WSADATA data;
      (void)WSAStartup(MAKEWORD(2, 2), &data);
    });
#endif
  }

  static void CloseRaw(FakePgSocket sock) {
    if (sock != FAKE_PG_INVALID_SOCKET) FAKE_PG_CLOSE_SOCKET(sock);
  }

  static void AppendU16(std::string& out, std::uint16_t value) {
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
  }

  static void AppendU32(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>((value >> 24) & 0xFF));
    out.push_back(static_cast<char>((value >> 16) & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
  }

  static std::uint32_t ReadU32(const char* p) {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) << 24) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 8) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(p[3]));
  }

  static std::string ReadCString(const std::string& body, std::size_t* pos) {
    const std::size_t start = *pos;
    while (*pos < body.size() && body[*pos] != '\0') ++(*pos);
    std::string out = body.substr(start, *pos - start);
    if (*pos < body.size()) ++(*pos);
    return out;
  }

  bool RecvAll(FakePgSocket sock, void* data, std::size_t size) const {
    char* p = static_cast<char*>(data);
    std::size_t got = 0;
    while (got < size) {
      if (stopped_.load()) return false;
      fd_set set;
      FD_ZERO(&set);
      FD_SET(sock, &set);
      timeval tv{};
      tv.tv_sec = 0;
      tv.tv_usec = 100 * 1000;
      const int ready = ::select(static_cast<int>(sock) + 1, &set, nullptr, nullptr, &tv);
      if (ready < 0) {
#ifndef _WIN32
        if (errno == EINTR) continue;
#endif
        return false;
      }
      if (ready == 0) continue;
      const int n = ::recv(sock, p + got, static_cast<int>(size - got), 0);
      if (n <= 0) return false;
      got += static_cast<std::size_t>(n);
    }
    return true;
  }

  static bool SendAll(FakePgSocket sock, const std::string& data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
      const int n =
          ::send(sock, data.data() + sent, static_cast<int>(data.size() - sent), 0);
      if (n <= 0) return false;
      sent += static_cast<std::size_t>(n);
    }
    return true;
  }

  static void AppendMessage(std::string& out, char type, const std::string& body) {
    out.push_back(type);
    AppendU32(out, static_cast<std::uint32_t>(body.size() + 4));
    out.append(body);
  }

  static void AppendErrorResponse(std::string& out, const std::string& sqlstate,
                                  const std::string& message) {
    std::string body;
    body.push_back('S');
    body.append("ERROR");
    body.push_back('\0');
    body.push_back('V');
    body.append("ERROR");
    body.push_back('\0');
    body.push_back('C');
    body.append(sqlstate);
    body.push_back('\0');
    body.push_back('M');
    body.append(message);
    body.push_back('\0');
    body.push_back('\0');
    AppendMessage(out, 'E', body);
  }

  static void AppendCommandComplete(std::string& out, const std::string& tag) {
    std::string body = tag;
    body.push_back('\0');
    AppendMessage(out, 'C', body);
  }

  static void AppendReadyForQuery(std::string& out, char status) {
    AppendMessage(out, 'Z', std::string(1, status));
  }

  static void AppendRowDescription(std::string& out, const std::vector<Column>& columns) {
    std::string body;
    AppendU16(body, static_cast<std::uint16_t>(columns.size()));
    for (const auto& column : columns) {
      body.append(column.name);
      body.push_back('\0');
      AppendU32(body, 0);            // table oid
      AppendU16(body, 0);            // column attnum
      AppendU32(body, column.type_oid);
      AppendU16(body, 0xFFFF);       // typlen = -1（变长；libpq 不校验）
      AppendU32(body, 0xFFFFFFFFu);  // typmod = -1
      AppendU16(body, 0);            // format = text
    }
    AppendMessage(out, 'T', body);
  }

  static void AppendDataRow(std::string& out,
                            const std::vector<std::optional<std::string>>& row) {
    std::string body;
    AppendU16(body, static_cast<std::uint16_t>(row.size()));
    for (const auto& cell : row) {
      if (!cell.has_value()) {
        AppendU32(body, 0xFFFFFFFFu);  // -1 = NULL
      } else {
        AppendU32(body, static_cast<std::uint32_t>(cell->size()));
        body.append(*cell);
      }
    }
    AppendMessage(out, 'D', body);
  }

  static std::vector<std::string> SplitStatements(const std::string& sql) {
    std::vector<std::string> out;
    std::string current;
    bool in_single_quote = false;
    for (const char ch : sql) {
      if (ch == '\'') in_single_quote = !in_single_quote;
      if (ch == ';' && !in_single_quote) {
        if (!current.empty()) out.push_back(current);
        current.clear();
      } else {
        current.push_back(ch);
      }
    }
    // 只去掉尾部空白；前导空白保留不影响匹配。
    while (!current.empty() && (current.back() == ' ' || current.back() == '\n' ||
                                current.back() == '\t' || current.back() == '\r')) {
      current.pop_back();
    }
    if (!current.empty()) out.push_back(current);
    return out;
  }

  Result InvokeHandler(const std::string& sql) {
    Handler handler;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      handler = handler_;
    }
    if (handler) return handler(sql);
    // 默认行为：SET / BEGIN / COMMIT / ROLLBACK 回同名标签，其余回 OK。
    std::string trimmed = sql;
    while (!trimmed.empty() &&
           (trimmed.front() == ' ' || trimmed.front() == '\n' || trimmed.front() == '\t')) {
      trimmed.erase(trimmed.begin());
    }
    if (trimmed.rfind("SET", 0) == 0) return Result::Command("SET");
    if (trimmed.rfind("BEGIN", 0) == 0) return Result::Command("BEGIN");
    if (trimmed.rfind("COMMIT", 0) == 0) return Result::Command("COMMIT");
    if (trimmed.rfind("ROLLBACK", 0) == 0) return Result::Command("ROLLBACK");
    return Result::Command("OK");
  }

  void RecordQuery(const std::string& sql) {
    std::lock_guard<std::mutex> lock(mutex_);
    queries_.push_back(sql);
  }

  /// 把一条结果写进 `out`，并同步事务状态 `ready_status`。返回是否成功（仅用于错误分支）。
  /// 对 kError：按 `PLAN-POSTGRES` §9 的语义，事务中（'T'）出 SQL 错 → 'E'（INERROR），
  /// 事务外（'I'）保持 'I'。
  static void AppendResult(std::string& out, const Result& result, char* ready_status,
                           bool with_describe) {
    switch (result.kind) {
      case Result::Kind::kRows: {
        if (with_describe) AppendRowDescription(out, result.columns);
        for (const auto& row : result.rows) AppendDataRow(out, row);
        std::string tag = result.command_tag;
        if (tag.empty()) tag = "SELECT " + std::to_string(result.rows.size());
        AppendCommandComplete(out, tag);
        break;
      }
      case Result::Kind::kCommand: {
        if (with_describe) AppendMessage(out, 'n', "");
        AppendCommandComplete(out, result.command_tag);
        if (result.command_tag == "BEGIN") *ready_status = 'T';
        if (result.command_tag == "COMMIT" || result.command_tag == "ROLLBACK") {
          *ready_status = 'I';
        }
        break;
      }
      case Result::Kind::kError: {
        AppendErrorResponse(out, result.sqlstate, result.message);
        if (*ready_status == 'T') *ready_status = 'E';
        break;
      }
      case Result::Kind::kSilent:
        break;
    }
  }

  void AcceptLoop() {
    while (!stopped_.load()) {
      fd_set set;
      FD_ZERO(&set);
      FD_SET(listen_, &set);
      timeval tv{};
      tv.tv_sec = 0;
      tv.tv_usec = 100 * 1000;
      const int ready = ::select(static_cast<int>(listen_) + 1, &set, nullptr, nullptr, &tv);
      if (ready <= 0) continue;
      FakePgSocket client = ::accept(listen_, nullptr, nullptr);
      if (client == FAKE_PG_INVALID_SOCKET) continue;
      int one = 1;
      ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
                   sizeof(one));

      std::uint32_t first_be = 0;
      if (!RecvAll(client, &first_be, 4)) {
        CloseRaw(client);
        continue;
      }
      const std::uint32_t length = ntohl(first_be);
      if (length == 16) {
        // CancelRequest：16 字节 = len(4) + code(4=80877102) + pid(4) + secret(4)。
        std::uint32_t rest[3] = {0, 0, 0};
        if (RecvAll(client, rest, sizeof(rest))) {
          const std::uint32_t code = ntohl(rest[0]);
          if (code == 80877102u) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++cancel_requests_;
            last_cancel_pid_ = static_cast<std::int32_t>(ntohl(rest[1]));
            last_cancel_secret_ = static_cast<std::int32_t>(ntohl(rest[2]));
            cancel_cv_.notify_all();
          }
        }
        CloseRaw(client);
        continue;
      }
      if (length < 8 || length > 65536) {
        CloseRaw(client);
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        clients_.push_back(client);
      }
      std::lock_guard<std::mutex> lock(workers_mutex_);
      workers_.emplace_back([this, client, length]() { ServeClient(client, length); });
    }
  }

  void ServeClient(FakePgSocket sock, std::uint32_t startup_length) {
    struct ClientGuard {
      FakePgServer* server;
      FakePgSocket sock;
      ~ClientGuard() {
        {
          std::lock_guard<std::mutex> lock(server->clients_mutex_);
          auto& list = server->clients_;
          for (auto it = list.begin(); it != list.end(); ++it) {
            if (*it == sock) {
              list.erase(it);
              break;
            }
          }
        }
        CloseRaw(sock);
      }
    } guard{this, sock};

    std::string body(startup_length - 4, '\0');
    if (!RecvAll(sock, body.data(), body.size())) return;
    std::uint32_t code = ReadU32(body.data());
    if (code == 80877103u) {  // SSLRequest
      if (!SendAll(sock, std::string(1, 'N'))) return;
      std::uint32_t next_be = 0;
      if (!RecvAll(sock, &next_be, 4)) return;
      startup_length = ntohl(next_be);
      if (startup_length < 8 || startup_length > 65536) return;
      body.assign(startup_length - 4, '\0');
      if (!RecvAll(sock, body.data(), body.size())) return;
      code = ReadU32(body.data());
    }
    if (code != 196608u) return;  // 只支持 protocol 3.0

    // Startup 拒绝（FATAL）：如 53300 "sorry, too many clients already"。
    {
      std::string reject_state;
      std::string reject_message;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        reject_state = startup_error_state_;
        reject_message = startup_error_message_;
      }
      if (!reject_state.empty()) {
        std::string out;
        std::string body;
        body.push_back('S');
        body.append("FATAL");
        body.push_back('\0');
        body.push_back('V');
        body.append("FATAL");
        body.push_back('\0');
        body.push_back('C');
        body.append(reject_state);
        body.push_back('\0');
        body.push_back('M');
        body.append(reject_message);
        body.push_back('\0');
        body.push_back('\0');
        AppendMessage(out, 'E', body);
        (void)SendAll(sock, out);
        return;
      }
    }
    connections_.fetch_add(1, std::memory_order_release);

    // Startup 应答：AuthenticationOk + ParameterStatus ×10 + BackendKeyData + ReadyForQuery。
    {
      std::string out;
      std::string auth;
      AppendU32(auth, 0);  // AuthenticationOk
      AppendMessage(out, 'R', auth);
      const char* params[][2] = {
          {"server_version", "16.0"},
          {"server_encoding", "UTF8"},
          {"client_encoding", "UTF8"},
          {"application_name", "uvpp"},
          {"DateStyle", "ISO, MDY"},
          {"IntervalStyle", "postgres"},
          {"TimeZone", "UTC"},
          {"integer_datetimes", "on"},
          {"standard_conforming_strings", "on"},
          {"bytea_output", "hex"},
      };
      for (const auto& param : params) {
        std::string status = std::string(param[0]) + '\0' + param[1] + '\0';
        AppendMessage(out, 'S', status);
      }
      std::string key;
      AppendU32(key, static_cast<std::uint32_t>(kBackendPid));
      AppendU32(key, static_cast<std::uint32_t>(kBackendSecret));
      AppendMessage(out, 'K', key);
      AppendReadyForQuery(out, 'I');
      if (!SendAll(sock, out)) return;
    }

    char ready_status = 'I';
    bool ignore_until_sync = false;
    std::optional<Result> pending;
    bool pending_silent = false;

    for (;;) {
      if (stopped_.load()) return;
      char type = 0;
      std::uint32_t len_be = 0;
      if (!RecvAll(sock, &type, 1)) return;
      if (!RecvAll(sock, &len_be, 4)) return;
      const std::uint32_t message_length = ntohl(len_be);
      if (message_length < 4 || message_length > (1u << 24)) return;
      std::string message(static_cast<std::size_t>(message_length - 4), '\0');
      if (!message.empty() && !RecvAll(sock, message.data(), message.size())) return;

      if (ignore_until_sync && type != 'S' && type != 'X') continue;
      switch (type) {
        case 'Q': {  // Simple Query：按 `;` 拆条逐条回，最后回 ReadyForQuery。
          std::size_t pos = 0;
          const std::string sql = ReadCString(message, &pos);
          std::string out;
          bool silent = false;
          const auto statements = SplitStatements(sql);
          if (statements.empty()) {
            AppendMessage(out, 'I', "");  // EmptyQueryResponse
          }
          for (const auto& statement : statements) {
            RecordQuery(statement);
            Result result = InvokeHandler(statement);
            if (result.kind == Result::Kind::kSilent) {
              silent = true;  // 一个字节都不回（超时测试用），但连接保持打开
              break;
            }
            AppendResult(out, result, &ready_status, /*with_describe=*/false);
            if (result.kind == Result::Kind::kError) break;
          }
          if (silent) break;
          AppendReadyForQuery(out, ready_status);
          if (!SendAll(sock, out)) return;
          break;
        }
        case 'P': {  // Parse：stmt name\0 query\0 nparams(int16) oids...
          std::size_t pos = 0;
          (void)ReadCString(message, &pos);
          const std::string sql = ReadCString(message, &pos);
          RecordQuery(sql);
          pending = InvokeHandler(sql);
          pending_silent = pending->kind == Result::Kind::kSilent;
          if (pending_silent) break;
          std::string out;
          if (pending->kind == Result::Kind::kError) {
            // Parse 阶段的错（语法错等）：回 ErrorResponse，之后忽略到 Sync。
            AppendErrorResponse(out, pending->sqlstate, pending->message);
            if (ready_status == 'T') ready_status = 'E';
            ignore_until_sync = true;
          } else {
            AppendMessage(out, '1', "");  // ParseComplete
          }
          if (!SendAll(sock, out)) return;
          break;
        }
        case 'B': {  // Bind
          if (pending_silent) break;
          if (!SendAll(sock, std::string("\x32\x00\x00\x00\x04", 5))) return;
          break;
        }
        case 'D': {  // Describe：'S'/'P' + name\0
          if (pending_silent) break;
          std::string out;
          if (!pending) break;
          if (pending->kind == Result::Kind::kRows) {
            AppendRowDescription(out, pending->columns);
          } else if (pending->kind == Result::Kind::kError) {
            AppendErrorResponse(out, pending->sqlstate, pending->message);
            if (ready_status == 'T') ready_status = 'E';
            ignore_until_sync = true;
          } else {
            AppendMessage(out, 'n', "");  // NoData
          }
          if (!SendAll(sock, out)) return;
          break;
        }
        case 'E': {  // Execute
          if (pending_silent) break;
          if (!pending) break;
          std::string out;
          if (pending->kind == Result::Kind::kRows) {
            for (const auto& row : pending->rows) AppendDataRow(out, row);
            std::string tag = pending->command_tag;
            if (tag.empty()) tag = "SELECT " + std::to_string(pending->rows.size());
            AppendCommandComplete(out, tag);
          } else if (pending->kind == Result::Kind::kCommand) {
            AppendCommandComplete(out, pending->command_tag);
            if (pending->command_tag == "BEGIN") ready_status = 'T';
            if (pending->command_tag == "COMMIT" || pending->command_tag == "ROLLBACK") {
              ready_status = 'I';
            }
          } else if (pending->kind == Result::Kind::kError) {
            AppendErrorResponse(out, pending->sqlstate, pending->message);
            if (ready_status == 'T') ready_status = 'E';
            ignore_until_sync = true;
          }
          if (!SendAll(sock, out)) return;
          break;
        }
        case 'S': {  // Sync
          if (pending_silent) break;
          ignore_until_sync = false;
          std::string out;
          AppendReadyForQuery(out, ready_status);
          if (!SendAll(sock, out)) return;
          break;
        }
        case 'C': {  // Close：'S'/'P' + name\0 → CloseComplete
          if (pending_silent) break;
          if (!SendAll(sock, std::string("\x33\x00\x00\x00\x04", 5))) return;
          break;
        }
        case 'H':  // Flush：缓冲区已即时发送
          break;
        case 'X':  // Terminate
          return;
        default:
          break;
      }
    }
  }

  std::uint16_t port_ = 0;
  FakePgSocket listen_ = FAKE_PG_INVALID_SOCKET;
  std::thread accept_thread_;
  std::atomic<bool> stopped_{false};

  mutable std::mutex mutex_;
  Handler handler_;
  std::string startup_error_state_;
  std::string startup_error_message_;
  std::atomic<int> connections_{0};
  std::vector<std::string> queries_;
  int cancel_requests_ = 0;
  std::int32_t last_cancel_pid_ = 0;
  std::int32_t last_cancel_secret_ = 0;
  mutable std::condition_variable cancel_cv_;

  mutable std::mutex clients_mutex_;
  std::vector<FakePgSocket> clients_;

  std::mutex workers_mutex_;
  std::vector<std::thread> workers_;
};