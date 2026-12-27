// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/query.h>

#include <algorithm>
#include <array>
#include <utility>

#include <uvpp/pcdn/resource/resource_codec.h>
#include <uvpp/core/util/codec.h>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

constexpr std::uint16_t kNodeListResponseTagBlocks = 0x0006;

bool IsZeroDigest(const Digest& digest) noexcept {
  for (std::uint8_t byte : digest) {
    if (byte != 0) return false;
  }
  return true;
}

// 单条响应体的字节预算：1024 块 × 6 节点 × ~100 字节 ≈ 600 KB，给 4 MB 上限留足余量。
TlvLimits ResponseLimits() {
  TlvLimits limits;
  limits.max_field_bytes = 4u << 20;
  limits.max_bytes = 8u << 20;
  return limits;
}

}  // namespace

// ---------------------------------------------------------------------------
// BlockIdList
// ---------------------------------------------------------------------------

Result<std::vector<std::uint8_t>> PackBlockIds(std::span<const std::uint32_t> block_ids) {
  if (block_ids.size() > kMaxPageBlocks) return Error(UV_EMSGSIZE);
  std::vector<std::uint8_t> out(4 + block_ids.size() * 4);
  util::codec::writer w(out);
  w.u32_be(static_cast<std::uint32_t>(block_ids.size()));
  for (std::uint32_t id : block_ids) w.u32_be(id);
  if (!w.ok()) return Error(w.error());
  return out;
}

Result<std::vector<std::uint32_t>> UnpackBlockIds(std::span<const std::uint8_t> packed) {
  if (packed.size() < 4) return Error(UV_EPROTO);
  util::codec::reader r(packed);
  auto count = r.u32_be();
  if (!count) return Error(count.error());
  if (*count > kMaxPageBlocks) return Error(UV_EMSGSIZE);
  if (packed.size() != 4 + static_cast<std::size_t>(*count) * 4) return Error(UV_EPROTO);
  std::vector<std::uint32_t> ids(*count);
  for (std::uint32_t& id : ids) {
    auto value = r.u32_be();
    if (!value) return Error(value.error());
    id = *value;
  }
  return ids;
}

void NormalizeBlockIds(std::vector<std::uint32_t>* block_ids) {
  if (block_ids == nullptr) return;
  std::sort(block_ids->begin(), block_ids->end());
  block_ids->erase(std::unique(block_ids->begin(), block_ids->end()), block_ids->end());
}

// ---------------------------------------------------------------------------
// NodeList
// ---------------------------------------------------------------------------

Result<std::vector<std::uint8_t>> EncodeNodeEntry(const NodeEntry& entry) {
  TlvWriter writer;
  if (!entry.node_id.empty()) writer.str(0x0301, entry.node_id);
  if (!entry.endpoint.empty()) writer.str(0x0302, entry.endpoint);
  writer.u32(0x0303, entry.weight)
      .u32(0x0304, entry.load)
      .u32(0x0305, entry.priority)
      .u64(0x0306, entry.capability_flags)
      .u8(0x0307, entry.endpoint_type)
      .u32(0x0308, entry.rtt_us);
  if (!entry.zone_ref.empty()) writer.str(0x0309, entry.zone_ref);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<NodeEntry> DecodeNodeEntry(std::span<const std::uint8_t> body) {
  TlvReader reader(body);
  NodeEntry entry;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0301: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        entry.node_id.assign(value->data(), value->size());
        break;
      }
      case 0x0302: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        entry.endpoint.assign(value->data(), value->size());
        break;
      }
      case 0x0303: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        entry.weight = *value;
        break;
      }
      case 0x0304: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        entry.load = *value;
        break;
      }
      case 0x0305: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        entry.priority = *value;
        break;
      }
      case 0x0306: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        entry.capability_flags = *value;
        break;
      }
      case 0x0307: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        entry.endpoint_type = *value;
        break;
      }
      case 0x0308: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        entry.rtt_us = *value;
        break;
      }
      case 0x0309: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        entry.zone_ref.assign(value->data(), value->size());
        break;
      }
      default:
        break;
    }
  }
  return entry;
}

// ---------------------------------------------------------------------------
// BlockLocation
// ---------------------------------------------------------------------------

