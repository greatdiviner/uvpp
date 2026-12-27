// Tests for store::postgres Connection (PG2: 参数数组 / 会话 SET / 非阻塞建连).
//
// 不需要 postgres 服务端：
//  * `BuildConnectParams` 与 `SessionInitSql` 是纯逻辑；
//  * "建连不阻塞 loop" 用一个只 accept、不回任何字节的环回 TCP 假服务端验证：
//    libpq 卡在等服务端握手，此时并发的 `SleepFor(80ms)` 必须照常跑完，建连按
//    `connect_timeout`（400ms）超时成 `UV_ETIMEDOUT`；
//  * "连不上" 用一个刚关掉的端口验证 `UV_ECONNREFUSED` + `error_text` 原文。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/store/postgres/pg_connection.h>
#include <uvpp/store/postgres/pg_error.h>

#include <chrono>
#include <memory>
#include <string>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Tcp;
using uvpp::Task;
using uvpp::store::postgres::BuildConnectParams;
using uvpp::store::postgres::ConnectErrorFromMessage;
using uvpp::store::postgres::Connection;
using uvpp::store::postgres::ConnectionOptions;
using uvpp::store::postgres::SessionInitSql;
using uvpp_test::Cell;

/// 参数数组里 key 的序号；找不到返回 -1。
int ParamIndex(const uvpp::store::postgres::ConnectParamList& list, const char* key) {
  for (std::size_t i = 0; i < list.keys.size(); ++i) {
    if (list.keys[i] == key) return static_cast<int>(i);
  }
  return -1;
}

ConnectionOptions FullOptions() {
  ConnectionOptions options;
  options.host = "db.example.internal";
  options.hostaddr = "10.0.0.7";
  options.port = 6432;
  options.dbname = "uvpp";
  options.user = "uvpp_user";
  options.password = "s3cret";
  options.sslmode = "verify-full";
  options.application_name = "uvpp-test";
  options.options = "-c statement_timeout=3s";
  options.connect_timeout = 2500ms;
  return options;
}

UVPP_TEST(pg_connection, build_params_carries_every_option) {
  const auto list = BuildConnectParams(FullOptions());
  CHECK_EQ(list.keys.size(), list.values.size());

  const int host = ParamIndex(list, "host");
  CHECK_TRUE(host >= 0);
  CHECK_TRUE(list.values[static_cast<std::size_t>(host)] == "db.example.internal");
  // host 与 hostaddr 同时在场：host 给 TLS SNI / 证书校验，hostaddr 让 libpq 不解析 DNS。
  const int hostaddr = ParamIndex(list, "hostaddr");
  CHECK_TRUE(hostaddr >= 0);
  CHECK_TRUE(list.values[static_cast<std::size_t>(hostaddr)] == "10.0.0.7");

  CHECK_TRUE(list.values[static_cast<std::size_t>(ParamIndex(list, "port"))] == "6432");
  CHECK_TRUE(list.values[static_cast<std::size_t>(ParamIndex(list, "dbname"))] == "uvpp");
  CHECK_TRUE(list.values[static_cast<std::size_t>(ParamIndex(list, "user"))] == "uvpp_user");
  CHECK_TRUE(list.values[static_cast<std::size_t>(ParamIndex(list, "password"))] == "s3cret");
  CHECK_TRUE(list.values[static_cast<std::size_t>(ParamIndex(list, "sslmode"))] == "verify-full");
  CHECK_TRUE(list.values[static_cast<std::size_t>(ParamIndex(list, "application_name"))] ==
             "uvpp-test");
  CHECK_TRUE(list.values[static_cast<std::size_t>(ParamIndex(list, "options"))] ==
             "-c statement_timeout=3s");
  // 2500 ms 向上去整成秒。
  CHECK_TRUE(list.values[static_cast<std::size_t>(ParamIndex(list, "connect_timeout"))] == "3");
  CHECK_TRUE(ParamIndex(list, "host") < ParamIndex(list, "hostaddr"));
}

