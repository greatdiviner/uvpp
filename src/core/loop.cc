// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop.h>

#include <array>
#include <atomic>
#include <coroutine>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <uvpp/core/async.h>
#include <uvpp/core/detail/loop_child.h>
#include <uvpp/core/error.h>
#include <uvpp/platform/fs.h>
#include <uvpp/core/phases.h>
#include <uvpp/core/poll.h>
#include <uvpp/platform/resolve.h>
#include <uvpp/pcdn/resource.h>
#include <uvpp/core/signal.h>
#include <uvpp/core/timer.h>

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

constexpr std::size_t kWaitBuckets = 64;

/// Powers-of-two bucket: 0 => 0 ns, b >= 1 => [2^(b-1), 2^b) ns (clamped to 63).
std::size_t WaitBucket(std::uint64_t ns) noexcept {
  if (ns == 0) {
    return 0;
  }
  std::size_t floor_log = 0;
  for (std::uint64_t v = ns; v > 1; v >>= 1) {
    ++floor_log;
  }
  const std::size_t bucket = floor_log + 1;
  return bucket < kWaitBuckets ? bucket : kWaitBuckets - 1;
}

std::uint64_t WaitBucketUpper(std::size_t bucket) noexcept {
  if (bucket == 0) {
    return 0;
  }
  if (bucket >= 63) {
    return ~std::uint64_t{0} >> 1;
  }
  return std::uint64_t{1} << bucket;
}

void AtomicMax(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept {
  std::uint64_t current = target.load(std::memory_order_relaxed);
  while (value > current &&
         !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
  }
}

}  // namespace

struct Loop::Impl {
  explicit Impl(Loop::Options in_options) : options(std::move(in_options)) {}

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  uv_loop_t loop{};
  uv_async_t wakeup{};
  /// Unreferenced prepare handle: runs continuous-clock timer compensation at
  /// the start of every loop iteration without keeping an idle loop alive.
  uv_prepare_t timer_prepare{};
  bool timer_prepare_initialized = false;
  Options options;

  /// Resolved from Options::timing_metrics at creation (see the probe below).
  bool timing_metrics_enabled = false;

  mutable std::mutex mutex;
  std::deque<Task> queue;
  std::atomic<bool> wakeup_armed{false};

  /// Non-handle objects bound to this loop (currently: the DNS resolver).
  std::vector<detail::LoopChild*> children;

  /// uv_handle_t owned by uvpp cores on this loop.
  ///
  /// The destructor has to close our handles, and it may *not* discover them with
  /// uv_walk(): a handle that uvpp does not own (a library sharing the loop, a
  /// raw uv_timer_t in user code) carries an arbitrary `data` pointer, so
  /// dereferencing it as a HandleCore segfaults. Keeping our own set makes the
  /// teardown independent of anybody else's handles.
  mutable std::mutex handle_mutex;
  std::unordered_set<uv_handle_t*> handles;

  void AddHandle(uv_handle_t* node) {
    std::lock_guard<std::mutex> lock(handle_mutex);
    handles.insert(node);
  }

  void RemoveHandle(uv_handle_t* node) {
    std::lock_guard<std::mutex> lock(handle_mutex);
    handles.erase(node);
  }

  /// Moves the owned nodes out; the caller closes them one by one.
  void TakeHandles(std::vector<uv_handle_t*>& out) {
    std::lock_guard<std::mutex> lock(handle_mutex);
    out.assign(handles.begin(), handles.end());
    handles.clear();
  }

  /// Coroutine frames that are suspended on this loop (see Loop::LiveCoroutines).
  /// Guarded because Spawn() may be called from another thread.
  mutable std::mutex coro_mutex;
  /// One registered coroutine frame: how many owners it has, and who awaits it
  /// (null for a spawned root). Both are type-erased thunks into the promise.
  struct CoroutineEntry {
    unsigned (*refcount)(void*) noexcept = nullptr;
    void* (*continuation)(void*) noexcept = nullptr;
    void (*release)(void*) noexcept = nullptr;
  };

