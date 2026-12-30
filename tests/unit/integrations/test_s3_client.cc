// Tests for the S3 client: URL layout, per-segment key encoding, SigV4 headers,
// Range, HEAD-as-existence-check, and XML error extraction.
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <uvpp/integrations/s3_client.h>
#include <uvpp/uvpp.h>

#include "client_fixture.h"
#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS)

namespace {

using uvpp::integrations::S3Client;
using uvpp::integrations::S3Options;
using uvpp::integrations::sigv4::Credentials;
using uvpp_itest::LoopbackUrl;
using uvpp_itest::SeenRequest;
using uvpp_itest::StartHttp;
using uvpp::Task;
using uvpp_itest::StopHttp;

constexpr const char* kNoSuchKey =
    "<Error><Code>NoSuchKey</Code><Message>The specified key does not exist.</Message></Error>";
constexpr const char* kAccessDenied =
    "<Error><Code>AccessDenied</Code><Message>Access Denied</Message></Error>";

Credentials TestCredentials() {
  Credentials cred;
  cred.access_key = "AKIDEXAMPLE";
  cred.secret_key = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
  return cred;
}

/// One fake bucket: enough behaviour to exercise every call the client makes.
Task<void> BucketHandler(uvpp::http::RequestContext& ctx, SeenRequest* seen) {
  seen->Capture(ctx);
  const std::string target(ctx.path());
  const std::string method = ctx.request().method_text;

  if (method == "PUT") {
    if (target == "/bucket/denied.txt") {
      co_await ctx.Respond(403, kAccessDenied, "application/xml");
      co_return;
    }
    uvpp::http::Response head;
    head.status = 200;
    head.headers.Set("etag", "\"etag-1\"");
    co_await ctx.Respond(head, std::string_view{});
    co_return;
  }
  if (method == "DELETE") {
    co_await ctx.Respond(204, std::string_view{});
    co_return;
  }
  if (method == "HEAD") {
    if (target == "/bucket/missing.txt") {
      uvpp::http::Response head;
      head.status = 404;
      head.headers.Set("content-length", "0");
      head.headers.Set("content-type", "application/xml");
      co_await ctx.Respond(head, std::string_view{});
      co_return;
    }
    uvpp::http::Response head;
    head.status = 200;
    head.headers.Set("content-length", "42");
    head.headers.Set("etag", "\"abc\"");
    head.headers.Set("last-modified", "Mon, 01 Jan 2024 00:00:00 GMT");
    head.headers.Set("content-type", "text/plain");
    co_await ctx.Respond(head, std::string_view{});
    co_return;
  }

  if (target == "/bucket/missing.txt") {
    co_await ctx.Respond(404, kNoSuchKey, "application/xml");
    co_return;
  }
  if (target == "/bucket/range.txt") {
    uvpp::http::Response head;
    head.status = 206;
    head.headers.Set("content-type", "text/plain");
    co_await ctx.Respond(head, "0123456789");
    co_return;
  }
  co_await ctx.Respond(200, "hello-body", "text/plain");
}

S3Options MakeOptions(unsigned short port) {
  S3Options options;
  options.endpoint = LoopbackUrl(port);
  options.bucket = "bucket";
  options.cred = TestCredentials();
  options.path_style = true;
  return options;
}

std::shared_ptr<S3Client> MakeClient(uvpp_itest::LoopThread& thread,
                                     std::shared_ptr<uvpp::http::Client> http, S3Options options) {
  std::shared_ptr<S3Client> client;
  thread.RunInLoopSync([&]() {
    auto created = S3Client::Create(http, options);
    if (created) client = *created;
  });
  return client;
}

/// A loop thread + fake bucket, torn down by the destructor.
struct Fixture {
  uvpp_itest::LoopThreadHolder holder;
  std::shared_ptr<uvpp::http::Server> server;
  unsigned short port = 0;
  SeenRequest seen;

  bool Start() {
    port = StartHttp(holder.thread, &server, [this](uvpp::http::Server& server_ref) {
      SeenRequest* recorder = &seen;
      server_ref.OnAny("/bucket/*",
                       [recorder](uvpp::http::RequestContext& ctx) -> uvpp::Task<void> {
                         co_await BucketHandler(ctx, recorder);
                       });
    });
    return port != 0;
  }

