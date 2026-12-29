// v5.68.0: PCDN 资源索引服务（`uvpp::pcdn::resource::IndexService`，PLAN-PCDN-SERVICES §3.3 / S3）。
//
// 分四层测：
//   1. 纯函数：键计划（group/member/键名）、枚举文本、打分与排序、选项校验；
//   2. 公告：整请求拒绝码、逐块拒因、租约缺省/过期、注册租约闸门；
//   3. 查询：投影未命中回源 + 回填、投影命中、租约读时过滤、负缓存、撤回、票据；
//   4. 维护：清扫过期投影、投影修补（抽样/阈值/重投影）、统计计数。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <cstdio>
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
namespace resource = uvpp::pcdn::resource;
namespace block = uvpp::block;
using resource::AnnounceRejectReason;
using resource::AnnounceRequest;
using resource::BlockAnnounce;
using resource::BlockHashAlgo;
using resource::Digest;
using resource::IndexOptions;
using resource::IndexService;
using resource::IndexServiceDeps;
using resource::LookupRequest;
using resource::MemoryIndexCache;
using resource::MemoryIndexStore;
using resource::NodeLeasePort;
using resource::NodeProfile;
using resource::ReplicaRecord;
using resource::TicketSignerPort;
using uvpp::Error;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;

constexpr std::uint64_t kBaseNow = 1'800'000'000'000ull;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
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

class FakeSigner final : public TicketSignerPort {
 public:
  Result<std::string> Sign(std::string_view payload) override {
    return "sig:" + std::string(payload.substr(0, payload.size() < 8 ? payload.size() : 8));
  }
  Result<bool> Verify(std::string_view, std::string_view signature) override {
    return signature.rfind("sig:", 0) == 0;
  }
};

class FakeNodeLease final : public NodeLeasePort {
 public:
  bool alive = true;
  Task<Result<bool>> IsAlive(std::string_view) override { co_return Result<bool>(alive); }
};

struct Fixture {
  std::shared_ptr<MemoryIndexStore> store = std::make_shared<MemoryIndexStore>();
  std::shared_ptr<MemoryIndexCache> cache = std::make_shared<MemoryIndexCache>();
  std::shared_ptr<FakeSigner> signer = std::make_shared<FakeSigner>();
  std::shared_ptr<IndexService> service;

  // 3 块文件（2 * 64 MiB + 100 字节）
  Digest file = MakeDigest(9);
  std::uint64_t total_size = 2 * resource::kBlockSize + 100;

  explicit Fixture(bool with_signer = false) {
    IndexServiceDeps deps;
    deps.store = store;
    deps.cache = cache;
    if (with_signer) deps.signer = signer;
    service = resource::CreateIndexService(std::move(deps)).value();
  }

  BlockAnnounce Block(std::uint32_t id, BlockHashAlgo algo = BlockHashAlgo::kSha256) const {
    BlockAnnounce item;
    item.block_id = id;
    item.block_sha256 = MakeDigest(static_cast<std::uint8_t>(50 + id));
    item.hash_algo = algo;
    item.block_length = resource::kBlockSize;
    return item;
  }

  AnnounceRequest AnnounceAt(std::uint64_t now, std::uint64_t lease_expire = 0,
                             std::string node = "node-a") const {
    AnnounceRequest request;
    request.node_id = std::move(node);
    request.file_id_sha256 = file;
    request.total_size = total_size;
    request.blocks = {Block(0), Block(1), Block(2)};
    request.lease_expire_unix_ms = lease_expire;
    request.now_unix_ms = now;
    return request;
  }

  LookupRequest LookupAt(std::uint64_t now, std::vector<std::uint32_t> blocks = {}) const {
    LookupRequest request;
    request.file_id_sha256 = file;
    request.block_ids = std::move(blocks);
    request.need = 2;
    request.now_unix_ms = now;
    return request;
  }
};

// ---------------------------------------------------------------------------
// 1. 纯函数
// ---------------------------------------------------------------------------

