// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_RESOURCE_DOWNLOADER_H_
#define UVPP_PCDN_RESOURCE_DOWNLOADER_H_

/// @file downloader.h
/// @brief PCDN 客户端下载器内核（T7）：乱序 piece 重组、缺片补请、block 校验、节点熔断与退避。
///
/// 这一层同样不碰网络：`BlockReassembler` 是一个固定长度的块缓冲区 + piece 位图，
/// `NodeHealthTracker` 是一张按 `node_id` 记录的评分表。两者都可以在单测里把
/// 「乱序到达」「重复到达」「缺片」「越界写入」「hash 不符」「节点连续失败熔断后恢复」
/// 穷举掉。
///
/// 四条硬规则（§9.3、§11.2、§11.3）：
///
/// 1. **按 `piece_id` 写入，不按到达顺序拼接**；`piece_id` 是全局编号，
///    `piece_id / 8192` 必须等于当前 `block_id`，否则是越界写入，当场拒绝。
/// 2. **重复 piece 以相同数据为准**（覆盖写同一偏移，幂等），但计入 `duplicate_count`：
///    重复率高说明请求批次重叠或网络重传，是调度问题的信号。
/// 3. **hash 不符时丢弃完成状态**：`Verify()` 失败后调用方必须 `Reset()` 重下，
///    绝不能把半对的块标记完成。
/// 4. **硬错误立即熔断，软错误退避重试**；退避带确定性抖动（指数 + 由 `node_id` 派生的 ±20%），
///    避免同一时刻整个集群的客户端一起去打同一个刚恢复的节点。

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/pcdn/resource/file_id.h>

namespace uvpp {
namespace pcdn {
namespace resource {

// ---------------------------------------------------------------------------
// block 重组
// ---------------------------------------------------------------------------

/// 一个 block 的重组缓冲区。
///
/// 内存：`block_length` 字节（完整块 64 MiB）+ `ceil(block_length / 8192)` 位的位图。
/// 不按到达顺序追加——每个 piece 直接写到 `index * 8192`，乱序到达不需要额外排序缓冲。
class UVPP_API BlockReassembler {
 public:
  /// `block_length` 必须 > 0 且 <= `kBlockSize`；`expected_hash` 不能全 0。
  static Result<std::unique_ptr<BlockReassembler>> Create(std::uint32_t block_id,
                                                          std::uint64_t block_length,
                                                          const Digest& expected_hash);

  BlockReassembler(const BlockReassembler&) = delete;
  BlockReassembler& operator=(const BlockReassembler&) = delete;
  ~BlockReassembler();

  /// 写入一个 piece（全局 `piece_id`）。
  ///
  /// 错误：`UV_EINVAL`（越界：不属于这个 block，或 index 超出块内片数）、
  /// `UV_EPROTO`（数据长度与期望不符：完整块 8192，末尾片可能更短）。
  /// 重复写入同一个 piece 返回成功，`duplicate_count()` 加一。
  Result<void> AddPiece(std::uint32_t global_piece_id, std::span<const std::uint8_t> data);

  /// 该块完整了没有（所有片都到齐）。
  bool Complete() const noexcept;
  std::uint32_t block_id() const noexcept;
  std::uint32_t piece_count() const noexcept;
  std::uint32_t present_count() const noexcept;
  std::uint64_t duplicate_count() const noexcept;
  std::uint64_t block_length() const noexcept;

  /// 还缺的全局 piece ID（升序），最多 `max_count` 个（0 = 全部）。
  /// 直接能喂给 `PieceRequest::piece_ids`。
  std::vector<std::uint32_t> MissingPieces(std::uint32_t max_count = 0) const;

  /// 完整性 + 长度 + SHA-256 校验。
  ///
  /// * 有缺片 → `UV_EAGAIN`（可恢复：继续补请）；
  /// * hash 不符 → `UV_EPROTO`（必须 `Reset()` 重下，并惩罚提供数据的节点）。
  ///
  /// 只有所有片到齐才计算 hash，缺片时不会白扫 64 MiB。
  Result<void> Verify();

