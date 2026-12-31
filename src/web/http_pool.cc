// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/http_pool.h>
#include <uvpp/features.h>

#include <algorithm>
#include <utility>
#if UVPP_HAS_DNS

namespace uvpp {
namespace http {

Result<std::shared_ptr<Pool>> Pool::Create(Loop* loop, PoolOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.max_per_origin == 0) options.max_per_origin = 1;
  if (options.max_total == 0) options.max_total = 1;
  return std::shared_ptr<Pool>(new Pool(loop, std::move(options)));
}

Pool::Pool(Loop* loop, PoolOptions options)
    : loop_(loop),
      options_(std::move(options)),
      global_(static_cast<std::ptrdiff_t>(options_.max_total)) {
  auto created = Client::Create(loop_, options_.client);
  // Create validates loop only; options are already sane by construction.
  client_ = std::move(*created);
}

Pool::~Pool() = default;

Pool::Bucket& Pool::BucketFor(const std::string& origin) {
  auto it = buckets_.find(origin);
  if (it != buckets_.end()) return *it->second;
  auto bucket = std::make_unique<Bucket>(origin, options_.max_per_origin);
  Bucket& ref = *bucket;
  buckets_.emplace(origin, std::move(bucket));
  return ref;
}

template <typename Fn>
Task<Result<ClientResponse>> Pool::Run(const Url& url, Fn fn, CancelToken token) {
  if (url.host.empty() || url.scheme.empty()) co_return Error(UV_EINVAL);
  Bucket& bucket = BucketFor(url.Origin());
  ++stats_.requests;
  ++bucket.requests;
  if (bucket.permits.count() == 0 || global_.count() == 0) {
    ++stats_.queued_waits;
  }
  Result<void> acquired = co_await bucket.permits.Acquire(token);
  if (!acquired) {
    ++stats_.failed;
    ++bucket.completed;
    co_return Error(acquired.error());
  }
  Result<void> global_acquired = co_await global_.Acquire(token);
  if (!global_acquired) {
    bucket.permits.Release();
    ++stats_.failed;
    ++bucket.completed;
    co_return Error(global_acquired.error());
  }
  ++stats_.in_flight;
  ++bucket.in_flight;
  Result<ClientResponse> response = co_await fn();
  --stats_.in_flight;
  --bucket.in_flight;
  global_.Release();
  bucket.permits.Release();
  ++bucket.completed;
  if (response) {
    ++stats_.completed;
    if ((*response).reused) {
      ++stats_.reused;
      ++bucket.reused;
    }
  } else {
    ++stats_.failed;
  }
  co_return response;
}

Task<Result<ClientResponse>> Pool::Do(
    Method method, const Url& url, std::vector<std::pair<std::string, std::string>> headers,
    std::string_view body, CancelToken token) {
  Url copy = url;
  Client* client = client_.get();
  auto result = co_await Run(url, [&]() {
    return client->Do(method, copy, std::move(headers), body, token);
  }, token);
  co_return result;
}

Task<Result<ClientResponse>> Pool::Get(std::string_view url, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  Client* client = client_.get();
  const std::string raw(url);
  auto result = co_await Run(*parsed, [&]() { return client->Get(raw, token); }, token);
  co_return result;
}

Task<Result<ClientResponse>> Pool::Head(std::string_view url, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  Client* client = client_.get();
  const std::string raw(url);
  auto result = co_await Run(*parsed, [&]() { return client->Head(raw, token); }, token);
  co_return result;
}

Task<Result<ClientResponse>> Pool::Post(std::string_view url, std::string_view body,
                                        std::string_view content_type, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  Client* client = client_.get();
  const std::string raw(url);
  const std::string payload(body);
  const std::string type(content_type);
  auto result = co_await Run(*parsed, [&]() { return client->Post(raw, payload, type, token); },
                             token);
  co_return result;
}

Task<Result<ClientResponse>> Pool::Put(std::string_view url, std::string_view body,
                                       std::string_view content_type, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  Client* client = client_.get();
  const std::string raw(url);
  const std::string payload(body);
  const std::string type(content_type);
  auto result = co_await Run(*parsed, [&]() { return client->Put(raw, payload, type, token); },
                             token);
  co_return result;
}

Task<Result<ClientResponse>> Pool::Del(std::string_view url, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  Client* client = client_.get();
  const std::string raw(url);
  auto result = co_await Run(*parsed, [&]() { return client->Del(raw, token); }, token);
  co_return result;
}

Task<Result<std::size_t>> Pool::Prewarm(std::string_view url, std::size_t count,
                                       CancelToken token) {
  if (count == 0) co_return std::size_t{0};
  std::size_t dialed = 0;
  for (std::size_t i = 0; i < count; ++i) {
    Result<void> permit = co_await global_.Acquire(token);
    if (!permit) {
      ++stats_.prewarm_failed;
      co_return Error(permit.error());
    }
    Result<std::size_t> warmed = co_await client_->Prewarm(url, 1, token);
    global_.Release();
    if (!warmed) {
      ++stats_.prewarm_failed;
      co_return Error(warmed.error());
    }
    ++stats_.prewarm_dials;
    ++dialed;
  }
  co_return dialed;
}

void Pool::CloseIdle() { client_->CloseIdle(); }

std::size_t Pool::IdleConnections() const noexcept { return client_->IdleConnections(); }

PoolStats Pool::stats() const {
  PoolStats snapshot = stats_;
  snapshot.idle_connections = client_->IdleConnections();
  snapshot.new_connections = client_->ConnectionsCreated();
  snapshot.active_origins = buckets_.size();
  return snapshot;
}

std::vector<OriginPoolStats> Pool::Origins() const {
  std::vector<OriginPoolStats> out;
  out.reserve(buckets_.size());
  for (const auto& [name, bucket] : buckets_) {
    OriginPoolStats entry;
    entry.origin = name;
    entry.in_flight = bucket->in_flight;
    entry.limit = bucket->limit;
    entry.idle_connections = client_->IdleConnections(name);
    entry.requests = bucket->requests;
    entry.completed = bucket->completed;
    entry.reused = bucket->reused;
    out.push_back(std::move(entry));
  }
  return out;
}

}  // namespace http
}  // namespace uvpp

#endif  // UVPP_HAS_DNS
