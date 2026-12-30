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
#include <uvpp/observability/metric_sink.h>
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
  /// 非空时由池上报 `pg.conn.created` / `pg.conn.closed` / `pg.conn.failed`、
  /// `pg.conn.connect_us`、`pg.session.init_failed`、`pg.pool.acquire_waits` /
  /// `pg.pool.acquire_timeouts`、`pg.pool.cooldown`（gauge 0/1）；为空时热路径无额外开销。
  /// `pg.pool.idle` / `pg.pool.total`、`pg.query.*`、`pg.tx.*` 等由 `Client` 上报。
  std::shared_ptr<metrics::MetricSink> sink;
};

enum class IsolationLevel { kReadCommitted, kRepeatableRead, kSerializable };

UVPP_API const char* IsolationLevelName(IsolationLevel level) noexcept;

/// `pg.tx.begin` / `pg.tx.commit` / `pg.tx.rollback` / `pg.tx.retries` 的进程级计数
/// （PG6 接 MetricSink；这里留给单测与无指标后端时的观测）。
///
/// * begin：`Transaction::Begin` 的 `BEGIN` 成功；
/// * commit：`Transaction::Commit` 的 `COMMIT` 成功；
/// * rollback：**执行成功**的 `ROLLBACK` 条数——`Transaction::Rollback` 与 `Lease` 归还
///   路径的隐式回滚都算（同一事务只会计一次：Commit 之后状态已是 IDLE，归还不再回滚）；
/// * retries：`RetryTransaction` 决定再试一次的次数（`pg.tx.retries`）。
UVPP_API std::uint64_t TxBeginCount() noexcept;
UVPP_API std::uint64_t TxCommitCount() noexcept;
UVPP_API std::uint64_t TxRollbackCount() noexcept;
UVPP_API std::uint64_t TxRetryCount() noexcept;

/// `pg.tx.retries` 计数 +1（`RetryTransaction` 模板内部用；用户代码不需要直接调）。
UVPP_API void NoteTxRetry() noexcept;

class Pool;
class Transaction;

/// 一条被借出的连接：不可拷贝，析构归还（异步复位在归还路径完成）。
///
/// 归还顺序固定（`PLAN-POSTGRES` §15-3）：`PQtransactionStatus != PQTRANS_IDLE` →
/// `ROLLBACK`（含 `INERROR`，走内部的控制语句通道）→ 连接不健康就 `Poison()+Close()` →
/// 否则交还池（`Pool::Return`；PG5 起入空闲队列）。
///
/// `~Lease()` 不能 `co_await`：还有连接没归还时，它把复位交给一条游离协程
/// （`Spawn(conn->loop(), ResetAndReturn(...))`）在 loop 上异步做完；协程失败路径
/// 因析构无返回值，错误只体现在连接被关闭上。想拿到 `ROLLBACK` 的错误码就显式
/// `co_await lease.Release()`。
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

  /// 显式归还：协程里可以 await 到 `ROLLBACK` 完成。返回非 0 错误码时表示隐式
  /// `ROLLBACK` 失败（连接已作废），连接本身仍然会被清理掉（关闭）。
  Task<Result<void>> Release();

  /// 把一条**独立连接**包成租约（不经池）：给 `Transaction::Begin(Lease::Adopt(conn))`
  /// 这种单连接用法与测试用。没有池可归还时，`Release()` / 析构复位后直接 `Close()`。
  static Lease Adopt(std::shared_ptr<Connection> conn) noexcept;

 private:
  friend class Pool;
  friend class Transaction;
  Lease(std::shared_ptr<Connection> conn, std::shared_ptr<Pool> pool) noexcept;

  /// 归还路径本体：`Release()` 与析构的游离协程共用。返回 `ROLLBACK` 的错误码（0 = 无错）。
  static Task<int> ResetAndReturn(std::shared_ptr<Connection> conn, std::shared_ptr<Pool> pool);

  std::shared_ptr<Connection> conn_;
  std::shared_ptr<Pool> pool_;
  bool in_transaction_ = false;
};

/// 一条连接上的事务（严格绑定 `Lease`，不跨连接、不跨协程共享）。
///
/// * `Begin` 发 `BEGIN ISOLATION LEVEL <级别>`；`Commit` 发 `COMMIT`；`Rollback` 发
///   `ROLLBACK`。三条都走 `Connection::ExecuteControl`（允许在 `PQTRANS_INERROR` 下执行）。
/// * 事务中某条语句失败导致 `PQTRANS_INERROR` 时，后续 `Execute` 一律 `UV_EPIPE`
///   （连接还活着，不 Poison），必须先 `Rollback()`。
/// * 析构**不做 IO**：只置 `needs_rollback_`，真正的 `ROLLBACK` 由 `Lease` 的归还路径做。
///   `Execute` / `Commit` / `Rollback` 在非活动事务上返回 `UV_EPROTO`。
/// * 不做保存点、不做嵌套事务；`40001`/`40P01` 由调用方整事务重试（见 `RetryTransaction`）。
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
  bool NeedsRollback() const noexcept { return needs_rollback_; }
  [[deprecated("use NeedsRollback")]] bool needs_rollback() const noexcept { return NeedsRollback(); }

 private:
  Lease lease_;
  bool active_ = false;
  bool needs_rollback_ = false;
};

/// 连接池（**per-loop**：一个 loop 一个池，所有方法只在池的 loop 线程上调用；
/// `PGconn` 不可跨线程并发使用）。
///
/// * `Create`：参数校验失败返回 `UV_EINVAL`（`loop` 为空、`max_total == 0`、
///   `max_idle > max_total`、`acquire_timeout` / `idle_timeout` 为负）。
/// * `Acquire` 顺序：① 复用空闲连接（先淘汰 `!healthy()` 或空闲超过 `idle_timeout` 的；
///   `validate_on_acquire` 时发 `SELECT 1`，失败销毁后**最多重取一次**）→
///   ② `total < max_total` 时在本次 `acquire_timeout` 预算内新建（`Connection::Create`）→
///   ③ 否则进 FIFO 等待队列，由归还 / 连接销毁唤醒后从 ① 重跑。
/// * `acquire_timeout` 是整个 `Acquire` 的总预算（等待 + 建连 + 校验）；到点 `UV_ETIMEDOUT`，
///   调用方 `token` 取消返回其原因码（缺省 `UV_ECANCELED`）。
/// * `53300`（连接数满）：建连失败的 `error_text` 命中 `53300` / `too many clients` /
///   `remaining connection slots are reserved` 时置 1 s 冷却，冷却期内 `Acquire` 直接
///   `UV_EAGAIN`（不发起建连）；首次失败仍返回原始建连错误码。
/// * `idle_timeout` 是**惰性**淘汰：空闲表项在下一次 `Acquire` 弹出时判断过期并关闭
///   （与 `store::redis::Pool` 同形），不额外挂表；`idle()` 因此在过期后、下次 `Acquire`
///   前仍计入已过期的连接。
/// * 指标（`PoolOptions::sink` 非空时）：`pg.conn.created` / `pg.conn.closed` /
///   `pg.conn.failed`、`pg.conn.connect_us`（histogram，us）、`pg.session.init_failed`、
///   `pg.pool.acquire_waits`、`pg.pool.acquire_timeouts`、`pg.pool.cooldown`（gauge 1/0）。
class UVPP_API Pool final : public std::enable_shared_from_this<Pool> {
 public:
  static Result<std::shared_ptr<Pool>> Create(Loop* loop, ConnectionOptions conn,
                                              PoolOptions pool = {});

  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;
  ~Pool();

  /// 优先复用空闲连接，其次在 `total < max_total` 时新建，否则进 FIFO 等待。
  /// 等待超 `acquire_timeout` 返回 `UV_ETIMEDOUT`；token 取消返回 `UV_ECANCELED`；
  /// `53300` 冷却期内直接 `UV_EAGAIN`；池已关闭返回 `UV_EBUSY`。
  Task<Result<Lease>> Acquire(CancelToken token = {});

  /// 当前空闲连接数 / 存活连接数（空闲 + 借出 + 建连中）。
  std::size_t idle() const noexcept;
  std::size_t total() const noexcept;

  /// 丢弃全部空闲连接；借出的连接在归还时销毁。
  void Clear() noexcept;
  /// 关闭池：丢弃空闲连接，唤醒所有等待者（它们得到 `UV_EBUSY`）；幂等。
  void Close() noexcept;

 private:
  friend class Lease;
  struct Impl;
  explicit Pool(std::unique_ptr<Impl> impl) noexcept;
  /// 归还一条已经复位好的连接（`Lease::ResetAndReturn` 调用）：健康且池未关、空闲表
  /// 未满（`max_idle > 0`）→ 入空闲队列；否则关闭并 `--total`。之后唤醒一个 FIFO 等待者。
  void Return(std::shared_ptr<Connection> conn) noexcept;
  /// 唤醒队首未取消的等待者（`Event::Set` 只是重新调度；等待者醒来后从 ① 重跑）。
  void WakeOne() noexcept;

  std::unique_ptr<Impl> impl_;
};

/// 可选的整事务重试助手（默认不启用，只在调用方显式要求时用）。
///
/// 语义写死：**重跑整个 `fn`**，不是重发失败的那一条语句；只有 `kRetryable`
/// （`40001`/`40P01`/`55P03`）才重试。`fn` 形如 `Task<Result<void>> fn(Transaction&)`：返回
/// 成功即 `Commit`，返回 `kRetryable` 的错误则 `Rollback` 后整段重来；`Commit` 本身拿到
/// `kRetryable`（如 `COMMIT` 时的 `40001`）也重来。`Acquire` / `Begin` 失败不重试。
/// `max_attempts` 是**总尝试次数**（含第一次），每次额外尝试计入 `pg.tx.retries`。
///
/// `fn` **按值**收进协程帧：`Task` 是惰性的，按引用收的话调用方传临时 lambda 会悬空
/// （与 `DESIGN.md` 的协程帧陷阱同源）。
template <class Fn>
Task<Result<void>> RetryTransaction(Pool& pool, IsolationLevel level, int max_attempts, Fn fn) {
  if (max_attempts < 1) co_return Error(UV_EINVAL);
  int last_error = UV_EPROTO;
  for (int attempt = 1; attempt <= max_attempts; ++attempt) {
    auto acquired = co_await pool.Acquire();
    if (!acquired) co_return Error(acquired.error());
    auto began = co_await Transaction::Begin(std::move(acquired.value()), level);
    if (!began) co_return Error(began.error());
    Transaction tx = std::move(began.value());

    Result<void> outcome = co_await fn(tx);
    if (outcome) {
      auto committed = co_await tx.Commit();
      if (committed) co_return Result<void>();
      last_error = committed.error();
    } else {
      last_error = outcome.error();
      (void)co_await tx.Rollback();
    }
    if (last_error != SqlErrorCode(ErrorKind::kRetryable)) co_return Error(last_error);
    if (attempt < max_attempts) NoteTxRetry();
  }
  co_return Error(last_error);
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
