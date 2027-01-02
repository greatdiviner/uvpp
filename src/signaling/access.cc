// uvpp - Access connection plane implementation (PLAN-SIGNALING §14 L2).
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/access.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/go.h>
#include <uvpp/observability/log.h>
#include <uvpp/core/timer.h>
#include <uvpp/transport/stream_server.h>
#include <uvpp/transport/tls.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#if UVPP_HAS_HTTP && \
    UVPP_HAS_TRANSPORT_ADAPTERS
#include <uvpp/transport/stream_adapter.h>
#include <uvpp/web/http_server.h>
#include <uvpp/web/websocket.h>
#define UVPP_ACCESS_HAS_WSS 1
#else
#define UVPP_ACCESS_HAS_WSS 0
#endif

namespace uvpp {
namespace signaling {
namespace detail {

// 运输层名字（日志字段 `network.transport` 的取值），避免每处 switch 各写一份。
inline std::string_view TransportName(wire::TransportType transport) noexcept {
  switch (transport) {
    case wire::TransportType::kTlsTcp: return "tls_tcp";
    case wire::TransportType::kQuic: return "quic";
    case wire::TransportType::kWss: return "wss";
    default: return "unspecified";
  }
}

struct AccessCounters {
  std::atomic<std::uint64_t> accepted{0};
  std::atomic<std::uint64_t> active{0};
  std::atomic<std::uint64_t> closed{0};
  std::atomic<std::uint64_t> tls_tcp_accepted{0};
  std::atomic<std::uint64_t> quic_accepted{0};
  std::atomic<std::uint64_t> wss_accepted{0};
  std::atomic<std::uint64_t> frames_in{0};
  std::atomic<std::uint64_t> frames_out{0};
  std::atomic<std::uint64_t> bytes_in{0};
  std::atomic<std::uint64_t> bytes_out{0};
  std::atomic<std::uint64_t> heartbeats_in{0};
  std::atomic<std::uint64_t> heartbeats_out{0};
  std::atomic<std::uint64_t> heartbeat_timeouts{0};
  std::atomic<std::uint64_t> protocol_errors{0};
  std::atomic<std::uint64_t> version_errors{0};
  std::atomic<std::uint64_t> rate_limited{0};
  std::atomic<std::uint64_t> unhandled_packets{0};
  std::atomic<std::uint64_t> queue_dropped_oldest{0};
  std::atomic<std::uint64_t> queue_dropped_new{0};
  std::atomic<std::uint64_t> queue_rejected{0};
  std::atomic<std::uint64_t> slow_consumer_events{0};
  std::atomic<std::uint64_t> max_send_queue_depth{0};
  std::atomic<std::uint64_t> max_send_queue_bytes{0};
  std::atomic<std::uint64_t> over_capacity_rejected{0};
  std::atomic<std::uint64_t> tls_handshake_failed{0};
  std::atomic<std::uint64_t> wss_upgrade_failed{0};
};

inline void Bump(std::atomic<std::uint64_t>& counter, std::uint64_t delta = 1) noexcept {
  if (delta != 0) counter.fetch_add(delta, std::memory_order_relaxed);
}

inline void BumpMax(std::atomic<std::uint64_t>& counter, std::uint64_t value) noexcept {
  std::uint64_t current = counter.load(std::memory_order_relaxed);
  while (value > current &&
         !counter.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
  }
}

}  // namespace detail

// ---------------------------------------------------------------------------
// SendQueue
// ---------------------------------------------------------------------------

SendQueue::SendQueue(SendQueueLimits limits) : limits_(limits) {}

SendQueue::~SendQueue() = default;

bool SendQueue::WouldOverHighWater(std::size_t count, std::size_t bytes) const noexcept {
  return count > limits_.high_water_count || bytes > limits_.high_water_bytes;
}

bool SendQueue::WouldOverHardWater(std::size_t count, std::size_t bytes) const noexcept {
  return count > limits_.hard_water_count || bytes > limits_.hard_water_bytes;
}

bool SendQueue::over_high_water() const noexcept {
  return WouldOverHighWater(entries_.size(), bytes_);
}

void SendQueue::RefreshSlowConsumer() {
  if (slow_consumer_) {
    if (!over_high_water() && entries_.size() <= limits_.high_water_count / 2 &&
        bytes_ <= limits_.high_water_bytes / 2) {
      slow_consumer_ = false;
    }
  }
}

SendQueuePushResult SendQueue::Push(std::string frame, bool droppable) {
  SendQueuePushResult result;
  if (frame.empty()) {
    ++rejected_;
    result.disposition = SendQueueDisposition::kRejected;
    result.slow_consumer = slow_consumer_;
    return result;
  }

  const bool was_slow = slow_consumer_;
  std::size_t tentative_count = entries_.size() + 1;
  std::size_t tentative_bytes = bytes_ + frame.size();

  // 先丢最旧的可丢弃帧，直到不超「加入这一帧后的高水位」或没有候选。
  while (WouldOverHighWater(tentative_count, tentative_bytes)) {
    auto victim = entries_.end();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->droppable) {
        victim = it;
        break;
      }
    }
    if (victim == entries_.end()) break;
    bytes_ -= victim->bytes.size();
    entries_.erase(victim);
    --tentative_count;
    tentative_bytes = bytes_ + frame.size();
    ++dropped_oldest_;
    ++result.dropped_oldest;
  }

