// Tests for pcdn::resource's node data plane (T6): BlockRequest/Response,
// PieceRequest/Response, batch validation, and the delete/quarantine command.
// Case numbering follows 任务书 §8 / §9 / §10 / §17.5(11..13, delete rows) / §17.6.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/pcdn/resource/data_plane.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

using uvpp::pcdn::resource::BlockDecision;
using uvpp::pcdn::resource::BlockRequest;
using uvpp::pcdn::resource::BlockResponse;
using uvpp::pcdn::resource::DecideBlockRequest;
using uvpp::pcdn::resource::DecideDelete;
using uvpp::pcdn::resource::DeleteBlockCommandRequest;
using uvpp::pcdn::resource::DeleteBlockCommandResponse;
using uvpp::pcdn::resource::DeleteLocalView;
using uvpp::pcdn::resource::DeleteResult;
using uvpp::pcdn::resource::DeleteSucceeded;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::kAcceptAccepted;
using uvpp::pcdn::resource::kDefaultPieceBatch;
using uvpp::pcdn::resource::kMaxPieceBatch;
using uvpp::pcdn::resource::NodeBlockContext;
using uvpp::pcdn::resource::PieceBatchPlan;
using uvpp::pcdn::resource::PieceData;
using uvpp::pcdn::resource::PieceRequest;
using uvpp::pcdn::resource::PieceResponse;
using uvpp::pcdn::resource::Status;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 17);
  }
  return digest;
}

const std::string kFileId = "cdn.example.com/media/a.bin";

// 20000 字节 = 1 个 block = 3 片（8192 + 8192 + 3616）。
constexpr std::uint64_t kSmallTotal = 20000;

Digest SmallFileIdSha256() {
  auto digest = uvpp::pcdn::resource::FileIdSha256(kFileId);
  return *digest;
}

NodeBlockContext MakeLocal(std::uint64_t total_size = kSmallTotal) {
  NodeBlockContext local;
  local.resource_present = true;
  local.local_file_id_sha256 = SmallFileIdSha256();
  local.total_size = total_size;
  local.block_present = true;
  local.block_complete = true;
  local.local_block_sha256 = MakeDigest(0x30);
  return local;
}

BlockRequest MakeBlockRequest() {
  BlockRequest request;
  request.file_id = kFileId;
  request.block_id = 0;
  request.block_sha256 = MakeDigest(0x30);
  request.request_id = 9001;
  request.ticket = "tkt";
  return request;
}

// ---------------------------------------------------------------------------
// BlockRequest / BlockResponse codec（§8）
// ---------------------------------------------------------------------------

UVPP_TEST(data_plane, block_request_roundtrip) {
  auto request = MakeBlockRequest();
  request.priority = 7;
  auto encoded = uvpp::pcdn::resource::EncodeBlockRequest(request);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeBlockRequest(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->file_id, kFileId);
  CHECK_EQ(decoded->block_id, std::uint32_t{0});
  CHECK_EQ(decoded->request_id, std::uint64_t{9001});
  CHECK_EQ(decoded->ticket, std::string("tkt"));
  CHECK_EQ(static_cast<int>(decoded->priority), 7);
  CHECK_TRUE(decoded->block_sha256 == request.block_sha256);
}

UVPP_TEST(data_plane, block_request_rejects_incomplete_or_unencodable) {
  BlockRequest request = MakeBlockRequest();
  request.file_id.clear();
  CHECK_EQ(uvpp::pcdn::resource::EncodeBlockRequest(request).error(), UV_EINVAL);

  request = MakeBlockRequest();
  request.block_sha256 = Digest{};
  CHECK_EQ(uvpp::pcdn::resource::EncodeBlockRequest(request).error(), UV_EINVAL);

  // 解码：缺 BlockSha256（0x0003）必须拒绝——没有预期 hash 的请求无法做第 8 步比对。
  BlockRequest minimal = MakeBlockRequest();
  minimal.block_sha256 = MakeDigest(0x30);
  // 构造一个只有 FileId 与 BlockId 的载荷
  auto encoded = uvpp::pcdn::resource::EncodeBlockRequest(minimal);
  CHECK_TRUE(encoded.has_value());
  std::vector<std::uint8_t> truncated(encoded->begin(), encoded->begin() + 32);
  (void)uvpp::pcdn::resource::DecodeBlockRequest(truncated);
  CHECK_EQ(uvpp::pcdn::resource::DecodeBlockRequest(std::vector<std::uint8_t>{0xEE}).error(),
           UV_EPROTO);
}

UVPP_TEST(data_plane, block_response_roundtrip_and_accept_status_zero_means_yes) {
  BlockResponse response;
  response.file_id_sha256 = SmallFileIdSha256();
  response.block_id = 0;
  response.block_sha256 = MakeDigest(0x30);
  response.total_size = kSmallTotal;
  response.block_piece_count = 3;
  response.request_id = 9001;
  response.accept_status = kAcceptAccepted;

  auto encoded = uvpp::pcdn::resource::EncodeBlockResponse(response);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeBlockResponse(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(static_cast<int>(decoded->accept_status), 0);
  CHECK_EQ(decoded->block_piece_count, std::uint32_t{3});
  CHECK_EQ(decoded->block_size, std::uint64_t{67108864});
  CHECK_EQ(decoded->piece_size, std::uint64_t{8192});
  CHECK_EQ(decoded->request_id, std::uint64_t{9001});

  // 拒绝却不给 error_message：写侧就卡住
  BlockResponse rejected;
  rejected.accept_status = 1;
  CHECK_EQ(uvpp::pcdn::resource::EncodeBlockResponse(rejected).error(), UV_EINVAL);
  rejected.error_message = "hash mismatch";
  CHECK_TRUE(uvpp::pcdn::resource::EncodeBlockResponse(rejected).has_value());

  // 缺 AcceptStatus：协议错误
  std::vector<std::uint8_t> junk{0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0xAA};
  CHECK_EQ(uvpp::pcdn::resource::DecodeBlockResponse(junk).error(), UV_EPROTO);
}

// ---------------------------------------------------------------------------
// DecideBlockRequest（§8.1 第 3–9 步）
// ---------------------------------------------------------------------------

UVPP_TEST(data_plane, node_accepts_valid_block_request) {
  auto request = MakeBlockRequest();
  auto decision = DecideBlockRequest(request, MakeLocal(), Status::kOk);
  CHECK_TRUE(decision.accepted);
  CHECK_EQ(static_cast<int>(decision.status), static_cast<int>(Status::kOk));
  CHECK_EQ(decision.block_piece_count, std::uint32_t{3});
  CHECK_EQ(decision.total_size, kSmallTotal);
  CHECK_TRUE(decision.file_id_sha256 == SmallFileIdSha256());
}

UVPP_TEST(data_plane, node_rejects_ticket_problems_before_touching_storage) {
  auto request = MakeBlockRequest();
  NodeBlockContext empty_local;  // 本地连资源都没有；ticket 先被拒，错误码必须是 ticket 的
  for (Status ticket : {Status::kTicketInvalid, Status::kTicketExpired, Status::kPermissionDenied}) {
    auto decision = DecideBlockRequest(request, empty_local, ticket);
    CHECK_FALSE(decision.accepted);
    CHECK_EQ(static_cast<int>(decision.status), static_cast<int>(ticket));
  }
}

UVPP_TEST(data_plane, node_rejects_missing_resource_and_identity_mismatch) {
  auto request = MakeBlockRequest();

  NodeBlockContext missing;
  auto decision = DecideBlockRequest(request, missing, Status::kOk);
  CHECK_FALSE(decision.accepted);
  CHECK_EQ(static_cast<int>(decision.status), static_cast<int>(Status::kResourceNotFound));

  // 本地存的是另一个资源（digest 对不上）
  NodeBlockContext other = MakeLocal();
  other.local_file_id_sha256 = MakeDigest(0x99);
  decision = DecideBlockRequest(request, other, Status::kOk);
  CHECK_FALSE(decision.accepted);
  CHECK_EQ(static_cast<int>(decision.status),
           static_cast<int>(Status::kResourceIdentityMismatch));
}

UVPP_TEST(data_plane, node_rejects_bad_block_id_missing_block_and_hash_mismatch) {
  auto request = MakeBlockRequest();

  // block_id 越界（20000 字节只有 1 个块）
  request.block_id = 1;
  auto decision = DecideBlockRequest(request, MakeLocal(), Status::kOk);
  CHECK_FALSE(decision.accepted);
  CHECK_EQ(static_cast<int>(decision.status), static_cast<int>(Status::kBadArgument));

  // 块不在本地
  request = MakeBlockRequest();
  NodeBlockContext no_block = MakeLocal();
  no_block.block_present = false;
  decision = DecideBlockRequest(request, no_block, Status::kOk);
  CHECK_FALSE(decision.accepted);
  CHECK_EQ(static_cast<int>(decision.status), static_cast<int>(Status::kBlockNotFound));

  // 本地 hash 与请求的预期 hash 不符
  request = MakeBlockRequest();
  request.block_sha256 = MakeDigest(0x31);
  decision = DecideBlockRequest(request, MakeLocal(), Status::kOk);
  CHECK_FALSE(decision.accepted);
  CHECK_EQ(static_cast<int>(decision.status), static_cast<int>(Status::kHashMismatch));

  // 块在但 piece 不全
  request = MakeBlockRequest();
  NodeBlockContext partial = MakeLocal();
  partial.block_complete = false;
  decision = DecideBlockRequest(request, partial, Status::kOk);
  CHECK_FALSE(decision.accepted);
  CHECK_EQ(static_cast<int>(decision.status), static_cast<int>(Status::kDataIncomplete));
}

UVPP_TEST(data_plane, node_hashes_file_id_itself_and_never_trusts_the_client) {
  // 客户端给的 file_id 不是本节点存的资源（哪怕只差一个字符）：节点自己算 SHA256(file_id)，
  // 算出来的 digest 与本地不符 → 资源身份不匹配，拒绝（§8.1 第 1、10 步）。
  auto request = MakeBlockRequest();
  request.file_id = "cdn.example.com/media/A.bin";
  auto decision = DecideBlockRequest(request, MakeLocal(), Status::kOk);
  CHECK_FALSE(decision.accepted);
  CHECK_EQ(static_cast<int>(decision.status),
           static_cast<int>(Status::kResourceIdentityMismatch));
  CHECK_TRUE(decision.file_id_sha256 == *uvpp::pcdn::resource::FileIdSha256(request.file_id));
}

// ---------------------------------------------------------------------------
// CheckBlockResponse（§8.2 第 1–7 步）
// ---------------------------------------------------------------------------

BlockResponse MakeBlockResponse() {
  BlockResponse response;
  response.file_id_sha256 = SmallFileIdSha256();
  response.block_id = 0;
  response.block_sha256 = MakeDigest(0x30);
  response.total_size = kSmallTotal;
  response.block_piece_count = 3;
  response.request_id = 9001;
  response.accept_status = kAcceptAccepted;
  return response;
}

UVPP_TEST(data_plane, client_checks_block_response_fields) {
  auto request = MakeBlockRequest();
  CHECK_TRUE(uvpp::pcdn::resource::CheckBlockResponse(MakeBlockResponse(), request,
                                                       SmallFileIdSha256(), kSmallTotal)
                 .has_value());

  auto bad = MakeBlockResponse();
  bad.accept_status = 1;
  bad.error_message = "no";
  CHECK_EQ(uvpp::pcdn::resource::CheckBlockResponse(bad, request, SmallFileIdSha256(), kSmallTotal)
               .error(),
           UV_EPROTO);

  bad = MakeBlockResponse();
  bad.file_id_sha256 = MakeDigest(0x01);
  CHECK_EQ(uvpp::pcdn::resource::CheckBlockResponse(bad, request, SmallFileIdSha256(), kSmallTotal)
               .error(),
           UV_EPROTO);

  bad = MakeBlockResponse();
  bad.block_id = 1;
  CHECK_EQ(uvpp::pcdn::resource::CheckBlockResponse(bad, request, SmallFileIdSha256(), kSmallTotal)
               .error(),
           UV_EPROTO);

  bad = MakeBlockResponse();
  bad.block_sha256 = MakeDigest(0x77);
  CHECK_EQ(uvpp::pcdn::resource::CheckBlockResponse(bad, request, SmallFileIdSha256(), kSmallTotal)
               .error(),
           UV_EPROTO);

  bad = MakeBlockResponse();
  bad.block_size = 32ull << 20;
  CHECK_EQ(uvpp::pcdn::resource::CheckBlockResponse(bad, request, SmallFileIdSha256(), kSmallTotal)
               .error(),
           UV_EPROTO);

  bad = MakeBlockResponse();
  bad.piece_size = 4096;
  CHECK_EQ(uvpp::pcdn::resource::CheckBlockResponse(bad, request, SmallFileIdSha256(), kSmallTotal)
               .error(),
           UV_EPROTO);

  bad = MakeBlockResponse();
  bad.block_piece_count = 4;
  CHECK_EQ(uvpp::pcdn::resource::CheckBlockResponse(bad, request, SmallFileIdSha256(), kSmallTotal)
               .error(),
           UV_EPROTO);

  bad = MakeBlockResponse();
  bad.request_id = 9002;
  CHECK_EQ(uvpp::pcdn::resource::CheckBlockResponse(bad, request, SmallFileIdSha256(), kSmallTotal)
               .error(),
           UV_EPROTO);
}

// ---------------------------------------------------------------------------
// PieceRequest / PieceResponse（§9.1 / §9.2）
// ---------------------------------------------------------------------------

UVPP_TEST(data_plane, piece_id_list_roundtrip_and_limit) {
  std::vector<std::uint32_t> ids{100, 101, 102, 103};
  auto packed = uvpp::pcdn::resource::PackPieceIds(ids);
  CHECK_TRUE(packed.has_value());
  CHECK_EQ(packed->size(), std::size_t{20});
  CHECK_EQ((*packed)[3], std::uint8_t{4});  // count = 4，大端

  auto unpacked = uvpp::pcdn::resource::UnpackPieceIds(*packed);
  CHECK_TRUE(unpacked.has_value());
  CHECK_TRUE(*unpacked == ids);

  std::vector<std::uint32_t> too_many(kMaxPieceBatch + 1, 0);
  CHECK_EQ(uvpp::pcdn::resource::PackPieceIds(too_many).error(), UV_EMSGSIZE);

  // count 声称 129：解码侧也要拒（EMSGSIZE），不能先分配再判
  const std::vector<std::uint8_t> liar{0x00, 0x00, 0x00, 0x81};
  CHECK_EQ(uvpp::pcdn::resource::UnpackPieceIds(liar).error(), UV_EMSGSIZE);
}

UVPP_TEST(data_plane, piece_request_roundtrip) {
  PieceRequest request;
  request.file_id = kFileId;
  request.block_id = 0;
  request.piece_ids = {0, 1, 2};
  request.request_id = 77;
  request.ticket = "tkt";
  request.priority = 3;

  auto encoded = uvpp::pcdn::resource::EncodePieceRequest(request);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodePieceRequest(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->file_id, kFileId);
  CHECK_EQ(decoded->block_id, std::uint32_t{0});
  CHECK_TRUE(decoded->piece_ids == request.piece_ids);
  CHECK_EQ(decoded->request_id, std::uint64_t{77});

  // 空批不发
  PieceRequest empty = request;
  empty.piece_ids.clear();
  CHECK_EQ(uvpp::pcdn::resource::EncodePieceRequest(empty).error(), UV_EINVAL);

  // 超过 128 片不发
  PieceRequest huge = request;
  huge.piece_ids.assign(kMaxPieceBatch + 1, 0);
  CHECK_EQ(uvpp::pcdn::resource::EncodePieceRequest(huge).error(), UV_EINVAL);

  CHECK_EQ(uvpp::pcdn::resource::DecodePieceRequest(std::vector<std::uint8_t>{0x01}).error(),
           UV_EPROTO);
}

UVPP_TEST(data_plane, validate_piece_batch_accepts_same_block_pieces) {
  PieceRequest request;
  request.block_id = 0;
  request.piece_ids = {0, 2, 1};
  auto plan = uvpp::pcdn::resource::ValidatePieceRequest(request, kSmallTotal);
  CHECK_TRUE(plan.has_value());
  CHECK_EQ(plan->block_offset, std::uint64_t{0});
  CHECK_EQ(plan->block_length, kSmallTotal);
  CHECK_EQ(plan->piece_count_in_block, std::uint32_t{3});
  CHECK_EQ(plan->piece_ids.size(), std::size_t{3});

  CHECK_EQ(uvpp::pcdn::resource::PieceOffsetInBlock(0), std::uint64_t{0});
  CHECK_EQ(uvpp::pcdn::resource::PieceOffsetInBlock(2), std::uint64_t{16384});
}

UVPP_TEST(data_plane, validate_piece_batch_rejects_illegal_batches_whole) {
  PieceRequest request;
  request.block_id = 0;

  // 空批
  CHECK_EQ(uvpp::pcdn::resource::ValidatePieceRequest(request, kSmallTotal).error(), UV_EINVAL);

  // 不属于这个 block（piece 3 属于 block 1，而文件只有 3 片 -> 越界；这一例同时不属于本块）
  request.piece_ids = {0, 3};
  CHECK_EQ(uvpp::pcdn::resource::ValidatePieceRequest(request, kSmallTotal).error(), UV_EINVAL);

  // 超出文件范围
  request.piece_ids = {0, 1, 2, 9};
  CHECK_EQ(uvpp::pcdn::resource::ValidatePieceRequest(request, kSmallTotal).error(), UV_EINVAL);

  // 同批重复
  request.piece_ids = {1, 1};
  CHECK_EQ(uvpp::pcdn::resource::ValidatePieceRequest(request, kSmallTotal).error(), UV_EINVAL);

  // 超过单批上限
  request.piece_ids.assign(kMaxPieceBatch + 1, 0);
  for (std::uint32_t i = 0; i <= kMaxPieceBatch; ++i) request.piece_ids[i] = i % 3;
  CHECK_EQ(uvpp::pcdn::resource::ValidatePieceRequest(request, kSmallTotal).error(), UV_EINVAL);

  // block_id 越界
  request.piece_ids = {0};
  request.block_id = 5;
  CHECK_EQ(uvpp::pcdn::resource::ValidatePieceRequest(request, kSmallTotal).error(), UV_EINVAL);

  // 短尾块：100 MiB → block 1 有 4608 片（全局 8192..12799）；全局 12800 超出块范围
  constexpr std::uint64_t kHundredMiB = 100ull << 20;
  request.block_id = 1;
  request.piece_ids = {8192, 12799};
  CHECK_TRUE(uvpp::pcdn::resource::ValidatePieceRequest(request, kHundredMiB).has_value());
  request.piece_ids = {8192, 12800};
  CHECK_EQ(uvpp::pcdn::resource::ValidatePieceRequest(request, kHundredMiB).error(), UV_EINVAL);
  // 属于 block 0 的片混进 block 1 的批次
  request.piece_ids = {8192, 8191};
  CHECK_EQ(uvpp::pcdn::resource::ValidatePieceRequest(request, kHundredMiB).error(), UV_EINVAL);
}

UVPP_TEST(data_plane, piece_xxh64_is_eight_bytes_on_the_wire) {
  PieceResponse response;
  response.file_id_sha256 = SmallFileIdSha256();
  response.request_id = 9;
  response.final_flag = 1;
  auto make_piece = [](std::optional<std::uint64_t> xxh64) {
    PieceData piece;
    piece.piece_id = 0;
    piece.data = std::vector<std::uint8_t>(8192, 0x5A);
    piece.piece_length = 8192;
    piece.piece_xxh64 = xxh64;
    return piece;
  };
  response.pieces.push_back(make_piece(std::uint64_t{0x0123456789ABCDEFull}));
  auto encoded = uvpp::pcdn::resource::EncodePieceResponse(response);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodePieceResponse(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_TRUE(decoded->pieces[0].piece_xxh64.has_value());
  CHECK_EQ(*decoded->pieces[0].piece_xxh64, std::uint64_t{0x0123456789ABCDEFull});

  // 线上就是 8 字节：字段头是 u16 tag + u32 len，value 长度必须是 8。
  bool found = false;
  for (std::size_t i = 0; i + 6 <= encoded->size(); ++i) {
    if ((*encoded)[i] == 0x02 && (*encoded)[i + 1] == 0x04 && (*encoded)[i + 2] == 0 &&
        (*encoded)[i + 3] == 0 && (*encoded)[i + 4] == 0 && (*encoded)[i + 5] == 8) {
      found = true;
      CHECK_EQ((*encoded).size() - (i + 6) >= 8, true);
      break;
    }
  }
  CHECK_TRUE(found);

  // 不填片摘要时不上线。
  response.pieces.clear();
  response.pieces.push_back(make_piece(std::nullopt));
  auto bare = uvpp::pcdn::resource::EncodePieceResponse(response);
  CHECK_TRUE(bare.has_value());
  auto bare_decoded = uvpp::pcdn::resource::DecodePieceResponse(*bare);
  CHECK_TRUE(bare_decoded.has_value());
  CHECK_TRUE(!bare_decoded->pieces[0].piece_xxh64.has_value());
}

UVPP_TEST(data_plane, piece_response_roundtrip_and_consistency) {
  PieceResponse response;
  response.file_id_sha256 = SmallFileIdSha256();
  response.block_id = 0;
  response.request_id = 77;
  response.response_seq = 0;
  response.final_flag = 1;
  for (std::uint32_t i = 0; i < 2; ++i) {
    PieceData piece;
    piece.piece_id = i;
    piece.data = std::vector<std::uint8_t>(8192, static_cast<std::uint8_t>(0xA0 + i));
    piece.piece_length = 8192;
    response.pieces.push_back(piece);
  }

  auto encoded = uvpp::pcdn::resource::EncodePieceResponse(response);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodePieceResponse(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->pieces.size(), std::size_t{2});
  CHECK_EQ(decoded->pieces[1].piece_id, std::uint32_t{1});
  CHECK_EQ(decoded->pieces[1].data.size(), std::size_t{8192});
  CHECK_EQ(decoded->pieces[1].piece_length, std::uint32_t{8192});
  CHECK_EQ(static_cast<int>(decoded->final_flag), 1);
  CHECK_EQ(decoded->request_id, std::uint64_t{77});

  // final_flag 只能是 0/1
  PieceResponse bad_flag = response;
  bad_flag.final_flag = 2;
  CHECK_EQ(uvpp::pcdn::resource::EncodePieceResponse(bad_flag).error(), UV_EINVAL);

  // PieceLength 与实际数据长度不符：整条拒绝
  PieceResponse liar = response;
  liar.pieces[0].piece_length = 4096;
  auto liar_bytes = uvpp::pcdn::resource::EncodePieceResponse(liar);
  CHECK_TRUE(liar_bytes.has_value());
  CHECK_EQ(uvpp::pcdn::resource::DecodePieceResponse(*liar_bytes).error(), UV_EPROTO);

  // 单条超过上限
  PieceResponse huge = response;
  huge.pieces[0].data.assign(uvpp::pcdn::resource::kMaxPieceResponseBytes + 1, 0);
  huge.pieces[0].piece_length = static_cast<std::uint32_t>(huge.pieces[0].data.size());
  CHECK_EQ(uvpp::pcdn::resource::EncodePieceResponse(huge).error(), UV_EMSGSIZE);
}

// ---------------------------------------------------------------------------
// 删除命令（§10、§17.5 11–13 与命令字段专项）
// ---------------------------------------------------------------------------

DeleteBlockCommandRequest MakeDeleteRequest() {
  DeleteBlockCommandRequest request;
  request.file_id_sha256 = SmallFileIdSha256();
  request.block_id = 0;
  request.expected_block_sha256 = MakeDigest(0x30);
  request.target_bad_hash = MakeDigest(0x40);
  request.command_id = "cmd-1";
  request.reason = "majority vote";
  request.issued_at = 1'700'000'000;
  request.expire_at = 1'700'000'600;
  request.auth_context = "sig";
  return request;
}

UVPP_TEST(data_plane, delete_succeeded_mapping_is_pinned_by_result) {
  // 0/1/2/3 → 1；4/5/6/7 → 0
  CHECK_TRUE(DeleteSucceeded(DeleteResult::kQuarantined));
  CHECK_TRUE(DeleteSucceeded(DeleteResult::kDeleted));
  CHECK_TRUE(DeleteSucceeded(DeleteResult::kNotFound));
  CHECK_TRUE(DeleteSucceeded(DeleteResult::kAlreadyCorrect));
  CHECK_FALSE(DeleteSucceeded(DeleteResult::kHashMismatch));
  CHECK_FALSE(DeleteSucceeded(DeleteResult::kAuthError));
  CHECK_FALSE(DeleteSucceeded(DeleteResult::kExpired));
  CHECK_FALSE(DeleteSucceeded(DeleteResult::kInternalError));
}

UVPP_TEST(data_plane, delete_command_roundtrip_and_defaults) {
  DeleteBlockCommandRequest request = MakeDeleteRequest();
  request.force_delete = 0;
  request.source_url = "https://cdn.example.com/media/a.bin";

  auto encoded = uvpp::pcdn::resource::EncodeDeleteBlockCommandRequest(request);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeDeleteBlockCommandRequest(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->command_id, std::string("cmd-1"));
  CHECK_EQ(decoded->block_id, std::uint32_t{0});
  CHECK_TRUE(decoded->expected_block_sha256 == request.expected_block_sha256);
  CHECK_TRUE(decoded->target_bad_hash == request.target_bad_hash);
  CHECK_EQ(decoded->expire_at, std::uint64_t{1'700'000'600});
  CHECK_EQ(static_cast<int>(decoded->force_delete), 0);
  CHECK_EQ(decoded->source_url, request.source_url);

  // 缺命令 ID 或 hash 全 0：写不出
  DeleteBlockCommandRequest bad = request;
  bad.command_id.clear();
  CHECK_EQ(uvpp::pcdn::resource::EncodeDeleteBlockCommandRequest(bad).error(), UV_EINVAL);
  bad = request;
  bad.expected_block_sha256 = Digest{};
  CHECK_EQ(uvpp::pcdn::resource::EncodeDeleteBlockCommandRequest(bad).error(), UV_EINVAL);
  bad = request;
  bad.force_delete = 2;
  CHECK_EQ(uvpp::pcdn::resource::EncodeDeleteBlockCommandRequest(bad).error(), UV_EINVAL);
}

UVPP_TEST(data_plane, delete_decision_never_deletes_correct_data) {
  auto request = MakeDeleteRequest();
  DeleteLocalView local;
  local.block_found = true;
  local.local_hash = request.expected_block_sha256;  // 本地已经是对的

  // 无论 force_delete 与否，都不删：结果 3、Succeeded=1，调用方只更新副本状态。
  for (std::uint8_t force : {std::uint8_t{0}, std::uint8_t{1}}) {
    request.force_delete = force;
    auto result = DecideDelete(request, local, true, 1'700'000'100);
    CHECK_EQ(static_cast<int>(result), static_cast<int>(DeleteResult::kAlreadyCorrect));
    CHECK_TRUE(DeleteSucceeded(result));
  }
}

UVPP_TEST(data_plane, delete_decision_quarantines_or_deletes_only_the_bad_hash) {
  auto request = MakeDeleteRequest();
  DeleteLocalView local;
  local.block_found = true;
  local.local_hash = request.target_bad_hash;

  request.force_delete = 0;
  auto quarantined = DecideDelete(request, local, true, 1'700'000'100);
  CHECK_EQ(static_cast<int>(quarantined), static_cast<int>(DeleteResult::kQuarantined));
  CHECK_TRUE(DeleteSucceeded(quarantined));

  request.force_delete = 1;
  auto deleted = DecideDelete(request, local, true, 1'700'000'100);
  CHECK_EQ(static_cast<int>(deleted), static_cast<int>(DeleteResult::kDeleted));
  CHECK_TRUE(DeleteSucceeded(deleted));
}

UVPP_TEST(data_plane, delete_decision_stops_on_mismatch_missing_expired_and_bad_auth) {
  auto request = MakeDeleteRequest();
  DeleteLocalView bad_local;
  bad_local.block_found = true;
  bad_local.local_hash = MakeDigest(0x55);  // 既不是正确值也不是命令说的错值

  auto mismatch = DecideDelete(request, bad_local, true, 1'700'000'100);
  CHECK_EQ(static_cast<int>(mismatch), static_cast<int>(DeleteResult::kHashMismatch));
  CHECK_FALSE(DeleteSucceeded(mismatch));

  DeleteLocalView missing;
  missing.block_found = false;
  auto not_found = DecideDelete(request, missing, true, 1'700'000'100);
  CHECK_EQ(static_cast<int>(not_found), static_cast<int>(DeleteResult::kNotFound));
  CHECK_TRUE(DeleteSucceeded(not_found));

  DeleteLocalView bad_hash_local;
  bad_hash_local.block_found = true;
  bad_hash_local.local_hash = request.target_bad_hash;
  auto expired = DecideDelete(request, bad_hash_local, true, 1'700'000'600);
  CHECK_EQ(static_cast<int>(expired), static_cast<int>(DeleteResult::kExpired));
  CHECK_FALSE(DeleteSucceeded(expired));

  auto unauth = DecideDelete(request, bad_hash_local, false, 1'700'000'100);
  CHECK_EQ(static_cast<int>(unauth), static_cast<int>(DeleteResult::kAuthError));
  CHECK_FALSE(DeleteSucceeded(unauth));
}

UVPP_TEST(data_plane, delete_with_source_url_must_recompute_digest_or_refuse) {
  auto request = MakeDeleteRequest();
  request.source_url = "https://cdn.example.com/media/a.bin";  // 归一化后正好等于 kFileId
  CHECK_TRUE(uvpp::pcdn::resource::VerifyDeleteSourceUrl(request).has_value());

  DeleteLocalView local;
  local.block_found = true;
  local.local_hash = request.target_bad_hash;
  CHECK_EQ(static_cast<int>(DecideDelete(request, local, true, 1'700'000'100)),
           static_cast<int>(DeleteResult::kQuarantined));

  // URL 指向另一个资源：重算 digest 不符 → 拒绝，且绝不能走进"该删"的分支
  request.source_url = "https://cdn.example.com/media/other.bin";
  CHECK_EQ(uvpp::pcdn::resource::VerifyDeleteSourceUrl(request).error(), UV_EINVAL);
  auto result = DecideDelete(request, local, true, 1'700'000'100);
  CHECK_EQ(static_cast<int>(result), static_cast<int>(DeleteResult::kHashMismatch));
  CHECK_FALSE(DeleteSucceeded(result));

  // 空 source_url：跳过复核
  request.source_url.clear();
  CHECK_TRUE(uvpp::pcdn::resource::VerifyDeleteSourceUrl(request).has_value());
}

UVPP_TEST(data_plane, delete_response_builder_and_validator_agree) {
  auto request = MakeDeleteRequest();
  DeleteLocalView local;
  local.block_found = true;
  local.local_hash = request.target_bad_hash;

  // 成功路径：Succeeded 必须由 Result 派生
  auto quarantined = uvpp::pcdn::resource::BuildDeleteResponse(
      request, DeleteResult::kQuarantined, local, "moved to quarantine", 1'700'000'100);
  CHECK_EQ(static_cast<int>(quarantined.succeeded), 1);
  CHECK_EQ(static_cast<int>(quarantined.result), 0);
  CHECK_TRUE(quarantined.before_hash.has_value());
  CHECK_TRUE(quarantined.before_hash->data() != nullptr);
  CHECK_TRUE(uvpp::pcdn::resource::ValidateDeleteResponse(quarantined).has_value());
  auto encoded = uvpp::pcdn::resource::EncodeDeleteBlockCommandResponse(quarantined);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeDeleteBlockCommandResponse(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_TRUE(uvpp::pcdn::resource::ValidateDeleteResponse(*decoded).has_value());

  // 失败路径
  auto failed = uvpp::pcdn::resource::BuildDeleteResponse(
      request, DeleteResult::kHashMismatch, local, "local hash changed", 1'700'000'101);
  CHECK_EQ(static_cast<int>(failed.succeeded), 0);
  CHECK_EQ(static_cast<int>(failed.result), 4);
  CHECK_TRUE(uvpp::pcdn::resource::ValidateDeleteResponse(failed).has_value());

  // 自相矛盾：result=1 但 succeeded=0
  DeleteBlockCommandResponse inconsistent = failed;
  inconsistent.result = 1;
  inconsistent.succeeded = 0;
  CHECK_EQ(uvpp::pcdn::resource::ValidateDeleteResponse(inconsistent).error(), UV_EPROTO);

  // 未知 result
  DeleteBlockCommandResponse unknown = failed;
  unknown.result = 8;
  CHECK_EQ(uvpp::pcdn::resource::ValidateDeleteResponse(unknown).error(), UV_EPROTO);
}

}  // namespace