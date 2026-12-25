// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <uv.h>

#include <uvpp/core/detail/loop_child.h>
#include <uvpp/core/error.h>

namespace uvpp {

class Loop;

namespace detail {
struct ResolveJob;
class ResolverBackend;
}  // namespace detail

/// One resolved endpoint, in the shape callers actually need.
struct UVPP_API Address {
  int family = 0;             ///< AF_INET / AF_INET6
  int socktype = 0;           ///< SOCK_STREAM / SOCK_DGRAM
  int protocol = 0;           ///< IPPROTO_TCP / IPPROTO_UDP
  std::string ip;             ///< numeric form, "127.0.0.1" or "::1"
  unsigned short port = 0;    ///< 0 when no service was requested

  /// "1.2.3.4:80" or "[::1]:80"; port is omitted when it is 0.
  std::string ToString() const;
};

/// Also passed to the platform resolver.
struct ResolveOptions {
  /// Port number ("443") or service name ("https"). Empty means "no service".
  std::string service;
  int family = AF_UNSPEC;
  int socktype = 0;
  int protocol = 0;
  /// AI_NUMERICHOST: fail instead of asking a resolver.
  bool numeric_host = false;
  /// 0 keeps the platform default; >0 asks the OS to time the query out.
  std::chrono::milliseconds timeout{0};
};

/// Which mechanism actually performs the lookup.
enum class ResolveKind {
  /// Resolved by the operating system's asynchronous API, without occupying a
  /// thread of ours while the query is in flight:
  ///   Windows  GetAddrInfoExW() with a completion routine
  ///   Apple    CFHost (mDNSResponder)
  kNativeAsync,
  /// libuv's uv_getaddrinfo(), i.e. a blocking getaddrinfo() on the libuv
  /// thread pool. Correct w.r.t. NSS (/etc/hosts, nsswitch, mDNS), but it does
  /// occupy a pool thread while the query is in flight.
  kThreadPool,
};

UVPP_API const char* ResolveKindName(ResolveKind kind) noexcept;

class UVPP_API ResolveRequest {
 public:
  ~ResolveRequest();

  ResolveRequest(const ResolveRequest&) = delete;
  ResolveRequest& operator=(const ResolveRequest&) = delete;

  /// Asks the resolver to abandon the query. Returns false when it already
  /// completed. The callback still runs (status == UV_ECANCELED), so the
  /// pending count stays consistent.
  bool Cancel();

  bool IsDone() const noexcept;
  /// 0 on success, a negative libuv code otherwise (UV_EAI_*, UV_ECANCELED).
  int status() const noexcept;
  std::vector<Address> addresses() const;
  const std::string& host() const noexcept;

 private:
  friend class Resolver;

  explicit ResolveRequest(std::shared_ptr<detail::ResolveJob> job);

  std::shared_ptr<detail::ResolveJob> job_;
};

/// Asynchronous name resolution bound to one Loop.
///
/// One Resolver per loop is enough; it keeps at most one helper thread alive
/// (Windows: the completion-routine pump, Apple: a CFRunLoop thread) and no
/// thread at all on platforms where libuv's thread pool is the only option.
///
///     auto dns = loop->MakeResolver();
///     dns->Resolve("example.com", "443", [](int status, std::vector<uvpp::Address> addrs) {
///       if (status != 0) { ... }
///       for (const auto& a : addrs) std::puts(a.ToString().c_str());
///     });
///
/// Threading: Resolve() may be called from any thread (it is marshalled), the
/// callback always runs on the loop thread, and every request is closed out
/// exactly once - including when the loop is shutting down.
class UVPP_API Resolver : public detail::LoopChild {
 public:
  using Callback = std::function<void(int status, std::vector<Address> addresses)>;
  /// |status| == 0: |host| is the name the OS returned. When the address has no
  /// PTR record the OS returns the numeric address and still reports success, so
  /// callers must not assume |host| is a name.
  using ReverseCallback = std::function<void(int status, std::string host)>;

  explicit Resolver(Loop* loop, int* error) noexcept;
  ~Resolver() override;

  Resolver(const Resolver&) = delete;
  Resolver& operator=(const Resolver&) = delete;

  /// Creates a resolver for |loop|. Returns null and writes the negative libuv
  /// code to |error| when the loop is null/shut down or no backend is usable.
  static std::shared_ptr<Resolver> Create(Loop* loop, int* error = nullptr);

  /// Returns null when the loop is already shut down or |host| is empty; |error|
  /// then holds UV_EINVAL (or UV_EBADF once the loop is gone).
  std::shared_ptr<ResolveRequest> Resolve(std::string host, ResolveOptions options,
                                          Callback callback, int* error = nullptr);
  std::shared_ptr<ResolveRequest> Resolve(std::string host, std::string service, Callback callback,
                                          int* error = nullptr);

  /// Reverse lookup: numeric address -> host name, via uv_getnameinfo().
  ///
  /// This always goes through the libuv thread pool: no platform offers an
  /// asynchronous getnameinfo(), and the resolver backends above only cover the
  /// forward direction (GetAddrInfoExW / CFHost). The query therefore blocks one
  /// pool thread, exactly like getaddrinfo() on the kThreadPool path.
  ///
  /// Returns 0 when the query was submitted, or a negative code (UV_EINVAL for a
  /// bad address / empty callback, UV_EBADF once the loop is gone). |callback|
  /// runs on the loop thread; the request is counted in pending().
  int Reverse(const std::string& ip, ReverseCallback callback);

  Loop* loop() const noexcept { return loop_; }
  ResolveKind kind() const noexcept;
  /// Requests that have been submitted and whose callback has not run yet.
  std::size_t pending() const noexcept;

  void OnLoopShutdown() override;

 private:
  std::unique_ptr<detail::ResolverBackend> backend_;
  std::shared_ptr<std::atomic<std::size_t>> pending_;
  Loop* loop_ = nullptr;
};

}  // namespace uvpp
