// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_BLOCK_H_
#define UVPP_BLOCK_H_

/// @file block.h
/// @brief 块存储：**半截的块不可见**，封好的块才算数。
///
/// PCDN 的存储侧只有一条硬规则：对外的"可服务集合"里，只允许出现**校验过的完整块**。
/// 一条规则，四次落地：
///
/// | 场合 | 做法 |
/// | --- | --- |
/// | 正在下的块 | 状态 `kPartial`，`Read` 返回 `UV_EAGAIN`，不进候选集 |
/// | 片到齐、正在校验 | 内存态 `kVerifying`（**不落盘**）：崩溃后回落 `kPartial`，重封会重新校验 |
/// | 校验通过 | `kSealed` + 摘要入 meta，此后只读 |
/// | 摘要不符 / 缺片 | `kCorrupt`：整个块目录挪进 `quarantine/`，索引里删除，计数 `corruptions` |
///
/// 磁盘布局（一个块一个目录，删块 = 删目录，这是 `piece::Cache::EraseGroup` 的持久化版）：
///
/// ```
/// <root>/blocks/<group:16hex>/meta        状态 + 期望片数 + 摘要 + 配额用的最近使用时间
/// <root>/blocks/<group:16hex>/p00000000   每片一个文件（4 KiB–8 MiB 量级）
/// <root>/quarantine/<group:16hex>-<seq>/  隔离区：留证据，不参与任何服务
/// ```
///
/// 三条关于"崩溃之后"的决定：
///
/// 1. **meta 是唯一真相，且最后写。** 片先落地，meta 后落地；meta 自带 XXH64 尾校验，
///    半截 meta 与"压根没有 meta"同等对待——那个目录整个进隔离区（`orphans`）。
/// 2. **片写入 = 写 `p*.tmp` 再 rename。** rename 是原子替换，于是任何时刻磁盘上的
///    `p%08u` 要么是旧版本、要么是新版本，不会是半个片。**不做 fsync**：8 KB 粒度的
///    fsync 会把写入吞吐钉死在磁盘 IOPS 上，而重启后最坏结果是"少一片、重拉一次"——
///    在"重拉一片"与"每秒多一次 fsync"之间，前者便宜得多。meta 例外（一块一次，值得）。
/// 3. **重启扫描重建索引，不信任内存。** 目录里有什么片，就以什么片为准；`kSealed`
///    但片数对不上期望值的块，直接判 `kCorrupt` 进隔离（"标记为已封"不等于"内容还在"）。
///
/// 关于同步：`Store` 的每个方法都是**同步阻塞**的。它自己被设计成跑在 `uvpp::work`
/// 的线程池或低优先级调度组里，异步外壳（排队、并发上限、让谁先发）归 `pcdn::Scheduler`。
/// 理由与 `piece::Reader` 不做 IO 相同：把"文件怎么写"和"什么时候写"分开，前者才能被
/// 单测覆盖——否则每个用例都要拖一个事件循环。
///
/// @code
/// #include <uvpp/pcdn/block.h>
///
/// uvpp::block::Options options;
/// options.root = "/var/lib/mycdn";
/// options.max_bytes = 40ull << 30;
/// auto store = uvpp::block::Store::Open(options);
/// if (!store) return store.error();
///
/// (*store)->PutPiece(group, index, piece_bytes, /*expected=*/total_pieces);
/// auto digest = (*store)->Seal(group, expected_block_digest);   // 校验并封块
/// if (!digest) { /* UV_EPROTO：块已进隔离区，记一次 block 级失败 */ }
///
/// auto data = (*store)->Read(group, index);                      // 只读 kSealed
/// @endcode

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/hash.h>
#include <uvpp/pcdn/piece.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace block {

/// 块标识。与 `piece::Group` 同一个类型：一块 = 一个 `Group`，
/// `piece::Key{Group, Index}` 与 `block::Store` 的键是同一套坐标，不需要转换。
using Group = piece::Group;

/// 块内片序号（与 `piece::Index` 一致）。
using Index = piece::Index;

/// 块的持久状态。**没有 `kVerifying`**：校验是内存里的瞬时过程，
/// 一旦落盘就说明校验已经有结论了（通过 → `kSealed`，不通过 → 直接进隔离区）。
enum class State : std::uint8_t {
  kPartial = 0,  ///< 正在写；可读性：不可读
  kSealed = 1,   ///< 已校验；只读，可服务
  kCorrupt = 2,  ///< 缺失/摘要不符；目录已挪走，索引里不会有它
};

/// 稳定名字（进日志、进指标标签、进配置）。
UVPP_API const char* Name(State state) noexcept;

struct Options {
  /// 根目录（必填）。不存在会自动创建（含 `blocks/` 与 `quarantine/`）。
  std::string root;

  /// 块数配额；0 = 不限。
  std::uint64_t max_blocks = 1024;
  /// 字节配额（按片的实际字节数累加）；0 = 不限。
  std::uint64_t max_bytes = 4ull << 30;

