// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/websocket.h>

#include <uv.h>

#include <cstring>

namespace uvpp {

namespace ws {

namespace {

// --- SHA-1 ------------------------------------------------------------------
//
// The handshake needs exactly one digest, on 60 bytes, once per connection.
// Pulling OpenSSL in for that would make `UVPP_TLS=OFF` builds depend on crypto
// anyway, so the 40 lines live here.

struct Sha1 {
  std::uint32_t state[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  std::uint64_t total = 0;
  unsigned char block[64] = {};
  std::size_t used = 0;

  static std::uint32_t Rotate(std::uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
  }

  void Compress(const unsigned char* data) {
    std::uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<std::uint32_t>(data[i * 4]) << 24) |
             (static_cast<std::uint32_t>(data[i * 4 + 1]) << 16) |
             (static_cast<std::uint32_t>(data[i * 4 + 2]) << 8) |
             static_cast<std::uint32_t>(data[i * 4 + 3]);
    }
    for (int i = 16; i < 80; ++i) {
      w[i] = Rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    std::uint32_t a = state[0];
    std::uint32_t b = state[1];
    std::uint32_t c = state[2];
    std::uint32_t d = state[3];
    std::uint32_t e = state[4];
    for (int i = 0; i < 80; ++i) {
      std::uint32_t f = 0;
      std::uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | (~b & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const std::uint32_t temp = Rotate(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = Rotate(b, 30);
      b = a;
      a = temp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
  }

  void Update(const unsigned char* data, std::size_t size) {
    total += size;
    while (size > 0) {
      const std::size_t take = size < (64 - used) ? size : (64 - used);
      std::memcpy(block + used, data, take);
      used += take;
      data += take;
      size -= take;
      if (used == 64) {
        Compress(block);
        used = 0;
      }
    }
  }

  void Final(unsigned char out[20]) {
    const std::uint64_t bits = total * 8;
    const unsigned char one = 0x80;
    Update(&one, 1);
    const unsigned char zero = 0;
    while (used != 56) Update(&zero, 1);
    unsigned char length[8];
    for (int i = 0; i < 8; ++i) {
      length[i] = static_cast<unsigned char>((bits >> (56 - i * 8)) & 0xff);
    }
    Update(length, 8);
    for (int i = 0; i < 5; ++i) {
      out[i * 4] = static_cast<unsigned char>(state[i] >> 24);
      out[i * 4 + 1] = static_cast<unsigned char>(state[i] >> 16);
      out[i * 4 + 2] = static_cast<unsigned char>(state[i] >> 8);
      out[i * 4 + 3] = static_cast<unsigned char>(state[i]);
    }
  }
};

const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64Encode(const unsigned char* data, std::size_t size) {
  std::string out;
  out.reserve(((size + 2) / 3) * 4);
  std::size_t i = 0;
  while (i + 2 < size) {
    const std::uint32_t triple = (static_cast<std::uint32_t>(data[i]) << 16) |
                                 (static_cast<std::uint32_t>(data[i + 1]) << 8) |
                                 static_cast<std::uint32_t>(data[i + 2]);
    out.push_back(kBase64[(triple >> 18) & 0x3f]);
    out.push_back(kBase64[(triple >> 12) & 0x3f]);
    out.push_back(kBase64[(triple >> 6) & 0x3f]);
    out.push_back(kBase64[triple & 0x3f]);
    i += 3;
  }
  if (i + 1 == size) {
    const std::uint32_t triple = static_cast<std::uint32_t>(data[i]) << 16;
    out.push_back(kBase64[(triple >> 18) & 0x3f]);
    out.push_back(kBase64[(triple >> 12) & 0x3f]);
    out += "==";
  } else if (i + 2 == size) {
    const std::uint32_t triple = (static_cast<std::uint32_t>(data[i]) << 16) |
                                 (static_cast<std::uint32_t>(data[i + 1]) << 8);
    out.push_back(kBase64[(triple >> 18) & 0x3f]);
    out.push_back(kBase64[(triple >> 12) & 0x3f]);
    out.push_back(kBase64[(triple >> 6) & 0x3f]);
    out.push_back('=');
  }
  return out;
}

int Base64Decode(std::string_view text, std::string* out) {
  if (text.size() % 4 != 0) return UV_EINVAL;
  out->clear();
  out->reserve(text.size() / 4 * 3);
  auto value_of = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  for (std::size_t i = 0; i < text.size(); i += 4) {
    int quad[4];
    int padding = 0;
    for (int j = 0; j < 4; ++j) {
      const char c = text[i + static_cast<std::size_t>(j)];
      if (c == '=') {
        quad[j] = 0;
        ++padding;
        if (i + 4 != text.size()) return UV_EINVAL;
      } else {
        quad[j] = value_of(c);
        if (quad[j] < 0 || padding != 0) return UV_EINVAL;
      }
    }
    const std::uint32_t triple = (static_cast<std::uint32_t>(quad[0]) << 18) |
                                 (static_cast<std::uint32_t>(quad[1]) << 12) |
                                 (static_cast<std::uint32_t>(quad[2]) << 6) |
                                 static_cast<std::uint32_t>(quad[3]);
    out->push_back(static_cast<char>((triple >> 16) & 0xff));
    if (padding < 2) out->push_back(static_cast<char>((triple >> 8) & 0xff));
    if (padding < 1) out->push_back(static_cast<char>(triple & 0xff));
  }
  return 0;
}

/// Masking keys must not be guessable across messages (RFC 6455 §5.3); a
/// per-process seeded xorshift is enough for a key that even a passive observer
/// only sees the effect of.
std::uint64_t NextRandom() {
  static std::uint64_t state = 0;
  if (state == 0) {
    state = static_cast<std::uint64_t>(uv_hrtime()) ^ 0x9E3779B97F4A7C15ull;
    state ^= reinterpret_cast<std::uintptr_t>(&state);
    if (state == 0) state = 0x123456789ABCDEFull;
  }
  state ^= state << 13;
  state ^= state >> 7;
  state ^= state << 17;
  return state;
}

void FillRandom(unsigned char* out, std::size_t size) {
  for (std::size_t i = 0; i < size; ++i) {
    if (i % 8 == 0) {
      const std::uint64_t value = NextRandom();
      for (std::size_t j = 0; j < 8 && i + j < size; ++j) {
        out[i + j] = static_cast<unsigned char>((value >> (j * 8)) & 0xff);
      }
    }
  }
}

/// Strict UTF-8 (RFC 3629): no overlongs, no surrogates, nothing past U+10FFFF.
bool ValidUtf8(std::string_view text) {
  std::size_t i = 0;
  while (i < text.size()) {
    const auto byte = static_cast<unsigned char>(text[i]);
    if (byte < 0x80) {
      ++i;
      continue;
    }
    std::size_t extra = 0;
    std::uint32_t code = 0;
    if ((byte & 0xE0) == 0xC0) {
      extra = 1;
      code = byte & 0x1F;
    } else if ((byte & 0xF0) == 0xE0) {
      extra = 2;
      code = byte & 0x0F;
    } else if ((byte & 0xF8) == 0xF0) {
      extra = 3;
      code = byte & 0x07;
    } else {
      return false;
    }
    if (i + extra >= text.size()) return false;
    for (std::size_t j = 1; j <= extra; ++j) {
      const auto next = static_cast<unsigned char>(text[i + j]);
      if ((next & 0xC0) != 0x80) return false;
      code = (code << 6) | (next & 0x3F);
    }
    if (extra == 1 && code < 0x80) return false;
    if (extra == 2 && code < 0x800) return false;
    if (extra == 3 && code < 0x10000) return false;
    if (code >= 0xD800 && code <= 0xDFFF) return false;
    if (code > 0x10FFFF) return false;
    i += extra + 1;
  }
  return true;
}

bool ValidCloseCode(std::uint16_t code) {
  if (code >= 3000 && code <= 4999) return true;
  switch (code) {
    case 1000:
    case 1001:
    case 1002:
    case 1003:
    case 1007:
    case 1008:
    case 1009:
    case 1010:
    case 1011:
      return true;
    default:
      return false;
  }
}

void AppendBE16(std::string* out, std::uint64_t value) {
  out->push_back(static_cast<char>((value >> 8) & 0xff));
  out->push_back(static_cast<char>(value & 0xff));
}

void AppendBE64(std::string* out, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    out->push_back(static_cast<char>((value >> shift) & 0xff));
  }
}

std::uint64_t ReadBE(const unsigned char* data, std::size_t size) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < size; ++i) value = (value << 8) | data[i];
  return value;
}

}  // namespace

const char* OpcodeName(Opcode opcode) {
  switch (opcode) {
    case Opcode::kContinuation: return "continuation";
    case Opcode::kText: return "text";
    case Opcode::kBinary: return "binary";
    case Opcode::kClose: return "close";
    case Opcode::kPing: return "ping";
    case Opcode::kPong: return "pong";
  }
  return "unknown";
}

bool IsControl(Opcode opcode) {
  const auto value = static_cast<std::uint8_t>(opcode);
  return value >= 0x8;
}

std::string AcceptKey(std::string_view client_key) {
  static const char kMagic[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  Sha1 sha;
  sha.Update(reinterpret_cast<const unsigned char*>(client_key.data()), client_key.size());
  sha.Update(reinterpret_cast<const unsigned char*>(kMagic), sizeof kMagic - 1);
  unsigned char digest[20];
  sha.Final(digest);
  return Base64Encode(digest, 20);
}

bool ValidateClientKey(std::string_view key) {
  std::string decoded;
  if (Base64Decode(key, &decoded) != 0) return false;
  return decoded.size() == 16;
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

struct Connection::Impl {
  struct FrameHeader {
    bool fin = true;
    Opcode opcode = Opcode::kText;
    std::uint64_t length = 0;
    bool masked = false;
    unsigned char mask[4] = {0, 0, 0, 0};
  };

  std::shared_ptr<Stream> stream;
  bool is_client = false;
  Options options;
  std::string buffer;
  bool closed = false;
  bool close_sent = false;
  std::uint16_t close_code = 0;
  std::string close_reason;

  Task<Result<bool>> Fill(CancelToken token) {
    auto chunk = co_await stream->Read(std::move(token));
    if (!chunk) {
      if (chunk.error() == UV_EOF) co_return false;
      co_return Error(chunk.error());
    }
    buffer.append(*chunk);
    co_return true;
  }

  Task<Result<void>> ReadExact(std::size_t size, std::string* out, CancelToken token) {
    while (buffer.size() < size) {
      auto filled = co_await Fill(token);
      if (!filled) co_return Error(filled.error());
      if (!*filled) co_return Error(UV_EOF);
    }
    out->assign(buffer.data(), size);
    buffer.erase(0, size);
    co_return Result<void>();
  }

  Task<Result<FrameHeader>> ReadFrameHeader(CancelToken token) {
    std::string raw;
    auto two = co_await ReadExact(2, &raw, token);
    if (!two) co_return Error(two.error());

    const auto b0 = static_cast<unsigned char>(raw[0]);
    const auto b1 = static_cast<unsigned char>(raw[1]);
    FrameHeader header;
    header.fin = (b0 & 0x80) != 0;
    if ((b0 & 0x70) != 0) co_return Error(UV_EPROTO);  // no extensions negotiated
    header.opcode = static_cast<Opcode>(b0 & 0x0f);
    switch (header.opcode) {
      case Opcode::kContinuation:
      case Opcode::kText:
      case Opcode::kBinary:
      case Opcode::kClose:
      case Opcode::kPing:
      case Opcode::kPong:
        break;
      default:
        co_return Error(UV_EPROTO);
    }
    header.masked = (b1 & 0x80) != 0;
    if (header.masked == is_client) co_return Error(UV_EPROTO);  // wrong direction

    const std::uint64_t short_length = b1 & 0x7f;
    if (short_length == 126) {
      auto extended = co_await ReadExact(2, &raw, token);
      if (!extended) co_return Error(extended.error());
      header.length = ReadBE(reinterpret_cast<const unsigned char*>(raw.data()), 2);
      if (header.length < 126) co_return Error(UV_EPROTO);  // not minimal
    } else if (short_length == 127) {
      auto extended = co_await ReadExact(8, &raw, token);
      if (!extended) co_return Error(extended.error());
      const auto* bytes = reinterpret_cast<const unsigned char*>(raw.data());
      if ((bytes[0] & 0x80) != 0) co_return Error(UV_EPROTO);  // top bit must be 0
      header.length = ReadBE(bytes, 8);
      if (header.length <= 0xffff) co_return Error(UV_EPROTO);
    } else {
      header.length = short_length;
    }

    if (IsControl(header.opcode)) {
      if (!header.fin) co_return Error(UV_EPROTO);   // no fragmented control frames
      if (header.length > 125) co_return Error(UV_EPROTO);
    }

    if (header.masked) {
      auto key = co_await ReadExact(4, &raw, token);
      if (!key) co_return Error(key.error());
      std::memcpy(header.mask, raw.data(), 4);
    }
    co_return header;
  }

  Task<Result<void>> ReadPayload(const FrameHeader& header, std::string* out, CancelToken token) {
    auto data = co_await ReadExact(static_cast<std::size_t>(header.length), out, token);
    if (!data) co_return Error(data.error());
    if (header.masked) {
      for (std::size_t i = 0; i < out->size(); ++i) {
        (*out)[i] = static_cast<char>(static_cast<unsigned char>((*out)[i]) ^
                                      header.mask[i % 4]);
      }
    }
    co_return Result<void>();
  }

  Task<Result<void>> WriteFrame(Opcode opcode, std::string_view payload, CancelToken token) {
    if (close_sent && opcode != Opcode::kClose) co_return Error(UV_EPIPE);

    std::string header;
    header.reserve(14);
    header.push_back(static_cast<char>(0x80 | static_cast<std::uint8_t>(opcode)));
    const bool mask = is_client;
    const unsigned char mask_bit = mask ? 0x80 : 0x00;
    if (payload.size() < 126) {
      header.push_back(static_cast<char>(mask_bit | static_cast<unsigned char>(payload.size())));
    } else if (payload.size() <= 0xffff) {
      header.push_back(static_cast<char>(mask_bit | 126));
      AppendBE16(&header, payload.size());
    } else {
      header.push_back(static_cast<char>(mask_bit | 127));
      AppendBE64(&header, payload.size());
    }

    std::string masked;
    if (mask) {
      unsigned char key[4];
      FillRandom(key, 4);
      header.append(reinterpret_cast<const char*>(key), 4);
      masked.assign(payload);
      for (std::size_t i = 0; i < masked.size(); ++i) {
        masked[i] = static_cast<char>(static_cast<unsigned char>(masked[i]) ^ key[i % 4]);
      }
    }

    const std::string_view parts[2] = {header, mask ? std::string_view(masked) : payload};
    auto written = co_await stream->WriteV(std::span<const std::string_view>(parts, 2), token);
    if (!written) co_return Error(written.error());
    co_return Result<void>();
  }

  /// Best effort: a close frame on a dying transport is not worth a failure.
  Task<void> WriteCloseQuiet(std::uint16_t code, std::string_view reason) {
    if (close_sent) co_return;
    close_sent = true;
    closed = true;
    std::string payload;
    if (code != 0) {
      AppendBE16(&payload, code);
      payload.append(reason);
    }
    auto ignored = co_await WriteFrame(Opcode::kClose, payload, {});
    (void)ignored;
    co_return;
  }

  /// Answers a protocol violation with a code-only close frame (no reason string:
  /// the code is the contract, and the peer has no use for our wording) and then
  /// reports the error.
  Task<Result<Message>> Fail(int code, std::uint16_t close_code) {
    co_await WriteCloseQuiet(close_code, {});
    co_return Error(code);
  }
};

Connection::Connection() : impl_(std::make_unique<Impl>()) {}
Connection::~Connection() = default;

std::shared_ptr<Connection> Connection::Create(std::shared_ptr<Stream> stream, bool is_client,
                                               Options options, std::string leftover, int* error) {
  if (stream == nullptr || options.max_message_bytes == 0) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  auto connection = std::shared_ptr<Connection>(new Connection());
  connection->impl_->stream = std::move(stream);
  connection->impl_->is_client = is_client;
  connection->impl_->options = options;
  connection->impl_->buffer = std::move(leftover);
  if (error != nullptr) *error = 0;
  return connection;
}

std::shared_ptr<Stream> Connection::stream() const { return impl_->stream; }

bool Connection::is_client() const { return impl_->is_client; }

bool Connection::closed() const { return impl_->closed; }

std::uint16_t Connection::close_code() const { return impl_->close_code; }

std::string Connection::close_reason() const { return impl_->close_reason; }

Task<Result<Message>> Connection::ReadMessage(CancelToken token) {
  if (impl_->closed) co_return Error(UV_EOF);

  bool started = false;
  Message message;

  for (;;) {
    auto hdr_result = co_await impl_->ReadFrameHeader(token);
    if (!hdr_result) {
      if (hdr_result.error() == UV_EOF) co_return Error(UV_EOF);
      co_return co_await impl_->Fail(UV_EPROTO, 1002);
    }
    const Impl::FrameHeader& hdr = *hdr_result;

    if (IsControl(hdr.opcode)) {
      std::string payload;
      auto read = co_await impl_->ReadPayload(hdr, &payload, token);
      if (!read) co_return Error(read.error());

      if (hdr.opcode == Opcode::kClose) {
        if (payload.size() == 1) {
          co_return co_await impl_->Fail(UV_EPROTO, 1002);
        }
        std::uint16_t code = 0;
        std::string reason;
        if (payload.size() >= 2) {
          code = static_cast<std::uint16_t>(
              (static_cast<unsigned char>(payload[0]) << 8) |
              static_cast<unsigned char>(payload[1]));
          reason = payload.substr(2);
          if (!ValidCloseCode(code)) {
            co_return co_await impl_->Fail(UV_EPROTO, 1002);
          }
          if (impl_->options.validate_utf8 && !ValidUtf8(reason)) {
            co_return co_await impl_->Fail(UV_EPROTO, 1007);
          }
        }
        impl_->close_code = code;
        impl_->close_reason = reason;
        // Echo the peer's close frame unless we already sent one.
        if (!impl_->close_sent) {
          co_await impl_->WriteCloseQuiet(code, reason);
        }
        impl_->closed = true;
        Message close;
        close.opcode = Opcode::kClose;
        close.payload = std::move(payload);
        co_return close;
      }

      if (hdr.opcode == Opcode::kPing) {
        if (impl_->options.auto_pong) {
          auto ignored = co_await impl_->WriteFrame(Opcode::kPong, payload, token);
          (void)ignored;
        }
        continue;
      }
      // Pong: absorbed. Applications that need RTT measure it on their own ping
      // by timing the round trip of a data message.
      continue;
    }

    if (hdr.opcode == Opcode::kContinuation) {
      if (!started) {
        co_return co_await impl_->Fail(UV_EPROTO, 1002);
      }
    } else {
      if (started) {
        co_return co_await impl_->Fail(UV_EPROTO, 1002);
      }
      started = true;
      message.opcode = hdr.opcode;
      message.payload.clear();
    }

    if (message.payload.size() + hdr.length > impl_->options.max_message_bytes) {
      co_return co_await impl_->Fail(UV_EMSGSIZE, 1009);
    }

    std::string payload;
    auto read = co_await impl_->ReadPayload(hdr, &payload, token);
    if (!read) co_return Error(read.error());
    message.payload += payload;

    if (!hdr.fin) continue;

    if (message.opcode == Opcode::kText && impl_->options.validate_utf8 &&
        !ValidUtf8(message.payload)) {
      co_return co_await impl_->Fail(UV_EPROTO, 1007);
    }
    co_return message;
  }
}

Task<Result<void>> Connection::WriteMessage(Opcode opcode, std::string_view payload,
                                            CancelToken token) {
  if (IsControl(opcode)) co_return Error(UV_EINVAL);
  if (impl_->close_sent) co_return Error(UV_EPIPE);
  if (payload.size() > impl_->options.max_message_bytes) co_return Error(UV_EMSGSIZE);
  if (opcode == Opcode::kText && impl_->options.validate_utf8 && !ValidUtf8(payload)) {
    co_return Error(UV_EINVAL);
  }
  co_return co_await impl_->WriteFrame(opcode, payload, token);
}

Task<Result<void>> Connection::Ping(std::string_view payload, CancelToken token) {
  if (payload.size() > 125) co_return Error(UV_EINVAL);
  co_return co_await impl_->WriteFrame(Opcode::kPing, payload, token);
}

Task<Result<void>> Connection::Pong(std::string_view payload, CancelToken token) {
  if (payload.size() > 125) co_return Error(UV_EINVAL);
  co_return co_await impl_->WriteFrame(Opcode::kPong, payload, token);
}

Task<Result<void>> Connection::WriteClose(std::uint16_t code, std::string_view reason,
                                          CancelToken token) {
  if (impl_->close_sent) co_return Result<void>();
  if (code != 0 && !ValidCloseCode(code)) co_return Error(UV_EINVAL);
  if (reason.size() > 123) co_return Error(UV_EINVAL);
  impl_->close_sent = true;
  impl_->closed = true;
  std::string payload;
  if (code != 0) {
    AppendBE16(&payload, code);
    payload.append(reason);
  }
  co_return co_await impl_->WriteFrame(Opcode::kClose, payload, token);
}

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------

namespace {

std::string RandomKey() {
  unsigned char raw[16];
  FillRandom(raw, 16);
  return Base64Encode(raw, 16);
}

}  // namespace

Task<Result<std::shared_ptr<Connection>>> Accept(http::Connection& http,
                                                 const http::Request& request, Options options,
                                                 CancelToken token) {

  const std::string* upgrade = request.headers.Get("Upgrade");
  const std::string* connection = request.headers.Get("Connection");
  const std::string* version = request.headers.Get("Sec-WebSocket-Version");
  const std::string* key = request.headers.Get("Sec-WebSocket-Key");

  const char* problem = nullptr;
  if (request.method != http::Method::kGet) {
    problem = "websocket upgrade requires GET";
  } else if (upgrade == nullptr || !http::IEquals(http::Trim(*upgrade), "websocket")) {
    problem = "missing Upgrade: websocket";
  } else if (connection == nullptr || !http::ContainsToken(*connection, "upgrade")) {
    problem = "missing Connection: Upgrade";
  } else if (version == nullptr || http::Trim(*version) != "13") {
    problem = "unsupported Sec-WebSocket-Version";
  } else if (key == nullptr || !ValidateClientKey(http::Trim(*key))) {
    problem = "malformed Sec-WebSocket-Key";
  }

  if (problem != nullptr) {
    http::Response rejection;
    rejection.status = 400;
    rejection.headers.Set("Content-Type", "text/plain");
    rejection.headers.Set("Connection", "close");
    std::string body = "bad websocket handshake: ";
    body += problem;
    body += "\n";
    (void)co_await http.WriteResponse(rejection, body, token);
    co_return Error(UV_EPROTO);
  }

  http::Response switching;
  switching.status = 101;
  switching.headers.Set("Upgrade", "websocket");
  switching.headers.Set("Connection", "Upgrade");
  switching.headers.Set("Sec-WebSocket-Accept", AcceptKey(http::Trim(*key)));

  UVPP_TRY_VOID(co_await http.WriteResponse(switching, {}, token));

  auto stream = http.stream();
  std::string leftover = http.TakeBuffered();
  co_return Connection::Create(std::move(stream), false, options, std::move(leftover));
}

Task<Result<std::shared_ptr<Connection>>> Dial(std::shared_ptr<Stream> stream,
                                               HandshakeOptions handshake, Options options,
                                               CancelToken token) {
  if (stream == nullptr || handshake.host.empty()) co_return Error(UV_EINVAL);

  auto http = http::Connection::Create(stream);
  if (http == nullptr) co_return Error(UV_ENOMEM);

  const std::string key = RandomKey();
  http::Request request;
  request.SetMethod(http::Method::kGet);
  request.target = handshake.target.empty() ? std::string("/") : handshake.target;
  request.headers.Set("Host", handshake.host);
  request.headers.Set("Upgrade", "websocket");
  request.headers.Set("Connection", "Upgrade");
  request.headers.Set("Sec-WebSocket-Key", key);
  request.headers.Set("Sec-WebSocket-Version", "13");
  if (!handshake.subprotocol.empty()) {
    request.headers.Set("Sec-WebSocket-Protocol", handshake.subprotocol);
  }
  for (const auto& header : handshake.headers) {
    request.headers.Set(header.first, header.second);
  }

  UVPP_TRY_VOID(co_await http->WriteRequest(request, {}, token));
  UVPP_TRY(response_result, co_await http->ReadResponse(false, token));
  const http::Response& response = *response_result;
  if (response.status != 101) co_return Error(UV_EPROTO);

  const std::string* accept = response.headers.Get("Sec-WebSocket-Accept");
  const std::string* upgrade = response.headers.Get("Upgrade");
  const std::string* connection = response.headers.Get("Connection");
  if (accept == nullptr || http::Trim(*accept) != AcceptKey(key)) co_return Error(UV_EPROTO);
  if (upgrade == nullptr || !http::IEquals(http::Trim(*upgrade), "websocket")) {
    co_return Error(UV_EPROTO);
  }
  if (connection == nullptr || !http::ContainsToken(*connection, "upgrade")) {
    co_return Error(UV_EPROTO);
  }

  std::string leftover = http->TakeBuffered();
  co_return Connection::Create(std::move(stream), true, options, std::move(leftover));
}

}  // namespace ws

}  // namespace uvpp
