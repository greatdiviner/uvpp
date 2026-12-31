// uvpp - 租户上行消息分发实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/tenant_dispatch.h>

#include <uv.h>

#include <utility>

namespace uvpp {
namespace signaling {

Result<wire::TenantPacket> DecodeTenantRequest(const wire::Packet& packet) {
  if (packet.header.type != wire::PacketType::kTenantMessage) return Error(UV_EINVAL);
  auto decoded = wire::DecodeTenantPacket(packet.payload);
  if (!decoded) return Error(UV_EPROTO);
  return std::move(*decoded);
}

Result<wire::Packet> BuildTenantReply(const wire::Packet& request,
                                      const TenantGuardOutcome& outcome,
                                      std::string_view result) {
  wire::Packet reply;
  reply.header.version = wire::kProtocolVersion;
  reply.header.packet_id = 0;
  reply.header.request_id = request.header.request_id;
  reply.header.trace_id = request.header.trace_id;
  reply.header.payload_encoding = wire::kPayloadProtobuf;

  if (outcome.process || outcome.duplicate) {
    wire::Ack ack;
    ack.request_id = request.header.request_id;
    ack.packet_id = request.header.packet_id;
    ack.code = 0;
    ack.message = std::string(result);
    auto payload = wire::EncodeAck(ack);
    if (!payload) return Error(payload.error());
    reply.header.type = wire::PacketType::kAck;
    reply.payload = std::move(*payload);
    return reply;
  }

  wire::Error error = outcome.error;
  error.request_id = request.header.request_id;
  if (outcome.gap) {
    error.retryable = true;
  }
  auto payload = wire::EncodeError(error);
  if (!payload) return Error(payload.error());
  reply.header.type = wire::PacketType::kError;
  reply.payload = std::move(*payload);
  return reply;
}

}  // namespace signaling
}  // namespace uvpp
