// Tests for the signaling outer envelope (PLAN-PROTOBUF P5): a signaling frame
// becomes a uvpp.v1.Envelope(module = MODULE_SIGNALING) and comes back byte exact,
// with the TLV body untouched and the two frozen flag tables bit-mapped (not copied).
//
// SPDX-License-Identifier: MIT

#include <string>
#include <vector>

#include <uvpp/signaling.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::Error;
using uvpp::signaling::DecodeSignalingEnvelope;
using uvpp::signaling::EncodeSignalingEnvelope;
using uvpp::signaling::Envelope;
using uvpp::signaling::MessageType;
using uvpp::v1::EnvelopeHeader;

Envelope MakeFrame() {
  Envelope frame;
  frame.version = uvpp::signaling::kProtocolVersion;
  frame.type = MessageType::kHeartbeat;
  frame.flags = static_cast<std::uint8_t>(uvpp::signaling::flags::kAckRequested |
                                          uvpp::signaling::flags::kReliable);
  frame.seq = 7;
  frame.ack = 5;
  frame.request_id = 9;
  frame.body = std::string("\x01\x00\x00\x00\x00\x00\x00\x08", 8);  // 任意 TLV 字节
  return frame;
}

UVPP_TEST(signaling_wire_proto, round_trips_every_header_field) {
  const Envelope frame = MakeFrame();
  auto encoded = EncodeSignalingEnvelope(frame);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeSignalingEnvelope(std::string_view(*encoded));
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->version, frame.version);
  CHECK_EQ(static_cast<int>(decoded->type), static_cast<int>(frame.type));
  CHECK_EQ(static_cast<int>(decoded->flags), static_cast<int>(frame.flags));
  CHECK_EQ(decoded->seq, frame.seq);
  CHECK_EQ(decoded->ack, frame.ack);
  CHECK_EQ(decoded->request_id, frame.request_id);
  CHECK_TRUE(decoded->body == frame.body);
}

UVPP_TEST(signaling_wire_proto, outer_header_carries_module_and_typed_meta) {
  const Envelope frame = MakeFrame();
  auto encoded = EncodeSignalingEnvelope(frame);
  CHECK_TRUE(encoded.has_value());
  auto outer = uvpp::proto::Decode(std::string_view(*encoded));
  CHECK_TRUE(outer.has_value());
  CHECK_EQ(static_cast<int>(outer->header().module()), static_cast<int>(uvpp::v1::MODULE_SIGNALING));
  CHECK_EQ(outer->header().msg_type(), static_cast<std::uint32_t>(MessageType::kHeartbeat));
  CHECK_EQ(outer->header().seq(), static_cast<std::uint64_t>(7));
  CHECK_EQ(outer->header().request_id(), static_cast<std::uint64_t>(9));
  CHECK_EQ(outer->header().wire_version(), uvpp::proto::kWireVersion);
}

UVPP_TEST(signaling_wire_proto, flags_are_bit_mapped_not_copied) {
  // 两张位表的位号不同：signaling reliable(0x01) <-> envelope kReliable(0x04)。
  CHECK_EQ(uvpp::signaling::ToEnvelopeFlags(uvpp::signaling::flags::kReliable),
           uvpp::proto::envelope_flags::kReliable);
  CHECK_EQ(uvpp::signaling::ToEnvelopeFlags(uvpp::signaling::flags::kAckRequested),
           uvpp::proto::envelope_flags::kAckRequired);
  CHECK_EQ(uvpp::signaling::ToEnvelopeFlags(uvpp::signaling::flags::kResponse),
           uvpp::proto::envelope_flags::kResponse);
  CHECK_EQ(uvpp::signaling::ToEnvelopeFlags(uvpp::signaling::flags::kControl),
           uvpp::proto::envelope_flags::kControl);
  // kEncrypted 在统一信封里没有对应位：不映射，靠 SignalingFrame.flags 保真。
  CHECK_EQ(uvpp::signaling::ToEnvelopeFlags(uvpp::signaling::flags::kEncrypted),
           static_cast<std::uint32_t>(0));
}

UVPP_TEST(signaling_wire_proto, encrypted_bit_survives_round_trip) {
  Envelope frame = MakeFrame();
  frame.flags = static_cast<std::uint8_t>(frame.flags | uvpp::signaling::flags::kEncrypted);
  auto encoded = EncodeSignalingEnvelope(frame);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeSignalingEnvelope(std::string_view(*encoded));
  CHECK_TRUE(decoded.has_value());
  CHECK_TRUE(decoded->encrypted());
}

UVPP_TEST(signaling_wire_proto, unknown_message_type_is_preserved) {
  // signaling 允许业务扩展类型（0x80 起）：外层不拦，交给上层回 kUnsupported。
  Envelope frame = MakeFrame();
  frame.type = static_cast<MessageType>(0x90);
  auto encoded = EncodeSignalingEnvelope(frame);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeSignalingEnvelope(std::string_view(*encoded));
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(static_cast<int>(decoded->type), 0x90);
}

UVPP_TEST(signaling_wire_proto, other_module_is_rejected) {
  Envelope frame = MakeFrame();
  auto encoded = EncodeSignalingEnvelope(frame);
  CHECK_TRUE(encoded.has_value());
  // 把 module 改成 INDEX：这不是 signaling 的帧，解码必须 fail closed。
  auto outer = uvpp::proto::Decode(std::string_view(*encoded));
  CHECK_TRUE(outer.has_value());
  outer->mutable_header()->set_module(uvpp::v1::MODULE_INDEX);
  auto reencoded = uvpp::proto::Encode(*outer);
  CHECK_TRUE(reencoded.has_value());
  CHECK_EQ(DecodeSignalingEnvelope(std::string_view(*reencoded)).error(), UV_ENOTSUP);
}

UVPP_TEST(signaling_wire_proto, oversized_msg_type_and_garbage_are_rejected) {
  auto encoded = EncodeSignalingEnvelope(MakeFrame());
  CHECK_TRUE(encoded.has_value());
  auto outer = uvpp::proto::Decode(std::string_view(*encoded));
  CHECK_TRUE(outer.has_value());
  outer->mutable_header()->set_msg_type(0x1FF);  // 超过 uint8
  auto reencoded = uvpp::proto::Encode(*outer);
  CHECK_TRUE(reencoded.has_value());
  CHECK_EQ(DecodeSignalingEnvelope(std::string_view(*reencoded)).error(), UV_EPROTO);

  // 信封 payload 不是合法 SignalingFrame。
  outer->mutable_header()->set_msg_type(static_cast<std::uint32_t>(MessageType::kHeartbeat));
  outer->set_payload("\xff\xff\xff", 3);
  auto broken = uvpp::proto::Encode(*outer);
  CHECK_TRUE(broken.has_value());
  CHECK_EQ(DecodeSignalingEnvelope(std::string_view(*broken)).error(), UV_EPROTO);

  CHECK_EQ(DecodeSignalingEnvelope(std::string_view("\x0a\xff", 2)).error(), UV_EPROTO);
}

UVPP_TEST(signaling_wire_proto, empty_body_round_trips) {
  Envelope frame = MakeFrame();
  frame.body.clear();
  auto encoded = EncodeSignalingEnvelope(frame);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeSignalingEnvelope(std::string_view(*encoded));
  CHECK_TRUE(decoded.has_value());
  CHECK_TRUE(decoded->body.empty());
}

}  // namespace
