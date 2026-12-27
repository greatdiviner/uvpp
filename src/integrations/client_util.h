// uvpp integrations — helpers shared by the service clients (internal).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/result.h>
#include <uvpp/integrations/http_error.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/web/http.h>

#include <chrono>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uvpp {
namespace integrations {
namespace detail {

/// Header list in the shape `web::Client::Do` wants.
///
/// `host` and `content-length` are dropped: the client writes both itself from
/// the URL and the body, and a duplicate `Host` is a request the server is
/// entitled to reject.
inline std::vector<std::pair<std::string, std::string>> ToHeaderList(const http::Headers& headers) {
  std::vector<std::pair<std::string, std::string>> out;
  out.reserve(headers.size());
  for (const http::Header& header : headers.entries()) {
    if (http::IEquals(header.name, "host") || http::IEquals(header.name, "content-length")) continue;
    out.emplace_back(header.name, header.value);
  }
  return out;
}

/// First |limit| bytes of |body|, for error messages that must stay small.
inline std::string Clip(std::string_view body, std::size_t limit = 512) {
  if (body.size() <= limit) return std::string(body);
  return std::string(body.substr(0, limit));
}

/// Text between `<tag>` and `</tag>`, ignoring any attributes on the open tag.
///
/// Deliberately ~20 lines instead of an XML parser: S3 error bodies are one
/// flat `<Error><Code>..</Code><Message>..</Message></Error>` document, and
/// pulling in expat for that would be the wrong trade (the module has no third
/// party dependencies by rule). Returns empty when the tag is absent or empty.
inline std::string XmlTag(std::string_view body, std::string_view tag) {
  std::string open;
  open.reserve(tag.size() + 2);
  open += '<';
  open += tag;
  std::string close;
  close.reserve(tag.size() + 3);
  close += "</";
  close += tag;
  close += '>';

  std::size_t pos = body.find(open);
  if (pos == std::string_view::npos) return {};
  pos += open.size();
  // Skip attributes: `<Code xmlns="...">`.
  if (pos < body.size() && body[pos] != '>') {
    std::size_t end = body.find('>', pos);
    if (end == std::string_view::npos) return {};
    pos = end + 1;
  } else {
    ++pos;
  }
  std::size_t stop = body.find(close, pos);
  if (stop == std::string_view::npos) return {};
  return std::string(body.substr(pos, stop - pos));
}

/// Parses an unsigned decimal from |text|; `fallback` when it is not one.
inline std::uint64_t ParseU64(std::string_view text, std::uint64_t fallback = 0) {
  if (text.empty()) return fallback;
  std::uint64_t value = 0;
  for (char ch : text) {
    if (ch < '0' || ch > '9') return fallback;
    value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  }
  return value;
}

/// Per-client metrics emitter. Every method is a no-op when `sink_` is null:
/// in particular no label string is built and no clock is read on the
/// unconfigured path, which is what keeps the "zero extra allocation without
/// MetricSink" acceptance item true.
class ClientMetrics {
 public:
  ClientMetrics(metrics::MetricSink* sink, const char* service)
      : sink_(sink), service_(service) {}

  bool enabled() const noexcept { return sink_ != nullptr; }

  /// Starts timing one HTTP exchange and counts it against
  /// `integrations.http.requests`. The returned stamp is meaningless (and
  /// unused) when disabled.
  std::chrono::steady_clock::time_point Begin() const {
    if (sink_ == nullptr) return {};
    metrics::EmitCounter(sink_, "integrations.http.requests", 1, ServiceLabels(), "1");
    return std::chrono::steady_clock::now();
  }

  /// Records `integrations.http.latency_us` (end-to-end) and, when the server
  /// answered non-2xx, `integrations.http.errors{service,status}`.
  void End(std::chrono::steady_clock::time_point started, bool has_response, int status) const {
    if (sink_ == nullptr) return;
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started);
    metrics::EmitHistogram(sink_, "integrations.http.latency_us",
                           static_cast<double>(elapsed.count()), ServiceLabels(), "us");
    if (has_response && (status < 200 || status >= 300)) {
      std::string labels = ServiceLabels();
      labels += ",status=";
      labels += std::to_string(status);
      metrics::EmitCounter(sink_, "integrations.http.errors", 1, labels, "1");
    }
  }

  void Signed() const {
    if (sink_ == nullptr) return;
    metrics::EmitCounter(sink_, "integrations.sigv4.signed", 1, ServiceLabels(), "1");
  }

  void Counter(const char* name, double value) const {
    if (sink_ == nullptr) return;
    metrics::EmitCounter(sink_, name, value, ServiceLabels(), "1");
  }

  void Histogram(const char* name, double value) const {
    if (sink_ == nullptr) return;
    metrics::EmitHistogram(sink_, name, value, ServiceLabels(), "1");
  }

 private:
  std::string ServiceLabels() const {
    std::string labels = "service=";
    labels += service_;
    return labels;
  }

  metrics::MetricSink* sink_;
  const char* service_;
};

}  // namespace detail
}  // namespace integrations
}  // namespace uvpp