UVPP_TEST(index, key_plan_and_text) {
  const Digest file = MakeDigest(3);
  const std::string member = resource::LeaseMember(file, 7);
  CHECK_EQ(member, resource::FormatDigestHex(file) + ".7");
  auto parsed = resource::ParseLeaseMember(member);
  CHECK_TRUE(static_cast<bool>(parsed));
  CHECK_TRUE(parsed.value().first == file);
  CHECK_EQ(parsed.value().second, 7u);
  CHECK_EQ(resource::LeaseMember(parsed.value().first, parsed.value().second), member);

  // group 就是 XXH64(bid) 的 16 位小写 hex，与 block::GroupOf 同算法同输入。
  const std::string group = resource::BlockGroupHex(file, 7);
  CHECK_EQ(group.size(), 16u);
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx",
                static_cast<unsigned long long>(block::GroupOf(member)));
  CHECK_EQ(group, std::string(buf));

  // 严格反解：非小写 hex、缺块号、前导零、越界、垃圾字符都拒绝。
  CHECK_TRUE(!resource::ParseLeaseMember(""));
  CHECK_TRUE(!resource::ParseLeaseMember(resource::FormatDigestHex(file)));
  CHECK_TRUE(!resource::ParseLeaseMember(member + "x"));
  CHECK_TRUE(!resource::ParseLeaseMember(resource::FormatDigestHex(file) + ".07"));
  CHECK_TRUE(!resource::ParseLeaseMember(resource::FormatDigestHex(file) + ".-1"));
  CHECK_TRUE(!resource::ParseLeaseMember("ZZ" + resource::FormatDigestHex(file).substr(2) + ".1"));
  CHECK_TRUE(!resource::ParseLeaseMember(resource::FormatDigestHex(file) + ".4294967296"));

  CHECK_EQ(resource::BlockSetKey("uvpp:index", group), "uvpp:index:b:" + group);
  CHECK_EQ(resource::FileIndexKey("uvpp:index", "abcd"), "uvpp:index:bf:abcd");
  CHECK_EQ(resource::LeaseKey("uvpp:index", "node-a"), "uvpp:index:lease:node-a");
  CHECK_EQ(resource::MissKey("uvpp:index", "abcd"), "uvpp:index:miss:abcd");

  CHECK_EQ(resource::HashAlgoName(BlockHashAlgo::kSha256), std::string_view("sha256"));
  CHECK_EQ(resource::HashAlgoName(BlockHashAlgo::kBlake3), std::string_view("blake3"));
  CHECK_TRUE(static_cast<bool>(resource::ParseHashAlgo("sha256")));
  CHECK_TRUE(resource::ParseHashAlgo("sha256").value() == BlockHashAlgo::kSha256);
  CHECK_TRUE(resource::ParseHashAlgo("blake3").value() == BlockHashAlgo::kBlake3);
  CHECK_EQ(resource::ParseHashAlgo("md5").error(), UV_EINVAL);
  CHECK_EQ(std::string(resource::RejectReasonName(AnnounceRejectReason::kZeroHash)), "zero_hash");
  CHECK_EQ(std::string(resource::RejectReasonName(AnnounceRejectReason::kDuplicateBlock)),
           "duplicate_block");
}

