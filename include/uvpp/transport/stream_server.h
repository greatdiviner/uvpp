// The server layer: one listener plus the sessions it accepted, their cap, and a
// stop that is actually graceful.
//
// `service.h` gives the pieces (an accept loop, a `SessionSet`, `GracefulStop`);
// this is the object that owns them, so that "start a server" is one type with a
// lifecycle instead of four free functions the caller has to wire in the right
// order. The protocol layers (`http::Server`) are built the same way on top.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>

#include <string_view>

#include <uvpp/core/endpoint.h>
#include <uvpp/transport/kcp_stream.h>
#include <uvpp/transport/service.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/pipe_stream.h>

namespace uvpp {

/// The options a transport server runs under. `ListenOptions` is the shared part
/// (backlog); the rest is what "a server" adds on top of "a listener".
struct StreamServerOptions {
  ListenOptions listen;
  /// Connections served at once. Beyond it an accepted connection is closed
  /// immediately rather than queued - a cap that queues is not a cap.
  std::size_t max_connections = 1024;
  /// `Shutdown()` default grace period.
  std::chrono::milliseconds shutdown_grace{5000};
};

/// 3.22 name; kept so code written against it keeps compiling.
using StreamServerPolicy [[deprecated("use StreamServerOptions")]] = StreamServerOptions;

/// A listener, the sessions it accepted, and the policy between them.
///
///     auto server = uvpp::StreamServer::Listen(loop, Endpoint::AnyIpv4(9000),
///                                              Echo, policy);
///     UVPP_GO(loop, (*server)->Serve());
///     co_await (*server)->Shutdown();     // 不再 accept、半关、等 handler、超时强关
///
/// The handler gets the raw `Stream` and owns it for the length of the
/// conversation; returning from the handler closes whatever it left open. Anything
/// protocol-shaped (framing, routing, request/response) belongs above this class,
/// in a service layer - this one only knows "bytes in, sessions out, stop
/// gracefully".
class UVPP_API StreamServer final : public std::enable_shared_from_this<StreamServer> {
 public:
  using Handler = std::function<Task<void>(std::shared_ptr<Stream>)>;

  /// Binds a TCP listener on |loop|. The server is not serving yet: `Serve()` is
  /// the accept loop, run it with `UVPP_GO`.
  static Result<std::shared_ptr<StreamServer>> Listen(Loop* loop, const Endpoint& local,
                                                      Handler handler,
                                                      StreamServerOptions options = {});
  /// Same over any listener (`PipeListener`, `KcpListener`, ...). |local| is only
  /// used for `local_endpoint()`; pass a zero endpoint when unknown.
  static Result<std::shared_ptr<StreamServer>> Adopt(std::shared_ptr<Listener> listener,
                                                     Handler handler,
                                                     StreamServerOptions options = {},
                                                     Endpoint local = {});

  /// `Listen` for a named pipe / Unix domain socket. Same object, same policy -
  /// the transport differs, the layer does not.
  static Result<std::shared_ptr<StreamServer>> ListenPipe(Loop* loop, std::string_view name,
                                                          Handler handler,
                                                          StreamServerOptions options = {});
  /// `Listen` for KCP. `kcp` and `socket` tune the ARQ engine and the UDP socket.
  static Result<std::shared_ptr<StreamServer>> ListenKcp(Loop* loop, const Endpoint& local,
                                                         Handler handler,
                                                         KcpOptions kcp = {},
                                                         SocketOptions socket = {},
                                                         StreamServerOptions options = {});

  StreamServer(const StreamServer&) = delete;
  StreamServer& operator=(const StreamServer&) = delete;
  ~StreamServer();

  /// The accept loop. Returns when the listener stops; every session keeps
  /// running (they are separate coroutines).
  Task<Result<void>> Serve(CancelToken token = {});

  /// Stop accepting, half-close every session, wait for the last handler, then
  /// force what is left. Same shape as `http.Server.Shutdown`.
  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace, CancelToken token = {});
  Task<Result<StopReport>> Shutdown(CancelToken token = {}) {
    return Shutdown(options_.shutdown_grace, token);
  }

  /// Hard stop: close the listener and every live session now.
  void Close() noexcept;

  Loop* loop() const noexcept { return loop_; }
  Listener* listener() const noexcept { return listener_.get(); }
  Endpoint local_endpoint() const noexcept { return local_; }
  const StreamServerOptions& options() const noexcept { return options_; }
  /// Runtime-adjustable part of the options: `max_connections` and
  /// `shutdown_grace` take effect on the next accept / next `Shutdown()`; the
  /// listener's backlog was already used at `Listen()` time and cannot change here.
  void SetOptions(StreamServerOptions options) noexcept { options_ = options; }

  /// 3.22 spellings.
  const StreamServerOptions& policy() const noexcept { return options_; }
  void SetPolicy(StreamServerOptions options) noexcept { SetOptions(options); }

  SessionSet& sessions() noexcept { return sessions_; }
  std::size_t connection_count() const noexcept { return sessions_.size(); }
  /// 3.22 spelling.
  std::size_t ConnectionCount() const noexcept { return connection_count(); }
  /// "Is it accepting connections right now?" - the listener is open *and* a
  /// `Serve` owns it. Derived rather than remembered: after `Shutdown()` the stop
  /// coroutine and the accept loop resume at different ticks, and a stale flag
  /// would answer "yes" to a server nobody can connect to anymore.
  bool serving() const noexcept { return serving_.load() && listener_ && listener_->IsOpen(); }

 private:
  StreamServer(std::shared_ptr<Listener> listener, Handler handler, StreamServerOptions options,
               Endpoint local);

  Loop* loop_ = nullptr;
  std::shared_ptr<Listener> listener_;
  Handler handler_;
  StreamServerOptions options_;
  Endpoint local_;
  SessionSet sessions_;
  std::atomic<bool> serving_{false};
};

}  // namespace uvpp
