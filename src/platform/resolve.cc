// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/platform/resolve.h>

#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include <uvpp/platform/detail/resolve_backend.h>
#include <uvpp/platform/detail/resolve_job.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/loop.h>

namespace uvpp {

std::string Address::ToString() const {
  if (port == 0) {
    return ip;
  }
  if (family == AF_INET6) {
    return "[" + ip + "]:" + std::to_string(port);
  }
  return ip + ":" + std::to_string(port);
}

const char* ResolveKindName(ResolveKind kind) noexcept {
  switch (kind) {
    case ResolveKind::kNativeAsync:
      return "native-async";
    case ResolveKind::kThreadPool:
      return "thread-pool";
  }
  return "unknown";
}

namespace detail {

ResolveJob::ResolveJob(Loop* in_loop, std::string in_host, Resolver::Callback in_callback,
                       std::shared_ptr<std::atomic<std::size_t>> in_pending)
    : loop(in_loop),
      host(std::move(in_host)),
      callback_(std::move(in_callback)),
      pending_(std::move(in_pending)) {}

void ResolveJob::Complete(int in_status, std::vector<Address> in_addresses) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (done_) {
      return;
    }
    done_ = true;
    status_ = in_status;
    addresses_ = std::move(in_addresses);
    // From here on the backend must not try to cancel through us anymore.
    on_cancel_ = nullptr;
  }
  if (pending_) {
    pending_->fetch_sub(1, std::memory_order_relaxed);
  }

  auto self = shared_from_this();
  Loop* target = loop;
  const bool posted = target != nullptr && target->Post([self]() {
    Resolver::Callback callback;
    int status = 0;
    std::vector<Address> addresses;
    {
      std::lock_guard<std::mutex> lock(self->mutex_);
      callback = std::move(self->callback_);
      self->callback_ = nullptr;
      status = self->status_;
      addresses = self->addresses_;
    }
    if (callback) {
      callback(status, std::move(addresses));
    }
  });

  if (!posted) {
    // The loop is gone: nothing can observe the result any more.
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = nullptr;
  }
}

bool ResolveJob::RequestCancel() {
  std::function<void(ResolveJob*)> hook;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (done_) {
      return false;
    }
    hook = on_cancel_;
  }
  if (hook) {
    hook(this);
  }
  return true;
}

void ResolveJob::SetCancelHook(std::function<void(ResolveJob*)> hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (done_) {
    return;
  }
  on_cancel_ = std::move(hook);
}

bool ResolveJob::IsDone() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return done_;
}

int ResolveJob::status() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return status_;
}

std::vector<Address> ResolveJob::addresses() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return addresses_;
}

}  // namespace detail

ResolveRequest::ResolveRequest(std::shared_ptr<detail::ResolveJob> job) : job_(std::move(job)) {}

ResolveRequest::~ResolveRequest() = default;

bool ResolveRequest::Cancel() { return job_ != nullptr && job_->RequestCancel(); }

bool ResolveRequest::IsDone() const noexcept { return job_ == nullptr || job_->IsDone(); }

int ResolveRequest::status() const noexcept { return job_ != nullptr ? job_->status() : 0; }

std::vector<Address> ResolveRequest::addresses() const {
  return job_ != nullptr ? job_->addresses() : std::vector<Address>();
}

const std::string& ResolveRequest::host() const noexcept {
  static const std::string kEmpty;
  return job_ != nullptr ? job_->host : kEmpty;
}

Resolver::Resolver(Loop* loop, int* error) noexcept
    : pending_(std::make_shared<std::atomic<std::size_t>>(0)), loop_(loop) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    loop_ = nullptr;
    return;
  }
  if (!loop->AddChild(this)) {
    detail::StoreError(error, UV_EBADF);
    loop_ = nullptr;
    return;
  }

  // Preferred: the platform's own asynchronous resolver.
  std::unique_ptr<detail::ResolverBackend> native = detail::CreateResolverBackend(loop);
  if (native != nullptr && native->Start()) {
    backend_ = std::move(native);
  } else if (native != nullptr) {
    native->Stop();
  }

  // Fallback: libuv's thread pool (blocking getaddrinfo on a pool thread).
  if (backend_ == nullptr) {
    std::unique_ptr<detail::ResolverBackend> pool = detail::CreateThreadPoolResolverBackend(loop);
    if (pool != nullptr && pool->Start()) {
      backend_ = std::move(pool);
    }
  }

  if (backend_ == nullptr) {
    loop->RemoveChild(this);
    loop_ = nullptr;
    detail::StoreError(error, UV_EAI_FAIL);
  }
}

