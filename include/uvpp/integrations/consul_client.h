// uvpp integrations — Consul client (KV + health).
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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(UVPP_HAS_DNS)
#include <uvpp/web/http_client.h>
#endif

namespace uvpp {
namespace integrations {

struct ConsulOptions {
  std::string base_url;  ///< `http://127.0.0.1:8500`
  std::string token;     ///< ACL token; sent as `X-Consul-Token` when non-empty
  std::string datacenter;

  /// Optional metrics sink: when null (the default) the hot path emits nothing
  /// and allocates nothing. When set, emits integrations.http.* plus the
  /// service-specific counters described in PLAN-INTEGRATIONS §7.
  std::shared_ptr<metrics::MetricSink> sink;
};

#if defined(UVPP_HAS_DNS)

/// Consul's HTTP API, the two parts a service actually needs: KV and health.
///
/// KV reads use `?raw`, which returns the *value's* bytes - not the usual JSON
/// array of `{Key, Value(base64), Flags}`. That single choice removes base64
/// decoding and a JSON walk from every read, and it is why `KvGet` hands back a
/// plain string.
class UVPP_API ConsulClient final {
 public:
  static Result<std::shared_ptr<ConsulClient>> Create(std::shared_ptr<http::Client> http,
                                                      ConsulOptions options);

  ConsulClient(const ConsulClient&) = delete;
  ConsulClient& operator=(const ConsulClient&) = delete;

  struct KvValue {
    std::string value;      ///< the raw bytes Consul stored
    bool exists = false;    ///< false on 404: a missing key is an answer
  };
  /// `GET /v1/kv/{key}?raw`. The raw bytes, never the JSON envelope and never
  /// base64-decoded. A missing key is `exists == false` with `ok() == true`.
  Task<Result<Reply<KvValue>>> KvGet(std::string_view key, CancelToken token = {});

  /// `PUT /v1/kv/{key}`. Consul answers with the literal string `true` or
  /// `false` and *no* content type - compared byte-wise, not parsed as JSON.
  Task<Result<Reply<bool>>> KvPut(std::string_view key, std::string_view value,
                                  CancelToken token = {});

  /// `DELETE /v1/kv/{key}`. 404 counts as success (the key is gone either way).
  Task<Result<Reply<bool>>> KvDelete(std::string_view key, CancelToken token = {});

  struct ServiceInstance {
    std::string id;
    std::string node;
    std::string address;  ///< `Service.Address`, or `Node.Address` when empty
    std::string service;
    std::uint16_t port = 0;
  };
  struct HealthResult {
    std::vector<ServiceInstance> instances;
    /// Instances dropped because neither `Service.Address` nor `Node.Address`
    /// was set (Consul allows it; a connection to "" is never useful).
    std::size_t skipped = 0;
  };
  /// `GET /v1/health/service/{name}[?passing]`.
  Task<Result<Reply<HealthResult>>> HealthService(std::string_view name,
                                                  bool passing_only = true,
                                                  CancelToken token = {});

  const ConsulOptions& options() const noexcept { return options_; }

 private:
  ConsulClient(std::shared_ptr<http::Client> http, ConsulOptions options);

  Result<Url> BuildUrl(std::string_view path, std::string_view query) const;
  void ApplyAuth(http::Headers* headers) const;

  std::shared_ptr<http::Client> http_;
  ConsulOptions options_;
  Url base_;
};

#endif  // UVPP_HAS_DNS
}  // namespace integrations
}  // namespace uvpp
