// uvpp - PCDN 资源索引服务（S3）实现：语义层 + 内存介质。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/index_service.h>

#include <uvpp/core/hash.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_set>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

/// 与 `registry::NodeInfo` 同口径的 node_id 长度上限；pcdn 不引 registry 头，常量抄在这里。
constexpr std::size_t kMaxNodeIdLen = 128;

bool IsZeroDigest(const Digest& digest) noexcept {
  for (const std::uint8_t byte : digest) {
    if (byte != 0) return false;
  }
  return true;
}

std::uint64_t NowUnixMs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

bool IsKnownAlgo(BlockHashAlgo algo) noexcept {
  return algo == BlockHashAlgo::kSha256 || algo == BlockHashAlgo::kBlake3;
}

bool IsLowerHex(std::string_view text) noexcept {
  if (text.empty()) return false;
  for (const char ch : text) {
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
  }
  return true;
}

int HexNibble(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

std::string GroupHexFromBid(std::string_view bid) {
  auto sum = hash::Xxh64Sum(
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(bid.data()), bid.size()));
  const std::uint64_t value = sum ? static_cast<std::uint64_t>(sum.value()) : 0;
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
  return std::string(buf, 16);
}

std::string DigestToHex(const Digest& digest) { return FormatDigestHex(digest); }

}  // namespace

// ---------------------------------------------------------------------------
// 文本形态
// ---------------------------------------------------------------------------

std::string_view HashAlgoName(BlockHashAlgo algo) noexcept {
  switch (algo) {
    case BlockHashAlgo::kSha256:
      return "sha256";
    case BlockHashAlgo::kBlake3:
      return "blake3";
  }
  return "";
}

Result<BlockHashAlgo> ParseHashAlgo(std::string_view name) {
  if (name == "sha256") return Result<BlockHashAlgo>(BlockHashAlgo::kSha256);
  if (name == "blake3") return Result<BlockHashAlgo>(BlockHashAlgo::kBlake3);
  return Error(UV_EINVAL);
}

const char* RejectReasonName(AnnounceRejectReason reason) noexcept {
  switch (reason) {
    case AnnounceRejectReason::kUnsupportedHashAlgo:
      return "unsupported_hash_algo";
    case AnnounceRejectReason::kZeroHash:
      return "zero_hash";
    case AnnounceRejectReason::kBlockIdOutOfRange:
      return "block_id_out_of_range";
    case AnnounceRejectReason::kDuplicateBlock:
      return "duplicate_block";
  }
  return "unknown";
}

// ---------------------------------------------------------------------------
// 键计划
// ---------------------------------------------------------------------------

std::string LeaseMember(const Digest& file_id_sha256, std::uint32_t block_id) {
  std::string out = DigestToHex(file_id_sha256);
  out.push_back('.');
  out.append(std::to_string(block_id));
  return out;
}

std::string BlockGroupHex(const Digest& file_id_sha256, std::uint32_t block_id) {
  return GroupHexFromBid(LeaseMember(file_id_sha256, block_id));
}

Result<std::pair<Digest, std::uint32_t>> ParseLeaseMember(std::string_view member) {
  const std::size_t dot = member.find('.');
  if (dot == std::string_view::npos) return Error(UV_EINVAL);
  const std::string_view hex = member.substr(0, dot);
  const std::string_view num = member.substr(dot + 1);
  if (hex.size() != kDigestBytes * 2 || !IsLowerHex(hex)) return Error(UV_EINVAL);
  if (num.empty() || (num.size() > 1 && num[0] == '0')) return Error(UV_EINVAL);
  std::uint64_t value = 0;
  for (const char ch : num) {
    if (ch < '0' || ch > '9') return Error(UV_EINVAL);
    value = value * 10 + static_cast<std::uint64_t>(ch - '0');
    if (value > 0xFFFFFFFFull) return Error(UV_EINVAL);
  }
  Digest digest{};
  for (std::size_t i = 0; i < kDigestBytes; ++i) {
    const int hi = HexNibble(hex[i * 2]);
    const int lo = HexNibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return Error(UV_EINVAL);
    digest[i] = static_cast<std::uint8_t>((hi << 4) | lo);
  }
  return Result<std::pair<Digest, std::uint32_t>>(
      std::pair<Digest, std::uint32_t>{digest, static_cast<std::uint32_t>(value)});
}

std::string BlockSetKey(std::string_view key_prefix, std::string_view group_hex) {
  std::string out(key_prefix);
  out.append(":b:");
  out.append(group_hex);
  return out;
}

std::string FileIndexKey(std::string_view key_prefix, std::string_view file_hex) {
  std::string out(key_prefix);
  out.append(":bf:");
  out.append(file_hex);
  return out;
}

std::string LeaseKey(std::string_view key_prefix, std::string_view node_id) {
  std::string out(key_prefix);
  out.append(":lease:");
  out.append(node_id);
  return out;
}

std::string MissKey(std::string_view key_prefix, std::string_view file_hex) {
  std::string out(key_prefix);
  out.append(":miss:");
  out.append(file_hex);
  return out;
}

// ---------------------------------------------------------------------------
// 打分
// ---------------------------------------------------------------------------

