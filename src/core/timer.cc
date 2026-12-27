// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/timer.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

struct TimerCore : HandleCore {
  uv_timer_t timer{};
  std::function<void()> callback;
  std::atomic<bool> self_closing{false};

  /// Clock selected by Options/Start(). Guarded by the loop-thread contract of
  /// Start/Stop/Again; read directly by due_in()/repeat()/clock().
  clock_type clock = clock_type::uptime;

  /// Continuous-clock deadline state. Only touched on the loop thread (and
  /// protected against teardown through the registry helpers below).
  bool cont_active = false;
  uint64_t cont_deadline_ns = 0;
  uint64_t cont_repeat_ms = 0;
  uint64_t cont_delay_ms = 0;
  uint64_t cont_sequence = 0;
  uint64_t cont_generation = 0;
  uint64_t cont_start_iteration = 0;
  bool cont_registered = false;

  void OnClosed() noexcept override;
};

uint64_t ToMillis(std::chrono::milliseconds duration) {
  const auto count = duration.count();
  return count <= 0 ? 0 : static_cast<uint64_t>(count);
}

uint64_t MillisToNanos(uint64_t ms) {
  constexpr uint64_t kMax = 0xFFFFFFFFFFFFFFFFULL;
  if (ms > kMax / 1000000ULL) {
    return kMax;
  }
  return ms * 1000000ULL;
}

uint64_t AddNanos(uint64_t now_ns, uint64_t delta_ms) {
  const uint64_t delta_ns = MillisToNanos(delta_ms);
  constexpr uint64_t kMax = 0xFFFFFFFFFFFFFFFFULL;
  if (now_ns > kMax - delta_ns) {
    return kMax;
  }
  return now_ns + delta_ns;
}

// ---------------------------------------------------------------------------
// Continuous-clock timer registry.
//
// libuv's uv_timer_t only understands the uptime clock. A continuous-clock
// timer is kept in a per-loop registry and woken through its own uv_timer_t;
// before and after every uv_run() iteration the loop calls
// PollContinuousTimers(), which fires everything whose continuous deadline
// passed while the process was frozen/asleep (in deadline order), then lets
// ordinary callbacks run. This also makes the behavior testable by advancing
// an injected continuous clock without actually sleeping.
// ---------------------------------------------------------------------------

struct LoopTimerState {
  uint64_t iteration = 0;
  std::vector<TimerCore*> timers;
};

std::mutex g_cont_mutex;
std::unordered_map<Loop*, LoopTimerState> g_cont_by_loop;
std::atomic<std::size_t> g_cont_count{0};
uint64_t g_cont_sequence = 0;

uint64_t CurrentIterationFor(Loop* loop) {
  std::lock_guard<std::mutex> lock(g_cont_mutex);
  auto it = g_cont_by_loop.find(loop);
  return it != g_cont_by_loop.end() ? it->second.iteration : 0;
}

void UnregisterContinuous(TimerCore* core) {
  if (core == nullptr || !core->cont_registered) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_cont_mutex);
  auto it = g_cont_by_loop.find(core->loop);
  if (it != g_cont_by_loop.end()) {
    auto& list = it->second.timers;
    list.erase(std::remove(list.begin(), list.end(), core), list.end());
    if (list.empty()) {
      g_cont_by_loop.erase(it);
    }
  }
  core->cont_registered = false;
  g_cont_count.fetch_sub(1, std::memory_order_relaxed);
}

void RegisterContinuous(TimerCore* core) {
  if (core == nullptr || core->cont_registered) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_cont_mutex);
  g_cont_by_loop[core->loop].timers.push_back(core);
  core->cont_registered = true;
  g_cont_count.fetch_add(1, std::memory_order_relaxed);
}

void TimerCore::OnClosed() noexcept {
  cont_active = false;
  UnregisterContinuous(this);
}

void ArmWake(TimerCore* core);

