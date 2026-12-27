// Tests for store::postgres PG4：执行循环真跑（假 PostgreSQL 服务端）、超时 + PQcancel、
// 阶段预算、Transaction / Lease 归还路径 / 析构异步回滚。
//
// 不需要真实 postgres 服务端：`fake_pg_server.h` 是一个只实现 libpq 客户端子集的阻塞
// socket 假后端（自有线程，POSIX + Winsock 兼容）。真库用例（§19.4 的 7–12）由环境变量
// `PGTEST_DSN` 门控，本机未设时只打印跳过并返回。
//
// SPDX-License-Identifier: MIT

#include "fake_pg_server.h"
#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/cancel.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/store/postgres/pg_connection.h>
#include <uvpp/store/postgres/pg_error.h>
#include <uvpp/store/postgres/pg_pool.h>
#include <uvpp/store/postgres/pg_timeout.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::store::postgres::CancelSentCount;
using uvpp::store::postgres::CancelTimeoutCount;
using uvpp::store::postgres::Connection;
using uvpp::store::postgres::ConnectionOptions;
using uvpp::store::postgres::ConnState;
using uvpp::store::postgres::ConnStateName;
using uvpp::store::postgres::ErrorKind;
using uvpp::store::postgres::IsolationLevel;
using uvpp::store::postgres::Lease;
using uvpp::store::postgres::Pool;
using uvpp::store::postgres::PoolOptions;
using uvpp::store::postgres::Query;
using uvpp::store::postgres::SqlErrorCode;
using uvpp::store::postgres::Timeout;
using uvpp::store::postgres::Transaction;
using uvpp::store::postgres::TxBeginCount;
using uvpp::store::postgres::TxCommitCount;
using uvpp::store::postgres::TxRollbackCount;
using uvpp::store::postgres::TxStatus;
using uvpp::store::postgres::TxStatusName;
using uvpp_test::Cell;
using FakeResult = FakePgServer::Result;

ConnectionOptions FakeOptions(std::uint16_t port) {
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
  options.command_timeout = 3000ms;
  options.cancel_timeout = 1000ms;
  return options;
}

Query MakeQuery(const char* sql) {
  return Query::Make(sql, std::span<const uvpp::store::postgres::Param>()).value();
}

/// 假服务端的通用应答：SET / BEGIN / COMMIT / ROLLBACK 回对应命令标签，其余按 hook 决定。
FakeResult StandardCommandsThen(const std::string& sql,
                                const FakeResult& fallback) {
  if (sql.rfind("SET", 0) == 0) return FakeResult::Command("SET");
  if (sql.rfind("BEGIN", 0) == 0) return FakeResult::Command("BEGIN");
  if (sql.rfind("COMMIT", 0) == 0) return FakeResult::Command("COMMIT");
  if (sql.rfind("ROLLBACK", 0) == 0) return FakeResult::Command("ROLLBACK");
  return fallback;
}

struct ConnectOutcome {
  std::shared_ptr<Connection> conn;
  int error = 0;
  std::string text;
  std::chrono::milliseconds elapsed{0};
};

Task<void> ConnectFake(Loop* loop, ConnectionOptions options, ConnectOutcome* out,
                       Cell<bool>* done) {
  const auto started = std::chrono::steady_clock::now();
  std::string text;
  auto connected = co_await Connection::Create(loop, std::move(options), {}, &text);
  out->elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  if (connected) {
    out->conn = connected.value();
    out->error = 0;
  } else {
    out->error = connected.error();
  }
  out->text = std::move(text);
  *done = true;
  co_return;
}

// ---------------------------------------------------------------- 执行循环（真跑）

struct SelectOutcome {
  int error = 0;
  std::size_t sets = 0;
  std::size_t rows = 0;
  std::size_t cols = 0;
  std::string col0;
  std::string col1;
  unsigned int type0 = 0;
  unsigned int type1 = 0;
  std::int64_t id = 0;
  std::string name0;
  bool second_row_first_cell_null = false;
  std::string name1;
  std::string state_after;
  bool healthy_after = false;
};

