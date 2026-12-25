// Tests for conditional requests, validators and byte ranges in ServeContent.
// SPDX-License-Identifier: MIT

#include <ctime>
#include <string>

#include <uvpp/web/http_content.h>

#include "test_framework.h"

namespace {

using uvpp::http::FormatHttpDate;
using uvpp::http::MakeETag;
using uvpp::http::ParseHttpDate;

UVPP_TEST(http_content, etag_is_stable_and_content_sensitive) {
  const std::string a = MakeETag("hello");
  const std::string b = MakeETag("hello");
  const std::string c = MakeETag("hellp");
  CHECK_EQ(a, b);
  CHECK_TRUE(a != c);
  CHECK_TRUE(!a.empty() && a.front() == '"' && a.back() == '"');
  CHECK_TRUE(a.find("5-") != std::string::npos);
}

UVPP_TEST(http_content, http_date_round_trips_imf_fixdate) {
  const std::time_t epoch = static_cast<std::time_t>(1700000000);
  const std::string text = FormatHttpDate(epoch);
  CHECK_EQ(text, std::string("Tue, 14 Nov 2023 22:13:20 GMT"));
  std::time_t parsed = 0;
  CHECK_TRUE(ParseHttpDate(text, &parsed));
  CHECK_EQ(static_cast<long long>(parsed), static_cast<long long>(epoch));
}

UVPP_TEST(http_content, http_date_accepts_imf_rfc850_and_asctime) {
  const std::time_t expected = 784111777;  // Sun, 06 Nov 1994 08:49:37 GMT
  std::time_t parsed = 0;
  CHECK_TRUE(ParseHttpDate("Sun, 06 Nov 1994 08:49:37 GMT", &parsed));
  CHECK_EQ(static_cast<long long>(parsed), static_cast<long long>(expected));
  CHECK_TRUE(ParseHttpDate("Sunday, 06-Nov-94 08:49:37 GMT", &parsed));
  CHECK_EQ(static_cast<long long>(parsed), static_cast<long long>(expected));
  CHECK_TRUE(ParseHttpDate("Sun Nov  6 08:49:37 1994", &parsed));
  CHECK_EQ(static_cast<long long>(parsed), static_cast<long long>(expected));
  // Emitting only IMF-fixdate is the RFC 9110 requirement for generators.
  CHECK_EQ(FormatHttpDate(expected), std::string("Sun, 06 Nov 1994 08:49:37 GMT"));
}

UVPP_TEST(http_content, http_date_rejects_malformed_input) {
  std::time_t parsed = 0;
  CHECK_TRUE(!ParseHttpDate("Tue, 14 Nov 2023 22:13:20 UTC", &parsed));
  CHECK_TRUE(!ParseHttpDate("Tue, 31 Feb 2023 22:13:20 GMT", &parsed));
  CHECK_TRUE(!ParseHttpDate("not a date", &parsed));
  CHECK_TRUE(!ParseHttpDate("", &parsed));
}

}  // namespace