void FireCore(TimerCore* core) {
  if (core == nullptr) {
    return;
  }

  std::function<void()> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->callback;
  }

  // Resolve the self-closing decision *before* running the callback: the
  // callback may drop the last reference to this timer.
  const bool self_closing = core->self_closing.load(std::memory_order_acquire);
  std::weak_ptr<Handle> weak_self;
  if (self_closing) {
    if (Handle* owner = core->owner.load(std::memory_order_acquire)) {
      weak_self = owner->weak_from_this();
    }
  }

  const bool continuous = core->clock == clock_type::continuous;
  const uint64_t generation = core->cont_generation;

  if (callback) {
    callback();
  }

  if (self_closing) {
    if (continuous) {
      core->cont_active = false;
      uv_timer_stop(&core->timer);
      UnregisterContinuous(core);
    }
    if (auto self = weak_self.lock()) {
      self->Close();
    }
    return;
  }

  if (!continuous) {
    return;  // libuv handles repeat/one-shot for uptime timers.
  }
  if (core->clock != clock_type::continuous || !core->cont_active ||
      core->cont_generation != generation ||
      core->close_requested.load(std::memory_order_acquire)) {
    return;  // callback stopped or restarted the timer.
  }

  if (core->cont_repeat_ms > 0) {
    // Coalesce: jump to the next future period from "now" rather than firing
    // one callback per missed interval (no burst after a 30 minute freeze).
    const Result<clock::Nanos> now = clock::continuous_ns();
    if (now) {
      core->cont_deadline_ns = AddNanos(*now, core->cont_repeat_ms);
    }
    ArmWake(core);
  } else {
    core->cont_active = false;
    uv_timer_stop(&core->timer);
    UnregisterContinuous(core);
  }
}

void OnWakeTimer(uv_timer_t* handle) {
  auto* core = static_cast<TimerCore*>(handle->data);
  if (core == nullptr || core->close_requested.load(std::memory_order_acquire)) {
    return;
  }
  if (core->clock == clock_type::continuous) {
    if (!core->cont_active) {
      return;
    }
    // A timer started/re-armed from a callback belongs to the next loop
    // iteration; keep the wake armed but do not fire it in this one.
    if (core->cont_start_iteration >= CurrentIterationFor(core->loop)) {
      ArmWake(core);
      return;
    }
    const Result<clock::Nanos> now = clock::continuous_ns();
    if (!now) {
      ArmWake(core);  // clock read failure: retry later, never fire on garbage.
      return;
    }
    if (core->cont_deadline_ns > *now) {
      ArmWake(core);
      return;
    }
  }
  FireCore(core);
}

void ArmWake(TimerCore* core) {
  if (core == nullptr || !core->cont_active ||
      core->close_requested.load(std::memory_order_acquire)) {
    return;
  }
  uint64_t delay_ms = 50;
  const Result<clock::Nanos> now = clock::continuous_ns();
  if (now) {
    const uint64_t remaining_ns =
        core->cont_deadline_ns > *now ? core->cont_deadline_ns - *now : 0;
    delay_ms = (remaining_ns + 999999ULL) / 1000000ULL;
    if (delay_ms > 0x7FFFFFFFULL) {
      delay_ms = 0x7FFFFFFFULL;
    }
  }
  // Never arm the wake timer with 0 ms: a continuous timer started from inside
  // a callback (or during compensation) must take effect on the *next* loop
  // iteration, not be folded into the current one by libuv's timer phase.
  if (delay_ms == 0) {
    delay_ms = 1;
  }
  uv_timer_start(&core->timer, &OnWakeTimer, delay_ms, 0);
}

}  // namespace

std::shared_ptr<Timer> Timer::Create(Loop* loop, int* error) {
  return Create(loop, Options{}, error);
}

std::shared_ptr<Timer> Timer::Create(Loop* loop, Options options, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Timer> timer(new Timer(loop, options, error));
  if (timer->core() == nullptr) {
    return nullptr;
  }
  return timer;
}

