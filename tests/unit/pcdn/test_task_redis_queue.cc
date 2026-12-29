// v5.75.0: Redis 拉取队列与租约（`pcdn::deploy::RedisTaskQueue`，S5）。
//
// 用进程内假 `TaskRedisExecutor`（按真实键形执行 LPUSH/RPOP/PEXPIRE/LTRIM/
// SET NX PX / SET XX PX / EXISTS / DEL）：
//   1. 键计划字符串（`<p>:pull:{node}` / `<p>:lease:{task_id}`）与 Create 校验；
//   2. PushPull 入队（LPUSH + PEXPIRE + LTRIM）与 PopPull FIFO；
//   3. TryLease / RenewLease / LeaseAlive / ReleaseLease 的 NX / XX / 过期语义；
//   4. Dispatcher 端到端（RedisTaskQueue + MemoryTaskStore）：离线落 pull、租约失效重派与死信。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn.h>

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

namespace {

using namespace std::chrono_literals;
namespace deploy = uvpp::pcdn::deploy;
namespace resource = uvpp::pcdn::resource;
using deploy::Dispatcher;
using deploy::DispatcherDeps;
using deploy::DispatcherOptions;
using deploy::DispatchState;
using deploy::MemoryTaskStore;
using deploy::RedisTaskQueue;
using deploy::TaskPushChannel;
using deploy::TaskRedisExecutor;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::store::redis::Command;
using uvpp::store::redis::CommandOutcome;
using uvpp::store::redis::Reply;
using uvpp_test::Cell;

constexpr std::uint64_t kNow = 1'800'000'000'000ull;

std::uint64_t ParseU64(std::string_view text) {
  std::uint64_t value = 0;
  for (const char ch : text) value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  return value;
}

/// 进程内 Redis 子集（拉取队列 + 租约用到的命令），支持逻辑时间模拟 TTL。
class FakeTaskRedisExecutor final : public TaskRedisExecutor {
 public:
  std::map<std::string, std::deque<std::string>> lists;
  std::map<std::string, std::string> strings;
  std::map<std::string, std::uint64_t> expire_at;
  std::uint64_t now_ms = 0;
  int fail_next = 0;  ///< >0 时下一条命令返回错误

  bool Expired(const std::string& key) const {
    const auto it = expire_at.find(key);
    return it != expire_at.end() && it->second <= now_ms;
  }

  Reply Exec(const Command& cmd) {
    if (fail_next > 0) {
      --fail_next;
      return Reply::Error("ERR injected");
    }
    const std::string name(cmd.Arg(0));
    const std::string key(cmd.Arg(1));
    if (name == "LPUSH") {
      if (Expired(key)) lists.erase(key);
      lists[key].push_front(std::string(cmd.Arg(2)));
      return Reply::Integer(static_cast<std::int64_t>(lists[key].size()));
    }
    if (name == "RPOP") {
      if (Expired(key)) lists.erase(key);
      auto it = lists.find(key);
      if (it == lists.end() || it->second.empty()) return Reply::Nil();
      std::string value = std::move(it->second.back());
      it->second.pop_back();
      return Reply::Bulk(value);
    }
    if (name == "PEXPIRE") {
      expire_at[key] = now_ms + ParseU64(cmd.Arg(2));
      return Reply::Integer(1);
    }
    if (name == "LTRIM") {
      if (Expired(key)) lists.erase(key);
      auto it = lists.find(key);
      if (it != lists.end()) {
        const std::size_t keep = ParseU64(cmd.Arg(3)) + 1;
        while (it->second.size() > keep) it->second.pop_back();
      }
      return Reply::Status("OK");
    }
    if (name == "SET") {
      bool nx = false;
      bool xx = false;
      std::uint64_t px = 0;
      for (std::size_t i = 3; i < cmd.argc(); ++i) {
        const std::string_view opt = cmd.Arg(i);
        if (opt == "NX") nx = true;
        if (opt == "XX") xx = true;
        if (opt == "PX" && i + 1 < cmd.argc()) px = ParseU64(cmd.Arg(i + 1));
      }
      const bool exists = strings.count(key) != 0 && !Expired(key);
      if (nx && exists) return Reply::Nil();
      if (xx && !exists) return Reply::Nil();
      strings[key] = std::string(cmd.Arg(2));
      if (px != 0) {
        expire_at[key] = now_ms + px;
      } else {
        expire_at.erase(key);
      }
      return Reply::Status("OK");
    }
    if (name == "EXISTS") {
      if (Expired(key)) return Reply::Integer(0);
      return Reply::Integer(strings.count(key) != 0 || lists.count(key) != 0 ? 1 : 0);
    }
    if (name == "DEL") {
      lists.erase(key);
      strings.erase(key);
      expire_at.erase(key);
      return Reply::Integer(1);
    }
    return Reply::Error("ERR unknown command");
  }

