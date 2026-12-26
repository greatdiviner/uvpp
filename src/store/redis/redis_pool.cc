// uvpp - store::redis Pool / Lease implementation (任务书 §11).
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/redis/redis_pool.h>

#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/store/redis/redis_timeout.h>

#include <chrono>
#include <deque>
#include <utility>

namespace uvpp {
namespace store {
namespace redis {

namespace {

void EmitCounter(const std::shared_ptr<metrics::MetricSink>& sink, std::string_view name, double value = 1) {
  if (sink) sink->OnCounter(name, value, {}, {});
}

}  // namespace

struct Pool::Impl {
  struct Idle {
    std::shared_ptr<Connection> conn;
    std::chrono::steady_clock::time_point since;
  };

  /// 一个挂起的 Acquire。释放方 / 建连失败 / Close 只负责 Set() 事件；等待者醒来后
  /// 重新跑整个 Acquire 循环（抢空闲 → 新建 → 继续等），连接不跨手传递。
  struct Waiter {
    Event event;
    bool cancelled = false;
  };

  Loop* loop = nullptr;
  Endpoint endpoint;
  Connection::Options conn_options;
  Connection::DialOptions dial_options;
  PoolOptions options;

  std::deque<Idle> idle;
  std::deque<std::shared_ptr<Waiter>> waiters;
  std::size_t total = 0;
  bool closed = false;

  Impl(Loop* loop_in, Endpoint endpoint_in, Connection::Options conn_in, Connection::DialOptions dial_in,
       PoolOptions options_in)
      : loop(loop_in),
        endpoint(endpoint_in),
        conn_options(std::move(conn_in)),
        dial_options(std::move(dial_in)),
        options(options_in) {}
};

// ---------------------------------------------------------------------------
// Lease
// ---------------------------------------------------------------------------

Lease::Lease(Lease&& other) noexcept : pool_(std::move(other.pool_)), conn_(std::move(other.conn_)) {}

Lease& Lease::operator=(Lease&& other) noexcept {
  if (this != &other) {
    Release();
    pool_ = std::move(other.pool_);
    conn_ = std::move(other.conn_);
  }
  return *this;
}

Lease::~Lease() { Release(); }

void Lease::Release() noexcept {
  if (!conn_) return;
  std::shared_ptr<Pool> pool = std::move(pool_);
  std::shared_ptr<Connection> conn = std::move(conn_);
  if (pool) pool->Return(std::move(conn));
}

// ---------------------------------------------------------------------------
// Pool
// ---------------------------------------------------------------------------

Pool::Pool(Loop* loop, Endpoint endpoint, Connection::Options conn_options, Connection::DialOptions dial_options,
           PoolOptions pool_options)
    : impl_(std::make_unique<Impl>(loop, endpoint, std::move(conn_options), std::move(dial_options), pool_options)) {}

Pool::~Pool() { Close(); }

Result<std::shared_ptr<Pool>> Pool::Create(Loop* loop, Endpoint endpoint, Connection::Options conn_options,
                                           PoolOptions pool_options) {
  Connection::DialOptions dial_options;
  return Create(loop, endpoint, std::move(conn_options), std::move(dial_options), pool_options);
}

Result<std::shared_ptr<Pool>> Pool::Create(Loop* loop, Endpoint endpoint, Connection::Options conn_options,
                                           Connection::DialOptions dial_options, PoolOptions pool_options) {
  if (loop == nullptr || !endpoint.valid()) return Error(UV_EINVAL);
  if (pool_options.max_total == 0) return Error(UV_EINVAL);
  if (pool_options.max_idle > pool_options.max_total) return Error(UV_EINVAL);
  if (pool_options.acquire_timeout.count() < 0 || pool_options.idle_timeout.count() < 0) return Error(UV_EINVAL);
  if (conn_options.db < 0 || conn_options.command_timeout.count() < 0) return Error(UV_EINVAL);
  std::shared_ptr<Pool> pool(new Pool(loop, endpoint, std::move(conn_options), std::move(dial_options), pool_options));
  return Result<std::shared_ptr<Pool>>(std::move(pool));
}

int Pool::MapDeadline(int error, bool expired) const noexcept {
  if (error == UV_ECANCELED && expired) return UV_ETIMEDOUT;
  return error;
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
    EmitCounter(impl.options.sink, "redis.conn.discarded");
    EmitCounter(impl.options.sink, "redis.conn.closed");
    if (impl.total > 0) --impl.total;
    WakeOne();
    return;
  }
  impl.idle.push_back(Impl::Idle{std::move(conn), std::chrono::steady_clock::now()});
  WakeOne();
}

Task<Result<Lease>> Pool::Acquire(CancelToken token) {
  std::shared_ptr<Pool> self = shared_from_this();
  auto& impl = *impl_;
  if (impl.closed) co_return Error(UV_EBUSY);

  auto armed = Timeout::Arm(impl.loop, token, impl.options.acquire_timeout);
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);

