// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/loop.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include <uvpp/async.h>
#include <uvpp/detail/loop_child.h>
#include <uvpp/error.h>
#include <uvpp/fs.h>
#include <uvpp/phases.h>
#include <uvpp/poll.h>
#include <uvpp/resolve.h>
#include <uvpp/signal.h>
#include <uvpp/timer.h>

namespace uvpp {
namespace {

/// Loop currently driving the calling thread (set by Run()/Poll()).
thread_local Loop* t_current_loop = nullptr;

/// Loops whose final uv_loop_close() reported a leftover handle. See
/// Loop::CloseFailures().
std::atomic<std::size_t> g_close_failures{0};

enum class LoopState {
  kCreated,
  kRunning,
  kStopping,
  kStopped,
  kClosed,
};

}  // namespace

struct Loop::Impl {
  explicit Impl(Loop::Options in_options) : options(std::move(in_options)) {}

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  uv_loop_t loop{};
  uv_async_t wakeup{};
  Options options;

  mutable std::mutex mutex;
  std::deque<Task> queue;
  std::atomic<bool> wakeup_armed{false};

  /// Non-handle objects bound to this loop (currently: the DNS resolver).
  std::vector<detail::LoopChild*> children;

  std::atomic<LoopState> state{LoopState::kCreated};
  std::thread::id thread;
  bool wakeup_initialized = false;
  bool loop_initialized = false;
  /// First failure of uv_loop_init()/uv_async_init(); reported by Create().
  int init_error = 0;
  std::atomic<bool> tearing_down{false};

  bool IsLoopThread() const { return std::this_thread::get_id() == thread; }

  /// True when the calling thread drives the loop, adopting it first if the loop
  /// was never run and nobody claimed it yet (the "manual iteration" style).
  bool AdoptDriverThread() {
    if (IsLoopThread()) {
      return true;
    }
    if (state.load(std::memory_order_acquire) == LoopState::kCreated &&
        thread == std::thread::id()) {
      thread = std::this_thread::get_id();
    }
    return IsLoopThread();
  }

  bool IsAliveState() const {
    const LoopState current = state.load(std::memory_order_acquire);
    return current != LoopState::kClosed && current != LoopState::kStopped;
  }

  void Drain(std::size_t budget) {
    std::size_t count = 0;
    for (;;) {
      Task task;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (queue.empty()) {
          return;
        }
        task = std::move(queue.front());
        queue.pop_front();
      }

      if (task) {
        task();
      }

      if (++count >= budget) {
        break;
      }
    }

    // Budget exhausted: make sure the remainder is picked up in the next
    // iteration instead of waiting for an unrelated event.
    if (!tearing_down.load(std::memory_order_acquire) && !wakeup_armed.exchange(true)) {
      uv_async_send(&wakeup);
    }
  }

  void DrainAll() {
    for (;;) {
      Task task;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (queue.empty()) {
          return;
        }
        task = std::move(queue.front());
        queue.pop_front();
      }
      if (task) {
        task();
      }
    }
  }

  /// Drops every queued task without running it.
  ///
  /// Called from the destructor: at that point the tasks' captures may already
  /// be dead (a task posted from a scope that has since been left), so running
  /// them is far more dangerous than losing them. Pending uv_close() requests
  /// are not lost - the teardown walks the loop and closes every handle anyway.
  void DiscardTasks() {
    std::deque<Task> discarded;
    {
      std::lock_guard<std::mutex> lock(mutex);
      discarded.swap(queue);
    }
  }

  std::size_t Pending() const {
    std::lock_guard<std::mutex> lock(mutex);
    return queue.size();
  }
};

std::shared_ptr<Loop> Loop::Create(Options options, int* error) {
  detail::StoreError(error, 0);
  std::shared_ptr<Loop> loop(new Loop(std::move(options), error));
  if (loop->impl_->init_error < 0) {
    return nullptr;
  }
  return loop;
}

Loop* Loop::Current() noexcept { return t_current_loop; }

Loop::Loop(Options options, int* error) : impl_(new Impl(std::move(options))) {
  Impl& impl = *impl_;

  int rc = uv_loop_init(&impl.loop);
  if (rc < 0) {
    impl.init_error = rc;
    detail::StoreError(error, rc);
    return;
  }
  impl.loop_initialized = true;

  rc = uv_async_init(&impl.loop, &impl.wakeup, &Loop::OnWakeup);
  if (rc < 0) {
    uv_loop_close(&impl.loop);
    impl.loop_initialized = false;
    impl.init_error = rc;
    detail::StoreError(error, rc);
    return;
  }
  impl.wakeup.data = &impl;
  impl.wakeup_initialized = true;
  // Deliberately *not* the creating thread: the loop thread is whoever calls
  // Run(). Until then nobody is "on the loop thread", which is what keeps
  // RunInLoopSync() from executing inline on the wrong thread.
  impl.thread = std::thread::id();
}

Loop::~Loop() {
  Impl& impl = *impl_;

  if (!impl.loop_initialized) {
    // uv_loop_init() failed: nothing to tear down.
    return;
  }

  const LoopState previous = impl.state.exchange(LoopState::kClosed);
  if (previous == LoopState::kRunning) {
    // The loop is still being driven by another thread: we cannot safely tear it
    // down from here. The supported way is LoopThread, which joins first.
    uv_stop(&impl.loop);
  }
  impl.tearing_down.store(true, std::memory_order_release);

  // 0. Stop the loop-bound objects that are not handles first (the DNS resolver
  //    and its helper thread). They must not post into the queue after step 1,
  //    and they need the loop to still be a valid object.
  {
    std::vector<detail::LoopChild*> children;
    {
      std::lock_guard<std::mutex> lock(impl.mutex);
      children.swap(impl.children);
    }
    for (detail::LoopChild* child : children) {
      if (child != nullptr) {
        child->OnLoopShutdown();
      }
    }
  }

  // 1. Drop queued work instead of running it: see DiscardTasks().
  impl.DiscardTasks();

  // 2. Collect every handle first: uv_walk() must not observe the queue being
  //    modified from inside its callback.
  std::vector<uv_handle_t*> nodes;
  nodes.reserve(16);
  uv_walk(
      &impl.loop,
      [](uv_handle_t* handle, void* arg) {
        if (handle != nullptr) {
          static_cast<std::vector<uv_handle_t*>*>(arg)->push_back(handle);
        }
      },
      &nodes);

  // 3. Close the internal wakeup together with the user handles, and *before*
  //    the drain loop: as long as it stays open it counts as an active handle,
  //    uv_loop_alive() would never turn false, and the drain below would always
  //    burn its whole budget (~2s) instead of finishing immediately.
  if (impl.wakeup_initialized) {
    impl.wakeup_initialized = false;
    uv_close(reinterpret_cast<uv_handle_t*>(&impl.wakeup), nullptr);
  }

  for (uv_handle_t* node : nodes) {
    if (node == reinterpret_cast<uv_handle_t*>(&impl.wakeup)) {
      continue;
    }
    auto* core = static_cast<HandleCore*>(node->data);
    if (core == nullptr) {
      continue;
    }
    core->close_requested.store(true, std::memory_order_release);
    // Detach first so the wrapper stops touching the core before it dies.
    if (Handle* owner = core->owner.exchange(nullptr, std::memory_order_acq_rel)) {
      owner->DetachCore();
    }
    detail::CloseCore(core);
  }

  // 4. Give libuv the chance to finish: close callbacks, in-flight work, ...
  //    Bounded, because a handle whose close callback never arrives (or a work
  //    request that is still queued) must not hang the destructor forever.
  int spins = 0;
  while (uv_loop_alive(&impl.loop) != 0 && spins < 1000) {
    uv_run(&impl.loop, UV_RUN_NOWAIT);
    if (spins > 32) {
      uv_sleep(1);
    }
    ++spins;
  }

  // 5. A leftover handle means somebody leaked a uv_xxx_t that uvpp does not
  //    own (or a handle that ignored the close). uv_loop_close() fails then and
  //    the loop memory is released with the Impl anyway.
  if (uv_loop_close(&impl.loop) != 0) {
    g_close_failures.fetch_add(1, std::memory_order_relaxed);
  }
}

std::size_t Loop::CloseFailures() noexcept {
  return g_close_failures.load(std::memory_order_relaxed);
}

