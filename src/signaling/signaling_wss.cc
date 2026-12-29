// uvpp - browser signaling transport (WSS) implementation.
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_wss.h>

#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP && defined(UVPP_HAS_TRANSPORT_ADAPTERS) && \
    UVPP_HAS_TRANSPORT_ADAPTERS

#include <uvpp/transport/stream_adapter.h>
#include <uvpp/web/http_server.h>
#include <uvpp/web/websocket.h>

#include <atomic>
#include <string_view>
#include <utility>

namespace uvpp {
namespace signaling {
namespace {

struct WssCounters {
  std::atomic<std::uint64_t> accepted{0};
  std::atomic<std::uint64_t> active{0};
  std::atomic<std::uint64_t> closed{0};
  std::atomic<std::uint64_t> fail_origin{0};
  std::atomic<std::uint64_t> fail_subprotocol{0};
  std::atomic<std::uint64_t> fail_handshake{0};
};

/// Free coroutine: every argument is copied into the frame, so nothing dangles
/// if the lambda that started it returns first.
Task<void> RunUpgrade(std::shared_ptr<WssCounters> counters, std::shared_ptr<Server> target,
                      std::shared_ptr<ws::Connection> connection) {
  auto adapter = transport::WsStreamAdapter::Create(std::move(connection));
  if (!adapter) co_return;
  counters->accepted.fetch_add(1, std::memory_order_relaxed);
  counters->active.fetch_add(1, std::memory_order_relaxed);
  co_await target->ServeStream(adapter);
  counters->active.fetch_sub(1, std::memory_order_relaxed);
  counters->closed.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

struct WssGateway::Impl {
  Loop* loop = nullptr;
  WssOptions options;
  std::shared_ptr<Server> target;
  std::shared_ptr<WssCounters> counters;
  std::shared_ptr<http::Server> http;
};

WssGateway::WssGateway() = default;
WssGateway::~WssGateway() = default;

Result<std::shared_ptr<WssGateway>> WssGateway::Create(Loop* loop, WssOptions options,
                                                       std::shared_ptr<Server> target) {
  if (loop == nullptr || !target) return Error(UV_EINVAL);
  if (!options.bind.valid()) return Error(UV_EINVAL);
  if (options.path.empty() || options.path.front() != '/') return Error(UV_EINVAL);
  if (options.subprotocol.empty()) return Error(UV_EINVAL);
  if (options.max_message_bytes == 0) return Error(UV_EINVAL);

  auto counters = std::make_shared<WssCounters>();
  http::ServerOptions http_options;
  http_options.tls = options.tls;
  http_options.shutdown_grace = options.shutdown_grace;
  http_options.websocket = true;
  http_options.websocket_options.subprotocols = {options.subprotocol};
  http_options.websocket_options.allowed_origins = options.allowed_origins;
  http_options.websocket_options.max_message_bytes = options.max_message_bytes;
  // Count refusals by category before the 4xx goes out. The reason strings come
  // from ws::Accept: "origin not allowed", "subprotocol not offered", others.
  std::weak_ptr<WssCounters> weak_counters = counters;
  http_options.websocket_options.on_reject = [weak_counters](std::string_view reason) {
    auto live = weak_counters.lock();
    if (!live) return;
    if (reason.find("origin") != std::string_view::npos) {
      live->fail_origin.fetch_add(1, std::memory_order_relaxed);
    } else if (reason.find("subprotocol") != std::string_view::npos) {
      live->fail_subprotocol.fetch_add(1, std::memory_order_relaxed);
    } else {
      live->fail_handshake.fetch_add(1, std::memory_order_relaxed);
    }
  };

  auto created = http::Server::Listen(loop, options.bind, std::move(http_options));
  if (!created) return Error(created.error());

  auto gateway = std::shared_ptr<WssGateway>(new WssGateway());
  gateway->impl_ = std::make_shared<Impl>();
  gateway->impl_->loop = loop;
  gateway->impl_->options = std::move(options);
  gateway->impl_->target = target;
  gateway->impl_->counters = counters;
  gateway->impl_->http = *created;

  // Non-coroutine lambda: it only hands the Task over; the coroutine frame owns
  // its own copies of counters/target/connection.
  gateway->impl_->http->OnWebSocket(
      gateway->impl_->options.path,
      [counters, target](http::RequestContext&,
                         std::shared_ptr<ws::Connection> connection) -> Task<void> {
        return RunUpgrade(counters, target, std::move(connection));
      });
  return gateway;
}

Task<Result<void>> WssGateway::Serve(CancelToken token) {
  if (!impl_ || !impl_->http) co_return Error(UV_EINVAL);
  co_return co_await impl_->http->Serve(token);
}

Task<Result<StopReport>> WssGateway::Shutdown(std::chrono::milliseconds grace) {
  if (!impl_ || !impl_->http) co_return Error(UV_EINVAL);
  const auto effective = grace.count() < 0 ? impl_->options.shutdown_grace : grace;
  co_return co_await impl_->http->Shutdown(effective);
}

void WssGateway::Close() {
  if (impl_ && impl_->http) impl_->http->Close();
}

Endpoint WssGateway::local_endpoint() const {
  return impl_ && impl_->http ? impl_->http->local_endpoint() : Endpoint{};
}

WssGatewayStats WssGateway::stats() const {
  WssGatewayStats out;
  if (!impl_ || !impl_->counters) return out;
  const auto& c = *impl_->counters;
  out.accepted = c.accepted.load(std::memory_order_relaxed);
  out.active = c.active.load(std::memory_order_relaxed);
  out.closed = c.closed.load(std::memory_order_relaxed);
  out.upgrade_failed_origin = c.fail_origin.load(std::memory_order_relaxed);
  out.upgrade_failed_subprotocol = c.fail_subprotocol.load(std::memory_order_relaxed);
  out.upgrade_failed_handshake = c.fail_handshake.load(std::memory_order_relaxed);
  return out;
}

const WssOptions& WssGateway::options() const noexcept {
  static const WssOptions kEmpty;
  return impl_ ? impl_->options : kEmpty;
}

}  // namespace signaling
}  // namespace uvpp

#else

// Build without HTTP/WebSocket or the Stream adapters: the WssGateway header
// declares nothing, so there is nothing to define here.

#endif  // UVPP_HAS_HTTP && UVPP_HAS_TRANSPORT_ADAPTERS