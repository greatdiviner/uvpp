// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file postgres/pg_pool.h
/// @brief 连接池、租约与事务：一个 loop 一个池，`Lease` 析构即归还。
///
/// 归还顺序是固定的（`PLAN-POSTGRES` §15-3）：
///
/// ```text
/// PQtransactionStatus != PQTRANS_IDLE → ROLLBACK
/// PQstatus != CONNECTION_OK 或 Poison 过 → 关闭销毁，不归池
/// 否则 → 放回空闲队列
/// ```
///
/// 不执行 `DISCARD ALL`：它会把建连时钉死的五条 `SET` 一起清掉，`bytea_output` 回到
/// `escape` 后 `\x` 前缀解析静默失败。只有 `ROLLBACK`。
///
/// `Transaction` 的析构**不做 IO**（不能 `co_await`），它只置 `needs_rollback_`；
/// 真正的回滚发生在 `Lease` 归还路径上。

#include <chrono>
#include <cstddef>
#include <memory>
#include <utility>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/store/postgres/pg_connection.h>
#include <uvpp/store/postgres/pg_param.h>
#include <uvpp/store/postgres/pg_result.h>

namespace uvpp {
namespace store {
namespace postgres {

struct PoolOptions {
  std::size_t max_idle = 4;
  std::size_t max_total = 16;  ///< PG 每连接一个 backend 进程，默认小
  std::chrono::milliseconds acquire_timeout{3000};
  std::chrono::milliseconds idle_timeout{60000};
  bool validate_on_acquire = true;  ///< 取到空闲连接先 `SELECT 1`
};

enum class IsolationLevel { kReadCommitted, kRepeatableRead, kSerializable };

UVPP_API const char* IsolationLevelName(IsolationLevel level) noexcept;

class Pool;
class Transaction;

/// 一条被借出的连接：不可拷贝，析构归还（异步复位在归还路径完成）。
class UVPP_API Lease {
 public:
  Lease() noexcept = default;
  ~Lease();
  Lease(const Lease&) = delete;
  Lease& operator=(const Lease&) = delete;
  Lease(Lease&& other) noexcept;
  Lease& operator=(Lease&& other) noexcept;

  /// 前置条件：`valid()` 为真（`Acquire` 失败时拿不到 `Lease`）。
  Connection& conn();
  const Connection& conn() const;
  bool valid() const noexcept;
  bool in_transaction() const noexcept;

  /// 显式归还：协程里可以 await 到 `ROLLBACK` 完成。
  Task<Result<void>> Release();

 private:
  friend class Pool;
  friend class Transaction;
  Lease(std::shared_ptr<Connection> conn, std::shared_ptr<Pool> pool) noexcept;

  std::shared_ptr<Connection> conn_;
  std::shared_ptr<Pool> pool_;
  bool in_transaction_ = false;
};

/// 一条连接上的事务（严格绑定 `Lease`，不跨连接、不跨协程共享）。
class UVPP_API Transaction {
 public:
  Transaction() noexcept = default;
  ~Transaction();  ///< 只置 `needs_rollback_`，不做 IO
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;
  Transaction(Transaction&& other) noexcept;
  Transaction& operator=(Transaction&& other) noexcept;

  static Task<Result<Transaction>> Begin(Lease lease,
                                         IsolationLevel level = IsolationLevel::kReadCommitted);

  Task<Result<QueryResult>> Execute(const Query& query, CancelToken token = {});
  Task<Result<void>> Commit();
  Task<Result<void>> Rollback();

  bool active() const noexcept;
  bool needs_rollback() const noexcept { return needs_rollback_; }

 private:
  Lease lease_;
  bool active_ = false;
  bool needs_rollback_ = false;
};

class UVPP_API Pool final : public std::enable_shared_from_this<Pool> {
 public:
  static Result<std::shared_ptr<Pool>> Create(Loop* loop, ConnectionOptions conn,
                                              PoolOptions pool = {});

  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;
  ~Pool();

  /// 优先复用空闲连接，其次在 `total < max_total` 时新建，否则进 FIFO 等待。
  /// 等待超 `acquire_timeout` 返回 `UV_ETIMEDOUT`；token 取消返回 `UV_ECANCELED`；
  /// `53300` 冷却期内直接 `UV_EAGAIN`。
  Task<Result<Lease>> Acquire(CancelToken token = {});

  std::size_t idle() const noexcept;
  std::size_t total() const noexcept;

  /// 丢弃全部空闲连接；借出的连接在归还时销毁。
  void Clear() noexcept;
  /// 关闭池：丢弃空闲连接，唤醒所有等待者（它们得到 `UV_EBUSY`）；幂等。
  void Close() noexcept;

 private:
  struct Impl;
  explicit Pool(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

/// 可选的整事务重试助手（默认不启用，只在调用方显式要求时用）。
///
/// 语义写死：**重跑整个 `fn`**，不是重发失败的那一条语句；只有 `kRetryable` 才重试。
template <class Fn>
Task<Result<void>> RetryTransaction(Pool& pool, IsolationLevel level, int max_attempts, Fn&& fn);

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
