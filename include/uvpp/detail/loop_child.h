// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/export.h>

namespace uvpp {

class Loop;

namespace detail {

/// Objects that are bound to a Loop but are not libuv handles, so uv_walk()
/// cannot find them: the DNS resolver owns an OS side thread that posts results
/// back into the loop and therefore has to be stopped *before* the loop dies.
///
/// A child is registered with Loop::AddChild() and removed again with
/// Loop::RemoveChild(); ~Loop calls OnLoopShutdown() on every remaining child
/// while the loop is still valid.
class UVPP_API LoopChild {
 public:
  virtual ~LoopChild() = default;

  /// Called from ~Loop, on the loop thread, exactly once. Must stop any
  /// background activity and must not post new tasks afterwards.
  virtual void OnLoopShutdown() = 0;
};

}  // namespace detail
}  // namespace uvpp
