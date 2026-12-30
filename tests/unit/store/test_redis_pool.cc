// Tests for store::redis Pool / Lease (任务书 §11、§18.6).
//
// A real loopback TCP fake Redis server accepts many connections; each client
// command chunk gets a simple canned reply (PING -> +PONG or, when configured,
// +NOTPONG once/all; anything else -> +OK). Pool is loop-affine; all lease and
// pool operations run inside loop coroutines, the test thread only reads the
// result snapshot after the done flag (release/acquire ordering).
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uv.h>

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/store/redis/redis_pool.h>
#include <uvpp/transport/tcp_stream.h>

#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpStream;
using uvpp::CancelSource;
using uvpp::SleepFor;
using uvpp::store::redis::Command;
using uvpp::store::redis::Connection;
using uvpp::store::redis::Lease;
using uvpp::store::redis::Pool;
using uvpp::store::redis::PoolOptions;
using uvpp_test::Cell;

/// Multi-connection fake Redis over loopback TCP.
struct FakeServer {
  Loop* loop = nullptr;
  std::shared_ptr<Tcp> listener;
  Endpoint bound;
  std::vector<std::shared_ptr<uvpp::Stream>> streams;  // loop-thread only
  std::deque<std::string> replies;
  bool reject_pings = false;        ///< PING -> +NOTPONG
  bool reject_first_ping = false;   ///< 仅第一次 PING -> +NOTPONG
  bool rejected_once = false;
  int accepts = 0;                  ///< loop-thread only（读侧用 done 同步）
  int closed_peers = 0;

  explicit FakeServer(Loop* loop_in) : loop(loop_in) {}

  bool Start() {
    int create_error = 0;
    listener = Tcp::Create(loop, &create_error);
    if (!listener) return false;
    bool ok = false;
    loop->RunInLoopSync([&]() {
      if (listener->Bind(Endpoint::AnyIpv4(0)) != 0) return;
      bound = listener->Local();
      if (!bound.valid()) return;
      const int rc = listener->Listen(64, [this](int status, std::shared_ptr<Tcp> connection) {
        if (status != 0 || !connection) return;
        ++accepts;
        auto stream = TcpStream::Create(std::move(connection));
        if (!stream) return;
        streams.push_back(stream);
        UVPP_GO(loop, Serve(stream));
      });
      ok = rc == 0;
    });
    return ok;
  }

  Task<void> Serve(std::shared_ptr<uvpp::Stream> stream) {
    for (;;) {
      auto chunk = co_await stream->Read();
      if (!chunk) break;
      if (chunk->empty()) continue;
      std::string reply;
      if (chunk->find("PING") != std::string::npos) {
        if (reject_pings) {
          reply = "+NOTPONG\r\n";
        } else if (reject_first_ping && !rejected_once) {
          rejected_once = true;
          reply = "+NOTPONG\r\n";
        } else {
          reply = "+PONG\r\n";
        }
      } else if (!replies.empty()) {
        reply = std::move(replies.front());
        replies.pop_front();
      } else {
        reply = "+OK\r\n";
      }
      auto written = co_await stream->Write(reply);
      if (!written) break;
    }
    ++closed_peers;
  }

  void Shutdown() {
    loop->RunInLoopSync([&]() {
      if (listener) listener->Close();
      for (auto& stream : streams) stream->Close();
      streams.clear();
    });
  }
};

struct Snap {
  int e1 = -9999;
  int e2 = -9999;
  int e3 = -9999;
  int waiter_error = -9999;
  bool waiter_done = false;
  bool waiter_done_while_held = true;
  std::size_t total1 = 9999;
  std::size_t idle1 = 9999;
  std::size_t total_mid = 9999;
  std::size_t idle_mid = 9999;
  std::size_t total_end = 9999;
  std::size_t idle_end = 9999;
  std::size_t idle_after_clear = 9999;
  std::size_t total_after_clear = 9999;
  bool reply_ok = false;
  std::string reply_text;
  int after_close = 0;
};

