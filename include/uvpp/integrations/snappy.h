// uvpp integrations — Snappy block format (v1: literal-only encoder).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace uvpp {
namespace integrations {
namespace snappy {

/// Block-format encoder. v1 emits literals only: always valid, always
/// decodable, overhead ≈ 1 byte per 60 input bytes plus the length varint.
/// Literal-only cannot fail, so it returns std::string directly (PLAN §2 #9;
/// the task book's `Result<std::string>` signature is superseded here).
UVPP_API std::string Encode(std::string_view input);

/// For test self-checks and future decoding; production paths do not call it.
/// Handles both literals and all three copy tag forms (byte-wise overlapping
/// copies). Returns UV_EINVAL for truncated/malformed input or when the
/// decoded length differs from `expected_size`.
UVPP_API Result<std::string> Decode(std::string_view compressed, std::size_t expected_size);

}  // namespace snappy
}  // namespace integrations
}  // namespace uvpp
