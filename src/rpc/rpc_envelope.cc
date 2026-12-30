// uvpp - `rpc::Frame` 的 payload 定为 `uvpp.v1.Envelope`（PLAN-PROTOBUF §5 P5）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/rpc/rpc_envelope.h>

#if defined(UVPP_HAS_RPC) && UVPP_HAS_RPC && defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <utility>

namespace uvpp {
namespace rpc {
namespace {

}  // namespace

Result<void> SetEnvelopePayload(Frame* frame, const CallEnvelope& meta, std::string_view body) {
  if (frame == nullptr) {
    return Error(UV_EINVAL);
  }
  if (meta.module == v1::MODULE_UNSPECIFIED || meta.msg_type == 0) {
    return Error(UV_EINVAL);
  }
  if (meta.trace_id.size() > proto::kMaxTraceIdBytes) {
    return Error(UV_EINVAL);
  }
  v1::Envelope envelope;
  auto* header = envelope.mutable_header();
  header->set_wire_version(proto::kWireVersion);
  header->set_module(meta.module);
  header->set_msg_type(meta.msg_type);
  header->set_request_id(frame->id);
  header->set_trace_id(meta.trace_id);
  header->set_seq(meta.seq);
  header->set_payload_encoding(proto::kPayloadEncodingProtobuf);
  std::uint32_t flags = meta.flags;
  if (frame->type == MessageType::kResponse) {
    flags |= proto::envelope_flags::kResponse;
    header->set_status(static_cast<std::uint32_t>(frame->status));
  }
  header->set_flags(flags);
  envelope.set_payload(std::string(body));
  auto encoded = proto::Encode(envelope);
  if (!encoded) {
    return Error(encoded.error());
  }
  frame->payload = std::move(*encoded);
  return Result<void>{};
}

Result<v1::Envelope> GetEnvelopePayload(const Frame& frame) {
  return proto::Decode(std::string_view(frame.payload));
}

}  // namespace rpc
}  // namespace uvpp

#endif  // UVPP_HAS_RPC && UVPP_HAS_WIRE_PROTOBUF
