// Tests for the Prometheus remote-write client: the three required headers,
// snappy(protobuf(WriteRequest)) round trip through an independent decoder,
// label/timestamp validation refusing before the wire, and 429/400 as Reply
// error values.
//
// SPDX-License-Identifier: MIT

#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/integrations/prom_remote_write.h>
#include <uvpp/integrations/snappy.h>
#include <uvpp/uvpp.h>

#include "client_fixture.h"
#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS)

namespace {

using uvpp::Task;
using uvpp::integrations::EncodeWriteRequest;
using uvpp::integrations::PromSample;
using uvpp::integrations::PromSeries;
using uvpp::integrations::PromWriteOptions;
using uvpp::integrations::PromWriter;
using uvpp::integrations::ValidatePromSeries;
using uvpp_itest::LoopbackUrl;
using uvpp_itest::SeenRequest;
using uvpp_itest::StartHttp;
using uvpp_itest::StopHttp;

// --- a tiny protobuf reader, kept in the test on purpose: decoding with the
// same writer that produced the bytes would prove nothing ---------------------

struct Reader {
  std::string_view data;
  std::size_t pos = 0;

  bool done() const { return pos >= data.size(); }

  bool Varint(std::uint64_t* out) {
    std::uint64_t value = 0;
    int shift = 0;
    while (pos < data.size() && shift < 64) {
      std::uint8_t byte = static_cast<std::uint8_t>(data[pos++]);
      value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
      if ((byte & 0x80) == 0) {
        *out = value;
        return true;
      }
      shift += 7;
    }
    return false;
  }

  bool Length(std::string_view* out) {
    std::uint64_t length = 0;
    if (!Varint(&length)) return false;
    if (length > data.size() - pos) return false;
    *out = data.substr(pos, static_cast<std::size_t>(length));
    pos += static_cast<std::size_t>(length);
    return true;
  }

  bool Double(double* out) {
    if (data.size() - pos < 8) return false;
    std::uint64_t bits = 0;
    for (int i = 0; i < 8; ++i) {
      bits |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(data[pos + i])) << (8 * i);
    }
    pos += 8;
    std::memcpy(out, &bits, 8);
    return true;
  }
};

struct DecodedSeries {
  std::vector<std::pair<std::string, std::string>> labels;
  std::vector<std::pair<double, std::int64_t>> samples;
};

/// Parses a WriteRequest from the wire bytes. Empty on malformed input.
std::vector<DecodedSeries> DecodeWriteRequest(std::string_view wire) {
  std::vector<DecodedSeries> out;
  Reader top{wire};
  while (!top.done()) {
    std::uint64_t key = 0;
    if (!top.Varint(&key)) return {};
    if ((key >> 3) != 1 || (key & 7) != 2) return {};
    std::string_view ts_bytes;
    if (!top.Length(&ts_bytes)) return {};
    DecodedSeries series;
    Reader ts{ts_bytes};
    while (!ts.done()) {
      std::uint64_t field = 0;
      if (!ts.Varint(&field)) return {};
      std::string_view nested;
      if ((field >> 3) != 1 && (field >> 3) != 2) return {};
      if (!ts.Length(&nested)) return {};
      if ((field >> 3) == 1) {
        // Label { string name = 1; string value = 2; }
        std::string name;
        std::string value;
        Reader label{nested};
        while (!label.done()) {
          std::uint64_t lf = 0;
          if (!label.Varint(&lf)) return {};
          std::string_view bytes;
          if (!label.Length(&bytes)) return {};
          if ((lf >> 3) == 1) name = std::string(bytes);
          else if ((lf >> 3) == 2) value = std::string(bytes);
        }
        series.labels.emplace_back(std::move(name), std::move(value));
      } else {
        // Sample { double value = 1; int64 timestamp = 2; }
        double value = 0;
        std::int64_t timestamp = 0;
        Reader sample{nested};
        while (!sample.done()) {
          std::uint64_t sf = 0;
          if (!sample.Varint(&sf)) return {};
          std::uint64_t field_number = sf >> 3;
          std::uint64_t wire_type = sf & 7;
          if (field_number == 1 && wire_type == 1) {
            if (!sample.Double(&value)) return {};
          } else if (field_number == 2 && wire_type == 0) {
            std::uint64_t raw = 0;
            if (!sample.Varint(&raw)) return {};
            timestamp = static_cast<std::int64_t>(raw);
          } else {
            return {};
          }
        }
        series.samples.emplace_back(value, timestamp);
      }
    }
    out.push_back(std::move(series));
  }
  return out;
}

/// Reads the leading varint of a snappy block (= uncompressed length).
bool SnappyUncompressedSize(std::string_view block, std::size_t* out) {
  std::uint64_t value = 0;
  int shift = 0;
  for (std::size_t i = 0; i < block.size() && shift < 64; ++i) {
    std::uint8_t byte = static_cast<std::uint8_t>(block[i]);
    value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0) {
      *out = static_cast<std::size_t>(value);
      return true;
    }
    shift += 7;
  }
  return false;
}

PromSeries MakeSeries() {
  PromSeries series;
  series.labels = {{"__name__", "http_requests_total"}, {"job", "uvpp"}, {"code", "200"}};
  series.samples = {{12.5, 1700000000000}, {1500.25, 1700000015000}};
  return series;
}

PromWriteOptions MakeOptions(unsigned short port) {
  PromWriteOptions options;
  options.url = LoopbackUrl(port) + "/api/v1/write";
  return options;
}

std::shared_ptr<PromWriter> MakeWriter(uvpp_itest::LoopThread& thread,
                                       std::shared_ptr<uvpp::http::Client> http,
                                       PromWriteOptions options) {
  std::shared_ptr<PromWriter> writer;
  thread.RunInLoopSync([&]() {
    auto created = PromWriter::Create(http, options);
    if (created) writer = *created;
  });
  return writer;
}

struct Fixture {
  uvpp_itest::LoopThreadHolder holder;
  std::shared_ptr<uvpp::http::Server> server;
  unsigned short port = 0;
  SeenRequest seen;

  bool Start() {
    port = StartHttp(holder.thread, &server, [this](uvpp::http::Server& server_ref) {
      SeenRequest* recorder = &seen;
      server_ref.OnPost("/api/v1/write",
                        [recorder](uvpp::http::RequestContext& ctx) -> Task<void> {
                          recorder->Capture(ctx);
                          co_await ctx.Respond(204, std::string_view{});
                        });
    });
    return port != 0;
  }

  ~Fixture() { StopHttp(holder.thread, &server); }
};

}  // namespace

UVPP_TEST(integrations_prom, write_sends_remote_write_headers_and_roundtrips_series) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto writer = MakeWriter(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(writer != nullptr);

  std::vector<PromSeries> batch;
  batch.push_back(MakeSeries());
  PromSeries second;
  second.labels = {{"__name__", "up"}};
  second.samples = {{1.0, -1}};  // negative int64 timestamp: ten-byte varint
  batch.push_back(second);

  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](PromWriter* prom, std::span<const PromSeries> series,
               uvpp_test::Cell<int>* flag) -> Task<void> {
              auto reply = co_await prom->Write(series);
              *flag = reply ? (reply->ok() ? 0 : reply->error.status) : reply.error();
            }(writer.get(), std::span<const PromSeries>(batch), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);

  // Content-Type always has parameters on http::Client's PUT/POST helpers, but
  // Do() sends exactly the fields we set (plus Host/Content-Length).
  CHECK_EQ(fixture.seen.Header("content-encoding"), std::string("snappy"));
  CHECK_EQ(fixture.seen.Header("content-type"), std::string("application/x-protobuf"));
  CHECK_EQ(fixture.seen.Header("x-prometheus-remote-write-version"), std::string("0.1.0"));
  CHECK_EQ(uvpp_itest::Str(fixture.seen.method), std::string("POST"));
  CHECK_EQ(uvpp_itest::Str(fixture.seen.target), std::string("/api/v1/write"));

  const std::string body = uvpp_itest::Str(fixture.seen.body);
  CHECK_TRUE(!body.empty());
  std::size_t raw_size = 0;
  CHECK_TRUE(SnappyUncompressedSize(body, &raw_size));
  auto wire = uvpp::integrations::snappy::Decode(body, raw_size);
  CHECK_TRUE(wire.has_value());

  auto decoded = DecodeWriteRequest(*wire);
  CHECK_EQ(decoded.size(), std::size_t{2});
  if (decoded.size() == 2) {
    CHECK_EQ(decoded[0].labels.size(), std::size_t{3});
    CHECK_EQ(decoded[0].labels[0].first, std::string("__name__"));
    CHECK_EQ(decoded[0].labels[0].second, std::string("http_requests_total"));
    CHECK_EQ(decoded[0].labels[2].first, std::string("code"));
    CHECK_EQ(decoded[0].labels[2].second, std::string("200"));
    CHECK_EQ(decoded[0].samples.size(), std::size_t{2});
    CHECK_TRUE(std::fabs(decoded[0].samples[0].first - 12.5) < 1e-12);
    CHECK_EQ(decoded[0].samples[0].second, static_cast<std::int64_t>(1700000000000));
    CHECK_TRUE(std::fabs(decoded[0].samples[1].first - 1500.25) < 1e-12);
    CHECK_EQ(decoded[0].samples[1].second, static_cast<std::int64_t>(1700000015000));

    CHECK_EQ(decoded[1].labels.size(), std::size_t{1});
    CHECK_EQ(decoded[1].labels[0].second, std::string("up"));
    CHECK_EQ(decoded[1].samples[0].second, static_cast<std::int64_t>(-1));
  }
}

