// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/data_plane.h>

#include <uv.h>

#include <algorithm>
#include <array>
#include <cstring>

#include <uvpp/core/util/codec.h>
#include <uvpp/pcdn/resource/resource_codec.h>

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

// 单条 PieceResponse 最大 ~1 MiB 数据 + TLV 头；字段上限给 1 MiB，总字节给 1.5 MiB。
TlvLimits PieceLimits() {
  TlvLimits limits;
  limits.max_field_bytes = 1u << 20;
  limits.max_bytes = (1u << 20) + (512u << 10);
  return limits;
}

TlvLimits ControlLimits() {
  TlvLimits limits;
  limits.max_field_bytes = 64u << 10;
  limits.max_bytes = 256u << 10;
  return limits;
}

Result<std::vector<std::uint8_t>> PackIds(std::span<const std::uint32_t> ids, std::uint32_t max_count) {
  if (ids.size() > max_count) return Error(UV_EMSGSIZE);
  std::vector<std::uint8_t> out(4 + ids.size() * 4);
  util::codec::writer w(out);
  w.u32_be(static_cast<std::uint32_t>(ids.size()));
  for (std::uint32_t id : ids) w.u32_be(id);
  if (!w.ok()) return Error(w.error());
  return out;
}

Result<std::vector<std::uint32_t>> UnpackIds(std::span<const std::uint8_t> packed,
                                              std::uint32_t max_count) {
  if (packed.size() < 4) return Error(UV_EPROTO);
  util::codec::reader r(packed);
  auto count = r.u32_be();
  if (!count) return Error(count.error());
  if (*count > max_count) return Error(UV_EMSGSIZE);
  if (packed.size() != 4 + static_cast<std::size_t>(*count) * 4) return Error(UV_EPROTO);
  std::vector<std::uint32_t> ids(*count);
  for (std::uint32_t& id : ids) {
    auto value = r.u32_be();
    if (!value) return Error(value.error());
    id = *value;
  }
  return ids;
}

Result<std::vector<std::uint8_t>> EncodePieceData(const PieceData& piece) {
  TlvWriter writer(nullptr, PieceLimits());
  writer.u32(0x0201, piece.piece_id);
  writer.bytes(0x0202, piece.data);
  writer.u32(0x0203, piece.piece_length);
  if (piece.piece_xxh64.has_value()) writer.digest(0x0204, *piece.piece_xxh64);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<PieceData> DecodePieceData(std::span<const std::uint8_t> body) {
  TlvReader reader(body, PieceLimits());
  PieceData piece;
  bool has_id = false;
  bool has_data = false;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0201: {
        auto dup = reader.RequireFirst(0x0201);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        piece.piece_id = *value;
        has_id = true;
        break;
      }
      case 0x0202: {
        auto dup = reader.RequireFirst(0x0202);
        if (!dup) return Error(dup.error());
        auto value = reader.AsBytes();
        if (!value) return Error(value.error());
        piece.data.assign(value->begin(), value->end());
        has_data = true;
        break;
      }
      case 0x0203: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        piece.piece_length = *value;
        break;
      }
      case 0x0204: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        Digest digest{};
        std::copy(value->begin(), value->end(), digest.begin());
        piece.piece_xxh64 = digest;
        break;
      }
      default:
        break;
    }
  }
  if (!has_id || !has_data) return Error(UV_EPROTO);
  // `PieceLength` 必须与 `PieceData` 实测长度一致：自相矛盾的条目宁可整条拒绝。
  if (piece.piece_length != piece.data.size()) return Error(UV_EPROTO);
  return piece;
}

}  // namespace

// ---------------------------------------------------------------------------
// BlockRequest / BlockResponse
// ---------------------------------------------------------------------------