Timer::Timer(Loop* loop, Options options, int* error) noexcept
    : Handle(loop, HandleType::kTimer, new TimerCore()) {
  auto* core = core_as<TimerCore>();
  core->clock = options.clock;
  core->self_closing.store(options.self_closing, std::memory_order_release);

  const int rc = uv_timer_init(loop->raw(), &core->timer);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->timer));

  // uv_loop_init() zeroes the repeat value, but be explicit about it.
  uv_timer_set_repeat(&core->timer, 0);
}

int Timer::Start(std::chrono::milliseconds delay, Callback callback) {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  const clock_type selected = core->clock;
  return Start(delay, std::chrono::milliseconds(0), std::move(callback), selected);
}

int Timer::Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat_interval,
                 Callback callback) {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  const clock_type selected = core->clock;
  return Start(delay, repeat_interval, std::move(callback), selected);
}

int Timer::Start(std::chrono::milliseconds delay, Callback callback, clock_type clock) {
  return Start(delay, std::chrono::milliseconds(0), std::move(callback), clock);
}

int Timer::Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat_interval,
                 Callback callback, clock_type clock) {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }

  Result<clock::Nanos> now(clock::Nanos{0});
  if (clock == clock_type::continuous) {
    now = clock::continuous_ns();
    if (!now) {
      return now.error();
    }
  }

  const uint64_t delay_ms = ToMillis(delay);
  const uint64_t repeat_ms = ToMillis(repeat_interval);

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }

  ++core->cont_generation;
  if (core->clock == clock_type::continuous && core->cont_active) {
    core->cont_active = false;
    UnregisterContinuous(core);
  }
  core->clock = clock;
  core->cont_delay_ms = delay_ms;
  core->cont_repeat_ms = repeat_ms;

  if (clock == clock_type::uptime) {
    core->cont_active = false;
    return uv_timer_start(&core->timer, &OnWakeTimer, delay_ms, repeat_ms);
  }

  uv_timer_stop(&core->timer);
  core->cont_active = true;
  core->cont_deadline_ns = AddNanos(*now, delay_ms);
  {
    std::lock_guard<std::mutex> guard(g_cont_mutex);
    core->cont_sequence = ++g_cont_sequence;
    auto it = g_cont_by_loop.find(core->loop);
    core->cont_start_iteration = it != g_cont_by_loop.end() ? it->second.iteration : 0;
  }
  RegisterContinuous(core);
  ArmWake(core);
  return 0;
}

void Timer::Stop() {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return;
  }
  ++core->cont_generation;
  if (core->clock == clock_type::continuous) {
    core->cont_active = false;
    UnregisterContinuous(core);
  }
  uv_timer_stop(&core->timer);
}

int Timer::Again() {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (core->clock == clock_type::uptime) {
    return uv_timer_again(&core->timer);
  }
  if (core->cont_repeat_ms == 0) {
    return UV_EINVAL;
  }
  const Result<clock::Nanos> now = clock::continuous_ns();
  if (!now) {
    return now.error();
  }
  ++core->cont_generation;
  core->cont_deadline_ns = AddNanos(*now, core->cont_repeat_ms);
  core->cont_active = true;
  {
    std::lock_guard<std::mutex> guard(g_cont_mutex);
    core->cont_sequence = ++g_cont_sequence;
    auto it = g_cont_by_loop.find(core->loop);
    core->cont_start_iteration = it != g_cont_by_loop.end() ? it->second.iteration : 0;
  }
  RegisterContinuous(core);
  ArmWake(core);
  return 0;
}

void Timer::SetRepeat(std::chrono::milliseconds repeat_interval) {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return;
  }
  const uint64_t repeat_ms = ToMillis(repeat_interval);
  core->cont_repeat_ms = repeat_ms;
  core->cont_delay_ms = repeat_ms;
  uv_timer_set_repeat(&core->timer, repeat_ms);
}

std::chrono::milliseconds Timer::repeat() const {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return std::chrono::milliseconds(0);
  }
  if (core->clock == clock_type::continuous) {
    return std::chrono::milliseconds(core->cont_repeat_ms);
  }
  return std::chrono::milliseconds(uv_timer_get_repeat(&core->timer));
}

std::chrono::milliseconds Timer::due_in() const {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return std::chrono::milliseconds(0);
  }
  if (core->clock == clock_type::continuous) {
    if (!core->cont_active || core->close_requested.load(std::memory_order_acquire)) {
      return std::chrono::milliseconds(0);
    }
    const Result<clock::Nanos> now = clock::continuous_ns();
    if (!now || core->cont_deadline_ns <= *now) {
      return std::chrono::milliseconds(0);
    }
    const uint64_t remaining_ns = core->cont_deadline_ns - *now;
    return std::chrono::milliseconds((remaining_ns + 999999ULL) / 1000000ULL);
  }
  return std::chrono::milliseconds(uv_timer_get_due_in(&core->timer));
}

bool Timer::IsRepeating() const { return repeat().count() > 0; }

clock_type Timer::clock() const noexcept {
  auto* core = core_as<TimerCore>();
  return core != nullptr ? core->clock : clock_type::uptime;
}

void Timer::SetSelfClosing(bool self_closing) noexcept {
  auto* core = core_as<TimerCore>();
  if (core != nullptr) {
    core->self_closing.store(self_closing, std::memory_order_release);
  }
}

namespace detail {

void PollContinuousTimers(Loop* loop) {
  if (loop == nullptr || g_cont_count.load(std::memory_order_relaxed) == 0) {
    return;
  }
  const Result<clock::Nanos> now = clock::continuous_ns();
  if (!now) {
    return;  // no fake firing on clock read failure
  }

  struct Due {
    uint64_t deadline_ns;
    uint64_t sequence;
    TimerCore* core;
  };
  std::vector<Due> due;
  uint64_t iteration = 0;
  {
    std::lock_guard<std::mutex> lock(g_cont_mutex);
    auto it = g_cont_by_loop.find(loop);
    if (it == g_cont_by_loop.end()) {
      return;
    }
    LoopTimerState& state = it->second;
    iteration = ++state.iteration;
    for (TimerCore* core : state.timers) {
      if (core == nullptr || !core->cont_active ||
          core->clock != clock_type::continuous ||
          core->close_requested.load(std::memory_order_acquire)) {
        continue;
      }
      if (core->cont_start_iteration >= iteration) {
        continue;  // started/restarted from a callback in this iteration
      }
      if (core->cont_deadline_ns <= *now) {
        due.push_back(Due{core->cont_deadline_ns, core->cont_sequence, core});
      }
    }
  }
  if (due.empty()) {
    return;
  }
  std::sort(due.begin(), due.end(), [](const Due& a, const Due& b) {
    if (a.deadline_ns != b.deadline_ns) {
      return a.deadline_ns < b.deadline_ns;
    }
    return a.sequence < b.sequence;
  });
  for (const Due& entry : due) {
    TimerCore* core = entry.core;
    // A previous callback in this batch may have stopped or restarted it.
    if (!core->cont_active || core->clock != clock_type::continuous ||
        core->close_requested.load(std::memory_order_acquire)) {
      continue;
    }
    if (core->cont_start_iteration >= iteration) {
      continue;  // an earlier callback stopped/restarted it in this batch
    }
    if (core->cont_deadline_ns > *now) {
      continue;
    }
    FireCore(core);
  }
}

void ForgetContinuousTimers(Loop* loop) noexcept {
  if (loop == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_cont_mutex);
  auto it = g_cont_by_loop.find(loop);
  if (it != g_cont_by_loop.end()) {
    const std::size_t count = it->second.timers.size();
    for (TimerCore* core : it->second.timers) {
      if (core != nullptr) {
        core->cont_registered = false;
        core->cont_active = false;
      }
    }
    g_cont_by_loop.erase(it);
    g_cont_count.fetch_sub(count, std::memory_order_relaxed);
  }
}

}  // namespace detail

}  // namespace uvpp