Result<std::vector<std::uint8_t>> EncodeBlockLocation(const BlockLocation& location) {
  TlvWriter writer(nullptr, ResponseLimits());
  writer.u32(0x0201, location.block_id).digest(0x0202, location.block_sha256);
  for (const NodeEntry& node : location.nodes) {
    auto child = EncodeNodeEntry(node);
    if (!child) return Error(child.error());
    writer.record(0x0203, *child);
  }
  if (!location.block_ticket_ref.empty()) writer.str(0x0204, location.block_ticket_ref);
  writer.u8(0x0205, static_cast<std::uint8_t>(location.status));
  if (location.block_length.has_value()) writer.u64(0x0206, *location.block_length);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<BlockLocation> DecodeBlockLocation(std::span<const std::uint8_t> body) {
  TlvReader reader(body, ResponseLimits());
  BlockLocation location;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0201: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        location.block_id = *value;
        break;
      }
      case 0x0202: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), location.block_sha256.begin());
        break;
      }
      case 0x0203: {
        auto node = DecodeNodeEntry(reader.value());
        if (!node) return Error(node.error());
        location.nodes.push_back(std::move(*node));
        break;
      }
      case 0x0204: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        location.block_ticket_ref.assign(value->data(), value->size());
        break;
      }
      case 0x0205: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        if (!IsValidBlockStatus(*value)) return Error(UV_EPROTO);
        location.status = static_cast<BlockStatus>(*value);
        break;
      }
      case 0x0206: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        location.block_length = *value;
        break;
      }
      default:
        break;
    }
  }
  return location;
}

// ---------------------------------------------------------------------------
// NodeListRequest / NodeListResponse
// ---------------------------------------------------------------------------

Result<std::vector<std::uint8_t>> EncodeNodeListRequest(const NodeListRequest& request) {
  TlvWriter writer;
  if (request.file_id.empty()) return Error(UV_EINVAL);
  if (request.max_blocks == 0 || request.max_blocks > kMaxPageBlocks) return Error(UV_EINVAL);
  writer.str(0x0001, request.file_id);
  if (!request.client_id.empty()) writer.str(0x0002, request.client_id);
  writer.u64(0x0003, request.client_capabilities);
  if (!request.network_hint.empty()) writer.str(0x0004, request.network_hint);
  if (!request.block_ids.empty()) {
    auto packed = PackBlockIds(request.block_ids);
    if (!packed) return Error(packed.error());
    writer.bytes(0x0005, *packed);
  }
  if (request.known_manifest_hash.has_value()) writer.digest(0x0006, *request.known_manifest_hash);
  if (!request.auth_context.empty()) writer.str(0x0007, request.auth_context);
  if (request.requested_at.has_value()) writer.u64(0x0008, *request.requested_at);
  if (!request.cursor.empty()) writer.str(0x0009, request.cursor);
  writer.u32(0x000A, request.max_blocks);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<NodeListRequest> DecodeNodeListRequest(std::span<const std::uint8_t> payload) {
  TlvReader reader(payload);
  NodeListRequest request;
  bool has_file_id = false;
  bool has_max_blocks = false;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0001: {
        auto dup = reader.RequireFirst(0x0001);
        if (!dup) return Error(dup.error());
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.file_id.assign(value->data(), value->size());
        has_file_id = true;
        break;
      }
      case 0x0002: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.client_id.assign(value->data(), value->size());
        break;
      }
      case 0x0003: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.client_capabilities = *value;
        break;
      }
      case 0x0004: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.network_hint.assign(value->data(), value->size());
        break;
      }
      case 0x0005: {
        auto packed = UnpackBlockIds(reader.value());
        if (!packed) return Error(packed.error());
        request.block_ids = std::move(*packed);
        break;
      }
      case 0x0006: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        Digest digest{};
        std::copy(value->begin(), value->end(), digest.begin());
        request.known_manifest_hash = digest;
        break;
      }
      case 0x0007: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.auth_context.assign(value->data(), value->size());
        break;
      }
      case 0x0008: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.requested_at = *value;
        break;
      }
      case 0x0009: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.cursor.assign(value->data(), value->size());
        break;
      }
      case 0x000A: {
        auto dup = reader.RequireFirst(0x000A);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        request.max_blocks = *value;
        has_max_blocks = true;
        break;
      }
      default:
        break;
    }
  }
  if (!has_file_id || request.file_id.empty()) return Error(UV_EPROTO);
  if (has_max_blocks) {
    // `MaxBlocks` 显式给了就不能是 0 或超过上限：静默改成默认值会让调用方以为
    // "我要一页 4 个块"生效了。
    if (request.max_blocks == 0 || request.max_blocks > kMaxPageBlocks) return Error(UV_EINVAL);
  } else {
    request.max_blocks = kDefaultPageBlocks;
  }
  return request;
}

