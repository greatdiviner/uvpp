// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file postgres/pg_client.h
/// @brief 门面：端点 + 池 + 配置 + 指标，一次配置到处复用。
///
/// v1 只支持**单写端点**，不做读写分离（`PLAN-POSTGRES` §6 的"不做"清单）；
/// 多端点、路由、故障转移都留给上层。

#include <memory>
#include <string>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/store/postgres/pg_connection.h>
#include <uvpp/store/postgres/pg_param.h>
#include <uvpp/store/postgres/pg_pool.h>
#include <uvpp/store/postgres/pg_result.h>

namespace uvpp {
namespace store {
namespace postgres {

struct ClientOptions {
  ConnectionOptions conn{};
  PoolOptions pool{};
  /// 非空时上报 `pg.query.*` / `pg.pool.idle|total` 与进程级计数增量；`Create` 会把它
  /// 同步给 `pool.sink`（若 `pool.sink` 为空），于是池级计数也上报。
  std::shared_ptr<metrics::MetricSink> sink;
  /// 为真时在 `conn.options` 末尾追加 `-c statement_timeout=<command_timeout 毫秒数>`
  /// （服务端也会中断，二者取小；`conn.options` 里已有 `statement_timeout` 则不再追加）。
  bool use_server_side_timeout = false;
};

class UVPP_API Client final : public std::enable_shared_from_this<Client> {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options);

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  ~Client();

  Loop* loop() const noexcept;
  const ClientOptions& options() const noexcept;
  Pool& pool();
  /// 池占用（透传 `Pool::idle()` / `Pool::total()`；只在池的 loop 线程上读）。
  std::size_t idle() const noexcept;
  std::size_t total() const noexcept;

  /// 借一条连接执行一条语句（内部 `Acquire` → `Execute` → `Release`）。
  ///
  /// 指标（`ClientOptions::sink` 非空时，每次调用都上报）：
  /// `pg.query.total`、`pg.query.latency_us`（histogram，us），失败时
  /// `pg.query.errors`（标签 `sqlstate_class=<SQLSTATE 前两位>`，非 SQL 错误为 `local`），
  /// 成功时 `pg.query.rows` / `pg.query.affected`；随后上报 `pg.pool.idle` / `pg.pool.total`
  /// gauge，以及本次调用期间进程级计数（`pg.tx.begin` / `pg.tx.commit` / `pg.tx.rollback` /
  /// `pg.tx.retries`、`pg.cancel.sent` / `pg.cancel.timeout`、`pg.result.oob_access`、
  /// `pg.decode.raw_fallback`，无标签）的增量。池级计数（`pg.conn.*` / `pg.pool.acquire_*` /
  /// `pg.pool.cooldown`）由 `Pool` 自己上报（`PoolOptions::sink` 由 `Create` 自动继承）。
  Task<Result<QueryResult>> Execute(const Query& query, CancelToken token = {});
  Task<Result<Lease>> Acquire(CancelToken token = {});

  /// 关闭池（幂等）；析构同样调用。
  void Close() noexcept;

 private:
  struct Impl;
  explicit Client(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