std::uint64_t ScoreCandidate(const CandidateView& view, const CandidateWeights& weights) {
  std::uint64_t rtt_bucket = 0;
  if (view.rtt_us != kUnknownRtt && view.rtt_us < 500000u) {
    rtt_bucket = (500000u - view.rtt_us) / 500u;  // 0..1000
  }
  const std::uint64_t load_bucket = view.load >= 1000u ? 0u : 1000u - view.load;
  const std::uint64_t zone_bucket = view.same_zone ? 1000u : 0u;
  const std::uint64_t heat_bucket = std::min<std::uint64_t>(view.heat, 1000u);
  const std::uint64_t priority_bucket = std::min<std::uint64_t>(view.priority, 1000u);
  return rtt_bucket * weights.rtt + load_bucket * weights.load + zone_bucket * weights.zone +
         heat_bucket * weights.heat + priority_bucket * weights.priority;
}

void RankCandidates(std::vector<CandidateView>* candidates, const CandidateWeights& weights) {
  if (candidates == nullptr) return;
  std::vector<std::pair<std::uint64_t, CandidateView>> scored;
  scored.reserve(candidates->size());
  for (auto& view : *candidates) {
    scored.emplace_back(ScoreCandidate(view, weights), std::move(view));
  }
  std::sort(scored.begin(), scored.end(),
            [](const std::pair<std::uint64_t, CandidateView>& a,
               const std::pair<std::uint64_t, CandidateView>& b) {
              if (a.first != b.first) return a.first > b.first;
              if (a.second.priority != b.second.priority) {
                return a.second.priority > b.second.priority;
              }
              const std::uint32_t ra = a.second.rtt_us == kUnknownRtt ? 0xFFFFFFFEu : a.second.rtt_us;
              const std::uint32_t rb = b.second.rtt_us == kUnknownRtt ? 0xFFFFFFFEu : b.second.rtt_us;
              if (ra != rb) return ra < rb;
              if (a.second.load != b.second.load) return a.second.load < b.second.load;
              return a.second.node_id < b.second.node_id;
            });
  candidates->clear();
  for (auto& item : scored) candidates->push_back(std::move(item.second));
}

// ---------------------------------------------------------------------------
// 选项
// ---------------------------------------------------------------------------

Result<void> IndexOptions::Validate() const {
  if (default_lease_ms == 0) return Error(UV_EINVAL);
  if (ticket_ttl_sec == 0) return Error(UV_EINVAL);
  if (max_lookup_blocks == 0 || max_lookup_blocks > kMaxLookupBlocks) return Error(UV_EINVAL);
  if (candidate_factor == 0 || candidate_factor > kCandidateFactor) return Error(UV_EINVAL);
  if (miss_ttl_ms == 0) return Error(UV_EINVAL);
  if (file_index_ttl_max_ms == 0) return Error(UV_EINVAL);
  if (key_prefix.empty()) return Error(UV_EINVAL);
  return Result<void>{};
}

// ---------------------------------------------------------------------------
// IndexServiceImpl
// ---------------------------------------------------------------------------

namespace {

class IndexServiceImpl final : public IndexService {
 public:
  explicit IndexServiceImpl(IndexServiceDeps deps) : deps_(std::move(deps)) {}

  Task<Result<AnnounceResult>> Announce(const AnnounceRequest& request) override;
  Task<Result<std::size_t>> Withdraw(const WithdrawRequest& request) override;
  Task<Result<LookupResult>> Lookup(const LookupRequest& request) override;
  Task<Result<std::size_t>> SweepExpiredLeases(std::string_view node_id, std::uint64_t now_unix_ms,
                                               std::size_t batch) override;
  Task<Result<RepairReport>> Repair(std::size_t sample_size, std::uint64_t now_unix_ms) override;
  IndexStats Stats() const override;

 private:
  /// 把若干（block_id → 候选节点）落成 `LookupResult` 的块列表（打分 + 截断 + 排序）。
  Task<Result<std::vector<LookupBlock>>> BuildBlocks(
      const Digest& file, const std::vector<std::uint32_t>& block_ids,
      const std::map<std::uint32_t, std::vector<std::string>>& candidates,
      const LookupRequest& request, bool load_profiles_from_store);

  /// 用权威副本重投影一个文件（repair / 回填共用）。
  Task<Result<std::size_t>> Reproject(const Digest& file, std::span<const ReplicaRecord> replicas,
                                      std::uint64_t now_unix_ms);

  template <typename Fn>
  void AddStats(Fn&& fn) {
    std::lock_guard<std::mutex> lock(mu_);
    fn(stats_);
  }

  IndexServiceDeps deps_;
  mutable std::mutex mu_;
  IndexStats stats_{};
};

IndexStats IndexServiceImpl::Stats() const {
  std::lock_guard<std::mutex> lock(mu_);
  return stats_;
}

Task<Result<AnnounceResult>> IndexServiceImpl::Announce(const AnnounceRequest& request) {
  const std::uint64_t now = request.now_unix_ms != 0 ? request.now_unix_ms : NowUnixMs();
  if (request.node_id.empty() || request.node_id.size() > kMaxNodeIdLen) {
    co_return Error(UV_EINVAL);
  }
  if (IsZeroDigest(request.file_id_sha256)) co_return Error(UV_EINVAL);
  if (request.total_size == 0) co_return Error(UV_EINVAL);
  auto block_count = BlockLayout::Count(request.total_size);
  if (!block_count) co_return Error(block_count.error());
  if (request.blocks.size() > kMaxBlocksPerAnnounce) co_return Error(UV_EMSGSIZE);

  std::uint64_t lease_expire = request.lease_expire_unix_ms;
  if (lease_expire == 0) {
    lease_expire = now + deps_.options.default_lease_ms;
  } else if (lease_expire <= now) {
    co_return Error(UV_EINVAL);
  }

  if (deps_.node_lease) {
    auto alive = co_await deps_.node_lease->IsAlive(request.node_id);
    if (!alive) co_return Error(alive.error());
    if (!*alive) co_return Error(UV_EPERM);
  }

  AnnounceResult out;
  out.lease_expire_unix_ms = lease_expire;
  out.block_count = *block_count;

  std::vector<ReplicaRecord> accepted;
  std::vector<ProjectItem> items;
  accepted.reserve(request.blocks.size());
  items.reserve(request.blocks.size());
  std::unordered_set<std::uint32_t> seen;
  const std::uint32_t count32 = static_cast<std::uint32_t>(*block_count);

  for (const auto& block : request.blocks) {
    const auto reject = [&](AnnounceRejectReason reason) {
      out.rejected.push_back(RejectedBlock{block.block_id, reason});
    };
    if (!IsKnownAlgo(block.hash_algo)) {
      reject(AnnounceRejectReason::kUnsupportedHashAlgo);
      continue;
    }
    if (IsZeroDigest(block.block_sha256)) {
      reject(AnnounceRejectReason::kZeroHash);
      continue;
    }
    if (block.block_id >= count32) {
      reject(AnnounceRejectReason::kBlockIdOutOfRange);
      continue;
    }
    if (!seen.insert(block.block_id).second) {
      reject(AnnounceRejectReason::kDuplicateBlock);
      continue;
    }
    ReplicaRecord record;
    record.file_id_sha256 = request.file_id_sha256;
    record.block_id = block.block_id;
    record.node_id = request.node_id;
    record.block_sha256 = block.block_sha256;
    record.hash_algo = block.hash_algo;
    record.block_length = block.block_length;
    record.lease_expire_unix_ms = lease_expire;
    accepted.push_back(std::move(record));
    items.push_back(ProjectItem{block.block_id, BlockGroupHex(request.file_id_sha256, block.block_id)});
  }

  out.accepted = static_cast<std::uint32_t>(accepted.size());

  if (!accepted.empty()) {
    FileStatRecord stat;
    stat.file_id_sha256 = request.file_id_sha256;
    stat.total_size = request.total_size;
    stat.block_count = count32;
    auto upserted = co_await deps_.store->UpsertFile(stat, accepted);
    if (!upserted) co_return Error(upserted.error());
  }

  if (deps_.cache && !items.empty()) {
    const std::uint64_t remaining = lease_expire > now ? lease_expire - now : 0;
    std::uint32_t ttl = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(remaining, deps_.options.file_index_ttl_max_ms));
    if (ttl == 0) ttl = 1;
    auto projected = co_await deps_.cache->Project(request.node_id, request.file_id_sha256, items,
                                                   lease_expire, ttl, now);
    if (projected) {
      out.projected = true;
    } else {
      AddStats([](IndexStats& s) { ++s.cache_failures; });
    }
  }

  const std::uint32_t rejected = static_cast<std::uint32_t>(out.rejected.size());
  const std::uint32_t accepted_count = out.accepted;
  AddStats([accepted_count, rejected](IndexStats& s) {
    ++s.announces;
    s.blocks_accepted += accepted_count;
    s.blocks_rejected += rejected;
  });
  co_return Result<AnnounceResult>(std::move(out));
}

Task<Result<std::size_t>> IndexServiceImpl::Withdraw(const WithdrawRequest& request) {
  if (request.node_id.empty() || IsZeroDigest(request.file_id_sha256)) co_return Error(UV_EINVAL);

  auto existing = co_await deps_.store->Replicas(request.file_id_sha256, request.block_ids);
  if (!existing) co_return Error(existing.error());
  std::vector<std::uint32_t> blocks;
  for (const auto& replica : *existing) {
    if (replica.node_id == request.node_id) blocks.push_back(replica.block_id);
  }

  auto deleted = co_await deps_.store->DeleteReplicas(request.file_id_sha256, request.node_id,
                                                      request.block_ids);
  if (!deleted) co_return Error(deleted.error());

  if (deps_.cache && !blocks.empty()) {
    auto removed = co_await deps_.cache->Remove(request.node_id, request.file_id_sha256, blocks);
    if (!removed) AddStats([](IndexStats& s) { ++s.cache_failures; });
  }
  AddStats([](IndexStats& s) { ++s.withholds; });
  co_return deleted;
}