  /// 封块与 `Verify` 用的摘要算法。
  ///
  /// 默认 `XXH64`（任何构建都可用）。**生产建议 `kSha256`**（`UVPP_HAS_CRYPTO` 构建）：
  /// `verify::Algorithms::Validate` 会强制 block 级摘要 ≥ 32 字节，理由见 DESIGN §17.46。
  /// 存储层不替调用方做这个判断——它是"存哪儿、怎么存"的组件，不是校验策略层；
  /// 强行在这里拒绝 `XXH64` 只会让无 OpenSSL 的构建失去可用性。
  hash::Algorithm algorithm = hash::Algorithm::kXxh64;
};

/// 一个块的对外快照（`Get` / `List` 的返回值）。
struct Info {
  Group group = 0;
  State state = State::kPartial;
  std::uint32_t pieces = 0;           ///< 当前磁盘上的片数
  std::uint32_t expected_pieces = 0;  ///< 期望片数；0 = 调用方还没说
  std::uint64_t bytes = 0;            ///< 片的字节数之和
  std::string digest;                 ///< 封块摘要（二进制）；未封为空
};

struct Stats {
  std::uint64_t resumed = 0;       ///< `Open` 时重建的 `kPartial` 块（崩溃现场）
  std::uint64_t orphans = 0;       ///< 没有 meta / meta 坏 → 隔离的目录
  std::uint64_t corruptions = 0;   ///< 摘要不符或片数不符 → 隔离的块
  std::uint64_t puts = 0;          ///< 写入的片数（含覆盖重传）
  std::uint64_t seals = 0;         ///< 成功封块次数
  std::uint64_t evictions = 0;     ///< 配额淘汰的块数
  std::uint64_t evicted_bytes = 0;
  std::uint64_t erases = 0;        ///< 显式 `Erase` 次数
  std::uint64_t io_errors = 0;     ///< 底层 IO 失败次数（返回值之外的额外信号）
};

/// 块存储。
///
/// 线程模型与 `cache`/`piece::Cache` 一致：**非线程安全，单线程使用**。
/// 需要并行写盘时开多个 `Store`（各管各的根目录），或在外层串行化。
class UVPP_API Store {
 public:
  /// 打开（并自愈）一个根目录。扫描是 O(块数 + 目录项)，发生在启动阶段。
  static Result<std::unique_ptr<Store>> Open(Options options);

  ~Store();

  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  const Options& options() const noexcept;
  const Stats& stats() const noexcept;
  void ResetStats() noexcept;

  /// 索引里的块数（含 `kPartial`）与占用字节。
  std::size_t size() const noexcept;
  std::uint64_t bytes() const noexcept;

  /// 查询一个块。不存在返回 `UV_ENOENT`。
  Result<Info> Get(Group group) const;

  /// 列出全部块，或某一状态的块（顺序按 `Group` 升序，稳定）。
  std::vector<Info> List() const;
  std::vector<Info> List(State state) const;

  /// 是否可服务（等价于 `Get().state == kSealed`，不存在时为 false）。
  bool Sealed(Group group) const noexcept;

  /// 写入一片。块不存在则新建为 `kPartial`。
  ///
  /// `expected_pieces` 非 0 时记进 meta（用于封块时判"片是否到齐"）；重复写入只更新不改计数。
  /// 已封块返回 `UV_EEXIST`（封块是单向门，要改就整块重来）。
  Result<void> PutPiece(Group group, Index index, std::span<const std::byte> data,
                        std::uint32_t expected_pieces = 0);

  /// 校验并封块：按 `0..n-1` 顺序流式算摘要，`expected_digest` 非空时比对。
  ///
  /// 成功返回二进制摘要（长度 = `hash::DigestSize(algorithm)`）。
  /// 失败：片不齐/序号不连续 → `UV_ENOENT`（**块仍是 `kPartial`，可以继续补片**）；
  /// 摘要不符 → `UV_EPROTO`（块进隔离区，`corruptions` +1）；
  /// 算法不可用 → `UV_ENOTSUP`。
  Result<std::string> Seal(Group group, std::span<const std::byte> expected_digest = {});

  /// 重新校验一个已封块（启动时不重算摘要，因为那会把启动时间绑在数据量上）。
  /// 不符 → 隔离并返回 `UV_EPROTO`。
  Result<void> Verify(Group group);

  /// 读一片。只有 `kSealed` 可读：不存在 → `UV_ENOENT`，还没封 → `UV_EAGAIN`。
  Result<std::vector<std::byte>> Read(Group group, Index index) const;

  /// 删除一个块（删目录 + 出索引）。不存在 → `UV_ENOENT`。
  Result<void> Erase(Group group);

  /// 刷新 LRU 时间戳（配额淘汰用它选victim）。淘汰只看内存里的值，
  /// 落盘发生在封块/淘汰/退出时——"谁最久没被用"不需要秒级精度。
  void Touch(Group group) noexcept;

 private:
  struct Impl;
  explicit Store(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace block
}  // namespace uvpp

#endif  // UVPP_BLOCK_H_
