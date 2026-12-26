// uvpp - PCDN resource RedisExecutor port + store::redis adapters (任务书 §16.1).
//
// PCDN business code talks to this two-method port, never directly to
// store::redis::Connection / Pool. `ConnectionExecutor` and `PoolExecutor`
// adapt the real client; MemoryRedis (tests/support/memory_redis.h) is the
// in-memory implementation used by P3 format/TTL/SCAN tests.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uv.h>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/redis_index.h>
#include <uvpp/store/redis/redis_connection.h>
#include <uvpp/store/redis/redis_pool.h>
#include <uvpp/store/redis/redis_resp.h>

namespace uvpp {
namespace pcdn {
namespace resource {

/// 只暴露“跑一批命令”这一件事：进 `Command`，出逐条 `CommandOutcome`。
/// 实现：真实路径用 `ConnectionExecutor` / `PoolExecutor`，单测用 `MemoryRedis`。
class UVPP_API RedisExecutor {
 public:
  virtual ~RedisExecutor() = default;
  virtual Task<Result<store::redis::BatchResult>> Run(std::span<const store::redis::Command> commands,
                                                     CancelToken token) = 0;
};

#if UVPP_HAS_REDIS

/// 直接复用一条已经握手、空闲的 `store::redis::Connection`（同一时刻只能有一个 Run 在途）。
class ConnectionExecutor final : public RedisExecutor {
 public:
  explicit ConnectionExecutor(store::redis::Connection& connection) noexcept : connection_(&connection) {}

  Task<Result<store::redis::BatchResult>> Run(std::span<const store::redis::Command> commands,
                                             CancelToken token) override {
    return connection_->Pipeline(commands, token);
  }

 private:
  store::redis::Connection* connection_;
};

/// 每次 `Run` 从池里取一条租约，整批命令在同一连接上按顺序执行（一条 pipeline），结束后归还。
class PoolExecutor final : public RedisExecutor {
 public:
  explicit PoolExecutor(std::shared_ptr<store::redis::Pool> pool, store::redis::PipelineOptions options = {})
      : pool_(std::move(pool)), options_(std::move(options)) {}

  Task<Result<store::redis::BatchResult>> Run(std::span<const store::redis::Command> commands,
                                             CancelToken token) override {
    if (!pool_) co_return Error(UV_EINVAL);
    auto lease = co_await pool_->Acquire(token);
    if (!lease) co_return Error(lease.error());
    auto result = co_await lease->conn().Pipeline(commands, options_, token);
    lease->Release();
    co_return result;
  }

 private:
  std::shared_ptr<store::redis::Pool> pool_;
  store::redis::PipelineOptions options_;
};

#endif  // UVPP_HAS_REDIS

/// 把字节级 `RedisCommandPort`（P3 `RedisIndex` 依赖的最窄端口）适配到 `RedisExecutor`。
///
/// `RoundTrip` 收到的是一条或多条已编码的 RESP2 命令：先解析成 `Command`，交给
/// `executor.Run()` 一次性执行，再把 `Reply` 编码回 RESP2 字节。这样同一套 `RedisIndex`
/// 单测可以同时跑在 `MemoryRedis` 和真实 `PoolExecutor` 上，不需要第二套协议实现。
class ExecutorCommandPort final : public RedisCommandPort {
 public:
  explicit ExecutorCommandPort(RedisExecutor& executor) noexcept : executor_(&executor) {}

  Task<Result<std::string>> RoundTrip(std::string_view pipeline) override;

