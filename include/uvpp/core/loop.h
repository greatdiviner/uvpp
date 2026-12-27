// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <coroutine>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>

#include <uvpp/core/clock.h>
#include <uvpp/core/timer.h>

namespace uvpp {

class Async;
class Timer;
class Poll;
class Signal;
class Idle;
class Prepare;
class Check;
class Resolver;
class Fs;
class Tcp;
class Udp;
class Loop;

namespace detail {
class LoopChild;
bool AttachLoopChild(Loop* loop, LoopChild* child) noexcept;
void DetachLoopChild(Loop* loop, LoopChild* child) noexcept;
void RegisterHandleNode(Loop* loop, uv_handle_t* node) noexcept;
void UnregisterHandleNode(Loop* loop, uv_handle_t* node) noexcept;
/// Continuous-clock timer housekeeping (defined in timer.cc).
void PollContinuousTimers(Loop* loop);
void ForgetContinuousTimers(Loop* loop) noexcept;
}  // namespace detail

/// A libuv event loop plus a thread-safe task queue.
///
/// Ownership: always use std::shared_ptr<Loop> (Loop::Create()). The loop is
/// single threaded: it is created, run, and destroyed by one thread, and only
/// RunOnce()/RunNoWait()/Stop()/Post()/RunInLoop()/RunInLoopSync() may be called
/// from other threads.
///
/// The class is deliberately thread-agnostic: it does not spawn a thread by
/// itself. Use uvpp::LoopThread when you want "an event loop running on its own
/// thread".
///
/// The internal wakeup handle keeps the loop alive, which means Run() blocks
/// until Stop() is called even when no user handle is registered - exactly what
/// you want for a long lived worker loop, and why RunOnce()/RunNoWait() exist
/// for the "iterate once and come back" style.
class UVPP_API Loop {
 public:
  using Task = std::function<void()>;

  struct Options {
    /// Upper bound of queued tasks drained per wakeup, so that a producer that
    /// posts in a tight loop cannot starve timers and I/O of this loop.
    std::size_t max_tasks_per_tick = 256;
    /// Backpressure guard: Post() fails once this many tasks are queued.
    std::size_t max_pending_tasks = 1u << 20;
    /// Asks libuv to bookkeep idle time (uv_loop_configure(UV_METRICS_IDLE_TIME)).
    /// Off by default because it costs one extra clock read per iteration; it is
    /// what makes Metrics::idle_time_ns non-zero, i.e. what tells you how much
    /// of the loop's life was spent waiting for the kernel.
    bool metrics_idle_time = false;
    /// Cooperative scheduling fairness guard: a coroutine that runs on one
    /// resume without yielding for at least this long increments
    /// Metrics::long_task_warnings (and updates max_task_duration_ns).  Zero
    /// disables warning counting while duration tracking stays active.  uvpp is
    /// deliberately non-preemptive: long CPU work should call SchedYield() or
    /// move to a blocking pool.
    std::chrono::milliseconds long_task_warn_threshold{0};

    /// Whether wait and task durations are measured (Metrics::wait_p*, 
    /// max_wait_ns, max_task_duration_ns, long_task_warnings).
    ///
    /// Measuring costs two clock reads per awaited operation. On a normal Linux
    /// host reading CLOCK_MONOTONIC is 20-25 ns, so it is noise; on a virtual
    /// machine without a passthrough TSC it can be over a microsecond, which is
    /// more than a 1 KiB request costs end to end - measured at 1.2 us on the
    /// host these numbers come from, where it was 54% of the client's user time
    /// (docs/BENCH-IO-PATH.md). |kAuto| probes the clock once per loop and
    /// switches itself off when a read costs more than 100 ns.
    enum class TimingMetrics {
      kAuto,  ///< measure, unless the clock is expensive on this host
      kOn,    ///< measure, whatever it costs
      kOff,   ///< never read the clock for metrics
    };
    TimingMetrics timing_metrics = TimingMetrics::kAuto;
  };

  /// Counters from uv_metrics_info(): the numbers a saturated server has to show.
  ///
  /// `loop_count` is how many times the loop iterated, `events` how many callbacks
  /// it dispatched in its life, `events_waiting` what is queued right now. A
  /// growing `events_waiting` with a flat `events` means the loop is starved by a
  /// single long callback, not by the kernel.
  struct Metrics {
    std::uint64_t loop_count = 0;
    std::uint64_t events = 0;
    std::uint64_t events_waiting = 0;
    /// Nanoseconds spent blocked in the backend. Zero unless the loop was created
    /// with Options::metrics_idle_time (or LoopPool asked for it).
    std::uint64_t idle_time_ns = 0;
    /// Suspended coroutine frames currently registered on this loop
    /// (same value as LiveCoroutines(); snapshot for metrics readers).
    std::size_t live_coroutines = 0;
    /// Root coroutines started via Spawn/Go/GoOn and those that reached final
    /// suspension (nested co_await tasks are not counted as separate roots).
    std::uint64_t tasks_spawned = 0;
    std::uint64_t tasks_completed = 0;
    /// Cooperative wait/resume cycles recorded by Op, Channel/WaitGroup/Event/
    /// Mutex/RWMutex/Semaphore/Ticker waiters and Select.  Wait percentiles are
    /// computed from a 2x log2 histogram (value is the bucket upper bound; p50
    /// <= p95 <= p99, and 0 when no wait was recorded).
    std::uint64_t parks = 0;
    /// CancelState cancellations delivered on this loop (CancelSource / Context
    /// / Deadline / JoinHandle::Cancel).
    std::uint64_t cancels = 0;
    std::uint64_t wait_p50_ns = 0;
    std::uint64_t wait_p95_ns = 0;
    std::uint64_t wait_p99_ns = 0;
    std::uint64_t max_wait_ns = 0;
    /// Slices whose measured duration crossed Options::long_task_warn_threshold,
    /// and the longest coroutine resume/task slice seen so far.
    std::uint64_t long_task_warnings = 0;
    std::uint64_t max_task_duration_ns = 0;
  };

  ~Loop();

  Loop(const Loop&) = delete;
  Loop& operator=(const Loop&) = delete;

  /// Creates a loop. Returns null when uv_loop_init()/uv_async_init() failed, in
  /// which case |error| holds the negative libuv code. There are no exceptions.
  // Two overloads instead of `Options options = {}`: GCC 11 rejects a
  // brace-initialised default argument for a nested aggregate with default
  // member initialisers ("default member initializer required before the end of
  // its enclosing class"), which made the whole library uncompilable on the
  // Ubuntu 22.04 floor compiler.
  static std::shared_ptr<Loop> Create(int* error = nullptr);
  static std::shared_ptr<Loop> Create(Options options, int* error = nullptr);

  /// Loop currently running on the calling thread, or null.
  static Loop* Current() noexcept;

  uv_loop_t* raw() noexcept;
  const uv_loop_t* raw() const noexcept;

  /// Runs the loop until Stop() is called. Blocking, loop thread only.
  /// Returns true when the loop was actually run.
  bool Run();

  /// Runs the loop until nothing is left to do: no queued task, no armed handle,
  /// no suspended coroutine. Stop() still works and makes it return. Blocking,
  /// loop thread only.
  ///
  /// This is the "run my program and come back" companion of Run(): Run() stays
  /// alive for a worker thread (the internal wakeup keeps the loop alive, so it
  /// only returns on Stop()), while RunUntilIdle() leaves as soon as the last
  /// coroutine finished. Parked coroutines that only another thread can wake
  /// (Channel, WaitGroup, Event) keep it blocked instead of spinning.
  bool RunUntilIdle();

  /// Runs one iteration, blocking until at least one event was handled.
  /// Loop thread only.
  bool RunOnce();

  /// Runs one iteration without blocking. Loop thread only.
  bool RunNoWait();

  /// Asks the loop to leave Run(). Thread-safe, idempotent.
  void Stop();

  bool IsRunning() const noexcept;
  /// True once the destructor started tearing the loop down.
  bool IsClosed() const noexcept;
  /// True when the calling thread is the thread that runs this loop.
  bool IsLoopThread() const noexcept;
  std::thread::id thread_id() const noexcept;

  /// Queues |task| for execution on the loop thread. Thread-safe.
  /// Returns false when the loop is shutting down or the queue is full.
  bool Post(Task task);
  /// Executor-style alias of Post().
  bool RunInLoop(Task task);

  /// Queues |task| and waits for it. When called on the loop thread the task is
  /// executed inline instead, so this never deadlocks. Returns false on
  /// timeout / shutdown.
  bool RunInLoopSync(Task task, std::chrono::milliseconds timeout = std::chrono::seconds(5));

  std::size_t PendingTasks() const;

  /// Refreshes the cached time used by timers (uv_update_time).
  void UpdateTime();

  /// Reads the loop counters. Returns 0, or UV_ENOTSUP when built against libuv
  /// older than 1.45, UV_EINVAL when |out| is null.
  ///
  /// Reading it from another thread while the loop runs races with libuv's own
  /// update of the counters, so call it on the loop thread when the loop is live
  /// (`RunInLoopSync`) and anywhere once it stopped.
  /// True when this loop measures wait/task durations (see
  /// Options::timing_metrics). Resolved once at creation, so it is a plain bool
  /// read on the hot path.
  bool TimingMetricsEnabled() const noexcept;

  int GetMetrics(Metrics* out) noexcept;

  /// Handles currently attached to this loop, including uvpp's internal wakeup
  /// handle (so an idle loop reports 1). Walking is not thread safe: call it on
  /// the loop thread, or before the loop is running.
  std::size_t OpenHandleCount() const noexcept;

  /// Coroutines whose frame is still suspended on this loop.
  ///
  /// The loop destroys whatever is left when it shuts down (after running the
  /// frames' `defer` blocks), so this is a diagnostic: a test asserting it is 0
  /// after a scenario is the coroutine equivalent of a leak check.
  std::size_t LiveCoroutines() const noexcept;

  /// Coroutine instrumentation, called by the runtime rather than application
  /// code.  Thread-safe (atomics) so cancellation and cross-thread Spawn can
  /// update the counters without hopping to the loop.
  void RecordTaskSpawned() noexcept;
  void RecordTaskCompleted() noexcept;
  void RecordTaskDuration(std::chrono::nanoseconds elapsed) noexcept;
  void RecordParkWait(std::chrono::nanoseconds waited) noexcept;
  void RecordCancel() noexcept;

  /// Registers/drops a coroutine frame; called by the coroutine machinery, not by
  /// application code. Returns false when the frame was not registered (loop
  /// gone, or already registered).
  /// Registers a suspended-capable frame; the teardown uses the three thunks to
  /// dismantle it safely.
  ///
  ///  * |refcount| reports the frame's owner count: 1 means "only the frame
  ///    itself", so nobody outside can still hand out a `Task`/`JoinHandle` for
  ///    it. The teardown only destroys such a frame; one with more owners is left
  ///    for those owners (which are frames being torn down as well), because
  ///    destroying it here would leave them with a dangling handle.
  ///  * |continuation| is the frame that awaits this one (null for a spawned
  ///    root); the teardown destroys parents before children.
  ///  * |release| drops one owner reference without destroying a frame that still
  ///    has owners. The teardown uses it for frames whose owner lives outside the
  ///    registry (a `JoinHandle` the application still holds): the frame survives
  ///    the loop and its owner finishes it off later.
  bool RegisterCoroutine(void* frame, unsigned (*refcount)(void*) noexcept = nullptr,
                         void* (*continuation)(void*) noexcept = nullptr,
                         void (*release)(void*) noexcept = nullptr) noexcept;
  void UnregisterCoroutine(void* frame) noexcept;

  /// Process-wide count of loops whose final uv_loop_close() reported leftover
  /// handles (UV_EBUSY). Every Loop closes what it still owns in its
  /// destructor, so this only grows when something kept a raw uv_xxx_t open
  /// behind uvpp's back. A test suite asserting this stays constant is a
  /// leak check that costs nothing.
  static std::size_t CloseFailures() noexcept;

  // --- convenience factories -------------------------------------------------
  // Handles must be created on the loop thread (or before the loop runs).
  // Every factory returns null and writes the negative libuv code to |error|
  // when the handle could not be created.

  std::shared_ptr<Async> MakeAsync(std::function<void()> callback, int* error = nullptr);

  std::shared_ptr<Timer> MakeTimer(int* error = nullptr);
  std::shared_ptr<Timer> MakeTimer(clock_type clock, int* error = nullptr);

  /// One-shot timer; closes itself after firing.
  std::shared_ptr<Timer> RunAfter(std::chrono::milliseconds delay, std::function<void()> callback,
                                  int* error = nullptr);
  /// One-shot timer on an explicit clock source (see Timer::Options::clock).
  std::shared_ptr<Timer> RunAfter(std::chrono::milliseconds delay, std::function<void()> callback,
                                  clock_type clock, int* error = nullptr);
  /// Repeating timer; stays alive until the returned pointer is released.
  std::shared_ptr<Timer> RunEvery(std::chrono::milliseconds interval, std::function<void()> callback,
                                  int* error = nullptr);
  /// Repeating timer on an explicit clock source.
  std::shared_ptr<Timer> RunEvery(std::chrono::milliseconds interval, std::function<void()> callback,
                                  clock_type clock, int* error = nullptr);

  std::shared_ptr<Poll> MakePoll(int fd, unsigned events, std::function<void(int, unsigned)> callback,
                                 int* error = nullptr);
  std::shared_ptr<Signal> MakeSignal(int signum, std::function<void(int)> callback, bool oneshot = false,
                                     int* error = nullptr);
  std::shared_ptr<Idle> MakeIdle(std::function<void()> callback, int* error = nullptr);
  std::shared_ptr<Prepare> MakePrepare(std::function<void()> callback, int* error = nullptr);
  std::shared_ptr<Check> MakeCheck(std::function<void()> callback, int* error = nullptr);

#if defined(UVPP_HAS_DNS)
  /// Asynchronous DNS resolver bound to this loop (see uvpp/platform/resolve.h).
  /// Only available when the library was built with -DUVPP_DNS=ON (default).
  std::shared_ptr<Resolver> MakeResolver(int* error = nullptr);
#endif

#if defined(UVPP_HAS_FS)
  /// Asynchronous filesystem access bound to this loop (see uvpp/platform/fs.h).
  /// Only available when the library was built with -DUVPP_FS=ON (default).
  std::shared_ptr<Fs> MakeFs(int* error = nullptr);
#endif

 private:
  struct Impl;

  explicit Loop(Options options, int* error);

  /// Loop-bound objects that are not libuv handles (so uv_walk() cannot find
  /// them) and therefore have to be stopped before the loop is torn down.
  /// Returns false when the loop is already closed.
  bool AddChild(detail::LoopChild* child);
  void RemoveChild(detail::LoopChild* child);

  friend class Resolver;
  friend bool detail::AttachLoopChild(Loop* loop, detail::LoopChild* child) noexcept;
  friend void detail::DetachLoopChild(Loop* loop, detail::LoopChild* child) noexcept;
  friend void detail::RegisterHandleNode(Loop* loop, uv_handle_t* node) noexcept;
  friend void detail::UnregisterHandleNode(Loop* loop, uv_handle_t* node) noexcept;

  static void OnWakeup(uv_async_t* handle);
  static void OnTimerPrepare(uv_prepare_t* handle);

  std::unique_ptr<Impl> impl_;
};

namespace detail {

/// Resumes a coroutine while measuring one cooperative scheduling slice.
/// Called from every runtime resume point (Op completion, Channel/Select wake,
/// Spawn start, Join wake): a long synchronous body is charged to the slice
/// between resume and the next suspension, which is what long-task warnings see.
inline void ResumeCoroutine(std::coroutine_handle<> handle) noexcept {
  if (!handle) {
    return;
  }
  Loop* loop = Loop::Current();
  // Two clock reads per resume: on a host whose clock costs more than the work
  // between two suspensions, that is the single largest term in the per-request
  // cost (measured 2.48 us of a 9.5 us round trip). Same gate as the other
  // timing sites - metrics off means no measurement, and the clock is not read.
  if (loop == nullptr || !loop->TimingMetricsEnabled()) {
    handle.resume();
    return;
  }
  const auto started = std::chrono::steady_clock::now();
  handle.resume();
  loop->RecordTaskDuration(std::chrono::steady_clock::now() - started);
}

}  // namespace detail

}  // namespace uvpp
