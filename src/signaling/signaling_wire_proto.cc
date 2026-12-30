// uvpp - signaling 帧 ↔ uvpp.v1.Envelope 的外层映射（PLAN-PROTOBUF §5 P5）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_wire_proto.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <cstring>
#include <utility>
#include <vector>

#include <uvpp/proto/envelope.h>
#include <uvpp/v1/signaling.pb.h>

namespace uvpp {
namespace signaling {
namespace {



std::uint32_t MapToEnvelope(std::uint8_t signal_flags) noexcept {
  std::uint32_t out = 0;
  if (signal_flags & flags::kReliable) {
    out |= proto::envelope_flags::kReliable;
  }
  if (signal_flags & flags::kAckRequested) {
    out |= proto::envelope_flags::kAckRequired;
  }
  if (signal_flags & flags::kResponse) {
    out |= proto::envelope_flags::kResponse;
  }
  if (signal_flags & flags::kControl) {
    out |= proto::envelope_flags::kControl;
  }
  return out;
}

std::uint8_t MapFromEnvelope(std::uint32_t envelope_flags, std::uint8_t original) noexcept {
  std::uint8_t out = original;
  const std::uint8_t mark = static_cast<std::uint8_t>(
      flags::kReliable | flags::kAckRequested | flags::kResponse | flags::kControl);
  out = static_cast<std::uint8_t>(out & static_cast<std::uint8_t>(~mark));
  if (envelope_flags & proto::envelope_flags::kReliable) {
    out = static_cast<std::uint8_t>(out | flags::kReliable);
  }
  if (envelope_flags & proto::envelope_flags::kAckRequired) {
    out = static_cast<std::uint8_t>(out | flags::kAckRequested);
  }
  if (envelope_flags & proto::envelope_flags::kResponse) {
    out = static_cast<std::uint8_t>(out | flags::kResponse);
  }
  if (envelope_flags & proto::envelope_flags::kControl) {
    out = static_cast<std::uint8_t>(out | flags::kControl);
  }
  return out;
}

}  // namespace

std::uint32_t ToEnvelopeFlags(std::uint8_t signal_flags) noexcept {
  return MapToEnvelope(signal_flags);
}

std::uint8_t FromEnvelopeFlags(std::uint32_t envelope_flags, std::uint8_t original) noexcept {
  return MapFromEnvelope(envelope_flags, original);
}

Result<std::string> EncodeSignalingEnvelope(const Envelope& frame) {
  if (frame.body.size() > kDefaultMaxMessageBytes) {
    return Error(UV_EMSGSIZE);
  }
  v1::Envelope out;
  auto* header = out.mutable_header();
  header->set_wire_version(proto::kWireVersion);
  header->set_module(v1::MODULE_SIGNALING);
  header->set_msg_type(static_cast<std::uint32_t>(frame.type));
  header->set_seq(frame.seq);
  header->set_request_id(frame.request_id);
  header->set_flags(MapToEnvelope(frame.flags));
  header->set_payload_encoding(proto::kPayloadEncodingProtobuf);

  v1::SignalingFrame inner;
  inner.set_protocol_version(frame.version);
  inner.set_ack(frame.ack);
  inner.set_flags(frame.flags);
  inner.set_body(frame.body);
  std::string payload;
  if (!inner.SerializeToString(&payload)) {
    return Error(UV_EPROTO);
  }
  out.set_payload(std::move(payload));
  return proto::Encode(out);
}

Result<Envelope> DecodeSignalingEnvelope(std::string_view bytes) {
  auto decoded = proto::Decode(bytes);
  if (!decoded) {
    return Error(decoded.error());
  }
  const v1::Envelope& outer = *decoded;
  if (outer.header().module() != v1::MODULE_SIGNALING) {
    return Error(UV_ENOTSUP);
  }
  if (outer.header().msg_type() > kMaxSignalMsgType) {
    return Error(UV_EPROTO);
  }
  v1::SignalingFrame inner;
  if (!inner.ParseFromString(outer.payload())) {
    return Error(UV_EPROTO);
  }
  if (inner.body().size() > kDefaultMaxMessageBytes) {
    return Error(UV_EMSGSIZE);
  }
  // signaling 的 version / flags / seq / request_id 都是 8~32 位，统一信封里是 32/64 位：
  // 越界即无法保真，按坏帧拒，绝不静默截断。
  if (inner.protocol_version() > 0xFFu || inner.flags() > 0xFFu ||
      outer.header().seq() > 0xFFFFFFFFull || outer.header().request_id() > 0xFFFFFFFFull) {
    return Error(UV_EPROTO);
  }
  Envelope frame;
  frame.version = static_cast<std::uint8_t>(inner.protocol_version());
  frame.ack = inner.ack();
  frame.flags = MapFromEnvelope(outer.header().flags(), static_cast<std::uint8_t>(inner.flags()));
  frame.seq = static_cast<std::uint32_t>(outer.header().seq());
  frame.request_id = static_cast<std::uint32_t>(outer.header().request_id());
  frame.type = static_cast<MessageType>(outer.header().msg_type());
  frame.body = inner.body();
  return frame;
}

Result<std::vector<std::uint8_t>> EncodeSignalingEnvelopeBytes(const Envelope& frame) {
  auto encoded = EncodeSignalingEnvelope(frame);
  if (!encoded) {
    return Error(encoded.error());
  }
  return std::vector<std::uint8_t>(encoded->begin(), encoded->end());
}

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF
