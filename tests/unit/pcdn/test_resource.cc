// 资源水位测试（uvpp::resource::Registry / Slot，以及与 Handle 的自动扣账）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/pcdn/resource.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::resource::Kind;
using uvpp::resource::Limits;
using uvpp::resource::Options;
using uvpp::resource::Registry;
using uvpp::resource::Slot;

/// 从 `Result<Slot>` 里把名额取出来（Slot 不可拷贝，只能 move）。
Slot Take(uvpp::Result<Slot> result) { return std::move(result).value(); }

}  // namespace

// ---------------------------------------------------------------------------
// 1. 到硬上限就拒绝；Slot 析构即归还
// ---------------------------------------------------------------------------

UVPP_TEST(resource, reserve_refuses_at_the_hard_limit_and_slot_releases) {
  Options options;
  options.kinds[uvpp::resource::Index(Kind::kConnection)] = Limits{0, 2};
  Registry registry(options);
  CHECK_EQ(registry.Current(Kind::kConnection), static_cast<std::uint64_t>(0));

  auto first = registry.Reserve(Kind::kConnection, "peer-a");
  CHECK_TRUE(static_cast<bool>(first));
  auto second = registry.Reserve(Kind::kConnection, "peer-a");
  CHECK_TRUE(static_cast<bool>(second));
  CHECK_EQ(registry.Current(Kind::kConnection), static_cast<std::uint64_t>(2));
  CHECK_EQ(registry.Tagged(Kind::kConnection, "peer-a"), static_cast<std::uint64_t>(2));

  auto third = registry.Reserve(Kind::kConnection, "peer-b");
  CHECK_FALSE(static_cast<bool>(third));
  CHECK_EQ(third.error(), UV_EMFILE);
  CHECK_EQ(registry.Current(Kind::kConnection), static_cast<std::uint64_t>(2));  // 拒了不加
  CHECK_EQ(registry.Get().refusals, static_cast<std::uint64_t>(1));

  first.value().Release();  // 主动归还
  CHECK_EQ(registry.Current(Kind::kConnection), static_cast<std::uint64_t>(1));
  CHECK_EQ(registry.Tagged(Kind::kConnection, "peer-a"), static_cast<std::uint64_t>(1));

  auto fourth = registry.Reserve(Kind::kConnection, "peer-b");
  CHECK_TRUE(static_cast<bool>(fourth));
  CHECK_EQ(registry.Tagged(Kind::kConnection, "peer-b"), static_cast<std::uint64_t>(1));

  // 其余二类的上限默认是 0 = 不限，不受影响。
  CHECK_TRUE(static_cast<bool>(registry.Reserve(Kind::kFd, "x")));
}

// ---------------------------------------------------------------------------
// 2. Slot 的移动语义：移动后源对象不再归还（不能双重释放）
// ---------------------------------------------------------------------------

UVPP_TEST(resource, slot_move_does_not_double_release) {
  Registry registry;
  auto slot = registry.Reserve(Kind::kCoroutine, "task");
  CHECK_TRUE(static_cast<bool>(slot));
  CHECK_EQ(registry.Current(Kind::kCoroutine), static_cast<std::uint64_t>(1));

  Slot moved = std::move(slot.value());
  CHECK_FALSE(slot.value().held());
  CHECK_TRUE(moved.held());
  CHECK_EQ(registry.Current(Kind::kCoroutine), static_cast<std::uint64_t>(1));

  {
    Slot second = std::move(moved);
    CHECK_EQ(registry.Current(Kind::kCoroutine), static_cast<std::uint64_t>(1));
  }  // second 析构 → 归还一次
  CHECK_EQ(registry.Current(Kind::kCoroutine), static_cast<std::uint64_t>(0));
  // moved 仍标记为"已移走"：它的析构不会再减一次。
  CHECK_FALSE(moved.held());
}

// ---------------------------------------------------------------------------
// 3. 越线告警只报一次，回落到一半以下以下才重新武装
// ---------------------------------------------------------------------------

