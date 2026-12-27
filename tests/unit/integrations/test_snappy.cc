// uvpp integrations — Snappy literal-only encoder + test decoder (§17.2).
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/snappy.h>

#include <array>
#include <cstdint>
#include <random>
#include <string>

#include <uv.h>

#include "test_framework.h"

namespace {

std::string Hex(std::string_view bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  for (const char ch : bytes) {
    const auto b = static_cast<unsigned char>(ch);
    out.push_back(kDigits[b >> 4]);
    out.push_back(kDigits[b & 0x0F]);
  }
  return out;
}

}  // namespace

UVPP_TEST(integrations_snappy, empty_input_is_single_zero_byte) {
  const std::string encoded = uvpp::integrations::snappy::Encode({});
  CHECK_EQ(Hex(encoded), std::string("00"));
  uvpp::Result<std::string> decoded =
      uvpp::integrations::snappy::Decode(encoded, 0);
  CHECK_TRUE(decoded.has_value());
  if (decoded.has_value()) CHECK_TRUE(decoded->empty());
}

UVPP_TEST(integrations_snappy, short_literal_layout_matches_spec) {
  const std::string encoded = uvpp::integrations::snappy::Encode("abc");
  CHECK_EQ(Hex(encoded), std::string("0308616263"));
  const std::string sixty(60, 'x');
  const std::string encoded60 = uvpp::integrations::snappy::Encode(sixty);
  CHECK_EQ(static_cast<unsigned char>(encoded60[0]), static_cast<unsigned char>(60));
  CHECK_EQ(static_cast<unsigned char>(encoded60[1]), static_cast<unsigned char>((60 - 1) << 2));
  CHECK_EQ(encoded60.size(), static_cast<std::size_t>(62));
  const std::string sixty_one(61, 'y');
  const std::string encoded61 = uvpp::integrations::snappy::Encode(sixty_one);
  CHECK_EQ(static_cast<unsigned char>(encoded61[0]), static_cast<unsigned char>(61));
  CHECK_EQ(static_cast<unsigned char>(encoded61[1]), static_cast<unsigned char>(59 << 2));
  CHECK_EQ(static_cast<unsigned char>(encoded61[62]), static_cast<unsigned char>(0));
  CHECK_EQ(encoded61.size(), static_cast<std::size_t>(64));
}

UVPP_TEST(integrations_snappy, round_trips_sizes_around_chunk_boundaries_and_large_random) {
  std::mt19937 rng(12345);
  auto round_trip = [&rng](std::size_t size) {
    std::string input(size, '\0');
    for (char& ch : input) ch = static_cast<char>(rng() & 0xFF);
    const std::string encoded = uvpp::integrations::snappy::Encode(input);
    uvpp::Result<std::string> decoded =
        uvpp::integrations::snappy::Decode(encoded, input.size());
    CHECK_TRUE(decoded.has_value());
    if (decoded.has_value()) CHECK_EQ(*decoded, input);
  };
  round_trip(1);
  round_trip(60);
  round_trip(61);
  round_trip(100 * 1024);
  round_trip(0);
}

UVPP_TEST(integrations_snappy, decoder_rejects_truncated_and_length_mismatch) {
  const std::string encoded = uvpp::integrations::snappy::Encode("abcdefghij");
  for (std::size_t cut = 1; cut < encoded.size(); ++cut) {
    uvpp::Result<std::string> truncated =
        uvpp::integrations::snappy::Decode(std::string_view(encoded).substr(0, cut), 10);
    CHECK_FALSE(truncated.has_value());
    if (!truncated.has_value()) CHECK_EQ(truncated.error(), static_cast<int>(UV_EINVAL));
  }
  uvpp::Result<std::string> mismatch =
      uvpp::integrations::snappy::Decode(encoded, 11);
  CHECK_FALSE(mismatch.has_value());
  if (!mismatch.has_value()) CHECK_EQ(mismatch.error(), static_cast<int>(UV_EINVAL));

  // Valid encoding of 10 bytes but trailing garbage -> rejected.
  std::string trailing = encoded;
  trailing.push_back('\x00');
  uvpp::Result<std::string> extra =
      uvpp::integrations::snappy::Decode(trailing, 10);
  CHECK_FALSE(extra.has_value());
}

UVPP_TEST(integrations_snappy, decoder_handles_overlapping_copy_elements) {
  // Uncompressed length 6: literal 'a', copy-2 (len=5, offset=1) -> "aaaaaa".
  const std::string block("\x06\x00""a\x12\x01\x00", 6);
  uvpp::Result<std::string> decoded =
      uvpp::integrations::snappy::Decode(block, 6);
  CHECK_TRUE(decoded.has_value());
  if (decoded.has_value()) CHECK_EQ(*decoded, std::string("aaaaaa"));

  // Offset pointing before the start of output must be rejected, not crash.
  const std::string bad("\x06\x00""a\x12\x05\x00", 6);
  uvpp::Result<std::string> rejected =
      uvpp::integrations::snappy::Decode(bad, 6);
  CHECK_FALSE(rejected.has_value());
}
