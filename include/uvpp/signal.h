// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/export.h>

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
class UVPP_API Signal : public Handle {
 public:
  using Callback = std::function<void(int signum)>;

  /// Registers and starts immediately. Returns null and writes the negative
  /// libuv code to |error| on failure (UV_ENOSYS for unsupported signals on
  /// Windows, UV_EINVAL for a non-positive |signum|). No exceptions.
  static std::shared_ptr<Signal> Create(Loop* loop, int signum, Callback callback,
                                        bool oneshot = false, int* error = nullptr);

  /// Starts (or re-targets) the watcher. Returns 0 or a negative libuv code.
  int Start(int signum);
  /// Starts a watcher that fires exactly once and then stops itself.
  int StartOnce(int signum);
  void Stop();

  int signum() const noexcept { return signum_; }

 private:
  Signal(Loop* loop, int signum, Callback callback, int* error) noexcept;

  int signum_ = 0;

  static void OnSignal(uv_signal_t* handle, int signum);
};

}  // namespace uvpp
