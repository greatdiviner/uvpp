// uvpp - pcdn::deploy::Dispatcher 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/deploy_dispatcher.h>

#include <uvpp/observability/log.h>
#include <uv.h>

#include <uvpp/core/error.h>

#include <algorithm>
#include <system_error>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace deploy {
namespace {

Result<void> Fail() { return Error(UV_EINVAL); }

std::string JsonRoute(const std::string& route) {
  std::string out = "{\"route\":\"";
  for (char c : route) {
    if (c == '"' || c == '\\') out.push_back('\\');
    out.push_back(c);
  }
  out += "\"}";
  return out;
}

resource::DeployTask ToDeployTask(const TaskRecord& record) {
  resource::DeployTask task;
  task.task_id = record.task_id;
  task.group = record.group;
  task.target_node = record.target_node;
  task.source_nodes = record.source_nodes;
  task.priority = record.priority;
  task.deadline_unix_ms = record.deadline_unix_ms;
  return task;
}

}  // namespace

std::string_view StateName(DispatchState state) noexcept {
  switch (state) {
    case DispatchState::kPending: return "pending";
    case DispatchState::kDispatched: return "dispatched";
    case DispatchState::kRunning: return "running";
    case DispatchState::kDone: return "done";
    case DispatchState::kFailed: return "failed";
    case DispatchState::kExpired: return "expired";
  }
  return "unknown";
}

std::ostream& operator<<(std::ostream& os, DispatchState state) {
  return os << StateName(state);
}

bool IsTerminal(DispatchState state) noexcept {
  return state == DispatchState::kDone || state == DispatchState::kFailed ||
         state == DispatchState::kExpired;
}

Result<void> DispatcherOptions::Validate() const {
  if (lease_ttl_ms == 0) return Fail();
  if (max_attempts == 0) return Fail();
  if (max_lease_misses == 0) return Fail();
  if (pull_ttl_ms == 0) return Fail();
  if (sweep_batch == 0) return Fail();
  return Result<void>{};
}

Dispatcher::Dispatcher(DispatcherDeps deps)
    : store_(std::move(deps.store)),
      queue_(std::move(deps.queue)),
      push_(std::move(deps.push)),
      options_(deps.options) {}

Result<std::shared_ptr<Dispatcher>> Dispatcher::Create(DispatcherDeps deps) {
  if (deps.store == nullptr) return Error(UV_EINVAL);
  if (deps.queue == nullptr) return Error(UV_EINVAL);
  auto valid = deps.options.Validate();
  if (!valid) return Error(valid.error());
  return std::shared_ptr<Dispatcher>(new Dispatcher(std::move(deps)));
}

Task<Result<bool>> Dispatcher::Route(const TaskRecord& record,
                                     const resource::DeployTask& task,
                                     std::uint64_t now_unix_ms) {
  bool pushed = false;
  if (push_ != nullptr) {
    auto pushed_result = co_await push_->Push(task);
    if (pushed_result && pushed_result.value()) pushed = true;
    // 通道报错与返回 false 同等处理：退回 pull 队列，不丢任务。
  }
  if (!pushed) {
    auto queued = co_await queue_->PushPull(record.target_node, record.task_id,
                                            options_.pull_ttl_ms);
    if (!queued) co_return Error(queued.error());
  }
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    if (pushed) {
      ++stats_.push_ok;
    } else {
      ++stats_.push_fallback_pull;
    }
  }
  // Dispatch 时由服务端先拿一份租约（NX）：节点 Ack 在租约过期前续租即续命。
  auto lease = co_await queue_->TryLease(record.task_id, options_.lease_ttl_ms, now_unix_ms);
  if (!lease) co_return Error(lease.error());
  (void)now_unix_ms;
  co_return pushed;
}

Task<Result<DispatchOutcome>> Dispatcher::Dispatch(const resource::DeployTask& task,
                                                   std::uint64_t now_unix_ms) {
  if (task.task_id.empty() || task.target_node.empty()) {
    co_return Error(UV_EINVAL);
  }
  TaskRecord record;
  record.task_id = task.task_id;
  record.group = task.group;
  record.target_node = task.target_node;
  record.source_nodes = task.source_nodes;
  record.priority = task.priority;
  record.deadline_unix_ms = task.deadline_unix_ms;
  record.state = DispatchState::kPending;
  record.created_unix_ms = now_unix_ms;
  record.updated_unix_ms = now_unix_ms;

  auto inserted = co_await store_->Insert(record);
  if (!inserted) co_return Error(inserted.error());
  if (!inserted.value()) {
    // 幂等：同 task_id 已存在，返回现有状态，不重下发。
    auto existing = co_await store_->Get(task.task_id);
    if (!existing) co_return Error(existing.error());
    DispatchOutcome outcome;
    outcome.created = false;
    outcome.state = existing.value().has_value() ? existing.value()->state
                                                  : DispatchState::kPending;
    {
      std::lock_guard<std::mutex> lock(stats_mutex_);
      ++stats_.duplicates;
    }
    // 调度事件（低频，一任务一行）：幂等命中不进新任务，但要知道发生过。
    if (log::Logger& lg = log::Default(); lg.Enabled(log::Level::kInfo, "pcdn.dispatch")) {
      const log::FieldValue fields[] = {
          log::Field("task.id", task.task_id),
          log::Field("pcdn.node", task.target_node),
          log::Field("pcdn.created", false),
          log::Field("pcdn.state", StateName(outcome.state)),
      };
      lg.LogWithFields(log::Level::kInfo, "pcdn.dispatch", "task already exists", fields);
    }
    co_return outcome;
  }

  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    ++stats_.tasks_created;
  }
  auto ev = co_await store_->AppendEvent(record.task_id, "created", "{}", now_unix_ms);
  if (!ev) co_return Error(ev.error());

  auto route_task = ToDeployTask(record);
  auto pushed_result = co_await Route(record, route_task, now_unix_ms);
  if (!pushed_result) co_return Error(pushed_result.error());
  const bool pushed = pushed_result.value();

  record.state = DispatchState::kDispatched;
  record.detail = pushed ? "push" : "pull";
  record.updated_unix_ms = now_unix_ms;
  auto saved = co_await store_->Save(record);
  if (!saved) co_return Error(saved.error());
  auto routed = co_await store_->AppendEvent(record.task_id, "dispatched",
                                             JsonRoute(record.detail), now_unix_ms);
  if (!routed) co_return Error(routed.error());

  DispatchOutcome outcome;
  outcome.created = true;
  outcome.pushed = pushed;
  outcome.state = DispatchState::kDispatched;
  if (log::Logger& lg = log::Default(); lg.Enabled(log::Level::kInfo, "pcdn.dispatch")) {
    const log::FieldValue fields[] = {
        log::Field("task.id", task.task_id),
        log::Field("pcdn.node", task.target_node),
        log::Field("pcdn.created", true),
        log::Field("pcdn.pushed", pushed),
        log::Field("pcdn.priority", static_cast<std::int64_t>(task.priority)),
        log::Field("pcdn.state", StateName(outcome.state)),
    };
    lg.LogWithFields(log::Level::kInfo, "pcdn.dispatch", "task dispatched", fields);
  }
  co_return outcome;
}

