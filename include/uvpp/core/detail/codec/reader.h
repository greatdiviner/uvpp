// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Reader layer of util::codec: bounds/limit-checked deserialization from a
// std::span<const std::uint8_t>.  Each primitive read is atomic: on failure
// the cursor is unchanged.

#ifndef UVPP_CORE_DETAIL_CODEC_READER_H_
#define UVPP_CORE_DETAIL_CODEC_READER_H_

#include <bit>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "uvpp/core/detail/codec/primitive.h"

namespace uvpp::util::codec {

class reader {
 public:
  explicit reader(std::span<const std::uint8_t> in, CodecLimits limits = {}) noexcept
      : in_(in), limits_(limits) {}

  explicit reader(std::string_view text, CodecLimits limits = {}) noexcept
      : in_(text.empty() ? std::span<const std::uint8_t>{}
                         : std::span<const std::uint8_t>(
                               reinterpret_cast<const std::uint8_t*>(text.data()), text.size())),
        limits_(limits) {}

  std::size_t size() const noexcept { return in_.size(); }
  std::size_t position() const noexcept { return pos_; }
  std::size_t remaining() const noexcept { return pos_ <= in_.size() ? in_.size() - pos_ : 0; }
  std::span<const std::uint8_t> remaining_bytes() const noexcept {
    return pos_ <= in_.size() ? in_.subspan(pos_) : std::span<const std::uint8_t>{};
  }
  CodecLimits limits() const noexcept { return limits_; }

  /// Moves the cursor back to a previously recorded position.
  bool Rewind(std::size_t position) noexcept {
    if (position > in_.size()) return false;
    pos_ = position;
    return true;
  }

  Result<std::uint8_t> u8() { return GetByte(); }
  Result<std::int8_t> i8() {
    auto v = GetByte();
    if (!v) return Error(v.error());
    return std::bit_cast<std::int8_t>(*v);
  }

  Result<std::uint16_t> u16_be() { return LoadScalar<std::uint16_t>(2, true); }
  Result<std::uint16_t> u16_le() { return LoadScalar<std::uint16_t>(2, false); }
  Result<std::int16_t> i16_be() { return LoadSigned<std::int16_t>(2, true); }
  Result<std::int16_t> i16_le() { return LoadSigned<std::int16_t>(2, false); }

  Result<std::uint32_t> u32_be() { return LoadScalar<std::uint32_t>(4, true); }
  Result<std::uint32_t> u32_le() { return LoadScalar<std::uint32_t>(4, false); }
  Result<std::int32_t> i32_be() { return LoadSigned<std::int32_t>(4, true); }
  Result<std::int32_t> i32_le() { return LoadSigned<std::int32_t>(4, false); }

  Result<std::uint64_t> u64_be() { return LoadScalar<std::uint64_t>(8, true); }
  Result<std::uint64_t> u64_le() { return LoadScalar<std::uint64_t>(8, false); }
  Result<std::int64_t> i64_be() { return LoadSigned<std::int64_t>(8, true); }
  Result<std::int64_t> i64_le() { return LoadSigned<std::int64_t>(8, false); }

  Result<float> f32_be() { return LoadFloat<float>(true); }
  Result<float> f32_le() { return LoadFloat<float>(false); }
  Result<double> f64_be() { return LoadFloat<double>(true); }
  Result<double> f64_le() { return LoadFloat<double>(false); }

  Result<std::uint64_t> varint() {
    if (OverInputLimit()) return Error(detail::ErrorCode(detail::CodecError::kTooLarge));
    std::size_t used = 0;
    auto value = DecodeVarint(remaining_bytes(), &used, limits_.strict);
    if (!value) return Error(value.error());
    pos_ += used;
    return value;
  }

  /// LEB128 length prefix followed by that many bytes; returns a view into the
  /// reader's input (no allocation).
  Result<std::span<const std::uint8_t>> bytes() {
    const std::size_t start = pos_;
    auto len = varint();
    if (!len) return Error(len.error());
    if (*len > limits_.max_string_bytes) {
      pos_ = start;
      return Error(detail::ErrorCode(detail::CodecError::kTooLarge));
    }
    if (*len > remaining()) {
      pos_ = start;
      return Error(detail::ErrorCode(detail::CodecError::kInvalid));
    }
    if (*len == 0) return std::span<const std::uint8_t>{};
    auto view = in_.subspan(pos_, static_cast<std::size_t>(*len));
    pos_ += static_cast<std::size_t>(*len);
    return view;
  }

  /// LEB128 length prefix followed by text; returns a view into the input.
  Result<std::string_view> string() {
    auto raw = bytes();
    if (!raw) return Error(raw.error());
    if (raw->empty()) return std::string_view{};
    return std::string_view(reinterpret_cast<const char*>(raw->data()), raw->size());
  }

  /// Fixed-width raw bytes with no length prefix.
  Result<std::span<const std::uint8_t>> raw_bytes(std::size_t count) {
    if (OverInputLimit()) return Error(detail::ErrorCode(detail::CodecError::kTooLarge));
    if (count > remaining()) {
      return Error(detail::ErrorCode(detail::CodecError::kInvalid));
    }
    if (count == 0) return std::span<const std::uint8_t>{};
    auto view = in_.subspan(pos_, count);
    pos_ += count;
    return view;
  }

  // Containers mirror writer's explicit byte-order methods.
  template <class T>
  Result<std::vector<T>> vector_be();
  template <class T>
  Result<std::vector<T>> vector_le();
  template <class T>
  Result<std::set<T>> set_be();
  template <class T>
  Result<std::set<T>> set_le();
  template <class K, class V>
  Result<std::map<K, V>> map_be();
  template <class K, class V>
  Result<std::map<K, V>> map_le();
  template <class T>
  Result<std::unordered_set<T>> unordered_set_be();
  template <class T>
  Result<std::unordered_set<T>> unordered_set_le();
  template <class K, class V>
  Result<std::unordered_map<K, V>> unordered_map_be();
  template <class K, class V>
  Result<std::unordered_map<K, V>> unordered_map_le();

 private:
  bool OverInputLimit() const noexcept { return in_.size() > limits_.max_bytes; }

  Result<std::uint8_t> GetByte() {
    if (OverInputLimit()) return Error(detail::ErrorCode(detail::CodecError::kTooLarge));
    if (remaining() < 1) return Error(detail::ErrorCode(detail::CodecError::kInvalid));
    return in_[pos_++];
  }

  template <class U>
  Result<U> LoadScalar(std::size_t width, bool big_endian) {
    if (OverInputLimit()) return Error(detail::ErrorCode(detail::CodecError::kTooLarge));
    if (remaining() < width) {
      return Error(detail::ErrorCode(detail::CodecError::kInvalid));
    }
    const std::uint8_t* p = in_.data() + pos_;
    U value{};
    if constexpr (sizeof(U) == 2) {
      value = big_endian ? detail::LoadU16Be(p) : detail::LoadU16Le(p);
    } else if constexpr (sizeof(U) == 4) {
      value = big_endian ? detail::LoadU32Be(p) : detail::LoadU32Le(p);
    } else if constexpr (sizeof(U) == 8) {
      value = big_endian ? detail::LoadU64Be(p) : detail::LoadU64Le(p);
    }
    pos_ += width;
    return value;
  }

  template <class S>
  Result<S> LoadSigned(std::size_t width, bool big_endian) {
    using U = std::make_unsigned_t<S>;
    auto raw = LoadScalar<U>(width, big_endian);
    if (!raw) return Error(raw.error());
    return std::bit_cast<S>(*raw);
  }

  template <class F>
  Result<F> LoadFloat(bool big_endian) {
    if (OverInputLimit()) return Error(detail::ErrorCode(detail::CodecError::kTooLarge));
    if (remaining() < sizeof(F)) {
      return Error(detail::ErrorCode(detail::CodecError::kInvalid));
    }
    const std::uint8_t* p = in_.data() + pos_;
    F value{};
    if constexpr (sizeof(F) == 4) {
      value = big_endian ? load_f32_be(p) : load_f32_le(p);
    } else if constexpr (sizeof(F) == 8) {
      value = big_endian ? load_f64_be(p) : load_f64_le(p);
    }
    pos_ += sizeof(F);
    return value;
  }

  std::span<const std::uint8_t> in_{};
  std::size_t pos_ = 0;
  std::size_t depth_ = 0;
  CodecLimits limits_{};
};

}  // namespace uvpp::util::codec

#endif  // UVPP_CORE_DETAIL_CODEC_READER_H_