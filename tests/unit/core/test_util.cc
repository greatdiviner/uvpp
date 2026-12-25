
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/core/util.h>

#include <uv.h>

#include <string>
#include <vector>

namespace {

std::vector<std::uint8_t> Bytes(std::string_view text) {
  return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::string Text(const std::vector<std::uint8_t>& bytes) {
  return std::string(bytes.begin(), bytes.end());
}

}  // namespace

UVPP_TEST(util, hex_round_trip_and_case) {
  const auto payload = Bytes("hello");
  std::string text;
  CHECK_EQ(uvpp::HexEncode(&text, payload), 0);
  CHECK_EQ(text, std::string("68656c6c6f"));

  CHECK_EQ(uvpp::HexEncode(&text, payload, true), 0);
  CHECK_EQ(text, std::string("68656C6C6F"));

  std::vector<std::uint8_t> decoded;
  CHECK_EQ(uvpp::HexDecode(&decoded, "68656C6C6F"), 0);
  CHECK_EQ(Text(decoded), std::string("hello"));

  CHECK_EQ(uvpp::HexEncode(&text, std::span<const std::uint8_t>()), 0);
  CHECK_TRUE(text.empty());
}

UVPP_TEST(util, hex_rejects_bad_input) {
  std::vector<std::uint8_t> decoded;
  CHECK_EQ(uvpp::HexDecode(&decoded, "abc"), UV_EINVAL);      // odd length
  CHECK_TRUE(decoded.empty());
  CHECK_EQ(uvpp::HexDecode(&decoded, "zz"), UV_EINVAL);       // not hex
  CHECK_TRUE(decoded.empty());
  CHECK_EQ(uvpp::HexDecode(&decoded, "61 62"), UV_EINVAL);    // embedded space
  CHECK_EQ(uvpp::HexEncode(nullptr, std::span<const std::uint8_t>()), UV_EINVAL);
  CHECK_EQ(uvpp::HexDecode(nullptr, "00"), UV_EINVAL);
}

UVPP_TEST(util, base64_rfc4648_vectors) {
  struct Vector {
    const char* plain;
    const char* encoded;
  };
  const Vector vectors[] = {
      {"", ""},        {"f", "Zg=="},       {"fo", "Zm8="},      {"foo", "Zm9v"},
      {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"},
  };
  for (const Vector& vector : vectors) {
    std::string encoded;
    CHECK_EQ(uvpp::Base64Encode(&encoded, Bytes(vector.plain)), 0);
    CHECK_EQ(encoded, std::string(vector.encoded));

    std::vector<std::uint8_t> decoded;
    CHECK_EQ(uvpp::Base64Decode(&decoded, encoded), 0);
    CHECK_EQ(Text(decoded), std::string(vector.plain));
  }
}

UVPP_TEST(util, base64_url_safe_and_unpadded_both_decode) {
  const auto payload = Bytes("\xfb\xff\xfe");
  std::string standard;
  std::string url;
  CHECK_EQ(uvpp::Base64Encode(&standard, payload), 0);
  CHECK_EQ(uvpp::Base64Encode(&url, payload, true), 0);
  CHECK_EQ(standard, std::string("+//+"));
  CHECK_EQ(url, std::string("-__-"));

  std::string unpadded;
  CHECK_EQ(uvpp::Base64Encode(&unpadded, Bytes("f"), false, false), 0);
  CHECK_EQ(unpadded, std::string("Zg"));

  std::vector<std::uint8_t> decoded;
  CHECK_EQ(uvpp::Base64Decode(&decoded, "Zg"), 0);
  CHECK_EQ(Text(decoded), std::string("f"));
  CHECK_EQ(uvpp::Base64Decode(&decoded, "-__-"), 0);
  CHECK_TRUE(decoded == payload);
  // Mixed alphabets are fine too - servers do this more often than they should.
  CHECK_EQ(uvpp::Base64Decode(&decoded, "+__+"), 0);
  CHECK_TRUE(decoded == payload);
}

UVPP_TEST(util, base64_rejects_bad_input) {
  std::vector<std::uint8_t> decoded;
  CHECK_EQ(uvpp::Base64Decode(&decoded, "Z"), UV_EINVAL);       // impossible tail
  CHECK_TRUE(decoded.empty());
  CHECK_EQ(uvpp::Base64Decode(&decoded, "Zm9v!"), UV_EINVAL);   // alphabet
  CHECK_TRUE(decoded.empty());
  CHECK_EQ(uvpp::Base64Decode(&decoded, "Zm 9v"), UV_EINVAL);   // whitespace
  CHECK_EQ(uvpp::Base64Encode(nullptr, Bytes("x")), UV_EINVAL);
  CHECK_EQ(uvpp::Base64Decode(nullptr, "Zm9v"), UV_EINVAL);
}

UVPP_TEST(util, percent_encoding_matches_url_rules) {
  std::string text;
  CHECK_EQ(uvpp::PercentEncode(&text, "a b/c?d=e&f"), 0);
  CHECK_EQ(text, std::string("a%20b%2Fc%3Fd%3De%26f"));

  // extra_unsafe can also pull a character *out* of the unreserved set.
  CHECK_EQ(uvpp::PercentEncode(&text, "a~b", "~"), 0);
  CHECK_EQ(text, std::string("a%7Eb"));

  CHECK_EQ(uvpp::PercentEncode(&text, "AZaz09-._~"), 0);
  CHECK_EQ(text, std::string("AZaz09-._~"));  // unreserved stays untouched

  CHECK_EQ(uvpp::PercentEncode(&text, "\xe4\xb8\xad"), 0);  // 中 -> three escapes
  CHECK_EQ(text, std::string("%E4%B8%AD"));
}

UVPP_TEST(util, percent_decoding_round_trips_and_rejects_malformed) {
  std::string text;
  CHECK_EQ(uvpp::PercentDecode(&text, "a%20b%2Fc"), 0);
  CHECK_EQ(text, std::string("a b/c"));
  CHECK_EQ(uvpp::PercentDecode(&text, "a+b"), 0);
  CHECK_EQ(text, std::string("a b"));  // form-encoding convention
  CHECK_EQ(uvpp::PercentDecode(&text, "%E4%B8%AD"), 0);
  CHECK_EQ(text, std::string("\xe4\xb8\xad"));

  CHECK_EQ(uvpp::PercentDecode(&text, "abc%"), UV_EINVAL);
  CHECK_EQ(uvpp::PercentDecode(&text, "abc%2"), UV_EINVAL);
  CHECK_EQ(uvpp::PercentDecode(&text, "abc%zz"), UV_EINVAL);
  CHECK_EQ(uvpp::PercentEncode(nullptr, "x"), UV_EINVAL);
  CHECK_EQ(uvpp::PercentDecode(nullptr, "x"), UV_EINVAL);
}

UVPP_TEST(util, crc_known_answers_and_chaining) {
  // The canonical check value every CRC catalogue lists.
  CHECK_EQ(uvpp::Crc32(Bytes("123456789")), 0xCBF43926u);
  CHECK_EQ(uvpp::Crc64(Bytes("123456789")), 0x995DC9BBDF1939FAull);
  CHECK_EQ(uvpp::Crc32(std::span<const std::uint8_t>()), 0u);

  // Chaining a buffer in two halves must equal the one-shot value.
  const auto whole = Bytes("the quick brown fox jumps over the lazy dog");
  const auto first = std::span<const std::uint8_t>(whole.data(), 20);
  const auto second = std::span<const std::uint8_t>(whole.data() + 20, whole.size() - 20);
  CHECK_EQ(uvpp::Crc32(second, uvpp::Crc32(first)), uvpp::Crc32(whole));
  CHECK_EQ(uvpp::Crc64(second, uvpp::Crc64(first)), uvpp::Crc64(whole));
}

UVPP_TEST(util, hex_dump_layout) {
  const std::string dump = uvpp::HexDump(std::string_view("hello world\n"));
  CHECK_EQ(dump, std::string("00000000  68 65 6c 6c 6f 20 77 6f  72 6c 64 0a              |hello world.|\n"));

  const std::string capped = uvpp::HexDump(std::string_view("0123456789abcdefXYZ"), 16);
  CHECK(capped.find("|0123456789abcdef|") != std::string::npos);
  CHECK(capped.find("3 more bytes") != std::string::npos);

  CHECK_TRUE(uvpp::HexDump(std::string_view("")).empty());
}