  const bool exceeds_high = WouldOverHighWater(entries_.size() + 1, bytes_ + frame.size());
  if (exceeds_high) {
    if (droppable) {
      ++dropped_new_;
      result.disposition = SendQueueDisposition::kDroppedNew;
      result.slow_consumer = slow_consumer_;
      return result;
    }
    if (WouldOverHardWater(entries_.size() + 1, bytes_ + frame.size())) {
      ++rejected_;
      result.disposition = SendQueueDisposition::kRejected;
      result.slow_consumer = slow_consumer_;
      return result;
    }
  }

  Entry entry;
  entry.bytes = std::move(frame);
  entry.droppable = droppable;
  bytes_ += entry.bytes.size();
  entries_.push_back(std::move(entry));
  ++accepted_;

  if (exceeds_high || result.dropped_oldest != 0) slow_consumer_ = true;
  result.disposition = result.dropped_oldest != 0 ? SendQueueDisposition::kAcceptedWithDrop
                                                  : SendQueueDisposition::kAccepted;
  result.slow_consumer = slow_consumer_;
  result.entered_slow_consumer = !was_slow && slow_consumer_;
  return result;
}

bool SendQueue::Pop(std::string* out) {
  if (entries_.empty()) return false;
  const std::size_t front_bytes = entries_.front().bytes.size();
  if (out != nullptr) *out = std::move(entries_.front().bytes);
  bytes_ -= front_bytes;
  entries_.pop_front();
  RefreshSlowConsumer();
  return true;
}

void SendQueue::Clear() {
  entries_.clear();
  bytes_ = 0;
  slow_consumer_ = false;
}

SendQueueStats SendQueue::stats() const {
  SendQueueStats s;
  s.accepted = accepted_;
  s.dropped_oldest = dropped_oldest_;
  s.dropped_new = dropped_new_;
  s.rejected = rejected_;
  s.count = entries_.size();
  s.bytes = bytes_;
  s.over_high_water = over_high_water();
  s.slow_consumer = slow_consumer_;
  return s;
}

// ---------------------------------------------------------------------------
// AccessConnection
// ---------------------------------------------------------------------------

struct AccessConnection::Impl {
  Loop* loop = nullptr;
  std::uint64_t id = 0;
  wire::TransportType transport = wire::TransportType::kUnspecified;
  std::shared_ptr<Stream> stream;
  AccessOptions options;
  std::shared_ptr<detail::AccessCounters> counters;
  std::shared_ptr<LocalConnectionTable> table;
  AccessPacketHandler handler;
  SendQueue queue;
  Event wake;
  Event writer_done;
  std::atomic<bool> open{true};
  std::atomic<bool> flush_close{false};
  std::string peer_id;
  std::uint64_t session_id = 0;
  std::uint64_t last_activity_ns = 0;
  std::uint64_t next_packet_id = 1;
  double tokens = 0.0;
  std::uint64_t tokens_updated_ns = 0;
  std::uint32_t last_retry_after_ms = 0;

  explicit Impl(SendQueueLimits limits) : queue(limits) {}

  void CloseNow() {
    if (!open.exchange(false, std::memory_order_acq_rel)) return;
    flush_close.store(false, std::memory_order_release);
    queue.Clear();
    if (stream) stream->Close();
    wake.Set();
  }

  void RequestFlushClose() {
    if (!open.load(std::memory_order_acquire)) return;
    flush_close.store(true, std::memory_order_release);
    wake.Set();
  }

  void ApplyPushResult(const SendQueuePushResult& push) {
    detail::Bump(counters->queue_dropped_oldest, push.dropped_oldest);
    if (push.entered_slow_consumer) detail::Bump(counters->slow_consumer_events);
    if (push.disposition == SendQueueDisposition::kDroppedNew) {
      detail::Bump(counters->queue_dropped_new);
    }
    if (push.disposition == SendQueueDisposition::kRejected) {
      detail::Bump(counters->queue_rejected);
    }
    detail::BumpMax(counters->max_send_queue_depth, queue.size());
    detail::BumpMax(counters->max_send_queue_bytes, queue.bytes());
  }

  bool AllowInbound(std::uint64_t now_ns) {
    const double rate = options.rate_limit.rate_per_second;
    if (rate <= 0.0) return true;
    double burst = options.rate_limit.burst;
    if (!(burst >= 1.0)) burst = 1.0;
    if (tokens_updated_ns == 0) {
      tokens = burst;
      tokens_updated_ns = now_ns;
    } else if (now_ns > tokens_updated_ns) {
      const double elapsed = static_cast<double>(now_ns - tokens_updated_ns) / 1e9;
      tokens = std::min(burst, tokens + elapsed * rate);
      tokens_updated_ns = now_ns;
    }
    if (tokens >= 1.0) {
      tokens -= 1.0;
      return true;
    }
    double wait_ms = (1.0 - tokens) / rate * 1000.0;
    if (!(wait_ms >= 1.0)) wait_ms = 1.0;
    if (wait_ms > 60000.0) wait_ms = 60000.0;
    last_retry_after_ms = static_cast<std::uint32_t>(std::ceil(wait_ms));
    return false;
  }
};