  Task<Result<Reply>> Execute(const Command& command) override {
    co_return Result<Reply>(Exec(command));
  }

  Task<Result<std::vector<CommandOutcome>>> Pipeline(
      std::span<const Command> commands) override {
    std::vector<CommandOutcome> out;
    out.reserve(commands.size());
    for (const auto& command : commands) {
      CommandOutcome outcome;
      outcome.error = 0;
      outcome.reply = Exec(command);
      out.push_back(std::move(outcome));
    }
    co_return Result<std::vector<CommandOutcome>>(std::move(out));
  }
};

template <class T>
bool RunSync(LoopThread& thread, Task<Result<T>> task, Result<T>* out) {
  Cell<bool> done{false};
  auto result = std::make_shared<std::optional<Result<T>>>();
  UVPP_GO(thread.loop(), [](std::shared_ptr<std::optional<Result<T>>> slot, Task<Result<T>> body,
                            Cell<bool>* flag) -> Task<void> {
    slot->emplace(co_await std::move(body));
    *flag = true;
    co_return;
  }(result, std::move(task), &done));
  if (!uvpp_test::WaitFor([&]() { return done.get(); }, 5000ms)) return false;
  *out = std::move(**result);
  return true;
}

class OfflinePush final : public TaskPushChannel {
 public:
  Task<Result<bool>> Push(const resource::DeployTask&) override { co_return false; }
};

}  // namespace

UVPP_TEST(task_redis_queue, key_plan_and_validation) {
  CHECK_EQ(deploy::TaskPullKey("task", "node-a"), std::string("task:pull:node-a"));
  CHECK_EQ(deploy::TaskLeaseKey("task", "abc123"), std::string("task:lease:abc123"));
  CHECK_EQ(deploy::TaskPullKey("uvpp:task", "n"), std::string("uvpp:task:pull:n"));
  auto fake = std::make_shared<FakeTaskRedisExecutor>();
  CHECK_EQ(RedisTaskQueue::Create(nullptr).error(), UV_EINVAL);
  CHECK_EQ(RedisTaskQueue::Create(fake, "").error(), UV_EINVAL);
  auto q = RedisTaskQueue::Create(fake);
  CHECK_TRUE(static_cast<bool>(q));
  CHECK_EQ(q.value()->key_prefix(), std::string("task"));
}

UVPP_TEST(task_redis_queue, push_pull_and_lease_primitives) {
  auto fake = std::make_shared<FakeTaskRedisExecutor>();
  fake->now_ms = kNow;
  auto queue = RedisTaskQueue::Create(fake).value();
  LoopThread thread("uvpp.task.redis.queue");
  CHECK_EQ(thread.Start(), 0);

  // 参数校验
  Result<void> pushed = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, queue->PushPull("", "t1", 600000), &pushed));
  CHECK_EQ(pushed.error(), UV_EINVAL);
  CHECK_TRUE(RunSync(thread, queue->PushPull("node-a", "t1", 0), &pushed));
  CHECK_EQ(pushed.error(), UV_EINVAL);

  // PushPull：LPUSH + PEXPIRE + LTRIM
  CHECK_TRUE(RunSync(thread, queue->PushPull("node-a", "t1", 600000), &pushed));
  CHECK_TRUE(static_cast<bool>(pushed));
  CHECK_EQ(fake->lists["task:pull:node-a"].size(), 1u);
  CHECK_EQ(fake->lists["task:pull:node-a"].front(), std::string("t1"));
  CHECK_EQ(fake->expire_at["task:pull:node-a"], kNow + 600000u);
  CHECK_TRUE(RunSync(thread, queue->PushPull("node-a", "t2", 600000), &pushed));

  // PopPull：FIFO（LPUSH 后 RPOP → 先进先出：t1 先）
  Result<std::optional<std::string>> popped = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, queue->PopPull("node-a"), &popped));
  CHECK_TRUE(static_cast<bool>(popped));
  CHECK_EQ(popped.value().value_or(""), std::string("t1"));
  CHECK_TRUE(RunSync(thread, queue->PopPull("node-a"), &popped));
  CHECK_EQ(popped.value().value_or(""), std::string("t2"));
  CHECK_TRUE(RunSync(thread, queue->PopPull("node-a"), &popped));
  CHECK_TRUE(static_cast<bool>(popped));
  CHECK_TRUE(!popped.value().has_value());
  // 别的节点的队列互不影响
  CHECK_TRUE(RunSync(thread, queue->PopPull(""), &popped));
  CHECK_EQ(popped.error(), UV_EINVAL);

  // TryLease：SET NX PX
  Result<bool> leased = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, queue->TryLease("t1", 60'000, kNow), &leased));
  CHECK_TRUE(static_cast<bool>(leased));
  CHECK_TRUE(leased.value());
  CHECK_EQ(fake->strings["task:lease:t1"], std::string("1"));
  CHECK_EQ(fake->expire_at["task:lease:t1"], kNow + 60'000u);
  CHECK_TRUE(RunSync(thread, queue->TryLease("t1", 60'000, kNow), &leased));
  CHECK_TRUE(!leased.value());  // 已有租约

  // LeaseAlive + RenewLease（SET XX PX）
  Result<bool> alive = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, queue->LeaseAlive("t1", kNow + 30'000), &alive));
  CHECK_TRUE(alive.value());
  fake->now_ms = kNow + 30'000;
  CHECK_TRUE(RunSync(thread, queue->RenewLease("t1", 60'000, kNow + 30'000), &leased));
  CHECK_TRUE(leased.value());
  CHECK_EQ(fake->expire_at["task:lease:t1"], kNow + 90'000u);

  // 过期后：LeaseAlive false、Renew 失败、Try 能重新拿到
  fake->now_ms = kNow + 90'000;
  CHECK_TRUE(RunSync(thread, queue->LeaseAlive("t1", kNow + 90'000), &alive));
  CHECK_TRUE(!alive.value());
  CHECK_TRUE(RunSync(thread, queue->RenewLease("t1", 60'000, kNow + 90'000), &leased));
  CHECK_TRUE(!leased.value());
  CHECK_TRUE(RunSync(thread, queue->TryLease("t1", 60'000, kNow + 90'000), &leased));
  CHECK_TRUE(leased.value());
  CHECK_EQ(fake->expire_at["task:lease:t1"], kNow + 150'000u);

  // ReleaseLease：DEL
  CHECK_TRUE(RunSync(thread, queue->ReleaseLease("t1"), &pushed));
  CHECK_TRUE(static_cast<bool>(pushed));
  CHECK_TRUE(fake->strings.count("task:lease:t1") == 0u);

  // 命令错误向上传播（Reply::Error → UV_EIO）
  fake->fail_next = 1;
  CHECK_TRUE(RunSync(thread, queue->PopPull("node-a"), &popped));
  CHECK_EQ(popped.error(), UV_EIO);
  CHECK_TRUE(RunSync(thread, queue->PushPull("", "t1", 1), &pushed));
  CHECK_EQ(pushed.error(), UV_EINVAL);
  CHECK_TRUE(RunSync(thread, queue->LeaseAlive("", kNow), &alive));
  CHECK_EQ(alive.error(), UV_EINVAL);
}

UVPP_TEST(task_redis_queue, dispatcher_end_to_end_with_redis_queue) {
  auto fake = std::make_shared<FakeTaskRedisExecutor>();
  fake->now_ms = kNow;
  auto queue = RedisTaskQueue::Create(fake).value();
  auto store = std::make_shared<MemoryTaskStore>();
  DispatcherDeps deps;
  deps.store = store;
  deps.queue = queue;
  deps.push = std::make_shared<OfflinePush>();
  deps.options = DispatcherOptions{};
  auto dispatcher = Dispatcher::Create(std::move(deps)).value();

  LoopThread thread("uvpp.task.redis.dispatcher");
  CHECK_EQ(thread.Start(), 0);

  resource::DeployTask task;
  task.task_id = resource::PlanTaskId(9, "node-a", 1);
  task.group = 9;
  task.target_node = "node-a";
  task.priority = 3;
  task.deadline_unix_ms = kNow + 10'000'000;

  Result<deploy::DispatchOutcome> out = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, dispatcher->Dispatch(task, kNow), &out));
  CHECK_TRUE(static_cast<bool>(out));
  CHECK_TRUE(out.value().created);
  CHECK_TRUE(!out.value().pushed);
  CHECK_EQ(fake->lists["task:pull:node-a"].size(), 1u);
  CHECK_EQ(fake->expire_at["task:lease:" + task.task_id], kNow + 60'000u);
  CHECK_EQ(fake->lists["task:pull:node-a"].front(), task.task_id);

  // Pull 领取：租约重建、队列清空、状态 running。
  Result<std::optional<resource::DeployTask>> pulled = Error(UV_EIO);
  fake->now_ms = kNow + 10'000;
  CHECK_TRUE(RunSync(thread, dispatcher->Pull("node-a", kNow + 10'000), &pulled));
  CHECK_TRUE(static_cast<bool>(pulled));
  CHECK_TRUE(pulled.value().has_value());
  CHECK_EQ(pulled.value()->task_id, task.task_id);
  CHECK_EQ(store->records.at(task.task_id).state, DispatchState::kRunning);
  CHECK_EQ(fake->expire_at["task:lease:" + task.task_id], kNow + 10'000u + 60'000u);
  CHECK_TRUE(fake->lists["task:pull:node-a"].empty());

  // 节点不再续租：3 次 Sweep 各记 1 miss → 重派回 pull 队列；再 3 次 → 死信。
  Result<deploy::SweepResult> sw = Error(UV_EIO);
  std::uint64_t now = kNow + 10'000;
  auto sweep_once = [&]() -> bool {
    now += 61'000;
    fake->now_ms = now;
    if (!RunSync(thread, dispatcher->Sweep(now), &sw)) return false;
    return static_cast<bool>(sw);
  };
  for (int i = 0; i < 2; ++i) {
    CHECK_TRUE(sweep_once());
    CHECK_EQ(sw.value().lease_misses, 1u);
    CHECK_EQ(sw.value().requeued, 0u);
  }
  CHECK_TRUE(sweep_once());
  CHECK_EQ(sw.value().requeued, 1u);
  CHECK_EQ(store->records.at(task.task_id).attempts, 1u);
  CHECK_EQ(fake->lists["task:pull:node-a"].size(), 1u);

  for (int attempt = 2; attempt <= 3; ++attempt) {
    for (int i = 0; i < 2; ++i) CHECK_TRUE(sweep_once());
    CHECK_TRUE(sweep_once());
    CHECK_EQ(sw.value().requeued, 1u);
    CHECK_EQ(store->records.at(task.task_id).attempts, static_cast<std::uint32_t>(attempt));
  }
  CHECK_EQ(fake->lists["task:pull:node-a"].size(), 3u);

  for (int i = 0; i < 2; ++i) {
    CHECK_TRUE(sweep_once());
    CHECK_EQ(sw.value().dead_lettered, 0u);
  }
  CHECK_TRUE(sweep_once());
  CHECK_EQ(sw.value().dead_lettered, 1u);
  CHECK_EQ(store->records.at(task.task_id).state, DispatchState::kFailed);
  CHECK_EQ(store->dead_letters.size(), 1u);
  CHECK_TRUE(fake->strings.count("task:lease:" + task.task_id) == 0u);
}

#endif  // UVPP_HAS_REDIS