  ~Fixture() { StopHttp(holder.thread, &server); }
};

}  // namespace

UVPP_TEST(integrations_s3, put_signs_and_encodes_per_segment) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](S3Client* s3, uvpp_test::Cell<int>* flag) -> uvpp::Task<void> {
              auto reply = co_await s3->PutObject("a/b c.txt", "payload", "text/plain");
              *flag = reply ? (reply->ok() ? 0 : 1) : reply.error();
            }(client.get(), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);

  // The slash stays a slash; the space becomes %20. Whole-key encoding would
  // have produced /bucket/a%2Fb%20c.txt and PUT a single flat object name.
  CHECK_EQ(uvpp_itest::Str(fixture.seen.target), std::string("/bucket/a/b%20c.txt"));
  CHECK_EQ(uvpp_itest::Str(fixture.seen.method), std::string("PUT"));
  CHECK_EQ(uvpp_itest::Str(fixture.seen.body), std::string("payload"));
  CHECK_EQ(fixture.seen.Header("content-type"), std::string("text/plain"));

  const std::string auth = fixture.seen.Header("authorization");
  CHECK_EQ(auth.rfind("AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/", 0), std::size_t{0});
  CHECK_TRUE(auth.find("/s3/aws4_request") != std::string::npos);
  CHECK_TRUE(auth.find("SignedHeaders=content-type;host;x-amz-content-sha256;x-amz-date") !=
             std::string::npos);
  CHECK_EQ(fixture.seen.Header("x-amz-date").size(), std::size_t{16});
  CHECK_EQ(fixture.seen.Header("x-amz-content-sha256").size(), std::size_t{64});
  CHECK_EQ(fixture.seen.Header("host"), std::string("127.0.0.1:") + std::to_string(fixture.port));
}

UVPP_TEST(integrations_s3, put_over_max_body_bytes_is_rejected_before_the_wire) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  S3Options options = MakeOptions(fixture.port);
  options.max_body_bytes = 4;
  auto client = MakeClient(fixture.holder.thread, http, options);
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](S3Client* s3, uvpp_test::Cell<int>* flag) -> uvpp::Task<void> {
              auto reply = co_await s3->PutObject("big.txt", "12345");
              *flag = reply ? 0 : reply.error();
            }(client.get(), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), UV_EMSGSIZE);
  CHECK_EQ(fixture.seen.count.get(), 0);
}

UVPP_TEST(integrations_s3, get_range_is_inclusive_on_the_wire) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Text body;
  uvpp_test::Cell<int> partial{0};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](S3Client* s3, uvpp_test::Cell<int>* flag, uvpp_test::Text* out,
               uvpp_test::Cell<int>* is_partial) -> uvpp::Task<void> {
              std::pair<std::uint64_t, std::uint64_t> range{10, 10};
              auto reply = co_await s3->GetObject("range.txt", range);
              if (!reply || !reply->ok()) {
                *flag = reply ? reply->error.status : reply.error();
                co_return;
              }
              out->assign(reply->value.body.data(), reply->value.body.size());
              *is_partial = reply->value.partial ? 1 : 0;
              *flag = 0;
            }(client.get(), &done, &body, &partial));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(fixture.seen.Header("range"), std::string("bytes=10-19"));
  CHECK_EQ(body.str(), std::string("0123456789"));
  CHECK_EQ(partial.get(), 1);
}

