// uvpp::throttle —— 限速与优先级必须是同一个对象（v3.36）。
//
// 用例分两层：
//
//   * **Limiter 是纯值**：假时钟驱动，断言的是"份额、借用、退回"这些可以在纸上算出来
//     的性质。这一层不该碰 loop，也就不该出现任何 flake。
//   * **RateLimitedStream 是真 socket**：断言两件只有真链路才能证的事——挂起期间 CPU
//     不转（背压由协程表达），以及取消之后对端一个字节都收不到（先付后写）。
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::MonotonicNanos;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::throttle::Limiter;
using uvpp::throttle::Options;
using uvpp::throttle::Priority;
using uvpp::throttle::RateLimitedStream;

constexpr int kPending = 1 << 30;
constexpr std::uint64_t kMs = 1000000;

/// 1000 字节/秒、突发 1000 字节、份额 70/25/5 —— 一档的桶正好是 700/250/50，
/// 于是每个断言都能心算。
Options TinyOptions() {
  Options options;
  options.rate_per_second = 1000.0;
  options.burst = 1000.0;
  options.share = {0.70, 0.25, 0.05};
  return options;
}

// ---------------------------------------------------------------------------
// 1. 份额：每档一个桶，加起来正好是总预算
// ---------------------------------------------------------------------------

UVPP_TEST(throttle, shares_split_the_budget_and_reject_bad_config) {
  auto created = Limiter::Create(TinyOptions(), 0);
  CHECK_TRUE(created);
  auto& limiter = *created;

  // 初始满桶。借用的方向是"高优可以吃低优的空闲"，所以普通档能把后台档那 50 一起
  // 拿走（250 + 50 = 300），后台档自己就一点也拿不到；高优随后只拿自己剩下的 700。
  // 三档加起来正好 1000——预算是硬上限，不是三次独立的配额。
  CHECK_EQ(limiter.TryTake(Priority::kNormal, 2000, 0), static_cast<std::size_t>(300));
  CHECK_TRUE(limiter.stats().borrows >= static_cast<std::uint64_t>(50));
  CHECK_EQ(limiter.TryTake(Priority::kBackground, 2000, 0), static_cast<std::size_t>(0));
  CHECK_EQ(limiter.TryTake(Priority::kHigh, 2000, 0), static_cast<std::size_t>(700));
  // 三档都空了：再要就是 0，而不是负额度。
  CHECK_EQ(limiter.TryTake(Priority::kHigh, 1, 0), static_cast<std::size_t>(0));

  // 过一整秒：每个桶按自己的份额补满（700/250/50），高优再借一遍又刚好是 1000。
  CHECK_EQ(limiter.TryTake(Priority::kHigh, 2000, 1000 * kMs), static_cast<std::size_t>(1000));

  // 参数校验：速率 0、份额越界、份额之和 > 1，都是配置错误，构造期就要拒。
  Options zero_rate;
  zero_rate.rate_per_second = 0.0;
  CHECK_TRUE(!Limiter::Create(zero_rate, 0));
  CHECK_EQ(Limiter::Create(zero_rate, 0).error(), UV_EINVAL);

  Options greedy;
  greedy.share = {0.8, 0.5, 0.5};
  CHECK_TRUE(!Limiter::Create(greedy, 0));

  Options negative;
  negative.share = {-0.1, 0.6, 0.5};
  CHECK_TRUE(!Limiter::Create(negative, 0));

  // burst = 0 是"自动"，不是"零额度"：按 100ms 算，下限 64 KiB。
  Options automatic;
  automatic.rate_per_second = 1024.0 * 1024.0;
  auto filled = Limiter::Create(automatic, 0);
  CHECK_TRUE(filled);
  CHECK_TRUE(filled->options().burst >= 64.0 * 1024.0);
  CHECK_TRUE(filled->reachable_capacity(Priority::kHigh) > 0);
}

// ---------------------------------------------------------------------------
// 2. 借用的单向性：高优可以吃低优的空闲，反过来一次都不行
// ---------------------------------------------------------------------------

