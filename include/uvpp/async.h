// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <functional>
#include <memory>

#include <uvpp/handle.h>

namespace uvpp {

/// uv_async_t: the only handle that libuv allows to be triggered from any
/// thread. Use it to hand work to a loop that runs elsewhere.
///
/// Semantics inherited from libuv: sends are *coalesced*, i.e. calling Send()
/// a thousand times may produce a single callback. Keep one Async per producer
/// thread and let the callback drain a queue (uvpp::Loop::Post does exactly
/// that internally).
class Async : public Handle {
 public:
  using Callback = std::function<void()>;

  Async(Loop* loop, Callback callback);

  /// Thread-safe. Returns false when the handle is already closing.
  bool Send();

  /// Replaces the callback. Thread-safe; the new callback takes effect on the
  /// next invocation.
  void SetCallback(Callback callback);

 private:
  static void OnAsync(uv_async_t* handle);
};

}  // namespace uvpp
