// uvpp - version header macros and runtime version queries (v4.18).
//
// SPDX-License-Identifier: MIT
//
// This test deliberately includes only <uvpp/version.h> (not uvpp/uvpp.h) to
// lock in that the public version header is self-contained in the source tree.

#include <uvpp/version.h>

#include <string>
#include <string_view>

#include "test_framework.h"

static_assert(UVPP_VERSION_AT_LEAST(0, 0, 0),
              "UVPP_VERSION_AT_LEAST must accept any valid release");
static_assert(UVPP_VERSION_AT_LEAST(UVPP_VERSION_MAJOR, UVPP_VERSION_MINOR, UVPP_VERSION_PATCH),
              "the compiled header must be at least its own version");
static_assert(UVPP_VERSION_NUMBER ==
                  UVPP_VERSION_MAJOR * 10000 + UVPP_VERSION_MINOR * 100 + UVPP_VERSION_PATCH,
              "UVPP_VERSION_NUMBER must stay in the major*10000+minor*100+patch form");

UVPP_TEST(version, header_macros_are_consistent) {
  const std::string expected = std::to_string(UVPP_VERSION_MAJOR) + "." +
                               std::to_string(UVPP_VERSION_MINOR) + "." +
                               std::to_string(UVPP_VERSION_PATCH);
  CHECK_EQ(expected, std::string(UVPP_VERSION_STRING));
  CHECK_EQ(UVPP_VERSION_NUMBER,
           UVPP_VERSION_MAJOR * 10000 + UVPP_VERSION_MINOR * 100 + UVPP_VERSION_PATCH);
  CHECK_TRUE(UVPP_VERSION_AT_LEAST(UVPP_VERSION_MAJOR, UVPP_VERSION_MINOR, UVPP_VERSION_PATCH));
  CHECK_FALSE(
      UVPP_VERSION_AT_LEAST(UVPP_VERSION_MAJOR, UVPP_VERSION_MINOR, UVPP_VERSION_PATCH + 1));
}

UVPP_TEST(version, runtime_queries_match_header) {
  CHECK_EQ(std::string_view(uvpp::VersionString()), std::string_view(UVPP_VERSION_STRING));
  CHECK_FALSE(std::string_view(uvpp::LibuvVersionString()).empty());
}
