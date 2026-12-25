// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/node.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>

#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace transport {
namespace {

ConnectionContext MakeAcceptedContext(const Stream& stream, const NodeOptions& options) {
  ConnectionContext context;
  context.role = ConnectionRole::kAccepted;
  context.tag = options.accept_tag;
  context.priority = options.accept_priority;
  context.transport = Kind::kTcp;
  context.tenant = options.tenant;
  const Endpoint local = stream.local_endpoint();
  if (local.valid()) context.local = Address::FromEndpoint(local);
  const Endpoint remote = stream.peer_endpoint();
  if (remote.valid()) context.remote = Address::FromEndpoint(remote);
  return context;
}

std::string TransportKey(const Options& options, const std::vector<Route>& routes) {
  if (!routes.empty()) return KindName(routes.front().kind);
  if (!options.routes.empty()) return KindName(options.routes.front().kind);
  if (!options.order.empty()) return KindName(options.order.front());
  return "tcp";
}

}  // namespace

struct Node::Impl {
  Impl(Loop* loop_in, NodeOptions options_in)
      : loop(loop_in), options(std::move(options_in)) {}

  ~Impl() {
    for (auto& server : servers) {
      if (server) server->Close();
    }
    if (manager) manager->Shutdown(UV_ECANCELED);
  }

  Loop* loop = nullptr;
  NodeOptions options;
  std::shared_ptr<ConnectionManager> manager;
  std::shared_ptr<Router> router;
  std::vector<std::shared_ptr<StreamServer>> servers;
};

Result<std::shared_ptr<Node>> Node::Create(Loop* loop, NodeOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.router.connect_timeout.count() <= 0) {
    options.router.connect_timeout = std::chrono::milliseconds(5000);
  }
  if (options.manager.sink == nullptr) options.manager.sink = options.router.sink;
  auto impl = std::make_unique<Impl>(loop, std::move(options));
  auto created = ConnectionManager::Create(loop, impl->options.manager);
  if (!created) return Error(created.error());
  impl->manager = *created;
  auto router = Router::Create(loop, impl->options.router);
  if (!router) return Error(router.error());
  impl->router = *router;
  return std::shared_ptr<Node>(new Node(std::move(impl)));
}

