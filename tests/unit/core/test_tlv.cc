// Tests for tlv:: - the tagged field codec that carries signaling::'s message bodies.
//
// These are pure functions over byte strings: no loop, no coroutines, no I/O.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/core/tlv.h>

#include <uv.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using uvpp::tlv::CopyUnknown;
using uvpp::tlv::Field;
using uvpp::tlv::Limits;
using uvpp::tlv::Map;
using uvpp::tlv::Reader;
using uvpp::tlv::Writer;

/// Builds a body from (tag, value) pairs and returns it.
std::string Body(std::initializer_list<std::pair<std::uint32_t, std::string_view>> fields) {
  std::string out;
  Writer writer(&out);
  for (const auto& field : fields) {
    writer.WriteBytes(field.first, field.second);
  }
  return out;
}

}  // namespace

UVPP_TEST(tlv, round_trip_preserves_order_and_values) {
  const std::string body = Body({{0x01, "hello"}, {0x100, ""}, {0x101, "world"}});

  auto map = Map::Parse(body);
  CHECK(map.has_value());
  CHECK_EQ(map->size(), std::size_t(3));

  CHECK_EQ((*map).fields()[0].tag, 0x01u);
  CHECK_EQ((*map).fields()[0].value, std::string_view("hello"));
  CHECK_EQ((*map).fields()[1].tag, 0x100u);
  CHECK_EQ((*map).fields()[1].value, std::string_view(""));
  CHECK_EQ((*map).fields()[2].tag, 0x101u);
  CHECK_EQ((*map).fields()[2].value, std::string_view("world"));

  auto missing = (*map).GetBytes(0x7f);
  CHECK(!missing);
  CHECK_EQ(missing.error(), UV_ENOENT);

  auto present = (*map).GetBytes(0x101);
  CHECK(present.has_value());
  CHECK_EQ(*present, std::string_view("world"));
}

UVPP_TEST(tlv, protocol_tag_boundary) {
  const std::string body = Body({{0xff, "a"}, {0x100, "b"}});
  auto map = Map::Parse(body);
  CHECK(map.has_value());
  CHECK((*map).Find(0xff)->is_protocol_tag());
  CHECK(!(*map).Find(0x100)->is_protocol_tag());
  CHECK_EQ(uvpp::tlv::kProtocolTagMax, 0xffu);
}

UVPP_TEST(tlv, small_field_costs_three_bytes) {
  // tag 0x01 + len 0x02 + "hi": the whole point of varint framing.
  std::string out;
  Writer writer(&out);
  writer.WriteBytes(0x01, "hi");
  CHECK_EQ(out, std::string("\x01\x02hi", 4));
  CHECK_EQ(writer.size(), std::size_t(4));
  CHECK(writer.ok());
}

UVPP_TEST(tlv, uint_values_are_varints_and_read_back) {
  std::string out;
  Writer writer(&out);
  writer.WriteUint(0x10, 0);
  writer.WriteUint(0x11, 300);
  writer.WriteUint(0x12, 0xFFFFFFFFFFFFFFFFull);
  CHECK(writer.ok());

  auto map = Map::Parse(out);
  CHECK(map.has_value());
  // Bound to names on purpose: `GetUint(...)` returns a temporary `Result`, and a
  // reference to `.value()` of a temporary does not outlive the semicolon.
  const auto zero = (*map).GetUint(0x10);
  const auto three_hundred = (*map).GetUint(0x11);
  const auto max = (*map).GetUint(0x12);
  CHECK(zero.has_value());
  CHECK(three_hundred.has_value());
  CHECK(max.has_value());
  CHECK_EQ(*zero, std::uint64_t(0));
  CHECK_EQ(*three_hundred, std::uint64_t(300));
  CHECK_EQ(*max, 0xFFFFFFFFFFFFFFFFull);
  CHECK_EQ((*map).GetUint(0x13, 7), std::uint64_t(7));

  // A fixed-width value is not a varint; guessing would silently truncate it.
  const std::string fixed_body = Body({{0x20, std::string_view("\x01\x00\x00\x00", 4)}});
  auto fixed = Map::Parse(fixed_body);
  CHECK(fixed.has_value());
  auto bad = (*fixed).GetUint(0x20);
  CHECK(!bad);
  CHECK_EQ(bad.error(), UV_EPROTO);
}

UVPP_TEST(tlv, tag_zero_is_rejected_on_both_sides) {
  const std::string zero_tag("\x00\x00", 2);
  auto map = Map::Parse(zero_tag);
  CHECK(!map);
  CHECK_EQ(map.error(), UV_EPROTO);

  std::string out;
  Writer writer(&out);
  writer.WriteBytes(0, "x");
  CHECK(!writer.ok());
  CHECK_EQ(writer.error(), UV_EPROTO);
  CHECK_EQ(out.size(), std::size_t(0));
}

UVPP_TEST(tlv, truncated_bodies_are_protocol_errors) {
  // Length says 5, only 2 bytes follow.
  const std::string body("\x01\x05hi", 4);
  auto map = Map::Parse(body);
  CHECK(!map);
  CHECK_EQ(map.error(), UV_EPROTO);

  // Tag varint with the continuation bit set and nothing after it.
  const std::string half_tag("\x81", 1);
  auto tag = Map::Parse(half_tag);
  CHECK(!tag);
  CHECK_EQ(tag.error(), UV_EPROTO);

  // Length varint truncated in the same way.
  const std::string half_len("\x01\x82", 2);
  auto len = Map::Parse(half_len);
  CHECK(!len);
  CHECK_EQ(len.error(), UV_EPROTO);
}

UVPP_TEST(tlv, overlong_varints_are_rejected) {
  // 0x80 0x00 is "0" in two bytes. Accepting it would give one tag two encodings.
  const std::string overlong_tag("\x80\x00\x00", 3);
  auto tag = Map::Parse(overlong_tag);
  CHECK(!tag);
  CHECK_EQ(tag.error(), UV_EPROTO);

  const std::string overlong_len("\x01\x80\x00", 3);
  auto len = Map::Parse(overlong_len);
  CHECK(!len);
  CHECK_EQ(len.error(), UV_EPROTO);

  // Canonical multi-byte values still work: 300 = 0xAC 0x02.
  const std::string big_tag = Body({{300, "v"}});
  auto ok = Map::Parse(big_tag);
  CHECK(ok.has_value());
  CHECK_EQ((*ok).fields()[0].tag, 300u);
}

UVPP_TEST(tlv, tag_above_32_bits_is_rejected) {
  // varint for 0x1_0000_0000: one digit past the tag space.
  const std::string body("\x80\x80\x80\x80\x10\x00", 6);
  auto map = Map::Parse(body);
  CHECK(!map);
  CHECK_EQ(map.error(), UV_EPROTO);
}

UVPP_TEST(tlv, field_size_limit_is_enforced_on_read_and_write) {
  Limits limits;
  limits.max_field_bytes = 8;

  const std::string too_big = Body({{0x01, "0123456789"}});
  auto map = Map::Parse(too_big, limits);
  CHECK(!map);
  CHECK_EQ(map.error(), UV_EMSGSIZE);

  std::string out;
  Writer writer(&out, limits);
  writer.WriteBytes(0x01, "0123456789");
  CHECK(!writer.ok());
  CHECK_EQ(writer.error(), UV_EMSGSIZE);
  CHECK_EQ(out.size(), std::size_t(0));
}

UVPP_TEST(tlv, field_count_limit_is_enforced) {
  Limits limits;
  limits.max_fields = 2;
  const std::string too_many = Body({{1, "a"}, {2, "b"}, {3, "c"}});
  auto map = Map::Parse(too_many, limits);
  CHECK(!map);
  CHECK_EQ(map.error(), UV_E2BIG);
}

UVPP_TEST(tlv, writer_total_limit_rolls_back_the_failed_field) {
  Limits limits;
  limits.max_bytes = 6;

  std::string out;
  Writer writer(&out, limits);
  writer.WriteBytes(0x01, "ab");  // 4 bytes
  CHECK(writer.ok());
  writer.WriteBytes(0x02, "ab");  // would need 4 more
  CHECK(!writer.ok());
  CHECK_EQ(writer.error(), UV_EMSGSIZE);
  // The first field is intact and nothing of the second was appended.
  CHECK_EQ(out, std::string("\x01\x02" "ab", 4));
}

UVPP_TEST(tlv, writer_is_sticky_after_failure) {
  std::string out;
  Writer writer(&out);
  writer.WriteBytes(0, "x");
  CHECK(!writer.ok());
  writer.WriteBytes(0x01, "y");
  writer.WriteUint(0x02, 1);
  CHECK_EQ(writer.error(), UV_EPROTO);
  CHECK_EQ(out.size(), std::size_t(0));
  CHECK_EQ(writer.size(), std::size_t(0));
}

UVPP_TEST(tlv, duplicate_tags_are_rejected_unless_allowed) {
  const std::string body = Body({{0x05, "a"}, {0x05, "b"}});

  auto strict = Map::Parse(body);
  CHECK(!strict);
  CHECK_EQ(strict.error(), UV_EPROTO);

  auto relaxed = Map::Parse(body, Limits{}, true);
  CHECK(relaxed.has_value());
  CHECK_EQ(relaxed->size(), std::size_t(2));
  CHECK_EQ((*relaxed).Find(0x05)->value, std::string_view("a"));
}

UVPP_TEST(tlv, unknown_fields_survive_a_decode_reencode_cycle) {
  // A message from a newer peer: tags 1 and 2 are ours, tag 0x200 is not.
  const std::string wire = Body({{0x01, "keep"}, {0x200, "future"}, {0x02, "us"}});
  auto map = Map::Parse(wire);
  CHECK(map.has_value());

  auto one = (*map).GetBytes(0x01);
  auto two = (*map).GetBytes(0x02);
  CHECK(one.has_value());
  CHECK(two.has_value());

  std::string out;
  Writer writer(&out);
  writer.WriteBytes(0x01, *one);
  writer.WriteBytes(0x02, *two);
  CopyUnknown(*map, {0x01, 0x02}, &writer);
  CHECK(writer.ok());

  // Becomes: our two fields in our order, then the unknown field byte for byte.
  CHECK_EQ(out, Body({{0x01, "keep"}, {0x02, "us"}, {0x200, "future"}}));
}

UVPP_TEST(tlv, raw_passthrough_is_validated) {
  std::string out;
  Writer writer(&out);

  // Two fields in one raw blob: not a single field, so it is refused rather than copied.
  writer.WriteRaw(Body({{0x01, "a"}, {0x02, "b"}}));
  CHECK(!writer.ok());
  CHECK_EQ(writer.error(), UV_EPROTO);
  CHECK_EQ(out.size(), std::size_t(0));

  std::string good;
  Writer builder(&good);
  builder.WriteBytes(0x30, "field");
  CHECK(builder.ok());

  std::string copy;
  Writer passthrough(&copy);
  passthrough.WriteRaw(good);
  CHECK(passthrough.ok());
  CHECK_EQ(copy, good);
  CHECK_EQ(passthrough.error(), 0);
}

UVPP_TEST(tlv, reader_iterates_and_reports_end) {
  const std::string body = Body({{1, "x"}, {2, "y"}});
  Reader reader(body);
  Field field;
  CHECK(reader.Next(&field).has_value());
  CHECK_EQ(field.tag, 1u);
  CHECK((reader.Next(&field).has_value()));
  CHECK_EQ(field.tag, 2u);
  auto end = reader.Next(&field);
  CHECK(end.has_value());
  CHECK(!*end);
  CHECK_EQ(reader.remaining(), std::size_t(0));
  CHECK_EQ(reader.fields(), std::size_t(2));
}

UVPP_TEST(tlv, empty_body_parses_to_empty_map) {
  auto map = Map::Parse(std::string_view());
  CHECK(map.has_value());
  CHECK_EQ(map->size(), std::size_t(0));

  Reader reader{std::string_view()};
  Field field;
  auto more = reader.Next(&field);
  CHECK(more.has_value());
  CHECK(!*more);
}
