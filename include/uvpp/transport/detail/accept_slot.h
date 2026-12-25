// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>

#include <memory>
#include <utility>

namespace uvpp {

class Tcp;

namespace detail {

/// One pending Accept() on a listening Tcp.
///
/// Same contract as Op: the server owns one reference and the awaiter owns
/// another, so a connection that arrives after the frame was destroyed (or after
/// the coroutine was cancelled) completes a slot nobody waits for instead of
/// resuming freed memory.
struct UVPP_API AcceptSlot : Op {
  int status = 0;
  bool cancelled = false;
  std::shared_ptr<Tcp> connection;

  /// Fills the slot and resumes the waiter, once. Safe to call from the loop
  /// thread with an empty handle (a delivery that raced the awaiter's setup).
  void Deliver(int status_in, std::shared_ptr<Tcp> connection_in) noexcept {
    if (completed) {
      return;
    }
    status = status_in;
    connection = std::move(connection_in);
    Complete();
  }
};

}  // namespace detail
}  // namespace uvpp
