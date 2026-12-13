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

#include <uvpp/detail/resolve_backend.h>

#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/loop.h>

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
    for (addrinfo* it = result; it != nullptr; it = it->ai_next) {
      Address address;
      address.socktype = it->ai_socktype;
      address.protocol = it->ai_protocol;
      if (it->ai_addr != nullptr && FillAddress(it->ai_addr, &address)) {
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

}  // namespace detail
}  // namespace uvpp
