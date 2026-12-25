// Tests for uvpp::util::codec - the unified binary serialization utility.
//
// Pure functions over byte buffers: no loop, no coroutines, no I/O.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/util/codec.h>

#include <uv.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "test_framework.h"

namespace {

using uvpp::util::codec::CodecLimits;
using uvpp::util::codec::reader;
using uvpp::util::codec::writer;

std::span<const std::uint8_t> BytesOf(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

std::span<std::uint8_t> MutableBytesOf(std::string& s) {
  return std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(s.data()), s.size());
}

}  // namespace

UVPP_TEST(util_codec, float_bit_patterns_and_string_edge_cases) {
  const float specials[] = {0.0f, -0.0f, 1.0f, -1.0f, 3.1415927f,
                            std::numeric_limits<float>::infinity(),
                            -std::numeric_limits<float>::infinity()};
  for (const float value : specials) {
    std::uint8_t buf[8] = {};
    uvpp::util::codec::store_f32_be(buf, value);
    const float back = uvpp::util::codec::load_f32_be(buf);
    CHECK_EQ(std::bit_cast<std::uint32_t>(back), std::bit_cast<std::uint32_t>(value));
    uvpp::util::codec::store_f64_le(buf, static_cast<double>(value));
    const double dback = uvpp::util::codec::load_f64_le(buf);
    CHECK_EQ(std::bit_cast<std::uint64_t>(dback),
             std::bit_cast<std::uint64_t>(static_cast<double>(value)));
  }
  // NaN payload is preserved verbatim with bit_cast-based conversion.
  const std::uint32_t nan_bits = 0x7fc01234u;
  std::uint8_t nbuf[4] = {};
  uvpp::util::codec::store_u32_be(nbuf, nan_bits);
  const float nan_value = uvpp::util::codec::load_f32_be(nbuf);
  CHECK_TRUE(std::isnan(nan_value));
  CHECK_EQ(std::bit_cast<std::uint32_t>(nan_value), nan_bits);

  std::string buf(128, '\0');
  writer w(MutableBytesOf(buf));
  w.string("").string(std::string_view("a\0b", 3)).string("你好");
  CHECK_TRUE(w.ok());

  reader r(std::span<const std::uint8_t>(MutableBytesOf(buf).data(), w.size()));
  auto empty = r.string();
  CHECK_TRUE(static_cast<bool>(empty));
  CHECK_EQ(empty->size(), std::size_t{0});
  auto nul = r.string();
  CHECK_TRUE(static_cast<bool>(nul));
  CHECK_EQ(nul->size(), std::size_t{3});
  CHECK_EQ((*nul)[1], '\0');
  CHECK_TRUE(*nul == std::string_view("a\0b", 3));
  auto utf8 = r.string();
  CHECK_TRUE(static_cast<bool>(utf8));
  CHECK_TRUE(*utf8 == std::string_view("你好"));
}

UVPP_TEST(util_codec, ordered_containers_encode_stably_and_unordered_only_round_trip) {
  const std::map<std::string, std::uint32_t> m = {{"b", 2}, {"a", 1}};
  std::string b1(64, '\0');
  std::string b2(64, '\0');
  writer w1(MutableBytesOf(b1));
  writer w2(MutableBytesOf(b2));
  w1.map_be<std::string, std::uint32_t>(m);
  w2.map_be<std::string, std::uint32_t>(m);
  CHECK_TRUE(w1.ok());
  CHECK_TRUE(w2.ok());
  CHECK_EQ(w1.size(), w2.size());
  CHECK_TRUE(std::equal(b1.begin(), b1.begin() + w1.size(), b2.begin()));

  const std::set<std::int32_t> s = {3, 1, 2};
  std::string sb1(64, '\0');
  std::string sb2(64, '\0');
  writer sw1(MutableBytesOf(sb1));
  writer sw2(MutableBytesOf(sb2));
  sw1.set_be<std::int32_t>(s);
  sw2.set_be<std::int32_t>(s);
  CHECK_TRUE(sw1.ok());
  CHECK_TRUE(sw2.ok());
  CHECK_EQ(sw1.size(), sw2.size());
  CHECK_TRUE(std::equal(sb1.begin(), sb1.begin() + sw1.size(), sb2.begin()));

  const std::unordered_map<std::string, std::uint32_t> um = {{"k1", 7}, {"k2", 8}, {"k3", 9}};
  std::string ubuf(128, '\0');
  writer uw(MutableBytesOf(ubuf));
  uw.unordered_map_le<std::string, std::uint32_t>(um);
  CHECK_TRUE(uw.ok());
  reader ur(std::span<const std::uint8_t>(MutableBytesOf(ubuf).data(), uw.size()));
  auto back = ur.unordered_map_le<std::string, std::uint32_t>();
  CHECK_TRUE(static_cast<bool>(back));
  CHECK_TRUE(*back == um);
}