AccessConnection::AccessConnection(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

AccessConnection::~AccessConnection() = default;

std::uint64_t AccessConnection::id() const noexcept { return impl_ ? impl_->id : 0; }
wire::TransportType AccessConnection::transport() const noexcept {
  return impl_ ? impl_->transport : wire::TransportType::kUnspecified;
}
Endpoint AccessConnection::peer_endpoint() const {
  return impl_ && impl_->stream ? impl_->stream->peer_endpoint() : Endpoint{};
}
std::string AccessConnection::peer_name() const {
  return impl_ && impl_->stream ? impl_->stream->PeerName() : std::string{};
}
const std::string& AccessConnection::peer_id() const noexcept {
  static const std::string kEmpty;
  return impl_ ? impl_->peer_id : kEmpty;
}
std::uint64_t AccessConnection::session_id() const noexcept {
  return impl_ ? impl_->session_id : 0;
}
void AccessConnection::BindIdentity(std::string peer_id, std::uint64_t session_id) {
  if (!impl_) return;
  impl_->peer_id = std::move(peer_id);
  impl_->session_id = session_id;
}
std::uint64_t AccessConnection::last_activity_ms() const noexcept {
  return impl_ ? impl_->last_activity_ns / 1'000'000ULL : 0;
}
bool AccessConnection::open() const noexcept {
  return impl_ && impl_->open.load(std::memory_order_acquire);
}
std::size_t AccessConnection::send_queue_depth() const noexcept {
  return impl_ ? impl_->queue.size() : 0;
}
std::size_t AccessConnection::send_queue_bytes() const noexcept {
  return impl_ ? impl_->queue.bytes() : 0;
}
SendQueueStats AccessConnection::send_queue_stats() const {
  return impl_ ? impl_->queue.stats() : SendQueueStats{};
}
std::uint64_t AccessConnection::LastActivityNanos() const noexcept {
  return impl_ ? impl_->last_activity_ns : 0;
}

Result<void> AccessConnection::SendPacket(const wire::Packet& packet, bool droppable) {
  if (!impl_) return Error(UV_EINVAL);
  Impl& d = *impl_;
  if (!d.open.load(std::memory_order_acquire) || d.flush_close.load(std::memory_order_acquire)) {
    return Error(UV_EPIPE);
  }
  auto encoded = wire::EncodeFramedPacket(d.transport, packet, d.options.max_frame_bytes);
  if (!encoded) return Error(encoded.error());
  auto push = d.queue.Push(std::move(*encoded), droppable);
  d.ApplyPushResult(push);
  if (push.disposition == SendQueueDisposition::kDroppedNew) return Error(UV_EAGAIN);
  if (push.disposition == SendQueueDisposition::kRejected) return Error(UV_ENOSPC);
  d.wake.Set();
  return Result<void>{};
}

Result<void> AccessConnection::SendError(wire::ErrorCode code, std::string_view message,
                                         std::string_view request_id, bool retryable,
                                         std::uint32_t retry_after_ms) {
  if (!impl_) return Error(UV_EINVAL);
  wire::Error error;
  error.code = static_cast<std::uint32_t>(code);
  error.message.assign(message.data(), message.size());
  error.request_id.assign(request_id.data(), request_id.size());
  error.retryable = retryable;
  error.retry_after_ms = retry_after_ms;
  auto payload = wire::EncodeError(error);
  if (!payload) return Error(payload.error());

  wire::Packet packet;
  packet.header.version = wire::kProtocolVersion;
  packet.header.type = wire::PacketType::kError;
  packet.header.packet_id = impl_->next_packet_id++;
  packet.header.request_id.assign(request_id.data(), request_id.size());
  packet.header.payload_encoding = wire::kPayloadProtobuf;
  packet.header.timestamp_ms = static_cast<std::uint64_t>(std::max<std::int64_t>(0, UnixMillis()));
  packet.payload = std::move(*payload);
  return SendPacket(packet, /*droppable=*/false);
}

void AccessConnection::Close() {
  if (impl_) impl_->CloseNow();
}

void AccessConnection::CloseAfterFlush() {
  if (impl_) impl_->RequestFlushClose();
}

void AccessConnection::RequestFlushClose() {
  if (impl_) impl_->RequestFlushClose();
}

void AccessConnection::StartWriter() {
  if (!impl_ || !impl_->loop) return;
  UVPP_GO(impl_->loop, shared_from_this()->RunWriter());
}

Task<void> AccessConnection::WaitWriterDone(CancelToken token) {
  if (!impl_) co_return;
  co_await impl_->writer_done.Wait(token);
  co_return;
}

Task<void> AccessConnection::RunWriter() {
  auto self = shared_from_this();
  Impl& d = *impl_;
  for (;;) {
    if (!d.open.load(std::memory_order_acquire)) break;
    std::string frame;
    if (d.queue.Pop(&frame)) {
      auto wrote = co_await d.stream->Write(frame);
      if (!wrote) {
        d.CloseNow();
        break;
      }
      detail::Bump(d.counters->frames_out);
      detail::Bump(d.counters->bytes_out, frame.size());
      continue;
    }
    if (d.flush_close.load(std::memory_order_acquire)) {
      d.CloseNow();
      break;
    }
    d.wake.Reset();
    if (!d.queue.empty() || !d.open.load(std::memory_order_acquire) ||
        d.flush_close.load(std::memory_order_acquire)) {
      continue;
    }
    auto woke = co_await d.wake.Wait();
    (void)woke;
  }
  d.writer_done.Set();
  co_return;
}

Task<void> AccessConnection::RunReader() {
  auto self = shared_from_this();
  Impl& d = *impl_;
  wire::FrameDecoder decoder(d.transport, d.options.max_frame_bytes);

  auto handle_heartbeat = [&](const wire::Packet& request) {
    detail::Bump(d.counters->heartbeats_in);
    wire::HeartbeatResponse response;
    response.server_time_ms = static_cast<std::uint64_t>(std::max<std::int64_t>(0, UnixMillis()));
    const std::int64_t interval_ms = d.options.heartbeat_interval.count();
    response.heartbeat_interval_sec = interval_ms <= 0
                                          ? 0u
                                          : static_cast<std::uint32_t>(
                                                std::max<std::int64_t>(1, (interval_ms + 999) / 1000));
    auto payload = wire::EncodeHeartbeatResponse(response);
    if (!payload) {
      detail::Bump(d.counters->protocol_errors);
      return;
    }
    wire::Packet reply;
    reply.header.version = wire::kProtocolVersion;
    reply.header.type = wire::PacketType::kHeartbeatResponse;
    reply.header.packet_id = d.next_packet_id++;
    reply.header.session_id = request.header.session_id;
    reply.header.request_id = request.header.request_id;
    reply.header.trace_id = request.header.trace_id;
    reply.header.payload_encoding = wire::kPayloadProtobuf;
    reply.header.timestamp_ms = response.server_time_ms;
    reply.payload = std::move(*payload);
    if (self->SendPacket(reply, /*droppable=*/false)) {
      detail::Bump(d.counters->heartbeats_out);
    }
  };

  for (;;) {
    if (!d.open.load(std::memory_order_acquire) ||
        d.flush_close.load(std::memory_order_acquire)) {
      break;
    }
    auto chunk = co_await d.stream->ReadBorrowed();
    if (!chunk) break;
    if (chunk->empty()) continue;

    const std::uint64_t now_ns = MonotonicNanos();
    d.last_activity_ns = now_ns;
    detail::Bump(d.counters->bytes_in, chunk->size());

    auto appended = decoder.Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(chunk->data()), chunk->size()));
    if (!appended) {
      detail::Bump(d.counters->protocol_errors);
      break;
    }

    bool stop_reading = false;
    for (;;) {
      auto next = decoder.Next();
      if (!next) {
        detail::Bump(d.counters->protocol_errors);
        stop_reading = true;
        break;
      }
      if (!next->has_value()) break;
      std::string frame = std::move(**next);
      detail::Bump(d.counters->frames_in);

      auto packet = wire::DecodePacket(frame);
      if (!packet) {
        detail::Bump(d.counters->protocol_errors);
        stop_reading = true;
        break;
      }

      if (wire::CheckPacketVersion(packet->header) != 0) {
        detail::Bump(d.counters->version_errors);
        (void)self->SendError(wire::ErrorCode::kProtocolVersionUnsupported,
                              "unsupported signaling protocol version",
                              packet->header.request_id);
        self->RequestFlushClose();
        stop_reading = true;
        break;
      }

      const std::uint64_t frame_now_ns = MonotonicNanos();
      d.last_activity_ns = frame_now_ns;
      if (!d.AllowInbound(frame_now_ns)) {
        detail::Bump(d.counters->rate_limited);
        (void)self->SendError(wire::ErrorCode::kRateLimited, "rate limited",
                              packet->header.request_id, /*retryable=*/true,
                              d.last_retry_after_ms);
        continue;
      }

      if (packet->header.type == wire::PacketType::kHeartbeatRequest &&
          d.options.local_heartbeat) {
        handle_heartbeat(*packet);
        continue;
      }

      if (d.handler) {
        co_await d.handler(self, std::move(*packet));
        if (!d.open.load(std::memory_order_acquire) ||
            d.flush_close.load(std::memory_order_acquire)) {
          stop_reading = true;
          break;
        }
      } else {
        detail::Bump(d.counters->unhandled_packets);
      }
    }
    if (stop_reading) break;
  }
  co_return;
}

