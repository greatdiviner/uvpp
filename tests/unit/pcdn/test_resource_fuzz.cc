// Deterministic mutation-fuzz smoke tests (T10): every resource-domain decoder must
// reject malformed input with an error code, never crash, hang, or return a value
// that violates the protocol limits. External libFuzzer runs still live outside
// this unit binary; these cases run under the normal + ASan/UBSan builds.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/pcdn/resource/data_plane.h>
#include <uvpp/pcdn/resource/deploy.h>
#include <uvpp/pcdn/resource/query.h>
#include <uvpp/pcdn/resource/redis_index.h>
#include <uvpp/pcdn/resource/resource_protocol.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

using uvpp::pcdn::resource::BlockEntry;
using uvpp::pcdn::resource::BlockRequest;
using uvpp::pcdn::resource::DecodeBlockEntry;
using uvpp::pcdn::resource::DecodeBlockRequest;
using uvpp::pcdn::resource::DecodeBlockResponse;
using uvpp::pcdn::resource::DecodeDeleteBlockCommandRequest;
using uvpp::pcdn::resource::DecodeDeployBlockRequest;
using uvpp::pcdn::resource::DecodeEnvelope;
using uvpp::pcdn::resource::DecodeFileMeta;
using uvpp::pcdn::resource::DecodeNodeListRequest;
using uvpp::pcdn::resource::DecodePieceRequest;
using uvpp::pcdn::resource::DecodePieceResponse;
using uvpp::pcdn::resource::DecodeTicket;
using uvpp::pcdn::resource::DeleteBlockCommandRequest;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::EncodeBlockRequest;
using uvpp::pcdn::resource::EncodeBlockResponse;
using uvpp::pcdn::resource::EncodeDeleteBlockCommandRequest;
using uvpp::pcdn::resource::EncodeDeployBlockRequest;
using uvpp::pcdn::resource::EncodeEnvelope;
using uvpp::pcdn::resource::EncodeNodeListRequest;
using uvpp::pcdn::resource::EncodePieceRequest;
using uvpp::pcdn::resource::EncodePieceResponse;
using uvpp::pcdn::resource::Envelope;
using uvpp::pcdn::resource::FileMeta;
using uvpp::pcdn::resource::MessageType;
using uvpp::pcdn::resource::NodeListRequest;
using uvpp::pcdn::resource::PieceRequest;
using uvpp::pcdn::resource::Status;
using uvpp::pcdn::resource::kMaxMessageBytes;

struct Rng {
  std::uint64_t state;
  std::uint32_t Next() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return static_cast<std::uint32_t>(state);
  }
  std::size_t Below(std::size_t bound) { return bound == 0 ? 0 : Next() % bound; }
};

Digest MakeDigest() {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) digest[i] = static_cast<std::uint8_t>(i * 9 + 1);
  return digest;
}

std::vector<std::uint8_t> Mutate(std::vector<std::uint8_t> bytes, Rng& rng) {
  if (bytes.empty()) {
    bytes.resize(static_cast<std::size_t>(rng.Below(64)));
    for (auto& b : bytes) b = static_cast<std::uint8_t>(rng.Next());
    return bytes;
  }
  const std::uint32_t mode = rng.Next() % 5;
  if (mode == 0) {
    bytes.resize(rng.Below(bytes.size() + 1));
  } else if (mode == 1) {
    bytes[rng.Below(bytes.size())] ^= static_cast<std::uint8_t>(1u << (rng.Next() % 8));
  } else if (mode == 2) {
    bytes[rng.Below(bytes.size())] = static_cast<std::uint8_t>(rng.Next());
  } else if (mode == 3) {
    const std::size_t extra = rng.Below(16);
    for (std::size_t i = 0; i < extra; ++i) {
      bytes.push_back(static_cast<std::uint8_t>(rng.Next()));
    }
  } else {
    const std::size_t count = 1 + rng.Below(4);
    for (std::size_t i = 0; i < count; ++i) {
      bytes[rng.Below(bytes.size())] = 0xFF;
    }
  }
  return bytes;
}

UVPP_TEST(pcdn_fuzz, envelope_decoder_survives_mutation) {
  const std::vector<std::uint8_t> payload = {0x00, 0x01, 0x00, 0x02, 0xAA, 0xBB};
  Envelope envelope;
  envelope.type = MessageType::kBlockRequest;
  envelope.request_id = 0x12345678;
  envelope.payload = payload;
  auto encoded = EncodeEnvelope(envelope);
  CHECK_TRUE(encoded.has_value());

  Rng rng{0xC0FFEE123456789Full};
  for (int i = 0; i < 1500; ++i) {
    auto mutated = Mutate(*encoded, rng);
    auto decoded = DecodeEnvelope(mutated);
    if (decoded.has_value()) {
      CHECK_TRUE(decoded->payload.size() <= kMaxMessageBytes);
    } else {
      CHECK_TRUE(decoded.error() != 0);
    }
  }
}

