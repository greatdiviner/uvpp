// uvpp integrations — minimal protobuf *encoder* (wire format, no runtime).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace integrations {
namespace pb {

/// Accumulates one protobuf message. Every Append* returns void: encoding
/// cannot fail (allocation failure throws bad_alloc, like the rest of uvpp).
///
/// Field numbers must be in 1..536870911 and not in the reserved range
/// 19000..19999; invalid calls are ignored (no wire bytes) so a bad caller
/// cannot corrupt an otherwise valid stream silently inside the encoder.
class UVPP_API Writer {
 public:
  // Scalar fields: key = (field << 3) | wire_type.
  void Varint(std::uint32_t field, std::uint64_t value);       // wire 0
  void Int32(std::uint32_t field, std::int32_t value);         // negative -> 10-byte varint
  void Sint32(std::uint32_t field, std::int32_t value);        // zigzag
  void Sint64(std::uint32_t field, std::int64_t value);        // zigzag
  void Bool(std::uint32_t field, bool value);                  // wire 0
  void Double(std::uint32_t field, double value);              // wire 1, little-endian
  void Float(std::uint32_t field, float value);                // wire 5, little-endian
  void Fixed64(std::uint32_t field, std::uint64_t value);      // wire 1, little-endian
  void String(std::uint32_t field, std::string_view value);    // wire 2
  void Bytes(std::uint32_t field, std::string_view value);     // wire 2
  void Message(std::uint32_t field, const Writer& nested);     // wire 2, length-prefixed
  /// Nested message from a callback: builds into a temporary Writer first,
  /// then writes the length prefix (no back-patching into the output string).
  void Message(std::uint32_t field, const std::function<void(Writer&)>& fill);

  /// Packed repeated: field tag carries wire 2 and the length is the payload.
  /// Empty spans write NOTHING (no zero-length tag).
  void PackedVarint(std::uint32_t field, std::span<const std::uint64_t> values);
  void PackedDouble(std::uint32_t field, std::span<const double> values);

  std::string_view bytes() const noexcept { return out_; }
  void Clear() noexcept { out_.clear(); }

 private:
  std::string out_;
};

/// Standalone helpers for tests and callers that only need a varint fragment.
UVPP_API void AppendVarint(std::string* out, std::uint64_t value);
UVPP_API std::size_t VarintSize(std::uint64_t value);

}  // namespace pb
}  // namespace integrations
}  // namespace uvpp
