// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <functional>
#include <memory>

#include <uvpp/handle.h>

namespace uvpp {

/// uv_signal_t: turns a process signal into a loop callback.
///
/// Platform notes:
///   * POSIX: any catchable signal (SIGINT, SIGTERM, SIGUSR1, SIGHUP, ...).
///   * Windows: libuv only supports SIGINT and SIGBREAK, delivered through a
///     console control handler, plus SIGTERM/SIGHUP which libuv emulates for
///     some subsystems. Registering anything else fails with UV_ENOSYS.
///   * iOS/Android: signals work, but iOS may deliver them late while the app is
///     suspended; do not rely on them for timing.
class Signal : public Handle {
 public:
  using Callback = std::function<void(int signum)>;

  /// Registers and starts immediately. Throws uvpp::Error on failure.
  Signal(Loop* loop, int signum, Callback callback, bool oneshot = false);

  /// Starts (or re-targets) the watcher.
  void Start(int signum);
  /// Starts a watcher that fires exactly once and then stops itself.
  void StartOnce(int signum);
  void Stop();

  int signum() const noexcept { return signum_; }

 private:
  int signum_ = 0;

  static void OnSignal(uv_signal_t* handle, int signum);
};

}  // namespace uvpp
