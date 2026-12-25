// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include <uvpp/core/result.h>

namespace uvpp {
namespace hash {

/// 摘要算法。**算法身份是 wire 契约的一部分**：两端必须用同一个算法，
/// 所以它进配置、进元数据，而不是"内部实现细节"。
///
/// | 值 | 摘要 | 用途 | 是否防篡改 |
/// | --- | --- | --- | --- |
/// | `kXxh64` | 8 字节 | piece 轻校验（8 KB 粒度、每次传输都算） | **否**，只防随机错误 |
/// | `kXxh3` | 8 字节 | 同上，吞吐约两倍 | **否**，同 XXH64 |
/// | `kSha256` | 32 字节 | block 权威校验、资源基线 | 是 |
///
/// XXH64 / XXH3 是非密码学哈希：碰撞可以被人为构造，所以**不能**拿它当"内容是
/// 可信的"凭证。它们的正确定位是"随机错误/瞬时 IO 故障/传输位翻转"的检测器——
/// 这类错误占线上问题的绝大多数，而它们的成本是 SHA-256 的十分之一。
enum class Algorithm : std::uint8_t {
  kXxh64 = 0,
  kXxh3 = 1,
  kSha256 = 2,
};

/// 稳定的名字（进配置、进日志、进指标标签）。
const char* Name(Algorithm algorithm) noexcept;

/// 摘要字节数（8 / 8 / 32）；未知算法返回 0。
std::size_t DigestSize(Algorithm algorithm) noexcept;

/// 这个构建里是否可用。`kXxh3` 依赖上游 xxhash（它需要 192 字节官方 secret 与 SIMD
/// 路径，手写一份"看起来像 XXH3"的实现，是让两端算出的摘要差一个字节的最快方法），
/// 没链接时返回 false，`Create` 返回 `UV_ENOTSUP`。
bool Available(Algorithm algorithm) noexcept;

/// 流式摘要器。
///
/// 为什么是对象而不是一次性函数：piece 8 KB、block 64 MB，后者不可能一次性放下；
/// 而且**同一个 Hasher 对象可以 Reset 后复用**，8 KB 粒度的校验不该每 piece 分配一次
/// 摘要上下文（那是每秒几万次分配）。
///
/// 约束：单线程使用（与 `cache`/`TokenBucket` 同一约定），非线程安全。
class UVPP_API Hasher {
 public:
  Hasher() = default;
  virtual ~Hasher();

  Hasher(const Hasher&) = delete;
  Hasher& operator=(const Hasher&) = delete;

  virtual Algorithm algorithm() const noexcept = 0;

  /// 喂一段数据。可以跨任意边界分块（内部按算法的块大小缓冲）。
  virtual Result<void> Update(std::span<const std::byte> data) = 0;

  /// 结束并返回二进制摘要；调用后自动 Reset，可以继续喂下一段数据。
  /// 摘要长度 = `DigestSize(algorithm())`。
  virtual Result<std::string> Finish() = 0;

  /// 丢弃已喂入的数据。
  virtual void Reset() noexcept = 0;

  /// 结束并返回十六进制摘要（小写）。测试与日志用，不作为 wire 格式——
  /// wire 上放二进制，十六进制会让长度翻倍。
  Result<std::string> FinishHex();
};

/// 构造一个摘要器。不可用的算法返回 `UV_ENOTSUP`（不是 `nullptr` 加沉默）。
Result<std::unique_ptr<Hasher>> Create(Algorithm algorithm);

/// 一次性摘要（内部构造/使用/销毁一个 Hasher）。
Result<std::string> Digest(Algorithm algorithm, std::span<const std::byte> data);

/// 一次性 XXH64（带 seed），返回 64 位整数——piece 校验的常见形态，
/// 省掉一次 `std::string` 分配。
Result<std::uint64_t> Xxh64Sum(std::span<const std::byte> data, std::uint64_t seed = 0);

/// 把字节串当十六进制打印的小工具（与 `util.h` 的 `HexEncode` 同形，这里只做摘要）。
std::string ToHex(std::span<const std::byte> bytes);

}  // namespace hash

namespace verify {

/// 校验策略：两级校验各自独立开关。
///
/// | 组合 | 场景 |
/// | --- | --- |
/// | `Dual()`（默认） | 公网 P2P：piece 防随机错误 + block 防篡改 |
/// | `BlockOnly()` | 内网可信、极致吞吐：只做一次 block 校验 |
/// | `None()` | 只在**已经由别处保证完整性**时使用（例如从本地 `Sealed` block 复制） |
///
/// 用 `Mode` 而不是两个 `bool`：`{piece=false, block=false}` 与 `None()` 无法区分，
/// 而"以为还在校验、其实什么都没校验"是最危险的配置错误——所以这里只允许三种
/// 明确写出来的组合，没有第四种。
///
/// 两级失败的处置完全不同，所以**计数必须分开**：piece 失败只重传该片，
/// block 失败要整块重拉 + 隔离。混成一个数字，故障定位立刻失焦。
enum class Mode : std::uint8_t {
  kDual = 0,
  kBlockOnly = 1,
  kNone = 2,
};

struct Policy {
  Mode mode = Mode::kDual;

  bool piece_enabled() const noexcept { return mode == Mode::kDual; }
  bool block_enabled() const noexcept { return mode != Mode::kNone; }

  static constexpr Policy Dual() noexcept { return Policy{Mode::kDual}; }
  static constexpr Policy BlockOnly() noexcept { return Policy{Mode::kBlockOnly}; }
  static constexpr Policy None() noexcept { return Policy{Mode::kNone}; }
};

/// 一级校验用什么算法。默认 `XXH64 + SHA-256`：前者内置、后者走已依赖的 OpenSSL，
/// 两者都无需新增构建依赖。
struct Algorithms {
  hash::Algorithm piece = hash::Algorithm::kXxh64;
  hash::Algorithm block = hash::Algorithm::kSha256;

  static constexpr Algorithms Default() noexcept { return Algorithms{}; }

  /// 校验算法与语义是否匹配：
  ///   * 两级都必须在本构建里可用（否则 `UV_ENOTSUP`，而不是运行到一半才发现）；
  ///   * piece 级必须是 8 字节短摘要（它就是为"每 8 KB 算一次"设计的）；
  ///   * block 级必须 ≥ 32 字节（拒绝把非密码学哈希抬成"可信基线"——那不是优化，是漏洞）。
  Result<void> Validate() const;
};

/// 失败计数（两个维度分开记）。
struct Stats {
  std::uint64_t piece_checks = 0;
  std::uint64_t piece_failures = 0;
  std::uint64_t block_checks = 0;
  std::uint64_t block_failures = 0;

  void RecordPiece(bool ok) noexcept {
    ++piece_checks;
    if (!ok) {
      ++piece_failures;
    }
  }

  void RecordBlock(bool ok) noexcept {
    ++block_checks;
    if (!ok) {
      ++block_failures;
    }
  }
};

}  // namespace verify
}  // namespace uvpp
