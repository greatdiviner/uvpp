// Tests for pcdn::resource's client downloader kernel (T7): out-of-order piece
// reassembly, dedupe, missing-piece补请, block SHA-256 verification, node health,
// circuit breaker and backoff. Case numbering follows 任务书 §9.3 / §11.2 / §11.3.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/core/hash.h>
#include <uvpp/pcdn/resource/downloader.h>
#include <uvpp/pcdn/resource/layout.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {

using uvpp::pcdn::resource::BlockReassembler;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::FailureKind;
using uvpp::pcdn::resource::NodeHealthOptions;
using uvpp::pcdn::resource::NodeHealthTracker;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 19);
  }
  return digest;
}

Digest Sha256(const std::vector<std::uint8_t>& bytes) {
  auto digest = uvpp::hash::Digest(
      uvpp::hash::Algorithm::kSha256,
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()));
  CHECK_TRUE(digest.has_value());
  Digest out{};
  std::memcpy(out.data(), digest->data(), out.size());
  return out;
}

std::vector<std::uint8_t> MakeData(std::size_t size, std::uint8_t seed = 0x5A) {
  std::vector<std::uint8_t> out(size);
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<std::uint8_t>(seed + i * 31 + (i >> 8));
  }
  return out;
}

std::span<const std::uint8_t> PieceSlice(const std::vector<std::uint8_t>& data,
                                       std::uint32_t index) {
  const std::size_t begin = static_cast<std::size_t>(index) * 8192;
  const std::size_t len = std::min<std::size_t>(8192, data.size() - begin);
  return std::span<const std::uint8_t>(data.data() + begin, len);
}

std::shared_ptr<BlockReassembler> Reassembler(std::uint32_t block_id, std::uint64_t length,
                                             const Digest& hash) {
  auto created = BlockReassembler::Create(block_id, length, hash);
  CHECK_TRUE(created.has_value());
  return std::shared_ptr<BlockReassembler>(std::move(*created));
}

// ---------------------------------------------------------------------------
// 参数与边界
// ---------------------------------------------------------------------------

UVPP_TEST(block_downloader, reassembler_rejects_bad_create_arguments) {
  CHECK_EQ(BlockReassembler::Create(0, 0, MakeDigest(1)).error(), UV_EINVAL);
  CHECK_EQ(BlockReassembler::Create(0, 67108865ull, MakeDigest(1)).error(), UV_EINVAL);
  CHECK_EQ(BlockReassembler::Create(0, 8192, Digest{}).error(), UV_EINVAL);
}

UVPP_TEST(block_downloader, piece_count_rounds_up_and_last_piece_is_short) {
  auto small = Reassembler(0, 20000, MakeDigest(1));
  CHECK_EQ(small->piece_count(), std::uint32_t{3});
  CHECK_EQ(small->block_length(), std::uint64_t{20000});

  auto exact = Reassembler(0, 16384, MakeDigest(1));
  CHECK_EQ(exact->piece_count(), std::uint32_t{2});

  auto full = Reassembler(1, 67108864ull, MakeDigest(1));
  CHECK_EQ(full->piece_count(), std::uint32_t{8192});
}

// ---------------------------------------------------------------------------
// 乱序、重复、缺片、越界（§9.3 的第 4–9 条）
// ---------------------------------------------------------------------------

UVPP_TEST(block_downloader, out_of_order_pieces_reassemble_byte_exact) {
  const std::uint64_t length = 20000;  // 3 片：8192 + 8192 + 3616
  const auto source = MakeData(length);
  const Digest hash = Sha256(source);
  auto reassembler = Reassembler(0, length, hash);

  // 倒序到达
  for (std::uint32_t index : {2u, 1u, 0u}) {
    CHECK_TRUE(reassembler->AddPiece(index, PieceSlice(source, index)).has_value());
  }
  CHECK_TRUE(reassembler->Complete());
  CHECK_EQ(reassembler->present_count(), std::uint32_t{3});
  CHECK_TRUE(reassembler->MissingPieces().empty());
  CHECK_TRUE(reassembler->Verify().has_value());
  CHECK_EQ(reassembler->data().size(), static_cast<std::size_t>(length));
  CHECK_EQ(std::memcmp(reassembler->data().data(), source.data(), length), 0);
}

UVPP_TEST(block_downloader, incomplete_block_reports_missing_pieces_in_order) {
  const std::uint64_t length = 20000;
  const auto source = MakeData(length);
  auto reassembler = Reassembler(7, length, Sha256(source));

  // 只给第 1 片（全局 piece_id = 7 * 8192 + 1）
  CHECK_TRUE(reassembler->AddPiece(7 * 8192 + 1, PieceSlice(source, 1)).has_value());
  CHECK_FALSE(reassembler->Complete());
  CHECK_EQ(static_cast<int>(reassembler->Verify().error()), UV_EAGAIN);

  auto missing = reassembler->MissingPieces();
  CHECK_EQ(missing.size(), std::size_t{2});
  CHECK_EQ(missing[0], 7 * 8192 + 0);
  CHECK_EQ(missing[1], 7 * 8192 + 2);

  // 限流批量补请：一次只取 1 个
  auto one = reassembler->MissingPieces(1);
  CHECK_EQ(one.size(), std::size_t{1});
  CHECK_EQ(one[0], 7 * 8192 + 0);
}

UVPP_TEST(block_downloader, duplicate_piece_is_idempotent_and_counted) {
  const std::uint64_t length = 20000;
  const auto source = MakeData(length);
  auto reassembler = Reassembler(0, length, Sha256(source));

  for (std::uint32_t index : {0u, 1u, 2u}) {
    CHECK_TRUE(reassembler->AddPiece(index, PieceSlice(source, index)).has_value());
  }
  // 再把第 1 片发一遍（网络重传 / 批次重叠）
  CHECK_TRUE(reassembler->AddPiece(1, PieceSlice(source, 1)).has_value());
  CHECK_TRUE(reassembler->AddPiece(1, PieceSlice(source, 1)).has_value());
  CHECK_EQ(reassembler->duplicate_count(), std::uint64_t{2});
  CHECK_EQ(reassembler->present_count(), std::uint32_t{3});
  CHECK_TRUE(reassembler->Complete());
  CHECK_TRUE(reassembler->Verify().has_value());
}

UVPP_TEST(block_downloader, out_of_range_writes_are_rejected) {
  const std::uint64_t length = 20000;
  const auto source = MakeData(length);
  auto reassembler = Reassembler(0, length, Sha256(source));

  // 属于另一个 block 的片：block_id = 1
  CHECK_EQ(reassembler->AddPiece(8192, PieceSlice(source, 0)).error(), UV_EINVAL);
  // 本块内 index 越界（只有 3 片，index 3 不存在）
  CHECK_EQ(reassembler->AddPiece(3, PieceSlice(source, 0)).error(), UV_EINVAL);
  // 越界写入不得改变已完成状态
  CHECK_EQ(reassembler->present_count(), std::uint32_t{0});
}

UVPP_TEST(block_downloader, wrong_piece_length_is_rejected) {
  const std::uint64_t length = 20000;
  const auto source = MakeData(length);
  auto reassembler = Reassembler(0, length, Sha256(source));

  // 完整片必须是 8192
  const std::vector<std::uint8_t> short_piece(8000, 0x11);
  CHECK_EQ(reassembler->AddPiece(0, short_piece).error(), UV_EPROTO);
  // 末尾片必须是 3616，给 8192 不行
  CHECK_EQ(reassembler->AddPiece(2, PieceSlice(source, 0)).error(), UV_EPROTO);
  CHECK_EQ(reassembler->present_count(), std::uint32_t{0});
}

UVPP_TEST(block_downloader, wrong_hash_fails_verify_and_reset_clears_completion) {
  const std::uint64_t length = 20000;
  const auto source = MakeData(length);
  auto reassembler = Reassembler(0, length, MakeDigest(0x99));  // 故意给错 hash

  for (std::uint32_t index : {0u, 1u, 2u}) {
    CHECK_TRUE(reassembler->AddPiece(index, PieceSlice(source, index)).has_value());
  }
  CHECK_TRUE(reassembler->Complete());
  // 完整但 hash 不符：不能标记完成
  CHECK_EQ(reassembler->Verify().error(), UV_EPROTO);

  reassembler->Reset();
  CHECK_FALSE(reassembler->Complete());
  CHECK_EQ(reassembler->present_count(), std::uint32_t{0});
  CHECK_EQ(reassembler->MissingPieces().size(), std::size_t{3});

  // 重下后所有片到齐，且这次用正确 hash 验证通过
  auto good = Reassembler(0, length, Sha256(source));
  for (std::uint32_t index : {0u, 1u, 2u}) {
    CHECK_TRUE(good->AddPiece(index, PieceSlice(source, index)).has_value());
  }
  CHECK_TRUE(good->Verify().has_value());
}

UVPP_TEST(block_downloader, different_block_id_same_content_is_not_accepted_for_the_wrong_block) {
  // 同一份内容可以出现在两个块里（比如全零块），但 block_id 必须对得上。
  const std::uint64_t length = 8192;
  const auto source = MakeData(length, 0);
  auto block0 = Reassembler(0, length, Sha256(source));
  auto block1 = Reassembler(1, length, Sha256(source));

  // 写进 block1 的必须是全局 piece_id 8192，而不是 0
  CHECK_EQ(block1->AddPiece(0, PieceSlice(source, 0)).error(), UV_EINVAL);
  CHECK_TRUE(block1->AddPiece(8192, PieceSlice(source, 0)).has_value());
  CHECK_TRUE(block1->Complete());
  CHECK_TRUE(block1->Verify().has_value());
  CHECK_FALSE(block0->Complete());
}

// ---------------------------------------------------------------------------
// 端到端：乱序 + 重复 + 丢片补请（§17.6 数据面验收）
// ---------------------------------------------------------------------------

UVPP_TEST(block_downloader, end_to_end_shuffled_duplicated_lossy_delivery_converges) {
  const std::uint64_t length = 20000 + 8192 * 5;  // 8 片，末尾片仍是 3616
  const auto source = MakeData(length, 0x21);
  const Digest hash = Sha256(source);
  auto reassembler = Reassembler(3, length, hash);

  std::mt19937 rng(42);
  // 模拟 3 轮：每轮按随机顺序送一批，故意丢掉一些片
  for (int round = 0; round < 3 && !reassembler->Complete(); ++round) {
    auto missing = reassembler->MissingPieces();
    std::shuffle(missing.begin(), missing.end(), rng);
    for (std::uint32_t global_id : missing) {
      if (rng() % 4 == 0) continue;  // 丢包：留到下一轮补请
      const std::uint32_t index = global_id % 8192;
      CHECK_TRUE(reassembler->AddPiece(global_id, PieceSlice(source, index)).has_value());
      if (rng() % 5 == 0) {
        // 重复到达
        CHECK_TRUE(reassembler->AddPiece(global_id, PieceSlice(source, index)).has_value());
      }
    }
  }
  CHECK_TRUE(reassembler->Complete());
  CHECK_TRUE(reassembler->Verify().has_value());
  CHECK_EQ(std::memcmp(reassembler->data().data(), source.data(), length), 0);
  // block hash 与整文件 SHA-256 一致（单块文件时二者相同）
  CHECK_EQ(std::memcmp(reassembler->data().data(), source.data(), length), 0);
}

// ---------------------------------------------------------------------------
// 节点健康：熔断、退避、评分（§11.2 第 4–8 条）
// ---------------------------------------------------------------------------

