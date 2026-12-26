// Tests for pcdn::resource's wire layer: the fixed 20-byte envelope and the
// Tag-u16/Length-u32 TLV field codec.
//
// These are pure functions over byte strings: no loop, no coroutines, no I/O.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/pcdn/resource/resource_codec.h>
#include <uvpp/pcdn/resource/resource_protocol.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using uvpp::pcdn::resource::DecodeEnvelope;
using uvpp::pcdn::resource::EncodeEnvelope;
using uvpp::pcdn::resource::Envelope;
using uvpp::pcdn::resource::IsKnownMessageType;
using uvpp::pcdn::resource::kEnvelopeHeaderBytes;
using uvpp::pcdn::resource::kMagic;
using uvpp::pcdn::resource::kMaxMessageBytes;
using uvpp::pcdn::resource::kVersion;
using uvpp::pcdn::resource::Limits;
using uvpp::pcdn::resource::MessageType;
using uvpp::pcdn::resource::PeekHeader;
using uvpp::pcdn::resource::Status;
using uvpp::pcdn::resource::TlvLimits;
using uvpp::pcdn::resource::TlvReader;
using uvpp::pcdn::resource::TlvWriter;

std::vector<std::uint8_t> Payload(std::initializer_list<std::uint8_t> bytes) {
  return std::vector<std::uint8_t>(bytes);
}

/// 构造一条合法消息，供"截断任意前缀都不崩"的用例复用。
std::vector<std::uint8_t> Sample() {
  TlvWriter body;
  body.u32(0x0002, 7).str(0x0001, "https://cdn.example.com/a.bin");
  const auto payload = body.take();
  Envelope envelope;
  envelope.type = MessageType::kBlockRequest;
  envelope.request_id = 0x0102030405060708ull;
  envelope.payload = payload;
  auto encoded = EncodeEnvelope(envelope);
  return encoded ? *encoded : std::vector<std::uint8_t>{};
}

}  // namespace

UVPP_TEST(resource_protocol, envelope_is_exactly_20_byte_header_plus_payload) {
  const auto payload = Payload({0xAA, 0xBB});
  Envelope envelope;
  envelope.type = MessageType::kPieceResponse;
  envelope.request_id = 0x1122334455667788ull;
  envelope.status = Status::kHashMismatch;
  envelope.payload = payload;

  auto encoded = EncodeEnvelope(envelope);
  CHECK_TRUE(encoded.has_value());
  const auto& bytes = *encoded;
  CHECK_EQ(bytes.size(), kEnvelopeHeaderBytes + payload.size());

  // 逐字节对照线上布局：大端，字段顺序不能靠"结构体可能对"来保证。
  CHECK_EQ(bytes[0], static_cast<std::uint8_t>(kMagic >> 8));
  CHECK_EQ(bytes[1], static_cast<std::uint8_t>(kMagic & 0xFF));
  CHECK_EQ(bytes[2], kVersion);
  CHECK_EQ(bytes[3], static_cast<std::uint8_t>(0));
  CHECK_EQ(bytes[4], static_cast<std::uint8_t>(0x00));  // 0x0051 高位
  CHECK_EQ(bytes[5], static_cast<std::uint8_t>(0x51));
  CHECK_EQ(bytes[6], static_cast<std::uint8_t>(0x11));
  CHECK_EQ(bytes[13], static_cast<std::uint8_t>(0x88));
  CHECK_EQ(bytes[14], static_cast<std::uint8_t>(0x00));
  CHECK_EQ(bytes[15], static_cast<std::uint8_t>(0x08));  // HashMismatch = 8
  CHECK_EQ(bytes[16], static_cast<std::uint8_t>(0x00));
  CHECK_EQ(bytes[19], static_cast<std::uint8_t>(0x02));  // payload_length = 2
}

UVPP_TEST(resource_protocol, envelope_round_trip_preserves_every_field) {
  const auto payload = Payload({1, 2, 3, 4, 5});
  Envelope in;
  in.type = MessageType::kDeployBlockRequest;
  in.request_id = 0xDEADBEEFCAFEBABEull;
  in.status = Status::kOk;
  in.payload = payload;

  auto encoded = EncodeEnvelope(in);
  CHECK_TRUE(encoded.has_value());
  auto out = DecodeEnvelope(*encoded);
  CHECK_TRUE(out.has_value());
  CHECK_EQ(static_cast<std::uint16_t>(out->type),
           static_cast<std::uint16_t>(MessageType::kDeployBlockRequest));
  CHECK_EQ(out->request_id, in.request_id);
  CHECK_EQ(static_cast<std::uint16_t>(out->status), static_cast<std::uint16_t>(Status::kOk));
  CHECK_EQ(out->payload.size(), payload.size());
  CHECK_EQ(out->payload[4], static_cast<std::uint8_t>(5));
  // 零拷贝：payload 指向输入缓冲内部。
  CHECK_TRUE(out->payload.data() == encoded->data() + kEnvelopeHeaderBytes);
}

UVPP_TEST(resource_protocol, short_header_is_rejected_as_protocol_error) {
  std::vector<std::uint8_t> bytes(kEnvelopeHeaderBytes - 1, 0x55);
  auto decoded = DecodeEnvelope(bytes);
  CHECK_FALSE(decoded.has_value());
  CHECK_EQ(decoded.error(), UV_EPROTO);
}

UVPP_TEST(resource_protocol, bad_magic_is_rejected) {
  auto bytes = Sample();
  bytes[1] = 0x51;
  auto decoded = DecodeEnvelope(bytes);
  CHECK_FALSE(decoded.has_value());
  CHECK_EQ(decoded.error(), UV_EPROTO);
}

UVPP_TEST(resource_protocol, unsupported_version_fails_but_header_is_peekable) {
  auto bytes = Sample();
  bytes[2] = 2;

  auto decoded = DecodeEnvelope(bytes);
  CHECK_FALSE(decoded.has_value());
  CHECK_EQ(decoded.error(), UV_ENOTSUP);

  // 关键点：服务端要能回一条同版本的 kUnsupported，而不是静默断连。
  auto header = PeekHeader(bytes);
  CHECK_TRUE(header.has_value());
  CHECK_EQ(header->version, static_cast<std::uint8_t>(2));
  CHECK_EQ(static_cast<std::uint16_t>(header->type),
           static_cast<std::uint16_t>(MessageType::kBlockRequest));
  CHECK_EQ(header->request_id, 0x0102030405060708ull);
}

UVPP_TEST(resource_protocol, non_zero_flags_are_rejected) {
  auto bytes = Sample();
  bytes[3] = 0x01;
  auto decoded = DecodeEnvelope(bytes);
  CHECK_FALSE(decoded.has_value());
  CHECK_EQ(decoded.error(), UV_EPROTO);
}

UVPP_TEST(resource_protocol, declared_length_must_match_remaining_exactly) {
  auto bytes = Sample();

  auto short_by_one = bytes;
  short_by_one.pop_back();
  auto truncated = DecodeEnvelope(short_by_one);
  CHECK_FALSE(truncated.has_value());
  CHECK_EQ(truncated.error(), UV_EPROTO);

  auto long_by_one = bytes;
  long_by_one.push_back(0x00);
  auto trailing = DecodeEnvelope(long_by_one);
  CHECK_FALSE(trailing.has_value());
  CHECK_EQ(trailing.error(), UV_EPROTO);
}

UVPP_TEST(resource_protocol, oversize_message_is_rejected_as_msgsize) {
  auto bytes = Sample();
  Limits limits;
  limits.max_message_bytes = static_cast<std::uint32_t>(bytes.size() - 1);
  auto decoded = DecodeEnvelope(bytes, limits);
  CHECK_FALSE(decoded.has_value());
  CHECK_EQ(decoded.error(), UV_EMSGSIZE);
}

UVPP_TEST(resource_protocol, payload_over_four_mib_is_refused_on_encode) {
  std::vector<std::uint8_t> huge(kMaxMessageBytes - kEnvelopeHeaderBytes + 1, 0x00);
  Envelope envelope;
  envelope.payload = huge;
  auto encoded = EncodeEnvelope(envelope);
  CHECK_FALSE(encoded.has_value());
  CHECK_EQ(encoded.error(), UV_EMSGSIZE);
}

UVPP_TEST(resource_protocol, unknown_message_type_decodes_and_is_flagged) {
  auto bytes = Sample();
  bytes[4] = 0x00;
  bytes[5] = 0x77;  // 未分配类型
  auto decoded = DecodeEnvelope(bytes);
  CHECK_TRUE(decoded.has_value());
  CHECK_FALSE(IsKnownMessageType(static_cast<std::uint16_t>(decoded->type)));
  CHECK_TRUE(IsKnownMessageType(
      static_cast<std::uint16_t>(MessageType::kDeleteBlockCommandResponse)));
}

