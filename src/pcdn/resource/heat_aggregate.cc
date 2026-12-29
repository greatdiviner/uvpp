// uvpp - PCDN 热度汇聚服务（S4）实现：语义层 + 内存介质。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/heat_aggregate.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace heat {
namespace {

constexpr std::uint64_t kWindow60Ms = 60u * 1000u;
constexpr std::uint64_t kWindow300Ms = 300u * 1000u;
constexpr std::uint64_t kWindow3600Ms = 3600u * 1000u;

std::uint64_t NowUnixMsImpl() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

int HexNibble(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

bool ParseLowerHexFixed(std::string_view text, std::size_t expected_len,
                        std::uint8_t* out) noexcept {
  if (text.size() != expected_len * 2) return false;
  for (std::size_t i = 0; i < expected_len; ++i) {
    const int hi = HexNibble(text[i * 2]);
    const int lo = HexNibble(text[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
  }
  return true;
}

std::string DigestHex(const resource::Digest& digest) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(digest.size() * 2);
  for (const std::uint8_t byte : digest) {
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0F]);
  }
  return out;
}

/// 严格十进制：不允许前导零（"0" 除外）、不允许符号。
bool ParseIndexDecimal(std::string_view text, std::uint32_t* out) noexcept {
  if (text.empty() || text.size() > 10) return false;
  if (text.size() > 1 && text[0] == '0') return false;
  std::uint64_t value = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return false;
    value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  }
  if (value > 0xFFFFFFFFull) return false;
  *out = static_cast<std::uint32_t>(value);
  return true;
}

std::uint64_t Fnv1a64(std::string_view text) noexcept {
  std::uint64_t hash = 14695981039346656037ull;
  for (const char ch : text) {
    hash ^= static_cast<std::uint8_t>(ch);
    hash *= 1099511628211ull;
  }
  return hash;
}

std::uint64_t MulHitsToScore(std::uint64_t hits) noexcept {
  if (hits == 0) return 0;
  if (hits > kMaxWindowScore / kScoreScale) return kMaxWindowScore;
  return hits * kScoreScale;
}

void SortWindowItemsDesc(std::vector<WindowItem>* items) {
  std::sort(items->begin(), items->end(), [](const WindowItem& a, const WindowItem& b) {
    if (a.score != b.score) return a.score > b.score;
    return a.key_text < b.key_text;
  });
}

bool IsPieceKeyText(std::string_view text) noexcept { return !text.empty() && text[0] == 'p'; }

}  // namespace

// ---------------------------------------------------------------------------
// 枚举与文本
// ---------------------------------------------------------------------------

std::string_view KindName(HeatKind kind) noexcept {
  switch (kind) {
    case HeatKind::kPiece:
      return "piece";
    case HeatKind::kFile:
      return "file";
  }
  return "";
}

HeatKey HeatKey::Piece(std::uint64_t group, std::uint32_t index) {
  HeatKey key;
  key.kind = HeatKind::kPiece;
  key.group = group;
  key.index = index;
  return key;
}

HeatKey HeatKey::File(const resource::Digest& sha256) {
  HeatKey key;
  key.kind = HeatKind::kFile;
  key.file_id_sha256 = sha256;
  return key;
}

bool HeatKey::operator==(const HeatKey& other) const noexcept {
  if (kind != other.kind) return false;
  if (kind == HeatKind::kPiece) return group == other.group && index == other.index;
  return file_id_sha256 == other.file_id_sha256;
}

std::string EncodeHeatKey(const HeatKey& key) {
  if (key.kind == HeatKind::kPiece) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "p:%016llx:", static_cast<unsigned long long>(key.group));
    std::string out(buf);
    out.append(std::to_string(key.index));
    return out;
  }
  std::string out("f:");
  out.append(DigestHex(key.file_id_sha256));
  return out;
}

