// uvpp - store::redis private timeout utility (RAII deadline for one operation).
//
// Why this exists instead of a core `Deadline`: uvpp has no Deadline type. The
// reference shape documented in <uvpp/core/cancel.h> is "derive a CancelSource
// and arm a Timer yourself"; this class is that shape, packaged so a coroutine
// cannot forget to stop the timer.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uv.h>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/timer.h>

#include <chrono>
#include <memory>
#include <utility>

namespace uvpp {
namespace store {
namespace redis {

/// A scope-bound deadline: child CancelSource + one-shot Timer.
///
/// Semantics:
///  * `Arm(loop, parent, budget)` derives a CancelSource from |parent| (so the
///    caller's cancellation still propagates) and, when `budget > 0`, starts a
///    one-shot Timer that cancels it with `UV_ETIMEDOUT`.
///  * `budget <= 0` arms no timer: the token only mirrors |parent|.
///  * The Timer is owned by this object and stopped in the destructor (and in
///    `Disarm()`). That is the whole point: dropping a Timer handle without
///    keeping it alive silently cancelled the deadline in the pre-4.x
///    `RunAfter` code path (`CHANGELOG` 4.x), and a timer that fires after the
///    coroutine frame is gone would call into freed memory.
///  * `expired()` tells whether the deadline won the race: it is true only when
///    this object's timer set `UV_ETIMEDOUT` as the cancel cause. A parent
///    cancellation carries the parent's reason and leaves it false, so callers
///    can map `UV_ECANCELED` to `UV_ETIMEDOUT` only for real deadlines.
///
/// Thread rules: Arm/Disarm and destruction happen on the loop thread (inside
/// the coroutine that owns the Timeout). `token()` is a normal CancelToken and
/// may be handed to any awaitable.
class UVPP_API Timeout {
 public:
  Timeout() noexcept = default;
  ~Timeout() { Disarm(); }

  Timeout(Timeout&& other) noexcept
      : source_(std::move(other.source_)), timer_(std::move(other.timer_)) {}
  Timeout& operator=(Timeout&& other) noexcept {
    if (this != &other) {
      Disarm();
      source_ = std::move(other.source_);
      timer_ = std::move(other.timer_);
    }
    return *this;
  }
  Timeout(const Timeout&) = delete;
  Timeout& operator=(const Timeout&) = delete;

  /// |loop| must be non-null. Fails with `UV_EINVAL` when it is null and with
  /// the Timer's creation/start error when the deadline could not be armed.
  static Result<Timeout> Arm(Loop* loop, CancelToken parent, std::chrono::milliseconds budget) {
    if (loop == nullptr) return Error(UV_EINVAL);
    Timeout result;
    result.source_ = std::make_shared<CancelSource>(CancelSource::Derived(parent, loop));
    if (budget.count() > 0) {
      int create_error = 0;
      auto timer = Timer::Create(loop, &create_error);
      if (!timer) return Error(create_error < 0 ? create_error : UV_ENOMEM);
      std::shared_ptr<CancelSource> source = result.source_;
      const int started = timer->Start(budget, [source]() {
        // First cause wins inside CancelState: if |parent| was cancelled first
        // this is a no-op and expired() stays false.
        source->Cancel(UV_ETIMEDOUT, "redis: operation timed out");
      });
      if (started < 0) return Error(started);
      result.timer_ = std::move(timer);
    }
    return Result<Timeout>(std::move(result));
  }

  bool armed() const noexcept { return source_ != nullptr; }

  /// Token to hand to every awaitable in the operation.
  CancelToken token() const noexcept { return source_ ? source_->Token() : CancelToken{}; }

  bool cancelled() const noexcept { return source_ != nullptr && source_->cancelled(); }

  /// True only when this object's timer is the one that cancelled the token.
  bool expired() const noexcept {
    return source_ != nullptr && source_->cause().reason == UV_ETIMEDOUT;
  }

  /// Stops the timer immediately; idempotent. The token stays valid (and keeps
  /// mirroring |parent|), it just no longer expires on its own.
  void Disarm() noexcept {
    if (timer_) {
      timer_->Stop();
      timer_.reset();
    }
  }

 private:
  std::shared_ptr<CancelSource> source_;
  std::shared_ptr<Timer> timer_;
};

}  // namespace redis
}  // namespace store
}  // namespace uvpp