// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/transport_router.h>

#include <uvpp/core/clock.h>
#include <uvpp/transport/kcp.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/stream_client.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/uvpp.h>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>

namespace uvpp {
namespace transport {

namespace {

std::string LabelFor(Kind kind, ConnectionTag tag = ConnectionTag::kUnknown) {
  std::string labels = std::string("kind=") + KindName(kind);
  if (tag != ConnectionTag::kUnknown) {
    labels += ",tag=";
    labels += TagName(tag);
  }
  return labels;
}

int MapAttemptError(int error, const CancelToken& wait, const CancelToken& caller) {
  if (error == UV_ECANCELED && wait.cancelled() && !caller.cancelled()) return UV_ETIMEDOUT;
  return error;
}

/// Wraps the successful transport stream to publish Closing/Closed transitions.
class RouterStream final : public Stream {
 public:
  RouterStream(std::shared_ptr<Stream> inner, std::shared_ptr<ConnectionStateTracker> state,
               std::shared_ptr<metrics::MetricSink> sink, Kind kind, ConnectionTag tag)
      : inner_(std::move(inner)),
        state_(std::move(state)),
        sink_(std::move(sink)),
        labels_(LabelFor(kind, tag)) {}

  Loop* loop() const noexcept override { return inner_->loop(); }
  bool IsOpen() const noexcept override { return inner_->IsOpen(); }
  std::string LocalName() const override { return inner_->LocalName(); }
  std::string PeerName() const override { return inner_->PeerName(); }
  Endpoint local_endpoint() const override { return inner_->local_endpoint(); }
  Endpoint peer_endpoint() const override { return inner_->peer_endpoint(); }

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override {
    auto result = co_await inner_->Read(std::move(token));
    if (!result) {
      if (result.error() == UV_EOF) MarkClosed("peer eof");
    } else {
      metrics::EmitCounter(sink_.get(), "transport.bytes_read",
                           static_cast<double>(result->size()), labels_, "bytes");
    }
    co_return result;
  }

  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override {
    auto result = co_await inner_->WriteV(parts, std::move(token));
    if (result) {
      metrics::EmitCounter(sink_.get(), "transport.bytes_written",
                           static_cast<double>(*result), labels_, "bytes");
    }
    co_return result;
  }

  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override {
    auto result = co_await inner_->WriteShared(std::move(owner), slice, std::move(token));
    if (result) {
      metrics::EmitCounter(sink_.get(), "transport.bytes_written",
                           static_cast<double>(*result), labels_, "bytes");
    }
    co_return result;
  }

  std::size_t WriteQueueSize() const noexcept override { return inner_->WriteQueueSize(); }
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override {
    co_return co_await inner_->Drain(low, std::move(token));
  }
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override {
    inner_->SetWritePool(std::move(pool));
  }
  Task<Result<void>> Shutdown(CancelToken token = {}) override {
    auto result = co_await inner_->Shutdown(std::move(token));
    if (result) MarkClosed("local shutdown");
    co_return result;
  }
  Task<Result<void>> WaitClosed(CancelToken token = {}) override {
    auto result = co_await inner_->WaitClosed(std::move(token));
    MarkClosed("closed");
    co_return result;
  }
  void Close() noexcept override {
    MarkClosed("local close");
    inner_->Close();
  }

 private:
  void MarkClosed(const char* reason) noexcept {
    if (closed_) return;
    closed_ = true;
    (void)state_->Transition(ConnectionState::kClosing, reason);
    (void)state_->Transition(ConnectionState::kClosed, reason);
    metrics::EmitEvent(sink_.get(), "transport.closed", labels_, reason);
  }

