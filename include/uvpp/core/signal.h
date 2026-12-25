// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstddef>
#include <functional>
#include <memory>

#include <uvpp/core/detail/signal_slot.h>
#include <uvpp/core/handle.h>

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

  // --- coroutine support (see uvpp/core/coro_io.h, NextSignal) ---------------------
  //
  // Go spells this "signal.Notify(ch)": signals become values a goroutine can
  // wait for. The C++ shape is one parked SignalSlot per waiting coroutine;
  // a delivery goes to the oldest waiter, and only falls back to the callback
  // when nobody is waiting.

  /// Parks |slot| for the next delivery. Returns 0, or UV_EOF when the handle is
  /// already closed (in which case nothing is parked).
  int Park(const std::shared_ptr<detail::SignalSlot>& slot);

  /// Withdraws a parked |slot|. Called by the awaiter on cancellation or when it
  /// goes away; safe to call for a slot that was already removed.
  void Unpark(const std::shared_ptr<detail::SignalSlot>& slot);

  /// Number of parked coroutines (diagnostics and tests).
  std::size_t PendingWaiters() const;

 private:
  Signal(Loop* loop, int signum, Callback callback, int* error) noexcept;

  int signum_ = 0;

  static void OnSignal(uv_signal_t* handle, int signum);
};

}  // namespace uvpp
