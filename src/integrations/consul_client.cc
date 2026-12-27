// uvpp integrations — Consul client.
//
// SPDX-License-Identifier: MIT

#include <uvpp/integrations/consul_client.h>

#include <uvpp/core/util.h>
#include <uvpp/integrations/json_scan.h>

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

/// A KV key is a path of its own: keep the slashes, encode everything else.
std::string EncodeKey(std::string_view key) {
  std::string out;
  std::size_t begin = 0;
  while (begin <= key.size()) {
    std::size_t slash = key.find('/', begin);
    std::string_view segment =
        slash == std::string_view::npos ? key.substr(begin) : key.substr(begin, slash - begin);
    std::string encoded;
    if (PercentEncode(&encoded, segment) != 0) encoded = std::string(segment);
    out += encoded;
    if (slash == std::string_view::npos) break;
    out += '/';
    begin = slash + 1;
  }
  return out;
}

/// Consul answers a write with the bare text `true`/`false` and no content
/// type; it is not JSON, so it is compared as bytes.
bool ConsulBool(std::string_view body) {
  std::string_view trimmed = http::Trim(body);
  return !trimmed.empty() && trimmed.front() == 't';
}

}  // namespace

ConsulClient::ConsulClient(std::shared_ptr<http::Client> http, ConsulOptions options)
    : http_(std::move(http)), options_(std::move(options)) {}

Result<std::shared_ptr<ConsulClient>> ConsulClient::Create(std::shared_ptr<http::Client> http,
                                                           ConsulOptions options) {
  if (!http) return Error(UV_EINVAL);
  if (options.base_url.empty()) return Error(UV_EINVAL);

  auto parsed = Url::Parse(options.base_url);
  if (!parsed) return Error(parsed.error());
  Url base = std::move(*parsed);
  if (!base.query.empty()) return Error(UV_EINVAL);
  if (base.path.empty()) base.path = "/";
#if !defined(UVPP_HAS_TLS)
  if (base.secure()) return Error(UV_ENOTSUP);
#endif
  base.fragment.clear();

  std::shared_ptr<ConsulClient> client(new ConsulClient(std::move(http), std::move(options)));
  client->base_ = std::move(base);
  return client;
}

Result<Url> ConsulClient::BuildUrl(std::string_view path, std::string_view query) const {
  if (path.empty() || path.front() != '/') return Error(UV_EINVAL);
  Url url = base_;
  std::string base_path = base_.path;
  while (!base_path.empty() && base_path.back() == '/') base_path.pop_back();
  url.path = base_path + std::string(path);
  url.query = std::string(query);
  if (!options_.datacenter.empty()) {
    if (!url.query.empty()) url.query += '&';
    url.query += "dc=";
    std::string encoded;
    if (PercentEncode(&encoded, options_.datacenter) != 0) return Error(UV_EINVAL);
    url.query += encoded;
  }
  return url;
}

void ConsulClient::ApplyAuth(http::Headers* headers) const {
  if (!options_.token.empty()) headers->Set("x-consul-token", options_.token);
}

Task<Result<Reply<ConsulClient::KvValue>>> ConsulClient::KvGet(std::string_view key,
                                                              CancelToken token) {
  if (key.empty()) co_return Error(UV_EINVAL);
  std::string path = "/v1/kv/" + EncodeKey(key);

  auto built = BuildUrl(path, "raw");
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  ApplyAuth(&headers);
  std::vector<std::pair<std::string, std::string>> request_headers = detail::ToHeaderList(headers);

  detail::ClientMetrics http_metrics(options_.sink.get(), "consul");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kGet, url, request_headers, {}, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  Reply<KvValue> reply;
  const int status = response->head.status;
  if (status == 404) {
    reply.value.exists = false;
    co_return reply;
  }
  if (!IsOk(status)) {
    reply.error.status = status;
    reply.error.message = detail::Clip(response->body);
    co_return reply;
  }
  reply.value.exists = true;
  reply.value.value = std::move(response->body);
  co_return reply;
}