UVPP_TEST(integrations_prom, validation_rejects_before_the_wire) {
  CHECK_EQ(ValidatePromSeries({}), 0);

  // Missing __name__ (expression scope would not compile; use make/commit style).
  std::vector<PromSeries> missing_name(1);
  missing_name[0].labels = {{"job", "uvpp"}};
  missing_name[0].samples = {{1.0, 1}};
  CHECK_EQ(ValidatePromSeries(missing_name), static_cast<int>(UV_EINVAL));

  // Duplicate label name.
  std::vector<PromSeries> duplicate(1);
  duplicate[0].labels = {{"__name__", "up"}, {"job", "a"}, {"job", "b"}};
  duplicate[0].samples = {{1.0, 1}};
  CHECK_EQ(ValidatePromSeries(duplicate), static_cast<int>(UV_EINVAL));

  // Empty label value.
  std::vector<PromSeries> empty_value(1);
  empty_value[0].labels = {{"__name__", "up"}, {"job", ""}};
  empty_value[0].samples = {{1.0, 1}};
  CHECK_EQ(ValidatePromSeries(empty_value), static_cast<int>(UV_EINVAL));

  // Timestamp must be milliseconds and non-zero.
  std::vector<PromSeries> zero_ts(1);
  zero_ts[0].labels = {{"__name__", "up"}};
  zero_ts[0].samples = {{1.0, 0}};
  CHECK_EQ(ValidatePromSeries(zero_ts), static_cast<int>(UV_EINVAL));

  // None of those cost a request.
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  auto writer = MakeWriter(fixture.holder.thread, http, MakeOptions(fixture.port));
  CHECK_TRUE(writer != nullptr);

  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](PromWriter* prom, std::span<const PromSeries> bad,
               uvpp_test::Cell<int>* flag) -> Task<void> {
              auto reply = co_await prom->Write(bad);
              *flag = reply ? 0 : reply.error();
            }(writer.get(), std::span<const PromSeries>(zero_ts), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), UV_EINVAL);
  CHECK_EQ(fixture.seen.count.get(), 0);
}

UVPP_TEST(integrations_prom, oversized_batch_is_rejected_without_a_request) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  PromWriteOptions options = MakeOptions(fixture.port);
  options.max_batch_bytes = 8;
  auto writer = MakeWriter(fixture.holder.thread, http, options);
  CHECK_TRUE(writer != nullptr);

  std::vector<PromSeries> batch;
  batch.push_back(MakeSeries());

  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](PromWriter* prom, std::span<const PromSeries> series,
               uvpp_test::Cell<int>* flag) -> Task<void> {
              auto reply = co_await prom->Write(series);
              *flag = reply ? 0 : reply.error();
            }(writer.get(), std::span<const PromSeries>(batch), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), UV_EMSGSIZE);
  CHECK_EQ(fixture.seen.count.get(), 0);
}

UVPP_TEST(integrations_prom, auth_is_basic_or_bearer_and_never_both) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);

  PromWriteOptions bearer = MakeOptions(fixture.port);
  bearer.bearer_token = "tok-123";
  auto bearer_writer = MakeWriter(fixture.holder.thread, http, bearer);
  CHECK_TRUE(bearer_writer != nullptr);

  PromWriteOptions both = MakeOptions(fixture.port);
  both.username = "prom";
  both.password = "secret";
  both.bearer_token = "tok-123";
  CHECK_EQ(PromWriter::Create(http, both).error(), static_cast<int>(UV_EINVAL));

  std::vector<PromSeries> batch;
  batch.push_back(MakeSeries());
  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](PromWriter* prom, std::span<const PromSeries> series,
               uvpp_test::Cell<int>* flag) -> Task<void> {
              auto reply = co_await prom->Write(series);
              *flag = reply ? (reply->ok() ? 0 : reply->error.status) : reply.error();
            }(bearer_writer.get(), std::span<const PromSeries>(batch), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(fixture.seen.Header("authorization"), std::string("Bearer tok-123"));
}