// ---------------------------------------------------------------------------
// LocalConnectionTable
// ---------------------------------------------------------------------------

LocalConnectionTable::LocalConnectionTable() = default;
LocalConnectionTable::~LocalConnectionTable() = default;

bool LocalConnectionTable::Add(std::shared_ptr<AccessConnection> connection) {
  if (!connection || connection->id() == 0) return false;
  auto inserted = entries_.emplace(connection->id(), std::move(connection));
  return inserted.second;
}

bool LocalConnectionTable::Remove(std::uint64_t connection_id) {
  return entries_.erase(connection_id) != 0;
}

std::shared_ptr<AccessConnection> LocalConnectionTable::Find(std::uint64_t connection_id) const {
  auto it = entries_.find(connection_id);
  return it == entries_.end() ? nullptr : it->second;
}

std::shared_ptr<AccessConnection> LocalConnectionTable::FindByPeer(
    std::string_view peer_id) const {
  if (peer_id.empty()) return nullptr;
  for (const auto& entry : entries_) {
    if (entry.second && entry.second->peer_id() == peer_id) return entry.second;
  }
  return nullptr;
}

std::size_t LocalConnectionTable::count(wire::TransportType transport) const noexcept {
  std::size_t n = 0;
  for (const auto& entry : entries_) {
    if (entry.second && entry.second->transport() == transport) ++n;
  }
  return n;
}

