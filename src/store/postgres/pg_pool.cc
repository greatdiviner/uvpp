// uvpp - store::postgres pool / lease / transaction.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_pool.h>

#include <atomic>
#include <string>

#include <uvpp/core/error.h>

namespace uvpp {
namespace store {
namespace postgres {
namespace {

/// `pg.tx.begin` / `pg.tx.commit` / `pg.tx.rollback` / `pg.tx.retries` 的进程级计数
/// （PG6 接 MetricSink）。
std::atomic<std::uint64_t> g_tx_begin{0};
std::atomic<std::uint64_t> g_tx_commit{0};
std::atomic<std::uint64_t> g_tx_rollback{0};
std::atomic<std::uint64_t> g_tx_retries{0};

void NoteTxBegin() noexcept { g_tx_begin.fetch_add(1, std::memory_order_relaxed); }
void NoteTxCommit() noexcept { g_tx_commit.fetch_add(1, std::memory_order_relaxed); }
void NoteTxRollback() noexcept { g_tx_rollback.fetch_add(1, std::memory_order_relaxed); }

}  // namespace

std::uint64_t TxBeginCount() noexcept { return g_tx_begin.load(std::memory_order_relaxed); }
std::uint64_t TxCommitCount() noexcept { return g_tx_commit.load(std::memory_order_relaxed); }
std::uint64_t TxRollbackCount() noexcept { return g_tx_rollback.load(std::memory_order_relaxed); }
std::uint64_t TxRetryCount() noexcept { return g_tx_retries.load(std::memory_order_relaxed); }

void NoteTxRetry() noexcept { g_tx_retries.fetch_add(1, std::memory_order_relaxed); }

const char* IsolationLevelName(IsolationLevel level) noexcept {
  switch (level) {
    case IsolationLevel::kReadCommitted:
      return "read committed";
    case IsolationLevel::kRepeatableRead:
      return "repeatable read";
    case IsolationLevel::kSerializable:
      return "serializable";
  }
  return "read committed";
}

// --------------------------------------------------------------------- Lease

Lease::Lease(std::shared_ptr<Connection> conn, std::shared_ptr<Pool> pool) noexcept
    : conn_(std::move(conn)), pool_(std::move(pool)) {}

Lease Lease::Adopt(std::shared_ptr<Connection> conn) noexcept {
  Lease lease;
  lease.conn_ = std::move(conn);
  return lease;
}

Lease::~Lease() {
  if (!conn_) return;
  std::shared_ptr<Connection> conn = std::move(conn_);
  std::shared_ptr<Pool> pool = std::move(pool_);
  in_transaction_ = false;

  Loop* loop = conn->loop();
  if (loop == nullptr || loop->IsClosed()) {
    // 没有 loop（不应发生）或 loop 已经停了：没法异步复位，直接关掉，不泄漏句柄。
    conn->Poison();
    conn->Close();
    return;
  }
  // 析构不能 co_await：把「ROLLBACK → 交还/销毁」交给一条游离协程（`Spawn` 自带帧与
  // 存活计数），在 loop 上异步完成。连接的所有权也随之转进协程帧（shared_ptr 按值进帧）。
  (void)Spawn(loop, ResetAndReturn(std::move(conn), std::move(pool)));
}

Lease::Lease(Lease&& other) noexcept
    : conn_(std::move(other.conn_)),
      pool_(std::move(other.pool_)),
      in_transaction_(other.in_transaction_) {
  other.in_transaction_ = false;
}

Lease& Lease::operator=(Lease&& other) noexcept {
  if (this != &other) {
    // 覆盖一条还攥着连接的租约：先走归还路径（析构同款的游离协程），别把连接丢了。
    if (conn_) {
      std::shared_ptr<Connection> old_conn = std::move(conn_);
      std::shared_ptr<Pool> old_pool = std::move(pool_);
      Loop* loop = old_conn->loop();
      if (loop != nullptr && !loop->IsClosed()) {
        (void)Spawn(loop, ResetAndReturn(std::move(old_conn), std::move(old_pool)));
      } else {
        old_conn->Poison();
        old_conn->Close();
      }
    }
    conn_ = std::move(other.conn_);
    pool_ = std::move(other.pool_);
    in_transaction_ = other.in_transaction_;
    other.in_transaction_ = false;
  }
  return *this;
}

// 前置条件：`valid()` 为真。空租约没有"空连接"可返回，与其造一个假对象让调用方
// 在别处莫名失败，不如把契约写死——`Pool::Acquire` 失败时根本拿不到 `Lease`。
Connection& Lease::conn() { return *conn_; }

const Connection& Lease::conn() const { return *conn_; }

bool Lease::valid() const noexcept { return conn_ != nullptr; }

bool Lease::in_transaction() const noexcept { return in_transaction_; }

Task<int> Lease::ResetAndReturn(std::shared_ptr<Connection> conn, std::shared_ptr<Pool> pool) {
  int code = 0;
  // 归还顺序（§15-3 第 1 步）：`PQtransactionStatus` 是权威判据，IDLE 之外的任何状态
  // （INTRANS / INERROR，甚至 UNKNOWN）都先尝试一次 ROLLBACK。`ExecuteControl` 放行
  // `PQTRANS_INERROR`；不执行 `DISCARD ALL`（会把建连时钉死的五条 SET 一起清掉）。
  if (conn->state() == ConnState::kReady && conn->transaction_state() != TxStatus::kIdle) {
    auto rolled = co_await conn->ExecuteControl("ROLLBACK");
    if (rolled) {
      NoteTxRollback();
    } else {
      code = rolled.error();
    }
  }
  // 第 2/3 步：健康的连接交还池，否则 Poison + Close 销毁（不归池）。
  if (conn->healthy()) {
    if (pool) {
      pool->Return(std::move(conn));
    } else {
      conn->Close();
    }
  } else {
    conn->Poison();
    conn->Close();
  }
  co_return code;
}

Task<Result<void>> Lease::Release() {
  if (!conn_) co_return Result<void>();
  std::shared_ptr<Connection> conn = std::move(conn_);
  std::shared_ptr<Pool> pool = std::move(pool_);
  in_transaction_ = false;
  // 按值把两个 shared_ptr 送进协程帧（不是引用），`Release` 返回后底层对象仍由帧持有。
  const int code = co_await ResetAndReturn(std::move(conn), std::move(pool));
  if (code != 0) co_return Error(code);
  co_return Result<void>();
}

// --------------------------------------------------------------- Transaction

Transaction::~Transaction() {
  // 只置标记：析构里不能 co_await，真正的 ROLLBACK 交给 `lease_` 的归还路径（见 Lease）。
  if (active_) needs_rollback_ = true;
  active_ = false;
}

Transaction::Transaction(Transaction&& other) noexcept
    : lease_(std::move(other.lease_)),
      active_(other.active_),
      needs_rollback_(other.needs_rollback_) {
  other.active_ = false;
  other.needs_rollback_ = false;
}

Transaction& Transaction::operator=(Transaction&& other) noexcept {
  if (this != &other) {
    // 被覆盖的活动事务：它的 `lease_` 在下面 move 赋值时走归还路径异步回滚。
    lease_ = std::move(other.lease_);
    active_ = other.active_;
    needs_rollback_ = other.needs_rollback_;
    other.active_ = false;
    other.needs_rollback_ = false;
  }
  return *this;
}

Task<Result<Transaction>> Transaction::Begin(Lease lease, IsolationLevel level) {
  if (!lease.valid()) co_return Error(UV_EINVAL);
  if (!lease.conn().healthy()) co_return Error(UV_EPIPE);
  // `BEGIN ISOLATION LEVEL <级别>`：级别名来自 `IsolationLevelName`，无参数、无 `$n`。
  const std::string sql = std::string("BEGIN ISOLATION LEVEL ") + IsolationLevelName(level);
  auto begun = co_await lease.conn().ExecuteControl(sql);
  if (!begun) co_return Error(begun.error());

  Transaction tx;
  tx.lease_ = std::move(lease);
  tx.lease_.in_transaction_ = true;
  tx.active_ = true;
  tx.needs_rollback_ = true;
  NoteTxBegin();
  co_return tx;
}

Task<Result<QueryResult>> Transaction::Execute(const Query& query, CancelToken token) {
  if (!active_ || !lease_.valid()) co_return Error(UV_EPROTO);
  // 直接走连接的执行循环：`PQTRANS_INERROR` 下连接层会返回 `UV_EPIPE`，事务保持活动，
  // 逼调用方 `Rollback()`（§14-4）。
  co_return co_await lease_.conn().Execute(query, token);
}

Task<Result<void>> Transaction::Commit() {
  if (!active_ || !lease_.valid()) co_return Error(UV_EPROTO);
  auto committed = co_await lease_.conn().ExecuteControl("COMMIT");
  // COMMIT 之后事务一定结束（成功即提交；失败时服务端已结束事务或连接已作废），
  // 不清标志的话 `Lease` 归还路径会多打一次无谓的 ROLLBACK。
  active_ = false;
  needs_rollback_ = false;
  lease_.in_transaction_ = false;
  if (!committed) co_return Error(committed.error());
  NoteTxCommit();
  co_return Result<void>();
}

Task<Result<void>> Transaction::Rollback() {
  if (!active_ || !lease_.valid()) co_return Error(UV_EPROTO);
  auto rolled = co_await lease_.conn().ExecuteControl("ROLLBACK");
  active_ = false;
  needs_rollback_ = false;
  lease_.in_transaction_ = false;
  if (!rolled) co_return Error(rolled.error());
  NoteTxRollback();
  co_return Result<void>();
}

bool Transaction::active() const noexcept { return active_; }

// ---------------------------------------------------------------------- Pool

struct Pool::Impl {
  Loop* loop = nullptr;
  ConnectionOptions conn;
  PoolOptions options;
  bool closed = false;
};

Pool::Pool(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Pool::~Pool() = default;

// PG5 落地池本体（空闲队列 / FIFO 等待 / acquire_timeout / `SELECT 1` 校验 / `53300` 冷却）。
// PG4 的池还不可创建（`Pool::Create` 返回 `UV_ENOTSUP`），所以 `Lease` 的 `pool_` 恒为空，
// `Return` 只会在 PG5 被真正走到；这里先关闭连接，保证不会泄漏句柄。
Result<std::shared_ptr<Pool>> Pool::Create(Loop* loop, ConnectionOptions conn, PoolOptions options) {
  (void)loop;
  (void)conn;
  (void)options;
  return Error(UV_ENOTSUP);
}

void Pool::Return(std::shared_ptr<Connection> conn) noexcept {
  if (conn) conn->Close();
}

Task<Result<Lease>> Pool::Acquire(CancelToken token) {
  (void)token;
  co_return Error(UV_ENOTSUP);
}

std::size_t Pool::idle() const noexcept { return 0; }

std::size_t Pool::total() const noexcept { return 0; }

void Pool::Clear() noexcept {}

void Pool::Close() noexcept {
  if (impl_) impl_->closed = true;
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp