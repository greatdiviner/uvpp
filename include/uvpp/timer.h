// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <functional>
#include <memory>

#include <uvpp/handle.h>

namespace uvpp {

/// uv_timer_t. All durations are milliseconds.
///
/// Start()/Stop()/Again() must be called on the loop thread. Use
/// Loop::RunInLoop() when you are elsewhere.
class Timer : public Handle {
 public:
  using Callback = std::function<void()>;

  explicit Timer(Loop* loop);

  /// One-shot timer.
  void Start(std::chrono::milliseconds delay, Callback callback);
  /// Repeating timer; |repeat| == 0 means "repeat once" - use Start(delay, cb).
  void Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat, Callback callback);

  void Stop();
  /// Restarts with the timeout/repeat the timer was started with.
  void Again();
  /// Changes the repeat interval used by Again().
  void SetRepeat(std::chrono::milliseconds repeat);

  std::chrono::milliseconds repeat() const;
  std::chrono::milliseconds due_in() const;
  bool IsRepeating() const;

  /// Makes the timer close itself right after its callback returned.
  void SetSelfClosing(bool self_closing) noexcept;

 private:
  static void OnTimer(uv_timer_t* handle);
};

}  // namespace uvpp