Result<HeatKey> ParseHeatKey(std::string_view text) {
  if (text.size() < 3 || text[1] != ':') return Error(UV_EINVAL);
  if (text[0] == 'p') {
    const std::string_view body = text.substr(2);
    const std::size_t colon = body.find(':');
    if (colon == std::string_view::npos) return Error(UV_EINVAL);
    const std::string_view group_hex = body.substr(0, colon);
    const std::string_view index_text = body.substr(colon + 1);
    if (group_hex.size() != 16) return Error(UV_EINVAL);
    std::uint8_t bytes[8] = {};
    if (!ParseLowerHexFixed(group_hex, 8, bytes)) return Error(UV_EINVAL);
    std::uint64_t group = 0;
    for (std::size_t i = 0; i < 8; ++i) {
      group = (group << 8) | static_cast<std::uint64_t>(bytes[i]);
    }
    std::uint32_t index = 0;
    if (!ParseIndexDecimal(index_text, &index)) return Error(UV_EINVAL);
    return Result<HeatKey>(HeatKey::Piece(group, index));
  }
  if (text[0] == 'f') {
    const std::string_view hex = text.substr(2);
    resource::Digest digest{};
    if (!ParseLowerHexFixed(hex, digest.size(), digest.data())) return Error(UV_EINVAL);
    return Result<HeatKey>(HeatKey::File(digest));
  }
  return Error(UV_EINVAL);
}

std::string_view WindowName(HeatWindow window) noexcept {
  switch (window) {
    case HeatWindow::k60s:
      return "60s";
    case HeatWindow::k300s:
      return "300s";
    case HeatWindow::k3600s:
      return "3600s";
  }
  return "";
}

std::uint64_t WindowHalfLifeMs(HeatWindow window) noexcept {
  switch (window) {
    case HeatWindow::k60s:
      return kWindow60Ms;
    case HeatWindow::k300s:
      return kWindow300Ms;
    case HeatWindow::k3600s:
      return kWindow3600Ms;
  }
  return 0;
}

std::uint32_t ShardOf(std::string_view key_text, std::uint32_t shard_count) {
  if (shard_count == 0) return 0;
  return static_cast<std::uint32_t>(Fnv1a64(key_text) % shard_count);
}

std::uint64_t DecayScore(std::uint64_t score, std::uint64_t ticks) noexcept {
  if (ticks == 0) return score;
  if (ticks >= 63) return 0;
  return score >> ticks;
}

// ---------------------------------------------------------------------------
// 选项校验
// ---------------------------------------------------------------------------

Result<void> AggregatorOptions::Validate() const {
  if (shard_count == 0 || shard_count > 1024) return Error(UV_EINVAL);
  if (dedup_ttl_ms == 0 || staging_ttl_ms == 0 || lock_ttl_ms == 0) return Error(UV_EINVAL);
  if (max_deltas_per_report == 0 || max_deltas_per_report > 65536) return Error(UV_EINVAL);
  if (top_project_interval_ms == 0 || rollup_period_ms == 0) return Error(UV_EINVAL);
  if (top_n_per_shard == 0 || top_n_per_shard > 100000) return Error(UV_EINVAL);
  if (key_prefix.empty() || lock_prefix.empty()) return Error(UV_EINVAL);
  return Result<void>{};
}

// ---------------------------------------------------------------------------
// Aggregator（语义层）
// ---------------------------------------------------------------------------

namespace {

class HeatAggregator final : public Aggregator {
 public:
  HeatAggregator(std::shared_ptr<HeatStaging> staging, std::shared_ptr<HeatRollupStore> rollup,
                 AggregatorOptions options)
      : staging_(std::move(staging)), rollup_(std::move(rollup)), options_(std::move(options)) {}

  Task<Result<ReportResult>> Report(const HeatReport& report) override;
  Task<Result<RollResult>> Roll(std::uint64_t now_unix_ms) override;
  Task<Result<std::vector<TopEntry>>> Top(std::size_t limit) override;
  AggregatorStats Stats() const override { return stats_; }

 private:
  Task<Result<void>> RollShard(std::uint32_t shard, std::uint64_t now, RollResult* out);
  Task<Result<void>> RollupShard(std::uint32_t shard, std::uint64_t now, RollResult* out);

  std::shared_ptr<HeatStaging> staging_;
  std::shared_ptr<HeatRollupStore> rollup_;
  AggregatorOptions options_;
  AggregatorStats stats_{};
};

Task<Result<ReportResult>> HeatAggregator::Report(const HeatReport& report) {
  if (report.node_id.empty()) co_return Error(UV_EINVAL);
  if (report.deltas.size() > options_.max_deltas_per_report) co_return Error(UV_EMSGSIZE);
  for (const HeatDelta& delta : report.deltas) {
    if (delta.hits == 0 && delta.bytes == 0) co_return Error(UV_EINVAL);
  }
  const std::uint64_t now = report.now_unix_ms != 0 ? report.now_unix_ms : NowUnixMsImpl();

  auto marked = co_await staging_->MarkReport(report.node_id, report.epoch, report.seq,
                                              options_.dedup_ttl_ms, now);
  if (!marked) co_return Error(marked.error());
  if (!marked.value()) {
    ++stats_.duplicates;
    ReportResult result;
    result.duplicate = true;
    co_return result;
  }

  std::vector<std::vector<StagedDelta>> by_shard(options_.shard_count);
  for (const HeatDelta& delta : report.deltas) {
    std::string text = EncodeHeatKey(delta.key);
    const std::uint32_t shard = ShardOf(text, options_.shard_count);
    StagedDelta staged;
    staged.key_text = std::move(text);
    staged.hits = delta.hits;
    staged.bytes = delta.bytes;
    by_shard[shard].push_back(std::move(staged));
  }
  for (std::uint32_t shard = 0; shard < options_.shard_count; ++shard) {
    if (by_shard[shard].empty()) continue;
    auto staged = co_await staging_->Stage(shard, by_shard[shard], options_.staging_ttl_ms, now);
    if (!staged) {
      ++stats_.stage_failures;
      // 暂存写失败：撤回去重标记，让调用方用同一个 seq 重试还能被接收。
      auto rolled_back = co_await staging_->UnmarkReport(report.node_id, report.epoch, report.seq);
      static_cast<void>(rolled_back);
      co_return Error(staged.error());
    }
  }
  ++stats_.reports;
  stats_.deltas_accepted += report.deltas.size();
  ReportResult result;
  result.duplicate = false;
  result.accepted = static_cast<std::uint32_t>(report.deltas.size());
  co_return result;
}

Task<Result<void>> HeatAggregator::RollShard(std::uint32_t shard, std::uint64_t now,
                                             RollResult* out) {
  auto meta_res = co_await staging_->Meta(shard);
  if (!meta_res) co_return Error(meta_res.error());
  ShardMeta meta = meta_res.value();
  if (!meta.initialized) {
    meta.initialized = true;
    meta.tick_60s = now;
    meta.tick_300s = now;
    meta.tick_3600s = now;
    meta.top_projected_at = now;
    meta.rollup_flushed_at = now;
  }

  // 1) z3600 衰减（最老窗口，只掉不滚）。
  if (now >= meta.tick_3600s && now - meta.tick_3600s >= kWindow3600Ms) {
    const std::uint64_t ticks = (now - meta.tick_3600s) / kWindow3600Ms;
    auto items = co_await staging_->WindowAll(HeatWindow::k3600s, shard);
    if (!items) co_return Error(items.error());
    std::vector<WindowDelta> updates;
    updates.reserve(items.value().size());
    for (const WindowItem& item : items.value()) {
      updates.push_back(
          WindowDelta{item.key_text, static_cast<std::int64_t>(DecayScore(item.score, ticks))});
    }
    if (!updates.empty()) UVPP_TRY_VOID(co_await staging_->WindowSet(HeatWindow::k3600s, shard, updates));
    meta.tick_3600s += ticks * kWindow3600Ms;
    out->ticks_3600s += ticks;
  }

  // 2) z300：衰减（减半的剩余部分留下），减少的那部分（= 几何级数积分）下滚到 z3600。
  if (now >= meta.tick_300s && now - meta.tick_300s >= kWindow300Ms) {
    const std::uint64_t ticks = (now - meta.tick_300s) / kWindow300Ms;
    auto items = co_await staging_->WindowAll(HeatWindow::k300s, shard);
    if (!items) co_return Error(items.error());
    std::vector<WindowDelta> updates;
    std::vector<WindowDelta> adds;
    updates.reserve(items.value().size());
    adds.reserve(items.value().size());
    for (const WindowItem& item : items.value()) {
      const std::uint64_t remain = DecayScore(item.score, ticks);
      const std::uint64_t moved = item.score - remain;
      updates.push_back(WindowDelta{item.key_text, static_cast<std::int64_t>(remain)});
      if (moved > 0) adds.push_back(WindowDelta{item.key_text, static_cast<std::int64_t>(moved)});
    }
    if (!updates.empty()) UVPP_TRY_VOID(co_await staging_->WindowSet(HeatWindow::k300s, shard, updates));
    if (!adds.empty()) UVPP_TRY_VOID(co_await staging_->WindowAdd(HeatWindow::k3600s, shard, adds));
    meta.tick_300s += ticks * kWindow300Ms;
    out->ticks_300s += ticks;
  }

  // 3) z60：同上，下滚目标是 z300。
  if (now >= meta.tick_60s && now - meta.tick_60s >= kWindow60Ms) {
    const std::uint64_t ticks = (now - meta.tick_60s) / kWindow60Ms;
    auto items = co_await staging_->WindowAll(HeatWindow::k60s, shard);
    if (!items) co_return Error(items.error());
    std::vector<WindowDelta> updates;
    std::vector<WindowDelta> adds;
    updates.reserve(items.value().size());
    adds.reserve(items.value().size());
    for (const WindowItem& item : items.value()) {
      const std::uint64_t remain = DecayScore(item.score, ticks);
      const std::uint64_t moved = item.score - remain;
      updates.push_back(WindowDelta{item.key_text, static_cast<std::int64_t>(remain)});
      if (moved > 0) adds.push_back(WindowDelta{item.key_text, static_cast<std::int64_t>(moved)});
    }
    if (!updates.empty()) UVPP_TRY_VOID(co_await staging_->WindowSet(HeatWindow::k60s, shard, updates));
    if (!adds.empty()) UVPP_TRY_VOID(co_await staging_->WindowAdd(HeatWindow::k300s, shard, adds));
    meta.tick_60s += ticks * kWindow60Ms;
    out->ticks_60s += ticks;
  }

  // 4) 排空暂存 → z60（在衰减之后，新到增量不立刻被打折）。
  auto staged = co_await staging_->Drain(shard);
  if (!staged) co_return Error(staged.error());
  if (!staged.value().empty()) {
    std::vector<WindowDelta> adds;
    adds.reserve(staged.value().size());
    for (const StagedDelta& item : staged.value()) {
      const std::uint64_t score = MulHitsToScore(item.hits);
      if (score > 0) {
        adds.push_back(WindowDelta{item.key_text, static_cast<std::int64_t>(score)});
      }
    }
    if (!adds.empty()) UVPP_TRY_VOID(co_await staging_->WindowAdd(HeatWindow::k60s, shard, adds));
    if (rollup_) {
      UVPP_TRY_VOID(co_await staging_->AddBucketBytes(shard, staged.value()));
    }
    out->drained_deltas += staged.value().size();
  }

  // 5) TopN 投影（z300，按 score 降序、同分 key 升序，容量 top_n_per_shard）。
  if (now >= meta.top_projected_at &&
      now - meta.top_projected_at >= options_.top_project_interval_ms) {
    auto items = co_await staging_->WindowAll(HeatWindow::k300s, shard);
    if (!items) co_return Error(items.error());
    std::vector<WindowItem> top = std::move(items.value());
    SortWindowItemsDesc(&top);
    if (top.size() > options_.top_n_per_shard) top.resize(options_.top_n_per_shard);
    UVPP_TRY_VOID(co_await staging_->SetTop(shard, top));
    meta.top_projected_at = now;
    out->top_projected = true;
    ++stats_.top_projects;
  }

  // 6) PG 落库（每 rollup_period 一次，桶按对齐的 5 分钟边界）。
  if (rollup_ && now >= meta.rollup_flushed_at &&
      now - meta.rollup_flushed_at >= options_.rollup_period_ms) {
    UVPP_TRY_VOID(co_await RollupShard(shard, now, out));
    meta.rollup_flushed_at = now;
  }

  UVPP_TRY_VOID(co_await staging_->SetMeta(shard, meta));
  co_return Result<void>{};
}

Task<Result<void>> HeatAggregator::RollupShard(std::uint32_t shard, std::uint64_t now,
                                               RollResult* out) {
  auto items = co_await staging_->WindowAll(HeatWindow::k300s, shard);
  if (!items) co_return Error(items.error());
  std::vector<WindowItem> top = std::move(items.value());
  SortWindowItemsDesc(&top);
  if (top.size() > options_.top_n_per_shard) top.resize(options_.top_n_per_shard);

  auto bytes_res = co_await staging_->TakeBucketBytes(shard);
  if (!bytes_res) co_return Error(bytes_res.error());
  std::map<std::string, std::uint64_t> bytes_by_key;
  for (const WindowItem& item : bytes_res.value()) {
    bytes_by_key[item.key_text] += item.score;
  }

  const std::uint64_t bucket = now - (now % options_.rollup_period_ms);
  std::vector<RollupRecord> rows;
  rows.reserve(top.size());
  for (const WindowItem& item : top) {
    RollupRecord row;
    row.bucket_ts_ms = bucket;
    row.kind = IsPieceKeyText(item.key_text) ? HeatKind::kPiece : HeatKind::kFile;
    row.key_text = item.key_text;
    row.score = item.score;
    const auto found = bytes_by_key.find(item.key_text);
    if (found != bytes_by_key.end()) row.bytes = found->second;
    rows.push_back(std::move(row));
  }
  UVPP_TRY_VOID(co_await rollup_->WriteBucket(bucket, rows));
  out->rollup_written = true;
  out->rollup_rows += rows.size();
  ++stats_.rollup_flushes;
  stats_.rollup_rows += rows.size();
  co_return Result<void>{};
}

Task<Result<RollResult>> HeatAggregator::Roll(std::uint64_t now_unix_ms) {
  const std::uint64_t now = now_unix_ms != 0 ? now_unix_ms : NowUnixMsImpl();
  RollResult result;
  for (std::uint32_t shard = 0; shard < options_.shard_count; ++shard) {
    auto locked = co_await staging_->TryLock(shard, options_.lock_ttl_ms, now);
    if (!locked) co_return Error(locked.error());
    if (!locked.value()) {
      ++result.shards_locked_out;
      continue;
    }
    auto rolled = co_await RollShard(shard, now, &result);
    auto unlocked = co_await staging_->Unlock(shard);
    if (!rolled) co_return Error(rolled.error());
    if (!unlocked) co_return Error(unlocked.error());
    ++result.shards_rolled;
  }
  ++stats_.roll_calls;
  co_return result;
}

Task<Result<std::vector<TopEntry>>> HeatAggregator::Top(std::size_t limit) {
  std::vector<TopEntry> merged;
  for (std::uint32_t shard = 0; shard < options_.shard_count; ++shard) {
    auto items = co_await staging_->GetTop(shard);
    if (!items) co_return Error(items.error());
    for (const WindowItem& item : items.value()) {
      auto key = ParseHeatKey(item.key_text);
      if (!key) continue;  // 投影里出现非法键只能是外部写坏，跳过而不是整单失败
      TopEntry entry;
      entry.key = key.value();
      entry.score = item.score;
      merged.push_back(std::move(entry));
    }
  }
  std::sort(merged.begin(), merged.end(), [](const TopEntry& a, const TopEntry& b) {
    if (a.score != b.score) return a.score > b.score;
    return EncodeHeatKey(a.key) < EncodeHeatKey(b.key);
  });
  if (limit != 0 && merged.size() > limit) merged.resize(limit);
  co_return merged;
}

}  // namespace