Task<void> SelectScenario(Connection& conn, SelectOutcome* out, Cell<bool>* done) {
  auto result = co_await conn.Execute(MakeQuery("SELECT id, name FROM t"));
  if (!result) {
    out->error = result.error();
  } else {
    auto& set = result.value().Single();
    out->sets = result.value().size();
    out->rows = set.rows();
    out->cols = set.cols();
    if (set.cols() >= 2 && set.rows() >= 2) {
      out->col0 = std::string(set.column_name(0));
      out->col1 = std::string(set.column_name(1));
      out->type0 = set.column_type(0);
      out->type1 = set.column_type(1);
      out->id = set.At(0, 0).AsInt();
      out->name0 = std::string(set.At(0, 1).Text());
      out->second_row_first_cell_null = set.At(1, 0).IsNull();
      out->name1 = std::string(set.At(1, 1).Text());
    }
  }
  out->state_after = ConnStateName(conn.state());
  out->healthy_after = conn.healthy();
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, execute_returns_decoded_rows) {
  FakePgServer server;
  CHECK_TRUE(server.port() != 0);
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT id, name FROM t") != std::string::npos) {
      return FakeResult::Rows({{"id", 23}, {"name", 25}},
                              {{std::string("7"), std::string("alice")},
                               {std::nullopt, std::string("bob")}},
                              "SELECT 2");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.tx.rows");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> connected{false};
  ConnectOutcome conn_out;
  UVPP_GO(loop, ConnectFake(loop, FakeOptions(server.port()), &conn_out, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 6s));
  CHECK_EQ(conn_out.error, 0);
  CHECK_TRUE(conn_out.conn != nullptr);

  Cell<bool> done{false};
  SelectOutcome out;
  UVPP_GO(loop, SelectScenario(*conn_out.conn, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.sets, 1u);
  CHECK_EQ(out.rows, 2u);
  CHECK_EQ(out.cols, 2u);
  CHECK_TRUE(out.col0 == "id");
  CHECK_TRUE(out.col1 == "name");
  CHECK_EQ(out.type0, 23u);
  CHECK_EQ(out.type1, 25u);
  CHECK_EQ(out.id, 7);
  CHECK_TRUE(out.name0 == "alice");
  CHECK_TRUE(out.second_row_first_cell_null);
  CHECK_TRUE(out.name1 == "bob");
  CHECK_TRUE(out.state_after == "ready");
  CHECK_TRUE(out.healthy_after);

  loop->RunInLoopSync([&]() { conn_out.conn->Close(); });
  thread.Stop();
  thread.Join();
}

struct SqlErrorOutcome {
  int error = 0;
  std::string sqlstate;
  std::string message;
  std::string state_after_error;
  bool healthy_after_error = false;
  int second_error = UV_EPROTO;
  std::int64_t second_value = 0;
  std::string state_after_second;
};

/// 跑两次：先是一条会被服务端拒的 INSERT（SQL 级错误），再是一条正常 SELECT。
Task<void> TwiceScenario(Connection& conn, SqlErrorOutcome* out, Cell<bool>* done) {
  auto bad = co_await conn.Execute(MakeQuery("INSERT INTO t VALUES (1)"));
  out->error = bad ? 0 : bad.error();
  const auto& snapshot = conn.last_sql_error();
  out->sqlstate = std::string(snapshot.SqlState());
  out->message = snapshot.message;
  out->state_after_error = ConnStateName(conn.state());
  out->healthy_after_error = conn.healthy();

  // 上一条是 SQL 级错误（连接没坏）：错误快照清零，连接必须能继续执行。
  auto good = co_await conn.Execute(MakeQuery("SELECT 1"));
  if (good) {
    out->second_error = 0;
    out->second_value = good.value().Single().At(0, 0).AsInt();
  } else {
    out->second_error = good.error();
  }
  out->state_after_second = ConnStateName(conn.state());
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, sql_error_keeps_connection_usable) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("INSERT INTO t") != std::string::npos) {
      return FakeResult::Error("23505",
                               "duplicate key value violates unique constraint \"t_pkey\"");
    }
    if (sql.find("SELECT 1") != std::string::npos) {
      return FakeResult::Rows({{"?column?", 23}}, {{std::string("1")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.tx.sqlerror");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> connected{false};
  ConnectOutcome conn_out;
  UVPP_GO(loop, ConnectFake(loop, FakeOptions(server.port()), &conn_out, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 6s));
  CHECK_EQ(conn_out.error, 0);

  Cell<bool> done{false};
  SqlErrorOutcome out;
  UVPP_GO(loop, TwiceScenario(*conn_out.conn, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  // 23505 → kConflict（唯一约束冲突）→ UV_EEXIST；结构化快照保留 SQLSTATE 与 message。
  CHECK_EQ(out.error, SqlErrorCode(ErrorKind::kConflict));
  CHECK_TRUE(out.sqlstate == "23505");
  CHECK_TRUE(out.message.find("duplicate key") != std::string::npos);
  CHECK_TRUE(out.state_after_error == "ready");
  CHECK_TRUE(out.healthy_after_error);
  CHECK_EQ(out.second_error, 0);
  CHECK_EQ(out.second_value, 1);
  CHECK_TRUE(out.state_after_second == "ready");

  loop->RunInLoopSync([&]() { conn_out.conn->Close(); });
  thread.Stop();
  thread.Join();
}

// ------------------------------------------------------- 超时 + PQcancel（Work 线程）

struct TimeoutOutcome {
  int error = 0;
  std::string state_after;
  bool healthy_after = false;
};

Task<void> TimeoutScenario(Connection& conn, TimeoutOutcome* out, Cell<bool>* done) {
  auto result = co_await conn.Execute(MakeQuery("SELECT slow"));
  out->error = result ? 0 : result.error();
  out->state_after = ConnStateName(conn.state());
  out->healthy_after = conn.healthy();
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, command_timeout_sends_cancel_request_and_poisons) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT slow") != std::string::npos) return FakeResult::Silent();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.tx.timeout");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  ConnectionOptions options = FakeOptions(server.port());
  options.command_timeout = 150ms;
  options.cancel_timeout = 1500ms;

  Cell<bool> connected{false};
  ConnectOutcome conn_out;
  UVPP_GO(loop, ConnectFake(loop, options, &conn_out, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 6s));
  CHECK_EQ(conn_out.error, 0);

  const std::uint64_t sent_before = CancelSentCount();
  const std::uint64_t timeout_before = CancelTimeoutCount();

  Cell<bool> done{false};
  TimeoutOutcome out;
  UVPP_GO(loop, TimeoutScenario(*conn_out.conn, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.error, UV_ETIMEDOUT);
  // 先 PQcancel（Work 线程池）再 Poison + Close。
  CHECK_TRUE(out.state_after == "poisoned");
  CHECK_TRUE(!out.healthy_after);

  // CancelRequest 必须真的到达假服务端，且带的是 BackendKeyData 里的 pid/secret。
  CHECK_TRUE(server.WaitCancelRequest(3s));
  CHECK_EQ(server.cancel_requests(), 1);
  CHECK_EQ(server.last_cancel_pid(), static_cast<std::int32_t>(FakePgServer::kBackendPid));
  CHECK_EQ(server.last_cancel_secret(), static_cast<std::int32_t>(FakePgServer::kBackendSecret));
  CHECK_EQ(CancelSentCount(), sent_before + 1);
  // 假服务端立刻收下 CancelRequest，PQcancel 不会超时。
  CHECK_EQ(CancelTimeoutCount(), timeout_before);

  loop->RunInLoopSync([&]() { conn_out.conn->Close(); });
  thread.Stop();
  thread.Join();
}

// ------------------------------------------------------------ 阶段预算：session_timeout

UVPP_TEST(pg_tx, session_timeout_is_a_separate_budget_from_connect) {
  FakePgServer server;
  // SET 一律不回：建连（Startup 应答）已完成，卡在会话初始化。
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.rfind("SET", 0) == 0) return FakeResult::Silent();
    return FakeResult::Command("OK");
  });

  LoopThread thread("uvpp.pg.tx.session");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  ConnectionOptions options = FakeOptions(server.port());
  options.connect_timeout = 5000ms;  // 大预算：若误用 connect_timeout 会明显超时
  options.session_timeout = 150ms;

  Cell<bool> connected{false};
  ConnectOutcome out;
  UVPP_GO(loop, ConnectFake(loop, options, &out, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 6s));
  CHECK_EQ(out.error, UV_ETIMEDOUT);
  CHECK_TRUE(out.text == "postgres: session init timed out");
  CHECK_TRUE(out.conn == nullptr);
  // 150ms 的会话预算，不是 5000ms 的建连预算。
  CHECK_TRUE(out.elapsed < 3000ms);

  thread.Stop();
  thread.Join();
}

// ----------------------------------------------------------- Timeout 自身（纯逻辑）

struct ArmOutcome {
  bool armed = false;
  bool cancelled_before = true;
  bool cancelled = false;
  int reason = 0;
  bool expired = false;
};

Task<void> ArmTimeoutScenario(Loop* loop, ArmOutcome* out, Cell<bool>* done) {
  auto armed = Timeout::Arm(loop, {}, 40ms);
  out->armed = armed.has_value();
  if (armed) {
    out->cancelled_before = armed->cancelled();
    for (int i = 0; i < 200 && !armed->cancelled(); ++i) co_await uvpp::SleepFor(5ms);
    out->cancelled = armed->cancelled();
    out->reason = armed->token().cause().reason;
    out->expired = armed->expired();
  }
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, timeout_arm_fires_with_etimedout) {
  LoopThread thread("uvpp.pg.tx.arm");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> done{false};
  ArmOutcome out;
  UVPP_GO(loop, ArmTimeoutScenario(loop, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 4s));
  CHECK_TRUE(out.armed);
  CHECK_TRUE(!out.cancelled_before);
  CHECK_TRUE(out.cancelled);
  CHECK_EQ(out.reason, UV_ETIMEDOUT);
  CHECK_TRUE(out.expired);

  thread.Stop();
  thread.Join();
}

Task<void> ParentCancelScenario(Loop* loop, ArmOutcome* out, Cell<bool>* done) {
  CancelSource parent(loop);
  auto armed = Timeout::Arm(loop, parent.Token(), 5000ms);
  out->armed = armed.has_value();
  if (armed) {
    out->cancelled_before = armed->cancelled();
    parent.Cancel(UV_ECANCELED, "caller gone");
    out->cancelled = armed->cancelled();
    out->reason = armed->token().cause().reason;
    // 父级取消带的是父级原因，不能误判成自己的预算超时。
    out->expired = armed->expired();
  }
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, timeout_parent_cancel_keeps_parent_reason) {
  LoopThread thread("uvpp.pg.tx.parentcancel");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> done{false};
  ArmOutcome out;
  UVPP_GO(loop, ParentCancelScenario(loop, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 4s));
  CHECK_TRUE(out.armed);
  CHECK_TRUE(!out.cancelled_before);
  CHECK_TRUE(out.cancelled);
  CHECK_EQ(out.reason, UV_ECANCELED);
  CHECK_TRUE(!out.expired);

  thread.Stop();
  thread.Join();
}

Task<void> ZeroBudgetScenario(Loop* loop, ArmOutcome* out, Cell<bool>* done) {
  CancelSource parent(loop);
  auto armed = Timeout::Arm(loop, parent.Token(), 0ms);
  out->armed = armed.has_value();
  if (armed) {
    // budget <= 0 不挂表：只镜像父 token。
    out->cancelled_before = armed->cancelled();
    parent.Cancel(UV_ECANCELED, "mirror");
    out->cancelled = armed->cancelled();
    out->reason = armed->token().cause().reason;
    out->expired = armed->expired();
  }
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, timeout_zero_budget_only_mirrors_parent) {
  LoopThread thread("uvpp.pg.tx.zerobudget");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> done{false};
  ArmOutcome out;
  UVPP_GO(loop, ZeroBudgetScenario(loop, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 4s));
  CHECK_TRUE(out.armed);
  CHECK_TRUE(!out.cancelled_before);
  CHECK_TRUE(out.cancelled);
  CHECK_EQ(out.reason, UV_ECANCELED);
  CHECK_TRUE(!out.expired);

  thread.Stop();
  thread.Join();
}

// ------------------------------------------------------------- Transaction / Lease

struct TxCommitOutcome {
  int begin_error = UV_EPROTO;
  bool active_after_begin = false;
  std::string state_after_begin;
  int inner_error = UV_EPROTO;
  std::int64_t value = 0;
  int commit_error = UV_EPROTO;
  bool active_after_commit = true;
  bool needs_rollback_after_commit = true;
  std::string state_after_commit;
};

Task<void> TxCommitScenario(std::shared_ptr<Connection> conn, TxCommitOutcome* out,
                            Cell<bool>* done) {
  Connection* raw = conn.get();
  Lease lease = Lease::Adopt(std::move(conn));
  auto began = co_await Transaction::Begin(std::move(lease), IsolationLevel::kSerializable);
  if (!began) {
    out->begin_error = began.error();
    *done = true;
    co_return;
  }
  out->begin_error = 0;
  Transaction tx = std::move(began.value());
  out->active_after_begin = tx.active();
  out->state_after_begin = TxStatusName(raw->transaction_state());

  auto inner = co_await tx.Execute(MakeQuery("SELECT 1"));
  if (inner) {
    out->inner_error = 0;
    out->value = inner.value().Single().At(0, 0).AsInt();
  } else {
    out->inner_error = inner.error();
  }

  auto committed = co_await tx.Commit();
  out->commit_error = committed ? 0 : committed.error();
  out->active_after_commit = tx.active();
  out->needs_rollback_after_commit = tx.needs_rollback();
  out->state_after_commit = TxStatusName(raw->transaction_state());
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, transaction_begin_execute_commit_and_counters) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) {
      return FakeResult::Rows({{"?column?", 23}}, {{std::string("1")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.tx.commit");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> connected{false};
  ConnectOutcome conn_out;
  UVPP_GO(loop, ConnectFake(loop, FakeOptions(server.port()), &conn_out, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 6s));
  CHECK_EQ(conn_out.error, 0);

  const std::uint64_t begin_before = TxBeginCount();
  const std::uint64_t commit_before = TxCommitCount();
  const std::uint64_t rollback_before = TxRollbackCount();

  Cell<bool> done{false};
  TxCommitOutcome out;
  UVPP_GO(loop, TxCommitScenario(conn_out.conn, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.begin_error, 0);
  CHECK_TRUE(out.active_after_begin);
  CHECK_TRUE(out.state_after_begin == "in_tx");
  CHECK_EQ(out.inner_error, 0);
  CHECK_EQ(out.value, 1);
  CHECK_EQ(out.commit_error, 0);
  CHECK_TRUE(!out.active_after_commit);
  CHECK_TRUE(!out.needs_rollback_after_commit);
  CHECK_TRUE(out.state_after_commit == "idle");

  // 服务端侧：隔离级别写进了 BEGIN；提交后归还路径不再多发 ROLLBACK；Adopt 无池 → 关闭。
  CHECK_EQ(server.CountQueries("BEGIN ISOLATION LEVEL serializable"), 1);
  CHECK_EQ(server.CountQueries("COMMIT"), 1);
  CHECK_EQ(server.CountQueries("ROLLBACK"), 0);
  CHECK_EQ(TxBeginCount(), begin_before + 1);
  CHECK_EQ(TxCommitCount(), commit_before + 1);
  CHECK_EQ(TxRollbackCount(), rollback_before);
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return conn_out.conn->state() == ConnState::kIdle; }, 3s));

  thread.Stop();
  thread.Join();
}

struct TxInErrorOutcome {
  int begin_error = UV_EPROTO;
  int first_error = UV_EPROTO;
  std::string first_sqlstate;
  std::string state_after_error;
  bool healthy_after_error = false;
  int blocked_error = UV_EPROTO;
  std::string state_after_blocked;
  int rollback_error = UV_EPROTO;
  std::string state_after_rollback;
  bool active_after_rollback = true;
  int after_rollback_error = UV_EPROTO;
  std::int64_t after_rollback_value = 0;
};

/// 事务内先撞一条 SQL 错（服务端把事务打成 INERROR）→ 普通语句被入口拦 → ROLLBACK → 恢复。
Task<void> TxInErrorScenario(std::shared_ptr<Connection> conn, TxInErrorOutcome* out,
                             Cell<bool>* done) {
  Connection* raw = conn.get();
  auto began = co_await Transaction::Begin(Lease::Adopt(std::move(conn)),
                                           IsolationLevel::kReadCommitted);
  if (!began) {
    out->begin_error = began.error();
    *done = true;
    co_return;
  }
  out->begin_error = 0;
  Transaction tx = std::move(began.value());

  auto bad = co_await tx.Execute(MakeQuery("INSERT INTO t VALUES (1)"));
  out->first_error = bad ? 0 : bad.error();
  out->first_sqlstate = std::string(raw->last_sql_error().SqlState());
  out->state_after_error = TxStatusName(raw->transaction_state());
  out->healthy_after_error = raw->healthy();

  // 事务已废：连接还活着，但普通 Execute 一律 UV_EPIPE，必须先 ROLLBACK。
  auto blocked = co_await tx.Execute(MakeQuery("SELECT 1"));
  out->blocked_error = blocked ? 0 : blocked.error();
  out->state_after_blocked = TxStatusName(raw->transaction_state());

  auto rolled = co_await tx.Rollback();
  out->rollback_error = rolled ? 0 : rolled.error();
  out->state_after_rollback = TxStatusName(raw->transaction_state());
  out->active_after_rollback = tx.active();

  auto after = co_await raw->Execute(MakeQuery("SELECT 1"));
  if (after) {
    out->after_rollback_error = 0;
    out->after_rollback_value = after.value().Single().At(0, 0).AsInt();
  } else {
    out->after_rollback_error = after.error();
  }
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, inerror_blocks_execute_until_rollback) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("INSERT INTO t") != std::string::npos) {
      return FakeResult::Error("23505", "duplicate key");
    }
    if (sql.find("SELECT 1") != std::string::npos) {
      return FakeResult::Rows({{"?column?", 23}}, {{std::string("1")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.tx.inerror");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> connected{false};
  ConnectOutcome conn_out;
  UVPP_GO(loop, ConnectFake(loop, FakeOptions(server.port()), &conn_out, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 6s));
  CHECK_EQ(conn_out.error, 0);

  const std::uint64_t rollback_before = TxRollbackCount();

  Cell<bool> done{false};
  TxInErrorOutcome out;
  UVPP_GO(loop, TxInErrorScenario(conn_out.conn, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.begin_error, 0);
  CHECK_EQ(out.first_error, SqlErrorCode(ErrorKind::kConflict));
  CHECK_TRUE(out.first_sqlstate == "23505");
  CHECK_TRUE(out.state_after_error == "in_error");
  // INERROR 时连接还活着（不 Poison），只是事务废了。
  CHECK_TRUE(out.healthy_after_error);
  CHECK_EQ(out.blocked_error, UV_EPIPE);
  CHECK_TRUE(out.state_after_blocked == "in_error");
  CHECK_EQ(out.rollback_error, 0);
  CHECK_TRUE(out.state_after_rollback == "idle");
  CHECK_TRUE(!out.active_after_rollback);
  CHECK_EQ(out.after_rollback_error, 0);
  CHECK_EQ(out.after_rollback_value, 1);

  CHECK_EQ(server.CountQueries("BEGIN ISOLATION LEVEL read committed"), 1);
  CHECK_EQ(server.CountQueries("ROLLBACK"), 1);
  CHECK_EQ(server.CountQueries("COMMIT"), 0);
  CHECK_EQ(TxRollbackCount(), rollback_before + 1);

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return conn_out.conn->state() == ConnState::kIdle; }, 3s));
  thread.Stop();
  thread.Join();
}

struct TxDtorOutcome {
  int begin_error = UV_EPROTO;
  int exec_error = UV_EPROTO;
  bool needs_rollback_before_dtor = false;
};

/// 开了事务、执行成功、既不 Commit 也不 Rollback 就出作用域。
Task<void> TxDtorScenario(std::shared_ptr<Connection> conn, TxDtorOutcome* out,
                          Cell<bool>* done) {
  {
    auto began = co_await Transaction::Begin(Lease::Adopt(std::move(conn)),
                                             IsolationLevel::kRepeatableRead);
    if (!began) {
      out->begin_error = began.error();
    } else {
      out->begin_error = 0;
      Transaction tx = std::move(began.value());
      auto result = co_await tx.Execute(MakeQuery("SELECT 1"));
      out->exec_error = result ? 0 : result.error();
      out->needs_rollback_before_dtor = tx.needs_rollback();
    }
  }
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, transaction_destructor_rolls_back_asynchronously) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) {
      return FakeResult::Rows({{"?column?", 23}}, {{std::string("1")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.tx.dtor");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> connected{false};
  ConnectOutcome conn_out;
  UVPP_GO(loop, ConnectFake(loop, FakeOptions(server.port()), &conn_out, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 6s));
  CHECK_EQ(conn_out.error, 0);

  const std::uint64_t rollback_before = TxRollbackCount();
  const std::uint64_t commit_before = TxCommitCount();

  Cell<bool> done{false};
  TxDtorOutcome out;
  UVPP_GO(loop, TxDtorScenario(conn_out.conn, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.begin_error, 0);
  CHECK_EQ(out.exec_error, 0);
  CHECK_TRUE(out.needs_rollback_before_dtor);

  // 析构不做 IO：真正的 ROLLBACK 由租约归还路径的游离协程在 loop 上补上。
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.CountQueries("ROLLBACK") == 1; }, 3s));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return conn_out.conn->state() == ConnState::kIdle; }, 3s));
  CHECK_EQ(server.CountQueries("BEGIN ISOLATION LEVEL repeatable read"), 1);
  CHECK_EQ(server.CountQueries("COMMIT"), 0);
  CHECK_EQ(TxRollbackCount(), rollback_before + 1);
  CHECK_EQ(TxCommitCount(), commit_before);

  thread.Stop();
  thread.Join();
}