  /// 丢弃全部已收数据与完成状态（hash 不符/换节点重下时调用）。
  void Reset() noexcept;

  /// 组装好的块字节（`block_length` 字节）。未完成时内容未定义，调用方应先 `Complete()`。
  std::span<const std::uint8_t> data() const noexcept;

 private:
  struct Impl;
  explicit BlockReassembler(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// 节点健康 / 熔断 / 退避
// ---------------------------------------------------------------------------

/// §11.2 第 5、6 条的两类错误。
enum class FailureKind : std::uint8_t {
  kHard = 0,  ///< block hash 不符、ticket 失败、资源身份不符：立即换节点并惩罚
  kSoft = 1,  ///< 超时、限流、临时不可用：退避重试
};

struct UVPP_API NodeHealthOptions {
  /// 软错误连续多少次才熔断（硬错误 1 次就熔断）。
  std::uint32_t soft_failure_threshold = 3;
  /// 退避基数（毫秒）：第 n 次连续失败等待 `base * 2^(n-1)`，上限 `max_backoff_ms`。
  std::uint64_t base_backoff_ms = 500;
  std::uint64_t max_backoff_ms = 30'000;
  /// EMA 平滑系数：新样本占 1/N。N=4 时一次 2 秒的抖动不会让排名立刻翻转。
  std::uint32_t rtt_ema_window = 4;
  /// 没有 RTT 样本时的排序代价（微秒）。与 P4 的 `kUnknownRtt` 同一取向：没测过不等于快。
  std::uint32_t unknown_rtt_penalty_us = 20'000;
  /// 每次失败在排序分数上加的惩罚（微秒），按连续失败次数线性累加。
  std::uint32_t failure_penalty_us = 50'000;
};

/// 某个节点的当前状态快照（值语义，供日志/指标使用）。
struct UVPP_API NodeHealth {
  std::uint32_t consecutive_failures = 0;
  std::uint32_t total_success = 0;
  std::uint32_t total_failures = 0;
  std::uint32_t ema_rtt_us = 0;  ///< 0 = 还没有样本
  bool circuit_open = false;
  std::int64_t open_until_ms = 0;
};

/// 节点健康表。单线程使用（与 `cache`/`TokenBucket` 同约定）。
class UVPP_API NodeHealthTracker {
 public:
  explicit NodeHealthTracker(NodeHealthOptions options = {});
  ~NodeHealthTracker();

  NodeHealthTracker(const NodeHealthTracker&) = delete;
  NodeHealthTracker& operator=(const NodeHealthTracker&) = delete;

  /// 一次成功：清连续失败、关熔断、更新 EMA RTT。
  void OnSuccess(std::string_view node_id, std::uint32_t rtt_us, std::int64_t now_ms);

  /// 一次失败。硬错误直接熔断；软错误累计到阈值才熔断。
  void OnFailure(std::string_view node_id, FailureKind kind, std::int64_t now_ms);

  /// 该节点现在能不能用（熔断未到期 = false）。
  bool Available(std::string_view node_id, std::int64_t now_ms) const;

  /// 下一次重试前应等待的毫秒数（含 ±20% 确定性抖动），调用方用于调度延后。
  /// 没有失败记录返回 0。
  std::uint64_t RetryDelayMs(std::string_view node_id, std::int64_t now_ms) const;

  /// 排序分数（微秒当量，**越小越好**）：EMA RTT（没有样本用 `unknown_rtt_penalty_us`）
  /// + 连续失败次数 × `failure_penalty_us`。熔断中的节点额外 +1 天，等价于排到最后。
  std::uint64_t Score(std::string_view node_id) const;

  NodeHealth Snapshot(std::string_view node_id) const;
  std::size_t size() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_PCDN_RESOURCE_DOWNLOADER_H_