std::vector<std::shared_ptr<AccessConnection>> LocalConnectionTable::Snapshot() const {
  std::vector<std::shared_ptr<AccessConnection>> out;
  out.reserve(entries_.size());
  for (const auto& entry : entries_) {
    if (entry.second) out.push_back(entry.second);
  }
  return out;
}

void LocalConnectionTable::Clear() { entries_.clear(); }

// ---------------------------------------------------------------------------
// AccessServerImpl
// ---------------------------------------------------------------------------

namespace detail {

struct AccessServerImpl : public std::enable_shared_from_this<AccessServerImpl> {
  Loop* loop = nullptr;
  AccessOptions options;
  AccessPacketHandler handler;
  std::shared_ptr<AccessCounters> counters;
  std::shared_ptr<LocalConnectionTable> table;
  std::shared_ptr<Timer> heartbeat_timer;
  Event stop_event;
  Event active_zero;
  std::shared_ptr<StreamServer> tls_server;
#if UVPP_ACCESS_HAS_WSS
  std::shared_ptr<http::Server> wss_server;
#endif
  std::atomic<bool> serving{false};
  std::atomic<bool> stopping{false};
  std::uint64_t next_connection_id = 1;
  bool active_zero_initially_set = false;

  AccessServerImpl(Loop* loop_in, AccessOptions options_in, AccessPacketHandler handler_in)
      : loop(loop_in),
        options(std::move(options_in)),
        handler(std::move(handler_in)),
        counters(std::make_shared<AccessCounters>()),
        table(std::make_shared<LocalConnectionTable>()) {}

  ~AccessServerImpl() {
    if (heartbeat_timer) heartbeat_timer->Stop();
    if (tls_server) tls_server->Close();
#if UVPP_ACCESS_HAS_WSS
    if (wss_server) wss_server->Close();
#endif
  }

  std::chrono::milliseconds EffectiveCheckInterval() const {
    if (options.heartbeat_check_interval.count() > 0) return options.heartbeat_check_interval;
    const auto timeout = options.heartbeat_timeout;
    if (timeout.count() <= 0) return std::chrono::milliseconds{1000};
    auto interval = timeout / 4;
    if (interval.count() < 10) interval = std::chrono::milliseconds{10};
    if (interval.count() > 1000) interval = std::chrono::milliseconds{1000};
    return interval;
  }

  void CheckHeartbeats() {
    if (options.heartbeat_timeout.count() <= 0) return;
    const std::uint64_t now = MonotonicNanos();
    const std::uint64_t timeout_ns =
        static_cast<std::uint64_t>(options.heartbeat_timeout.count()) * 1'000'000ULL;
    for (const auto& conn : table->Snapshot()) {
      if (!conn || !conn->open()) continue;
      const std::uint64_t last = conn->LastActivityNanos();
      if (now >= last && now - last >= timeout_ns) {
        Bump(counters->heartbeat_timeouts);
        conn->Close();
      }
    }
  }

