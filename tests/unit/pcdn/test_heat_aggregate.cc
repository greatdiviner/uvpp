// v5.70.0: 热度汇聚服务（`uvpp::pcdn::heat::Aggregator`，PLAN-PCDN-SERVICES §3.4 / S4）。
//
// 覆盖（内存介质，OFF 树可跑）：
//   1. 纯函数：热度键文本编解码、分片、衰减、窗口常量、选项校验；
//   2. 上报：整请求校验码、按 (node, epoch, seq) 幂等、暂存写失败回滚去重键；
//   3. 滚动：暂存排空进 z60、三窗口按 tick 精确衰减与下滚（逐拍断言整数分数）；
//   4. TopN：投影重算、容量截断、跨分片合并排序；分片锁互斥与过期；
//   5. 落库：5 分钟桶的 score / bytes、桶内幂等覆盖、TopAt / History 读回。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using namespace std::chrono_literals;
namespace heat = uvpp::pcdn::heat;
using heat::Aggregator;
using heat::AggregatorDeps;
using heat::AggregatorOptions;
using heat::HeatDelta;
using heat::HeatKey;
using heat::HeatKind;
using heat::HeatReport;
using heat::HeatStaging;
using heat::HeatWindow;
using heat::MemoryHeatRollup;
using heat::MemoryHeatStaging;
using uvpp::Error;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;

/// 300 s 的整数倍（1800000000000 % 300000 == 0），落库桶对齐方便断言。
constexpr std::uint64_t kBaseNow = 1'800'000'000'000ull;

uvpp::pcdn::resource::Digest MakeDigest(std::uint8_t seed) {
  uvpp::pcdn::resource::Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 7 + 1);
  }
  return digest;
}

template <class T>
struct Slot {
  void Set(Result<T> value) {
    std::lock_guard<std::mutex> lock(mutex);
    value_.emplace(std::move(value));
  }
  std::optional<Result<T>> Get() {
    std::lock_guard<std::mutex> lock(mutex);
    return value_;
  }

 private:
  std::mutex mutex;
  std::optional<Result<T>> value_;
};

template <class T>
Result<T> Drive(Loop* loop, Task<Result<T>> task, std::chrono::milliseconds budget = 5000ms) {
  auto slot = std::make_shared<Slot<T>>();
  UVPP_GO(loop, [](std::shared_ptr<Slot<T>> out, Task<Result<T>> body) -> Task<void> {
    auto value = co_await std::move(body);
    out->Set(std::move(value));
  }(slot, std::move(task)));

  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    if (auto value = slot->Get(); value.has_value()) return std::move(*value);
    std::this_thread::sleep_for(1ms);
  }
  return Result<T>{Error(UV_ETIMEDOUT)};
}

/// 可注入一次 Stage 失败的转发壳（验证"暂存失败 → 回滚去重键 → 重试可再接收"）。
class FailingStaging final : public HeatStaging {
 public:
  explicit FailingStaging(std::shared_ptr<MemoryHeatStaging> inner) : inner_(std::move(inner)) {}

  bool fail_stage = false;

