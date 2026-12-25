// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace uvpp {

/// An absolute URL: `scheme://[userinfo@]host[:port][/path][?query][#fragment]`.
///
/// Why this exists at all: an HTTP client needs four things out of a URL that a
/// `std::string` does not give - the origin (scheme + host + port, the key of a
/// connection pool), the request target in origin-form (`/path?query`, what goes
/// on the request line), the `Host:` header value (authority without userinfo and
/// without a default port), and RFC 3986 reference resolution so a relative
/// `Location:` can be followed.
///
/// Deliberate choices:
///
///   * **No percent-decoding.** `path` and `query` keep their bytes exactly as
///     they appeared; decoding is an application decision (and doing it here would
///     make `Target()` no longer byte-identical to what the peer sent).
///   * **No IDNA.** A non-ASCII host is rejected rather than silently mangled;
///     convert to punycode before parsing.
///   * **No `std::optional` for the port.** `port == 0` means "the scheme
///     default", which is exactly what the wire format says.
class UVPP_API Url {
 public:
  std::string scheme;    ///< lowercased, no ':'
  std::string userinfo;  ///< without the '@'
  std::string host;      ///< lowercased; IPv6 literals keep their brackets
  unsigned short port = 0;  ///< 0 = the scheme default
  std::string path = "/";   ///< always starts with '/' when the URL has an authority
  std::string query;        ///< without '?'
  std::string fragment;     ///< without '#'

  /// Parses an absolute URL. `UV_EINVAL` for anything that is not one: a missing
  /// scheme, an empty host, a port that is not a number in 1..65535, or bytes
  /// outside the RFC 3986 character set.
  static Result<Url> Parse(std::string_view text);

  /// Resolves `reference` against this (absolute) URL, RFC 3986 §5.2: the shape
  /// every `Location:` header takes - absolute, `//host/path`, `/abs`, `rel/x`,
  /// `../up`, `?query-only`.
  Result<Url> Resolve(std::string_view reference) const;

  /// `https` / `wss`: the two schemes that carry TLS.
  bool secure() const noexcept;
  /// `port`, or 80 for http/ws and 443 for https/wss.
  unsigned short EffectivePort() const noexcept;
  /// `host[:port]`, port omitted when it is the scheme default. This is the
  /// `Host:` header value.
  std::string Authority() const;
  /// `/path[?query]`: what goes on the request line.
  std::string Target() const;
  /// The pool key: `scheme://host:port`, always with an explicit port.
  std::string Origin() const;
  /// Absolute form, credentials included when present.
  std::string ToString() const;

  static unsigned short DefaultPort(std::string_view scheme) noexcept;

  bool operator==(const Url&) const = default;
};

}  // namespace uvpp