  Result<void> Init() {
    int timer_error = 0;
    heartbeat_timer = Timer::Create(loop, &timer_error);
    if (!heartbeat_timer) return Error(timer_error != 0 ? timer_error : UV_EIO);
    const auto interval = EffectiveCheckInterval();
    std::weak_ptr<AccessServerImpl> weak = shared_from_this();
    int started = heartbeat_timer->Start(interval, interval, [weak]() {
      if (auto self = weak.lock()) self->CheckHeartbeats();
    });
    if (started != 0) return Error(started);
    active_zero.Set();
    active_zero_initially_set = true;

    if (options.tls_tcp_bind.has_value()) {
      if (!options.tls_tcp_bind->valid()) return Error(UV_EINVAL);
      if (!options.tls) return Error(UV_EINVAL);
#if UVPP_HAS_TLS
      StreamServerOptions server_options;
      server_options.max_connections = options.max_connections;
      server_options.shutdown_grace = options.shutdown_grace;
      auto created = StreamServer::Listen(
          loop, *options.tls_tcp_bind,
          [weak](std::shared_ptr<Stream> raw) -> Task<void> {
            auto self = weak.lock();
            if (!self) {
              if (raw) raw->Close();
              co_return;
            }
            co_await self->HandleTlsTcp(std::move(raw));
          },
          server_options);
      if (!created) return Error(created.error());
      tls_server = *created;
#else
      return Error(UV_ENOTSUP);
#endif
    }

#if UVPP_ACCESS_HAS_WSS
    if (options.wss_bind.has_value()) {
      if (!options.wss_bind->valid()) return Error(UV_EINVAL);
      if (options.wss_path.empty() || options.wss_path.front() != '/') return Error(UV_EINVAL);
      if (options.wss_subprotocol.empty()) return Error(UV_EINVAL);
      http::ServerOptions http_options;
      http_options.tls = options.wss_tls;
      http_options.shutdown_grace = options.shutdown_grace;
      http_options.websocket = true;
      http_options.websocket_options.subprotocols = {options.wss_subprotocol};
      http_options.websocket_options.allowed_origins = options.wss_allowed_origins;
      http_options.websocket_options.max_message_bytes = options.max_frame_bytes;
      std::weak_ptr<AccessCounters> weak_counters = counters;
      http_options.websocket_options.on_reject = [weak_counters](std::string_view) {
        if (auto live = weak_counters.lock()) Bump(live->wss_upgrade_failed);
      };
      auto created = http::Server::Listen(loop, *options.wss_bind, std::move(http_options));
      if (!created) return Error(created.error());
      wss_server = *created;
      std::weak_ptr<AccessServerImpl> weak_self = shared_from_this();
      wss_server->OnWebSocket(
          options.wss_path,
          [weak_self](http::RequestContext&,
                      std::shared_ptr<ws::Connection> connection) -> Task<void> {
            auto self = weak_self.lock();
            if (!self) {
              if (connection && connection->stream()) connection->stream()->Close();
              co_return;
            }
            co_await self->HandleWss(std::move(connection));
          });
    }
#else
    if (options.wss_bind.has_value()) return Error(UV_ENOTSUP);
#endif
    return Result<void>{};
  }

#if UVPP_HAS_TLS
  Task<void> HandleTlsTcp(std::shared_ptr<Stream> raw) {
    if (!raw) co_return;
    int error = 0;
    auto tls = TlsStream::Create(std::move(raw), options.tls, &error);
    if (!tls) {
      Bump(counters->tls_handshake_failed);
      co_return;
    }
    auto handshake = co_await tls->Handshake();
    if (!handshake) {
      Bump(counters->tls_handshake_failed);
      tls->Close();
      co_return;
    }
    co_await AcceptStream(wire::TransportType::kTlsTcp, std::move(tls));
  }
#endif

#if UVPP_ACCESS_HAS_WSS
  Task<void> HandleWss(std::shared_ptr<ws::Connection> connection) {
    if (!connection) co_return;
    auto adapter = transport::WsStreamAdapter::Create(std::move(connection));
    if (!adapter) {
      Bump(counters->wss_upgrade_failed);
      co_return;
    }
    co_await AcceptStream(wire::TransportType::kWss, std::move(adapter));
  }
#endif

  Task<Result<void>> AcceptStream(wire::TransportType transport, std::shared_ptr<Stream> stream) {
    // 这条协程活得很久（读循环 + 排空等待），期间要一直读 `options` / `counters` / `table`。
    // 上层若在它挂起时先销毁 server，裸 `this` 就会踩到已释放的 `options.on_closed`
    // （`std::function` 的堆存储，实测 UAF：`AcceptStream` 收尾调 `on_closed` 时炸）。
    // 握住 `self` 后，最坏情况是"谁忘了 Shutdown 就泄漏一个 impl"，而不是 UB。
    auto self = shared_from_this();
    if (!stream) co_return Error(UV_EINVAL);
    if (transport == wire::TransportType::kUnspecified) {
      stream->Close();
      co_return Error(UV_EINVAL);
    }
    if (stopping.load(std::memory_order_acquire)) {
      stream->Close();
      co_return Error(UV_ECANCELED);
    }
    if (table->size() >= options.max_connections) {
      Bump(counters->over_capacity_rejected);
      stream->Close();
      co_return Error(UV_ENOSPC);
    }

    auto conn_impl = std::make_unique<AccessConnection::Impl>(options.send_queue_limits);
    conn_impl->loop = loop;
    conn_impl->id = next_connection_id++;
    conn_impl->transport = transport;
    conn_impl->stream = stream;
    conn_impl->options = options;
    conn_impl->counters = counters;
    conn_impl->table = table;
    conn_impl->handler = handler;
    conn_impl->last_activity_ns = MonotonicNanos();
    auto conn = std::shared_ptr<AccessConnection>(new AccessConnection(std::move(conn_impl)));

    if (!table->Add(conn)) {
      stream->Close();
      co_return Error(UV_EIO);
    }
    Bump(counters->accepted);
    Bump(counters->active);
    // 连接生命周期：每连接一次（不是每包），所以放 kDebug；生产开 Info 时不会淹没在流量里。
    // 字段名沿用 OTel 语义（network.transport / server.connection.id），采集端不用做翻译层。
    if (log::Logger& lg = log::Default(); lg.Enabled(log::Level::kDebug, "signaling.conn")) {
      const log::FieldValue fields[] = {
          log::Field("server.connection.id", static_cast<std::int64_t>(conn->id())),
          log::Field("network.transport", TransportName(transport)),
          log::Field("server.active_connections",
                     static_cast<std::int64_t>(counters->active.load(std::memory_order_relaxed))),
      };
      lg.LogWithFields(log::Level::kDebug, "signaling.conn", "connection accepted", fields);
    }
    switch (transport) {
      case wire::TransportType::kTlsTcp:
        Bump(counters->tls_tcp_accepted);
        break;
      case wire::TransportType::kQuic:
        Bump(counters->quic_accepted);
        break;
      case wire::TransportType::kWss:
        Bump(counters->wss_accepted);
        break;
      default:
        break;
    }
    active_zero.Reset();

    conn->StartWriter();
    co_await conn->RunReader();

    if (conn->impl_->flush_close.load(std::memory_order_acquire)) {
      Deadline deadline(loop, std::chrono::milliseconds{1000});
      co_await conn->WaitWriterDone(deadline.Token());
    }
    conn->Close();
    {
      Deadline deadline(loop, std::chrono::milliseconds{1000});
      co_await conn->WaitWriterDone(deadline.Token());
    }

    (void)table->Remove(conn->id());
    const std::uint64_t remaining =
        counters->active.fetch_sub(1, std::memory_order_acq_rel) - 1;
    Bump(counters->closed);
    if (log::Logger& lg = log::Default(); lg.Enabled(log::Level::kDebug, "signaling.conn")) {
      const log::FieldValue fields[] = {
          log::Field("server.connection.id", static_cast<std::int64_t>(conn->id())),
          log::Field("network.transport", TransportName(transport)),
          log::Field("server.remaining_connections",
                     static_cast<std::int64_t>(remaining)),
      };
      lg.LogWithFields(log::Level::kDebug, "signaling.conn", "connection closed", fields);
    }
    // 上线/下线收尾交回上层：`sig:conn` 的按-owner 释放就是靠这里拿到 connection_id。
    if (options.on_closed) {
      options.on_closed(conn->id());
    }
    if (remaining == 0) active_zero.Set();
    co_return Result<void>{};
  }