Node::Node(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Node::~Node() = default;

Task<Result<DialResult>> Node::Dial(Endpoint target, CancelToken token) {
  auto& impl = *impl_;
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  if (!target.valid()) co_return Error(UV_EINVAL);
  const std::string peer = target.ToString();
  const std::string transport_key = TransportKey(impl.options.router, {});
  auto allowed = impl.manager->AcquirePeer(peer, transport_key);
  if (!allowed) co_return Error(allowed.error());

  const std::uint64_t started = MonotonicNanos();
  auto dialed = co_await impl.router->Dial(target, token);
  if (!dialed) {
    const std::uint64_t elapsed_ns = MonotonicNanos() - started;
    const auto elapsed = std::chrono::milliseconds(elapsed_ns / 1'000'000ull);
    const bool timed_out = elapsed >= impl.options.router.connect_timeout;
    impl.manager->RecordPeer(peer, transport_key,
                             timed_out ? circuit::Outcome::kTimeout : circuit::Outcome::kFailure);
    co_return Error(dialed.error());
  }
  impl.manager->RecordPeer(peer, transport_key, circuit::Outcome::kSuccess);
  if (!impl.options.auto_register) co_return dialed;

  auto adopted = impl.manager->Adopt(dialed->stream, dialed->context);
  if (!adopted) {
    if (dialed->stream) dialed->stream->Close();
    co_return Error(adopted.error());
  }
  dialed->stream = adopted->stream;
  dialed->context = adopted->context;
  co_return dialed;
}

Task<Result<DialResult>> Node::Dial(std::vector<Route> routes, CancelToken token) {
  auto& impl = *impl_;
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  if (routes.empty()) co_return Error(UV_EINVAL);
  const Endpoint target = routes.front().endpoint;
  if (!target.valid()) co_return Error(UV_EINVAL);
  const std::string peer = target.ToString();
  const std::string transport_key = TransportKey(impl.options.router, routes);
  auto allowed = impl.manager->AcquirePeer(peer, transport_key);
  if (!allowed) co_return Error(allowed.error());

  const std::uint64_t started = MonotonicNanos();
  auto dialed = co_await impl.router->Dial(std::move(routes), token);
  if (!dialed) {
    const std::uint64_t elapsed_ns = MonotonicNanos() - started;
    const auto elapsed = std::chrono::milliseconds(elapsed_ns / 1'000'000ull);
    const bool timed_out = elapsed >= impl.options.router.connect_timeout;
    impl.manager->RecordPeer(peer, transport_key,
                             timed_out ? circuit::Outcome::kTimeout : circuit::Outcome::kFailure);
    co_return Error(dialed.error());
  }
  impl.manager->RecordPeer(peer, transport_key, circuit::Outcome::kSuccess);
  if (!impl.options.auto_register) co_return dialed;

  auto adopted = impl.manager->Adopt(dialed->stream, dialed->context);
  if (!adopted) {
    if (dialed->stream) dialed->stream->Close();
    co_return Error(adopted.error());
  }
  dialed->stream = adopted->stream;
  dialed->context = adopted->context;
  co_return dialed;
}

Task<Result<DialResult>> Node::DialWithRetry(Endpoint target, std::uint32_t attempts,
                                             CancelToken token) {
  auto& impl = *impl_;
  std::uint32_t total = attempts;
  if (total == 0) total = impl.options.manager.reconnect.max_attempts;
  if (total == 0) total = 1;
  Result<DialResult> last = Error(UV_ECONNREFUSED);
  for (std::uint32_t attempt = 0; attempt < total; ++attempt) {
    if (token.cancelled()) {
      co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
    }
    auto result = co_await Dial(target, token);
    if (result) co_return result;
    last = result;
    if (attempt + 1 >= total) break;
    const ReconnectPolicy& policy = impl.options.manager.reconnect;
    std::chrono::milliseconds delay = policy.Delay(attempt);
    if (impl.options.manager.policy) {
      delay = impl.options.manager.policy->ReconnectDelay(policy, attempt);
    }
    if (delay.count() > 0) {
      auto slept = co_await SleepFor(delay, token);
      if (!slept) {
        co_return Error(slept.error() != 0 ? slept.error() : UV_ECANCELED);
      }
    }
  }
  co_return last;
}

Result<std::shared_ptr<StreamServer>> Node::Listen(const Endpoint& local,
                                                   StreamServer::Handler handler,
                                                   StreamServerOptions server_options) {
  auto& impl = *impl_;
  if (!handler) return Error(UV_EINVAL);
  std::weak_ptr<Node> weak = weak_from_this();
  StreamServer::Handler wrapped =
      [weak, user_handler = std::move(handler)](std::shared_ptr<Stream> raw) mutable -> Task<void> {
    auto self = weak.lock();
    if (!self || !raw) {
      if (raw) raw->Close();
      co_return;
    }
    const ConnectionContext context = MakeAcceptedContext(*raw, self->impl_->options);
#if defined(UVPP_HAS_TRANSPORT_POLICY) && UVPP_HAS_TRANSPORT_POLICY
    AccessLease access_lease;
    if (self->impl_->options.access_policy) {
      AccessRequest request;
      request.remote = context.remote;
      request.tag = context.tag;
      request.tenant = context.tenant;
      auto acquired = self->impl_->options.access_policy->Acquire(request);
      if (!acquired) {
        raw->Close();
        co_return;
      }
      access_lease = std::move(*acquired);
    }
    UVPP_DEFER(access_lease.Reset());
#endif
    auto adopted = self->impl_->manager->Adopt(std::move(raw), context);
    if (!adopted) co_return;
    const ConnectionId id = adopted->id;
    UVPP_DEFER(self->impl_->manager->Close(id, 0));
    co_await user_handler(adopted->stream);
  };
  auto listened =
      StreamServer::Listen(impl.loop, local, std::move(wrapped), std::move(server_options));
  if (!listened) return Error(listened.error());
  auto server = *listened;
  impl.servers.push_back(server);
  UVPP_GO(impl.loop, server->Serve());
  return server;
}

Result<ConnectionHandle> Node::AcceptP2pCandidate(std::shared_ptr<Stream> stream,
                                                  const Address& candidate,
                                                  TrafficPriority priority, std::string tenant,
                                                  Kind transport) {
  ConnectionContext context;
  context.role = ConnectionRole::kP2p;
  context.tag = ConnectionTag::kP2pPeer;
  context.priority = priority;
  context.tenant = std::move(tenant);
  context.transport = transport;
  context.remote = candidate;
  return impl_->manager->Adopt(std::move(stream), std::move(context));
}

Result<ConnectionHandle> Node::Adopt(std::shared_ptr<Stream> stream,
                                     ConnectionContext context) {
  return impl_->manager->Adopt(std::move(stream), std::move(context));
}

Task<Result<void>> Node::Shutdown(std::chrono::milliseconds grace, CancelToken token) {
  auto& impl = *impl_;
  auto servers = std::move(impl.servers);
  impl.servers.clear();
  int first_error = 0;
  for (auto& server : servers) {
    if (!server) continue;
    auto stopped = co_await server->Shutdown(grace, token);
    if (!stopped && first_error == 0) first_error = stopped.error();
  }
  impl.manager->Shutdown(token.cancelled() ? UV_ECANCELED : 0);
  if (first_error != 0) co_return Error(first_error);
  co_return Result<void>{};
}

void Node::Close() noexcept {
  auto& impl = *impl_;
  for (auto& server : impl.servers) {
    if (server) server->Close();
  }
  impl.servers.clear();
  if (impl.manager) impl.manager->Shutdown(UV_ECANCELED);
}

Loop* Node::loop() const noexcept { return impl_->loop; }
std::shared_ptr<ConnectionManager> Node::connections() const noexcept {
  return impl_->manager;
}
std::shared_ptr<Router> Node::router() const noexcept { return impl_->router; }
const NodeOptions& Node::options() const noexcept { return impl_->options; }

}  // namespace transport
}  // namespace uvpp