UVPP_TEST(block_downloader, hard_failure_opens_circuit_immediately) {
  NodeHealthTracker tracker;
  CHECK_TRUE(tracker.Available("node-a", 0));

  tracker.OnFailure("node-a", FailureKind::kHard, 1'000);
  CHECK_FALSE(tracker.Available("node-a", 1'000));
  // 500ms 基数：1s 时还在熔断
  CHECK_FALSE(tracker.Available("node-a", 1'400));
  // 到期自动恢复
  CHECK_TRUE(tracker.Available("node-a", 1'600));

  auto snapshot = tracker.Snapshot("node-a");
  CHECK_TRUE(snapshot.circuit_open);
  CHECK_EQ(snapshot.consecutive_failures, std::uint32_t{1});
  CHECK_EQ(snapshot.total_failures, std::uint32_t{1});
}

UVPP_TEST(block_downloader, soft_failures_need_threshold_before_circuit_opens) {
  NodeHealthTracker tracker;  // 默认 soft_failure_threshold = 3
  tracker.OnFailure("node-b", FailureKind::kSoft, 1'000);
  CHECK_TRUE(tracker.Available("node-b", 1'000));
  tracker.OnFailure("node-b", FailureKind::kSoft, 1'000);
  CHECK_TRUE(tracker.Available("node-b", 1'000));
  tracker.OnFailure("node-b", FailureKind::kSoft, 1'000);
  CHECK_FALSE(tracker.Available("node-b", 1'000));
  CHECK_TRUE(tracker.Available("node-b", 1'000 + 4'000));  // 500 * 2^2 = 2000 名义，抖动 ±20%
}

UVPP_TEST(block_downloader, success_resets_failures_and_closes_circuit) {
  NodeHealthTracker tracker;
  tracker.OnFailure("node-c", FailureKind::kHard, 0);
  CHECK_FALSE(tracker.Available("node-c", 0));
  tracker.OnSuccess("node-c", 12'000, 5'000);
  CHECK_TRUE(tracker.Available("node-c", 5'000));
  auto snapshot = tracker.Snapshot("node-c");
  CHECK_FALSE(snapshot.circuit_open);
  CHECK_EQ(snapshot.consecutive_failures, std::uint32_t{0});
  CHECK_EQ(snapshot.ema_rtt_us, std::uint32_t{12'000});
  CHECK_EQ(snapshot.total_success, std::uint32_t{1});
  CHECK_EQ(tracker.RetryDelayMs("node-c", 5'000), std::uint64_t{0});
}

UVPP_TEST(block_downloader, backoff_grows_exponentially_caps_and_jitters_within_twenty_percent) {
  NodeHealthOptions options;
  options.base_backoff_ms = 500;
  options.max_backoff_ms = 8'000;
  options.soft_failure_threshold = 100;  // 全程不熔断，只看退避
  NodeHealthTracker tracker(options);

  std::vector<std::uint64_t> nominal{500, 1000, 2000, 4000, 8000, 8000, 8000};
  for (std::size_t i = 0; i < nominal.size(); ++i) {
    tracker.OnFailure("node-d", FailureKind::kSoft, 0);
    const std::uint64_t delay = tracker.RetryDelayMs("node-d", 0);
    CHECK_GE(delay, nominal[i] * 80 / 100);
    CHECK_GE(nominal[i] * 120 / 100, delay);
    // 同一次失败重复查询结果一致（确定性抖动，可重放）
    CHECK_EQ(tracker.RetryDelayMs("node-d", 0), delay);
  }
}

UVPP_TEST(block_downloader, score_prefers_healthy_then_failing_then_open_nodes) {
  NodeHealthTracker tracker;
  // 健康节点：RTT 10ms
  tracker.OnSuccess("healthy", 10'000, 0);
  // 失败一次的软错误节点：RTT 10ms + 1 次失败惩罚 50ms = 60ms
  tracker.OnSuccess("flaky", 10'000, 0);
  tracker.OnFailure("flaky", FailureKind::kSoft, 100);
  // 熔断中的节点
  tracker.OnSuccess("open", 1'000, 0);
  tracker.OnFailure("open", FailureKind::kHard, 100);
  // 没测过的节点：unknown_rtt_penalty_us = 20ms

  const auto healthy = tracker.Score("healthy");
  const auto flaky = tracker.Score("flaky");
  const auto open = tracker.Score("open");
  const auto unknown = tracker.Score("never-seen");

  CHECK_EQ(healthy, std::uint64_t{10'000});
  CHECK_EQ(flaky, std::uint64_t{10'000 + 50'000});
  CHECK_EQ(unknown, std::uint64_t{20'000});
  CHECK(healthy < unknown);
  CHECK(unknown < flaky);
  CHECK(flaky < open);
}

UVPP_TEST(block_downloader, ema_rtt_smooths_single_spike) {
  NodeHealthOptions options;
  options.rtt_ema_window = 4;
  NodeHealthTracker tracker(options);
  for (int i = 0; i < 8; ++i) tracker.OnSuccess("n", 10'000, 0);
  CHECK_EQ(tracker.Snapshot("n").ema_rtt_us, std::uint32_t{10'000});

  // 一次 1s 的抖动：EMA = (10000*3 + 1'000'000)/4 = 257500，但一次不算致命
  tracker.OnSuccess("n", 1'000'000, 0);
  const auto after_spike = tracker.Snapshot("n").ema_rtt_us;
  CHECK(after_spike > 10'000);
  CHECK(after_spike < 1'000'000);
  // 之后恢复正常 RTT，EMA 逐步回落
  for (int i = 0; i < 12; ++i) tracker.OnSuccess("n", 10'000, 0);
  CHECK(tracker.Snapshot("n").ema_rtt_us < 30'000);
}

}  // namespace