UVPP_TEST(resource_codec, all_scalar_and_blob_fields_round_trip) {
  const std::uint8_t digest[32] = {
      0x00, 0x3A, 0x0A, 0x0D, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
      13,   14,   15,   16,   17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28};

  TlvWriter body;
  body.u8(0x0001, 0x7F)
      .u16(0x0002, 0xBEEF)
      .u32(0x0003, 0xDEADBEEF)
      .u64(0x0004, 0x0123456789ABCDEFull)
      .str(0x0005, "https://例子.example/a b.bin")
      .bytes(0x0006, std::span<const std::uint8_t>(digest, 3))
      .digest(0x0007, std::span<const std::uint8_t>(digest, 32));
  CHECK_TRUE(body.ok());
  const auto bytes = body.take();

  TlvReader reader(bytes);
  std::uint8_t u8 = 0;
  std::uint16_t u16 = 0;
  std::uint32_t u32 = 0;
  std::uint64_t u64 = 0;
  std::string text;
  std::size_t raw = 0;
  std::size_t sha = 0;

  while (auto more = reader.Next()) {
    CHECK_TRUE(more.has_value());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0001: u8 = *reader.AsU8(); break;
      case 0x0002: u16 = *reader.AsU16(); break;
      case 0x0003: u32 = *reader.AsU32(); break;
      case 0x0004: u64 = *reader.AsU64(); break;
      case 0x0005: text = std::string(*reader.AsString()); break;
      case 0x0006: raw = reader.AsBytes()->size(); break;
      case 0x0007: sha = reader.AsDigest()->size(); break;
      default: break;  // 未知 Tag：跳过
    }
  }
  CHECK_TRUE(reader.done());
  CHECK_EQ(u8, static_cast<std::uint8_t>(0x7F));
  CHECK_EQ(u16, static_cast<std::uint16_t>(0xBEEF));
  CHECK_EQ(u32, static_cast<std::uint32_t>(0xDEADBEEF));
  CHECK_EQ(u64, static_cast<std::uint64_t>(0x0123456789ABCDEFull));
  CHECK_EQ(text, std::string("https://例子.example/a b.bin"));
  CHECK_EQ(raw, static_cast<std::size_t>(3));
  CHECK_EQ(sha, static_cast<std::size_t>(32));
}

UVPP_TEST(resource_codec, unknown_field_is_skipped_and_does_not_disturb_known_ones) {
  TlvWriter body;
  body.u32(0x0001, 1).u32(0x0100, 0xFFFFFFFFu).u32(0x0002, 2);  // 0x0100 是未来字段
  const auto bytes = body.take();

  TlvReader reader(bytes);
  std::vector<std::uint32_t> known;
  while (auto more = reader.Next()) {
    CHECK_TRUE(more.has_value());
    if (!*more) break;
    if (reader.tag() == 0x0001 || reader.tag() == 0x0002) {
      known.push_back(*reader.AsU32());
    }
  }
  CHECK_EQ(known.size(), static_cast<std::size_t>(2));
  CHECK_EQ(known[0], static_cast<std::uint32_t>(1));
  CHECK_EQ(known[1], static_cast<std::uint32_t>(2));
}

UVPP_TEST(resource_codec, truncated_field_header_and_value_are_both_rejected) {
  TlvWriter body;
  body.u32(0x0001, 0xAABBCCDDu);
  auto bytes = body.take();

  // 1) 头只剩 3 字节：Tag u16 都读不满。
  std::vector<std::uint8_t> short_header(bytes.begin(), bytes.begin() + 3);
  TlvReader h(short_header);
  auto more_h = h.Next();
  CHECK_FALSE(more_h.has_value());
  CHECK_EQ(more_h.error(), UV_EPROTO);

  // 2) 头完整、长度声明 4 但只给 2 字节 value。
  std::vector<std::uint8_t> short_value = {0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0xAA, 0xBB};
  TlvReader v(short_value);
  auto more_v = v.Next();
  CHECK_FALSE(more_v.has_value());
  CHECK_EQ(more_v.error(), UV_EPROTO);
}

UVPP_TEST(resource_codec, field_length_above_limit_is_msgsize) {
  TlvWriter body;
  body.bytes(0x0001, std::span<const std::uint8_t>(
                         reinterpret_cast<const std::uint8_t*>("0123456789"), 10));
  const auto bytes = body.take();

  TlvLimits limits;
  limits.max_field_bytes = 8;
  TlvReader reader(bytes, limits);
  auto more = reader.Next();
  CHECK_FALSE(more.has_value());
  CHECK_EQ(more.error(), UV_EMSGSIZE);
}

UVPP_TEST(resource_codec, too_many_fields_is_e2big) {
  TlvWriter body;
  for (int i = 0; i < 8; ++i) body.u8(static_cast<std::uint16_t>(0x0010 + i), 1);
  const auto bytes = body.take();

  TlvLimits limits;
  limits.max_fields = 4;
  TlvReader reader(bytes, limits);
  int ok_fields = 0;
  while (true) {
    auto more = reader.Next();
    if (!more) {
      CHECK_EQ(more.error(), UV_E2BIG);
      break;
    }
    if (!*more) break;
    ++ok_fields;
  }
  CHECK_EQ(ok_fields, 4);
}

UVPP_TEST(resource_codec, duplicate_critical_tag_is_a_protocol_error) {
  TlvWriter body;
  body.u32(0x0002, 1).u32(0x0002, 2);
  const auto bytes = body.take();

  TlvReader reader(bytes);
  CHECK_TRUE(reader.Next().has_value());
  CHECK_TRUE(reader.RequireFirst(0x0002).has_value());
  CHECK_TRUE(reader.Next().has_value());
  auto dup = reader.RequireFirst(0x0002);
  CHECK_FALSE(dup.has_value());
  CHECK_EQ(dup.error(), UV_EPROTO);
}

UVPP_TEST(resource_codec, nested_record_parses_as_its_own_tlv_body) {
  TlvWriter replica;
  replica.str(0x0101, "node-a").u32(0x0106, 42);
  const auto replica_bytes = replica.take();

  TlvWriter body;
  body.u32(0x0003, 9).record(0x000A, replica_bytes);
  const auto bytes = body.take();

  TlvReader reader(bytes);
  std::optional<std::string> node;
  std::optional<std::uint32_t> load;
  while (auto more = reader.Next()) {
    CHECK_TRUE(more.has_value());
    if (!*more) break;
    if (reader.tag() != 0x000A) continue;
    TlvReader inner(*reader.AsBytes());
    while (auto inner_more = inner.Next()) {
      CHECK_TRUE(inner_more.has_value());
      if (!*inner_more) break;
      if (inner.tag() == 0x0101) node = std::string(*inner.AsString());
      if (inner.tag() == 0x0106) load = *inner.AsU32();
    }
  }
  CHECK_TRUE(node.has_value());
  CHECK_TRUE(load.has_value());
  CHECK_EQ(*node, std::string("node-a"));
  CHECK_EQ(*load, static_cast<std::uint32_t>(42));
}

UVPP_TEST(resource_codec, digest_must_be_exactly_32_bytes) {
  const std::uint8_t short_digest[31] = {0};
  TlvWriter writer;
  writer.digest(0x0002, std::span<const std::uint8_t>(short_digest, 31));
  CHECK_FALSE(writer.ok());
  CHECK_EQ(writer.error(), UV_EINVAL);

  // 线上侧：长度不是 32 的 digest 字段必须报协议错误，不能"能读多少算多少"。
  TlvWriter body;
  body.bytes(0x0002, std::span<const std::uint8_t>(short_digest, 31));
  const auto bytes = body.take();
  TlvReader reader(bytes);
  CHECK_TRUE(reader.Next().has_value());
  auto digest = reader.AsDigest();
  CHECK_FALSE(digest.has_value());
  CHECK_EQ(digest.error(), UV_EPROTO);
}

UVPP_TEST(resource_codec, empty_string_and_empty_bytes_both_round_trip) {
  TlvWriter body;
  body.str(0x0001, "").bytes(0x0002, std::span<const std::uint8_t>{});
  const auto bytes = body.take();

  TlvReader reader(bytes);
  CHECK_TRUE(reader.Next().has_value());
  CHECK_EQ(reader.tag(), static_cast<std::uint16_t>(0x0001));
  CHECK_EQ(reader.AsString()->size(), static_cast<std::size_t>(0));
  CHECK_TRUE(reader.Next().has_value());
  CHECK_EQ(reader.tag(), static_cast<std::uint16_t>(0x0002));
  CHECK_EQ(reader.AsBytes()->size(), static_cast<std::size_t>(0));
}

UVPP_TEST(resource_codec, every_truncated_prefix_of_a_valid_message_fails_cleanly) {
  const auto bytes = Sample();
  CHECK_TRUE(!bytes.empty());
  for (std::size_t cut = 0; cut < bytes.size(); ++cut) {
    std::vector<std::uint8_t> prefix(bytes.begin(), bytes.begin() + static_cast<long>(cut));
    // 截断的头/体必须报错，不能返回一条"看起来合法"的消息。
    auto decoded = DecodeEnvelope(prefix);
    CHECK_FALSE(decoded.has_value());
  }
}

UVPP_TEST(resource_codec, byte_flip_in_payload_never_reads_out_of_bounds) {
  auto bytes = Sample();
  // 遍历 payload 每一个字节，把它改成 0xFF 或 0x00：解码要么成功，要么明确报错。
  for (std::size_t i = kEnvelopeHeaderBytes; i + 1 < bytes.size(); ++i) {
    auto mutated = bytes;
    mutated[i] = static_cast<std::uint8_t>(mutated[i] ^ 0xFF);
    auto decoded = DecodeEnvelope(mutated);
    if (!decoded) {
      CHECK_TRUE(decoded.error() == UV_EPROTO || decoded.error() == UV_EMSGSIZE ||
                 decoded.error() == UV_E2BIG);
      continue;
    }
    TlvReader reader(decoded->payload);
    while (auto more = reader.Next()) {
      if (!*more) break;  // 注意：`!more` 是"出错"，`!*more` 才是"读完"
      // 继续把字段消费掉；任何越界读取都会在 Next() 或类型访问处报错。
    }
  }
}