Result<std::vector<std::uint8_t>> EncodeBlockRequest(const BlockRequest& request) {
  if (request.file_id.empty()) return Error(UV_EINVAL);
  if (IsZeroDigest(request.block_sha256)) return Error(UV_EINVAL);
  TlvWriter writer(nullptr, ControlLimits());
  writer.str(0x0001, request.file_id)
      .u32(0x0002, request.block_id)
      .digest(0x0003, request.block_sha256)
      .u64(0x0004, request.request_id)
      .str(0x0005, request.ticket)
      .u8(0x0006, request.priority);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<BlockRequest> DecodeBlockRequest(std::span<const std::uint8_t> payload) {
  TlvReader reader(payload, ControlLimits());
  BlockRequest request;
  bool has_file_id = false;
  bool has_block_id = false;
  bool has_hash = false;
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
        auto dup = reader.RequireFirst(0x0002);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        request.block_id = *value;
        has_block_id = true;
        break;
      }
      case 0x0003: {
        auto dup = reader.RequireFirst(0x0003);
        if (!dup) return Error(dup.error());
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), request.block_sha256.begin());
        has_hash = true;
        break;
      }
      case 0x0004: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.request_id = *value;
        break;
      }
      case 0x0005: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.ticket.assign(value->data(), value->size());
        break;
      }
      case 0x0006: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        request.priority = *value;
        break;
      }
      default:
        break;
    }
  }
  if (!has_file_id || request.file_id.empty() || !has_block_id || !has_hash) return Error(UV_EPROTO);
  return request;
}

Result<std::vector<std::uint8_t>> EncodeBlockResponse(const BlockResponse& response) {
  if (response.accept_status != kAcceptAccepted && response.error_message.empty()) {
    // 拒绝却不给原因，客户端只能猜。写侧就卡住。
    return Error(UV_EINVAL);
  }
  TlvWriter writer(nullptr, ControlLimits());
  writer.digest(0x0001, response.file_id_sha256)
      .u32(0x0002, response.block_id)
      .digest(0x0003, response.block_sha256)
      .u64(0x0004, response.total_size)
      .u64(0x0005, response.block_size)
      .u64(0x0006, response.piece_size)
      .u32(0x0007, response.block_piece_count)
      .u64(0x0008, response.request_id)
      .u8(0x0009, response.accept_status);
  if (!response.error_message.empty()) writer.str(0x000A, response.error_message);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<BlockResponse> DecodeBlockResponse(std::span<const std::uint8_t> payload) {
  TlvReader reader(payload, ControlLimits());
  BlockResponse response;
  bool has_status = false;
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
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        response.block_id = *value;
        break;
      }
      case 0x0003: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), response.block_sha256.begin());
        break;
      }
      case 0x0004: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.total_size = *value;
        break;
      }
      case 0x0005: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.block_size = *value;
        break;
      }
      case 0x0006: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.piece_size = *value;
        break;
      }
      case 0x0007: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        response.block_piece_count = *value;
        break;
      }
      case 0x0008: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.request_id = *value;
        break;
      }
      case 0x0009: {
        auto dup = reader.RequireFirst(0x0009);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        response.accept_status = *value;
        has_status = true;
        break;
      }
      case 0x000A: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.error_message.assign(value->data(), value->size());
        break;
      }
      default:
        break;
    }
  }
  if (!has_status) return Error(UV_EPROTO);
  return response;
}

BlockDecision DecideBlockRequest(const BlockRequest& request, const NodeBlockContext& local,
                                 Status ticket_status) {
  BlockDecision decision;
  if (ticket_status != Status::kOk) {
    decision.status = ticket_status;
    return decision;
  }
  if (request.file_id.empty()) {
    decision.status = Status::kBadArgument;
    return decision;
  }
  // 节点自己算摘要，不信任客户端（§8.1 第 1 步）。
  auto expected = FileIdSha256(request.file_id);
  if (!expected) {
    decision.status = Status::kBadArgument;
    return decision;
  }
  decision.file_id_sha256 = *expected;
  if (!local.resource_present) {
    decision.status = Status::kResourceNotFound;
    return decision;
  }
  if (local.local_file_id_sha256 != *expected) {
    // 本地存的是另一个资源。第 10 条：直接拒绝并断开连接。
    decision.status = Status::kResourceIdentityMismatch;
    return decision;
  }
  auto block_count = BlockLayout::Count(local.total_size);
  if (!block_count) {
    decision.status = Status::kLayoutError;
    return decision;
  }
  if (request.block_id >= *block_count) {
    decision.status = Status::kBadArgument;
    return decision;
  }
  auto piece_count = BlockLayout::PieceCount(local.total_size, request.block_id);
  if (!piece_count) {
    decision.status = Status::kLayoutError;
    return decision;
  }
  if (!local.block_present) {
    decision.status = Status::kBlockNotFound;
    return decision;
  }
  if (local.local_block_sha256 != request.block_sha256) {
    decision.status = Status::kHashMismatch;
    return decision;
  }
  if (!local.block_complete) {
    decision.status = Status::kDataIncomplete;
    return decision;
  }
  decision.accepted = true;
  decision.status = Status::kOk;
  decision.block_piece_count = *piece_count;
  decision.total_size = local.total_size;
  return decision;
}

Result<void> CheckBlockResponse(const BlockResponse& response, const BlockRequest& request,
                               const Digest& expected_file_id_sha256, std::uint64_t total_size) {
  if (response.accept_status != kAcceptAccepted) return Error(UV_EPROTO);
  if (response.file_id_sha256 != expected_file_id_sha256) return Error(UV_EPROTO);
  if (response.block_id != request.block_id) return Error(UV_EPROTO);
  if (response.block_sha256 != request.block_sha256) return Error(UV_EPROTO);
  if (response.block_size != kBlockSize) return Error(UV_EPROTO);
  if (response.piece_size != kPieceSize) return Error(UV_EPROTO);
  if (response.total_size != total_size) return Error(UV_EPROTO);
  if (response.request_id != request.request_id) return Error(UV_EPROTO);
  auto expected_pieces = BlockLayout::PieceCount(total_size, request.block_id);
  if (!expected_pieces) return Error(UV_EPROTO);
  if (response.block_piece_count != *expected_pieces) return Error(UV_EPROTO);
  return {};
}

// ---------------------------------------------------------------------------
// PieceRequest / PieceResponse
// ---------------------------------------------------------------------------

Result<std::vector<std::uint8_t>> PackPieceIds(std::span<const std::uint32_t> piece_ids) {
  return PackIds(piece_ids, kMaxPieceBatch);
}

Result<std::vector<std::uint32_t>> UnpackPieceIds(std::span<const std::uint8_t> packed) {
  return UnpackIds(packed, kMaxPieceBatch);
}

Result<std::vector<std::uint8_t>> EncodePieceRequest(const PieceRequest& request) {
  if (request.file_id.empty()) return Error(UV_EINVAL);
  if (request.piece_ids.empty() || request.piece_ids.size() > kMaxPieceBatch) {
    return Error(UV_EINVAL);
  }
  auto packed = PackPieceIds(request.piece_ids);
  if (!packed) return Error(packed.error());
  TlvWriter writer(nullptr, ControlLimits());
  writer.str(0x0001, request.file_id)
      .u32(0x0002, request.block_id)
      .bytes(0x0003, *packed)
      .u64(0x0004, request.request_id)
      .str(0x0005, request.ticket)
      .u8(0x0006, request.priority);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<PieceRequest> DecodePieceRequest(std::span<const std::uint8_t> payload) {
  TlvReader reader(payload, ControlLimits());
  PieceRequest request;
  bool has_file_id = false;
  bool has_block_id = false;
  bool has_list = false;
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
        auto dup = reader.RequireFirst(0x0002);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        request.block_id = *value;
        has_block_id = true;
        break;
      }
      case 0x0003: {
        auto dup = reader.RequireFirst(0x0003);
        if (!dup) return Error(dup.error());
        auto ids = UnpackPieceIds(reader.value());
        if (!ids) return Error(ids.error());
        request.piece_ids = std::move(*ids);
        has_list = true;
        break;
      }
      case 0x0004: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.request_id = *value;
        break;
      }
      case 0x0005: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.ticket.assign(value->data(), value->size());
        break;
      }
      case 0x0006: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        request.priority = *value;
        break;
      }
      default:
        break;
    }
  }
  if (!has_file_id || request.file_id.empty() || !has_block_id || !has_list) return Error(UV_EPROTO);
  return request;
}

