// uvpp integrations — minimal protobuf encoder.
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/pb.h>

#include <bit>
#include <cstring>

namespace uvpp {
namespace integrations {
namespace pb {
namespace {

constexpr std::uint32_t kMaxField = 536870911u;  // 2^29 - 1

bool ValidField(std::uint32_t field) {
  return field >= 1 && field <= kMaxField && !(field >= 19000 && field <= 19999);
}

void AppendFixed(std::string* out, std::uint64_t value, std::size_t bytes) {
  for (std::size_t i = 0; i < bytes; ++i) {
    out->push_back(static_cast<char>((value >> (8 * i)) & 0xFFu));
  }
}

void AppendKey(std::string* out, std::uint32_t field, std::uint32_t wire_type) {
  AppendVarint(out, (static_cast<std::uint64_t>(field) << 3) | wire_type);
}

void AppendLengthDelimited(std::string* out, std::uint32_t field, std::string_view payload) {
  AppendKey(out, field, 2);
  AppendVarint(out, payload.size());
  out->append(payload.data(), payload.size());
}

}  // namespace

std::size_t VarintSize(std::uint64_t value) {
  std::size_t size = 1;
  while (value >= 0x80u) {
    value >>= 7;
    ++size;
  }
  return size;
}

void AppendVarint(std::string* out, std::uint64_t value) {
  if (out == nullptr) return;
  while (value >= 0x80u) {
    out->push_back(static_cast<char>((value & 0x7Fu) | 0x80u));
    value >>= 7;
  }
  out->push_back(static_cast<char>(value));
}

void Writer::Varint(std::uint32_t field, std::uint64_t value) {
  if (!ValidField(field)) return;
  AppendKey(&out_, field, 0);
  AppendVarint(&out_, value);
}

void Writer::Int32(std::uint32_t field, std::int32_t value) {
  if (!ValidField(field)) return;
  // Negative int32 is sign-extended to 64 bits (10-byte varint), NOT zigzag.
  const std::uint64_t widened =
      value < 0 ? static_cast<std::uint64_t>(static_cast<std::int64_t>(value))
                : static_cast<std::uint64_t>(static_cast<std::uint32_t>(value));
  Varint(field, widened);
}

void Writer::Sint32(std::uint32_t field, std::int32_t value) {
  if (!ValidField(field)) return;
  const std::uint32_t bits = static_cast<std::uint32_t>(value);
  const std::uint32_t zigzag = (bits << 1) ^ static_cast<std::uint32_t>(-(bits >> 31));
  Varint(field, static_cast<std::uint64_t>(zigzag));
}

void Writer::Sint64(std::uint32_t field, std::int64_t value) {
  if (!ValidField(field)) return;
  const std::uint64_t bits = static_cast<std::uint64_t>(value);
  const std::uint64_t zigzag = (bits << 1) ^ static_cast<std::uint64_t>(-(bits >> 63));
  Varint(field, zigzag);
}

void Writer::Bool(std::uint32_t field, bool value) {
  Varint(field, value ? 1u : 0u);
}

void Writer::Double(std::uint32_t field, double value) {
  if (!ValidField(field)) return;
  AppendKey(&out_, field, 1);
  AppendFixed(&out_, std::bit_cast<std::uint64_t>(value), 8);
}

void Writer::Float(std::uint32_t field, float value) {
  if (!ValidField(field)) return;
  AppendKey(&out_, field, 5);
  AppendFixed(&out_, std::bit_cast<std::uint32_t>(value), 4);
}

void Writer::Fixed64(std::uint32_t field, std::uint64_t value) {
  if (!ValidField(field)) return;
  AppendKey(&out_, field, 1);
  AppendFixed(&out_, value, 8);
}

void Writer::String(std::uint32_t field, std::string_view value) {
  if (!ValidField(field)) return;
  AppendLengthDelimited(&out_, field, value);
}

void Writer::Bytes(std::uint32_t field, std::string_view value) {
  if (!ValidField(field)) return;
  AppendLengthDelimited(&out_, field, value);
}

void Writer::Message(std::uint32_t field, const Writer& nested) {
  if (!ValidField(field)) return;
  AppendLengthDelimited(&out_, field, nested.bytes());
}

void Writer::Message(std::uint32_t field, const std::function<void(Writer&)>& fill) {
  if (!ValidField(field) || !fill) return;
  Writer temporary;
  fill(temporary);
  AppendLengthDelimited(&out_, field, temporary.bytes());
}

void Writer::PackedVarint(std::uint32_t field, std::span<const std::uint64_t> values) {
  if (!ValidField(field) || values.empty()) return;
  std::string payload;
  for (const std::uint64_t value : values) {
    AppendVarint(&payload, value);
  }
  AppendLengthDelimited(&out_, field, payload);
}

void Writer::PackedDouble(std::uint32_t field, std::span<const double> values) {
  if (!ValidField(field) || values.empty()) return;
  std::string payload;
  payload.reserve(values.size() * 8);
  for (const double value : values) {
    AppendFixed(&payload, std::bit_cast<std::uint64_t>(value), 8);
  }
  AppendLengthDelimited(&out_, field, payload);
}

}  // namespace pb
}  // namespace integrations
}  // namespace uvpp