UVPP_TEST(index, scoring_and_ranking) {
  resource::CandidateWeights weights;
  resource::CandidateView best;
  best.node_id = "a";
  best.rtt_us = 0;
  best.load = 0;
  best.heat = 1000;
  best.priority = 1000;
  best.same_zone = true;
  const std::uint64_t full = 1000ull * weights.rtt + 1000ull * weights.load +
                             1000ull * weights.zone + 1000ull * weights.heat +
                             1000ull * weights.priority;
  CHECK_EQ(resource::ScoreCandidate(best, weights), full);

  resource::CandidateView unknown = best;
  unknown.rtt_us = resource::kUnknownRtt;
  CHECK_EQ(resource::ScoreCandidate(unknown, weights), full - 1000ull * weights.rtt);
  resource::CandidateView slow = best;
  slow.rtt_us = 500000;  // 500 ms 及以上得 0 分
  CHECK_EQ(resource::ScoreCandidate(slow, weights), full - 1000ull * weights.rtt);
  resource::CandidateView cold = best;
  cold.load = 1000;
  cold.same_zone = false;
  cold.heat = 0;
  cold.priority = 0;
  CHECK_EQ(resource::ScoreCandidate(cold, weights), 1000ull * weights.rtt);

  // 排序：score 降 → priority 降 → rtt 升（未知最后）→ load 升 → node_id 升。
  std::vector<resource::CandidateView> views;
  resource::CandidateView v;
  v.node_id = "b"; v.rtt_us = 10000; v.priority = 5;
  views.push_back(v);
  v.node_id = "a"; v.rtt_us = 10000; v.priority = 5;
  views.push_back(v);  // 与 b 全同分 → node_id 升序在前
  v.node_id = "c"; v.rtt_us = 0; v.priority = 5;
  views.push_back(v);  // rtt 更小 → 第 1
  v.node_id = "d"; v.rtt_us = resource::kUnknownRtt; v.priority = 5;
  views.push_back(v);  // 未知 rtt → 最后
  v.node_id = "e"; v.rtt_us = 0; v.priority = 500;
  views.push_back(v);  // priority 更大 → 在 c 之前
  resource::RankCandidates(&views, weights);
  CHECK_EQ(views[0].node_id, std::string("e"));
  CHECK_EQ(views[1].node_id, std::string("c"));
  CHECK_EQ(views[2].node_id, std::string("a"));
  CHECK_EQ(views[3].node_id, std::string("b"));
  CHECK_EQ(views[4].node_id, std::string("d"));

  // 同一份输入排两次结果必须完全一致（无随机、无地址依赖）。
  std::vector<resource::CandidateView> again;
  for (const auto& item : views) again.push_back(item);
  resource::RankCandidates(&again, weights);
  for (std::size_t i = 0; i < again.size(); ++i) CHECK_EQ(again[i].node_id, views[i].node_id);
}

UVPP_TEST(index, options_validate) {
  CHECK_TRUE(static_cast<bool>(IndexOptions{}.Validate()));
  IndexOptions bad;
  bad.default_lease_ms = 0;
  CHECK_EQ(bad.Validate().error(), UV_EINVAL);
  bad = IndexOptions{};
  bad.ticket_ttl_sec = 0;
  CHECK_EQ(bad.Validate().error(), UV_EINVAL);
  bad = IndexOptions{};
  bad.candidate_factor = resource::kCandidateFactor + 1;  // 超过 3 倍不是"可调项"
  CHECK_EQ(bad.Validate().error(), UV_EINVAL);
  bad = IndexOptions{};
  bad.candidate_factor = 0;
  CHECK_EQ(bad.Validate().error(), UV_EINVAL);
  bad = IndexOptions{};
  bad.max_lookup_blocks = 0;
  CHECK_EQ(bad.Validate().error(), UV_EINVAL);
  bad = IndexOptions{};
  bad.miss_ttl_ms = 0;
  CHECK_EQ(bad.Validate().error(), UV_EINVAL);
  bad = IndexOptions{};
  bad.key_prefix.clear();
  CHECK_EQ(bad.Validate().error(), UV_EINVAL);

  IndexServiceDeps deps;  // 没有 store
  CHECK_EQ(resource::CreateIndexService(std::move(deps)).error(), UV_EINVAL);
}

// ---------------------------------------------------------------------------
// 2. 公告
// ---------------------------------------------------------------------------