UVPP_TEST(util_codec, primitives_are_explicit_endian_and_unaligned) {
  const std::uint8_t bytes[4] = {0x01, 0x02, 0x03, 0x04};
  CHECK_EQ(uvpp::util::codec::load_u32_be(bytes), 0x01020304u);
  CHECK_EQ(uvpp::util::codec::load_u32_le(bytes), 0x04030201u);
  CHECK_EQ(uvpp::util::codec::load_u16_be(bytes), 0x0102u);
  CHECK_EQ(uvpp::util::codec::load_u16_le(bytes), 0x0201u);

  const std::uint8_t eight[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
  CHECK_EQ(uvpp::util::codec::load_u64_be(eight), 0x0102030405060708ull);
  CHECK_EQ(uvpp::util::codec::load_u64_le(eight), 0x0807060504030201ull);

  std::uint8_t out[8] = {};
  uvpp::util::codec::store_u32_be(out, 0x01020304u);
  CHECK_EQ(out[0], std::uint8_t{0x01});
  CHECK_EQ(out[3], std::uint8_t{0x04});
  uvpp::util::codec::store_u64_le(out, 0x0102030405060708ull);
  CHECK_EQ(out[0], std::uint8_t{0x08});
  CHECK_EQ(out[7], std::uint8_t{0x01});

  // IEEE-754 float bit pattern round-trips in both byte orders.
  std::uint8_t fbuf[4] = {};
  uvpp::util::codec::store_f32_be(fbuf, 1.0f);
  CHECK_EQ(fbuf[0], std::uint8_t{0x3f});
  CHECK_EQ(fbuf[1], std::uint8_t{0x80});
  CHECK_EQ(uvpp::util::codec::load_f32_be(fbuf), 1.0f);
  uvpp::util::codec::store_f64_le(out, 3.14);
  CHECK_EQ(uvpp::util::codec::load_f64_le(out), 3.14);
}

UVPP_TEST(util_codec, varint_round_trips_and_rejects_malformed_input) {
  const std::uint64_t values[] = {0,
                                  1,
                                  127,
                                  128,
                                  300,
                                  16383,
                                  16384,
                                  0xffffffffull,
                                  0xffffffffffull,
                                  ~std::uint64_t{0}};
  for (const std::uint64_t value : values) {
    std::uint8_t buf[10] = {};
    const std::size_t n = uvpp::util::codec::EncodeVarint(value, buf);
    CHECK_EQ(n, uvpp::util::codec::VarintSize(value));
    std::size_t consumed = 0;
    auto decoded = uvpp::util::codec::DecodeVarint(
        std::span<const std::uint8_t>(buf, n), &consumed);
    CHECK_TRUE(static_cast<bool>(decoded));
    CHECK_EQ(*decoded, value);
    CHECK_EQ(consumed, n);
  }

  // Truncated varint -> UV_EINVAL, cursor untouched.
  const std::uint8_t truncated[] = {0x80, 0x80};
  std::size_t consumed = 99;
  auto e1 = uvpp::util::codec::DecodeVarint(std::span<const std::uint8_t>(truncated, 2), &consumed);
  CHECK_TRUE(!e1);
  CHECK_EQ(e1.error(), static_cast<int>(UV_EINVAL));
  CHECK_EQ(consumed, std::size_t{99});

  // Non-canonical / overlong encoding is rejected in strict mode (default).
  const std::uint8_t overlong[] = {0x80, 0x00};
  auto strict = uvpp::util::codec::DecodeVarint(std::span<const std::uint8_t>(overlong, 2));
  CHECK_TRUE(!strict);
  CHECK_EQ(strict.error(), static_cast<int>(UV_EPROTO));

  std::size_t lenient_used = 0;
  auto lenient = uvpp::util::codec::DecodeVarint(std::span<const std::uint8_t>(overlong, 2),
                                                 &lenient_used, /*strict=*/false);
  CHECK_TRUE(static_cast<bool>(lenient));
  CHECK_EQ(*lenient, std::uint64_t{0});
  CHECK_EQ(lenient_used, std::size_t{2});

  // 10th byte with value > 1 overflows uint64_t.
  std::uint8_t overflow[10];
  for (int i = 0; i < 9; ++i) overflow[i] = 0x80;
  overflow[9] = 0x02;
  auto e2 = uvpp::util::codec::DecodeVarint(std::span<const std::uint8_t>(overflow, 10));
  CHECK_TRUE(!e2);
  CHECK_EQ(e2.error(), static_cast<int>(UV_EPROTO));

  // More than 10 bytes with continuation bits set is malformed.
  std::uint8_t too_long[11];
  too_long[0] = 0x80;
  for (int i = 1; i < 11; ++i) too_long[i] = 0x80;
  auto e3 = uvpp::util::codec::DecodeVarint(std::span<const std::uint8_t>(too_long, 11));
  CHECK_TRUE(!e3);
  CHECK_EQ(e3.error(), static_cast<int>(UV_EPROTO));

  auto zero = uvpp::util::codec::DecodeVarint(
      std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(nullptr), 0));
  CHECK_TRUE(!zero);
  CHECK_EQ(zero.error(), static_cast<int>(UV_EINVAL));
}

