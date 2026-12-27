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
  /// 为真时额外下发 `statement_timeout`（服务端也会中断，二者取小）。
  bool use_server_side_timeout = false;
  std::shared_ptr<metrics::MetricSink> sink;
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

  /// 借一条连接执行一条语句（内部 `Acquire` + `Release`）。
  Task<Result<QueryResult>> Execute(const Query& query, CancelToken token = {});
  Task<Result<Lease>> Acquire(CancelToken token = {});

  void Close() noexcept;

 private:
  struct Impl;
  explicit Client(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