Result<std::shared_ptr<Aggregator>> CreateHeatAggregator(AggregatorDeps deps) {
  if (!deps.staging) return Error(UV_EINVAL);
  if (auto rc = deps.options.Validate(); !rc) return Error(rc.error());
  return Result<std::shared_ptr<Aggregator>>(
      std::make_shared<HeatAggregator>(std::move(deps.staging), std::move(deps.rollup),
                                       std::move(deps.options)));
}

Result<std::shared_ptr<Aggregator>> CreateInMemoryHeatAggregator(AggregatorOptions options) {
  AggregatorDeps deps;
  if (auto rc = options.Validate(); !rc) return Error(rc.error());
  deps.staging = std::make_shared<MemoryHeatStaging>(options.shard_count);
  deps.rollup = std::make_shared<MemoryHeatRollup>();
  deps.options = std::move(options);
  return CreateHeatAggregator(std::move(deps));
}

// ---------------------------------------------------------------------------
// MemoryHeatStaging
// ---------------------------------------------------------------------------

MemoryHeatStaging::MemoryHeatStaging(std::uint32_t shard_count)
    : shard_count_(shard_count == 0 ? 1 : shard_count),
      staged_(shard_count_),
      meta_(shard_count_),
      top_(shard_count_),
      bucket_bytes_(shard_count_),
      lock_expire_(shard_count_, 0) {
  for (auto& per_window : windows_) per_window.resize(shard_count_);
}