UVPP_TEST(util_codec, writer_reader_round_trip_mixed_fields) {
  const std::uint8_t payload[] = {1, 2, 3};
  std::string buf(128, '\0');
  writer w(MutableBytesOf(buf));
  w.u8(0xab)
      .u16_le(0x1234)
      .i32_be(-123456)
      .i64_le(-9876543210123ll)
      .f32_be(3.5f)
      .f64_le(-2.25)
      .varint(300)
      .string("hello")
      .bytes(payload)
      .raw_string("xy");
  CHECK_TRUE(w.ok());
  CHECK_EQ(w.error(), 0);
  CHECK_EQ(w.size(), std::size_t{1 + 2 + 4 + 8 + 4 + 8 + 2 + 6 + 4 + 2});

  const std::size_t encoded = w.size();
  const std::size_t measured = uvpp::util::codec::measure([&](writer& mw) {
    mw.u8(0xab)
        .u16_le(0x1234)
        .i32_be(-123456)
        .i64_le(-9876543210123ll)
        .f32_be(3.5f)
        .f64_le(-2.25)
        .varint(300)
        .string("hello")
        .bytes(payload)
        .raw_string("xy");
  });
  CHECK_EQ(measured, encoded);

  reader r(std::span<const std::uint8_t>(MutableBytesOf(buf).data(), encoded));
  auto u8 = r.u8();
  CHECK_TRUE(static_cast<bool>(u8));
  CHECK_EQ(*u8, std::uint8_t{0xab});
  auto u16 = r.u16_le();
  CHECK_TRUE(static_cast<bool>(u16));
  CHECK_EQ(*u16, std::uint16_t{0x1234});
  auto i32 = r.i32_be();
  CHECK_TRUE(static_cast<bool>(i32));
  CHECK_EQ(*i32, -123456);
  auto i64 = r.i64_le();
  CHECK_TRUE(static_cast<bool>(i64));
  CHECK_EQ(*i64, -9876543210123ll);
  auto f32 = r.f32_be();
  CHECK_TRUE(static_cast<bool>(f32));
  CHECK_EQ(*f32, 3.5f);
  auto f64 = r.f64_le();
  CHECK_TRUE(static_cast<bool>(f64));
  CHECK_EQ(*f64, -2.25);
  auto vi = r.varint();
  CHECK_TRUE(static_cast<bool>(vi));
  CHECK_EQ(*vi, std::uint64_t{300});
  auto sv = r.string();
  CHECK_TRUE(static_cast<bool>(sv));
  CHECK_EQ(*sv, std::string_view("hello"));
  auto bytes = r.bytes();
  CHECK_TRUE(static_cast<bool>(bytes));
  CHECK_EQ(bytes->size(), std::size_t{3});
  CHECK_EQ((*bytes)[0], std::uint8_t{1});
  CHECK_EQ((*bytes)[2], std::uint8_t{3});
  auto raw = r.raw_bytes(2);
  CHECK_TRUE(static_cast<bool>(raw));
  CHECK_EQ(raw->size(), std::size_t{2});
  CHECK_EQ((*raw)[0], static_cast<std::uint8_t>('x'));
  CHECK_EQ(r.remaining(), std::size_t{0});
}

UVPP_TEST(util_codec, writer_is_sticky_and_rolls_back_failed_operations) {
  std::array<std::uint8_t, 5> buf{};
  writer w(buf);
  w.u32_be(0x11223344u);
  CHECK_TRUE(w.ok());
  CHECK_TRUE(static_cast<bool>(w.status()));
  CHECK_EQ(w.size(), std::size_t{4});

  // Only one byte left: a u32 must fail without consuming space.
  w.u32_le(0x55667788u);
  CHECK_FALSE(w.ok());
  CHECK_EQ(w.error(), static_cast<int>(UV_ENOBUFS));
  CHECK_FALSE(static_cast<bool>(w.status()));
  CHECK_EQ(w.status().error(), static_cast<int>(UV_ENOBUFS));
  CHECK_EQ(w.size(), std::size_t{4});
  CHECK_EQ(buf[4], std::uint8_t{0});

  // Sticky: later successful-looking calls are no-ops.
  w.u16_be(7);
  CHECK_EQ(w.size(), std::size_t{4});
  CHECK_EQ(w.error(), static_cast<int>(UV_ENOBUFS));

  w.reset();
  CHECK_TRUE(w.ok());
  CHECK_EQ(w.size(), std::size_t{0});
  w.string("toolong");
  CHECK_FALSE(w.ok());
  CHECK_EQ(w.error(), static_cast<int>(UV_ENOBUFS));
  CHECK_EQ(w.size(), std::size_t{0});
}

UVPP_TEST(util_codec, reader_is_atomic_on_truncation_and_rewindable) {
  const std::string buf = "\x01\x02";
  reader r(BytesOf(buf));
  auto too_big = r.u32_le();
  CHECK_TRUE(!too_big);
  CHECK_EQ(too_big.error(), static_cast<int>(UV_EINVAL));
  CHECK_EQ(r.position(), std::size_t{0});

  auto first = r.u8();
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_EQ(*first, std::uint8_t{1});
  CHECK_EQ(r.position(), std::size_t{1});
  CHECK_TRUE(r.Rewind(0));
  CHECK_EQ(r.position(), std::size_t{0});
  CHECK_FALSE(r.Rewind(3));
}

UVPP_TEST(util_codec, string_limits_and_truncation_roll_back_cursor) {
  CodecLimits limits;
  limits.max_string_bytes = 4;

  std::string buf(16, '\0');
  writer w(MutableBytesOf(buf), limits);
  w.string("toolong");
  CHECK_FALSE(w.ok());
  CHECK_EQ(w.error(), static_cast<int>(UV_EMSGSIZE));
  CHECK_EQ(w.size(), std::size_t{0});

  // A length prefix claiming 8 bytes exceeds the reader's string limit.
  std::string wire = "\x08" "abcdefgh";
  reader r(BytesOf(wire), limits);
  auto s = r.string();
  CHECK_TRUE(!s);
  CHECK_EQ(s.error(), static_cast<int>(UV_EMSGSIZE));
  CHECK_EQ(r.position(), std::size_t{0});

  // Claiming 4 bytes when only 2 remain -> UV_EINVAL, cursor restored.
  std::string truncated = "\x04" "ab";
  reader r2(BytesOf(truncated), limits);
  auto s2 = r2.string();
  CHECK_TRUE(!s2);
  CHECK_EQ(s2.error(), static_cast<int>(UV_EINVAL));
  CHECK_EQ(r2.position(), std::size_t{0});
}

