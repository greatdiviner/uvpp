// Tests for the integrations MetricSink wiring: the §16 metric names, the
// service/status labels, and the service-specific counters. A recording sink
// captures every point so the assertions are about what was emitted, not about
// a particular metrics backend.
//
// SPDX-License-Identifier: MIT

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/integrations/consul_client.h>
#include <uvpp/integrations/es_client.h>
#include <uvpp/integrations/prom_remote_write.h>
#include <uvpp/integrations/s3_client.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/uvpp.h>

#include "client_fixture.h"
#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS)

namespace {

using uvpp::integrations::ConsulClient;
using uvpp::integrations::ConsulOptions;
using uvpp::integrations::EsClient;
using uvpp::integrations::EsOptions;
using uvpp::integrations::PromSeries;
using uvpp::integrations::PromWriteOptions;
using uvpp::integrations::PromWriter;
using uvpp::integrations::S3Client;
using uvpp::integrations::S3Options;
using uvpp::integrations::sigv4::Credentials;
using uvpp_itest::LoopbackUrl;
using uvpp_itest::SeenRequest;
using uvpp_itest::StartHttp;
using uvpp_itest::StopHttp;

struct Point {
  std::string kind;  // counter / gauge / histogram
  std::string name;
  std::string labels;
  double value = 0;
};

class RecordingSink final : public uvpp::metrics::MetricSink {
 public:
  void OnCounter(std::string_view name, double value, std::string_view labels,
                 std::string_view) override {
    Add("counter", name, labels, value);
  }
  void OnGauge(std::string_view name, double value, std::string_view labels,
               std::string_view) override {
    Add("gauge", name, labels, value);
  }
  void OnHistogram(std::string_view name, double value, std::string_view labels,
                   std::string_view) override {
    Add("histogram", name, labels, value);
  }
  void OnEvent(std::string_view name, std::string_view labels, std::string_view) override {
    Add("event", name, labels, 0);
  }

  std::vector<Point> points() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return points_;
  }

  /// Sum of every counter named |name| (0 when none).
  double CounterSum(std::string_view name) const {
    double sum = 0;
    for (const Point& point : points()) {
      if (point.kind == "counter" && point.name == name) sum += point.value;
    }
    return sum;
  }

  bool Has(std::string_view name, std::string_view labels_contains = {}) const {
    for (const Point& point : points()) {
      if (point.name != name) continue;
      if (labels_contains.empty() || point.labels.find(labels_contains) != std::string::npos) {
        return true;
      }
    }
    return false;
  }

 private:
  void Add(const char* kind, std::string_view name, std::string_view labels, double value) {
    std::lock_guard<std::mutex> lock(mutex_);
    points_.push_back(Point{kind, std::string(name), std::string(labels), value});
  }

  mutable std::mutex mutex_;
  std::vector<Point> points_;
};

uvpp::Task<void> Handler(uvpp::http::RequestContext& ctx, SeenRequest* seen) {
  seen->Capture(ctx);
  const std::string target(ctx.path());
  if (target == "/bucket/missing.txt") {
    co_await ctx.Respond(404, "<Error><Code>NoSuchKey</Code><Message>gone</Message></Error>",
                         "application/xml");
    co_return;
  }
  if (target == "/v1/kv/missing") {
    co_await ctx.Respond(404, std::string_view{});
    co_return;
  }
  if (target == "/api/v1/write") {
    co_await ctx.Respond(204, std::string_view{});
    co_return;
  }
  if (target == "/idx/_search") {
    co_await ctx.RespondJson(200, "{\"hits\":{\"total\":{\"value\":3}}}");
    co_return;
  }
  co_await ctx.Respond(200, "hello-body", "text/plain");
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
        co_await Handler(ctx, recorder);
      });
    });
    return port != 0;
  }

  ~Fixture() { StopHttp(holder.thread, &server); }
};

PromSeries OneSeries() {
  PromSeries series;
  series.labels = {{"__name__", "up"}, {"job", "uvpp"}};
  series.samples = {{1.0, 1700000000000}, {1.0, 1700000015000}};
  return series;
}

}  // namespace