Task<Result<std::vector<LookupBlock>>> IndexServiceImpl::BuildBlocks(
    const Digest& file, const std::vector<std::uint32_t>& block_ids,
    const std::map<std::uint32_t, std::vector<std::string>>& candidates,
    const LookupRequest& request, bool load_profiles_from_store) {
  // 收集全部候选节点，批量查一次画像。
  std::vector<std::string> nodes;
  for (const auto& kv : candidates) {
    for (const auto& node : kv.second) nodes.push_back(node);
  }
  std::sort(nodes.begin(), nodes.end());
  nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());

  std::vector<NodeProfile> profiles(nodes.size());
  if (load_profiles_from_store && deps_.store && !nodes.empty()) {
    auto loaded = co_await deps_.store->LoadProfiles(nodes);
    if (!loaded) co_return Error(loaded.error());
    profiles = std::move(*loaded);
  }
  std::map<std::string, NodeProfile> profile_by_node;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    profile_by_node.emplace(nodes[i], i < profiles.size() ? profiles[i] : NodeProfile{});
  }
  std::map<std::string, std::uint32_t> rtt_by_node;
  for (const auto& hint : request.rtts) {
    rtt_by_node[std::string(hint.node_id)] = hint.rtt_us;
  }

  std::vector<LookupBlock> out;
  out.reserve(block_ids.size());
  for (const std::uint32_t block_id : block_ids) {
    LookupBlock block;
    block.block_id = block_id;
    auto it = candidates.find(block_id);
    if (it != candidates.end() && !it->second.empty()) {
      std::vector<CandidateView> views;
      views.reserve(it->second.size());
      for (const auto& node : it->second) {
        CandidateView view;
        view.node_id = node;
        if (auto rtt = rtt_by_node.find(node); rtt != rtt_by_node.end()) view.rtt_us = rtt->second;
        if (auto prof = profile_by_node.find(node); prof != profile_by_node.end()) {
          view.load = prof->second.load;
          view.heat = prof->second.heat;
          view.priority = prof->second.priority;
          view.same_zone = !request.zone.empty() && prof->second.zone == request.zone;
        }
        views.push_back(std::move(view));
      }
      RankCandidates(&views, deps_.options.weights);
      if (views.size() > request.need) views.resize(request.need);
      for (const auto& view : views) block.nodes.push_back(view.node_id);
      block.schedulable = !block.nodes.empty();
    }
    out.push_back(std::move(block));
  }
  co_return Result<std::vector<LookupBlock>>(std::move(out));
}

Task<Result<std::size_t>> IndexServiceImpl::Reproject(const Digest& file,
                                                      std::span<const ReplicaRecord> replicas,
                                                      std::uint64_t now_unix_ms) {
  if (!deps_.cache) co_return Result<std::size_t>(0);
  // node -> (items, max lease)
  struct Pending {
    std::vector<ProjectItem> items;
    std::uint64_t lease_expire = 0;
  };
  std::map<std::string, Pending> by_node;
  for (const auto& replica : replicas) {
    if (replica.lease_expire_unix_ms <= now_unix_ms) continue;
    auto& pending = by_node[replica.node_id];
    pending.items.push_back(
        ProjectItem{replica.block_id, BlockGroupHex(file, replica.block_id)});
    pending.lease_expire = std::max(pending.lease_expire, replica.lease_expire_unix_ms);
  }
  std::size_t written = 0;
  for (auto& kv : by_node) {
    const std::uint64_t remaining =
        kv.second.lease_expire > now_unix_ms ? kv.second.lease_expire - now_unix_ms : 0;
    std::uint32_t ttl = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(remaining, deps_.options.file_index_ttl_max_ms));
    if (ttl == 0) ttl = 1;
    auto projected = co_await deps_.cache->Project(kv.first, file, kv.second.items,
                                                   kv.second.lease_expire, ttl, now_unix_ms);
    if (!projected) {
      AddStats([](IndexStats& s) { ++s.cache_failures; });
      continue;
    }
    ++written;
  }
  co_return Result<std::size_t>(written);
}