UVPP_TEST(index, announce_request_level_rejects) {
  auto loop = Loop::Create();
  Fixture fx;

  // total_size = 0
  auto request = fx.AnnounceAt(kBaseNow);
  request.total_size = 0;
  CHECK_EQ(Drive(loop.get(), fx.service->Announce(request)).error(), UV_EINVAL);

  // 空 file 摘要
  request = fx.AnnounceAt(kBaseNow);
  request.file_id_sha256 = Digest{};
  CHECK_EQ(Drive(loop.get(), fx.service->Announce(request)).error(), UV_EINVAL);

  // 空 node_id
  request = fx.AnnounceAt(kBaseNow);
  request.node_id.clear();
  CHECK_EQ(Drive(loop.get(), fx.service->Announce(request)).error(), UV_EINVAL);

  // 显式租约已过期
  request = fx.AnnounceAt(kBaseNow, kBaseNow);
  CHECK_EQ(Drive(loop.get(), fx.service->Announce(request)).error(), UV_EINVAL);

  // 块数 > 512
  request = fx.AnnounceAt(kBaseNow);
  request.blocks.clear();
  for (std::uint32_t i = 0; i <= resource::kMaxBlocksPerAnnounce; ++i) request.blocks.push_back(fx.Block(i));
  CHECK_EQ(Drive(loop.get(), fx.service->Announce(request)).error(), UV_EMSGSIZE);

  // 一个都没落库
  auto stat = Drive(loop.get(), fx.store->FileStat(fx.file));
  CHECK_TRUE(static_cast<bool>(stat));
  CHECK_TRUE(!stat.value().has_value());
  CHECK_EQ(fx.service->Stats().announces, 0u);
}

UVPP_TEST(index, announce_per_block_rejects_and_accepts_rest) {
  auto loop = Loop::Create();
  Fixture fx;

  auto request = fx.AnnounceAt(kBaseNow);
  request.blocks.clear();
  BlockAnnounce bad_algo = fx.Block(0);
  bad_algo.hash_algo = static_cast<BlockHashAlgo>(99);
  BlockAnnounce zero_hash = fx.Block(1);
  zero_hash.block_sha256 = Digest{};
  BlockAnnounce out_of_range = fx.Block(3);  // 文件只有 3 块（0..2）
  BlockAnnounce good0 = fx.Block(0);
  BlockAnnounce dup = fx.Block(0);
  request.blocks = {bad_algo, zero_hash, out_of_range, good0, dup};

  auto result = Drive(loop.get(), fx.service->Announce(request));
  CHECK_TRUE(static_cast<bool>(result));
  CHECK_EQ(result.value().accepted, 1u);
  CHECK_EQ(result.value().rejected.size(), 4u);
  CHECK_TRUE(result.value().rejected[0].reason == AnnounceRejectReason::kUnsupportedHashAlgo);
  CHECK_TRUE(result.value().rejected[1].reason == AnnounceRejectReason::kZeroHash);
  CHECK_TRUE(result.value().rejected[2].reason == AnnounceRejectReason::kBlockIdOutOfRange);
  CHECK_EQ(result.value().rejected[2].block_id, 3u);
  CHECK_TRUE(result.value().rejected[3].reason == AnnounceRejectReason::kDuplicateBlock);
  CHECK_TRUE(result.value().projected);
  CHECK_EQ(result.value().lease_expire_unix_ms, kBaseNow + IndexOptions{}.default_lease_ms);
  CHECK_EQ(result.value().block_count, 3u);

  auto stats = fx.service->Stats();
  CHECK_EQ(stats.announces, 1u);
  CHECK_EQ(stats.blocks_accepted, 1u);
  CHECK_EQ(stats.blocks_rejected, 4u);

  // 权威里只落了好的那一条
  auto replicas = Drive(loop.get(), fx.store->Replicas(fx.file, {}));
  CHECK_TRUE(static_cast<bool>(replicas));
  CHECK_EQ(replicas.value().size(), 1u);
  CHECK_EQ(replicas.value()[0].block_id, 0u);
  CHECK_EQ(replicas.value()[0].node_id, std::string("node-a"));

  // 同一 (file, block, node) 再报一次是覆盖，不是追加
  auto again = Drive(loop.get(), fx.service->Announce(fx.AnnounceAt(kBaseNow + 1000)));
  CHECK_TRUE(static_cast<bool>(again));
  replicas = Drive(loop.get(), fx.store->Replicas(fx.file, {}));
  CHECK_EQ(replicas.value().size(), 3u);
}