Result<std::vector<std::uint8_t>> EncodeNodeListResponse(const NodeListResponse& response) {
  if (response.blocks.size() > kMaxPageBlocks) return Error(UV_EMSGSIZE);
  if (response.has_more.has_value() && *response.has_more != 0 && *response.has_more != 1) {
    return Error(UV_EINVAL);
  }
  if (response.has_more.has_value() && *response.has_more == 1 && response.next_cursor.empty()) {
    return Error(UV_EINVAL);
  }
  TlvWriter writer(nullptr, ResponseLimits());
  writer.digest(0x0001, response.file_id_sha256)
      .u64(0x0002, response.total_size)
      .u64(0x0003, response.block_size)
      .u64(0x0004, response.piece_size)
      .u64(0x0005, response.block_count);
  for (const BlockLocation& block : response.blocks) {
    auto child = EncodeBlockLocation(block);
    if (!child) return Error(child.error());
    writer.record(kNodeListResponseTagBlocks, *child);
  }
  if (!response.ticket.empty()) writer.str(0x0007, response.ticket);
  writer.u64(0x0008, response.ticket_expire_at);
  if (!response.schedule_hint.empty()) writer.str(0x0009, response.schedule_hint);
  if (!response.manifest_ref.empty()) writer.str(0x000A, response.manifest_ref);
  if (response.content_root_hash.has_value()) writer.digest(0x000B, *response.content_root_hash);
  if (!response.error_message.empty()) writer.str(0x000C, response.error_message);
  if (!response.next_cursor.empty()) writer.str(0x000D, response.next_cursor);
  if (response.has_more.has_value()) writer.u8(0x000E, *response.has_more);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<NodeListResponse> DecodeNodeListResponse(std::span<const std::uint8_t> payload) {
  TlvReader reader(payload, ResponseLimits());
  NodeListResponse response;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0001: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), response.file_id_sha256.begin());
        break;
      }
      case 0x0002: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.total_size = *value;
        break;
      }
      case 0x0003: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.block_size = *value;
        break;
      }
      case 0x0004: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.piece_size = *value;
        break;
      }
      case 0x0005: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.block_count = *value;
        break;
      }
      case kNodeListResponseTagBlocks: {
        auto block = DecodeBlockLocation(reader.value());
        if (!block) return Error(block.error());
        response.blocks.push_back(std::move(*block));
        break;
      }
      case 0x0007: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.ticket.assign(value->data(), value->size());
        break;
      }
      case 0x0008: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.ticket_expire_at = *value;
        break;
      }
      case 0x0009: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.schedule_hint.assign(value->data(), value->size());
        break;
      }
      case 0x000A: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.manifest_ref.assign(value->data(), value->size());
        break;
      }
      case 0x000B: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        Digest digest{};
        std::copy(value->begin(), value->end(), digest.begin());
        response.content_root_hash = digest;
        break;
      }
      case 0x000C: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.error_message.assign(value->data(), value->size());
        break;
      }
      case 0x000D: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.next_cursor.assign(value->data(), value->size());
        break;
      }
      case 0x000E: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        if (*value > 1) return Error(UV_EPROTO);
        response.has_more = *value;
        break;
      }
      default:
        break;
    }
  }
  if (response.blocks.size() > kMaxPageBlocks) return Error(UV_EMSGSIZE);
  return response;
}

// ---------------------------------------------------------------------------
// 分页
// ---------------------------------------------------------------------------

Result<std::string> EncodeCursor(std::uint32_t last_block_id) {
  std::vector<std::uint8_t> out(4);
  util::codec::writer w(out);
  w.u32_be(last_block_id);
  if (!w.ok()) return Error(w.error());
  return std::string(reinterpret_cast<const char*>(out.data()), out.size());
}

Result<std::uint32_t> DecodeCursor(std::string_view cursor) {
  if (cursor.size() != 4) return Error(UV_EPROTO);
  util::codec::reader r(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(cursor.data()), cursor.size()));
  return r.u32_be();
}

Result<PageResult> PlanPage(std::vector<std::uint32_t> all_block_ids, std::string_view cursor,
                            std::uint32_t max_blocks) {
  if (max_blocks == 0 || max_blocks > kMaxPageBlocks) return Error(UV_EINVAL);
  NormalizeBlockIds(&all_block_ids);
  std::size_t begin = 0;
  if (!cursor.empty()) {
    auto last = DecodeCursor(cursor);
    if (!last) return Error(last.error());
    // `upper_bound`：严格大于游标。等于游标的那一块是上一页的最后一颗，
    // 用 `lower_bound` 会把它重复发一次。
    const auto it = std::upper_bound(all_block_ids.begin(), all_block_ids.end(), *last);
    begin = static_cast<std::size_t>(it - all_block_ids.begin());
  }
  PageResult page;
  const std::size_t end = std::min(all_block_ids.size(), begin + max_blocks);
  page.block_ids.assign(all_block_ids.begin() + static_cast<std::ptrdiff_t>(begin),
                        all_block_ids.begin() + static_cast<std::ptrdiff_t>(end));
  page.has_more = end < all_block_ids.size();
  if (page.has_more && !page.block_ids.empty()) {
    auto next = EncodeCursor(page.block_ids.back());
    if (!next) return Error(next.error());
    page.next_cursor = std::move(*next);
  } else {
    page.has_more = false;
  }
  return page;
}

// ---------------------------------------------------------------------------
// 节点选择
// ---------------------------------------------------------------------------

BlockSelection SelectBlockNodes(const BlockEntry& entry, SelectionOptions options,
                               std::span<const RttHint> rtts) {
  BlockSelection selection;
  selection.status = entry.status;
  const bool status_ok =
      entry.status == BlockStatus::kConfirmed ||
      (options.allow_degraded && entry.status == BlockStatus::kDegraded);
  if (!status_ok) return selection;

  std::vector<NodeEntry> candidates;
  candidates.reserve(entry.replicas.size());
  for (const ReplicaInfo& replica : entry.replicas) {
    if (replica.node_id.empty()) continue;
    if (replica.state != ReplicaState::kReady) continue;
    NodeEntry node;
    node.node_id = replica.node_id;
    node.endpoint = replica.endpoint_ref;
    node.weight = replica.weight.value_or(0);
    node.load = replica.load.value_or(0);
    node.priority = replica.priority.value_or(0);
    node.capability_flags = replica.capability_flags.value_or(0);
    node.endpoint_type = replica.endpoint_type.value_or(0);
    node.rtt_us = kUnknownRtt;
    node.zone_ref = replica.zone_ref;
    candidates.push_back(std::move(node));
  }
  if (candidates.empty()) return selection;

  // 样本按 node_id 排序后二分查找：几百个副本 × 每次查询都要查一遍，
  // 线性扫会退化成 O(n·m)。
  if (!rtts.empty()) {
    std::vector<RttHint> sorted(rtts.begin(), rtts.end());
    std::sort(sorted.begin(), sorted.end(), [](const RttHint& lhs, const RttHint& rhs) {
      return lhs.node_id < rhs.node_id;
    });
    for (NodeEntry& node : candidates) {
      const auto it = std::lower_bound(sorted.begin(), sorted.end(), node.node_id,
                                       [](const RttHint& hint, const std::string& id) {
                                         return hint.node_id < id;
                                       });
      if (it != sorted.end() && it->node_id == node.node_id) node.rtt_us = it->rtt_us;
    }
  }

  // 同一 node_id 只留一条：索引里允许同一个节点对同一块有多条上报路径（不同 zone_ref），
  // 全部发给客户端只会让客户端重复连同一台机器。
  std::sort(candidates.begin(), candidates.end(), [](const NodeEntry& lhs, const NodeEntry& rhs) {
    if (lhs.node_id != rhs.node_id) return lhs.node_id < rhs.node_id;
    return lhs.zone_ref < rhs.zone_ref;
  });
  candidates.erase(std::unique(candidates.begin(), candidates.end(),
                               [](const NodeEntry& lhs, const NodeEntry& rhs) {
                                 return lhs.node_id == rhs.node_id;
                               }),
                   candidates.end());

  std::sort(candidates.begin(), candidates.end(), [](const NodeEntry& lhs, const NodeEntry& rhs) {
    if (lhs.priority != rhs.priority) return lhs.priority > rhs.priority;
    if (lhs.rtt_us != rhs.rtt_us) return lhs.rtt_us < rhs.rtt_us;
    if (lhs.load != rhs.load) return lhs.load < rhs.load;
    if (lhs.weight != rhs.weight) return lhs.weight > rhs.weight;
    return lhs.node_id < rhs.node_id;
  });

  const std::size_t limit = options.max_nodes_per_block == 0
                                ? candidates.size()
                                : std::min<std::size_t>(options.max_nodes_per_block,
                                                        candidates.size());
  selection.nodes.assign(candidates.begin(),
                         candidates.begin() + static_cast<std::ptrdiff_t>(limit));
  selection.schedulable = true;
  return selection;
}

