// v5.75.0: PG 部署任务存储（`pcdn::deploy::PgTaskStore`，S5）的 SQL 形状与行解码测试。
//
// 跑在假 PostgreSQL 服务端上（不连库）：
//   1. spec jsonb 固定形状编解码（`{"source_nodes":[...]}`，转义/坏输入）；
//   2. Insert：ON CONFLICT (task_id) DO NOTHING，affected_rows>0 → true、0 → false（幂等）；
//   3. 事务与回滚：每条 SQL 一个事务（BEGIN → SQL → COMMIT），失败 ROLLBACK；
//   4. Get / ListActive：12 列解码、零行 → nullopt / 空表、SQL 带 `WHERE state IN (1, 2)` 与 LIMIT；
//   5. Save / AppendEvent / DeadLetter：SQL 形状与 affected_rows=0 → UV_ENOENT。
//
// SPDX-License-Identifier: MIT

#include "../store/fake_pg_server.h"
#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

namespace {

using namespace std::chrono_literals;
namespace deploy = uvpp::pcdn::deploy;
using deploy::DispatchState;
using deploy::PgTaskStore;
using deploy::TaskRecord;
using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::store::postgres::ConnectionOptions;
using uvpp::store::postgres::Pool;
using uvpp::store::postgres::PoolOptions;
using uvpp_test::Cell;
using FakeResult = FakePgServer::Result;
using FakeColumn = FakePgServer::Column;

constexpr std::uint64_t kNow = 1'800'000'000'000ull;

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

struct SqlLog {
  std::mutex mutex;
  std::vector<std::string> sqls;

  void Add(const std::string& sql) {
    std::lock_guard<std::mutex> lock(mutex);
    sqls.push_back(sql);
  }
  std::size_t Count(std::string_view needle) {
    std::lock_guard<std::mutex> lock(mutex);
    std::size_t n = 0;
    for (const auto& sql : sqls) {
      if (sql.find(needle) != std::string::npos) ++n;
    }
    return n;
  }
  bool Found(std::string_view needle) { return Count(needle) > 0; }
};

std::shared_ptr<Pool> MakePool(Loop* loop, std::uint16_t port) {
  PoolOptions options;
  options.max_total = 1;
  options.max_idle = 1;
  options.validate_on_acquire = false;
  options.acquire_timeout = 3000ms;
  auto created = Pool::Create(loop, FakeOptions(port), options);
  if (!created) return nullptr;
  return created.value();
}

template <class T>
bool RunOnLoop(Loop* loop, Task<Result<T>> task, Result<T>* out) {
  struct Slot {
    std::optional<Result<T>> value;
  };
  auto slot = std::make_shared<Slot>();
  auto done = std::make_shared<Cell<bool>>(false);
  UVPP_GO(loop, [](std::shared_ptr<Slot> s, Task<Result<T>> body,
                    std::shared_ptr<Cell<bool>> flag) -> Task<void> {
    s->value.emplace(co_await std::move(body));
    *flag = true;
    co_return;
  }(slot, std::move(task), done));
  if (!uvpp_test::WaitFor([&]() { return done->get(); }, 6000ms)) return false;
  *out = std::move(*slot->value);
  return true;
}

TaskRecord SampleRecord() {
  TaskRecord record;
  record.task_id = "0123456789abcdef";
  record.group = 77;
  record.target_node = "node-a";
  record.source_nodes = {"node-b", "node-c"};
  record.priority = 12;
  record.deadline_unix_ms = kNow + 600'000;
  record.state = DispatchState::kDispatched;
  record.attempts = 1;
  record.lease_misses = 2;
  record.detail = "push";
  record.created_unix_ms = kNow;
  record.updated_unix_ms = kNow + 1000;
  return record;
}

FakeResult TaskRowResult() {
  // 列顺序与 kSelectTaskSql / kListActiveSql 一致（12 列）。
  return FakeResult::Rows(
      {{"task_id", 25},
       {"target_node", 25},
       {"group_hash", 20},
       {"spec", 25},
       {"state", 21},
       {"priority", 23},
       {"deadline_ms", 20},
       {"attempts", 23},
       {"lease_misses", 23},
       {"detail", 25},
       {"created_ms", 20},
       {"updated_ms", 20}},
      {{std::string("0123456789abcdef"), std::string("node-a"), std::string("77"),
        std::string(R"({"source_nodes":["node-b","node\"c"]})"), std::string("1"),
        std::string("12"), std::to_string(kNow + 600'000), std::string("1"),
        std::string("2"), std::string("push"), std::to_string(kNow),
        std::to_string(kNow + 1000)}});
}

}  // namespace

