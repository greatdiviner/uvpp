// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/filter.h>

#include <uvpp/core/buffer.h>
#include <uvpp/core/error.h>

#include <uv.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "detail/filter_internal.h"

namespace uvpp {
namespace filter {

// ---------------------------------------------------------------------------
// StreamFilter: a Stream that transforms bytes
// ---------------------------------------------------------------------------

StreamFilter::StreamFilter(std::shared_ptr<Stream> inner) : inner_(std::move(inner)) {}

Loop* StreamFilter::loop() const noexcept { return inner_->loop(); }

bool StreamFilter::IsOpen() const noexcept { return inner_->IsOpen(); }

std::string StreamFilter::LocalName() const { return inner_->LocalName(); }

std::string StreamFilter::PeerName() const { return inner_->PeerName(); }

Endpoint StreamFilter::local_endpoint() const { return inner_->local_endpoint(); }

Endpoint StreamFilter::peer_endpoint() const { return inner_->peer_endpoint(); }

Task<Result<std::string>> StreamFilter::ReadChunk(CancelToken token) {
  for (;;) {
    if (!decoded_.empty()) {
      std::string out = std::move(decoded_);
      decoded_.clear();  // the moved-from string is valid but unspecified
      co_return out;
    }
    auto chunk = co_await inner_->Read(token);
    if (!chunk) {
      // Half close: give the decoder a chance to emit its tail (a trailer, the
      // last few bytes a block codec was holding back). Only then is it EOF.
      if (IsError(chunk, UV_EOF)) {
        auto tail = Finish();
        if (!tail) co_return Error(tail.error());
        if (!tail->empty()) {
          decoded_.append(*tail);
          continue;
        }
      }
      co_return Error(chunk.error());
    }
    auto decoded = Decode(*chunk);
    if (!decoded) co_return Error(decoded.error());
    if (!decoded->empty()) decoded_.append(*decoded);
  }
}

Task<Result<std::size_t>> StreamFilter::WriteV(std::span<const std::string_view> parts,
                                               CancelToken token) {
  std::size_t plain = 0;
  for (const std::string_view part : parts) plain += part.size();

  std::string joined;
  joined.reserve(plain);
  for (const std::string_view part : parts) joined.append(part);

  auto wire = Encode(joined);
  if (!wire) co_return Error(wire.error());
  if (!wire->empty()) {
    UVPP_TRY_VOID(co_await inner_->Write(*wire, token));
  }
  // The caller asked to send |plain| bytes; how many bytes that took on the wire
  // is an implementation detail of the filter (and of the compressor).
  co_return plain;
}

Task<Result<std::size_t>> StreamFilter::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                    std::string_view slice, CancelToken token) {
  const std::string_view data = slice.empty() ? owner->View() : slice;
  const std::size_t plain = data.size();

  auto wire = Encode(data);
  if (!wire) co_return Error(wire.error());
  if (!wire->empty()) {
    UVPP_TRY_VOID(co_await inner_->Write(*wire, token));
  }
  co_return plain;
}

std::size_t StreamFilter::WriteQueueSize() const noexcept { return inner_->WriteQueueSize(); }

Task<Result<void>> StreamFilter::Drain(std::size_t low, CancelToken token) {
  co_return co_await inner_->Drain(low, std::move(token));
}

void StreamFilter::SetWritePool(std::shared_ptr<ByteBufferPool> pool) {
  inner_->SetWritePool(std::move(pool));
}

Task<Result<void>> StreamFilter::Shutdown(CancelToken token) {
  auto tail = Finish();
  if (!tail) co_return Error(tail.error());
  if (!tail->empty()) {
    UVPP_TRY_VOID(co_await inner_->Write(*tail, token));
  }
  co_return co_await inner_->Shutdown(token);
}

Task<Result<void>> StreamFilter::WaitClosed(CancelToken token) {
  co_return co_await inner_->WaitClosed(std::move(token));
}

void StreamFilter::Close() noexcept { inner_->Close(); }

// ---------------------------------------------------------------------------
// MessageFilter: a Codec that transforms messages
// ---------------------------------------------------------------------------

MessageFilter::MessageFilter(std::shared_ptr<Codec> inner, Stage stage)
    : inner_(std::move(inner)), stage_(stage) {}

std::size_t MessageFilter::max_message_size() const noexcept { return inner_->max_message_size(); }

/// 最外层的 stage：`MessageFilter` 才知道自己叠在哪一层，其它 codec（长度前缀、
/// 行分帧、一个用户自己写的 Codec）都算帧层。
Stage OuterStage(const Codec* codec) noexcept {
  if (codec == nullptr) {
    return Stage::kFraming;
  }
  const auto* message_filter = dynamic_cast<const MessageFilter*>(codec);
  if (message_filter == nullptr) {
    return Stage::kFraming;
  }
  return message_filter->stage();
}

bool IsOrderValid(Stage outer, Stage inner) noexcept {
  if (outer == Stage::kOpaque || inner == Stage::kOpaque) {
    return true;
  }
  // 帧层之间可以任意叠：分隔符、长度前缀、base64 描述的都是"一条消息在字节流里
  // 怎么摆放"，没有谁比谁更安全的问题（`MakeBase64(LineCodec)` 就是这么用的）。
  if (outer == Stage::kFraming && inner == Stage::kFraming) {
    return true;
  }
  return static_cast<int>(outer) > static_cast<int>(inner);
}

Result<void> CheckStageOrder(const Codec* inner, Stage mine) {
  if (!IsOrderValid(mine, OuterStage(inner))) {
    return Error(UV_EINVAL);
  }
  return Result<void>{};
}

std::size_t MessageFilter::max_wire_size() const noexcept { return inner_->max_message_size(); }

Task<Result<std::string>> MessageFilter::ReadMessage(CancelToken token) {
  auto wire = co_await inner_->ReadMessage(token);
  if (!wire) co_return Error(wire.error());
  // Bound the input before touching it: a decoder that grows its output must not
  // be fed an unbounded message, and a damaged stream must not turn into an
  // allocation the peer chooses the size of.
  if (wire->size() > max_wire_size()) co_return Error(UV_EMSGSIZE);

  auto plain = Decode(*wire);
  if (!plain) co_return Error(plain.error());
  if (plain->size() > max_message_size()) co_return Error(UV_EMSGSIZE);
  co_return plain;
}

Task<Result<std::size_t>> MessageFilter::WriteMessageV(std::span<const std::string_view> parts,
                                                       CancelToken token) {
  std::size_t plain = 0;
  for (const std::string_view part : parts) plain += part.size();
  if (plain > max_message_size()) co_return Error(UV_EMSGSIZE);

  // Joining is unavoidable: compression and AEAD are defined over the whole
  // message, so the segments stop being independent here.
  std::string joined;
  joined.reserve(plain);
  for (const std::string_view part : parts) joined.append(part);

  auto wire = Encode(joined);
  if (!wire) co_return Error(wire.error());
  UVPP_TRY_VOID(co_await inner_->WriteMessage(*wire, token));
  co_return plain;
}

// ---------------------------------------------------------------------------
// Byte level: counters
// ---------------------------------------------------------------------------

namespace {

class ByteCounter final : public StreamFilter {
 public:
  ByteCounter(std::shared_ptr<Stream> inner, std::shared_ptr<Counts> counts)
      : StreamFilter(std::move(inner)), counts_(std::move(counts)) {}