UVPP_TEST(index, announce_node_lease_gate) {
  auto loop = Loop::Create();
  auto store = std::make_shared<MemoryIndexStore>();
  auto lease = std::make_shared<FakeNodeLease>();
  lease->alive = false;
  IndexServiceDeps deps;
  deps.store = store;
  deps.node_lease = lease;
  auto service = resource::CreateIndexService(std::move(deps)).value();

  Fixture fx;
  auto request = fx.AnnounceAt(kBaseNow);
  CHECK_EQ(Drive(loop.get(), service->Announce(request)).error(), UV_EPERM);
  auto stat = Drive(loop.get(), store->FileStat(fx.file));
  CHECK_TRUE(static_cast<bool>(stat));
  CHECK_TRUE(!stat.value().has_value());

  lease->alive = true;
  auto ok = Drive(loop.get(), service->Announce(request));
  CHECK_TRUE(static_cast<bool>(ok));
  CHECK_EQ(ok.value().accepted, 3u);
}

// ---------------------------------------------------------------------------
// 3. 查询
// ---------------------------------------------------------------------------

UVPP_TEST(index, lookup_authority_then_cache_hit) {
  auto loop = Loop::Create();
  Fixture fx;
  fx.store->SetProfile("node-a", NodeProfile{0, 10, 1, 0, "xa"});

  auto announced = Drive(loop.get(), fx.service->Announce(fx.AnnounceAt(kBaseNow)));
  CHECK_TRUE(static_cast<bool>(announced));

  // 第一查：投影因 Project 一起写了，所以第一次就是命中。
  // 先把投影清掉，构造"投影冷 → 回源 + 回填"。
  fx.cache->Clear();
  auto miss = Drive(loop.get(), fx.service->Lookup(fx.LookupAt(kBaseNow + 1)));
  CHECK_TRUE(static_cast<bool>(miss));
  CHECK_TRUE(!miss.value().cache_hit);
  CHECK_TRUE(!miss.value().negative_hit);
  CHECK_EQ(miss.value().blocks.size(), 3u);
  for (const auto& blk : miss.value().blocks) {
    CHECK_TRUE(blk.schedulable);
    CHECK_EQ(blk.nodes.size(), 1u);
    CHECK_EQ(blk.nodes[0], std::string("node-a"));
  }
  CHECK_TRUE(miss.value().ticket.empty());  // 没签名器不签
  auto stats = fx.service->Stats();
  CHECK_EQ(stats.lookup_misses, 1u);
  CHECK_EQ(stats.backfills, 1u);

  // 第二查：候选全从投影来。
  auto hit = Drive(loop.get(), fx.service->Lookup(fx.LookupAt(kBaseNow + 2)));
  CHECK_TRUE(static_cast<bool>(hit));
  CHECK_TRUE(hit.value().cache_hit);
  CHECK_EQ(hit.value().blocks.size(), 3u);
  CHECK_EQ(hit.value().blocks[0].nodes[0], std::string("node-a"));
  stats = fx.service->Stats();
  CHECK_EQ(stats.lookup_hits, 1u);
  CHECK_EQ(stats.lookups, 2u);

  // 投影租约到期（> lease_expire）→ 投影里没有在租候选 → 回源 → 权威也过期 → 不可调度。
  const std::uint64_t after_lease = kBaseNow + IndexOptions{}.default_lease_ms + 10;
  auto expired = Drive(loop.get(), fx.service->Lookup(fx.LookupAt(after_lease)));
  CHECK_TRUE(static_cast<bool>(expired));
  CHECK_TRUE(!expired.value().cache_hit);
  for (const auto& blk : expired.value().blocks) CHECK_TRUE(!blk.schedulable);

  // 没有任何在租副本 → 记负缓存；下一次同 ms 查询直接 negative_hit。
  auto neg = Drive(loop.get(), fx.service->Lookup(fx.LookupAt(after_lease)));
  CHECK_TRUE(static_cast<bool>(neg));
  CHECK_TRUE(neg.value().negative_hit);
  CHECK_TRUE(!neg.value().cache_hit);
  CHECK_EQ(fx.service->Stats().negative_hits, 1u);

  // 负缓存 1 s 后过期 → 又回源，依然 no candidates。
  auto after_miss = Drive(loop.get(), fx.service->Lookup(fx.LookupAt(after_lease + 1500)));
  CHECK_TRUE(static_cast<bool>(after_miss));
  CHECK_TRUE(!after_miss.value().negative_hit);

  // 不存在的文件：权威没有，且没有投影命中 → UV_ENOENT。
  LookupRequest unknown = fx.LookupAt(kBaseNow);
  unknown.file_id_sha256 = MakeDigest(200);
  CHECK_EQ(Drive(loop.get(), fx.service->Lookup(unknown)).error(), UV_ENOENT);
}

