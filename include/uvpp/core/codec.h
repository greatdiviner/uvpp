// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

namespace codec {

/// LEB128 (`protobuf` varint): 7 bits per byte, high bit = "another byte follows".
///
/// It is the right length prefix for a binary protocol you also control: a 20 byte
/// message costs 1 byte of framing instead of 4, and the decoder never reads past
/// the end of the buffer to find out where the number stops.
void AppendVarint(std::string& out, std::uint64_t value);
std::size_t VarintSize(std::uint64_t value) noexcept;

/// Decodes one varint from the front of |in|. |consumed| (optional) receives the
/// number of bytes used. `UV_EINVAL` when truncated or longer than 10 bytes.
Result<std::uint64_t> DecodeVarint(std::string_view in, std::size_t* consumed = nullptr);

}  // namespace codec

/// How a message's length is written before the message itself.
enum class FramePrefix {
  kU8,      ///< 1 byte: chat/control protocols with small frames
  kU16,     ///< 2 bytes
  kU32,     ///< 4 bytes: the "network order length" of most binary protocols
  kVarint,  ///< LEB128: cheapest, and self-delimiting
  kNone,    ///< no prefix: a message ends when the peer closes its side
};

struct UVPP_API LengthPrefixedOptions {
  FramePrefix prefix = FramePrefix::kU32;
  bool big_endian = true;
  /// Refuse to allocate more than this for one message (`UV_EMSGSIZE`). A length
  /// above it means the stream is desynchronised - a header that is not a header -
  /// so the connection cannot be recovered and the caller must close it.
  std::size_t max_message = 16 * 1024 * 1024;
};

struct UVPP_API LineCodecOptions {
  std::string delimiter = "\n";
  std::size_t max_message = 64 * 1024;
  /// Keep the delimiter in the returned message (`false` = the line without it).
  bool keep_delimiter = false;
};

/// A message boundary layer on top of a byte stream.
///
/// The stream stays a stream: a codec adds "where does a message end", and nothing
/// else. That is the seam HTTP/1.1, WebSocket and a user's own protocol all sit on,
/// and the reason they never re-implement the read loop themselves.
///
///     auto codec = uvpp::LengthPrefixedCodec::Create(stream);
///     for (;;) {
///       auto message = co_await codec->ReadMessage();
///       if (IsError(message, UV_EOF)) break;      // clean close at a boundary
///       UVPP_TRY_VOID(co_await codec->WriteMessage(*message));
///     }
///
/// Cancellation, half close and `UV_EOF`-at-a-boundary are the stream's semantics,
/// inherited unchanged.
class UVPP_API Codec {
 public:
  virtual ~Codec();

  Codec(const Codec&) = delete;
  Codec& operator=(const Codec&) = delete;

  virtual Stream& stream() noexcept = 0;
  virtual std::size_t max_message_size() const noexcept = 0;

  /// The next message. `UV_EOF` when the peer closed cleanly at a message
  /// boundary; `UV_EMSGSIZE` when the framing says "this is not a message at all".
  virtual Task<Result<std::string>> ReadMessage(CancelToken token = {}) = 0;

  /// Writes one message. Returns the payload size (framing overhead excluded).
  virtual Task<Result<std::size_t>> WriteMessageV(std::span<const std::string_view> parts,
                                                  CancelToken token = {}) = 0;

  /// Single segment convenience.
  Task<Result<std::size_t>> WriteMessage(std::string_view message, CancelToken token = {});

 protected:
  Codec() = default;
};

/// Length-prefixed frames: `<prefix><payload>`. The binary protocols' default.
class UVPP_API LengthPrefixedCodec final : public Codec {
 public:
  static std::shared_ptr<LengthPrefixedCodec> Create(std::shared_ptr<Stream> stream,
                                                     LengthPrefixedOptions options,
                                                     int* error = nullptr);
  static std::shared_ptr<LengthPrefixedCodec> Create(std::shared_ptr<Stream> stream,
                                                     int* error = nullptr);

  Stream& stream() noexcept override { return *stream_; }
  std::size_t max_message_size() const noexcept override { return options_.max_message; }
  const LengthPrefixedOptions& options() const noexcept { return options_; }

  Task<Result<std::string>> ReadMessage(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteMessageV(std::span<const std::string_view> parts,
                                          CancelToken token = {}) override;

 private:
  LengthPrefixedCodec(std::shared_ptr<Stream> stream, LengthPrefixedOptions options)
      : stream_(std::move(stream)), options_(std::move(options)) {}

  std::shared_ptr<Stream> stream_;
  LengthPrefixedOptions options_;
};

/// Delimiter-framed text: `...\n`. The line protocols' default (SMTP, IRC, Redis,
/// HTTP/1.1 head).
class UVPP_API LineCodec final : public Codec {
 public:
  static std::shared_ptr<LineCodec> Create(std::shared_ptr<Stream> stream, LineCodecOptions options,
                                           int* error = nullptr);
  static std::shared_ptr<LineCodec> Create(std::shared_ptr<Stream> stream, int* error = nullptr);

  Stream& stream() noexcept override { return *stream_; }
  std::size_t max_message_size() const noexcept override { return options_.max_message; }
  const LineCodecOptions& options() const noexcept { return options_; }

  Task<Result<std::string>> ReadMessage(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteMessageV(std::span<const std::string_view> parts,
                                          CancelToken token = {}) override;

 private:
  LineCodec(std::shared_ptr<Stream> stream, LineCodecOptions options)
      : stream_(std::move(stream)), options_(std::move(options)) {}

  std::shared_ptr<Stream> stream_;
  LineCodecOptions options_;
};

}  // namespace uvpp
