// uvpp - store::postgres pool / lease / transaction.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_pool.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <string>
#include <utility>

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/core/timer.h>
#include <uvpp/store/postgres/pg_timeout.h>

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

void EmitCounter(const std::shared_ptr<metrics::MetricSink>& sink, std::string_view name,
                 double value = 1.0) {
  if (sink) sink->OnCounter(name, value, {}, {});
}

void EmitGauge(const std::shared_ptr<metrics::MetricSink>& sink, std::string_view name,
               double value) {
  if (sink) sink->OnGauge(name, value, {}, {});
}

void EmitHistogram(const std::shared_ptr<metrics::MetricSink>& sink, std::string_view name,
                   double value, std::string_view unit) {
  if (sink) sink->OnHistogram(name, value, {}, unit);
}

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
  // 第 2/3 步：有池就一律交还 `Pool::Return`——它按健康 / 关闭态 / `max_idle` 决定
  // 入空闲队列还是 Close + `--total` + 唤醒等待者。不健康的连接也必须走这里，
  // 否则池的 `total` 名额永久泄漏（超时作废过一条连接后，池会以为满了而不再建连）。
  if (pool) {
    pool->Return(std::move(conn));
  } else if (conn->healthy()) {
    conn->Close();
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

namespace {

/// 任务书 §15-6：`53300`（连接数满）后的冷却时长。
constexpr std::chrono::milliseconds kTooManyConnectionsCooldown{1000};

/// 校验复用连接用的探针（无参数、无 `$n`）。
const Query& SelectOneQuery() {
  static const Query query = Query::Make("SELECT 1", std::span<const Param>()).value();
  return query;
}

/// 建连失败的原文是否说明服务端连接数已满（`53300` / too many clients / 预留槽位）。
/// libpq 的 `PQerrorMessage` 把 SQLSTATE 和消息原文都带上，这里按常见措辞匹配。
bool IsTooManyConnections(const std::string& error_text) noexcept {
  return error_text.find("53300") != std::string::npos ||
         error_text.find("too many clients") != std::string::npos ||
         error_text.find("remaining connection slots are reserved") != std::string::npos;
}

/// 把预算内读到的错误还原成调用方看得懂的原因码：`Timeout` 自己的表到点 → `UV_ETIMEDOUT`；
/// 父 token 取消 → 父原因（缺省 `UV_ECANCELED`）。
int MapDeadlineError(const Timeout& timeout, int error) noexcept {
  if (error != UV_ECANCELED) return error;
  if (timeout.expired()) return UV_ETIMEDOUT;
  const int reason = timeout.token().reason();
  return reason != 0 ? reason : UV_ECANCELED;
}

}  // namespace

struct Pool::Impl {
  struct Idle {
    std::shared_ptr<Connection> conn;
    std::chrono::steady_clock::time_point since;
  };

  /// 一个挂起的 `Acquire`。归还 / 丢弃 / Close 只负责 `Set()` 事件；等待者醒来后从
  /// 「复用空闲 → 新建 → 继续等」重跑整个循环，连接不跨手传递。
  struct Waiter {
    Event event;
    bool cancelled = false;
  };

  Loop* loop = nullptr;
  ConnectionOptions conn;
  PoolOptions options;
  std::deque<Idle> idle;
  std::deque<std::shared_ptr<Waiter>> waiters;
  std::size_t total = 0;  ///< 空闲 + 借出 + 建连中
  bool closed = false;
  /// `53300` 冷却截止时间（`steady_clock`）；此前 `Acquire` 直接 `UV_EAGAIN`。
  std::chrono::steady_clock::time_point cooldown_until{};
  /// `pg.pool.cooldown` gauge 的当前上报状态（只在 0↔1 跳变时上报）。
  bool cooldown_active = false;
};

Pool::Pool(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Pool::~Pool() { Close(); }

Result<std::shared_ptr<Pool>> Pool::Create(Loop* loop, ConnectionOptions conn, PoolOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.max_total == 0) return Error(UV_EINVAL);
  if (options.max_idle > options.max_total) return Error(UV_EINVAL);
  if (options.acquire_timeout.count() < 0 || options.idle_timeout.count() < 0) return Error(UV_EINVAL);
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->conn = std::move(conn);
  impl->options = options;
  std::shared_ptr<Pool> pool(new Pool(std::move(impl)));
  return Result<std::shared_ptr<Pool>>(std::move(pool));
}

void Pool::WakeOne() noexcept {
  auto& waiters = impl_->waiters;
  while (!waiters.empty()) {
    std::shared_ptr<Impl::Waiter> waiter = waiters.front();
    waiters.pop_front();
    if (waiter->cancelled) continue;
    waiter->event.Set();
    return;
  }
}

void Pool::Return(std::shared_ptr<Connection> conn) noexcept {
  if (!impl_ || !conn) return;
  auto& impl = *impl_;
  const bool can_keep = !impl.closed && conn->healthy() && impl.options.max_idle > 0 &&
                        impl.idle.size() < impl.options.max_idle;
  if (!can_keep) {
    conn->Close();
    EmitCounter(impl.options.sink, "pg.conn.closed");
    if (impl.total > 0) --impl.total;
    WakeOne();
    return;
  }
  impl.idle.push_back(Impl::Idle{std::move(conn), std::chrono::steady_clock::now()});
  WakeOne();
}

Task<Result<Lease>> Pool::Acquire(CancelToken token) {
  // 池对象在等待期间必须活着：Acquire 的协程帧持有一份 shared_ptr。
  std::shared_ptr<Pool> self = shared_from_this();
  auto& impl = *impl_;
  const std::shared_ptr<metrics::MetricSink> sink = impl.options.sink;
  // `pg.pool.acquire_timeouts` 只在 Acquire 以 `UV_ETIMEDOUT` 失败时计一次。
  auto fail = [&sink](int error) -> Result<Lease> {
    if (error == UV_ETIMEDOUT) EmitCounter(sink, "pg.pool.acquire_timeouts");
    return Error(error);
  };
  if (impl.closed) co_return fail(UV_EBUSY);
  const auto now_entry = std::chrono::steady_clock::now();
  if (impl.cooldown_active && now_entry >= impl.cooldown_until) {
    impl.cooldown_active = false;
    EmitGauge(sink, "pg.pool.cooldown", 0);
  }
  if (now_entry < impl.cooldown_until) co_return fail(UV_EAGAIN);

  auto armed = Timeout::Arm(impl.loop, token, impl.options.acquire_timeout);
  if (!armed) co_return fail(armed.error());
  Timeout timeout = std::move(*armed);

  bool validation_retried = false;
  for (;;) {
    if (impl.closed) {
      timeout.Disarm();
      co_return fail(UV_EBUSY);
    }
    if (timeout.token().cancelled()) {
      const int error = MapDeadlineError(timeout, UV_ECANCELED);
      timeout.Disarm();
      co_return fail(error);
    }

    // 1) 复用空闲连接：先淘汰不健康 / 空闲超时的，再按需 SELECT 1 校验。
    bool retake = false;
    while (!impl.idle.empty()) {
      Impl::Idle entry = std::move(impl.idle.front());
      impl.idle.pop_front();
      const auto now = std::chrono::steady_clock::now();
      const bool stale = !entry.conn->healthy() ||
                         (impl.options.idle_timeout.count() > 0 &&
                          now - entry.since >= impl.options.idle_timeout);
      if (stale) {
        entry.conn->Close();
        EmitCounter(sink, "pg.conn.closed");
        if (impl.total > 0) --impl.total;
        WakeOne();
        continue;
      }
      if (impl.options.validate_on_acquire) {
        auto probe = co_await entry.conn->Execute(SelectOneQuery(), timeout.token());
        if (!probe) {
          const int failure = MapDeadlineError(timeout, probe.error());
          if (entry.conn->healthy()) entry.conn->Poison();
          entry.conn->Close();
          EmitCounter(sink, "pg.conn.closed");
          if (impl.total > 0) --impl.total;
          WakeOne();
          // 预算用完（或调用方取消）就不再重取，直接返回原因码。
          if (timeout.token().cancelled() || failure == UV_ETIMEDOUT) {
            timeout.Disarm();
            co_return fail(failure);
          }
          if (validation_retried) {
            timeout.Disarm();
            co_return fail(failure);
          }
          validation_retried = true;
          retake = true;
          break;
        }
      }
      timeout.Disarm();
      co_return Result<Lease>(Lease(std::move(entry.conn), std::move(self)));
    }
    if (retake) continue;

    // 2) 新建连接：整个 Acquire 预算覆盖建连 + 会话初始化。
    if (impl.total < impl.options.max_total) {
      ++impl.total;
      ConnectionOptions conn_options = impl.conn;
      std::string error_text;
      bool session_init_failed = false;
      const auto connect_started = std::chrono::steady_clock::now();
      auto connected = co_await Connection::Create(impl.loop, std::move(conn_options),
                                                   timeout.token(), &error_text,
                                                   &session_init_failed);
      const double connect_us =
          std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() -
                                                    connect_started)
              .count();
      EmitHistogram(sink, "pg.conn.connect_us", connect_us, "us");
      if (!connected) {
        if (impl.total > 0) --impl.total;
        WakeOne();
        EmitCounter(sink, "pg.conn.failed");
        if (session_init_failed) EmitCounter(sink, "pg.session.init_failed");
        const int error = MapDeadlineError(timeout, connected.error());
        // 53300：连接数满，置 1 s 冷却，冷却期内的 Acquire 直接 UV_EAGAIN。
        if (IsTooManyConnections(error_text)) {
          impl.cooldown_until = std::chrono::steady_clock::now() + kTooManyConnectionsCooldown;
          if (!impl.cooldown_active) {
            impl.cooldown_active = true;
            EmitGauge(sink, "pg.pool.cooldown", 1);
          }
        }
        timeout.Disarm();
        co_return fail(error);
      }
      EmitCounter(sink, "pg.conn.created");
      if (impl.cooldown_active) {
        impl.cooldown_active = false;
        EmitGauge(sink, "pg.pool.cooldown", 0);
      }
      timeout.Disarm();
      co_return Result<Lease>(Lease(std::move(connected.value()), std::move(self)));
    }

    // 3) 达到 max_total：进 FIFO 等待队列。
    EmitCounter(sink, "pg.pool.acquire_waits");
    auto waiter = std::make_shared<Impl::Waiter>();
    impl.waiters.push_back(waiter);
    auto waited = co_await waiter->event.Wait(timeout.token());
    if (!waited) {
      waiter->cancelled = true;
      auto& waiters = impl.waiters;
      for (auto it = waiters.begin(); it != waiters.end(); ++it) {
        if (it->get() == waiter.get()) {
          waiters.erase(it);
          break;
        }
      }
      const int error = MapDeadlineError(timeout, waited.error());
      timeout.Disarm();
      co_return fail(error);
    }
  }
}

