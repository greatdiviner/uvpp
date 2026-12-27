// Tests for `pcdn::resource::PgPoolPort`（PG6）：把 `PgCommandPort` 接到
// `store::postgres::Pool`——文本参数透传 / NULL 参数、行文本透传（NULL → nullopt）、
// 命令结果 affected_rows、SQL 错误码透传且连接回池、`$n` 校验在建连之前失败、
// 传输超时后丢弃连接并在下次重建。全部跑在假 PostgreSQL 服务端上（不连库）。
//
// SPDX-License-Identifier: MIT

#include "../store/fake_pg_server.h"
#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/catalog.h>
#include <uvpp/pcdn/resource/pg_port.h>
#include <uvpp/store/postgres/pg_connection.h>
#include <uvpp/store/postgres/pg_pool.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::pcdn::resource::PgCommandPort;
using uvpp::pcdn::resource::PgPoolPort;
using uvpp::pcdn::resource::PgResult;
using uvpp::store::postgres::ConnectionOptions;
using uvpp::store::postgres::Lease;
using uvpp::store::postgres::Pool;
using uvpp::store::postgres::PoolOptions;
using uvpp_test::Cell;
using FakeResult = FakePgServer::Result;

ConnectionOptions FakeOptions(std::uint16_t port, std::chrono::milliseconds command_timeout) {
  ConnectionOptions options;
  options.host = "127.0.0.1";
  options.hostaddr = "127.0.0.1";
  options.port = port;
  options.dbname = "uvpp";
  options.user = "uvpp";
  options.sslmode = "disable";
  options.application_name = "uvpp-test";
  options.connect_timeout = 3000ms;
  options.session_timeout = 3000ms;
  options.command_timeout = command_timeout;
  options.cancel_timeout = 500ms;
  return options;
}

FakeResult StandardCommandsThen(const std::string& sql, const FakeResult& fallback) {
  if (sql.rfind("SET", 0) == 0) return FakeResult::Command("SET");
  if (sql.rfind("BEGIN", 0) == 0) return FakeResult::Command("BEGIN");
  if (sql.rfind("COMMIT", 0) == 0) return FakeResult::Command("COMMIT");
  if (sql.rfind("ROLLBACK", 0) == 0) return FakeResult::Command("ROLLBACK");
  return fallback;
}

std::size_t IdleOnLoop(Loop* loop, Pool* pool) {
  std::size_t value = 0;
  loop->RunInLoopSync([&]() { value = pool->idle(); });
  return value;
}

std::size_t TotalOnLoop(Loop* loop, Pool* pool) {
  std::size_t value = 0;
  loop->RunInLoopSync([&]() { value = pool->total(); });
  return value;
}

struct PortOutcome {
  int error = -999;
  PgResult result;
  bool has_value = false;
};

/// 在 loop 上把一条语句送进 `PgPoolPort`。参数文本由调用方在测试线程持有（活到结束）。
Task<void> RunPortQuery(PgPoolPort* port, std::string_view sql,
                        std::vector<std::string_view> params, PortOutcome* out,
                        Cell<bool>* done) {
  std::span<const std::string_view> span(params.data(), params.size());
  auto result = co_await port->Query(sql, span);
  if (!result) {
    out->error = result.error();
    out->has_value = false;
  } else {
    out->error = 0;
    out->result = std::move(result.value());
    out->has_value = true;
  }
  *done = true;
  co_return;
}

std::shared_ptr<Pool> MakePool(Loop* loop, std::uint16_t port,
                               std::chrono::milliseconds command_timeout = 3000ms) {
  PoolOptions options;
  options.max_total = 1;
  options.max_idle = 1;
  options.validate_on_acquire = false;
  options.acquire_timeout = 3000ms;
  auto created = Pool::Create(loop, FakeOptions(port, command_timeout), options);
  if (!created) return nullptr;
  return created.value();
}

