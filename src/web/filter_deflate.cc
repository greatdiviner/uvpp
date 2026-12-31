// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "detail/filter_internal.h"

#include <uvpp/core/result.h>

#include <uv.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace uvpp {
namespace filter {
namespace internal {

#if UVPP_HAS_FILTER_ZLIB

#include <zlib.h>

// ---------------------------------------------------------------------------
// Per-message DEFLATE / zlib / gzip
// ---------------------------------------------------------------------------
//
// Per message, not per stream, and that is the design decision rather than an
// implementation shortcut:
//
//  * No flush policy to get wrong. A stream compressor has to balance "buffer
//    enough to compress well" against "the peer is waiting for the first byte";
//    a message compressor has the whole message in hand, so it can finish the
//    block immediately.
//  * No head-of-line latency: message N is not held hostage by message N+1.
//  * A natural, enforceable bound: `max_expansion` is checked while inflating,
//    so a 1 KiB bomb cannot become a 1 GiB allocation.

namespace {

constexpr std::size_t kChunk = 16 * 1024;

class DeflateFilter final : public MessageFilter {
 public:
  DeflateFilter(std::shared_ptr<Codec> inner, int window_bits, int level,
                std::size_t max_expansion)
      : MessageFilter(std::move(inner), Stage::kCompress),
        window_bits_(window_bits),
        level_(level),
        max_expansion_(max_expansion) {}

  /// A compressed message expands up to |max_expansion_|, so that is the real
  /// ceiling on what a peer can make this filter allocate.
  std::size_t max_message_size() const noexcept override { return max_expansion_; }

 protected:
  Result<std::string> Encode(std::string_view plain) override {
    if (plain.size() > static_cast<std::size_t>(0xffffffffu)) return Error(UV_EMSGSIZE);

    z_stream stream{};
    if (deflateInit2(&stream, level_, Z_DEFLATED, window_bits_, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
      return Error(UV_ENOMEM);
    }

    std::string out;
    out.resize(deflateBound(&stream, static_cast<uLong>(plain.size())) + 16);
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(plain.data()));
    stream.avail_in = static_cast<uInt>(plain.size());
    stream.next_out = reinterpret_cast<Bytef*>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());

    const int rc = deflate(&stream, Z_FINISH);
    const uLong produced = stream.total_out;
    deflateEnd(&stream);
    if (rc != Z_STREAM_END) return Error(UV_EIO);
    out.resize(produced);
    return out;
  }

  Result<std::string> Decode(std::string_view wire) override {
    if (wire.size() > static_cast<std::size_t>(0xffffffffu)) return Error(UV_EMSGSIZE);

    z_stream stream{};
    if (inflateInit2(&stream, window_bits_) != Z_OK) return Error(UV_ENOMEM);

    std::string out;
    std::string block(kChunk, '\0');
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(wire.data()));
    stream.avail_in = static_cast<uInt>(wire.size());

    for (;;) {
      stream.next_out = reinterpret_cast<Bytef*>(block.data());
      stream.avail_out = static_cast<uInt>(block.size());
      const uInt before = stream.avail_in;
      const int rc = inflate(&stream, Z_NO_FLUSH);
      const std::size_t produced = block.size() - stream.avail_out;

      if (produced > 0) {
        if (out.size() + produced > max_expansion_) {
          inflateEnd(&stream);
          return Error(UV_EMSGSIZE);  // decompression bomb: stop before allocating
        }
        out.append(block.data(), produced);
      }

      if (rc == Z_STREAM_END) break;
      if (rc == Z_OK || rc == Z_BUF_ERROR) {
        // Truncated: the peer stopped mid-block. That is a protocol error, and the
        // connection cannot be resynchronised, so it must not look like a short
        // message.
        if (stream.avail_in == 0) {
          inflateEnd(&stream);
          return Error(UV_EPROTO);
        }
        // No progress with input available: a corrupt stream that zlib did not
        // classify. Bail out instead of spinning the loop.
        if (produced == 0 && stream.avail_in == before) {
          inflateEnd(&stream);
          return Error(UV_EPROTO);
        }
        continue;
      }
      inflateEnd(&stream);
      return Error(UV_EPROTO);  // Z_DATA_ERROR, Z_NEED_DICT, Z_MEM_ERROR, ...
    }

    inflateEnd(&stream);
    return out;
  }

 private:
  int window_bits_;
  int level_;
  std::size_t max_expansion_;
};

}  // namespace

std::shared_ptr<Codec> CreateDeflate(std::shared_ptr<Codec> inner, int window_bits, int level,
                                     std::size_t max_expansion, int* error) {
  if (error != nullptr) *error = 0;
  if (level < 1 || level > 9 || max_expansion == 0) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  return std::make_shared<DeflateFilter>(std::move(inner), window_bits, level, max_expansion);
}

#else  // !UVPP_HAS_FILTER_ZLIB

std::shared_ptr<Codec> CreateDeflate(std::shared_ptr<Codec>, int, int, std::size_t, int* error) {
  if (error != nullptr) *error = UV_ENOTSUP;
  return nullptr;
}

#endif  // UVPP_HAS_FILTER_ZLIB

}  // namespace internal
}  // namespace filter
}  // namespace uvpp