UVPP_TEST(pg_connection, all_six_sslmode_values_reach_the_param_array) {
  const char* modes[] = {"disable", "allow", "prefer", "require", "verify-ca", "verify-full"};
  for (const char* mode : modes) {
    ConnectionOptions options;
    options.sslmode = mode;
    const auto list = BuildConnectParams(options);
    const int index = ParamIndex(list, "sslmode");
    CHECK_TRUE(index >= 0);
    CHECK_TRUE(list.values[static_cast<std::size_t>(index)] == mode);
  }
}

UVPP_TEST(pg_connection, empty_options_are_omitted_not_sent_as_empty_strings) {
  ConnectionOptions options;
  options.port = 0;
  options.connect_timeout = 0ms;
  options.application_name.clear();
  options.sslmode.clear();
  const auto list = BuildConnectParams(options);
  CHECK_EQ(list.keys.size(), 0u);
}

UVPP_TEST(pg_connection, session_init_sql_is_exactly_five_sets) {
  const std::string sql(SessionInitSql());
  CHECK_TRUE(sql.find("SET client_encoding = 'UTF8'") != std::string::npos);
  CHECK_TRUE(sql.find("SET standard_conforming_strings = on") != std::string::npos);
  CHECK_TRUE(sql.find("SET bytea_output = 'hex'") != std::string::npos);
  CHECK_TRUE(sql.find("SET DateStyle = 'ISO, MDY'") != std::string::npos);
  CHECK_TRUE(sql.find("SET TimeZone = 'UTC'") != std::string::npos);
  // 恰好五条语句：数分号。
  std::size_t semicolons = 0;
  for (char c : sql) {
    if (c == ';') ++semicolons;
  }
  CHECK_EQ(semicolons, 5u);
}

UVPP_TEST(pg_connection, connect_error_messages_map_to_libuv_codes) {
  CHECK_EQ(ConnectErrorFromMessage("connection to server at \"127.0.0.1\", port 5432 failed: "
                                   "Connection refused"),
           UV_ECONNREFUSED);
  CHECK_EQ(ConnectErrorFromMessage("connection to server ... timeout expired"), UV_ETIMEDOUT);
  CHECK_EQ(ConnectErrorFromMessage("FATAL: password authentication failed for user \"u\""),
           UV_EACCES);
  CHECK_EQ(ConnectErrorFromMessage("could not translate host name \"nope.invalid\""),
           UV_EAI_NONAME);
  CHECK_EQ(ConnectErrorFromMessage("server does not support SSL, but SSL was required"),
           UV_EPROTO);
  CHECK_EQ(ConnectErrorFromMessage("something completely different"), UV_ECONNREFUSED);
}

/// 协程入口：连一个端口并把结果写到调用方的槽位。
///
/// 用命名协程函数而不是 `[&]` 捕获的临时 lambda：lambda 的 `operator()` 是成员函数，
/// 协程帧里存的是指向闭包对象的 `this`，临时闭包在整条表达式结束时就被销毁，
/// 捕获变量随之变成悬空引用（GCC 11 下实测崩溃）。
Task<void> ConnectOnce(Loop* loop, ConnectionOptions options, std::string* message,
                       int* error_code, Cell<bool>* done) {
  auto connected = co_await Connection::Create(loop, std::move(options), {}, message);
  if (connected) {
    (*connected)->Close();
    *error_code = 0;
  } else {
    *error_code = connected.error();
  }
  *done = true;
  co_return;
}

/// 与建连并发跑的计时协程：睡完后记录建连是否还没结束。
Task<void> SleepThenMark(std::chrono::milliseconds delay, Cell<bool>* sleep_done,
                         Cell<bool>* connect_done, Cell<bool>* sleep_finished_first) {
  co_await uvpp::SleepFor(delay);
  *sleep_done = true;
  *sleep_finished_first = !connect_done->get();
  co_return;
}

