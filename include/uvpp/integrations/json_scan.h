// uvpp integrations — read-only zero-allocation JSON value locator.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace uvpp {
namespace integrations {
namespace json_scan {

/// Returns the raw bytes of the first value matching `path`.
/// Paths are dot-separated: "hits.total.value", "0.Address", "a.b.2.c"
/// (arrays use decimal indices). For string values the returned view is the
/// inner content (without quotes); for other values it is the raw token /
/// container bytes. Returns nullopt when the path is missing or the document
/// is not valid JSON. Duplicate keys: the first matching key wins.
UVPP_API std::optional<std::string_view> Find(std::string_view json, std::string_view path);

/// Returns the number of elements of the array at `path` (e.g. "hits.hits").
/// nullopt when the document is invalid, the path is missing, or the value is
/// not an array.
UVPP_API std::optional<std::size_t> CountArray(std::string_view json, std::string_view path);

/// Unescapes a JSON string value: `\" \\ \/ \b \f \n \r \t \uXXXX`.
/// Accepts the quoted form ("...") or the already-stripped inner bytes.
/// `\uXXXX` handles BMP code points only; surrogate pairs are preserved as
/// their raw `\uXXXX\uXXXX` escapes (never merged). Malformed escapes return
/// UV_EINVAL.
UVPP_API Result<std::string> Unescape(std::string_view quoted);

}  // namespace json_scan
}  // namespace integrations
}  // namespace uvpp
