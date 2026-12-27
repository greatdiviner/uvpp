// Tests for the Elasticsearch client: index verbs, bulk accounting, and the
// ES 6 vs ES 7+ `hits.total` shape.
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <memory>
#include <string>

#include <uvpp/integrations/es_client.h>
#include <uvpp/uvpp.h>

#include "client_fixture.h"
#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS)

namespace {

using uvpp::integrations::EsClient;
using uvpp::integrations::EsOptions;
using uvpp_itest::LoopbackUrl;
using uvpp_itest::SeenRequest;
using uvpp_itest::StartHttp;
using uvpp::Task;
using uvpp_itest::StopHttp;

constexpr const char* kBulkReply =
    "{\"took\":31,\"errors\":true,\"items\":["
    "{\"index\":{\"_index\":\"idx\",\"_id\":\"1\",\"status\":201}},"
    "{\"index\":{\"_index\":\"idx\",\"_id\":\"2\",\"status\":400,"
    "\"error\":{\"type\":\"mapper_parsing_exception\",\"reason\":\"failed to parse field [ts]\"}}},"
    "{\"delete\":{\"_index\":\"idx\",\"_id\":\"3\",\"status\":404,"
    "\"error\":{\"type\":\"document_missing_exception\",\"reason\":\"[_doc][3]: document missing\"}}}"
    "]}";

Task<void> EsHandler(uvpp::http::RequestContext& ctx, SeenRequest* seen) {
  seen->Capture(ctx);
  const std::string target(ctx.path());
  const std::string method = ctx.request().method_text;

  if (target == "/_bulk") {
    co_await ctx.RespondJson(200, kBulkReply);
    co_return;
  }
  if (target == "/es6/_search") {
    co_await ctx.RespondJson(200, "{\"hits\":{\"total\":7,\"hits\":[]}}");
    co_return;
  }
  if (target == "/es7/_search") {
    co_await ctx.RespondJson(200, "{\"hits\":{\"total\":{\"value\":9,\"relation\":\"eq\"}}}");
    co_return;
  }
  if (target == "/bad/_search") {
    co_await ctx.RespondJson(400,
                             "{\"error\":{\"type\":\"search_phase_execution_exception\","
                             "\"reason\":\"all shards failed\"},\"status\":400}");
    co_return;
  }
  if (method == "POST" && target == "/idx/_doc") {
    co_await ctx.RespondJson(201, "{\"_index\":\"idx\",\"_id\":\"auto-1\",\"result\":\"created\"}");
    co_return;
  }
  co_await ctx.RespondJson(201, "{\"_index\":\"idx\",\"_id\":\"7\",\"result\":\"created\"}");
}

EsOptions MakeOptions(unsigned short port) {
  EsOptions options;
  options.base_url = LoopbackUrl(port);
  return options;
}

std::shared_ptr<EsClient> MakeClient(uvpp_itest::LoopThread& thread,
                                     std::shared_ptr<uvpp::http::Client> http, EsOptions options) {
  std::shared_ptr<EsClient> client;
  thread.RunInLoopSync([&]() {
    auto created = EsClient::Create(http, options);
    if (created) client = *created;
  });
  return client;
}

struct Fixture {
  uvpp_itest::LoopThreadHolder holder;
  std::shared_ptr<uvpp::http::Server> server;
  unsigned short port = 0;
  SeenRequest seen;

  bool Start() {
    port = StartHttp(holder.thread, &server, [this](uvpp::http::Server& server_ref) {
      SeenRequest* recorder = &seen;
      server_ref.OnAny("/*", [recorder](uvpp::http::RequestContext& ctx) -> uvpp::Task<void> {
        co_await EsHandler(ctx, recorder);
      });
    });
    return port != 0;
  }

  ~Fixture() { StopHttp(holder.thread, &server); }
};

}  // namespace

UVPP_TEST(integrations_es, index_with_id_puts_and_reports_id) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  EsOptions options = MakeOptions(fixture.port);
  options.username = "elastic";
  options.password = "changeme";
  auto client = MakeClient(fixture.holder.thread, http, options);
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Text id;
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](EsClient* es, uvpp_test::Cell<int>* flag, uvpp_test::Text* out) -> uvpp::Task<void> {
              auto reply = co_await es->Index("idx", "7", "{\"a\":1}");
              if (!reply || !reply->ok()) {
                *flag = reply ? reply->error.status : reply.error();
                co_return;
              }
              out->assign(reply->value.data(), reply->value.size());
              *flag = 0;
            }(client.get(), &done, &id));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(uvpp_itest::Str(fixture.seen.method), std::string("PUT"));
  CHECK_EQ(uvpp_itest::Str(fixture.seen.target), std::string("/idx/_doc/7"));
  CHECK_EQ(fixture.seen.Header("content-type"), std::string("application/json"));
  // elastic:changeme -> base64 "ZWxhc3RpYzpjaGFuZ2VtZQ=="
  CHECK_EQ(fixture.seen.Header("authorization"), std::string("Basic ZWxhc3RpYzpjaGFuZ2VtZQ=="));
  CHECK_EQ(id.str(), std::string("7"));
}

UVPP_TEST(integrations_es, index_without_id_posts_and_reads_generated_id) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Text id;
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](EsClient* es, uvpp_test::Cell<int>* flag, uvpp_test::Text* out) -> uvpp::Task<void> {
              auto reply = co_await es->Index("idx", "", "{\"a\":2}");
              if (!reply || !reply->ok()) {
                *flag = reply ? reply->error.status : reply.error();
                co_return;
              }
              out->assign(reply->value.data(), reply->value.size());
              *flag = 0;
            }(client.get(), &done, &id));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(uvpp_itest::Str(fixture.seen.method), std::string("POST"));
  CHECK_EQ(uvpp_itest::Str(fixture.seen.target), std::string("/idx/_doc"));
  CHECK_EQ(id.str(), std::string("auto-1"));
}

UVPP_TEST(integrations_es, bulk_appends_newline_and_counts_items) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> taken{-1};
  uvpp_test::Cell<int> failed{-1};
  uvpp_test::Text first_error;
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](EsClient* es, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* taken_out,
               uvpp_test::Cell<int>* failed_out, uvpp_test::Text* error_out) -> uvpp::Task<void> {
              // Deliberately missing the trailing newline: the client adds it.
              auto reply = co_await es->Bulk("{\"index\":{}}\n{\"a\":1}");
              if (!reply || !reply->ok()) {
                *flag = reply ? reply->error.status : reply.error();
                co_return;
              }
              *taken_out = static_cast<int>(reply->value.taken);
              *failed_out = static_cast<int>(reply->value.failed);
              error_out->assign(reply->value.first_error.data(), reply->value.first_error.size());
              *flag = 0;
            }(client.get(), &done, &taken, &failed, &first_error));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(uvpp_itest::Str(fixture.seen.target), std::string("/_bulk"));
  CHECK_EQ(fixture.seen.Header("content-type"), std::string("application/x-ndjson"));
  const std::string body = uvpp_itest::Str(fixture.seen.body);
  CHECK_TRUE(!body.empty());
  CHECK_EQ(body.back(), '\n');
  // 3 items, 2 of them failed (index + delete), the first reason wins.
  CHECK_EQ(taken.get(), 1);
  CHECK_EQ(failed.get(), 2);
  CHECK_EQ(first_error.str(), std::string("failed to parse field [ts]"));
}

UVPP_TEST(integrations_es, search_reads_both_hits_total_shapes) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> total7{-1};
  uvpp_test::Cell<int> total6{-1};
  uvpp_test::Text raw;
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](EsClient* es, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* seven,
               uvpp_test::Cell<int>* six, uvpp_test::Text* raw_out) -> uvpp::Task<void> {
              auto modern = co_await es->Search("es7", "{\"query\":{\"match_all\":{}}}");
              if (!modern || !modern->ok()) {
                *flag = modern ? modern->error.status : modern.error();
                co_return;
              }
              *seven = static_cast<int>(modern->value.total);
              raw_out->assign(modern->value.raw.data(), modern->value.raw.size());

              auto legacy = co_await es->Search("es6", "{\"query\":{\"match_all\":{}}}");
              if (!legacy || !legacy->ok()) {
                *flag = legacy ? legacy->error.status : legacy.error();
                co_return;
              }
              *six = static_cast<int>(legacy->value.total);
              *flag = 0;
            }(client.get(), &done, &total7, &total6, &raw));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(total7.get(), 9);  // {"value":9,"relation":"eq"}
  CHECK_EQ(total6.get(), 7);  // bare number
  CHECK_TRUE(raw.str().find("\"relation\":\"eq\"") != std::string::npos);
}

UVPP_TEST(integrations_es, error_body_maps_type_and_reason) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> status{0};
  uvpp_test::Text code;
  uvpp_test::Text message;
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](EsClient* es, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* status_out,
               uvpp_test::Text* code_out, uvpp_test::Text* message_out) -> uvpp::Task<void> {
              auto reply = co_await es->Search("bad", "{}");
              if (!reply) {
                *flag = reply.error();
                co_return;
              }
              if (reply->ok()) {
                *flag = -2;
                co_return;
              }
              *status_out = reply->error.status;
              code_out->assign(reply->error.code.data(), reply->error.code.size());
              message_out->assign(reply->error.message.data(), reply->error.message.size());
              *flag = 0;
            }(client.get(), &done, &status, &code, &message));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(status.get(), 400);
  CHECK_EQ(code.str(), std::string("search_phase_execution_exception"));
  CHECK_EQ(message.str(), std::string("all shards failed"));
}

UVPP_TEST(integrations_es, create_rejects_two_auth_schemes_at_once) {
  uvpp_itest::LoopThreadHolder holder;
  auto http = uvpp_itest::MakeHttpClient(holder.thread);
  CHECK_TRUE(http != nullptr);

  EsOptions both;
  both.base_url = "http://127.0.0.1:9200";
  both.username = "elastic";
  both.api_key = "abc";
  CHECK_EQ(EsClient::Create(http, both).error(), static_cast<int>(UV_EINVAL));

  EsOptions bare;
  bare.base_url = "";
  CHECK_EQ(EsClient::Create(http, bare).error(), static_cast<int>(UV_EINVAL));
}

#endif  // UVPP_HAS_DNS