UVPP_TEST(integrations_metrics, s3_emits_requests_latency_signed_and_bytes) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto sink = std::make_shared<RecordingSink>();

  S3Options options;
  options.endpoint = LoopbackUrl(fixture.port);
  options.bucket = "bucket";
  options.cred = Credentials{"AKIDEXAMPLE", "secret", ""};
  options.path_style = true;
  options.sink = sink;
  std::shared_ptr<S3Client> client;
  fixture.holder.thread.RunInLoopSync([&]() {
    auto created = S3Client::Create(http, options);
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](S3Client* s3, uvpp_test::Cell<int>* flag) -> uvpp::Task<void> {
              auto put = co_await s3->PutObject("a.txt", "hello-body");
              auto get = co_await s3->GetObject("a.txt");
              auto missing = co_await s3->GetObject("missing.txt");
              if (!put || !put->ok() || !get || !get->ok()) {
                *flag = -2;
                co_return;
              }
              if (!missing || missing->ok() || missing->error.status != 404) {
                *flag = -3;
                co_return;
              }
              *flag = 0;
            }(client.get(), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);

  // 3 exchanges, 3 signatures (one per request), 1 404.
  CHECK_EQ(sink->CounterSum("integrations.http.requests"), 3.0);
  CHECK_EQ(sink->CounterSum("integrations.sigv4.signed"), 3.0);
  CHECK_TRUE(sink->Has("integrations.http.requests", "service=s3"));
  CHECK_TRUE(sink->Has("integrations.http.latency_us", "service=s3"));
  CHECK_TRUE(sink->Has("integrations.http.errors", "service=s3,status=404"));
  CHECK_EQ(sink->CounterSum("integrations.http.errors"), 1.0);
  // "hello-body" sent once, received once; the 404 reply has no body bytes counted.
  CHECK_EQ(sink->CounterSum("integrations.s3.bytes_out"), 10.0);
  CHECK_EQ(sink->CounterSum("integrations.s3.bytes_in"), 10.0);
}

UVPP_TEST(integrations_metrics, prom_emits_pb_snappy_and_volume_counters) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto sink = std::make_shared<RecordingSink>();

  PromWriteOptions options;
  options.url = LoopbackUrl(fixture.port) + "/api/v1/write";
  options.sink = sink;
  std::shared_ptr<PromWriter> writer;
  fixture.holder.thread.RunInLoopSync([&]() {
    auto created = PromWriter::Create(http, options);
    if (created) writer = *created;
  });
  CHECK_TRUE(writer != nullptr);

  std::vector<PromSeries> batch;
  batch.push_back(OneSeries());
  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](PromWriter* prom, std::span<const PromSeries> series,
               uvpp_test::Cell<int>* flag) -> uvpp::Task<void> {
              auto reply = co_await prom->Write(series);
              *flag = reply ? (reply->ok() ? 0 : -2) : reply.error();
            }(writer.get(), std::span<const PromSeries>(batch), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);

  CHECK_EQ(sink->CounterSum("integrations.http.requests"), 1.0);
  CHECK_TRUE(sink->Has("integrations.http.requests", "service=prom"));
  CHECK_TRUE(sink->Has("integrations.http.latency_us", "service=prom"));
  CHECK_TRUE(sink->CounterSum("integrations.pb.bytes") > 0.0);
  CHECK_EQ(sink->CounterSum("integrations.prom.series_sent"), 1.0);
  CHECK_EQ(sink->CounterSum("integrations.prom.samples_sent"), 2.0);
  bool ratio_seen = false;
  for (const Point& point : sink->points()) {
    if (point.name == "integrations.snappy.ratio") {
      ratio_seen = true;
      // Literal-only snappy is slightly larger than the input.
      CHECK_TRUE(point.value > 1.0);
    }
  }
  CHECK_TRUE(ratio_seen);
}

UVPP_TEST(integrations_metrics, es_and_consul_emit_with_their_service_labels) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto sink = std::make_shared<RecordingSink>();

  EsOptions es_options;
  es_options.base_url = LoopbackUrl(fixture.port);
  es_options.sink = sink;
  ConsulOptions consul_options;
  consul_options.base_url = LoopbackUrl(fixture.port);
  consul_options.sink = sink;

  std::shared_ptr<EsClient> es;
  std::shared_ptr<ConsulClient> consul;
  fixture.holder.thread.RunInLoopSync([&]() {
    auto es_created = EsClient::Create(http, es_options);
    if (es_created) es = *es_created;
    auto consul_created = ConsulClient::Create(http, consul_options);
    if (consul_created) consul = *consul_created;
  });
  CHECK_TRUE(es != nullptr);
  CHECK_TRUE(consul != nullptr);

  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](EsClient* es_ptr, ConsulClient* consul_ptr,
               uvpp_test::Cell<int>* flag) -> uvpp::Task<void> {
              auto search = co_await es_ptr->Search("idx", "{}");
              auto kv = co_await consul_ptr->KvGet("missing");
              if (!search || !search->ok() || !kv || !kv->ok()) {
                *flag = -2;
                co_return;
              }
              *flag = 0;
            }(es.get(), consul.get(), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);

  CHECK_EQ(sink->CounterSum("integrations.http.requests"), 2.0);
  CHECK_TRUE(sink->Has("integrations.http.requests", "service=es"));
  CHECK_TRUE(sink->Has("integrations.http.requests", "service=consul"));
  // Consul's 404 for a missing key is an HTTP error class answer == false.
  CHECK_TRUE(sink->Has("integrations.http.errors", "service=consul,status=404"));
  CHECK_EQ(sink->CounterSum("integrations.http.errors"), 1.0);
}

#endif  // UVPP_HAS_DNS