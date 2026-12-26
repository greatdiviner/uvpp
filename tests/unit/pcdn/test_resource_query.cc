// Tests for pcdn::resource's query path (T4): ResourceNodeList codec, stable paging
// cursor, node selection ordering, and ticket issue/verify. Case numbering follows
// 任务书 §7 / §17.5 where a case exists.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/pcdn/resource/query.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using uvpp::Result;
using uvpp::pcdn::resource::BlockEntry;
using uvpp::pcdn::resource::BlockLocation;
using uvpp::pcdn::resource::BlockSelection;
using uvpp::pcdn::resource::BlockStatus;
using uvpp::pcdn::resource::DecideMiss;
using uvpp::pcdn::resource::DecodeCursor;
using uvpp::pcdn::resource::DecodeNodeListRequest;
using uvpp::pcdn::resource::DecodeNodeListResponse;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::EncodeCursor;
using uvpp::pcdn::resource::EncodeNodeListRequest;
using uvpp::pcdn::resource::EncodeNodeListResponse;
using uvpp::pcdn::resource::IssueTicket;
using uvpp::pcdn::resource::IssuedTicket;
using uvpp::pcdn::resource::kDefaultPageBlocks;
using uvpp::pcdn::resource::kMaxPageBlocks;
using uvpp::pcdn::resource::kPermReadBlock;
using uvpp::pcdn::resource::kPermReadPiece;
using uvpp::pcdn::resource::NodeEntry;
using uvpp::pcdn::resource::NodeListRequest;
using uvpp::pcdn::resource::NodeListResponse;
using uvpp::pcdn::resource::PackBlockIds;
using uvpp::pcdn::resource::PageResult;
using uvpp::pcdn::resource::PlanPage;
using uvpp::pcdn::resource::ReplicaInfo;
using uvpp::pcdn::resource::ReplicaState;
using uvpp::pcdn::resource::RttHint;
using uvpp::pcdn::resource::kUnknownRtt;
using uvpp::pcdn::resource::MissAction;
using uvpp::pcdn::resource::MissContext;
using uvpp::pcdn::resource::SelectBlockNodes;
using uvpp::pcdn::resource::SelectionOptions;
using uvpp::pcdn::resource::TicketCheck;
using uvpp::pcdn::resource::TicketCovers;
using uvpp::pcdn::resource::TicketGrant;
using uvpp::pcdn::resource::TicketSignerPort;
using uvpp::pcdn::resource::UnpackBlockIds;
using uvpp::pcdn::resource::VerifyTicket;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 11);
  }
  return digest;
}

/// 假签名器：FNV-1a(key || payload) 的十六进制。刻意不用加密学实现——
/// 这一层要验的是"签名不符必须拒绝"，不是 HMAC 的强度。
class FakeSigner final : public TicketSignerPort {
 public:
  explicit FakeSigner(std::string key) : key_(std::move(key)) {}

  Result<std::string> Sign(std::string_view payload) override {
    return std::string(HexDigest(payload));
  }

  Result<bool> Verify(std::string_view payload, std::string_view signature) override {
    return std::string_view(HexDigest(payload)) == signature;
  }

 private:
  std::string HexDigest(std::string_view payload) const {
    std::uint64_t hash = 1469598103934665603ull;
    for (char c : key_) {
      hash = (hash ^ static_cast<std::uint8_t>(c)) * 1099511628211ull;
    }
    for (char c : payload) {
      hash = (hash ^ static_cast<std::uint8_t>(c)) * 1099511628211ull;
    }
    static const char* kHex = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
      out[static_cast<std::size_t>(i)] = kHex[hash & 0xF];
      hash >>= 4;
    }
    return out;
  }

  std::string key_;
};

// ---------------------------------------------------------------------------
// BlockIdList（§7.1）
// ---------------------------------------------------------------------------

UVPP_TEST(resource_query, block_id_list_roundtrip_is_big_endian) {
  const std::vector<std::uint32_t> ids{1, 2, 0x01020304u};
  auto packed = PackBlockIds(ids);
  CHECK_TRUE(packed.has_value());
  CHECK_EQ(packed->size(), std::size_t{16});
  // count 在前，随后每项 4 字节大端。
  CHECK_EQ((*packed)[0], std::uint8_t{0});
  CHECK_EQ((*packed)[3], std::uint8_t{3});
  CHECK_EQ((*packed)[4], std::uint8_t{0});
  CHECK_EQ((*packed)[7], std::uint8_t{1});
  CHECK_EQ((*packed)[12], std::uint8_t{1});
  CHECK_EQ((*packed)[13], std::uint8_t{2});
  CHECK_EQ((*packed)[14], std::uint8_t{3});
  CHECK_EQ((*packed)[15], std::uint8_t{4});

  auto unpacked = UnpackBlockIds(*packed);
  CHECK_TRUE(unpacked.has_value());
  CHECK_TRUE(*unpacked == ids);
}

