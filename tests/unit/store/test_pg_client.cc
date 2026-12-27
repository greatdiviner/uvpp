// Tests for store::postgres Client facade（PG6）：Create 校验、statement_timeout 追加、
// Execute（Acquire → Execute → Release）、指标上报（MetricSink）、SQL 迁移脚本与
// `PgSchemaSql()` 逐字节一致；`PGTEST_DSN` 门控的真库冒烟 / 压测门控（本地 SKIP）。
//
// SPDX-License-Identifier: MIT

#include "fake_pg_server.h"
#include "pg_test_dsn.h"
#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/store/postgres/pg_client.h>
#include <uvpp/store/postgres/pg_connection.h>
#include <uvpp/store/postgres/pg_error.h>
#include <uvpp/store/postgres/pg_param.h>
#include <uvpp/store/postgres/pg_pool.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::LoopThread;
using uvpp::Task;
using uvpp::metrics::MetricSink;
using uvpp::store::postgres::Client;
using uvpp::store::postgres::ClientOptions;
using uvpp::store::postgres::ConnectionOptions;
using uvpp::store::postgres::IsolationLevel;
using uvpp::store::postgres::Lease;
using uvpp::store::postgres::Param;
using uvpp::store::postgres::PoolOptions;
using uvpp::store::postgres::Query;
using uvpp::store::postgres::Transaction;
using uvpp_test::Cell;
using uvpp_test::ParseDsnForTest;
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
  return Query::Make(sql, std::span<const Param>()).value();
}

FakeResult StandardCommandsThen(const std::string& sql, const FakeResult& fallback) {
  if (sql.rfind("SET", 0) == 0) return FakeResult::Command("SET");
  if (sql.rfind("BEGIN", 0) == 0) return FakeResult::Command("BEGIN");
  if (sql.rfind("COMMIT", 0) == 0) return FakeResult::Command("COMMIT");
  if (sql.rfind("ROLLBACK", 0) == 0) return FakeResult::Command("ROLLBACK");
  return fallback;
}

FakeResult SelectOneRow() { return FakeResult::Rows({{"?column?", 23}}, {{std::string("1")}}); }

/// 池占用只在池的 loop 线程上读（与池内修改同线程，无数据竞争）。
std::size_t IdleOnLoop(uvpp::Loop* loop, Client* client) {
  std::size_t value = 0;
  loop->RunInLoopSync([&]() { value = client->idle(); });
  return value;
}

std::size_t TotalOnLoop(uvpp::Loop* loop, Client* client) {
  std::size_t value = 0;
  loop->RunInLoopSync([&]() { value = client->total(); });
  return value;
}

/// 记录所有上报点的 MetricSink（loop 线程写、测试线程读，用互斥锁保护）。
class RecordingSink final : public MetricSink {
 public:
  struct Counter {
    std::string name;
    double value;
    std::string labels;
  };
  struct Gauge {
    std::string name;
    double value;
  };
  struct Histogram {
    std::string name;
    double value;
    std::string unit;
  };

  void OnCounter(std::string_view name, double value, std::string_view labels,
                 std::string_view) override {
    std::lock_guard<std::mutex> lock(mutex_);
    counters_.push_back(Counter{std::string(name), value, std::string(labels)});
  }
  void OnGauge(std::string_view name, double value, std::string_view,
               std::string_view) override {
    std::lock_guard<std::mutex> lock(mutex_);
    gauges_.push_back(Gauge{std::string(name), value});
  }
  void OnHistogram(std::string_view name, double value, std::string_view,
                   std::string_view unit) override {
    std::lock_guard<std::mutex> lock(mutex_);
    histograms_.push_back(Histogram{std::string(name), value, std::string(unit)});
  }
  void OnEvent(std::string_view, std::string_view, std::string_view) override {}

  double CounterSum(std::string_view name, std::string_view labels = {}) const {
    std::lock_guard<std::mutex> lock(mutex_);
    double sum = 0;
    for (const auto& counter : counters_) {
      if (counter.name != name) continue;
      if (!labels.empty() && counter.labels != labels) continue;
      sum += counter.value;
    }
    return sum;
  }
  bool HasCounter(std::string_view name, std::string_view labels = {}) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& counter : counters_) {
      if (counter.name != name) continue;
      if (!labels.empty() && counter.labels != labels) continue;
      return true;
    }
    return false;
  }
  /// 最近一次该 gauge 的值；从未上报返回 -1。
  double LastGauge(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = gauges_.rbegin(); it != gauges_.rend(); ++it) {
      if (it->name == name) return it->value;
    }
    return -1;
  }
  std::size_t HistogramCount(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0;
    for (const auto& sample : histograms_) {
      if (sample.name == name) ++count;
    }
    return count;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<Counter> counters_;
  std::vector<Gauge> gauges_;
  std::vector<Histogram> histograms_;
};

struct ExecOutcome {
  int error = -999;
  std::size_t result_sets = 0;
  std::size_t rows = 0;
  std::int64_t int_value = -1;
  int oob_after = 0;  ///< 非 0：成功后在结果集上故意越界读一次（造 `pg.result.oob_access`）
};

Task<void> ExecSelectOne(Client* client, const char* sql, bool poke_oob, ExecOutcome* out,
                         Cell<bool>* done) {
  Query query = MakeQuery(sql);
  auto result = co_await client->Execute(query);
  if (!result) {
    out->error = result.error();
    *done = true;
    co_return;
  }
  out->error = 0;
  out->result_sets = result.value().size();
  if (!result.value().empty()) {
    const auto& set = result.value().At(0);
    out->rows = set.rows();
    if (set.rows() > 0 && set.cols() > 0) out->int_value = set.At(0, 0).AsInt();
    if (poke_oob) {
      (void)set.At(set.rows() + 7, 0);
      out->oob_after = 1;
    }
  }
  *done = true;
  co_return;
}

struct TxOutcome {
  int acquire_error = -999;
  int begin_error = -999;
  int commit_error = -999;
};

Task<void> CommitOneTransaction(Client* client, TxOutcome* out, Cell<bool>* done) {
  auto acquired = co_await client->Acquire();
  if (!acquired) {
    out->acquire_error = acquired.error();
    *done = true;
    co_return;
  }
  out->acquire_error = 0;
  auto began = co_await Transaction::Begin(std::move(acquired.value()),
                                           IsolationLevel::kReadCommitted);
  if (!began) {
    out->begin_error = began.error();
    *done = true;
    co_return;
  }
  out->begin_error = 0;
  Transaction tx = std::move(began.value());
  auto committed = co_await tx.Commit();
  out->commit_error = committed ? 0 : committed.error();
  *done = true;
  co_return;
}

// ---------------------------------------------------------------- 用例