Task<void> WaiterAcquire(std::shared_ptr<Pool> pool, Snap* snap, Cell<bool>* waiter_done) {
  auto lease = co_await pool->Acquire();
  snap->waiter_error = lease ? 0 : lease.error();
  if (lease) lease->Release();
  snap->waiter_done = true;
  *waiter_done = true;
  co_return;
}

Task<void> WaiterCancel(std::shared_ptr<Pool> pool, Snap* snap, Cell<bool>* waiter_done, uvpp::CancelToken token) {
  auto lease = co_await pool->Acquire(token);
  snap->waiter_error = lease ? 0 : lease.error();
  if (lease) lease->Release();
  snap->waiter_done = true;
  *waiter_done = true;
  co_return;
}

/// 每个测试一个通用的 run helper：在 loop 线程里 Create pool 并跑 Flow。
struct Result {
  int create_error = 0;
  std::shared_ptr<Pool> pool;
  Cell<bool> ready{false};
  Cell<bool> done{false};
};

PoolOptions BaseOptions() {
  PoolOptions options;
  options.max_idle = 2;
  options.max_total = 2;
  options.acquire_timeout = 500ms;
  options.idle_timeout = 0ms;
  options.validate_on_acquire = false;
  return options;
}

Connection::Options ConnOptions() {
  Connection::Options options;
  options.client_name.clear();
  options.command_timeout = 300ms;
  return options;
}

