// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/hash.h>

#include <array>
#include <cstring>

#include <uv.h>

#include <uvpp/core/error.h>

#include <uvpp/core/detail/sha256_accel.h>
#include <uvpp/core/detail/sha256_scalar.h>

#if defined(UVPP_HAS_CRYPTO)
#include <openssl/evp.h>
#include <openssl/sha.h>
#endif

namespace uvpp {
namespace hash {

namespace {

/// XXH64 的五个素数常数（xxHash 规范，公开常量）。
constexpr std::uint64_t kPrime1 = 11400714785074694791ull;
constexpr std::uint64_t kPrime2 = 14029467366897019727ull;
constexpr std::uint64_t kPrime3 = 1609587929392839161ull;
constexpr std::uint64_t kPrime4 = 9650029242287828579ull;
constexpr std::uint64_t kPrime5 = 2870177450012600261ull;

constexpr std::uint64_t Rotl(std::uint64_t value, int bits) noexcept {
  return (value << bits) | (value >> (64 - bits));
}

constexpr std::uint64_t Round(std::uint64_t acc, std::uint64_t lane) noexcept {
  acc += lane * kPrime2;
  acc = Rotl(acc, 31);
  acc *= kPrime1;
  return acc;
}

constexpr std::uint64_t MergeRound(std::uint64_t acc, std::uint64_t lane) noexcept {
  acc ^= Round(0, lane);
  acc = acc * kPrime1 + kPrime4;
  return acc;
}

/// 小端读取，与主机端序无关（大端机器上结果也一致——摘要要在跨平台之间可比）。
std::uint64_t LoadLe64(const unsigned char* p) noexcept {
  std::uint64_t value = 0;
  for (int i = 7; i >= 0; --i) {
    value = (value << 8) | p[i];
  }
  return value;
}

std::uint32_t LoadLe32(const unsigned char* p) noexcept {
  std::uint32_t value = 0;
  for (int i = 3; i >= 0; --i) {
    value = (value << 8) | p[i];
  }
  return value;
}

void StoreLe64(std::uint64_t value, unsigned char* out) noexcept {
  for (int i = 0; i < 8; ++i) {
    out[i] = static_cast<unsigned char>((value >> (8 * i)) & 0xff);
  }
}

class Xxh64Hasher final : public Hasher {
 public:
  Xxh64Hasher() { Reset(); }

  Algorithm algorithm() const noexcept override { return Algorithm::kXxh64; }

  Result<void> Update(std::span<const std::byte> data) override {
    const auto* p = reinterpret_cast<const unsigned char*>(data.data());
    std::size_t remaining = data.size();
    if (remaining == 0) {
      return Result<void>{};
    }
    total_ += remaining;

    // 先把缓冲填满并按 32 字节步进消费：这是 xxHash 的"条带"单元。
    if (buffered_ != 0) {
      const std::size_t need = 32 - buffered_;
      if (remaining < need) {
        std::memcpy(buffer_.data() + buffered_, p, remaining);
        buffered_ += remaining;
        return Result<void>{};
      }
      std::memcpy(buffer_.data() + buffered_, p, need);
      ConsumeStripe(buffer_.data());
      p += need;
      remaining -= need;
      buffered_ = 0;
    }

    while (remaining >= 32) {
      ConsumeStripe(p);
      p += 32;
      remaining -= 32;
    }

    if (remaining != 0) {
      std::memcpy(buffer_.data(), p, remaining);
      buffered_ = remaining;
    }
    return Result<void>{};
  }

  Result<std::string> Finish() override {
    std::uint64_t h = 0;
    if (total_ >= 32) {
      h = Rotl(v1_, 1) + Rotl(v2_, 7) + Rotl(v3_, 12) + Rotl(v4_, 18);
      h = MergeRound(h, v1_);
      h = MergeRound(h, v2_);
      h = MergeRound(h, v3_);
      h = MergeRound(h, v4_);
    } else {
      h = seed_ + kPrime5;
    }
    h += total_;

    const unsigned char* p = buffer_.data();
    std::size_t remaining = buffered_;
    while (remaining >= 8) {
      const std::uint64_t lane = LoadLe64(p);
      h ^= Round(0, lane);
      h = Rotl(h, 27) * kPrime1 + kPrime4;
      p += 8;
      remaining -= 8;
    }
    if (remaining >= 4) {
      h ^= static_cast<std::uint64_t>(LoadLe32(p)) * kPrime1;
      h = Rotl(h, 23) * kPrime2 + kPrime3;
      p += 4;
      remaining -= 4;
    }
    while (remaining != 0) {
      h ^= static_cast<std::uint64_t>(*p) * kPrime5;
      h = Rotl(h, 11) * kPrime1;
      ++p;
      --remaining;
    }

    // avalanche
    h ^= h >> 33;
    h *= kPrime2;
    h ^= h >> 29;
    h *= kPrime3;
    h ^= h >> 32;

    std::string digest(8, '\0');
    StoreLe64(h, reinterpret_cast<unsigned char*>(digest.data()));
    Reset();
    return digest;
  }

