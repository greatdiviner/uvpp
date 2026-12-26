// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/downloader.h>

#include <uv.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <utility>

#include <uvpp/core/hash.h>
#include <uvpp/pcdn/resource/layout.h>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

bool IsZeroDigest(const Digest& digest) noexcept {
  for (std::uint8_t byte : digest) {
    if (byte != 0) return false;
  }
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// BlockReassembler
// ---------------------------------------------------------------------------

struct BlockReassembler::Impl {
  std::uint32_t block_id = 0;
  std::uint64_t block_length = 0;
  Digest expected_hash{};
  std::uint32_t piece_count = 0;
  std::vector<std::uint8_t> buffer;
  std::vector<std::uint8_t> present;
  std::uint32_t present_count = 0;
  std::uint64_t duplicate_count = 0;

  /// 第 index 片应有的字节数：完整片 8192，末尾片按余数。
  std::uint32_t ExpectedPieceLength(std::uint32_t index) const noexcept {
    const std::uint64_t offset = static_cast<std::uint64_t>(index) * kPieceSize;
    const std::uint64_t remain = block_length - offset;
    return remain >= kPieceSize ? kPieceSize : static_cast<std::uint32_t>(remain);
  }
};

Result<std::unique_ptr<BlockReassembler>> BlockReassembler::Create(std::uint32_t block_id,
                                                                    std::uint64_t block_length,
                                                                    const Digest& expected_hash) {
  if (block_length == 0 || block_length > kBlockSize) return Error(UV_EINVAL);
  if (IsZeroDigest(expected_hash)) return Error(UV_EINVAL);
  const std::uint64_t count = (block_length + kPieceSize - 1) / kPieceSize;
  if (count == 0 || count > kPiecesPerBlock) return Error(UV_EINVAL);

  auto impl = std::make_unique<Impl>();
  impl->block_id = block_id;
  impl->block_length = block_length;
  impl->expected_hash = expected_hash;
  impl->piece_count = static_cast<std::uint32_t>(count);
  impl->buffer.resize(static_cast<std::size_t>(block_length));
  impl->present.assign(impl->piece_count, 0);
  return std::unique_ptr<BlockReassembler>(new BlockReassembler(std::move(impl)));
}

BlockReassembler::BlockReassembler(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

BlockReassembler::~BlockReassembler() = default;

Result<void> BlockReassembler::AddPiece(std::uint32_t global_piece_id,
                                        std::span<const std::uint8_t> data) {
  if (impl_ == nullptr) return Error(UV_EINVAL);
  // 全局编号 → 块号：不属于这个块的片直接拒绝（越界写入防线第一条）。
  if (PieceLayout::BlockOf(global_piece_id) != impl_->block_id) return Error(UV_EINVAL);
  const std::uint32_t index = PieceLayout::IndexInBlock(global_piece_id);
  if (index >= impl_->piece_count) return Error(UV_EINVAL);
  const std::uint32_t expected = impl_->ExpectedPieceLength(index);
  if (data.size() != expected) return Error(UV_EPROTO);

  const std::size_t offset = static_cast<std::size_t>(index) * kPieceSize;
  if (offset + expected > impl_->buffer.size()) return Error(UV_EINVAL);  // 双保险
  if (!data.empty()) std::memcpy(impl_->buffer.data() + offset, data.data(), expected);
  if (impl_->present[index] != 0) {
    // 重复到达：以相同数据为准（已覆盖写同一偏移），只计数。
    ++impl_->duplicate_count;
    return {};
  }
  impl_->present[index] = 1;
  ++impl_->present_count;
  return {};
}

bool BlockReassembler::Complete() const noexcept {
  return impl_ != nullptr && impl_->present_count == impl_->piece_count;
}

std::uint32_t BlockReassembler::block_id() const noexcept { return impl_ != nullptr ? impl_->block_id : 0; }
std::uint32_t BlockReassembler::piece_count() const noexcept { return impl_ != nullptr ? impl_->piece_count : 0; }
std::uint32_t BlockReassembler::present_count() const noexcept { return impl_ != nullptr ? impl_->present_count : 0; }
std::uint64_t BlockReassembler::duplicate_count() const noexcept { return impl_ != nullptr ? impl_->duplicate_count : 0; }
std::uint64_t BlockReassembler::block_length() const noexcept { return impl_ != nullptr ? impl_->block_length : 0; }

std::vector<std::uint32_t> BlockReassembler::MissingPieces(std::uint32_t max_count) const {
  std::vector<std::uint32_t> missing;
  if (impl_ == nullptr) return missing;
  const std::uint32_t limit = max_count == 0 ? impl_->piece_count : max_count;
  for (std::uint32_t index = 0; index < impl_->piece_count && missing.size() < limit; ++index) {
    if (impl_->present[index] == 0) {
      missing.push_back(impl_->block_id * kPiecesPerBlock + index);
    }
  }
  return missing;
}

Result<void> BlockReassembler::Verify() {
  if (impl_ == nullptr) return Error(UV_EINVAL);
  if (impl_->present_count != impl_->piece_count) return Error(UV_EAGAIN);
  auto hasher = hash::Create(hash::Algorithm::kSha256);
  if (!hasher) return Error(hasher.error());
  auto updated = (*hasher)->Update(std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(impl_->buffer.data()), impl_->buffer.size()));
  if (!updated) return Error(updated.error());
  auto digest = (*hasher)->Finish();
  if (!digest) return Error(digest.error());
  if (digest->size() != kDigestBytes) return Error(UV_EPROTO);
  if (std::memcmp(digest->data(), impl_->expected_hash.data(), kDigestBytes) != 0) {
    return Error(UV_EPROTO);
  }
  return {};
}

void BlockReassembler::Reset() noexcept {
  if (impl_ == nullptr) return;
  std::fill(impl_->buffer.begin(), impl_->buffer.end(), std::uint8_t{0});
  std::fill(impl_->present.begin(), impl_->present.end(), std::uint8_t{0});
  impl_->present_count = 0;
  // duplicate_count 不清：它统计的是这次下载过程的重传/重叠，重下后仍然有意义。
}

std::span<const std::uint8_t> BlockReassembler::data() const noexcept {
  if (impl_ == nullptr) return {};
  return std::span<const std::uint8_t>(impl_->buffer.data(), impl_->buffer.size());
}

// ---------------------------------------------------------------------------
// NodeHealthTracker
// ---------------------------------------------------------------------------

struct NodeHealthTracker::Impl {
  NodeHealthOptions options;
  std::map<std::string, NodeHealth, std::less<>> table;

  NodeHealth& Touch(std::string_view node_id) {
    auto it = table.find(node_id);
    if (it == table.end()) {
      it = table.emplace(std::string(node_id), NodeHealth{}).first;
    }
    return it->second;
  }

  NodeHealth* Find(std::string_view node_id) {
    auto it = table.find(node_id);
    return it == table.end() ? nullptr : &it->second;
  }
  const NodeHealth* Find(std::string_view node_id) const {
    auto it = table.find(node_id);
    return it == table.end() ? nullptr : &it->second;
  }

  /// 指数退避：`base * 2^(attempt-1)`，封顶 `max_backoff_ms`。
  std::uint64_t BackoffMs(std::uint32_t attempt) const {
    if (attempt == 0) return 0;
    std::uint64_t delay = options.base_backoff_ms;
    for (std::uint32_t i = 1; i < attempt && delay < options.max_backoff_ms; ++i) {
      delay *= 2;
    }
    return std::min(delay, options.max_backoff_ms);
  }

  /// 确定性抖动：由 `node_id` 与尝试次数派生 ±20%，同一节点同一次失败得到同一个值
  /// （可重放、可断言），不同节点互相错开。
  std::uint64_t Jittered(std::string_view node_id, std::uint32_t attempt, std::uint64_t base) const {
    if (base == 0) return 0;
    std::uint64_t hash = 1469598103934665603ull;
    for (char c : node_id) {
      hash = (hash ^ static_cast<std::uint8_t>(c)) * 1099511628211ull;
    }
    hash ^= static_cast<std::uint64_t>(attempt) * 0x9E3779B97F4A7C15ull;
    hash *= 1099511628211ull;
    // 0..40 → 800‰..1200‰，即 ±20%。
    const std::uint64_t permille = 800 + (hash % 41) * 10;
    return base * permille / 1000;
  }
};

NodeHealthTracker::NodeHealthTracker(NodeHealthOptions options)
    : impl_(std::make_unique<Impl>()) {
  if (options.soft_failure_threshold == 0) options.soft_failure_threshold = 1;
  if (options.rtt_ema_window == 0) options.rtt_ema_window = 1;
  if (options.base_backoff_ms == 0) options.base_backoff_ms = 1;
  if (options.max_backoff_ms < options.base_backoff_ms) {
    options.max_backoff_ms = options.base_backoff_ms;
  }
  impl_->options = options;
}

NodeHealthTracker::~NodeHealthTracker() = default;

void NodeHealthTracker::OnSuccess(std::string_view node_id, std::uint32_t rtt_us,
                                  std::int64_t /*now_ms*/) {
  NodeHealth& health = impl_->Touch(node_id);
  ++health.total_success;
  health.consecutive_failures = 0;
  health.circuit_open = false;
  health.open_until_ms = 0;
  if (health.ema_rtt_us == 0) {
    health.ema_rtt_us = rtt_us;
  } else {
    const std::uint64_t n = impl_->options.rtt_ema_window;
    health.ema_rtt_us = static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(health.ema_rtt_us) * (n - 1) + rtt_us) / n);
  }
}

