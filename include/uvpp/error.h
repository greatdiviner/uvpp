// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <stdexcept>
#include <string>
#include <system_error>

namespace uvpp {

/// Thrown when libuv reports a failure (a negative |code|).
///
/// Only construction / setup failures are reported this way (uv_loop_init,
/// uv_timer_init, ...). Runtime operations that cannot fail meaningfully are
/// plain void, and operations that can (uv_timer_start, uv_async_send, ...)
/// either throw or return bool - see the individual classes.
class Error : public std::runtime_error {
 public:
  Error(int code, std::string context);

  /// Raw libuv error code, e.g. UV_EBUSY.
  int code() const noexcept { return code_; }

  std::error_code ToErrorCode() const noexcept;

 private:
  int code_;
};

/// "EBUSY: resource busy or locked" for |code|.
std::string StrError(int code);

/// std::error_category for libuv codes.
const std::error_category& ErrorCategory();

namespace detail {

/// Throws Error when |code| is negative, does nothing otherwise.
void ThrowIfError(int code, const char* context);

/// Throws Error(UV_EINVAL) with |context| - used for impossible states.
[[noreturn]] void ThrowInvalid(const char* context, const char* reason);

}  // namespace detail
}  // namespace uvpp