UVPP_TEST(pg_task_store, spec_json_codec) {
  CHECK_EQ(deploy::EncodeTaskSpec({}), std::string(R"({"source_nodes":[]})"));
  CHECK_EQ(deploy::EncodeTaskSpec({"a", "b"}), std::string(R"({"source_nodes":["a","b"]})"));
  CHECK_EQ(deploy::EncodeTaskSpec({"a\"b", "c\\d"}),
           std::string(R"({"source_nodes":["a\"b","c\\d"]})"));

  std::vector<std::string> out;
  CHECK_TRUE(deploy::DecodeTaskSpec(R"({"source_nodes":[]})", &out));
  CHECK_EQ(out.size(), 0u);
  CHECK_TRUE(deploy::DecodeTaskSpec(R"({"source_nodes":["a","b"]})", &out));
  CHECK_EQ(out.size(), 2u);
  if (out.size() == 2) {
    CHECK_EQ(out[0], "a");
    CHECK_EQ(out[1], "b");
  }
  // 空格容忍 + 转义还原
  CHECK_TRUE(deploy::DecodeTaskSpec(R"({ "source_nodes" : [ "x" , "y\"z" ] })", &out));
  CHECK_EQ(out.size(), 2u);
  if (out.size() == 2) CHECK_EQ(out[1], "y\"z");
  // 坏输入一律拒绝
  CHECK_TRUE(!deploy::DecodeTaskSpec("", &out));
  CHECK_TRUE(!deploy::DecodeTaskSpec("{}", &out));
  CHECK_TRUE(!deploy::DecodeTaskSpec(R"({"source_nodes":["a"})", &out));
  CHECK_TRUE(!deploy::DecodeTaskSpec(R"({"source_nodes":["a"])", &out));
  CHECK_TRUE(!deploy::DecodeTaskSpec(R"({"other":[]})", &out));
  CHECK_TRUE(!deploy::DecodeTaskSpec(R"({"source_nodes":[1]})", &out));
  CHECK_TRUE(!deploy::DecodeTaskSpec(R"({"source_nodes":["a",]})", &out));
  CHECK_TRUE(!deploy::DecodeTaskSpec(R"({"source_nodes":["a"]}x)", &out));
  // 编码 → 解码 往返
  const std::vector<std::string> nodes = {"n1", "n\\2", "n\"3"};
  CHECK_TRUE(deploy::DecodeTaskSpec(deploy::EncodeTaskSpec(nodes), &out));
  CHECK_EQ(out.size(), nodes.size());
  if (out.size() == nodes.size()) {
    for (std::size_t i = 0; i < nodes.size(); ++i) CHECK_EQ(out[i], nodes[i]);
  }
}