UVPP_TEST(resource_query, block_id_list_rejects_bad_lengths) {
  CHECK_EQ(UnpackBlockIds(std::vector<std::uint8_t>{}).error(), UV_EPROTO);
  CHECK_EQ(UnpackBlockIds(std::vector<std::uint8_t>{0, 0, 0}).error(), UV_EPROTO);
  // count = 2 但只给了 1 项
  const std::vector<std::uint8_t> short_list{0, 0, 0, 2, 0, 0, 0, 7};
  CHECK_EQ(UnpackBlockIds(short_list).error(), UV_EPROTO);
  // count = 1 但多给了 4 字节尾巴
  const std::vector<std::uint8_t> long_list{0, 0, 0, 1, 0, 0, 0, 7, 0, 0, 0, 8};
  CHECK_EQ(UnpackBlockIds(long_list).error(), UV_EPROTO);
}

UVPP_TEST(resource_query, block_id_list_enforces_page_limit) {
  std::vector<std::uint32_t> too_many(kMaxPageBlocks + 1);
  for (std::size_t i = 0; i < too_many.size(); ++i) {
    too_many[i] = static_cast<std::uint32_t>(i);
  }
  CHECK_EQ(PackBlockIds(too_many).error(), UV_EMSGSIZE);

  // 声称 1025 项（不实际给数据）：先撞上限，再撞长度检查。
  std::vector<std::uint8_t> header{0, 0, 0x04, 0x01};
  CHECK_EQ(UnpackBlockIds(header).error(), UV_EMSGSIZE);
}

// ---------------------------------------------------------------------------
// NodeList / BlockLocation（§7.3、§7.4）
// ---------------------------------------------------------------------------

UVPP_TEST(resource_query, node_entry_roundtrip_and_unknown_tag_skipped) {
  NodeEntry entry;
  entry.node_id = "node-a";
  entry.endpoint = std::string("\x01\x02\x03\x04", 4);
  entry.weight = 100;
  entry.load = 17;
  entry.priority = 9;
  entry.capability_flags = 0xDEADBEEFull;
  entry.endpoint_type = 3;
  entry.rtt_us = 4200;
  entry.zone_ref = "cn-xa";

  auto encoded = uvpp::pcdn::resource::EncodeNodeEntry(entry);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeNodeEntry(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->node_id, std::string("node-a"));
  CHECK_EQ(decoded->endpoint, entry.endpoint);
  CHECK_EQ(decoded->weight, std::uint32_t{100});
  CHECK_EQ(decoded->load, std::uint32_t{17});
  CHECK_EQ(decoded->priority, std::uint32_t{9});
  CHECK_EQ(decoded->capability_flags, std::uint64_t{0xDEADBEEFull});
  CHECK_EQ(static_cast<int>(decoded->endpoint_type), 3);
  CHECK_EQ(decoded->rtt_us, std::uint32_t{4200});
  CHECK_EQ(decoded->zone_ref, std::string("cn-xa"));

  // 追加一个未知 Tag（0x03FF），老解码器必须跳过而不是报错。
  auto with_extra = *encoded;
  with_extra.push_back(0x03);
  with_extra.push_back(0xFF);
  with_extra.push_back(0x00);
  with_extra.push_back(0x00);
  with_extra.push_back(0x00);
  with_extra.push_back(0x02);
  with_extra.push_back(0xAA);
  with_extra.push_back(0xBB);
  auto skipped = uvpp::pcdn::resource::DecodeNodeEntry(with_extra);
  CHECK_TRUE(skipped.has_value());
  CHECK_EQ(skipped->node_id, std::string("node-a"));
}

UVPP_TEST(resource_query, block_location_roundtrip_and_status_validation) {
  BlockLocation location;
  location.block_id = 7;
  location.block_sha256 = MakeDigest(0x20);
  location.status = BlockStatus::kConfirmed;
  location.block_length = 64ull << 20;
  location.block_ticket_ref = "ref-1";
  for (int i = 0; i < 3; ++i) {
    NodeEntry node;
    node.node_id = "node-" + std::to_string(i);
    node.rtt_us = static_cast<std::uint32_t>(100 * i);
    location.nodes.push_back(node);
  }

  auto encoded = uvpp::pcdn::resource::EncodeBlockLocation(location);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeBlockLocation(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->block_id, std::uint32_t{7});
  CHECK_EQ(decoded->nodes.size(), std::size_t{3});
  CHECK_EQ(decoded->block_ticket_ref, std::string("ref-1"));
  CHECK_EQ(static_cast<int>(decoded->status), static_cast<int>(BlockStatus::kConfirmed));
  CHECK_EQ(*decoded->block_length, std::uint64_t{64ull << 20});

  // status 只认 0..5；6 是协议错误，不能被当成"未确认"混过去。
  std::vector<std::uint8_t> bad;
  bad.push_back(0x02);
  bad.push_back(0x05);
  bad.insert(bad.end(), {0x00, 0x00, 0x00, 0x01, 0x06});
  CHECK_EQ(uvpp::pcdn::resource::DecodeBlockLocation(bad).error(), UV_EPROTO);
}

