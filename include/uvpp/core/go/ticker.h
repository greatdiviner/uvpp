// uvpp - go: Ticker, AfterFuncTimer and AfterFunc.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/go/channel.h>
#include <uvpp/core/timer.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace uvpp {

/// A periodic tick source - Go's `time.Ticker`, delivered through a one-element
/// channel exactly like Go does.
///
/// The buffer is what makes it safe to be slow: ticks that nobody collected are
/// merged into the next one (and counted in `dropped()`), instead of queueing up
/// an unbounded backlog of stale ticks.
///
///     Ticker ticker(loop, std::chrono::seconds(1));
///     for (;;) {
///       auto tick = co_await ticker.Tick(token);   // Result<uint64_t>
///       if (!tick) break;                          // cancelled or stopped (UV_EOF)
///       co_await Flush();
///     }
///
/// Create it on (or before) the loop thread; Stop() closes the channel, so a
/// pending Tick() finishes with UV_EOF.
class Ticker {
 public:
  struct State {
    Loop* loop = nullptr;
    std::shared_ptr<Channel<std::uint64_t>> values;
    std::shared_ptr<Timer> timer;
    std::uint64_t ticks = 0;
    std::uint64_t dropped = 0;
  };

  Ticker(Loop* loop, std::chrono::milliseconds period)
      : state_(std::make_shared<State>()),
        period_(period) {
    state_->values = std::make_shared<Channel<std::uint64_t>>(1);
    state_->loop = loop != nullptr ? loop : Loop::Current();
    StartTimer();
  }

  ~Ticker() { Stop(); }

  Ticker(const Ticker&) = delete;
  Ticker& operator=(const Ticker&) = delete;

  /// Waits for the next tick and returns its sequence number (1, 2, 3, ...).
  Channel<std::uint64_t>::RecvAwaiter Tick(CancelToken token = {}) {
    return state_->values->Recv(std::move(token));
  }

  /// Stops the timer and closes the channel: pending and later Tick() calls
  /// return UV_EOF, buffered ticks are still delivered first.
  void Stop() noexcept {
    if (state_->timer) {
      state_->timer->Stop();
      state_->timer.reset();
    }
    state_->values->Close();
  }

  /// Go's `Ticker.Reset(d)`: stops the old periodic timer and starts a new one
  /// with |period|.  A stopped (closed) ticker cannot be reopened; a
  /// non-positive period leaves the ticker stopped.
  void Reset(std::chrono::milliseconds period) noexcept {
    if (state_->timer) {
      state_->timer->Stop();
      state_->timer.reset();
    }
    period_ = period;
    if (state_->values->closed() || state_->loop == nullptr || period_.count() <= 0) {
      return;
    }
    StartTimer();
  }

  std::uint64_t ticks() const noexcept { return state_->ticks; }
  std::uint64_t dropped() const noexcept { return state_->dropped; }
  std::chrono::milliseconds period() const noexcept { return period_; }

 private:
  void StartTimer() {
    if (state_->loop == nullptr || period_.count() <= 0 || state_->values->closed()) {
      return;
    }
    std::weak_ptr<State> weak = state_;  // the timer must not own its own state
    state_->timer = state_->loop->RunEvery(period_, [weak]() {
      auto state = weak.lock();
      if (!state) {
        return;
      }
      ++state->ticks;
      if (!state->values->TrySend(state->ticks)) {
        ++state->dropped;  // subscriber is behind: merge this tick into the next
      }
    });
  }

  std::shared_ptr<State> state_;
  std::chrono::milliseconds period_{0};
};

/// Go's `time.After`: a cancellable one-shot wait, shaped as a Task so it can be
/// composed with `co_await` / `Select`.  A non-positive delay completes without
/// suspending; cancellation returns `UV_ECANCELED` (or the token's reason).
inline Task<Result<void>> After(std::chrono::milliseconds delay, CancelToken token = {}) {
  co_return co_await SleepFor(delay, std::move(token));
}

/// Handle returned by `AfterFunc()`: `Stop()` cancels a pending callback and
/// returns whether it was still pending; a fired or stopped timer cannot be
/// restarted (create a new one).
class AfterFuncTimer {
 public:
  struct State {
    std::function<void()> fn;
    std::shared_ptr<Timer> timer;
    std::atomic<bool> stopped{false};
    std::atomic<bool> fired{false};
  };

  AfterFuncTimer() noexcept = default;

  AfterFuncTimer(Loop* loop, std::chrono::milliseconds delay, std::function<void()> fn) {
    if (!fn) {
      return;
    }
    Loop* target = loop != nullptr ? loop : Loop::Current();
    if (target == nullptr) {
      return;
    }
    state_ = std::make_shared<State>();
    state_->fn = std::move(fn);
    auto state = state_;
    const auto wait = delay.count() < 0 ? std::chrono::milliseconds{0} : delay;
    state_->timer = target->RunAfter(wait, [state]() {
      if (state->stopped.load()) {
        return;
      }
      state->fired.store(true);
      auto fn = std::move(state->fn);
      state->timer.reset();  // break state -> timer -> callback -> state cycle
      if (fn) {
        fn();
      }
    });
  }

  ~AfterFuncTimer() { Stop(); }

  AfterFuncTimer(const AfterFuncTimer&) = delete;
  AfterFuncTimer& operator=(const AfterFuncTimer&) = delete;
  AfterFuncTimer(AfterFuncTimer&&) noexcept = default;
  AfterFuncTimer& operator=(AfterFuncTimer&&) noexcept = default;

  /// True while the timer exists and has not fired nor been stopped.
  bool active() const noexcept { return state_ && !state_->stopped.load() && !state_->fired.load(); }
  bool fired() const noexcept { return state_ && state_->fired.load(); }

  /// Cancels the callback if it has not run yet.  Like Ticker::Stop(), call on
  /// the timer's loop thread (active()/fired() may be read from any thread).
  bool Stop() noexcept {
    if (!state_ || state_->stopped.load() || state_->fired.load()) {
      return false;
    }
    state_->stopped.store(true);
    if (state_->timer) {
      state_->timer->Stop();
      state_->timer.reset();
    }
    state_->fn = nullptr;
    return true;
  }

 private:
  std::shared_ptr<State> state_;
};

/// Go's `time.AfterFunc`: run |fn| on the loop thread after |delay|.  The timer
/// keeps itself alive until it fires even if the returned handle is dropped, so
/// dropping the handle does not silently cancel the callback; call Stop() to
/// cancel it explicitly.
template <class Fn>
AfterFuncTimer AfterFunc(Loop* loop, std::chrono::milliseconds delay, Fn&& fn) {
  return AfterFuncTimer(loop, delay, std::function<void()>(std::forward<Fn>(fn)));
}

}  // namespace uvpp
