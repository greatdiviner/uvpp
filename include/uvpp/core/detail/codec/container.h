// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Container layer of util::codec: vector / set / map / unordered_* with an
// explicit element byte order.  The LEB128 element count comes first, then
// each element encoded with the same codec rules.

#ifndef UVPP_CORE_DETAIL_CODEC_CONTAINER_H_
#define UVPP_CORE_DETAIL_CODEC_CONTAINER_H_

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "uvpp/core/detail/codec/reader.h"
#include "uvpp/core/detail/codec/writer.h"

namespace uvpp::util::codec::detail {

enum class Endian {
  kBe,
  kLe,
};

template <class>
inline constexpr bool kAlwaysFalse = false;

template <class T>
struct IsVector : std::false_type {};
template <class T>
struct IsVector<std::vector<T>> : std::true_type {};

template <class T>
struct IsSet : std::false_type {};
template <class T>
struct IsSet<std::set<T>> : std::true_type {};

template <class T>
struct IsMap : std::false_type {};
template <class K, class V>
struct IsMap<std::map<K, V>> : std::true_type {};

template <class T>
struct IsUnorderedSet : std::false_type {};
template <class T>
struct IsUnorderedSet<std::unordered_set<T>> : std::true_type {};

template <class T>
struct IsUnorderedMap : std::false_type {};
template <class K, class V>
struct IsUnorderedMap<std::unordered_map<K, V>> : std::true_type {};

template <Endian E, class T>
writer& WriteValue(writer& w, const T& value) {
  if constexpr (std::is_same_v<T, bool>) {
    w.u8(value ? 1 : 0);
  } else if constexpr (std::is_integral_v<T>) {
    using U = std::make_unsigned_t<T>;
    const U u = static_cast<U>(value);
    if constexpr (sizeof(T) == 1) {
      w.u8(static_cast<std::uint8_t>(u));
    } else if constexpr (sizeof(T) == 2) {
      if constexpr (E == Endian::kBe) {
        w.u16_be(static_cast<std::uint16_t>(u));
      } else {
        w.u16_le(static_cast<std::uint16_t>(u));
      }
    } else if constexpr (sizeof(T) == 4) {
      if constexpr (E == Endian::kBe) {
        w.u32_be(static_cast<std::uint32_t>(u));
      } else {
        w.u32_le(static_cast<std::uint32_t>(u));
      }
    } else if constexpr (sizeof(T) == 8) {
      if constexpr (E == Endian::kBe) {
        w.u64_be(static_cast<std::uint64_t>(u));
      } else {
        w.u64_le(static_cast<std::uint64_t>(u));
      }
    } else {
      static_assert(kAlwaysFalse<T>, "unsupported integral codec width");
    }
  } else if constexpr (std::is_floating_point_v<T>) {
    if constexpr (std::is_same_v<T, float>) {
      if constexpr (E == Endian::kBe) {
        w.f32_be(value);
      } else {
        w.f32_le(value);
      }
    } else if constexpr (std::is_same_v<T, double>) {
      if constexpr (E == Endian::kBe) {
        w.f64_be(value);
      } else {
        w.f64_le(value);
      }
    } else {
      static_assert(kAlwaysFalse<T>, "unsupported floating-point codec width");
    }
  } else if constexpr (std::is_same_v<T, std::string>) {
    w.string(value);
  } else if constexpr (std::is_same_v<T, std::string_view>) {
    w.string(value);
  } else if constexpr (IsVector<T>::value) {
    if constexpr (E == Endian::kBe) {
      w.vector_be<typename T::value_type>(value);
    } else {
      w.vector_le<typename T::value_type>(value);
    }
  } else if constexpr (IsSet<T>::value) {
    if constexpr (E == Endian::kBe) {
      w.set_be<typename T::value_type>(value);
    } else {
      w.set_le<typename T::value_type>(value);
    }
  } else if constexpr (IsMap<T>::value) {
    if constexpr (E == Endian::kBe) {
      w.map_be<typename T::key_type, typename T::mapped_type>(value);
    } else {
      w.map_le<typename T::key_type, typename T::mapped_type>(value);
    }
  } else if constexpr (IsUnorderedSet<T>::value) {
    if constexpr (E == Endian::kBe) {
      w.unordered_set_be<typename T::value_type>(value);
    } else {
      w.unordered_set_le<typename T::value_type>(value);
    }
  } else if constexpr (IsUnorderedMap<T>::value) {
    if constexpr (E == Endian::kBe) {
      w.unordered_map_be<typename T::key_type, typename T::mapped_type>(value);
    } else {
      w.unordered_map_le<typename T::key_type, typename T::mapped_type>(value);
    }
  } else {
    static_assert(kAlwaysFalse<T>, "unsupported util::codec value type");
  }
  return w;
}

template <class To, class From>
To BitsTo(From value) noexcept {
  static_assert(sizeof(To) == sizeof(From));
  static_assert(std::is_trivially_copyable_v<From> && std::is_trivially_copyable_v<To>);
  return std::bit_cast<To>(value);
}

template <Endian E, class T>
Result<T> ReadValue(reader& r) {
  if constexpr (std::is_same_v<T, bool>) {
    auto v = r.u8();
    if (!v) return Error(v.error());
    return *v != 0;
  } else if constexpr (std::is_integral_v<T>) {
    using U = std::make_unsigned_t<T>;
    U raw{};
    if constexpr (sizeof(T) == 1) {
      auto v = r.u8();
      if (!v) return Error(v.error());
      raw = static_cast<U>(*v);
    } else if constexpr (sizeof(T) == 2) {
      auto v = (E == Endian::kBe) ? r.u16_be() : r.u16_le();
      if (!v) return Error(v.error());
      raw = static_cast<U>(*v);
    } else if constexpr (sizeof(T) == 4) {
      auto v = (E == Endian::kBe) ? r.u32_be() : r.u32_le();
      if (!v) return Error(v.error());
      raw = static_cast<U>(*v);
    } else if constexpr (sizeof(T) == 8) {
      auto v = (E == Endian::kBe) ? r.u64_be() : r.u64_le();
      if (!v) return Error(v.error());
      raw = static_cast<U>(*v);
    } else {
      static_assert(kAlwaysFalse<T>, "unsupported integral codec width");
    }
    return BitsTo<T>(raw);
  } else if constexpr (std::is_floating_point_v<T>) {
    if constexpr (std::is_same_v<T, float>) {
      auto v = (E == Endian::kBe) ? r.f32_be() : r.f32_le();
      if (!v) return Error(v.error());
      return *v;
    } else if constexpr (std::is_same_v<T, double>) {
      auto v = (E == Endian::kBe) ? r.f64_be() : r.f64_le();
      if (!v) return Error(v.error());
      return *v;
    } else {
      static_assert(kAlwaysFalse<T>, "unsupported floating-point codec width");
    }
  } else if constexpr (std::is_same_v<T, std::string>) {
    auto v = r.string();
    if (!v) return Error(v.error());
    return std::string(*v);
  } else if constexpr (std::is_same_v<T, std::string_view>) {
    auto v = r.string();
    if (!v) return Error(v.error());
    return *v;
  } else if constexpr (IsVector<T>::value) {
    if constexpr (E == Endian::kBe) {
      return r.template vector_be<typename T::value_type>();
    } else {
      return r.template vector_le<typename T::value_type>();
    }
  } else if constexpr (IsSet<T>::value) {
    if constexpr (E == Endian::kBe) {
      return r.template set_be<typename T::value_type>();
    } else {
      return r.template set_le<typename T::value_type>();
    }
  } else if constexpr (IsMap<T>::value) {
    if constexpr (E == Endian::kBe) {
      return r.template map_be<typename T::key_type, typename T::mapped_type>();
    } else {
      return r.template map_le<typename T::key_type, typename T::mapped_type>();
    }
  } else if constexpr (IsUnorderedSet<T>::value) {
    if constexpr (E == Endian::kBe) {
      return r.template unordered_set_be<typename T::value_type>();
    } else {
      return r.template unordered_set_le<typename T::value_type>();
    }
  } else if constexpr (IsUnorderedMap<T>::value) {
    if constexpr (E == Endian::kBe) {
      return r.template unordered_map_be<typename T::key_type, typename T::mapped_type>();
    } else {
      return r.template unordered_map_le<typename T::key_type, typename T::mapped_type>();
    }
  } else {
    static_assert(kAlwaysFalse<T>, "unsupported util::codec value type");
  }
}

}  // namespace uvpp::util::codec::detail