Task<Result<LookupResult>> IndexServiceImpl::Lookup(const LookupRequest& request) {
  const std::uint64_t now = request.now_unix_ms != 0 ? request.now_unix_ms : NowUnixMs();
  if (IsZeroDigest(request.file_id_sha256)) co_return Error(UV_EINVAL);
  if (request.need == 0) co_return Error(UV_EINVAL);
  if (request.block_ids.size() > deps_.options.max_lookup_blocks) co_return Error(UV_EMSGSIZE);

  LookupResult out;
  out.file_id_sha256 = request.file_id_sha256;

  // 1) 负缓存。
  if (deps_.cache) {
    auto miss = co_await deps_.cache->IsMiss(request.file_id_sha256, now);
    if (miss) {
      if (*miss) {
        out.negative_hit = true;
        AddStats([](IndexStats& s) {
          ++s.lookups;
          ++s.negative_hits;
        });
        co_return Result<LookupResult>(std::move(out));
      }
    } else {
      AddStats([](IndexStats& s) { ++s.cache_failures; });
    }
  }

  // 2) 投影路径：候选全从投影来；只要有一块拿不到在租候选就整单回源（不做半信半疑）。
  std::vector<std::uint32_t> wanted = request.block_ids;
  std::map<std::uint32_t, std::vector<std::string>> candidates;
  bool cache_hit = false;
  if (deps_.cache && wanted.size() <= deps_.options.max_lookup_blocks) {
    auto groups = co_await deps_.cache->BlockGroups(request.file_id_sha256, now);
    if (!groups) {
      AddStats([](IndexStats& s) { ++s.cache_failures; });
    } else if (!groups->empty()) {
      std::map<std::uint32_t, std::string> group_of;
      for (const auto& kv : *groups) group_of.emplace(kv.first, kv.second);
      if (wanted.empty()) {
        for (const auto& kv : group_of) wanted.push_back(kv.first);
      }
      bool complete = !wanted.empty();
      const std::size_t cap = static_cast<std::size_t>(request.need) * deps_.options.candidate_factor;
      for (const std::uint32_t block_id : wanted) {
        auto group = group_of.find(block_id);
        if (group == group_of.end()) {
          complete = false;
          break;
        }
        auto nodes = co_await deps_.cache->GroupNodes(group->second);
        if (!nodes) {
          AddStats([](IndexStats& s) { ++s.cache_failures; });
          complete = false;
          break;
        }
        auto& bucket = candidates[block_id];
        for (const auto& node : *nodes) {
          if (bucket.size() >= cap) break;
          auto expire = co_await deps_.cache->LeaseExpire(node, request.file_id_sha256, block_id);
          if (!expire) {
            AddStats([](IndexStats& s) { ++s.cache_failures; });
            complete = false;
            break;
          }
          if (expire->has_value() && **expire > now) bucket.push_back(node);
        }
        if (!complete) break;
        if (bucket.empty()) {
          complete = false;
          break;
        }
      }
      cache_hit = complete;
    }
  }

  if (cache_hit) {
    auto blocks = co_await BuildBlocks(request.file_id_sha256, wanted, candidates, request, false);
    if (!blocks) co_return Error(blocks.error());
    out.blocks = std::move(*blocks);
    out.cache_hit = true;
  } else {
    // 3) 回源权威。
    auto stat = co_await deps_.store->FileStat(request.file_id_sha256);
    if (!stat) co_return Error(stat.error());
    if (!stat->has_value()) co_return Error(UV_ENOENT);
    const std::uint32_t block_count = (**stat).block_count;
    std::vector<std::uint32_t> blocks = request.block_ids;
    if (blocks.empty()) {
      if (block_count > deps_.options.max_lookup_blocks) co_return Error(UV_EMSGSIZE);
      blocks.reserve(block_count);
      for (std::uint32_t i = 0; i < block_count; ++i) blocks.push_back(i);
    }
    auto replicas = co_await deps_.store->Replicas(request.file_id_sha256, blocks);
    if (!replicas) co_return Error(replicas.error());

    for (const auto& replica : *replicas) {
      if (replica.lease_expire_unix_ms > now) {
        candidates[replica.block_id].push_back(replica.node_id);
      }
    }
    // 候选截断：每块最多 need*factor（先到先得；真正的排序在打分阶段）。
    const std::size_t cap = static_cast<std::size_t>(request.need) * deps_.options.candidate_factor;
    for (auto& kv : candidates) {
      if (kv.second.size() > cap) kv.second.resize(cap);
    }

    if (deps_.cache) {
      bool any = false;
      for (const auto& kv : candidates) any = any || !kv.second.empty();
      if (any) {
        auto written = co_await Reproject(request.file_id_sha256, *replicas, now);
        if (written && *written > 0) AddStats([](IndexStats& s) { ++s.backfills; });
      } else {
        auto marked = co_await deps_.cache->MarkMiss(request.file_id_sha256,
                                                    deps_.options.miss_ttl_ms, now);
        if (!marked) AddStats([](IndexStats& s) { ++s.cache_failures; });
      }
    }

    auto built = co_await BuildBlocks(request.file_id_sha256, blocks, candidates, request, true);
    if (!built) co_return Error(built.error());
    out.blocks = std::move(*built);
    out.cache_hit = false;
  }

  // 4) 票据：有可调度块且有签名器才签。
  bool any_schedulable = false;
  for (const auto& block : out.blocks) any_schedulable = any_schedulable || block.schedulable;
  if (any_schedulable && deps_.signer) {
    const std::int64_t now_sec = static_cast<std::int64_t>(now / 1000);
    TicketGrant grant;
    grant.file_id_sha256 = request.file_id_sha256;
    for (const auto& block : out.blocks) {
      if (block.schedulable) grant.block_ids.push_back(block.block_id);
    }
    std::sort(grant.block_ids.begin(), grant.block_ids.end());
    grant.client_id = request.client_id;
    grant.issued_at = now_sec;
    grant.expires_at = now_sec + deps_.options.ticket_ttl_sec;
    grant.issuer = "pcdn-index";
    auto issued = IssueTicket(grant, *deps_.signer, now_sec);
    if (issued) {
      out.ticket = issued->ticket;
      out.ticket_expire_at = issued->expires_at;
    }
  }

  if (out.cache_hit) {
    AddStats([](IndexStats& s) {
      ++s.lookups;
      ++s.lookup_hits;
    });
  } else {
    AddStats([](IndexStats& s) {
      ++s.lookups;
      ++s.lookup_misses;
    });
  }
  co_return Result<LookupResult>(std::move(out));
}

Task<Result<std::size_t>> IndexServiceImpl::SweepExpiredLeases(std::string_view node_id,
                                                              std::uint64_t now_unix_ms,
                                                              std::size_t batch) {
  if (node_id.empty()) co_return Error(UV_EINVAL);
  AddStats([](IndexStats& s) { ++s.sweeps; });
  if (!deps_.cache) co_return Result<std::size_t>(0);
  auto swept = co_await deps_.cache->SweepExpired(node_id, now_unix_ms, batch);
  if (!swept) {
    AddStats([](IndexStats& s) { ++s.cache_failures; });
    co_return Error(swept.error());
  }
  co_return swept;
}

Task<Result<RepairReport>> IndexServiceImpl::Repair(std::size_t sample_size,
                                                    std::uint64_t now_unix_ms) {
  AddStats([](IndexStats& s) { ++s.repairs; });
  if (!deps_.cache) co_return Error(UV_EINVAL);
  const std::uint64_t now = now_unix_ms != 0 ? now_unix_ms : NowUnixMs();
  auto files = co_await deps_.store->SampleFiles(sample_size);
  if (!files) co_return Error(files.error());

  RepairReport report;
  for (const auto& file : *files) {
    ++report.sampled;
    auto replicas = co_await deps_.store->Replicas(file, {});
    if (!replicas) co_return Error(replicas.error());
    std::map<std::uint32_t, std::vector<std::string>> authority;
    for (const auto& replica : *replicas) {
      if (replica.lease_expire_unix_ms > now) authority[replica.block_id].push_back(replica.node_id);
    }
    for (auto& kv : authority) std::sort(kv.second.begin(), kv.second.end());
    for (auto it = authority.begin(); it != authority.end();) {
      if (it->second.empty()) {
        it = authority.erase(it);
      } else {
        ++it;
      }
    }

    // 投影侧读回（与 lookup 同规则：租约 > now 才算）。
    std::map<std::uint32_t, std::vector<std::string>> projected;
    auto groups = co_await deps_.cache->BlockGroups(file, now);
    if (!groups) co_return Error(groups.error());
    for (const auto& kv : *groups) {
      auto nodes = co_await deps_.cache->GroupNodes(kv.second);
      if (!nodes) co_return Error(nodes.error());
      auto& bucket = projected[kv.first];
      for (const auto& node : *nodes) {
        auto expire = co_await deps_.cache->LeaseExpire(node, file, kv.first);
        if (!expire) co_return Error(expire.error());
        if (expire->has_value() && **expire > now) bucket.push_back(node);
      }
      std::sort(bucket.begin(), bucket.end());
      if (bucket.empty()) projected.erase(kv.first);
    }

    if (projected != authority) {
      ++report.divergent;
      auto written = co_await Reproject(file, *replicas, now);
      if (!written) co_return Error(written.error());
      ++report.repaired;
    }
  }
  if (report.sampled > 0) {
    report.threshold_exceeded =
        report.divergent * 1000u > report.sampled * deps_.options.repair_threshold_permille;
  }
  co_return Result<RepairReport>(report);
}

// ---------------------------------------------------------------------------
// MemoryIndexStore
// ---------------------------------------------------------------------------

}  // namespace

Task<Result<void>> MemoryIndexStore::UpsertFile(const FileStatRecord& file,
                                                std::span<const ReplicaRecord> replicas) {
  FileState* state = nullptr;
  for (auto& candidate : files_) {
    if (candidate.stat.file_id_sha256 == file.file_id_sha256) {
      state = &candidate;
      break;
    }
  }
  if (state == nullptr) {
    files_.push_back(FileState{file, {}});
    state = &files_.back();
  } else {
    state->stat = file;
  }
  for (const auto& replica : replicas) {
    bool replaced = false;
    for (auto& existing : state->replicas) {
      if (existing.node_id == replica.node_id && existing.block_id == replica.block_id) {
        existing = replica;
        replaced = true;
        break;
      }
    }
    if (!replaced) state->replicas.push_back(replica);
  }
  co_return Result<void>{};
}

Task<Result<std::size_t>> MemoryIndexStore::DeleteReplicas(
    const Digest& file_id_sha256, std::string_view node_id,
    std::span<const std::uint32_t> block_ids) {
  std::size_t removed = 0;
  for (auto& state : files_) {
    if (state.stat.file_id_sha256 != file_id_sha256) continue;
    auto& rows = state.replicas;
    for (auto it = rows.begin(); it != rows.end();) {
      const bool node_match = it->node_id == node_id;
      bool block_match = block_ids.empty();
      for (const std::uint32_t block_id : block_ids) {
        if (it->block_id == block_id) {
          block_match = true;
          break;
        }
      }
      if (node_match && block_match) {
        it = rows.erase(it);
        ++removed;
      } else {
        ++it;
      }
    }
  }
  co_return Result<std::size_t>(removed);
}

