// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "uvpp/core/codec.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uvpp {

namespace codec {

void AppendVarint(std::string& out, std::uint64_t value) {
  while (value >= 0x80) {
    out.push_back(static_cast<char>((value & 0x7f) | 0x80));
    value >>= 7;
  }
  out.push_back(static_cast<char>(value));
}

std::size_t VarintSize(std::uint64_t value) noexcept {
  std::size_t size = 1;
  while (value >= 0x80) {
    value >>= 7;
    ++size;
  }
  return size;
}

Result<std::uint64_t> DecodeVarint(std::string_view in, std::size_t* consumed) {
  std::uint64_t value = 0;
  unsigned shift = 0;
  for (std::size_t i = 0; i < in.size(); ++i) {
    const auto byte = static_cast<unsigned char>(in[i]);
    value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0) {
      if (consumed != nullptr) *consumed = i + 1;
      return value;
    }
    shift += 7;
    if (shift >= 64) break;  // 10th byte with the continuation bit still set
  }
  return Error(UV_EINVAL);
}

}  // namespace codec

namespace {

std::size_t PrefixWidth(FramePrefix prefix) noexcept {
  switch (prefix) {
    case FramePrefix::kU8:
      return 1;
    case FramePrefix::kU16:
      return 2;
    case FramePrefix::kU32:
      return 4;
    case FramePrefix::kVarint:
    case FramePrefix::kNone:
      break;
  }
  return 0;
}

bool PrefixFits(FramePrefix prefix, std::size_t length) noexcept {
  switch (prefix) {
    case FramePrefix::kU8:
      return length <= 0xff;
    case FramePrefix::kU16:
      return length <= 0xffff;
    case FramePrefix::kU32:
      return length <= 0xffffffffu;
    case FramePrefix::kVarint:
    case FramePrefix::kNone:
      return true;
  }
  return false;
}

/// Appends the length prefix for |length|.
void AppendPrefix(std::string& out, const LengthPrefixedOptions& options, std::size_t length) {
  switch (options.prefix) {
    case FramePrefix::kNone:
      return;
    case FramePrefix::kVarint:
      codec::AppendVarint(out, length);
      return;
    case FramePrefix::kU8:
    case FramePrefix::kU16:
    case FramePrefix::kU32: {
      const std::size_t width = PrefixWidth(options.prefix);
      const std::size_t start = out.size();
      out.resize(start + width);
      for (std::size_t i = 0; i < width; ++i) {
        const std::size_t shift = 8 * (options.big_endian ? width - 1 - i : i);
        out[start + i] = static_cast<char>((static_cast<std::uint64_t>(length) >> shift) & 0xff);
      }
      return;
    }
  }
}

}  // namespace

// --- Codec ---------------------------------------------------------------------

Codec::~Codec() = default;

Task<Result<std::size_t>> Codec::WriteMessage(std::string_view message, CancelToken token) {
  const std::string_view parts[1] = {message};
  co_return co_await WriteMessageV(std::span<const std::string_view>(parts, 1), std::move(token));
}

// --- LengthPrefixedCodec -------------------------------------------------------

std::shared_ptr<LengthPrefixedCodec> LengthPrefixedCodec::Create(std::shared_ptr<Stream> stream,
                                                                 LengthPrefixedOptions options,
                                                                 int* error) {
  if (stream == nullptr || options.max_message == 0) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  if (error != nullptr) *error = 0;
  return std::shared_ptr<LengthPrefixedCodec>(
      new LengthPrefixedCodec(std::move(stream), std::move(options)));
}

std::shared_ptr<LengthPrefixedCodec> LengthPrefixedCodec::Create(std::shared_ptr<Stream> stream,
                                                                 int* error) {
  return Create(std::move(stream), LengthPrefixedOptions{}, error);
}