Task<Result<bool>> MemoryHeatStaging::MarkReport(std::string_view node_id, std::uint64_t epoch,
                                                 std::uint64_t seq, std::uint32_t ttl_ms,
                                                 std::uint64_t now_unix_ms) {
  std::string key;
  key.reserve(node_id.size() + 24);
  key.append(node_id);
  key.push_back('\x1f');
  key.append(std::to_string(epoch));
  key.push_back('\x1f');
  key.append(std::to_string(seq));
  for (auto& entry : dedup_) {
    if (entry.first != key) continue;
    if (entry.second <= now_unix_ms) break;  // 过期：按新键处理
    entry.second = now_unix_ms + ttl_ms;
    co_return Result<bool>(false);
  }
  dedup_.emplace_back(std::move(key), now_unix_ms + ttl_ms);
  co_return Result<bool>(true);
}

Task<Result<void>> MemoryHeatStaging::UnmarkReport(std::string_view node_id, std::uint64_t epoch,
                                                   std::uint64_t seq) {
  std::string key;
  key.reserve(node_id.size() + 24);
  key.append(node_id);
  key.push_back('\x1f');
  key.append(std::to_string(epoch));
  key.push_back('\x1f');
  key.append(std::to_string(seq));
  for (auto it = dedup_.begin(); it != dedup_.end(); ++it) {
    if (it->first == key) {
      dedup_.erase(it);
      break;
    }
  }
  co_return Result<void>{};
}