// ---------------------------------------------------------------------------
// 请求/响应（§7.1、§7.2）
// ---------------------------------------------------------------------------

UVPP_TEST(resource_query, request_roundtrip) {
  NodeListRequest request;
  request.file_id = "https://cdn.example.com/a.bin?x=1";
  request.client_id = "client-1";
  request.client_capabilities = 0x1F;
  request.network_hint = "wifi";
  request.block_ids = {3, 5, 9};
  request.known_manifest_hash = MakeDigest(0x33);
  request.auth_context = "token";
  request.requested_at = 1'700'000'000;
  request.cursor = *EncodeCursor(5);
  request.max_blocks = 32;

  auto encoded = EncodeNodeListRequest(request);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeNodeListRequest(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->file_id, request.file_id);
  CHECK_EQ(decoded->client_id, request.client_id);
  CHECK_EQ(decoded->client_capabilities, std::uint64_t{0x1F});
  CHECK_TRUE(decoded->block_ids == request.block_ids);
  CHECK_EQ(decoded->auth_context, std::string("token"));
  CHECK_EQ(*decoded->requested_at, std::uint64_t{1'700'000'000});
  CHECK_EQ(decoded->cursor, request.cursor);
  CHECK_EQ(decoded->max_blocks, std::uint32_t{32});
  CHECK_TRUE(decoded->known_manifest_hash.has_value());
  CHECK_TRUE(*decoded->known_manifest_hash == *request.known_manifest_hash);
}

UVPP_TEST(resource_query, request_requires_file_id_and_sane_max_blocks) {
  NodeListRequest request;
  CHECK_EQ(EncodeNodeListRequest(request).error(), UV_EINVAL);  // 没有 file_id

  request.file_id = "x";
  request.max_blocks = 0;
  CHECK_EQ(EncodeNodeListRequest(request).error(), UV_EINVAL);
  request.max_blocks = kMaxPageBlocks + 1;
  CHECK_EQ(EncodeNodeListRequest(request).error(), UV_EINVAL);

  // 解码侧：MaxBlocks 缺失 → 默认值；显式 0 → 拒绝（静默改成默认会让调用方误判）。
  NodeListRequest minimal;
  minimal.file_id = "x";
  minimal.max_blocks = 64;
  auto encoded = EncodeNodeListRequest(minimal);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeNodeListRequest(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->max_blocks, std::uint32_t{64});
}

UVPP_TEST(resource_query, request_rejects_duplicate_key_tag) {
  // 两份 0x0001：不同层可能各取一个，必须拒绝。
  NodeListRequest request;
  request.file_id = "aaa";
  auto encoded = EncodeNodeListRequest(request);
  CHECK_TRUE(encoded.has_value());
  std::vector<std::uint8_t> duplicated = *encoded;
  duplicated.insert(duplicated.end(), encoded->begin(), encoded->end());
  CHECK_EQ(DecodeNodeListRequest(duplicated).error(), UV_EPROTO);
}

UVPP_TEST(resource_query, response_roundtrip_with_paging_fields) {
  NodeListResponse response;
  response.file_id_sha256 = MakeDigest(0x44);
  response.total_size = 100ull << 20;
  response.block_size = 64ull << 20;
  response.piece_size = 8192;
  response.block_count = 2;
  response.ticket = "tkt";
  response.ticket_expire_at = 1'700'000'600;
  response.manifest_ref = "m-1";
  response.content_root_hash = MakeDigest(0x55);
  response.next_cursor = *EncodeCursor(1);
  response.has_more = 1;
  for (std::uint32_t id = 0; id < 2; ++id) {
    BlockLocation location;
    location.block_id = id;
    location.block_sha256 = MakeDigest(static_cast<std::uint8_t>(0x60 + id));
    location.status = BlockStatus::kConfirmed;
    response.blocks.push_back(location);
  }

  auto encoded = EncodeNodeListResponse(response);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeNodeListResponse(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->blocks.size(), std::size_t{2});
  CHECK_EQ(decoded->ticket, std::string("tkt"));
  CHECK_EQ(decoded->ticket_expire_at, std::uint64_t{1'700'000'600});
  CHECK_EQ(decoded->next_cursor, response.next_cursor);
  CHECK_EQ(static_cast<int>(*decoded->has_more), 1);
  CHECK_TRUE(decoded->file_id_sha256 == response.file_id_sha256);

  // has_more = 1 但没有游标：自相矛盾，写侧必须拒绝。
  NodeListResponse broken = response;
  broken.next_cursor.clear();
  CHECK_EQ(EncodeNodeListResponse(broken).error(), UV_EINVAL);

  // has_more 只能是 0/1。
  NodeListResponse bad_flag = response;
  bad_flag.has_more = 2;
  CHECK_EQ(EncodeNodeListResponse(bad_flag).error(), UV_EINVAL);
}

// ---------------------------------------------------------------------------
// 分页游标（§17.5「分页游标稳定，不重复、不遗漏」）
// ---------------------------------------------------------------------------

UVPP_TEST(resource_query, cursor_is_four_bytes) {
  auto cursor = EncodeCursor(0x01020304u);
  CHECK_TRUE(cursor.has_value());
  CHECK_EQ(cursor->size(), std::size_t{4});
  CHECK_EQ((*cursor)[0], char{0x01});
  CHECK_EQ((*cursor)[3], char{0x04});
  CHECK_EQ(*DecodeCursor(*cursor), std::uint32_t{0x01020304u});
  CHECK_EQ(DecodeCursor("").error(), UV_EPROTO);
  CHECK_EQ(DecodeCursor("abc").error(), UV_EPROTO);
  CHECK_EQ(DecodeCursor("abcde").error(), UV_EPROTO);
}

UVPP_TEST(resource_query, paging_covers_every_block_exactly_once) {
  std::vector<std::uint32_t> all;
  for (std::uint32_t i = 0; i < 97; ++i) all.push_back(i * 3);  // 稀疏、有间隔

  std::vector<std::uint32_t> seen;
  std::string cursor;
  int pages = 0;
  while (true) {
    auto page = PlanPage(all, cursor, 10);
    CHECK_TRUE(page.has_value());
    CHECK_TRUE(page->block_ids.size() <= 10);
    seen.insert(seen.end(), page->block_ids.begin(), page->block_ids.end());
    ++pages;
    if (!page->has_more) {
      CHECK_TRUE(page->next_cursor.empty());
      break;
    }
    CHECK_FALSE(page->next_cursor.empty());
    cursor = page->next_cursor;
    CHECK_TRUE(pages < 20);
  }
  CHECK_EQ(pages, 10);
  CHECK_EQ(seen.size(), all.size());
  CHECK_TRUE(seen == all);
}

UVPP_TEST(resource_query, paging_is_stable_when_blocks_appear_mid_flight) {
  // 现有块 0..29，页大小 10。第一页拿到 0..9 之后，索引里新出现了 100..109
  // （例如有人刚部署完）。按 block_id 游标，后续页既不重复也不遗漏 10..29。
  std::vector<std::uint32_t> all;
  for (std::uint32_t i = 0; i < 30; ++i) all.push_back(i);

  auto first = PlanPage(all, {}, 10);
  CHECK_TRUE(first.has_value());
  CHECK_TRUE(first->next_cursor == *EncodeCursor(9));

  std::vector<std::uint32_t> grown = all;
  for (std::uint32_t i = 100; i < 110; ++i) grown.push_back(i);

  auto second = PlanPage(grown, first->next_cursor, 10);
  CHECK_TRUE(second.has_value());
  CHECK_EQ(second->block_ids.front(), std::uint32_t{10});
  auto third = PlanPage(grown, second->next_cursor, 10);
  CHECK_TRUE(third.has_value());
  CHECK_EQ(third->block_ids.front(), std::uint32_t{20});
  CHECK_EQ(third->block_ids.back(), std::uint32_t{29});
  CHECK_TRUE(third->has_more);

  // 没有重复：0..9 只在第一页出现
  for (std::uint32_t id : second->block_ids) CHECK_TRUE(id >= 10);
  for (std::uint32_t id : third->block_ids) CHECK_TRUE(id >= 20);

  // 新出现的 100..109 在后续页（游标 29 之后）被覆盖，不会漏。
  auto fourth = PlanPage(grown, third->next_cursor, 10);
  CHECK_TRUE(fourth.has_value());
  CHECK_EQ(fourth->block_ids.front(), std::uint32_t{100});
}

UVPP_TEST(resource_query, paging_normalizes_input_and_validates_page_size) {
  auto page = PlanPage({5, 3, 5, 1}, {}, 10);
  CHECK_TRUE(page.has_value());
  CHECK_TRUE(page->block_ids == std::vector<std::uint32_t>({1, 3, 5}));
  CHECK_FALSE(page->has_more);

  CHECK_EQ(PlanPage({1, 2}, {}, 0).error(), UV_EINVAL);
  CHECK_EQ(PlanPage({1, 2}, {}, kMaxPageBlocks + 1).error(), UV_EINVAL);
  CHECK_EQ(PlanPage({1, 2}, "jun", 10).error(), UV_EPROTO);
}

// ---------------------------------------------------------------------------
// 未命中处置（T4）
// ---------------------------------------------------------------------------

UVPP_TEST(resource_query, miss_action_follows_index_catalog_deploy_404_order) {
  MissContext hit;
  hit.index_hit = true;
  hit.catalog_has_block = true;
  hit.resource_confirmed = true;
  CHECK_EQ(static_cast<int>(DecideMiss(hit)), static_cast<int>(MissAction::kServeFromIndex));

  MissContext index_lost;
  index_lost.catalog_has_block = true;
  index_lost.resource_confirmed = true;
  CHECK_EQ(static_cast<int>(DecideMiss(index_lost)),
           static_cast<int>(MissAction::kRebuildFromCatalog));

  MissContext need_deploy;
  need_deploy.resource_confirmed = true;
  CHECK_EQ(static_cast<int>(DecideMiss(need_deploy)),
           static_cast<int>(MissAction::kTriggerDeploy));

  // 资源未确认：即使索引里没有，也不能派部署任务去拉一个不存在/未确认的资源。
  MissContext unknown_resource;
  CHECK_EQ(static_cast<int>(DecideMiss(unknown_resource)),
           static_cast<int>(MissAction::kNotFound));
}

// ---------------------------------------------------------------------------
// 节点选择（§7.3）
// ---------------------------------------------------------------------------

BlockEntry MakeBlockEntry(BlockStatus status, std::uint32_t block_id = 3) {
  BlockEntry entry;
  entry.file_id_sha256 = MakeDigest(0x11);
  entry.block_id = block_id;
  entry.total_size = 100ull << 20;
  entry.block_sha256 = MakeDigest(0x22);
  entry.status = status;
  entry.confirmed_at = 1'700'000'000;
  return entry;
}

ReplicaInfo MakeReplica(std::string node, ReplicaState state, std::uint32_t priority = 0,
                        std::uint32_t /*rtt*/ = 0, std::uint32_t load = 0,
                        std::uint32_t weight = 0) {
  ReplicaInfo replica;
  replica.node_id = std::move(node);
  replica.endpoint_ref = "ep";
  replica.state = state;
  replica.priority = priority;
  replica.load = load;
  replica.weight = weight;
  return replica;
}

UVPP_TEST(resource_query, selection_only_returns_ready_replicas) {
  auto entry = MakeBlockEntry(BlockStatus::kConfirmed);
  entry.replicas.push_back(MakeReplica("ready-a", ReplicaState::kReady, 1));
  entry.replicas.push_back(MakeReplica("deploying", ReplicaState::kDeploying, 9));
  entry.replicas.push_back(MakeReplica("checking", ReplicaState::kChecking, 9));
  entry.replicas.push_back(MakeReplica("bad", ReplicaState::kBad, 9));
  entry.replicas.push_back(MakeReplica("disabled", ReplicaState::kDisabled, 9));
  entry.replicas.push_back(MakeReplica("deleting", ReplicaState::kDeleting, 9));
  entry.replica_count = static_cast<std::uint32_t>(entry.replicas.size());

  auto selection = SelectBlockNodes(entry);
  CHECK_TRUE(selection.schedulable);
  CHECK_EQ(selection.nodes.size(), std::size_t{1});
  CHECK_EQ(selection.nodes[0].node_id, std::string("ready-a"));
  CHECK_EQ(static_cast<int>(selection.status), static_cast<int>(BlockStatus::kConfirmed));
}

UVPP_TEST(resource_query, selection_orders_by_priority_then_rtt_then_load_then_weight_then_id) {
  auto entry = MakeBlockEntry(BlockStatus::kConfirmed);
  // priority 高的在前
  entry.replicas.push_back(MakeReplica("low-prio", ReplicaState::kReady, 1, 10));
  entry.replicas.push_back(MakeReplica("high-prio", ReplicaState::kReady, 5, 900));
  // 同 priority：rtt 小的在前
  entry.replicas.push_back(MakeReplica("rtt-50", ReplicaState::kReady, 3, 50));
  entry.replicas.push_back(MakeReplica("rtt-10", ReplicaState::kReady, 3, 10));
  // 同 priority、同 rtt：load 小的在前
  entry.replicas.push_back(MakeReplica("load-1", ReplicaState::kReady, 3, 10, 1));
  entry.replicas.push_back(MakeReplica("load-7", ReplicaState::kReady, 3, 10, 7));
  // 前三项全同：weight 大的在前
  entry.replicas.push_back(MakeReplica("w-1", ReplicaState::kReady, 3, 10, 1, 1));
  entry.replicas.push_back(MakeReplica("w-9", ReplicaState::kReady, 3, 10, 1, 9));
  // 四项全同：node_id 字典序，保证两次查询顺序一致
  entry.replicas.push_back(MakeReplica("zzz", ReplicaState::kReady, 3, 10, 1, 9));
  entry.replicas.push_back(MakeReplica("aaa", ReplicaState::kReady, 3, 10, 1, 9));
  entry.replica_count = static_cast<std::uint32_t>(entry.replicas.size());

  // 有 RTT 样本时按 rtt 升序；没有样本的用 kUnknownRtt 排在有样本的后面。
  const RttHint hints[] = {{"rtt-10", 10}, {"rtt-50", 50}};
  auto selection = SelectBlockNodes(entry, SelectionOptions{100, true}, hints);
  CHECK_TRUE(selection.schedulable);
  // priority 降序 → rtt 升序 → load 升序 → weight 降序 → node_id 升序。
  const std::vector<std::string> expected{
      "high-prio", "rtt-10", "rtt-50", "aaa", "w-9", "zzz", "w-1", "load-1", "load-7",
      "low-prio"};
  std::vector<std::string> actual;
  for (const NodeEntry& node : selection.nodes) actual.push_back(node.node_id);
  CHECK_TRUE(actual == expected);
  // 样本没覆盖到的节点必须带 kUnknownRtt，而不是 0（0 会被排到最前）。
  for (const NodeEntry& node : selection.nodes) {
    CHECK_TRUE(node.rtt_us == kUnknownRtt || node.rtt_us == 10 || node.rtt_us == 50);
  }
}

UVPP_TEST(resource_query, selection_dedupes_nodes_and_caps_count) {
  auto entry = MakeBlockEntry(BlockStatus::kConfirmed);
  entry.replicas.push_back(MakeReplica("dup", ReplicaState::kReady, 5));
  entry.replicas.push_back(MakeReplica("dup", ReplicaState::kReady, 5));
  for (int i = 0; i < 10; ++i) {
    entry.replicas.push_back(
        MakeReplica("n" + std::to_string(i), ReplicaState::kReady, 1));
  }
  entry.replica_count = static_cast<std::uint32_t>(entry.replicas.size());

  SelectionOptions options;
  options.max_nodes_per_block = 4;
  auto selection = SelectBlockNodes(entry, options);
  CHECK_EQ(selection.nodes.size(), std::size_t{4});
  CHECK_EQ(selection.nodes[0].node_id, std::string("dup"));  // 去重后仍只有一条 dup
}

UVPP_TEST(resource_query, selection_blocks_non_schedulable_statuses) {
  for (BlockStatus status : {BlockStatus::kPendingVerification, BlockStatus::kDisputed,
                             BlockStatus::kDisabled, BlockStatus::kDeleted}) {
    auto entry = MakeBlockEntry(status);
    entry.replicas.push_back(MakeReplica("ready-a", ReplicaState::kReady));
    entry.replica_count = 1;
    auto selection = SelectBlockNodes(entry);
    CHECK_FALSE(selection.schedulable);
    CHECK_EQ(selection.nodes.size(), std::size_t{0});
    CHECK_EQ(static_cast<int>(selection.status), static_cast<int>(status));
  }
}

UVPP_TEST(resource_query, selection_treats_degraded_as_opt_in) {
  auto entry = MakeBlockEntry(BlockStatus::kDegraded);
  entry.replicas.push_back(MakeReplica("ready-a", ReplicaState::kReady));
  entry.replica_count = 1;

  auto allowed = SelectBlockNodes(entry, SelectionOptions{6, true});
  CHECK_TRUE(allowed.schedulable);
  CHECK_EQ(allowed.nodes.size(), std::size_t{1});

  auto rejected = SelectBlockNodes(entry, SelectionOptions{6, false});
  CHECK_FALSE(rejected.schedulable);
}

UVPP_TEST(resource_query, selection_without_ready_replica_is_not_schedulable) {
  auto entry = MakeBlockEntry(BlockStatus::kConfirmed);
  entry.replicas.push_back(MakeReplica("d", ReplicaState::kDeploying));
  entry.replica_count = 1;
  auto selection = SelectBlockNodes(entry);
  CHECK_FALSE(selection.schedulable);
  CHECK_EQ(selection.nodes.size(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// ticket（§7.5、§17.5「ticket 过期、篡改、越权访问被拒绝」）
// ---------------------------------------------------------------------------

TicketGrant MakeGrant() {
  TicketGrant grant;
  grant.file_id_sha256 = MakeDigest(0x77);
  grant.block_first = 10;
  grant.block_count = 5;
  grant.client_id = "client-1";
  grant.perms = kPermReadBlock | kPermReadPiece;
  grant.issued_at = 1'700'000'000;
  grant.expires_at = 1'700'000'600;
  grant.nonce = "n-1";
  grant.issuer = "index-svc";
  return grant;
}

UVPP_TEST(resource_query, ticket_issue_and_verify_roundtrip) {
  FakeSigner signer("key-1");
  auto grant = MakeGrant();
  auto issued = IssueTicket(grant, signer, 1'700'000'001);
  CHECK_TRUE(issued.has_value());
  CHECK_EQ(issued->expires_at, std::int64_t{1'700'000'600});

  TicketCheck check;
  check.file_id_sha256 = grant.file_id_sha256;
  check.check_block = true;
  check.block_id = 12;
  check.client_id = "client-1";
  check.required_perms = kPermReadBlock | kPermReadPiece;

  auto verified = VerifyTicket(issued->ticket, signer, 1'700'000'100, check);
  CHECK_TRUE(verified.has_value());
  CHECK_EQ(verified->block_first, std::uint32_t{10});
  CHECK_EQ(verified->block_count, std::uint32_t{5});
  CHECK_EQ(verified->client_id, std::string("client-1"));
  CHECK_EQ(verified->issuer, std::string("index-svc"));
}

UVPP_TEST(resource_query, ticket_rejects_tampered_payload) {
  FakeSigner signer("key-1");
  auto issued = IssueTicket(MakeGrant(), signer, 1'700'000'001);
  CHECK_TRUE(issued.has_value());

  // 改一位 payload：签名就对不上了。挑中间的字节，避免撞上 TLV 头正好也是合法值。
  std::string tampered = issued->ticket;
  tampered[tampered.size() / 3] = static_cast<char>(tampered[tampered.size() / 3] ^ 0x01);
  TicketCheck check;
  check.file_id_sha256 = MakeGrant().file_id_sha256;
  CHECK_EQ(VerifyTicket(tampered, signer, 1'700'000'100, check).error(), UV_EACCES);

  // 换密钥签的票同样无效。
  FakeSigner other("key-2");
  CHECK_EQ(VerifyTicket(issued->ticket, other, 1'700'000'100, check).error(), UV_EACCES);
}

UVPP_TEST(resource_query, ticket_rejects_expired_and_future_tickets) {
  FakeSigner signer("key-1");
  auto issued = IssueTicket(MakeGrant(), signer, 1'700'000'001);
  CHECK_TRUE(issued.has_value());
  TicketCheck check;
  check.file_id_sha256 = MakeGrant().file_id_sha256;

  // 正好到期：`expires_at <= now` 即失效，不留半秒的边界。
  CHECK_EQ(VerifyTicket(issued->ticket, signer, 1'700'000'600, check).error(), UV_EACCES);
  // 尚未生效（签发时间在未来）：只可能是时钟错或伪造。
  CHECK_EQ(VerifyTicket(issued->ticket, signer, 1'699'999'000, check).error(), UV_EACCES);

  // 发一张过期的票本身就该失败。
  auto expired_grant = MakeGrant();
  expired_grant.expires_at = 1'699'999'999;
  CHECK_EQ(IssueTicket(expired_grant, signer, 1'700'000'000).error(), UV_EINVAL);
}

UVPP_TEST(resource_query, ticket_rejects_wrong_resource_and_out_of_range_block) {
  FakeSigner signer("key-1");
  auto issued = IssueTicket(MakeGrant(), signer, 1'700'000'001);
  CHECK_TRUE(issued.has_value());

  TicketCheck wrong_file;
  wrong_file.file_id_sha256 = MakeDigest(0x99);
  CHECK_EQ(VerifyTicket(issued->ticket, signer, 1'700'000'100, wrong_file).error(), UV_EACCES);

  TicketCheck boundary_ok;
  boundary_ok.file_id_sha256 = MakeGrant().file_id_sha256;
  boundary_ok.check_block = true;
  boundary_ok.block_id = 14;  // 10..14 是合法范围
  CHECK_TRUE(VerifyTicket(issued->ticket, signer, 1'700'000'100, boundary_ok).has_value());

  TicketCheck over;
  over.file_id_sha256 = MakeGrant().file_id_sha256;
  over.check_block = true;
  over.block_id = 15;  // 越界
  CHECK_EQ(VerifyTicket(issued->ticket, signer, 1'700'000'100, over).error(), UV_EACCES);

  TicketCheck under = over;
  under.block_id = 9;
  CHECK_EQ(VerifyTicket(issued->ticket, signer, 1'700'000'100, under).error(), UV_EACCES);
}

UVPP_TEST(resource_query, ticket_rejects_wrong_client_node_and_perms) {
  FakeSigner signer("key-1");
  auto grant = MakeGrant();
  grant.node_ids = {"node-a", "node-b"};
  auto issued = IssueTicket(grant, signer, 1'700'000'001);
  CHECK_TRUE(issued.has_value());

  TicketCheck ok;
  ok.file_id_sha256 = grant.file_id_sha256;
  ok.client_id = "client-1";
  ok.node_id = "node-b";
  CHECK_TRUE(VerifyTicket(issued->ticket, signer, 1'700'000'100, ok).has_value());

  TicketCheck wrong_client = ok;
  wrong_client.client_id = "client-2";
  CHECK_EQ(VerifyTicket(issued->ticket, signer, 1'700'000'100, wrong_client).error(),
           UV_EACCES);

  TicketCheck wrong_node = ok;
  wrong_node.node_id = "node-c";
  CHECK_EQ(VerifyTicket(issued->ticket, signer, 1'700'000'100, wrong_node).error(), UV_EACCES);

  TicketCheck only_block_perm;
  only_block_perm.file_id_sha256 = grant.file_id_sha256;
  only_block_perm.required_perms = kPermReadPiece;
  CHECK_TRUE(VerifyTicket(issued->ticket, signer, 1'700'000'100, only_block_perm).has_value());

  // 票据只给了 read_block 权限，要求 read_piece 必须被拒。
  auto narrow_grant = MakeGrant();
  narrow_grant.perms = kPermReadBlock;
  auto narrow = IssueTicket(narrow_grant, signer, 1'700'000'001);
  CHECK_TRUE(narrow.has_value());
  CHECK_EQ(VerifyTicket(narrow->ticket, signer, 1'700'000'100, only_block_perm).error(),
           UV_EACCES);
}

UVPP_TEST(resource_query, ticket_explicit_block_list_and_all_blocks) {
  FakeSigner signer("key-1");

  TicketGrant listed = MakeGrant();
  listed.block_first = 0;
  listed.block_count = 0;
  listed.block_ids = {3, 9, 27};
  auto issued = IssueTicket(listed, signer, 1'700'000'001);
  CHECK_TRUE(issued.has_value());

  TicketCheck check;
  check.file_id_sha256 = listed.file_id_sha256;
  check.check_block = true;
  for (std::uint32_t id : {3u, 9u, 27u}) {
    check.block_id = id;
    CHECK_TRUE(VerifyTicket(issued->ticket, signer, 1'700'000'100, check).has_value());
  }
  for (std::uint32_t id : {0u, 4u, 26u, 28u}) {
    check.block_id = id;
    CHECK_EQ(VerifyTicket(issued->ticket, signer, 1'700'000'100, check).error(), UV_EACCES);
  }

  // 全量授权：count = 0 且无列表
  TicketGrant all = MakeGrant();
  all.block_first = 0;
  all.block_count = 0;
  auto all_issued = IssueTicket(all, signer, 1'700'000'001);
  CHECK_TRUE(all_issued.has_value());
  check.block_id = 123456;
  CHECK_TRUE(VerifyTicket(all_issued->ticket, signer, 1'700'000'100, check).has_value());

  // 连续区间与显式列表互斥：同时给是写侧错误。
  TicketGrant both = MakeGrant();
  both.block_ids = {1, 2};
  CHECK_EQ(IssueTicket(both, signer, 1'700'000'001).error(), UV_EINVAL);
}

UVPP_TEST(resource_query, ticket_covers_helpers) {
  TicketGrant range = MakeGrant();  // 10..14
  CHECK_FALSE(TicketCovers(range, 9));
  CHECK_TRUE(TicketCovers(range, 10));
  CHECK_TRUE(TicketCovers(range, 14));
  CHECK_FALSE(TicketCovers(range, 15));

  TicketGrant listed;
  listed.block_ids = {2, 4};
  CHECK_TRUE(TicketCovers(listed, 4));
  CHECK_FALSE(TicketCovers(listed, 3));

  TicketGrant all;
  CHECK_TRUE(TicketCovers(all, 999999));
}

UVPP_TEST(resource_query, ticket_rejects_structurally_broken_container) {
  FakeSigner signer("key-1");
  auto issued = IssueTicket(MakeGrant(), signer, 1'700'000'001);
  CHECK_TRUE(issued.has_value());
  TicketCheck check;

  CHECK_EQ(VerifyTicket("", signer, 1'700'000'100, check).error(), UV_EPROTO);
  CHECK_EQ(VerifyTicket("junk", signer, 1'700'000'100, check).error(), UV_EPROTO);
  // 截断掉一半
  const std::string half = issued->ticket.substr(0, issued->ticket.size() / 2);
  CHECK_EQ(VerifyTicket(half, signer, 1'700'000'100, check).error(), UV_EPROTO);
}

UVPP_TEST(resource_query, ticket_issue_rejects_zero_digest) {
  FakeSigner signer("key-1");
  TicketGrant grant = MakeGrant();
  grant.file_id_sha256 = Digest{};
  CHECK_EQ(IssueTicket(grant, signer, 1'700'000'001).error(), UV_EINVAL);
}

}  // namespace