void NodeHealthTracker::OnFailure(std::string_view node_id, FailureKind kind,
                                  std::int64_t now_ms) {
  NodeHealth& health = impl_->Touch(node_id);
  ++health.total_failures;
  ++health.consecutive_failures;
  const bool should_open =
      kind == FailureKind::kHard ||
      health.consecutive_failures >= impl_->options.soft_failure_threshold;
  if (should_open) {
    health.circuit_open = true;
    health.open_until_ms =
        now_ms + static_cast<std::int64_t>(impl_->BackoffMs(health.consecutive_failures));
  }
}

bool NodeHealthTracker::Available(std::string_view node_id, std::int64_t now_ms) const {
  const NodeHealth* health = impl_->Find(node_id);
  if (health == nullptr) return true;
  if (!health->circuit_open) return true;
  return now_ms >= health->open_until_ms;
}

std::uint64_t NodeHealthTracker::RetryDelayMs(std::string_view node_id,
                                              std::int64_t /*now_ms*/) const {
  const NodeHealth* health = impl_->Find(node_id);
  if (health == nullptr || health->consecutive_failures == 0) return 0;
  const std::uint64_t base = impl_->BackoffMs(health->consecutive_failures);
  return impl_->Jittered(node_id, health->consecutive_failures, base);
}

std::uint64_t NodeHealthTracker::Score(std::string_view node_id) const {
  const NodeHealth* health = impl_->Find(node_id);
  std::uint64_t score = impl_->options.unknown_rtt_penalty_us;
  if (health == nullptr) return score;
  if (health->ema_rtt_us != 0) score = health->ema_rtt_us;
  score += static_cast<std::uint64_t>(health->consecutive_failures) *
           impl_->options.failure_penalty_us;
  if (health->circuit_open) score += 86'400'000ull;  // 一天的微秒数：排到最后
  return score;
}

NodeHealth NodeHealthTracker::Snapshot(std::string_view node_id) const {
  const NodeHealth* health = impl_->Find(node_id);
  return health == nullptr ? NodeHealth{} : *health;
}

std::size_t NodeHealthTracker::size() const noexcept { return impl_->table.size(); }

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp