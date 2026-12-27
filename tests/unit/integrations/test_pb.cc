// uvpp integrations — protobuf encoder tests (PLAN-INTEGRATIONS §17.1).
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/pb.h>

#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "test_framework.h"

namespace {

using uvpp::integrations::pb::AppendVarint;
using uvpp::integrations::pb::VarintSize;
using uvpp::integrations::pb::Writer;

std::string Hex(const std::string& bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const char ch : bytes) {
    const auto b = static_cast<unsigned char>(ch);
    out.push_back(kDigits[b >> 4]);
    out.push_back(kDigits[b & 0x0F]);
  }
  return out;
}

std::string HexOf(std::string_view bytes) { return Hex(std::string(bytes)); }

}  // namespace

UVPP_TEST(integrations_pb, varint_size_and_bytes_agree) {
  const std::array<std::uint64_t, 6> values{
      1u, 127u, 128u, 16383u, 16384u, std::numeric_limits<std::uint64_t>::max()};
  for (const std::uint64_t value : values) {
    std::string encoded;
    AppendVarint(&encoded, value);
    CHECK_EQ(encoded.size(), VarintSize(value));
  }
  std::string encoded;
  AppendVarint(&encoded, 300u);
  CHECK_EQ(Hex(encoded), std::string("ac02"));
  encoded.clear();
  AppendVarint(&encoded, std::numeric_limits<std::uint64_t>::max());
  CHECK_EQ(encoded.size(), static_cast<std::size_t>(10));
  CHECK_EQ(static_cast<unsigned char>(encoded.back()), static_cast<unsigned char>(0x01));
}

UVPP_TEST(integrations_pb, negative_int32_is_ten_byte_varint_and_sint_is_zigzag) {
  Writer int_writer;
  int_writer.Int32(1, -1);
  CHECK_EQ(HexOf(int_writer.bytes()), std::string("08ffffffffffffffffff01"));

  Writer sint32_writer;
  sint32_writer.Sint32(1, -1);
  CHECK_EQ(HexOf(sint32_writer.bytes()), std::string("0801"));
  Writer sint32_positive;
  sint32_positive.Sint32(1, 1);
  CHECK_EQ(HexOf(sint32_positive.bytes()), std::string("0802"));

  Writer sint64_writer;
  sint64_writer.Sint64(1, -1);
  CHECK_EQ(HexOf(sint64_writer.bytes()), std::string("0801"));
  Writer int64_writer;
  int64_writer.Varint(1, static_cast<std::uint64_t>(std::int64_t{-2}));
  CHECK_EQ(int64_writer.bytes().size(), static_cast<std::size_t>(11));
}

UVPP_TEST(integrations_pb, string_bytes_and_nested_message_lengths_are_consistent) {
  Writer writer;
  const std::string payload = "hello";
  writer.String(2, payload);
  writer.Bytes(3, std::string_view("\x00\x01\x02", 3));
  CHECK_EQ(HexOf(writer.bytes()), std::string("120568656c6c6f1a03000102"));

  Writer nested;
  nested.String(1, "abc");  // 0a 03 61 62 63 -> 5 bytes
  Writer outer;
  outer.Message(4, nested);
  CHECK_EQ(outer.bytes().size(), static_cast<std::size_t>(1 + VarintSize(nested.bytes().size()) + 5));
  CHECK_EQ(static_cast<unsigned char>(outer.bytes()[0]), static_cast<unsigned char>(0x22));
  CHECK_EQ(static_cast<unsigned char>(outer.bytes()[1]), static_cast<unsigned char>(5));

  Writer via_callback;
  via_callback.Message(4, [](Writer& w) { w.String(1, "abc"); });
  CHECK_EQ(HexOf(via_callback.bytes()), HexOf(outer.bytes()));
}

UVPP_TEST(integrations_pb, packed_repeated_matches_raw_concatenation_and_empty_is_omitted) {
  const std::array<std::uint64_t, 3> values{1u, 300u, 16384u};
  Writer packed;
  packed.PackedVarint(5, values);
  std::string raw;
  for (const std::uint64_t v : values) AppendVarint(&raw, v);
  Writer expected;
  expected.Bytes(5, raw);
  CHECK_EQ(HexOf(packed.bytes()), HexOf(expected.bytes()));

  const std::array<double, 2> doubles{1.0, -2.0};
  Writer packed_double;
  packed_double.PackedDouble(6, doubles);
  std::string raw_double;
  for (const double v : doubles) {
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(v));
    // Avoid <bit> in the test? C++20/23 provides std::bit_cast; this test file
    // is compiled as C++23 like the rest of uvpp.
    bits = std::bit_cast<std::uint64_t>(v);
    for (int i = 0; i < 8; ++i) raw_double.push_back(static_cast<char>((bits >> (8 * i)) & 0xFF));
  }
  Writer expected_double;
  expected_double.Bytes(6, raw_double);
  CHECK_EQ(HexOf(packed_double.bytes()), HexOf(expected_double.bytes()));

  Writer empty;
  empty.PackedVarint(5, std::span<const std::uint64_t>());
  empty.PackedDouble(6, std::span<const double>());
  CHECK_TRUE(empty.bytes().empty());
}

UVPP_TEST(integrations_pb, double_and_float_are_explicit_little_endian) {
  Writer writer;
  writer.Double(1, 1.0);
  CHECK_EQ(HexOf(writer.bytes()), std::string("09000000000000f03f"));
  Writer float_writer;
  float_writer.Float(2, 1.0f);
  CHECK_EQ(HexOf(float_writer.bytes()), std::string("150000803f"));
}

UVPP_TEST(integrations_pb, write_request_golden_bytes_match_protoc) {
  // Golden produced by:
  //   protoc --encode=prometheus.WriteRequest proto/prometheus.proto <<'EOF'
  //   timeseries { labels { name: "__name__" value: "up" }
  //                samples { value: 1.0 timestamp: 1700000000000 } }
  //   EOF
  // proto: Sample{double value=1; int64 timestamp=2;}
  //        Label{string name=1; string value=2;}
  //        TimeSeries{repeated Label labels=1; repeated Sample samples=2;}
  //        WriteRequest{repeated TimeSeries timeseries=1;}
  // Expected canonical golden (empty repeated fields omitted):
  const std::string golden =
      "0a220a0e0a085f5f6e616d655f5f12027570121009000000000000f03f1080d095ffbc31";
  Writer label;
  label.String(1, "__name__");
  label.String(2, "up");
  CHECK_EQ(label.bytes().size(), static_cast<std::size_t>(14));

  Writer sample;
  sample.Double(1, 1.0);
  sample.Varint(2, 1700000000000ull);
  CHECK_EQ(sample.bytes().size(), static_cast<std::size_t>(16));

  Writer timeseries;
  timeseries.Message(1, label);
  timeseries.Message(2, sample);
  CHECK_EQ(timeseries.bytes().size(), static_cast<std::size_t>(34));

  Writer request;
  request.Message(1, timeseries);
  CHECK_EQ(static_cast<std::size_t>(request.bytes().size()), golden.size() / 2);
  CHECK_EQ(HexOf(request.bytes()), golden);
  CHECK_EQ(HexOf(request.bytes()),
           std::string("0a220a0e0a085f5f6e616d655f5f12027570121009000000000000f03f1080d095"
                       "ffbc31"));
}