UVPP_TEST(resource, warn_fires_once_and_rearms_only_below_half) {
  Options options;
  options.kinds[uvpp::resource::Index(Kind::kCoroutine)] = Limits{/*warn=*/3, /*hard=*/0};
  Registry registry(options);

  std::vector<std::uint64_t> seen;
  registry.SetWarnHandler([&](Kind kind, std::uint64_t current) {
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(Kind::kCoroutine));
    seen.push_back(current);
  });

  Slot a = Take(registry.Reserve(Kind::kCoroutine, "a"));
  Slot b = Take(registry.Reserve(Kind::kCoroutine, "b"));
  CHECK_EQ(seen.size(), static_cast<std::size_t>(0));  // 2 < 3，还没越线
  Slot c = Take(registry.Reserve(Kind::kCoroutine, "c"));
  CHECK_EQ(seen.size(), static_cast<std::size_t>(1));  // 第 3 个越过 warn=3
  CHECK_EQ(seen[0], static_cast<std::uint64_t>(3));

  a.Release();  // 2 >= 3/2=1：不解除
  Slot d = Take(registry.Reserve(Kind::kCoroutine, "d"));
  CHECK_EQ(seen.size(), static_cast<std::size_t>(1));  // 没有重复告警

  b.Release();
  c.Release();
  d.Release();  // 0 < 1：解除
  Slot e = Take(registry.Reserve(Kind::kCoroutine, "e"));
  Slot f = Take(registry.Reserve(Kind::kCoroutine, "f"));
  CHECK_EQ(seen.size(), static_cast<std::size_t>(1));
  Slot g = Take(registry.Reserve(Kind::kCoroutine, "g"));
  CHECK_EQ(seen.size(), static_cast<std::size_t>(2));  // 再次越线 → 再报一次
  CHECK_EQ(seen[1], static_cast<std::uint64_t>(3));
  CHECK_EQ(registry.Get().warnings, static_cast<std::uint64_t>(2));
}

// ---------------------------------------------------------------------------
// 4. 归属记账：按 tag 统计，归零即清；tag 表有上限
// ---------------------------------------------------------------------------

UVPP_TEST(resource, tags_are_attributed_and_bounded) {
  Options options;
  options.max_tags = 3;
  Registry registry(options);

  registry.Acquire(Kind::kFd, "stream-1");
  registry.Acquire(Kind::kFd, "stream-1");
  registry.Acquire(Kind::kFd, "stream-2");
  CHECK_EQ(registry.Tagged(Kind::kFd, "stream-1"), static_cast<std::uint64_t>(2));
  CHECK_EQ(registry.Tagged(Kind::kFd, "stream-2"), static_cast<std::uint64_t>(1));
  CHECK_EQ(registry.Current(Kind::kFd), static_cast<std::uint64_t>(3));

  // 第 4、5 个 tag 超了表上限：不记归属，但总数照常。
  registry.Acquire(Kind::kFd, "stream-3");
  registry.Acquire(Kind::kFd, "stream-4");
  CHECK_EQ(registry.Current(Kind::kFd), static_cast<std::uint64_t>(5));
  CHECK_EQ(registry.Tagged(Kind::kFd, "stream-4"), static_cast<std::uint64_t>(0));

  registry.Release(Kind::kFd, "stream-1");
  registry.Release(Kind::kFd, "stream-1");
  CHECK_EQ(registry.Tagged(Kind::kFd, "stream-1"), static_cast<std::uint64_t>(0));
  CHECK_EQ(registry.Current(Kind::kFd), static_cast<std::uint64_t>(3));
}

// ---------------------------------------------------------------------------
// 5. 释放多于持有不会下溢
// ---------------------------------------------------------------------------

UVPP_TEST(resource, release_without_acquire_never_underflows) {
  Registry registry;
  registry.Release(Kind::kHandle, "ghost");
  registry.Release(Kind::kHandle, "ghost");
  CHECK_EQ(registry.Current(Kind::kHandle), static_cast<std::uint64_t>(0));
  registry.Acquire(Kind::kHandle, "real");
  CHECK_EQ(registry.Current(Kind::kHandle), static_cast<std::uint64_t>(1));
  registry.Release(Kind::kHandle, "real");
  registry.Release(Kind::kHandle, "real");  // 多放一次
  CHECK_EQ(registry.Current(Kind::kHandle), static_cast<std::uint64_t>(0));
}

// ---------------------------------------------------------------------------
// 6. 与 Handle 的计数守恒：2000 个句柄创建 → 分批销毁 → 回到零
// ---------------------------------------------------------------------------

UVPP_TEST(resource, handle_count_is_conserved_across_create_and_destroy) {
  Registry& global = Registry::Global();
  const std::uint64_t baseline = global.Current(Kind::kHandle);

  uvpp::LoopThread thread("uvpp.resource.handles");
  CHECK_EQ(thread.Start(), 0);

  std::vector<std::shared_ptr<uvpp::Timer>> timers;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    timers.reserve(2000);
    for (int i = 0; i < 2000; ++i) {
      auto timer = uvpp::Timer::Create(thread.loop());
      timers.push_back(timer);
    }
    for (auto& timer : timers) {
      timer->Close();
    }
    timers.clear();
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return thread.loop()->PendingTasks() == 0; }, 3s));
  thread.Stop();
  thread.Join();

  // 所有 Timer 都已销毁；计数必须回到基线（不能多也不能少）。
  CHECK_EQ(global.Current(Kind::kHandle), baseline);
}