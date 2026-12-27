// uvpp integrations — AWS SigV4 tests (PLAN-INTEGRATIONS §17.4).
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/sigv4.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include <uvpp/core/error.h>
#include <uvpp/core/hash.h>
#include <uvpp/core/util.h>

#include "test_framework.h"

namespace {

using uvpp::http::Headers;
using uvpp::http::Method;
using uvpp::Url;
using uvpp::integrations::sigv4::CanonicalRequest;
using uvpp::integrations::sigv4::Credentials;
using uvpp::integrations::sigv4::FormatAmzDate;
using uvpp::integrations::sigv4::FormatDate;
using uvpp::integrations::sigv4::HmacSha256;
using uvpp::integrations::sigv4::Presign;
using uvpp::integrations::sigv4::Sign;
using uvpp::integrations::sigv4::SignedRequest;
using uvpp::integrations::sigv4::SigningKey;
using uvpp::integrations::sigv4::SignOptions;
using uvpp::integrations::sigv4::StringToSign;

constexpr const char* kOfficialAuthGetVanilla =
    "AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20150830/us-east-1/service/aws4_request, "
    "SignedHeaders=host;x-amz-date, "
    "Signature=5fa00fa31553b73ebf1942676e86291e8372ff2a2260956d9b8aae1d763fbf31";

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

Credentials OfficialCreds() {
  return Credentials{"AKIDEXAMPLE", "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", ""};
}

SignOptions OfficialOptions() {
  SignOptions opts;
  opts.region = "us-east-1";
  opts.service = "service";
  opts.payload = SignOptions::Payload::kAuto;
  opts.now_unix = 1440938160;  // 2015-08-30T12:36:00Z
  return opts;
}

Url ParseOrDie(std::string_view text) {
  uvpp::Result<Url> url = Url::Parse(text);
  CHECK_TRUE(url.has_value());
  return url.has_value() ? *url : Url{};
}

Headers OfficialHeaders() {
  Headers headers;
  headers.Add("Host", "example.amazonaws.com");
  return headers;
}

}  // namespace

