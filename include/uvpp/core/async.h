// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <functional>
#include <memory>

#include <uvpp/core/handle.h>

namespace uvpp {

/// uv_async_t: the only handle that libuv allows to be triggered from any
/// thread. Use it to hand work to a loop that runs elsewhere.
///
/// Semantics inherited from libuv: sends are *coalesced*, i.e. calling Send()
/// a thousand times may produce a single callback. Keep one Async per producer
/// thread and let the callback drain a queue (uvpp::Loop::Post does exactly
/// that internally).
class UVPP_API Async : public Handle {
 public:
  using Callback = std::function<void()>;

  /// Returns null and writes the negative libuv code to |error| when the handle
  /// could not be created. No exceptions.
  static std::shared_ptr<Async> Create(Loop* loop, Callback callback, int* error = nullptr);

  /// Thread-safe. Returns 0 on success, UV_EBADF once the handle is closing or
  /// already closed.
  int Send();

  /// Replaces the callback. Thread-safe; the new callback takes effect on the
  /// next invocation.
  void SetCallback(Callback callback);

 private:
  Async(Loop* loop, Callback callback, int* error) noexcept;

  static void OnAsync(uv_async_t* handle);
};

}  // namespace uvpp
