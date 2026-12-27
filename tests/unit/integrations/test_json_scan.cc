// uvpp integrations — JSON locator tests (PLAN-INTEGRATIONS §17.3).
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/json_scan.h>

#include <string>
#include <string_view>

#include <uv.h>

#include "test_framework.h"

namespace {

using uvpp::integrations::json_scan::CountArray;
using uvpp::integrations::json_scan::Find;
using uvpp::integrations::json_scan::Unescape;

}  // namespace

UVPP_TEST(integrations_json_scan, finds_object_and_numeric_forms) {
  const std::string_view object_form =
      R"({"hits":{"total":{"value":42,"relation":"eq"}}})";
  const auto value = Find(object_form, "hits.total.value");
  CHECK_TRUE(value.has_value());
  if (value.has_value()) CHECK_EQ(std::string(*value), std::string("42"));

  const std::string_view numeric_form = R"({"hits":{"total":7,"hits":[]}})";
  const auto total = Find(numeric_form, "hits.total");
  CHECK_TRUE(total.has_value());
  if (total.has_value()) CHECK_EQ(std::string(*total), std::string("7"));

  const std::string_view string_value = R"({"hits":{"total":{"value":"ok"}}})";
  const auto inner = Find(string_value, "hits.total.value");
  CHECK_TRUE(inner.has_value());
  if (inner.has_value()) CHECK_EQ(std::string(*inner), std::string("ok"));
}

UVPP_TEST(integrations_json_scan, array_indices_and_count_array) {
  const std::string_view json =
      R"({"items":[{"Address":"10.0.0.1","Port":80},{"Address":"10.0.0.2","Port":81},)"
      R"({"Address":"10.0.0.3","Port":82}],"nested":{"a":{"b":[1,{"c":2},3]}}})";
  const auto address = Find(json, "items.0.Address");
  CHECK_TRUE(address.has_value());
  if (address.has_value()) CHECK_EQ(std::string(*address), std::string("10.0.0.1"));
  const auto port = Find(json, "items.2.Port");
  CHECK_TRUE(port.has_value());
  if (port.has_value()) CHECK_EQ(std::string(*port), std::string("82"));
  const auto nested = Find(json, "nested.a.b.1.c");
  CHECK_TRUE(nested.has_value());
  if (nested.has_value()) CHECK_EQ(std::string(*nested), std::string("2"));

  const auto count = CountArray(json, "items");
  CHECK_TRUE(count.has_value());
  if (count.has_value()) CHECK_EQ(*count, static_cast<std::size_t>(3));
  const auto nested_count = CountArray(json, "nested.a.b");
  CHECK_TRUE(nested_count.has_value());
  if (nested_count.has_value()) CHECK_EQ(*nested_count, static_cast<std::size_t>(3));
  CHECK_FALSE(CountArray(json, "items.0").has_value());
  CHECK_FALSE(CountArray(json, "missing").has_value());
  const auto empty_count = CountArray(std::string_view(R"({"arr":[]})"), "arr");
  CHECK_TRUE(empty_count.has_value());
  if (empty_count.has_value()) CHECK_EQ(*empty_count, static_cast<std::size_t>(0));
}

UVPP_TEST(integrations_json_scan, ignores_keys_inside_string_values_and_escapes) {
  const std::string_view shadowed = R"({"a":"b.c","b":{"c":1}})";
  const auto found = Find(shadowed, "b.c");
  CHECK_TRUE(found.has_value());
  if (found.has_value()) CHECK_EQ(std::string(*found), std::string("1"));

  const std::string_view tricky =
      R"({"url":"http://a/b?c=d&e={},[]","quote":"say \"{\",\\","obj":{"x":[10,20]}})";
  const auto url = Find(tricky, "url");
  CHECK_TRUE(url.has_value());
  if (url.has_value()) CHECK_EQ(std::string(*url), std::string("http://a/b?c=d&e={},[]"));
  const auto x1 = Find(tricky, "obj.x.1");
  CHECK_TRUE(x1.has_value());
  if (x1.has_value()) CHECK_EQ(std::string(*x1), std::string("20"));
  const auto quote = Find(tricky, "quote");
  CHECK_TRUE(quote.has_value());
  if (quote.has_value()) CHECK_EQ(std::string(*quote), std::string("say \\\"{\\\",\\\\"));
}

UVPP_TEST(integrations_json_scan, depth_limit_is_64) {
  auto nested = [](int depth) {
    std::string json;
    for (int i = 0; i < depth; ++i) json += "[";
    json += "1";
    for (int i = 0; i < depth; ++i) json += "]";
    return json;
  };
  auto path = [](int depth) {
    std::string p;
    for (int i = 0; i < depth; ++i) {
      if (!p.empty()) p += ".";
      p += "0";
    }
    return p;
  };
  const std::string ok = nested(64);
  const std::string ok_path = path(64);
  const auto at_limit = Find(ok, ok_path);
  CHECK_TRUE(at_limit.has_value());
  if (at_limit.has_value()) CHECK_EQ(std::string(*at_limit), std::string("1"));
  const std::string too_deep = nested(65);
  const std::string deep_path = path(65);
  CHECK_FALSE(Find(too_deep, deep_path).has_value());
  CHECK_FALSE(CountArray(too_deep, path(64)).has_value());
}

UVPP_TEST(integrations_json_scan, invalid_json_returns_nullopt_without_crashing) {
  const std::string_view trailing_comma = R"({"a":1,})";
  CHECK_FALSE(Find(trailing_comma, "a").has_value());
  const std::string_view missing_quote = R"({"a":1,"b":})";
  CHECK_FALSE(Find(missing_quote, "a").has_value());
  CHECK_FALSE(Find(std::string_view(R"({"a":)"), "a").has_value());
  CHECK_FALSE(Find(std::string_view("not json"), "a").has_value());
  CHECK_FALSE(Find(std::string_view(R"({"a":[1,2)"), "a").has_value());
  CHECK_FALSE(Find(std::string_view(R"({"a":"unterminated})"), "a").has_value());
  CHECK_FALSE(Find(std::string_view(R"({"a":01})"), "a").has_value());
}

UVPP_TEST(integrations_json_scan, unescape_handles_bmp_and_preserves_surrogates) {
  uvpp::Result<std::string> cjk = Unescape(R"("\u4e2d")");
  CHECK_TRUE(cjk.has_value());
  if (cjk.has_value()) {
    CHECK_EQ(cjk->size(), static_cast<std::size_t>(3));
    CHECK_EQ(static_cast<unsigned char>((*cjk)[0]), static_cast<unsigned char>(0xE4));
    CHECK_EQ(static_cast<unsigned char>((*cjk)[1]), static_cast<unsigned char>(0xB8));
    CHECK_EQ(static_cast<unsigned char>((*cjk)[2]), static_cast<unsigned char>(0xAD));
  }
  uvpp::Result<std::string> controls = Unescape(R"("a\n\t\"\\")");
  CHECK_TRUE(controls.has_value());
  if (controls.has_value()) CHECK_EQ(*controls, std::string("a\n\t\"\\"));

  uvpp::Result<std::string> surrogate = Unescape(R"("\uD83D\uDE00")");
  CHECK_TRUE(surrogate.has_value());
  if (surrogate.has_value()) CHECK_EQ(*surrogate, std::string(R"(\uD83D\uDE00)"));

  uvpp::Result<std::string> lone = Unescape(R"("\uD800")");
  CHECK_TRUE(lone.has_value());
  if (lone.has_value()) CHECK_EQ(*lone, std::string(R"(\uD800)"));

  uvpp::Result<std::string> invalid = Unescape(R"("\u12")");
  CHECK_FALSE(invalid.has_value());
  uvpp::Result<std::string> bad_escape = Unescape(R"("a\q")");
  CHECK_FALSE(bad_escape.has_value());
  uvpp::Result<std::string> trailing_slash = Unescape(R"("a\)");
  CHECK_FALSE(trailing_slash.has_value());
}