  /// The registry itself, as an open-addressing table.
  ///
  /// A std::unordered_map allocated one node per registration, and one request
  /// creates several short lived coroutines (the caller's Task, ReadChunk,
  /// WriteV, ...) - the registry alone was five heap allocations per request,
  /// measured with benchmarks/io_path.cc. The entries live inline in one
  /// power-of-two vector instead: registering and erasing allocate nothing, only
  /// growth does, and growth is amortised. Tombstones are cleared by growth.
  struct Coroutines {
    struct Slot {
      void* frame = nullptr;  // nullptr: never used, dead(): erased
      CoroutineEntry entry;
    };
    static constexpr std::size_t kNpos = static_cast<std::size_t>(-1);

    std::vector<Slot> slots;
    std::size_t used = 0;    // live entries
    std::size_t filled = 0;  // live entries + tombstones

    static void* dead() noexcept { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(1)); }
    static std::size_t hash(void* frame) noexcept {
      auto x = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(frame));
      x ^= x >> 33;
      x *= 0xff51afd7ed558ccdull;
      x ^= x >> 33;
      return static_cast<std::size_t>(x);
    }

    std::size_t size() const noexcept { return used; }
    bool empty() const noexcept { return used == 0; }

    /// Index of |frame|, or kNpos.
    std::size_t find(void* frame) const noexcept {
      if (slots.empty()) return kNpos;
      const std::size_t mask = slots.size() - 1;
      for (std::size_t i = hash(frame) & mask;; i = (i + 1) & mask) {
        if (slots[i].frame == frame) return i;
        if (slots[i].frame == nullptr) return kNpos;
      }
    }

    /// Index of any live entry, or kNpos.
    std::size_t first() const noexcept {
      for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].frame != nullptr && slots[i].frame != dead()) return i;
      }
      return kNpos;
    }

    /// Places |frame| without growing; the caller keeps a null slot available.
    void place(void* frame, const CoroutineEntry& entry) noexcept {
      const std::size_t mask = slots.size() - 1;
      std::size_t tomb = kNpos;
      for (std::size_t i = hash(frame) & mask;; i = (i + 1) & mask) {
        if (slots[i].frame == nullptr) {
          const std::size_t at = tomb != kNpos ? tomb : i;
          slots[at].frame = frame;
          slots[at].entry = entry;
          ++used;
          if (tomb == kNpos) ++filled;
          return;
        }
        if (slots[i].frame == dead()) {
          if (tomb == kNpos) tomb = i;
        } else if (slots[i].frame == frame) {
          slots[i].entry = entry;  // insert_or_assign semantics
          return;
        }
      }
    }

    void grow() {
      std::vector<Slot> old = std::move(slots);
      slots.assign(old.empty() ? 64 : old.size() * 2, Slot{});
      used = 0;
      filled = 0;
      for (const Slot& s : old) {
        if (s.frame != nullptr && s.frame != dead()) place(s.frame, s.entry);
      }
    }

    /// True when |frame| was not registered before (std::map::insert_or_assign).
    bool insert_or_assign(void* frame, const CoroutineEntry& entry) {
      if (slots.empty() || (filled + 1) * 10 >= slots.size() * 7) grow();
      const bool added = find(frame) == kNpos;
      place(frame, entry);
      return added;
    }

    void erase_at(std::size_t i) noexcept {
      slots[i].frame = dead();
      --used;
    }

    bool erase(void* frame) noexcept {
      const std::size_t i = find(frame);
      if (i == kNpos) return false;
      erase_at(i);
      return true;
    }
  };
  Coroutines coroutines;

  // Coroutine metrics (v4.15 G3): all updated atomically so Cancel() and
  // cross-thread Spawn() do not have to hop to the loop thread.
  std::atomic<std::uint64_t> tasks_spawned{0};
  std::atomic<std::uint64_t> tasks_completed{0};
  std::atomic<std::uint64_t> parks{0};
  std::atomic<std::uint64_t> cancels{0};
  std::atomic<std::uint64_t> max_wait_ns{0};
  std::atomic<std::uint64_t> long_task_warnings{0};
  std::atomic<std::uint64_t> max_task_duration_ns{0};
  std::array<std::atomic<std::uint64_t>, kWaitBuckets> wait_buckets{};

  void RecordParkWait(std::chrono::nanoseconds waited) noexcept {
    const auto raw = waited.count();
    const std::uint64_t ns = raw > 0 ? static_cast<std::uint64_t>(raw) : 0;
    parks.fetch_add(1, std::memory_order_relaxed);
    wait_buckets[WaitBucket(ns)].fetch_add(1, std::memory_order_relaxed);
    AtomicMax(max_wait_ns, ns);
  }

  void RecordTaskDuration(std::chrono::nanoseconds elapsed) noexcept {
    const auto raw = elapsed.count();
    const std::uint64_t ns = raw > 0 ? static_cast<std::uint64_t>(raw) : 0;
    AtomicMax(max_task_duration_ns, ns);
    const auto threshold = options.long_task_warn_threshold;
    if (threshold.count() > 0 &&
        ns >= static_cast<std::uint64_t>(std::chrono::nanoseconds(threshold).count())) {
      long_task_warnings.fetch_add(1, std::memory_order_relaxed);
    }
  }

  std::uint64_t WaitPercentile(int percentile) const noexcept {
    std::array<std::uint64_t, kWaitBuckets> buckets{};
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < kWaitBuckets; ++i) {
      buckets[i] = wait_buckets[i].load(std::memory_order_relaxed);
      total += buckets[i];
    }
    if (total == 0) {
      return 0;
    }
    const std::uint64_t target =
        (total * static_cast<std::uint64_t>(percentile) + 99) / 100;
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < kWaitBuckets; ++i) {
      cumulative += buckets[i];
      if (cumulative >= target) {
        return WaitBucketUpper(i);
      }
    }
    return WaitBucketUpper(kWaitBuckets - 1);
  }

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
        if (timing_metrics_enabled) {
          const auto started = std::chrono::steady_clock::now();
          task();
          RecordTaskDuration(std::chrono::steady_clock::now() - started);
        } else {
          task();
        }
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
        if (timing_metrics_enabled) {
          const auto started = std::chrono::steady_clock::now();
          task();
          RecordTaskDuration(std::chrono::steady_clock::now() - started);
        } else {
          task();
        }
      }
    }
  }

  /// Destroys every coroutine frame still suspended on this loop.
  ///
  /// Deliberately destroy() and not resume(): resuming would run arbitrary user
  /// code against handles that are about to be closed, while destroy() only runs
  /// the destructors (that is, the `defer` blocks) of frames that will never be
  /// resumed again. The frame is removed from the set *before* being destroyed so
  /// a nested unregister (the promise still thinks it is registered) is a no-op.
  ///
  /// Two invariants keep this from touching a frame twice, which used to show up
  /// as a heap-use-after-free in a `Task`/`JoinHandle` destructor:
  ///
  ///  1. **Parents before children.** A nested frame awaits its child by value,
  ///     so the child's owner count is 1 while the parent is still alive.
  ///     Destroying the child first would make the parent's `Task` destructor
  ///     decrement freed memory. The registry records each frame's
  ///     `continuation` - the frame that awaits it - and the teardown destroys a
  ///     frame only when nothing left in the registry awaits it.
  ///  2. **Only unowned frames are destroyed.** A spawned frame with a live
  ///     `JoinHandle` elsewhere counts 2 owners (itself plus the handle).
  ///     Destroying it anyway would leave the handle pointing at freed memory, so
  ///     the teardown skips it and revisits it after the owner's frame is gone
  ///     (destroying that frame releases the handle, dropping the count to 1).
  ///     Frames whose extra owner lives *outside* the registry never reach 1; for
  ///     those the teardown gives up its own reference and leaves the frame for
  ///     its owner, which destroys it later without ever touching this loop.
  ///
  /// One entry at a time, never holding the mutex across destroy(): a destroy
  /// unregisters (or registers) other frames, and that takes the same lock.
  void DestroyCoroutines() {
    for (;;) {
      void* victim = nullptr;
      {
        std::lock_guard<std::mutex> lock(coro_mutex);
        for (std::size_t i = 0; i < coroutines.slots.size(); ++i) {
          void* frame = coroutines.slots[i].frame;
          if (frame == nullptr || frame == Coroutines::dead()) {
            continue;
          }
          const CoroutineEntry& entry = coroutines.slots[i].entry;
          void* parent = entry.continuation != nullptr ? entry.continuation(frame) : nullptr;
          if (parent != nullptr && coroutines.find(parent) != Coroutines::kNpos) {
            continue;  // still awaited: its owner goes first
          }
          const unsigned refs = entry.refcount != nullptr ? entry.refcount(frame) : 1u;
          if (refs > 1u) {
            continue;  // a handle outside this registry owns it; revisit it later
          }
          victim = frame;
          coroutines.erase_at(i);  // erase before destroy: the frame is going away
          resource::Registry::Global().Release(resource::Kind::kCoroutine);
          break;
        }
      }
      if (victim == nullptr) {
        break;
      }
      std::coroutine_handle<>::from_address(victim).destroy();
    }

    // What is left is either awaited from outside the registry (a `JoinHandle`
    // the application still holds) or waits on such a frame. Destroying them here
    // would hand their owners a dangling handle, so drop this loop's own
    // reference instead: the frame stays alive, unregistered (a later release
    // will not touch the loop that is about to disappear), and its owner destroys
    // it. A loop teardown must not leave frames *running* - these are suspended
    // and can never be resumed again, they only wait for their owner's release.
    for (;;) {
      void* leftover = nullptr;
      void (*release)(void*) noexcept = nullptr;
      {
        std::lock_guard<std::mutex> lock(coro_mutex);
        const std::size_t i = coroutines.first();
        if (i == Coroutines::kNpos) {
          break;
        }
        leftover = coroutines.slots[i].frame;
        release = coroutines.slots[i].entry.release;
        coroutines.erase_at(i);
        resource::Registry::Global().Release(resource::Kind::kCoroutine);
      }
      if (release != nullptr) {
        release(leftover);
      } else {
        // Registered without a release thunk: nothing can own it besides this
        // registry, so destroying it cannot dangle.
        std::coroutine_handle<>::from_address(leftover).destroy();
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

std::shared_ptr<Loop> Loop::Create(int* error) { return Create(Options{}, error); }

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

  // Resolve Options::timing_metrics once: on a host where reading the clock
  // costs more than the operation being timed, measuring is a net loss. Probing
  // costs 65 clock reads at startup.
  switch (impl.options.timing_metrics) {
    case Options::TimingMetrics::kOn:
      impl.timing_metrics_enabled = true;
      break;
    case Options::TimingMetrics::kOff:
      impl.timing_metrics_enabled = false;
      break;
    case Options::TimingMetrics::kAuto:
    default: {
      volatile std::int64_t sink = 0;
      const int kProbe = 64;
      const auto begin = std::chrono::steady_clock::now();
      for (int i = 0; i < kProbe; ++i) {
        sink = sink + static_cast<std::int64_t>(
                          std::chrono::steady_clock::now().time_since_epoch().count());
      }
      const auto end = std::chrono::steady_clock::now();
      const double ns = static_cast<double>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin)
                                .count()) /
                        static_cast<double>(kProbe + 1);
      impl.timing_metrics_enabled = ns < 100.0;
      break;
    }
  }

  int rc = uv_loop_init(&impl.loop);
  if (rc < 0) {
    impl.init_error = rc;
    detail::StoreError(error, rc);
    return;
  }
  impl.loop_initialized = true;

#if UV_VERSION_HEX >= ((1 << 16) | (45 << 8))
  if (impl.options.metrics_idle_time) {
    // Best effort: an older kernel/libuv combination may refuse it, and losing
    // the idle counter is not a reason to fail creating a loop.
    uv_loop_configure(&impl.loop, UV_METRICS_IDLE_TIME);
  }
#endif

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

  rc = uv_prepare_init(&impl.loop, &impl.timer_prepare);
  if (rc == 0) {
    impl.timer_prepare.data = this;
    impl.timer_prepare_initialized = true;
    uv_prepare_start(&impl.timer_prepare, &Loop::OnTimerPrepare);
    // Housekeeping only: never keep an otherwise idle loop alive.
    uv_unref(reinterpret_cast<uv_handle_t*>(&impl.timer_prepare));
  }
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

  // 0.5 Destroy the coroutines that are still suspended. Doing it here - after
  //     the loop children stopped, before the handles are closed - means their
  //     `defer` blocks still see a fully working loop: they can Close() a handle
  //     or Post() a last task and it will be honoured.
  impl.DestroyCoroutines();

  // 1. Drop queued work instead of running it: see DiscardTasks().
  impl.DiscardTasks();

  // 2. Collect our own handles (never uv_walk(), see Impl::handles).
  std::vector<uv_handle_t*> nodes;
  nodes.reserve(16);
  impl.TakeHandles(nodes);

  // 3. Close the internal wakeup together with the user handles, and *before*
  //    the drain loop: as long as it stays open it counts as an active handle,
  //    uv_loop_alive() would never turn false, and the drain below would always
  //    burn its whole budget (~2s) instead of finishing immediately.
  if (impl.wakeup_initialized) {
    impl.wakeup_initialized = false;
    uv_close(reinterpret_cast<uv_handle_t*>(&impl.wakeup), nullptr);
  }
  if (impl.timer_prepare_initialized) {
    impl.timer_prepare_initialized = false;
    uv_close(reinterpret_cast<uv_handle_t*>(&impl.timer_prepare), nullptr);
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

  // 5. Drop any continuous-clock timer bookkeeping that outlived a handle
  //    close callback; no pointer may survive the loop object.
  detail::ForgetContinuousTimers(this);

  // 6. A leftover handle means somebody leaked a uv_xxx_t that uvpp does not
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
  struct WalkCount {
    std::size_t count = 0;
    const uv_handle_t* skip = nullptr;
  } state;
  if (impl_->timer_prepare_initialized) {
    state.skip = reinterpret_cast<const uv_handle_t*>(&impl_->timer_prepare);
  }
  uv_walk(
      const_cast<uv_loop_t*>(&impl_->loop),
      [](uv_handle_t* handle, void* arg) {
        auto* walk = static_cast<WalkCount*>(arg);
        if (handle != nullptr && handle != walk->skip) {
          walk->count += 1;
        }
      },
      &state);
  return state.count;
}

namespace detail {

void RegisterHandleNode(Loop* loop, uv_handle_t* node) noexcept {
  if (loop == nullptr || node == nullptr) {
    return;
  }
  loop->impl_->AddHandle(node);
}

void UnregisterHandleNode(Loop* loop, uv_handle_t* node) noexcept {
  if (loop == nullptr || node == nullptr) {
    return;
  }
  loop->impl_->RemoveHandle(node);
}

}  // namespace detail

bool Loop::RunUntilIdle() {
  Impl& impl = *impl_;

  LoopState expected = LoopState::kCreated;
  if (!impl.state.compare_exchange_strong(expected, LoopState::kRunning)) {
    return false;
  }

  impl.thread = std::this_thread::get_id();

  Loop* previous = t_current_loop;
  t_current_loop = this;

  // The wakeup handle is what keeps a worker loop alive; for "run my program and
  // come back" it has to stop counting, otherwise uv_run(UV_RUN_DEFAULT) would
  // never return once the last coroutine finished. Unref is loop-thread only,
  // which is where we are.
  uv_unref(reinterpret_cast<uv_handle_t*>(&impl.wakeup));

  for (;;) {
    // Tasks posted before the loop ran are still in the queue: the wakeup is
    // unref'd, so uv_run() will not poll for it. Draining here is what
    // OnWakeup() would have done.
    if (impl.Pending() != 0) {
      impl.Drain(impl.options.max_tasks_per_tick);
    }

    if (uv_run(&impl.loop, UV_RUN_DEFAULT) != 0) {
      break;  // uv_stop() - Stop() was called
    }
    if (impl.state.load(std::memory_order_acquire) != LoopState::kRunning) {
      break;
    }
    if (impl.Pending() != 0) {
      continue;  // a cross-thread Post() landed while we were leaving
    }
    if (uv_loop_alive(&impl.loop) != 0) {
      continue;
    }
    if (LiveCoroutines() == 0) {
      break;  // nothing queued, no handle armed, no suspended frame: done
    }
    // Coroutines are parked with nothing armed (a Channel, a WaitGroup, an
    // Event). Only another thread can wake them, so block on the wakeup instead
    // of spinning.
    uv_ref(reinterpret_cast<uv_handle_t*>(&impl.wakeup));
    uv_run(&impl.loop, UV_RUN_DEFAULT);
    uv_unref(reinterpret_cast<uv_handle_t*>(&impl.wakeup));
    if (impl.state.load(std::memory_order_acquire) != LoopState::kRunning) {
      break;
    }
  }

  uv_ref(reinterpret_cast<uv_handle_t*>(&impl.wakeup));

  t_current_loop = previous;
  impl.state.store(LoopState::kStopped, std::memory_order_release);
  return true;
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
    // uv_run() returns non-zero when uv_stop() interrupted it. Re-entering it in
    // that case never returns (the internal uv_async wakeup keeps the loop
    // "alive"), which used to make Run() impossible to leave from a callback.
    if (uv_run(&impl.loop, UV_RUN_DEFAULT) != 0) {
      break;
    }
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

  // The flag is atomic and only the *waiting* thread ever locks `mutex`: the loop
  // thread's job is "publish the result, then wake one sleeper". Letting both
  // sides take the mutex buys nothing here (the payload is a bool) and would make
  // every handshake a cross-thread lock handoff.
  struct SyncState {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> done{false};
  };

  auto state = std::make_shared<SyncState>();
  const bool posted = Post([state, task = std::move(task)]() mutable {
    task();
    state->done.store(true, std::memory_order_release);
    state->cv.notify_all();
  });

  if (!posted) {
    return false;
  }

  std::unique_lock<std::mutex> lock(state->mutex);
  return state->cv.wait_for(lock, timeout, [&state]() {
    return state->done.load(std::memory_order_acquire);
  });
}

std::size_t Loop::PendingTasks() const { return impl_->Pending(); }

bool Loop::TimingMetricsEnabled() const noexcept { return impl_->timing_metrics_enabled; }

std::size_t Loop::LiveCoroutines() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->coro_mutex);
  return impl_->coroutines.size();
}

