
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

/// Business-level encoding, checksums and diagnostics - **never** part of a
/// transport filter chain.
///
/// Everything here is a pure function over bytes: no loop, no allocation hidden
/// inside, no exceptions. Hex/base64/percent-encoding and CRC are what headers,
/// URLs, shard ids and log lines need; putting them in the filter pipeline is a
/// bandwidth tax, which is why they live here instead (DESIGN §18).
///
/// All encoders *clear* the output first and append to it, so a caller can write
/// `Encode(&out, chunk1); Encode(&out, chunk2);` to build one string.

// --------------------------------------------------------------------------
// hex

/// Lowercase hex by default; `upper` switches to `A-F`.
UVPP_API int HexEncode(std::string* out, std::span<const std::uint8_t> bytes, bool upper = false);

/// Strict decoder: rejects odd lengths and any character outside `[0-9a-fA-F]`
/// (`UV_EINVAL`) instead of skipping it. |out| keeps its previous contents on
/// error only if the caller passed a non-empty vector - it is cleared up front.
UVPP_API int HexDecode(std::vector<std::uint8_t>* out, std::string_view text);

// --------------------------------------------------------------------------
// base64

/// RFC 4648 base64. `url_safe` uses `-` and `_` instead of `+` and `/`;
/// `padding=false` omits the `=` characters (JOSE style).
UVPP_API int Base64Encode(std::string* out, std::span<const std::uint8_t> bytes, bool url_safe = false,
                          bool padding = true);

/// Accepts standard *and* URL-safe alphabets, with or without padding, and
/// rejects embedded whitespace or invalid trailing bits (`UV_EINVAL`).
UVPP_API int Base64Decode(std::vector<std::uint8_t>* out, std::string_view text);

// --------------------------------------------------------------------------
// percent-encoding

/// Percent-encodes everything outside the unreserved set (`A-Za-z0-9-._~`).
/// |extra_unsafe| is added to the unsafe set - pass `"/"` to encode a path
/// segment, `"&="` to encode a query value, and so on.
UVPP_API int PercentEncode(std::string* out, std::string_view text, std::string_view extra_unsafe = {});

/// Reverses PercentEncode (also accepts `+` as a space, the form-encoding
/// convention). Returns `UV_EINVAL` for a malformed `%` escape.
UVPP_API int PercentDecode(std::string* out, std::string_view text);

// --------------------------------------------------------------------------
// checksums, not cryptography

/// CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320) - the one zlib and PNG use.
/// Pass the previous return value as |seed| to chain buffers; the initial value
/// is 0.
UVPP_API std::uint32_t Crc32(std::span<const std::uint8_t> bytes, std::uint32_t seed = 0);

/// CRC-64/XZ (reflected, poly 0xC96C5795D7870F42) - what xz and many storage
/// formats use. Same chaining contract as Crc32.
UVPP_API std::uint64_t Crc64(std::span<const std::uint8_t> bytes, std::uint64_t seed = 0);

// --------------------------------------------------------------------------
// diagnostics

/// `00000000  68 65 6c 6c 6f 20 77 6f  72 6c 64 0a              |hello world.|`
/// lines, capped at |max_bytes| (the tail is reported as a count, not printed).
/// For logs and test failures - it allocates, so do not call it in a hot path.
UVPP_API std::string HexDump(std::span<const std::uint8_t> bytes, std::size_t max_bytes = 256);

/// Same, for a string that is probably text.
UVPP_API std::string HexDump(std::string_view text, std::size_t max_bytes = 256);

}  // namespace uvpp