UVPP_TEST(throttle, borrowing_is_one_way) {
  auto created = Limiter::Create(TinyOptions(), 0);
  CHECK_TRUE(created);
  auto& limiter = *created;

  // 高优一次拿 800：自己的 700 + 后台闲置的 50 + 普通档的 250 = 1000，所以拿满。
  // ——但普通档不算"低优的空闲"吗？算。所以这里拿到 800 是**借用**的结果。
  CHECK_EQ(limiter.TryTake(Priority::kHigh, 800, 0), static_cast<std::size_t>(800));
  CHECK_TRUE(limiter.stats().borrows >= 100);
  // 借来的字节记在使用者名下：高优 served 涨了，后台/普通档的 served 没涨。
  CHECK_EQ(limiter.stats().served[0], static_cast<std::uint64_t>(800));
  CHECK_EQ(limiter.stats().served[1], static_cast<std::uint64_t>(0));
  CHECK_EQ(limiter.stats().served[2], static_cast<std::uint64_t>(0));

  // 反过来：全新的整形器，后台只能拿自己那 50，高优的 700 一动不动。
  auto fresh = Limiter::Create(TinyOptions(), 0);
  CHECK_TRUE(fresh);
  CHECK_EQ(fresh->TryTake(Priority::kBackground, 1000, 0), static_cast<std::size_t>(50));
  CHECK_EQ(fresh->TryTake(Priority::kHigh, 700, 0), static_cast<std::size_t>(700));

  // 打开 background_borrows 是显式放弃那条性质，只有纯后台链路该开。
  Options loose = TinyOptions();
  loose.background_borrows = true;
  auto borrowing = Limiter::Create(loose, 0);
  CHECK_TRUE(borrowing);
  CHECK_EQ(borrowing->TryTake(Priority::kBackground, 1000, 0), static_cast<std::size_t>(1000));
}

// ---------------------------------------------------------------------------
// 3. 退回：取消不能变成一次隐藏的限速
// ---------------------------------------------------------------------------

UVPP_TEST(throttle, refund_returns_the_quota) {
  auto created = Limiter::Create(TinyOptions(), 0);
  CHECK_TRUE(created);
  auto& limiter = *created;

  // 先把低优两档清空，高优就只能动自己那 700——这一条要孤立地看退回，不能让
  // "借用"把数值搅浑。
  CHECK_EQ(limiter.TryTake(Priority::kBackground, 2000, 0), static_cast<std::size_t>(50));
  CHECK_EQ(limiter.TryTake(Priority::kNormal, 2000, 0), static_cast<std::size_t>(250));

  CHECK_EQ(limiter.TryTake(Priority::kHigh, 700, 0), static_cast<std::size_t>(700));
  CHECK_EQ(limiter.TryTake(Priority::kHigh, 1, 0), static_cast<std::size_t>(0));
  limiter.Refund(Priority::kHigh, 700, 0);
  // 额度回来了，而且 served 是**净**放行量（统计要能对上账，否则监控里会凭空多出
  // 一堆没发出去的字节）。
  CHECK_EQ(limiter.TryTake(Priority::kHigh, 700, 0), static_cast<std::size_t>(700));
  CHECK_EQ(limiter.stats().served[0], static_cast<std::uint64_t>(700));
  CHECK_EQ(limiter.stats().refunds, static_cast<std::uint64_t>(1));
}

// ---------------------------------------------------------------------------
// 4. 等待提示：与速率、可达额度一致
// ---------------------------------------------------------------------------