Result<std::vector<std::uint8_t>> EncodePieceResponse(const PieceResponse& response) {
  if (response.final_flag > 1) return Error(UV_EINVAL);
  TlvWriter writer(nullptr, PieceLimits());
  writer.digest(0x0001, response.file_id_sha256).u32(0x0002, response.block_id);
  for (const PieceData& piece : response.pieces) {
    auto child = EncodePieceData(piece);
    if (!child) return Error(child.error());
    writer.record(0x0003, *child);
  }
  writer.u64(0x0004, response.request_id).u32(0x0005, response.response_seq);
  writer.u8(0x0006, response.final_flag);
  if (!response.error_message.empty()) writer.str(0x0007, response.error_message);
  if (!writer.ok()) return Error(writer.error());
  auto bytes = writer.take();
  if (bytes.size() > kMaxPieceResponseBytes) return Error(UV_EMSGSIZE);
  return bytes;
}

Result<PieceResponse> DecodePieceResponse(std::span<const std::uint8_t> payload) {
  if (payload.size() > kMaxPieceResponseBytes) return Error(UV_EMSGSIZE);
  TlvReader reader(payload, PieceLimits());
  PieceResponse response;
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
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        response.block_id = *value;
        break;
      }
      case 0x0003: {
        auto piece = DecodePieceData(reader.value());
        if (!piece) return Error(piece.error());
        response.pieces.push_back(std::move(*piece));
        break;
      }
      case 0x0004: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.request_id = *value;
        break;
      }
      case 0x0005: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        response.response_seq = *value;
        break;
      }
      case 0x0006: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        if (*value > 1) return Error(UV_EPROTO);
        response.final_flag = *value;
        break;
      }
      case 0x0007: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.error_message.assign(value->data(), value->size());
        break;
      }
      default:
        break;
    }
  }
  return response;
}

Result<PieceBatchPlan> ValidatePieceRequest(const PieceRequest& request, std::uint64_t total_size) {
  if (total_size == 0) return Error(UV_EINVAL);
  if (request.piece_ids.empty()) return Error(UV_EINVAL);
  if (request.piece_ids.size() > kMaxPieceBatch) return Error(UV_EINVAL);

  auto total_pieces = PieceLayout::Count(total_size);
  if (!total_pieces) return Error(total_pieces.error());
  auto block_count = BlockLayout::Count(total_size);
  if (!block_count) return Error(block_count.error());
  if (request.block_id >= *block_count) return Error(UV_EINVAL);
  auto block_pieces = BlockLayout::PieceCount(total_size, request.block_id);
  if (!block_pieces) return Error(block_pieces.error());
  auto span = BlockLayout::At(total_size, request.block_id);
  if (!span) return Error(span.error());

  // 同批重复：用一张小位图（块内最多 8192 piece = 1 KiB）判定。
  std::vector<std::uint8_t> seen(*block_pieces, 0);
  for (std::uint32_t id : request.piece_ids) {
    if (id >= *total_pieces) return Error(UV_EINVAL);  // 超出文件范围
    if (PieceLayout::BlockOf(id) != request.block_id) return Error(UV_EINVAL);  // 不是这个块
    const std::uint32_t index = PieceLayout::IndexInBlock(id);
    if (index >= *block_pieces) return Error(UV_EINVAL);  // 超出块范围（最后一块短）
    if (seen[index] != 0) return Error(UV_EINVAL);        // 同批重复
    seen[index] = 1;
  }

  PieceBatchPlan plan;
  plan.block_offset = span->offset;
  plan.block_length = span->length;
  plan.piece_count_in_block = *block_pieces;
  plan.piece_ids = request.piece_ids;
  return plan;
}

std::uint64_t PieceOffsetInBlock(std::uint32_t global_piece_id) noexcept {
  return static_cast<std::uint64_t>(PieceLayout::IndexInBlock(global_piece_id)) * kPieceSize;
}

// ---------------------------------------------------------------------------
// 删除/隔离命令
// ---------------------------------------------------------------------------

bool DeleteSucceeded(DeleteResult result) noexcept {
  return static_cast<std::uint8_t>(result) <= static_cast<std::uint8_t>(DeleteResult::kAlreadyCorrect);
}

Result<std::vector<std::uint8_t>> EncodeDeleteBlockCommandRequest(
    const DeleteBlockCommandRequest& request) {
  if (request.command_id.empty()) return Error(UV_EINVAL);
  if (IsZeroDigest(request.file_id_sha256) || IsZeroDigest(request.expected_block_sha256) ||
      IsZeroDigest(request.target_bad_hash)) {
    return Error(UV_EINVAL);
  }
  if (request.force_delete > 1) return Error(UV_EINVAL);
  TlvWriter writer(nullptr, ControlLimits());
  writer.digest(0x0001, request.file_id_sha256)
      .u32(0x0002, request.block_id)
      .digest(0x0003, request.expected_block_sha256)
      .digest(0x0004, request.target_bad_hash)
      .str(0x0005, request.command_id);
  if (!request.reason.empty()) writer.str(0x0006, request.reason);
  writer.u64(0x0007, request.issued_at).u64(0x0008, request.expire_at);
  writer.str(0x0009, request.auth_context);
  writer.u8(0x000A, request.force_delete);
  if (!request.source_url.empty()) writer.str(0x000B, request.source_url);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<DeleteBlockCommandRequest> DecodeDeleteBlockCommandRequest(
    std::span<const std::uint8_t> payload) {
  TlvReader reader(payload, ControlLimits());
  DeleteBlockCommandRequest request;
  bool has_command = false;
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
        std::copy(value->begin(), value->end(), request.file_id_sha256.begin());
        break;
      }
      case 0x0002: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        request.block_id = *value;
        break;
      }
      case 0x0003: {
        auto dup = reader.RequireFirst(0x0003);
        if (!dup) return Error(dup.error());
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), request.expected_block_sha256.begin());
        break;
      }
      case 0x0004: {
        auto dup = reader.RequireFirst(0x0004);
        if (!dup) return Error(dup.error());
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), request.target_bad_hash.begin());
        break;
      }
      case 0x0005: {
        auto dup = reader.RequireFirst(0x0005);
        if (!dup) return Error(dup.error());
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.command_id.assign(value->data(), value->size());
        has_command = true;
        break;
      }
      case 0x0006: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.reason.assign(value->data(), value->size());
        break;
      }
      case 0x0007: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.issued_at = *value;
        break;
      }
      case 0x0008: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.expire_at = *value;
        break;
      }
      case 0x0009: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.auth_context.assign(value->data(), value->size());
        break;
      }
      case 0x000A: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        if (*value > 1) return Error(UV_EPROTO);
        request.force_delete = *value;
        break;
      }
      case 0x000B: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.source_url.assign(value->data(), value->size());
        break;
      }
      default:
        break;
    }
  }
  if (!has_command || request.command_id.empty()) return Error(UV_EPROTO);
  if (IsZeroDigest(request.file_id_sha256) || IsZeroDigest(request.expected_block_sha256) ||
      IsZeroDigest(request.target_bad_hash)) {
    return Error(UV_EPROTO);
  }
  return request;
}