void Loop::RecordTaskSpawned() noexcept {
  impl_->tasks_spawned.fetch_add(1, std::memory_order_relaxed);
}

void Loop::RecordTaskCompleted() noexcept {
  impl_->tasks_completed.fetch_add(1, std::memory_order_relaxed);
}

void Loop::RecordTaskDuration(std::chrono::nanoseconds elapsed) noexcept {
  impl_->RecordTaskDuration(elapsed);
}

void Loop::RecordParkWait(std::chrono::nanoseconds waited) noexcept {
  impl_->RecordParkWait(waited);
}

void Loop::RecordCancel() noexcept {
  impl_->cancels.fetch_add(1, std::memory_order_relaxed);
}

bool Loop::RegisterCoroutine(void* frame, unsigned (*refcount)(void*) noexcept,
                             void* (*continuation)(void*) noexcept,
                             void (*release)(void*) noexcept) noexcept {
  if (frame == nullptr) {
    return false;
  }
  bool inserted = false;
  {
    std::lock_guard<std::mutex> lock(impl_->coro_mutex);
    inserted = impl_->coroutines.insert_or_assign(
        frame, Impl::CoroutineEntry{refcount, continuation, release});
  }
  if (inserted) {
    resource::Registry::Global().Acquire(resource::Kind::kCoroutine);
  }
  return inserted;
}

void Loop::UnregisterCoroutine(void* frame) noexcept {
  if (frame == nullptr) {
    return;
  }
  bool erased = false;
  {
    std::lock_guard<std::mutex> lock(impl_->coro_mutex);
    erased = impl_->coroutines.erase(frame);
  }
  if (erased) {
    resource::Registry::Global().Release(resource::Kind::kCoroutine);
  }
}

uv_loop_t* Loop::raw() noexcept { return &impl_->loop; }

const uv_loop_t* Loop::raw() const noexcept { return &impl_->loop; }

int Loop::GetMetrics(Metrics* out) noexcept {
  if (out == nullptr) {
    return UV_EINVAL;
  }
#if UV_VERSION_HEX >= ((1 << 16) | (45 << 8))
  uv_metrics_t metrics{};
  const int rc = uv_metrics_info(&impl_->loop, &metrics);
  if (rc < 0) {
    return rc;
  }
  out->loop_count = metrics.loop_count;
  out->events = metrics.events;
  out->events_waiting = metrics.events_waiting;
  out->idle_time_ns = impl_->options.metrics_idle_time
                          ? static_cast<std::uint64_t>(uv_metrics_idle_time(&impl_->loop))
                          : 0;
  out->live_coroutines = LiveCoroutines();
  out->tasks_spawned = impl_->tasks_spawned.load(std::memory_order_relaxed);
  out->tasks_completed = impl_->tasks_completed.load(std::memory_order_relaxed);
  out->parks = impl_->parks.load(std::memory_order_relaxed);
  out->cancels = impl_->cancels.load(std::memory_order_relaxed);
  out->wait_p50_ns = impl_->WaitPercentile(50);
  out->wait_p95_ns = impl_->WaitPercentile(95);
  out->wait_p99_ns = impl_->WaitPercentile(99);
  out->max_wait_ns = impl_->max_wait_ns.load(std::memory_order_relaxed);
  out->long_task_warnings = impl_->long_task_warnings.load(std::memory_order_relaxed);
  out->max_task_duration_ns = impl_->max_task_duration_ns.load(std::memory_order_relaxed);
  return 0;
#else
  (void)out;
  return UV_ENOTSUP;
#endif
}