UVPP_TEST(util_codec, vector_container_explicit_endian_and_round_trip) {
  const std::vector<std::int32_t> values = {-1, 0, 1, 0x01020304};
  std::string buf(64, '\0');
  writer w(MutableBytesOf(buf));
  w.vector_be<std::int32_t>(values);
  CHECK_TRUE(w.ok());
  // count=4, then big-endian -1 = FF FF FF FF, then BE 0x01020304.
  CHECK_EQ(buf.data()[0], char(4));
  CHECK_EQ(static_cast<std::uint8_t>(buf[1]), std::uint8_t{0xff});
  CHECK_EQ(static_cast<std::uint8_t>(buf[4]), std::uint8_t{0xff});
  CHECK_EQ(static_cast<std::uint8_t>(buf[1 + 3 * 4]), std::uint8_t{0x01});
  CHECK_EQ(static_cast<std::uint8_t>(buf[1 + 3 * 4 + 3]), std::uint8_t{0x04});

  reader r(std::span<const std::uint8_t>(MutableBytesOf(buf).data(), w.size()));
  auto out = r.vector_be<std::int32_t>();
  CHECK_TRUE(static_cast<bool>(out));
  CHECK_EQ(out->size(), values.size());
  for (std::size_t i = 0; i < values.size(); ++i) {
    CHECK_EQ((*out)[i], values[i]);
  }
  CHECK_EQ(r.remaining(), std::size_t{0});

  std::string small(2, '\0');
  writer w2(MutableBytesOf(small));
  w2.vector_le<std::uint16_t>(std::vector<std::uint16_t>{1, 2});
  CHECK_FALSE(w2.ok());
  CHECK_EQ(w2.error(), static_cast<int>(UV_ENOBUFS));
  CHECK_EQ(w2.size(), std::size_t{0});
}

UVPP_TEST(util_codec, containers_cover_set_map_unordered_and_nested) {
  const std::set<std::string> s = {"alpha", "beta", "gamma"};
  const std::map<std::string, std::uint64_t> m = {{"a", 1}, {"b", 0xffffffffffffffffull}};
  const std::unordered_set<std::int32_t> us = {-5, 7, 42};
  const std::unordered_map<std::string, std::uint32_t> um = {{"x", 10}, {"y", 20}};
  const std::map<std::string, std::vector<std::int16_t>> nested = {{"p", {1, -2}},
                                                                   {"q", {}}};

  std::string buf(256, '\0');
  writer w(MutableBytesOf(buf));
  w.set_be<std::string>(s)
      .map_le<std::string, std::uint64_t>(m)
      .unordered_set_le<std::int32_t>(us)
      .unordered_map_be<std::string, std::uint32_t>(um)
      .map_be<std::string, std::vector<std::int16_t>>(nested);
  CHECK_TRUE(w.ok());

  reader r(std::span<const std::uint8_t>(MutableBytesOf(buf).data(), w.size()));
  auto rs = r.set_be<std::string>();
  CHECK_TRUE(static_cast<bool>(rs));
  CHECK_TRUE(*rs == s);
  auto rm = r.map_le<std::string, std::uint64_t>();
  CHECK_TRUE(static_cast<bool>(rm));
  CHECK_TRUE(*rm == m);
  auto rus = r.unordered_set_le<std::int32_t>();
  CHECK_TRUE(static_cast<bool>(rus));
  CHECK_TRUE(*rus == us);
  auto rum = r.unordered_map_be<std::string, std::uint32_t>();
  CHECK_TRUE(static_cast<bool>(rum));
  CHECK_TRUE(*rum == um);
  auto rnested = r.map_be<std::string, std::vector<std::int16_t>>();
  CHECK_TRUE(static_cast<bool>(rnested));
  CHECK_TRUE(*rnested == nested);
  CHECK_EQ(r.remaining(), std::size_t{0});
}