Result<std::vector<std::uint8_t>> EncodeDeleteBlockCommandResponse(
    const DeleteBlockCommandResponse& response) {
  if (response.result > static_cast<std::uint8_t>(DeleteResult::kInternalError)) {
    return Error(UV_EINVAL);
  }
  TlvWriter writer(nullptr, ControlLimits());
  writer.str(0x0001, response.command_id)
      .digest(0x0002, response.file_id_sha256)
      .u32(0x0003, response.block_id)
      .u8(0x0004, response.succeeded)
      .u8(0x0005, response.result);
  if (response.before_hash.has_value()) writer.digest(0x0006, *response.before_hash);
  if (!response.message.empty()) writer.str(0x0007, response.message);
  if (response.finished_at.has_value()) writer.u64(0x0008, *response.finished_at);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<DeleteBlockCommandResponse> DecodeDeleteBlockCommandResponse(
    std::span<const std::uint8_t> payload) {
  TlvReader reader(payload, ControlLimits());
  DeleteBlockCommandResponse response;
  bool has_result = false;
  bool has_succeeded = false;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0001: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.command_id.assign(value->data(), value->size());
        break;
      }
      case 0x0002: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), response.file_id_sha256.begin());
        break;
      }
      case 0x0003: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        response.block_id = *value;
        break;
      }
      case 0x0004: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        response.succeeded = *value;
        has_succeeded = true;
        break;
      }
      case 0x0005: {
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        response.result = *value;
        has_result = true;
        break;
      }
      case 0x0006: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        Digest digest{};
        std::copy(value->begin(), value->end(), digest.begin());
        response.before_hash = digest;
        break;
      }
      case 0x0007: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.message.assign(value->data(), value->size());
        break;
      }
      case 0x0008: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.finished_at = *value;
        break;
      }
      default:
        break;
    }
  }
  if (!has_result || !has_succeeded) return Error(UV_EPROTO);
  return response;
}

Result<void> VerifyDeleteSourceUrl(const DeleteBlockCommandRequest& request) {
  if (request.source_url.empty()) return {};
  auto identity = BuildFileId(request.source_url);
  if (!identity) return Error(identity.error());
  if (identity->digest != request.file_id_sha256) return Error(UV_EINVAL);
  return {};
}

DeleteResult DecideDelete(const DeleteBlockCommandRequest& request, const DeleteLocalView& local,
                          bool auth_ok, std::int64_t now_unix) {
  if (!auth_ok) return DeleteResult::kAuthError;
  if (request.expire_at == 0 || now_unix >= static_cast<std::int64_t>(request.expire_at)) {
    return DeleteResult::kExpired;
  }
  if (request.source_url.size() > 0) {
    // SourceUrl 复核放在"本地有没有"之前：身份都对不上，后面看什么都不该执行。
    auto identity = BuildFileId(request.source_url);
    if (!identity) return DeleteResult::kHashMismatch;
    if (identity->digest != request.file_id_sha256) return DeleteResult::kHashMismatch;
  }
  if (!local.block_found) return DeleteResult::kNotFound;
  if (local.local_hash == request.expected_block_sha256) {
    // 本地已经是对的：绝不删，只更新副本状态（由调用方做）。
    return DeleteResult::kAlreadyCorrect;
  }
  if (local.local_hash == request.target_bad_hash) {
    return request.force_delete != 0 ? DeleteResult::kDeleted : DeleteResult::kQuarantined;
  }
  // 既不是正确值也不是命令说的错值：数据在命令下发之后被改过（比如重新部署成功，
  // 但上报的旧 hash 还在路上）。停下报异常，交给人工/下一轮表决。
  return DeleteResult::kHashMismatch;
}

DeleteBlockCommandResponse BuildDeleteResponse(const DeleteBlockCommandRequest& request,
                                               DeleteResult result, const DeleteLocalView& local,
                                               const std::string& message,
                                               std::int64_t now_unix) {
  DeleteBlockCommandResponse response;
  response.command_id = request.command_id;
  response.file_id_sha256 = request.file_id_sha256;
  response.block_id = request.block_id;
  response.result = static_cast<std::uint8_t>(result);
  response.succeeded = DeleteSucceeded(result) ? 1 : 0;
  if (local.block_found) response.before_hash = local.local_hash;
  response.message = message;
  response.finished_at = static_cast<std::uint64_t>(now_unix);
  return response;
}

Result<void> ValidateDeleteResponse(const DeleteBlockCommandResponse& response) {
  if (response.result > static_cast<std::uint8_t>(DeleteResult::kInternalError)) {
    return Error(UV_EPROTO);
  }
  const auto expected = DeleteSucceeded(static_cast<DeleteResult>(response.result)) ? 1 : 0;
  if (response.succeeded != expected) return Error(UV_EPROTO);
  if (response.command_id.empty()) return Error(UV_EPROTO);
  return {};
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp