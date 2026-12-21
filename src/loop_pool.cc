// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/loop_pool.h>

#include <algorithm>
#include <chrono>
#include <system_error>
#include <utility>

#include <uvpp/error.h>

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
