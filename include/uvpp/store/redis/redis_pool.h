// uvpp - store::redis Pool / Lease: loop-affine connection pool (任务书 §11).
//
// SPDX-License-Identifier: MIT
//
// One loop, one pool, one endpoint. The pool dials + handshakes new connections
// with the caller-supplied Connection options, bounds total live connections by
// `max_total`, keeps at most `max_idle` healthy ones, and parks excess Acquire
// callers in a FIFO wait queue bounded by `acquire_timeout` and CancelToken.
// The pool knows nothing about slots: the Client maps slot -> endpoint -> Pool.
//
// Thread rules: every method must be called on |loop|'s thread. A Lease returns
// its connection when destroyed (or Release()d); a poisoned/unhealthy connection
// is closed and dropped instead of being returned to the idle list.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/store/redis/redis_connection.h>
#include <uvpp/core/endpoint.h>

#include <chrono>
#include <cstddef>
#include <memory>

namespace uvpp {
class Loop;
namespace store {
namespace redis {

/// Pool 旋钮（任务书 §11）。
struct UVPP_API PoolOptions {
  /// 空闲列表上限；0 表示不保留空闲连接（释放即关闭）。
  std::size_t max_idle = 8;
  /// 存活连接上限（空闲 + 借出 + 建连中）；至少为 1。
  std::size_t max_total = 64;
  /// 一次 Acquire 的总预算（含等待、拨号、握手、校验 PING）；0 = 只受 token 约束。
  std::chrono::milliseconds acquire_timeout{2000};
  /// 空闲超过该时长的连接在下次 Acquire 时销毁；0 = 不限。
  std::chrono::milliseconds idle_timeout{30000};
  /// 为真时，复用空闲连接前先发一次 `PING`，非 `+PONG` 就丢弃并重取（最多重取一次）。
  bool validate_on_acquire = true;
  /// 可选指标出口（为空时所有上报都是空操作，热路径无额外分配）。
  std::shared_ptr<metrics::MetricSink> sink;
};

class Pool;

/// 借出的连接凭证。不可拷贝、可移动；析构（或 Release()）即归还。
class UVPP_API Lease {
 public:
  Lease() noexcept = default;
  Lease(Lease&& other) noexcept;
  Lease& operator=(Lease&& other) noexcept;
  Lease(const Lease&) = delete;
  Lease& operator=(const Lease&) = delete;
  ~Lease();

  /// 提前归还（幂等）；归还后 conn()/operator-> 不可再用。
  void Release() noexcept;

  Connection& conn() const noexcept { return *conn_; }
  Connection* operator->() const noexcept { return conn_.get(); }
  Connection& operator*() const noexcept { return *conn_; }
  explicit operator bool() const noexcept { return static_cast<bool>(conn_); }

 private:
  friend class Pool;
  Lease(std::shared_ptr<Pool> pool, std::shared_ptr<Connection> conn) noexcept
      : pool_(std::move(pool)), conn_(std::move(conn)) {}

  std::shared_ptr<Pool> pool_;
  std::shared_ptr<Connection> conn_;
};

class UVPP_API Pool final : public std::enable_shared_from_this<Pool> {
 public:
  struct Impl;

  /// 4 参版本等价于传默认 `Connection::DialOptions{}`（明文 TCP）。
  static Result<std::shared_ptr<Pool>> Create(Loop* loop, Endpoint endpoint, Connection::Options conn_options,
                                              PoolOptions pool_options);
  /// 带 TLS / 拨号预算的完整版本；pool 建连时 `Dial + Handshake` 共用一次 Acquire 预算。
  static Result<std::shared_ptr<Pool>> Create(Loop* loop, Endpoint endpoint, Connection::Options conn_options,
                                              Connection::DialOptions dial_options, PoolOptions pool_options);

  ~Pool();
  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;

  /// 取一条连接：优先复用空闲（按 `idle_timeout` 淘汰，`validate_on_acquire` 时 PING 校验），
  /// 其次在 `total < max_total` 新建（拨号 + 握手），否则进入 FIFO 等待。
  /// 超 `acquire_timeout` 返回 `UV_ETIMEDOUT`；token 取消返回 `UV_ECANCELED`；Close 后 `UV_EBUSY`。
  Task<Result<Lease>> Acquire(CancelToken token = {});

  /// 当前空闲连接数 / 存活连接数（空闲 + 借出 + 建连中）。
  std::size_t idle() const noexcept;
  std::size_t total() const noexcept;

  /// 丢弃全部空闲连接（slot 表清空时调用）；借出的连接在归还时销毁。
  void Clear() noexcept;

  /// 关闭池：丢弃空闲连接，唤醒所有等待者（它们得到 `UV_EBUSY`）；幂等。
  void Close() noexcept;

 private:
  friend class Lease;
  Pool(Loop* loop, Endpoint endpoint, Connection::Options conn_options, Connection::DialOptions dial_options,
       PoolOptions pool_options);

  /// Lease 归还路径（Lease 析构 / Release 调用）。
  void Return(std::shared_ptr<Connection> conn) noexcept;

  // 以下 helper 只在 loop 线程调用。
  void WakeOne() noexcept;
  int MapDeadline(int error, bool expired) const noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace redis
}  // namespace store
}  // namespace uvpp
