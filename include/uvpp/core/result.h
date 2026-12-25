// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <optional>
#include <utility>

namespace uvpp {

namespace detail {
/// Tag type used by Error(); convert to any Result<T>.
struct ErrorTag {
  int code;
};
}  // namespace detail

/// The error channel of the coroutine layer: a value or a negative libuv code.
///
/// Why not `std::expected`? It needs libstdc++ 12 / MSVC 19.33 / Xcode 15. The
/// supported compiler floor includes GCC 11.4 (Ubuntu 22.04 LTS, the default
/// toolchain of the platform uvpp targets), so uvpp ships this std::expected
/// shaped type instead: same member names, same `if (!r)` spelling, no
/// exceptions, one code path on every platform (no `#ifdef` divergence).
///
///     Result<std::size_t> n = co_await WriteTo(&stream, "hi");
///     if (!n) co_return Error(n.error());
///
/// There are no exceptions anywhere in uvpp, so a failure *has* to be a value:
/// this is the type that carries it.
template <class T>
class Result {
 public:
  using value_type = T;

  /// Implicit, so `co_return value;` works in a coroutine returning Result<T>.
  Result(T value) : value_(std::move(value)) {}
  /// Implicit, so `co_return Error(UV_EOF);` works.
  Result(detail::ErrorTag error) : error_(error.code) {}

  bool has_value() const noexcept { return value_.has_value(); }
  explicit operator bool() const noexcept { return has_value(); }

  /// A reference into this result. Note the corollary: never bind a reference to
  /// `.value()` of a *temporary* result (`auto& v = Make().value();`) - the temporary
  /// dies at the end of that statement and the reference dangles. Copy it, or keep the
  /// result in a named variable first.
  T& value() & { return *value_; }
  const T& value() const& { return *value_; }
  T&& value() && { return std::move(*value_); }

  T& operator*() & { return *value_; }
  const T& operator*() const& { return *value_; }
  T* operator->() { return &*value_; }
  const T* operator->() const { return &*value_; }

  /// The error code; 0 while the result holds a value.
  int error() const noexcept { return error_; }

  T value_or(T fallback) const& { return value_ ? *value_ : std::move(fallback); }

 private:
  std::optional<T> value_;
  int error_ = 0;
};

/// Result<void>: success or a code.
template <>
class Result<void> {
 public:
  using value_type = void;

  Result() noexcept = default;
  Result(detail::ErrorTag error) noexcept : error_(error.code) {}

  bool has_value() const noexcept { return error_ == 0; }
  explicit operator bool() const noexcept { return has_value(); }
  void value() const noexcept {}
  int error() const noexcept { return error_; }

 private:
  int error_ = 0;
};

/// `co_return Error(rc);` - the short spelling of a failed Result.
inline detail::ErrorTag Error(int code) noexcept { return detail::ErrorTag{code}; }

/// True when |r| holds an error equal to |code|.
template <class T>
inline bool IsError(const Result<T>& result, int code) noexcept {
  return !result && result.error() == code;
}

}  // namespace uvpp

/// Propagates an error out of the enclosing coroutine: Go's
/// `if err != nil { return err }` in one line.
///
///     UVPP_TRY(n, co_await WriteTo(&stream, header));   // declares `n`
///     UVPP_TRY_VOID(co_await WriteTo(&stream, body));  // check only
///
/// The enclosing coroutine must return `uvpp::Result<...>` directly or as
/// `uvpp::Task<uvpp::Result<...>>`.
#define UVPP_TRY(name, expr) \
  auto name = (expr);        \
  if (!name) co_return ::uvpp::Error(name.error())

#define UVPP_TRY_VOID(expr)                            \
  do {                                                 \
    auto uvpp_try_ = (expr);                           \
    if (!uvpp_try_) co_return ::uvpp::Error(uvpp_try_.error()); \
  } while (false)