void Loop::UpdateTime() { uv_update_time(&impl_->loop); }

void Loop::OnTimerPrepare(uv_prepare_t* handle) {
  auto* loop = static_cast<Loop*>(handle->data);
  if (loop == nullptr || loop->impl_ == nullptr || loop->impl_->tearing_down.load(std::memory_order_acquire)) {
    return;
  }
  detail::PollContinuousTimers(loop);
}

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

std::shared_ptr<Timer> Loop::MakeTimer(clock_type clock, int* error) {
  Timer::Options options;
  options.clock = clock;
  return Timer::Create(this, options, error);
}

std::shared_ptr<Timer> Loop::RunAfter(std::chrono::milliseconds delay, std::function<void()> callback,
                                      int* error) {
  int rc = 0;
  auto timer = Timer::Create(this, &rc);
  if (!timer) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  timer->SetSelfClosing(true);
  // These factories *start* something, so the handle has to survive the caller
  // dropping the returned shared_ptr: `loop->RunAfter(1s, cb);` is the natural
  // spelling, and it used to close (and silently cancel) the timer before the
  // shot ever fired. The handle keeps itself alive until libuv reports it
  // closed, which for a one-shot timer is right after the callback.
  rc = timer->Start(delay, [self = std::shared_ptr<Handle>(timer),
                            cb = std::move(callback)]() mutable {
    (void)self;
    cb();
  });
  if (rc < 0) {
    timer->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }
  detail::StoreError(error, 0);
  return timer;
}

