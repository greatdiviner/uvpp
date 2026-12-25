// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// uvpp::util::codec - unified binary serialization utilities.
//
// Public entry point.  All layers are included here so callers only need
// <uvpp/core/util/codec.h> (or <uvpp/core.h> for the whole core module).
//
// Layers:
//   primitive  explicit be/le load/store for fixed-width scalars + LEB128
//   writer     bounds-checked serialization into std::span<std::uint8_t> or a
//              sizing pass with no writes/allocation
//   reader     atomic bounds/limit-checked deserialization into Result<T>
//   container  std::vector / set / map / unordered_* with LEB128 count prefix
//
// Conventions:
//   * No exceptions: every fallible read returns uvpp::Result<T>, writer is
//     sticky-error (`ok()` / `error()`), and errors use the same UV_E* codes
//     as the rest of uvpp (UV_ENOBUFS, UV_EINVAL, UV_EMSGSIZE, UV_E2BIG,
//     UV_EPROTO, UV_ENOTSUP).
//   * Naming: type/container name first with _be/_le suffix for multi-byte
//     scalars and containers (u32_be, i64_le, f64_be, vector_be); single-byte
//     u8/i8 and bytes/raw_bytes/string carry no endian suffix.
//   * No reflection, schema language, compression or encryption; complex
//     messages belong in the optional Protobuf plugin.
//   * std::string / bytes are LEB128-length-prefixed.  Containers encode a
//     LEB128 element count followed by each element using the chosen byte
//     order.  Ordered containers produce deterministic bytes; unordered
//     containers follow the container's iteration order.

#ifndef UVPP_CORE_UTIL_CODEC_H_
#define UVPP_CORE_UTIL_CODEC_H_

#include <cstddef>
#include <utility>

#include "uvpp/core/detail/codec/primitive.h"
#include "uvpp/core/detail/codec/writer.h"
#include "uvpp/core/detail/codec/reader.h"
#include "uvpp/core/detail/codec/container.h"

namespace uvpp::util::codec {

/// Runs |fn(writer&)| against a measuring writer and returns the number of
/// bytes the same calls would write to a buffer.  Returns 0 if |fn| tripped a
/// codec limit/error; use writer::measuring() directly to inspect ok()/error().
template <class Fn>
std::size_t measure(Fn&& fn, CodecLimits limits = {}) {
  writer w = writer::measuring(limits);
  std::forward<Fn>(fn)(w);
  return w.ok() ? w.size() : 0;
}

}  // namespace uvpp::util::codec

#endif  // UVPP_CORE_UTIL_CODEC_H_