Task<Result<std::vector<ReplicaRecord>>> MemoryIndexStore::Replicas(
    const Digest& file_id_sha256, std::span<const std::uint32_t> block_ids) {
  std::vector<ReplicaRecord> out;
  for (const auto& state : files_) {
    if (state.stat.file_id_sha256 != file_id_sha256) continue;
    for (const auto& replica : state.replicas) {
      if (!block_ids.empty()) {
        bool wanted = false;
        for (const std::uint32_t block_id : block_ids) {
          if (block_id == replica.block_id) {
            wanted = true;
            break;
          }
        }
        if (!wanted) continue;
      }
      out.push_back(replica);
    }
  }
  std::sort(out.begin(), out.end(), [](const ReplicaRecord& a, const ReplicaRecord& b) {
    if (a.block_id != b.block_id) return a.block_id < b.block_id;
    return a.node_id < b.node_id;
  });
  co_return Result<std::vector<ReplicaRecord>>(std::move(out));
}

Task<Result<std::optional<FileStatRecord>>> MemoryIndexStore::FileStat(
    const Digest& file_id_sha256) {
  for (const auto& state : files_) {
    if (state.stat.file_id_sha256 == file_id_sha256) {
      co_return Result<std::optional<FileStatRecord>>(state.stat);
    }
  }
  co_return Result<std::optional<FileStatRecord>>(std::nullopt);
}

Task<Result<std::size_t>> MemoryIndexStore::DeleteExpired(std::uint64_t now_unix_ms,
                                                          std::size_t limit) {
  std::size_t removed = 0;
  for (auto& state : files_) {
    auto& rows = state.replicas;
    for (auto it = rows.begin(); it != rows.end() && removed < limit;) {
      if (it->lease_expire_unix_ms <= now_unix_ms) {
        it = rows.erase(it);
        ++removed;
      } else {
        ++it;
      }
    }
  }
  co_return Result<std::size_t>(removed);
}

Task<Result<std::vector<Digest>>> MemoryIndexStore::SampleFiles(std::size_t limit) {
  std::vector<Digest> out;
  for (const auto& state : files_) {
    if (out.size() >= limit) break;
    out.push_back(state.stat.file_id_sha256);
  }
  co_return Result<std::vector<Digest>>(std::move(out));
}

Task<Result<std::vector<NodeProfile>>> MemoryIndexStore::LoadProfiles(
    std::span<const std::string> node_ids) {
  std::vector<NodeProfile> out;
  out.reserve(node_ids.size());
  for (const auto& node : node_ids) {
    NodeProfile profile;
    for (const auto& entry : profiles_) {
      if (entry.first == node) {
        profile = entry.second;
        break;
      }
    }
    out.push_back(std::move(profile));
  }
  co_return Result<std::vector<NodeProfile>>(std::move(out));
}

void MemoryIndexStore::SetProfile(std::string node_id, NodeProfile profile) {
  for (auto& entry : profiles_) {
    if (entry.first == node_id) {
      entry.second = std::move(profile);
      return;
    }
  }
  profiles_.emplace_back(std::move(node_id), std::move(profile));
}

// ---------------------------------------------------------------------------
// MemoryIndexCache
// ---------------------------------------------------------------------------

namespace {

std::vector<std::string>* FindStringSet(
    std::vector<std::pair<std::string, std::vector<std::string>>>* sets, const std::string& key) {
  for (auto& entry : *sets) {
    if (entry.first == key) return &entry.second;
  }
  return nullptr;
}

void EraseFromVector(std::vector<std::string>* values, const std::string& value) {
  values->erase(std::remove(values->begin(), values->end(), value), values->end());
}

}  // namespace

Task<Result<void>> MemoryIndexCache::Project(std::string_view node_id, const Digest& file,
                                             std::span<const ProjectItem> items,
                                             std::uint64_t lease_expire_unix_ms,
                                             std::uint32_t file_index_ttl_ms,
                                             std::uint64_t now_unix_ms) {
  (void)lease_expire_unix_ms;
  for (const auto& item : items) {
    auto* set = FindStringSet(&block_sets_, item.group_hex);
    if (set == nullptr) {
      block_sets_.emplace_back(item.group_hex, std::vector<std::string>{});
      set = &block_sets_.back().second;
    }
    if (std::find(set->begin(), set->end(), node_id) == set->end()) {
      set->emplace_back(node_id);
    }
  }
  // bf:{file}
  FileIndex* index = nullptr;
  for (auto& entry : file_index_) {
    if (entry.first == file) {
      index = &entry.second;
      break;
    }
  }
  if (index == nullptr) {
    file_index_.emplace_back(file, FileIndex{});
    index = &file_index_.back().second;
  }
  for (const auto& item : items) {
    bool replaced = false;
    for (auto& kv : index->blocks) {
      if (kv.first == item.block_id) {
        kv.second = item.group_hex;
        replaced = true;
        break;
      }
    }
    if (!replaced) index->blocks.emplace_back(item.block_id, item.group_hex);
  }
  index->expire_at = now_unix_ms + file_index_ttl_ms;

  // lease:{node}
  std::vector<std::pair<std::string, std::uint64_t>>* lease = nullptr;
  for (auto& entry : leases_) {
    if (entry.first == node_id) {
      lease = &entry.second;
      break;
    }
  }
  if (lease == nullptr) {
    leases_.emplace_back(std::string(node_id),
                         std::vector<std::pair<std::string, std::uint64_t>>{});
    lease = &leases_.back().second;
  }
  for (const auto& item : items) {
    const std::string member = LeaseMember(file, item.block_id);
    bool replaced = false;
    for (auto& kv : *lease) {
      if (kv.first == member) {
        kv.second = lease_expire_unix_ms;
        replaced = true;
        break;
      }
    }
    if (!replaced) lease->emplace_back(member, lease_expire_unix_ms);
  }
  co_return Result<void>{};
}