namespace uvpp::util::codec {

// ---------------------------------------------------------------------------
// writer member templates
// ---------------------------------------------------------------------------

template <class T>
inline writer& writer::vector_be(const std::vector<T>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kBe>(*this, item);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class T>
inline writer& writer::vector_le(const std::vector<T>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kLe>(*this, item);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class T>
inline writer& writer::set_be(const std::set<T>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kBe>(*this, item);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class T>
inline writer& writer::set_le(const std::set<T>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kLe>(*this, item);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class K, class V>
inline writer& writer::map_be(const std::map<K, V>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kBe>(*this, item.first);
      if (!ok()) break;
      detail::WriteValue<detail::Endian::kBe>(*this, item.second);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class K, class V>
inline writer& writer::map_le(const std::map<K, V>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kLe>(*this, item.first);
      if (!ok()) break;
      detail::WriteValue<detail::Endian::kLe>(*this, item.second);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class T>
inline writer& writer::unordered_set_be(const std::unordered_set<T>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kBe>(*this, item);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class T>
inline writer& writer::unordered_set_le(const std::unordered_set<T>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kLe>(*this, item);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class K, class V>
inline writer& writer::unordered_map_be(const std::unordered_map<K, V>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kBe>(*this, item.first);
      if (!ok()) break;
      detail::WriteValue<detail::Endian::kBe>(*this, item.second);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

template <class K, class V>
inline writer& writer::unordered_map_le(const std::unordered_map<K, V>& value) {
  const std::size_t cp = pos_;
  if (BeginContainer(value.size())) {
    varint(value.size());
    for (const auto& item : value) {
      detail::WriteValue<detail::Endian::kLe>(*this, item.first);
      if (!ok()) break;
      detail::WriteValue<detail::Endian::kLe>(*this, item.second);
      if (!ok()) break;
    }
    EndContainer();
  }
  if (!ok()) pos_ = cp;
  return *this;
}

// ---------------------------------------------------------------------------
// reader member templates
// ---------------------------------------------------------------------------

template <class T>
inline Result<std::vector<T>> reader::vector_be() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::vector<T> out;
  out.reserve(std::min<std::size_t>(n, 1024));
  for (std::size_t i = 0; i < n; ++i) {
    auto item = detail::ReadValue<detail::Endian::kBe, T>(*this);
    if (!item) {
      --depth_;
      pos_ = start;
      return Error(item.error());
    }
    out.push_back(std::move(*item));
  }
  --depth_;
  return out;
}

template <class T>
inline Result<std::vector<T>> reader::vector_le() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::vector<T> out;
  out.reserve(std::min<std::size_t>(n, 1024));
  for (std::size_t i = 0; i < n; ++i) {
    auto item = detail::ReadValue<detail::Endian::kLe, T>(*this);
    if (!item) {
      --depth_;
      pos_ = start;
      return Error(item.error());
    }
    out.push_back(std::move(*item));
  }
  --depth_;
  return out;
}

template <class T>
inline Result<std::set<T>> reader::set_be() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::set<T> out;
  for (std::size_t i = 0; i < n; ++i) {
    auto item = detail::ReadValue<detail::Endian::kBe, T>(*this);
    if (!item) {
      --depth_;
      pos_ = start;
      return Error(item.error());
    }
    out.insert(std::move(*item));
  }
  --depth_;
  return out;
}

template <class T>
inline Result<std::set<T>> reader::set_le() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::set<T> out;
  for (std::size_t i = 0; i < n; ++i) {
    auto item = detail::ReadValue<detail::Endian::kLe, T>(*this);
    if (!item) {
      --depth_;
      pos_ = start;
      return Error(item.error());
    }
    out.insert(std::move(*item));
  }
  --depth_;
  return out;
}

template <class K, class V>
inline Result<std::map<K, V>> reader::map_be() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::map<K, V> out;
  for (std::size_t i = 0; i < n; ++i) {
    auto key = detail::ReadValue<detail::Endian::kBe, K>(*this);
    if (!key) {
      --depth_;
      pos_ = start;
      return Error(key.error());
    }
    auto val = detail::ReadValue<detail::Endian::kBe, V>(*this);
    if (!val) {
      --depth_;
      pos_ = start;
      return Error(val.error());
    }
    out.insert_or_assign(std::move(*key), std::move(*val));
  }
  --depth_;
  return out;
}

template <class K, class V>
inline Result<std::map<K, V>> reader::map_le() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::map<K, V> out;
  for (std::size_t i = 0; i < n; ++i) {
    auto key = detail::ReadValue<detail::Endian::kLe, K>(*this);
    if (!key) {
      --depth_;
      pos_ = start;
      return Error(key.error());
    }
    auto val = detail::ReadValue<detail::Endian::kLe, V>(*this);
    if (!val) {
      --depth_;
      pos_ = start;
      return Error(val.error());
    }
    out.insert_or_assign(std::move(*key), std::move(*val));
  }
  --depth_;
  return out;
}

template <class T>
inline Result<std::unordered_set<T>> reader::unordered_set_be() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::unordered_set<T> out;
  out.reserve(std::min<std::size_t>(n, 1024));
  for (std::size_t i = 0; i < n; ++i) {
    auto item = detail::ReadValue<detail::Endian::kBe, T>(*this);
    if (!item) {
      --depth_;
      pos_ = start;
      return Error(item.error());
    }
    out.insert(std::move(*item));
  }
  --depth_;
  return out;
}

template <class T>
inline Result<std::unordered_set<T>> reader::unordered_set_le() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::unordered_set<T> out;
  out.reserve(std::min<std::size_t>(n, 1024));
  for (std::size_t i = 0; i < n; ++i) {
    auto item = detail::ReadValue<detail::Endian::kLe, T>(*this);
    if (!item) {
      --depth_;
      pos_ = start;
      return Error(item.error());
    }
    out.insert(std::move(*item));
  }
  --depth_;
  return out;
}

template <class K, class V>
inline Result<std::unordered_map<K, V>> reader::unordered_map_be() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::unordered_map<K, V> out;
  out.reserve(std::min<std::size_t>(n, 1024));
  for (std::size_t i = 0; i < n; ++i) {
    auto key = detail::ReadValue<detail::Endian::kBe, K>(*this);
    if (!key) {
      --depth_;
      pos_ = start;
      return Error(key.error());
    }
    auto val = detail::ReadValue<detail::Endian::kBe, V>(*this);
    if (!val) {
      --depth_;
      pos_ = start;
      return Error(val.error());
    }
    out.insert_or_assign(std::move(*key), std::move(*val));
  }
  --depth_;
  return out;
}

template <class K, class V>
inline Result<std::unordered_map<K, V>> reader::unordered_map_le() {
  const std::size_t start = pos_;
  auto count = varint();
  if (!count) return Error(count.error());
  if (*count > limits_.max_container_elements || depth_ >= limits_.max_depth) {
    pos_ = start;
    return Error(detail::ErrorCode(detail::CodecError::kTooMany));
  }
  ++depth_;
  const std::size_t n = static_cast<std::size_t>(*count);
  std::unordered_map<K, V> out;
  out.reserve(std::min<std::size_t>(n, 1024));
  for (std::size_t i = 0; i < n; ++i) {
    auto key = detail::ReadValue<detail::Endian::kLe, K>(*this);
    if (!key) {
      --depth_;
      pos_ = start;
      return Error(key.error());
    }
    auto val = detail::ReadValue<detail::Endian::kLe, V>(*this);
    if (!val) {
      --depth_;
      pos_ = start;
      return Error(val.error());
    }
    out.insert_or_assign(std::move(*key), std::move(*val));
  }
  --depth_;
  return out;
}

}  // namespace uvpp::util::codec

#endif  // UVPP_CORE_DETAIL_CODEC_CONTAINER_H_