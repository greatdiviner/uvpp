// uvpp - cross-language golden wire fixtures (PLAN-PROTOBUF §7.1).
//
// `tests/proto_golden/uvpp_v1.golden` pins a few wire byte strings that the
// python checker (`scripts/ci/check_proto_golden.py`, protoc --python_out)
// decodes independently. This test is the C++ half: protobuf-lite must produce
// exactly those bytes and decode them back to the same field values.
//
// Built only with UVPP_PROTOBUF=ON.
//
// SPDX-License-Identifier: MIT

#include <uvpp/proto.h>
#include <uvpp/v1/envelope.pb.h>
#include <uvpp/v1/signaling.pb.h>

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "test_framework.h"

namespace {

struct GoldenBlock {
  std::string name;
  std::string message;
  std::string hex;
  std::vector<std::pair<std::string, std::string>> fields;
};

std::vector<GoldenBlock> LoadGolden() {
  std::vector<GoldenBlock> blocks;
  const std::string path = std::string(UVPP_SOURCE_DIR) + "/tests/proto_golden/uvpp_v1.golden";
  std::ifstream in(path);
  CHECK_TRUE(in.is_open());
  std::string line;
  GoldenBlock* cur = nullptr;
  while (std::getline(in, line)) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    if (line.front() == '[' && line.back() == ']') {
      blocks.push_back(GoldenBlock{line.substr(1, line.size() - 2), "", "", {}});
      cur = &blocks.back();
      continue;
    }
    if (cur == nullptr) continue;
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = line.substr(0, eq);
    const std::string value = line.substr(eq + 1);
    if (key == "hex") {
      cur->hex = value;
    } else if (key == "message") {
      cur->message = value;
    } else {
      cur->fields.emplace_back(key, value);
    }
  }
  return blocks;
}

std::string HexToBytes(const std::string& hex) {
  std::string out;
  out.reserve(hex.size() / 2);
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
    const int hi = nibble(hex[i]);
    const int lo = nibble(hex[i + 1]);
    if (hi < 0 || lo < 0) return std::string();
    out.push_back(static_cast<char>((hi << 4) | lo));
  }
  return out;
}

}  // namespace

UVPP_TEST(proto_golden, envelope_minimal_matches_fixture) {
  const auto blocks = LoadGolden();
  const GoldenBlock* found = nullptr;
  for (const auto& b : blocks) {
    if (b.name == "envelope_minimal") found = &b;
  }
  CHECK_TRUE(found != nullptr);
  if (found == nullptr) return;
  CHECK_EQ(found->hex.size() % 2, std::size_t{0});

  // Same message the fixture describes: header{wire_version=1, module=INDEX,
  // msg_type=7, request_id=42} + payload "hi".
  uvpp::v1::Envelope env;
  const std::string wire = HexToBytes(found->hex);
  CHECK_TRUE(env.ParseFromString(wire));
  const auto& h = env.header();
  CHECK_EQ(h.wire_version(), 1u);
  CHECK_EQ(static_cast<int>(h.module()), static_cast<int>(uvpp::v1::MODULE_INDEX));
  CHECK_EQ(h.msg_type(), 7u);
  CHECK_EQ(h.request_id(), 42u);
  CHECK_EQ(env.payload(), std::string("hi"));

  // protobuf-lite re-emits the exact same bytes (field numbers + wire types).
  CHECK_EQ(env.SerializeAsString(), wire);

  // And the public Decode path accepts it too.
  auto decoded = uvpp::proto::Decode(std::string_view(wire));
  CHECK_TRUE(decoded.has_value());
  if (decoded) CHECK_EQ(decoded.value().header().request_id(), 42u);
}

UVPP_TEST(proto_golden, signaling_frame_matches_fixture) {
  const auto blocks = LoadGolden();
  const GoldenBlock* found = nullptr;
  for (const auto& b : blocks) {
    if (b.name == "signaling_frame") found = &b;
  }
  CHECK_TRUE(found != nullptr);
  if (found == nullptr) return;

  const std::string wire = HexToBytes(found->hex);
  uvpp::v1::SignalingFrame frame;
  frame.set_protocol_version(1);
  frame.set_ack(5);
  frame.set_flags(6);
  frame.set_body("body");
  CHECK_EQ(frame.SerializeAsString(), wire);

  CHECK_TRUE(frame.ParseFromString(wire));
  CHECK_EQ(frame.protocol_version(), 1u);
  CHECK_EQ(frame.ack(), 5u);
  CHECK_EQ(frame.flags(), 6u);
  CHECK_EQ(frame.body(), std::string("body"));
}