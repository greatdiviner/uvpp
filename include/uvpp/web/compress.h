// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

// ---------------------------------------------------------------------------
// HTTP content codings: `Content-Encoding` on a message, `permessage-deflate` on
// a WebSocket. These are *application* codings and they are negotiated per peer,
// which is what keeps them apart from the transport filter chain in filter.h:
// a framer or an AEAD never asks the other side whether it understands them.
// ---------------------------------------------------------------------------

enum class ContentCodec : std::uint8_t {
  kIdentity = 0,
  kGzip,
  kDeflate,
};

/// `"gzip"`, `"deflate"`, `"identity"` - the token used on the wire.
UVPP_API const char* ContentCodecName(ContentCodec codec) noexcept;

/// Parses a single content-coding token (`gzip`, `x-gzip`, `deflate`, `identity`).
UVPP_API bool ContentCodecFromName(std::string_view name, ContentCodec* out) noexcept;

/// True when this build can actually encode/decode |codec| (gzip and deflate need
/// zlib, which `UVPP_FILTER_ZLIB` brings in).
UVPP_API bool ContentCodecAvailable(ContentCodec codec) noexcept;

/// `"gzip, deflate"` - everything this build can handle, most preferred first.
UVPP_API std::string AdvertisedEncodings();

/// HTTP compression policy, shared by `http::ClientOptions` and
/// `http::ServerOptions`.
struct CompressionOptions {
  /// Client: advertise + transparently decode. Server: negotiate + encode.
  /// Off by default: compression is a policy decision, and a compressed body that
  /// mixes a secret with attacker-controlled input is the BREACH pattern.
  bool enabled = false;
  /// Bodies smaller than this are sent as identity - compressing them usually
  /// grows them, and it always burns CPU.
  std::size_t min_bytes = 1024;
  /// zlib level for gzip/deflate (1..9).
  int level = 6;
  /// Decoder ceiling. A compressed body is untrusted input, so the decoded size is
  /// bounded independently of the wire size; exceeding it is `UV_EMSGSIZE`.
  std::size_t max_decoded_bytes = 16u * 1024u * 1024u;
};

/// Media types that are already compressed: re-encoding them wastes CPU and bytes.
UVPP_API bool IsCompressedMediaType(std::string_view content_type) noexcept;

/// Parses an `Accept-Encoding` (or `Sec-WebSocket-Extensions`) style preference
/// list and returns the codecs this build supports, best first. `q=0` excludes a
/// codec, `identity` is always accepted implicitly, and an unknown token is
/// ignored rather than fatal.
UVPP_API std::vector<ContentCodec> NegotiateEncoding(std::string_view accept_encoding);

/// Same answer, written into a caller-provided buffer: `out` receives at most
/// `out.size()` codecs, best first, and the return value is how many were
/// written. The per-request path uses a three-element array on the stack, because
/// the result never holds more than the number of codecs this build supports
/// (gzip, deflate) and the vector version allocated twice for every response.
UVPP_API std::size_t NegotiateEncoding(std::string_view accept_encoding,
                                       std::span<ContentCodec> out);

/// One-shot gzip/deflate. `Result` carries `UV_ENOTSUP` when the codec is not
/// built in, `UV_EINVAL` on a bad argument and `UV_EIO` when zlib rejects the
/// input.
UVPP_API Result<std::string> Compress(ContentCodec codec, std::string_view input, int level = 6);
UVPP_API Result<std::string> Decompress(ContentCodec codec, std::string_view input,
                                        std::size_t max_output = 16u * 1024u * 1024u);

/// `deflate` on the wire is ambiguous in the wild: RFC 9110 says zlib-wrapped
/// (RFC 1950), plenty of servers send raw deflate (RFC 1951). The decoder accepts
/// both, in that order; a `deflate` *encoder* always emits the wrapped form.
UVPP_API Result<std::string> DecompressDeflateLenient(std::string_view input,
                                                      std::size_t max_output);

}  // namespace uvpp