UVPP_TEST(pg_pool_port, maps_rows_nulls_and_command_results) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1, 'abc'::text, NULL::text") != std::string::npos) {
      return FakeResult::Rows({{"a", 23}, {"b", 25}, {"c", 25}},
                              {{std::string("1"), std::string("abc"), std::nullopt}});
    }
    if (sql.find("SELECT $1::text") != std::string::npos) {
      return FakeResult::Rows({{"v", 25}}, {{std::nullopt}});
    }
    if (sql.find("INSERT INTO t") != std::string::npos) return FakeResult::Command("INSERT 0 1");
    if (sql.find("DELETE FROM t") != std::string::npos) return FakeResult::Command("DELETE 0");
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.port.rows");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();
  auto pool = MakePool(loop, server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) return;
  PgPoolPort port(*pool);

  // 行结果：三列文本透传，NULL → nullopt。
  Cell<bool> done{false};
  PortOutcome rows_out;
  UVPP_GO(loop, RunPortQuery(&port, "SELECT 1, 'abc'::text, NULL::text", {}, &rows_out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(rows_out.error, 0);
  CHECK_TRUE(rows_out.has_value);
  CHECK_TRUE(rows_out.result.HasRows());
  CHECK_EQ(rows_out.result.rows.size(), 1u);
  if (rows_out.result.rows.size() == 1) {
    const auto& row = rows_out.result.rows[0];
    CHECK_EQ(row.size(), 3u);
    if (row.size() == 3) {
      CHECK_TRUE(row[0].has_value());
      CHECK_TRUE(row[1].has_value());
      CHECK_TRUE(!row[2].has_value());
      if (row[0]) CHECK_TRUE(*row[0] == "1");
      if (row[1]) CHECK_TRUE(*row[1] == "abc");
    }
  }
  CHECK_EQ(rows_out.result.affected_rows, 0u);

  // 命令结果：rows 为空，affected_rows 来自 CommandComplete 标签。
  done = false;
  PortOutcome insert_out;
  UVPP_GO(loop, RunPortQuery(&port, "INSERT INTO t VALUES (1)", {}, &insert_out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(insert_out.error, 0);
  CHECK_TRUE(!insert_out.result.HasRows());
  CHECK_EQ(insert_out.result.affected_rows, 1u);

  // `DELETE 0`：affected_rows 为 0（PgCatalog 据此报 UV_ENOENT）。
  done = false;
  PortOutcome delete_out;
  UVPP_GO(loop, RunPortQuery(&port, "DELETE FROM t WHERE false", {}, &delete_out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(delete_out.error, 0);
  CHECK_EQ(delete_out.result.affected_rows, 0u);

  // 参数：`string_view()`（data()==nullptr）映射为 SQL NULL；文本参数原样透传。
  done = false;
  std::vector<std::string_view> null_param{std::string_view{}};
  PortOutcome null_out;
  UVPP_GO(loop, RunPortQuery(&port, "SELECT $1::text", null_param, &null_out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(null_out.error, 0);
  CHECK_TRUE(null_out.result.HasRows());
  if (null_out.result.rows.size() == 1 && null_out.result.rows[0].size() == 1) {
    CHECK_TRUE(!null_out.result.rows[0][0].has_value());
  }

  // 全程复用同一条池连接。
  CHECK_EQ(server.connections(), 1);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool_port, sql_error_maps_and_connection_returns_to_pool) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT bad") != std::string::npos) {
      return FakeResult::Error("42P01", "relation \"bad\" does not exist");
    }
    if (sql.find("SELECT 1") != std::string::npos) {
      return FakeResult::Rows({{"v", 23}}, {{std::string("1")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.port.sqlerr");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();
  auto pool = MakePool(loop, server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) return;
  PgPoolPort port(*pool);

  Cell<bool> done{false};
  PortOutcome bad;
  UVPP_GO(loop, RunPortQuery(&port, "SELECT bad", {}, &bad, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(bad.error, UV_ENOENT);  // 42P01 → kSchema → UV_ENOENT
  CHECK_TRUE(!bad.has_value);
  // SQL 错误不废连接：归还回池，下一条语句复用同一条连接。
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  done = false;
  PortOutcome good;
  UVPP_GO(loop, RunPortQuery(&port, "SELECT 1", {}, &good, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(good.error, 0);
  CHECK_EQ(good.result.rows.size(), 1u);
  CHECK_EQ(server.connections(), 1);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool_port, query_make_rejects_bad_placeholders_before_acquire) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.port.make");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();
  auto pool = MakePool(loop, server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) return;
  PgPoolPort port(*pool);

  // `$2` 出现但参数不足：`Query::Make` 直接 UV_EINVAL，不借连接、不建连。
  Cell<bool> done{false};
  PortOutcome out;
  UVPP_GO(loop, RunPortQuery(&port, "SELECT $2::int", {}, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.error, UV_EINVAL);
  CHECK_EQ(server.connections(), 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 0u);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool_port, transport_timeout_discards_connection_and_next_query_rebuilds) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT hang") != std::string::npos) return FakeResult::Silent();
    if (sql.find("SELECT 1") != std::string::npos) {
      return FakeResult::Rows({{"v", 23}}, {{std::string("1")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.port.timeout");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();
  auto pool = MakePool(loop, server.port(), 150ms);  // command_timeout = 150ms
  CHECK_TRUE(pool != nullptr);
  if (!pool) return;
  PgPoolPort port(*pool);

  Cell<bool> done{false};
  PortOutcome hung;
  UVPP_GO(loop, RunPortQuery(&port, "SELECT hang", {}, &hung, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(hung.error, UV_ETIMEDOUT);
  // 超时即废弃：连接被连接层 Poison + 关闭，归还路径不再放回池。
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 0u);

  // 下一次语句重建一条连接并成功。
  done = false;
  PortOutcome ok;
  UVPP_GO(loop, RunPortQuery(&port, "SELECT 1", {}, &ok, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(ok.error, 0);
  CHECK_EQ(ok.result.rows.size(), 1u);
  CHECK_EQ(server.connections(), 2);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

}  // namespace