// §18.6-1：max_total 达到后第 N+1 次 Acquire 进入等待；归还后可继续。
UVPP_TEST(redis_pool, acquire_waits_at_max_total_until_lease_returned) {
  LoopThread thread("uvpp.redis.pool1");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  CHECK_TRUE(server.Start());
  Result result;
  Snap snap;
  Cell<bool> waiter_done{false};
  auto options = BaseOptions();
  options.max_total = 1;
  options.max_idle = 1;
  options.acquire_timeout = 1000ms;
  thread.loop()->RunInLoopSync([&]() {
    auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
    result.create_error = pool ? 0 : pool.error();
    if (pool) result.pool = *pool;
    result.ready = true;
  });
  CHECK_EQ(result.create_error, 0);
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    auto l1 = co_await result.pool->Acquire();
    snap.e1 = l1 ? 0 : l1.error();
    if (!l1) { result.done = true; co_return; }
    snap.total1 = result.pool->total();
    snap.idle1 = result.pool->idle();
    UVPP_GO(thread.loop(), WaiterAcquire(result.pool, &snap, &waiter_done));
    co_await SleepFor(25ms);
    snap.waiter_done_while_held = waiter_done.get();
    snap.total_mid = result.pool->total();
    snap.idle_mid = result.pool->idle();
    l1->Release();
    co_await SleepFor(25ms);
    snap.total_end = result.pool->total();
    snap.idle_end = result.pool->idle();
    result.done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.get(); }, 5s));
  snap.waiter_done = waiter_done.get();
  CHECK_EQ(snap.e1, 0);
  CHECK_TRUE(snap.waiter_done);
  CHECK_EQ(snap.waiter_error, 0);
  CHECK_TRUE(!snap.waiter_done_while_held);
  CHECK_EQ(snap.total1, std::size_t{1});
  CHECK_EQ(snap.idle1, std::size_t{0});
  CHECK_EQ(snap.total_mid, std::size_t{1});
  CHECK_EQ(snap.idle_mid, std::size_t{0});
  CHECK_EQ(snap.total_end, std::size_t{1});
  CHECK_EQ(snap.idle_end, std::size_t{1});
  CHECK_EQ(server.accepts, 1);  // 等待者复用了归还的同一条连接
  thread.loop()->RunInLoopSync([&]() { result.pool->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

// §18.6-2：等待超 acquire_timeout 返回 UV_ETIMEDOUT。
UVPP_TEST(redis_pool, acquire_times_out_when_all_connections_are_busy) {
  LoopThread thread("uvpp.redis.pool2");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  CHECK_TRUE(server.Start());
  Result result;
  Snap snap;
  auto options = BaseOptions();
  options.max_total = 1;
  options.max_idle = 1;
  options.acquire_timeout = 30ms;
  thread.loop()->RunInLoopSync([&]() {
    auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
    result.create_error = pool ? 0 : pool.error();
    if (pool) result.pool = *pool;
  });
  CHECK_EQ(result.create_error, 0);
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    auto l1 = co_await result.pool->Acquire();
    snap.e1 = l1 ? 0 : l1.error();
    if (l1) {
      auto l2 = co_await result.pool->Acquire();
      snap.e2 = l2 ? 0 : l2.error();
      l1->Release();
    }
    snap.total_end = result.pool->total();
    snap.idle_end = result.pool->idle();
    result.done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.get(); }, 5s));
  CHECK_EQ(snap.e1, 0);
  CHECK_EQ(snap.e2, UV_ETIMEDOUT);
  CHECK_EQ(snap.total_end, std::size_t{1});
  CHECK_EQ(snap.idle_end, std::size_t{1});
  thread.loop()->RunInLoopSync([&]() { result.pool->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

// §18.6-3：CancelToken 取消等待立刻返回 UV_ECANCELED。
UVPP_TEST(redis_pool, acquire_cancel_token_returns_ecanceled) {
  LoopThread thread("uvpp.redis.pool3");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  CHECK_TRUE(server.Start());
  Result result;
  Snap snap;
  Cell<bool> waiter_done{false};
  auto options = BaseOptions();
  options.max_total = 1;
  options.max_idle = 1;
  options.acquire_timeout = 5000ms;
  thread.loop()->RunInLoopSync([&]() {
    auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
    result.create_error = pool ? 0 : pool.error();
    if (pool) result.pool = *pool;
  });
  CHECK_EQ(result.create_error, 0);
  auto source = std::make_shared<CancelSource>(thread.loop());
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    auto l1 = co_await result.pool->Acquire();
    snap.e1 = l1 ? 0 : l1.error();
    if (!l1) { result.done = true; co_return; }
    UVPP_GO(thread.loop(), WaiterCancel(result.pool, &snap, &waiter_done, source->Token()));
    co_await SleepFor(25ms);
    source->Cancel();
    co_await SleepFor(25ms);
    snap.total_end = result.pool->total();
    snap.idle_end = result.pool->idle();
    l1->Release();
    result.done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.get(); }, 5s));
  CHECK_EQ(snap.e1, 0);
  CHECK_TRUE(waiter_done.get());
  CHECK_EQ(snap.waiter_error, UV_ECANCELED);
  // 被取消的等待者没有吃掉槽位，也没有伪造空闲连接。
  snap.idle_end = result.pool->idle();
  CHECK_EQ(snap.idle_end, std::size_t{1});
  thread.loop()->RunInLoopSync([&]() { result.pool->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

// §18.6-4：Lease 析构归还；poisoned 归还时被销毁（total 下降）。
UVPP_TEST(redis_pool, lease_return_and_poisoned_lease_is_destroyed) {
  LoopThread thread("uvpp.redis.pool4");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  CHECK_TRUE(server.Start());
  Result result;
  Snap snap;
  auto options = BaseOptions();
  thread.loop()->RunInLoopSync([&]() {
    auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
    result.create_error = pool ? 0 : pool.error();
    if (pool) result.pool = *pool;
  });
  CHECK_EQ(result.create_error, 0);
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    {
      auto l1 = co_await result.pool->Acquire();
      snap.e1 = l1 ? 0 : l1.error();
      if (l1) {
        Command set = Command::Of({"SET", "k", "v"});
        auto reply = co_await (*l1)->Execute(set);
        snap.reply_ok = reply && reply->IsOk();
        snap.reply_text.assign(reply ? reply->View() : std::string_view());
      }
    }  // 析构归还
    snap.total_mid = result.pool->total();
    snap.idle_mid = result.pool->idle();
    {
      auto l2 = co_await result.pool->Acquire();
      snap.e2 = l2 ? 0 : l2.error();
      if (l2) (*l2)->Poison();
    }  // poisoned 归还 → 销毁
    snap.total_end = result.pool->total();
    snap.idle_end = result.pool->idle();
    result.done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.get(); }, 5s));
  CHECK_EQ(snap.e1, 0);
  CHECK_EQ(snap.e2, 0);
  CHECK_TRUE(snap.reply_ok);
  CHECK_EQ(snap.reply_text, std::string("OK"));
  CHECK_EQ(snap.total_mid, std::size_t{1});
  CHECK_EQ(snap.idle_mid, std::size_t{1});
  CHECK_EQ(snap.total_end, std::size_t{0});
  CHECK_EQ(snap.idle_end, std::size_t{0});
  CHECK_EQ(server.accepts, 1);
  thread.loop()->RunInLoopSync([&]() { result.pool->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

// §18.6-5：validate_on_acquire 为真且 PING 返回非 PONG 时，丢弃该连接并重取一次。
UVPP_TEST(redis_pool, validate_on_acquire_retries_once_when_ping_not_pong) {
  LoopThread thread("uvpp.redis.pool5");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  server.reject_first_ping = true;
  CHECK_TRUE(server.Start());
  Result result;
  Snap snap;
  auto options = BaseOptions();
  options.validate_on_acquire = true;
  thread.loop()->RunInLoopSync([&]() {
    auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
    result.create_error = pool ? 0 : pool.error();
    if (pool) result.pool = *pool;
  });
  CHECK_EQ(result.create_error, 0);
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    {
      auto l1 = co_await result.pool->Acquire();
      snap.e1 = l1 ? 0 : l1.error();
    }  // 归还 → idle 1
    auto l2 = co_await result.pool->Acquire();  // PING -> +NOTPONG → 丢弃 → 重取（新建）成功
    snap.e2 = l2 ? 0 : l2.error();
    snap.total_end = result.pool->total();
    snap.idle_end = result.pool->idle();
    if (l2) l2->Release();
    result.done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.get(); }, 5s));
  CHECK_EQ(snap.e1, 0);
  CHECK_EQ(snap.e2, 0);
  CHECK_EQ(snap.total_end, std::size_t{1});
  CHECK_EQ(snap.idle_end, std::size_t{0});
  CHECK_EQ(server.accepts, 2);  // 丢弃旧连接后重取一次新建了一条
  thread.loop()->RunInLoopSync([&]() { result.pool->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

// §18.6-5（补）：重取一次仍失败 → 返回错误，不再无限重试。
UVPP_TEST(redis_pool, validate_on_acquire_gives_up_after_one_retry) {
  LoopThread thread("uvpp.redis.pool5b");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  server.reject_pings = true;
  CHECK_TRUE(server.Start());
  Result result;
  Snap snap;
  auto options = BaseOptions();
  options.validate_on_acquire = true;
  thread.loop()->RunInLoopSync([&]() {
    auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
    result.create_error = pool ? 0 : pool.error();
    if (pool) result.pool = *pool;
  });
  CHECK_EQ(result.create_error, 0);
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    {
      auto l1 = co_await result.pool->Acquire();
      auto l2 = co_await result.pool->Acquire();
      snap.e1 = (l1 && l2) ? 0 : -1;
    }  // 两条都归还 → idle 2
    auto l3 = co_await result.pool->Acquire();  // 第一条 PING 失败丢弃；重取第二条仍失败 → UV_EPROTO
    snap.e2 = l3 ? 0 : l3.error();
    snap.total_end = result.pool->total();
    snap.idle_end = result.pool->idle();
    if (l3) l3->Release();
    result.done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.get(); }, 5s));
  CHECK_EQ(snap.e1, 0);
  CHECK_EQ(snap.e2, UV_EPROTO);
  CHECK_EQ(snap.total_end, std::size_t{0});
  CHECK_EQ(snap.idle_end, std::size_t{0});
  thread.loop()->RunInLoopSync([&]() { result.pool->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

// §18.6-6：空闲超 idle_timeout 的连接下次 acquire 时被销毁。
UVPP_TEST(redis_pool, idle_timeout_destroys_stale_connection_on_next_acquire) {
  LoopThread thread("uvpp.redis.pool6");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  CHECK_TRUE(server.Start());
  Result result;
  Snap snap;
  auto options = BaseOptions();
  options.idle_timeout = 30ms;
  thread.loop()->RunInLoopSync([&]() {
    auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
    result.create_error = pool ? 0 : pool.error();
    if (pool) result.pool = *pool;
  });
  CHECK_EQ(result.create_error, 0);
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    {
      auto l1 = co_await result.pool->Acquire();
      snap.e1 = l1 ? 0 : l1.error();
    }
    snap.idle1 = result.pool->idle();
    co_await SleepFor(70ms);
    auto l2 = co_await result.pool->Acquire();
    snap.e2 = l2 ? 0 : l2.error();
    snap.total_mid = result.pool->total();
    snap.idle_mid = result.pool->idle();
    if (l2) l2->Release();
    result.done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.get(); }, 5s));
  CHECK_EQ(snap.e1, 0);
  CHECK_EQ(snap.idle1, std::size_t{1});
  CHECK_EQ(snap.e2, 0);
  CHECK_EQ(snap.total_mid, std::size_t{1});
  CHECK_EQ(snap.idle_mid, std::size_t{0});
  CHECK_EQ(server.accepts, 2);  // 旧连接被淘汰，新建了一条
  thread.loop()->RunInLoopSync([&]() { result.pool->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

// §18.6-7：Clear() 后 idle() == 0；Close() 后 Acquire 返回 UV_EBUSY。
UVPP_TEST(redis_pool, clear_drops_all_idle_and_close_rejects_acquire) {
  LoopThread thread("uvpp.redis.pool7");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  CHECK_TRUE(server.Start());
  Result result;
  Snap snap;
  auto options = BaseOptions();
  options.max_total = 4;
  options.max_idle = 4;
  thread.loop()->RunInLoopSync([&]() {
    auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
    result.create_error = pool ? 0 : pool.error();
    if (pool) result.pool = *pool;
  });
  CHECK_EQ(result.create_error, 0);
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    {
      auto l1 = co_await result.pool->Acquire();
      auto l2 = co_await result.pool->Acquire();
      auto l3 = co_await result.pool->Acquire();
      snap.e1 = (l1 && l2 && l3) ? 0 : -1;
    }
    snap.total_mid = result.pool->total();
    snap.idle_mid = result.pool->idle();
    result.pool->Clear();
    snap.idle_after_clear = result.pool->idle();
    snap.total_after_clear = result.pool->total();
    auto l4 = co_await result.pool->Acquire();
    snap.e2 = l4 ? 0 : l4.error();
    if (l4) l4->Release();
    result.pool->Close();
    auto l5 = co_await result.pool->Acquire();
    snap.after_close = l5 ? 0 : l5.error();
    result.done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.get(); }, 5s));
  CHECK_EQ(snap.e1, 0);
  CHECK_EQ(snap.total_mid, std::size_t{3});
  CHECK_EQ(snap.idle_mid, std::size_t{3});
  CHECK_EQ(snap.idle_after_clear, std::size_t{0});
  CHECK_EQ(snap.total_after_clear, std::size_t{0});
  CHECK_EQ(snap.e2, 0);
  CHECK_EQ(snap.after_close, UV_EBUSY);
  CHECK_EQ(server.accepts, 4);
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

// PoolOptions 参数校验。
UVPP_TEST(redis_pool, create_validates_options) {
  LoopThread thread("uvpp.redis.pool8");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  CHECK_TRUE(server.Start());
  auto bad = [&](PoolOptions options) {
    bool ok = false;
    thread.loop()->RunInLoopSync([&]() {
      auto pool = Pool::Create(thread.loop(), server.bound, ConnOptions(), options);
      ok = !pool && pool.error() == UV_EINVAL;
    });
    return ok;
  };
  PoolOptions zero_total;
  zero_total.max_total = 0;
  CHECK_TRUE(bad(zero_total));
  PoolOptions idle_gt_total;
  idle_gt_total.max_total = 2;
  idle_gt_total.max_idle = 3;
  CHECK_TRUE(bad(idle_gt_total));
  PoolOptions negative_timeout;
  negative_timeout.acquire_timeout = -1ms;
  CHECK_TRUE(bad(negative_timeout));
  bool null_loop = false;
  auto r = Pool::Create(nullptr, server.bound, ConnOptions(), BaseOptions());
  null_loop = !r && r.error() == UV_EINVAL;
  CHECK_TRUE(null_loop);
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

}  // namespace
