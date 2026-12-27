// uvpp integrations — Elasticsearch client.
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/es_client.h>

#include <uvpp/core/util.h>
#include <uvpp/integrations/json_scan.h>

#include <uv.h>

#include "client_util.h"

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace integrations {

#if defined(UVPP_HAS_DNS)
namespace {

bool IsOk(int status) { return status >= 200 && status < 300; }

/// The bulk actions `_bulk` can carry. Item bodies are keyed by the action, so
/// `items[0].index.error.reason` for an index failure and
/// `items[0].delete.error.reason` for a delete failure.
constexpr const char* kActions[] = {"index", "create", "update", "delete"};

}  // namespace

EsClient::EsClient(std::shared_ptr<http::Client> http, EsOptions options)
    : http_(std::move(http)), options_(std::move(options)) {}

Result<std::shared_ptr<EsClient>> EsClient::Create(std::shared_ptr<http::Client> http,
                                                   EsOptions options) {
  if (!http) return Error(UV_EINVAL);
  if (options.base_url.empty()) return Error(UV_EINVAL);
  if (!options.username.empty() && !options.api_key.empty()) return Error(UV_EINVAL);

  auto parsed = Url::Parse(options.base_url);
  if (!parsed) return Error(parsed.error());
  Url base = std::move(*parsed);
  if (!base.query.empty()) return Error(UV_EINVAL);
  if (base.path.empty()) base.path = "/";
#if !defined(UVPP_HAS_TLS)
  if (base.secure()) return Error(UV_ENOTSUP);
#endif
  base.fragment.clear();

  std::shared_ptr<EsClient> client(new EsClient(std::move(http), std::move(options)));
  client->base_ = std::move(base);
  return client;
}

Result<Url> EsClient::BuildUrl(std::string_view path) const {
  if (path.empty() || path.front() != '/') return Error(UV_EINVAL);
  Url url = base_;
  // Keep any prefix the operator put in base_url (`http://host/es`), append.
  std::string base_path = base_.path;
  while (!base_path.empty() && base_path.back() == '/') base_path.pop_back();
  url.path = base_path + std::string(path);
  return url;
}

void EsClient::ApplyAuth(http::Headers* headers) const {
  if (!options_.api_key.empty()) {
    headers->Set("authorization", "ApiKey " + options_.api_key);
    return;
  }
  if (options_.username.empty()) return;
  std::string pair = options_.username + ':' + options_.password;
  std::string encoded;
  if (Base64Encode(&encoded,
                   std::span<const std::uint8_t>(
                       reinterpret_cast<const std::uint8_t*>(pair.data()), pair.size())) != 0) {
    return;
  }
  headers->Set("authorization", "Basic " + encoded);
}

Task<Result<Reply<std::string>>> EsClient::Index(std::string_view index, std::string_view id,
                                                 std::string_view json_body, CancelToken token) {
  if (index.empty()) co_return Error(UV_EINVAL);
  const bool generated = id.empty();
  std::string path = "/" + std::string(index) + "/_doc";
  if (!generated) {
    path += '/';
    std::string encoded;
    if (PercentEncode(&encoded, id) != 0) co_return Error(UV_EINVAL);
    path += encoded;
  }

  auto built = BuildUrl(path);
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  headers.Set("content-type", "application/json");
  ApplyAuth(&headers);
  std::vector<std::pair<std::string, std::string>> request_headers = detail::ToHeaderList(headers);

  const http::Method method = generated ? http::Method::kPost : http::Method::kPut;
  detail::ClientMetrics http_metrics(options_.sink.get(), "es");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(method, url, request_headers, json_body, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  Reply<std::string> reply;
  if (!IsOk(response->head.status)) {
    reply.error.status = response->head.status;
    reply.error.code = std::string(json_scan::Find(response->body, "error.type").value_or(""));
    reply.error.message =
        std::string(json_scan::Find(response->body, "error.reason").value_or(""));
    if (reply.error.message.empty()) reply.error.message = detail::Clip(response->body);
    co_return reply;
  }
  std::string_view reported = json_scan::Find(response->body, "_id").value_or(id);
  reply.value = std::string(reported);
  co_return reply;
}

Task<Result<Reply<EsClient::BulkResult>>> EsClient::Bulk(std::string_view ndjson,
                                                         CancelToken token) {
  if (ndjson.empty()) co_return Error(UV_EINVAL);
  // ES requires every line, including the last, to end with '\n'.
  std::string body(ndjson);
  if (body.back() != '\n') body.push_back('\n');

  auto built = BuildUrl("/_bulk");
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  headers.Set("content-type", "application/x-ndjson");
  ApplyAuth(&headers);
  std::vector<std::pair<std::string, std::string>> request_headers = detail::ToHeaderList(headers);

  detail::ClientMetrics http_metrics(options_.sink.get(), "es");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kPost, url, request_headers, body, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  Reply<BulkResult> reply;
  const std::string_view payload = response->body;
  if (!IsOk(response->head.status)) {
    reply.error.status = response->head.status;
    reply.error.code = std::string(json_scan::Find(payload, "error.type").value_or(""));
    reply.error.message = std::string(json_scan::Find(payload, "error.reason").value_or(""));
    if (reply.error.message.empty()) reply.error.message = detail::Clip(payload);
    co_return reply;
  }

  const std::size_t items = json_scan::CountArray(payload, "items").value_or(0);
  std::uint32_t failed = 0;
  std::string first_error;
  for (std::size_t i = 0; i < items; ++i) {
    bool item_failed = false;
    for (const char* action : kActions) {
      std::string error_path = "items.";
      error_path += std::to_string(i);
      error_path += '.';
      error_path += action;
      error_path += ".error.reason";
      auto reason = json_scan::Find(payload, error_path);
      if (!reason) continue;
      item_failed = true;
      if (first_error.empty()) first_error = std::string(*reason);
      break;
    }
    if (item_failed) ++failed;
  }

  reply.value.failed = failed;
  reply.value.taken = static_cast<std::uint32_t>(items - failed);
  reply.value.first_error = std::move(first_error);
  co_return reply;
}

Task<Result<Reply<EsClient::SearchResult>>> EsClient::Search(std::string_view index,
                                                            std::string_view json_body,
                                                            CancelToken token) {
  if (index.empty()) co_return Error(UV_EINVAL);
  std::string path = "/" + std::string(index) + "/_search";

  auto built = BuildUrl(path);
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  headers.Set("content-type", "application/json");
  ApplyAuth(&headers);
  std::vector<std::pair<std::string, std::string>> request_headers = detail::ToHeaderList(headers);

  detail::ClientMetrics http_metrics(options_.sink.get(), "es");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kPost, url, request_headers, json_body, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  Reply<SearchResult> reply;
  const std::string_view payload = response->body;
  if (!IsOk(response->head.status)) {
    reply.error.status = response->head.status;
    reply.error.code = std::string(json_scan::Find(payload, "error.type").value_or(""));
    reply.error.message = std::string(json_scan::Find(payload, "error.reason").value_or(""));
    if (reply.error.message.empty()) reply.error.message = detail::Clip(payload);
    co_return reply;
  }

  // ES 7+ answers `"total": {"value": N, "relation": "eq"}`; ES 6 answers
  // `"total": N`. Try the object first, fall back to the bare number.
  std::uint64_t total = 0;
  auto nested = json_scan::Find(payload, "hits.total.value");
  if (nested) {
    total = detail::ParseU64(*nested);
  } else if (auto bare = json_scan::Find(payload, "hits.total")) {
    total = detail::ParseU64(*bare);
  }
  reply.value.total = total;
  reply.value.raw = std::string(payload);
  co_return reply;
}

#endif  // UVPP_HAS_DNS
}  // namespace integrations
}  // namespace uvpp