UVPP_TEST(integrations_s3, get_missing_key_is_an_http_error_value) {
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
            [](S3Client* s3, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* status_out,
               uvpp_test::Text* code_out, uvpp_test::Text* message_out) -> uvpp::Task<void> {
              auto reply = co_await s3->GetObject("missing.txt");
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
  CHECK_EQ(status.get(), 404);
  CHECK_EQ(code.str(), std::string("NoSuchKey"));
  CHECK_EQ(message.str(), std::string("The specified key does not exist."));
}

UVPP_TEST(integrations_s3, head_reports_size_and_is_not_an_error_on_404) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> exists{0};
  uvpp_test::Cell<int> size{0};
  uvpp_test::Text etag;
  uvpp_test::Text last_modified;
  uvpp_test::Cell<int> missing_exists{1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](S3Client* s3, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* has,
               uvpp_test::Cell<int>* bytes, uvpp_test::Text* tag, uvpp_test::Text* modified,
               uvpp_test::Cell<int>* missing) -> uvpp::Task<void> {
              auto present = co_await s3->HeadObject("head.txt");
              if (!present) {
                *flag = present.error();
                co_return;
              }
              *has = present->exists ? 1 : 0;
              *bytes = static_cast<int>(present->size);
              tag->assign(present->etag.data(), present->etag.size());
              modified->assign(present->last_modified.data(), present->last_modified.size());

              auto absent = co_await s3->HeadObject("missing.txt");
              if (!absent) {
                *flag = absent.error();
                co_return;
              }
              *missing = absent->exists ? 1 : 0;
              *flag = 0;
            }(client.get(), &done, &exists, &size, &etag, &last_modified, &missing_exists));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(exists.get(), 1);
  CHECK_EQ(size.get(), 42);
  CHECK_EQ(etag.str(), std::string("abc"));  // quotes stripped, nothing else
  CHECK_EQ(last_modified.str(), std::string("Mon, 01 Jan 2024 00:00:00 GMT"));
  // A missing object is an answer here, not a transport failure.
  CHECK_EQ(missing_exists.get(), 0);
}

UVPP_TEST(integrations_s3, delete_ok_and_forbidden_maps_to_http_error) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto client = MakeClient(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> status{0};
  uvpp_test::Text code;
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](S3Client* s3, uvpp_test::Cell<int>* flag, uvpp_test::Cell<int>* status_out,
               uvpp_test::Text* code_out) -> uvpp::Task<void> {
              auto removed = co_await s3->DeleteObject("gone.txt");
              if (!removed) {
                *flag = removed.error();
                co_return;
              }
              if (!removed->ok()) {
                *flag = -2;
                co_return;
              }
              auto denied = co_await s3->PutObject("denied.txt", "x");
              if (!denied) {
                *flag = denied.error();
                co_return;
              }
              if (denied->ok()) {
                *flag = -3;
                co_return;
              }
              *status_out = denied->error.status;
              code_out->assign(denied->error.code.data(), denied->error.code.size());
              *flag = 0;
            }(client.get(), &done, &status, &code));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(status.get(), 403);
  CHECK_EQ(code.str(), std::string("AccessDenied"));
}

UVPP_TEST(integrations_s3, url_layout_differs_between_path_and_virtual_host_style) {
  uvpp_itest::LoopThreadHolder holder;
  auto http = uvpp_itest::MakeHttpClient(holder.thread);
  CHECK_TRUE(http != nullptr);

  S3Options path_style;
#if defined(UVPP_HAS_TLS)
  path_style.endpoint = "https://s3.us-east-1.amazonaws.com";
#else
  // S3Client::Create refuses https endpoints in TLS-less builds; the URL layout
  // assertions below are scheme-independent.
  path_style.endpoint = "http://s3.us-east-1.amazonaws.com";
#endif
  path_style.bucket = "my-bucket";
  path_style.cred = TestCredentials();
  path_style.path_style = true;
  auto path_client = MakeClient(holder.thread, http, path_style);
  CHECK_TRUE(path_client != nullptr);
  auto path_url = path_client->ObjectUrl("dir/file name.bin");
  CHECK_TRUE(path_url.has_value());
  CHECK_EQ(path_url->host, std::string("s3.us-east-1.amazonaws.com"));
  CHECK_EQ(path_url->path, std::string("/my-bucket/dir/file%20name.bin"));

  S3Options virtual_host = path_style;
  virtual_host.path_style = false;
  virtual_host.prefix = "logs/";
  auto vhost_client = MakeClient(holder.thread, http, virtual_host);
  CHECK_TRUE(vhost_client != nullptr);
  auto vhost_url = vhost_client->ObjectUrl("2026/12/a.txt");
  CHECK_TRUE(vhost_url.has_value());
  CHECK_EQ(vhost_url->host, std::string("my-bucket.s3.us-east-1.amazonaws.com"));
  CHECK_EQ(vhost_url->path, std::string("/logs/2026/12/a.txt"));
}

UVPP_TEST(integrations_s3, create_rejects_incomplete_options) {
  uvpp_itest::LoopThreadHolder holder;
  auto http = uvpp_itest::MakeHttpClient(holder.thread);
  CHECK_TRUE(http != nullptr);

  S3Options no_bucket;
  no_bucket.endpoint = "http://127.0.0.1:9000";
  no_bucket.cred = TestCredentials();
  CHECK_EQ(S3Client::Create(http, no_bucket).error(), static_cast<int>(UV_EINVAL));

  S3Options no_cred;
  no_cred.endpoint = "http://127.0.0.1:9000";
  no_cred.bucket = "bucket";
  CHECK_EQ(S3Client::Create(http, no_cred).error(), static_cast<int>(UV_EINVAL));

  S3Options no_endpoint;
  no_endpoint.bucket = "bucket";
  no_endpoint.cred = TestCredentials();
  CHECK_EQ(S3Client::Create(http, no_endpoint).error(), static_cast<int>(UV_EINVAL));
}

// Gated against a real S3-compatible endpoint (MinIO in CI): S3TEST_ENDPOINT +
// S3TEST_BUCKET (default "uvpp-test"), credentials from S3TEST_ACCESS_KEY /
// S3TEST_SECRET_KEY (default minioadmin). Skipped when the endpoint is unset.
UVPP_TEST(integrations_s3, minio_roundtrip_gated) {
  const char* endpoint = std::getenv("S3TEST_ENDPOINT");
  if (endpoint == nullptr || endpoint[0] == '\0') {
    std::printf("[  SKIP  ] integrations_s3.minio_roundtrip_gated: S3TEST_ENDPOINT not set\n");
    return;
  }
  const char* bucket_env = std::getenv("S3TEST_BUCKET");
  const char* access_env = std::getenv("S3TEST_ACCESS_KEY");
  const char* secret_env = std::getenv("S3TEST_SECRET_KEY");

  uvpp_itest::LoopThreadHolder holder;
  auto http = uvpp_itest::MakeHttpClient(holder.thread);
  CHECK_TRUE(http != nullptr);
  S3Options options;
  options.endpoint = endpoint;
  options.bucket = (bucket_env != nullptr && bucket_env[0] != '\0') ? bucket_env : "uvpp-test";
  options.cred.access_key = (access_env != nullptr && access_env[0] != '\0') ? access_env : "minioadmin";
  options.cred.secret_key = (secret_env != nullptr && secret_env[0] != '\0') ? secret_env : "minioadmin";
  options.path_style = true;
  auto client = MakeClient(holder.thread, http, options);
  CHECK_TRUE(client != nullptr);

  const std::string key = "目录/带 空格+plus~.txt";
  const std::string payload = "hello minio \xe4\xb8\xad\xe6\x96\x87 payload";

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Text fetched;
  uvpp_test::Cell<int> size{0};
  uvpp_test::Cell<int> exists_after{1};
  uvpp_test::Cell<int> exists_before{0};
  holder.thread.RunInLoopSync([&]() {
    UVPP_GO(holder.thread.loop(),
            [&](S3Client* s3) -> uvpp::Task<void> {
              auto put = co_await s3->PutObject(key, payload, "text/plain");
              if (!put || !put->ok()) {
                done = -2;
                co_return;
              }
              auto head = co_await s3->HeadObject(key);
              if (!head) {
                done = -3;
                co_return;
              }
              exists_before = head->exists ? 1 : 0;
              size = static_cast<int>(head->size);
              auto get = co_await s3->GetObject(key);
              if (!get || !get->ok()) {
                done = -4;
                co_return;
              }
              fetched.assign(get->value.body.data(), get->value.body.size());
              auto del = co_await s3->DeleteObject(key);
              if (!del || !del->ok()) {
                done = -5;
                co_return;
              }
              auto gone = co_await s3->HeadObject(key);
              if (!gone) {
                done = -6;
                co_return;
              }
              exists_after = gone->exists ? 1 : 0;
              done = 0;
            }(client.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(20)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(exists_before.get(), 1);
  CHECK_EQ(size.get(), static_cast<int>(payload.size()));
  CHECK_EQ(fetched.str(), payload);
  CHECK_EQ(exists_after.get(), 0);
}

#endif  // UVPP_HAS_DNS