  bool validation_retried = false;
  for (;;) {
    if (impl.closed) {
      timeout.Disarm();
      co_return Error(UV_EBUSY);
    }
    if (timeout.token().cancelled()) {
      const int error = MapDeadline(UV_ECANCELED, timeout.expired());
      timeout.Disarm();
      co_return Error(error);
    }

    // 1. 复用空闲连接。
    bool retake = false;
    while (!impl.idle.empty()) {
      Impl::Idle entry = std::move(impl.idle.front());
      impl.idle.pop_front();
      const auto now = std::chrono::steady_clock::now();
      const bool stale = !entry.conn->healthy() ||
                         (impl.options.idle_timeout.count() > 0 && now - entry.since >= impl.options.idle_timeout);
      if (stale) {
        entry.conn->Close();
        EmitCounter(impl.options.sink, "redis.conn.discarded");
        EmitCounter(impl.options.sink, "redis.conn.closed");
        if (impl.total > 0) --impl.total;
        WakeOne();
        continue;
      }
      if (impl.options.validate_on_acquire) {
        Command ping = Command::Of({"PING"});
        auto reply = co_await entry.conn->Execute(ping, timeout.token());
        int failure = 0;
        if (!reply) {
          failure = MapDeadline(reply.error(), timeout.expired());
        } else if (!reply->Is("PONG")) {
          failure = UV_EPROTO;
        }
        if (failure != 0) {
          if (entry.conn->healthy()) entry.conn->Poison();
          entry.conn->Close();
          EmitCounter(impl.options.sink, "redis.conn.discarded");
          EmitCounter(impl.options.sink, "redis.conn.closed");
          if (impl.total > 0) --impl.total;
          WakeOne();
          if (validation_retried) {
            timeout.Disarm();
            co_return Error(failure);
          }
          validation_retried = true;
          retake = true;
          break;
        }
      }
      timeout.Disarm();
      co_return Result<Lease>(Lease(std::move(self), std::move(entry.conn)));
    }
    if (retake) continue;

    // 2. 新建连接（同一 Acquire 预算覆盖拨号 + 握手）。
    if (impl.total < impl.options.max_total) {
      ++impl.total;
      Connection::Options conn_options = impl.conn_options;
      Connection::DialOptions dial_options = impl.dial_options;
      Endpoint endpoint = impl.endpoint;
      Loop* loop = impl.loop;
      auto dialed = co_await Connection::Dial(loop, endpoint, std::move(conn_options), dial_options, timeout.token());
      if (!dialed) {
        const int error = MapDeadline(dialed.error(), timeout.expired());
        EmitCounter(impl.options.sink, "redis.conn.failed");
        if (impl.total > 0) --impl.total;
        WakeOne();
        timeout.Disarm();
        co_return Error(error);
      }
      auto handshaken = co_await (*dialed)->Handshake(timeout.token());
      if (!handshaken) {
        const int error = MapDeadline(handshaken.error(), timeout.expired());
        (*dialed)->Close();
        EmitCounter(impl.options.sink, "redis.conn.failed");
        EmitCounter(impl.options.sink, "redis.conn.closed");
        if (impl.total > 0) --impl.total;
        WakeOne();
        timeout.Disarm();
        co_return Error(error);
      }
      timeout.Disarm();
      EmitCounter(impl.options.sink, "redis.conn.created");
      co_return Result<Lease>(Lease(std::move(self), std::move(*dialed)));
    }

    // 3. 达到 max_total：进 FIFO 等待队列。
    EmitCounter(impl.options.sink, "redis.pool.acquire_waits");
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
      const int error = MapDeadline(waited.error(), timeout.expired());
      if (timeout.expired()) EmitCounter(impl.options.sink, "redis.pool.acquire_timeouts");
      timeout.Disarm();
      co_return Error(error);
    }
  }
}

std::size_t Pool::idle() const noexcept { return impl_ ? impl_->idle.size() : 0; }

std::size_t Pool::total() const noexcept { return impl_ ? impl_->total : 0; }

void Pool::Clear() noexcept {
  if (!impl_) return;
  auto& impl = *impl_;
  for (auto& entry : impl.idle) entry.conn->Close();
  const std::size_t dropped = impl.idle.size();
  if (dropped > 0) EmitCounter(impl.options.sink, "redis.conn.closed", static_cast<double>(dropped));
  impl.idle.clear();
  impl.total = impl.total > dropped ? impl.total - dropped : 0;
}

void Pool::Close() noexcept {
  if (!impl_) return;
  auto& impl = *impl_;
  impl.closed = true;
  for (auto& entry : impl.idle) entry.conn->Close();
  const std::size_t dropped = impl.idle.size();
  if (dropped > 0) EmitCounter(impl.options.sink, "redis.conn.closed", static_cast<double>(dropped));
  impl.idle.clear();
  impl.total = impl.total > dropped ? impl.total - dropped : 0;
  while (!impl.waiters.empty()) {
    std::shared_ptr<Impl::Waiter> waiter = impl.waiters.front();
    impl.waiters.pop_front();
    waiter->cancelled = true;  // 不再需要被交接；Set 只负责唤醒看 closed 标志
    waiter->event.Set();
  }
}

}  // namespace redis
}  // namespace store
}  // namespace uvpp