Task<Result<void>> MemoryHeatStaging::Stage(std::uint32_t shard,
                                            std::span<const StagedDelta> deltas,
                                            std::uint32_t ttl_ms, std::uint64_t now_unix_ms) {
  (void)ttl_ms;
  (void)now_unix_ms;
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  auto& bucket = staged_[shard];
  for (const StagedDelta& delta : deltas) {
    bool found = false;
    for (auto& entry : bucket) {
      if (entry.first == delta.key_text) {
        entry.second.first += delta.hits;
        entry.second.second += delta.bytes;
        found = true;
        break;
      }
    }
    if (!found) bucket.emplace_back(delta.key_text, std::make_pair(delta.hits, delta.bytes));
  }
  co_return Result<void>{};
}

Task<Result<std::vector<StagedDelta>>> MemoryHeatStaging::Drain(std::uint32_t shard) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  std::vector<StagedDelta> out;
  auto& bucket = staged_[shard];
  out.reserve(bucket.size());
  for (const auto& entry : bucket) {
    StagedDelta delta;
    delta.key_text = entry.first;
    delta.hits = entry.second.first;
    delta.bytes = entry.second.second;
    out.push_back(std::move(delta));
  }
  bucket.clear();
  std::sort(out.begin(), out.end(), [](const StagedDelta& a, const StagedDelta& b) {
    return a.key_text < b.key_text;
  });
  co_return Result<std::vector<StagedDelta>>(std::move(out));
}