UVPP_TEST(pg_task_store, insert_is_one_transaction_with_on_conflict_do_nothing) {
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("INSERT INTO task ") != std::string::npos) {
      return FakeResult::Command("INSERT 0 1");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });
  LoopThread thread("uvpp.pg.task.insert");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgTaskStore store(*pool);
  const TaskRecord record = SampleRecord();
  Result<bool> inserted = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.Insert(record), &inserted));
  CHECK_TRUE(static_cast<bool>(inserted));
  CHECK_TRUE(inserted.value());

  CHECK_TRUE(log.Found("INSERT INTO task (task_id, target_node, group_hash, spec, state,"
                       " priority, deadline, attempts, lease_misses, detail, created_at,"
                       " updated_at)"));
  CHECK_TRUE(log.Found("ON CONFLICT (task_id) DO NOTHING"));
  CHECK_TRUE(log.Found("to_timestamp($7::bigint / 1000.0)"));   // deadline
  CHECK_TRUE(log.Found("to_timestamp($11::bigint / 1000.0)"));  // created_at
  CHECK_TRUE(log.Found("to_timestamp($12::bigint / 1000.0)"));  // updated_at
  CHECK_EQ(log.Count("BEGIN"), 1u);
  CHECK_EQ(log.Count("COMMIT"), 1u);
  CHECK_EQ(log.Count("ROLLBACK"), 0u);
  thread.Stop();
  thread.Join();

  // 已存在：affacted_rows = 0 → Insert 返回 false（幂等，不覆盖）。
  SqlLog log2;
  FakePgServer server2;
  server2.SetHandler([&log2](const std::string& sql) -> FakeResult {
    log2.Add(sql);
    if (sql.find("INSERT INTO task") != std::string::npos) {
      return FakeResult::Command("INSERT 0 0");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });
  LoopThread thread2("uvpp.pg.task.insert.dup");
  CHECK_EQ(thread2.Start(), 0);
  auto pool2 = MakePool(thread2.loop(), server2.port());
  CHECK_TRUE(pool2 != nullptr);
  if (pool2) {
    PgTaskStore store2(*pool2);
    CHECK_TRUE(RunOnLoop(thread2.loop(), store2.Insert(record), &inserted));
    CHECK_TRUE(static_cast<bool>(inserted));
    CHECK_TRUE(!inserted.value());
  }
  thread2.Stop();
  thread2.Join();
}

UVPP_TEST(pg_task_store, get_and_list_active_decode_rows) {
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("FROM task WHERE task_id = $1::text") != std::string::npos) {
      return TaskRowResult();
    }
    if (sql.find("FROM task WHERE state IN (1, 2)") != std::string::npos) {
      return TaskRowResult();
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });
  LoopThread thread("uvpp.pg.task.get");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgTaskStore store(*pool);

  Result<std::optional<TaskRecord>> got = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.Get("0123456789abcdef"), &got));
  CHECK_TRUE(static_cast<bool>(got));
  CHECK_TRUE(got.value().has_value());
  if (got.value().has_value()) {
    const TaskRecord& r = *got.value();
    CHECK_EQ(r.task_id, std::string("0123456789abcdef"));
    CHECK_EQ(r.target_node, std::string("node-a"));
    CHECK_EQ(r.group, 77u);
    CHECK_EQ(r.source_nodes.size(), 2u);
    if (r.source_nodes.size() == 2) CHECK_EQ(r.source_nodes[1], std::string("node\"c"));
    CHECK_EQ(r.state, DispatchState::kDispatched);
    CHECK_EQ(r.priority, 12);
    CHECK_EQ(r.deadline_unix_ms, kNow + 600'000);
    CHECK_EQ(r.attempts, 1u);
    CHECK_EQ(r.lease_misses, 2u);
    CHECK_EQ(r.detail, std::string("push"));
    CHECK_EQ(r.created_unix_ms, kNow);
    CHECK_EQ(r.updated_unix_ms, kNow + 1000);
  }
  CHECK_TRUE(log.Found("to_timestamp($2::bigint / 1000.0)") == false);
  CHECK_TRUE(log.Found("EXTRACT(EPOCH FROM deadline)"));
  CHECK_TRUE(log.Found("EXTRACT(EPOCH FROM created_at)"));
  CHECK_TRUE(log.Found("EXTRACT(EPOCH FROM updated_at)"));

  Result<std::vector<TaskRecord>> active = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.ListActive(256), &active));
  CHECK_TRUE(static_cast<bool>(active));
  CHECK_EQ(active.value().size(), 1u);
  if (!active.value().empty()) CHECK_EQ(active.value()[0].task_id, std::string("0123456789abcdef"));
  CHECK_TRUE(log.Found("WHERE state IN (1, 2) ORDER BY priority DESC, created_at ASC,"
                       " task_id ASC LIMIT $1::integer"));
  thread.Stop();
  thread.Join();

  // 零行：Get → nullopt，ListActive → 空表。
  FakePgServer empty_server;
  empty_server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("FROM task") != std::string::npos) {
      return FakeResult::Rows(
          {{"task_id", 25}, {"target_node", 25}, {"group_hash", 20}, {"spec", 25},
           {"state", 21}, {"priority", 23}, {"deadline_ms", 20}, {"attempts", 23},
           {"lease_misses", 23}, {"detail", 25}, {"created_ms", 20}, {"updated_ms", 20}},
          {});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });
  LoopThread thread2("uvpp.pg.task.empty");
  CHECK_EQ(thread2.Start(), 0);
  auto pool2 = MakePool(thread2.loop(), empty_server.port());
  CHECK_TRUE(pool2 != nullptr);
  if (pool2) {
    PgTaskStore store2(*pool2);
    CHECK_TRUE(RunOnLoop(thread2.loop(), store2.Get("missing"), &got));
    CHECK_TRUE(static_cast<bool>(got));
    CHECK_TRUE(!got.value().has_value());
    Result<std::vector<TaskRecord>> active2 = Error(UV_EIO);
    CHECK_TRUE(RunOnLoop(thread2.loop(), store2.ListActive(0), &active2));
    CHECK_TRUE(static_cast<bool>(active2));
    CHECK_EQ(active2.value().size(), 0u);
  }
  thread2.Stop();
  thread2.Join();
}

UVPP_TEST(pg_task_store, save_event_deadletter_and_rollback_on_error) {
  SqlLog log;
  FakePgServer server;
  bool fail_update = false;
  server.SetHandler([&log, &fail_update](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("UPDATE task SET") != std::string::npos) {
      if (fail_update) return FakeResult::Error("23505", "duplicate key");
      return FakeResult::Command("UPDATE 1");
    }
    if (sql.find("INSERT INTO task_event") != std::string::npos) {
      return FakeResult::Command("INSERT 0 1");
    }
    if (sql.find("INSERT INTO task_dead_letter") != std::string::npos) {
      return FakeResult::Command("INSERT 0 1");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });
  LoopThread thread("uvpp.pg.task.save");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgTaskStore store(*pool);
  TaskRecord record = SampleRecord();
  record.state = DispatchState::kRunning;
  record.detail = "ack";
  record.updated_unix_ms = kNow + 2000;

  Result<void> ok = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.Save(record), &ok));
  CHECK_TRUE(static_cast<bool>(ok));
  CHECK_TRUE(log.Found("UPDATE task SET state = $2::smallint, attempts = $3::integer,"
                       " lease_misses = $4::integer, detail = $5::text, updated_at ="
                       " to_timestamp($6::bigint / 1000.0) WHERE task_id = $1::text"));

  CHECK_TRUE(RunOnLoop(thread.loop(), store.AppendEvent(record.task_id, "ack", "{}", kNow), &ok));
  CHECK_TRUE(static_cast<bool>(ok));
  CHECK_TRUE(log.Found("INSERT INTO task_event (task_id, ts, kind, detail) VALUES ($1::text,"
                       " to_timestamp($2::bigint / 1000.0), $3::text, $4::jsonb)"));
  CHECK_TRUE(log.Found("ON CONFLICT (task_id, ts, kind) DO NOTHING"));

  CHECK_TRUE(RunOnLoop(thread.loop(), store.DeadLetter(record.task_id, "lease_miss_exhausted",
                                                       kNow), &ok));
  CHECK_TRUE(static_cast<bool>(ok));
  CHECK_TRUE(log.Found("INSERT INTO task_dead_letter (task_id, reason, moved_at) VALUES"
                       " ($1::text, $2::text, to_timestamp($3::bigint / 1000.0))"));
  CHECK_TRUE(log.Found("ON CONFLICT (task_id) DO UPDATE SET reason = EXCLUDED.reason,"
                       " moved_at = EXCLUDED.moved_at"));
  // 每条语句一个事务，全部提交、无回滚。
  CHECK_EQ(log.Count("BEGIN"), 3u);
  CHECK_EQ(log.Count("COMMIT"), 3u);
  CHECK_EQ(log.Count("ROLLBACK"), 0u);

  // SQL 失败 → ROLLBACK 并返回错误（不再有 COMMIT）。
  fail_update = true;
  const std::size_t commits_before = log.Count("COMMIT");
  Result<void> failed = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.Save(record), &failed));
  CHECK_TRUE(!failed);
  CHECK_EQ(log.Count("ROLLBACK"), 1u);
  CHECK_EQ(log.Count("COMMIT"), commits_before);
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_POSTGRES