 private:
  RedisExecutor* executor_;
};

namespace detail {

inline bool ExecutorParseLine(std::string_view in, std::size_t* pos, std::string_view* line) {
  const std::size_t crlf = in.find("\r\n", *pos);
  if (crlf == std::string_view::npos) return false;
  *line = in.substr(*pos, crlf - *pos);
  *pos = crlf + 2;
  return true;
}

inline bool ExecutorParseDecimal(std::string_view text, std::size_t begin, std::size_t* value) {
  if (begin >= text.size() || text.size() - begin > 18) return false;
  std::size_t parsed = 0;
  for (std::size_t i = begin; i < text.size(); ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    parsed = parsed * 10 + static_cast<std::size_t>(c - '0');
  }
  *value = parsed;
  return true;
}

inline bool ExecutorParseCommands(std::string_view in, std::vector<std::vector<std::string>>* out) {
  out->clear();
  std::size_t pos = 0;
  while (pos < in.size()) {
    if (in[pos] != '*') return false;
    std::string_view line;
    if (!ExecutorParseLine(in, &pos, &line)) return false;
    std::size_t argc = 0;
    if (line.empty() || line[0] != '*' || !ExecutorParseDecimal(line, 1, &argc) || argc == 0 || argc > 1024) {
      return false;
    }
    std::vector<std::string> args;
    args.reserve(argc);
    for (std::size_t i = 0; i < argc; ++i) {
      if (pos >= in.size() || in[pos] != '$') return false;
      if (!ExecutorParseLine(in, &pos, &line)) return false;
      std::size_t len = 0;
      if (line.empty() || line[0] != '$' || !ExecutorParseDecimal(line, 1, &len) || len > in.size() - pos) {
        return false;
      }
      if (in.size() - pos - len < 2 || in[pos + len] != '\r' || in[pos + len + 1] != '\n') return false;
      args.emplace_back(in.substr(pos, len));
      pos += len + 2;
    }
    out->push_back(std::move(args));
  }
  return pos == in.size();
}

inline void ExecutorAppendReply(std::string* out, const store::redis::Reply& reply) {
  using Type = store::redis::Reply::Type;
  switch (reply.type()) {
    case Type::kStatus:
      out->push_back('+');
      out->append(reply.View().data(), reply.View().size());
      out->append("\r\n");
      break;
    case Type::kError:
      out->push_back('-');
      out->append(reply.View().data(), reply.View().size());
      out->append("\r\n");
      break;
    case Type::kInteger:
      out->push_back(':');
      out->append(std::to_string(reply.AsInt()));
      out->append("\r\n");
      break;
    case Type::kBulk:
      out->push_back('$');
      out->append(std::to_string(reply.View().size()));
      out->append("\r\n");
      out->append(reply.View().data(), reply.View().size());
      out->append("\r\n");
      break;
    case Type::kNil:
      out->append("$-1\r\n");
      break;
    case Type::kNilArray:
      out->append("*-1\r\n");
      break;
    case Type::kArray:
      out->push_back('*');
      out->append(std::to_string(reply.Items().size()));
      out->append("\r\n");
      for (const auto& item : reply.Items()) ExecutorAppendReply(out, item);
      break;
  }
}

}  // namespace detail

inline Task<Result<std::string>> ExecutorCommandPort::RoundTrip(std::string_view pipeline) {
  if (executor_ == nullptr) co_return Error(UV_EINVAL);
  std::vector<std::vector<std::string>> parsed;
  if (!detail::ExecutorParseCommands(pipeline, &parsed)) co_return Error(UV_EPROTO);
  if (parsed.empty()) co_return Result<std::string>(std::string());

  std::vector<store::redis::Command> commands;
  commands.reserve(parsed.size());
  for (const auto& args : parsed) {
    store::redis::Command command = store::redis::Command::Of({args[0]});
    for (std::size_t i = 1; i < args.size(); ++i) command.Arg(args[i]);
    commands.push_back(std::move(command));
  }

  auto batch = co_await executor_->Run(commands, CancelToken{});
  if (!batch) co_return Error(batch.error());
  if (batch->outcomes.size() != commands.size()) co_return Error(UV_EPROTO);

  std::string out;
  for (const auto& outcome : batch->outcomes) {
    if (outcome.error != 0) co_return Error(outcome.error);
    detail::ExecutorAppendReply(&out, outcome.reply);
  }
  co_return Result<std::string>(std::move(out));
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
