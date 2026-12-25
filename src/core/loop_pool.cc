// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop_pool.h>

#include <algorithm>
#include <chrono>
#include <system_error>
#include <utility>

#include <uvpp/core/error.h>

namespace uvpp {
namespace {

std::size_t ResolveWorkers(std::size_t requested) noexcept {
  if (requested != 0) {
    return requested;
  }
  const unsigned hw = std::thread::hardware_concurrency();
  return hw == 0 ? 1 : static_cast<std::size_t>(hw);
}

}  // namespace

std::shared_ptr<LoopPool> LoopPool::Create(int* error) { return Create(Options{}, error); }

std::shared_ptr<LoopPool> LoopPool::Create(Options options, int* error) {
  detail::StoreError(error, 0);
  std::shared_ptr<LoopPool> pool(new LoopPool(std::move(options), error));
  if (pool->init_error_ < 0) {
    return nullptr;
  }
  return pool;
}

LoopPool::LoopPool(Options options, int* error) : options_(std::move(options)) {
  const std::size_t workers = ResolveWorkers(options_.workers);
  if (workers == 0) {
    init_error_ = UV_EINVAL;
    detail::StoreError(error, init_error_);
    return;
  }
  if (!options_.roles.empty() && options_.roles.size() != workers) {
    init_error_ = UV_EINVAL;
    detail::StoreError(error, init_error_);
    return;
  }
  if (options_.roles.empty()) {
    roles_.assign(workers, LoopRole::kIo);
  } else {
    for (const LoopRole role : options_.roles) {
      if (role != LoopRole::kIo && role != LoopRole::kCompute && role != LoopRole::kAuxiliary) {
        init_error_ = UV_EINVAL;
        detail::StoreError(error, init_error_);
        return;
      }
    }
    roles_ = options_.roles;
  }
  if (!options_.affinity_cpus.empty() && options_.affinity_cpus.size() != workers) {
    init_error_ = UV_EINVAL;
    detail::StoreError(error, init_error_);
    return;
  }
  affinity_applied_ = std::make_shared<std::atomic<std::size_t>>(0);
  affinity_failed_ = std::make_shared<std::atomic<std::size_t>>(0);
  affinity_last_error_ = std::make_shared<std::atomic<int>>(0);

  Loop::Options loop_options = options_.loop;
  if (options_.metrics_idle_time) {
    loop_options.metrics_idle_time = true;
  }

  threads_.reserve(workers);
  for (std::size_t i = 0; i < workers; ++i) {
    threads_.push_back(std::make_unique<LoopThread>(options_.name_prefix + "-" + std::to_string(i),
                                                    loop_options));
  }
}

LoopPool::~LoopPool() {
  Stop();
  Join();
}

int LoopPool::Start() {
  if (started_) {
    return UV_EALREADY;
  }
  if (threads_.empty()) {
    return init_error_ < 0 ? init_error_ : UV_EINVAL;
  }

  for (std::size_t i = 0; i < threads_.size(); ++i) {
    const int rc = threads_[i]->Start();
    if (rc < 0) {
      // Undo the workers that did start: a half-started pool is worse than none,
      // because the caller cannot tell which workers are alive.
      for (std::size_t j = 0; j < i; ++j) {
        threads_[j]->Stop();
        threads_[j]->Join();
      }
      return rc;
    }
  }

  cursor_.store(0, std::memory_order_relaxed);
  started_ = true;
  if (options_.cpu_affinity) {
    // 亲和是可选优化：worker 启动后各自在自身线程调用 uv_thread_setaffinity，
    // 失败只记账告警，不影响 Start() 成功（容器/cgroup 往往不允许改亲和）。
    for (std::size_t i = 0; i < threads_.size(); ++i) {
      const int requested_cpu =
          options_.affinity_cpus.empty() ? static_cast<int>(i) : options_.affinity_cpus[i];
      if (requested_cpu < 0) {
        continue;
      }
      Loop* loop = threads_[i]->loop();
      if (loop == nullptr) {
        affinity_failed_->fetch_add(1, std::memory_order_relaxed);
        affinity_last_error_->store(UV_EINVAL, std::memory_order_relaxed);
        continue;
      }
      auto applied = affinity_applied_;
      auto failed = affinity_failed_;
      auto last_error = affinity_last_error_;
      (void)loop->Post([requested_cpu, applied, failed, last_error]() {
        const int mask_size = uv_cpumask_size();
        if (mask_size <= 0 || requested_cpu >= mask_size) {
          failed->fetch_add(1, std::memory_order_relaxed);
          last_error->store(mask_size <= 0 ? mask_size : UV_EINVAL, std::memory_order_relaxed);
          return;
        }
        // libuv 的 cpumask 是"每个 CPU 一个字节"（非位图）：1 表示允许运行。
        std::vector<char> mask(static_cast<std::size_t>(mask_size), 0);
        mask[static_cast<std::size_t>(requested_cpu)] = 1;
        uv_thread_t self = uv_thread_self();
        const int rc = uv_thread_setaffinity(&self, mask.data(), nullptr, mask.size());
        if (rc < 0) {
          failed->fetch_add(1, std::memory_order_relaxed);
          last_error->store(rc, std::memory_order_relaxed);
        } else {
          applied->fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
  }
  return 0;
}

void LoopPool::Stop() {
  for (auto& thread : threads_) {
    thread->Stop();
  }
}

void LoopPool::Join() {
  for (auto& thread : threads_) {
    thread->Join();
  }
  started_ = false;
}

bool LoopPool::IsRunning() const noexcept {
  // "The pool is up", not "every loop is inside uv_run() right now": the latter
  // is a state a just-started thread has not reached yet, so reporting it would
  // make the answer depend on thread scheduling.
  if (!started_) {
    return false;
  }
  for (const auto& thread : threads_) {
    Loop* loop = thread->loop();
    if (loop == nullptr || loop->IsClosed()) {
      return false;
    }
  }
  return true;
}

Loop* LoopPool::At(std::size_t index) const noexcept {
  if (index >= threads_.size()) {
    return nullptr;
  }
  return threads_[index]->loop();
}

LoopRole LoopPool::RoleOf(std::size_t index) const noexcept {
  return index < roles_.size() ? roles_[index] : LoopRole::kIo;
}

Loop* LoopPool::ForRole(LoopRole role) const noexcept {
  for (std::size_t i = 0; i < roles_.size(); ++i) {
    if (roles_[i] == role) {
      return At(i);
    }
  }
  return nullptr;
}

std::size_t LoopPool::CountRole(LoopRole role) const noexcept {
  return static_cast<std::size_t>(std::count(roles_.begin(), roles_.end(), role));
}

LoopPool::AffinityReport LoopPool::Affinity() const noexcept {
  AffinityReport report;
  report.requested = options_.cpu_affinity;
  if (affinity_applied_ != nullptr) {
    report.applied = affinity_applied_->load(std::memory_order_relaxed);
  }
  if (affinity_failed_ != nullptr) {
    report.failed = affinity_failed_->load(std::memory_order_relaxed);
  }
  if (affinity_last_error_ != nullptr) {
    report.last_error = affinity_last_error_->load(std::memory_order_relaxed);
  }
  return report;
}

Loop* LoopPool::Next() noexcept {
  const std::size_t count = threads_.size();
  if (count == 0) {
    return nullptr;
  }
  // A round-robin cursor rather than "least loaded": the pool has no idea what a
  // task costs, and pretending to know would only add a lock to the hot path.
  const std::size_t index = cursor_.fetch_add(1, std::memory_order_relaxed) % count;
  return At(index);
}

std::size_t LoopPool::IndexOfCurrentThread() const noexcept {
  const std::thread::id self = std::this_thread::get_id();
  for (std::size_t i = 0; i < threads_.size(); ++i) {
    Loop* loop = threads_[i]->loop();
    if (loop != nullptr && loop->thread_id() == self) {
      return i;
    }
  }
  return threads_.size();
}

bool LoopPool::Post(Loop::Task task) {
  Loop* loop = Next();
  if (loop == nullptr) {
    return false;
  }
  return loop->Post(std::move(task));
}

bool LoopPool::RunInLoop(std::size_t index, Loop::Task task) {
  Loop* loop = At(index);
  if (loop == nullptr) {
    return false;
  }
  return loop->Post(std::move(task));
}

bool LoopPool::RunInLoopSync(std::size_t index, Loop::Task task, std::chrono::milliseconds timeout) {
  Loop* loop = At(index);
  if (loop == nullptr) {
    return false;
  }
  return loop->RunInLoopSync(std::move(task), timeout);
}

std::vector<Loop::Metrics> LoopPool::Metrics(bool* ok) const {
  std::vector<Loop::Metrics> out(threads_.size());
  bool all_ok = true;
  for (std::size_t i = 0; i < threads_.size(); ++i) {
    Loop* loop = threads_[i]->loop();
    if (loop == nullptr) {
      all_ok = false;
      continue;
    }
    Loop::Metrics* slot = &out[i];
    const bool read = loop->RunInLoopSync([loop, slot]() { loop->GetMetrics(slot); });
    all_ok = all_ok && read;
  }
  if (ok != nullptr) {
    *ok = all_ok;
  }
  return out;
}

Loop::Metrics LoopPool::TotalMetrics(bool* ok) const {
  const std::vector<Loop::Metrics> per_worker = Metrics(ok);
  Loop::Metrics total;
  for (const Loop::Metrics& m : per_worker) {
    total.loop_count += m.loop_count;
    total.events += m.events;
    total.events_waiting += m.events_waiting;
    total.idle_time_ns += m.idle_time_ns;
    total.tasks_spawned += m.tasks_spawned;
    total.tasks_completed += m.tasks_completed;
    total.parks += m.parks;
    total.cancels += m.cancels;
    total.long_task_warnings += m.long_task_warnings;
    if (m.max_wait_ns > total.max_wait_ns) total.max_wait_ns = m.max_wait_ns;
    if (m.max_task_duration_ns > total.max_task_duration_ns) {
      total.max_task_duration_ns = m.max_task_duration_ns;
    }
    // Percentiles are per-loop histogram snapshots; a total across workers is
    // not meaningful without merging buckets, so TotalMetrics leaves the
    // p50/p95/p99 fields at zero and callers inspect Metrics() per worker.
    total.live_coroutines += m.live_coroutines;
  }
  return total;
}

void LoopPool::ForEach(const std::function<void(std::size_t, Loop*)>& fn) const {
  if (!fn) {
    return;
  }
  for (std::size_t i = 0; i < threads_.size(); ++i) {
    fn(i, threads_[i]->loop());
  }
}

}  // namespace uvpp
