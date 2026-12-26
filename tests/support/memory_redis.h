// In-memory RedisExecutor for unit tests: binary-safe keys/values, injected clock,
// supports GET/SET/SETEX/DEL/EXISTS/SCAN/HSET/HGETALL/PING (任务书 §16.4).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uv.h>
#include <uvpp/core/cancel.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/redis_executor.h>

namespace uvpp_test {

class MemoryRedis final : public uvpp::pcdn::resource::RedisExecutor {
 public:
  using NowFn = std::function<std::int64_t()>;
  using BatchResult = uvpp::store::redis::BatchResult;
  using Command = uvpp::store::redis::Command;
  using Reply = uvpp::store::redis::Reply;

  explicit MemoryRedis(NowFn now_ms = []() { return 0; }) : now_ms_(std::move(now_ms)) {}

  void Set(std::string key, std::string value, std::optional<std::int64_t> ttl_ms = std::nullopt) {
    Entry entry;
    entry.value = std::move(value);
    if (ttl_ms && *ttl_ms > 0) entry.expires_at = Now() + *ttl_ms;
    data_[std::move(key)] = std::move(entry);
  }
  std::optional<std::string> Get(std::string_view key) {
    auto it = FindLive(key);
    if (it == data_.end() || it->second.hash) return std::nullopt;
    return it->second.value;
  }
  bool Exists(std::string_view key) { return FindLive(key) != data_.end(); }
  std::size_t Size() { return data_.size(); }
  /// 执行过的命令名（大写）序列，供「不得出现 MGET」等断言使用。
  std::vector<std::string> ops;

  uvpp::Task<uvpp::Result<BatchResult>> Run(std::span<const Command> commands, uvpp::CancelToken token) override {
    if (token.cancelled()) co_return uvpp::Error(UV_ECANCELED);
    BatchResult batch;
    batch.outcomes.reserve(commands.size());
    for (const auto& command : commands) {
      if (token.cancelled()) co_return uvpp::Error(UV_ECANCELED);
      uvpp::store::redis::CommandOutcome outcome;
      if (command.argc() == 0) {
        outcome.error = UV_EINVAL;
      } else {
        ops.emplace_back(command.Arg(0));
        outcome.reply = ExecuteOne(command);
      }
      batch.outcomes.push_back(std::move(outcome));
    }
    co_return batch;
  }

 private:
  struct Entry {
    bool hash = false;
    std::string value;
    std::map<std::string, std::string> fields;
    std::optional<std::int64_t> expires_at;
  };

  std::int64_t Now() const { return now_ms_ ? now_ms_() : 0; }

  std::map<std::string, Entry>::iterator FindLive(std::string_view key) {
    auto it = data_.find(std::string(key));
    if (it == data_.end()) return it;
    if (it->second.expires_at && Now() >= *it->second.expires_at) {
      data_.erase(it);
      return data_.end();
    }
    return it;
  }

  static bool GlobMatch(std::string_view pattern, std::string_view text) {
    std::size_t p = 0, t = 0;
    std::size_t star = std::string_view::npos;
    std::size_t mark = 0;
    while (t < text.size()) {
      if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
        ++p;
        ++t;
      } else if (p < pattern.size() && pattern[p] == '*') {
        star = p++;
        mark = t;
      } else if (star != std::string_view::npos) {
        p = star + 1;
        t = ++mark;
      } else {
        return false;
      }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
  }

  static bool ParseInt(std::string_view text, std::int64_t* value) {
    if (text.empty()) return false;
    std::int64_t parsed = 0;
    for (const char c : text) {
      if (c < '0' || c > '9') return false;
      parsed = parsed * 10 + (c - '0');
    }
    *value = parsed;
    return true;
  }