struct RejectOutcome {
  int empty_error = UV_EPROTO;
  int poisoned_error = UV_EPROTO;
  std::string state_after_poison;
};

Task<void> RejectScenario(std::shared_ptr<Connection> conn, RejectOutcome* out,
                          Cell<bool>* done) {
  auto empty = co_await Transaction::Begin(Lease(), IsolationLevel::kReadCommitted);
  out->empty_error = empty ? 0 : empty.error();

  conn->Poison();
  out->state_after_poison = ConnStateName(conn->state());
  auto poisoned = co_await Transaction::Begin(Lease::Adopt(conn),
                                              IsolationLevel::kReadCommitted);
  out->poisoned_error = poisoned ? 0 : poisoned.error();
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, begin_rejects_empty_and_unhealthy_lease) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.tx.reject");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  Cell<bool> connected{false};
  ConnectOutcome conn_out;
  UVPP_GO(loop, ConnectFake(loop, FakeOptions(server.port()), &conn_out, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 6s));
  CHECK_EQ(conn_out.error, 0);

  Cell<bool> done{false};
  RejectOutcome out;
  UVPP_GO(loop, RejectScenario(conn_out.conn, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.empty_error, UV_EINVAL);
  CHECK_TRUE(out.state_after_poison == "poisoned");
  CHECK_EQ(out.poisoned_error, UV_EPIPE);
  // 两个失败都在发 SQL 之前就拦下了：服务端没收到任何 BEGIN。
  CHECK_EQ(server.CountQueries("BEGIN"), 0);

  // Poison 过的连接 Close 后仍保持 kPoisoned（已判死，只允许 Close），句柄已释放。
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return conn_out.conn->handle() == nullptr; }, 3s));
  CHECK_TRUE(conn_out.conn->state() == ConnState::kPoisoned);
  thread.Stop();
  thread.Join();
}

