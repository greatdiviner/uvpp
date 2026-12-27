// uvpp integrations — Elasticsearch client (index / bulk / search).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/core/cancel.h>
#include <uvpp/integrations/http_error.h>
#include <uvpp/observability/metric_sink.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#if defined(UVPP_HAS_DNS)
#include <uvpp/web/http_client.h>
#endif

namespace uvpp {
namespace integrations {

/// `base_url` is the cluster root (`http://es:9200`); every call appends its
/// own path. Authentication is one of Basic (both fields set) or ApiKey.
///
/// No SigV4 variant: Amazon OpenSearch wants `service = "es"` signing, and
/// `sigv4::Sign` already does that - but it is a second code path per call and
/// nobody has asked for it yet, so v1 keeps the two cheap schemes and leaves
/// the hook documented rather than half-built.
struct EsOptions {
  std::string base_url;
  std::string default_index;
  std::string username;
  std::string password;
  std::string api_key;  ///< sends `Authorization: ApiKey <key>`

  /// Optional metrics sink: when null (the default) the hot path emits nothing
  /// and allocates nothing. When set, emits integrations.http.* plus the
  /// service-specific counters described in PLAN-INTEGRATIONS §7.
  std::shared_ptr<metrics::MetricSink> sink;
};

#if defined(UVPP_HAS_DNS)

/// Elasticsearch over `http::Client`, buffered bodies only.
///
/// The JSON never gets parsed into a document: `json_scan` pulls out the three
/// fields that matter (`_id`, `items`, `hits.total`) and the raw bytes are
/// handed back for the caller to keep.
class UVPP_API EsClient final {
 public:
  static Result<std::shared_ptr<EsClient>> Create(std::shared_ptr<http::Client> http,
                                                  EsOptions options);

  EsClient(const EsClient&) = delete;
  EsClient& operator=(const EsClient&) = delete;

  /// `PUT /{index}/_doc/{id}`, or `POST /{index}/_doc` when `id` is empty
  /// (ES generates one). Returns the document id the cluster reports.
  Task<Result<Reply<std::string>>> Index(std::string_view index, std::string_view id,
                                         std::string_view json_body, CancelToken token = {});

  struct BulkResult {
    std::uint32_t taken = 0;
    std::uint32_t failed = 0;
    /// `error.reason` of the first failed item, empty when all succeeded.
    std::string first_error;
  };
  /// `POST /_bulk`. `ndjson` must already carry its action lines
  /// (`{"index":{...}}`); the client only appends the trailing newline ES
  /// requires and sets `Content-Type: application/x-ndjson`.
  Task<Result<Reply<BulkResult>>> Bulk(std::string_view ndjson, CancelToken token = {});

  struct SearchResult {
    /// `hits.total` - an object with `value` on ES 7+, a bare number on ES 6.
    std::uint64_t total = 0;
    /// The response body, untouched.
    std::string raw;
  };
  /// `POST /{index}/_search` with the body passed through verbatim.
  Task<Result<Reply<SearchResult>>> Search(std::string_view index, std::string_view json_body,
                                           CancelToken token = {});

  const EsOptions& options() const noexcept { return options_; }

 private:
  EsClient(std::shared_ptr<http::Client> http, EsOptions options);

  /// `base_url` + `path` + `?`-free query, with auth headers appended.
  Result<Url> BuildUrl(std::string_view path) const;
  void ApplyAuth(http::Headers* headers) const;

  std::shared_ptr<http::Client> http_;
  EsOptions options_;
  Url base_;
};

#endif  // UVPP_HAS_DNS
}  // namespace integrations
}  // namespace uvpp