UVPP_TEST(pg_client, create_validates_and_executes_with_metrics) {
  auto bad = Client::Create(nullptr, ClientOptions{});
  CHECK_TRUE(!bad.has_value());
  if (!bad) CHECK_EQ(bad.error(), UV_EINVAL);

  LoopThread thread("uvpp.pg.client.basic");
  CHECK_EQ(thread.Start(), 0);
  auto* loop = thread.loop();

  // 池参数非法（max_total=0）透传成 UV_EINVAL。
  {
    ClientOptions options;
    options.conn = FakeOptions(1);
    options.pool.max_total = 0;
    auto rejected = Client::Create(loop, options);
    CHECK_TRUE(!rejected.has_value());
    if (!rejected) CHECK_EQ(rejected.error(), UV_EINVAL);
  }

  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  auto sink = std::make_shared<RecordingSink>();
  ClientOptions options;
  options.conn = FakeOptions(server.port());
  options.pool.max_total = 2;
  options.pool.max_idle = 2;
  options.pool.validate_on_acquire = true;
  options.sink = sink;
  auto created = Client::Create(loop, options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Client> client = created.value();
  CHECK_TRUE(client->loop() == loop);
  CHECK_EQ(IdleOnLoop(loop, client.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, client.get()), 0u);
  // sink 由 Create 继承给池（池级计数也能上报）。
  CHECK_TRUE(client->options().pool.sink == sink);
  CHECK_TRUE(client->options().conn.options.empty());  // 默认不追加 statement_timeout

  Cell<bool> done{false};
  ExecOutcome out;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", false, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.result_sets, 1u);
  CHECK_EQ(out.rows, 1u);
  CHECK_EQ(out.int_value, 1);
  CHECK_EQ(server.connections(), 1);

  // 指标：池级（conn.created / connect_us / gauges）+ 查询级（total / latency / rows）。
  CHECK_EQ(sink->CounterSum("pg.conn.created"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.conn.failed"), 0.0);
  CHECK_EQ(sink->HistogramCount("pg.conn.connect_us"), 1u);
  CHECK_EQ(sink->CounterSum("pg.query.total"), 1.0);
  CHECK_EQ(sink->HistogramCount("pg.query.latency_us"), 1u);
  CHECK_EQ(sink->CounterSum("pg.query.rows"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.query.affected"), 0.0);
  CHECK_EQ(sink->CounterSum("pg.query.errors"), 0.0);
  CHECK_EQ(sink->LastGauge("pg.pool.idle"), 1.0);
  CHECK_EQ(sink->LastGauge("pg.pool.total"), 1.0);

  // 第二次 Execute 复用同一条空闲连接（validate_on_acquire 发一次 SELECT 1）。
  done = false;
  ExecOutcome second;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", false, &second, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(second.error, 0);
  CHECK_EQ(second.int_value, 1);
  CHECK_EQ(server.connections(), 1);
  CHECK_EQ(sink->CounterSum("pg.query.total"), 2.0);
  CHECK_EQ(sink->CounterSum("pg.conn.created"), 1.0);

  loop->RunInLoopSync([&]() { client->Close(); });
  CHECK_EQ(IdleOnLoop(loop, client.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, client.get()), 0u);
  CHECK_EQ(sink->CounterSum("pg.conn.closed"), 1.0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_client, server_side_timeout_option_is_appended_once) {
  LoopThread thread("uvpp.pg.client.timeoutopt");
  CHECK_EQ(thread.Start(), 0);
  auto* loop = thread.loop();

  ClientOptions options;
  options.conn = FakeOptions(1);
  options.conn.options = "-c work_mem=4MB";
  options.conn.command_timeout = 2500ms;
  options.use_server_side_timeout = true;
  auto created = Client::Create(loop, options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  CHECK_TRUE(created.value()->options().conn.options == "-c work_mem=4MB -c statement_timeout=2500");
  loop->RunInLoopSync([&]() { created.value()->Close(); });

  // 已有 statement_timeout：尊重调用方显式值，不重复追加。
  ClientOptions explicit_timeout;
  explicit_timeout.conn = FakeOptions(1);
  explicit_timeout.conn.options = "-c statement_timeout=5000";
  explicit_timeout.use_server_side_timeout = true;
  auto kept = Client::Create(loop, explicit_timeout);
  CHECK_TRUE(kept.has_value());
  if (kept) {
    CHECK_TRUE(kept.value()->options().conn.options == "-c statement_timeout=5000");
    loop->RunInLoopSync([&]() { kept.value()->Close(); });
  }

  // 默认关闭：不追加。
  ClientOptions plain;
  plain.conn = FakeOptions(1);
  plain.conn.command_timeout = 2500ms;
  auto untouched = Client::Create(loop, plain);
  CHECK_TRUE(untouched.has_value());
  if (untouched) {
    CHECK_TRUE(untouched.value()->options().conn.options.empty());
    loop->RunInLoopSync([&]() { untouched.value()->Close(); });
  }

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_client, sql_error_emits_sqlstate_class_and_keeps_connection) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    if (sql.find("SELECT missing") != std::string::npos) {
      return FakeResult::Error("42P01", "relation \"missing\" does not exist");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.client.sqlerr");
  CHECK_EQ(thread.Start(), 0);
  auto* loop = thread.loop();

  auto sink = std::make_shared<RecordingSink>();
  ClientOptions options;
  options.conn = FakeOptions(server.port());
  options.pool.max_total = 1;
  options.pool.max_idle = 1;
  options.pool.validate_on_acquire = false;
  options.sink = sink;
  auto created = Client::Create(loop, options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Client> client = created.value();

  Cell<bool> done{false};
  ExecOutcome ok;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", false, &ok, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(ok.error, 0);

  // SQL 错误：映射码 UV_ENOENT（kSchema），指标按 SQLSTATE 前两位打标签。
  done = false;
  ExecOutcome bad;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT missing", false, &bad, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(bad.error, UV_ENOENT);
  CHECK_EQ(sink->CounterSum("pg.query.total"), 2.0);
  CHECK_EQ(sink->CounterSum("pg.query.errors", "sqlstate_class=42"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.query.errors"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.query.rows"), 1.0);  // 只有成功那次计入

  // 连接仍健康并已归还：再次查询复用同一条连接。
  done = false;
  ExecOutcome again;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", false, &again, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(again.error, 0);
  CHECK_EQ(server.connections(), 1);
  CHECK_EQ(TotalOnLoop(loop, client.get()), 1u);

  loop->RunInLoopSync([&]() { client->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_client, cooldown_gauge_and_failed_acquire_metrics) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });
  server.SetStartupError("53300", "sorry, too many clients already");

  LoopThread thread("uvpp.pg.client.cooldown");
  CHECK_EQ(thread.Start(), 0);
  auto* loop = thread.loop();

  auto sink = std::make_shared<RecordingSink>();
  ClientOptions options;
  options.conn = FakeOptions(server.port());
  options.pool.max_total = 2;
  options.pool.max_idle = 2;
  options.pool.validate_on_acquire = false;
  options.sink = sink;
  auto created = Client::Create(loop, options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Client> client = created.value();

  // 首次：53300 建连失败 → conn.failed + cooldown gauge=1，查询记 errors(local)。
  Cell<bool> done{false};
  ExecOutcome first;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", false, &first, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_TRUE(first.error != 0);
  CHECK_EQ(sink->CounterSum("pg.conn.failed"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.conn.created"), 0.0);
  CHECK_EQ(sink->HistogramCount("pg.conn.connect_us"), 1u);
  CHECK_EQ(sink->LastGauge("pg.pool.cooldown"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.query.errors", "sqlstate_class=local"), 1.0);

  // 冷却期内 Acquire 直接 UV_EAGAIN（不再发起建连），查询指标照常计。
  done = false;
  ExecOutcome second;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", false, &second, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(second.error, UV_EAGAIN);
  CHECK_EQ(server.connections(), 0);
  CHECK_EQ(sink->CounterSum("pg.query.total"), 2.0);
  CHECK_EQ(sink->CounterSum("pg.query.errors"), 2.0);

  // 冷却 1 s 后恢复：成功建连 → created=1、cooldown gauge 回到 0。
  server.SetStartupError("", "");
  std::this_thread::sleep_for(1100ms);
  done = false;
  ExecOutcome third;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", false, &third, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(third.error, 0);
  CHECK_EQ(server.connections(), 1);
  CHECK_EQ(sink->CounterSum("pg.conn.created"), 1.0);
  CHECK_EQ(sink->LastGauge("pg.pool.cooldown"), 0.0);
  CHECK_EQ(sink->CounterSum("pg.query.rows"), 1.0);

  loop->RunInLoopSync([&]() { client->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_client, process_counter_deltas_are_reported) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.client.deltas");
  CHECK_EQ(thread.Start(), 0);
  auto* loop = thread.loop();

  auto sink = std::make_shared<RecordingSink>();
  ClientOptions options;
  options.conn = FakeOptions(server.port());
  options.pool.max_total = 1;
  options.pool.max_idle = 1;
  options.pool.validate_on_acquire = false;
  options.sink = sink;
  auto created = Client::Create(loop, options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Client> client = created.value();

  // 在池上跑一个事务（begin + commit）→ 下一次 Client::Execute 上报增量。
  Cell<bool> tx_done{false};
  TxOutcome tx;
  UVPP_GO(loop, CommitOneTransaction(client.get(), &tx, &tx_done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return tx_done.get(); }, 6s));
  CHECK_EQ(tx.acquire_error, 0);
  CHECK_EQ(tx.begin_error, 0);
  CHECK_EQ(tx.commit_error, 0);

  // 第一次 Execute 同时做一次越界读（OOB 计数在结果返回之后 +1，归下一次上报）。
  Cell<bool> done{false};
  ExecOutcome first;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", true, &first, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(first.error, 0);
  CHECK_EQ(first.oob_after, 1);
  CHECK_EQ(sink->CounterSum("pg.tx.begin"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.tx.commit"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.tx.rollback"), 0.0);
  CHECK_EQ(sink->CounterSum("pg.result.oob_access"), 0.0);

  // 第二次 Execute 上报上一次越界读的增量；事务计数不再重复上报。
  done = false;
  ExecOutcome second;
  UVPP_GO(loop, ExecSelectOne(client.get(), "SELECT 1", false, &second, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(second.error, 0);
  CHECK_EQ(sink->CounterSum("pg.result.oob_access"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.tx.begin"), 1.0);
  CHECK_EQ(sink->CounterSum("pg.tx.commit"), 1.0);

  loop->RunInLoopSync([&]() { client->Close(); });
  thread.Stop();
  thread.Join();
}

// ------------------------------------------------- PGTEST_DSN 门控（本地 SKIP）

struct BenchOutcome {
  int error = -999;
  long long select_ms = 0;
  long long insert_ms = 0;
  int inserts_done = 0;
};

/// 19.5 的压测门控：单连接 1000 次 `SELECT 1`；事务内 500 次参数化 `INSERT`（回滚不落盘）。
Task<void> RealBenchScenario(Client* client, BenchOutcome* out, Cell<bool>* done) {
  Query create = MakeQuery("CREATE TEMP TABLE IF NOT EXISTS uvpp_bench (i int)");
  auto created = co_await client->Execute(create);
  if (!created) {
    out->error = created.error();
    *done = true;
    co_return;
  }
  Query select_one = MakeQuery("SELECT 1");
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 1000; ++i) {
    auto result = co_await client->Execute(select_one);
    if (!result) {
      out->error = result.error();
      *done = true;
      co_return;
    }
  }
  out->select_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t0)
                       .count();

  auto acquired = co_await client->Acquire();
  if (!acquired) {
    out->error = acquired.error();
    *done = true;
    co_return;
  }
  auto began = co_await Transaction::Begin(std::move(acquired.value()),
                                           IsolationLevel::kReadCommitted);
  if (!began) {
    out->error = began.error();
    *done = true;
    co_return;
  }
  Transaction tx = std::move(began.value());
  const auto t1 = std::chrono::steady_clock::now();
  std::vector<Param> params;
  params.reserve(1);
  for (int i = 0; i < 500; ++i) {
    params.clear();
    params.push_back(Param::Int(i));
    auto made = Query::Make("INSERT INTO uvpp_bench VALUES ($1::int)", params);
    if (!made) {
      out->error = made.error();
      *done = true;
      co_return;
    }
    Query insert = std::move(made.value());
    auto result = co_await tx.Execute(insert);
    if (!result) {
      out->error = result.error();
      (void)co_await tx.Rollback();
      *done = true;
      co_return;
    }
    ++out->inserts_done;
  }
  out->insert_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t1)
                       .count();
  auto rolled = co_await tx.Rollback();
  out->error = rolled ? 0 : rolled.error();
  *done = true;
  co_return;
}

UVPP_TEST(pg_bench, real_database_single_connection_select_and_inserts) {
  const char* dsn_env = std::getenv("PGTEST_DSN");
  if (dsn_env == nullptr || dsn_env[0] == '\0') {
    std::printf(
        "[  SKIP  ] pg_bench.real_database_single_connection_select_and_inserts: PGTEST_DSN not "
        "set\n");
    return;
  }
  ConnectionOptions conn;
  std::string dsn_error;
  CHECK_TRUE(ParseDsnForTest(dsn_env, &conn, &dsn_error));
  conn.connect_timeout = 5000ms;
  conn.session_timeout = 5000ms;
  conn.command_timeout = 10000ms;

  LoopThread thread("uvpp.pg.client.bench");
  CHECK_EQ(thread.Start(), 0);
  auto* loop = thread.loop();

  ClientOptions options;
  options.conn = conn;
  options.pool.max_total = 1;
  options.pool.max_idle = 1;
  options.pool.validate_on_acquire = false;
  auto created = Client::Create(loop, options);
  CHECK_TRUE(created.has_value());
  if (!created) {
    thread.Stop();
    thread.Join();
    return;
  }
  std::shared_ptr<Client> client = created.value();

  Cell<bool> done{false};
  BenchOutcome out;
  UVPP_GO(loop, RealBenchScenario(client.get(), &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 120s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.inserts_done, 500);
  std::printf(
      "[  BENCH ] pg_bench: 1000 SELECT 1 in %lld ms; 500 parameterized INSERTs in %lld ms\n",
      out.select_ms, out.insert_ms);

  loop->RunInLoopSync([&]() { client->Close(); });
  thread.Stop();
  thread.Join();
}

}  // namespace