// ------------------------------------------------------------- Pool / Retry（PG5 起走真池）

Task<uvpp::Result<void>> RetryBodyProbe(Transaction&) { co_return uvpp::Result<void>(); }

/// 编译期实例化 `RetryTransaction` 的模板体；整段重试语义在 `test_pg_pool.cc`
/// （`pg_pool.retry_transaction_retries_serialization_failure`）上跑真池验收。
void InstantiateRetryTransaction(Pool& pool) {
  (void)uvpp::store::postgres::RetryTransaction(pool, IsolationLevel::kReadCommitted, 2,
                                                &RetryBodyProbe);
}

UVPP_TEST(pg_tx, pool_create_is_available_after_pg5) {
  (void)&InstantiateRetryTransaction;
  FakePgServer server;
  LoopThread thread("uvpp.pg.tx.pool");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  // PG5 落地后 `Pool::Create` 对合法参数返回可用的池（占位 `UV_ENOTSUP` 已移除），
  // 状态机细节见 `test_pg_pool.cc`。
  auto pool = Pool::Create(loop, FakeOptions(server.port()), PoolOptions{});
  CHECK_TRUE(pool.has_value());
  if (pool) {
    CHECK_EQ(pool.value()->idle(), 0u);
    CHECK_EQ(pool.value()->total(), 0u);
    loop->RunInLoopSync([&]() { pool.value()->Close(); });
  }

  thread.Stop();
  thread.Join();
}