  Reply ExecuteOne(const Command& command) {
    const std::string_view op = command.Arg(0);
    if (op == "PING") {
      if (command.argc() >= 2) return Reply::Bulk(command.Arg(1));
      return Reply::Status("PONG");
    }
    if (op == "GET") {
      if (command.argc() != 2) return Reply::Error("ERR wrong number of arguments for 'get' command");
      auto it = FindLive(command.Arg(1));
      if (it == data_.end() || it->second.hash) return Reply::Nil();
      return Reply::Bulk(it->second.value);
    }
    if (op == "SET") {
      if (command.argc() < 3) return Reply::Error("ERR wrong number of arguments for 'set' command");
      std::optional<std::int64_t> ttl_ms;
      std::string_view nx_xx;
      for (std::size_t i = 3; i < command.argc(); ++i) {
        const std::string_view opt = command.Arg(i);
        if (opt == "EX" && i + 1 < command.argc()) {
          std::int64_t seconds = 0;
          if (!ParseInt(command.Arg(++i), &seconds)) return Reply::Error("ERR value is not an integer");
          ttl_ms = seconds * 1000;
        } else if (opt == "PX" && i + 1 < command.argc()) {
          std::int64_t ms = 0;
          if (!ParseInt(command.Arg(++i), &ms)) return Reply::Error("ERR value is not an integer");
          ttl_ms = ms;
        } else if (opt == "NX" || opt == "XX") {
          nx_xx = opt;
        } else {
          return Reply::Error("ERR syntax error");
        }
      }
      const bool live = FindLive(command.Arg(1)) != data_.end();
      if (nx_xx == "NX" && live) return Reply::Nil();
      if (nx_xx == "XX" && !live) return Reply::Nil();
      Entry entry;
      entry.value.assign(command.Arg(2).data(), command.Arg(2).size());
      if (ttl_ms && *ttl_ms > 0) entry.expires_at = Now() + *ttl_ms;
      data_[std::string(command.Arg(1))] = std::move(entry);
      return Reply::Status("OK");
    }
    if (op == "SETEX") {
      if (command.argc() != 4) return Reply::Error("ERR wrong number of arguments for 'setex' command");
      std::int64_t seconds = 0;
      if (!ParseInt(command.Arg(2), &seconds)) return Reply::Error("ERR value is not an integer");
      Entry entry;
      entry.value.assign(command.Arg(3).data(), command.Arg(3).size());
      if (seconds > 0) entry.expires_at = Now() + seconds * 1000;
      data_[std::string(command.Arg(1))] = std::move(entry);
      return Reply::Status("OK");
    }
    if (op == "DEL") {
      std::int64_t removed = 0;
      for (std::size_t i = 1; i < command.argc(); ++i) {
        auto it = FindLive(command.Arg(i));
        if (it != data_.end()) {
          data_.erase(it);
          ++removed;
        }
      }
      return Reply::Integer(removed);
    }
    if (op == "EXISTS") {
      std::int64_t found = 0;
      for (std::size_t i = 1; i < command.argc(); ++i) {
        if (FindLive(command.Arg(i)) != data_.end()) ++found;
      }
      return Reply::Integer(found);
    }
    if (op == "HSET") {
      if (command.argc() < 4 || (command.argc() - 2) % 2 != 0) {
        return Reply::Error("ERR wrong number of arguments for 'hset' command");
      }
      auto it = FindLive(command.Arg(1));
      if (it == data_.end()) {
        Entry entry;
        entry.hash = true;
        it = data_.emplace(std::string(command.Arg(1)), std::move(entry)).first;
      } else if (!it->second.hash) {
        return Reply::Error("WRONGTYPE Operation against a key holding the wrong kind of value");
      }
      std::int64_t added = 0;
      for (std::size_t i = 2; i + 1 < command.argc(); i += 2) {
        std::string field(command.Arg(i));
        if (it->second.fields.find(field) == it->second.fields.end()) ++added;
        it->second.fields[std::move(field)].assign(command.Arg(i + 1).data(), command.Arg(i + 1).size());
      }
      return Reply::Integer(added);
    }
    if (op == "HGETALL") {
      if (command.argc() != 2) return Reply::Error("ERR wrong number of arguments for 'hgetall' command");
      auto it = FindLive(command.Arg(1));
      std::vector<Reply> items;
      if (it != data_.end() && it->second.hash) {
        for (const auto& [field, value] : it->second.fields) {
          items.push_back(Reply::Bulk(field));
          items.push_back(Reply::Bulk(value));
        }
      }
      return Reply::Array(std::move(items));
    }
    if (op == "SCAN") {
      if (command.argc() < 2) return Reply::Error("ERR wrong number of arguments for 'scan' command");
      std::int64_t cursor = 0;
      if (!ParseInt(command.Arg(1), &cursor) || cursor < 0) return Reply::Error("ERR invalid cursor");
      std::string_view pattern("*");
      std::int64_t count = 10;
      for (std::size_t i = 2; i < command.argc();) {
        const std::string_view opt = command.Arg(i++);
        if (opt == "MATCH" && i < command.argc()) {
          pattern = command.Arg(i++);
        } else if (opt == "COUNT" && i < command.argc()) {
          if (!ParseInt(command.Arg(i++), &count)) return Reply::Error("ERR value is not an integer");
          if (count <= 0) count = 1;
        } else {
          return Reply::Error("ERR syntax error");
        }
      }
      std::int64_t matched = 0;
      std::vector<Reply> keys;
      std::int64_t next_cursor = 0;
      bool exhausted = true;
      for (auto it = data_.begin(); it != data_.end();) {
        if (it->second.expires_at && Now() >= *it->second.expires_at) {
          it = data_.erase(it);
          continue;
        }
        if (GlobMatch(pattern, it->first)) {
          if (matched >= cursor) {
            if (static_cast<std::int64_t>(keys.size()) >= count) {
              next_cursor = matched;
              exhausted = false;
              break;
            }
            keys.push_back(Reply::Bulk(it->first));
          }
          ++matched;
        }
        ++it;
      }
      if (exhausted) next_cursor = 0;
      std::vector<Reply> out;
      out.reserve(keys.size() + 2);
      out.push_back(Reply::Bulk(std::to_string(next_cursor)));
      out.push_back(Reply::Array(std::move(keys)));
      return Reply::Array(std::move(out));
    }
    return Reply::Error("ERR unknown command '" + std::string(op) + "'");
  }

  NowFn now_ms_;
  std::map<std::string, Entry> data_;
};

}  // namespace uvpp_test
