// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <chrono>
#include <functional>
#include <memory>

#include <uvpp/core/clock.h>
#include <uvpp/core/handle.h>

namespace uvpp {

/// uv_timer_t. All durations are milliseconds.
///
/// Start()/Stop()/Again() must be called on the loop thread. Use
/// Loop::RunInLoop() when you are elsewhere.
class UVPP_API Timer : public Handle {
 public:
  using Callback = std::function<void()>;

  /// Construction options. |clock| selects which monotonic clock the timer's
  /// deadlines use: `uptime` (default, pauses during device sleep; matches the
  /// existing libuv timer semantics) or `continuous` (keeps advancing during
  /// sleep; deadlines are compensated when the loop wakes). |self_closing|
  /// matches SetSelfClosing().
  struct Options {
    clock_type clock = clock_type::uptime;
    bool self_closing = false;
  };

  /// Returns null and writes the negative libuv code to |error| on failure.
  static std::shared_ptr<Timer> Create(Loop* loop, int* error = nullptr);
  static std::shared_ptr<Timer> Create(Loop* loop, Options options, int* error = nullptr);

  /// One-shot timer. Returns 0 or a negative libuv code.
  /// The clock source is the one selected in Options (default: uptime).
  int Start(std::chrono::milliseconds delay, Callback callback);
  /// Repeating timer; |repeat| == 0 means "repeat once" - use Start(delay, cb).
  int Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat, Callback callback);

  /// Explicit-clock overloads; the selected clock becomes clock().
  int Start(std::chrono::milliseconds delay, Callback callback, clock_type clock);
  int Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat, Callback callback,
            clock_type clock);

  void Stop();
  /// Restarts with the timeout/repeat the timer was started with.
  int Again();
  /// Changes the repeat interval used by Again().
  void SetRepeat(std::chrono::milliseconds repeat);

  std::chrono::milliseconds repeat() const;
  std::chrono::milliseconds due_in() const;
  bool IsRepeating() const;
  /// Clock source used by the current/last Start().
  clock_type clock() const noexcept;

  /// Makes the timer close itself right after its callback returned.
  void SetSelfClosing(bool self_closing) noexcept;

 private:
  Timer(Loop* loop, Options options, int* error) noexcept;
};

}  // namespace uvpp