UVPP_TEST(pcdn_fuzz, domain_decoders_survive_mutation_and_random_bytes) {
  const Digest digest = MakeDigest();

  BlockRequest block_request;
  block_request.file_id = "cdn.example.com/a.bin";
  block_request.block_id = 2;
  block_request.block_sha256 = digest;
  block_request.request_id = 7;
  block_request.ticket = "ticket-bytes";
  auto block_request_bytes = EncodeBlockRequest(block_request);
  CHECK_TRUE(block_request_bytes.has_value());

  PieceRequest piece_request;
  piece_request.file_id = "cdn.example.com/a.bin";
  piece_request.block_id = 2;
  piece_request.piece_ids = {16384, 16385};
  piece_request.request_id = 8;
  piece_request.ticket = "ticket-bytes";
  auto piece_request_bytes = EncodePieceRequest(piece_request);
  CHECK_TRUE(piece_request_bytes.has_value());

  DeleteBlockCommandRequest delete_request;
  delete_request.file_id_sha256 = digest;
  delete_request.block_id = 1;
  delete_request.expected_block_sha256 = digest;
  delete_request.target_bad_hash = digest;
  delete_request.command_id = "cmd-1";
  delete_request.issued_at = 10;
  delete_request.expire_at = 20;
  auto delete_request_bytes = EncodeDeleteBlockCommandRequest(delete_request);
  CHECK_TRUE(delete_request_bytes.has_value());

  uvpp::pcdn::resource::BlockResponse block_response;
  block_response.file_id_sha256 = digest;
  block_response.block_id = 1;
  block_response.block_sha256 = digest;
  block_response.total_size = 64;
  block_response.block_piece_count = 1;
  auto block_response_bytes = EncodeBlockResponse(block_response);
  CHECK_TRUE(block_response_bytes.has_value());

  uvpp::pcdn::resource::PieceResponse piece_response;
  piece_response.file_id_sha256 = digest;
  piece_response.block_id = 1;
  piece_response.request_id = 1;
  piece_response.final_flag = 1;
  auto piece_response_bytes = EncodePieceResponse(piece_response);
  CHECK_TRUE(piece_response_bytes.has_value());

  uvpp::pcdn::resource::DeployBlockRequest deploy_request;
  deploy_request.source_url = "cdn.example.com/a.bin";
  deploy_request.file_id_sha256 = digest;
  deploy_request.block_id = 0;
  deploy_request.total_size = 128;
  auto deploy_bytes = EncodeDeployBlockRequest(deploy_request);
  CHECK_TRUE(deploy_bytes.has_value());

  NodeListRequest node_list_request;
  node_list_request.file_id = "cdn.example.com/a.bin";
  node_list_request.cursor = "0";
  node_list_request.max_blocks = 1;
  auto node_list_bytes = EncodeNodeListRequest(node_list_request);
  CHECK_TRUE(node_list_bytes.has_value());

  Rng rng{0x9E3779B97F4A7C15ull};
  for (int i = 0; i < 600; ++i) {
    auto b1 = Mutate(*block_request_bytes, rng);
    auto d1 = DecodeBlockRequest(b1);
    if (d1.has_value()) CHECK_TRUE(d1->file_id.size() <= (1u << 20));

    auto b2 = Mutate(*piece_request_bytes, rng);
    auto d2 = DecodePieceRequest(b2);
    if (d2.has_value()) CHECK_TRUE(d2->piece_ids.size() <= 128);

    auto b3 = Mutate(*delete_request_bytes, rng);
    auto d3 = DecodeDeleteBlockCommandRequest(b3);
    if (d3.has_value()) CHECK_TRUE(d3->command_id.size() <= (1u << 20));

    auto b4 = Mutate(*block_response_bytes, rng);
    (void)DecodeBlockResponse(b4);

    auto b5 = Mutate(*piece_response_bytes, rng);
    auto d5 = DecodePieceResponse(b5);
    if (d5.has_value()) CHECK_TRUE(d5->pieces.size() <= 128);

    auto b6 = Mutate(*deploy_bytes, rng);
    (void)DecodeDeployBlockRequest(b6);

    auto b7 = Mutate(*node_list_bytes, rng);
    (void)DecodeNodeListRequest(b7);

    auto b8 = Mutate(*delete_request_bytes, rng);
    (void)DecodeTicket(std::string_view(reinterpret_cast<const char*>(b8.data()), b8.size()));

    auto b9 = Mutate(*delete_request_bytes, rng);
    (void)DecodeBlockEntry(b9);
    (void)DecodeFileMeta(b9);
  }

  // 纯随机字节：所有解码器都必须返回错误或安全值，绝不崩。
  for (int i = 0; i < 600; ++i) {
    const std::size_t length = rng.Below(256);
    std::vector<std::uint8_t> random_bytes(length);
    for (auto& byte : random_bytes) byte = static_cast<std::uint8_t>(rng.Next());
    const std::string_view text(reinterpret_cast<const char*>(random_bytes.data()),
                                random_bytes.size());
    (void)DecodeBlockRequest(random_bytes);
    (void)DecodePieceRequest(random_bytes);
    (void)DecodeDeleteBlockCommandRequest(random_bytes);
    (void)DecodeBlockResponse(random_bytes);
    (void)DecodePieceResponse(random_bytes);
    (void)DecodeDeployBlockRequest(random_bytes);
    (void)DecodeNodeListRequest(random_bytes);
    (void)DecodeBlockEntry(random_bytes);
    (void)DecodeFileMeta(random_bytes);
    (void)DecodeTicket(text);
  }
}

}  // namespace