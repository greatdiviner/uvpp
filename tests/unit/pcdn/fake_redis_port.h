// In-process RESP2 fake: parses real pipelines and executes SET/GET/DEL/ASKING,
// so every codec and batching decision is exercised end-to-end without a server.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_TESTS_FAKE_REDIS_PORT_H_
#define UVPP_TESTS_FAKE_REDIS_PORT_H_

#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/redis_index.h>

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp_test {
namespace fake {

using uvpp::Error;
using uvpp::Result;
using uvpp::Task;
using uvpp::pcdn::resource::RedisCommandPort;
using uvpp::pcdn::resource::RedisReply;


struct Command {
  std::vector<std::string> args;
};

inline Result<std::vector<Command>> ParseCommands(std::string_view in) {
  std::vector<Command> out;
  std::size_t pos = 0;
  auto line = [&](std::string_view* text) -> bool {
    const auto crlf = in.find("\r\n", pos);
    if (crlf == std::string_view::npos) return false;
    *text = in.substr(pos, crlf - pos);
    pos = crlf + 2;
    return true;
  };
  auto number = [](std::string_view text) -> long {
    if (text.empty() || text.size() > 18) return -1;
    long value = 0;
    for (const char c : text) {
      if (c < '0' || c > '9') return -1;
      value = value * 10 + (c - '0');
    }
    return value;
  };
  while (pos < in.size()) {
    if (in[pos] != '*') return Error(UV_EPROTO);
    std::string_view head;
    if (!line(&head)) return Error(UV_EPROTO);
    const long count = number(head.substr(1));  // 去掉类型字节 '*'
    if (count <= 0) return Error(UV_EPROTO);
    Command command;
    for (long i = 0; i < count; ++i) {
      if (pos >= in.size() || in[pos] != '$') return Error(UV_EPROTO);
      std::string_view len_text;
      if (!line(&len_text)) return Error(UV_EPROTO);
      const long len = number(len_text.substr(1));  // 去掉 '$'
      if (len < 0) return Error(UV_EPROTO);
      const auto size = static_cast<std::size_t>(len);
      if (in.size() < pos + size + 2) return Error(UV_EPROTO);
      if (in[pos + size] != '\r' || in[pos + size + 1] != '\n') return Error(UV_EPROTO);
      command.args.emplace_back(in.substr(pos, size));
      pos += size + 2;
    }
    out.push_back(std::move(command));
  }
  return Result<std::vector<Command>>(std::move(out));
}

inline std::string Bulk(std::string_view text) {
  std::string out("$");
  out.append(std::to_string(text.size()));
  out.append("\r\n");
  out.append(text.data(), text.size());
  out.append("\r\n");
  return out;
}

inline std::string Nil() { return "$-1\r\n"; }
inline std::string Int(long long value) { return ":" + std::to_string(value) + "\r\n"; }
inline std::string Status(std::string_view text) {
  std::string out("+");
  out.append(text.data(), text.size());
  out.append("\r\n");
  return out;
}
inline std::string Err(std::string_view text) {
  std::string out("-");
  out.append(text.data(), text.size());
  out.append("\r\n");
  return out;
}

class FakeRedis : public RedisCommandPort {
 public:
  std::map<std::string, std::string> data;
  std::map<std::string, std::string> ttl_ms;
  std::vector<std::string> pipelines;
  std::string forced_error;
  bool fail_transport = false;
  int transport_error = UV_ECONNREFUSED;
  std::size_t commands = 0;

  inline Task<Result<std::string>> RoundTrip(std::string_view pipeline) override {
    pipelines.emplace_back(pipeline);
    if (fail_transport) {
      co_return Error(transport_error);
    }
    auto parsed = ParseCommands(pipeline);
    if (!parsed) {
      co_return Error(parsed.error());
    }
    std::string out;
    for (const auto& command : *parsed) {
      ++commands;
      if (!forced_error.empty()) {
        out.append(Err(forced_error));
        continue;
      }
      if (command.args.empty()) {
        out.append(Err("ERR empty"));
        continue;
      }
      const std::string& name = command.args[0];
      if (name == "SET" && command.args.size() >= 3) {
        data[command.args[1]] = command.args[2];
        if (command.args.size() >= 5 && command.args[3] == "PX") {
          ttl_ms[command.args[1]] = command.args[4];
        }
        out.append(Status("OK"));
      } else if (name == "GET" && command.args.size() == 2) {
        auto it = data.find(command.args[1]);
        out.append(it == data.end() ? Nil() : Bulk(it->second));
      } else if (name == "DEL" && command.args.size() == 2) {
        out.append(Int(static_cast<long long>(data.erase(command.args[1]))));
      } else if (name == "ASKING") {
        out.append(Status("OK"));
      } else {
        out.append(Err("ERR unknown command"));
      }
    }
    co_return Result<std::string>(std::move(out));
  }

  void PutRaw(const std::string& key, const std::string& value) { data[key] = value; }

  /// §4.6-5：整库扫描，不是只看单个 key。
  bool ContainsBytes(std::string_view needle) const {
    for (const auto& item : data) {
      if (item.first.find(needle) != std::string::npos) return true;
      if (item.second.find(needle) != std::string::npos) return true;
    }
    for (const auto& item : ttl_ms) {
      if (item.first.find(needle) != std::string::npos) return true;
    }
    return false;
  }
};

}  // namespace fake
}  // namespace uvpp_test

#endif  // UVPP_TESTS_FAKE_REDIS_PORT_H_
