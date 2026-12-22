// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/stream_client.h>

#include <utility>

namespace uvpp {

#if defined(UVPP_HAS_DNS)

namespace {

/// Cancellation and usage errors are not worth another attempt: the first would
/// fight the token, the second cannot get better by waiting.
bool Retryable(int error) noexcept {
  switch (error) {
    case UV_ECANCELED:
    case UV_EINVAL:
    case UV_ENOTSUP:
    case UV_EPROTONOSUPPORT:
      return false;
    default:
      return true;
  }
}

}  // namespace

StreamClient::StreamClient(Loop* loop, StreamClientPolicy policy, std::shared_ptr<Dialer> dialer)
    : loop_(loop), policy_(policy), dialer_(std::move(dialer)) {}

StreamClient::~StreamClient() = default;

Result<std::shared_ptr<StreamClient>> StreamClient::Create(Loop* loop,
                                                           StreamClientPolicy policy) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  int rc = 0;
  std::shared_ptr<Dialer> dialer = Dialer::Create(nullptr, &rc);
  if (!dialer) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  dialer->SetOptions(policy.dial);
  if (policy.attempts < 1) {
    policy.attempts = 1;
  }
  return std::shared_ptr<StreamClient>(new StreamClient(loop, policy, std::move(dialer)));
}

Task<Result<DialResult>> StreamClient::Dial(std::string host, unsigned short port,
                                           CancelToken token) {
  Result<DialResult> last = Error(UV_ECONNREFUSED);
  for (int attempt = 0; attempt < policy_.attempts; ++attempt) {
    if (attempt > 0 && policy_.backoff.count() > 0) {
      co_await SleepFor(policy_.backoff, token);
    }
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    ++dial_count_;
    last = co_await dialer_->Dial(host, port, token);
    if (last) {
      co_return last;
    }
    if (!Retryable(last.error())) {
      co_return last;
    }
  }
  co_return last;
}

Task<Result<DialResult>> StreamClient::DialEndpoint(Endpoint remote, CancelToken token) {
  Result<DialResult> last = Error(UV_ECONNREFUSED);
  for (int attempt = 0; attempt < policy_.attempts; ++attempt) {
    if (attempt > 0 && policy_.backoff.count() > 0) {
      co_await SleepFor(policy_.backoff, token);
    }
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    ++dial_count_;
    last = co_await dialer_->DialEndpoint(remote, token);
    if (last) {
      co_return last;
    }
    if (!Retryable(last.error())) {
      co_return last;
    }
  }
  co_return last;
}

#endif  // UVPP_HAS_DNS

}  // namespace uvpp
