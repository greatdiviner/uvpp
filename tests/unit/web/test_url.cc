// Tests for `uvpp::Url`: RFC 3986 parsing, the four accessors an HTTP client
// needs (origin, target, Host header, pool key), and reference resolution for
// redirect `Location` values.
//
// SPDX-License-Identifier: MIT

#include <string>
#include <string_view>

#include <uv.h>

#include <uvpp/platform/url.h>

#include "test_framework.h"

namespace {

using uvpp::Url;

bool Parses(std::string_view text) { return Url::Parse(text).has_value(); }

std::string Resolved(std::string_view base, std::string_view reference) {
  auto url = Url::Parse(base);
  if (!url) return "<base rejected>";
  auto next = url->Resolve(reference);
  if (!next) return "<reference rejected>";
  return next->ToString();
}

}  // namespace

UVPP_TEST(url, absolute_url_is_split_into_its_five_parts) {
  auto url = Url::Parse("https://example.com/a/b?x=1&y=2#frag");
  CHECK_TRUE(url.has_value());
  CHECK_EQ(url->scheme, std::string("https"));
  CHECK_EQ(url->host, std::string("example.com"));
  CHECK_EQ(url->port, 0);
  CHECK_EQ(url->path, std::string("/a/b"));
  CHECK_EQ(url->query, std::string("x=1&y=2"));
  CHECK_EQ(url->fragment, std::string("frag"));
  CHECK_EQ(url->EffectivePort(), 443);
  CHECK_TRUE(url->secure());
}

UVPP_TEST(url, default_port_is_omitted_from_authority_but_not_from_origin) {
  auto url = Url::Parse("http://example.com:80/x");
  CHECK_TRUE(url.has_value());
  CHECK_EQ(url->port, 80);
  CHECK_EQ(url->Authority(), std::string("example.com"));
  CHECK_EQ(url->Origin(), std::string("http://example.com:80"));
}

UVPP_TEST(url, explicit_port_and_userinfo_survive_a_round_trip) {
  auto url = Url::Parse("http://user:pass@example.com:8080/x?q");
  CHECK_TRUE(url.has_value());
  CHECK_EQ(url->userinfo, std::string("user:pass"));
  CHECK_EQ(url->Authority(), std::string("example.com:8080"));
  CHECK_EQ(url->Target(), std::string("/x?q"));
  CHECK_EQ(url->ToString(), std::string("http://user:pass@example.com:8080/x?q"));
}

UVPP_TEST(url, ipv6_literals_keep_their_brackets_and_get_a_host_header) {
  auto url = Url::Parse("http://[::1]:9000/x");
  CHECK_TRUE(url.has_value());
  CHECK_EQ(url->host, std::string("[::1]"));
  CHECK_EQ(url->Authority(), std::string("[::1]:9000"));
  CHECK_EQ(url->Origin(), std::string("http://[::1]:9000"));
}

UVPP_TEST(url, an_authority_only_url_has_root_path) {
  auto url = Url::Parse("https://example.com");
  CHECK_TRUE(url.has_value());
  CHECK_EQ(url->path, std::string("/"));
  CHECK_EQ(url->Target(), std::string("/"));
  CHECK_EQ(url->ToString(), std::string("https://example.com/"));
}

UVPP_TEST(url, malformed_urls_are_rejected_not_repaired) {
  CHECK_FALSE(Parses(""));
  CHECK_FALSE(Parses("example.com/x"));      // no scheme
  CHECK_FALSE(Parses("http:///x"));          // no host
  CHECK_FALSE(Parses("http://"));            // no host
  CHECK_FALSE(Parses("1http://example.com"));  // scheme must start with a letter
  CHECK_FALSE(Parses("http://example.com:0"));     // port 0 is not a port
  CHECK_FALSE(Parses("http://example.com:70000"));  // out of range
  CHECK_FALSE(Parses("http://example.com:abc"));
  CHECK_FALSE(Parses("http://example.com:/x"));  // empty port
  CHECK_FALSE(Parses("http://[::1/x"));          // unterminated literal
  CHECK_FALSE(Parses("http://::1/x"));           // bare IPv6 needs brackets
  CHECK_FALSE(Parses("http://example.com/a b"));  // space in the path
  CHECK_FALSE(Parses("http://exa mple.com/x"));
  CHECK_FALSE(Parses("http://example.com/\x01"));
}

UVPP_TEST(url, scheme_and_host_are_case_insensitive) {
  auto url = Url::Parse("HTTP://Example.COM/Path");
  CHECK_TRUE(url.has_value());
  CHECK_EQ(url->scheme, std::string("http"));
  CHECK_EQ(url->host, std::string("example.com"));
  CHECK_EQ(url->path, std::string("/Path"));  // the path keeps its case
}

UVPP_TEST(url, resolves_every_shape_a_location_header_takes) {
  const std::string_view base = "http://example.com/a/b?old=1";
  CHECK_EQ(Resolved(base, "https://other.example/x"), std::string("https://other.example/x"));
  CHECK_EQ(Resolved(base, "//other.example/x"), std::string("http://other.example/x"));
  CHECK_EQ(Resolved(base, "/abs"), std::string("http://example.com/abs"));
  CHECK_EQ(Resolved(base, "rel"), std::string("http://example.com/a/rel"));
  CHECK_EQ(Resolved(base, "../up/x"), std::string("http://example.com/up/x"));
  CHECK_EQ(Resolved(base, "../../../top"), std::string("http://example.com/top"));
  CHECK_EQ(Resolved(base, "?only=2"), std::string("http://example.com/a/b?only=2"));
  CHECK_EQ(Resolved(base, "./x/./y/"), std::string("http://example.com/a/x/y/"));
  CHECK_EQ(Resolved(base, "#frag"), std::string("http://example.com/a/b?old=1#frag"));
}

UVPP_TEST(url, resolution_keeps_the_base_authority_for_a_relative_path) {
  auto base = Url::Parse("http://[::1]:8080/dir/file");
  CHECK_TRUE(base.has_value());
  auto next = base->Resolve("other");
  CHECK_TRUE(next.has_value());
  CHECK_EQ(next->host, std::string("[::1]"));
  CHECK_EQ(next->port, 8080);
  CHECK_EQ(next->path, std::string("/dir/other"));
  CHECK_TRUE(next->query.empty());
}
