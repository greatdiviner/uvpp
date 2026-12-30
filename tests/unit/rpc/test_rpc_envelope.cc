// Tests for `rpc::Frame` carrying a uvpp.v1.Envelope payload (PLAN-PROTOBUF P5):
// the 24-byte UVR1 header keeps its job (framing / pairing / cancel), the payload
// becomes the shared envelope, and the method string stays for logs.
//
// SPDX-License-Identifier: MIT

#include <string>
#include <vector>

#include <uvpp/rpc/rpc_envelope.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

namespace v1 = uvpp::v1;

using uvpp::rpc::CallEnvelope;
using uvpp::rpc::Frame;
using uvpp::rpc::GetEnvelopePayload;
using uvpp::rpc::MessageType;
using uvpp::rpc::SetEnvelopePayload;

CallEnvelope MakeMeta() {
  CallEnvelope meta;
  meta.module = v1::MODULE_REGISTRY;
  meta.msg_type = 3;
  meta.trace_id = "trace-1";
  meta.seq = 11;
  return meta;
}

UVPP_TEST(rpc_envelope, request_payload_round_trips) {
  Frame frame;
  frame.type = MessageType::kRequest;
  frame.id = 42;
  frame.method = "registry.Lookup";
  CHECK_TRUE(SetEnvelopePayload(&frame, MakeMeta(), "body").has_value());

  auto envelope = GetEnvelopePayload(frame);
  CHECK_TRUE(envelope.has_value());
  CHECK_EQ(static_cast<int>(envelope->header().module()), static_cast<int>(v1::MODULE_REGISTRY));
  CHECK_EQ(envelope->header().msg_type(), 3u);
  CHECK_EQ(envelope->header().request_id(), 42u);
  CHECK_EQ(envelope->header().seq(), 11u);
  CHECK_TRUE(envelope->header().trace_id() == "trace-1");
  CHECK_TRUE(envelope->payload() == "body");
  // method 字符串保留（日志/路由可读性），与信封里的坐标并存。
  CHECK_TRUE(frame.method == "registry.Lookup");
}

UVPP_TEST(rpc_envelope, response_mirrors_status_and_sets_response_flag) {
  Frame frame;
  frame.type = MessageType::kResponse;
  frame.id = 7;
  frame.status = -95;
  CHECK_TRUE(SetEnvelopePayload(&frame, MakeMeta(), "resp").has_value());
  auto envelope = GetEnvelopePayload(frame);
  CHECK_TRUE(envelope.has_value());
  CHECK_EQ(static_cast<std::int32_t>(envelope->header().status()), -95);
  CHECK_TRUE((envelope->header().flags() & uvpp::proto::envelope_flags::kResponse) != 0);
  // 传输层状态位仍是 rpc 自己的：payload 里不再重复 4 字节前缀。
  CHECK_TRUE(frame.payload.size() > 4);
}

UVPP_TEST(rpc_envelope, meta_is_validated) {
  Frame frame;
  frame.type = MessageType::kRequest;
  frame.id = 1;
  CallEnvelope bad = MakeMeta();
  bad.module = v1::MODULE_UNSPECIFIED;
  CHECK_EQ(SetEnvelopePayload(&frame, bad, "x").error(), UV_EINVAL);

  bad = MakeMeta();
  bad.msg_type = 0;
  CHECK_EQ(SetEnvelopePayload(&frame, bad, "x").error(), UV_EINVAL);

  bad = MakeMeta();
  bad.trace_id.assign(uvpp::proto::kMaxTraceIdBytes + 1, 'a');
  CHECK_EQ(SetEnvelopePayload(&frame, bad, "x").error(), UV_EINVAL);

  CHECK_EQ(SetEnvelopePayload(nullptr, MakeMeta(), "x").error(), UV_EINVAL);
}

UVPP_TEST(rpc_envelope, garbage_payload_is_rejected) {
  Frame frame;
  frame.type = MessageType::kRequest;
  frame.id = 1;
  frame.payload.assign("\x0a\xff\xff", 3);
  CHECK_EQ(GetEnvelopePayload(frame).error(), UV_EPROTO);

  // 手工字节：header{wire_version=1, msg_type=1} 但没有 module。Encode 会先拦下来，
  // 所以这里直接拼线上字节，验证"解码侧也 fail closed"（MODULE_UNSPECIFIED -> EINVAL）。
  frame.payload.assign("\x0a\x04\x08\x01\x18\x01", 6);
  CHECK_EQ(GetEnvelopePayload(frame).error(), UV_EINVAL);
}

UVPP_TEST(rpc_envelope, unknown_wire_version_is_not_supported) {
  // header{wire_version=99, module=REGISTRY, msg_type=1} 手工字节：编码侧不拦版本，
  // 解码侧必须 fail closed（UV_ENOTSUP），而不是按 v1 硬解。
  Frame frame;
  frame.type = MessageType::kRequest;
  frame.id = 1;
  frame.payload.assign("\x0a\x06\x08\x63\x10\x01\x18\x01", 8);
  CHECK_EQ(GetEnvelopePayload(frame).error(), UV_ENOTSUP);
}

}  // namespace