UVPP_TEST(index, lookup_ranking_prefers_rtt_zone_and_need_cap) {
  auto loop = Loop::Create();
  Fixture fx;
  fx.store->SetProfile("slow", NodeProfile{0, 0, 1, 0, "sh"});
  fx.store->SetProfile("near", NodeProfile{0, 0, 1, 0, "xa"});

  auto r1 = Drive(loop.get(), fx.service->Announce(fx.AnnounceAt(kBaseNow, 0, "slow")));
  auto r2 = Drive(loop.get(), fx.service->Announce(fx.AnnounceAt(kBaseNow, 0, "near")));
  CHECK_TRUE(static_cast<bool>(r1));
  CHECK_TRUE(static_cast<bool>(r2));

  LookupRequest request = fx.LookupAt(kBaseNow + 1, {1});
  request.need = 1;
  request.zone = "xa";
  request.rtts.push_back(resource::RttHint{std::string("slow"), 5000});
  request.rtts.push_back(resource::RttHint{std::string("near"), 150000});
  auto result = Drive(loop.get(), fx.service->Lookup(request));
  CHECK_TRUE(static_cast<bool>(result));
  CHECK_EQ(result.value().blocks.size(), 1u);
  CHECK_EQ(result.value().blocks[0].block_id, 1u);
  CHECK_EQ(result.value().blocks[0].nodes.size(), 1u);  // need = 1 截断
  // near：rtt 桶 (500-150)/0.5 = 700*4=2800 + load 2000 + zone 3000 = 7800
  // slow：rtt 桶 990*4=3960 + load 2000 + zone 0 = 5960 → near 仍在前
  CHECK_EQ(result.value().blocks[0].nodes[0], std::string("near"));

  // need = 2 时两个都在，且依旧 near 在前
  request.need = 2;
  auto both = Drive(loop.get(), fx.service->Lookup(request));
  CHECK_TRUE(static_cast<bool>(both));
  CHECK_EQ(both.value().blocks[0].nodes.size(), 2u);
  CHECK_EQ(both.value().blocks[0].nodes[0], std::string("near"));
  CHECK_EQ(both.value().blocks[0].nodes[1], std::string("slow"));

  // 查询块数上限
  request.block_ids.clear();
  for (std::uint32_t i = 0; i <= resource::kMaxLookupBlocks; ++i) request.block_ids.push_back(i);
  CHECK_EQ(Drive(loop.get(), fx.service->Lookup(request)).error(), UV_EMSGSIZE);
}

UVPP_TEST(index, withdraw_removes_replicas_and_projection) {
  auto loop = Loop::Create();
  Fixture fx;
  auto announced = Drive(loop.get(), fx.service->Announce(fx.AnnounceAt(kBaseNow)));
  CHECK_TRUE(static_cast<bool>(announced));

  resource::WithdrawRequest request;
  request.file_id_sha256 = fx.file;
  request.node_id = "node-a";
  request.block_ids = {0, 1};  // 只撤两块
  auto removed = Drive(loop.get(), fx.service->Withdraw(request));
  CHECK_TRUE(static_cast<bool>(removed));
  CHECK_EQ(removed.value(), 2u);

  auto replicas = Drive(loop.get(), fx.store->Replicas(fx.file, {}));
  CHECK_EQ(replicas.value().size(), 1u);
  CHECK_EQ(replicas.value()[0].block_id, 2u);

  auto lookup = Drive(loop.get(), fx.service->Lookup(fx.LookupAt(kBaseNow + 1)));
  CHECK_TRUE(static_cast<bool>(lookup));
  CHECK_EQ(lookup.value().blocks.size(), 3u);
  CHECK_TRUE(!lookup.value().blocks[0].schedulable);
  CHECK_TRUE(!lookup.value().blocks[1].schedulable);
  CHECK_TRUE(lookup.value().blocks[2].schedulable);

  // 不带 block_ids = 撤该节点在这个文件上的全部
  resource::WithdrawRequest all;
  all.file_id_sha256 = fx.file;
  all.node_id = "node-a";
  auto removed_all = Drive(loop.get(), fx.service->Withdraw(all));
  CHECK_TRUE(static_cast<bool>(removed_all));
  CHECK_EQ(removed_all.value(), 1u);
  CHECK_EQ(fx.service->Stats().withholds, 2u);

  auto empty = Drive(loop.get(), fx.store->Replicas(fx.file, {}));
  CHECK_EQ(empty.value().size(), 0u);

  // 空 node_id / 空摘要直接拒绝
  resource::WithdrawRequest bad;
  bad.file_id_sha256 = fx.file;
  CHECK_EQ(Drive(loop.get(), fx.service->Withdraw(bad)).error(), UV_EINVAL);
}