std::shared_ptr<Timer> Loop::RunAfter(std::chrono::milliseconds delay, std::function<void()> callback,
                                      clock_type clock, int* error) {
  int rc = 0;
  Timer::Options options;
  options.clock = clock;
  auto timer = Timer::Create(this, options, &rc);
  if (!timer) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  timer->SetSelfClosing(true);
  rc = timer->Start(delay, [self = std::shared_ptr<Handle>(timer),
                            cb = std::move(callback)]() mutable {
    (void)self;
    cb();
  }, clock);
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
  // Same self-ownership as RunAfter(): a repeating timer returned by the factory
  // must keep running when the caller discards the handle, and stop when it is
  // closed explicitly (Close()) or when the loop is torn down.
  rc = timer->Start(interval, interval, [self = std::shared_ptr<Handle>(timer),
                                         cb = std::move(callback)]() mutable {
    (void)self;
    cb();
  });
  if (rc < 0) {
    timer->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }
  detail::StoreError(error, 0);
  return timer;
}

std::shared_ptr<Timer> Loop::RunEvery(std::chrono::milliseconds interval, std::function<void()> callback,
                                      clock_type clock, int* error) {
  int rc = 0;
  Timer::Options options;
  options.clock = clock;
  auto timer = Timer::Create(this, options, &rc);
  if (!timer) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  rc = timer->Start(interval, interval, [self = std::shared_ptr<Handle>(timer),
                                         cb = std::move(callback)]() mutable {
    (void)self;
    cb();
  }, clock);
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

bool detail::AttachLoopChild(Loop* loop, detail::LoopChild* child) noexcept {
  if (loop == nullptr) return false;
  return loop->AddChild(child);
}

void detail::DetachLoopChild(Loop* loop, detail::LoopChild* child) noexcept {
  if (loop == nullptr) return;
  loop->RemoveChild(child);
}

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
