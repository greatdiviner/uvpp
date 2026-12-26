// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/cancel.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/web/http.h>
#include <uvpp/web/http_server.h>

#include <ctime>
#include <string>
#include <string_view>

namespace uvpp {
namespace http {

/// Options for `ServeContent()`. Every field has a safe default.
struct ContentOptions {
  /// Sent as `Content-Type` on the full response and on each multipart range
  /// part. Empty omits the header.
  std::string_view content_type = "text/plain; charset=utf-8";

  /// Entity tag including its quotes, e.g. `"v12"`. Empty lets
  /// `ServeContent()` derive a strong tag from the representation bytes, which
  /// costs one pass over the whole body **per request** - fine for small
  /// payloads, wrong for a hot 1 MiB object. A server that keeps its
  /// representations around should derive the tag once with `MakeETag()` (or
  /// use the inode/mtime form a static file server has) and pass it here.
  std::string_view etag;

  /// Value for `Last-Modified`; zero omits the header and disables
  /// `If-Modified-Since` handling.
  std::time_t last_modified = 0;

  /// Sent verbatim as `Cache-Control` when non-empty.
  std::string_view cache_control;

  /// Answer single and multiple `Range: bytes=...` requests with 206/416.
  /// Disable when the caller needs absolute control over the status.
  bool enable_ranges = true;
};

/// Strong entity tag derived only from the representation bytes:
/// `"<length>-<fnv1a64>"`. Stable across processes and platforms.
UVPP_API std::string MakeETag(std::string_view body);

/// IMF-fixdate, e.g. `Sun, 06 Nov 1994 08:49:37 GMT` (RFC 9110 §5.6.7).
UVPP_API std::string FormatHttpDate(std::time_t time);

/// Parses IMF-fixdate (the form servers must emit). Returns false on
/// malformed input or out-of-range fields.
UVPP_API bool ParseHttpDate(std::string_view text, std::time_t* out);

/// Serves a complete in-memory representation with the response semantics a
/// PCDN origin needs: `GET`/`HEAD` only, `ETag` + `If-None-Match` → 304,
/// `Last-Modified` + `If-Modified-Since` → 304, and `Range` → 206/416
/// (single ranges and `multipart/byteranges` for multiple ranges).
///
/// Rules that matter for cache and PCDN correctness:
///   * `If-None-Match` takes precedence over `If-Modified-Since`.
///   * Entity-tag comparison is weak for `If-None-Match` and strong for
///     `If-Range`, matching RFC 9110.
///   * Ranges are ignored (full 200) whenever the server may send a compressed
///     representation (`RequestContext::response_compression_enabled()`) and
///     the peer accepts one, when `If-Range` does not match, for
///     malformed `Range` syntax, and for non-`GET` methods. Returning the full
///     representation is always a valid response to an unsatisfiable Range.
///   * `HEAD` keeps the headers the equivalent `GET` would produce and
///     suppresses the body through `RequestContext`.
///   * Non-`GET`/`HEAD` requests get 405 with `Allow: GET, HEAD`.
UVPP_API Task<Result<void>> ServeContent(RequestContext& ctx, std::string_view body,
                                         ContentOptions options = {}, CancelToken token = {});

}  // namespace http
}  // namespace uvpp