  Task<Result<bool>> MarkReport(std::string_view node_id, std::uint64_t epoch, std::uint64_t seq,
                                std::uint32_t ttl_ms, std::uint64_t now) override {
    return inner_->MarkReport(node_id, epoch, seq, ttl_ms, now);
  }
  Task<Result<void>> UnmarkReport(std::string_view node_id, std::uint64_t epoch,
                                  std::uint64_t seq) override {
    return inner_->UnmarkReport(node_id, epoch, seq);
  }
  Task<Result<void>> Stage(std::uint32_t shard, std::span<const heat::StagedDelta> deltas,
                           std::uint32_t ttl_ms, std::uint64_t now) override {
    if (fail_stage) co_return Error(UV_EIO);
    co_return co_await inner_->Stage(shard, deltas, ttl_ms, now);
  }
  Task<Result<std::vector<heat::StagedDelta>>> Drain(std::uint32_t shard) override {
    return inner_->Drain(shard);
  }
  Task<Result<std::vector<heat::WindowItem>>> WindowAll(HeatWindow window,
                                                         std::uint32_t shard) override {
    return inner_->WindowAll(window, shard);
  }
  Task<Result<void>> WindowAdd(HeatWindow window, std::uint32_t shard,
                               std::span<const heat::WindowDelta> deltas) override {
    return inner_->WindowAdd(window, shard, deltas);
  }
  Task<Result<void>> WindowSet(HeatWindow window, std::uint32_t shard,
                               std::span<const heat::WindowDelta> updates) override {
    return inner_->WindowSet(window, shard, updates);
  }
  Task<Result<heat::ShardMeta>> Meta(std::uint32_t shard) override { return inner_->Meta(shard); }
  Task<Result<void>> SetMeta(std::uint32_t shard, const heat::ShardMeta& meta) override {
    return inner_->SetMeta(shard, meta);
  }
  Task<Result<void>> SetTop(std::uint32_t shard,
                            std::span<const heat::WindowItem> entries) override {
    return inner_->SetTop(shard, entries);
  }
  Task<Result<std::vector<heat::WindowItem>>> GetTop(std::uint32_t shard) override {
    return inner_->GetTop(shard);
  }
  Task<Result<void>> AddBucketBytes(std::uint32_t shard,
                                    std::span<const heat::StagedDelta> deltas) override {
    return inner_->AddBucketBytes(shard, deltas);
  }
  Task<Result<std::vector<heat::WindowItem>>> TakeBucketBytes(std::uint32_t shard) override {
    return inner_->TakeBucketBytes(shard);
  }
  Task<Result<bool>> TryLock(std::uint32_t shard, std::uint32_t ttl_ms,
                             std::uint64_t now) override {
    return inner_->TryLock(shard, ttl_ms, now);
  }
  Task<Result<void>> Unlock(std::uint32_t shard) override { return inner_->Unlock(shard); }

 private:
  std::shared_ptr<MemoryHeatStaging> inner_;
};

UVPP_TEST(heat_aggregate, key_text_and_pure_helpers) {
  using heat::DecayScore;
  using heat::EncodeHeatKey;
  using heat::ParseHeatKey;
  using heat::ShardOf;
  using heat::WindowHalfLifeMs;
  using heat::WindowName;

  // 文本形态：piece 用 16 位小写 hex group + 十进制 index；file 用 64 位小写 hex。
  const HeatKey piece = HeatKey::Piece(0x0123456789abcdefull, 7);
  CHECK_EQ(EncodeHeatKey(piece), std::string("p:0123456789abcdef:7"));
  auto parsed_piece = ParseHeatKey("p:0123456789abcdef:7");
  CHECK_TRUE(static_cast<bool>(parsed_piece));
  CHECK_TRUE(parsed_piece.value() == piece);

  const auto digest = MakeDigest(3);
  const HeatKey file = HeatKey::File(digest);
  const std::string file_text = EncodeHeatKey(file);
  CHECK_EQ(file_text.size(), 66u);  // "f:" + 64 hex
  CHECK_EQ(file_text.substr(0, 2), std::string("f:"));
  auto parsed_file = ParseHeatKey(file_text);
  CHECK_TRUE(static_cast<bool>(parsed_file));
  CHECK_TRUE(parsed_file.value() == file);
  CHECK_TRUE(HeatKey::Piece(1, 1) != HeatKey::Piece(1, 2));
  CHECK_TRUE(HeatKey::File(digest) == HeatKey::File(digest));

  // 严格反解：大写 hex、前导零、越界、未知前缀一律拒。
  const char* bad[] = {"",
                       "p",
                       "p:",
                       "p:0123456789abcdef",
                       "P:0123456789abcdef:1",
                       "p:0123456789ABCDEF:1",
                       "p:0123456789abcdef:01",
                       "p:0123456789abcdef:",
                       "p:0123456789abcdef:-1",
                       "p:0123456789abcdef:4294967296",
                       "x:0123456789abcdef:1",
                       "f:abcd",
                       "f:zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"};
  for (const char* text : bad) {
    CHECK_EQ(ParseHeatKey(text).error(), UV_EINVAL);
  }

  // 窗口常量与衰减：一次 tick = 一个半衰期（右移 1 位）。
  CHECK_EQ(WindowName(HeatWindow::k60s), std::string_view("60s"));
  CHECK_EQ(WindowName(HeatWindow::k300s), std::string_view("300s"));
  CHECK_EQ(WindowName(HeatWindow::k3600s), std::string_view("3600s"));
  CHECK_EQ(WindowHalfLifeMs(HeatWindow::k60s), 60000ull);
  CHECK_EQ(WindowHalfLifeMs(HeatWindow::k300s), 300000ull);
  CHECK_EQ(WindowHalfLifeMs(HeatWindow::k3600s), 3600000ull);
  CHECK_EQ(DecayScore(100000, 0), 100000ull);
  CHECK_EQ(DecayScore(100000, 1), 50000ull);
  CHECK_EQ(DecayScore(1024, 10), 1ull);
  CHECK_EQ(DecayScore(1, 63), 0ull);
  CHECK_EQ(DecayScore(0xFFFFFFFFFFFFFFFFull, 62), 3ull);

  // 分片：确定性、落在 [0, shard_count)。
  const std::uint32_t a = ShardOf(file_text, 16);
  CHECK_EQ(a, ShardOf(file_text, 16));
  CHECK_TRUE(a < 16u);
  CHECK_EQ(ShardOf(file_text, 0), 0u);

  // 选项校验。
  AggregatorOptions good;
  CHECK_TRUE(static_cast<bool>(good.Validate()));
  AggregatorOptions bad_opts;
  bad_opts.shard_count = 0;
  CHECK_EQ(bad_opts.Validate().error(), UV_EINVAL);
  bad_opts = AggregatorOptions{};
  bad_opts.top_n_per_shard = 0;
  CHECK_EQ(bad_opts.Validate().error(), UV_EINVAL);
  bad_opts = AggregatorOptions{};
  bad_opts.key_prefix.clear();
  CHECK_EQ(bad_opts.Validate().error(), UV_EINVAL);
  bad_opts = AggregatorOptions{};
  bad_opts.max_deltas_per_report = 0;
  CHECK_EQ(bad_opts.Validate().error(), UV_EINVAL);
}

UVPP_TEST(heat_aggregate, report_validation_dedup_and_rollback) {
  auto loop_holder = Loop::Create();
  Loop* loop = loop_holder.get();
  auto staging = std::make_shared<MemoryHeatStaging>(4);
  auto rollup = std::make_shared<MemoryHeatRollup>();
  AggregatorOptions options;
  options.shard_count = 4;
  options.max_deltas_per_report = 2;
  AggregatorDeps deps;
  deps.staging = staging;
  deps.rollup = rollup;
  deps.options = options;
  auto agg = heat::CreateHeatAggregator(std::move(deps)).value();

  const HeatKey key = HeatKey::File(MakeDigest(5));

  // 整请求校验。
  {
    HeatReport report;
    report.node_id = "";
    report.deltas.push_back({key, 1, 0});
    auto r = Drive(loop, agg->Report(report));
    CHECK_EQ(r.error(), UV_EINVAL);
  }
  {
    HeatReport report;
    report.node_id = "node-a";
    report.deltas.push_back({key, 0, 0});
    auto r = Drive(loop, agg->Report(report));
    CHECK_EQ(r.error(), UV_EINVAL);
  }
  {
    HeatReport report;
    report.node_id = "node-a";
    for (int i = 0; i < 3; ++i) report.deltas.push_back({key, 1, 0});
    auto r = Drive(loop, agg->Report(report));
    CHECK_EQ(r.error(), UV_EMSGSIZE);
  }

  // 合法上报 → 接收；重复 (node, epoch, seq) → duplicate，不改暂存。
  HeatReport report;
  report.node_id = "node-a";
  report.epoch = 7;
  report.seq = 1;
  report.now_unix_ms = kBaseNow;
  report.deltas.push_back({key, 100, 4096});
  report.deltas.push_back({HeatKey::Piece(0x1, 2), 5, 128});
  {
    auto r = Drive(loop, agg->Report(report));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_TRUE(!r.value().duplicate);
    CHECK_EQ(r.value().accepted, 2u);
  }
  const std::size_t staged_after_first =
      staging->StagedCount(0) + staging->StagedCount(1) + staging->StagedCount(2) +
      staging->StagedCount(3);
  CHECK_EQ(staged_after_first, 2u);
  {
    auto r = Drive(loop, agg->Report(report));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_TRUE(r.value().duplicate);
    CHECK_EQ(r.value().accepted, 0u);
  }
  CHECK_EQ(staging->StagedCount(0) + staging->StagedCount(1) + staging->StagedCount(2) +
               staging->StagedCount(3),
           staged_after_first);
  CHECK_EQ(agg->Stats().duplicates, 1u);
  CHECK_EQ(agg->Stats().reports, 1u);

  // 新 seq / 新 epoch 都算新上报。
  report.seq = 2;
  CHECK_TRUE(Drive(loop, agg->Report(report)).value().accepted == 2u);
  report.epoch = 8;
  report.seq = 1;
  CHECK_TRUE(!Drive(loop, agg->Report(report)).value().duplicate);
  CHECK_EQ(agg->Stats().reports, 3u);

  // 暂存写失败：去重键回滚，同 seq 重试仍然被接收。
  auto inner = std::make_shared<MemoryHeatStaging>(1);
  auto failing = std::make_shared<FailingStaging>(inner);
  AggregatorOptions one;
  one.shard_count = 1;
  AggregatorDeps fdeps;
  fdeps.staging = failing;
  fdeps.options = one;
  auto fagg = heat::CreateHeatAggregator(std::move(fdeps)).value();

  failing->fail_stage = true;
  {
    auto r = Drive(loop, fagg->Report(report));
    CHECK_EQ(r.error(), UV_EIO);
  }
  CHECK_EQ(fagg->Stats().stage_failures, 1u);
  CHECK_EQ(fagg->Stats().reports, 0u);
  failing->fail_stage = false;
  {
    auto r = Drive(loop, fagg->Report(report));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_TRUE(!r.value().duplicate);  // 去重键已回滚，不是 duplicate
    CHECK_EQ(r.value().accepted, 2u);
  }
  CHECK_EQ(inner->StagedCount(0), 2u);
}

UVPP_TEST(heat_aggregate, window_decay_rollup_and_topn) {
  auto loop_holder = Loop::Create();
  Loop* loop = loop_holder.get();
  auto staging = std::make_shared<MemoryHeatStaging>(1);
  auto rollup = std::make_shared<MemoryHeatRollup>();
  AggregatorOptions options;
  options.shard_count = 1;
  AggregatorDeps deps;
  deps.staging = staging;
  deps.rollup = rollup;
  deps.options = options;
  auto agg = heat::CreateHeatAggregator(std::move(deps)).value();

  const HeatKey key = HeatKey::File(MakeDigest(9));
  const std::string key_text = heat::EncodeHeatKey(key);

  HeatReport report;
  report.node_id = "node-a";
  report.epoch = 1;
  report.seq = 1;
  report.now_unix_ms = kBaseNow;
  report.deltas.push_back({key, 100, 4096});
  CHECK_TRUE(static_cast<bool>(Drive(loop, agg->Report(report))));

  // 第一拍：初始化分片时钟并把暂存排空进 z60（新到的增量不打折）。
  {
    auto r = Drive(loop, agg->Roll(kBaseNow));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(r.value().shards_rolled, 1u);
    CHECK_EQ(r.value().drained_deltas, 1u);
    CHECK_EQ(r.value().ticks_60s, 0u);
    CHECK_TRUE(!r.value().top_projected);
    CHECK_TRUE(!r.value().rollup_written);
  }
  CHECK_EQ(staging->ScoreOf(HeatWindow::k60s, 0, key_text).value_or(0), 100000ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k300s, 0, key_text).value_or(0), 0ull);
  CHECK_EQ(staging->StagedCount(0), 0u);

  // 重复上报被去重：再过 10 s 滚动不会再加分。
  {
    auto dup = Drive(loop, agg->Report(report));
    CHECK_TRUE(dup.value().duplicate);
    auto r = Drive(loop, agg->Roll(kBaseNow + 10'000));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(r.value().drained_deltas, 0u);
  }
  CHECK_EQ(staging->ScoreOf(HeatWindow::k60s, 0, key_text).value_or(0), 100000ull);

  // 逐拍 60 s tick：z60 减半，减少的一半流进 z300。
  CHECK_TRUE(static_cast<bool>(Drive(loop, agg->Roll(kBaseNow + 60'000))));
  CHECK_EQ(staging->ScoreOf(HeatWindow::k60s, 0, key_text).value_or(0), 50000ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k300s, 0, key_text).value_or(0), 50000ull);

  CHECK_TRUE(static_cast<bool>(Drive(loop, agg->Roll(kBaseNow + 120'000))));
  CHECK_EQ(staging->ScoreOf(HeatWindow::k60s, 0, key_text).value_or(0), 25000ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k300s, 0, key_text).value_or(0), 75000ull);

  CHECK_TRUE(static_cast<bool>(Drive(loop, agg->Roll(kBaseNow + 180'000))));
  CHECK_EQ(staging->ScoreOf(HeatWindow::k60s, 0, key_text).value_or(0), 12500ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k300s, 0, key_text).value_or(0), 87500ull);

  CHECK_TRUE(static_cast<bool>(Drive(loop, agg->Roll(kBaseNow + 240'000))));
  CHECK_EQ(staging->ScoreOf(HeatWindow::k60s, 0, key_text).value_or(0), 6250ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k300s, 0, key_text).value_or(0), 93750ull);

  // 第 300 s：先 z300 减半（46875 留下、46875 流进 z3600），再 z60 减半（3125 留下、3125 进 z300）。
  {
    auto r = Drive(loop, agg->Roll(kBaseNow + 300'000));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(r.value().ticks_300s, 1u);
    CHECK_EQ(r.value().ticks_60s, 1u);
    CHECK_TRUE(r.value().top_projected);
    CHECK_TRUE(r.value().rollup_written);
    CHECK_EQ(r.value().rollup_rows, 1u);
  }
  CHECK_EQ(staging->ScoreOf(HeatWindow::k60s, 0, key_text).value_or(0), 3125ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k300s, 0, key_text).value_or(0), 50000ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k3600s, 0, key_text).value_or(0), 46875ull);

  // TopN 投影 = z300 的快照。
  {
    auto top = Drive(loop, agg->Top(10));
    CHECK_TRUE(static_cast<bool>(top));
    CHECK_EQ(top.value().size(), 1u);
    CHECK_TRUE(top.value()[0].key == key);
    CHECK_EQ(top.value()[0].score, 50000ull);
  }

  // 落库：桶对齐 5 分钟边界，score = z300 快照，bytes = 桶内字节累计。
  CHECK_EQ(rollup->rows().size(), 1u);
  if (rollup->rows().size() == 1) {
    const auto& row = rollup->rows()[0];
    CHECK_EQ(row.bucket_ts_ms, kBaseNow + 300'000);
    CHECK_TRUE(row.kind == HeatKind::kFile);
    CHECK_EQ(row.key_text, key_text);
    CHECK_EQ(row.score, 50000ull);
    CHECK_EQ(row.bytes, 4096ull);
  }
  {
    auto top_at = Drive(loop, rollup->TopAt(kBaseNow + 300'000, HeatKind::kFile, 10));
    CHECK_TRUE(static_cast<bool>(top_at));
    CHECK_EQ(top_at.value().size(), 1u);
    auto hist = Drive(loop, rollup->History(HeatKind::kFile, key_text, kBaseNow,
                                             kBaseNow + 300'000));
    CHECK_TRUE(static_cast<bool>(hist));
    CHECK_EQ(hist.value().size(), 1u);
    CHECK_EQ(hist.value()[0].score, 50000ull);
    // kind 不匹配查不到
    auto wrong_kind = Drive(loop, rollup->TopAt(kBaseNow + 300'000, HeatKind::kPiece, 10));
    CHECK_TRUE(static_cast<bool>(wrong_kind));
    CHECK_EQ(wrong_kind.value().size(), 0u);
  }

  // 跳着滚 5 拍：z60 一次补齐 5 个半衰（3125 >> 5 = 97），流出的 3028 进 z300；
  // 同一拍 z300 减半（25000 留下、25000 进 z3600）。
  {
    auto r = Drive(loop, agg->Roll(kBaseNow + 600'000));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(r.value().ticks_60s, 5u);
    CHECK_EQ(r.value().ticks_300s, 1u);
    CHECK_EQ(r.value().rollup_rows, 1u);
  }
  CHECK_EQ(staging->ScoreOf(HeatWindow::k60s, 0, key_text).value_or(0), 97ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k300s, 0, key_text).value_or(0), 28028ull);
  CHECK_EQ(staging->ScoreOf(HeatWindow::k3600s, 0, key_text).value_or(0), 71875ull);

  // 第二桶落库：score 是新快照，bytes 已被上一桶取走 → 0。
  CHECK_EQ(rollup->rows().size(), 2u);
  auto top2 = Drive(loop, rollup->TopAt(kBaseNow + 600'000, HeatKind::kFile, 10));
  CHECK_TRUE(static_cast<bool>(top2));
  CHECK_EQ(top2.value().size(), 1u);
  if (top2.value().size() == 1) {
    CHECK_EQ(top2.value()[0].score, 28028ull);
    CHECK_EQ(top2.value()[0].bytes, 0ull);
  }
}

UVPP_TEST(heat_aggregate, topn_cap_lock_contention_and_empty_roll) {
  auto loop_holder = Loop::Create();
  Loop* loop = loop_holder.get();
  auto staging = std::make_shared<MemoryHeatStaging>(1);
  AggregatorOptions options;
  options.shard_count = 1;
  options.top_n_per_shard = 2;
  options.top_project_interval_ms = 1000;
  options.rollup_period_ms = 1'000'000;  // 本用例不关心落库
  AggregatorDeps deps;
  deps.staging = staging;
  deps.options = options;
  auto agg = heat::CreateHeatAggregator(std::move(deps)).value();

  // 3 个 key：hits 10 / 30 / 20。
  const std::uint64_t hits[] = {10, 30, 20};
  for (int i = 0; i < 3; ++i) {
    HeatReport report;
    report.node_id = "node-a";
    report.epoch = 1;
    report.seq = static_cast<std::uint64_t>(i + 1);
    report.now_unix_ms = kBaseNow;
    report.deltas.push_back({HeatKey::File(MakeDigest(static_cast<std::uint8_t>(20 + i))),
                             hits[i], 100});
    CHECK_TRUE(static_cast<bool>(Drive(loop, agg->Report(report))));
  }
  CHECK_TRUE(static_cast<bool>(Drive(loop, agg->Roll(kBaseNow))));
  // t+1 s：还没到 60 s tick，z300 为空 → 投影为空（TopN 取的是 z300 快照）。
  {
    auto r = Drive(loop, agg->Roll(kBaseNow + 1000));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_TRUE(r.value().top_projected);
  }
  {
    auto top = Drive(loop, agg->Top(10));
    CHECK_TRUE(static_cast<bool>(top));
    CHECK_EQ(top.value().size(), 0u);
  }
  // t+60 s：z60 减半，减少的一半流进 z300（hits 30/20/10 → 15k/10k/5k），
  // 再次投影按容量 2 截断 → 只留 digest(21) 与 digest(22)。
  {
    auto r = Drive(loop, agg->Roll(kBaseNow + 60'000));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(r.value().ticks_60s, 1u);
    CHECK_TRUE(r.value().top_projected);
  }
  {
    auto top = Drive(loop, agg->Top(10));
    CHECK_TRUE(static_cast<bool>(top));
    CHECK_EQ(top.value().size(), 2u);
    if (top.value().size() == 2) {
      CHECK_EQ(top.value()[0].score, 15000ull);
      CHECK_EQ(top.value()[1].score, 10000ull);
      CHECK_TRUE(top.value()[0].key == HeatKey::File(MakeDigest(21)));
      CHECK_TRUE(top.value()[1].key == HeatKey::File(MakeDigest(22)));
    }
    // limit 截断
    auto one = Drive(loop, agg->Top(1));
    CHECK_TRUE(static_cast<bool>(one));
    CHECK_EQ(one.value().size(), 1u);
  }

  // 分片锁被占：Roll 跳过该分片（locked_out），不是错误。
  {
    auto locked = Drive(loop, staging->TryLock(0, 10'000, kBaseNow + 62'000));
    CHECK_TRUE(static_cast<bool>(locked));
    CHECK_TRUE(locked.value());
    auto r = Drive(loop, agg->Roll(kBaseNow + 62'000));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(r.value().shards_rolled, 0u);
    CHECK_EQ(r.value().shards_locked_out, 1u);
  }
  // 租约过期（t+2000+10000 之后）后新写者可以接管。
  {
    auto locked = Drive(loop, staging->TryLock(0, 10'000, kBaseNow + 72'001));
    CHECK_TRUE(static_cast<bool>(locked));
    CHECK_TRUE(locked.value());
    CHECK_TRUE(static_cast<bool>(Drive(loop, staging->Unlock(0))));
    auto r = Drive(loop, agg->Roll(kBaseNow + 72'001));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(r.value().shards_rolled, 1u);
    CHECK_EQ(r.value().shards_locked_out, 0u);
  }
  // 空滚动也是成功（只有时钟状态，没有数据）。
  {
    AggregatorDeps empty_deps;
    AggregatorOptions empty_opts;
    empty_opts.shard_count = 2;
    empty_deps.staging = std::make_shared<MemoryHeatStaging>(2);
    empty_deps.options = empty_opts;
    auto empty = heat::CreateHeatAggregator(std::move(empty_deps)).value();
    auto r = Drive(loop, empty->Roll(kBaseNow));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(r.value().shards_rolled, 2u);
    CHECK_EQ(r.value().drained_deltas, 0u);
    auto top = Drive(loop, empty->Top(10));
    CHECK_TRUE(static_cast<bool>(top));
    CHECK_EQ(top.value().size(), 0u);
  }
}

UVPP_TEST(heat_aggregate, memory_rollup_upsert_and_history_order) {
  auto loop_holder = Loop::Create();
  Loop* loop = loop_holder.get();
  MemoryHeatRollup rollup;
  const std::string key_a = heat::EncodeHeatKey(HeatKey::File(MakeDigest(31)));
  const std::string key_b = heat::EncodeHeatKey(HeatKey::Piece(42, 0));

  // 同一 (bucket, kind, key) 覆盖写（幂等），不同桶都保留。
  {
    std::vector<heat::RollupRecord> rows(2);
    rows[0] = {0, HeatKind::kFile, key_a, 100, 10};
    rows[1] = {0, HeatKind::kPiece, key_b, 300, 30};
    CHECK_TRUE(static_cast<bool>(Drive(loop, rollup.WriteBucket(kBaseNow, rows))));
  }
  {
    std::vector<heat::RollupRecord> rows(1);
    rows[0] = {0, HeatKind::kFile, key_a, 500, 50};
    CHECK_TRUE(static_cast<bool>(Drive(loop, rollup.WriteBucket(kBaseNow, rows))));
  }
  {
    std::vector<heat::RollupRecord> rows(1);
    rows[0] = {0, HeatKind::kFile, key_a, 250, 25};
    CHECK_TRUE(static_cast<bool>(Drive(loop, rollup.WriteBucket(kBaseNow + 300'000, rows))));
  }
  CHECK_EQ(rollup.rows().size(), 3u);

  // 桶内顺序：score 降序、同分 key 升序；limit 截断。
  {
    std::vector<heat::RollupRecord> rows(3);
    rows[0] = {0, HeatKind::kFile, "f:cccc", 100, 0};
    rows[1] = {0, HeatKind::kFile, "f:aaaa", 100, 0};
    rows[2] = {0, HeatKind::kFile, "f:bbbb", 900, 0};
    CHECK_TRUE(static_cast<bool>(Drive(loop, rollup.WriteBucket(kBaseNow + 600'000, rows))));
    auto top = Drive(loop, rollup.TopAt(kBaseNow + 600'000, HeatKind::kFile, 10));
    CHECK_TRUE(static_cast<bool>(top));
    CHECK_EQ(top.value().size(), 3u);
    if (top.value().size() == 3) {
      CHECK_EQ(top.value()[0].key_text, std::string("f:bbbb"));
      CHECK_EQ(top.value()[1].key_text, std::string("f:aaaa"));
      CHECK_EQ(top.value()[2].key_text, std::string("f:cccc"));
    }
    auto limited = Drive(loop, rollup.TopAt(kBaseNow + 600'000, HeatKind::kFile, 1));
    CHECK_TRUE(static_cast<bool>(limited));
    CHECK_EQ(limited.value().size(), 1u);
  }

  // History：按桶升序、闭区间过滤，只回该 key 该 kind。
  {
    auto hist = Drive(loop, rollup.History(HeatKind::kFile, key_a, kBaseNow, kBaseNow + 300'000));
    CHECK_TRUE(static_cast<bool>(hist));
    CHECK_EQ(hist.value().size(), 2u);
    if (hist.value().size() == 2) {
      CHECK_EQ(hist.value()[0].bucket_ts_ms, kBaseNow);
      CHECK_EQ(hist.value()[0].score, 500ull);
      CHECK_EQ(hist.value()[1].bucket_ts_ms, kBaseNow + 300'000);
      CHECK_EQ(hist.value()[1].score, 250ull);
    }
    // 闭区间边界：左端 +1 ms 就排除了第一个桶。
    auto trimmed = Drive(loop, rollup.History(HeatKind::kFile, key_a, kBaseNow + 1,
                                              kBaseNow + 900'000));
    CHECK_TRUE(static_cast<bool>(trimmed));
    CHECK_EQ(trimmed.value().size(), 1u);
    auto none = Drive(loop, rollup.History(HeatKind::kPiece, key_a, kBaseNow, kBaseNow + 900'000));
    CHECK_TRUE(static_cast<bool>(none));
    CHECK_EQ(none.value().size(), 0u);
  }
}

UVPP_TEST(heat_aggregate, create_validates_arguments) {
  AggregatorDeps deps;
  CHECK_EQ(heat::CreateHeatAggregator(std::move(deps)).error(), UV_EINVAL);

  AggregatorOptions bad;
  bad.shard_count = 0;
  CHECK_EQ(heat::CreateInMemoryHeatAggregator(bad).error(), UV_EINVAL);
  CHECK_TRUE(static_cast<bool>(heat::CreateInMemoryHeatAggregator()));
}

}  // namespace