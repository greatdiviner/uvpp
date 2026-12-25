// v3.53: cancellation causes, resource accounting and orphan inspection.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>
#include <uvpp/pcdn/resource.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelCause;
using uvpp::CancelSource;
using uvpp::CancelToken;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::resource::Kind;
using uvpp::resource::Limits;
using uvpp::resource::Options;
using uvpp::resource::Registry;

struct DeadlineOutcome {
  std::atomic<int> done{0};
  std::atomic<int> reason{0};
  std::string text;
};

Task<void> WaitForDeadline(uvpp::Loop* loop, DeadlineOutcome* out) {
  uvpp::Deadline deadline(loop, 15ms);
  (void)co_await uvpp::SleepFor(100ms, deadline.Token());
  out->reason.store(deadline.Token().reason(), std::memory_order_release);
  if (deadline.Token().cause().text != nullptr) out->text = deadline.Token().cause().text;
  out->done.store(1, std::memory_order_release);
  co_return;
}

Task<void> SleepUntilCancelled(CancelToken token, std::atomic<int>* done);

Task<void> SpawnChildrenAndCancel(uvpp::Loop* loop, std::atomic<int>* done,
                                  std::atomic<int>* children) {
  CancelSource root;
  for (int i = 0; i < 3; ++i) {
    CancelSource child = CancelSource::Derived(root.Token());
    UVPP_GO(loop, SleepUntilCancelled(child.Token(), children));
  }
  root.Cancel(UV_ECANCELED, "root shutdown");
  done->store(1, std::memory_order_release);
  co_return;
}

Task<void> SleepUntilCancelled(CancelToken token, std::atomic<int>* done) {
  for (int i = 0; i < 100 && !token.cancelled(); ++i) {
    (void)co_await uvpp::SleepFor(5ms, token);
  }
  done->fetch_add(1, std::memory_order_release);
  co_return;
}

}  // namespace

UVPP_TEST(cancellation, cause_defaults_to_canceled_and_first_cause_wins) {
  CancelSource source;
  CHECK_FALSE(source.cancelled());
  CHECK_EQ(source.cause().reason, 0);

  source.Cancel();
  CHECK_TRUE(source.cancelled());
  CHECK_EQ(source.Token().reason(), UV_ECANCELED);
  CHECK_TRUE(source.Token().cause().cancelled());
  CHECK_TRUE(source.Token().cause().text == nullptr);

  source.Cancel(UV_ETIMEDOUT, "later");
  CHECK_EQ(source.Token().reason(), UV_ECANCELED);
  CHECK_TRUE(source.Token().cause().text == nullptr);
}

UVPP_TEST(cancellation, derived_child_inherits_parent_cause_and_does_not_cancel_parent) {
  CancelSource parent;
  CancelSource child = CancelSource::Derived(parent.Token());
  child.Cancel(UV_EACCES, "child own");
  CHECK_EQ(child.Token().reason(), UV_EACCES);
  CHECK_FALSE(parent.cancelled());

  CancelSource other = CancelSource::Derived(parent.Token());
  parent.Cancel(UV_ECANCELED, "shutdown");
  const CancelCause inherited = other.Token().cause();
  CHECK_EQ(inherited.reason, UV_ECANCELED);
  CHECK_TRUE(inherited.text != nullptr);
  CHECK_EQ(std::string(inherited.text), std::string("shutdown"));
}

UVPP_TEST(cancellation, deadline_sets_timeout_cause) {
  LoopThread thread("uvpp.cancel.deadline");
  CHECK_EQ(thread.Start(), 0);
  DeadlineOutcome local;
  UVPP_GO(thread.loop(), WaitForDeadline(thread.loop(), &local));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return local.done.load() == 1; }, 5s));
  CHECK_EQ(local.reason.load(), UV_ETIMEDOUT);
  CHECK_EQ(local.text, std::string("deadline"));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource, counters_and_orphan_audit_track_live_tags) {
  Options options;
  options.kinds[uvpp::resource::Index(Kind::kFd)] = Limits{0, 1};
  Registry registry(options);

  auto a1 = registry.Reserve(Kind::kConnection, "peer-a");
  auto a2 = registry.Reserve(Kind::kConnection, "peer-a");
  auto b1 = registry.Reserve(Kind::kConnection, "peer-b");
  CHECK_TRUE(static_cast<bool>(a1));
  CHECK_TRUE(static_cast<bool>(a2));
  CHECK_TRUE(static_cast<bool>(b1));
  a1.value().Release();

  const auto snapshot = registry.Get();
  CHECK_EQ(snapshot.current[uvpp::resource::Index(Kind::kConnection)], 2u);
  CHECK_EQ(snapshot.acquired[uvpp::resource::Index(Kind::kConnection)], 3u);
  CHECK_EQ(snapshot.released[uvpp::resource::Index(Kind::kConnection)], 1u);

  const auto tags = registry.LiveTags(Kind::kConnection);
  CHECK_EQ(tags.size(), 2u);
  CHECK_EQ(tags[0].tag, std::string("peer-a"));
  CHECK_EQ(tags[0].count, 1u);
  CHECK_EQ(tags[1].tag, std::string("peer-b"));

  const auto audit = registry.Inspect();
  CHECK_EQ(audit.snapshot.current[uvpp::resource::Index(Kind::kConnection)], 2u);
  CHECK_EQ(audit.tags[uvpp::resource::Index(Kind::kConnection)].size(), 2u);
  CHECK_EQ(audit.untagged[uvpp::resource::Index(Kind::kConnection)], 0u);

  auto fd1 = registry.Reserve(Kind::kFd, "sock");
  CHECK_TRUE(static_cast<bool>(fd1));
  auto fd2 = registry.Reserve(Kind::kFd, "sock");
  CHECK_FALSE(static_cast<bool>(fd2));
  CHECK_EQ(fd2.error(), UV_EMFILE);
  CHECK_EQ(registry.Get().refusals, 1u);
}

UVPP_TEST(resource, coroutine_frames_are_counted_and_reclaimed) {
  Registry& global = Registry::Global();
  const auto baseline = global.Get();
  const std::size_t idx = uvpp::resource::Index(Kind::kCoroutine);
  const std::uint64_t base_current = baseline.current[idx];
  const std::uint64_t base_released = baseline.released[idx];

  LoopThread thread("uvpp.resource.coroutines");
  CHECK_EQ(thread.Start(), 0);
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(), SleepUntilCancelled(CancelToken{}, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load(std::memory_order_acquire) == 1; }, 5s));
  thread.Stop();
  thread.Join();

  const auto after = global.Get();
  CHECK_EQ(after.current[idx], base_current);
  CHECK_TRUE(after.released[idx] >= base_released + 1);
  CHECK_EQ(after.acquired[idx], baseline.acquired[idx] + (after.released[idx] - base_released));
}

UVPP_TEST(cancellation, root_cancel_reclaims_children_and_counts_return_to_baseline) {
  Registry& global = Registry::Global();
  const std::size_t coro_idx = uvpp::resource::Index(Kind::kCoroutine);
  const std::size_t handle_idx = uvpp::resource::Index(Kind::kHandle);
  const std::uint64_t base_coro = global.Current(Kind::kCoroutine);
  const std::uint64_t base_handles = global.Current(Kind::kHandle);

  LoopThread thread("uvpp.cancel.tree");
  CHECK_EQ(thread.Start(), 0);
  std::atomic<int> done{0};
  std::atomic<int> children{0};
  UVPP_GO(thread.loop(), SpawnChildrenAndCancel(thread.loop(), &done, &children));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load(std::memory_order_acquire) == 1; }, 5s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return children.load(std::memory_order_acquire) == 3; }, 5s));
  thread.Stop();
  thread.Join();

  CHECK_EQ(global.Current(Kind::kCoroutine), base_coro);
  CHECK_EQ(global.Current(Kind::kHandle), base_handles);
  CHECK_TRUE(coro_idx < uvpp::resource::kKindCount);
  CHECK_TRUE(handle_idx < uvpp::resource::kKindCount);
}