UVPP_TEST(index, lookup_issues_ticket_when_signer_present) {
  auto loop = Loop::Create();
  Fixture fx(true);

  auto announced = Drive(loop.get(), fx.service->Announce(fx.AnnounceAt(kBaseNow)));
  CHECK_TRUE(static_cast<bool>(announced));

  LookupRequest request = fx.LookupAt(kBaseNow + 1, {0, 2});
  request.client_id = "client-9";
  auto result = Drive(loop.get(), fx.service->Lookup(request));
  CHECK_TRUE(static_cast<bool>(result));
  CHECK_TRUE(!result.value().ticket.empty());
  const std::int64_t now_sec = static_cast<std::int64_t>(kBaseNow / 1000);
  CHECK_EQ(result.value().ticket_expire_at, now_sec + 60);

  resource::TicketCheck check;
  check.file_id_sha256 = fx.file;
  check.client_id = "client-9";
  auto verified = resource::VerifyTicket(result.value().ticket, *fx.signer, now_sec + 1, check);
  CHECK_TRUE(static_cast<bool>(verified));
  CHECK_EQ(verified.value().block_ids.size(), 2u);

  // 不可调度（没有在租副本）就不签。
  LookupRequest empty = fx.LookupAt(kBaseNow + 1, {0});
  empty.file_id_sha256 = MakeDigest(1);  // 权威没有 → ENOENT
  CHECK_EQ(Drive(loop.get(), fx.service->Lookup(empty)).error(), UV_ENOENT);
}

// ---------------------------------------------------------------------------
// 4. 维护
// ---------------------------------------------------------------------------

UVPP_TEST(index, sweep_expired_leases_clears_projection_only) {
  auto loop = Loop::Create();
  Fixture fx;
  auto announced = Drive(loop.get(), fx.service->Announce(fx.AnnounceAt(kBaseNow)));
  CHECK_TRUE(static_cast<bool>(announced));

  // 还没到期：一条都不清
  const std::uint64_t expire = kBaseNow + IndexOptions{}.default_lease_ms;
  auto early = Drive(loop.get(), fx.service->SweepExpiredLeases("node-a", kBaseNow + 1, 200));
  CHECK_TRUE(static_cast<bool>(early));
  CHECK_EQ(early.value(), 0u);

  auto swept = Drive(loop.get(), fx.service->SweepExpiredLeases("node-a", expire, 200));
  CHECK_TRUE(static_cast<bool>(swept));
  CHECK_EQ(swept.value(), 3u);
  CHECK_EQ(fx.service->Stats().sweeps, 2u);

  // 清扫只动投影：权威行还在（租约过期是读时判断）。
  auto replicas = Drive(loop.get(), fx.store->Replicas(fx.file, {}));
  CHECK_TRUE(static_cast<bool>(replicas));
  CHECK_EQ(replicas.value().size(), 3u);

  // 投影没了 → 回源；权威租约也过期 → 不可调度。
  auto lookup = Drive(loop.get(), fx.service->Lookup(fx.LookupAt(expire + 1)));
  CHECK_TRUE(static_cast<bool>(lookup));
  CHECK_TRUE(!lookup.value().cache_hit);
  for (const auto& blk : lookup.value().blocks) CHECK_TRUE(!blk.schedulable);

  // 不存在的节点：0 条
  auto none = Drive(loop.get(), fx.service->SweepExpiredLeases("ghost", expire + 1, 200));
  CHECK_TRUE(static_cast<bool>(none));
  CHECK_EQ(none.value(), 0u);

  // 空 node_id 拒绝
  CHECK_EQ(Drive(loop.get(), fx.service->SweepExpiredLeases("", expire, 200)).error(), UV_EINVAL);

  // 权威侧过期清理由 store 负责
  auto purged = Drive(loop.get(), fx.store->DeleteExpired(expire, 100));
  CHECK_TRUE(static_cast<bool>(purged));
  CHECK_EQ(purged.value(), 3u);
  auto gone = Drive(loop.get(), fx.store->Replicas(fx.file, {}));
  CHECK_EQ(gone.value().size(), 0u);
}

