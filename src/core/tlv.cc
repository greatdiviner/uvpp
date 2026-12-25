// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/tlv.h>

#include <uvpp/core/codec.h>

#include <utility>

#include <uv.h>

namespace uvpp {
namespace tlv {
namespace {

/// One varint, canonical only.
///
/// `codec::DecodeVarint` accepts an overlong encoding (`0x80 0x00` == 0) because for a
/// length prefix that is harmless. Here it is not: two encodings of one tag defeat
/// duplicate detection and make "re-encode byte for byte" untestable, so the canonical
/// form is enforced by inspecting the last byte - in LEB128 a multi-byte encoding is
/// minimal exactly when its last byte is non-zero.
Result<std::uint64_t> DecodeCanonical(std::string_view in, std::size_t* consumed) {
  std::size_t used = 0;
  auto value = codec::DecodeVarint(in, &used);
  if (!value) {
    // Truncated or longer than 10 bytes: both mean "this is not a varint".
    return Error(UV_EPROTO);
  }
  if (used > 1 && in[used - 1] == 0) {
    return Error(UV_EPROTO);
  }
  if (consumed != nullptr) {
    *consumed = used;
  }
  return value;
}

}  // namespace

// ---------------------------------------------------------------- Reader

Reader::Reader(std::string_view body, Limits limits) : body_(body), limits_(limits) {}

Result<bool> Reader::Next(Field* field) {
  if (pos_ >= body_.size()) {
    return false;
  }
  if (field == nullptr) {
    return Error(UV_EINVAL);
  }
  if (fields_ >= limits_.max_fields) {
    return Error(UV_E2BIG);
  }

  const std::size_t start = pos_;
  std::size_t used = 0;

  auto tag = DecodeCanonical(body_.substr(pos_), &used);
  if (!tag) {
    return Error(tag.error());
  }
  if (*tag == 0 || *tag > 0xFFFFFFFFull) {
    return Error(UV_EPROTO);
  }
  pos_ += used;

  auto length = DecodeCanonical(body_.substr(pos_), &used);
  if (!length) {
    return Error(length.error());
  }
  pos_ += used;

  if (*length > limits_.max_field_bytes) {
    return Error(UV_EMSGSIZE);
  }
  if (*length > body_.size() - pos_) {
    return Error(UV_EPROTO);
  }

  Field decoded;
  decoded.tag = static_cast<std::uint32_t>(*tag);
  decoded.value = body_.substr(pos_, static_cast<std::size_t>(*length));
  pos_ += static_cast<std::size_t>(*length);
  decoded.raw = body_.substr(start, pos_ - start);

  ++fields_;
  *field = decoded;
  return true;
}

// ---------------------------------------------------------------- Writer

Writer::Writer(std::string* out, Limits limits) : out_(out), limits_(limits) {
  if (out_ == nullptr) {
    Fail(UV_EINVAL);
  }
}

void Writer::Fail(int code) noexcept {
  if (error_ == 0) {
    error_ = code;
  }
}

void Writer::WriteBytes(std::uint32_t tag, std::string_view value) {
  if (error_ != 0) {
    return;
  }
  if (tag == 0) {
    Fail(UV_EPROTO);
    return;
  }
  if (value.size() > limits_.max_field_bytes) {
    Fail(UV_EMSGSIZE);
    return;
  }

  const std::size_t need =
      codec::VarintSize(tag) + codec::VarintSize(value.size()) + value.size();
  if (size_ + need > limits_.max_bytes) {
    Fail(UV_EMSGSIZE);
    return;
  }

  // Checked above, so the appends below cannot fail half way: the output string always
  // ends on a field boundary.
  codec::AppendVarint(*out_, tag);
  codec::AppendVarint(*out_, value.size());
  out_->append(value.data(), value.size());
  size_ += need;
}

void Writer::WriteUint(std::uint32_t tag, std::uint64_t value) {
  if (error_ != 0) {
    return;
  }
  std::string encoded;
  codec::AppendVarint(encoded, value);
  WriteBytes(tag, encoded);
}

void Writer::WriteRaw(std::string_view raw) {
  if (error_ != 0) {
    return;
  }

  // Validate as exactly one field: a passthrough path must not become a way to inject
  // malformed bytes into an outgoing message.
  Reader reader(raw, limits_);
  Field first;
  auto more = reader.Next(&first);
  if (!more || !*more) {
    Fail(more ? UV_EPROTO : more.error());
    return;
  }
  more = reader.Next(&first);
  if (!more) {
    Fail(more.error());
    return;
  }
  if (*more) {
    Fail(UV_EPROTO);
    return;
  }

  if (size_ + raw.size() > limits_.max_bytes) {
    Fail(UV_EMSGSIZE);
    return;
  }
  out_->append(raw.data(), raw.size());
  size_ += raw.size();
}

// ---------------------------------------------------------------- Map

Result<Map> Map::Parse(std::string_view body, Limits limits, bool allow_repeated) {
  Map map;
  Reader reader(body, limits);
  Field field;
  while (true) {
    auto more = reader.Next(&field);
    if (!more) {
      return Error(more.error());
    }
    if (!*more) {
      break;
    }
    map.fields_.push_back(field);
  }

  if (!allow_repeated) {
    // Quadratic in the field count, which is why `Limits::max_fields` is bounded: at the
    // default 1024 the worst case is ~500k integer comparisons on one already-parsed body.
    for (std::size_t i = 0; i < map.fields_.size(); ++i) {
      for (std::size_t j = i + 1; j < map.fields_.size(); ++j) {
        if (map.fields_[i].tag == map.fields_[j].tag) {
          return Error(UV_EPROTO);
        }
      }
    }
  }

  return map;
}

const Field* Map::Find(std::uint32_t tag) const noexcept {
  for (const Field& field : fields_) {
    if (field.tag == tag) {
      return &field;
    }
  }
  return nullptr;
}

Result<std::string_view> Map::GetBytes(std::uint32_t tag) const {
  const Field* field = Find(tag);
  if (field == nullptr) {
    return Error(UV_ENOENT);
  }
  return field->value;
}

Result<std::uint64_t> Map::GetUint(std::uint32_t tag) const {
  const Field* field = Find(tag);
  if (field == nullptr) {
    return Error(UV_ENOENT);
  }
  std::size_t used = 0;
  auto value = DecodeCanonical(field->value, &used);
  if (!value) {
    return Error(value.error());
  }
  if (used != field->value.size()) {
    // Trailing bytes after the number: the sender meant something else (a fixed-width
    // integer, a nested message). Guessing here would silently truncate it.
    return Error(UV_EPROTO);
  }
  return value;
}

std::uint64_t Map::GetUint(std::uint32_t tag, std::uint64_t fallback) const {
  auto value = GetUint(tag);
  return value ? *value : fallback;
}

// ---------------------------------------------------------------- passthrough

void CopyUnknown(const Map& from, const std::vector<std::uint32_t>& known, Writer* to) {
  if (to == nullptr) {
    return;
  }
  for (const Field& field : from.fields()) {
    bool is_known = false;
    for (std::uint32_t tag : known) {
      if (tag == field.tag) {
        is_known = true;
        break;
      }
    }
    if (!is_known) {
      to->WriteRaw(field.raw);
    }
  }
}

}  // namespace tlv
}  // namespace uvpp
