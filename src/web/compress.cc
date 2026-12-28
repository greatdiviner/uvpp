// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/compress.h>

#include <uvpp/core/error.h>

#include <uv.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <utility>

#if defined(UVPP_HAS_ZLIB)
#include <zlib.h>
#endif

namespace uvpp {
namespace {

constexpr std::size_t kChunk = 64 * 1024;

std::string_view Trim(std::string_view text) noexcept {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
  return text;
}

std::string ToLower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

/// "0" | "1" | "0.5" | "1.000" -> thousandths. Anything else is 0.
int ParseQualityValue(std::string_view value) noexcept {
  if (value.empty() || value.size() > 5) return 0;
  int milli = 0;
  std::size_t i = 0;
  if (value[0] == '0' || value[0] == '1') {
    milli = (value[0] - '0') * 1000;
    i = 1;
  } else {
    return 0;
  }
  if (i < value.size()) {
    if (value[i] != '.') return 0;
    ++i;
    int scale = 100;
    int digits = 0;
    for (; i < value.size(); ++i) {
      if (value[i] < '0' || value[i] > '9') return 0;
      milli += (value[i] - '0') * scale;
      scale /= 10;
      ++digits;
    }
    if (digits == 0) return 0;
  }
  return milli > 1000 ? 1000 : milli;
}

/// `gzip;q=0.5` -> ("gzip", 500). A missing q means 1.0, a malformed q means 0.
/// Hand-parsed: this string comes off the wire.
std::pair<std::string_view, int> SplitQuality(std::string_view entry) noexcept {
  const std::size_t semicolon = entry.find(';');
  if (semicolon == std::string_view::npos) {
    return {Trim(entry), 1000};
  }
  const std::string_view token = Trim(entry.substr(0, semicolon));
  int quality = 1000;
  std::string_view params = entry.substr(semicolon + 1);
  while (!params.empty()) {
    const std::size_t comma = params.find(',');
    const std::string_view param = Trim(params.substr(0, comma));
    params = comma == std::string_view::npos ? std::string_view{} : params.substr(comma + 1);
    if (param.size() > 2 && (param[0] == 'q' || param[0] == 'Q') && param[1] == '=') {
      quality = ParseQualityValue(Trim(param.substr(2)));
    }
  }
  return {token, quality};
}

#if defined(UVPP_HAS_ZLIB)

/// One reusable zlib stream per thread.
///
/// deflateInit2 allocates and initialises the whole window/hash state - measured
/// at 27 us per call here against 5 us for deflateReset on a 1 KiB body, so a
/// server that compressed per request was paying 22 us of setup to save 1 KiB of
/// wire. nginx keeps one stream per worker for exactly this reason. Thread-local
/// is enough: compression here is synchronous, and a loop pool has one thread per
/// loop, so no two calls ever share a slot.
struct DeflateSlot {
  z_stream stream{};
  bool inited = false;
  int level = 0;
  int window_bits = 0;
  // A raw buffer, not a std::string: the destination is overwritten whole by
  // zlib, and growing a string would zero-fill every byte first (a ~1 KiB memset
  // per response, measured at ~0.1 us). Kept across calls so the response path
  // allocates nothing.
  std::unique_ptr<char[]> buf;
  std::size_t cap = 0;

  char* Ensure(std::size_t want) {
    if (cap < want) {
      buf = std::make_unique_for_overwrite<char[]>(want);
      cap = want;
    }
    return buf.get();
  }

  ~DeflateSlot() {
    if (inited) deflateEnd(&stream);
  }
};

DeflateSlot& Slot() {
  static thread_local DeflateSlot slot;
  return slot;
}

Result<std::string> Deflate(std::string_view input, int level, int window_bits, int* error) {
  DeflateSlot& slot = Slot();
  z_stream& stream = slot.stream;
  const int want_level = std::clamp(level, 1, 9);
  if (!slot.inited || slot.level != want_level || slot.window_bits != window_bits) {
    if (slot.inited) {
      deflateEnd(&stream);
      slot.inited = false;
      stream = z_stream{};
    }
    const int rc = deflateInit2(&stream, want_level, Z_DEFLATED, window_bits, 8,
                                Z_DEFAULT_STRATEGY);
    if (rc != Z_OK) {
      if (error != nullptr) *error = UV_ENOMEM;
      return Error(UV_ENOMEM);
    }
    slot.inited = true;
    slot.level = want_level;
    slot.window_bits = window_bits;
  } else if (deflateReset(&stream) != Z_OK) {
    // Full `deflateReset`, not `deflateResetKeep`: ResetKeep keeps the previous
    // response's window/hash history, so the next independent gzip stream can
    // emit distances into data the peer never saw (decompression fails) and its
    // length varies with whatever was compressed before (v5.18.1 regression).
    if (error != nullptr) *error = UV_EIO;
    return Error(UV_EIO);
  }
  // zlib's own bound: enough for the whole input plus framing overhead.
  const std::size_t bound =
      static_cast<std::size_t>(deflateBound(&stream, static_cast<uLong>(input.size()))) + 16;
  char* out = slot.Ensure(bound);
  std::size_t out_size = bound;
  stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
  stream.avail_in = static_cast<uInt>(input.size());
  std::size_t produced = 0;
  for (;;) {
    if (produced == out_size) {
      // Only reachable if zlib overshoots `deflateBound` (it should not); copy
      // before the old buffer is released, never after.
      const std::size_t grown = out_size * 2 + kChunk;
      auto bigger = std::make_unique_for_overwrite<char[]>(grown);
      if (produced != 0) std::memcpy(bigger.get(), out, produced);
      slot.buf = std::move(bigger);
      slot.cap = grown;
      out = slot.buf.get();
      out_size = grown;
    }
    stream.next_out = reinterpret_cast<Bytef*>(out + produced);
    stream.avail_out = static_cast<uInt>(out_size - produced);
    const int rc = deflate(&stream, Z_FINISH);
    produced = out_size - stream.avail_out;
    if (rc == Z_STREAM_END) break;
    if (rc != Z_OK && rc != Z_BUF_ERROR) {
      if (error != nullptr) *error = UV_EIO;
      return Error(UV_EIO);
    }
    if (stream.avail_out != 0 && rc == Z_BUF_ERROR) {
      if (error != nullptr) *error = UV_EIO;
      return Error(UV_EIO);
    }
  }
  // The caller gets its own string: the slot is reused by the next call.
  return std::string(out, produced);
}

/// window_bits < 0 means raw deflate; otherwise zlib (or gzip with +16) framing.
Result<std::string> Inflate(std::string_view input, int window_bits, std::size_t max_output,
                            int* error) {
  z_stream stream{};
  int rc = inflateInit2(&stream, window_bits);
  if (rc != Z_OK) {
    if (error != nullptr) *error = UV_ENOMEM;
    return Error(UV_ENOMEM);
  }
  std::string out;
  stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
  stream.avail_in = static_cast<uInt>(input.size());
  std::size_t produced = 0;
  for (;;) {
    if (produced == out.size()) {
      if (out.size() >= max_output) {
        inflateEnd(&stream);
        if (error != nullptr) *error = UV_EMSGSIZE;
        return Error(UV_EMSGSIZE);
      }
      out.resize(std::min(max_output, out.size() + kChunk));
    }
    stream.next_out = reinterpret_cast<Bytef*>(out.data() + produced);
    stream.avail_out = static_cast<uInt>(out.size() - produced);
    rc = inflate(&stream, Z_NO_FLUSH);
    produced = out.size() - stream.avail_out;
    if (rc == Z_STREAM_END) break;
    if (rc == Z_BUF_ERROR && stream.avail_in == 0) {
      // Truncated stream: the peer stopped early. Treat as corrupt.
      inflateEnd(&stream);
      if (error != nullptr) *error = UV_EIO;
      return Error(UV_EIO);
    }
    if (rc != Z_OK && rc != Z_BUF_ERROR) {
      inflateEnd(&stream);
      if (error != nullptr) {
        *error = rc == Z_MEM_ERROR ? UV_ENOMEM : UV_EIO;
      }
      return Error(rc == Z_MEM_ERROR ? UV_ENOMEM : UV_EIO);
    }
    if (produced == max_output && rc == Z_OK) {
      inflateEnd(&stream);
      if (error != nullptr) *error = UV_EMSGSIZE;
      return Error(UV_EMSGSIZE);
    }
  }
  // Trailing garbage after a complete stream is a framing error, not a body.
  if (stream.avail_in != 0) {
    inflateEnd(&stream);
    if (error != nullptr) *error = UV_EIO;
    return Error(UV_EIO);
  }
  inflateEnd(&stream);
  out.resize(produced);
  return out;
}

#endif  // UVPP_HAS_ZLIB

}  // namespace

const char* ContentCodecName(ContentCodec codec) noexcept {
  switch (codec) {
    case ContentCodec::kGzip:
      return "gzip";
    case ContentCodec::kDeflate:
      return "deflate";
    case ContentCodec::kIdentity:
      break;
  }
  return "identity";
}

bool ContentCodecFromName(std::string_view name, ContentCodec* out) noexcept {
  const std::string lowered = ToLower(Trim(name));
  ContentCodec codec = ContentCodec::kIdentity;
  if (lowered == "identity" || lowered.empty()) {
    codec = ContentCodec::kIdentity;
  } else if (lowered == "gzip" || lowered == "x-gzip") {
    codec = ContentCodec::kGzip;
  } else if (lowered == "deflate") {
    codec = ContentCodec::kDeflate;
  } else {
    return false;
  }
  if (out != nullptr) *out = codec;
  return true;
}

bool ContentCodecAvailable(ContentCodec codec) noexcept {
  switch (codec) {
    case ContentCodec::kIdentity:
      return true;
    case ContentCodec::kGzip:
    case ContentCodec::kDeflate:
#if defined(UVPP_HAS_ZLIB)
      return true;
#else
      return false;
#endif
  }
  return false;
}

std::string AdvertisedEncodings() {
  std::string out;
  for (ContentCodec codec : {ContentCodec::kGzip, ContentCodec::kDeflate}) {
    if (!ContentCodecAvailable(codec)) continue;
    if (!out.empty()) out += ", ";
    out += ContentCodecName(codec);
  }
  return out;
}

bool IsCompressedMediaType(std::string_view content_type) noexcept {
  if (content_type.empty()) return false;
  std::string_view type = Trim(content_type);
  const std::size_t semicolon = type.find(';');
  if (semicolon != std::string_view::npos) type = Trim(type.substr(0, semicolon));
  const std::string lowered = ToLower(type);
  static const char* const kAlreadyCompressed[] = {
      "image/",     "video/",       "audio/",       "application/zip",
      "application/gzip", "application/x-gzip", "application/x-bzip2",
      "application/x-xz", "application/zstd", "application/x-zstd",
      "application/brotli", "application/x-brotli", "application/pdf",
      "application/font-woff", "font/woff", "font/woff2", "application/x-7z-compressed",
      "application/x-rar-compressed", "application/x-compress",
  };
  for (const char* prefix : kAlreadyCompressed) {
    if (lowered.compare(0, std::char_traits<char>::length(prefix), prefix) == 0) return true;
  }
  return false;
}

std::size_t NegotiateEncoding(std::string_view accept_encoding,
                              std::span<ContentCodec> out) {
  // Client preference is a quality value; ties break on the server's own order
  // (gzip before raw deflate: same bytes-ish, far more interoperable), and only
  // then on the order the client wrote. `identity` is a floor: it is acceptable
  // by default, and an explicit `identity;q=1, gzip;q=0.5` really does mean "send
  // it plain".
  //
  // Nothing here allocates: the entry list is at most one per codec this build
  // can emit plus `*`, and a stack array covers that with room to spare.
  constexpr int kUnspecified = -1;
  constexpr std::size_t kMaxEntries = 8;
  struct Entry {
    ContentCodec codec;
    int quality;
    std::size_t order;
  };
  Entry entries[kMaxEntries];
  std::size_t entry_count = 0;
  int identity_quality = kUnspecified;
  int star_quality = kUnspecified;
  std::size_t order = 0;

  std::string_view rest = accept_encoding;
  while (!rest.empty()) {
    const std::size_t comma = rest.find(',');
    const std::string_view entry = rest.substr(0, comma);
    rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
    if (Trim(entry).empty()) continue;
    const auto [token, quality] = SplitQuality(entry);
    if (token == "*") {
      if (star_quality == kUnspecified) star_quality = quality;
      continue;
    }
    ContentCodec codec = ContentCodec::kIdentity;
    if (!ContentCodecFromName(token, &codec)) continue;
    if (codec == ContentCodec::kIdentity) {
      if (identity_quality == kUnspecified) identity_quality = quality;
      continue;
    }
    if (entry_count < kMaxEntries) entries[entry_count++] = {codec, quality, order++};
  }

  if (star_quality != kUnspecified) {
    for (ContentCodec codec : {ContentCodec::kGzip, ContentCodec::kDeflate}) {
      bool named = false;
      for (std::size_t i = 0; i < entry_count; ++i) {
        if (entries[i].codec == codec) { named = true; break; }
      }
      if (!named && entry_count < kMaxEntries) {
        entries[entry_count++] = {codec, star_quality, order++};
      }
    }
  }

  // Insertion sort: at most eight entries, and stable by construction (`order`
  // only grows), so equal keys never swap.
  const auto rank = [](ContentCodec codec) {
    switch (codec) {
      case ContentCodec::kGzip:
        return 0;
      case ContentCodec::kDeflate:
        return 1;
      case ContentCodec::kIdentity:
        break;
    }
    return 2;
  };
  const auto before = [&](const Entry& a, const Entry& b) {
    if (a.quality != b.quality) return a.quality > b.quality;
    if (rank(a.codec) != rank(b.codec)) return rank(a.codec) < rank(b.codec);
    return a.order < b.order;
  };
  for (std::size_t i = 1; i < entry_count; ++i) {
    const Entry key = entries[i];
    std::size_t j = i;
    while (j > 0 && before(key, entries[j - 1])) {
      entries[j] = entries[j - 1];
      --j;
    }
    entries[j] = key;
  }

  std::size_t written = 0;
  for (std::size_t i = 0; i < entry_count && written < out.size(); ++i) {
    const Entry& entry = entries[i];
    if (entry.quality <= 0) continue;                  // refused, explicitly or via "*;q=0"
    if (entry.quality <= identity_quality) continue;    // client prefers identity over this
    if (!ContentCodecAvailable(entry.codec)) continue;
    bool duplicate = false;
    for (std::size_t j = 0; j < written; ++j) {
      if (out[j] == entry.codec) { duplicate = true; break; }
    }
    if (duplicate) continue;
    out[written++] = entry.codec;
  }
  return written;
}

std::vector<ContentCodec> NegotiateEncoding(std::string_view accept_encoding) {
  std::vector<ContentCodec> out;
  out.resize(4);
  out.resize(NegotiateEncoding(accept_encoding, out));
  return out;
}

Result<std::string> Compress(ContentCodec codec, std::string_view input, int level) {
  if (codec == ContentCodec::kIdentity) return std::string(input);  // "no coding" is a valid answer
  if (!ContentCodecAvailable(codec)) return Error(UV_ENOTSUP);
#if defined(UVPP_HAS_ZLIB)
  // gzip = zlib framing + gzip header/trailer (windowBits + 16).
  const int window_bits = codec == ContentCodec::kGzip ? 15 + 16 : 15;
  return Deflate(input, level, window_bits, nullptr);
#else
  (void)input;
  (void)level;
  return Error(UV_ENOTSUP);
#endif
}

Result<std::string> Decompress(ContentCodec codec, std::string_view input,
                               std::size_t max_output) {
  if (codec == ContentCodec::kIdentity) {
    if (input.size() > max_output) return Error(UV_EMSGSIZE);
    return std::string(input);
  }
  if (!ContentCodecAvailable(codec)) return Error(UV_ENOTSUP);
#if defined(UVPP_HAS_ZLIB)
  if (codec == ContentCodec::kGzip) {
    // 15 + 32: accept both the gzip and the zlib wrapper, which is what every
    // real client sends when it says "gzip" (and harmless for the zlib case).
    return Inflate(input, 15 + 32, max_output, nullptr);
  }
  return DecompressDeflateLenient(input, max_output);
#else
  (void)input;
  (void)max_output;
  return Error(UV_ENOTSUP);
#endif
}

Result<std::string> DecompressDeflateLenient(std::string_view input, std::size_t max_output) {
#if defined(UVPP_HAS_ZLIB)
  int error = 0;
  // 15 + 32 first: zlib-wrapped (the RFC 9110 reading of `deflate`), then raw.
  Result<std::string> wrapped = Inflate(input, 15 + 32, max_output, &error);
  if (wrapped) return wrapped;
  if (error == UV_EMSGSIZE) return wrapped;  // a bomb, not a framing mismatch
  Result<std::string> raw = Inflate(input, -15, max_output, &error);
  if (raw) return raw;
  return raw;
#else
  (void)input;
  (void)max_output;
  return Error(UV_ENOTSUP);
#endif
}

}  // namespace uvpp
