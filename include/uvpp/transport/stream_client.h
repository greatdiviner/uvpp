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
#include <string_view>

#include <uvpp/transport/dialer.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/transport/kcp_stream.h>
#include <uvpp/transport/pipe.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/pipe_stream.h>

namespace uvpp {

#if defined(UVPP_HAS_DNS)

/// What a stream client adds to a dialer: how many times to try, and how long to
/// wait between tries.
///
/// `StreamClientPolicy` is the 3.22 name and stays as an alias: the library spells
/// every knob bag `XxxOptions` (`KcpOptions`, `SocketOptions`, `ClientOptions`),
/// so the client layer follows that instead of inventing a second word.
struct StreamClientOptions {
  DialOptions dial{};
  /// Total attempts per call, 1 = dial once and report the failure.
  int attempts = 1;
  /// Fixed delay between attempts. A fixed delay, not exponential: a client that
  /// retries twice wants a short, predictable pause; jittered backoff belongs to
  /// a supervisor loop, not to a dial.
  std::chrono::milliseconds backoff{200};
};

using StreamClientPolicy [[deprecated("use StreamClientOptions")]] = StreamClientOptions;

/// What `DialPipe()` hands back. A pipe has a name instead of an address, so it
/// gets its own small result rather than an `Endpoint` that would always be empty.
struct PipeDial {
  std::shared_ptr<PipeStream> stream;
  std::string name;
  /// How many attempts were started (not how many failed).
  std::size_t attempts = 0;
};

/// A dialer plus a retry policy, owning the streams it hands out.
///
///     auto client = uvpp::StreamClient::Create(loop, {.attempts = 2});
///     auto conn = co_await (*client)->Dial("example.com", 443);
///     if (!conn) log(uvpp::StrError(conn.error()));
///
/// Cancellation is not retried: a cancelled dial returns `UV_ECANCELED` at once,
/// otherwise every attempt would fight the token.
///
/// One entry point per transport, one verb each, same parameter tail `(..., token)`:
///
///   * `Dial(host, port)`      - TCP, resolved through the dialer cache and raced.
///   * `DialEndpoint(endpoint)`- TCP, already resolved, no DNS.
///   * `DialPipe(name)`        - a Unix socket / Windows named pipe.
///   * `DialKcp(endpoint)`     - a KCP session over UDP.
///
/// The first three can fail *and recover* (a refused connect, a listener that is
/// still starting), so `attempts`/`backoff` apply. KCP's connect is a local
/// action with no handshake, so there is nothing to retry there: the method
/// exists to give the transport one entry point, not to pretend the semantics are
/// identical.
class UVPP_API StreamClient final : public std::enable_shared_from_this<StreamClient> {
 public:
  static Result<std::shared_ptr<StreamClient>> Create(Loop* loop,
                                                      StreamClientOptions options = {});

  StreamClient(const StreamClient&) = delete;
  StreamClient& operator=(const StreamClient&) = delete;
  ~StreamClient();

  /// Resolve (through the dialer's cache), race, retry per |options|.
  Task<Result<DialResult>> Dial(std::string host, unsigned short port, CancelToken token = {});
  /// Already-resolved endpoint: no DNS, still retried.
  Task<Result<DialResult>> DialEndpoint(Endpoint remote, CancelToken token = {});
  /// Connect to a pipe by name, retried per |options|.
  Task<Result<PipeDial>> DialPipe(std::string name, CancelToken token = {});
  /// Open a KCP session to |remote|: one attempt, see the class comment.
  Task<Result<std::shared_ptr<KcpStream>>> DialKcp(Endpoint remote, const KcpOptions& config = {},
                                                  const SocketOptions& socket = {},
                                                  CancelToken token = {});

  const StreamClientOptions& options() const noexcept { return options_; }
  void SetOptions(StreamClientOptions options) { options_ = std::move(options); }

  /// 3.22 spellings, kept so call sites written against them keep compiling.
  const StreamClientOptions& policy() const noexcept { return options_; }
  void SetPolicy(StreamClientOptions options) { SetOptions(std::move(options)); }

  Dialer* dialer() const noexcept { return dialer_.get(); }
  /// Dials performed so far, retries included. Diagnostics, not a promise.
  std::size_t dial_count() const noexcept { return dial_count_; }

 private:
  StreamClient(Loop* loop, StreamClientOptions options, std::shared_ptr<Dialer> dialer);

  Loop* loop_ = nullptr;
  StreamClientOptions options_;
  std::shared_ptr<Dialer> dialer_;
  std::size_t dial_count_ = 0;
};

#endif  // UVPP_HAS_DNS

}  // namespace uvpp
