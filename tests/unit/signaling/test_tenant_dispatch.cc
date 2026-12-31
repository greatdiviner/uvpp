// uvpp - 租户上行消息分发（L9 第八片）单元测试。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/tenant_dispatch.h>

#include <uv.h>

#include "../support/test_framework.h"

namespace {

using uvpp::signaling::BuildTenantReply;
using uvpp::signaling::DecodeTenantRequest;
namespace w = uvpp::signaling::wire;

w::Packet MakeTenantPacket(const w::TenantPacket& tenant, std::string request_id = "req-1") {
  auto payload = w::EncodeTenantPacket(tenant);
  CHECK_TRUE(static_cast<bool>(payload));

  w::Packet packet;
  packet.header.version = w::kProtocolVersion;
  packet.header.type = w::PacketType::kTenantMessage;
  packet.header.packet_id = 7;
  packet.header.request_id = std::move(request_id);
  packet.header.trace_id = "trace-tenant";
  packet.header.tenant_id = tenant.header.tenant_id;
  packet.header.payload_encoding = w::kPayloadProtobuf;
  packet.payload = *payload;
  return packet;
}

w::TenantPacket SampleTenant() {
  w::TenantPacket tenant;
  tenant.header.tenant_id = "tenant-a";
  tenant.header.app_id = "app-a";
  tenant.header.tenant_msg_type = "chat.send";
  tenant.header.tenant_seq = 1;
  tenant.header.client_msg_id = "msg-1";
  tenant.header.version = 1;
  tenant.payload = "hello";
  return tenant;
}

}  // namespace

UVPP_TEST(tenant_dispatch, decodes_tenant_message_payload) {
  const auto request = MakeTenantPacket(SampleTenant());
  auto decoded = DecodeTenantRequest(request);
  CHECK_TRUE(static_cast<bool>(decoded));
  CHECK_EQ(decoded->header.tenant_id, std::string("tenant-a"));
  CHECK_EQ(decoded->header.client_msg_id, std::string("msg-1"));
  CHECK_EQ(decoded->header.tenant_seq, static_cast<std::uint64_t>(1));
  CHECK_EQ(decoded->payload, std::string("hello"));
}

UVPP_TEST(tenant_dispatch, rejects_non_tenant_packet_type) {
  auto request = MakeTenantPacket(SampleTenant());
  request.header.type = w::PacketType::kHeartbeatRequest;
  auto decoded = DecodeTenantRequest(request);
  CHECK_FALSE(static_cast<bool>(decoded));
  CHECK_EQ(decoded.error(), static_cast<int>(UV_EINVAL));
}

UVPP_TEST(tenant_dispatch, rejects_undecodable_payload) {
  auto request = MakeTenantPacket(SampleTenant());
  request.payload = "\x07\xff\xff\xff";  // 非法 protobuf 字节
  auto decoded = DecodeTenantRequest(request);
  CHECK_FALSE(static_cast<bool>(decoded));
  CHECK_EQ(decoded.error(), static_cast<int>(UV_EPROTO));
}

UVPP_TEST(tenant_dispatch, process_path_answers_with_ack_carrying_result) {
  const auto request = MakeTenantPacket(SampleTenant());
  uvpp::signaling::TenantGuardOutcome outcome;
  outcome.process = true;

  auto reply = BuildTenantReply(request, outcome, "ok-42");
  CHECK_TRUE(static_cast<bool>(reply));
  CHECK_TRUE(reply->header.type == w::PacketType::kAck);
  CHECK_EQ(reply->header.request_id, std::string("req-1"));
  CHECK_EQ(reply->header.trace_id, std::string("trace-tenant"));

  auto ack = w::DecodeAck(reply->payload);
  CHECK_TRUE(static_cast<bool>(ack));
  CHECK_EQ(ack->code, static_cast<std::uint32_t>(0));
  CHECK_EQ(ack->message, std::string("ok-42"));
  CHECK_EQ(ack->request_id, std::string("req-1"));
  CHECK_EQ(ack->packet_id, static_cast<std::uint64_t>(7));
}

UVPP_TEST(tenant_dispatch, duplicate_path_replays_previous_result) {
  const auto request = MakeTenantPacket(SampleTenant());
  uvpp::signaling::TenantGuardOutcome outcome;
  outcome.process = false;
  outcome.duplicate = true;
  outcome.idempotency.result = "cached";

  auto reply = BuildTenantReply(request, outcome, outcome.idempotency.result);
  CHECK_TRUE(static_cast<bool>(reply));
  CHECK_TRUE(reply->header.type == w::PacketType::kAck);
  auto ack = w::DecodeAck(reply->payload);
  CHECK_TRUE(static_cast<bool>(ack));
  CHECK_EQ(ack->message, std::string("cached"));
}

UVPP_TEST(tenant_dispatch, gap_path_answers_retryable_error) {
  const auto request = MakeTenantPacket(SampleTenant());
  uvpp::signaling::TenantGuardOutcome outcome;
  outcome.process = false;
  outcome.gap = true;
  outcome.error.code = static_cast<std::uint32_t>(w::ErrorCode::kSessionInvalid);
  outcome.error.message = "gap";

  auto reply = BuildTenantReply(request, outcome, std::string_view{});
  CHECK_TRUE(static_cast<bool>(reply));
  CHECK_TRUE(reply->header.type == w::PacketType::kError);
  auto error = w::DecodeError(reply->payload);
  CHECK_TRUE(static_cast<bool>(error));
  CHECK_TRUE(error->retryable);
  CHECK_EQ(error->code, static_cast<std::uint32_t>(w::ErrorCode::kSessionInvalid));
  CHECK_EQ(error->request_id, std::string("req-1"));
}