Task<Result<SweepResult>> Dispatcher::HandleDeadLease(TaskRecord record,
                                                      std::uint64_t now_unix_ms,
                                                      SweepResult* out) {
  ++record.lease_misses;
  ++out->lease_misses;
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    ++stats_.lease_misses;
  }
  auto ev = co_await store_->AppendEvent(record.task_id, "lease_miss", "{}", now_unix_ms);
  if (!ev) co_return Error(ev.error());

  if (record.lease_misses < options_.max_lease_misses) {
    record.updated_unix_ms = now_unix_ms;
    auto saved = co_await store_->Save(record);
    if (!saved) co_return Error(saved.error());
    co_return Result<SweepResult>(SweepResult{});
  }

  // 连续 max_lease_misses 次租约失效：回收重派，累计 attempts 超过 max_attempts 进死信。
  ++record.attempts;
  if (record.attempts > options_.max_attempts) {
    record.state = DispatchState::kFailed;
    record.detail = "dead_letter";
    record.updated_unix_ms = now_unix_ms;
    auto saved = co_await store_->Save(record);
    if (!saved) co_return Error(saved.error());
    auto released = co_await queue_->ReleaseLease(record.task_id);
    if (!released) co_return Error(released.error());
    auto dead = co_await store_->DeadLetter(record.task_id,
                                            "lease_miss_exhausted: attempts=" +
                                                std::to_string(record.attempts),
                                            now_unix_ms);
    if (!dead) co_return Error(dead.error());
    auto dead_ev = co_await store_->AppendEvent(record.task_id, "dead_letter",
                                                "{\"reason\":\"lease_miss_exhausted\"}",
                                                now_unix_ms);
    if (!dead_ev) co_return Error(dead_ev.error());
    ++out->dead_lettered;
    {
      std::lock_guard<std::mutex> lock(stats_mutex_);
      ++stats_.dead_lettered;
    }
    co_return Result<SweepResult>(SweepResult{});
  }

  auto released = co_await queue_->ReleaseLease(record.task_id);
  if (!released) co_return Error(released.error());
  auto route_task = ToDeployTask(record);
  auto pushed_result = co_await Route(record, route_task, now_unix_ms);
  if (!pushed_result) co_return Error(pushed_result.error());
  record.state = DispatchState::kDispatched;
  record.lease_misses = 0;
  record.detail = pushed_result.value() ? "retry_push" : "retry_pull";
  record.updated_unix_ms = now_unix_ms;
  auto saved = co_await store_->Save(record);
  if (!saved) co_return Error(saved.error());
  auto retried = co_await store_->AppendEvent(record.task_id, "retry",
                                              JsonRoute(record.detail), now_unix_ms);
  if (!retried) co_return Error(retried.error());
  ++out->requeued;
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    ++stats_.retried;
  }
  co_return Result<SweepResult>(SweepResult{});
}

Task<Result<bool>> Dispatcher::Ack(std::string_view task_id, std::uint64_t now_unix_ms) {
  auto loaded = co_await store_->Get(task_id);
  if (!loaded) co_return Error(loaded.error());
  if (!loaded.value().has_value()) {
    co_return Error(UV_ENOENT);
  }
  TaskRecord record = *loaded.value();
  if (IsTerminal(record.state)) co_return false;

  auto renewed = co_await queue_->RenewLease(task_id, options_.lease_ttl_ms, now_unix_ms);
  if (!renewed) co_return Error(renewed.error());
  if (!renewed.value()) {
    // 续租失败（租约已过期/被回收）：计一次 miss；达到上限时当场触发回收/死信语义。
    SweepResult scratch;
    auto handled = co_await HandleDeadLease(std::move(record), now_unix_ms, &scratch);
    if (!handled) co_return Error(handled.error());
    co_return false;
  }

  record.state = DispatchState::kRunning;
  record.lease_misses = 0;
  record.detail = "ack";
  record.updated_unix_ms = now_unix_ms;
  auto saved = co_await store_->Save(record);
  if (!saved) co_return Error(saved.error());
  auto ev = co_await store_->AppendEvent(record.task_id, "ack", "{}", now_unix_ms);
  if (!ev) co_return Error(ev.error());
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    ++stats_.acked;
  }
  co_return true;
}

Task<Result<DispatchState>> Dispatcher::Complete(std::string_view task_id, bool ok,
                                                 std::string_view detail,
                                                 std::uint64_t now_unix_ms) {
  auto loaded = co_await store_->Get(task_id);
  if (!loaded) co_return Error(loaded.error());
  if (!loaded.value().has_value()) {
    co_return Error(UV_ENOENT);
  }
  TaskRecord record = *loaded.value();
  if (IsTerminal(record.state)) co_return Error(UV_EPERM);
  record.state = ok ? DispatchState::kDone : DispatchState::kFailed;
  record.detail = std::string(detail);
  record.updated_unix_ms = now_unix_ms;
  auto saved = co_await store_->Save(record);
  if (!saved) co_return Error(saved.error());
  auto released = co_await queue_->ReleaseLease(task_id);
  if (!released) co_return Error(released.error());
  auto ev = co_await store_->AppendEvent(task_id, ok ? "done" : "failed",
                                         JsonRoute(record.detail), now_unix_ms);
  if (!ev) co_return Error(ev.error());
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    if (ok) {
      ++stats_.done;
    } else {
      ++stats_.failed;
    }
  }
  co_return record.state;
}

Task<Result<SweepResult>> Dispatcher::Sweep(std::uint64_t now_unix_ms) {
  SweepResult out;
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    ++stats_.sweep_calls;
  }
  auto listed = co_await store_->ListActive(options_.sweep_batch);
  if (!listed) co_return Error(listed.error());
  for (TaskRecord record : listed.value()) {
    ++out.scanned;
    if (record.state == DispatchState::kPending ||
        record.state == DispatchState::kDispatched) {
      if (record.deadline_unix_ms != 0 && now_unix_ms >= record.deadline_unix_ms) {
        record.state = DispatchState::kExpired;
        record.detail = "deadline";
        record.updated_unix_ms = now_unix_ms;
        auto saved = co_await store_->Save(record);
        if (!saved) co_return Error(saved.error());
        auto released = co_await queue_->ReleaseLease(record.task_id);
        if (!released) co_return Error(released.error());
        auto ev = co_await store_->AppendEvent(record.task_id, "expired", "{}",
                                               now_unix_ms);
        if (!ev) co_return Error(ev.error());
        ++out.expired;
        {
          std::lock_guard<std::mutex> lock(stats_mutex_);
          ++stats_.expired;
        }
        continue;
      }
    }
    if (record.state != DispatchState::kDispatched &&
        record.state != DispatchState::kRunning) {
      continue;
    }
    auto alive = co_await queue_->LeaseAlive(record.task_id, now_unix_ms);
    if (!alive) co_return Error(alive.error());
    if (alive.value()) continue;
    auto handled = co_await HandleDeadLease(std::move(record), now_unix_ms, &out);
    if (!handled) co_return Error(handled.error());
  }
  co_return out;
}

Task<Result<std::optional<resource::DeployTask>>> Dispatcher::Pull(
    std::string_view node_id, std::uint64_t now_unix_ms) {
  if (node_id.empty()) co_return Error(UV_EINVAL);
  constexpr std::size_t kMaxSkips = 32;
  for (std::size_t i = 0; i < kMaxSkips; ++i) {
    auto popped = co_await queue_->PopPull(node_id);
    if (!popped) co_return Error(popped.error());
    if (!popped.value().has_value()) co_return std::optional<resource::DeployTask>{};
    const std::string task_id = *popped.value();
    auto loaded = co_await store_->Get(task_id);
    if (!loaded) co_return Error(loaded.error());
    if (!loaded.value().has_value()) continue;
    TaskRecord record = *loaded.value();
    if (IsTerminal(record.state) || record.state != DispatchState::kDispatched ||
        record.target_node != node_id) {
      continue;
    }
    auto released = co_await queue_->ReleaseLease(task_id);
    if (!released) co_return Error(released.error());
    auto leased = co_await queue_->TryLease(task_id, options_.lease_ttl_ms, now_unix_ms);
    if (!leased) co_return Error(leased.error());
    if (!leased.value()) continue;  // 已被别人持有租约（在跑），跳过
    record.state = DispatchState::kRunning;
    record.lease_misses = 0;
    record.detail = "pull";
    record.updated_unix_ms = now_unix_ms;
    auto saved = co_await store_->Save(record);
    if (!saved) co_return Error(saved.error());
    auto ev = co_await store_->AppendEvent(task_id, "pulled", "{}", now_unix_ms);
    if (!ev) co_return Error(ev.error());
    {
      std::lock_guard<std::mutex> lock(stats_mutex_);
      ++stats_.pulled;
    }
    co_return std::optional<resource::DeployTask>{ToDeployTask(record)};
  }
  co_return std::optional<resource::DeployTask>{};
}

DispatcherStats Dispatcher::Stats() const {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  return stats_;
}

// ---- MemoryTaskStore ----

Task<Result<bool>> MemoryTaskStore::Insert(const TaskRecord& record) {
  if (records.count(record.task_id) != 0) co_return false;
  records.emplace(record.task_id, record);
  co_return true;
}

Task<Result<std::optional<TaskRecord>>> MemoryTaskStore::Get(std::string_view task_id) {
  auto it = records.find(std::string(task_id));
  if (it == records.end()) co_return std::optional<TaskRecord>{};
  co_return std::optional<TaskRecord>{it->second};
}

Task<Result<void>> MemoryTaskStore::Save(const TaskRecord& record) {
  if (records.count(record.task_id) == 0) {
    co_return Error(UV_ENOENT);
  }
  records[record.task_id] = record;
  co_return Result<void>{};
}

Task<Result<void>> MemoryTaskStore::AppendEvent(std::string_view task_id,
                                                std::string_view kind,
                                                std::string_view detail_json,
                                                std::uint64_t ts_ms) {
  events.push_back(Event{std::string(task_id), std::string(kind), std::string(detail_json),
                         ts_ms});
  co_return Result<void>{};
}

Task<Result<void>> MemoryTaskStore::DeadLetter(std::string_view task_id,
                                               std::string_view reason,
                                               std::uint64_t ts_ms) {
  for (DeadLetterRecord& existing : dead_letters) {
    if (existing.task_id == task_id) {
      existing.reason = std::string(reason);
      existing.ts_ms = ts_ms;
      co_return Result<void>{};
    }
  }
  dead_letters.push_back(
      DeadLetterRecord{std::string(task_id), std::string(reason), ts_ms});
  co_return Result<void>{};
}

Task<Result<std::vector<TaskRecord>>> MemoryTaskStore::ListActive(std::size_t limit) {
  std::vector<TaskRecord> active;
  for (const auto& [id, record] : records) {
    if (record.state == DispatchState::kDispatched ||
        record.state == DispatchState::kRunning) {
      active.push_back(record);
    }
  }
  std::sort(active.begin(), active.end(), [](const TaskRecord& a, const TaskRecord& b) {
    if (a.priority != b.priority) return a.priority > b.priority;
    if (a.created_unix_ms != b.created_unix_ms) return a.created_unix_ms < b.created_unix_ms;
    return a.task_id < b.task_id;
  });
  if (limit != 0 && active.size() > limit) active.resize(limit);
  co_return active;
}

// ---- MemoryTaskQueue ----

Task<Result<void>> MemoryTaskQueue::PushPull(std::string_view node_id,
                                             std::string_view task_id,
                                             std::uint32_t /*ttl_ms*/) {
  pull_lists[std::string(node_id)].push_back(std::string(task_id));
  co_return Result<void>{};
}

Task<Result<std::optional<std::string>>> MemoryTaskQueue::PopPull(std::string_view node_id) {
  auto it = pull_lists.find(std::string(node_id));
  if (it == pull_lists.end() || it->second.empty()) {
    co_return std::optional<std::string>{};
  }
  std::string id = std::move(it->second.front());
  it->second.pop_front();
  co_return std::optional<std::string>{std::move(id)};
}

Task<Result<bool>> MemoryTaskQueue::TryLease(std::string_view task_id, std::uint32_t ttl_ms,
                                             std::uint64_t now_ms) {
  const std::string key(task_id);
  auto it = lease_expire_ms.find(key);
  if (it != lease_expire_ms.end() && it->second > now_ms) co_return false;
  lease_expire_ms[key] = now_ms + ttl_ms;
  co_return true;
}

Task<Result<bool>> MemoryTaskQueue::RenewLease(std::string_view task_id, std::uint32_t ttl_ms,
                                               std::uint64_t now_ms) {
  const std::string key(task_id);
  auto it = lease_expire_ms.find(key);
  if (it == lease_expire_ms.end() || it->second <= now_ms) co_return false;
  it->second = now_ms + ttl_ms;
  co_return true;
}

Task<Result<bool>> MemoryTaskQueue::LeaseAlive(std::string_view task_id,
                                               std::uint64_t now_ms) {
  auto it = lease_expire_ms.find(std::string(task_id));
  co_return it != lease_expire_ms.end() && it->second > now_ms;
}

Task<Result<void>> MemoryTaskQueue::ReleaseLease(std::string_view task_id) {
  lease_expire_ms.erase(std::string(task_id));
  co_return Result<void>{};
}

}  // namespace deploy
}  // namespace pcdn
}  // namespace uvpp