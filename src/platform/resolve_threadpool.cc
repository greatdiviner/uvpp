// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Portable fallback: libuv's uv_getaddrinfo(), i.e. a blocking getaddrinfo()
// executed on the libuv thread pool.
//
// This keeps NSS semantics intact (/etc/hosts, nsswitch.conf, systemd-resolved,
// mDNS, search domains) but it is *not* an asynchronous OS API: a pool thread is
// busy for the whole query, and the pool is shared with uv_queue_work() and the
// other getaddrinfo() users. It is used on platforms without a public
// asynchronous resolver (Linux, Android, *BSD, ...).

#include <uvpp/platform/detail/resolve_backend.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/core/loop.h>

namespace uvpp {
namespace detail {
namespace {

struct PoolRequest {
  std::shared_ptr<ResolveJob> job;
  std::string host;
  std::string service;
  addrinfo hints{};
  uv_getaddrinfo_t request{};
};

bool FillAddress(const sockaddr* sa, Address* address) {
  if (sa == nullptr) {
    return false;
  }
  char host[NI_MAXHOST] = {0};
  char service[NI_MAXSERV] = {0};
  const socklen_t length = sa->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
  const int rc = ::getnameinfo(sa, length, host, sizeof(host), service, sizeof(service),
                               NI_NUMERICHOST | NI_NUMERICSERV);
  if (rc != 0) {
    return false;
  }
  address->family = sa->sa_family;
  address->ip = host;
  address->port = static_cast<unsigned short>(std::strtoul(service, nullptr, 10));
  return true;
}

void OnResolved(uv_getaddrinfo_t* request, int status, addrinfo* result) {
  auto* state = static_cast<PoolRequest*>(request->data);
  if (state == nullptr) {
    if (result != nullptr) {
      uv_freeaddrinfo(result);
    }
    return;
  }

  std::vector<Address> addresses;
  if (status == 0 && result != nullptr) {
    const bool transport_unspecified = state->hints.ai_socktype == 0;
    for (addrinfo* it = result; it != nullptr; it = it->ai_next) {
      Address address;
      // getaddrinfo() returns one entry per socket type (stream / datagram /
      // raw) when the caller did not pin a transport, so the same IP shows up
      // up to three times. uvpp::Address models "one IP:port", so collapse
      // those and report the transport as unspecified unless it was requested;
      // this keeps Linux byte-for-byte compatible with the Windows / Apple
      // backends, which never fan out by transport.
      address.socktype = transport_unspecified ? 0 : it->ai_socktype;
      address.protocol = transport_unspecified ? 0 : it->ai_protocol;
      if (it->ai_addr == nullptr || !FillAddress(it->ai_addr, &address)) {
        continue;
      }
      const bool duplicate = std::any_of(addresses.begin(), addresses.end(), [&](const Address& seen) {
        return seen.family == address.family && seen.ip == address.ip && seen.port == address.port;
      });
      if (!duplicate) {
        addresses.push_back(std::move(address));
      }
    }
    uv_freeaddrinfo(result);
  }

  state->job->Complete(status, std::move(addresses));
  delete state;
}

}  // namespace

class ThreadPoolResolverBackend final : public ResolverBackend {
 public:
  explicit ThreadPoolResolverBackend(Loop* loop) : loop_(loop) {}
  ~ThreadPoolResolverBackend() override { Stop(); }

  bool Start() override { return loop_ != nullptr; }

  void Submit(std::shared_ptr<ResolveJob> job, const ResolveOptions& options) override {
    Loop* loop = loop_;
    if (loop == nullptr) {
      job->CompleteCancelled();
      return;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      jobs_.push_back(job);
    }
    job->SetCancelHook([](ResolveJob* target) { target->CompleteCancelled(); });

    std::string host = job->host;
    std::string service = options.service;
    addrinfo hints{};
    hints.ai_family = options.family;
    hints.ai_socktype = options.socktype;
    hints.ai_protocol = options.protocol;
    hints.ai_flags = options.numeric_host ? AI_NUMERICHOST : 0;

    // uv_getaddrinfo() posts to the loop's work queue, so it is issued from the
    // loop thread like every other libuv request.
    const bool posted = loop->Post([loop, job, host, service, hints]() mutable {
      if (job->IsDone()) {
        return;  // cancelled before the pool was even asked
      }
      auto* state = new PoolRequest();
      state->job = job;
      state->host = host;
      state->service = service;
      state->hints = hints;
      state->request.data = state;

      const int rc = uv_getaddrinfo(loop->raw(), &state->request, &OnResolved, host.c_str(),
                                    service.empty() ? nullptr : service.c_str(), &hints);
      if (rc < 0) {
        job->Complete(rc, std::vector<Address>());
        delete state;
      }
    });
    if (!posted) {
      job->CompleteCancelled();
    }
  }

  void Stop() override {
    std::vector<std::shared_ptr<ResolveJob>> jobs;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      jobs.swap(jobs_);
    }
    // Queries already handed to the pool finish on their own; their Complete()
    // is a no-op when the job was already closed out here.
    for (auto& job : jobs) {
      if (job != nullptr) {
        job->SetCancelHook(nullptr);
        job->CompleteCancelled();
      }
    }
  }

  ResolveKind kind() const noexcept override { return ResolveKind::kThreadPool; }

 private:
  Loop* loop_;
  std::mutex mutex_;
  std::vector<std::shared_ptr<ResolveJob>> jobs_;  ///< jobs whose callback has not run yet
};

std::unique_ptr<ResolverBackend> CreateThreadPoolResolverBackend(Loop* loop) {
  return std::unique_ptr<ResolverBackend>(new ThreadPoolResolverBackend(loop));
}

#if !defined(_WIN32) && !defined(__APPLE__)
// Platforms with no public asynchronous resolver API (Linux, Android, *BSD):
// there is no native backend, so uvpp::Resolver falls back to the thread pool
// above. Defining the factory here keeps every target linkable; without it
// libuvpp simply fails to link on Linux.
std::unique_ptr<ResolverBackend> CreateResolverBackend(Loop*) { return nullptr; }
#endif

}  // namespace detail
}  // namespace uvpp