Task<Result<std::vector<WindowItem>>> MemoryHeatStaging::WindowAll(HeatWindow window,
                                                                   std::uint32_t shard) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  const auto& bucket = windows_[static_cast<std::size_t>(window)][shard];
  std::vector<WindowItem> out;
  out.reserve(bucket.size());
  for (const auto& entry : bucket) out.push_back(WindowItem{entry.first, entry.second});
  std::sort(out.begin(), out.end(), [](const WindowItem& a, const WindowItem& b) {
    return a.key_text < b.key_text;
  });
  co_return Result<std::vector<WindowItem>>(std::move(out));
}

Task<Result<void>> MemoryHeatStaging::WindowAdd(HeatWindow window, std::uint32_t shard,
                                                std::span<const WindowDelta> deltas) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  auto& bucket = windows_[static_cast<std::size_t>(window)][shard];
  for (const WindowDelta& delta : deltas) {
    if (delta.delta <= 0) continue;
    bool found = false;
    for (auto& entry : bucket) {
      if (entry.first == delta.key_text) {
        entry.second += static_cast<std::uint64_t>(delta.delta);
        found = true;
        break;
      }
    }
    if (!found) {
      bucket.emplace_back(delta.key_text, static_cast<std::uint64_t>(delta.delta));
    }
  }
  co_return Result<void>{};
}

Task<Result<void>> MemoryHeatStaging::WindowSet(HeatWindow window, std::uint32_t shard,
                                                std::span<const WindowDelta> updates) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  auto& bucket = windows_[static_cast<std::size_t>(window)][shard];
  for (const WindowDelta& update : updates) {
    if (update.delta <= 0) {
      for (auto it = bucket.begin(); it != bucket.end(); ++it) {
        if (it->first == update.key_text) {
          bucket.erase(it);
          break;
        }
      }
      continue;
    }
    bool found = false;
    for (auto& entry : bucket) {
      if (entry.first == update.key_text) {
        entry.second = static_cast<std::uint64_t>(update.delta);
        found = true;
        break;
      }
    }
    if (!found) {
      bucket.emplace_back(update.key_text, static_cast<std::uint64_t>(update.delta));
    }
  }
  co_return Result<void>{};
}

Task<Result<ShardMeta>> MemoryHeatStaging::Meta(std::uint32_t shard) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  co_return Result<ShardMeta>(meta_[shard]);
}

Task<Result<void>> MemoryHeatStaging::SetMeta(std::uint32_t shard, const ShardMeta& meta) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  meta_[shard] = meta;
  co_return Result<void>{};
}

Task<Result<void>> MemoryHeatStaging::SetTop(std::uint32_t shard,
                                             std::span<const WindowItem> entries) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  top_[shard].assign(entries.begin(), entries.end());
  co_return Result<void>{};
}

Task<Result<std::vector<WindowItem>>> MemoryHeatStaging::GetTop(std::uint32_t shard) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  co_return Result<std::vector<WindowItem>>(top_[shard]);
}

Task<Result<void>> MemoryHeatStaging::AddBucketBytes(std::uint32_t shard,
                                                     std::span<const StagedDelta> deltas) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  auto& bucket = bucket_bytes_[shard];
  for (const StagedDelta& delta : deltas) {
    if (delta.bytes == 0) continue;
    bool found = false;
    for (auto& entry : bucket) {
      if (entry.key_text == delta.key_text) {
        entry.score += delta.bytes;
        found = true;
        break;
      }
    }
    if (!found) bucket.push_back(WindowItem{delta.key_text, delta.bytes});
  }
  co_return Result<void>{};
}

