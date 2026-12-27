// Tests for the Consul client: `?raw` KV reads, the literal `true`/`false`
// write reply, and the health endpoint's address fallback.
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <uvpp/integrations/consul_client.h>
#include <uvpp/uvpp.h>

#include "client_fixture.h"
#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS)

namespace {

using uvpp::integrations::ConsulClient;
using uvpp::integrations::ConsulOptions;
using uvpp_itest::LoopbackUrl;
using uvpp_itest::SeenRequest;
using uvpp_itest::StartHttp;
using uvpp::Task;
using uvpp_itest::StopHttp;

constexpr const char* kHealth =
    "["
    "{\"Node\":{\"Node\":\"node-a\",\"Address\":\"10.0.0.1\"},"
    "\"Service\":{\"ID\":\"api-1\",\"Service\":\"api\",\"Address\":\"10.0.0.11\",\"Port\":8080}},"
    "{\"Node\":{\"Node\":\"node-b\",\"Address\":\"10.0.0.2\"},"
    "\"Service\":{\"ID\":\"api-2\",\"Service\":\"api\",\"Address\":\"\",\"Port\":8081}},"
    "{\"Node\":{\"Node\":\"node-c\",\"Address\":\"\"},"
    "\"Service\":{\"ID\":\"api-3\",\"Service\":\"api\",\"Address\":\"\",\"Port\":8082}}"
    "]";

Task<void> ConsulHandler(uvpp::http::RequestContext& ctx, SeenRequest* seen) {
  seen->Capture(ctx);
  const std::string target(ctx.path());
  const std::string method = ctx.request().method_text;

  if (target == "/v1/kv/missing") {
    co_await ctx.Respond(404, std::string_view{});
    co_return;
  }
  if (target == "/v1/health/service/api") {
    co_await ctx.RespondJson(200, kHealth);
    co_return;
  }
  if (method == "GET") {
    co_await ctx.Respond(200, "raw-bytes:v1", "application/octet-stream");
    co_return;
  }
  if (method == "PUT") {
    co_await ctx.Respond(200, "true");
    co_return;
  }
  if (method == "DELETE") {
    co_await ctx.Respond(200, "true");
    co_return;
  }
  co_await ctx.Respond(405, std::string_view{});
}

ConsulOptions MakeOptions(unsigned short port) {
  ConsulOptions options;
  options.base_url = LoopbackUrl(port);
  return options;
}

std::shared_ptr<ConsulClient> MakeClient(uvpp_itest::LoopThread& thread,
                                         std::shared_ptr<uvpp::http::Client> http,
                                         ConsulOptions options) {
  std::shared_ptr<ConsulClient> client;
  thread.RunInLoopSync([&]() {
    auto created = ConsulClient::Create(http, options);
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
      server_ref.OnAny("/v1/*", [recorder](uvpp::http::RequestContext& ctx) -> uvpp::Task<void> {
        co_await ConsulHandler(ctx, recorder);
      });
    });
    return port != 0;
  }

  ~Fixture() { StopHttp(holder.thread, &server); }
};

}  // namespace

UVPP_TEST(integrations_consul, kv_get_returns_raw_bytes_and_uses_raw_endpoint) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  ConsulOptions options = MakeOptions(fixture.port);
  options.token = "secret-token";
  options.datacenter = "dc1";
  auto client = MakeClient(fixture.holder.thread, http, options);
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> exists{0};
  uvpp_test::Text value;
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](ConsulClient* consul, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* has,
               uvpp_test::Text* out) -> uvpp::Task<void> {
              auto reply = co_await consul->KvGet("app/config");
              if (!reply || !reply->ok()) {
                *flag = reply ? reply->error.status : reply.error();
                co_return;
              }
              *has = reply->value.exists ? 1 : 0;
              out->assign(reply->value.value.data(), reply->value.value.size());
              *flag = 0;
            }(client.get(), &done, &exists, &value));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(exists.get(), 1);
  CHECK_EQ(value.str(), std::string("raw-bytes:v1"));
  CHECK_EQ(uvpp_itest::Str(fixture.seen.target), std::string("/v1/kv/app/config"));
  // ?raw is the whole reason there is no base64 decode here, and ?dc= rides along.
  CHECK_EQ(uvpp_itest::Str(fixture.seen.query), std::string("raw&dc=dc1"));
  CHECK_EQ(fixture.seen.Header("x-consul-token"), std::string("secret-token"));
}

UVPP_TEST(integrations_consul, kv_get_missing_key_is_not_an_error) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> exists{1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](ConsulClient* consul, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* has)
                -> uvpp::Task<void> {
              auto reply = co_await consul->KvGet("missing");
              if (!reply) {
                *flag = reply.error();
                co_return;
              }
              if (!reply->ok()) {
                *flag = -2;
                co_return;
              }
              *has = reply->value.exists ? 1 : 0;
              *flag = 0;
            }(client.get(), &done, &exists));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(exists.get(), 0);
}

UVPP_TEST(integrations_consul, kv_put_and_delete_compare_the_literal_booleans) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> put{0};
  uvpp_test::Cell<int> removed{0};
  uvpp_test::Cell<int> missing_delete{0};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](ConsulClient* consul, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* put_out,
               uvpp_test::Cell<int>* removed_out, uvpp_test::Cell<int>* missing_out)
                -> uvpp::Task<void> {
              auto wrote = co_await consul->KvPut("app/x", "v1");
              if (!wrote || !wrote->ok()) {
                *flag = wrote ? wrote->error.status : wrote.error();
                co_return;
              }
              *put_out = wrote->value ? 1 : 0;

              auto deleted = co_await consul->KvDelete("app/x");
              if (!deleted || !deleted->ok()) {
                *flag = deleted ? deleted->error.status : deleted.error();
                co_return;
              }
              *removed_out = deleted->value ? 1 : 0;

              // Consul answers DELETE on a missing key with 404; the caller's
              // postcondition ("the key is gone") still holds.
              auto again = co_await consul->KvDelete("missing");
              if (!again || !again->ok()) {
                *flag = again ? again->error.status : again.error();
                co_return;
              }
              *missing_out = again->value ? 1 : 0;
              *flag = 0;
            }(client.get(), &done, &put, &removed, &missing_delete));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(put.get(), 1);
  CHECK_EQ(removed.get(), 1);
  CHECK_EQ(missing_delete.get(), 1);
  CHECK_EQ(uvpp_itest::Str(fixture.seen.first_body), std::string("v1"));  // KV PUT payload
}

UVPP_TEST(integrations_consul, health_service_falls_back_to_node_address) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> count{-1};
  uvpp_test::Cell<int> skipped{-1};
  uvpp_test::Cell<int> port{0};
  uvpp_test::Text second_address;
  uvpp_test::Text first_address;
  uvpp_test::Text first_id;
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](ConsulClient* consul, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* count_out,
               uvpp_test::Cell<int>* skipped_out, uvpp_test::Cell<int>* port_out,
               uvpp_test::Text* first_addr, uvpp_test::Text* second_addr, uvpp_test::Text* id_out)
                -> uvpp::Task<void> {
              auto reply = co_await consul->HealthService("api");
              if (!reply || !reply->ok()) {
                *flag = reply ? reply->error.status : reply.error();
                co_return;
              }
              *count_out = static_cast<int>(reply->value.instances.size());
              *skipped_out = static_cast<int>(reply->value.skipped);
              if (!reply->value.instances.empty()) {
                const auto& first = reply->value.instances[0];
                first_addr->assign(first.address.data(), first.address.size());
                id_out->assign(first.id.data(), first.id.size());
                *port_out = first.port;
              }
              if (reply->value.instances.size() > 1) {
                const auto& second = reply->value.instances[1];
                second_addr->assign(second.address.data(), second.address.size());
              }
              *flag = 0;
            }(client.get(), &done, &count, &skipped, &port, &first_address, &second_address,
              &first_id));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(count.get(), 2);    // the third entry has no address at all
  CHECK_EQ(skipped.get(), 1);
  CHECK_EQ(first_address.str(), std::string("10.0.0.11"));
  CHECK_EQ(second_address.str(), std::string("10.0.0.2"));  // Node.Address fallback
  CHECK_EQ(first_id.str(), std::string("api-1"));
  CHECK_EQ(port.get(), 8080);
  CHECK_EQ(uvpp_itest::Str(fixture.seen.query), std::string("passing"));
  CHECK_EQ(uvpp_itest::Str(fixture.seen.target), std::string("/v1/health/service/api"));
}

#endif  // UVPP_HAS_DNS
