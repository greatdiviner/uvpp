// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/node.h
/// @brief Multi-role transport node: listen + dial + adopt P2P candidates.
///
/// One Node can simultaneously accept inbound streams, dial outbound routes and
/// adopt P2P candidate streams, all managed by a shared `ConnectionManager`.
/// Protocol stacks are reused as-is (`StreamServer`, `Router`, `Stream`).
#include <uvpp/core/export.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/stream_server.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/context.h>
#include <uvpp/transport/manager.h>
#include <uvpp/transport/transport_router.h>
#if defined(UVPP_HAS_TRANSPORT_POLICY) && UVPP_HAS_TRANSPORT_POLICY
#include <uvpp/transport/access_policy.h>
#endif

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {

class Loop;

namespace transport {

struct NodeOptions {
  Options router;
  StreamServerOptions server;
  ManagerOptions manager;
  ConnectionTag accept_tag = ConnectionTag::kClient;
  TrafficPriority accept_priority = TrafficPriority::kNormal;
  std::string tenant;
  bool auto_register = true;  ///< Dial/Listen results are adopted by the manager
#if defined(UVPP_HAS_TRANSPORT_POLICY) && UVPP_HAS_TRANSPORT_POLICY
  /// Optional inbound admission policy applied by Listen() before adopting
  /// accepted streams; the lease is held until the user handler returns.
  std::shared_ptr<AccessPolicy> access_policy;
#endif
};

class UVPP_API Node final : public std::enable_shared_from_this<Node> {
 public:
  static Result<std::shared_ptr<Node>> Create(Loop* loop, NodeOptions options = {});

  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;
  ~Node();

  /// Dial a target through the router, apply peer circuit-breaking and adopt
  /// the established stream into the manager.  The returned stream is managed.
  Task<Result<DialResult>> Dial(Endpoint target, CancelToken token = {});
  Task<Result<DialResult>> Dial(std::vector<Route> routes, CancelToken token = {});

  /// Retry the routes using `ReconnectPolicy` (or manager policy hook's
  /// ReconnectDelay).  Backoff sleeps observe `token`; 0 attempts means 1.
  Task<Result<DialResult>> DialWithRetry(Endpoint target, std::uint32_t attempts = 0,
                                         CancelToken token = {});

  /// Bind a TCP listener and start its accept loop.  Accepted streams are
  /// adopted with role=kAccepted and `accept_tag`/`accept_priority`/`tenant`.
  Result<std::shared_ptr<StreamServer>> Listen(const Endpoint& local,
                                               StreamServer::Handler handler,
                                               StreamServerOptions server_options = {});

  /// Adopt an already-established P2P stream (e.g. from ICE/KCP) as a candidate
  /// connection with role=P2p, tag=P2pPeer and the candidate's remote address.
  Result<ConnectionHandle> AcceptP2pCandidate(std::shared_ptr<Stream> stream,
                                              const Address& candidate,
                                              TrafficPriority priority = TrafficPriority::kNormal,
                                              std::string tenant = {},
                                              Kind transport = Kind::kP2p);

  /// Adopt a stream with a fully caller-supplied context.
  Result<ConnectionHandle> Adopt(std::shared_ptr<Stream> stream, ConnectionContext context);

  /// Stop listeners gracefully, cancel the root token and close all connections.
  Task<Result<void>> Shutdown(std::chrono::milliseconds grace = std::chrono::seconds(5),
                              CancelToken token = {});
  /// Synchronous hard close of listeners and manager.
  void Close() noexcept;

  Loop* loop() const noexcept;
  std::shared_ptr<ConnectionManager> connections() const noexcept;
  std::shared_ptr<Router> router() const noexcept;
  const NodeOptions& options() const noexcept;

 private:
  struct Impl;
  explicit Node(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace transport
}  // namespace uvpp
