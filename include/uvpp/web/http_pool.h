// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/features.h>
#include <uvpp/core/go.h>
#include <uvpp/web/http_client.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#if UVPP_HAS_DNS

namespace uvpp {
namespace http {

/// 连接池并发与预热选项。底层复用 `http::Client` 的 per-origin 空闲连接表与
/// keep-alive/空闲超时回收，这里补充的是**有界并发 + 排队**：单 origin 与全局
/// 同时在途请求超过上限时等待空位，而不是无限新建连接。
struct UVPP_API PoolOptions {
  /// 透传给底层 Client（限速/重定向/TLS/压缩/空闲超时等）。
  ClientOptions client{};
  /// 单个 origin 同时在途请求上限（<=0 解析为 1）。
  std::size_t max_per_origin = 8;
  /// 全池同时在途请求上限（<=0 解析为 1）。
  std::size_t max_total = 64;
};

struct UVPP_API OriginPoolStats {
  std::string origin;
  std::size_t in_flight = 0;
  std::size_t limit = 0;
  std::size_t idle_connections = 0;
  std::uint64_t requests = 0;
  std::uint64_t completed = 0;
  std::uint64_t reused = 0;
};

struct UVPP_API PoolStats {
  std::uint64_t requests = 0;
  std::uint64_t completed = 0;
  std::uint64_t failed = 0;
  /// 完成请求中走了池内空闲连接的次数（复用率 = reused / completed）。
  std::uint64_t reused = 0;
  /// 因单 origin 或全局满额而进入等待的次数（累计）。
  std::uint64_t queued_waits = 0;
  std::uint64_t prewarm_dials = 0;
  std::uint64_t prewarm_failed = 0;
  std::size_t in_flight = 0;
  std::size_t idle_connections = 0;
  std::size_t active_origins = 0;
  /// 底层 Client 累计新建传输连接数（TCP+TLS 握手完成）。
  std::uint64_t new_connections = 0;
};

class UVPP_API Pool {
 public:
  static Result<std::shared_ptr<Pool>> Create(Loop* loop, PoolOptions options = {});

  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;
  ~Pool();

  const PoolOptions& options() const noexcept { return options_; }

  Task<Result<ClientResponse>> Get(std::string_view url, CancelToken token = {});
  Task<Result<ClientResponse>> Head(std::string_view url, CancelToken token = {});
  Task<Result<ClientResponse>> Post(std::string_view url, std::string_view body,
                                    std::string_view content_type = "application/octet-stream",
                                    CancelToken token = {});
  Task<Result<ClientResponse>> Put(std::string_view url, std::string_view body,
                                   std::string_view content_type = "application/octet-stream",
                                   CancelToken token = {});
  Task<Result<ClientResponse>> Del(std::string_view url, CancelToken token = {});
  Task<Result<ClientResponse>> Do(Method method, const Url& url,
                                  std::vector<std::pair<std::string, std::string>> headers = {},
                                  std::string_view body = {}, CancelToken token = {});

  /// 预热指定 URL 所属 origin 的空闲连接，遵守全局并发上限；返回成功建立的条数。
  Task<Result<std::size_t>> Prewarm(std::string_view url, std::size_t count = 1,
                                    CancelToken token = {});

  /// 关闭全部空闲连接（在途请求不受影响）。
  void CloseIdle();
  std::size_t IdleConnections() const noexcept;

  PoolStats stats() const;
  std::vector<OriginPoolStats> Origins() const;

 private:
  struct Bucket {
    std::string origin;
    std::size_t limit = 0;
    std::size_t in_flight = 0;
    std::uint64_t requests = 0;
    std::uint64_t completed = 0;
    std::uint64_t reused = 0;
    Semaphore permits;
    explicit Bucket(std::string name, std::size_t cap)
        : origin(std::move(name)), limit(cap), permits(static_cast<std::ptrdiff_t>(cap)) {}
  };

  Pool(Loop* loop, PoolOptions options);
  Bucket& BucketFor(const std::string& origin);
  template <typename Fn>
  Task<Result<ClientResponse>> Run(const Url& url, Fn fn, CancelToken token);

  Loop* loop_;
  PoolOptions options_;
  std::shared_ptr<Client> client_;
  std::map<std::string, std::unique_ptr<Bucket>> buckets_;
  Semaphore global_;
  PoolStats stats_;
};

}  // namespace http
}  // namespace uvpp

#endif  // UVPP_HAS_DNS
