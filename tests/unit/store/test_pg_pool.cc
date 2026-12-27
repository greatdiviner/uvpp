// Tests for store::postgres Pool / Lease（PG5）：复用、FIFO 等待、等待超时/取消、Close、
// validate_on_acquire 校验重取一次、53300 冷却、idle_timeout 惰性淘汰、max_idle=0、
// 池上事务与 `RetryTransaction`（40001 重试 / 不可重试不重试）。
//
// 不连库：全部跑在 `tests/unit/store/fake_pg_server.h` 的假 PostgreSQL 后端上。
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

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::CancelToken;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::store::postgres::ConnectionOptions;
using uvpp::store::postgres::IsolationLevel;
using uvpp::store::postgres::Lease;
using uvpp::store::postgres::Pool;
using uvpp::store::postgres::PoolOptions;
using uvpp::store::postgres::Query;
using uvpp::store::postgres::RetryTransaction;
using uvpp::store::postgres::Transaction;
using uvpp::store::postgres::TxRetryCount;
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

FakeResult StandardCommandsThen(const std::string& sql, const FakeResult& fallback) {
  if (sql.rfind("SET", 0) == 0) return FakeResult::Command("SET");
  if (sql.rfind("BEGIN", 0) == 0) return FakeResult::Command("BEGIN");
  if (sql.rfind("COMMIT", 0) == 0) return FakeResult::Command("COMMIT");
  if (sql.rfind("ROLLBACK", 0) == 0) return FakeResult::Command("ROLLBACK");
  return fallback;
}

FakeResult SelectOneRow() { return FakeResult::Rows({{"?column?", 23}}, {{std::string("1")}}); }

/// 池的 `idle()` / `total()` 只能在 pool 的 loop 线程读（与池内修改同一线程，无数据竞争）。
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

// ------------------------------------------------------------------ 协程场景

struct LeaseSlot {
  std::optional<Lease> lease;
  int error = -999;
};

Task<void> AcquireSlot(std::shared_ptr<Pool> pool, LeaseSlot* slot, Cell<bool>* done) {
  auto acquired = co_await pool->Acquire();
  if (acquired) {
    slot->error = 0;
    slot->lease.emplace(std::move(acquired.value()));
  } else {
    slot->error = acquired.error();
  }
  *done = true;
  co_return;
}

Task<void> ReleaseSlot(LeaseSlot* slot, int* error, Cell<bool>* done) {
  if (!slot->lease.has_value()) {
    *error = UV_EINVAL;
    *done = true;
    co_return;
  }
  auto released = co_await slot->lease->Release();
  *error = released ? 0 : released.error();
  slot->lease.reset();
  *done = true;
  co_return;
}

struct AcquireOutcome {
  int error = -999;
  long long elapsed_ms = 0;
};

Task<void> AcquireTimed(std::shared_ptr<Pool> pool, CancelToken token, AcquireOutcome* out,
                        Cell<bool>* done) {
  const auto started = std::chrono::steady_clock::now();
  auto acquired = co_await pool->Acquire(token);
  out->elapsed_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                           started)
          .count());
  if (acquired) {
    out->error = 0;
    (void)co_await acquired.value().Release();
  } else {
    out->error = acquired.error();
  }
  *done = true;
  co_return;
}

/// FIFO 用例的持有者：拿到租约后记下自己是第几个拿到的，等测试放行再归还。
struct Holder {
  std::atomic<bool> got{false};
  std::atomic<bool> release{false};
  std::atomic<bool> done{false};
  std::atomic<int> error{-999};
  std::atomic<int> order{0};
};

Task<void> HoldLeaseUntilReleased(std::shared_ptr<Pool> pool, std::shared_ptr<Holder> holder,
                                  std::shared_ptr<std::atomic<int>> counter) {
  auto acquired = co_await pool->Acquire();
  if (!acquired) {
    holder->error = acquired.error();
    holder->done = true;
    co_return;
  }
  Lease lease = std::move(acquired.value());
  holder->order = counter->fetch_add(1) + 1;
  holder->got = true;
  while (!holder->release.load(std::memory_order_acquire)) co_await uvpp::SleepFor(5ms);
  auto released = co_await lease.Release();
  holder->error = released ? 0 : released.error();
  holder->done = true;
  co_return;
}

struct TxPoolOutcome {
  int acquire_error = -999;
  int begin_error = -999;
  int insert_error = -999;
  int rollback_error = -999;
};

/// 池上跑一个事务：Acquire → Begin → INSERT → 显式 Rollback。
Task<void> PoolTxRollbackScenario(std::shared_ptr<Pool> pool, TxPoolOutcome* out,
                                  Cell<bool>* done) {
  auto acquired = co_await pool->Acquire();
  if (!acquired) {
    out->acquire_error = acquired.error();
    *done = true;
    co_return;
  }
  out->acquire_error = 0;
  auto began =
      co_await Transaction::Begin(std::move(acquired.value()), IsolationLevel::kReadCommitted);
  if (!began) {
    out->begin_error = began.error();
    *done = true;
    co_return;
  }
  out->begin_error = 0;
  Transaction tx = std::move(began.value());
  auto inserted = co_await tx.Execute(MakeQuery("INSERT INTO t VALUES (1)"));
  out->insert_error = inserted ? 0 : inserted.error();
  auto rolled = co_await tx.Rollback();
  out->rollback_error = rolled ? 0 : rolled.error();
  *done = true;
  co_return;
}

/// 池上事务：不显式提交 / 回滚，靠 `~Transaction` → `~Lease` 的异步归还路径补 `ROLLBACK`
/// 并把连接还回池。
Task<void> PoolTxDtorScenario(std::shared_ptr<Pool> pool, TxPoolOutcome* out, Cell<bool>* done) {
  auto acquired = co_await pool->Acquire();
  if (!acquired) {
    out->acquire_error = acquired.error();
    *done = true;
    co_return;
  }
  out->acquire_error = 0;
  auto began =
      co_await Transaction::Begin(std::move(acquired.value()), IsolationLevel::kRepeatableRead);
  if (!began) {
    out->begin_error = began.error();
    *done = true;
    co_return;
  }
  out->begin_error = 0;
  {
    Transaction tx = std::move(began.value());
    auto inserted = co_await tx.Execute(MakeQuery("INSERT INTO t VALUES (2)"));
    out->insert_error = inserted ? 0 : inserted.error();
  }
  *done = true;
  co_return;
}

/// `RetryTransaction` 的事务体：插一行，失败原样上报错误码。
Task<uvpp::Result<void>> RetryInsertBody(Transaction& tx) {
  auto inserted = co_await tx.Execute(MakeQuery("INSERT INTO t VALUES (1)"));
  if (!inserted) co_return uvpp::Error(inserted.error());
  co_return uvpp::Result<void>();
}

Task<uvpp::Result<void>> NonRetryableBody(Transaction&) { co_return uvpp::Error(UV_EINVAL); }

Task<void> RunRetryScenario(std::shared_ptr<Pool> pool,
                            Task<uvpp::Result<void>> (*body)(Transaction&), int max_attempts,
                            int* error, Cell<bool>* done) {
  auto result =
      co_await RetryTransaction(*pool, IsolationLevel::kSerializable, max_attempts, body);
  *error = result ? 0 : result.error();
  *done = true;
  co_return;
}

// ---------------------------------------------------------------- 用例

UVPP_TEST(pg_pool, create_validates_options) {
  auto no_loop = Pool::Create(nullptr, FakeOptions(1), PoolOptions{});
  CHECK_TRUE(!no_loop.has_value());
  if (!no_loop) CHECK_EQ(no_loop.error(), UV_EINVAL);

  LoopThread thread("uvpp.pg.pool.create");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_total = 0;
  auto zero_total = Pool::Create(loop, FakeOptions(1), options);
  CHECK_TRUE(!zero_total.has_value());
  if (!zero_total) CHECK_EQ(zero_total.error(), UV_EINVAL);

  options = PoolOptions{};
  options.max_idle = options.max_total + 1;
  auto too_idle = Pool::Create(loop, FakeOptions(1), options);
  CHECK_TRUE(!too_idle.has_value());
  if (!too_idle) CHECK_EQ(too_idle.error(), UV_EINVAL);

  options = PoolOptions{};
  options.acquire_timeout = -1ms;
  auto bad_acquire = Pool::Create(loop, FakeOptions(1), options);
  CHECK_TRUE(!bad_acquire.has_value());
  if (!bad_acquire) CHECK_EQ(bad_acquire.error(), UV_EINVAL);

  options = PoolOptions{};
  options.idle_timeout = -1ms;
  auto bad_idle = Pool::Create(loop, FakeOptions(1), options);
  CHECK_TRUE(!bad_idle.has_value());
  if (!bad_idle) CHECK_EQ(bad_idle.error(), UV_EINVAL);

  auto ok = Pool::Create(loop, FakeOptions(1), PoolOptions{});
  CHECK_TRUE(ok.has_value());
  if (ok) {
    CHECK_EQ(IdleOnLoop(loop, ok.value().get()), 0u);
    CHECK_EQ(TotalOnLoop(loop, ok.value().get()), 0u);
    loop->RunInLoopSync([&]() { ok.value()->Close(); });
  }

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, acquire_creates_then_reuses_idle) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.reuse");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_idle = 2;
  options.max_total = 2;
  options.validate_on_acquire = true;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  // 首次 Acquire：新建连接（不跑校验），total 1 / idle 0。
  Cell<bool> done{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(slot.error, 0);
  CHECK_TRUE(slot.lease.has_value());
  CHECK_TRUE(slot.lease->valid());
  CHECK_TRUE(slot.lease->conn().healthy());
  CHECK_EQ(server.connections(), 1);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);

  // 显式 Release：连接回到空闲队列。
  Cell<bool> released{false};
  int release_error = -999;
  UVPP_GO(loop, ReleaseSlot(&slot, &release_error, &released));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
  CHECK_EQ(release_error, 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  // 再 Acquire：复用的同一条连接（不再建连），validate_on_acquire 发了一次 SELECT 1。
  Cell<bool> reacquired{false};
  LeaseSlot slot2;
  UVPP_GO(loop, AcquireSlot(pool, &slot2, &reacquired));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reacquired.get(); }, 6s));
  CHECK_EQ(slot2.error, 0);
  CHECK_EQ(server.connections(), 1);
  CHECK_EQ(server.CountQueries("SELECT 1"), 1);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  // 析构路径归还（不显式 Release）：~Lease 的游离协程把连接还回空闲队列。
  loop->RunInLoopSync([&]() { slot2.lease.reset(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return IdleOnLoop(loop, pool.get()) == 1; }, 3s));
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  loop->RunInLoopSync([&]() { pool->Close(); });
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 0u);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, max_total_parks_waiters_in_fifo_order) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.fifo");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_total = 1;
  options.max_idle = 1;
  options.validate_on_acquire = false;
  options.acquire_timeout = 3000ms;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  Cell<bool> held{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &held));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held.get(); }, 6s));
  CHECK_EQ(slot.error, 0);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  auto counter = std::make_shared<std::atomic<int>>(0);
  auto first = std::make_shared<Holder>();
  auto second = std::make_shared<Holder>();
  UVPP_GO(loop, HoldLeaseUntilReleased(pool, first, counter));
  loop->RunInLoopSync([&]() {});  // 屏障：first 已经跑到 Event 等待上
  UVPP_GO(loop, HoldLeaseUntilReleased(pool, second, counter));
  loop->RunInLoopSync([&]() {});  // 屏障：second 也已在等
  CHECK_TRUE(!first->got.load());
  CHECK_TRUE(!second->got.load());

  // 归还唯一一条连接 → 队首 first 拿到，second 继续等（FIFO）。
  Cell<bool> released{false};
  int release_error = -999;
  UVPP_GO(loop, ReleaseSlot(&slot, &release_error, &released));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
  CHECK_EQ(release_error, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first->got.load(); }, 3s));
  CHECK_EQ(first->order.load(), 1);
  CHECK_TRUE(!second->got.load());
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);

  // first 归还 → second 拿到。
  first->release.store(true);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first->done.load(); }, 3s));
  CHECK_EQ(first->error.load(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second->got.load(); }, 3s));
  CHECK_EQ(second->order.load(), 2);

  second->release.store(true);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second->done.load(); }, 3s));
  CHECK_EQ(second->error.load(), 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(server.connections(), 1);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, acquire_timeout_returns_etimedout) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.timeout");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_total = 1;
  options.max_idle = 1;
  options.validate_on_acquire = false;
  options.acquire_timeout = 120ms;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  Cell<bool> held{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &held));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held.get(); }, 6s));
  CHECK_EQ(slot.error, 0);

  Cell<bool> timed_out{false};
  AcquireOutcome out;
  UVPP_GO(loop, AcquireTimed(pool, CancelToken{}, &out, &timed_out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return timed_out.get(); }, 6s));
  CHECK_EQ(out.error, UV_ETIMEDOUT);
  CHECK_TRUE(out.elapsed_ms >= 100);
  CHECK_TRUE(out.elapsed_ms < 2500);
  // 等待者已从队列摘掉：池里还是只有那一条借出的连接。
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);

  // 归还后连接进空闲队列（没有残留的被唤醒者抢走）。
  Cell<bool> released{false};
  int release_error = -999;
  UVPP_GO(loop, ReleaseSlot(&slot, &release_error, &released));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
  CHECK_EQ(release_error, 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(server.connections(), 1);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, acquire_token_cancel_returns_ecanceled) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.cancel");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_total = 1;
  options.max_idle = 1;
  options.validate_on_acquire = false;
  options.acquire_timeout = 5000ms;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  Cell<bool> held{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &held));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held.get(); }, 6s));
  CHECK_EQ(slot.error, 0);

  std::shared_ptr<CancelSource> source;
  loop->RunInLoopSync([&]() { source = std::make_shared<CancelSource>(loop); });

  Cell<bool> cancelled{false};
  AcquireOutcome out;
  UVPP_GO(loop, AcquireTimed(pool, source->Token(), &out, &cancelled));
  loop->RunInLoopSync([&]() {});
  CHECK_TRUE(!cancelled.get());

  source->Cancel(UV_ECANCELED, "test cancel");
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return cancelled.get(); }, 6s));
  CHECK_EQ(out.error, UV_ECANCELED);
  CHECK_TRUE(out.elapsed_ms < 2500);

  Cell<bool> released{false};
  int release_error = -999;
  UVPP_GO(loop, ReleaseSlot(&slot, &release_error, &released));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
  CHECK_EQ(release_error, 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, close_wakes_waiters_with_ebusy) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.close");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_total = 1;
  options.max_idle = 1;
  options.validate_on_acquire = false;
  options.acquire_timeout = 5000ms;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  Cell<bool> held{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &held));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held.get(); }, 6s));
  CHECK_EQ(slot.error, 0);

  auto counter = std::make_shared<std::atomic<int>>(0);
  auto waiter = std::make_shared<Holder>();
  UVPP_GO(loop, HoldLeaseUntilReleased(pool, waiter, counter));
  loop->RunInLoopSync([&]() {});
  CHECK_TRUE(!waiter->got.load());

  loop->RunInLoopSync([&]() { pool->Close(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return waiter->done.load(); }, 3s));
  CHECK_EQ(waiter->error.load(), UV_EBUSY);

  // 关闭后的 Acquire 立即 UV_EBUSY。
  Cell<bool> after_close{false};
  AcquireOutcome out;
  UVPP_GO(loop, AcquireTimed(pool, CancelToken{}, &out, &after_close));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return after_close.get(); }, 3s));
  CHECK_EQ(out.error, UV_EBUSY);

  // 借出的连接归还时直接关闭并 total--。
  Cell<bool> released{false};
  int release_error = -999;
  UVPP_GO(loop, ReleaseSlot(&slot, &release_error, &released));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
  CHECK_EQ(release_error, 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 0u);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, validate_failure_discards_and_retries_once) {
  FakePgServer server;
  std::atomic<int> selects{0};
  server.SetHandler([&selects](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) {
      if (selects.fetch_add(1) == 0) return FakeResult::Error("08006", "connection failure");
      return SelectOneRow();
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.validate");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_idle = 2;
  options.max_total = 2;
  options.validate_on_acquire = true;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  // 先拿一条再归还 → 空闲队列 1 条。
  Cell<bool> held{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &held));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held.get(); }, 6s));
  CHECK_EQ(slot.error, 0);
  Cell<bool> released{false};
  int release_error = -999;
  UVPP_GO(loop, ReleaseSlot(&slot, &release_error, &released));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
  CHECK_EQ(release_error, 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(server.connections(), 1);

  // 取到空闲连接 → SELECT 1 返回 08006（kTransport）→ 丢弃 → 重取一次（新建）成功。
  Cell<bool> got{false};
  LeaseSlot again;
  UVPP_GO(loop, AcquireSlot(pool, &again, &got));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return got.get(); }, 6s));
  CHECK_EQ(again.error, 0);
  CHECK_EQ(server.connections(), 2);
  CHECK_EQ(server.CountQueries("SELECT 1"), 1);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  loop->RunInLoopSync([&]() { again.lease.reset(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return IdleOnLoop(loop, pool.get()) == 1; }, 3s));
  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, validate_retries_at_most_once) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) {
      return FakeResult::Error("08006", "connection failure");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.validate2");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_idle = 2;
  options.max_total = 2;
  options.validate_on_acquire = true;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  // 先建两条连接并同时借出（validate_on_acquire 只校验空闲连接，新建的不校验），
  // 再一起归还 → 空闲队列 2 条。
  Cell<bool> held_a{false};
  LeaseSlot slot_a;
  UVPP_GO(loop, AcquireSlot(pool, &slot_a, &held_a));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held_a.get(); }, 6s));
  CHECK_EQ(slot_a.error, 0);
  Cell<bool> held_b{false};
  LeaseSlot slot_b;
  UVPP_GO(loop, AcquireSlot(pool, &slot_b, &held_b));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held_b.get(); }, 6s));
  CHECK_EQ(slot_b.error, 0);
  CHECK_EQ(server.connections(), 2);
  for (LeaseSlot* which : {&slot_a, &slot_b}) {
    Cell<bool> released{false};
    int release_error = -999;
    UVPP_GO(loop, ReleaseSlot(which, &release_error, &released));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
    CHECK_EQ(release_error, 0);
  }
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 2u);

  // 两条空闲连接校验都失败：最多重取一次 → 第二次失败直接返回，不再建新连接。
  Cell<bool> got{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &got));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return got.get(); }, 6s));
  CHECK_EQ(slot.error, UV_EPIPE);
  CHECK_EQ(server.CountQueries("SELECT 1"), 2);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 0u);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, too_many_connections_puts_pool_into_cooldown) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });
  server.SetStartupError("53300", "sorry, too many clients already");

  LoopThread thread("uvpp.pg.pool.cooldown");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_total = 2;
  options.max_idle = 2;
  options.validate_on_acquire = false;
  options.acquire_timeout = 2000ms;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  // 首次失败：返回原始建连错误码，total 回落，连接未建立。
  Cell<bool> first_done{false};
  AcquireOutcome first;
  UVPP_GO(loop, AcquireTimed(pool, CancelToken{}, &first, &first_done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first_done.get(); }, 6s));
  CHECK_TRUE(first.error != 0);
  CHECK_EQ(server.connections(), 0);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 0u);

  // 冷却期内：直接 UV_EAGAIN，耗时远小于建连预算，也不发起新连接。
  Cell<bool> second_done{false};
  AcquireOutcome second;
  UVPP_GO(loop, AcquireTimed(pool, CancelToken{}, &second, &second_done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second_done.get(); }, 6s));
  CHECK_EQ(second.error, UV_EAGAIN);
  CHECK_TRUE(second.elapsed_ms < 300);
  CHECK_EQ(server.connections(), 0);

  // 冷却 1 s 过后恢复正常建连。
  server.SetStartupError("", "");
  std::this_thread::sleep_for(1100ms);
  Cell<bool> third_done{false};
  AcquireOutcome third;
  UVPP_GO(loop, AcquireTimed(pool, CancelToken{}, &third, &third_done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return third_done.get(); }, 6s));
  CHECK_EQ(third.error, 0);
  CHECK_EQ(server.connections(), 1);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, idle_timeout_evicts_stale_connection_on_acquire) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.idle");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_idle = 2;
  options.max_total = 2;
  options.validate_on_acquire = false;
  options.idle_timeout = 80ms;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  Cell<bool> held{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &held));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held.get(); }, 6s));
  CHECK_EQ(slot.error, 0);
  Cell<bool> released{false};
  int release_error = -999;
  UVPP_GO(loop, ReleaseSlot(&slot, &release_error, &released));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
  CHECK_EQ(release_error, 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(server.connections(), 1);

  // 空闲超过 idle_timeout：下次 Acquire 弹出时淘汰并新建（不跑校验）。
  std::this_thread::sleep_for(150ms);
  Cell<bool> got{false};
  LeaseSlot again;
  UVPP_GO(loop, AcquireSlot(pool, &again, &got));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return got.get(); }, 6s));
  CHECK_EQ(again.error, 0);
  CHECK_EQ(server.connections(), 2);
  CHECK_EQ(server.CountQueries("SELECT 1"), 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  loop->RunInLoopSync([&]() { again.lease.reset(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return IdleOnLoop(loop, pool.get()) == 1; }, 3s));
  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, max_idle_zero_closes_on_return) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.maxidle0");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_idle = 0;
  options.max_total = 1;
  options.validate_on_acquire = false;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  Cell<bool> held{false};
  LeaseSlot slot;
  UVPP_GO(loop, AcquireSlot(pool, &slot, &held));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return held.get(); }, 6s));
  CHECK_EQ(slot.error, 0);
  CHECK_EQ(server.connections(), 1);

  Cell<bool> released{false};
  int release_error = -999;
  UVPP_GO(loop, ReleaseSlot(&slot, &release_error, &released));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return released.get(); }, 6s));
  CHECK_EQ(release_error, 0);
  CHECK_EQ(IdleOnLoop(loop, pool.get()), 0u);
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 0u);

  Cell<bool> got{false};
  LeaseSlot again;
  UVPP_GO(loop, AcquireSlot(pool, &again, &got));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return got.get(); }, 6s));
  CHECK_EQ(again.error, 0);
  CHECK_EQ(server.connections(), 2);

  loop->RunInLoopSync([&]() { again.lease.reset(); });
  loop->RunInLoopSync([&]() { pool->Close(); });
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 0u);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, pooled_transaction_returns_connection_after_rollback_and_dtor) {
  FakePgServer server;
  server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.tx");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_idle = 1;
  options.max_total = 1;
  options.validate_on_acquire = true;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  // ① 显式 Rollback：归还路径看到 IDLE 不再补 ROLLBACK，连接回空闲队列。
  Cell<bool> done{false};
  TxPoolOutcome out;
  UVPP_GO(loop, PoolTxRollbackScenario(pool, &out, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(out.acquire_error, 0);
  CHECK_EQ(out.begin_error, 0);
  CHECK_EQ(out.insert_error, 0);
  CHECK_EQ(out.rollback_error, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return IdleOnLoop(loop, pool.get()) == 1; }, 3s));
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(server.CountQueries("BEGIN ISOLATION LEVEL read committed"), 1);
  CHECK_EQ(server.CountQueries("ROLLBACK"), 1);
  CHECK_EQ(server.CountQueries("COMMIT"), 0);
  CHECK_EQ(server.connections(), 1);

  // ② 事务不提交不显式回滚：~Transaction → ~Lease 游离协程补 ROLLBACK 后归还回池。
  Cell<bool> done2{false};
  TxPoolOutcome out2;
  UVPP_GO(loop, PoolTxDtorScenario(pool, &out2, &done2));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done2.get(); }, 6s));
  CHECK_EQ(out2.acquire_error, 0);
  CHECK_EQ(out2.begin_error, 0);
  CHECK_EQ(out2.insert_error, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server.CountQueries("ROLLBACK") == 2; }, 3s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return IdleOnLoop(loop, pool.get()) == 1; }, 3s));
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);
  CHECK_EQ(server.CountQueries("BEGIN ISOLATION LEVEL repeatable read"), 1);
  CHECK_EQ(server.CountQueries("COMMIT"), 0);
  CHECK_EQ(server.connections(), 1);  // 全程复用同一条连接

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_pool, retry_transaction_retries_serialization_failure) {
  FakePgServer server;
  std::atomic<int> inserts{0};
  server.SetHandler([&inserts](const std::string& sql) -> FakeResult {
    if (sql.find("INSERT INTO t") != std::string::npos) {
      if (inserts.fetch_add(1) == 0) {
        return FakeResult::Error("40001", "could not serialize access due to concurrent update");
      }
      return FakeResult::Command("INSERT 0 1");
    }
    if (sql.find("SELECT 1") != std::string::npos) return SelectOneRow();
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.pool.retry");
  CHECK_EQ(thread.Start(), 0);
  Loop* loop = thread.loop();

  PoolOptions options;
  options.max_idle = 1;
  options.max_total = 1;
  options.validate_on_acquire = false;
  options.acquire_timeout = 3000ms;
  auto created = Pool::Create(loop, FakeOptions(server.port()), options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  std::shared_ptr<Pool> pool = created.value();

  const std::uint64_t retries_before = TxRetryCount();

  // ① 第一次 INSERT 40001（kRetryable）→ Rollback → 重试 → 第二次成功 → Commit。
  Cell<bool> done{false};
  int error = -999;
  UVPP_GO(loop, RunRetryScenario(pool, &RetryInsertBody, 2, &error, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 6s));
  CHECK_EQ(error, 0);
  CHECK_EQ(TxRetryCount(), retries_before + 1);
  CHECK_EQ(server.CountQueries("BEGIN ISOLATION LEVEL serializable"), 2);
  CHECK_EQ(server.CountQueries("ROLLBACK"), 1);
  CHECK_EQ(server.CountQueries("COMMIT"), 1);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return IdleOnLoop(loop, pool.get()) == 1; }, 3s));
  CHECK_EQ(TotalOnLoop(loop, pool.get()), 1u);

  // ② 不可重试的错误（UV_EINVAL）：Rollback 一次后就返回，不重试（BEGIN 只多 1 次）。
  Cell<bool> done2{false};
  int error2 = -999;
  UVPP_GO(loop, RunRetryScenario(pool, &NonRetryableBody, 3, &error2, &done2));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done2.get(); }, 6s));
  CHECK_EQ(error2, UV_EINVAL);
  CHECK_EQ(TxRetryCount(), retries_before + 1);
  CHECK_EQ(server.CountQueries("BEGIN ISOLATION LEVEL serializable"), 3);
  CHECK_EQ(server.CountQueries("ROLLBACK"), 2);
  CHECK_EQ(server.CountQueries("COMMIT"), 1);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return IdleOnLoop(loop, pool.get()) == 1; }, 3s));

  // ③ max_attempts < 1：不碰池、不发 SQL，直接 UV_EINVAL。
  Cell<bool> done3{false};
  int error3 = -999;
  UVPP_GO(loop, RunRetryScenario(pool, &RetryInsertBody, 0, &error3, &done3));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done3.get(); }, 6s));
  CHECK_EQ(error3, UV_EINVAL);
  CHECK_EQ(server.CountQueries("BEGIN ISOLATION LEVEL serializable"), 3);

  loop->RunInLoopSync([&]() { pool->Close(); });
  thread.Stop();
  thread.Join();
}

}  // namespace