// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/resource_codec.h>

#include <uv.h>

#include <cstring>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

using util::codec::reader;
using util::codec::writer;

constexpr std::size_t kTagBytes = 2;
constexpr std::size_t kLengthBytes = 4;
constexpr std::size_t kFieldHeaderBytes = kTagBytes + kLengthBytes;

}  // namespace

// ---------------------------------------------------------------------------
// TlvWriter
// ---------------------------------------------------------------------------

TlvWriter& TlvWriter::Fail(int code) noexcept {
  if (error_ == 0) error_ = code;
  return *this;
}

TlvWriter& TlvWriter::Put(std::uint16_t tag, std::span<const std::uint8_t> value) {
  if (!ok()) return *this;
  if (value.size() > limits_.max_field_bytes) return Fail(UV_EMSGSIZE);
  auto& buffer = Target();
  if (buffer.size() + kFieldHeaderBytes + value.size() > limits_.max_bytes) {
    return Fail(UV_EMSGSIZE);
  }

  const std::size_t at = buffer.size();
  buffer.resize(at + kFieldHeaderBytes + value.size());
  writer w(std::span<std::uint8_t>(buffer.data() + at, kFieldHeaderBytes + value.size()));
  w.u16_be(tag).u32_be(static_cast<std::uint32_t>(value.size()));
  if (!value.empty()) {
    std::memcpy(buffer.data() + at + kFieldHeaderBytes, value.data(), value.size());
  }
  if (!w.ok()) {
    buffer.resize(at);
    return Fail(w.error());
  }
  return *this;
}

TlvWriter& TlvWriter::u8(std::uint16_t tag, std::uint8_t v) {
  const std::uint8_t b[1] = {v};
  return Put(tag, std::span<const std::uint8_t>(b, sizeof(b)));
}

TlvWriter& TlvWriter::u16(std::uint16_t tag, std::uint16_t v) {
  std::uint8_t b[2];
  writer w(std::span<std::uint8_t>(b, sizeof(b)));
  w.u16_be(v);
  return Put(tag, std::span<const std::uint8_t>(b, sizeof(b)));
}

TlvWriter& TlvWriter::u32(std::uint16_t tag, std::uint32_t v) {
  std::uint8_t b[4];
  writer w(std::span<std::uint8_t>(b, sizeof(b)));
  w.u32_be(v);
  return Put(tag, std::span<const std::uint8_t>(b, sizeof(b)));
}

TlvWriter& TlvWriter::u64(std::uint16_t tag, std::uint64_t v) {
  std::uint8_t b[8];
  writer w(std::span<std::uint8_t>(b, sizeof(b)));
  w.u64_be(v);
  return Put(tag, std::span<const std::uint8_t>(b, sizeof(b)));
}

TlvWriter& TlvWriter::str(std::uint16_t tag, std::string_view text) {
  return Put(tag, std::span<const std::uint8_t>(
                      reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

TlvWriter& TlvWriter::bytes(std::uint16_t tag, std::span<const std::uint8_t> data) {
  return Put(tag, data);
}

TlvWriter& TlvWriter::digest(std::uint16_t tag, std::span<const std::uint8_t> sha256) {
  if (sha256.size() != 32) return Fail(UV_EINVAL);
  return Put(tag, sha256);
}

TlvWriter& TlvWriter::record(std::uint16_t tag, std::span<const std::uint8_t> child) {
  return Put(tag, child);
}

std::vector<std::uint8_t> TlvWriter::take() {
  auto& buffer = Target();
  std::vector<std::uint8_t> out;
  out.swap(buffer);
  return out;
}

// ---------------------------------------------------------------------------
// TlvReader
// ---------------------------------------------------------------------------

Result<bool> TlvReader::Next() {
  if (pos_ >= body_.size()) return false;
  if (fields_ >= limits_.max_fields) return Error(UV_E2BIG);

  const std::size_t left = body_.size() - pos_;
  if (left < kFieldHeaderBytes) return Error(UV_EPROTO);

  reader r(body_.subspan(pos_));
  auto tag = r.u16_be();
  if (!tag) return Error(tag.error());
  auto length = r.u32_be();
  if (!length) return Error(length.error());

  // 长度先验后读：`*length` 是线上声明的字节数，必须能完整落在本次 body 内。
  if (*length > limits_.max_field_bytes) return Error(UV_EMSGSIZE);
  if (*length > r.remaining()) return Error(UV_EPROTO);

  tag_ = *tag;
  value_ = body_.subspan(pos_ + kFieldHeaderBytes, *length);
  pos_ += kFieldHeaderBytes + *length;
  ++fields_;
  return true;
}

Result<std::uint8_t> TlvReader::AsU8() const {
  if (value_.size() != 1) return Error(UV_EPROTO);
  return value_[0];
}

Result<std::uint16_t> TlvReader::AsU16() const {
  if (value_.size() != 2) return Error(UV_EPROTO);
  reader r(value_);
  return r.u16_be();
}

Result<std::uint32_t> TlvReader::AsU32() const {
  if (value_.size() != 4) return Error(UV_EPROTO);
  reader r(value_);
  return r.u32_be();
}

Result<std::uint64_t> TlvReader::AsU64() const {
  if (value_.size() != 8) return Error(UV_EPROTO);
  reader r(value_);
  return r.u64_be();
}

Result<std::string_view> TlvReader::AsString() const {
  if (value_.size() > limits_.max_field_bytes) return Error(UV_EMSGSIZE);
  return std::string_view(reinterpret_cast<const char*>(value_.data()), value_.size());
}

Result<std::span<const std::uint8_t>> TlvReader::AsDigest() const {
  if (value_.size() != 32) return Error(UV_EPROTO);
  return value_;
}

Result<void> TlvReader::RequireFirst(std::uint16_t tag) {
  for (std::uint16_t seen : seen_) {
    if (seen == tag) return Error(UV_EPROTO);
  }
  if (seen_.size() >= limits_.max_fields) return Error(UV_E2BIG);
  seen_.push_back(tag);
  return Result<void>{};
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
