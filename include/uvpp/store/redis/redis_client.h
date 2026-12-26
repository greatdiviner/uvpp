// uvpp - store::redis Client: top-level facade over Pool + slot cache + redirects
// + metrics (任务书 §15/§16/§17).
//
// Ownership: one Client owns one Pool (one endpoint, loop-affine), one shared
// SlotCache and a DirectDialer used for MOVED/ASK replay when no caller dialer
// is supplied. Concurrency comes from the pool; each Execute/Pipeline borrows
// one lease for the duration of the call and returns it immediately after.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/store/redis/redis_connection.h>
#include <uvpp/store/redis/redis_pool.h>
#include <uvpp/transport/endpoint.h>

#include <cstddef>
#include <memory>
#include <span>

namespace uvpp {
class Loop;
namespace store {
namespace redis {

/// Client 的全部旋钮：连接、拨号、池、pipeline 与可选指标出口。
struct UVPP_API ClientOptions {
  Connection::Options conn{};
  Connection::DialOptions dial{};
  PoolOptions pool{};
  PipelineOptions pipeline{};
  /// 非空时上报 redis.* 指标；为空时热路径无额外分配。
  std::shared_ptr<metrics::MetricSink> sink;
};

class UVPP_API Client final : public std::enable_shared_from_this<Client> {
 public:
  /// 校验 loop/endpoint 及 Pool 约束（非法返回 UV_EINVAL）。
  static Result<std::shared_ptr<Client>> Create(Loop* loop, Endpoint endpoint, ClientOptions options = {});

  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  /// 单条命令：从池借一条连接执行，结束后归还。超时/取消/传输错误返回负错误码。
  Task<Result<Reply>> Execute(const Command& command, CancelToken token = {});

  /// 一批命令（单连接 pipeline）：按条重定向、共享 slot 缓存，结束后归还租约。
  Task<Result<BatchResult>> Pipeline(std::span<const Command> commands, CancelToken token = {});
  /// 与 Pipeline 相同，供 PCDN RedisExecutor 适配层/调用方使用的别名。
  Task<Result<BatchResult>> Run(std::span<const Command> commands, CancelToken token = {}) {
    return Pipeline(commands, token);
  }

  std::shared_ptr<Pool> pool() const noexcept { return pool_; }
  std::shared_ptr<SlotCache> slots() const noexcept { return slots_; }
  const ClientOptions& options() const noexcept { return options_; }
  Endpoint endpoint() const noexcept { return endpoint_; }
  std::size_t idle() const noexcept { return pool_ ? pool_->idle() : 0; }
  std::size_t total() const noexcept { return pool_ ? pool_->total() : 0; }
  void Close() noexcept;

 private:
  Client(Loop* loop, Endpoint endpoint, ClientOptions options, std::shared_ptr<Pool> pool,
         std::shared_ptr<SlotCache> slots, std::unique_ptr<DirectDialer> owned_dialer);

  Loop* loop_ = nullptr;
  Endpoint endpoint_;
  ClientOptions options_;
  std::shared_ptr<Pool> pool_;
  std::shared_ptr<SlotCache> slots_;
  std::unique_ptr<DirectDialer> owned_dialer_;
  PipelineOptions pipeline_options_;
};

}  // namespace redis
}  // namespace store
}  // namespace uvpp
