// uvpp - store::postgres client facade.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_client.h>

#include <uvpp/core/error.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/store/postgres/pg_error.h>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace uvpp {
namespace store {
namespace postgres {

namespace {

/// `Client::Execute` 前后对比的进程级计数快照（事务 / 取消 / 越界 / 逃生通道）。
struct RuntimeCounters {
  std::uint64_t tx_begin = 0;
  std::uint64_t tx_commit = 0;
  std::uint64_t tx_rollback = 0;
  std::uint64_t tx_retries = 0;
  std::uint64_t cancel_sent = 0;
  std::uint64_t cancel_timeout = 0;
  std::uint64_t oob_access = 0;
  std::uint64_t raw_fallback = 0;
};

RuntimeCounters SnapshotCounters() noexcept {
  RuntimeCounters counters;
  counters.tx_begin = TxBeginCount();
  counters.tx_commit = TxCommitCount();
  counters.tx_rollback = TxRollbackCount();
  counters.tx_retries = TxRetryCount();
  counters.cancel_sent = CancelSentCount();
  counters.cancel_timeout = CancelTimeoutCount();
  counters.oob_access = OobAccessCount();
  counters.raw_fallback = RawFallbackCount();
  return counters;
}

/// 把「本 client 生命周期内累计」的进程级计数增量上报成 counter（无标签）。
/// `pg.decode.raw_fallback` 的 `oid` 标签在进程级计数里没有维度，这里只报总数。
void EmitCounterDeltas(const std::shared_ptr<metrics::MetricSink>& sink,
                       const RuntimeCounters& before, const RuntimeCounters& after) {
  if (!sink) return;
  auto emit = [&sink](const char* name, std::uint64_t now, std::uint64_t then) {
    if (now > then) sink->OnCounter(name, static_cast<double>(now - then), {}, {});
  };
  emit("pg.tx.begin", after.tx_begin, before.tx_begin);
  emit("pg.tx.commit", after.tx_commit, before.tx_commit);
  emit("pg.tx.rollback", after.tx_rollback, before.tx_rollback);
  emit("pg.tx.retries", after.tx_retries, before.tx_retries);
  emit("pg.cancel.sent", after.cancel_sent, before.cancel_sent);
  emit("pg.cancel.timeout", after.cancel_timeout, before.cancel_timeout);
  emit("pg.result.oob_access", after.oob_access, before.oob_access);
  emit("pg.decode.raw_fallback", after.raw_fallback, before.raw_fallback);
}

void EmitPoolGauges(const std::shared_ptr<metrics::MetricSink>& sink, const Pool& pool) {
  if (!sink) return;
  sink->OnGauge("pg.pool.idle", static_cast<double>(pool.idle()), {}, {});
  sink->OnGauge("pg.pool.total", static_cast<double>(pool.total()), {}, {});
}

/// `use_server_side_timeout`：在 `conn.options` 末尾追加 `-c statement_timeout=<ms>`。
/// 已有 `statement_timeout` 时不动（尊重调用方显式写的值）。
std::string WithServerSideTimeout(std::string options, std::chrono::milliseconds command_timeout) {
  if (options.find("statement_timeout") != std::string::npos) return options;
  if (!options.empty()) options.push_back(' ');
  options += "-c statement_timeout=";
  options += std::to_string(command_timeout.count() > 0 ? command_timeout.count() : 0);
  return options;
}

}  // namespace

struct Client::Impl {
  Loop* loop = nullptr;
  ClientOptions options;
  std::shared_ptr<Pool> pool;
  /// 上一次上报时的进程级计数快照；`Execute` 结束时上报它与当前值之差。
  RuntimeCounters reported{};
};

Client::Client(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Client::~Client() { Close(); }

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, ClientOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.use_server_side_timeout) {
    options.conn.options = WithServerSideTimeout(std::move(options.conn.options),
                                                   options.conn.command_timeout);
  }
  if (!options.pool.sink) options.pool.sink = options.sink;
  auto pool = Pool::Create(loop, options.conn, options.pool);
  if (!pool) return Error(pool.error());
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->options = std::move(options);
  impl->pool = std::move(pool.value());
  impl->reported = SnapshotCounters();
  return Result<std::shared_ptr<Client>>(std::shared_ptr<Client>(new Client(std::move(impl))));
}

Loop* Client::loop() const noexcept { return impl_ ? impl_->loop : nullptr; }

const ClientOptions& Client::options() const noexcept {
  static const ClientOptions kEmpty;
  return impl_ ? impl_->options : kEmpty;
}

Pool& Client::pool() { return *impl_->pool; }

std::size_t Client::idle() const noexcept { return impl_ && impl_->pool ? impl_->pool->idle() : 0; }

std::size_t Client::total() const noexcept {
  return impl_ && impl_->pool ? impl_->pool->total() : 0;
}

Task<Result<QueryResult>> Client::Execute(const Query& query, CancelToken token) {
  if (!impl_) co_return Error(UV_ENOTSUP);
  auto& impl = *impl_;
  const std::shared_ptr<metrics::MetricSink> sink = impl.options.sink;
  const auto started = std::chrono::steady_clock::now();
  auto elapsed_us = [&started]() {
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started)
        .count();
  };
  // 进程级计数（事务 / 取消 / 越界 / 逃生通道）自上次上报以来的增量并推进基线：
  // 通过 `Acquire()` / `pool()` 产生的事务计数也会在下一次 `Execute` 里报出。
  auto flush_counter_deltas = [&impl, &sink]() {
    const RuntimeCounters now = SnapshotCounters();
    EmitCounterDeltas(sink, impl.reported, now);
    impl.reported = now;
  };

  auto acquired = co_await impl.pool->Acquire(token);
  if (!acquired) {
    if (sink) {
      sink->OnCounter("pg.query.total", 1.0, {}, {});
      sink->OnCounter("pg.query.errors", 1.0, "sqlstate_class=local", {});
      sink->OnHistogram("pg.query.latency_us", elapsed_us(), {}, "us");
    }
    EmitPoolGauges(sink, *impl.pool);
    flush_counter_deltas();
    co_return Error(acquired.error());
  }

  Lease lease = std::move(acquired.value());
  auto executed = co_await lease.conn().Execute(query, token);
  // `last_sql_error()` 必须在 `Release()` 之前快照：归还路径成功执行 ROLLBACK 会清零它。
  const std::string sqlstate(lease.conn().last_sql_error().SqlState());
  std::size_t rows = 0;
  std::uint64_t affected = 0;
  bool command_result = false;
  if (executed && !executed.value().empty()) {
    const ResultSet& first = executed.value().At(0);
    rows = first.rows();
    affected = first.affected_rows();
    command_result = first.is_command();
  }
  int error = executed ? 0 : executed.error();
  auto released = co_await lease.Release();
  if (error == 0 && !released) error = released.error();

  const double latency_us = elapsed_us();
  if (sink) {
    sink->OnCounter("pg.query.total", 1.0, {}, {});
    sink->OnHistogram("pg.query.latency_us", latency_us, {}, "us");
    if (error != 0) {
      std::string labels("sqlstate_class=");
      if (!executed && sqlstate.size() >= 2) {
        labels.append(sqlstate.data(), 2);
      } else {
        labels.append("local");  // 传输 / 超时 / 取消 / 连接层错误没有 SQLSTATE
      }
      sink->OnCounter("pg.query.errors", 1.0, labels, {});
    } else if (command_result) {
      sink->OnCounter("pg.query.affected", static_cast<double>(affected), {}, {});
    } else {
      sink->OnCounter("pg.query.rows", static_cast<double>(rows), {}, {});
    }
  }
  EmitPoolGauges(sink, *impl.pool);
  flush_counter_deltas();
  if (error != 0) co_return Error(error);
  co_return std::move(executed.value());
}

Task<Result<Lease>> Client::Acquire(CancelToken token) {
  if (!impl_) co_return Error(UV_ENOTSUP);
  // 按值把 pool 的 shared_ptr 送进帧：调用方的 client 提前销毁也不会悬垂。
  std::shared_ptr<Pool> pool = impl_->pool;
  co_return co_await pool->Acquire(token);
}

void Client::Close() noexcept {
  if (impl_ && impl_->pool) impl_->pool->Close();
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