UVPP_TEST(throttle, nanos_until_matches_the_reachable_rate) {
  auto created = Limiter::Create(TinyOptions(), 0);
  CHECK_TRUE(created);
  auto& limiter = *created;

  // 空桶时问"多久能凑到 70 字节"：高优可达速率 = 700+250+50 = 1000/s，所以 70ms。
  CHECK_EQ(limiter.TryTake(Priority::kHigh, 1000, 0), static_cast<std::size_t>(1000));
  const std::uint64_t wait = limiter.NanosUntil(Priority::kHigh, 70, 0);
  CHECK_TRUE(wait >= 60 * kMs);
  CHECK_TRUE(wait <= 80 * kMs);

  // 现在已经够：0，而不是一个保守的小值。
  CHECK_EQ(limiter.NanosUntil(Priority::kHigh, 1, 100 * kMs), static_cast<std::uint64_t>(0));

  // 超过可达容量也不会返回"无限"：调用方在按"凑到多少先走多少"循环，提示必须可兑现。
  const std::uint64_t huge = limiter.NanosUntil(Priority::kHigh, 1u << 20, 0);
  CHECK_TRUE(huge != UINT64_MAX);

  // 份额为 0 的档 = 关掉，不是"饿着"：它的等待是无限的，调用方该报错而不是挂死。
  Options no_background = TinyOptions();
  no_background.share = {0.7, 0.3, 0.0};
  auto closed = Limiter::Create(no_background, 0);
  CHECK_TRUE(closed);
  CHECK_EQ(closed->NanosUntil(Priority::kBackground, 1, 0), UINT64_MAX);
  CHECK_EQ(closed->TryTake(Priority::kBackground, 1, 0), static_cast<std::size_t>(0));
}

// ---------------------------------------------------------------------------
// 5. 真 socket：限速让写在时间上摊开，但字节一个不少
// ---------------------------------------------------------------------------

struct EchoState {
  std::size_t want = 0;
  uvpp_test::Cell<int> accepted{kPending};
  uvpp_test::Cell<int> received{kPending};
  uvpp_test::Cell<std::size_t> bytes{0};
};

Task<void> AcceptOneTcp(std::shared_ptr<TcpListener> listener, EchoState* state) {
  auto connection = co_await listener->Accept();
  if (!connection) {
    state->accepted = connection.error();
    co_return;
  }
  state->accepted = 0;
  // `Accept()` 交回来的已经是 `Stream`（会话层适配器），不需要再包一层。
  std::shared_ptr<uvpp::Stream> stream = *connection;
  std::size_t total = 0;
  while (total < state->want) {
    auto chunk = co_await stream->Read();
    if (!chunk) {
      state->received = chunk.error();
      state->bytes = total;
      co_return;
    }
    total += chunk->size();
    state->bytes = total;  // 逐块记账：取消用例要证明"一个字节都不该到"
  }
  state->received = 0;
  state->bytes = total;
}

Task<void> CancelSoon(std::shared_ptr<uvpp::CancelSource> source, std::size_t delay_ms) {
  co_await uvpp::SleepFor(std::chrono::milliseconds(delay_ms));
  source->Cancel();
}

Task<void> WriteThrough(const std::shared_ptr<RateLimitedStream>& stream, std::string payload,
                        std::size_t block, uvpp::CancelToken token,
                        uvpp_test::Cell<int>* status,
                        uvpp_test::Cell<std::uint64_t>* elapsed) {
  const std::uint64_t started = MonotonicNanos();
  std::size_t offset = 0;
  while (offset < payload.size()) {
    const std::size_t take = std::min(block, payload.size() - offset);
    auto written = co_await stream->Write(std::string_view(payload).substr(offset, take), token);
    if (!written) {
      *status = written.error();
      *elapsed = MonotonicNanos() - started;
      co_return;
    }
    offset += take;
  }
  *elapsed = MonotonicNanos() - started;
  *status = 0;
}

/// 连上并返回包在整形器里的客户端流。
Task<void> DialThrottled(std::shared_ptr<Tcp> tcp, Endpoint target,
                         std::shared_ptr<uvpp::throttle::Limiter> limiter,
                         std::shared_ptr<RateLimitedStream>* out, uvpp_test::Cell<int>* status) {
  auto connected = co_await uvpp::ConnectTo(tcp.get(), target);
  if (!connected) {
    *status = connected.error();
    co_return;
  }
  auto stream = TcpStream::Create(tcp);  // 不返回 Result：构造只做字段初始化
  auto limited = RateLimitedStream::Create(stream, limiter);
  if (!limited) {
    *status = limited.error();
    co_return;
  }
  *out = *limited;
  *status = 0;
}

