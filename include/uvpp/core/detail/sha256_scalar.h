// 标量 SHA-256（FIPS 180-4），供不链接 libcrypto 的构建使用。
//
// 为什么需要它：`block_sha256` / `file_id_sha256` 是内容标识符，不是加密。若
// `UVPP_FILTER_CRYPTO=OFF` 的构建连哈希都做不了，整个内容寻址能力（file_id 生成、
// 块校验、块部署）就整体失效，而这不是用户以为的"没开 TLS"。
//
// 代价（同机单核实测）：32 B 316 ns（与 OpenSSL EVP 的 343 ns 持平），
// 1 MiB 224 MiB/s（OpenSSL 1635 MiB/s，约 7x）。故只在无 libcrypto 时使用，
// 加密开启的构建一律走 OpenSSL，绝不使用本实现。
#ifndef UVPP_CORE_DETAIL_SHA256_SCALAR_H_
#define UVPP_CORE_DETAIL_SHA256_SCALAR_H_

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace uvpp::detail {

inline constexpr std::size_t kSha256BlockSize = 64;
inline constexpr std::size_t kSha256DigestSize = 32;

namespace sha256_internal {

inline constexpr std::uint32_t kRoundConstants[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

inline constexpr std::uint32_t kInitialState[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                                                   0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                                                   0x1f83d9abu, 0x5be0cd19u};

inline void Compress(std::uint32_t state[8], const unsigned char block[kSha256BlockSize]) noexcept;

using CompressFn = void (*)(std::uint32_t state[8], const unsigned char block[64]);

/// 当前生效的压缩函数。默认标量；`sha256_accel.h` 在自检通过后把它换成
/// SHA-NI / ARM SHA2 版本。用函数内静态变量，避免跨 TU 的初始化顺序问题。
inline CompressFn& ActiveCompress() noexcept {
  static CompressFn active = &Compress;
  return active;
}

[[nodiscard]] inline std::uint32_t Rotr(std::uint32_t value, unsigned bits) noexcept {
  return (value >> bits) | (value << (32u - bits));
}

[[nodiscard]] inline std::uint32_t Load32Be(const unsigned char* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

inline void Store32Be(unsigned char* p, std::uint32_t value) noexcept {
  p[0] = static_cast<unsigned char>(value >> 24);
  p[1] = static_cast<unsigned char>(value >> 16);
  p[2] = static_cast<unsigned char>(value >> 8);
  p[3] = static_cast<unsigned char>(value);
}

inline void Compress(std::uint32_t state[8], const unsigned char block[kSha256BlockSize]) noexcept {
  std::uint32_t w[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = Load32Be(block + i * 4);
  }
  for (int i = 16; i < 64; ++i) {
    const std::uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const std::uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }

  std::uint32_t a = state[0];
  std::uint32_t b = state[1];
  std::uint32_t c = state[2];
  std::uint32_t d = state[3];
  std::uint32_t e = state[4];
  std::uint32_t f = state[5];
  std::uint32_t g = state[6];
  std::uint32_t h = state[7];

  for (int i = 0; i < 64; ++i) {
    const std::uint32_t s1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
    const std::uint32_t choose = (e & f) ^ (~e & g);
    const std::uint32_t temp1 = h + s1 + choose + kRoundConstants[i] + w[i];
    const std::uint32_t s0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
    const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
    const std::uint32_t temp2 = s0 + majority;
    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }

  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

}  // namespace sha256_internal

/// 流式标量 SHA-256。`Update` 可任意切片，`Final` 之后自动回到初始状态。
class Sha256Scalar {
 public:
  Sha256Scalar() noexcept { Reset(); }

  void Reset() noexcept {
    std::memcpy(state_, sha256_internal::kInitialState, sizeof state_);
    buffered_ = 0;
    total_ = 0;
    std::memset(buffer_, 0, sizeof buffer_);
  }

  void Update(const void* data, std::size_t length) noexcept {
    const auto* p = static_cast<const unsigned char*>(data);
    total_ += length;
    if (buffered_ != 0) {
      const std::size_t take = (kSha256BlockSize - buffered_) < length ? (kSha256BlockSize - buffered_)
                                                                      : length;
      std::memcpy(buffer_ + buffered_, p, take);
      buffered_ += take;
      p += take;
      length -= take;
      if (buffered_ == kSha256BlockSize) {
        sha256_internal::ActiveCompress()(state_, buffer_);
        buffered_ = 0;
      }
    }
    while (length >= kSha256BlockSize) {
      sha256_internal::ActiveCompress()(state_, p);
      p += kSha256BlockSize;
      length -= kSha256BlockSize;
    }
    if (length != 0) {
      std::memcpy(buffer_ + buffered_, p, length);
      buffered_ += length;
    }
  }

  void Final(unsigned char out[kSha256DigestSize]) noexcept {
    const std::uint64_t bits = total_ * 8u;
    const unsigned char pad = 0x80;
    Update(&pad, 1);  // 注意：Update 会累加 total_，故先取 bits
    unsigned char zeros[kSha256BlockSize] = {};
    std::size_t remain = (buffered_ <= 56) ? (56 - buffered_) : (120 - buffered_);
    Update(zeros, remain);
    unsigned char length_be[8];
    for (int i = 0; i < 8; ++i) {
      length_be[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
    }
    Update(length_be, sizeof length_be);
    for (int i = 0; i < 8; ++i) {
      sha256_internal::Store32Be(out + i * 4, state_[i]);
    }
    Reset();
  }

 private:
  std::uint32_t state_[8]{};
  unsigned char buffer_[kSha256BlockSize]{};
  std::size_t buffered_ = 0;
  std::uint64_t total_ = 0;
};

/// 一次性标量 SHA-256。
inline void Sha256ScalarOneshot(const void* data, std::size_t length,
                               unsigned char out[kSha256DigestSize]) noexcept {
  Sha256Scalar hasher;
  if (length != 0) {
    hasher.Update(data, length);
  }
  hasher.Final(out);
}

}  // namespace uvpp::detail

#endif  // UVPP_CORE_DETAIL_SHA256_SCALAR_H_