// ============================================================================
// 真库集成（§19.4 的 7–12 中属 PG4 的范围：事务提交/回滚、INERROR、取消）。
// 由环境变量 `PGTEST_DSN` 门控：未设时打印 SKIP 并直接返回（本地标待环境）。
// DSN 支持 libpq URL（`postgresql://user:pass@host:port/dbname?sslmode=disable`）
// 与 key=value（`host=... port=... dbname=... user=... password=...`）两种写法。
// ============================================================================

bool ParseDsnForTest(const std::string& dsn, ConnectionOptions* out, std::string* error) {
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

struct RealTxOutcome {
  int begin_error = -999;
  int insert_error = -999;
  int commit_error = -999;
  int rollback_error = -999;
  int first_error = -999;
  std::string first_sqlstate;
  std::string state_after_error;
  int blocked_error = -999;
  std::string state_after;
  int count_error = -999;
  int count = -1;
  int cancel_error = -999;
  std::chrono::milliseconds cancel_elapsed{0};
  std::string state_after_cancel;
};

Task<void> RealExecScenario(std::shared_ptr<Connection> conn, const char* const* statements,
                            std::size_t count, int* first_error, Cell<bool>* done) {
  *first_error = 0;
  for (std::size_t i = 0; i < count; ++i) {
    auto result = co_await conn->Execute(MakeQuery(statements[i]));
    if (!result) {
      *first_error = result.error();
      break;
    }
  }
  *done = true;
  co_return;
}

Task<void> RealCountScenario(std::shared_ptr<Connection> conn, const char* sql, int* count,
                             int* error, Cell<bool>* done) {
  auto result = co_await conn->Execute(MakeQuery(sql));
  if (!result) {
    *error = result.error();
  } else {
    *error = 0;
    *count = static_cast<int>(result.value().Single().At(0, 0).AsInt());
  }
  *done = true;
  co_return;
}

Task<void> RealCommitScenario(std::shared_ptr<Connection> conn, RealTxOutcome* out,
                              Cell<bool>* done) {
  auto began = co_await Transaction::Begin(Lease::Adopt(conn), IsolationLevel::kReadCommitted);
  if (!began) {
    out->begin_error = began.error();
    *done = true;
    co_return;
  }
  out->begin_error = 0;
  {
    Transaction tx = std::move(began.value());
    auto inserted = co_await tx.Execute(MakeQuery("INSERT INTO pg4_probe VALUES (1)"));
    out->insert_error = inserted ? 0 : inserted.error();
    auto committed = co_await tx.Commit();
    out->commit_error = committed ? 0 : committed.error();
    out->state_after = TxStatusName(conn->transaction_state());
  }
  *done = true;
  co_return;
}

Task<void> RealRollbackScenario(std::shared_ptr<Connection> conn, RealTxOutcome* out,
                                Cell<bool>* done) {
  auto began = co_await Transaction::Begin(Lease::Adopt(conn), IsolationLevel::kReadCommitted);
  if (!began) {
    out->begin_error = began.error();
    *done = true;
    co_return;
  }
  out->begin_error = 0;
  {
    Transaction tx = std::move(began.value());
    auto inserted = co_await tx.Execute(MakeQuery("INSERT INTO pg4_probe VALUES (2)"));
    out->insert_error = inserted ? 0 : inserted.error();
    auto rolled = co_await tx.Rollback();
    out->rollback_error = rolled ? 0 : rolled.error();
    out->state_after = TxStatusName(conn->transaction_state());
    auto counted = co_await conn->Execute(MakeQuery("SELECT count(*) FROM pg4_probe WHERE id = 2"));
    if (counted) {
      out->count_error = 0;
      out->count = static_cast<int>(counted.value().Single().At(0, 0).AsInt());
    } else {
      out->count_error = counted.error();
    }
  }
  *done = true;
  co_return;
}

Task<void> RealInErrorScenario(std::shared_ptr<Connection> conn, RealTxOutcome* out,
                               Cell<bool>* done) {
  auto began = co_await Transaction::Begin(Lease::Adopt(conn), IsolationLevel::kReadCommitted);
  if (!began) {
    out->begin_error = began.error();
    *done = true;
    co_return;
  }
  out->begin_error = 0;
  {
    Transaction tx = std::move(began.value());
    // id=1 已在上一条提交用例里插入：这里撞主键 → 23505 → kConflict。
    auto dup = co_await tx.Execute(MakeQuery("INSERT INTO pg4_probe VALUES (1)"));
    out->first_error = dup ? 0 : dup.error();
    out->first_sqlstate = std::string(conn->last_sql_error().SqlState());
    out->state_after_error = TxStatusName(conn->transaction_state());
    auto blocked = co_await tx.Execute(MakeQuery("SELECT 1"));
    out->blocked_error = blocked ? 0 : blocked.error();
    auto rolled = co_await tx.Rollback();
    out->rollback_error = rolled ? 0 : rolled.error();
    out->state_after = TxStatusName(conn->transaction_state());
  }
  *done = true;
  co_return;
}

Task<void> RealCancelScenario(std::shared_ptr<Connection> conn, RealTxOutcome* out,
                              Cell<bool>* done) {
  const auto started = std::chrono::steady_clock::now();
  auto result = co_await conn->Execute(MakeQuery("SELECT pg_sleep(10)"));
  out->cancel_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  out->cancel_error = result ? 0 : result.error();
  out->state_after_cancel = ConnStateName(conn->state());
  *done = true;
  co_return;
}

UVPP_TEST(pg_tx, real_database_commit_rollback_inerror_cancel) {
  const char* dsn_env = std::getenv("PGTEST_DSN");
  if (dsn_env == nullptr || dsn_env[0] == '\0') {
    std::printf(
        "[  SKIP  ] pg_tx.real_database_commit_rollback_inerror_cancel: PGTEST_DSN not set\n");
    return;
  }
  ConnectionOptions options;
  std::string dsn_error;
  CHECK_TRUE(ParseDsnForTest(dsn_env, &options, &dsn_error));
  if (!dsn_error.empty()) return;

  LoopThread thread("uvpp.pg.tx.realdb");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  auto run_exec = [loop](std::shared_ptr<Connection> conn, const char* const* sqls,
                         std::size_t count) {
    Cell<bool> done{false};
    int error = 0;
    UVPP_GO(loop, RealExecScenario(std::move(conn), sqls, count, &error, &done));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 8s));
    return error;
  };

  // 建表 + 清空（普通表，跨连接可见；临时表是会话级的，验不了"另一连接可见"）。
  {
    Cell<bool> connected{false};
    ConnectOutcome co;
    UVPP_GO(loop, ConnectFake(loop, options, &co, &connected));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 8s));
    CHECK_EQ(co.error, 0);
    const char* setup[] = {"DROP TABLE IF EXISTS pg4_probe", "CREATE TABLE pg4_probe (id int PRIMARY KEY)",
                           "DELETE FROM pg4_probe"};
    CHECK_EQ(run_exec(co.conn, setup, 3), 0);
  }

  // 7) 事务提交：另一条连接可见。
  {
    Cell<bool> connected{false};
    ConnectOutcome writer;
    UVPP_GO(loop, ConnectFake(loop, options, &writer, &connected));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 8s));
    CHECK_EQ(writer.error, 0);
    Cell<bool> done{false};
    RealTxOutcome out;
    UVPP_GO(loop, RealCommitScenario(writer.conn, &out, &done));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 8s));
    CHECK_EQ(out.begin_error, 0);
    CHECK_EQ(out.insert_error, 0);
    CHECK_EQ(out.commit_error, 0);
    CHECK_TRUE(out.state_after == "idle");

    Cell<bool> connected2{false};
    ConnectOutcome reader;
    UVPP_GO(loop, ConnectFake(loop, options, &reader, &connected2));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected2.get(); }, 8s));
    CHECK_EQ(reader.error, 0);
    Cell<bool> counted{false};
    int count = -1;
    int count_error = -999;
    UVPP_GO(loop, RealCountScenario(reader.conn, "SELECT count(*) FROM pg4_probe WHERE id = 1",
                                    &count, &count_error, &counted));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return counted.get(); }, 8s));
    CHECK_EQ(count_error, 0);
    CHECK_EQ(count, 1);
  }

  // 8) 事务回滚：写不可见，归还后事务状态为 IDLE。
  {
    Cell<bool> connected{false};
    ConnectOutcome co;
    UVPP_GO(loop, ConnectFake(loop, options, &co, &connected));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 8s));
    CHECK_EQ(co.error, 0);
    Cell<bool> done{false};
    RealTxOutcome out;
    UVPP_GO(loop, RealRollbackScenario(co.conn, &out, &done));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 8s));
    CHECK_EQ(out.begin_error, 0);
    CHECK_EQ(out.insert_error, 0);
    CHECK_EQ(out.rollback_error, 0);
    CHECK_TRUE(out.state_after == "idle");
    CHECK_EQ(out.count_error, 0);
    CHECK_EQ(out.count, 0);
  }

  // 9) 事务内错误后再 Execute → UV_EPIPE（PQTRANS_INERROR），Rollback 后恢复。
  {
    Cell<bool> connected{false};
    ConnectOutcome co;
    UVPP_GO(loop, ConnectFake(loop, options, &co, &connected));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 8s));
    CHECK_EQ(co.error, 0);
    Cell<bool> done{false};
    RealTxOutcome out;
    UVPP_GO(loop, RealInErrorScenario(co.conn, &out, &done));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 8s));
    CHECK_EQ(out.begin_error, 0);
    CHECK_EQ(out.first_error, SqlErrorCode(ErrorKind::kConflict));
    CHECK_TRUE(out.first_sqlstate == "23505");
    CHECK_TRUE(out.state_after_error == "in_error");
    CHECK_EQ(out.blocked_error, UV_EPIPE);
    CHECK_EQ(out.rollback_error, 0);
    CHECK_TRUE(out.state_after == "idle");
  }

  // 10) 取消：SELECT pg_sleep(10) + 200 ms 预算 → 超时返回，连接被丢弃（Poison + Close）。
  {
    ConnectionOptions cancel_options = options;
    cancel_options.command_timeout = 200ms;
    cancel_options.cancel_timeout = 1000ms;
    Cell<bool> connected{false};
    ConnectOutcome co;
    UVPP_GO(loop, ConnectFake(loop, cancel_options, &co, &connected));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 8s));
    CHECK_EQ(co.error, 0);
    Cell<bool> done{false};
    RealTxOutcome out;
    UVPP_GO(loop, RealCancelScenario(co.conn, &out, &done));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 8s));
    CHECK_TRUE(out.cancel_error == UV_ETIMEDOUT || out.cancel_error == SqlErrorCode(ErrorKind::kCanceled));
    CHECK_TRUE(out.cancel_elapsed < 3000ms);
    CHECK_TRUE(out.state_after_cancel == "poisoned");
  }

  // 清理。
  {
    Cell<bool> connected{false};
    ConnectOutcome co;
    UVPP_GO(loop, ConnectFake(loop, options, &co, &connected));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get(); }, 8s));
    CHECK_EQ(co.error, 0);
    const char* cleanup[] = {"DROP TABLE IF EXISTS pg4_probe"};
    CHECK_EQ(run_exec(co.conn, cleanup, 1), 0);
  }

  thread.Stop();
  thread.Join();
}

}  // namespace
