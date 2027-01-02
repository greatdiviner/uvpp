// v5.75.0: 部署任务下发（`uvpp::pcdn::deploy::Dispatcher`，PLAN-PCDN-SERVICES §3.5 / S5）。
//
// 内存介质（MemoryTaskStore / MemoryTaskQueue），OFF 树可跑：
//   1. push 通道在线：Dispatch → dispatched（lease 已建）→ Ack 续租进 running → Complete(done) 释放租约；
//   2. 节点离线（push 返回 false）或 push 通道报错：落 pull 队列；Pull 领取 → running → Complete(failed)；
//   3. 同 task_id 重复 Dispatch 幂等（不重下发、不再入队、只建一条记录）；
//   4. 终态再 Complete → UV_EPERM；不存在的 task → UV_ENOENT；终态 Ack → false；
//   5. Sweep：deadline 过期 → expired；租约失效连续 3 次 → 回收重派（attempts=1）→ 再 3 次 → attempts=4 进死信。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
namespace deploy = uvpp::pcdn::deploy;
namespace resource = uvpp::pcdn::resource;
using deploy::DispatchOutcome;
using deploy::Dispatcher;
using deploy::DispatcherDeps;
using deploy::DispatcherOptions;
using deploy::DispatchState;
using deploy::MemoryTaskQueue;
using deploy::MemoryTaskStore;
using deploy::TaskPushChannel;
using deploy::TaskRecord;
using resource::DeployTask;
using uvpp::Error;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;

constexpr std::uint64_t kNow = 1'800'000'000'000ull;

template <class T>
struct Slot {
  void Set(Result<T> value) {
    std::lock_guard<std::mutex> lock(mutex);
    value_.emplace(std::move(value));
  }
  std::optional<Result<T>> Get() {
    std::lock_guard<std::mutex> lock(mutex);
    return value_;
  }

 private:
  std::mutex mutex;
  std::optional<Result<T>> value_;
};

template <class T>
Result<T> Drive(Loop* loop, Task<Result<T>> task, std::chrono::milliseconds budget = 5000ms) {
  auto slot = std::make_shared<Slot<T>>();
  UVPP_GO(loop, [](std::shared_ptr<Slot<T>> out, Task<Result<T>> body) -> Task<void> {
    auto value = co_await std::move(body);
    out->Set(std::move(value));
  }(slot, std::move(task)));

  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    if (auto value = slot->Get(); value.has_value()) return std::move(*value);
    std::this_thread::sleep_for(1ms);
  }
  return Result<T>{Error(UV_ETIMEDOUT)};
}

class FakePushChannel final : public TaskPushChannel {
 public:
  bool online = true;
  bool fail = false;
  std::vector<DeployTask> pushes;

  Task<Result<bool>> Push(const DeployTask& task) override {
    if (fail) co_return Error(UV_EIO);
    pushes.push_back(task);
    co_return online;
  }
};

DeployTask MakeTask(std::uint64_t group, const std::string& node, std::uint64_t deadline) {
  DeployTask task;
  task.task_id = resource::PlanTaskId(group, node, 1);
  task.group = group;
  task.target_node = node;
  task.priority = 5;
  task.deadline_unix_ms = deadline;
  return task;
}

struct Fixture {
  std::shared_ptr<MemoryTaskStore> store = std::make_shared<MemoryTaskStore>();
  std::shared_ptr<MemoryTaskQueue> queue = std::make_shared<MemoryTaskQueue>();
  std::shared_ptr<FakePushChannel> push = std::make_shared<FakePushChannel>();
  std::shared_ptr<Dispatcher> dispatcher;
  Loop* loop = nullptr;
};

bool Build(Fixture* f) {
  DispatcherDeps deps;
  deps.store = f->store;
  deps.queue = f->queue;
  deps.push = f->push;
  deps.options = DispatcherOptions{};
  auto created = Dispatcher::Create(std::move(deps));
  if (!created) return false;
  f->dispatcher = created.value();
  return true;
}

}  // namespace

UVPP_TEST(dispatcher, push_ack_complete_happy_path) {
  Fixture f;
  CHECK_TRUE(Build(&f));
  auto loop_holder = Loop::Create();
  f.loop = loop_holder.get();

  const DeployTask task = MakeTask(100, "node-a", kNow + 60'000);
  // 调度事件必须留下一条 `pcdn.dispatch`（一任务一行，带 task.id / 目标节点 / push|pull）。
  uvpp_test::LogCapture logs;
  auto out = Drive(f.loop, f.dispatcher->Dispatch(task, kNow));
  CHECK_TRUE(static_cast<bool>(out));
  CHECK_TRUE(out.value().created);
  CHECK_TRUE(out.value().pushed);
  CHECK_EQ(out.value().state, DispatchState::kDispatched);
  CHECK_EQ(f.push->pushes.size(), 1u);
  CHECK_EQ(f.push->pushes[0].task_id, task.task_id);
  CHECK_TRUE(f.queue->pull_lists.empty());
  CHECK_TRUE(f.queue->lease_expire_ms.count(task.task_id) == 1u);

  auto ack = Drive(f.loop, f.dispatcher->Ack(task.task_id, kNow + 10'000));
  CHECK_TRUE(static_cast<bool>(ack));
  CHECK_TRUE(ack.value());
  CHECK_EQ(f.store->records.at(task.task_id).state, DispatchState::kRunning);

  auto done = Drive(f.loop, f.dispatcher->Complete(task.task_id, true, "ok", kNow + 20'000));
  CHECK_TRUE(static_cast<bool>(done));
  CHECK_EQ(done.value(), DispatchState::kDone);
  CHECK_EQ(f.store->records.at(task.task_id).state, DispatchState::kDone);
  CHECK_TRUE(f.queue->lease_expire_ms.count(task.task_id) == 0u);

  // 事件顺序：created → dispatched → ack → done。
  std::vector<std::string> kinds;
  for (const auto& ev : f.store->events) {
    if (ev.task_id == task.task_id) kinds.push_back(ev.kind);
  }
  CHECK_EQ(kinds.size(), 4u);
  CHECK_EQ(kinds[0], "created");
  CHECK_EQ(kinds[1], "dispatched");
  CHECK_EQ(kinds[2], "ack");
  CHECK_EQ(kinds[3], "done");

  {
    auto first = logs.FirstTag("pcdn.dispatch");
    CHECK_TRUE(first.has_value());
    if (first) {
      CHECK_EQ(first->message, "task dispatched");
      bool saw_task_id = false;
      for (const auto& field : first->fields) {
        if (field.key == "task.id") saw_task_id = (field.text == task.task_id);
      }
      CHECK_TRUE(saw_task_id);
    }
  }

  const auto stats = f.dispatcher->Stats();
  CHECK_EQ(stats.tasks_created, 1u);
  CHECK_EQ(stats.push_ok, 1u);
  CHECK_EQ(stats.acked, 1u);
  CHECK_EQ(stats.done, 1u);
}

UVPP_TEST(dispatcher, offline_falls_back_to_pull_and_pull_claims) {
  Fixture f;
  f.push->online = false;
  CHECK_TRUE(Build(&f));
  auto loop_holder = Loop::Create();
  f.loop = loop_holder.get();

  const DeployTask task = MakeTask(200, "node-b", kNow + 60'000);
  auto out = Drive(f.loop, f.dispatcher->Dispatch(task, kNow));
  CHECK_TRUE(static_cast<bool>(out));
  CHECK_TRUE(out.value().created);
  CHECK_TRUE(!out.value().pushed);
  CHECK_EQ(out.value().state, DispatchState::kDispatched);
  CHECK_EQ(f.queue->pull_lists["node-b"].size(), 1u);
  CHECK_EQ(f.store->records.at(task.task_id).detail, "pull");

  auto pulled = Drive(f.loop, f.dispatcher->Pull("node-b", kNow + 5'000));
  CHECK_TRUE(static_cast<bool>(pulled));
  CHECK_TRUE(pulled.value().has_value());
  CHECK_EQ(pulled.value()->task_id, task.task_id);
  CHECK_EQ(pulled.value()->group, 200u);
  CHECK_EQ(f.store->records.at(task.task_id).state, DispatchState::kRunning);
  CHECK_TRUE(f.queue->pull_lists["node-b"].empty());

  // 队列空了再拉 → nullopt。
  auto empty = Drive(f.loop, f.dispatcher->Pull("node-b", kNow + 6'000));
  CHECK_TRUE(static_cast<bool>(empty));
  CHECK_TRUE(!empty.value().has_value());

  // 别的节点拉不走它的任务（target 不匹配）。
  auto wrong = Drive(f.loop, f.dispatcher->Pull("node-x", kNow + 6'000));
  CHECK_TRUE(static_cast<bool>(wrong));
  CHECK_TRUE(!wrong.value().has_value());

  // push 通道报错同样退回 pull。
  Fixture g;
  g.push->fail = true;
  CHECK_TRUE(Build(&g));
  const DeployTask task2 = MakeTask(201, "node-c", kNow + 60'000);
  auto out2 = Drive(f.loop, g.dispatcher->Dispatch(task2, kNow));
  CHECK_TRUE(static_cast<bool>(out2));
  CHECK_TRUE(!out2.value().pushed);
  CHECK_EQ(g.queue->pull_lists["node-c"].size(), 1u);

  // Complete(false) → failed。
  auto failed = Drive(f.loop, f.dispatcher->Complete(task.task_id, false, "boom", kNow + 7'000));
  CHECK_TRUE(static_cast<bool>(failed));
  CHECK_EQ(failed.value(), DispatchState::kFailed);
  CHECK_EQ(f.store->records.at(task.task_id).detail, "boom");
  CHECK_EQ(f.dispatcher->Stats().failed, 1u);
}

UVPP_TEST(dispatcher, duplicate_dispatch_is_idempotent) {
  Fixture f;
  f.push->online = false;
  CHECK_TRUE(Build(&f));
  auto loop_holder = Loop::Create();
  f.loop = loop_holder.get();

  const DeployTask task = MakeTask(300, "node-d", kNow + 60'000);
  auto first = Drive(f.loop, f.dispatcher->Dispatch(task, kNow));
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_TRUE(first.value().created);
  auto second = Drive(f.loop, f.dispatcher->Dispatch(task, kNow + 1'000));
  CHECK_TRUE(static_cast<bool>(second));
  CHECK_TRUE(!second.value().created);
  CHECK_TRUE(!second.value().pushed);
  CHECK_EQ(second.value().state, DispatchState::kDispatched);
  CHECK_EQ(f.store->records.size(), 1u);
  CHECK_EQ(f.queue->pull_lists["node-d"].size(), 1u);  // 不再入队
  CHECK_EQ(f.push->pushes.size(), 1u);
  CHECK_EQ(f.dispatcher->Stats().tasks_created, 1u);
  CHECK_EQ(f.dispatcher->Stats().duplicates, 1u);

  // 节点只执行一次：Pull 一次后队列空。
  auto pulled = Drive(f.loop, f.dispatcher->Pull("node-d", kNow + 2'000));
  CHECK_TRUE(pulled && pulled.value().has_value());
  auto again = Drive(f.loop, f.dispatcher->Pull("node-d", kNow + 3'000));
  CHECK_TRUE(again && !again.value().has_value());
  // 已完成后再下发同 task_id：仍是幂等返回 done，不重新执行。
  auto fin = Drive(f.loop, f.dispatcher->Complete(task.task_id, true, "ok", kNow + 4'000));
  CHECK_TRUE(fin && fin.value() == DispatchState::kDone);
  auto third = Drive(f.loop, f.dispatcher->Dispatch(task, kNow + 5'000));
  CHECK_TRUE(third);
  CHECK_TRUE(!third.value().created);
  CHECK_EQ(third.value().state, DispatchState::kDone);
  CHECK_EQ(f.dispatcher->Stats().tasks_created, 1u);
}

UVPP_TEST(dispatcher, terminal_and_missing_task_errors) {
  Fixture f;
  CHECK_TRUE(Build(&f));
  auto loop_holder = Loop::Create();
  f.loop = loop_holder.get();

  auto missing = Drive(f.loop, f.dispatcher->Complete("nope", true, "", kNow));
  CHECK_TRUE(!missing);
  CHECK_EQ(missing.error(), UV_ENOENT);
  auto missing_ack = Drive(f.loop, f.dispatcher->Ack("nope", kNow));
  CHECK_TRUE(!missing_ack);
  CHECK_EQ(missing_ack.error(), UV_ENOENT);
  auto invalid = Drive(f.loop, f.dispatcher->Dispatch(DeployTask{}, kNow));
  CHECK_TRUE(!invalid);
  CHECK_EQ(invalid.error(), UV_EINVAL);

  const DeployTask task = MakeTask(400, "node-e", kNow + 60'000);
  auto out = Drive(f.loop, f.dispatcher->Dispatch(task, kNow));
  CHECK_TRUE(out && out.value().created);
  auto done = Drive(f.loop, f.dispatcher->Complete(task.task_id, true, "ok", kNow + 1'000));
  CHECK_TRUE(done && done.value() == DispatchState::kDone);
  auto twice = Drive(f.loop, f.dispatcher->Complete(task.task_id, false, "late", kNow + 2'000));
  CHECK_TRUE(!twice);
  CHECK_EQ(twice.error(), UV_EPERM);
  auto ack_after = Drive(f.loop, f.dispatcher->Ack(task.task_id, kNow + 3'000));
  CHECK_TRUE(ack_after);
  CHECK_TRUE(!ack_after.value());
  CHECK_EQ(f.store->records.at(task.task_id).state, DispatchState::kDone);
}

UVPP_TEST(dispatcher, sweep_expires_deadline) {
  Fixture f;
  f.push->online = false;
  CHECK_TRUE(Build(&f));
  auto loop_holder = Loop::Create();
  f.loop = loop_holder.get();

  const DeployTask task = MakeTask(500, "node-f", kNow + 10'000);
  auto out = Drive(f.loop, f.dispatcher->Dispatch(task, kNow));
  CHECK_TRUE(out && out.value().created);
  // 还没到 deadline：租约还活着（早期 now 在 TTL 内）→ 无动作。
  auto early = Drive(f.loop, f.dispatcher->Sweep(kNow + 5'000));
  CHECK_TRUE(early);
  CHECK_EQ(early.value().scanned, 1u);
  CHECK_EQ(early.value().expired, 0u);
  CHECK_EQ(early.value().lease_misses, 0u);
  CHECK_EQ(f.store->records.at(task.task_id).state, DispatchState::kDispatched);
  // 到 deadline → expired，租约释放，不再出现在活跃列表里。
  auto late = Drive(f.loop, f.dispatcher->Sweep(kNow + 10'000));
  CHECK_TRUE(late);
  CHECK_EQ(late.value().expired, 1u);
  CHECK_EQ(f.store->records.at(task.task_id).state, DispatchState::kExpired);
  CHECK_TRUE(f.queue->lease_expire_ms.count(task.task_id) == 0u);
  auto again = Drive(f.loop, f.dispatcher->Sweep(kNow + 20'000));
  CHECK_TRUE(again);
  CHECK_EQ(again.value().scanned, 0u);
  CHECK_EQ(f.dispatcher->Stats().expired, 1u);
}

UVPP_TEST(dispatcher, lease_miss_retries_three_times_then_dead_letter) {
  Fixture f;
  f.push->online = false;  // 节点一直离线：重派只能进 pull 队列
  CHECK_TRUE(Build(&f));
  auto loop_holder = Loop::Create();
  f.loop = loop_holder.get();

  const DeployTask task = MakeTask(600, "node-g", kNow + 10'000'000);
  auto out = Drive(f.loop, f.dispatcher->Dispatch(task, kNow));
  CHECK_TRUE(out && out.value().created);

  std::uint64_t now = kNow;
  // 每 61 s 租约过期做一次 Sweep；连续 3 次 miss → 重派一次（attempts+1，lease_misses 清零）。
  for (std::uint32_t attempt = 1; attempt <= 3; ++attempt) {
    for (std::uint32_t miss = 1; miss <= 3; ++miss) {
      now += 61'000;
      auto sw = Drive(f.loop, f.dispatcher->Sweep(now));
      CHECK_TRUE(sw);
      if (miss < 3) {
        CHECK_EQ(sw.value().requeued, 0u);
        CHECK_EQ(sw.value().lease_misses, 1u);
        const TaskRecord& rec = f.store->records.at(task.task_id);
        CHECK_EQ(rec.state, DispatchState::kDispatched);
        CHECK_EQ(rec.lease_misses, miss);
        CHECK_EQ(rec.attempts, attempt - 1);
      } else {
        CHECK_EQ(sw.value().requeued, 1u);
        const TaskRecord& rec = f.store->records.at(task.task_id);
        CHECK_EQ(rec.state, DispatchState::kDispatched);
        CHECK_EQ(rec.lease_misses, 0u);
        CHECK_EQ(rec.attempts, attempt);
        // 重派重新入 pull 队列并建了新租约。
        CHECK_TRUE(f.queue->lease_expire_ms.count(task.task_id) == 1u);
      }
    }
  }
  CHECK_EQ(f.queue->pull_lists["node-g"].size(), 4u);  // 首次 + 3 次重派
  CHECK_EQ(f.dispatcher->Stats().retried, 3u);
  CHECK_TRUE(f.store->dead_letters.empty());

  // 再连续 3 次 miss：attempts 变 4 > max_attempts(3) → 死信。
  for (std::uint32_t miss = 1; miss <= 3; ++miss) {
    now += 61'000;
    auto sw = Drive(f.loop, f.dispatcher->Sweep(now));
    CHECK_TRUE(sw);
    if (miss < 3) {
      CHECK_EQ(sw.value().dead_lettered, 0u);
    } else {
      CHECK_EQ(sw.value().dead_lettered, 1u);
    }
  }
  const TaskRecord& rec = f.store->records.at(task.task_id);
  CHECK_EQ(rec.state, DispatchState::kFailed);
  CHECK_EQ(rec.attempts, 4u);
  CHECK_EQ(rec.detail, "dead_letter");
  CHECK_EQ(f.store->dead_letters.size(), 1u);
  CHECK_EQ(f.store->dead_letters[0].task_id, task.task_id);
  CHECK_EQ(f.dispatcher->Stats().dead_lettered, 1u);
  CHECK_EQ(f.dispatcher->Stats().lease_misses, 12u);
  CHECK_TRUE(f.queue->lease_expire_ms.count(task.task_id) == 0u);
  // 死信后不在活跃列表、不再被 Sweep 扫到。
  auto last = Drive(f.loop, f.dispatcher->Sweep(now + 61'000));
  CHECK_TRUE(last);
  CHECK_EQ(last.value().scanned, 0u);
}

UVPP_TEST(dispatcher, ack_after_lease_expiry_counts_miss) {
  Fixture f;
  CHECK_TRUE(Build(&f));
  auto loop_holder = Loop::Create();
  f.loop = loop_holder.get();

  const DeployTask task = MakeTask(700, "node-h", kNow + 10'000'000);
  auto out = Drive(f.loop, f.dispatcher->Dispatch(task, kNow));
  CHECK_TRUE(out && out.value().created && out.value().pushed);

  // 租约（60 s）已过期才 Ack：续租失败 → 返回 false，记一次 miss，任务保持 dispatched。
  auto late_ack = Drive(f.loop, f.dispatcher->Ack(task.task_id, kNow + 61'000));
  CHECK_TRUE(static_cast<bool>(late_ack));
  CHECK_TRUE(!late_ack.value());
  const TaskRecord& rec = f.store->records.at(task.task_id);
  CHECK_EQ(rec.state, DispatchState::kDispatched);
  CHECK_EQ(rec.lease_misses, 1u);
  CHECK_EQ(f.dispatcher->Stats().acked, 0u);
  CHECK_EQ(f.dispatcher->Stats().lease_misses, 1u);
}