  Task<Result<void>> Serve(CancelToken token) {
    if (serving.exchange(true, std::memory_order_acq_rel)) co_return Result<void>{};
    stop_event.Reset();
    if (tls_server) {
      UVPP_GO(loop, tls_server->Serve(token));
    }
#if UVPP_ACCESS_HAS_WSS
    if (wss_server) {
      UVPP_GO(loop, wss_server->Serve(token));
    }
#endif
    auto stopped = co_await stop_event.Wait(token);
    serving.store(false, std::memory_order_release);
    if (!stopped) co_return Error(stopped.error());
    co_return Result<void>{};
  }

  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace) {
    const std::uint64_t active_before = counters->active.load(std::memory_order_acquire);
    stopping.store(true, std::memory_order_release);
    if (tls_server) tls_server->Close();
#if UVPP_ACCESS_HAS_WSS
    if (wss_server) wss_server->Close();
#endif
    for (const auto& conn : table->Snapshot()) {
      if (conn) conn->Close();
    }
    const auto effective = grace.count() < 0 ? options.shutdown_grace : grace;
    if (active_before > 0 && effective.count() > 0) {
      Deadline deadline(loop, effective);
      (void)co_await active_zero.Wait(deadline.Token());
    }
    std::size_t forced = 0;
    for (const auto& conn : table->Snapshot()) {
      if (!conn) continue;
      ++forced;
      conn->Close();
    }
    stopping.store(false, std::memory_order_release);
    serving.store(false, std::memory_order_release);
    stop_event.Set();
    co_return StopReport{static_cast<std::size_t>(active_before), forced};
  }

  void Close() {
    stopping.store(true, std::memory_order_release);
    if (tls_server) tls_server->Close();
#if UVPP_ACCESS_HAS_WSS
    if (wss_server) wss_server->Close();
#endif
    for (const auto& conn : table->Snapshot()) {
      if (conn) conn->Close();
    }
    serving.store(false, std::memory_order_release);
    stop_event.Set();
  }

  AccessStats SnapshotStats() const {
    AccessStats s;
    const auto& c = *counters;
    s.accepted = c.accepted.load(std::memory_order_relaxed);
    s.active = c.active.load(std::memory_order_relaxed);
    s.closed = c.closed.load(std::memory_order_relaxed);
    s.tls_tcp_accepted = c.tls_tcp_accepted.load(std::memory_order_relaxed);
    s.quic_accepted = c.quic_accepted.load(std::memory_order_relaxed);
    s.wss_accepted = c.wss_accepted.load(std::memory_order_relaxed);
    s.frames_in = c.frames_in.load(std::memory_order_relaxed);
    s.frames_out = c.frames_out.load(std::memory_order_relaxed);
    s.bytes_in = c.bytes_in.load(std::memory_order_relaxed);
    s.bytes_out = c.bytes_out.load(std::memory_order_relaxed);
    s.heartbeats_in = c.heartbeats_in.load(std::memory_order_relaxed);
    s.heartbeats_out = c.heartbeats_out.load(std::memory_order_relaxed);
    s.heartbeat_timeouts = c.heartbeat_timeouts.load(std::memory_order_relaxed);
    s.protocol_errors = c.protocol_errors.load(std::memory_order_relaxed);
    s.version_errors = c.version_errors.load(std::memory_order_relaxed);
    s.rate_limited = c.rate_limited.load(std::memory_order_relaxed);
    s.unhandled_packets = c.unhandled_packets.load(std::memory_order_relaxed);
    s.queue_dropped_oldest = c.queue_dropped_oldest.load(std::memory_order_relaxed);
    s.queue_dropped_new = c.queue_dropped_new.load(std::memory_order_relaxed);
    s.queue_rejected = c.queue_rejected.load(std::memory_order_relaxed);
    s.slow_consumer_events = c.slow_consumer_events.load(std::memory_order_relaxed);
    s.max_send_queue_depth = c.max_send_queue_depth.load(std::memory_order_relaxed);
    s.max_send_queue_bytes = c.max_send_queue_bytes.load(std::memory_order_relaxed);
    s.over_capacity_rejected = c.over_capacity_rejected.load(std::memory_order_relaxed);
    s.tls_handshake_failed = c.tls_handshake_failed.load(std::memory_order_relaxed);
    s.wss_upgrade_failed = c.wss_upgrade_failed.load(std::memory_order_relaxed);
    return s;
  }
};

}  // namespace detail

// ---------------------------------------------------------------------------
// AccessServer
// ---------------------------------------------------------------------------

AccessServer::AccessServer() = default;
AccessServer::~AccessServer() = default;

Result<std::shared_ptr<AccessServer>> AccessServer::Create(Loop* loop, AccessOptions options,
                                                           AccessPacketHandler handler) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.max_frame_bytes == 0 || options.max_frame_bytes > wire::kMaxFrameBytes) {
    return Error(UV_EINVAL);
  }
  if (options.max_connections == 0) return Error(UV_EINVAL);
  if (options.heartbeat_interval.count() < 0 || options.heartbeat_timeout.count() < 0 ||
      options.heartbeat_check_interval.count() < 0) {
    return Error(UV_EINVAL);
  }
  const SendQueueLimits& q = options.send_queue_limits;
  if (q.high_water_count == 0 || q.high_water_bytes == 0 || q.hard_water_count < q.high_water_count ||
      q.hard_water_bytes < q.high_water_bytes) {
    return Error(UV_EINVAL);
  }
  if (options.rate_limit.rate_per_second < 0.0) return Error(UV_EINVAL);
  if (options.rate_limit.rate_per_second > 0.0 && !(options.rate_limit.burst > 0.0)) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_shared<detail::AccessServerImpl>(loop, std::move(options),
                                                        std::move(handler));
  auto initialized = impl->Init();
  if (!initialized) return Error(initialized.error());
  auto server = std::shared_ptr<AccessServer>(new AccessServer());
  server->impl_ = std::move(impl);
  return server;
}

Task<Result<void>> AccessServer::Serve(CancelToken token) {
  if (!impl_) co_return Error(UV_EINVAL);
  co_return co_await impl_->Serve(std::move(token));
}

Task<Result<StopReport>> AccessServer::Shutdown(std::chrono::milliseconds grace) {
  if (!impl_) co_return Error(UV_EINVAL);
  co_return co_await impl_->Shutdown(grace);
}

void AccessServer::Close() {
  if (impl_) impl_->Close();
}

Task<Result<void>> AccessServer::AcceptStream(wire::TransportType transport,
                                               std::shared_ptr<Stream> stream) {
  if (!impl_) {
    if (stream) stream->Close();
    co_return Error(UV_EINVAL);
  }
  // 外层同样要握住 impl：`co_await` 之后 `this`（AccessServer）可能已经没了。
  auto impl = impl_;
  co_return co_await impl->AcceptStream(transport, std::move(stream));
}

Endpoint AccessServer::tls_tcp_endpoint() const {
  return impl_ && impl_->tls_server ? impl_->tls_server->local_endpoint() : Endpoint{};
}

Endpoint AccessServer::wss_endpoint() const {
#if UVPP_ACCESS_HAS_WSS
  return impl_ && impl_->wss_server ? impl_->wss_server->local_endpoint() : Endpoint{};
#else
  return Endpoint{};
#endif
}

bool AccessServer::serving() const noexcept { return impl_ && impl_->serving.load(); }

std::size_t AccessServer::connection_count() const noexcept {
  return impl_ ? static_cast<std::size_t>(impl_->counters->active.load(std::memory_order_relaxed))
               : 0;
}

const LocalConnectionTable& AccessServer::connections() const noexcept {
  static const LocalConnectionTable kEmpty;
  return impl_ ? *impl_->table : kEmpty;
}

AccessStats AccessServer::stats() const {
  return impl_ ? impl_->SnapshotStats() : AccessStats{};
}

const AccessOptions& AccessServer::options() const noexcept {
  static const AccessOptions kEmpty;
  return impl_ ? impl_->options : kEmpty;
}

Loop* AccessServer::loop() const noexcept { return impl_ ? impl_->loop : nullptr; }

}  // namespace signaling
}  // namespace uvpp