Task<Result<std::string>> LengthPrefixedCodec::ReadMessage(CancelToken token) {
  if (options_.prefix == FramePrefix::kNone) {
    // No prefix: the peer's FIN is the boundary (an HTTP/1.0 body, a file transfer).
    std::string message;
    for (;;) {
      auto chunk = co_await stream_->Read(token);
      if (!chunk) {
        if (chunk.error() == UV_EOF) co_return message;
        co_return Error(chunk.error());
      }
      if (message.size() + chunk->size() > options_.max_message) co_return Error(UV_EMSGSIZE);
      message.append(*chunk);
    }
  }

  std::uint64_t length = 0;
  if (options_.prefix == FramePrefix::kVarint) {
    // A varint cannot be read with ReadExactly(width): the width is the answer.
    std::string head;
    head.reserve(10);
    bool complete = false;
    for (unsigned i = 0; i < 10; ++i) {
      auto byte = co_await stream_->ReadExactly(1, token);
      if (!byte) co_return Error(byte.error());
      head.append(*byte);
      if ((static_cast<unsigned char>((*byte)[0]) & 0x80) == 0) {
        complete = true;
        break;
      }
    }
    if (!complete) co_return Error(UV_EMSGSIZE);
    std::size_t consumed = 0;
    auto decoded = codec::DecodeVarint(head, &consumed);
    if (!decoded) co_return Error(decoded.error());
    length = *decoded;
  } else {
    const std::size_t width = PrefixWidth(options_.prefix);
    auto head = co_await stream_->ReadExactly(width, token);
    if (!head) co_return Error(head.error());
    for (std::size_t i = 0; i < width; ++i) {
      const std::size_t at = options_.big_endian ? i : width - 1 - i;
      length = (length << 8) | static_cast<unsigned char>((*head)[at]);
    }
  }

  if (length > options_.max_message) co_return Error(UV_EMSGSIZE);
  auto payload = co_await stream_->ReadExactly(static_cast<std::size_t>(length), token);
  if (!payload) co_return Error(payload.error());
  co_return std::move(*payload);
}

Task<Result<std::size_t>> LengthPrefixedCodec::WriteMessageV(
    std::span<const std::string_view> parts, CancelToken token) {
  std::size_t total = 0;
  for (const std::string_view part : parts) total += part.size();
  if (total > options_.max_message) co_return Error(UV_EMSGSIZE);
  if (!PrefixFits(options_.prefix, total)) co_return Error(UV_EMSGSIZE);

  std::string head;
  head.reserve(10);
  AppendPrefix(head, options_, total);

  if (head.empty()) {
    co_return co_await stream_->WriteV(parts, std::move(token));
  }
  // One write, not two: `WriteV` coalesces into a single pooled buffer, so putting
  // the header in front costs one copy of the header, never a second syscall.
  std::vector<std::string_view> all;
  all.reserve(parts.size() + 1);
  all.push_back(head);
  for (const std::string_view part : parts) all.push_back(part);
  auto written = co_await stream_->WriteV(all, std::move(token));
  if (!written) co_return Error(written.error());
  co_return total;
}

// --- LineCodec -----------------------------------------------------------------

std::shared_ptr<LineCodec> LineCodec::Create(std::shared_ptr<Stream> stream, LineCodecOptions options,
                                             int* error) {
  if (stream == nullptr || options.delimiter.empty() || options.max_message == 0) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  if (error != nullptr) *error = 0;
  return std::shared_ptr<LineCodec>(new LineCodec(std::move(stream), std::move(options)));
}

std::shared_ptr<LineCodec> LineCodec::Create(std::shared_ptr<Stream> stream, int* error) {
  return Create(std::move(stream), LineCodecOptions{}, error);
}

Task<Result<std::string>> LineCodec::ReadMessage(CancelToken token) {
  auto line = co_await stream_->ReadUntil(options_.delimiter, options_.max_message, token);
  if (!line) co_return Error(line.error());
  if (!options_.keep_delimiter && line->size() >= options_.delimiter.size() &&
      line->compare(line->size() - options_.delimiter.size(), options_.delimiter.size(),
                    options_.delimiter) == 0) {
    line->resize(line->size() - options_.delimiter.size());
  }
  co_return std::move(*line);
}

Task<Result<std::size_t>> LineCodec::WriteMessageV(std::span<const std::string_view> parts,
                                                   CancelToken token) {
  std::size_t total = 0;
  for (const std::string_view part : parts) total += part.size();
  if (total + options_.delimiter.size() > options_.max_message) co_return Error(UV_EMSGSIZE);

  std::vector<std::string_view> all(parts.begin(), parts.end());
  all.push_back(options_.delimiter);
  auto written = co_await stream_->WriteV(all, std::move(token));
  if (!written) co_return Error(written.error());
  co_return total;
}

}  // namespace uvpp
