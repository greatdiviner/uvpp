// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/codec.h>
#include <uvpp/export.h>
#include <uvpp/result.h>
#include <uvpp/stream.h>
#include <uvpp/task.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {

namespace filter {

// ---------------------------------------------------------------------------
// The two layers
// ---------------------------------------------------------------------------
//
// Everything a protocol does to a message is one of two things, and the difference
// is not cosmetic - it decides where the piece can legally sit:
//
//   * **Byte level** (`StreamFilter`, a `Stream` decorator): it transforms bytes
//     without knowing where messages begin. Record framing, obfuscation, a byte
//     counter, a stream cipher. It must not reorder or hold back bytes for long,
//     because the layer above it is trying to find message boundaries in its
//     output.
//   * **Message level** (`MessageFilter`, a `Codec` decorator): it transforms
//     whole messages. Compression, AEAD, a MAC, base64 for a text transport, or a
//     serialiser adapter (protobuf/JSON/TLV). It is the only place where
//     per-message nonces and per-message expansion limits make sense, because it
//     is the only place that knows what "a message" is.
//
// AEAD belongs to the message level and *cannot* be a byte filter: a nonce must
// never be reused, so the encryption has to be bound to a unit that both sides
// count - a message. A stream cipher over a byte filter looks similar and is a
// completely different (and much weaker) thing.
//
// Decorator nesting reads outside-in on the way *out*, which is the opposite of the
// wire order - the decorator closest to the framing encodes last:
//
//     filter::Build(frame, stack)  ==  Compressor( Cipher( frame ) )
//                                        |          |
//                                        |          +-- encrypts last, so the bytes
//                                        |              that leave are ciphertext
//                                        +-- compresses first, into that cipher
//
// `Compress-then-encrypt` is not a preference: compressing ciphertext achieves
// nothing, and encrypting a compressed stream that mixes secrets with
// attacker-controlled input is the CRIME/BREACH attack surface.

/// A `Stream` that transforms the bytes passing through it.
///
/// Subclasses implement `Encode` (plaintext -> wire) and `Decode` (wire ->
/// plaintext). Everything else - watermark, `Drain`, `WaitClosed`, `ReadExactly`,
/// `ReadUntil`, cancellation - is inherited by forwarding to the inner stream, so
/// the layer above cannot tell a filtered stream from a raw one.
class UVPP_API StreamFilter : public Stream {
 public:
  StreamFilter(const StreamFilter&) = delete;
  StreamFilter& operator=(const StreamFilter&) = delete;

  /// The wrapped stream (never null).
  std::shared_ptr<Stream> inner() const noexcept { return inner_; }

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;
  Endpoint local_endpoint() const override;
  Endpoint peer_endpoint() const override;

  /// Decoded bytes, one chunk at a time. A filter may need several wire chunks
  /// before it can produce output (and may produce several chunks from one), so
  /// this loops internally - the caller still sees "one chunk or an error".
  Task<Result<std::string>> Read(CancelToken token = {}) override;

  /// Encodes and writes the segments as one unit. Returns the number of
  /// **plaintext** bytes accepted (the wire size may differ).
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;

  /// Copying through the filter is unavoidable - a transform cannot be zero-copy -
  /// so this is `WriteV()` with one segment. Kept so callers do not have to care.
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;

  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override;
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

 protected:
  explicit StreamFilter(std::shared_ptr<Stream> inner);

  /// Plaintext -> wire. Returning an empty string means "nothing to send yet".
  virtual Result<std::string> Encode(std::string_view plain) = 0;
  /// Wire -> plaintext. Returning an empty string means "need more input".
  virtual Result<std::string> Decode(std::string_view wire) = 0;
  /// Encoder tail on half close (a trailer, a MAC, nothing).
  virtual Result<std::string> Finish() { return std::string(); }

 private:
  std::shared_ptr<Stream> inner_;
  /// Decoded bytes the caller has not taken yet. Deliberately *not* `pending_`:
  /// that one belongs to `ReadExactly`/`ReadUntil` and holds raw reads.
  std::string decoded_;
};

/// A `Codec` that transforms whole messages.
///
/// `ReadMessage()` decodes after the inner codec found the boundary;
/// `WriteMessageV()` encodes after joining the segments, because compression and
/// encryption are defined over the complete message. That join is the price of
/// sitting here: a filtered message costs one extra copy, and the write is no
/// longer a single scattered `writev()`.
class UVPP_API MessageFilter : public Codec {
 public:
  MessageFilter(const MessageFilter&) = delete;
  MessageFilter& operator=(const MessageFilter&) = delete;

  /// The wrapped codec (never null).
  std::shared_ptr<Codec> inner() const noexcept { return inner_; }

  Stream& stream() noexcept override { return inner_->stream(); }
  std::size_t max_message_size() const noexcept override;
  /// Largest wire message accepted from the peer, before decoding.
  virtual std::size_t max_wire_size() const noexcept;

  Task<Result<std::string>> ReadMessage(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteMessageV(std::span<const std::string_view> parts,
                                          CancelToken token = {}) override;

 protected:
  explicit MessageFilter(std::shared_ptr<Codec> inner);

  /// Plaintext message -> wire message.
  virtual Result<std::string> Encode(std::string_view plain) = 0;
  /// Wire message -> plaintext message.
  virtual Result<std::string> Decode(std::string_view wire) = 0;

 private:
  std::shared_ptr<Codec> inner_;
};

// ---------------------------------------------------------------------------
// Byte level: the one built-in filter
// ---------------------------------------------------------------------------

/// Traffic counters: bytes and calls, per direction.
struct UVPP_API Counts {
  std::uint64_t bytes_in = 0;   ///< wire -> plaintext (what the app received)
  std::uint64_t bytes_out = 0;  ///< plaintext -> wire (what the app sent)
  std::uint64_t reads = 0;
  std::uint64_t writes = 0;
};

/// Wraps |inner| so every byte crossing it is counted. |counts| is owned by the
/// caller and may be read from any thread (it is filled on the loop thread).
/// The natural use is a metrics snapshot per connection, or a "did this really
/// send what I think" check in a test.
std::shared_ptr<Stream> MakeByteCounter(std::shared_ptr<Stream> inner,
                                        std::shared_ptr<Counts> counts, int* error = nullptr);

// ---------------------------------------------------------------------------
// Message level: selectable implementations
// ---------------------------------------------------------------------------

/// Which compression implementation to use. The algorithm is a build-time and
/// per-call choice; a module that was not compiled in returns `UV_ENOTSUP`.
enum class Compressor {
  kNone,
  kDeflate,  ///< raw DEFLATE (RFC 1951): what WebSocket permessage-deflate uses
  kGzip,     ///< gzip container (RFC 1952)
  kZlib,     ///< zlib container (RFC 1950)
};

enum class Cipher {
  kNone,
  kAes256Gcm,
  kChaCha20Poly1305,
};

/// Key material for `MakeCipher` / `Stack`. Deliberately not a password: no KDF is
/// performed here, because key derivation parameters are a policy decision (and a
/// wrong default is worse than no default).
struct UVPP_API AeadOptions {
  /// 32 bytes. All-zero is rejected at creation, not silently accepted.
  std::array<std::uint8_t, 32> key{};
  /// Four bytes mixed into every nonce. Both ends must agree; a per-connection
  /// random value is the usual choice, and it is what keeps two connections that
  /// share a key from reusing a nonce.
  std::array<std::uint8_t, 4> nonce_prefix{};
  /// Authenticated but not encrypted: protocol name, version, session id.
  std::string aad;
};

/// `Compressor` on top of |inner|, per message.
///
/// `max_expansion` is a hard ceiling on the decompressed size. It is not optional
/// and not "generous by default for no reason": a 1 KiB deflate stream expands to
/// 1 GiB, so without a ceiling this filter is a denial-of-service primitive
/// (`UV_EMSGSIZE` when exceeded). |level| is the zlib level, 1..9.
std::shared_ptr<Codec> MakeCompressor(std::shared_ptr<Codec> inner, Compressor algorithm,
                                      int level = 6,
                                      std::size_t max_expansion = 64 * 1024 * 1024,
                                      int* error = nullptr);

/// AEAD on top of |inner|, one message per nonce.
///
/// Wire format: `ciphertext || tag(16)`. The nonce is *not* on the wire - it is
/// `nonce_prefix(4) || sequence(8, big endian)`, counted independently by each
/// side. On a stream that is sound (the transport delivers in order) and it saves
/// 12 bytes per message; a decryption failure poisons the filter (`UV_EPROTO`)
/// because the sequence numbers can no longer be trusted.
std::shared_ptr<Codec> MakeCipher(std::shared_ptr<Codec> inner, Cipher algorithm,
                                  AeadOptions options, int* error = nullptr);

/// Base64 on top of |inner|: for transports that only carry text (a line-based
/// control channel, a log, an SMS gateway). Not encryption, and it costs 33%.
///
/// Position matters: base64 encodes a *payload*, so a binary frame header stays
/// binary. For a wire that is text from end to end, pair it with a text framing -
/// `MakeBase64(LineCodec::Create(stream))` - not with a length-prefixed codec.
/// It is therefore a factory rather than a `Stack` field: it belongs to the
/// framing choice, not to the transform list.
std::shared_ptr<Codec> MakeBase64(std::shared_ptr<Codec> inner, int* error = nullptr);

/// The plug-in point for serialisers (protobuf, JSON, TLV, a custom binary
/// format): hand over the two functions, keep the dependency.
///
/// `encode` turns your object bytes into the wire message, `decode` the reverse.
/// Both run on the loop thread and must not block. uvpp stays free of the
/// serialiser's headers, its versioning policy and its binary size.
struct UVPP_API EncodeFilterFns {
  std::function<Result<std::string>(std::string_view)> encode;
  std::function<Result<std::string>(std::string_view)> decode;
};

std::shared_ptr<Codec> MakeEncodeFilter(std::shared_ptr<Codec> inner, EncodeFilterFns fns,
                                        int* error = nullptr);

/// A declarative description of a filter chain, for the common case where the
/// choice is a configuration value rather than code.
struct UVPP_API Stack {
  Compressor compressor = Compressor::kNone;
  int compress_level = 6;
  std::size_t max_expansion = 64 * 1024 * 1024;
  Cipher cipher = Cipher::kNone;
  AeadOptions aead;
};

/// Applies |stack| to |inner| in wire order: compress, then encrypt.
/// Returns |inner| unchanged when the stack is empty; on failure returns null and
/// sets |error| to the code that failed (`UV_ENOTSUP` for a module that is not
/// compiled in, `UV_EINVAL` for bad key material).
std::shared_ptr<Codec> Build(std::shared_ptr<Codec> inner, const Stack& stack, int* error = nullptr);

}  // namespace filter
}  // namespace uvpp
