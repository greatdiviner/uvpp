// v4.13: Go coroutine parity wave G1 -- Select, Context, Channel Range/Len/Cap.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;
using namespace uvpp;
using uvpp_test::WaitFor;

namespace {

constexpr int kNoResult = 1000000;

Task<void> RangeCollect(Channel<int>* channel, std::atomic<int>* sum, std::atomic<int>* done,
                        std::atomic<int>* error) {
  auto result = co_await channel->Range([sum](int value) { sum->fetch_add(value); });
  if (result) {
    done->store(1);
  } else {
    error->store(result.error());
  }
}

Task<void> RangeAsyncCollect(Channel<int>* channel, std::atomic<int>* sum,
                             std::atomic<int>* done, std::atomic<int>* error) {
  auto result = co_await channel->Range([sum](int value) -> Task<Result<void>> {
    co_await SleepFor(1ms);
    sum->fetch_add(value);
    co_return Result<void>{};
  });
  if (result) {
    done->store(1);
  } else {
    error->store(result.error());
  }
}

Task<void> SelectTwoRecv(Channel<int>* a, Channel<int>* b, std::atomic<int>* selected,
                         std::atomic<int>* value, std::atomic<int>* error) {
  auto index = co_await Select(
      SelectRecv<int>(*a, [&](Result<int> result) {
        selected->store(0);
        value->store(result ? *result : result.error());
      }),
      SelectRecv<int>(*b, [&](Result<int> result) {
        selected->store(1);
        value->store(result ? *result : result.error());
      }));
  if (!index) error->store(index.error());
}

Task<void> SelectSendOrSleep(Channel<int>* channel, std::atomic<int>* selected,
                             std::atomic<int>* send_error, std::atomic<int>* error) {
  auto index = co_await Select(
      SelectSend<int>(*channel, 42, [&](Result<void> result) {
        selected->store(0);
        send_error->store(result ? 0 : result.error());
      }),
      SelectSleep(500ms, [&]() { selected->store(1); }));
  if (!index) error->store(index.error());
}

Task<void> SelectReceiver(Channel<int>* channel, std::atomic<int>* got) {
  co_await SleepFor(20ms);
  auto value = co_await channel->Recv();
  got->store(value ? *value : value.error());
}

Task<void> SelectDefaultCase(Channel<int>* channel, std::atomic<int>* index_result,
                             std::atomic<int>* callback) {
  auto index = co_await Select(
      SelectRecv<int>(*channel, [&](Result<int>) { callback->store(1); }),
      SelectDefault([&]() { callback->store(2); }));
  index_result->store(index ? static_cast<int>(*index) : index.error());
}

Task<void> SelectParkedForeverTask(Channel<int>* channel, std::atomic<int>* code,
                                    std::atomic<int>* callback) {
  auto index = co_await Select(
      SelectRecv<int>(*channel, [&](Result<int>) { callback->fetch_add(1); }),
      SelectSleep(500ms, [&]() { callback->fetch_add(100); }));
  code->store(index ? static_cast<int>(*index) : index.error());
}

Task<void> SelectExplicitTimeoutTask(Channel<int>* channel, Loop* loop, std::atomic<int>* code,
                                     std::atomic<int>* callback) {
  Deadline deadline(loop, 25ms);
  auto index = co_await Select(
      deadline.Token(),
      SelectRecv<int>(*channel, [&](Result<int>) { callback->fetch_add(1); }),
      SelectSleep(500ms, [&]() { callback->fetch_add(100); }));
  code->store(index ? static_cast<int>(*index) : index.error());
}

Task<void> SelectCancelCaseTask(Channel<int>* channel, CancelToken token,
                                std::atomic<int>* index_result, std::atomic<int>* callback) {
  auto index = co_await Select(
      SelectCancel(token, [&]() { callback->store(1); }),
      SelectRecv<int>(*channel, [&](Result<int>) { callback->store(2); }));
  index_result->store(index ? static_cast<int>(*index) : index.error());
}

Task<void> CancelLater(CancelSource* source) {
  co_await SleepFor(15ms);
  source->Cancel();
}

Task<void> SelectHandleCaseTask(JoinHandle handle, std::atomic<int>* index_result,
                                std::atomic<int>* callback, std::atomic<int>* handle_error) {
  auto index = co_await Select(
      SelectHandle(std::move(handle), [&](Result<void> result) {
        callback->store(1);
        handle_error->store(result ? 0 : result.error());
      }),
      SelectSleep(500ms, [&]() { callback->store(2); }));
  index_result->store(index ? static_cast<int>(*index) : index.error());
}

Task<void> SlowChild(std::atomic<int>* ran) {
  co_await SleepFor(15ms);
  ran->fetch_add(1);
}

Task<void> SelectFairnessTask(Channel<int>* a, Channel<int>* b, std::atomic<int>* first,
                              std::atomic<int>* second) {
  for (int i = 0; i < 64; ++i) {
    a->TrySend(i);
    b->TrySend(i);
    auto index = co_await Select(
        SelectRecv<int>(*a, [&](Result<int>) {}),
        SelectRecv<int>(*b, [&](Result<int>) {}));
    if (!index) break;
    if (*index == 0) {
      first->fetch_add(1);
      (void)b->TryRecv();
    } else {
      second->fetch_add(1);
      (void)a->TryRecv();
    }
  }
}

Task<void> JoinChildTask(Loop* loop, std::atomic<int>* ran, std::atomic<int>* join_code) {
  JoinHandle handle = Spawn(loop, SlowChild(ran));
  auto result = co_await Join(std::move(handle));
  join_code->store(result ? 0 : result.error());
}

Task<void> ContextTimeoutTask(Loop* loop, std::atomic<int>* recv_code, std::atomic<int>* reason,
                              std::atomic<int>* is_timeout, std::atomic<int>* tenant_ok,
                              std::atomic<int>* number, std::atomic<int>* wrong_type) {
  Context root = Context::Background()
                     .WithValue("tenant", std::string("acme"))
                     .WithValue("tenant", std::string("shadow"))
                     .WithValue("n", 7);
  Context timed = root.WithTimeout(loop, 25ms);
  Channel<int> channel(1);
  auto result = co_await channel.Recv(timed.Done());
  recv_code->store(result ? 0 : result.error());
  reason->store(timed.reason());
  is_timeout->store(timed.IsTimeout() ? 1 : 0);
  const std::string* tenant = timed.Value<std::string>("tenant");
  tenant_ok->store(tenant != nullptr && *tenant == "shadow" ? 1 : 0);
  const int* n = timed.Value<int>("n");
  number->store(n != nullptr ? *n : -1);
  wrong_type->store(timed.Value<int>("tenant") == nullptr ? 1 : 0);
}

Task<void> ContextDeadlinePastTask(Loop* loop, std::atomic<int>* timeout,
                                   std::atomic<int>* reason) {
  auto past = std::chrono::steady_clock::now() - 1s;
  Context ctx = Context::Background().WithDeadline(loop, past);
  timeout->store(ctx.IsTimeout() ? 1 : 0);
  reason->store(ctx.reason());
  co_return;
}

Task<void> SelectClosedRecvTask(Channel<int>* channel, std::atomic<int>* index_result,
                                std::atomic<int>* callback) {
  auto index = co_await Select(
      SelectRecv<int>(*channel, [&](Result<int> result) {
        callback->store(result ? 0 : result.error());
      }));
  index_result->store(index ? static_cast<int>(*index) : index.error());
}

Task<void> SelectClosedSendTask(Channel<int>* channel, std::atomic<int>* index_result,
                                std::atomic<int>* callback) {
  auto index = co_await Select(
      SelectSend<int>(*channel, 3, [&](Result<void> result) {
        callback->store(result ? 0 : result.error());
      }));
  index_result->store(index ? static_cast<int>(*index) : index.error());
}

}  // namespace

UVPP_TEST(go_parity, channel_range_len_cap_sync_and_async) {
  LoopThread thread("uvpp.go_parity.range");
  CHECK_EQ(thread.Start(), 0);

  auto sync_channel = std::make_shared<Channel<int>>(4);
  CHECK_TRUE(sync_channel->TrySend(1).has_value());
  CHECK_TRUE(sync_channel->TrySend(2).has_value());
  CHECK_TRUE(sync_channel->TrySend(3).has_value());
  CHECK_EQ(sync_channel->Len(), static_cast<std::size_t>(3));
  CHECK_EQ(sync_channel->Cap(), static_cast<std::size_t>(4));
  CHECK_EQ(sync_channel->size(), static_cast<std::size_t>(3));
  CHECK_EQ(sync_channel->capacity(), static_cast<std::size_t>(4));
  sync_channel->Close();

  std::atomic<int> sum{0};
  std::atomic<int> done{0};
  std::atomic<int> error{0};
  UVPP_GO(thread.loop(), RangeCollect(sync_channel.get(), &sum, &done, &error));
  CHECK_TRUE(WaitFor([&]() { return done.load() == 1 || error.load() != 0; }, 3s));
  CHECK_EQ(error.load(), 0);
  CHECK_EQ(done.load(), 1);
  CHECK_EQ(sum.load(), 6);

  auto async_channel = std::make_shared<Channel<int>>(2);
  async_channel->TrySend(10);
  async_channel->TrySend(20);
  async_channel->Close();
  std::atomic<int> async_sum{0};
  std::atomic<int> async_done{0};
  std::atomic<int> async_error{0};
  UVPP_GO(thread.loop(),
          RangeAsyncCollect(async_channel.get(), &async_sum, &async_done, &async_error));
  CHECK_TRUE(WaitFor([&]() { return async_done.load() == 1 || async_error.load() != 0; }, 3s));
  CHECK_EQ(async_error.load(), 0);
  CHECK_EQ(async_sum.load(), 30);

  thread.Stop();
  thread.Join();
  sync_channel.reset();
  async_channel.reset();
}

UVPP_TEST(go_parity, select_recv_is_atomic_and_losing_channel_keeps_value) {
  LoopThread thread("uvpp.go_parity.select.recv");
  CHECK_EQ(thread.Start(), 0);

  auto a = std::make_shared<Channel<int>>(2);
  auto b = std::make_shared<Channel<int>>(2);
  a->TrySend(11);
  b->TrySend(22);

  std::atomic<int> selected{-1};
  std::atomic<int> value{kNoResult};
  std::atomic<int> error{0};
  UVPP_GO(thread.loop(), SelectTwoRecv(a.get(), b.get(), &selected, &value, &error));

  CHECK_TRUE(WaitFor([&]() { return selected.load() != -1; }, 3s));
  CHECK_EQ(error.load(), 0);
  const int chosen = selected.load();
  const int picked = value.load();
  CHECK_TRUE(chosen == 0 || chosen == 1);
  CHECK_EQ(picked, chosen == 0 ? 11 : 22);
  // Exactly one buffered value was consumed by the winning case; the losing
  // case's receiver node must have been withdrawn, not left parked.
  CHECK_EQ(a->Len() + b->Len(), static_cast<std::size_t>(1));
  auto leftover = chosen == 0 ? b->TryRecv() : a->TryRecv();
  CHECK_TRUE(leftover.has_value());
  CHECK_EQ(*leftover, chosen == 0 ? 22 : 11);
  CHECK_EQ(a->ParkedReceivers(), static_cast<std::size_t>(0));
  CHECK_EQ(b->ParkedReceivers(), static_cast<std::size_t>(0));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_parity, select_send_wins_and_cancels_losing_sleep) {
  LoopThread thread("uvpp.go_parity.select.send");
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(0);
  std::atomic<int> selected{-1};
  std::atomic<int> send_error{kNoResult};
  std::atomic<int> error{0};
  std::atomic<int> got{kNoResult};
  UVPP_GO(thread.loop(), SelectSendOrSleep(channel.get(), &selected, &send_error, &error));
  UVPP_GO(thread.loop(), SelectReceiver(channel.get(), &got));

  CHECK_TRUE(WaitFor([&]() { return selected.load() != -1 && got.load() != kNoResult; }, 3s));
  CHECK_EQ(selected.load(), 0);
  CHECK_EQ(send_error.load(), 0);
  CHECK_EQ(error.load(), 0);
  CHECK_EQ(got.load(), 42);

  thread.Stop();
  thread.Join();
  channel.reset();
}

UVPP_TEST(go_parity, select_default_and_closed_channel_results) {
  LoopThread thread("uvpp.go_parity.select.default");
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(1);
  std::atomic<int> index_result{kNoResult};
  std::atomic<int> callback{0};
  UVPP_GO(thread.loop(), SelectDefaultCase(channel.get(), &index_result, &callback));
  CHECK_TRUE(WaitFor([&]() { return index_result.load() != kNoResult; }, 3s));
  CHECK_EQ(index_result.load(), 1);
  CHECK_EQ(callback.load(), 2);
  CHECK_EQ(channel->Len(), static_cast<std::size_t>(0));
  CHECK_EQ(channel->TrySend(9).has_value(), true);
  CHECK_EQ(channel->TryRecv().value(), 9);

  // Closed channels are immediately ready cases: recv -> EOF, send -> EPIPE.
  auto closed = std::make_shared<Channel<int>>(1);
  closed->Close();
  std::atomic<int> closed_result{kNoResult};
  std::atomic<int> closed_cb{0};
  UVPP_GO(thread.loop(), SelectClosedRecvTask(closed.get(), &closed_result, &closed_cb));
  CHECK_TRUE(WaitFor([&]() { return closed_result.load() != kNoResult; }, 3s));
  CHECK_EQ(closed_result.load(), 0);
  CHECK_EQ(closed_cb.load(), UV_EOF);

  std::atomic<int> send_closed_result{kNoResult};
  std::atomic<int> send_closed_cb{0};
  UVPP_GO(thread.loop(), SelectClosedSendTask(closed.get(), &send_closed_result, &send_closed_cb));
  CHECK_TRUE(WaitFor([&]() { return send_closed_result.load() != kNoResult; }, 3s));
  CHECK_EQ(send_closed_result.load(), 0);
  CHECK_EQ(send_closed_cb.load(), UV_EPIPE);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_parity, select_outer_token_cancel_and_case_cleanup) {
  LoopThread thread("uvpp.go_parity.select.cancel");
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(2);
  std::atomic<int> code{kNoResult};
  std::atomic<int> callback{0};
  JoinHandle parked = Spawn(thread.loop(), SelectParkedForeverTask(channel.get(), &code, &callback));
  CHECK_TRUE(WaitFor([&]() { return channel->ParkedReceivers() == 1; }, 3s));
  parked.Cancel();
  CHECK_TRUE(WaitFor([&]() { return code.load() != kNoResult; }, 3s));
  CHECK_EQ(code.load(), UV_ECANCELED);
  CHECK_EQ(callback.load(), 0);
  // The parked select receive was cancelled cleanly: a later send stays buffered.
  CHECK_EQ(channel->TrySend(77).has_value(), true);
  CHECK_EQ(channel->Len(), static_cast<std::size_t>(1));
  CHECK_EQ(channel->TryRecv().value(), 77);

  // Explicit outer token: deadline timeout wins over the 500ms sleep case and
  // no case callback runs.
  std::atomic<int> timeout_code{kNoResult};
  std::atomic<int> timeout_callback{0};
  UVPP_GO(thread.loop(), SelectExplicitTimeoutTask(channel.get(), thread.loop(), &timeout_code,
                                                   &timeout_callback));
  CHECK_TRUE(WaitFor([&]() { return timeout_code.load() != kNoResult; }, 3s));
  CHECK_EQ(timeout_code.load(), UV_ETIMEDOUT);
  CHECK_EQ(timeout_callback.load(), 0);
  CHECK_EQ(channel->TrySend(78).has_value(), true);
  CHECK_EQ(channel->TryRecv().value(), 78);

  // An inner SelectCancel case selected when its own token is cancelled.
  auto cancel_channel = std::make_shared<Channel<int>>(1);
  CancelSource source(thread.loop());
  std::atomic<int> inner_index{kNoResult};
  std::atomic<int> inner_cb{0};
  UVPP_GO(thread.loop(),
          SelectCancelCaseTask(cancel_channel.get(), source.Token(), &inner_index, &inner_cb));
  UVPP_GO(thread.loop(), CancelLater(&source));
  CHECK_TRUE(WaitFor([&]() { return inner_index.load() != kNoResult; }, 3s));
  CHECK_EQ(inner_index.load(), 0);
  CHECK_EQ(inner_cb.load(), 1);
  CHECK_EQ(cancel_channel->TrySend(88).has_value(), true);
  CHECK_EQ(cancel_channel->TryRecv().value(), 88);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_parity, select_handle_case_observes_child_completion) {
  LoopThread thread("uvpp.go_parity.select.handle");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> ran{0};
  JoinHandle child = Spawn(thread.loop(), SlowChild(&ran));
  std::atomic<int> index_result{kNoResult};
  std::atomic<int> callback{0};
  std::atomic<int> handle_error{kNoResult};
  UVPP_GO(thread.loop(), SelectHandleCaseTask(std::move(child), &index_result, &callback,
                                              &handle_error));
  CHECK_TRUE(WaitFor([&]() { return index_result.load() != kNoResult; }, 3s));
  CHECK_EQ(index_result.load(), 0);
  CHECK_EQ(callback.load(), 1);
  CHECK_EQ(handle_error.load(), 0);
  CHECK_EQ(ran.load(), 1);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_parity, select_is_randomized_among_ready_cases) {
  LoopThread thread("uvpp.go_parity.select.fair");
  CHECK_EQ(thread.Start(), 0);

  auto a = std::make_shared<Channel<int>>(1);
  auto b = std::make_shared<Channel<int>>(1);
  std::atomic<int> first{0};
  std::atomic<int> second{0};
  UVPP_GO(thread.loop(), SelectFairnessTask(a.get(), b.get(), &first, &second));
  CHECK_TRUE(WaitFor([&]() { return first.load() + second.load() == 64; }, 3s));
  CHECK_TRUE(first.load() > 0);
  CHECK_TRUE(second.load() > 0);
  CHECK_EQ(a->Len(), static_cast<std::size_t>(0));
  CHECK_EQ(b->Len(), static_cast<std::size_t>(0));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_parity, context_values_derivation_and_timeout) {
  LoopThread thread("uvpp.go_parity.context");
  CHECK_EQ(thread.Start(), 0);

  Context root = Context::Background().WithValue("tenant", std::string("acme"));
  root = root.WithValue("tenant", std::string("shadow")).WithValue("n", 7);
  CHECK_EQ(*root.Value<std::string>("tenant"), std::string("shadow"));
  CHECK_EQ(*root.Value<int>("n"), 7);
  CHECK_TRUE(root.Value<int>("tenant") == nullptr);
  CHECK_TRUE(root.Value<std::string>("missing") == nullptr);
  CHECK_TRUE(!root.cancelled());

  // Parent cancellation propagates to a derived WithCancel child.
  CancelSource parent_source(thread.loop());
  Context parent(parent_source.Token());
  Context child = parent.WithCancel(thread.loop());
  CHECK_TRUE(!child.cancelled());
  parent_source.Cancel(UV_ECANCELED, "parent stopped");
  CHECK_TRUE(WaitFor([&]() { return child.cancelled(); }, 3s));
  CHECK_EQ(child.reason(), UV_ECANCELED);
  CHECK_TRUE(child.IsCanceled());
  CHECK_TRUE(!child.IsTimeout());
  CHECK_EQ(std::string(child.cause().text), std::string("parent stopped"));

  // A child cancelling itself does not cancel its parent.
  Context parent2 = Context::Background().WithCancel(thread.loop());
  Context child2 = parent2.WithCancel(thread.loop());
  child2.Cancel(UV_ECANCELED, "child stopped");
  CHECK_TRUE(child2.cancelled());
  CHECK_TRUE(!parent2.cancelled());

  std::atomic<int> recv_code{kNoResult};
  std::atomic<int> reason{0};
  std::atomic<int> is_timeout{0};
  std::atomic<int> tenant_ok{0};
  std::atomic<int> number{-1};
  std::atomic<int> wrong_type{0};
  UVPP_GO(thread.loop(), ContextTimeoutTask(thread.loop(), &recv_code, &reason, &is_timeout,
                                            &tenant_ok, &number, &wrong_type));
  CHECK_TRUE(WaitFor([&]() { return recv_code.load() != kNoResult; }, 3s));
  CHECK_EQ(recv_code.load(), UV_ECANCELED);
  CHECK_EQ(reason.load(), UV_ETIMEDOUT);
  CHECK_EQ(is_timeout.load(), 1);
  CHECK_EQ(tenant_ok.load(), 1);
  CHECK_EQ(number.load(), 7);
  CHECK_EQ(wrong_type.load(), 1);

  std::atomic<int> past_timeout{0};
  std::atomic<int> past_reason{0};
  UVPP_GO(thread.loop(), ContextDeadlinePastTask(thread.loop(), &past_timeout, &past_reason));
  CHECK_TRUE(WaitFor([&]() { return past_timeout.load() != 0; }, 3s));
  CHECK_EQ(past_timeout.load(), 1);
  CHECK_EQ(past_reason.load(), UV_ETIMEDOUT);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_parity, go_detach_and_join_helpers) {
  LoopThread thread("uvpp.go_parity.start");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> ran_go{0};
  Go(thread.loop(), SlowChild(&ran_go));
  CHECK_TRUE(WaitFor([&]() { return ran_go.load() == 1; }, 3s));

  std::atomic<int> ran_detach{0};
  Detach(Spawn(thread.loop(), SlowChild(&ran_detach)));
  CHECK_TRUE(WaitFor([&]() { return ran_detach.load() == 1; }, 3s));

  std::atomic<int> ran_join{0};
  std::atomic<int> join_code{kNoResult};
  UVPP_GO(thread.loop(), JoinChildTask(thread.loop(), &ran_join, &join_code));
  CHECK_TRUE(WaitFor([&]() { return join_code.load() != kNoResult; }, 3s));
  CHECK_EQ(join_code.load(), 0);
  CHECK_EQ(ran_join.load(), 1);

  thread.Stop();
  thread.Join();
}
