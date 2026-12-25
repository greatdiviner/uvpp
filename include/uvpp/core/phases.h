// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <functional>
#include <memory>

#include <uvpp/core/handle.h>

namespace uvpp {

/// uv_idle_t: runs once per loop iteration, before polling for I/O.
///
/// Only useful in specialised cases (back-to-back batch processing). An idle
/// handle keeps the loop from ever blocking, so it burns CPU - prefer a zero
/// timeout Timer unless you really need "whenever the loop is free".
class UVPP_API Idle : public Handle {
 public:
  using Callback = std::function<void()>;

  /// Creates and starts the handle; null + |error| on failure.
  static std::shared_ptr<Idle> Create(Loop* loop, Callback callback, int* error = nullptr);

  int Start(Callback callback);
  void Stop();

 private:
  Idle(Loop* loop, int* error) noexcept;

  static void OnIdle(uv_idle_t* handle);
};

/// uv_prepare_t: runs once per iteration just before the loop polls for I/O.
class UVPP_API Prepare : public Handle {
 public:
  using Callback = std::function<void()>;

  static std::shared_ptr<Prepare> Create(Loop* loop, Callback callback, int* error = nullptr);

  int Start(Callback callback);
  void Stop();

 private:
  Prepare(Loop* loop, int* error) noexcept;

  static void OnPrepare(uv_prepare_t* handle);
};

/// uv_check_t: runs once per iteration right after the loop polled for I/O.
/// Prepare + Check bracket the poll, which is the usual way to measure it.
class UVPP_API Check : public Handle {
 public:
  using Callback = std::function<void()>;

  static std::shared_ptr<Check> Create(Loop* loop, Callback callback, int* error = nullptr);

  int Start(Callback callback);
  void Stop();

 private:
  Check(Loop* loop, int* error) noexcept;

  static void OnCheck(uv_check_t* handle);
};

}  // namespace uvpp