UVPP_TEST(util_codec, reader_enforces_container_count_and_depth_limits) {
  CodecLimits limits;
  limits.max_container_elements = 2;
  limits.max_depth = 2;

  // Writer: three elements exceed max_container_elements -> UV_E2BIG.
  std::string buf(64, '\0');
  writer w(MutableBytesOf(buf), limits);
  w.vector_be<std::uint32_t>(std::vector<std::uint32_t>{1, 2, 3});
  CHECK_FALSE(w.ok());
  CHECK_EQ(w.error(), static_cast<int>(UV_E2BIG));
  CHECK_EQ(w.size(), std::size_t{0});

  // Reader: a forged count of 3 fails before allocating/reading elements.
  std::string bad = "\x03" "\x00\x00\x00\x01";
  reader r(BytesOf(bad), limits);
  auto v = r.vector_be<std::uint32_t>();
  CHECK_TRUE(!v);
  CHECK_EQ(v.error(), static_cast<int>(UV_E2BIG));
  CHECK_EQ(r.position(), std::size_t{0});

  // Depth: nested vectors encoded under default limits fail with max_depth=1.
  std::vector<std::vector<std::uint32_t>> nested = {{1}, {2}};
  std::string good(64, '\0');
  writer gw(MutableBytesOf(good));
  gw.vector_be<std::vector<std::uint32_t>>(nested);
  CHECK_TRUE(gw.ok());
  CodecLimits shallow;
  shallow.max_depth = 1;
  reader gr(std::span<const std::uint8_t>(MutableBytesOf(good).data(), gw.size()), shallow);
  auto nv = gr.vector_be<std::vector<std::uint32_t>>();
  CHECK_TRUE(!nv);
  CHECK_EQ(nv.error(), static_cast<int>(UV_E2BIG));
  CHECK_EQ(gr.position(), std::size_t{0});
}

UVPP_TEST(util_codec, writer_max_bytes_applies_to_measure_mode_too) {
  CodecLimits limits;
  limits.max_bytes = 4;
  std::string buf(64, '\0');
  writer w(MutableBytesOf(buf), limits);
  w.u32_be(1);
  CHECK_TRUE(w.ok());
  w.u8(2);
  CHECK_FALSE(w.ok());
  CHECK_EQ(w.error(), static_cast<int>(UV_EMSGSIZE));
  CHECK_EQ(w.size(), std::size_t{4});

  writer mw = writer::measuring(limits);
  mw.u32_be(1).u8(2);
  CHECK_FALSE(mw.ok());
  CHECK_EQ(mw.error(), static_cast<int>(UV_EMSGSIZE));
  CHECK_EQ(uvpp::util::codec::measure([&](writer& m) { m.u32_be(1).u8(2); }, limits),
           std::size_t{0});
}

UVPP_TEST(util_codec, reader_enforces_total_input_limit) {
  CodecLimits limits;
  limits.max_bytes = 2;
  const std::string wire = "\x01\x02\x03";
  reader r(BytesOf(wire), limits);
  auto first = r.u8();
  CHECK_TRUE(!first);
  CHECK_EQ(first.error(), static_cast<int>(UV_EMSGSIZE));
  CHECK_EQ(r.position(), std::size_t{0});
}

UVPP_TEST(util_codec, strict_vs_lenient_reader_varint) {
  const std::uint8_t overlong[] = {0x80, 0x00};
  CodecLimits strict_default;
  reader r1(std::span<const std::uint8_t>(overlong, 2), strict_default);
  auto v1 = r1.varint();
  CHECK_TRUE(!v1);
  CHECK_EQ(v1.error(), static_cast<int>(UV_EPROTO));
  CHECK_EQ(r1.position(), std::size_t{0});

  CodecLimits lenient;
  lenient.strict = false;
  reader r2(std::span<const std::uint8_t>(overlong, 2), lenient);
  auto v2 = r2.varint();
  CHECK_TRUE(static_cast<bool>(v2));
  CHECK_EQ(*v2, std::uint64_t{0});
  CHECK_EQ(r2.position(), std::size_t{2});
}

UVPP_TEST(util_codec, reader_string_and_bytes_are_zero_copy_views) {
  const std::uint8_t raw[] = {9, 8, 7};
  std::string buf(32, '\0');
  writer w(MutableBytesOf(buf));
  w.string("view");
  w.bytes(raw);
  CHECK_TRUE(w.ok());

  reader r(std::span<const std::uint8_t>(MutableBytesOf(buf).data(), w.size()));
  auto sv = r.string();
  CHECK_TRUE(static_cast<bool>(sv));
  CHECK_EQ(sv->data(), buf.data() + 1);
  CHECK_EQ(*sv, std::string_view("view"));
  auto bytes = r.bytes();
  CHECK_TRUE(static_cast<bool>(bytes));
  CHECK_EQ(bytes->data(), MutableBytesOf(buf).data() + 1 + 4 + 1);
  CHECK_EQ(bytes->size(), std::size_t{3});
}