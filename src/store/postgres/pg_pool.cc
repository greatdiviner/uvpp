// uvpp - store::postgres pool / lease / transaction.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_pool.h>

#include <uvpp/core/error.h>

namespace uvpp {
namespace store {
namespace postgres {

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

// PG1 骨架：池的等待队列、`53300` 冷却、归还路径的 `ROLLBACK` 复位都在 PG5 落地。
// 骨架期 `Pool::Create` 直接 UV_ENOTSUP，`Lease`/`Transaction` 保持"空句柄"语义：
// 任何用法都在 `valid()` 上被挡住，不会静默跑成不在事务里的一条语句。

Lease::Lease(std::shared_ptr<Connection> conn, std::shared_ptr<Pool> pool) noexcept
    : conn_(std::move(conn)), pool_(std::move(pool)) {}

Lease::~Lease() = default;

Lease::Lease(Lease&& other) noexcept
    : conn_(std::move(other.conn_)),
      pool_(std::move(other.pool_)),
      in_transaction_(other.in_transaction_) {
  other.in_transaction_ = false;
}

Lease& Lease::operator=(Lease&& other) noexcept {
  if (this != &other) {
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

Task<Result<void>> Lease::Release() {
  conn_.reset();
  pool_.reset();
  in_transaction_ = false;
  co_return Result<void>();
}

Transaction::~Transaction() {
  // 只置标记：析构里不能 co_await，真正的 ROLLBACK 交给归还路径（PG5）。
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
    if (active_) needs_rollback_ = true;
    lease_ = std::move(other.lease_);
    active_ = other.active_;
    needs_rollback_ = other.needs_rollback_;
    other.active_ = false;
    other.needs_rollback_ = false;
  }
  return *this;
}

Task<Result<Transaction>> Transaction::Begin(Lease lease, IsolationLevel level) {
  (void)lease;
  (void)level;
  co_return Error(UV_ENOTSUP);
}

Task<Result<QueryResult>> Transaction::Execute(const Query& query, CancelToken token) {
  (void)query;
  (void)token;
  co_return Error(UV_ENOTSUP);
}

Task<Result<void>> Transaction::Commit() {
  co_return Error(UV_ENOTSUP);
}

Task<Result<void>> Transaction::Rollback() {
  co_return Error(UV_ENOTSUP);
}

bool Transaction::active() const noexcept { return active_; }

struct Pool::Impl {
  Loop* loop = nullptr;
  ConnectionOptions conn;
  PoolOptions options;
  bool closed = false;
};

Pool::Pool(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Pool::~Pool() = default;

Result<std::shared_ptr<Pool>> Pool::Create(Loop* loop, ConnectionOptions conn, PoolOptions options) {
  (void)loop;
  (void)conn;
  (void)options;
  return Error(UV_ENOTSUP);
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
