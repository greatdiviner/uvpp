// v5.70.0: PG 热度落库（`pcdn::heat::PgHeatRollup`）的 SQL 形状与行解码测试。
//
// 跑在假 PostgreSQL 服务端上（不连库）：
//   1. WriteBucket：一个桶的 N 行在同一个事务里（BEGIN → N 条 upsert → COMMIT），
//      ON CONFLICT (bucket_ts, kind, key) DO UPDATE 幂等覆盖 score/bytes；
//   2. WriteBucket：中途出错 → ROLLBACK 且返回错误；空 rows 不发任何 SQL；
//   3. TopAt：SELECT key, score, bytes ... ORDER BY score DESC, key ASC LIMIT $3 与行解码；
//   4. History：按 key 取时间闭区间、按 bucket_ts 升序，桶毫秒数从 epoch 列解码。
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
namespace heat = uvpp::pcdn::heat;
using heat::HeatKind;
using heat::PgHeatRollup;
using heat::RollupRecord;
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

constexpr std::uint64_t kBucket = 1'800'000'300'000ull;  // 300 s 对齐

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
  std::vector<std::string> Snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    return sqls;
  }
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

UVPP_TEST(pg_heat_rollup, write_bucket_is_one_transaction_with_upsert) {
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("INSERT INTO heat_rollup") != std::string::npos) {
      return FakeResult::Command("INSERT 0 1");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.heat.write");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgHeatRollup store(*pool);

  const std::string file_key = heat::EncodeHeatKey(heat::HeatKey::File(
      [] {
        uvpp::pcdn::resource::Digest d{};
        for (std::size_t i = 0; i < d.size(); ++i) d[i] = static_cast<std::uint8_t>(i + 3);
        return d;
      }()));
  const std::string piece_key = "p:00000000000000ab:5";
  std::vector<RollupRecord> rows(2);
  rows[0] = {kBucket, HeatKind::kFile, file_key, 50000, 4096};
  rows[1] = {kBucket, HeatKind::kPiece, piece_key, 2500, 64};

  Result<void> written = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.WriteBucket(kBucket, rows), &written));
  CHECK_TRUE(static_cast<bool>(written));

  const auto sqls = log.Snapshot();
  std::size_t begin = 0, commit = 0, rollback = 0, inserts = 0;
  std::size_t first_insert = sqls.size(), last_insert = 0, begin_index = sqls.size(),
              commit_index = 0;
  for (std::size_t i = 0; i < sqls.size(); ++i) {
    const auto& sql = sqls[i];
    if (sql.rfind("BEGIN", 0) == 0) {
      ++begin;
      if (begin_index == sqls.size()) begin_index = i;
    }
    if (sql.rfind("COMMIT", 0) == 0) {
      ++commit;
      commit_index = i;
    }
    if (sql.rfind("ROLLBACK", 0) == 0) ++rollback;
    if (sql.find("INSERT INTO heat_rollup") != std::string::npos) {
      ++inserts;
      first_insert = std::min(first_insert, i);
      last_insert = std::max(last_insert, i);
    }
  }
  CHECK_EQ(begin, 1u);
  CHECK_EQ(commit, 1u);
  CHECK_EQ(rollback, 0u);
  CHECK_EQ(inserts, 2u);
  CHECK_TRUE(first_insert > begin_index);
  CHECK_TRUE(last_insert < commit_index);

  // SQL 形状：5 个参数占位、时间戳由毫秒换算、kind 用 smallint、冲突覆盖 score/bytes。
  CHECK_TRUE(log.Found(
      "INSERT INTO heat_rollup (bucket_ts, kind, key, score, bytes) VALUES "
      "(to_timestamp($1::bigint / 1000.0), $2::smallint, $3::text, $4::bigint, $5::bigint)"));
  CHECK_TRUE(log.Found(
      "ON CONFLICT (bucket_ts, kind, key) DO UPDATE SET score = EXCLUDED.score, "
      "bytes = EXCLUDED.bytes, updated_at = now()"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_heat_rollup, write_bucket_error_rolls_back_and_empty_sends_nothing) {
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("INSERT INTO heat_rollup") != std::string::npos) {
      return FakeResult::Error("23505", "duplicate key value violates unique constraint");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.heat.error");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgHeatRollup store(*pool);

  std::vector<RollupRecord> rows(1);
  rows[0] = {kBucket, HeatKind::kFile, "f:" + std::string(64, 'a'), 1000, 10};
  Result<void> written = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.WriteBucket(kBucket, rows), &written));
  CHECK_TRUE(!written);  // 被回滚并返回错误
  CHECK_TRUE(log.Found("BEGIN"));
  CHECK_TRUE(log.Found("ROLLBACK"));
  CHECK_EQ(log.Count("COMMIT"), 0u);

  // 空 rows：直接成功，不发任何 SQL。
  log.sqls.clear();
  std::vector<RollupRecord> none;
  CHECK_TRUE(RunOnLoop(thread.loop(), store.WriteBucket(kBucket, none), &written));
  CHECK_TRUE(static_cast<bool>(written));
  CHECK_EQ(log.Count("heat_rollup"), 0u);
  CHECK_EQ(log.Count("BEGIN"), 0u);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_heat_rollup, top_at_and_history_decode_rows) {
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("EXTRACT(EPOCH FROM bucket_ts)") != std::string::npos) {
      // History：bucket_ms(int8), score(int8), bytes(int8)
      return FakeResult::Rows({{"bucket_ms", 20}, {"score", 20}, {"bytes", 20}},
                              {{std::string("1800000000000"), std::string("500"), std::string("50")},
                               {std::string("1800000300000"), std::string("250"),
                                std::string("25")}});
    }
    if (sql.find("FROM heat_rollup") != std::string::npos) {
      // TopAt：key(text), score(int8), bytes(int8)，按 score DESC、key ASC
      return FakeResult::Rows({{"key", 25}, {"score", 20}, {"bytes", 20}},
                              {{std::string("f:bbbb"), std::string("900"), std::string("90")},
                               {std::string("p:00000000000000ab:5"), std::string("100"),
                                std::string("10")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.heat.read");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgHeatRollup store(*pool);

  // TopAt
  {
    Result<std::vector<RollupRecord>> rows = Error(UV_EIO);
    CHECK_TRUE(RunOnLoop(thread.loop(), store.TopAt(kBucket, HeatKind::kFile, 10), &rows));
    CHECK_TRUE(static_cast<bool>(rows));
    CHECK_EQ(rows.value().size(), 2u);
    if (rows.value().size() == 2) {
      CHECK_EQ(rows.value()[0].bucket_ts_ms, kBucket);  // 由参数回填
      CHECK_TRUE(rows.value()[0].kind == HeatKind::kFile);
      CHECK_EQ(rows.value()[0].key_text, std::string("f:bbbb"));
      CHECK_EQ(rows.value()[0].score, 900ull);
      CHECK_EQ(rows.value()[0].bytes, 90ull);
      CHECK_EQ(rows.value()[1].key_text, std::string("p:00000000000000ab:5"));
      CHECK_EQ(rows.value()[1].score, 100ull);
      CHECK_EQ(rows.value()[1].bytes, 10ull);
    }
    CHECK_TRUE(log.Found(
        "SELECT key, score, bytes FROM heat_rollup WHERE bucket_ts = "
        "to_timestamp($1::bigint / 1000.0) AND kind = $2::smallint"));
    CHECK_TRUE(log.Found("ORDER BY score DESC, key ASC LIMIT $3::integer"));
  }

  // History
  {
    Result<std::vector<RollupRecord>> rows = Error(UV_EIO);
    CHECK_TRUE(RunOnLoop(thread.loop(), store.History(HeatKind::kPiece, "p:00000000000000ab:5",
                                                      1'800'000'000'000ull,
                                                      1'800'000'600'000ull),
                         &rows));
    CHECK_TRUE(static_cast<bool>(rows));
    CHECK_EQ(rows.value().size(), 2u);
    if (rows.value().size() == 2) {
      CHECK_EQ(rows.value()[0].bucket_ts_ms, 1'800'000'000'000ull);
      CHECK_EQ(rows.value()[0].score, 500ull);
      CHECK_EQ(rows.value()[0].bytes, 50ull);
      CHECK_TRUE(rows.value()[0].kind == HeatKind::kPiece);
      CHECK_EQ(rows.value()[0].key_text, std::string("p:00000000000000ab:5"));
      CHECK_EQ(rows.value()[1].bucket_ts_ms, 1'800'000'300'000ull);
      CHECK_EQ(rows.value()[1].score, 250ull);
      CHECK_EQ(rows.value()[1].bytes, 25ull);
    }
    CHECK_TRUE(log.Found("SELECT (EXTRACT(EPOCH FROM bucket_ts) * 1000)::bigint, score, bytes "
                         "FROM heat_rollup"));
    CHECK_TRUE(log.Found(
        "WHERE kind = $1::smallint AND key = $2::text AND bucket_ts >= "
        "to_timestamp($3::bigint / 1000.0) AND bucket_ts <= to_timestamp($4::bigint / 1000.0)"));
    CHECK_TRUE(log.Found("ORDER BY bucket_ts"));
  }

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_heat_rollup, top_at_and_history_empty_result) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("FROM heat_rollup") != std::string::npos) {
      return FakeResult::Rows({{"key", 25}, {"score", 20}, {"bytes", 20}}, {});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.heat.empty");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgHeatRollup store(*pool);

  Result<std::vector<RollupRecord>> top = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.TopAt(kBucket, HeatKind::kPiece, 5), &top));
  CHECK_TRUE(static_cast<bool>(top));
  CHECK_EQ(top.value().size(), 0u);

  Result<std::vector<RollupRecord>> hist = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.History(HeatKind::kFile, "f:x", kBucket, kBucket),
                       &hist));
  CHECK_TRUE(static_cast<bool>(hist));
  CHECK_EQ(hist.value().size(), 0u);

  thread.Stop();
  thread.Join();
}

}  // namespace

#endif  // UVPP_HAS_POSTGRES