Task<Result<std::vector<WindowItem>>> MemoryHeatStaging::TakeBucketBytes(std::uint32_t shard) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  std::vector<WindowItem> out = std::move(bucket_bytes_[shard]);
  bucket_bytes_[shard].clear();
  co_return Result<std::vector<WindowItem>>(std::move(out));
}

Task<Result<bool>> MemoryHeatStaging::TryLock(std::uint32_t shard, std::uint32_t ttl_ms,
                                              std::uint64_t now_unix_ms) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  if (lock_expire_[shard] > now_unix_ms) co_return Result<bool>(false);
  lock_expire_[shard] = now_unix_ms + ttl_ms;
  co_return Result<bool>(true);
}

Task<Result<void>> MemoryHeatStaging::Unlock(std::uint32_t shard) {
  if (!ValidShard(shard)) co_return Error(UV_EINVAL);
  lock_expire_[shard] = 0;
  co_return Result<void>{};
}

std::optional<std::uint64_t> MemoryHeatStaging::ScoreOf(HeatWindow window, std::uint32_t shard,
                                                        std::string_view key_text) const {
  if (shard >= shard_count_) return std::nullopt;
  for (const auto& entry : windows_[static_cast<std::size_t>(window)][shard]) {
    if (entry.first == key_text) return entry.second;
  }
  return std::nullopt;
}

std::size_t MemoryHeatStaging::StagedCount(std::uint32_t shard) const {
  if (shard >= shard_count_) return 0;
  return staged_[shard].size();
}

bool MemoryHeatStaging::IsLocked(std::uint32_t shard, std::uint64_t now_unix_ms) const {
  if (shard >= shard_count_) return false;
  return lock_expire_[shard] > now_unix_ms;
}

// ---------------------------------------------------------------------------
// MemoryHeatRollup
// ---------------------------------------------------------------------------

Task<Result<void>> MemoryHeatRollup::WriteBucket(std::uint64_t bucket_ts_ms,
                                                 std::span<const RollupRecord> rows) {
  for (const RollupRecord& row : rows) {
    bool replaced = false;
    for (RollupRecord& existing : rows_) {
      if (existing.bucket_ts_ms == bucket_ts_ms && existing.kind == row.kind &&
          existing.key_text == row.key_text) {
        existing = row;
        existing.bucket_ts_ms = bucket_ts_ms;
        replaced = true;
        break;
      }
    }
    if (!replaced) {
      RollupRecord copy = row;
      copy.bucket_ts_ms = bucket_ts_ms;
      rows_.push_back(std::move(copy));
    }
  }
  co_return Result<void>{};
}

Task<Result<std::vector<RollupRecord>>> MemoryHeatRollup::TopAt(std::uint64_t bucket_ts_ms,
                                                                 HeatKind kind,
                                                                 std::size_t limit) {
  std::vector<RollupRecord> out;
  for (const RollupRecord& row : rows_) {
    if (row.bucket_ts_ms == bucket_ts_ms && row.kind == kind) out.push_back(row);
  }
  std::sort(out.begin(), out.end(), [](const RollupRecord& a, const RollupRecord& b) {
    if (a.score != b.score) return a.score > b.score;
    return a.key_text < b.key_text;
  });
  if (out.size() > limit) out.resize(limit);
  co_return Result<std::vector<RollupRecord>>(std::move(out));
}

Task<Result<std::vector<RollupRecord>>> MemoryHeatRollup::History(HeatKind kind,
                                                                  std::string_view key_text,
                                                                  std::uint64_t from_bucket_ms,
                                                                  std::uint64_t to_bucket_ms) {
  std::vector<RollupRecord> out;
  for (const RollupRecord& row : rows_) {
    if (row.kind != kind || row.key_text != key_text) continue;
    if (row.bucket_ts_ms < from_bucket_ms || row.bucket_ts_ms > to_bucket_ms) continue;
    out.push_back(row);
  }
  std::sort(out.begin(), out.end(), [](const RollupRecord& a, const RollupRecord& b) {
    return a.bucket_ts_ms < b.bucket_ts_ms;
  });
  co_return Result<std::vector<RollupRecord>>(std::move(out));
}

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp