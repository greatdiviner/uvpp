// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SHA-1 and HMAC-SHA1, for the two protocols in the library that need them and
// nothing else: the WebSocket handshake (RFC 6455 accepts nothing but SHA-1) and
// STUN/ICE MESSAGE-INTEGRITY (RFC 5389 short-term credentials, also SHA-1 only).
//
// Why not OpenSSL: `UVPP_TLS=OFF` is a supported build, and a WebSocket or ICE
// handshake must not start depending on libcrypto just because one digest is
// needed. Why SHA-1 is acceptable here at all: neither use is a signature over
// attacker-chosen data - WebSocket uses it as a fixed handshake nonce, STUN/ICE
// uses it as a keyed MAC with a per-session password, which is what the RFCs
// specify and what every existing peer implements.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace uvpp {
namespace detail {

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

/// HMAC-SHA1 (RFC 2104). |key| longer than the 64-byte block is hashed first,
/// which is the one branch a caller can get wrong, so it lives here.
inline void HmacSha1(std::string_view key, std::string_view data, unsigned char out[20]) {
  unsigned char k[64] = {};
  if (key.size() > sizeof k) {
    Sha1 hashed;
    hashed.Update(reinterpret_cast<const unsigned char*>(key.data()), key.size());
    hashed.Final(k);
  } else if (!key.empty()) {
    std::memcpy(k, key.data(), key.size());
  }

  unsigned char inner[64];
  unsigned char outer[64];
  for (std::size_t i = 0; i < sizeof k; ++i) {
    inner[i] = static_cast<unsigned char>(k[i] ^ 0x36);
    outer[i] = static_cast<unsigned char>(k[i] ^ 0x5c);
  }

  unsigned char digest[20];
  {
    Sha1 sha;
    sha.Update(inner, sizeof inner);
    sha.Update(reinterpret_cast<const unsigned char*>(data.data()), data.size());
    sha.Final(digest);
  }
  {
    Sha1 sha;
    sha.Update(outer, sizeof outer);
    sha.Update(digest, sizeof digest);
    sha.Final(out);
  }
}

}  // namespace detail
}  // namespace uvpp