std::size_t Loop::OpenHandleCount() const noexcept {
  if (!impl_->loop_initialized) {
    return 0;
  }
  std::size_t count = 0;
  uv_walk(
      const_cast<uv_loop_t*>(&impl_->loop),
      [](uv_handle_t* handle, void* arg) {
        if (handle != nullptr) {
          *static_cast<std::size_t*>(arg) += 1;
        }
      },
      &count);
  return count;
}

bool Loop::Run() {
  Impl& impl = *impl_;

  LoopState expected = LoopState::kCreated;
  if (!impl.state.compare_exchange_strong(expected, LoopState::kRunning)) {
    return false;
  }

  impl.thread = std::this_thread::get_id();

  Loop* previous = t_current_loop;
  t_current_loop = this;

  while (impl.state.load(std::memory_order_acquire) == LoopState::kRunning) {
    uv_run(&impl.loop, UV_RUN_DEFAULT);
    if (uv_loop_alive(&impl.loop) == 0) {
      break;
    }
  }

  t_current_loop = previous;
  impl.state.store(LoopState::kStopped, std::memory_order_release);
  return true;
}

bool Loop::RunOnce() {
  Impl& impl = *impl_;
  if (!impl.AdoptDriverThread()) {
    return false;
  }
  Loop* previous = t_current_loop;
  t_current_loop = this;
  uv_run(&impl.loop, UV_RUN_ONCE);
  t_current_loop = previous;
  return true;
}

bool Loop::RunNoWait() {
  Impl& impl = *impl_;
  if (!impl.AdoptDriverThread()) {
    return false;
  }
  Loop* previous = t_current_loop;
  t_current_loop = this;
  uv_run(&impl.loop, UV_RUN_NOWAIT);
  t_current_loop = previous;
  return true;
}

void Loop::Stop() {
  Impl& impl = *impl_;

  LoopState previous = impl.state.load(std::memory_order_acquire);
  while (previous != LoopState::kClosed && previous != LoopState::kStopped &&
         previous != LoopState::kStopping) {
    if (impl.state.compare_exchange_weak(previous, LoopState::kStopping, std::memory_order_acq_rel)) {
      break;
    }
  }

  if (previous == LoopState::kClosed || previous == LoopState::kStopped) {
    return;
  }

  if (impl.IsLoopThread()) {
    // Same thread: uv_stop() is trivially safe here.
    uv_stop(&impl.loop);
    return;
  }

  if (previous == LoopState::kRunning) {
    // Wake the loop up; the async callback notices kStopping and calls uv_stop()
    // from the loop thread (uv_stop() itself is not thread-safe).
    if (!impl.wakeup_armed.exchange(true, std::memory_order_acq_rel)) {
      uv_async_send(&impl.wakeup);
    }
  }
}

bool Loop::IsRunning() const noexcept { return impl_->state.load(std::memory_order_acquire) == LoopState::kRunning; }

bool Loop::IsClosed() const noexcept { return impl_->state.load(std::memory_order_acquire) == LoopState::kClosed; }

bool Loop::IsLoopThread() const noexcept { return impl_->IsLoopThread(); }

std::thread::id Loop::thread_id() const noexcept { return impl_->thread; }

bool Loop::Post(Task task) {
  if (!task) {
    return false;
  }

  Impl& impl = *impl_;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (!impl.IsAliveState()) {
      return false;
    }
    if (impl.queue.size() >= impl.options.max_pending_tasks) {
      return false;
    }
    impl.queue.push_back(std::move(task));
  }

  // libuv guarantees that everything written before uv_async_send() is visible to
  // the callback, and coalesces concurrent sends.
  if (!impl.wakeup_armed.exchange(true, std::memory_order_acq_rel)) {
    uv_async_send(&impl.wakeup);
  }
  return true;
}

bool Loop::RunInLoop(Task task) { return Post(std::move(task)); }

bool Loop::RunInLoopSync(Task task, std::chrono::milliseconds timeout) {
  if (!task) {
    return false;
  }

  if (IsLoopThread()) {
    // Running the task inline keeps this usable from inside a callback without
    // deadlocking on itself.
    task();
    return true;
  }

  struct SyncState {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
  };

  auto state = std::make_shared<SyncState>();
  const bool posted = Post([state, task = std::move(task)]() mutable {
    task();
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->done = true;
    }
    state->cv.notify_all();
  });

  if (!posted) {
    return false;
  }

  std::unique_lock<std::mutex> lock(state->mutex);
  return state->cv.wait_for(lock, timeout, [&state]() { return state->done; });
}

std::size_t Loop::PendingTasks() const { return impl_->Pending(); }

uv_loop_t* Loop::raw() noexcept { return &impl_->loop; }

const uv_loop_t* Loop::raw() const noexcept { return &impl_->loop; }

void Loop::UpdateTime() { uv_update_time(&impl_->loop); }

void Loop::OnWakeup(uv_async_t* handle) {
  auto* impl = static_cast<Impl*>(handle->data);
  impl->wakeup_armed.store(false, std::memory_order_release);
  impl->Drain(impl->options.max_tasks_per_tick);

  if (impl->state.load(std::memory_order_acquire) != LoopState::kRunning) {
    uv_stop(&impl->loop);
  }
}

// --- convenience factories ---------------------------------------------------

std::shared_ptr<Async> Loop::MakeAsync(std::function<void()> callback, int* error) {
  return Async::Create(this, std::move(callback), error);
}

std::shared_ptr<Timer> Loop::MakeTimer(int* error) { return Timer::Create(this, error); }

std::shared_ptr<Timer> Loop::RunAfter(std::chrono::milliseconds delay, std::function<void()> callback,
                                      int* error) {
  int rc = 0;
  auto timer = Timer::Create(this, &rc);
  if (!timer) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  timer->SetSelfClosing(true);
  rc = timer->Start(delay, std::move(callback));
  if (rc < 0) {
    timer->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }
  detail::StoreError(error, 0);
  return timer;
}

std::shared_ptr<Timer> Loop::RunEvery(std::chrono::milliseconds interval, std::function<void()> callback,
                                      int* error) {
  int rc = 0;
  auto timer = Timer::Create(this, &rc);
  if (!timer) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  rc = timer->Start(interval, interval, std::move(callback));
  if (rc < 0) {
    timer->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }
  detail::StoreError(error, 0);
  return timer;
}

std::shared_ptr<Poll> Loop::MakePoll(int fd, unsigned events, std::function<void(int, unsigned)> callback,
                                     int* error) {
  int rc = 0;
  auto poll = Poll::FromFd(this, fd, &rc);
  if (!poll) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  rc = poll->Start(events, std::move(callback));
  if (rc < 0) {
    poll->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }
  detail::StoreError(error, 0);
  return poll;
}

std::shared_ptr<Signal> Loop::MakeSignal(int signum, std::function<void(int)> callback, bool oneshot,
                                         int* error) {
  return Signal::Create(this, signum, std::move(callback), oneshot, error);
}

std::shared_ptr<Idle> Loop::MakeIdle(std::function<void()> callback, int* error) {
  return Idle::Create(this, std::move(callback), error);
}

std::shared_ptr<Prepare> Loop::MakePrepare(std::function<void()> callback, int* error) {
  return Prepare::Create(this, std::move(callback), error);
}

std::shared_ptr<Check> Loop::MakeCheck(std::function<void()> callback, int* error) {
  return Check::Create(this, std::move(callback), error);
}

#if defined(UVPP_HAS_DNS)
std::shared_ptr<Resolver> Loop::MakeResolver(int* error) { return Resolver::Create(this, error); }
#endif

#if defined(UVPP_HAS_FS)
std::shared_ptr<Fs> Loop::MakeFs(int* error) { return Fs::Create(this, error); }
#endif

// --- loop-bound children -----------------------------------------------------

bool Loop::AddChild(detail::LoopChild* child) {
  if (child == nullptr) {
    return false;
  }
  Impl& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.mutex);
  if (!impl.IsAliveState()) {
    return false;
  }
  impl.children.push_back(child);
  return true;
}

void Loop::RemoveChild(detail::LoopChild* child) {
  if (child == nullptr) {
    return;
  }
  Impl& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.mutex);
  for (auto it = impl.children.begin(); it != impl.children.end(); ++it) {
    if (*it == child) {
      impl.children.erase(it);
      return;
    }
  }
}

}  // namespace uvpp
