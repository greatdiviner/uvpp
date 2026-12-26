// Opt-in real-redis-server integration tests (任务书 §18.8).
//
// This environment has no redis-server/redis-cli (PLAN-REDIS §2-8), so the
// suite is skipped unless UVPP_TEST_REDIS_PORT is set to a running Redis port
// (default host 127.0.0.1, override with UVPP_TEST_REDIS_HOST=127.0.0.1).
// The offline parts of §18.8 (boundary digests, 100k SCAN, binary safety) are
// covered by test_redis_executor.cc without a server.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uv.h>

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/store/redis/redis_client.h>

#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::store::redis::Client;
using uvpp::store::redis::ClientOptions;
using uvpp::store::redis::Command;
using uvpp_test::Cell;

int EnvPort() {
  const char* port = std::getenv("UVPP_TEST_REDIS_PORT");
  if (port == nullptr || *port == '\0') return 0;
  return std::atoi(port);
}

ClientOptions IntegrationOptions() {
  ClientOptions options;
  options.conn.client_name = "uvpp-integration";
  options.conn.command_timeout = 3000ms;
  options.dial.connect_timeout = 3000ms;
  options.pool.acquire_timeout = 3000ms;
  options.pool.max_total = 64;
  options.pool.max_idle = 16;
  return options;
}

UVPP_TEST(redis_integration, basic_commands_when_redis_server_configured) {
  const int port = EnvPort();
  if (port <= 0) return;  // 待环境：未提供 UVPP_TEST_REDIS_PORT 时跳过
  LoopThread thread("uvpp.redis.integration1");
  CHECK_EQ(thread.Start(), 0);
  Cell<bool> done{false};
  int create_error = -9999;
  int ping_error = -9999;
  int set_error = -9999;
  int get_error = -9999;
  int del_error = -9999;
  int scan_error = -9999;
  std::string got;
  std::size_t scanned = 0;
  std::shared_ptr<Client> client;
  thread.loop()->RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop(), Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(port)),
                                  IntegrationOptions());
    create_error = created ? 0 : created.error();
    if (created) client = *created;
  });
  CHECK_EQ(create_error, 0);
  if (!client) {
    thread.Stop();
    thread.Join();
    return;
  }
  const std::string key = "uvpp:it:block:file_index:v1:" + std::string(64, 'a') + ".1";
  thread.loop()->RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [&]() -> Task<void> {
      Command ping = Command::Of({"PING"});
      auto p = co_await client->Execute(ping);
      ping_error = p ? 0 : p.error();
      Command del0 = Command::Of({"DEL", key});
      (void)co_await client->Execute(del0);
      Command set = Command::Of({"SET", key, std::string("v\0:\r\n", 5), "PX", "5000"});
      auto s = co_await client->Execute(set);
      set_error = s ? 0 : s.error();
      Command get = Command::Of({"GET", key});
      auto g = co_await client->Execute(get);
      get_error = g ? 0 : g.error();
      if (g) got.assign(g->View().data(), g->View().size());
      Command scan = Command::Of({"SCAN", "0", "MATCH", "uvpp:it:block:*", "COUNT", "100"});
      auto sc = co_await client->Execute(scan);
      scan_error = sc ? 0 : sc.error();
      if (sc && sc->Items().size() == 2) scanned = sc->Items()[1].Items().size();
      Command del = Command::Of({"DEL", key});
      auto d = co_await client->Execute(del);
      del_error = d ? 0 : d.error();
      done = true;
      co_return;
    }());
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 10000ms));
  CHECK_EQ(ping_error, 0);
  CHECK_EQ(set_error, 0);
  CHECK_EQ(get_error, 0);
  CHECK_EQ(got, std::string("v\0:\r\n", 5));
  CHECK_EQ(scan_error, 0);
  CHECK_GE(scanned, std::size_t{1});
  CHECK_EQ(del_error, 0);
  thread.loop()->RunInLoopSync([&]() { client->Close(); });
  thread.Stop();
  thread.Join();
}

}  // namespace