Task<Result<void>> MemoryIndexCache::Remove(std::string_view node_id, const Digest& file,
                                            std::span<const std::uint32_t> block_ids) {
  for (const std::uint32_t block_id : block_ids) {
    const std::string group = BlockGroupHex(file, block_id);
    if (auto* set = FindStringSet(&block_sets_, group); set != nullptr) {
      EraseFromVector(set, std::string(node_id));
    }
    const std::string member = LeaseMember(file, block_id);
    for (auto& entry : leases_) {
      if (entry.first != node_id) continue;
      entry.second.erase(std::remove_if(entry.second.begin(), entry.second.end(),
                                        [&](const auto& kv) { return kv.first == member; }),
                         entry.second.end());
    }
  }
  co_return Result<void>{};
}

Task<Result<std::vector<std::pair<std::uint32_t, std::string>>>> MemoryIndexCache::BlockGroups(
    const Digest& file, std::uint64_t now_unix_ms) {
  std::vector<std::pair<std::uint32_t, std::string>> out;
  for (const auto& entry : file_index_) {
    if (entry.first != file) continue;
    if (entry.second.expire_at != 0 && entry.second.expire_at <= now_unix_ms) break;
    out = entry.second.blocks;
    break;
  }
  std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  co_return Result<std::vector<std::pair<std::uint32_t, std::string>>>(std::move(out));
}

Task<Result<std::vector<std::string>>> MemoryIndexCache::GroupNodes(std::string_view group_hex) {
  if (const auto* set = FindStringSet(&block_sets_, std::string(group_hex)); set != nullptr) {
    co_return Result<std::vector<std::string>>(*set);
  }
  co_return Result<std::vector<std::string>>(std::vector<std::string>{});
}

Task<Result<std::optional<std::uint64_t>>> MemoryIndexCache::LeaseExpire(
    std::string_view node_id, const Digest& file, std::uint32_t block_id) {
  const std::string member = LeaseMember(file, block_id);
  for (const auto& entry : leases_) {
    if (entry.first != node_id) continue;
    for (const auto& kv : entry.second) {
      if (kv.first == member) {
        co_return Result<std::optional<std::uint64_t>>(kv.second);
      }
    }
    break;
  }
  co_return Result<std::optional<std::uint64_t>>(std::nullopt);
}

Task<Result<void>> MemoryIndexCache::MarkMiss(const Digest& file, std::uint32_t ttl_ms,
                                              std::uint64_t now_unix_ms) {
  const std::uint64_t expire_at = now_unix_ms + ttl_ms;
  for (auto& entry : miss_) {
    if (entry.first == file) {
      entry.second = expire_at;
      co_return Result<void>{};
    }
  }
  miss_.emplace_back(file, expire_at);
  co_return Result<void>{};
}

Task<Result<bool>> MemoryIndexCache::IsMiss(const Digest& file, std::uint64_t now_unix_ms) {
  for (const auto& entry : miss_) {
    if (entry.first == file) {
      co_return Result<bool>(entry.second > now_unix_ms);
    }
  }
  co_return Result<bool>(false);
}

Task<Result<std::size_t>> MemoryIndexCache::SweepExpired(std::string_view node_id,
                                                         std::uint64_t now_unix_ms,
                                                         std::size_t batch) {
  std::size_t removed = 0;
  for (auto& entry : leases_) {
    if (entry.first != node_id) continue;
    auto& lease = entry.second;
    for (auto it = lease.begin(); it != lease.end() && removed < batch;) {
      if (it->second > now_unix_ms) {
        ++it;
        continue;
      }
      auto parsed = ParseLeaseMember(it->first);
      if (parsed) {
        const std::string group = BlockGroupHex(parsed->first, parsed->second);
        if (auto* set = FindStringSet(&block_sets_, group); set != nullptr) {
          EraseFromVector(set, std::string(node_id));
        }
      }
      it = lease.erase(it);
      ++removed;
    }
    break;
  }
  co_return Result<std::size_t>(removed);
}

void MemoryIndexCache::Clear() {
  block_sets_.clear();
  file_index_.clear();
  leases_.clear();
  miss_.clear();
}

// ---------------------------------------------------------------------------
// 工厂
// ---------------------------------------------------------------------------

Result<std::shared_ptr<IndexService>> CreateIndexService(IndexServiceDeps deps) {
  if (!deps.store) return Error(UV_EINVAL);
  if (auto rc = deps.options.Validate(); !rc) return Error(rc.error());
  return Result<std::shared_ptr<IndexService>>(
      std::shared_ptr<IndexService>(new IndexServiceImpl(std::move(deps))));
}

Result<std::shared_ptr<IndexService>> CreateInMemoryIndex(IndexOptions options) {
  IndexServiceDeps deps;
  deps.store = std::make_shared<MemoryIndexStore>();
  deps.cache = std::make_shared<MemoryIndexCache>();
  deps.options = std::move(options);
  return CreateIndexService(std::move(deps));
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp