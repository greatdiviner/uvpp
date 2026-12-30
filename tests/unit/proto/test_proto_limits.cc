// uvpp - the five caps from PLAN-PROTOBUF §7.3, each with its own rejection case.
//
//   1. 4 MiB frame  -> UV_EMSGSIZE (before parsing)
//   2. 64 KiB string -> UV_EMSGSIZE (per-field check on the write side)
//   3. 4096 repeated -> UV_E2BIG    (heat report deltas)
//   4. 8 nesting depth -> configured on every Decode entry; v1 schemas top out at
//      depth 3 (ModulePacket -> ModuleHeader -> map entry), so the rejection here
//      is a crafted deep wire that must not crash or validate.
//   5. varint bomb  -> length claims larger than the buffer / overflow varints are
//      UV_EPROTO; total decode work is bounded by the 4 MiB frame cap.
//
// proto-module file: only depends on uvpp::proto (layer check forbids proto -> pcdn).
// The two value-message halves (64 KiB deploy string, 4096 heat deltas) live in
// tests/unit/pcdn/test_pcdn_proto_limits.cc, which is allowed to include pcdn.
//
// SPDX-License-Identifier: MIT

#include <uvpp/proto.h>
#include <uvpp/v1/envelope.pb.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "test_framework.h"

namespace {

using uvpp::IsError;
using uvpp::proto::kMaxEnvelopeBytes;

std::span<const std::uint8_t> Bytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

}  // namespace

// 1. 4 MiB frame cap — both directions.
UVPP_TEST(proto_limits, frame_cap_4mib) {
  const std::string huge(kMaxEnvelopeBytes + 1, '\0');
  CHECK_TRUE(IsError(uvpp::proto::Decode(Bytes(huge)), UV_EMSGSIZE));

  uvpp::v1::Envelope env;
  auto* h = env.mutable_header();
  h->set_wire_version(1);
  h->set_module(uvpp::v1::MODULE_INDEX);
  h->set_msg_type(1);
  h->set_payload_encoding(0);
  env.set_payload(std::string(kMaxEnvelopeBytes, 'x'));
  CHECK_TRUE(IsError(uvpp::proto::Encode(env), UV_EMSGSIZE));
}

// 2. 64 KiB string cap — header's tighter named field (trace_id 64 B). The generic
//    64 KiB value-string cap is exercised in the pcdn file.
UVPP_TEST(proto_limits, trace_id_cap) {
  uvpp::v1::EnvelopeHeader header;
  header.set_wire_version(1);
  header.set_module(uvpp::v1::MODULE_INDEX);
  header.set_msg_type(1);
  header.set_trace_id(std::string(uvpp::proto::kMaxTraceIdBytes + 1, 't'));
  CHECK_TRUE(IsError(uvpp::proto::Validate(header), UV_EMSGSIZE));

}

// 4. Nesting depth — the cap is set on every Decode entry (8); v1 schemas reach
//    only 3 levels, so a crafted 40-level wire must be rejected (or skipped as
//    unknown fields) without crash, and never validate into a live Envelope.
UVPP_TEST(proto_limits, nesting_depth_cap) {
  CHECK_EQ(uvpp::proto::kMaxNestingDepth, 8);
  std::string nested;
  for (int i = 0; i < 40; ++i) {
    std::string next;
    next.push_back('\x0a');  // field 1, length-delimited
    next.push_back(static_cast<char>(nested.size()));
    next.append(nested);
    nested = std::move(next);
  }
  CHECK_EQ(nested.size() <= 255, true);
  auto decoded = uvpp::proto::Decode(std::string_view(nested));
  CHECK_TRUE(!decoded.has_value());  // 没有合法 header（wire_version=0 -> ENOTSUP）
}

// 5. varint bomb — a length prefix claiming more bytes than the buffer, and an
//    overflow varint, are both UV_EPROTO before any allocation.
UVPP_TEST(proto_limits, varint_bomb_rejected) {
  // field 1 (length-delimited) claiming 2^63-1 bytes.
  const std::string huge_len("\x0a\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01", 11);
  CHECK_TRUE(IsError(uvpp::proto::Decode(std::string_view(huge_len)), UV_EPROTO));

  // varint that never terminates: 12 continuation bytes.
  const std::string endless("\x08\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80", 12);
  CHECK_TRUE(IsError(uvpp::proto::Decode(std::string_view(endless)), UV_EPROTO));

  // 4 MiB of 2-byte fields would be ~2M decode steps; the byte cap rejects it
  // before parsing starts, so no step counter is needed.
  std::string bomb;
  bomb.reserve(kMaxEnvelopeBytes + 2);
  for (std::size_t i = 0; i < kMaxEnvelopeBytes / 2 + 1; ++i) bomb.append("\x08\x01", 2);
  CHECK_TRUE(IsError(uvpp::proto::Decode(Bytes(bomb)), UV_EMSGSIZE));
}