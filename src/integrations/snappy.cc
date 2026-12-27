// uvpp integrations — Snappy block encoder (literal-only) + test decoder.
//
// SPDX-License-Identifier: MIT

#include <uv.h>

#include <uvpp/integrations/snappy.h>

#include <uvpp/integrations/pb.h>

#include <cstdint>
#include <limits>

namespace uvpp {
namespace integrations {
namespace snappy {
namespace {

bool ReadVarint32(std::string_view input, std::size_t* pos, std::uint32_t* value) {
  std::uint64_t result = 0;
  unsigned shift = 0;
  for (unsigned i = 0; i < 5; ++i) {
    if (*pos >= input.size()) return false;
    const auto byte = static_cast<std::uint8_t>(input[(*pos)++]);
    result |= static_cast<std::uint64_t>(byte & 0x7Fu) << shift;
    if ((byte & 0x80u) == 0) {
      if (result > std::numeric_limits<std::uint32_t>::max()) return false;
      *value = static_cast<std::uint32_t>(result);
      return true;
    }
    shift += 7;
  }
  return false;
}

bool ReadLittle(std::string_view input, std::size_t* pos, std::size_t bytes, std::uint64_t* value) {
  if (bytes > input.size() - *pos) return false;
  std::uint64_t result = 0;
  for (std::size_t i = 0; i < bytes; ++i) {
    result |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(input[*pos + i])) << (8 * i);
  }
  *pos += bytes;
  *value = result;
  return true;
}

}  // namespace

std::string Encode(std::string_view input) {
  std::string out;
  // Worst case: varint(32-bit) + one tag per 60 bytes + payload.
  out.reserve(5 + input.size() + input.size() / 60 + 1);
  pb::AppendVarint(&out, input.size());
  std::size_t offset = 0;
  while (offset < input.size()) {
    const std::size_t chunk = (input.size() - offset) > 60 ? 60 : (input.size() - offset);
    out.push_back(static_cast<char>((chunk - 1) << 2));
    out.append(input.data() + offset, chunk);
    offset += chunk;
  }
  return out;
}

Result<std::string> Decode(std::string_view compressed, std::size_t expected_size) {
  std::size_t pos = 0;
  std::uint32_t declared = 0;
  if (!ReadVarint32(compressed, &pos, &declared)) {
    return Error(UV_EINVAL);
  }
  if (declared != expected_size) {
    return Error(UV_EINVAL);
  }
  std::string out;
  out.reserve(declared);
  while (pos < compressed.size()) {
    const auto tag = static_cast<std::uint8_t>(compressed[pos++]);
    const unsigned type = tag & 0x03u;
    if (type == 0) {
      std::size_t length = 0;
      const unsigned len_code = tag >> 2;
      if (len_code < 60) {
        length = len_code + 1;
      } else {
        const std::size_t extra = len_code - 59;  // 1..4
        if (extra > 4) return Error(UV_EINVAL);
        std::uint64_t encoded = 0;
        if (!ReadLittle(compressed, &pos, extra, &encoded)) return Error(UV_EINVAL);
        if (encoded >= std::numeric_limits<std::size_t>::max()) return Error(UV_EINVAL);
        length = static_cast<std::size_t>(encoded) + 1;
      }
      if (length > compressed.size() - pos) return Error(UV_EINVAL);
      if (length > expected_size - out.size()) return Error(UV_EINVAL);
      out.append(compressed.data() + pos, length);
      pos += length;
      continue;
    }
    std::size_t length = 0;
    std::uint64_t offset = 0;
    if (type == 1) {
      length = 4 + ((tag >> 2) & 0x07u);
      if (pos >= compressed.size()) return Error(UV_EINVAL);
      offset = ((static_cast<std::uint64_t>(tag) & 0xE0u) << 3) |
               static_cast<std::uint8_t>(compressed[pos++]);
    } else if (type == 2) {
      length = (tag >> 2) + 1;
      if (!ReadLittle(compressed, &pos, 2, &offset)) return Error(UV_EINVAL);
    } else {
      length = (tag >> 2) + 1;
      if (!ReadLittle(compressed, &pos, 4, &offset)) return Error(UV_EINVAL);
    }
    if (offset == 0 || offset > out.size()) return Error(UV_EINVAL);
    if (length > expected_size - out.size()) return Error(UV_EINVAL);
    // Byte-by-byte so overlapping copies (offset < length) behave like memmove
    // repeating the last `offset` bytes, never reading uninitialised memory.
    for (std::size_t i = 0; i < length; ++i) {
      out.push_back(out[out.size() - static_cast<std::size_t>(offset)]);
    }
  }
  if (out.size() != expected_size) return Error(UV_EINVAL);
  return out;
}

}  // namespace snappy
}  // namespace integrations
}  // namespace uvpp
