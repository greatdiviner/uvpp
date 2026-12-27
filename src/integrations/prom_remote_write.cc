// uvpp integrations — Prometheus remote-write.
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/prom_remote_write.h>

#include <uvpp/core/util.h>
#include <uvpp/integrations/pb.h>
#include <uvpp/integrations/snappy.h>

#include <uv.h>

#include "client_util.h"

#include <span>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace integrations {

namespace {

// Wire schema (remote.proto / types.proto, v0.1.0):
//   WriteRequest { repeated TimeSeries timeseries = 1; }
//   TimeSeries   { repeated Label labels = 1; repeated Sample samples = 2; }
//   Label        { string name = 1; string value = 2; }
//   Sample       { double value = 1; int64 timestamp = 2; }

}  // namespace

int ValidatePromSeries(std::span<const PromSeries> series) {
  for (const PromSeries& one : series) {
    bool has_name = false;
    std::vector<std::string_view> seen;
    seen.reserve(one.labels.size());
    for (const auto& [name, value] : one.labels) {
      if (name.empty()) return UV_EINVAL;
      if (value.empty()) return UV_EINVAL;
      for (std::string_view previous : seen) {
        if (previous == name) return UV_EINVAL;
      }
      seen.push_back(name);
      if (name == "__name__") has_name = true;
    }
    if (!has_name) return UV_EINVAL;
    for (const PromSample& sample : one.samples) {
      // The task book's rule: a timestamp must be milliseconds and non-zero.
      if (sample.timestamp_ms == 0) return UV_EINVAL;
    }
  }
  return 0;
}

std::string EncodeWriteRequest(std::span<const PromSeries> series) {
  pb::Writer writer;
  for (const PromSeries& one : series) {
    pb::Writer ts;
    for (const auto& [name, value] : one.labels) {
      pb::Writer label;
      label.String(1, name);
      label.String(2, value);
      ts.Message(1, label);
    }
    for (const PromSample& sample : one.samples) {
      pb::Writer out;
      out.Double(1, sample.value);
      out.Varint(2, static_cast<std::uint64_t>(sample.timestamp_ms));
      ts.Message(2, out);
    }
    writer.Message(1, ts);
  }
  return std::string(writer.bytes());
}

#if defined(UVPP_HAS_DNS)

PromWriter::PromWriter(std::shared_ptr<http::Client> http, PromWriteOptions options)
    : http_(std::move(http)), options_(std::move(options)) {}

Result<std::shared_ptr<PromWriter>> PromWriter::Create(std::shared_ptr<http::Client> http,
                                                       PromWriteOptions options) {
  if (!http) return Error(UV_EINVAL);
  if (options.url.empty()) return Error(UV_EINVAL);
  const bool basic = !options.username.empty();
  const bool bearer = !options.bearer_token.empty();
  if (basic && bearer) return Error(UV_EINVAL);

  auto parsed = Url::Parse(options.url);
  if (!parsed) return Error(parsed.error());
  Url url = std::move(*parsed);
  if (url.path.empty() || url.path == "/") return Error(UV_EINVAL);
#if !defined(UVPP_HAS_TLS)
  if (url.secure()) return Error(UV_ENOTSUP);
#endif
  url.fragment.clear();

  std::shared_ptr<PromWriter> writer(new PromWriter(std::move(http), std::move(options)));
  writer->url_ = std::move(url);
  return writer;
}

Task<Result<VoidReply>> PromWriter::Write(std::span<const Series> series, CancelToken token) {
  // Validation and size limits come first: a rejected batch must not cost a
  // round trip, and a bad label is a caller bug, not a server verdict.
  const int invalid = ValidatePromSeries(series);
  if (invalid != 0) co_return Error(invalid);

  const std::string wire = EncodeWriteRequest(series);
  if (wire.size() > options_.max_batch_bytes) co_return Error(UV_EMSGSIZE);
  const std::string compressed = snappy::Encode(wire);
  detail::ClientMetrics prom_metrics(options_.sink.get(), "prom");
  prom_metrics.Counter("integrations.pb.bytes", static_cast<double>(wire.size()));
  if (!wire.empty()) {
    prom_metrics.Histogram("integrations.snappy.ratio",
                           static_cast<double>(compressed.size()) /
                               static_cast<double>(wire.size()));
  }
  std::size_t series_count = series.size();
  std::size_t sample_count = 0;
  for (const Series& one : series) sample_count += one.samples.size();
  prom_metrics.Counter("integrations.prom.series_sent", static_cast<double>(series_count));
  prom_metrics.Counter("integrations.prom.samples_sent", static_cast<double>(sample_count));

  http::Headers headers;
  headers.Set("content-encoding", "snappy");
  headers.Set("content-type", "application/x-protobuf");
  headers.Set("x-prometheus-remote-write-version", "0.1.0");
  if (!options_.username.empty()) {
    std::string pair = options_.username + ':' + options_.password;
    std::string encoded;
    if (Base64Encode(&encoded,
                     std::span<const std::uint8_t>(
                         reinterpret_cast<const std::uint8_t*>(pair.data()), pair.size())) == 0) {
      headers.Set("authorization", "Basic " + encoded);
    }
  } else if (!options_.bearer_token.empty()) {
    headers.Set("authorization", "Bearer " + options_.bearer_token);
  }
  std::vector<std::pair<std::string, std::string>> request_headers = detail::ToHeaderList(headers);

  Url url = url_;
  const auto started_at = prom_metrics.Begin();
  auto response =
      co_await http_->Do(http::Method::kPost, url, request_headers, compressed, token);
  prom_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  VoidReply reply;
  const int status = response->head.status;
  if (status < 200 || status >= 300) {
    reply.error.status = status;
    // Prometheus answers 400/429 with a short plain-text reason and no
    // structured body, so the message is the body (clipped).
    reply.error.message = detail::Clip(response->body);
  }
  co_return reply;
}

#endif  // UVPP_HAS_DNS
}  // namespace integrations
}  // namespace uvpp