// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <chrono>
#include <functional>
#include <memory>

#include <uvpp/core/handle.h>

namespace uvpp {

/// uv_timer_t. All durations are milliseconds.
///
/// Start()/Stop()/Again() must be called on the loop thread. Use
/// Loop::RunInLoop() when you are elsewhere.
class UVPP_API Timer : public Handle {
 public:
  using Callback = std::function<void()>;

  /// Returns null and writes the negative libuv code to |error| on failure.
  static std::shared_ptr<Timer> Create(Loop* loop, int* error = nullptr);

  /// One-shot timer. Returns 0 or a negative libuv code.
  int Start(std::chrono::milliseconds delay, Callback callback);
  /// Repeating timer; |repeat| == 0 means "repeat once" - use Start(delay, cb).
  int Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat, Callback callback);

  void Stop();
  /// Restarts with the timeout/repeat the timer was started with.
  int Again();
  /// Changes the repeat interval used by Again().
  void SetRepeat(std::chrono::milliseconds repeat);

  std::chrono::milliseconds repeat() const;
  std::chrono::milliseconds due_in() const;
  bool IsRepeating() const;

  /// Makes the timer close itself right after its callback returned.
  void SetSelfClosing(bool self_closing) noexcept;

 private:
  Timer(Loop* loop, int* error) noexcept;

  static void OnTimer(uv_timer_t* handle);
};

}  // namespace uvpp