  std::shared_ptr<Stream> inner_;
  std::shared_ptr<ConnectionStateTracker> state_;
  std::shared_ptr<metrics::MetricSink> sink_;
  std::string labels_;
  bool closed_ = false;
};

}  // namespace

struct Router::Impl {
  Loop* loop = nullptr;
  Options options;
  std::shared_ptr<ConnectionStateTracker> state;
  Stats stats;
  std::uint32_t round_robin = 0;
  BandwidthEstimator bandwidth;
  std::shared_ptr<StreamClient> client;
#if defined(UVPP_HAS_QUIC)
  std::shared_ptr<quic::Client> quic_client;
  bool quic_tried = false;
#endif
};

Router::Router(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Router::~Router() = default;

Result<std::shared_ptr<Router>> Router::Create(Loop* loop, Options options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.attempts_per_route <= 0) return Error(UV_EINVAL);
  if (options.connect_timeout.count() <= 0) return Error(UV_EINVAL);
  if (options.retry_delay.count() < 0) return Error(UV_EINVAL);
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->state = std::make_shared<ConnectionStateTracker>();
  impl->state->SetCallback(options.on_state_change);
  impl->options = std::move(options);
  return std::shared_ptr<Router>(new Router(std::move(impl)));
}

Loop* Router::loop() const noexcept { return impl_->loop; }
const Options& Router::options() const noexcept { return impl_->options; }
ConnectionState Router::state() const noexcept { return impl_->state->state(); }
const Stats& Router::stats() const noexcept { return impl_->stats; }
BandwidthEstimator& Router::bandwidth() noexcept { return impl_->bandwidth; }

Task<Result<DialResult>> Router::Dial(Endpoint target, CancelToken token) {
  if (!target.valid()) co_return Error(UV_EINVAL);
  std::vector<Route> routes;
  if (!impl_->options.routes.empty()) {
    routes = impl_->options.routes;
  } else {
    routes.reserve(impl_->options.order.size());
    for (Kind kind : impl_->options.order) routes.push_back(Route{kind, target});
  }
  co_return co_await Dial(std::move(routes), std::move(token));
}

Task<Result<DialResult>> Router::Dial(std::vector<Route> routes, CancelToken token) {
  auto& impl = *impl_;
  if (routes.empty()) co_return Error(UV_EINVAL);
  if (impl.state->state() == ConnectionState::kClosed ||
      impl.state->state() == ConnectionState::kFailed) {
    impl.state->Reset();
  }
  (void)impl.state->Transition(ConnectionState::kConnecting,
                               "dial " + routes.front().endpoint.ToString());
  DialResult result;
  int last_error = UV_ECONNREFUSED;
  bool tried_fallback = false;
  for (std::size_t route_index = 0; route_index < routes.size(); ++route_index) {
    const Route& route = routes[route_index];
    if (!route.endpoint.valid()) {
      last_error = UV_EINVAL;
      result.trail += result.trail.empty() ? "" : ",";
      result.trail += std::string(KindName(route.kind)) + ":invalid";
      if (!impl.options.fallback) break;
      continue;
    }
    for (int attempt = 1; attempt <= impl.options.attempts_per_route; ++attempt) {
      if (token.cancelled()) {
        impl.state->Transition(ConnectionState::kFailed, "cancelled");
        co_return Error(UV_ECANCELED);
      }
      ++result.attempts;
      ++impl.stats.attempts;
      metrics::EmitCounter(impl.options.sink.get(), "transport.dial.attempts", 1.0,
                           LabelFor(route.kind, impl.options.tag), "count");
      Deadline deadline(impl.loop, impl.options.connect_timeout, token);
      CancelToken wait = deadline.Token();
      std::shared_ptr<Stream> stream;
      int error = 0;

#if defined(UVPP_HAS_DNS)
      if (route.kind == Kind::kTcp || route.kind == Kind::kKcp) {
        if (!impl.client) {
          StreamClientOptions client_options;
          client_options.attempts = 1;
          client_options.dial.connect_timeout = impl.options.connect_timeout;
          auto created = StreamClient::Create(impl.loop, client_options);
          if (!created) {
            error = created.error();
          } else {
            impl.client = *created;
          }
        }
      }
#endif
      if (error == 0) {
        if (route.kind == Kind::kTcp) {
#if defined(UVPP_HAS_DNS)
          auto dialed = co_await impl.client->DialEndpoint(route.endpoint, wait);
          if (dialed) {
            stream = dialed->stream;
          } else {
            error = dialed.error();
          }
#else
          int create_error = 0;
          auto tcp = Tcp::Create(impl.loop, &create_error);
          if (!tcp) {
            error = create_error != 0 ? create_error : UV_EINVAL;
          } else {
            auto connected = co_await ConnectTo(tcp.get(), route.endpoint, wait);
            if (connected) {
              stream = TcpStream::Create(tcp);
            } else {
              error = connected.error();
            }
          }
#endif
        } else if (route.kind == Kind::kKcp) {
#if defined(UVPP_HAS_DNS)
          KcpOptions kcp_options;
          kcp_options.conv = impl.options.kcp_conv;
          SocketOptions socket_options;
          auto dialed = co_await impl.client->DialKcp(route.endpoint, kcp_options,
                                                      socket_options, wait);
          if (dialed) {
            stream = *dialed;
          } else {
            error = dialed.error();
          }
#else
          error = UV_ENOTSUP;
#endif
        } else if (route.kind == Kind::kQuic) {
#if defined(UVPP_HAS_QUIC)
          if (!impl.quic_client && !impl.quic_tried) {
            impl.quic_tried = true;
            quic::Options qoptions;
            qoptions.alpn = impl.options.quic_alpn;
            qoptions.ca_file = impl.options.quic_ca_file;
            qoptions.verify_peer = impl.options.quic_verify_peer;
            qoptions.allow_plaintext = impl.options.quic_allow_plaintext;
            qoptions.handshake_timeout_ms =
                static_cast<std::uint32_t>(impl.options.connect_timeout.count());
            auto created = quic::Client::Create(impl.loop, std::move(qoptions));
            if (created) {
              impl.quic_client = *created;
            } else {
              error = created.error();
            }
          }
          if (error == 0 && impl.quic_client) {
            auto dialed = co_await impl.quic_client->DialEndpoint(route.endpoint, wait);
            if (dialed) {
              stream = *dialed;
            } else {
              error = dialed.error();
            }
          } else if (error == 0) {
            error = UV_ENOTSUP;
          }
#else
          error = UV_ENOTSUP;
#endif
        } else {
          error = UV_EINVAL;
        }
      }

      if (stream) {
        ConnectionContext context;
        context.role = ConnectionRole::kDialed;
        context.tag = impl.options.tag;
        context.priority = impl.options.priority;
        context.transport = route.kind;
        context.tenant = impl.options.tenant;
        context.remote = Address::FromEndpoint(route.endpoint);
        if (stream->local_endpoint().valid()) {
          context.local = Address::FromEndpoint(stream->local_endpoint());
        }
        result.context = context;
        result.stream = std::make_shared<RouterStream>(stream, impl.state, impl.options.sink,
                                                       route.kind, context.tag);
        result.kind = route.kind;
        result.remote = route.endpoint;
        result.trail += result.trail.empty() ? "" : ",";
        result.trail += std::string(KindName(route.kind)) + ":ok";
        ++impl.stats.successes;
        if (tried_fallback) ++impl.stats.fallbacks;
        impl.state->Transition(ConnectionState::kConnected, result.trail);
        metrics::EmitCounter(impl.options.sink.get(), "transport.dial.success", 1.0,
                             LabelFor(route.kind, impl.options.tag), "count");
        co_return result;
      }

      error = MapAttemptError(error, wait, token);
      last_error = error;
      result.trail += result.trail.empty() ? "" : ",";
      result.trail += std::string(KindName(route.kind)) + ":" + StrError(error);
      if (error == UV_ECANCELED) {
        impl.state->Transition(ConnectionState::kFailed, "cancelled");
        co_return Error(UV_ECANCELED);
      }
      if (attempt < impl.options.attempts_per_route && impl.options.retry_delay.count() > 0) {
        auto slept = co_await SleepFor(impl.options.retry_delay, token);
        if (!slept) {
          impl.state->Transition(ConnectionState::kFailed, "cancelled");
          co_return Error(token.cancelled() ? UV_ECANCELED : slept.error());
        }
      }
    }
    ++impl.stats.failures;
    metrics::EmitCounter(impl.options.sink.get(), "transport.dial.failures", 1.0,
                         LabelFor(route.kind, impl.options.tag), "count");
    if (!impl.options.fallback) break;
    if (route_index + 1 < routes.size()) {
      tried_fallback = true;
      impl.state->Transition(ConnectionState::kDegraded,
                             std::string("fallback after ") + KindName(route.kind));
    }
  }
  impl.state->Transition(ConnectionState::kFailed, StrError(last_error));
  co_return Error(last_error);
}

}  // namespace transport
}  // namespace uvpp