std::size_t Pool::idle() const noexcept { return impl_ ? impl_->idle.size() : 0; }

std::size_t Pool::total() const noexcept { return impl_ ? impl_->total : 0; }

void Pool::Clear() noexcept {
  if (!impl_) return;
  auto& impl = *impl_;
  const std::size_t dropped = impl.idle.size();
  for (auto& entry : impl.idle) entry.conn->Close();
  impl.idle.clear();
  impl.total = impl.total > dropped ? impl.total - dropped : 0;
  if (dropped > 0) EmitCounter(impl.options.sink, "pg.conn.closed", static_cast<double>(dropped));
}

void Pool::Close() noexcept {
  if (!impl_) return;
  auto& impl = *impl_;
  impl.closed = true;
  const std::size_t dropped = impl.idle.size();
  for (auto& entry : impl.idle) entry.conn->Close();
  impl.idle.clear();
  impl.total = impl.total > dropped ? impl.total - dropped : 0;
  if (dropped > 0) EmitCounter(impl.options.sink, "pg.conn.closed", static_cast<double>(dropped));
  if (impl.cooldown_active) {
    impl.cooldown_active = false;
    EmitGauge(impl.options.sink, "pg.pool.cooldown", 0);
  }
  while (!impl.waiters.empty()) {
    std::shared_ptr<Impl::Waiter> waiter = impl.waiters.front();
    impl.waiters.pop_front();
    waiter->cancelled = true;  // 只是唤醒去看 closed 标志，不再交接连接
    waiter->event.Set();
  }
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