UVPP_TEST(integrations_sigv4, hmac_matches_rfc4231_case1) {
  const std::string key(20, '\x0b');
  uvpp::Result<std::string> mac = HmacSha256(key, "Hi There");
  CHECK_TRUE(mac.has_value());
  if (mac.has_value()) {
    CHECK_EQ(Hex(*mac),
             std::string("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
  }
}

UVPP_TEST(integrations_sigv4, aws_official_get_vanilla_vector) {
  uvpp::Result<SignedRequest> signed_result =
      Sign(Method::kGet, ParseOrDie("http://example.amazonaws.com/"), OfficialHeaders(), "",
           OfficialCreds(), OfficialOptions());
  CHECK_TRUE(signed_result.has_value());
  if (!signed_result.has_value()) return;
  const std::string expected_canonical =
      "GET\n"
      "/\n"
      "\n"
      "host:example.amazonaws.com\n"
      "x-amz-date:20150830T123600Z\n"
      "\n"
      "host;x-amz-date\n"
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  CHECK_EQ(signed_result->canonical, expected_canonical);
  const std::string* auth = signed_result->headers.Get("Authorization");
  CHECK_TRUE(auth != nullptr);
  if (auth != nullptr) CHECK_EQ(*auth, std::string(kOfficialAuthGetVanilla));
  uvpp::Result<std::string> string_to_sign =
      StringToSign(signed_result->canonical, "20150830T123600Z", OfficialOptions());
  CHECK_TRUE(string_to_sign.has_value());
  if (string_to_sign.has_value()) {
    CHECK_EQ(*string_to_sign,
             std::string("AWS4-HMAC-SHA256\n"
                         "20150830T123600Z\n"
                         "20150830/us-east-1/service/aws4_request\n"
                         "bb579772317eb040ac9ed261061d46c1f17a8133879d6129b6e1c25292927e63"));
  }
}

UVPP_TEST(integrations_sigv4, aws_official_query_order_vector) {
  uvpp::Result<SignedRequest> signed_result =
      Sign(Method::kGet, ParseOrDie("http://example.amazonaws.com/?Param2=value2&Param1=value1"),
           OfficialHeaders(), "", OfficialCreds(), OfficialOptions());
  CHECK_TRUE(signed_result.has_value());
  if (!signed_result.has_value()) return;
  const std::string expected_canonical =
      "GET\n"
      "/\n"
      "Param1=value1&Param2=value2\n"
      "host:example.amazonaws.com\n"
      "x-amz-date:20150830T123600Z\n"
      "\n"
      "host;x-amz-date\n"
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  CHECK_EQ(signed_result->canonical, expected_canonical);
  const std::string* auth = signed_result->headers.Get("Authorization");
  CHECK_TRUE(auth != nullptr);
  if (auth != nullptr) {
    CHECK_EQ(*auth,
             std::string("AWS4-HMAC-SHA256 "
                         "Credential=AKIDEXAMPLE/20150830/us-east-1/service/aws4_request, "
                         "SignedHeaders=host;x-amz-date, "
                         "Signature=b97d918cfa904a5beff61c982a1b6f458b799221646efd99d3219ec94cdf2500"));
  }
}

UVPP_TEST(integrations_sigv4, aws_official_post_vanilla_vector) {
  uvpp::Result<SignedRequest> signed_result =
      Sign(Method::kPost, ParseOrDie("http://example.amazonaws.com/"), OfficialHeaders(), "",
           OfficialCreds(), OfficialOptions());
  CHECK_TRUE(signed_result.has_value());
  if (!signed_result.has_value()) return;
  const std::string expected_canonical =
      "POST\n"
      "/\n"
      "\n"
      "host:example.amazonaws.com\n"
      "x-amz-date:20150830T123600Z\n"
      "\n"
      "host;x-amz-date\n"
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  CHECK_EQ(signed_result->canonical, expected_canonical);
  const std::string* auth = signed_result->headers.Get("Authorization");
  CHECK_TRUE(auth != nullptr);
  if (auth != nullptr) {
    CHECK_EQ(*auth,
             std::string("AWS4-HMAC-SHA256 "
                         "Credential=AKIDEXAMPLE/20150830/us-east-1/service/aws4_request, "
                         "SignedHeaders=host;x-amz-date, "
                         "Signature=5da7c1a2acd57cee7505fc6676e4e544621c30862966e37dddb68e92efbe5d6b"));
  }
}

UVPP_TEST(integrations_sigv4, aws_official_header_value_trim_vector) {
  Headers headers = OfficialHeaders();
  headers.Add("My-Header1", " value1 ");
  headers.Add("My-Header2", "\"a   b   c\"");
  SignOptions opts = OfficialOptions();
  opts.extra_signed_headers = {"my-header1", "my-header2"};
  uvpp::Result<SignedRequest> signed_result =
      Sign(Method::kGet, ParseOrDie("http://example.amazonaws.com/"), headers, "",
           OfficialCreds(), opts);
  CHECK_TRUE(signed_result.has_value());
  if (!signed_result.has_value()) return;
  const std::string expected_canonical =
      "GET\n"
      "/\n"
      "\n"
      "host:example.amazonaws.com\n"
      "my-header1:value1\n"
      "my-header2:\"a b c\"\n"
      "x-amz-date:20150830T123600Z\n"
      "\n"
      "host;my-header1;my-header2;x-amz-date\n"
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  CHECK_EQ(signed_result->canonical, expected_canonical);
  const std::string* auth = signed_result->headers.Get("Authorization");
  CHECK_TRUE(auth != nullptr);
  if (auth != nullptr) {
    CHECK_EQ(*auth,
             std::string("AWS4-HMAC-SHA256 "
                         "Credential=AKIDEXAMPLE/20150830/us-east-1/service/aws4_request, "
                         "SignedHeaders=host;my-header1;my-header2;x-amz-date, "
                         "Signature=acc3ed3afb60bb290fc8d2dd0098b9911fcaa05412b367055dee359757a9c736"));
  }
}

UVPP_TEST(integrations_sigv4, s3_path_preserved_or_normalized) {
  Url url;
  url.scheme = "https";
  url.host = "bucket.example.com";
  url.path = "/a//b/./c";
  SignOptions opts;
  opts.region = "us-east-1";
  opts.service = "s3";
  opts.now_unix = 1440938160;
  Credentials cred = OfficialCreds();

  uvpp::Result<SignedRequest> raw = Sign(Method::kGet, url, Headers{}, "", cred, opts);
  CHECK_TRUE(raw.has_value());
  if (raw.has_value()) {
    CHECK_TRUE(raw->canonical.find("\n/a//b/./c\n") != std::string::npos);
  }
  opts.normalize_path = true;
  uvpp::Result<SignedRequest> normalized = Sign(Method::kGet, url, Headers{}, "", cred, opts);
  CHECK_TRUE(normalized.has_value());
  if (normalized.has_value()) {
    CHECK_TRUE(normalized->canonical.find("\n/a/b/c\n") != std::string::npos);
  }
  CHECK_TRUE(raw.has_value() && normalized.has_value() &&
             raw->canonical != normalized->canonical);
}

UVPP_TEST(integrations_sigv4, key_encoding_handles_space_plus_cjk_tilde) {
  Url url;
  url.scheme = "https";
  url.host = "bucket.example.com";
  url.path = "/dir/a b+c/\xE4\xB8\xAD\xE6\x96\x87/~/x";
  SignOptions opts;
  opts.service = "s3";
  opts.now_unix = 1440938160;
  uvpp::Result<SignedRequest> signed_result =
      Sign(Method::kPut, url, Headers{}, "abc", OfficialCreds(), opts);
  CHECK_TRUE(signed_result.has_value());
  if (signed_result.has_value()) {
    CHECK_TRUE(signed_result->canonical.find(
                   "\n/dir/a%20b%2Bc/%E4%B8%AD%E6%96%87/~/x\n") != std::string::npos);
    CHECK_TRUE(signed_result->canonical.find("%2F") == std::string::npos);
  }
}

UVPP_TEST(integrations_sigv4, unsigned_payload_is_https_only_and_auto_hashes_on_http) {
  Credentials cred = OfficialCreds();
  SignOptions s3_opts;
  s3_opts.service = "s3";
  s3_opts.now_unix = 1440938160;
  Url http_url = ParseOrDie("http://bucket.example.com/key");
  Url https_url = ParseOrDie("https://bucket.example.com/key");

  // kAuto on http -> real SHA256 of body.
  uvpp::Result<SignedRequest> http_auto =
      Sign(Method::kPut, http_url, Headers{}, "hello", cred, s3_opts);
  CHECK_TRUE(http_auto.has_value());
  if (http_auto.has_value()) {
    const std::string* hash_header = http_auto->headers.Get("x-amz-content-sha256");
    CHECK_TRUE(hash_header != nullptr);
    if (hash_header != nullptr) {
      CHECK_EQ(hash_header->size(), static_cast<std::size_t>(64));
      CHECK_TRUE(hash_header->find("UNSIGNED") == std::string::npos);
      CHECK_TRUE(http_auto->canonical.size() >= 64);
    }
  }
  // kAuto on https -> UNSIGNED-PAYLOAD.
  uvpp::Result<SignedRequest> https_auto =
      Sign(Method::kPut, https_url, Headers{}, "hello", cred, s3_opts);
  CHECK_TRUE(https_auto.has_value());
  if (https_auto.has_value()) {
    const std::string* hash_header = https_auto->headers.Get("x-amz-content-sha256");
    CHECK_TRUE(hash_header != nullptr);
    if (hash_header != nullptr) CHECK_EQ(*hash_header, std::string("UNSIGNED-PAYLOAD"));
  }
  // explicit kUnsigned on http is rejected.
  SignOptions unsigned_opts = s3_opts;
  unsigned_opts.payload = SignOptions::Payload::kUnsigned;
  uvpp::Result<SignedRequest> http_unsigned =
      Sign(Method::kPut, http_url, Headers{}, "hello", cred, unsigned_opts);
  CHECK_FALSE(http_unsigned.has_value());
  if (!http_unsigned.has_value()) {
    CHECK_EQ(http_unsigned.error(), static_cast<int>(UV_EINVAL));
  }
  uvpp::Result<SignedRequest> https_unsigned =
      Sign(Method::kPut, https_url, Headers{}, "hello", cred, unsigned_opts);
  CHECK_TRUE(https_unsigned.has_value());
  if (https_unsigned.has_value()) {
    const std::string* hash_header = https_unsigned->headers.Get("x-amz-content-sha256");
    CHECK_TRUE(hash_header != nullptr);
    if (hash_header != nullptr) CHECK_EQ(*hash_header, std::string("UNSIGNED-PAYLOAD"));
  }
  // kPrecomputed requires 64 hex chars.
  SignOptions precomputed_opts = s3_opts;
  precomputed_opts.payload = SignOptions::Payload::kPrecomputed;
  precomputed_opts.precomputed_sha256_hex = "not-a-hash";
  CHECK_FALSE(Sign(Method::kPut, https_url, Headers{}, "hello", cred, precomputed_opts).has_value());
  precomputed_opts.precomputed_sha256_hex =
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  CHECK_TRUE(Sign(Method::kPut, https_url, Headers{}, "hello", cred, precomputed_opts).has_value());
}

UVPP_TEST(integrations_sigv4, session_token_is_added_and_participates_in_signature) {
  SignOptions opts = OfficialOptions();
  Credentials a = OfficialCreds();
  Credentials b = OfficialCreds();
  a.session_token = "token-a";
  b.session_token = "token-b";
  uvpp::Result<SignedRequest> first =
      Sign(Method::kGet, ParseOrDie("https://example.amazonaws.com/"), Headers{}, "", a, opts);
  uvpp::Result<SignedRequest> second =
      Sign(Method::kGet, ParseOrDie("https://example.amazonaws.com/"), Headers{}, "", b, opts);
  CHECK_TRUE(first.has_value() && second.has_value());
  if (first.has_value() && second.has_value()) {
    const std::string* token = first->headers.Get("x-amz-security-token");
    CHECK_TRUE(token != nullptr);
    if (token != nullptr) CHECK_EQ(*token, std::string("token-a"));
    CHECK_TRUE(first->canonical.find("x-amz-security-token:token-a\n") != std::string::npos);
    CHECK_TRUE(first->headers.Get("Authorization") != nullptr &&
               second->headers.Get("Authorization") != nullptr &&
               *first->headers.Get("Authorization") != *second->headers.Get("Authorization"));
  }
}

UVPP_TEST(integrations_sigv4, presign_signature_is_recomputable_and_differs_from_headers) {
  Url url = ParseOrDie("https://example.amazonaws.com/");
  SignOptions opts;
  opts.region = "us-east-1";
  opts.service = "s3";
  opts.now_unix = 1440938160;
  Credentials cred = OfficialCreds();
  uvpp::Result<std::string> presigned = Presign(Method::kGet, url, cred, opts);
  CHECK_TRUE(presigned.has_value());
  if (!presigned.has_value()) return;
  CHECK_TRUE(presigned->find("X-Amz-Algorithm=AWS4-HMAC-SHA256") != std::string::npos);
  CHECK_TRUE(presigned->find("X-Amz-Signature=") != std::string::npos);
  uvpp::Result<Url> parsed = Url::Parse(*presigned);
  CHECK_TRUE(parsed.has_value());
  if (!parsed.has_value()) return;
  const std::size_t signature_pos = parsed->query.find("X-Amz-Signature=");
  CHECK_TRUE(signature_pos != std::string::npos);
  const std::string signature = parsed->query.substr(signature_pos + 16);
  // Remove the signature parameter and recompute via CanonicalRequest.
  std::string query_without_signature = parsed->query.substr(0, signature_pos);
  if (!query_without_signature.empty() && query_without_signature.back() == '&') {
    query_without_signature.pop_back();
  }
  parsed->query = query_without_signature;
  uvpp::Result<std::string> canonical =
      CanonicalRequest(Method::kGet, *parsed, Headers{}, "", opts);
  CHECK_TRUE(canonical.has_value());
  if (!canonical.has_value()) return;
  uvpp::Result<std::string> string_to_sign =
      StringToSign(*canonical, "20150830T123600Z", opts);
  CHECK_TRUE(string_to_sign.has_value());
  if (!string_to_sign.has_value()) return;
  uvpp::Result<std::string> key = SigningKey(cred, "20150830", opts);
  CHECK_TRUE(key.has_value());
  if (!key.has_value()) return;
  uvpp::Result<std::string> expected_signature = HmacSha256(*key, *string_to_sign);
  CHECK_TRUE(expected_signature.has_value());
  if (expected_signature.has_value()) CHECK_EQ(signature, Hex(*expected_signature));

  uvpp::Result<SignedRequest> header_signed =
      Sign(Method::kGet, url, Headers{}, "", cred, opts);
  CHECK_TRUE(header_signed.has_value());
  if (header_signed.has_value()) {
    const std::string* auth = header_signed->headers.Get("Authorization");
    CHECK_TRUE(auth != nullptr);
    if (auth != nullptr) {
      CHECK_TRUE(auth->find(signature) == std::string::npos);  // header sign differs
    }
  }
  CHECK_FALSE(Presign(Method::kGet, url, cred, opts, std::chrono::seconds(0)).has_value());
  CHECK_FALSE(Presign(Method::kGet, url, cred, opts, std::chrono::seconds(604801)).has_value());
}

UVPP_TEST(integrations_sigv4, time_formatting_covers_leap_century_epoch_and_negative) {
  CHECK_EQ(FormatAmzDate(1709164800), std::string("20240229T000000Z"));
  CHECK_EQ(FormatAmzDate(-2203891200), std::string("19000301T000000Z"));
  CHECK_EQ(FormatAmzDate(951782400), std::string("20000229T000000Z"));
  CHECK_EQ(FormatAmzDate(0), std::string("19700101T000000Z"));
  CHECK_EQ(FormatAmzDate(-1), std::string("19691231T235959Z"));
  CHECK_EQ(FormatAmzDate(1440938160), std::string("20150830T123600Z"));
  CHECK_EQ(FormatDate(1440938160), std::string("20150830"));
  CHECK_EQ(FormatDate(-1), std::string("19691231"));
}
