// uvpp integrations — S3 object client (path-style and virtual-host, SigV4).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/core/cancel.h>
#include <uvpp/integrations/http_error.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/integrations/sigv4.h>
#include <uvpp/platform/url.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#if defined(UVPP_HAS_DNS)
#include <uvpp/web/http_client.h>
#endif

namespace uvpp {
namespace integrations {

/// Where the bucket lives and who we are.
///
/// `endpoint` is the *service* endpoint (`https://s3.us-east-1.amazonaws.com`,
/// MinIO `http://127.0.0.1:9000`), never the bucket-qualified host: the client
/// derives the final host from `path_style`.
struct S3Options {
  std::string endpoint;
  std::string region = "us-east-1";
  std::string bucket;
  /// Prepended to every key (`prefix + "/" + key`). No leading slash.
  std::string prefix;
  sigv4::Credentials cred;
  /// true: `endpoint/bucket/key` (MinIO, most self-hosted gateways). false:
  /// `bucket.endpoint/key` (AWS).
  bool path_style = false;
  /// Bodies above this fail `PutObject` with UV_EMSGSIZE. S3's own single-PUT
  /// ceiling is 5 GiB; this is a memory bound, not a protocol one.
  std::size_t max_body_bytes = 32u * 1024 * 1024;

  /// Optional metrics sink: when null (the default) the hot path emits nothing
  /// and allocates nothing. When set, emits integrations.http.* plus the
  /// service-specific counters described in PLAN-INTEGRATIONS §7.
  std::shared_ptr<metrics::MetricSink> sink;
};

#if defined(UVPP_HAS_DNS)

/// S3 over `http::Client`: no socket of its own, no XML dependency, no retries.
///
/// Every request is signed with SigV4 (`service = "s3"`, path *not* normalized)
/// and `x-amz-content-sha256` is added by the signer. The rule that matters for
/// interoperability: the key is percent-encoded **per segment**, so a key with
/// `/` in it stays a path and does not become one long object name.
class UVPP_API S3Client final {
 public:
  static Result<std::shared_ptr<S3Client>> Create(std::shared_ptr<http::Client> http,
                                                  S3Options options);

  S3Client(const S3Client&) = delete;
  S3Client& operator=(const S3Client&) = delete;

  /// `PUT /key`. Bodies above `S3Options::max_body_bytes` fail with
  /// UV_EMSGSIZE - a 5 GiB single PUT is not silently turned into a multipart
  /// upload, because that would change the object's ETag shape behind the
  /// caller's back.
  Task<Result<VoidReply>> PutObject(std::string_view key, std::string_view body,
                                    std::string_view content_type = "application/octet-stream",
                                    CancelToken token = {});

  /// `GET /key`. `range` is `[offset, length)` and becomes a single
  /// `Range: bytes=<offset>-<offset+length-1>` (both ends inclusive on the
  /// wire). A `Content-Length` that disagrees with the received body fails with
  /// UV_EPROTO (a truncated transfer, not an HTTP answer) - but only when the
  /// body was *not* decoded by the client, since decoding legitimately changes
  /// the length.
  struct GetResult {
    std::string body;
    /// True when the server answered `206` (a `Range` request).
    bool partial = false;
  };
  Task<Result<Reply<GetResult>>> GetObject(
      std::string_view key,
      std::optional<std::pair<std::uint64_t, std::uint64_t>> range = {},
      CancelToken token = {});

  struct ObjectInfo {
    std::uint64_t size = 0;
    /// Without the surrounding quotes. A multipart ETag keeps its `-N` suffix:
    /// the caller decides whether that matters.
    std::string etag;
    std::string last_modified;
    std::string content_type;
    /// false on 404. `HEAD` is the one call where "missing" is a normal answer.
    bool exists = false;
  };
  Task<Result<ObjectInfo>> HeadObject(std::string_view key, CancelToken token = {});

  /// `DELETE /key`. A 404 is a success: the postcondition (no such object) holds.
  Task<Result<VoidReply>> DeleteObject(std::string_view key, CancelToken token = {});

  const S3Options& options() const noexcept { return options_; }

  /// The URL `key` would be requested at: bucket in the path (`path_style`) or
  /// in the host, key percent-encoded **per segment**. Public because it is the
  /// one piece of S3 URL layout a caller may need to reason about (presigned
  /// links, CDN rules, logging) and the one piece a test can check without DNS.
  Result<Url> ObjectUrl(std::string_view key) const;

 private:
  S3Client(std::shared_ptr<http::Client> http, S3Options options);

  /// Signed header list ready for `http::Client::Do` (`host` and
  /// `content-length` dropped - the client writes those itself).
  Result<std::vector<std::pair<std::string, std::string>>> SignRequest(
      http::Method method, const Url& url, const http::Headers& headers,
      std::string_view body) const;
  std::string FullKey(std::string_view key) const;

  std::shared_ptr<http::Client> http_;
  S3Options options_;
  Url endpoint_;  ///< parsed `options.endpoint`, path always "/"
};

#endif  // UVPP_HAS_DNS
}  // namespace integrations
}  // namespace uvpp
