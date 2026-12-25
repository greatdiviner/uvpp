// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Writer layer of util::codec: bounds-checked serialization into a fixed
// std::span<std::uint8_t>, or a sizing pass without writing bytes.

#ifndef UVPP_CORE_DETAIL_CODEC_WRITER_H_
#define UVPP_CORE_DETAIL_CODEC_WRITER_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "uvpp/core/detail/codec/primitive.h"

namespace uvpp::util::codec {

/// Tag for constructing a measuring writer (no output buffer).
struct codec_measure_tag {
  explicit codec_measure_tag() = default;
};

inline constexpr codec_measure_tag kMeasure{};

class writer {
 public:
  explicit writer(std::span<std::uint8_t> out, CodecLimits limits = {}) noexcept
      : out_(out), limits_(limits) {}

  explicit writer(codec_measure_tag, CodecLimits limits = {}) noexcept
      : measure_(true), limits_(limits) {}

  /// Creates a writer that only measures the encoded size (no allocation).
  static writer measuring(CodecLimits limits = {}) noexcept {
    return writer(kMeasure, limits);
  }

  bool ok() const noexcept { return error_ == 0; }
  int error() const noexcept { return error_; }

  /// Explicit Result form for call sites that want to early-return on the
  /// first failed field instead of checking ok() after a chain.
  Result<void> status() const noexcept {
    if (ok()) return Result<void>{};
    return Error(error_);
  }
  bool measuring() const noexcept { return measure_; }
  std::size_t size() const noexcept { return pos_; }
  /// Bytes left in the destination buffer; 0 while measuring.
  std::size_t remaining() const noexcept {
    return measure_ ? 0 : (pos_ <= out_.size() ? out_.size() - pos_ : 0);
  }

  /// Clears a sticky error and resets the cursor.  Existing buffer bytes are
  /// not zeroed; the next write starts at offset 0.
  void reset() noexcept { pos_ = 0; error_ = 0; depth_ = 0; }

  // Fixed-width big-endian / little-endian scalars.
  writer& u8(std::uint8_t v) { return PutByte(v); }
  writer& i8(std::int8_t v) { return PutByte(static_cast<std::uint8_t>(v)); }
  writer& u16_be(std::uint16_t v) noexcept {
    std::uint8_t b[2];
    detail::StoreU16Be(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& u16_le(std::uint16_t v) noexcept {
    std::uint8_t b[2];
    detail::StoreU16Le(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& i16_be(std::int16_t v) { return u16_be(static_cast<std::uint16_t>(v)); }
  writer& i16_le(std::int16_t v) { return u16_le(static_cast<std::uint16_t>(v)); }
  writer& u32_be(std::uint32_t v) noexcept {
    std::uint8_t b[4];
    detail::StoreU32Be(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& u32_le(std::uint32_t v) noexcept {
    std::uint8_t b[4];
    detail::StoreU32Le(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& i32_be(std::int32_t v) { return u32_be(static_cast<std::uint32_t>(v)); }
  writer& i32_le(std::int32_t v) { return u32_le(static_cast<std::uint32_t>(v)); }
  writer& u64_be(std::uint64_t v) noexcept {
    std::uint8_t b[8];
    detail::StoreU64Be(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& u64_le(std::uint64_t v) noexcept {
    std::uint8_t b[8];
    detail::StoreU64Le(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& i64_be(std::int64_t v) { return u64_be(static_cast<std::uint64_t>(v)); }
  writer& i64_le(std::int64_t v) { return u64_le(static_cast<std::uint64_t>(v)); }
  writer& f32_be(float v) noexcept {
    std::uint8_t b[4];
    store_f32_be(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& f32_le(float v) noexcept {
    std::uint8_t b[4];
    store_f32_le(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& f64_be(double v) noexcept {
    std::uint8_t b[8];
    store_f64_be(b, v);
    return PutBytes(b, sizeof(b));
  }
  writer& f64_le(double v) noexcept {
    std::uint8_t b[8];
    store_f64_le(b, v);
    return PutBytes(b, sizeof(b));
  }

  writer& varint(std::uint64_t v) noexcept {
    if (!ok()) return *this;
    std::uint8_t b[10];
    const std::size_t n = EncodeVarint(v, b);
    return PutBytes(b, n);
  }

  /// LEB128 length prefix followed by |value| bytes.
  writer& bytes(std::span<const std::uint8_t> value) {
    if (!ok()) return *this;
    if (value.size() > limits_.max_string_bytes) {
      Fail(detail::CodecError::kTooLarge);
      return *this;
    }
    const std::size_t prefix = VarintSize(value.size());
    if (value.size() > std::numeric_limits<std::size_t>::max() - prefix) {
      Fail(detail::CodecError::kTooLarge);
      return *this;
    }
    const std::size_t total = prefix + value.size();
    if (!Preflight(total)) return *this;
    const std::size_t cp = pos_;
    varint(value.size());
    if (ok()) PutRaw(value.data(), value.size());
    if (!ok()) pos_ = cp;
    return *this;
  }

  /// LEB128 length prefix followed by UTF-8/raw string bytes.
  writer& string(std::string_view value) {
    return bytes(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
  }

  /// Fixed-width bytes with no length prefix.
  writer& raw_bytes(std::span<const std::uint8_t> value) noexcept {
    return PutBytes(value.data(), value.size());
  }

  /// Fixed-width raw text with no length prefix.
  writer& raw_string(std::string_view value) noexcept {
    return PutBytes(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
  }

  // Containers: element order is deterministic for ordered containers;
  // unordered containers use their iteration order (no re-sorting guarantee
  // beyond what the container exposes).
  template <class T>
  writer& vector_be(const std::vector<T>& value);
  template <class T>
  writer& vector_le(const std::vector<T>& value);
  template <class T>
  writer& set_be(const std::set<T>& value);
  template <class T>
  writer& set_le(const std::set<T>& value);
  template <class K, class V>
  writer& map_be(const std::map<K, V>& value);
  template <class K, class V>
  writer& map_le(const std::map<K, V>& value);
  template <class T>
  writer& unordered_set_be(const std::unordered_set<T>& value);
  template <class T>
  writer& unordered_set_le(const std::unordered_set<T>& value);
  template <class K, class V>
  writer& unordered_map_be(const std::unordered_map<K, V>& value);
  template <class K, class V>
  writer& unordered_map_le(const std::unordered_map<K, V>& value);

 private:
  void Fail(detail::CodecError error) noexcept {
    if (error_ == 0) error_ = detail::ErrorCode(error);
  }

  bool Preflight(std::size_t n) noexcept {
    if (!ok()) return false;
    if (n > limits_.max_bytes || pos_ > limits_.max_bytes - n) {
      Fail(detail::CodecError::kTooLarge);
      return false;
    }
    if (!measure_ && (pos_ > out_.size() || n > out_.size() - pos_)) {
      Fail(detail::CodecError::kNoBuffer);
      return false;
    }
    return true;
  }

  writer& PutByte(std::uint8_t v) noexcept {
    if (!Preflight(1)) return *this;
    if (!measure_) out_[pos_] = v;
    ++pos_;
    return *this;
  }

  writer& PutBytes(const std::uint8_t* data, std::size_t n) noexcept {
    if (!Preflight(n)) return *this;
    PutRaw(data, n);
    return *this;
  }

  void PutRaw(const std::uint8_t* data, std::size_t n) noexcept {
    if (!measure_ && n > 0) {
      std::memcpy(out_.data() + pos_, data, n);
    }
    pos_ += n;
  }

  bool BeginContainer(std::size_t count) noexcept {
    if (!ok()) return false;
    if (count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
      Fail(detail::CodecError::kTooMany);
      return false;
    }
    ++depth_;
    return true;
  }

  void EndContainer() noexcept {
    if (depth_ > 0) --depth_;
  }

  std::span<std::uint8_t> out_{};
  std::size_t pos_ = 0;
  bool measure_ = false;
  int error_ = 0;
  std::size_t depth_ = 0;
  CodecLimits limits_{};
};

}  // namespace uvpp::util::codec

#endif  // UVPP_CORE_DETAIL_CODEC_WRITER_H_