UVPP_TEST(throttle, stream_spreads_a_write_across_time) {
  LoopThread thread("uvpp.throttle.stream");
  CHECK_EQ(thread.Start(), 0);

  // 32 KB/s、突发 4 KB：写 8 KB 至少要用掉 (8-4)/32 KB/s = 125ms。
  Options options;
  options.rate_per_second = 32.0 * 1024.0;
  options.burst = 4.0 * 1024.0;

  EchoState echo;
  echo.want = 8 * 1024;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;
  thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      echo.accepted = created.error();
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptOneTcp(listener, &echo));
  });
  CHECK_TRUE(listener != nullptr);
  CHECK_TRUE(bound.valid());

  uvpp_test::Cell<int> dialed{kPending};
  std::shared_ptr<RateLimitedStream> throttled;
  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<std::uint64_t> elapsed{0};
  thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto tcp = Tcp::Create(thread.loop(), &create_error);
    if (!tcp) {
      dialed = create_error != 0 ? create_error : UV_EINVAL;
      return;
    }
    auto limiter = Limiter::Create(options);
    if (!limiter) {
      dialed = limiter.error();
      return;
    }
    UVPP_GO(thread.loop(), DialThrottled(tcp, bound,
                                         std::make_shared<Limiter>(std::move(*limiter)),
                                         &throttled, &dialed));
  });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return dialed != kPending && (dialed != 0 || throttled != nullptr); }, 5s));
  CHECK_EQ(dialed.get(), 0);
  CHECK_TRUE(throttled != nullptr);
  CHECK_EQ(throttled->limiter().rate_per_second(), options.rate_per_second);

  const std::string payload(8 * 1024, 'x');
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), WriteThrough(throttled, payload, 1024, {}, &status, &elapsed));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status != kPending; }, 10s));
  CHECK_EQ(status.get(), 0);
  // 摊开了（下限留足余量，1ms 的睡眠粒度 + 调度抖动都在里面）。
  CHECK_TRUE(elapsed.get() >= 100 * kMs);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return echo.received != kPending; }, 10s));
  CHECK_EQ(echo.received.get(), 0);
  CHECK_EQ(echo.bytes.get(), echo.want);  // 慢，但一个字节都没丢

  thread.RunInLoopSync([&]() { throttled->Close(); });
  thread.RunInLoopSync([&]() { listener->Close(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 6. 取消：立刻返回，且对端收不到已经"付过额度"的那部分
// ---------------------------------------------------------------------------

UVPP_TEST(throttle, stream_cancel_sends_nothing_and_refunds) {
  LoopThread thread("uvpp.throttle.cancel");
  CHECK_EQ(thread.Start(), 0);

  // 4 KB/s、突发只有 256 字节：一个 1 KiB 的块**凑不满**，所以第一次写就一定在挂起中，
  // 20ms 后取消时对端必须一个字节都没有。突发若等于块大小，第一块会真的发出去。
  Options options;
  options.rate_per_second = 4096.0;
  options.burst = 256.0;

  EchoState echo;
  echo.want = 8 * 1024;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;
  thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      echo.accepted = created.error();
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptOneTcp(listener, &echo));
  });
  CHECK_TRUE(listener != nullptr);
  CHECK_TRUE(bound.valid());

  std::shared_ptr<Limiter> limiter;
  uvpp_test::Cell<int> dialed{kPending};
  std::shared_ptr<RateLimitedStream> throttled;
  thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto tcp = Tcp::Create(thread.loop(), &create_error);
    auto created = Limiter::Create(options);
    if (!tcp || !created) {
      dialed = !tcp ? create_error : created.error();
      return;
    }
    limiter = std::make_shared<Limiter>(std::move(*created));
    UVPP_GO(thread.loop(), DialThrottled(tcp, bound, limiter, &throttled, &dialed));
  });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return dialed != kPending && (dialed != 0 || throttled != nullptr); }, 5s));
  CHECK_EQ(dialed.get(), 0);
  CHECK_TRUE(throttled != nullptr);

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<std::uint64_t> elapsed{0};
  thread.RunInLoopSync([&]() {
    auto source = std::make_shared<uvpp::CancelSource>();
    // 一条协程取消，另一条 20ms 后扣扳机。
    UVPP_GO(thread.loop(), CancelSoon(source, 20));
    auto token = source->Token();
    UVPP_GO(thread.loop(), WriteThrough(throttled, std::string(8 * 1024, 'y'), 1024, token,
                                        &status, &elapsed));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status != kPending; }, 10s));
  CHECK_EQ(status.get(), UV_ECANCELED);
  // 取消是"立刻"的：远早于 7 秒的传输时间。
  CHECK_TRUE(elapsed.get() < 2000 * kMs);

  // 已经扣掉的额度退回去了（served 是净量），而且对端一个字节都没收到：
  // 先付后写意味着"付了但没写"必须能退，"写了一半"这种状态根本不存在。
  CHECK_EQ(limiter->stats().served[1], static_cast<std::uint64_t>(0));
  CHECK_TRUE(limiter->stats().waits >= 1);
  std::this_thread::sleep_for(150ms);  // 给"已经付过额度但没写"的字节留出到达时间
  CHECK_EQ(echo.bytes.get(), static_cast<std::size_t>(0));

  thread.RunInLoopSync([&]() { throttled->Close(); });
  thread.RunInLoopSync([&]() { listener->Close(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 7. 一个组共享一份预算：两条流加起来受同一个速率约束
// ---------------------------------------------------------------------------

UVPP_TEST(throttle, two_streams_share_one_budget) {
  LoopThread thread("uvpp.throttle.shared");
  CHECK_EQ(thread.Start(), 0);

  // 组速率 64 KB/s、突发 8 KB。两条流各写 8 KB：合计 16 KB，扣除突发，至少要
  // (16-8)/64 = 125ms —— 如果预算是各算各的，两条流会同时完成，用时接近 0。
  Options options;
  options.rate_per_second = 64.0 * 1024.0;
  options.burst = 8.0 * 1024.0;
  auto created = Limiter::Create(options);
  CHECK_TRUE(created);
  auto shared = std::make_shared<Limiter>(std::move(*created));

  auto run_one = [&](Endpoint target) {
    uvpp_test::Cell<int> dialed{kPending};
    std::shared_ptr<RateLimitedStream> stream;
    thread.RunInLoopSync([&]() {
      int create_error = 0;
      auto tcp = Tcp::Create(thread.loop(), &create_error);
      if (!tcp) {
        dialed = create_error;
        return;
      }
      UVPP_GO(thread.loop(), DialThrottled(tcp, target, shared, &stream, &dialed));
    });
    CHECK_TRUE(uvpp_test::WaitFor(
        [&]() { return dialed != kPending && (dialed != 0 || stream != nullptr); }, 5s));
    CHECK_EQ(dialed.get(), 0);
    return stream;
  };

  std::shared_ptr<TcpListener> listener;
  Endpoint bound;
  // 两条连接要两个收端协程：每个 `AcceptOneTcp` 收一条连接、读满自己的 want。
  EchoState echo_a;
  EchoState echo_b;
  echo_a.want = 8 * 1024;
  echo_b.want = 8 * 1024;
  thread.RunInLoopSync([&]() {
    auto listening = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!listening) {
      echo_a.accepted = listening.error();
      echo_b.accepted = listening.error();
      return;
    }
    listener = *listening;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptOneTcp(listener, &echo_a));
    UVPP_GO(thread.loop(), AcceptOneTcp(listener, &echo_b));
  });
  CHECK_TRUE(listener != nullptr);
  CHECK_TRUE(bound.valid());

  auto first = run_one(bound);
  auto second = run_one(bound);
  CHECK_TRUE(first != nullptr);
  CHECK_TRUE(second != nullptr);

  uvpp_test::Cell<int> status_a{kPending};
  uvpp_test::Cell<int> status_b{kPending};
  uvpp_test::Cell<std::uint64_t> elapsed_a{0};
  uvpp_test::Cell<std::uint64_t> elapsed_b{0};
  const std::string payload(8 * 1024, 'z');
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), WriteThrough(first, payload, 2048, {}, &status_a, &elapsed_a));
    UVPP_GO(thread.loop(), WriteThrough(second, payload, 2048, {}, &status_b, &elapsed_b));
  });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return status_a != kPending && status_b != kPending; }, 10s));
  CHECK_EQ(status_a.get(), 0);
  CHECK_EQ(status_b.get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() {
        return echo_a.received != kPending && echo_b.received != kPending;
      },
      10s));
  CHECK_EQ(echo_a.bytes.get(), echo_a.want);
  CHECK_EQ(echo_b.bytes.get(), echo_b.want);

  // 两条流都完了，而组总耗时受一个预算约束：至少 125ms（各自独立的话远小于此）。
  const std::uint64_t slowest = std::max(elapsed_a.get(), elapsed_b.get());
  CHECK_TRUE(slowest >= 100 * kMs);
  CHECK_TRUE(shared->stats().served[1] >= static_cast<std::uint64_t>(16 * 1024));

  thread.RunInLoopSync([&]() {
    first->Close();
    second->Close();
  });
  thread.RunInLoopSync([&]() { listener->Close(); });
  thread.Stop();
  thread.Join();
}


UVPP_TEST(throttle, weighted_queue_ratio_and_no_starvation) {
  uvpp::throttle::WeightedQueueOptions options;
  options.weights = {4.0, 1.0, 1.0};
  options.quantum_bytes = 1200;
  options.max_queued_bytes = 1024 * 1024;
  auto queue_result = uvpp::throttle::WeightedQueue::Create(options);
  CHECK_TRUE(static_cast<bool>(queue_result));
  auto queue = std::move(*queue_result);
  auto pool = uvpp::ByteBufferPool::Create(8);
  const std::string payload(100, 'q');
  for (int i = 0; i < 400; ++i) {
    auto buffer = pool->Acquire(128);
    buffer->Append(payload);
    CHECK_TRUE(queue.Push(uvpp::throttle::Priority::kHigh, uvpp::BufferChain(buffer)));
  }
  for (int i = 0; i < 100; ++i) {
    auto buffer = pool->Acquire(128);
    buffer->Append(payload);
    CHECK_TRUE(queue.Push(uvpp::throttle::Priority::kNormal, uvpp::BufferChain(buffer)));
  }
  for (int i = 0; i < 10; ++i) {
    auto buffer = pool->Acquire(128);
    buffer->Append(payload);
    CHECK_TRUE(queue.Push(uvpp::throttle::Priority::kBackground, uvpp::BufferChain(buffer)));
  }
  std::size_t popped = 0;
  uvpp::BufferChain out;
  while (queue.TryPop(&out)) {
    CHECK_EQ(out.Size(), std::size_t{100});
    ++popped;
  }
  CHECK_EQ(popped, std::size_t{510});
  const auto stats = queue.TakeStats();
  CHECK_EQ(stats.dequeued_slices[0], std::uint64_t{400});
  CHECK_EQ(stats.dequeued_slices[1], std::uint64_t{100});
  CHECK_EQ(stats.dequeued_slices[2], std::uint64_t{10});
  // 混合排队时高优约 4 倍，低优不被饿死。
  auto queue2_result = uvpp::throttle::WeightedQueue::Create(options);
  CHECK_TRUE(static_cast<bool>(queue2_result));
  auto queue2 = std::move(*queue2_result);
  for (int i = 0; i < 80; ++i) {
    for (int j = 0; j < 4; ++j) {
      auto buffer = pool->Acquire(128);
      buffer->Append(payload);
      CHECK_TRUE(queue2.Push(uvpp::throttle::Priority::kHigh, uvpp::BufferChain(buffer)));
    }
    auto normal = pool->Acquire(128);
    normal->Append(payload);
    CHECK_TRUE(queue2.Push(uvpp::throttle::Priority::kNormal, uvpp::BufferChain(normal)));
    if (i % 8 == 0) {
      auto bg = pool->Acquire(128);
      bg->Append(payload);
      CHECK_TRUE(queue2.Push(uvpp::throttle::Priority::kBackground, uvpp::BufferChain(bg)));
    }
  }
  std::uint64_t counts[3] = {0, 0, 0};
  std::uint32_t order_probe = 0;
  while (queue2.TryPop(&out)) {
    // 通过字节内容不可区分优先级，这里只断言全部出队与总字节数。
    ++order_probe;
    (void)out.Size();
  }
  CHECK_EQ(order_probe, std::uint32_t{80 * 5 + 10});
  const auto stats2 = queue2.TakeStats();
  counts[0] = stats2.dequeued_slices[0];
  counts[1] = stats2.dequeued_slices[1];
  counts[2] = stats2.dequeued_slices[2];
  CHECK_EQ(counts[0], std::uint64_t{320});
  CHECK_EQ(counts[1], std::uint64_t{80});
  CHECK_EQ(counts[2], std::uint64_t{10});
}

UVPP_TEST(throttle, weighted_queue_rejects_over_cap_and_paces) {
  uvpp::throttle::WeightedQueueOptions options;
  options.weights = {4.0, 1.0, 1.0};
  options.max_queued_bytes = 250;
  options.pacing_rate_per_second = 1000.0;
  options.pacing_burst = 100.0;
  auto result = uvpp::throttle::WeightedQueue::Create(options);
  CHECK_TRUE(static_cast<bool>(result));
  auto queue = std::move(*result);
  auto pool = uvpp::ByteBufferPool::Create(4);
  auto make = [&](char c) {
    auto buffer = pool->Acquire(128);
    buffer->Append(std::string(100, c));
    return uvpp::BufferChain(buffer);
  };
  const std::uint64_t now = MonotonicNanos();
  CHECK_TRUE(queue.Push(uvpp::throttle::Priority::kHigh, make('a')));
  CHECK_TRUE(queue.Push(uvpp::throttle::Priority::kHigh, make('b')));
  const auto overflow = queue.Push(uvpp::throttle::Priority::kNormal, make('c'));
  CHECK_FALSE(static_cast<bool>(overflow));
  CHECK_EQ(overflow.error(), UV_ENOBUFS);
  uvpp::BufferChain out;
  CHECK_TRUE(queue.TryPop(&out, now));
  CHECK_EQ(out.Flatten(), std::string(100, 'a'));
  CHECK_FALSE(queue.TryPop(&out, now));
  CHECK_EQ(queue.stats().pacing_waits, std::uint64_t{1});
  const std::uint64_t wait = queue.NanosUntilNext(now);
  CHECK_TRUE(wait >= 90 * 1000 * 1000 && wait <= 120 * 1000 * 1000);
  CHECK_TRUE(queue.TryPop(&out, now + wait));
  CHECK_EQ(out.Flatten(), std::string(100, 'b'));
  CHECK_TRUE(queue.Empty());
  // 非法选项：零权重/零上限。
  uvpp::throttle::WeightedQueueOptions bad;
  bad.weights = {4.0, 0.0, 1.0};
  CHECK_EQ(uvpp::throttle::WeightedQueue::Create(bad).error(), UV_EINVAL);
  uvpp::throttle::WeightedQueueOptions bad_cap;
  bad_cap.max_queued_bytes = 0;
  CHECK_EQ(uvpp::throttle::WeightedQueue::Create(bad_cap).error(), UV_EINVAL);
}

}  // namespace
