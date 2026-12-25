// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>

#include <memory>
#include <utility>

namespace uvpp {

class Signal;

namespace detail {

/// One coroutine parked in NextSignal().
///
/// Same contract as Op / AcceptSlot: the Signal owns one reference and the
/// awaiter owns another, so a signal delivered after the frame was destroyed (or
/// after the wait was cancelled) completes a slot nobody waits for instead of
/// resuming freed memory.
struct UVPP_API SignalSlot : Op {
  int status = 0;
  int signum = 0;
  bool cancelled = false;

  /// Fills the slot and resumes the waiter, once. Safe to call with an empty
  /// handle (a delivery that raced the awaiter's setup).
  void Deliver(int status_in, int signum_in) noexcept {
    if (completed) {
      return;
    }
    status = status_in;
    signum = signum_in;
    Complete();
  }
};

}  // namespace detail
}  // namespace uvpp