// ---------------------------------------------------------------------------
// 未命中处置
// ---------------------------------------------------------------------------

MissAction DecideMiss(const MissContext& context) {
  if (context.index_hit) return MissAction::kServeFromIndex;
  if (context.catalog_has_block) return MissAction::kRebuildFromCatalog;
  if (context.resource_confirmed) return MissAction::kTriggerDeploy;
  return MissAction::kNotFound;
}

// ---------------------------------------------------------------------------
// ticket
// ---------------------------------------------------------------------------

namespace {

constexpr std::uint16_t kTicketContainerPayload = 0x0001;
constexpr std::uint16_t kTicketContainerSignature = 0x0002;

Result<std::vector<std::uint8_t>> EncodeTicketPayload(const TicketGrant& grant) {
  TlvWriter writer;
  writer.digest(0x0001, grant.file_id_sha256)
      .u32(0x0002, grant.block_first)
      .u32(0x0003, grant.block_count);
  if (!grant.block_ids.empty()) {
    auto packed = PackBlockIds(grant.block_ids);
    if (!packed) return Error(packed.error());
    writer.bytes(0x0004, *packed);
  }
  if (!grant.client_id.empty()) writer.str(0x0005, grant.client_id);
  for (const std::string& node_id : grant.node_ids) {
    if (node_id.empty()) return Error(UV_EINVAL);
    writer.str(0x0006, node_id);
  }
  writer.u64(0x0007, grant.perms)
      .u64(0x0008, static_cast<std::uint64_t>(grant.issued_at))
      .u64(0x0009, static_cast<std::uint64_t>(grant.expires_at));
  if (!grant.nonce.empty()) writer.str(0x000A, grant.nonce);
  if (!grant.issuer.empty()) writer.str(0x000B, grant.issuer);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<TicketGrant> DecodeTicketPayload(std::span<const std::uint8_t> body) {
  TlvReader reader(body);
  TicketGrant grant;
  bool has_digest = false;
  bool has_issued = false;
  bool has_expires = false;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0001: {
        auto dup = reader.RequireFirst(0x0001);
        if (!dup) return Error(dup.error());
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), grant.file_id_sha256.begin());
        has_digest = true;
        break;
      }
      case 0x0002: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        grant.block_first = *value;
        break;
      }
      case 0x0003: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        grant.block_count = *value;
        break;
      }
      case 0x0004: {
        auto packed = UnpackBlockIds(reader.value());
        if (!packed) return Error(packed.error());
        grant.block_ids = std::move(*packed);
        break;
      }
      case 0x0005: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        grant.client_id.assign(value->data(), value->size());
        break;
      }
      case 0x0006: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        grant.node_ids.emplace_back(value->data(), value->size());
        break;
      }
      case 0x0007: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        grant.perms = *value;
        break;
      }
      case 0x0008: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        grant.issued_at = static_cast<std::int64_t>(*value);
        has_issued = true;
        break;
      }
      case 0x0009: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        grant.expires_at = static_cast<std::int64_t>(*value);
        has_expires = true;
        break;
      }
      case 0x000A: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        grant.nonce.assign(value->data(), value->size());
        break;
      }
      case 0x000B: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        grant.issuer.assign(value->data(), value->size());
        break;
      }
      default:
        break;
    }
  }
  if (!has_digest || !has_issued || !has_expires) return Error(UV_EPROTO);
  if (IsZeroDigest(grant.file_id_sha256)) return Error(UV_EPROTO);
  if (!grant.block_ids.empty() && grant.block_count != 0) return Error(UV_EPROTO);
  return grant;
}

}  // namespace

Result<IssuedTicket> IssueTicket(const TicketGrant& grant, TicketSignerPort& signer,
                                 std::int64_t now_unix) {
  if (grant.expires_at <= now_unix) return Error(UV_EINVAL);
  if (IsZeroDigest(grant.file_id_sha256)) return Error(UV_EINVAL);
  if (!grant.block_ids.empty() && grant.block_count != 0) return Error(UV_EINVAL);
  auto payload = EncodeTicketPayload(grant);
  if (!payload) return Error(payload.error());
  const std::string_view payload_view(reinterpret_cast<const char*>(payload->data()),
                                      payload->size());
  auto signature = signer.Sign(payload_view);
  if (!signature) return Error(signature.error());
  if (signature->empty()) return Error(UV_EINVAL);

  TlvWriter writer;
  writer.bytes(kTicketContainerPayload, *payload).str(kTicketContainerSignature, *signature);
  if (!writer.ok()) return Error(writer.error());
  IssuedTicket issued;
  auto bytes = writer.take();
  issued.ticket.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  issued.expires_at = grant.expires_at;
  return issued;
}

Result<TicketGrant> DecodeTicket(std::string_view ticket) {
  if (ticket.empty()) return Error(UV_EPROTO);
  TlvReader reader(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(ticket.data()), ticket.size()));
  std::optional<std::span<const std::uint8_t>> payload;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    if (reader.tag() == kTicketContainerPayload) {
      auto dup = reader.RequireFirst(kTicketContainerPayload);
      if (!dup) return Error(dup.error());
      payload = reader.value();
    } else if (reader.tag() == kTicketContainerSignature) {
      auto dup = reader.RequireFirst(kTicketContainerSignature);
      if (!dup) return Error(dup.error());
      auto text = reader.AsString();
      if (!text) return Error(text.error());
    }
  }
  if (!payload.has_value()) return Error(UV_EPROTO);
  return DecodeTicketPayload(*payload);
}

bool TicketCovers(const TicketGrant& grant, std::uint32_t block_id) {
  if (grant.block_ids.empty()) {
    if (grant.block_count == 0) return true;  // 全量授权
    if (block_id < grant.block_first) return false;
    return static_cast<std::uint64_t>(block_id) <
           static_cast<std::uint64_t>(grant.block_first) + grant.block_count;
  }
  return std::find(grant.block_ids.begin(), grant.block_ids.end(), block_id) !=
         grant.block_ids.end();
}

Result<TicketGrant> VerifyTicket(std::string_view ticket, TicketSignerPort& signer,
                                 std::int64_t now_unix, const TicketCheck& check) {
  if (ticket.empty()) return Error(UV_EPROTO);
  TlvReader reader(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(ticket.data()), ticket.size()));
  std::optional<std::span<const std::uint8_t>> payload;
  std::optional<std::string_view> signature;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    if (reader.tag() == kTicketContainerPayload) {
      auto dup = reader.RequireFirst(kTicketContainerPayload);
      if (!dup) return Error(dup.error());
      payload = reader.value();
    } else if (reader.tag() == kTicketContainerSignature) {
      auto dup = reader.RequireFirst(kTicketContainerSignature);
      if (!dup) return Error(dup.error());
      auto text = reader.AsString();
      if (!text) return Error(text.error());
      signature = *text;
    }
  }
  if (!payload.has_value() || !signature.has_value()) return Error(UV_EPROTO);

  const std::string_view payload_view(reinterpret_cast<const char*>(payload->data()),
                                      payload->size());
  auto verified = signer.Verify(payload_view, *signature);
  if (!verified) return Error(verified.error());
  if (!*verified) return Error(UV_EACCES);

  auto grant = DecodeTicketPayload(*payload);
  if (!grant) return Error(grant.error());
  if (grant->expires_at <= now_unix) return Error(UV_EACCES);
  if (grant->issued_at > now_unix) return Error(UV_EACCES);  // 未来票据：时钟或伪造

  if (!IsZeroDigest(check.file_id_sha256) && grant->file_id_sha256 != check.file_id_sha256) {
    return Error(UV_EACCES);
  }
  if (check.check_block && !TicketCovers(*grant, check.block_id)) return Error(UV_EACCES);
  if (!check.client_id.empty() && !grant->client_id.empty() &&
      grant->client_id != check.client_id) {
    return Error(UV_EACCES);
  }
  if (!check.client_id.empty() && grant->client_id.empty()) {
    // 票据绑了"任意客户端"而请求来自具体客户端：这是合法的最小权限票据，放行。
  }
  if (!check.node_id.empty() && !grant->node_ids.empty()) {
    if (std::find(grant->node_ids.begin(), grant->node_ids.end(), check.node_id) ==
        grant->node_ids.end()) {
      return Error(UV_EACCES);
    }
  }
  if ((grant->perms & check.required_perms) != check.required_perms) return Error(UV_EACCES);
  return grant;
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
