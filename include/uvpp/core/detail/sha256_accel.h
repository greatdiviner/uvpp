// SHA-256 的按平台加速压缩函数（只服务于无 libcrypto 的构建）。
//
// 三层：
//   1. 标量（`sha256_scalar.h`）：所有平台可用，是正确性底线；
//   2. x86 SHA-NI：`sha256rnds2` + `sha256msg1/msg2`（AMD Zen+ / Intel Goldmont+）；
//   3. ARMv8 SHA2：`vsha256hq/h2q/su0q/su1q`（ARMv8-A + SHA2 扩展）。
//
// 任何加速路径启用前都先做运行时自检：用它算三条已知向量，与标量逐字节比对，
// 一致才接管压缩函数。这样即便某个平台的编译器内建行为与预期不符（例如没有
// 工具链可在本机验证的 ARM 路径），最坏也只是静默回落到标量——摘要错误的代价
// 是内容寻址静默失效，不可接受。
#ifndef UVPP_CORE_DETAIL_SHA256_ACCEL_H_
#define UVPP_CORE_DETAIL_SHA256_ACCEL_H_

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <uvpp/core/detail/sha256_scalar.h>

#if defined(__x86_64__) || defined(_M_X64)
#define UVPP_SHA256_HAVE_X86 1
#include <immintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#define UVPP_SHA256_HAVE_ARM 1
#include <arm_neon.h>
#if defined(__linux__)
#include <sys/auxv.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#endif

namespace uvpp::detail {
namespace sha256_accel {

using CompressFn = sha256_internal::CompressFn;

/// 纯标量压缩：自检基准，也是回落实现。
inline void CompressScalar(std::uint32_t state[8], const unsigned char block[kSha256BlockSize]) noexcept {
  sha256_internal::Compress(state, block);
}

#if defined(UVPP_SHA256_HAVE_X86)
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC push_options
#pragma GCC target("sha,sse4.1,ssse3")
#endif
/// x86 SHA-NI 单块压缩。寄存器布局与 Intel 的 sha256_ni 样例一致：
/// `state0 = {A,B,E,F}`、`state1 = {C,D,G,H}`，每组 4 轮用两次 `rnds2` 完成。
inline void CompressX86ShaNi(std::uint32_t state[8],
                             const unsigned char block[kSha256BlockSize]) noexcept {
  const __m128i mask = _mm_set_epi64x(static_cast<long long>(0x0c0d0e0f08090a0bULL),
                                      static_cast<long long>(0x0405060700010203ULL));
  __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[0]));
  __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&state[4]));
  tmp = _mm_shuffle_epi32(tmp, 0xB1);                 // CDAB
  state1 = _mm_shuffle_epi32(state1, 0x1B);           // EFGH
  __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);   // ABEF
  state1 = _mm_blend_epi16(state1, tmp, 0xF0);        // CDGH
  const __m128i saved0 = state0;
  const __m128i saved1 = state1;

  __m128i m0{}, m1{}, m2{}, m3{};

  for (int group = 0; group < 16; ++group) {
    __m128i msg;
    switch (group & 3) {
      case 0:
        if (group == 0) {
          m0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block)), mask);
        } else {
          m0 = _mm_sha256msg2_epu32(
              _mm_add_epi32(_mm_sha256msg1_epu32(m0, m1), _mm_alignr_epi8(m3, m2, 4)), m3);
        }
        msg = m0;
        break;
      case 1:
        if (group == 1) {
          m1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 16)), mask);
        } else {
          m1 = _mm_sha256msg2_epu32(
              _mm_add_epi32(_mm_sha256msg1_epu32(m1, m2), _mm_alignr_epi8(m0, m3, 4)), m0);
        }
        msg = m1;
        break;
      case 2:
        if (group == 2) {
          m2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 32)), mask);
        } else {
          m2 = _mm_sha256msg2_epu32(
              _mm_add_epi32(_mm_sha256msg1_epu32(m2, m3), _mm_alignr_epi8(m1, m0, 4)), m1);
        }
        msg = m2;
        break;
      default:
        if (group == 3) {
          m3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 48)), mask);
        } else {
          m3 = _mm_sha256msg2_epu32(
              _mm_add_epi32(_mm_sha256msg1_epu32(m3, m0), _mm_alignr_epi8(m2, m1, 4)), m2);
        }
        msg = m3;
        break;
    }

    __m128i wk = _mm_add_epi32(
        msg, _mm_loadu_si128(reinterpret_cast<const __m128i*>(&sha256_internal::kRoundConstants[group * 4])));
    state1 = _mm_sha256rnds2_epu32(state1, state0, wk);
    wk = _mm_shuffle_epi32(wk, 0x0E);
    state0 = _mm_sha256rnds2_epu32(state0, state1, wk);
  }

  state0 = _mm_add_epi32(state0, saved0);
  state1 = _mm_add_epi32(state1, saved1);
  tmp = _mm_shuffle_epi32(state0, 0x1B);              // FEBA
  state1 = _mm_shuffle_epi32(state1, 0xB1);           // DCHG
  state0 = _mm_blend_epi16(tmp, state1, 0xF0);        // DCBA
  state1 = _mm_alignr_epi8(state1, tmp, 8);           // HGFE
  _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[0]), state0);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(&state[4]), state1);
}
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC pop_options
#endif
#endif  // UVPP_SHA256_HAVE_X86

#if defined(UVPP_SHA256_HAVE_ARM)
/// ARMv8 SHA2 单块压缩：`vsha256hq` 走两组两轮、`vsha256h2q` 接另一半；
/// 消息扩展由 `vsha256su0q/su1q` 完成，不需要额外的 `vext`。
__attribute__((target("+crypto"))) inline void CompressArmSha2(
    std::uint32_t state[8], const unsigned char block[kSha256BlockSize]) noexcept {
  uint32x4_t state0 = vld1q_u32(state);      // A B C D
  uint32x4_t state1 = vld1q_u32(state + 4);  // E F G H
  const uint32x4_t saved0 = state0;
  const uint32x4_t saved1 = state1;

  uint32x4_t m0{}, m1{}, m2{}, m3{};

  for (int group = 0; group < 16; ++group) {
    uint32x4_t msg;
    switch (group & 3) {
      case 0:
        if (group == 0) {
          m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block)));
        } else {
          m0 = vsha256su1q_u32(vsha256su0q_u32(m0, m1), m2, m3);
        }
        msg = m0;
        break;
      case 1:
        if (group == 1) {
          m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 16)));
        } else {
          m1 = vsha256su1q_u32(vsha256su0q_u32(m1, m2), m3, m0);
        }
        msg = m1;
        break;
      case 2:
        if (group == 2) {
          m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 32)));
        } else {
          m2 = vsha256su1q_u32(vsha256su0q_u32(m2, m3), m0, m1);
        }
        msg = m2;
        break;
      default:
        if (group == 3) {
          m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 48)));
        } else {
          m3 = vsha256su1q_u32(vsha256su0q_u32(m3, m0), m1, m2);
        }
        msg = m3;
        break;
    }

    const uint32x4_t wk =
        vaddq_u32(msg, vld1q_u32(&sha256_internal::kRoundConstants[group * 4]));
    state1 = vsha256hq_u32(state1, state0, wk);
    state0 = vsha256h2q_u32(state0, state1, wk);
  }

  vst1q_u32(state, vaddq_u32(state0, saved0));
  vst1q_u32(state + 4, vaddq_u32(state1, saved1));
}
#endif  // UVPP_SHA256_HAVE_ARM

/// 平台是否报告支持对应扩展。
[[nodiscard]] inline bool PlatformSupportsAccel() noexcept {
#if defined(UVPP_SHA256_HAVE_X86) && (defined(__GNUC__) || defined(__clang__))
  return __builtin_cpu_supports("sha") && __builtin_cpu_supports("sse4.1");
#elif defined(UVPP_SHA256_HAVE_ARM) && defined(__linux__)
  // HWCAP_SHA2 = 1 << 6（<asm/hwcap.h>），这里写死以避免额外头文件依赖。
  return (::getauxval(AT_HWCAP) & (1ul << 6)) != 0;
#elif defined(UVPP_SHA256_HAVE_ARM) && defined(__APPLE__)
  int value = 0;
  std::size_t size = sizeof value;
  if (::sysctlbyname("hw.optional.arm.FEAT_SHA256", &value, &size, nullptr, 0) != 0) {
    return false;
  }
  return value != 0;
#else
  return false;
#endif
}

/// 用指定压缩函数完整地做一次 SHA-256（含补齐），用于自检。
inline void HashWithCompress(CompressFn compress, const unsigned char* data, std::size_t length,
                             unsigned char out[kSha256DigestSize]) noexcept {
  std::uint32_t state[8];
  std::memcpy(state, sha256_internal::kInitialState, sizeof state);
  const std::size_t full = length / kSha256BlockSize;
  for (std::size_t i = 0; i < full; ++i) {
    compress(state, data + i * kSha256BlockSize);
  }
  const std::size_t remainder = length - full * kSha256BlockSize;
  unsigned char tail[2 * kSha256BlockSize] = {};
  std::memcpy(tail, data + full * kSha256BlockSize, remainder);
  tail[remainder] = 0x80u;
  const std::size_t tail_length = (remainder + 1 + 8 <= kSha256BlockSize) ? kSha256BlockSize
                                                                          : 2 * kSha256BlockSize;
  const std::uint64_t bits = static_cast<std::uint64_t>(length) * 8u;
  for (int i = 0; i < 8; ++i) {
    tail[tail_length - 1 - i] = static_cast<unsigned char>(bits >> (8 * i));
  }
  compress(state, tail);
  if (tail_length == 2 * kSha256BlockSize) {
    compress(state, tail + kSha256BlockSize);
  }
  for (int i = 0; i < 8; ++i) {
    sha256_internal::Store32Be(out + i * 4, state[i]);
  }
}

/// 自检：三条已知向量（1/2/4 个压缩块）必须与标量结果逐字节相同。
[[nodiscard]] inline bool SelfTest(CompressFn candidate) noexcept {
  static const unsigned char kAbc[3] = {'a', 'b', 'c'};
  unsigned char pattern[200];
  for (std::size_t i = 0; i < sizeof pattern; ++i) {
    pattern[i] = static_cast<unsigned char>('a' + (i * 13) % 26);
  }
  const struct {
    const unsigned char* data;
    std::size_t length;
  } cases[3] = {{kAbc, sizeof kAbc}, {pattern, 64}, {pattern, sizeof pattern}};

  for (const auto& item : cases) {
    unsigned char reference[kSha256DigestSize];
    unsigned char result[kSha256DigestSize];
    HashWithCompress(&CompressScalar, item.data, item.length, reference);
    HashWithCompress(candidate, item.data, item.length, result);
    if (std::memcmp(reference, result, sizeof reference) != 0) {
      return false;
    }
  }
  return true;
}

/// 解析可用的加速压缩函数；不支持或自检失败返回 nullptr。
[[nodiscard]] inline CompressFn ResolveAccel() noexcept {
  if (!PlatformSupportsAccel()) {
    return nullptr;
  }
#if defined(UVPP_SHA256_HAVE_X86)
  CompressFn candidate = &CompressX86ShaNi;
#elif defined(UVPP_SHA256_HAVE_ARM)
  CompressFn candidate = &CompressArmSha2;
#else
  CompressFn candidate = nullptr;
#endif
  if (candidate == nullptr || !SelfTest(candidate)) {
    return nullptr;
  }
  return candidate;
}

/// 安装加速压缩函数（只做一次）。自检失败则保持标量。
inline void InstallAccel() noexcept {
  static const bool installed = []() noexcept {
    const CompressFn fn = ResolveAccel();
    if (fn != nullptr) {
      sha256_internal::ActiveCompress() = fn;
    }
    return true;
  }();
  (void)installed;
}

/// 当前是否在用加速实现（供诊断/测试使用）。
[[nodiscard]] inline bool AccelActive() noexcept {
  InstallAccel();
  return sha256_internal::ActiveCompress() != &CompressScalar;
}

}  // namespace sha256_accel
}  // namespace uvpp::detail

#endif  // UVPP_CORE_DETAIL_SHA256_ACCEL_H_
