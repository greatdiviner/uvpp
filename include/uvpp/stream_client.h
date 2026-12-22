// The client layer: one object that owns the dialing policy (race over every
// resolved address, retry with a fixed backoff) and hands back connected streams.
//
// It is the counterpart of `StreamServer`: the server owns N sessions, the client
// owns the *process* of getting one, and both hide the loop plumbing. Pooling and
// reconnect-after-failure live one layer up (`http::Client`), because reusing a
// connection requires protocol semantics - HTTP/1.1 needs keep-alive framing and
// request/response matching before a socket may be handed out twice. Racing N
// candidates and retrying N times needs none of that, so it belongs here.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>

#include <uvpp/dialer.h>
#include <uvpp/endpoint.h>
#include <uvpp/task.h>

namespace uvpp {

#if defined(UVPP_HAS_DNS)

/// What a stream client adds to a dialer: how many times to try, and how long to
/// wait between tries.
struct StreamClientPolicy {
  DialOptions dial;
  /// Total attempts per call, 1 = dial once and report the failure.
  int attempts = 1;
  /// Fixed delay between attempts. A fixed delay, not exponential: a client that
  /// retries twice wants a short, predictable pause; jittered backoff belongs to
  /// a supervisor loop, not to a dial.
  std::chrono::milliseconds backoff{200};
};

/// A dialer plus a retry policy, owning the streams it hands out.
///
///     auto client = uvpp::StreamClient::Create(loop, policy);   // policy.attempts = 2
///     auto conn = co_await (*client)->Dial("example.com", 443);
///     if (!conn) log(uvpp::StrError(conn.error()));
///
/// Cancellation is not retried: a cancelled dial returns `UV_ECANCELED` at once,
/// otherwise every attempt would fight the token.
class UVPP_API StreamClient final : public std::enable_shared_from_this<StreamClient> {
 public:
  static Result<std::shared_ptr<StreamClient>> Create(Loop* loop, StreamClientPolicy policy = {});

  StreamClient(const StreamClient&) = delete;
  StreamClient& operator=(const StreamClient&) = delete;
  ~StreamClient();

  /// Resolve (through the dialer's cache), race, retry per |policy|.
  Task<Result<DialResult>> Dial(std::string host, unsigned short port, CancelToken token = {});
  /// Already-resolved endpoint: no DNS, still retried.
  Task<Result<DialResult>> DialEndpoint(Endpoint remote, CancelToken token = {});

  const StreamClientPolicy& policy() const noexcept { return policy_; }
  void SetPolicy(StreamClientPolicy policy) { policy_ = policy; }

  Dialer* dialer() const noexcept { return dialer_.get(); }
  /// Dials performed so far, retries included. Diagnostics, not a promise.
  std::size_t dial_count() const noexcept { return dial_count_; }

 private:
  StreamClient(Loop* loop, StreamClientPolicy policy, std::shared_ptr<Dialer> dialer);

  Loop* loop_ = nullptr;
  StreamClientPolicy policy_;
  std::shared_ptr<Dialer> dialer_;
  std::size_t dial_count_ = 0;
};

#endif  // UVPP_HAS_DNS

}  // namespace uvpp
