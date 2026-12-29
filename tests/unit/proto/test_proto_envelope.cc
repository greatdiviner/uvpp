// uvpp - shared Protobuf control-plane layer (uvpp::proto, P1).
//
// Locks the uvpp.v1 envelope contract: two-level nesting, fail-closed header
// validation, byte caps, unknown-field preservation, golden wire layout and the
// module message registry. Built only with UVPP_PROTOBUF=ON.
//
// SPDX-License-Identifier: MIT

#include <uv.h>

#include <uvpp/proto.h>
#include <uvpp/v1/common.pb.h>
#include <uvpp/v1/envelope.pb.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "test_framework.h"

namespace {

using uvpp::proto::kMaxEnvelopeBytes;

std::span<const std::uint8_t> Bytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

uvpp::v1::Envelope SampleEnvelope() {
  uvpp::v1::Envelope env;
  auto* h = env.mutable_header();
  h->set_wire_version(1);
  h->set_module(uvpp::v1::MODULE_REGISTRY);
  h->set_msg_type(3);
  h->set_request_id(42);
  h->set_trace_id("trace-1");
  h->set_flags(uvpp::proto::envelope_flags::kReliable | uvpp::proto::envelope_flags::kAckRequired);
  h->set_status(0);
  h->set_seq(7);
  h->set_timestamp_ms(1700000000000ULL);
  h->set_payload_encoding(0);
  env.set_payload("hi");
  return env;
}

}  // namespace

// Constants and enum values are the frozen wire contract: changing any of them
// is a breaking wire change and must show up as a red test here first.
UVPP_TEST(proto, schema_version_and_limits_are_frozen) {
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_UNSPECIFIED), 0);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_REGISTRY), 1);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_CONFIG), 2);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_INDEX), 3);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_HEAT), 4);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_DEPLOY), 5);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_SIGNALING), 6);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_STUN), 7);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_RPC), 8);
  CHECK_EQ(static_cast<int>(uvpp::v1::MODULE_NODE), 9);
  CHECK_TRUE(uvpp::v1::Module_IsValid(9));
  CHECK_FALSE(uvpp::v1::Module_IsValid(10));

  CHECK_EQ(uvpp::proto::kWireVersion, 1u);
  CHECK_EQ(uvpp::proto::kPayloadEncodingProtobuf, 0u);
  CHECK_EQ(kMaxEnvelopeBytes, static_cast<std::size_t>(4u << 20));
  CHECK_EQ(uvpp::proto::kMaxNestingDepth, 8);
  CHECK_EQ(uvpp::proto::kMaxTraceIdBytes, static_cast<std::size_t>(64));
  CHECK_EQ(uvpp::proto::kMaxTenantIdBytes, static_cast<std::size_t>(64));
  CHECK_EQ(uvpp::proto::kMaxMsgNameBytes, static_cast<std::size_t>(128));
  CHECK_EQ(uvpp::proto::kMaxClientMsgIdBytes, static_cast<std::size_t>(128));
  CHECK_EQ(uvpp::proto::kMaxExtEntries, static_cast<std::size_t>(256));
  CHECK_EQ(uvpp::proto::envelope_flags::kAckRequired, 0x01u);
  CHECK_EQ(uvpp::proto::envelope_flags::kResponse, 0x02u);
  CHECK_EQ(uvpp::proto::envelope_flags::kReliable, 0x04u);
  CHECK_EQ(uvpp::proto::envelope_flags::kControl, 0x08u);
}

UVPP_TEST(proto, envelope_roundtrip) {
  const uvpp::v1::Envelope env = SampleEnvelope();
  auto encoded = uvpp::proto::Encode(env);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::proto::Decode(std::string_view(encoded.value()));
  CHECK_TRUE(decoded.has_value());
  const auto& h = decoded.value().header();
  CHECK_EQ(h.wire_version(), 1u);
  CHECK_EQ(static_cast<int>(h.module()), static_cast<int>(uvpp::v1::MODULE_REGISTRY));
  CHECK_EQ(h.msg_type(), 3u);
  CHECK_EQ(h.request_id(), 42u);
  CHECK_EQ(std::string(h.trace_id()), std::string("trace-1"));
  CHECK_EQ(h.flags(),
           uvpp::proto::envelope_flags::kReliable | uvpp::proto::envelope_flags::kAckRequired);
  CHECK_EQ(h.seq(), 7u);
  CHECK_EQ(h.timestamp_ms(), 1700000000000ULL);
  CHECK_EQ(h.payload_encoding(), 0u);
  CHECK_EQ(std::string(decoded.value().payload()), std::string("hi"));

  // Span overload agrees with the string_view one.
  auto from_bytes = uvpp::proto::Decode(Bytes(encoded.value()));
  CHECK_TRUE(from_bytes.has_value());
  CHECK_EQ(from_bytes.value().header().request_id(), 42u);
  CHECK_EQ(std::string(from_bytes.value().payload()), std::string("hi"));
}

// Golden bytes pin field numbers and wire types: a tag renumbering anywhere in
// EnvelopeHeader / Envelope breaks this string.
UVPP_TEST(proto, wire_golden_layout) {
  uvpp::v1::EnvelopeHeader header;
  header.set_wire_version(1);
  header.set_module(uvpp::v1::MODULE_INDEX);
  header.set_msg_type(7);
  header.set_request_id(42);
  CHECK_EQ(header.SerializeAsString(), std::string("\x08\x01\x10\x03\x18\x07\x20\x2a", 8));

  uvpp::v1::Envelope env;
  *env.mutable_header() = header;
  env.set_payload("hi");
  CHECK_EQ(env.SerializeAsString(),
           std::string("\x0a\x08\x08\x01\x10\x03\x18\x07\x20\x2a\x12\x02\x68\x69", 14));

  auto decoded = uvpp::proto::Decode(
      std::string_view("\x0a\x08\x08\x01\x10\x03\x18\x07\x20\x2a\x12\x02\x68\x69", 14));
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(static_cast<int>(decoded.value().header().module()),
           static_cast<int>(uvpp::v1::MODULE_INDEX));
  CHECK_EQ(std::string(decoded.value().payload()), std::string("hi"));
}

UVPP_TEST(proto, header_validation_fails_closed) {
  uvpp::v1::EnvelopeHeader h;
  h.set_wire_version(1);
  h.set_module(uvpp::v1::MODULE_RPC);
  h.set_msg_type(1);
  CHECK_TRUE(uvpp::proto::Validate(h).has_value());

  // Wrong wire_version / payload_encoding are UV_ENOTSUP, never guessed at.
  uvpp::v1::EnvelopeHeader bad = h;
  bad.set_wire_version(2);
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(bad), UV_ENOTSUP));

  bad = h;
  bad.set_payload_encoding(1);
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(bad), UV_ENOTSUP));

  // Module UNSPECIFIED and msg_type 0 are UV_EINVAL.
  bad = h;
  bad.set_module(uvpp::v1::MODULE_UNSPECIFIED);
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(bad), UV_EINVAL));

  bad = h;
  bad.set_msg_type(0);
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(bad), UV_EINVAL));

  // trace_id cap.
  bad = h;
  bad.set_trace_id(std::string(uvpp::proto::kMaxTraceIdBytes, 'a'));
  CHECK_TRUE(uvpp::proto::Validate(bad).has_value());
  bad.set_trace_id(std::string(uvpp::proto::kMaxTraceIdBytes + 1, 'a'));
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(bad), UV_EMSGSIZE));

  // Encode refuses the same broken headers.
  uvpp::v1::Envelope env;
  env.mutable_header()->set_wire_version(2);
  env.mutable_header()->set_module(uvpp::v1::MODULE_RPC);
  env.mutable_header()->set_msg_type(1);
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Encode(env), UV_ENOTSUP));
}

// proto3 puts an unknown enum value into unknown fields, so header.module()
// reads back as 0 (MODULE_UNSPECIFIED) and validation rejects it.
UVPP_TEST(proto, unknown_module_wire_value_rejected) {
  // header: field1 varint 1 (wire_version=1), field2 varint 10 (unknown module)
  const std::string wire("\x0a\x04\x08\x01\x10\x0a", 6);
  auto decoded = uvpp::proto::Decode(std::string_view(wire));
  CHECK_FALSE(decoded.has_value());
  CHECK_TRUE(decoded.error() == UV_EINVAL || decoded.error() == UV_ENOTSUP);
}

UVPP_TEST(proto, truncated_and_oversize_rejected) {
  // Malformed / truncated wire bytes are UV_EPROTO.
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Decode(std::string_view("\x0a\x7f\x08", 3)), UV_EPROTO));
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Decode(std::string_view("", 0)), UV_EPROTO));

  // Input larger than the frame cap is UV_EMSGSIZE before any parsing.
  const std::string huge(kMaxEnvelopeBytes + 1, '\0');
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Decode(Bytes(huge)), UV_EMSGSIZE));

  // A payload that pushes the encoded frame over the cap is refused by Encode.
  uvpp::v1::Envelope env = SampleEnvelope();
  env.set_payload(std::string(kMaxEnvelopeBytes, 'x'));
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Encode(env), UV_EMSGSIZE));
}

UVPP_TEST(proto, module_packet_roundtrip) {
  uvpp::v1::ModulePacket packet;
  auto* h = packet.mutable_header();
  h->set_module(uvpp::v1::MODULE_INDEX);
  h->set_tenant_id("tenant-a");
  h->set_msg_name("pcdn.index.AnnounceRequest");
  h->set_seq(9);
  h->set_client_msg_id("client-1");
  h->set_version(1);
  (*h->mutable_ext())["region"] = "cn-xa";

  const auto inner = uvpp::proto::Encode(SampleEnvelope());
  CHECK_TRUE(inner.has_value());
  packet.set_payload(inner.value());

  auto encoded = uvpp::proto::EncodeModulePacket(packet);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::proto::DecodeModulePacket(std::string_view(encoded.value()));
  CHECK_TRUE(decoded.has_value());
  const auto& dh = decoded.value().header();
  CHECK_EQ(static_cast<int>(dh.module()), static_cast<int>(uvpp::v1::MODULE_INDEX));
  CHECK_EQ(std::string(dh.tenant_id()), std::string("tenant-a"));
  CHECK_EQ(std::string(dh.msg_name()), std::string("pcdn.index.AnnounceRequest"));
  CHECK_EQ(dh.seq(), 9u);
  CHECK_EQ(std::string(dh.client_msg_id()), std::string("client-1"));
  CHECK_EQ(dh.version(), 1u);
  CHECK_EQ(dh.ext_size(), 1);
  CHECK_EQ(std::string(dh.ext().at("region")), std::string("cn-xa"));

  // The payload of a ModulePacket decodes as the nested Envelope.
  auto nested = uvpp::proto::Decode(std::string_view(decoded.value().payload()));
  CHECK_TRUE(nested.has_value());
  CHECK_EQ(nested.value().header().request_id(), 42u);

  // ModuleHeader validation: empty name -> EINVAL, over-long tenant/ext -> EMSGSIZE.
  uvpp::v1::ModuleHeader mh;
  mh.set_module(uvpp::v1::MODULE_INDEX);
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(mh), UV_EINVAL));
  mh.set_msg_name("pcdn.index.AnnounceRequest");
  CHECK_TRUE(uvpp::proto::Validate(mh).has_value());

  uvpp::v1::ModuleHeader too_long = mh;
  too_long.set_tenant_id(std::string(uvpp::proto::kMaxTenantIdBytes + 1, 't'));
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(too_long), UV_EMSGSIZE));

  uvpp::v1::ModuleHeader many_ext = mh;
  for (std::size_t i = 0; i <= uvpp::proto::kMaxExtEntries; ++i)
    (*many_ext.mutable_ext())["k" + std::to_string(i)] = "v";
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(many_ext), UV_EMSGSIZE));

  uvpp::v1::ModuleHeader big_key = mh;
  (*big_key.mutable_ext())[std::string(uvpp::proto::kMaxExtKeyBytes + 1, 'k')] = "v";
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(big_key), UV_EMSGSIZE));

  uvpp::v1::ModuleHeader big_value = mh;
  (*big_value.mutable_ext())["k"] = std::string(uvpp::proto::kMaxExtValueBytes + 1, 'v');
  CHECK_TRUE(uvpp::IsError(uvpp::proto::Validate(big_value), UV_EMSGSIZE));
}

// Forward compatibility: unknown trailing fields must survive decode -> encode
// so an older hop does not silently strip fields added by a newer peer.
UVPP_TEST(proto, unknown_fields_preserved) {
  auto encoded = uvpp::proto::Encode(SampleEnvelope());
  CHECK_TRUE(encoded.has_value());
  std::string wire = encoded.value();
  wire.append("\x78\x05", 2);  // field 15, varint 5 (not defined in v1 yet)

  auto decoded = uvpp::proto::Decode(Bytes(wire));
  CHECK_TRUE(decoded.has_value());
  auto reencoded = uvpp::proto::Encode(decoded.value());
  CHECK_TRUE(reencoded.has_value());
  CHECK_EQ(reencoded.value(), wire);
}

UVPP_TEST(proto, registry_register_and_decode) {
  uvpp::proto::MessageRegistry registry;
  CHECK_EQ(registry.size(), static_cast<std::size_t>(0));

  CHECK_TRUE(registry.Register<uvpp::v1::Error>(uvpp::v1::MODULE_RPC, 1, "uvpp.v1.Error"));
  CHECK_TRUE(registry.Register<uvpp::v1::Empty>(uvpp::v1::MODULE_RPC, 2, "uvpp.v1.Empty"));
  CHECK_EQ(registry.size(), static_cast<std::size_t>(2));
  CHECK_TRUE(registry.Contains(uvpp::v1::MODULE_RPC, 1));
  CHECK_FALSE(registry.Contains(uvpp::v1::MODULE_RPC, 3));
  CHECK_FALSE(registry.Contains(uvpp::v1::MODULE_CONFIG, 1));
  CHECK_EQ(*registry.Name(uvpp::v1::MODULE_RPC, 1), std::string("uvpp.v1.Error"));
  CHECK_FALSE(registry.Name(uvpp::v1::MODULE_RPC, 9).has_value());

  // Duplicate slot, msg_type 0, empty name and unspecified module are refused.
  CHECK_FALSE(registry.Register<uvpp::v1::Error>(uvpp::v1::MODULE_RPC, 1, "dup"));
  CHECK_FALSE(registry.Register<uvpp::v1::Empty>(uvpp::v1::MODULE_RPC, 0, "zero"));
  CHECK_FALSE(registry.Register<uvpp::v1::Empty>(uvpp::v1::MODULE_RPC, 3, ""));
  CHECK_FALSE(registry.Register<uvpp::v1::Empty>(uvpp::v1::MODULE_UNSPECIFIED, 1, "x"));
  CHECK_EQ(registry.size(), static_cast<std::size_t>(2));

  // Round-trip a registered message through the registry.
  uvpp::v1::Error err;
  err.set_code(503);
  err.set_message("busy");
  err.set_retry_after_ms(1500);
  const std::string payload = err.SerializeAsString();
  auto decoded = registry.Decode(uvpp::v1::MODULE_RPC, 1, Bytes(payload));
  CHECK_TRUE(decoded.has_value());
  const auto* as_error = static_cast<const uvpp::v1::Error*>(decoded.value().get());
  CHECK_EQ(as_error->code(), 503u);
  CHECK_EQ(std::string(as_error->message()), std::string("busy"));
  CHECK_EQ(as_error->retry_after_ms(), 1500ULL);

  // Empty body is valid for Empty.
  auto empty = registry.Decode(uvpp::v1::MODULE_RPC, 2, Bytes(std::string()));
  CHECK_TRUE(empty.has_value());

  // Unregistered slot -> ENOTSUP, malformed payload -> EPROTO, oversize -> EMSGSIZE.
  CHECK_TRUE(uvpp::IsError(registry.Decode(uvpp::v1::MODULE_RPC, 9, Bytes(payload)), UV_ENOTSUP));
  CHECK_TRUE(uvpp::IsError(registry.Decode(uvpp::v1::MODULE_RPC, 1, Bytes(std::string("\xff", 1))),
                           UV_EPROTO));
  const std::string too_big(kMaxEnvelopeBytes + 1, '\0');
  CHECK_TRUE(uvpp::IsError(registry.Decode(uvpp::v1::MODULE_RPC, 1, Bytes(too_big)), UV_EMSGSIZE));
}