  /// 带 seed 的一次性计算用（每块不同 seed 可以防止"跨块重放"被当成同一次请求）。
  void SetSeed(std::uint64_t seed) noexcept {
    seed_ = seed;
    Reset();
  }

  void Reset() noexcept override {
    v1_ = seed_ + kPrime1 + kPrime2;
    v2_ = seed_ + kPrime2;
    v3_ = seed_;
    v4_ = seed_ - kPrime1;
    total_ = 0;
    buffered_ = 0;
  }

 private:
  void ConsumeStripe(const unsigned char* p) noexcept {
    v1_ = Round(v1_, LoadLe64(p));
    v2_ = Round(v2_, LoadLe64(p + 8));
    v3_ = Round(v3_, LoadLe64(p + 16));
    v4_ = Round(v4_, LoadLe64(p + 24));
  }

  std::uint64_t seed_ = 0;
  std::uint64_t v1_ = 0;
  std::uint64_t v2_ = 0;
  std::uint64_t v3_ = 0;
  std::uint64_t v4_ = 0;
  std::uint64_t total_ = 0;
  std::array<unsigned char, 32> buffer_{};
  std::size_t buffered_ = 0;
};

#if defined(UVPP_HAS_CRYPTO)
/// 一次性 SHA-256 走低层 API 的长度上限。见 `Digest()` 里的实测交叉点。
constexpr std::size_t kSha256LowLevelMax = 64u * 1024u;

class Sha256Hasher final : public Hasher {
 public:
  Sha256Hasher() : context_(EVP_MD_CTX_new()) { Reset(); }
  ~Sha256Hasher() override {
    if (context_ != nullptr) {
      EVP_MD_CTX_free(context_);
    }
  }

  Sha256Hasher(const Sha256Hasher&) = delete;
  Sha256Hasher& operator=(const Sha256Hasher&) = delete;

  Algorithm algorithm() const noexcept override { return Algorithm::kSha256; }

  Result<void> Update(std::span<const std::byte> data) override {
    if (context_ == nullptr || poisoned_) {
      return Error(UV_ENOMEM);
    }
    if (data.empty()) {
      return Result<void>{};
    }
    if (EVP_DigestUpdate(context_, data.data(), data.size()) != 1) {
      poisoned_ = true;
      return Error(UV_EIO);
    }
    return Result<void>{};
  }

  Result<std::string> Finish() override {
    if (context_ == nullptr || poisoned_) {
      return Error(poisoned_ ? UV_EIO : UV_ENOMEM);
    }
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(context_, out, &length) != 1) {
      poisoned_ = true;
      return Error(UV_EIO);
    }
    std::string digest(reinterpret_cast<const char*>(out), length);
    Reset();  // 允许复用：8 KB 粒度的校验不该每片重建 EVP 上下文
    return digest;
  }

  void Reset() noexcept override {
    if (context_ == nullptr) {
      return;
    }
    if (EVP_DigestInit_ex(context_, EVP_sha256(), nullptr) != 1) {
      poisoned_ = true;
      return;
    }
    poisoned_ = false;
  }

 private:
  EVP_MD_CTX* context_ = nullptr;
  bool poisoned_ = false;
};
#else
/// 无 libcrypto 的构建仍必须能算 SHA-256：`block_sha256` / `file_id_sha256` 是内容
/// 标识符而不是加密，缺了它整个内容寻址能力都会失效（file_id 生成、块校验、块部署）。
/// 这里用标量实现保可用性；加密开启的构建永远走 OpenSSL（大块快 7x）。
class Sha256Hasher final : public Hasher {
 public:
  Sha256Hasher() { detail::sha256_accel::InstallAccel(); }
  ~Sha256Hasher() override = default;

  Sha256Hasher(const Sha256Hasher&) = delete;
  Sha256Hasher& operator=(const Sha256Hasher&) = delete;

  Algorithm algorithm() const noexcept override { return Algorithm::kSha256; }

  Result<void> Update(std::span<const std::byte> data) override {
    if (data.empty()) {
      return Result<void>{};
    }
    state_.Update(data.data(), data.size());
    return Result<void>{};
  }

  Result<std::string> Finish() override {
    unsigned char out[detail::kSha256DigestSize];
    state_.Final(out);
    return std::string(reinterpret_cast<const char*>(out), sizeof out);
  }

  void Reset() noexcept override { state_.Reset(); }

 private:
  detail::Sha256Scalar state_;
};
#endif  // UVPP_HAS_CRYPTO

}  // namespace

const char* Name(Algorithm algorithm) noexcept {
  switch (algorithm) {
    case Algorithm::kXxh64:
      return "xxh64";
    case Algorithm::kXxh3:
      return "xxh3";
    case Algorithm::kSha256:
      return "sha256";
  }
  return "unknown";
}

std::size_t DigestSize(Algorithm algorithm) noexcept {
  switch (algorithm) {
    case Algorithm::kXxh64:
    case Algorithm::kXxh3:
      return 8;
    case Algorithm::kSha256:
      return 32;
  }
  return 0;
}

bool Available(Algorithm algorithm) noexcept {
  switch (algorithm) {
    case Algorithm::kXxh64:
      return true;
    case Algorithm::kXxh3:
      // 需要上游 xxhash 的官方 secret 与 SIMD 路径。手写一份"看起来像 XXH3"的实现，
      // 是让两端摘要差一个字节的最快方法，所以这里宁可明确不可用。
      return false;
    case Algorithm::kSha256:
      // 有无 libcrypto 都可用：无 crypto 时走内置标量实现。
      return true;
  }
  return false;
}

Hasher::~Hasher() = default;

Result<std::string> Hasher::FinishHex() {
  auto digest = Finish();
  if (!digest) {
    return Error(digest.error());
  }
  return ToHex(std::span<const std::byte>(reinterpret_cast<const std::byte*>(digest->data()),
                                          digest->size()));
}

Result<std::unique_ptr<Hasher>> Create(Algorithm algorithm) {
  switch (algorithm) {
    case Algorithm::kXxh64:
      return std::unique_ptr<Hasher>(new Xxh64Hasher());
    case Algorithm::kXxh3:
      return Error(UV_ENOTSUP);
    case Algorithm::kSha256:
      return std::unique_ptr<Hasher>(new Sha256Hasher());
  }
  return Error(UV_EINVAL);
}

Result<std::string> Digest(Algorithm algorithm, std::span<const std::byte> data) {
#if defined(UVPP_HAS_CRYPTO)
  // One-shot SHA-256 按长度择实现（同机单核实测，warm buffer，3 轮取最小）：
  //   64 B  low 98.6 ns / EVP 323.2 ns（3.3x）   4 KiB  2386 / 2633（1.10x）
  //   16 KiB 9369 / 9669（1.03x）                 64 KiB 37286 / 37511（1.01x）
  //   1 MiB  598364 / 600359（1.00x）             64 MiB 1037 / 1571 MiB/s（EVP 1.5x）
  // 交叉点在 64 KiB 附近，且 64 MiB 上低层 API 会丢掉 SHA-NI 的吞吐优势，
  // 所以只在 <= 64 KiB 走低层（内联状态、零分配），更大一律 EVP（SHA-NI）。
  if (algorithm == Algorithm::kSha256 && data.size() <= kSha256LowLevelMax) {
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    if (!data.empty()) {
      SHA256_Update(&ctx, data.data(), data.size());
    }
    unsigned char out[SHA256_DIGEST_LENGTH];
    SHA256_Final(out, &ctx);
    return std::string(reinterpret_cast<const char*>(out), sizeof out);
  }
#endif
#if !defined(UVPP_HAS_CRYPTO)
  if (algorithm == Algorithm::kSha256) {
    detail::sha256_accel::InstallAccel();
    unsigned char out[detail::kSha256DigestSize];
    detail::Sha256ScalarOneshot(data.data(), data.size(), out);
    return std::string(reinterpret_cast<const char*>(out), sizeof out);
  }
#endif
  auto hasher = Create(algorithm);
  if (!hasher) {
    return Error(hasher.error());
  }
  auto updated = (*hasher)->Update(data);
  if (!updated) {
    return Error(updated.error());
  }
  return (*hasher)->Finish();
}

Result<std::uint64_t> Xxh64Sum(std::span<const std::byte> data, std::uint64_t seed) {
  Xxh64Hasher hasher;
  hasher.SetSeed(seed);
  auto updated = hasher.Update(data);
  if (!updated) {
    return Error(updated.error());
  }
  auto digest = hasher.Finish();
  if (!digest) {
    return Error(digest.error());
  }
  const auto* bytes = reinterpret_cast<const unsigned char*>(digest->data());
  return static_cast<std::uint64_t>(LoadLe64(bytes));
}

std::string ToHex(std::span<const std::byte> bytes) {
  static const char* kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const std::byte value : bytes) {
    const auto byte = static_cast<unsigned char>(value);
    out.push_back(kDigits[byte >> 4]);
    out.push_back(kDigits[byte & 0x0f]);
  }
  return out;
}

}  // namespace hash

namespace verify {

Result<void> Algorithms::Validate() const {
  // 顺序有意为之：**形状错**（摘要长度不匹配语义）先于**不可用**（本构建没这个算法）。
  // 这样同一个错误配置在任何构型下都报同一个码——否则"这段校验在 CI 里是 EINVAL、
  // 在无 OpenSSL 的机器上是 ENOTSUP"，排查时第一反应就会怀疑是环境问题。
  if (hash::DigestSize(piece) != 8) {
    return Error(UV_EINVAL);  // piece 级就是"每 8 KB 一次的短摘要"
  }
  if (hash::DigestSize(block) < 32) {
    return Error(UV_EINVAL);  // 非密码学哈希不能当可信基线
  }
  if (!hash::Available(piece)) {
    return Error(UV_ENOTSUP);
  }
  if (!hash::Available(block)) {
    return Error(UV_ENOTSUP);
  }
  return Result<void>{};
}

}  // namespace verify
}  // namespace uvpp