Task<Result<Reply<bool>>> ConsulClient::KvPut(std::string_view key, std::string_view value,
                                              CancelToken token) {
  if (key.empty()) co_return Error(UV_EINVAL);
  std::string path = "/v1/kv/" + EncodeKey(key);

  auto built = BuildUrl(path, {});
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  ApplyAuth(&headers);
  headers.Set("content-type", "application/octet-stream");
  std::vector<std::pair<std::string, std::string>> request_headers = detail::ToHeaderList(headers);

  detail::ClientMetrics http_metrics(options_.sink.get(), "consul");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kPut, url, request_headers, value, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  Reply<bool> reply;
  const int status = response->head.status;
  if (!IsOk(status)) {
    reply.error.status = status;
    reply.error.message = detail::Clip(response->body);
    co_return reply;
  }
  reply.value = ConsulBool(response->body);
  co_return reply;
}

Task<Result<Reply<bool>>> ConsulClient::KvDelete(std::string_view key, CancelToken token) {
  if (key.empty()) co_return Error(UV_EINVAL);
  std::string path = "/v1/kv/" + EncodeKey(key);

  auto built = BuildUrl(path, {});
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  ApplyAuth(&headers);
  std::vector<std::pair<std::string, std::string>> request_headers = detail::ToHeaderList(headers);

  detail::ClientMetrics http_metrics(options_.sink.get(), "consul");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kDelete, url, request_headers, {}, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  Reply<bool> reply;
  const int status = response->head.status;
  if (status == 404) {
    reply.value = true;  // gone either way
    co_return reply;
  }
  if (!IsOk(status)) {
    reply.error.status = status;
    reply.error.message = detail::Clip(response->body);
    co_return reply;
  }
  reply.value = ConsulBool(response->body);
  co_return reply;
}

Task<Result<Reply<ConsulClient::HealthResult>>> ConsulClient::HealthService(
    std::string_view name, bool passing_only, CancelToken token) {
  if (name.empty()) co_return Error(UV_EINVAL);
  std::string path = "/v1/health/service/" + EncodeKey(name);

  auto built = BuildUrl(path, passing_only ? "passing" : "");
  if (!built) co_return Error(built.error());
  Url url = std::move(*built);

  http::Headers headers;
  ApplyAuth(&headers);
  std::vector<std::pair<std::string, std::string>> request_headers = detail::ToHeaderList(headers);

  detail::ClientMetrics http_metrics(options_.sink.get(), "consul");
  const auto started_at = http_metrics.Begin();
  auto response = co_await http_->Do(http::Method::kGet, url, request_headers, {}, token);
  http_metrics.End(started_at, response.has_value(), response ? response->head.status : 0);
  if (!response) co_return Error(response.error());

  Reply<HealthResult> reply;
  const std::string_view payload = response->body;
  if (!IsOk(response->head.status)) {
    reply.error.status = response->head.status;
    reply.error.message = detail::Clip(payload);
    co_return reply;
  }

  // The top-level value is an array; index it until an entry stops looking like
  // one. 4096 is far past any realistic replica set and keeps a malformed body
  // from spinning.
  constexpr std::size_t kMaxEntries = 4096;
  for (std::size_t i = 0; i < kMaxEntries; ++i) {
    const std::string prefix = std::to_string(i) + '.';
    auto service_id = json_scan::Find(payload, prefix + "Service.ID");
    auto node_name = json_scan::Find(payload, prefix + "Node.Node");
    if (!service_id && !node_name) break;

    ServiceInstance instance;
    if (service_id) instance.id = std::string(*service_id);
    if (node_name) instance.node = std::string(*node_name);
    if (auto service = json_scan::Find(payload, prefix + "Service.Service")) {
      instance.service = std::string(*service);
    }
    if (auto port = json_scan::Find(payload, prefix + "Service.Port")) {
      instance.port = static_cast<std::uint16_t>(detail::ParseU64(*port));
    }

    auto service_address = json_scan::Find(payload, prefix + "Service.Address");
    if (service_address && !service_address->empty()) {
      instance.address = std::string(*service_address);
    } else if (auto node_address = json_scan::Find(payload, prefix + "Node.Address");
               node_address && !node_address->empty()) {
      instance.address = std::string(*node_address);
    }
    if (instance.address.empty()) {
      ++reply.value.skipped;
      continue;
    }
    reply.value.instances.push_back(std::move(instance));
  }
  co_return reply;
}

#endif  // UVPP_HAS_DNS
}  // namespace integrations
}  // namespace uvpp
