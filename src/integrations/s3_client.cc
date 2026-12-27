// uvpp integrations — S3 object client.
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/s3_client.h>

#include <uvpp/core/hash.h>
#include <uvpp/core/util.h>

#include <uv.h>

#include "client_util.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace integrations {

#if defined(UVPP_HAS_DNS)

namespace {

bool IsOk(int status) { return status >= 200 && status < 300; }

std::string EncodeSegment(std::string_view text) {
  std::string out;
  if (PercentEncode(&out, text) != 0) return std::string(text);
  return out;
}

/// `a/b c` -> `a/b%20c`: slashes survive because they are path structure, and
/// that is the whole point of encoding per segment.
std::string EncodeKeyPath(std::string_view key) {
  std::string out;
  out.reserve(key.size() + 16);
  std::size_t begin = 0;
  while (begin <= key.size()) {
    std::size_t slash = key.find('/', begin);
    std::string_view segment =
        slash == std::string_view::npos ? key.substr(begin) : key.substr(begin, slash - begin);
    out += EncodeSegment(segment);
    if (slash == std::string_view::npos) break;
    out += '/';
    begin = slash + 1;
  }
  return out;
}

}  // namespace

S3Client::S3Client(std::shared_ptr<http::Client> http, S3Options options)
    : http_(std::move(http)), options_(std::move(options)) {}

Result<std::shared_ptr<S3Client>> S3Client::Create(std::shared_ptr<http::Client> http,
                                                   S3Options options) {
  if (!http) return Error(UV_EINVAL);
  if (options.bucket.empty()) return Error(UV_EINVAL);
  if (options.endpoint.empty()) return Error(UV_EINVAL);
  if (options.cred.access_key.empty() || options.cred.secret_key.empty()) return Error(UV_EINVAL);
  // SigV4 without a SHA-256 means no signature at all; refuse at Create rather
  // than at the first request.
  if (!hash::Available(hash::Algorithm::kSha256)) return Error(UV_ENOTSUP);

  auto parsed = Url::Parse(options.endpoint);
  if (!parsed) return Error(parsed.error());
  Url endpoint = std::move(*parsed);
  if (endpoint.path.size() > 1) return Error(UV_EINVAL);  // v1: no endpoint path prefix
#if !defined(UVPP_HAS_TLS)
  if (endpoint.secure()) return Error(UV_ENOTSUP);
#endif
  endpoint.path = "/";
  endpoint.query.clear();

  std::shared_ptr<S3Client> client(new S3Client(std::move(http), std::move(options)));
  client->endpoint_ = std::move(endpoint);
  return client;
}

std::string S3Client::FullKey(std::string_view key) const {
  if (options_.prefix.empty()) return std::string(key);
  std::string out = options_.prefix;
  while (!out.empty() && out.back() == '/') out.pop_back();
  std::string_view rest = key;
  while (!rest.empty() && rest.front() == '/') rest.remove_prefix(1);
  out += '/';
  out += rest;
  return out;
}

Result<Url> S3Client::ObjectUrl(std::string_view key) const {
  std::string encoded = EncodeKeyPath(FullKey(key));
  Url url = endpoint_;
  if (options_.path_style) {
    url.path = "/" + EncodeSegment(options_.bucket) + "/" + encoded;
  } else {
    url.host = options_.bucket + "." + endpoint_.host;
    url.path = "/" + encoded;
  }
  url.query.clear();
  url.fragment.clear();
  return url;
}

Result<std::vector<std::pair<std::string, std::string>>> S3Client::SignRequest(
    http::Method method, const Url& url, const http::Headers& headers,
    std::string_view body) const {
  sigv4::SignOptions sign;
  sign.region = options_.region;
  sign.service = "s3";
  sign.normalize_path = false;  // S3 signs the path as sent, dots and all

  auto signed_headers = sigv4::Sign(method, url, headers, body, options_.cred, sign);
  if (!signed_headers) return Error(signed_headers.error());
  detail::ClientMetrics(options_.sink.get(), "s3").Signed();
  return detail::ToHeaderList(signed_headers->headers);
}

Task<Result<VoidReply>> S3Client::PutObject(std::string_view key, std::string_view body,
                                            std::string_view content_type, CancelToken token) {
  if (body.size() > options_.max_body_bytes) co_return Error(UV_EMSGSIZE);

  auto built = ObjectUrl(key);
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  headers.Set("content-type", std::string(content_type));
  auto signed_list = SignRequest(http::Method::kPut, url, headers, body);
  if (!signed_list) co_return Error(signed_list.error());
  std::vector<std::pair<std::string, std::string>> request_headers = std::move(*signed_list);

  detail::ClientMetrics http_metrics(options_.sink.get(), "s3");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kPut, url, request_headers, body, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());
  http_metrics.Counter("integrations.s3.bytes_out", static_cast<double>(body.size()));

  VoidReply reply;
  if (!IsOk(response->head.status)) {
    reply.error.status = response->head.status;
    reply.error.code = detail::XmlTag(response->body, "Code");
    reply.error.message = detail::XmlTag(response->body, "Message");
    if (reply.error.message.empty()) reply.error.message = detail::Clip(response->body);
  }
  co_return reply;
}