UVPP_TEST(index, repair_detects_divergence_and_reprojects) {
  auto loop = Loop::Create();
  Fixture fx;
  auto announced = Drive(loop.get(), fx.service->Announce(fx.AnnounceAt(kBaseNow)));
  CHECK_TRUE(static_cast<bool>(announced));

  // 初始一致
  auto clean = Drive(loop.get(), fx.service->Repair(10, kBaseNow + 1));
  CHECK_TRUE(static_cast<bool>(clean));
  CHECK_EQ(clean.value().sampled, 1u);
  CHECK_EQ(clean.value().divergent, 0u);
  CHECK_EQ(clean.value().repaired, 0u);
  CHECK_TRUE(!clean.value().threshold_exceeded);

  // 把投影清掉（只剩权威）→ 判定为不一致并整份重投影
  fx.cache->Clear();
  auto repaired = Drive(loop.get(), fx.service->Repair(10, kBaseNow + 2));
  CHECK_TRUE(static_cast<bool>(repaired));
  CHECK_EQ(repaired.value().sampled, 1u);
  CHECK_EQ(repaired.value().divergent, 1u);
  CHECK_EQ(repaired.value().repaired, 1u);
  CHECK_TRUE(repaired.value().threshold_exceeded);  // 1/1 > 1‰

  // 修好了 → 下一次查询又走投影
  auto hit = Drive(loop.get(), fx.service->Lookup(fx.LookupAt(kBaseNow + 3)));
  CHECK_TRUE(static_cast<bool>(hit));
  CHECK_TRUE(hit.value().cache_hit);
  CHECK_EQ(fx.service->Stats().repairs, 2u);

  // 没有投影层：Repair 返回 UV_EINVAL
  IndexServiceDeps deps;
  deps.store = std::make_shared<MemoryIndexStore>();
  auto no_cache = resource::CreateIndexService(std::move(deps)).value();
  CHECK_EQ(Drive(loop.get(), no_cache->Repair(1, kBaseNow)).error(), UV_EINVAL);
}

UVPP_TEST(index, lookup_without_cache_always_reads_authority) {
  auto loop = Loop::Create();
  auto store = std::make_shared<MemoryIndexStore>();
  IndexServiceDeps deps;
  deps.store = store;
  auto service = resource::CreateIndexService(std::move(deps)).value();

  Fixture fx;
  auto announced = Drive(loop.get(), service->Announce(fx.AnnounceAt(kBaseNow)));
  CHECK_TRUE(static_cast<bool>(announced));
  CHECK_TRUE(!announced.value().projected);

  auto first = Drive(loop.get(), service->Lookup(fx.LookupAt(kBaseNow + 1)));
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_TRUE(!first.value().cache_hit);
  CHECK_EQ(first.value().blocks.size(), 3u);
  auto second = Drive(loop.get(), service->Lookup(fx.LookupAt(kBaseNow + 2)));
  CHECK_TRUE(static_cast<bool>(second));
  CHECK_TRUE(!second.value().cache_hit);
  CHECK_EQ(service->Stats().lookups, 2u);
  CHECK_EQ(service->Stats().lookup_hits, 0u);
}

}  // namespace