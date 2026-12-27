// uvpp integrations — what a non-2xx HTTP answer looks like.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <string>

namespace uvpp {
namespace integrations {

/// A non-2xx answer from a service client.
///
/// Errors are split in two on purpose: `Result<T>` carries "we never got an
/// answer at all" (connect failure, timeout, cancel, truncated body), while a
/// server that *did* answer with 4xx/5xx hands the status back as a **value**.
/// A caller retries a 503 and treats a 404 as a domain outcome; folding both
/// into one error code loses exactly the bit that decides which.
///
/// `status == 0` means "the server answered 2xx" (an empty error).
struct HttpError {
  int status = 0;
  /// Service-specific machine code: S3 `<Code>`, ES `error.type`. Empty when
  /// the service does not have one.
  std::string code;
  /// Human-readable detail: S3 `<Message>`, ES `error.reason`, otherwise the
  /// first 512 bytes of the body (protocols without a structured error body).
  std::string message;

  bool empty() const noexcept { return status == 0; }
};

/// A service reply: the value on 2xx, or the `HttpError` on anything else.
///
/// Deliberately not `std::variant`: the common case reads `reply.value` after a
/// single `reply.ok()` check, and the error side is always the same three
/// fields. `value` is default-constructed when the request failed.
template <class T>
struct Reply {
  T value{};
  HttpError error{};

  bool ok() const noexcept { return error.status == 0; }
};

/// `Reply` value for an operation with nothing to hand back (PUT/DELETE).
struct Void {};

using VoidReply = Reply<Void>;

}  // namespace integrations
}  // namespace uvpp
