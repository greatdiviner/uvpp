// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/coro_io.h>

#include <utility>

namespace uvpp {

// Every await_suspend() below shares one shape, and it is the shape libuv
// forces on you:
//
//   1. arm the libuv call, with a lambda that records the result and resumes
//      only if the coroutine really suspended;
//   2. if the call reported an error synchronously, return false - the coroutine
//      keeps running and await_resume() hands out that error;
//   3. if the callback already ran (libuv is allowed to complete some calls
//      inline), return false as well;
//   4. otherwise mark suspended_ and return true.
//
// Never resume yourself from inside await_suspend(): resuming a suspended
// coroutine from its own await_suspend is undefined behaviour.

TcpConnectAwaiter::TcpConnectAwaiter(Tcp* tcp, Endpoint remote) noexcept
    : tcp_(tcp), remote_(std::move(remote)) {
  if (tcp_ == nullptr) {
    status_ = UV_EINVAL;
  }
}

bool TcpConnectAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (tcp_ == nullptr) {
    return false;
  }
  handle_ = handle;
  const int rc = tcp_->Connect(remote_, [this](int status) {
    status_ = status;
    completed_ = true;
    if (suspended_) {
      handle_.resume();
    }
  });
  if (rc < 0) {
    status_ = rc;
    return false;
  }
  if (completed_) {
    return false;
  }
  suspended_ = true;
  return true;
}

PipeConnectAwaiter::PipeConnectAwaiter(Pipe* pipe, std::string name)
    : pipe_(pipe), name_(std::move(name)) {
  if (pipe_ == nullptr) {
    status_ = UV_EINVAL;
  }
}

bool PipeConnectAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (pipe_ == nullptr) {
    return false;
  }
  handle_ = handle;
  const int rc = pipe_->Connect(name_, [this](int status) {
    status_ = status;
    completed_ = true;
    if (suspended_) {
      handle_.resume();
    }
  });
  if (rc < 0) {
    status_ = rc;
    return false;
  }
  if (completed_) {
    return false;
  }
  suspended_ = true;
  return true;
}

#if defined(UVPP_HAS_DNS)
ResolveAwaiter::ResolveAwaiter(Resolver* resolver, std::string host, std::string service)
    : resolver_(resolver), host_(std::move(host)), service_(std::move(service)) {
  if (resolver_ == nullptr) {
    result_.status = UV_EINVAL;
  }
}

bool ResolveAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (resolver_ == nullptr) {
    return false;
  }
  handle_ = handle;
  int error = 0;
  request_ = resolver_->Resolve(
      host_, service_,
      [this](int status, std::vector<Address> addresses) {
        result_.status = status;
        result_.addresses = std::move(addresses);
        completed_ = true;
        if (suspended_) {
          handle_.resume();
        }
      },
      &error);
  if (!request_) {
    result_.status = error != 0 ? error : UV_EINVAL;
    return false;
  }
  if (completed_) {
    return false;
  }
  suspended_ = true;
  return true;
}
#endif  // UVPP_HAS_DNS

}  // namespace uvpp
