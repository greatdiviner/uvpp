// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/websocket.h>

#include <uvpp/core/go.h>

#include "../core/detail/sha1_internal.h"
#include "ws_internal.h"
#include "ws_prof.h"

#include <uv.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#if defined(UVPP_HAS_ZLIB)
#include <zlib.h>
#endif

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace uvpp {

namespace ws {

namespace detail {

namespace {

bool ReadProfFlag() {
  const char* value = std::getenv("UVPP_WS_PROF");
  return value != nullptr && value[0] != '\0' && value[0] != '0';
}

double ReadTscGhz() {
  const char* value = std::getenv("UVPP_TSC_GHZ");
  if (value != nullptr) {
    const double parsed = std::strtod(value, nullptr);
    if (parsed > 0.1 && parsed < 20.0) return parsed;
  }
  return 2.21;  // the bench box; override with UVPP_TSC_GHZ
}

}  // namespace

bool ProfOn() {
  static const bool on = ReadProfFlag();
  return on;
}

ProfStats& ProfStatsRef() {
  static ProfStats stats;
  return stats;
}

std::uint64_t ProfCycles() {
#if defined(__x86_64__) || defined(__i386__)
  return __builtin_ia32_rdtsc();
#else
  return uv_hrtime();
#endif
}

double ProfTscGhz() {
  static const double ghz = ReadTscGhz();
  return ghz;
}

void ProfDump() {
  if (!ProfOn()) return;
  const ProfStats& s = ProfStatsRef();
  if (s.messages == 0) return;
  const double per = 1.0 / static_cast<double>(s.messages);
  const double ghz = ProfTscGhz();
  auto us = [&](std::uint64_t cycles) { return static_cast<double>(cycles) * per / (ghz * 1000.0); };
  std::printf(
      "  prof messages=%llu peek=%.3f decode=%.3f write=%.3f encode=%.3f sum=%.3f us/msg "
      "fills/msg=%.2f bytes/fill=%.0f\n",
      static_cast<unsigned long long>(s.messages), us(s.peek), us(s.decode), us(s.write),
      us(s.encode), us(s.peek) + us(s.decode) + us(s.write) + us(s.encode),
      static_cast<double>(s.fills) * per,
      s.fills == 0 ? 0.0 : static_cast<double>(s.read_bytes) / static_cast<double>(s.fills));
}

}  // namespace detail

namespace {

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
  const auto* p = reinterpret_cast<const unsigned char*>(text.data());
  const std::size_t n = text.size();
  while (i < n) {
    const auto byte = p[i];
    if (byte < 0x80) {
      // Same eight-byte ASCII run as Utf8Stream::Feed: an all-ASCII text frame
      // is the common case and does not need one branch per byte.
      ++i;
      while (i + 8 <= n) {
        std::uint64_t word;
        std::memcpy(&word, p + i, 8);
        if ((word & 0x8080808080808080ULL) != 0) break;
        i += 8;
      }
      while (i < n && p[i] < 0x80) ++i;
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

/// Incremental RFC 3629 decoder used while a text frame is still arriving.
///
/// `ValidUtf8` answers "is this complete string valid". A peer that sends an
/// invalid sequence mid-frame must be failed *now*, not after the rest of the
/// message arrives (Autobahn 6.4.x, fail fast on UTF-8), so validation cannot
/// wait for the message boundary: this state machine rejects a byte the moment
/// the byte already decides the outcome (bad lead byte, bad continuation, or a
/// second byte that can only encode an overlong/surrogate/out-of-range value),
/// and tolerates a sequence that is merely cut off at a fragment boundary.
struct Utf8Stream {
  int need = 0;          // continuation bytes still owed
  int extra = 0;         // continuation bytes the lead byte announced
  unsigned char lead = 0;
  std::uint32_t code = 0;

  bool Feed(std::string_view bytes) {
    std::size_t i = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
    const std::size_t n = bytes.size();
    while (i < n) {
      const unsigned char b = p[i];
      if (need == 0) {
        if (b < 0x80) {
          // ASCII run: eight bytes at a time, one test for the high bit of any
          // of them. A 4 KiB text frame is almost always all-ASCII, and the
          // bytewise machine below used to run its lead-byte branch 4096 times
          // for it - which was most of the WebSocket layer's cost at that size.
          ++i;
          while (i + 8 <= n) {
            std::uint64_t word;
            std::memcpy(&word, p + i, 8);
            if ((word & 0x8080808080808080ULL) != 0) break;
            i += 8;
          }
          while (i < n && p[i] < 0x80) ++i;
          continue;
        }
        if (b >= 0xC2 && b <= 0xDF) {
          need = 1; extra = 1; lead = b; code = b & 0x1F;
        } else if (b >= 0xE0 && b <= 0xEF) {
          need = 2; extra = 2; lead = b; code = b & 0x0F;
        } else if (b >= 0xF0 && b <= 0xF4) {
          need = 3; extra = 3; lead = b; code = b & 0x07;
        } else {
          return false;
        }
        ++i;
        continue;
      }
      if ((b & 0xC0) != 0x80) return false;
      if (need == extra) {
        // The second byte alone decides whether a 3-/4-byte sequence can be
        // in range: E0 A0..BF (no overlong), ED 80..9F (no surrogate),
        // F0 90..BF (no overlong), F4 80..8F (<= U+10FFFF).
        if (lead == 0xE0 && b < 0xA0) return false;
        if (lead == 0xED && b > 0x9F) return false;
        if (lead == 0xF0 && b < 0x90) return false;
        if (lead == 0xF4 && b > 0x8F) return false;
      }
      code = (code << 6) | (b & 0x3F);
      --need;
      if (need == 0) {
        if (extra == 1 && code < 0x80) return false;
        if (extra == 2 && code < 0x800) return false;
        if (extra == 3 && code < 0x10000) return false;
        if (code >= 0xD800 && code <= 0xDFFF) return false;
        if (code > 0x10FFFF) return false;
        extra = 0;
        lead = 0;
        code = 0;
      }
      ++i;
    }
    return true;
  }

  /// True when no multi-byte sequence is left half-finished.
  bool Complete() const { return need == 0; }
};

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

/// XORs |size| bytes in place with the repeating 4-byte mask, starting at
/// |key_offset| within the mask. Eight bytes per step once the mask phase is
/// 4-aligned; the tail is handled bytewise. On the read path this is the only
/// per-payload arithmetic there is, and bytewise it used to cost ~1 ns per byte.
void UnmaskInPlace(char* data, std::size_t size, const unsigned char key[4],
                   std::size_t key_offset);

#if defined(__x86_64__) || defined(__i386__)
#define UVPP_WS_X86_UNMASK 1

/// AVX2: 32 bytes per step, mask splatted to 256 bits.
__attribute__((target("avx2"))) void UnmaskAvx2(char* data, std::size_t size,
                                                std::uint32_t k32) {
  const __m256i mask = _mm256_set1_epi32(static_cast<int>(k32));
  std::size_t i = 0;
  for (; i + 32 <= size; i += 32) {
    __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(data + i), _mm256_xor_si256(v, mask));
  }
  if (i + 16 <= size) {
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(data + i),
                     _mm_xor_si128(v, _mm256_castsi256_si128(mask)));
    i += 16;
  }
  const std::uint64_t k64 = (static_cast<std::uint64_t>(k32) << 32) | k32;
  for (; i + 8 <= size; i += 8) {
    std::uint64_t word;
    std::memcpy(&word, data + i, 8);
    word ^= k64;
    std::memcpy(data + i, &word, 8);
  }
  const auto* bytes = reinterpret_cast<const unsigned char*>(&k32);
  for (; i < size; ++i) {
    data[i] = static_cast<char>(static_cast<unsigned char>(data[i]) ^ bytes[i & 3]);
  }
}

/// SSE2 baseline: 16 bytes per step, for x86-64 parts without AVX2.
__attribute__((target("sse2"))) void UnmaskSse2(char* data, std::size_t size,
                                                std::uint32_t k32) {
  const __m128i mask = _mm_set1_epi32(static_cast<int>(k32));
  std::size_t i = 0;
  for (; i + 16 <= size; i += 16) {
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(data + i), _mm_xor_si128(v, mask));
  }
  const std::uint64_t k64 = (static_cast<std::uint64_t>(k32) << 32) | k32;
  for (; i + 8 <= size; i += 8) {
    std::uint64_t word;
    std::memcpy(&word, data + i, 8);
    word ^= k64;
    std::memcpy(data + i, &word, 8);
  }
  const auto* bytes = reinterpret_cast<const unsigned char*>(&k32);
  for (; i < size; ++i) {
    data[i] = static_cast<char>(static_cast<unsigned char>(data[i]) ^ bytes[i & 3]);
  }
}

/// Which wide unmasker this CPU gets, resolved once. 0 = none (scalar path).
int WideUnmaskKind() {
  static const int kind = [] {
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2")) return 2;
    return 1;  // SSE2 is part of the x86-64 baseline
  }();
  return kind;
}

/// Payloads shorter than this keep the 8-byte scalar loop: the dispatch branch
/// and the function call cost more than the wider loop saves underneath it.
constexpr std::size_t kWideUnmaskMinBytes = 64;

#endif  // x86

void UnmaskInPlace(char* data, std::size_t size, const unsigned char key[4],
                   std::size_t key_offset) {
#if defined(UVPP_WS_X86_UNMASK)
  if (key_offset == 0 && size >= kWideUnmaskMinBytes) {
    std::uint32_t k32;
    std::memcpy(&k32, key, 4);
    if (WideUnmaskKind() == 2) {
      UnmaskAvx2(data, size, k32);
    } else {
      UnmaskSse2(data, size, k32);
    }
    return;
  }
#endif
  std::size_t i = 0;
  // Advance to a 4-byte mask boundary so the wide loop can use one 64-bit word.
  while (i < size && ((key_offset + i) & 3) != 0) {
    data[i] = static_cast<char>(static_cast<unsigned char>(data[i]) ^ key[(key_offset + i) & 3]);
    ++i;
  }
  std::uint32_t k32;
  std::memcpy(&k32, key, 4);
  const std::uint64_t k64 = (static_cast<std::uint64_t>(k32) << 32) | k32;
  const std::size_t wide = (size - i) / 8;
  for (std::size_t j = 0; j < wide; ++j) {
    std::uint64_t word;
    std::memcpy(&word, data + i + j * 8, 8);
    word ^= k64;
    std::memcpy(data + i + j * 8, &word, 8);
  }
  i += wide * 8;
  for (; i < size; ++i) {
    data[i] = static_cast<char>(static_cast<unsigned char>(data[i]) ^ key[(key_offset + i) & 3]);
  }
}

std::uint64_t ReadBE(const unsigned char* data, std::size_t size) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < size; ++i) value = (value << 8) | data[i];
  return value;
}

/// Shared between a Connection and its heartbeat task. The task holds only a
/// weak_ptr to the connection, so dropping the connection ends the task through
/// the cancel source instead of keeping the object alive.
struct HeartbeatState {
  std::shared_ptr<CancelSource> cancel;
  std::atomic<std::uint64_t> last_rx_ns{0};
  std::chrono::milliseconds interval{0};
  std::chrono::milliseconds timeout{0};
  std::function<void()> on_timeout;
  std::atomic<bool> fired{false};
};

Task<void> HeartbeatPump(std::weak_ptr<Connection> weak, std::shared_ptr<HeartbeatState> hb) {
  std::chrono::milliseconds tick = hb->interval;
  if (hb->timeout.count() > 0 && (tick.count() <= 0 || hb->timeout < tick)) tick = hb->timeout;
  if (tick.count() < 10) tick = std::chrono::milliseconds(10);
  std::uint64_t last_ping_ns = 0;
  while (!hb->cancel->cancelled()) {
    auto slept = co_await SleepFor(tick, hb->cancel->Token());
    if (!slept || hb->cancel->cancelled()) co_return;
    auto conn = weak.lock();
    if (!conn) co_return;
    const std::uint64_t now = uv_hrtime();
    const std::uint64_t last_rx = hb->last_rx_ns.load();
    const std::uint64_t timeout_ns =
        static_cast<std::uint64_t>(hb->timeout.count()) * 1'000'000ULL;
    if (hb->timeout.count() > 0 && now > last_rx && now - last_rx > timeout_ns) {
      if (!hb->fired.exchange(true)) {
        if (hb->on_timeout) hb->on_timeout();
        auto ignored_close = co_await conn->WriteClose(1001, {});
        (void)ignored_close;
        conn->stream()->Close();
      }
      co_return;
    }
    const std::uint64_t interval_ns =
        static_cast<std::uint64_t>(hb->interval.count()) * 1'000'000ULL;
    if (hb->interval.count() > 0 &&
        (last_ping_ns == 0 || (now > last_ping_ns && now - last_ping_ns >= interval_ns))) {
      last_ping_ns = now;
      auto pinged = co_await conn->Ping({});
      if (!pinged) co_return;
    }
  }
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
  ::uvpp::detail::Sha1 sha;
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


// --- permessage-deflate (RFC 7692) ------------------------------------------
//
// One direction of the extension. A fresh context per message is the default
// (what browsers do); a kept context is only allowed when the peer negotiated it,
// and it is what `no_context_takeover = false` buys. Both modes share the code:
// "fresh" is just a reset before every message.
namespace {

#if defined(UVPP_HAS_ZLIB)

/// Raw deflate/inflate (RFC 1951 - the 4-byte sync tail is what makes it a
/// message boundary, not a stream header).
class DeflateCodec {
 public:
  DeflateCodec() = default;
  DeflateCodec(const DeflateCodec&) = delete;
  DeflateCodec& operator=(const DeflateCodec&) = delete;

  ~DeflateCodec() { Close(); }

  bool Ready() const noexcept { return ready_; }

  void Close() noexcept {
    if (!ready_) return;
    if (compress_) {
      deflateEnd(&stream_);
    } else {
      inflateEnd(&stream_);
    }
    ready_ = false;
  }

  bool Start(bool compress, int level, int window_bits, int mem_level) {
    Close();
    std::memset(&stream_, 0, sizeof(stream_));
    compress_ = compress;
    level_ = level;
    // zlib reads 0 as `8` and clamps to 15; keep the clamp here so the stored
    // parameter is the one the stream actually runs with.
    window_bits_ = window_bits < 8 ? 8 : (window_bits > 15 ? 15 : window_bits);
    mem_level_ = mem_level < 1 ? 1 : (mem_level > 9 ? 9 : mem_level);
    const int rc = compress
                       // memLevel sizes the hash table (1 << (memLevel + 7)
                       // entries) and `deflateReset` memsets it on every
                       // message. The default 8 is 128 KiB per message; a frame
                       // -sized payload never fills that table, so 5 costs no
                       // ratio and measures ~3x faster resets. Below a 2 KiB
                       // window even 5 is more table than there are positions,
                       // which is why `Prepare` scales it with the window.
                       ? deflateInit2(&stream_, level, Z_DEFLATED, -window_bits_, mem_level_,
                                      Z_DEFAULT_STRATEGY)
                       : inflateInit2(&stream_, -window_bits_);
    if (rc != Z_OK) return false;
    ready_ = true;
    return true;
  }

  /// Rewinds the codec for a fresh message without tearing the z_stream down.
  ///
  /// Must be a full `deflateReset`, not `deflateResetKeep`: ResetKeep keeps the
  /// previous message's window/hash history, so a fresh no-context-takeover
  /// message can reference bytes the peer's reset inflater never saw and fail
  /// to decode (reproduced on the third message; v5.18.1 regression).
  bool Reset() noexcept {
    if (!ready_) return false;
    return (compress_ ? deflateReset(&stream_) : inflateReset(&stream_)) == Z_OK;
  }

  /// Makes the codec ready for these parameters. A parameter change is a re-init
  /// (cheap: the buffers scale with the window), the same parameters with
  /// |fresh| are a reset, and the same parameters without |fresh| keep the
  /// carried window.
  bool Prepare(bool compress, int level, int window_bits, bool fresh) {
    const int mem = window_bits <= 11 ? 4 : 5;
    const int clamped = window_bits < 8 ? 8 : (window_bits > 15 ? 15 : window_bits);
    if (ready_ && compress_ == compress && level_ == level && window_bits_ == clamped &&
        mem_level_ == mem) {
      return fresh ? Reset() : true;
    }
    return Start(compress, level, clamped, mem);
  }

  /// Compresses one message and drops the `00 00 FF FF` sync tail, which
  /// permessage-deflate carries out of band. The answer is a view into this
  /// codec's own buffer, reused across messages: the write path copies it into
  /// the transport's batch buffer immediately, so a per-message string here was
  /// one malloc and one copy for nothing.
  Result<std::string_view> Compress(std::string_view input) {
    if (!ready_ || !compress_) return Error(UV_EINVAL);
    stream_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream_.avail_in = static_cast<uInt>(input.size());
    // Small first try: a compressed frame is usually a few dozen bytes, so
    // reserving half the input up front was a memset per message for nothing.
    const std::size_t first =
        input.size() < 512 ? std::max<std::size_t>(64, input.size() / 2 + 64) : 256;
    if (out_.size() < first) out_.resize(first);
    std::size_t produced = 0;
    for (;;) {
      stream_.next_out = reinterpret_cast<Bytef*>(out_.data()) + produced;
      stream_.avail_out = static_cast<uInt>(out_.size() - produced);
      const int rc = deflate(&stream_, Z_SYNC_FLUSH);
      produced = out_.size() - stream_.avail_out;
      if (rc != Z_OK && rc != Z_BUF_ERROR) return Error(UV_EIO);
      if (stream_.avail_out != 0) break;  // the flush fit: done
      out_.resize(out_.size() * 2);
    }
    if (produced >= 4 && std::memcmp(out_.data() + produced - 4, "\x00\x00\xff\xff", 4) == 0) {
      produced -= 4;
    }
    return std::string_view(out_.data(), produced);
  }

  /// Inflates one message into this codec's own reused buffer and answers a view
  /// of it. The next decode on this codec overwrites that buffer, so the caller
  /// must be done with the view first - the echo read path copies it into the
  /// transport batch before it ever reads again. This is what removes the
  /// per-message malloc the owning `Decompress()` still pays.
  ///
  /// Bounded by |max_output|: the wire size says nothing about the decoded size,
  /// so the bomb guard has to live here.
  Result<std::string_view> DecompressView(std::string_view input, std::size_t max_output) {
    if (!ready_ || compress_) return Error(UV_EINVAL);
    // The 4-byte sync tail is fed from a reused buffer rather than appended to a
    // fresh string: this keeps its capacity, so the per-message malloc and copy
    // of the whole input are gone.
    in_.assign(input.data(), input.size());
    in_.append("\x00\x00\xff\xff", 4);  // restore the tail the wire format strips
    stream_.next_in = reinterpret_cast<Bytef*>(in_.data());
    stream_.avail_in = static_cast<uInt>(in_.size());
    const std::size_t ceiling = max_output > (1u << 30) ? max_output : max_output + 1;
    // A 21-byte frame decoding to 4 KiB used to start at 256 bytes and grow
    // four times; start from the largest message this connection has seen.
    const std::size_t first =
        std::min<std::size_t>(ceiling, std::max<std::size_t>(decompress_hint_, 1024));
    if (plain_.size() < first) plain_.resize(first);
    std::size_t produced = 0;
    for (;;) {
      stream_.next_out = reinterpret_cast<Bytef*>(plain_.data()) + produced;
      stream_.avail_out = static_cast<uInt>(plain_.size() - produced);
      const int rc = inflate(&stream_, Z_NO_FLUSH);
      produced = plain_.size() - stream_.avail_out;
      if (produced > max_output) return Error(UV_EMSGSIZE);
      if (rc == Z_STREAM_END) break;
      if (rc != Z_OK && rc != Z_BUF_ERROR) return Error(UV_EIO);
      if (stream_.avail_out != 0 && stream_.avail_in == 0) break;  // drained
      if (produced >= plain_.size()) {
        if (plain_.size() >= ceiling) return Error(UV_EMSGSIZE);
        plain_.resize(std::min(ceiling, plain_.size() * 2));
      } else if (rc == Z_BUF_ERROR) {
        return Error(UV_EIO);  // no input, no output, nowhere to go
      }
    }
    plain_.resize(produced);
    if (produced > decompress_hint_ && produced <= (64u << 20)) decompress_hint_ = produced;
    return std::string_view(plain_.data(), produced);
  }

  /// Owning answer for the public read path: one copy of the view above.
  Result<std::string> Decompress(std::string_view input, std::size_t max_output) {
    auto view = DecompressView(input, max_output);
    if (!view) return Error(view.error());
    return std::string(*view);
  }

 private:
  z_stream stream_{};
  bool ready_ = false;
  bool compress_ = false;
  int level_ = 0;
  int window_bits_ = 0;
  int mem_level_ = 0;
  std::string out_;  // compressed frames, reused across messages
  std::string in_;   // wire bytes plus the restored sync tail, reused
  std::string plain_;  // decoded messages, reused; the view API points here
  std::size_t decompress_hint_ = 1024;  // largest message decoded so far
};

#else

/// Without zlib the extension simply cannot be negotiated; the stubs keep the
/// call sites unconditional.
class DeflateCodec {
 public:
  bool Ready() const noexcept { return false; }
  void Close() noexcept {}
  bool Start(bool, int, int, int) { return false; }
  bool Reset() noexcept { return false; }
  bool Prepare(bool, int, int, bool) { return false; }
  Result<std::string_view> Compress(std::string_view) { return Error(UV_ENOTSUP); }
  Result<std::string_view> DecompressView(std::string_view, std::size_t) { return Error(UV_ENOTSUP); }
  Result<std::string> Decompress(std::string_view, std::size_t) { return Error(UV_ENOTSUP); }
};

#endif  // UVPP_HAS_ZLIB

/// The one extension token this layer knows.
bool IsPerMessageDeflate(std::string_view entry) {
  const std::string_view token = http::Trim(entry.substr(0, entry.find(';')));
  return http::IEquals(token, "permessage-deflate");
}

/// True when |extension| (an `Sec-WebSocket-Extensions` value, possibly a list)
/// carries a `permessage-deflate` entry whose `server_max_window_bits`, if any, we
/// can honour. We only do 15-bit windows, so anything else is declined rather than
/// silently ignored - a peer that asked for a smaller window and got 15 would be
/// entitled to drop the connection.
bool OffersPerMessageDeflate(std::string_view extension, bool* peer_server_no_takeover,
                            bool* peer_client_no_takeover) {
  std::string_view rest = extension;
  while (!rest.empty()) {
    const std::size_t comma = rest.find(',');
    const std::string_view entry = rest.substr(0, comma);
    rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
    if (!IsPerMessageDeflate(entry)) continue;
    bool ok = true;
    std::string_view params = entry.substr(entry.find(';') == std::string_view::npos
                                               ? entry.size()
                                               : entry.find(';') + 1);
    while (!params.empty()) {
      const std::size_t semi = params.find(';');
      const std::string_view param = http::Trim(params.substr(0, semi));
      params = semi == std::string_view::npos ? std::string_view{} : params.substr(semi + 1);
      if (param.empty()) continue;
      const std::size_t equals = param.find('=');
      const std::string_view name = http::Trim(param.substr(0, equals));
      const std::string_view value =
          equals == std::string_view::npos ? std::string_view{} : http::Trim(param.substr(equals + 1));
      if (http::IEquals(name, "server_max_window_bits") ||
          http::IEquals(name, "client_max_window_bits")) {
        // An empty value is the client saying "pick one"; we pick 15.
        if (!value.empty() && value != "15") ok = false;
      } else if (http::IEquals(name, "server_no_context_takeover")) {
        *peer_server_no_takeover = true;
      } else if (http::IEquals(name, "client_no_context_takeover")) {
        *peer_client_no_takeover = true;
      }
      // Unknown parameters are ignored, as RFC 7692 requires.
    }
    if (ok) return true;
  }
  return false;
}

/// `permessage-deflate; server_no_context_takeover; client_no_context_takeover`.
std::string DeflateExtensionHeader(bool no_context_takeover) {
  std::string value = "permessage-deflate";
  if (no_context_takeover) value += "; server_no_context_takeover; client_no_context_takeover";
  return value;
}

}  // namespace

struct Connection::Impl {
  ~Impl() {
    if (heartbeat && heartbeat->cancel) heartbeat->cancel->Cancel();
  }
  struct FrameHeader {
    bool fin = true;
    /// Reserved bits, raw (bit 2 is RSV1). Only permessage-deflate may use one.
    unsigned char rsv = 0;
    Opcode opcode = Opcode::kText;
    std::uint64_t length = 0;
    bool masked = false;
    unsigned char mask[4] = {0, 0, 0, 0};
  };

  std::shared_ptr<Stream> stream;
  bool is_client = false;
  Options options;
  std::string subprotocol;
  /// Bytes arrive here and are consumed by advancing |read_pos|: erasing the
  /// consumed prefix on every frame moved the tail on every read (the header is
  /// 2 bytes, so a 64 KiB message paid ~n^2 memmove). The prefix is reclaimed
  /// when it is both large and the majority of the buffer.
  std::string buffer;
  std::size_t read_pos = 0;
  /// The chunk just read, borrowed instead of appended when it holds a whole
  /// frame and nothing is buffered. Saves one copy per message: the parser reads
  /// the bytes where libuv put them.
  std::string_view chunk_;
  std::size_t chunk_pos_ = 0;
  bool in_chunk_ = false;

  const char* Src() const { return in_chunk_ ? chunk_.data() : buffer.data(); }
  std::size_t SrcSize() const { return in_chunk_ ? chunk_.size() : buffer.size(); }
  std::size_t SrcPos() const { return in_chunk_ ? chunk_pos_ : read_pos; }
  void SetSrcPos(std::size_t at) { if (in_chunk_) { chunk_pos_ = at; } else { read_pos = at; } }
  std::size_t SrcAvail() const { return SrcSize() - SrcPos(); }

  /// Drops the borrowed chunk, copying what is left into `buffer`. Must run
  /// before anything appendable is needed, and before the next read: the view
  /// dies the moment libuv refills its buffer.
  void Consolidate() {
    if (!in_chunk_) return;
    if (chunk_pos_ < chunk_.size()) buffer.append(chunk_.data() + chunk_pos_, chunk_.size() - chunk_pos_);
    chunk_ = {};
    chunk_pos_ = 0;
    in_chunk_ = false;
  }

  void ConsumeAll() {
    if (in_chunk_ && chunk_pos_ >= chunk_.size()) {
      chunk_ = {};
      chunk_pos_ = 0;
      in_chunk_ = false;
    }
    if (read_pos >= buffer.size()) {
      buffer.clear();
      read_pos = 0;
    }
  }
  /// Backing store for `ReadMessageView` when the payload cannot be borrowed
  /// from `buffer` (compressed, fragmented, or split across reads).
  std::string borrow_backing;
  bool closed = false;
  bool close_sent = false;
  std::uint16_t close_code = 0;
  std::string close_reason;
  /// Serialises complete outgoing messages (W-33): two concurrent
  /// WriteMessage() calls never interleave their fragments. Control frames
  /// take the same lock per frame, so a Ping may legally land between two
  /// fragments of a message but never inside a frame.
  Mutex write_mutex;
  std::uint64_t created_ns = 0;
  std::size_t messages_delivered = 0;
  std::shared_ptr<HeartbeatState> heartbeat;

  // permessage-deflate state. `deflate` is true only when the handshake agreed.
  bool deflate = false;
  bool send_takeover = false;
  bool recv_takeover = false;
  DeflateCodec send_codec;
  DeflateCodec recv_codec;
  std::size_t deflate_min_bytes = 128;
  int deflate_level = 6;

  /// Compresses one outgoing message; on |out_compressed| == false the caller
  /// sends the payload as-is, without RSV1.
  Result<std::string_view> EncodeMessage(std::string_view payload, bool* out_compressed) {
    *out_compressed = false;
    if (!deflate || payload.size() < deflate_min_bytes) return payload;
    if (!send_codec.Prepare(true, deflate_level, 15, !send_takeover)) {
      return Error(UV_ENOTSUP);
    }
    Result<std::string_view> encoded = send_codec.Compress(payload);
    if (!encoded) return Error(encoded.error());
    if (encoded->size() >= payload.size()) return payload;  // deflate lost
    *out_compressed = true;
    return encoded;
  }

  Result<std::string> DecodeMessage(std::string_view payload, std::size_t max_output) {
    // The decoder's window is the negotiated ceiling (15 by default): a stream
    // the peer compressed with a smaller window still decodes here, so this side
    // has nothing to adapt.
    if (!recv_codec.Prepare(false, 0, 15, !recv_takeover)) return Error(UV_ENOTSUP);
    return recv_codec.Decompress(payload, max_output);
  }

  /// Same decode, answered as a view into the codec's reused buffer. Valid until
  /// the next decode on this connection, which the sequential echo loop never
  /// does before it has written this message out.
  Result<std::string_view> DecodeMessageView(std::string_view payload, std::size_t max_output) {
    if (!recv_codec.Prepare(false, 0, 15, !recv_takeover)) return Error(UV_ENOTSUP);
    return recv_codec.DecompressView(payload, max_output);
  }

  Task<Result<bool>> Fill(CancelToken token) {
    // A live view cannot survive a read: libuv refills the buffer it points at.
    Consolidate();
    // Reclaim the consumed prefix first, then read straight into the tail: no
    // intermediate `std::string` per chunk.
    if (read_pos != 0 && read_pos >= 64 * 1024) {
      buffer.erase(0, read_pos);
      read_pos = 0;
    }
    // Uncork before parking: everything the echo already appended for this read
    // event goes out now, in the same libuv callback. uWS does exactly this with
    // cork()/uncork() around its on_data; deferring to a uv_check (plaintext) or a
    // zero-delay timer (TLS) costs a handle start/stop plus a loop phase per read
    // event, and on this box a timer also refreshes the loop clock.
    (void)stream->FlushBatchNow();
    if (buffer.empty() && read_pos == 0) {
      auto viewed = co_await stream->ReadBorrowed(token);
      if (!viewed) {
        if (viewed.error() == UV_EOF) co_return false;
        co_return Error(viewed.error());
      }
      if (!viewed->empty()) {
        if (WholeFrameInSource(viewed->data(), viewed->size())) {
          chunk_ = *viewed;
          chunk_pos_ = 0;
          in_chunk_ = true;
        } else {
          // A split frame needs a source it can grow: fall back to the buffer.
          buffer.assign(viewed->data(), viewed->size());
        }
        detail::ProfStats& prof = detail::ProfStatsRef();
        ++prof.fills;
        prof.read_bytes += viewed->size();
        co_return true;
      }
      co_return false;
    }
    const std::size_t before = buffer.size();
    auto appended = co_await stream->ReadInto(buffer, std::move(token));
    if (appended && *appended) {
      detail::ProfStats& prof = detail::ProfStatsRef();
      ++prof.fills;
      prof.read_bytes += buffer.size() - before;
    }
    if (!appended) {
      if (appended.error() == UV_EOF) co_return false;
      co_return Error(appended.error());
    }
    // Cached loop time, not `uv_hrtime()`: this runs once per read event, and an
    // idle timeout only needs millisecond resolution. `uv_hrtime()` is a real
    // clock read (~25 ns through the vDSO on a normal Linux, but it is a syscall
    // in sandboxes where the vDSO fast path is refused - 4.2 us on the box these
    // numbers came from), while `uv_now()` is a load.
    if (heartbeat) {
      const uv_loop_t* loop = stream != nullptr ? stream->loop()->raw() : nullptr;
      heartbeat->last_rx_ns.store(loop != nullptr ? static_cast<std::uint64_t>(uv_now(loop)) * 1000000ULL
                                                  : uv_hrtime());
    }
    co_return buffer.size() != before;
  }

  Task<Result<void>> ReadExact(std::size_t size, std::string* out, CancelToken token) {
    Consolidate();
    while (buffer.size() - read_pos < size) {
      auto filled = co_await Fill(token);
      if (!filled) co_return Error(filled.error());
      if (!*filled) co_return Error(UV_EOF);
      Consolidate();
    }
    out->assign(buffer.data() + read_pos, size);
    read_pos += size;
    ConsumeAll();
    co_return Result<void>();
  }

  /// Synchronous fast path for `ReadMessageView`: one whole frame taken out of
  /// the buffer as a view, no allocation, no coroutine. False leaves the buffer
  /// untouched for the slow path to handle.
  bool TryTakeBorrowed(Result<BorrowedMessage>* out) {
    if (closed) return false;
    if (options.max_messages > 0 && messages_delivered >= options.max_messages) return false;
    detail::ProfStats& prof = detail::ProfStatsRef();
    detail::ProfSpan peek_span(&prof.peek);
    Opcode opcode = Opcode::kText;
    std::size_t offset = 0;
    std::size_t size = 0;
    unsigned char rsv = 0;
    if (!PeekWholeFrame(&opcode, &offset, &size, &rsv)) return false;
    // Our own buffer or libuv's read buffer: both writable, and the mask is
    // restored below, so unmasking in place is safe either way.
    char* const dst = const_cast<char*>(Src() + offset);
    unsigned char key[4] = {0, 0, 0, 0};
    if (!is_client) {
      std::memcpy(key, Src() + offset - 4, 4);
      UnmaskInPlace(dst, size, key, 0);
    }
    const auto restore_mask = [&] {
      // XOR is its own inverse: restoring the wire bytes leaves the buffer in a
      // state the slow path can read (and fail) exactly as before.
      if (!is_client) UnmaskInPlace(dst, size, key, 0);
    };
    if (rsv != 0) {
      // Compressed frame, whole in the buffer: inflate into the codec's reused
      // buffer and hand out a view of that. The slow path would run three
      // coroutines and malloc the decoded message per frame instead.
      if (!deflate || !recv_codec.Ready()) {
        restore_mask();
        return false;
      }
      peek_span.Stop();
      detail::ProfSpan decode_span(&prof.decode);
      Result<std::string_view> plain =
          DecodeMessageView(std::string_view(dst, size), options.max_message_bytes);
      restore_mask();
      decode_span.Stop();
      if (!plain) return false;  // the slow path reports the failure properly
      if (options.validate_utf8 && opcode == Opcode::kText && !ValidUtf8(*plain)) return false;
      SetSrcPos(offset + size);
      ConsumeAll();
      ++messages_delivered;
      ++prof.messages;
      *out = BorrowedMessage{opcode, *plain, true, true};
      return true;
    }
    if (options.validate_utf8 && opcode == Opcode::kText &&
        !ValidUtf8(std::string_view(dst, size))) {
      restore_mask();
      return false;
    }
    SetSrcPos(offset + size);
    ConsumeAll();
    ++messages_delivered;
    ++prof.messages;
    *out = BorrowedMessage{opcode, std::string_view(dst, size), true, true};
    return true;
  }

  /// Synchronous fast path for `WriteMessageFast`: one unfragmented frame that
  /// fits the transport's batch buffer. Split into two segments in the batch
  /// buffer exactly like the coroutine path, just without the frame.
  bool TryWriteFast(Opcode opcode, std::string_view payload, bool utf8_known_valid,
                    Result<void>* out) {
    if (IsControl(opcode)) return false;
    if (close_sent) return false;
    if (payload.size() > options.max_message_bytes) return false;
    if (opcode == Opcode::kText && !utf8_known_valid && options.validate_utf8 &&
        !ValidUtf8(payload)) {
      *out = Error(UV_EINVAL);
      return true;
    }
    if (is_client) return false;  // client frames are masked: keep that on the slow path
    // Coordinate with the coroutine writers before touching the shared codec or
    // the batch buffer: a contended lock simply falls back to the slow path,
    // which waits properly. Encoder in, nothing out: the codec buffer is
    // impl-owned, and this is a synchronous span with no suspension in it.
    bool locked = false;
    if (deflate && payload.size() >= deflate_min_bytes) {
      if (!write_mutex.TryLock()) return false;
      locked = true;
    }
    const auto unlock = [&] {
      if (locked) write_mutex.Unlock();
    };
    bool compressed = false;
    std::string_view body = payload;
    if (locked) {
      detail::ProfSpan encode_span(&detail::ProfStatsRef().encode);
      Result<std::string_view> encoded = EncodeMessage(payload, &compressed);
      if (!encoded) {
        unlock();
        return false;
      }
      if (compressed) body = *encoded;
    }
    detail::ProfSpan frame_span(&detail::ProfStatsRef().write);
    char header[14];
    std::size_t header_len = 0;
    header[header_len++] =
        static_cast<char>(0x80 | (compressed ? 0x40 : 0x00) | static_cast<std::uint8_t>(opcode));
    if (body.size() < 126) {
      header[header_len++] = static_cast<char>(static_cast<unsigned char>(body.size()));
    } else if (body.size() <= 0xffff) {
      header[header_len++] = static_cast<char>(126);
      header[header_len++] = static_cast<char>((body.size() >> 8) & 0xff);
      header[header_len++] = static_cast<char>(body.size() & 0xff);
    } else {
      header[header_len++] = static_cast<char>(127);
      for (int shift = 56; shift >= 0; shift -= 8) {
        header[header_len++] = static_cast<char>((body.size() >> shift) & 0xff);
      }
    }
    const std::string_view parts[2] = {std::string_view(header, header_len), body};
    const int appended = stream->TryAppendParts(std::span<const std::string_view>(parts, 2));
    unlock();
    if (appended < 0) return false;
    *out = Result<void>{};
    return true;
  }

  /// Whether one whole frame (header + payload) sits inside a byte range, judged
  /// exactly like `PeekFrameHead`, but reading from that range rather than from
  /// the buffer. Decides whether a freshly read chunk can be parsed in place.
  bool WholeFrameInSource(const char* data, std::size_t size) const {
    if (size < 2) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(data);
    const auto b0 = p[0];
    const auto b1 = p[1];
    if ((b0 & 0x80) == 0) return false;  // fragmented
    const unsigned char bits = static_cast<unsigned char>((b0 & 0x70) >> 4);
    if (bits != 0 && bits != 1) return false;
    const auto op = static_cast<Opcode>(b0 & 0x0f);
    if (op != Opcode::kText && op != Opcode::kBinary) return false;
    const bool masked = (b1 & 0x80) != 0;
    if (masked == is_client) return false;
    std::uint64_t length = b1 & 0x7f;
    std::size_t header = 2;
    if (length == 126) {
      if (size < 4) return false;
      length = (static_cast<std::uint64_t>(p[2]) << 8) | p[3];
      header = 4;
    } else if (length == 127) {
      if (size < 10) return false;
      length = 0;
      for (int i = 0; i < 8; ++i) length = (length << 8) | p[2 + i];
      header = 10;
    }
    if (masked) header += 4;
    if (length > options.max_message_bytes) return false;
    return size >= header + length;
  }

  /// True when the very next frame is already complete inside `buffer` and can
  /// be handed out without copying: unfragmented, uncompressed, a data frame,
  /// and its whole payload present. Reports where the payload starts and how
  /// long it is, without consuming anything.
  bool PeekFastFrame(Opcode* opcode, std::size_t* offset, std::size_t* size) const {
    unsigned char rsv = 0;
    if (!PeekWholeFrame(opcode, offset, size, &rsv)) return false;
    return rsv == 0;
  }

  /// The same peek, but reports the RSV bits instead of rejecting them so the
  /// compressed echo path can decode straight out of the read buffer. RSV1 on a
  /// data frame is the only legal use (permessage-deflate); anything else is left
  /// to the slow path, which fails it properly.
  bool PeekWholeFrame(Opcode* opcode, std::size_t* offset, std::size_t* size,
                      unsigned char* rsv) const {
    std::uint64_t length = 0;
    std::size_t header = 0;
    if (!PeekFrameHead(opcode, &header, &length, rsv)) return false;
    if (SrcAvail() < header + length) return false;
    *offset = SrcPos() + header;
    *size = static_cast<std::size_t>(length);
    return true;
  }

  /// The next frame's header, if this frame is one the fast path could ever take
  /// (unfragmented, legal RSV, a data frame, our direction, within the size cap).
  /// Reports where the payload starts and how long the header is, nothing more.
  bool PeekFrameHead(Opcode* opcode, std::size_t* header_out, std::uint64_t* length_out,
                     unsigned char* rsv) const {
    const std::size_t avail = SrcAvail();
    if (avail < 2) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(Src() + SrcPos());
    const auto b0 = p[0];
    const auto b1 = p[1];
    if ((b0 & 0x80) == 0) return false;   // fragmented
    const unsigned char bits = static_cast<unsigned char>((b0 & 0x70) >> 4);
    if (bits != 0 && bits != 1) return false;  // RSV2/RSV3 (or both) are illegal
    const auto op = static_cast<Opcode>(b0 & 0x0f);
    if (op != Opcode::kText && op != Opcode::kBinary) return false;
    const bool masked = (b1 & 0x80) != 0;
    if (masked == is_client) return false;  // wrong direction
    const std::uint64_t short_length = b1 & 0x7f;
    std::size_t header = 2;
    if (short_length == 126) {
      header += 2;
    } else if (short_length == 127) {
      header += 8;
    }
    if (masked) header += 4;
    if (avail < header) return false;
    std::uint64_t length = short_length;
    if (short_length == 126) {
      length = ReadBE(p + 2, 2);
      if (length < 126) return false;
    } else if (short_length == 127) {
      if ((p[2] & 0x80) != 0) return false;
      length = ReadBE(p + 2, 8);
      if (length <= 0xffff) return false;
    }
    if (length > options.max_message_bytes) return false;
    *opcode = op;
    *header_out = header;
    *length_out = length;
    *rsv = bits;
    return true;
  }

  /// True when the next frame is one the fast path could take once more bytes
  /// arrive: header parsed, payload still short. That is the case worth waiting
  /// for; fragmented, oversized or illegal frames must go to the generic path.
  bool AwaitingMorePayload() const {
    // Nothing buffered at all is also "wait for more": after draining the batch
    // the next frame starts at byte zero of the next read, and going through
    // ReadMessage() for it would pay a header string, a coroutine chain and a
    // payload allocation for a frame that is about to be handed out as a view.
    if (SrcAvail() < 2) return true;
    Opcode opcode = Opcode::kText;
    std::size_t header = 0;
    std::uint64_t length = 0;
    unsigned char rsv = 0;
    if (!PeekFrameHead(&opcode, &header, &length, &rsv)) return false;
    return SrcAvail() < header + length;
  }

  /// Zero-coroutine parse when the buffer already holds the whole frame header.
  /// One transport read normally delivers a whole batch of frames, so this is
  /// the common case; false with *err == 0 means "feed more bytes first".
  bool TryReadFrameHeader(FrameHeader* out, int* err) {
    const std::size_t avail = SrcAvail();
    if (avail < 2) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(Src() + SrcPos());
    const auto b0 = p[0];
    const auto b1 = p[1];
    FrameHeader header;
    header.fin = (b0 & 0x80) != 0;
    header.rsv = static_cast<unsigned char>((b0 & 0x70) >> 4);  // validated by ReadMessage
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
        *err = UV_EPROTO;
        return false;
    }
    header.masked = (b1 & 0x80) != 0;
    if (header.masked == is_client) {  // wrong direction
      *err = UV_EPROTO;
      return false;
    }

    const std::uint64_t short_length = b1 & 0x7f;
    std::size_t offset = 2;
    if (short_length == 126) {
      offset = 4;
    } else if (short_length == 127) {
      offset = 10;
    }
    if (header.masked) offset += 4;
    if (avail < offset) return false;  // header spans more than one read

    std::size_t used = 2;
    if (short_length == 126) {
      header.length = ReadBE(p + 2, 2);
      if (header.length < 126) {  // not minimal
        *err = UV_EPROTO;
        return false;
      }
      used = 4;
    } else if (short_length == 127) {
      if ((p[2] & 0x80) != 0) {  // top bit must be 0
        *err = UV_EPROTO;
        return false;
      }
      header.length = ReadBE(p + 2, 8);
      if (header.length <= 0xffff) {
        *err = UV_EPROTO;
        return false;
      }
      used = 10;
    } else {
      header.length = short_length;
    }

    if (IsControl(header.opcode)) {
      if (!header.fin || header.length > 125) {
        *err = UV_EPROTO;
        return false;
      }
    }

    if (header.masked) {
      std::memcpy(header.mask, p + used, 4);
      used += 4;
    }
    SetSrcPos(SrcPos() + used);
    ConsumeAll();
    *out = header;
    return true;
  }

  Task<Result<FrameHeader>> ReadFrameHeader(CancelToken token) {
    std::string raw;
    auto two = co_await ReadExact(2, &raw, token);
    if (!two) co_return Error(two.error());

    const auto b0 = static_cast<unsigned char>(raw[0]);
    const auto b1 = static_cast<unsigned char>(raw[1]);
    FrameHeader header;
    header.fin = (b0 & 0x80) != 0;
    header.rsv = static_cast<unsigned char>((b0 & 0x70) >> 4);  // validated by ReadMessage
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

  /// Reads one frame payload. When `utf8` is non-null every byte is fed to the
  /// incremental decoder as soon as it arrives from the transport, so an
  /// invalid sequence in the middle of a still-arriving frame fails the
  /// connection without waiting for the frame (or message) to finish.
  /// Appends one frame's payload to `out`. Fragmented messages therefore
  /// accumulate in the message itself, so a single-frame message costs exactly
  /// one allocation and one copy: the previous shape read into a local string
  /// and then did `message.payload += local`, a second malloc and a second copy
  /// per message for nothing (bench allocated 2.0x per message because of it).
  Task<Result<void>> ReadPayload(const FrameHeader& header, std::string* out, CancelToken token,
                                 Utf8Stream* utf8 = nullptr) {
    const std::size_t size = static_cast<std::size_t>(header.length);
    if (size == 0) co_return Result<void>();
    const std::size_t base = out->size();
    out->reserve(base + size);
    std::size_t offset = 0;
    while (offset < size) {
      Consolidate();
      if (buffer.size() == read_pos) {
        auto filled = co_await Fill(token);
        if (!filled) co_return Error(filled.error());
        if (!*filled) co_return Error(UV_EOF);
        Consolidate();
      }
      const std::size_t take = std::min(buffer.size() - read_pos, size - offset);
      out->append(buffer.data() + read_pos, take);
      read_pos += take;
      char* const dst = out->data() + base + offset;
      if (header.masked) UnmaskInPlace(dst, take, header.mask, offset);
      if (utf8 != nullptr && !utf8->Feed(std::string_view(dst, take))) co_return Error(UV_EPROTO);
      offset += take;
    }
    ConsumeAll();
    co_return Result<void>();
  }

  Task<Result<void>> WriteFrame(Opcode opcode, std::string_view payload, CancelToken token,
                                bool rsv1 = false, bool fin = true) {
    if (close_sent && opcode != Opcode::kClose) co_return Error(UV_EPIPE);

    // 14 bytes on the stack instead of a std::string: the header never leaves
    // this frame, and a string here meant a constructor and a destructor per
    // message on the hottest path in the library.
    char header[14];
    std::size_t header_len = 0;
    header[header_len++] = static_cast<char>((fin ? 0x80 : 0x00) | (rsv1 ? 0x40 : 0x00) |
                                             static_cast<std::uint8_t>(opcode));
    const bool mask = is_client;
    const unsigned char mask_bit = mask ? 0x80 : 0x00;
    if (payload.size() < 126) {
      header[header_len++] = static_cast<char>(mask_bit | static_cast<unsigned char>(payload.size()));
    } else if (payload.size() <= 0xffff) {
      header[header_len++] = static_cast<char>(mask_bit | 126);
      header[header_len++] = static_cast<char>((payload.size() >> 8) & 0xff);
      header[header_len++] = static_cast<char>(payload.size() & 0xff);
    } else {
      header[header_len++] = static_cast<char>(mask_bit | 127);
      for (int shift = 56; shift >= 0; shift -= 8) {
        header[header_len++] = static_cast<char>((payload.size() >> shift) & 0xff);
      }
    }

    std::string masked;
    if (mask) {
      unsigned char key[4];
      FillRandom(key, 4);
      std::memcpy(header + header_len, key, 4);
      header_len += 4;
      masked.assign(payload);
      UnmaskInPlace(masked.data(), masked.size(), key, 0);
    }

    const std::string_view parts[2] = {std::string_view(header, header_len),
                                       mask ? std::string_view(masked) : payload};
    // One synchronous append when the transport has a batch buffer: the whole
    // frame then costs zero coroutine frames. Falls through to the suspending
    // path for a large payload, a full batch, or a transport without one.
    const int appended = stream->TryAppendParts(std::span<const std::string_view>(parts, 2));
    if (appended >= 0) co_return Result<void>();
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
    auto locked = co_await write_mutex.Lock();
    if (!locked) co_return;
    auto ignored = co_await WriteFrame(Opcode::kClose, payload, {});
    (void)ignored;
    write_mutex.Unlock();
    co_return;
  }

  /// Answers a protocol violation with a code-only close frame (no reason string:
  /// the code is the contract, and the peer has no use for our wording) and then
  /// reports the error.
  Task<Result<Message>> Fail(int code, std::uint16_t close_code) {
    co_await WriteCloseQuiet(close_code, {});
    co_return Error(code);
  }
  /// Same as `Fail` for callers that do not return a `Message`.
  Task<Result<void>> FailVoid(int code, std::uint16_t close_code) {
    co_await WriteCloseQuiet(close_code, {});
    co_return Error(code);
  }
};

Connection::Connection() : impl_(std::make_unique<Impl>()) {}
Connection::~Connection() = default;

bool DeflateAvailable() noexcept {
#if defined(UVPP_HAS_ZLIB)
  return true;
#else
  return false;
#endif
}

std::shared_ptr<Connection> Connection::Create(std::shared_ptr<Stream> stream, bool is_client,
                                               Options options, std::string leftover, int* error) {
  detail::WsNegotiated negotiated;
  negotiated.deflate = options.deflate.enabled && DeflateAvailable();
  negotiated.send_takeover = !options.deflate.no_context_takeover;
  negotiated.recv_takeover = !options.deflate.no_context_takeover;
  return Create(std::move(stream), is_client, std::move(options), std::move(leftover), negotiated,
                error);
}

std::shared_ptr<Connection> Connection::Create(std::shared_ptr<Stream> stream, bool is_client,
                                               Options options, std::string leftover,
                                               const detail::WsNegotiated& negotiated, int* error) {
  if (stream == nullptr || options.max_message_bytes == 0) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  auto connection = std::shared_ptr<Connection>(new Connection());
  connection->impl_->stream = std::move(stream);
  connection->impl_->is_client = is_client;
  connection->impl_->deflate = negotiated.deflate;
  connection->impl_->send_takeover = negotiated.send_takeover;
  connection->impl_->recv_takeover = negotiated.recv_takeover;
  connection->impl_->subprotocol = negotiated.subprotocol;
  connection->impl_->deflate_min_bytes = options.deflate.min_bytes;
  const int level = options.deflate.level;
  connection->impl_->deflate_level = level < 1 ? 1 : (level > 9 ? 9 : level);
  connection->impl_->options = std::move(options);
  connection->impl_->buffer = std::move(leftover);
  connection->impl_->read_pos = 0;
  connection->impl_->chunk_ = {};
  connection->impl_->chunk_pos_ = 0;
  connection->impl_->in_chunk_ = false;
  connection->impl_->created_ns = uv_hrtime();
  const Options& opts = connection->impl_->options;
  if (opts.heartbeat_interval.count() > 0 || opts.heartbeat_timeout.count() > 0) {
    auto hb = std::make_shared<HeartbeatState>();
    hb->cancel = std::make_shared<CancelSource>(connection->impl_->stream->loop());
    hb->last_rx_ns.store(uv_hrtime());
    hb->interval = opts.heartbeat_interval;
    hb->timeout = opts.heartbeat_timeout;
    hb->on_timeout = opts.on_heartbeat_timeout;
    connection->impl_->heartbeat = hb;
    std::weak_ptr<Connection> weak = connection;
    (void)Spawn(connection->impl_->stream->loop(), HeartbeatPump(weak, hb));
  }
  if (error != nullptr) *error = 0;
  return connection;
}

std::shared_ptr<Stream> Connection::stream() const { return impl_->stream; }

bool Connection::is_client() const { return impl_->is_client; }

bool Connection::closed() const { return impl_->closed; }

bool Connection::deflate_active() const { return impl_->deflate; }

const std::string& Connection::subprotocol() const { return impl_->subprotocol; }

std::uint16_t Connection::close_code() const { return impl_->close_code; }

std::string Connection::close_reason() const { return impl_->close_reason; }

Task<Result<Message>> Connection::ReadMessage(CancelToken token) {
  if (impl_->closed) co_return Error(UV_EOF);

  // Connection lifecycle limits (W-41).
  if (impl_->options.max_messages > 0 &&
      impl_->messages_delivered >= impl_->options.max_messages) {
    co_return co_await impl_->Fail(UV_EPERM, 1008);
  }
  std::unique_ptr<Deadline> lifetime;
  CancelToken read_token = token;
  if (impl_->options.max_lifetime.count() > 0) {
    const std::uint64_t limit_ns =
        static_cast<std::uint64_t>(impl_->options.max_lifetime.count()) * 1'000'000ULL;
    const std::uint64_t now = uv_hrtime();
    if (now >= impl_->created_ns && now - impl_->created_ns >= limit_ns) {
      co_return co_await impl_->Fail(UV_ETIMEDOUT, 1001);
    }
    const std::uint64_t remaining_ns = limit_ns - (now - impl_->created_ns);
    lifetime = std::make_unique<Deadline>(impl_->stream->loop(),
                                          std::chrono::milliseconds((remaining_ns + 999'999ULL) / 1'000'000ULL),
                                          token);
    read_token = lifetime->Token();
  }

  bool started = false;
  bool compressed = false;
  Message message;
  Utf8Stream utf8;

  for (;;) {
    Impl::FrameHeader hdr;
    int hdr_err = 0;
    if (!impl_->TryReadFrameHeader(&hdr, &hdr_err)) {
      if (hdr_err != 0) co_return co_await impl_->Fail(hdr_err, 1002);
      auto hdr_result = co_await impl_->ReadFrameHeader(read_token);
      if (!hdr_result) {
        if (hdr_result.error() == UV_EPROTO) {
          co_return co_await impl_->Fail(UV_EPROTO, 1002);
        }
        if (lifetime && lifetime->expired()) {
          co_return co_await impl_->Fail(UV_ETIMEDOUT, 1001);
        }
        if (hdr_result.error() == UV_EOF || hdr_result.error() != UV_ECANCELED) {
          // Transport died without a close frame: the application-visible
          // status is 1006 (W-19), never a clean closure.
          if (!impl_->close_sent && impl_->close_code == 0) impl_->close_code = 1006;
          impl_->closed = true;
        }
        co_return Error(hdr_result.error());
      }
      hdr = *hdr_result;
    }

    if (hdr.rsv != 0) {
      // RSV1 means "this message is deflated" and may only appear on the first
      // frame of a data message that was negotiated for it. Everything else is a
      // protocol error, not something to guess about.
      if (hdr.rsv != 0x4 || !impl_->deflate || IsControl(hdr.opcode) || started) {
        co_return co_await impl_->Fail(UV_EPROTO, 1002);
      }
      compressed = true;
    }

    if (IsControl(hdr.opcode)) {
      std::string payload;
      auto read = co_await impl_->ReadPayload(hdr, &payload, read_token);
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
          auto ignored = co_await impl_->WriteFrame(Opcode::kPong, payload, read_token);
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

    // Bounded on the wire *and* (after inflation) on the message, so a 1 KB
    // compressed bomb cannot expand past the same limit.
    if (message.payload.size() + hdr.length > impl_->options.max_message_bytes) {
      co_return co_await impl_->Fail(UV_EMSGSIZE, 1009);
    }

    const bool check_utf8 =
        impl_->options.validate_utf8 && !compressed && message.opcode == Opcode::kText;
    auto read = co_await impl_->ReadPayload(hdr, &message.payload, read_token,
                                           check_utf8 ? &utf8 : nullptr);
    if (!read) {
      // UV_EPROTO from ReadPayload is the incremental UTF-8 decoder saying the
      // bytes already received cannot be valid: fail fast with 1007.
      if (check_utf8 && read.error() == UV_EPROTO) {
        co_return co_await impl_->Fail(UV_EPROTO, 1007);
      }
      co_return Error(read.error());
    }

    if (!hdr.fin) continue;

    if (compressed) {
      Result<std::string> plain = impl_->DecodeMessage(message.payload, impl_->options.max_message_bytes);
      if (!plain) {
        if (plain.error() == UV_EMSGSIZE) co_return co_await impl_->Fail(UV_EMSGSIZE, 1009);
        co_return co_await impl_->Fail(UV_EPROTO, 1007);
      }
      message.payload = std::move(*plain);
    }

    if (message.opcode == Opcode::kText && impl_->options.validate_utf8) {
      if (compressed ? !ValidUtf8(message.payload) : !utf8.Complete()) {
        co_return co_await impl_->Fail(UV_EPROTO, 1007);
      }
    }
    ++impl_->messages_delivered;
    co_return message;
  }
}

bool ReadViewOp::await_ready() {
  Result<BorrowedMessage> taken{Error(UV_EAGAIN)};
  fast = self->impl_->TryTakeBorrowed(&taken);
  if (fast) ready_result = std::move(taken);
  return fast;
}

std::coroutine_handle<> ReadViewOp::await_suspend(std::coroutine_handle<> awaiting) {
  slow = self->ReadMessageViewSlow(token);
  return slow.await_suspend(awaiting);  // symmetric transfer into the slow path
}

Result<BorrowedMessage> ReadViewOp::await_resume() {
  if (fast) return std::move(*ready_result);
  return slow.await_resume();
}

bool WriteOp::await_ready() {
  Result<void> taken{Error(UV_EAGAIN)};
  fast = self->impl_->TryWriteFast(opcode, payload, trust_utf8, &taken);
  if (fast) ready_result = std::move(taken);
  return fast;
}

std::coroutine_handle<> WriteOp::await_suspend(std::coroutine_handle<> awaiting) {
  slow = self->WriteMessageImpl(opcode, payload, token, trust_utf8);
  return slow.await_suspend(awaiting);
}

Result<void> WriteOp::await_resume() {
  if (fast) return std::move(*ready_result);
  return slow.await_resume();
}

ReadViewOp Connection::ReadMessageView(CancelToken token) {
  return ReadViewOp{this, std::move(token), {}, {}, false};
}

WriteOp Connection::WriteMessageFast(Opcode opcode, std::string_view payload, CancelToken token) {
  return WriteOp{this, opcode, payload, false, std::move(token), {}, {}, false};
}

WriteOp Connection::WriteMessageFast(const BorrowedMessage& message, CancelToken token) {
  return WriteOp{this, message.opcode, message.payload, message.utf8_validated, std::move(token),
                 {}, {}, false};
}

Task<Result<BorrowedMessage>> Connection::ReadMessageViewSlow(CancelToken token) {
  if (impl_->closed) co_return Error(UV_EOF);
  const CancelToken wait_token = token;
  if (impl_->options.max_messages > 0 &&
      impl_->messages_delivered >= impl_->options.max_messages) {
    auto failed = co_await impl_->FailVoid(UV_EPERM, 1008);
    co_return Error(failed.error());
  }

  // Fast path, retried after every read. A frame split across two transport
  // reads is the common case at 64 B (one read carries ~2.5 frames, so the last
  // frame is usually short), and sending it through ReadMessage() cost a chain
  // of coroutines plus a malloc for the assembled payload. Waiting for the tail
  // of the same frame and peeking again keeps it on the zero-allocation path:
  // the read buffer already holds the prefix, and the view is taken in place.
  for (;;) {
    Result<BorrowedMessage> taken{Error(UV_EAGAIN)};
    if (impl_->TryTakeBorrowed(&taken)) co_return std::move(taken);
    if (!impl_->AwaitingMorePayload()) break;
    auto filled = co_await impl_->Fill(wait_token);
    if (!filled) co_return Error(filled.error());
    if (!*filled) co_return Error(UV_EOF);
  }

  // Everything else keeps the owned path: fragmented frames, control frames, or
  // a frame the fast path rejected (bad UTF-8, illegal RSV, oversized).
  auto owned = co_await ReadMessage(std::move(token));
  if (!owned) co_return Error(owned.error());
  impl_->borrow_backing = std::move(owned->payload);
  // The compressed path validated the decoded bytes above.
  co_return BorrowedMessage{owned->opcode, std::string_view(impl_->borrow_backing), true, true};
}

Task<Result<void>> Connection::WriteMessage(Opcode opcode, std::string_view payload,
                                            CancelToken token) {
  co_return co_await WriteMessageImpl(opcode, payload, std::move(token), false);
}

Task<Result<void>> Connection::WriteMessageImpl(Opcode opcode, std::string_view payload,
                                                CancelToken token, bool utf8_known_valid) {
  if (IsControl(opcode)) co_return Error(UV_EINVAL);
  if (impl_->close_sent) co_return Error(UV_EPIPE);
  if (payload.size() > impl_->options.max_message_bytes) co_return Error(UV_EMSGSIZE);
  if (opcode == Opcode::kText && !utf8_known_valid && impl_->options.validate_utf8 &&
      !ValidUtf8(payload)) {
    co_return Error(UV_EINVAL);
  }
  // With no permessage-deflate - or a payload below the threshold - the frame is
  // the caller's bytes unchanged, so send the view. EncodeMessage used to answer
  // `std::string(payload)` in that case, which cost a malloc and a full copy per
  // message for a frame the transport was going to copy anyway.
  if (!impl_->write_mutex.TryLock()) {
    auto locked = co_await impl_->write_mutex.Lock(token);
    if (!locked) co_return Error(locked.error());
  }
  // Encoding happens under the write lock: the compressed bytes live in the
  // codec's own reused buffer, and a second writer must not encode into it while
  // this one is suspended in WriteFrame. Same ordering as the frame itself, so
  // the lock is held for the encode it already had to hold for the write.
  bool compressed = false;
  std::string_view outgoing = payload;
  if (impl_->deflate && payload.size() >= impl_->deflate_min_bytes) {
    Result<std::string_view> encoded = impl_->EncodeMessage(payload, &compressed);
    if (!encoded) {
      impl_->write_mutex.Unlock();
      co_return Error(encoded.error());
    }
    if (compressed) outgoing = *encoded;
  }
  const std::size_t fragment = impl_->options.send_fragment_bytes;
  if (fragment == 0 || outgoing.size() <= fragment) {
    auto written = co_await impl_->WriteFrame(opcode, outgoing, token, compressed);
    impl_->write_mutex.Unlock();
    co_return written;
  }
  const std::string_view all = outgoing;
  std::size_t offset = 0;
  bool first = true;
  while (offset < all.size()) {
    const std::size_t take = std::min(fragment, all.size() - offset);
    const bool fin = offset + take >= all.size();
    auto written = co_await impl_->WriteFrame(first ? opcode : Opcode::kContinuation,
                                              all.substr(offset, take), token,
                                              first && compressed, fin);
    if (!written) {
      impl_->write_mutex.Unlock();
      co_return written;
    }
    offset += take;
    first = false;
  }
  impl_->write_mutex.Unlock();
  co_return Result<void>();
}

Task<Result<void>> Connection::Ping(std::string_view payload, CancelToken token) {
  if (payload.size() > 125) co_return Error(UV_EINVAL);
  if (!impl_->write_mutex.TryLock()) {
    auto locked = co_await impl_->write_mutex.Lock(token);
    if (!locked) co_return Error(locked.error());
  }
  auto written = co_await impl_->WriteFrame(Opcode::kPing, payload, token);
  impl_->write_mutex.Unlock();
  co_return written;
}

Task<Result<void>> Connection::Pong(std::string_view payload, CancelToken token) {
  if (payload.size() > 125) co_return Error(UV_EINVAL);
  if (!impl_->write_mutex.TryLock()) {
    auto locked = co_await impl_->write_mutex.Lock(token);
    if (!locked) co_return Error(locked.error());
  }
  auto written = co_await impl_->WriteFrame(Opcode::kPong, payload, token);
  impl_->write_mutex.Unlock();
  co_return written;
}

Task<Result<void>> Connection::WriteClose(std::uint16_t code, std::string_view reason,
                                          CancelToken token) {
  if (impl_->close_sent) co_return Result<void>();
  if (code != 0 && !ValidCloseCode(code)) co_return Error(UV_EINVAL);
  if (reason.size() > 123) co_return Error(UV_EINVAL);
  if (!impl_->write_mutex.TryLock()) {
    auto locked = co_await impl_->write_mutex.Lock(token);
    if (!locked) co_return Error(locked.error());
  }
  impl_->close_sent = true;
  impl_->closed = true;
  std::string payload;
  if (code != 0) {
    AppendBE16(&payload, code);
    payload.append(reason);
  }
  auto written = co_await impl_->WriteFrame(Opcode::kClose, payload, token);
  impl_->write_mutex.Unlock();
  co_return written;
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

// --- owning inputs, kept out of the coroutine frame ------------------------
//
// Resumed coroutines on GCC 11 mis-handle class-type parameters: a reference
// parameter gets aliased with a local derived from it and the parameter copy is
// destroyed twice, which shows up as a double free of a std::string buffer the
// moment the frame dies. Pointers and shared_ptr parameters are fine, so the
// public coroutines below take only those and keep everything that owns memory
// in a heap object (docs/DESIGN.md, "Coroutine parameters").
namespace {

struct AcceptOp {
  AcceptOp(http::Connection& c, const http::Request& r, const Options& o, CancelToken t)
      : connection(&c), request(r), options(o), token(std::move(t)) {}

  http::Connection* connection;
  http::Request request;
  Options options;
  CancelToken token;
};

struct DialOp {
  DialOp(std::shared_ptr<Stream> s, const HandshakeOptions& h, const Options& o,
         std::shared_ptr<detail::DialInfo> i, CancelToken t)
      : stream(std::move(s)), handshake(h), options(o), info(std::move(i)), token(std::move(t)) {}

  std::shared_ptr<Stream> stream;
  HandshakeOptions handshake;
  Options options;
  std::shared_ptr<detail::DialInfo> info;
  CancelToken token;
};

Task<Result<std::shared_ptr<Connection>>> RunAccept(std::shared_ptr<AcceptOp> op) {
  http::Connection& http = *op->connection;
  const http::Request& request = op->request;
  const CancelToken& token = op->token;

  const std::string* upgrade = request.headers.Get("Upgrade");
  const std::string* connection = request.headers.Get("Connection");
  const std::string* version = request.headers.Get("Sec-WebSocket-Version");
  const std::string* key = request.headers.Get("Sec-WebSocket-Key");

  const char* problem = nullptr;
  bool forbidden_origin = false;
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

  if (problem == nullptr && !op->options.allowed_origins.empty()) {
    const std::string* origin = request.headers.Get("Origin");
    bool allowed = false;
    if (origin != nullptr) {
      const std::string_view value = http::Trim(*origin);
      for (const auto& entry : op->options.allowed_origins) {
        if (value == entry) {
          allowed = true;
          break;
        }
      }
    }
    if (!allowed) {
      problem = "origin not allowed";
      forbidden_origin = true;
    }
  }

  std::string chosen_subprotocol;
  if (problem == nullptr && !op->options.subprotocols.empty()) {
    const std::string* offered = request.headers.Get("Sec-WebSocket-Protocol");
    if (offered != nullptr) {
      const std::string_view all(*offered);
      std::size_t pos = 0;
      while (pos < all.size() && chosen_subprotocol.empty()) {
        const std::size_t comma = all.find(',', pos);
        const std::string_view token = http::Trim(
            all.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
        for (const auto& candidate : op->options.subprotocols) {
          if (token == candidate) {
            chosen_subprotocol = candidate;
            break;
          }
        }
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
      }
    }
    if (chosen_subprotocol.empty()) problem = "subprotocol not offered";
  }

  if (problem != nullptr) {
    if (op->options.on_reject) op->options.on_reject(problem);
    const bool forbidden = forbidden_origin;
    http::Response rejection;
    rejection.status = forbidden ? 403 : 400;
    rejection.headers.Set("Content-Type", "text/plain");
    rejection.headers.Set("Connection", "close");
    std::string body = "bad websocket handshake: ";
    body += problem;
    body += "\n";
    (void)co_await http.WriteResponse(rejection, body, token);
    co_return Error(forbidden ? UV_EPERM : UV_EPROTO);
  }

  http::Response switching;
  switching.status = 101;
  switching.headers.Set("Upgrade", "websocket");
  switching.headers.Set("Connection", "Upgrade");
  switching.headers.Set("Sec-WebSocket-Accept", AcceptKey(http::Trim(*key)));
  if (!chosen_subprotocol.empty()) {
    switching.headers.Set("Sec-WebSocket-Protocol", chosen_subprotocol);
  }

  detail::WsNegotiated negotiated;
  negotiated.subprotocol = chosen_subprotocol;
  if (op->options.deflate.enabled && DeflateAvailable()) {
    const std::string* extension = request.headers.Get("Sec-WebSocket-Extensions");
    bool peer_server_no_takeover = false;
    bool peer_client_no_takeover = false;
    if (extension != nullptr &&
        OffersPerMessageDeflate(*extension, &peer_server_no_takeover, &peer_client_no_takeover)) {
      negotiated.deflate = true;
      if (op->options.deflate.no_context_takeover) {
        // Our choice, and it binds the peer: both directions get a fresh context.
        negotiated.send_takeover = false;
        negotiated.recv_takeover = false;
        switching.headers.Set("Sec-WebSocket-Extensions",
                              DeflateExtensionHeader(true));
      } else {
        // We keep our send context; honour a peer that asked us not to.
        negotiated.send_takeover = !peer_server_no_takeover;
        negotiated.recv_takeover = !peer_client_no_takeover;
        switching.headers.Set("Sec-WebSocket-Extensions",
                              DeflateExtensionHeader(false));
      }
    }
  }

  UVPP_TRY_VOID(co_await http.WriteResponse(switching, {}, token));

  auto stream = http.stream();
  std::string leftover = http.TakeBuffered();
  co_return Connection::Create(std::move(stream), false, op->options, std::move(leftover),
                               negotiated, nullptr);
}

Task<Result<std::shared_ptr<Connection>>> RunDial(std::shared_ptr<DialOp> op) {
  std::shared_ptr<Stream>& stream = op->stream;
  HandshakeOptions& handshake = op->handshake;
  const CancelToken& token = op->token;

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
  if (op->options.deflate.enabled && DeflateAvailable() &&
      !request.headers.Has("Sec-WebSocket-Extensions")) {
    request.headers.Set("Sec-WebSocket-Extensions",
                        DeflateExtensionHeader(op->options.deflate.no_context_takeover));
  }
  for (const auto& header : handshake.headers) {
    request.headers.Set(header.first, header.second);
  }

  UVPP_TRY_VOID(co_await http->WriteRequest(request, {}, token));
  UVPP_TRY(response_result, co_await http->ReadResponse(false, token));
  const http::Response& response = *response_result;
  if (response.status != 101) {
    if (op->info) {
      op->info->http_status = response.status;
      if (const std::string* location = response.headers.Get("Location")) {
        op->info->location = *location;
      }
    }
    co_return Error(UV_EPROTO);
  }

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

  detail::WsNegotiated negotiated;
  if (const std::string* selected = response.headers.Get("Sec-WebSocket-Protocol")) {
    if (!handshake.subprotocol.empty()) {
      // The server must echo exactly the one subprotocol we offered; anything
      // else (missing, different) is a handshake failure, not a downgrade.
      if (http::Trim(*selected) != handshake.subprotocol) co_return Error(UV_EPROTO);
      negotiated.subprotocol = handshake.subprotocol;
    }
  } else if (!handshake.subprotocol.empty() && handshake.require_subprotocol) {
    co_return Error(UV_EPROTO);
  }
  if (const std::string* extension = response.headers.Get("Sec-WebSocket-Extensions")) {
    bool peer_server_no_takeover = false;
    bool peer_client_no_takeover = false;
    if (OffersPerMessageDeflate(*extension, &peer_server_no_takeover, &peer_client_no_takeover)) {
      // The server accepted; its parameters decide who keeps a context, and it may
      // have granted less than we asked for.
      negotiated.deflate = true;
      negotiated.send_takeover = !peer_client_no_takeover;
      negotiated.recv_takeover = !peer_server_no_takeover;
    }
  }

  std::string leftover = http->TakeBuffered();
  co_return Connection::Create(std::move(stream), true, op->options, std::move(leftover),
                               negotiated, nullptr);
}

}  // namespace

Task<Result<std::shared_ptr<Connection>>> Accept(http::Connection& http, const http::Request& request,
                                                 const Options& options, CancelToken token) {
  return RunAccept(std::make_shared<AcceptOp>(http, request, options, std::move(token)));
}

Task<Result<std::shared_ptr<Connection>>> Dial(std::shared_ptr<Stream> stream,
                                               const HandshakeOptions& handshake,
                                               const Options& options, CancelToken token) {
  return RunDial(std::make_shared<DialOp>(std::move(stream), handshake, options, nullptr,
                                          std::move(token)));
}

namespace detail {

Task<Result<std::shared_ptr<Connection>>> DialWithInfo(std::shared_ptr<Stream> stream,
                                                       const HandshakeOptions& handshake,
                                                       const Options& options,
                                                       std::shared_ptr<DialInfo> info,
                                                       CancelToken token) {
  return RunDial(std::make_shared<DialOp>(std::move(stream), handshake, options,
                                          std::move(info), std::move(token)));
}

}  // namespace detail

}  // namespace ws

}  // namespace uvpp
