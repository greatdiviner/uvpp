// uvpp integrations — Prometheus remote-write (v0.1.0, protobuf + snappy).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/core/cancel.h>
#include <uvpp/integrations/http_error.h>
#include <uvpp/observability/metric_sink.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(UVPP_HAS_DNS)
#include <uvpp/web/http_client.h>
#endif

namespace uvpp {
namespace integrations {

struct PromWriteOptions {
  /// Full write endpoint, e.g. `http://prom:9090/api/v1/write`.
  std::string url;
  std::string username;
  std::string password;
  /// Alternative to Basic: `Authorization: Bearer <token>`. Setting both Basic
  /// and Bearer is rejected (UV_EINVAL) rather than silently preferring one.
  std::string bearer_token;
  /// Upper bound on the **uncompressed** WriteRequest size. A larger batch is
  /// the caller's signal to split: `Write` returns UV_EMSGSIZE and sends
  /// nothing.
  std::size_t max_batch_bytes = 32u * 1024 * 1024;

  /// Optional metrics sink: when null (the default) the hot path emits nothing
  /// and allocates nothing. When set, emits integrations.http.* plus the
  /// service-specific counters described in PLAN-INTEGRATIONS §7.
  std::shared_ptr<metrics::MetricSink> sink;
};

#if defined(UVPP_HAS_DNS)

/// One sample: `Prometheus` timestamps are milliseconds since the Unix epoch.
struct PromSample {
  double value = 0;
  std::int64_t timestamp_ms = 0;
};

/// One time series. On the wire labels become repeated `Label` messages and
/// samples repeated `Sample` messages inside one `TimeSeries`.
struct PromSeries {
  std::vector<std::pair<std::string, std::string>> labels;
  std::vector<PromSample> samples;
};

/// Validates every series the server would reject anyway:
///   * a `__name__` label must be present;
///   * label names must be non-empty and unique within the series;
///   * label values must be non-empty;
///   * every sample's `timestamp_ms` must be non-zero.
/// Returns UV_EINVAL on the first violation. Pure function, no I/O.
UVPP_API int ValidatePromSeries(std::span<const PromSeries> series);

/// Encodes `WriteRequest { repeated TimeSeries timeseries = 1; }` (plain
/// protobuf, no compression). Exposed so tests (and callers that want to
/// inspect the payload) do not need a second encoder.
UVPP_API std::string EncodeWriteRequest(std::span<const PromSeries> series);

/// Prometheus remote-write v0.1.0 sender over `http::Client`.
///
/// One POST per `Write`, no retry, no batching across calls: a 429 means "back
/// off" and the caller owns that policy (the reply carries the status). The
/// payload is `snappy(protobuf(WriteRequest))` with the three remote-write
/// headers the receiver requires.
class UVPP_API PromWriter final {
 public:
  static Result<std::shared_ptr<PromWriter>> Create(std::shared_ptr<http::Client> http,
                                                    PromWriteOptions options);

  PromWriter(const PromWriter&) = delete;
  PromWriter& operator=(const PromWriter&) = delete;

  using Sample = PromSample;
  using Series = PromSeries;

  /// Validates + encodes + compresses + POSTs. Validation/locality errors come
  /// back as `Result` errors (UV_EINVAL / UV_EMSGSIZE) with no request sent;
  /// a non-2xx answer (including 429 and 400) is `Reply::error`.
  Task<Result<VoidReply>> Write(std::span<const Series> series, CancelToken token = {});

  const PromWriteOptions& options() const noexcept { return options_; }

 private:
  PromWriter(std::shared_ptr<http::Client> http, PromWriteOptions options);

  std::shared_ptr<http::Client> http_;
  PromWriteOptions options_;
  Url url_;
};

#endif  // UVPP_HAS_DNS
}  // namespace integrations
}  // namespace uvpp