/// 连一个刚释放、没有人监听的端口 → `UV_ECONNREFUSED`，且 `last_error` 有原文。
UVPP_TEST(pg_connection, connect_to_closed_port_fails_with_connection_refused) {
  LoopThread thread("uvpp.pg.conn.refused");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Endpoint dead;
  loop->RunInLoopSync([&]() {
    int error = 0;
    auto probe = Tcp::Create(loop, &error);
    if (!probe) return;
    if (probe->Bind(Endpoint::AnyIpv4(0)) != 0) return;
    dead = probe->Local();
    probe->Close();
  });
  CHECK_TRUE(dead.valid());
  CHECK_TRUE(dead.port() != 0);

  ConnectionOptions options;
  options.host = "127.0.0.1";
  options.hostaddr = "127.0.0.1";
  options.port = dead.port();
  options.dbname = "uvpp";
  options.user = "uvpp";
  options.sslmode = "disable";
  options.connect_timeout = 3000ms;

  Cell<bool> done{false};
  int error_code = 0;
  std::string message;
  UVPP_GO(loop, ConnectOnce(loop, options, &message, &error_code, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 8s));
  CHECK_EQ(error_code, UV_ECONNREFUSED);
  CHECK_TRUE(!message.empty());

  thread.Stop();
  thread.Join();
}

/// 建连不阻塞 loop：假服务端只 accept 不回包，建连停在等握手；并发的 SleepFor 先跑完。
UVPP_TEST(pg_connection, connect_does_not_block_the_loop) {
  LoopThread thread("uvpp.pg.conn.nonblock");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  std::shared_ptr<Tcp> listener;
  Endpoint bound;
  // 假服务端要把 accept 到的连接一直攥着：回调返回时若 shared_ptr 析构，连接立刻关闭
  // （对端收到 RST，Poll 回调会报 POLLERR → UV_EBADF），建连就不是"卡在等握手"了。
  auto accepted = std::make_shared<std::shared_ptr<Tcp>>();
  loop->RunInLoopSync([&]() {
    int error = 0;
    listener = Tcp::Create(loop, &error);
    if (!listener) return;
    if (listener->Bind(Endpoint::AnyIpv4(0)) != 0) return;
    bound = listener->Local();
    listener->Listen(8, [accepted](int status, std::shared_ptr<Tcp> connection) {
      if (status == 0 && connection) *accepted = std::move(connection);  // 收下，永不回包
    });
  });
  CHECK_TRUE(listener != nullptr);
  CHECK_TRUE(bound.valid());

  ConnectionOptions options;
  options.host = "127.0.0.1";
  options.hostaddr = "127.0.0.1";
  options.port = bound.port();
  options.dbname = "uvpp";
  options.user = "uvpp";
  options.sslmode = "disable";
  options.connect_timeout = 400ms;

  Cell<bool> sleep_done{false};
  Cell<bool> connect_done{false};
  Cell<bool> sleep_finished_before_connect{false};
  int error_code = 0;
  std::string message;
  UVPP_GO(loop, ConnectOnce(loop, options, &message, &error_code, &connect_done));
  UVPP_GO(loop, SleepThenMark(80ms, &sleep_done, &connect_done, &sleep_finished_before_connect));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect_done.get(); }, 6s));
  CHECK_TRUE(sleep_done.get());
  // 如果建连阻塞了 loop，SleepFor 不可能在建连结束前跑完。
  CHECK_TRUE(sleep_finished_before_connect.get());
  CHECK_EQ(error_code, UV_ETIMEDOUT);
  CHECK_TRUE(!message.empty());

  loop->RunInLoopSync([&]() {
    *accepted = nullptr;
    if (listener) listener->Close();
  });
  thread.Stop();
  thread.Join();
}

}  // namespace