UVPP_TEST(integrations_prom, basic_auth_header_is_exact) {
  Fixture fixture;
  CHECK_TRUE(fixture.Start());
  auto http = uvpp_itest::MakeHttpClient(fixture.holder.thread);
  CHECK_TRUE(http != nullptr);
  PromWriteOptions basic = MakeOptions(fixture.port);
  basic.username = "prom";
  basic.password = "secret";
  auto writer = MakeWriter(fixture.holder.thread, http, basic);
  CHECK_TRUE(writer != nullptr);

  std::vector<PromSeries> batch;
  batch.push_back(MakeSeries());
  uvpp_test::Cell<int> done{-1};
  fixture.holder.thread.RunInLoopSync([&]() {
    UVPP_GO(fixture.holder.thread.loop(),
            [](PromWriter* prom, std::span<const PromSeries> series,
               uvpp_test::Cell<int>* flag) -> Task<void> {
              auto reply = co_await prom->Write(series);
              *flag = reply ? (reply->ok() ? 0 : reply->error.status) : reply.error();
            }(writer.get(), std::span<const PromSeries>(batch), &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(fixture.seen.Header("authorization"), std::string("Basic cHJvbTpzZWNyZXQ="));
}

UVPP_TEST(integrations_prom, status_429_and_400_are_reply_errors_with_body_message) {
  uvpp_itest::LoopThreadHolder holder;
  std::shared_ptr<uvpp::http::Server> server;
  unsigned short port = 0;
  uvpp_test::Cell<int> mode{429};
  port = StartHttp(holder.thread, &server, [&mode](uvpp::http::Server& server_ref) {
    server_ref.OnPost("/api/v1/write", [&mode](uvpp::http::RequestContext& ctx) -> Task<void> {
      if (mode.get() == 429) {
        co_await ctx.Respond(429, "out of order samples", "text/plain");
      } else {
        co_await ctx.Respond(400, "invalid label name", "text/plain");
      }
    });
  });
  CHECK_TRUE(port != 0);
  auto http = uvpp_itest::MakeHttpClient(holder.thread);
  CHECK_TRUE(http != nullptr);
  auto writer = MakeWriter(holder.thread, http, MakeOptions(port));
  CHECK_TRUE(writer != nullptr);

  std::vector<PromSeries> batch;
  batch.push_back(MakeSeries());

  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> status{0};
  uvpp_test::Text message;
  holder.thread.RunInLoopSync([&]() {
    UVPP_GO(holder.thread.loop(),
            [](PromWriter* prom, std::span<const PromSeries> series, uvpp_test::Cell<int>* flag,
               uvpp_test::Cell<int>* status_out, uvpp_test::Text* message_out) -> Task<void> {
              auto limited = co_await prom->Write(series);
              if (!limited) {
                *flag = limited.error();
                co_return;
              }
              if (limited->ok()) {
                *flag = -2;
                co_return;
              }
              *status_out = limited->error.status;
              message_out->assign(limited->error.message.data(), limited->error.message.size());
              *flag = 0;
            }(writer.get(), std::span<const PromSeries>(batch), &done, &status, &message));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(status.get(), 429);
  CHECK_EQ(message.str(), std::string("out of order samples"));

  mode = 400;
  done = -1;
  message.assign("", 0);
  holder.thread.RunInLoopSync([&]() {
    UVPP_GO(holder.thread.loop(),
            [](PromWriter* prom, std::span<const PromSeries> series, uvpp_test::Cell<int>* flag,
               uvpp_test::Cell<int>* status_out, uvpp_test::Text* message_out) -> Task<void> {
              auto rejected = co_await prom->Write(series);
              if (!rejected) {
                *flag = rejected.error();
                co_return;
              }
              if (rejected->ok()) {
                *flag = -2;
                co_return;
              }
              *status_out = rejected->error.status;
              message_out->assign(rejected->error.message.data(), rejected->error.message.size());
              *flag = 0;
            }(writer.get(), std::span<const PromSeries>(batch), &done, &status, &message));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() != -1; }, std::chrono::seconds(10)));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(status.get(), 400);
  CHECK_EQ(message.str(), std::string("invalid label name"));
  StopHttp(holder.thread, &server);
}

UVPP_TEST(integrations_prom, create_validates_url_and_auth_combo) {
  uvpp_itest::LoopThreadHolder holder;
  auto http = uvpp_itest::MakeHttpClient(holder.thread);
  CHECK_TRUE(http != nullptr);

  PromWriteOptions no_url;
  CHECK_EQ(PromWriter::Create(http, no_url).error(), static_cast<int>(UV_EINVAL));

  PromWriteOptions root_only;
  root_only.url = "http://127.0.0.1:9090/";
  CHECK_EQ(PromWriter::Create(http, root_only).error(), static_cast<int>(UV_EINVAL));

  PromWriteOptions both;
  both.url = "http://127.0.0.1:9090/api/v1/write";
  both.username = "u";
  both.bearer_token = "t";
  CHECK_EQ(PromWriter::Create(http, both).error(), static_cast<int>(UV_EINVAL));

  PromWriteOptions good;
  good.url = "http://127.0.0.1:9090/api/v1/write";
  CHECK_TRUE(PromWriter::Create(http, good).has_value());
}

#endif  // UVPP_HAS_DNS