Resolver::~Resolver() {
  if (backend_ != nullptr) {
    backend_->Stop();
    backend_.reset();
  }
  if (loop_ != nullptr) {
    loop_->RemoveChild(this);
    loop_ = nullptr;
  }
}

std::shared_ptr<Resolver> Resolver::Create(Loop* loop, int* error) {
  detail::StoreError(error, 0);
  std::shared_ptr<Resolver> resolver(new Resolver(loop, error));
  if (resolver->loop_ == nullptr || resolver->backend_ == nullptr) {
    if (error != nullptr && *error == 0) {
      *error = UV_EAI_FAIL;
    }
    return nullptr;
  }
  return resolver;
}

std::shared_ptr<ResolveRequest> Resolver::Resolve(std::string host, ResolveOptions options,
                                                  Callback callback, int* error) {
  detail::StoreError(error, 0);
  if (loop_ == nullptr || backend_ == nullptr) {
    detail::StoreError(error, UV_EBADF);
    return nullptr;
  }
  if (host.empty()) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  auto job = std::make_shared<detail::ResolveJob>(loop_, std::move(host), std::move(callback),
                                                  pending_);
  // Counted before submitting: a backend may complete the job synchronously
  // (invalid host, immediate cancel) and Complete() decrements.
  pending_->fetch_add(1, std::memory_order_relaxed);
  backend_->Submit(job, options);
  return std::shared_ptr<ResolveRequest>(new ResolveRequest(std::move(job)));
}

std::shared_ptr<ResolveRequest> Resolver::Resolve(std::string host, std::string service,
                                                  Callback callback, int* error) {
  ResolveOptions options;
  options.service = std::move(service);
  return Resolve(std::move(host), std::move(options), std::move(callback), error);
}

ResolveKind Resolver::kind() const noexcept {
  return backend_ != nullptr ? backend_->kind() : ResolveKind::kThreadPool;
}

std::size_t Resolver::pending() const noexcept {
  return pending_ != nullptr ? pending_->load(std::memory_order_relaxed) : 0;
}

namespace {

/// uv_getnameinfo() is a request, not a handle: it cannot be closed or cancelled
/// and libuv will call back exactly once, so it lives on the heap and frees
/// itself. |pending| is copied (not the Resolver) so a request that outlives the
/// Resolver still keeps the counter honest.
struct NameInfoRequest {
  uv_getnameinfo_t request{};
  Resolver::ReverseCallback callback;
  std::shared_ptr<std::atomic<std::size_t>> pending;
  std::string numeric_host;
};

void OnNameInfo(uv_getnameinfo_t* request, int status, const char* hostname, const char* service) {
  (void)service;
  // uv_getnameinfo_t is the first member of NameInfoRequest, so the addresses
  // coincide (static_cast does not compile here).
  std::unique_ptr<NameInfoRequest> holder(reinterpret_cast<NameInfoRequest*>(request));

  std::string host = holder->numeric_host;
  if (status == 0 && hostname != nullptr && hostname[0] != '\0') {
    host = hostname;  // no PTR record: the OS hands back the numeric address
  }
  if (holder->pending != nullptr) {
    holder->pending->fetch_sub(1, std::memory_order_relaxed);
  }
  if (holder->callback) {
    holder->callback(status, std::move(host));
  }
}

}  // namespace

int Resolver::Reverse(const std::string& ip, ReverseCallback callback) {
  if (loop_ == nullptr) {
    return UV_EBADF;
  }
  if (ip.empty() || !callback) {
    return UV_EINVAL;
  }

  Endpoint endpoint;
  if (Endpoint::ParseIpv4(ip.c_str(), 0, &endpoint) < 0 &&
      Endpoint::ParseIpv6(ip.c_str(), 0, &endpoint) < 0) {
    return UV_EINVAL;
  }

  auto* request = new NameInfoRequest();
  request->callback = std::move(callback);
  request->pending = pending_;
  request->numeric_host = ip;
  if (pending_ != nullptr) {
    // Counted before submitting: uv_getnameinfo() may complete immediately for
    // an address it can answer without a query, and OnNameInfo() decrements.
    pending_->fetch_add(1, std::memory_order_relaxed);
  }

  const int rc = uv_getnameinfo(loop_->raw(), &request->request, &OnNameInfo, endpoint.raw(), 0);
  if (rc < 0) {
    if (pending_ != nullptr) {
      pending_->fetch_sub(1, std::memory_order_relaxed);
    }
    delete request;
  }
  return rc;
}

void Resolver::OnLoopShutdown() {
  // The loop is still valid here, but no task posted from now on will run, so
  // every backend has to let go of its pending jobs without expecting a
  // callback delivery.
  if (backend_ != nullptr) {
    backend_->Stop();
  }
  loop_ = nullptr;
}

}  // namespace uvpp