 protected:
  Result<std::string> Encode(std::string_view plain) override {
    counts_->bytes_out += plain.size();
    counts_->writes += 1;
    return std::string(plain);
  }

  Result<std::string> Decode(std::string_view wire) override {
    counts_->bytes_in += wire.size();
    counts_->reads += 1;
    return std::string(wire);
  }

 private:
  std::shared_ptr<Counts> counts_;
};

// ---------------------------------------------------------------------------
// Base64 (message level)
// ---------------------------------------------------------------------------

constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

Result<std::string> Base64Encode(std::string_view in) {
  std::string out;
  out.reserve(((in.size() + 2) / 3) * 4);
  std::size_t i = 0;
  while (i + 3 <= in.size()) {
    const std::uint32_t v = (static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[i])) << 16) |
                            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[i + 1])) << 8) |
                            static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[i + 2]));
    out.push_back(kBase64Alphabet[(v >> 18) & 0x3f]);
    out.push_back(kBase64Alphabet[(v >> 12) & 0x3f]);
    out.push_back(kBase64Alphabet[(v >> 6) & 0x3f]);
    out.push_back(kBase64Alphabet[v & 0x3f]);
    i += 3;
  }
  const std::size_t rest = in.size() - i;
  if (rest == 1) {
    const std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[i])) << 16;
    out.push_back(kBase64Alphabet[(v >> 18) & 0x3f]);
    out.push_back(kBase64Alphabet[(v >> 12) & 0x3f]);
    out.append("==");
  } else if (rest == 2) {
    const std::uint32_t v =
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[i])) << 16) |
        (static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[i + 1])) << 8);
    out.push_back(kBase64Alphabet[(v >> 18) & 0x3f]);
    out.push_back(kBase64Alphabet[(v >> 12) & 0x3f]);
    out.push_back(kBase64Alphabet[(v >> 6) & 0x3f]);
    out.push_back('=');
  }
  return out;
}

/// -1 = not a base64 character, -2 = padding.
int Base64Value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  if (c == '=') return -2;
  return -1;
}

Result<std::string> Base64Decode(std::string_view in) {
  std::string out;
  out.reserve((in.size() / 4) * 3);
  std::uint32_t accumulator = 0;
  int bits = 0;
  bool saw_padding = false;
  for (const char c : in) {
    // Text transports pad lines with CR/LF; whitespace is not data.
    if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
    const int value = Base64Value(c);
    if (value == -2) {
      saw_padding = true;
      continue;
    }
    if (value < 0) return Error(UV_EINVAL);
    if (saw_padding) return Error(UV_EINVAL);  // data after padding
    accumulator = (accumulator << 6) | static_cast<std::uint32_t>(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((accumulator >> bits) & 0xff));
    }
  }
  // Whatever is left is padding: 0 bits for a whole byte, 2 or 4 for a short tail.
  // Anything else means the input was not base64 at all.
  if (bits != 0 && bits != 2 && bits != 4) return Error(UV_EINVAL);
  return out;
}

class Base64Filter final : public MessageFilter {
 public:
  /// `kOpaque`, not `kFraming`: base64 is a byte-level *transcription*, not a
  /// semantic layer. It changes neither the information nor the threat model,
  /// and text channels legitimately want it both under and over the crypto
  /// stack (`base64(encrypt(...))` for line protocols, `encrypt(base64(...))`
  /// when the plaintext already arrives as text). So it takes part in no
  /// ordering rule at all, exactly like a user-supplied filter.
  explicit Base64Filter(std::shared_ptr<Codec> inner)
      : MessageFilter(std::move(inner), Stage::kOpaque) {}

 protected:
  Result<std::string> Encode(std::string_view plain) override { return Base64Encode(plain); }
  Result<std::string> Decode(std::string_view wire) override { return Base64Decode(wire); }
};

// ---------------------------------------------------------------------------
// Serialiser plug-in
// ---------------------------------------------------------------------------

class FnFilter final : public MessageFilter {
 public:
  FnFilter(std::shared_ptr<Codec> inner, EncodeFilterFns fns)
      : MessageFilter(std::move(inner), Stage::kSerde), fns_(std::move(fns)) {}

 protected:
  Result<std::string> Encode(std::string_view plain) override { return fns_.encode(plain); }
  Result<std::string> Decode(std::string_view wire) override { return fns_.decode(wire); }

 private:
  EncodeFilterFns fns_;
};

}  // namespace

std::shared_ptr<Stream> MakeByteCounter(std::shared_ptr<Stream> inner,
                                        std::shared_ptr<Counts> counts, int* error) {
  if (error != nullptr) *error = 0;
  if (inner == nullptr || counts == nullptr) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  return std::make_shared<ByteCounter>(std::move(inner), std::move(counts));
}

std::shared_ptr<Codec> MakeCompressor(std::shared_ptr<Codec> inner, Compressor algorithm,
                                      int level, std::size_t max_expansion, int* error) {
  if (error != nullptr) *error = 0;
  if (inner == nullptr) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  if (!IsOrderValid(Stage::kCompress, OuterStage(inner.get()))) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  switch (algorithm) {
    case Compressor::kNone:
      return inner;
    case Compressor::kDeflate:  // raw DEFLATE: -15 window bits
      return internal::CreateDeflate(std::move(inner), -15, level, max_expansion, error);
    case Compressor::kZlib:  // zlib container
      return internal::CreateDeflate(std::move(inner), 15, level, max_expansion, error);
    case Compressor::kGzip:  // gzip container
      return internal::CreateDeflate(std::move(inner), 31, level, max_expansion, error);
  }
  if (error != nullptr) *error = UV_EINVAL;
  return nullptr;
}

std::shared_ptr<Codec> MakeCipher(std::shared_ptr<Codec> inner, Cipher algorithm,
                                  AeadOptions options, int* error) {
  if (error != nullptr) *error = 0;
  if (inner == nullptr) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  if (!IsOrderValid(Stage::kCipher, OuterStage(inner.get()))) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  if (algorithm == Cipher::kNone) return inner;
  return internal::CreateAead(std::move(inner), algorithm, std::move(options), error);
}

std::shared_ptr<Codec> MakeBase64(std::shared_ptr<Codec> inner, int* error) {
  if (error != nullptr) *error = 0;
  if (inner == nullptr) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  // No ordering check on purpose: see `Base64Filter`. Rejecting "base64 over
  // cipher" would have been the one rule that breaks a real, documented use.
  return std::make_shared<Base64Filter>(std::move(inner));
}

std::shared_ptr<Codec> MakeEncodeFilter(std::shared_ptr<Codec> inner, EncodeFilterFns fns,
                                        int* error) {
  if (error != nullptr) *error = 0;
  if (inner == nullptr || !fns.encode || !fns.decode) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  if (!IsOrderValid(Stage::kSerde, OuterStage(inner.get()))) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  return std::make_shared<FnFilter>(std::move(inner), std::move(fns));
}

std::shared_ptr<Codec> Build(std::shared_ptr<Codec> inner, const Stack& stack, int* error) {
  if (error != nullptr) *error = 0;
  if (inner == nullptr) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }

  // Decorator order is the opposite of wire order: `MessageFilter` encodes on the
  // way *out* and forwards inward, so the decorator closest to the framing runs
  // last. Compress-then-encrypt on the wire is therefore `Compressor(Cipher(frame))`,
  // not the other way round - and that order is not a knob:
  //
  //   * compressing ciphertext achieves nothing (it is indistinguishable from
  //     random, and the example's byte count proved it: 2018 plaintext bytes
  //     became 2080 on the wire before this was fixed);
  //   * encrypting a compressed stream that mixes secrets with attacker-controlled
  //     input is the CRIME/BREACH attack surface.
  int rc = 0;
  std::shared_ptr<Codec> codec = MakeCipher(std::move(inner), stack.cipher, stack.aead, &rc);
  if (codec == nullptr) {
    if (error != nullptr) *error = rc != 0 ? rc : UV_EINVAL;
    return nullptr;
  }

  codec = MakeCompressor(std::move(codec), stack.compressor, stack.compress_level,
                         stack.max_expansion, &rc);
  if (codec == nullptr) {
    if (error != nullptr) *error = rc != 0 ? rc : UV_EINVAL;
    return nullptr;
  }
  return codec;
}

}  // namespace filter
}  // namespace uvpp