Task<Result<Reply<S3Client::GetResult>>> S3Client::GetObject(
    std::string_view key, std::optional<std::pair<std::uint64_t, std::uint64_t>> range,
    CancelToken token) {
  if (range && range->second == 0) co_return Error(UV_EINVAL);

  auto built = ObjectUrl(key);
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  if (range) {
    std::uint64_t first = range->first;
    std::uint64_t last = range->first + range->second - 1;
    headers.Set("range", "bytes=" + std::to_string(first) + "-" + std::to_string(last));
  }
  auto signed_list = SignRequest(http::Method::kGet, url, headers, std::string_view{});
  if (!signed_list) co_return Error(signed_list.error());
  std::vector<std::pair<std::string, std::string>> request_headers = std::move(*signed_list);

  detail::ClientMetrics http_metrics(options_.sink.get(), "s3");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kGet, url, request_headers, {}, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  const int status = response->head.status;
  if (status == 404) {
    Reply<GetResult> missing;
    missing.error.status = 404;
    missing.error.code = detail::XmlTag(response->body, "Code");
    missing.error.message = detail::XmlTag(response->body, "Message");
    if (missing.error.message.empty()) missing.error.message = detail::Clip(response->body);
    co_return missing;
  }
  if (!IsOk(status)) {
    Reply<GetResult> failed;
    failed.error.status = status;
    failed.error.code = detail::XmlTag(response->body, "Code");
    failed.error.message = detail::XmlTag(response->body, "Message");
    if (failed.error.message.empty()) failed.error.message = detail::Clip(response->body);
    co_return failed;
  }
  if (response->body.size() > options_.max_body_bytes) co_return Error(UV_EMSGSIZE);

  // A `Content-Length` that disagrees with what arrived means a middlebox cut
  // the transfer - a transport failure, not an HTTP answer. Skipped when the
  // client decoded the body, because decoding legitimately changes the length.
  if (!response->decoded) {
    const std::string* declared = response->head.headers.Get("content-length");
    if (declared != nullptr) {
      const std::uint64_t parsed = detail::ParseU64(*declared, ~static_cast<std::uint64_t>(0));
      if (parsed != static_cast<std::uint64_t>(response->body.size())) co_return Error(UV_EPROTO);
    }
  }

  http_metrics.Counter("integrations.s3.bytes_in",
                       static_cast<double>(response->body.size()));
  Reply<GetResult> reply;
  reply.value.partial = status == 206;
  reply.value.body = std::move(response->body);
  co_return reply;
}

Task<Result<S3Client::ObjectInfo>> S3Client::HeadObject(std::string_view key, CancelToken token) {
  auto built = ObjectUrl(key);
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  auto signed_list = SignRequest(http::Method::kHead, url, headers, std::string_view{});
  if (!signed_list) co_return Error(signed_list.error());
  std::vector<std::pair<std::string, std::string>> request_headers = std::move(*signed_list);

  detail::ClientMetrics http_metrics(options_.sink.get(), "s3");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kHead, url, request_headers, {}, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  const int status = response->head.status;
  if (status == 404) co_return ObjectInfo{};  // missing is an answer, not an error
  if (!IsOk(status)) co_return Error(UV_EIO);

  ObjectInfo info;
  info.exists = true;
  const auto& head = response->head.headers;
  if (const std::string* value = head.Get("content-length")) {
    info.size = detail::ParseU64(*value);
  }
  if (const std::string* value = head.Get("etag")) {
    std::string_view etag = *value;
    if (etag.size() >= 2 && etag.front() == '"' && etag.back() == '"') {
      etag.remove_prefix(1);
      etag.remove_suffix(1);
    }
    info.etag = std::string(etag);
  }
  if (const std::string* value = head.Get("last-modified")) info.last_modified = *value;
  if (const std::string* value = head.Get("content-type")) info.content_type = *value;
  co_return info;
}

Task<Result<VoidReply>> S3Client::DeleteObject(std::string_view key, CancelToken token) {
  auto built = ObjectUrl(key);
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  auto signed_list = SignRequest(http::Method::kDelete, url, headers, std::string_view{});
  if (!signed_list) co_return Error(signed_list.error());
  std::vector<std::pair<std::string, std::string>> request_headers = std::move(*signed_list);

  detail::ClientMetrics http_metrics(options_.sink.get(), "s3");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kDelete, url, request_headers, {}, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  VoidReply reply;
  const int status = response->head.status;
  if (!IsOk(status) && status != 404) {
    reply.error.status = status;
    reply.error.code = detail::XmlTag(response->body, "Code");
    reply.error.message = detail::XmlTag(response->body, "Message");
    if (reply.error.message.empty()) reply.error.message = detail::Clip(response->body);
  }
  co_return reply;
}

#endif  // UVPP_HAS_DNS
}  // namespace integrations
}  // namespace uvpp
