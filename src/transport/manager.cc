// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/manager.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/loop.h>
#include <uvpp/observability/metrics.h>
#include <uvpp/core/timer.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace transport {
namespace {

std::uint64_t SplitMix64(std::uint64_t x) noexcept {
  x += 0x9e3779b97f4a7c15ull;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

std::size_t TagIndex(ConnectionTag tag) noexcept {
  const auto raw = static_cast<std::size_t>(tag);
  return raw < 4 ? raw : 0;
}

// ManagedStream records activity with the manager and delegates every byte to
// the raw transport. It is the only wrapper the manager adds, so business code
// still sees the plain Stream interface.
class ManagedStream final : public Stream {
 public:
  static std::shared_ptr<ManagedStream> Create(std::shared_ptr<Stream> inner,
                                               std::weak_ptr<ConnectionManager> manager,
                                               ConnectionId id) {
    return std::shared_ptr<ManagedStream>(
        new ManagedStream(std::move(inner), std::move(manager), id));
  }

  Loop* loop() const noexcept override { return inner_->loop(); }
  bool IsOpen() const noexcept override { return inner_->IsOpen(); }
  std::string LocalName() const override { return inner_->LocalName(); }
  std::string PeerName() const override { return inner_->PeerName(); }
  Endpoint local_endpoint() const override { return inner_->local_endpoint(); }
  Endpoint peer_endpoint() const override { return inner_->peer_endpoint(); }

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override {
    auto result = co_await inner_->Read(std::move(token));
    if (result) {
      if (auto manager = manager_.lock()) manager->RecordRead(id_, result->size());
    }
    co_return result;
  }

  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override {
    auto result = co_await inner_->WriteV(parts, std::move(token));
    if (result) {
      if (auto manager = manager_.lock()) manager->RecordWrite(id_, *result);
    }
    co_return result;
  }

  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override {
    auto result = co_await inner_->WriteShared(std::move(owner), slice, std::move(token));
    if (result) {
      if (auto manager = manager_.lock()) manager->RecordWrite(id_, *result);
    }
    co_return result;
  }

  std::size_t WriteQueueSize() const noexcept override { return inner_->WriteQueueSize(); }

  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override {
    return inner_->Drain(low, std::move(token));
  }

  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override {
    inner_->SetWritePool(std::move(pool));
  }

  Task<Result<void>> Shutdown(CancelToken token = {}) override {
    return inner_->Shutdown(std::move(token));
  }

  Task<Result<void>> WaitClosed(CancelToken token = {}) override {
    return inner_->WaitClosed(std::move(token));
  }

  void Close() noexcept override { inner_->Close(); }

  void SetWriteHighWatermark(std::size_t bytes) noexcept {
    Stream::SetWriteHighWatermark(bytes);
    inner_->SetWriteHighWatermark(bytes);
  }
  std::size_t WriteHighWatermark() const noexcept { return inner_->WriteHighWatermark(); }

 private:
  ManagedStream(std::shared_ptr<Stream> inner, std::weak_ptr<ConnectionManager> manager,
                ConnectionId id)
      : inner_(std::move(inner)), manager_(std::move(manager)), id_(id) {}

  std::shared_ptr<Stream> inner_;
  std::weak_ptr<ConnectionManager> manager_;
  ConnectionId id_ = 0;
};

const char* DisconnectReason(int reason) noexcept {
  if (reason == 0) return "closed";
  if (reason == UV_ECANCELED) return "cancelled";
  if (reason == UV_ETIMEDOUT) return "idle-timeout";
  return "error";
}

}  // namespace

std::chrono::milliseconds ReconnectPolicy::Delay(std::uint32_t attempt) const noexcept {
  const double unit = static_cast<double>(SplitMix64(seed ^ (static_cast<std::uint64_t>(attempt) +
                                                              0x9e3779b97f4a7c15ull)) >>
                                          11) *
                      0x1.0p-53;
  return Delay(attempt, unit);
}

std::chrono::milliseconds ReconnectPolicy::Delay(std::uint32_t attempt,
                                                 double unit_random) const noexcept {
  if (!Valid()) return std::chrono::milliseconds(1);
  double base = static_cast<double>(initial_delay.count());
  const double cap = static_cast<double>(max_delay.count());
  for (std::uint32_t i = 0; i < attempt && base < cap; ++i) base *= multiplier;
  base = std::min(base, cap);
  const double jitter_clamped = std::clamp(jitter, 0.0, 1.0);
  const double random = std::clamp(unit_random, 0.0, 0.999999999);
  const double factor = 1.0 - jitter_clamped + 2.0 * jitter_clamped * random;
  const double result = std::max(1.0, std::min(cap, base * factor));
  return std::chrono::milliseconds(static_cast<std::int64_t>(std::llround(result)));
}

bool ReconnectPolicy::Valid() const noexcept {
  return initial_delay.count() >= 0 && max_delay.count() >= 1 &&
         max_delay >= initial_delay && multiplier >= 1.0 && jitter >= 0.0 && jitter <= 1.0;
}

struct ConnectionManager::Impl : std::enable_shared_from_this<Impl> {
  struct Entry {
    ConnectionId id = 0;
    std::shared_ptr<Stream> stream;
    ConnectionContext context;
    std::shared_ptr<CancelSource> cancel;
    std::uint64_t last_activity_ns = 0;
    std::uint64_t bytes_read = 0;
    std::uint64_t bytes_written = 0;
  };

  Impl(Loop* loop_in, ManagerOptions options_in)
      : loop(loop_in),
        options(std::move(options_in)),
        root(std::make_shared<CancelSource>(loop)),
        breaker(options.circuit) {}

  Loop* loop = nullptr;
  ManagerOptions options;
  mutable std::mutex mutex;
  std::map<ConnectionId, std::shared_ptr<Entry>> entries;
  ConnectionId next_id = 1;
  std::shared_ptr<CancelSource> root;
  CancelSource admission = CancelSource::Derived(root->Token(), loop);
  std::atomic<bool> is_shutdown{false};
  circuit::Breaker breaker;
  ManagerStats stats;
  std::atomic<bool> timer_started{false};
  // Raw handle kept alive by the loop's handle base until closed; the manager
  // owns it and stops/closes it before going away.
  std::shared_ptr<Timer> timer;

  void EmitActive(const ConnectionContext& context, double delta) {
    if (!options.sink) return;
    const std::string labels = context.Labels();
    metrics::EmitGauge(options.sink.get(), "transport.connections.active", delta, labels, "connections");
  }

  void EmitEvent(const char* name, const ConnectionContext& context, const char* detail) {
    if (!options.sink) return;
    metrics::EmitEvent(options.sink.get(), name, context.Labels(), detail);
    metrics::EmitCounter(options.sink.get(), name, 1.0, context.Labels());
  }

  void NotifyConnected(const ConnectionContext& context) {
    if (options.policy) options.policy->OnConnected(context);
    EmitEvent("transport.connection.opened", context, "opened");
    EmitActive(context, 1.0);
  }

  void NotifyDisconnected(const ConnectionContext& context, int reason, const char* detail) {
    if (options.policy) options.policy->OnDisconnected(context, reason);
    EmitEvent("transport.connection.closed", context, detail);
    EmitActive(context, -1.0);
  }

  // Detach an entry and update stats. Caller handles stream close/policy outside
  // the lock. Returns null when not found.
  std::shared_ptr<Entry> Detach(ConnectionId id, std::uint64_t* counter,
                                const std::string&) {
    std::shared_ptr<Entry> entry;
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = entries.find(id);
      if (it == entries.end()) return nullptr;
      entry = it->second;
      entries.erase(it);
      if (stats.active > 0) --stats.active;
      const std::size_t index = TagIndex(entry->context.tag);
      if (stats.active_by_tag[index] > 0) --stats.active_by_tag[index];
      if (counter != nullptr) ++(*counter);
    }
    return entry;
  }

  static void CloseEntry(const std::shared_ptr<Entry>& entry, int reason) {
    entry->cancel->Cancel(reason, DisconnectReason(reason));
    if (entry->stream) entry->stream->Close();
  }
};

Result<std::shared_ptr<ConnectionManager>> ConnectionManager::Create(Loop* loop,
                                                                     ManagerOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.max_connections == 0) return Error(UV_EINVAL);
  if (options.sweep_interval.count() <= 0) options.sweep_interval = std::chrono::milliseconds(1000);
  if (options.idle_timeout.count() < 0) options.idle_timeout = std::chrono::milliseconds(0);
  if (options.reconnect.max_delay.count() <= 0) options.reconnect.max_delay = std::chrono::milliseconds(1);
  if (options.reconnect.initial_delay.count() < 0) options.reconnect.initial_delay = std::chrono::milliseconds(0);
  if (options.reconnect.max_delay < options.reconnect.initial_delay) {
    options.reconnect.max_delay = options.reconnect.initial_delay;
  }
  if (options.enable_circuit_breaker && !options.circuit.Validate()) return Error(UV_EINVAL);

  auto manager = std::shared_ptr<ConnectionManager>(
      new ConnectionManager(std::make_unique<Impl>(loop, std::move(options))));
  auto& impl = *manager->impl_;
  int rc = 0;
  impl.timer = Timer::Create(loop, &rc);
  if (rc != 0 || !impl.timer) return Error(rc != 0 ? rc : UV_EINVAL);
  std::weak_ptr<ConnectionManager> weak = manager;
  const auto interval = impl.options.sweep_interval;
  rc = impl.timer->Start(
      interval, interval, [weak]() {
        if (auto self = weak.lock()) self->Sweep();
      });
  if (rc != 0) {
    impl.timer->SetSelfClosing(true);
    impl.timer->Close();
    impl.timer.reset();
    return Error(rc);
  }
  impl.timer_started.store(true, std::memory_order_release);
  return manager;
}

ConnectionManager::ConnectionManager(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ConnectionManager::~ConnectionManager() {
  if (!impl_) return;
  impl_->is_shutdown.store(true, std::memory_order_release);
  impl_->root->Cancel(UV_ECANCELED, "manager-destroyed");
  CloseAll(UV_ECANCELED);
  if (impl_->timer) {
    impl_->timer->Stop();
    impl_->timer->SetSelfClosing(true);
    impl_->timer->Close();
    impl_->timer.reset();
  }
}

Result<ConnectionHandle> ConnectionManager::Adopt(std::shared_ptr<Stream> stream,
                                                  ConnectionContext context) {
  auto& impl = *impl_;
  if (impl.is_shutdown.load(std::memory_order_acquire)) {
    {
      std::lock_guard<std::mutex> lock(impl.mutex);
      ++impl.stats.rejected;
    }
    return Error(UV_ECANCELED);
  }
  if (!stream || !stream->IsOpen()) {
    {
      std::lock_guard<std::mutex> lock(impl.mutex);
      ++impl.stats.rejected;
    }
    return Error(UV_EINVAL);
  }

  std::shared_ptr<Impl::Entry> entry = std::make_shared<Impl::Entry>();
  ConnectionId id = 0;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (impl.entries.size() >= impl.options.max_connections) {
      ++impl.stats.rejected;
      return Error(UV_EMFILE);
    }
    id = impl.next_id++;
    if (id == 0) id = impl.next_id++;
    context.connection_id = id;
    if (context.created_at_unix_ns == 0) {
      context.created_at_unix_ns = static_cast<std::uint64_t>(UnixMillis()) * 1'000'000ull;
    }
    if (!context.local.valid()) {
      const Endpoint local = stream->local_endpoint();
      if (local.valid()) context.local = Address::FromEndpoint(local);
    }
    if (!context.remote.valid()) {
      const Endpoint remote = stream->peer_endpoint();
      if (remote.valid()) context.remote = Address::FromEndpoint(remote);
    }
    entry->id = id;
    entry->context = context;
    entry->last_activity_ns = MonotonicNanos();
    entry->cancel = std::make_shared<CancelSource>(
        CancelSource::Derived(impl.root->Token(), impl.loop));
    entry->stream = ManagedStream::Create(std::move(stream), weak_from_this(), id);
    impl.entries.emplace(id, entry);
    ++impl.stats.opened;
    ++impl.stats.active;
    ++impl.stats.active_by_tag[TagIndex(context.tag)];
  }

  impl.NotifyConnected(entry->context);
  ConnectionHandle handle;
  handle.id = id;
  handle.stream = entry->stream;
  handle.context = entry->context;
  handle.token = entry->cancel->Token();
  return handle;
}

Result<std::shared_ptr<Stream>> ConnectionManager::Find(ConnectionId id) const {
  if (id == 0) return Error(UV_EINVAL);
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto it = impl_->entries.find(id);
  if (it == impl_->entries.end()) return Error(UV_ENOENT);
  return it->second->stream;
}

Result<ConnectionContext> ConnectionManager::Context(ConnectionId id) const {
  if (id == 0) return Error(UV_EINVAL);
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto it = impl_->entries.find(id);
  if (it == impl_->entries.end()) return Error(UV_ENOENT);
  return it->second->context;
}

bool ConnectionManager::Close(ConnectionId id, int reason) {
  auto& impl = *impl_;
  std::uint64_t counter = 0;
  auto entry = impl.Detach(id, &counter, "closed");
  if (!entry) return false;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.stats.closed += counter;
  }
  impl.CloseEntry(entry, reason);
  impl.NotifyDisconnected(entry->context, reason, DisconnectReason(reason));
  return true;
}

std::size_t ConnectionManager::CloseAll(int reason) {
  auto& impl = *impl_;
  std::vector<std::shared_ptr<Impl::Entry>> removed;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (impl.entries.empty()) return 0;
    removed.reserve(impl.entries.size());
    for (auto& item : impl.entries) removed.push_back(std::move(item.second));
    impl.entries.clear();
    impl.stats.active = 0;
    for (auto& count : impl.stats.active_by_tag) count = 0;
    impl.stats.closed += removed.size();
  }
  for (auto& entry : removed) {
    impl.CloseEntry(entry, reason);
    impl.NotifyDisconnected(entry->context, reason, DisconnectReason(reason));
  }
  return removed.size();
}

void ConnectionManager::Shutdown(int reason) {
  auto& impl = *impl_;
  const bool was_shutdown = impl.is_shutdown.exchange(true, std::memory_order_acq_rel);
  if (!was_shutdown) impl.admission.Cancel(reason == 0 ? UV_ECANCELED : reason, "shutdown");
  impl.root->Cancel(reason == 0 ? UV_ECANCELED : reason, "shutdown");
  CloseAll(reason == 0 ? UV_ECANCELED : reason);
}

bool ConnectionManager::shutdown() const noexcept {
  return impl_->is_shutdown.load(std::memory_order_acquire);
}

std::size_t ConnectionManager::Sweep(std::uint64_t now_ns) {
  auto& impl = *impl_;
  if (now_ns == 0) now_ns = MonotonicNanos();

  // Snapshot under the lock, then evaluate user policy without holding it.
  struct Candidate {
    std::shared_ptr<Impl::Entry> entry;
    std::chrono::milliseconds idle{0};
    bool closed = false;
  };
  std::vector<Candidate> snapshot;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    snapshot.reserve(impl.entries.size());
    for (const auto& item : impl.entries) {
      const auto& entry = item.second;
      Candidate candidate;
      candidate.entry = entry;
      candidate.closed = !entry->stream || !entry->stream->IsOpen();
      if (!candidate.closed) {
        const std::uint64_t idle_ns =
            now_ns > entry->last_activity_ns ? now_ns - entry->last_activity_ns : 0;
        candidate.idle =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::nanoseconds(idle_ns));
      }
      snapshot.push_back(std::move(candidate));
    }
  }

  std::vector<std::shared_ptr<Impl::Entry>> to_close;
  std::vector<std::shared_ptr<Impl::Entry>> to_evict;
  for (auto& candidate : snapshot) {
    bool remove = candidate.closed;
    bool eviction = false;
    int reason = 0;
    if (!remove) {
      const bool idle_expired =
          impl.options.idle_timeout.count() > 0 && candidate.idle >= impl.options.idle_timeout;
      bool policy_evict = false;
      if (impl.options.policy) {
        policy_evict = impl.options.policy->ShouldEvict(
            candidate.entry->context, candidate.idle, candidate.entry->bytes_read,
            candidate.entry->bytes_written);
      }
      if (idle_expired || policy_evict) {
        remove = true;
        eviction = true;
        reason = UV_ETIMEDOUT;
      }
    }
    if (!remove) continue;

    // Re-check under the lock: a concurrent Close() may have removed it.
    bool removed_now = false;
    {
      std::lock_guard<std::mutex> lock(impl.mutex);
      auto it = impl.entries.find(candidate.entry->id);
      if (it != impl.entries.end() && it->second == candidate.entry) {
        impl.entries.erase(it);
        if (impl.stats.active > 0) --impl.stats.active;
        const std::size_t index = TagIndex(candidate.entry->context.tag);
        if (impl.stats.active_by_tag[index] > 0) --impl.stats.active_by_tag[index];
        if (eviction) {
          ++impl.stats.evicted;
        } else {
          ++impl.stats.pruned;
        }
        removed_now = true;
      }
    }
    if (!removed_now) continue;
    if (eviction) {
      candidate.entry->cancel->Cancel(reason, "idle-timeout");
      to_evict.push_back(candidate.entry);
    } else {
      to_close.push_back(candidate.entry);
    }
  }
  for (auto& entry : to_close) {
    impl.CloseEntry(entry, 0);
    impl.NotifyDisconnected(entry->context, 0, "peer-closed");
  }
  for (auto& entry : to_evict) {
    impl.CloseEntry(entry, UV_ETIMEDOUT);
    impl.NotifyDisconnected(entry->context, UV_ETIMEDOUT, "idle-timeout");
  }
  return to_close.size() + to_evict.size();
}

std::size_t ConnectionManager::Count() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->entries.size();
}

std::size_t ConnectionManager::Count(ConnectionTag tag) const {
  if (TagIndex(tag) != static_cast<std::size_t>(tag)) return 0;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return static_cast<std::size_t>(impl_->stats.active_by_tag[TagIndex(tag)]);
}

ManagerStats ConnectionManager::Stats() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->stats;
}

CancelToken ConnectionManager::token() const noexcept { return impl_->root->Token(); }
Loop* ConnectionManager::loop() const noexcept { return impl_->loop; }
const ManagerOptions& ConnectionManager::options() const noexcept { return impl_->options; }
const ReconnectPolicy& ConnectionManager::reconnect_policy() const noexcept {
  return impl_->options.reconnect;
}

Result<void> ConnectionManager::AcquirePeer(std::string_view peer, std::string_view transport) {
  auto& impl = *impl_;
  if (impl.is_shutdown.load(std::memory_order_acquire)) return Error(UV_ECANCELED);
  if (!impl.options.enable_circuit_breaker) return Result<void>{};
  auto decision = impl.breaker.Acquire(peer, transport, MonotonicNanos());
  if (!decision.allowed) return Error(UV_EAGAIN);
  return Result<void>{};
}

void ConnectionManager::RecordPeer(std::string_view peer, std::string_view transport,
                                   circuit::Outcome outcome) {
  auto& impl = *impl_;
  if (!impl.options.enable_circuit_breaker || impl.is_shutdown.load(std::memory_order_acquire)) {
    return;
  }
  (void)impl.breaker.Record(peer, transport, outcome, MonotonicNanos());
}

const circuit::Breaker& ConnectionManager::breaker() const noexcept { return impl_->breaker; }

void ConnectionManager::RecordRead(ConnectionId id, std::size_t bytes) noexcept {
  auto& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.mutex);
  auto it = impl.entries.find(id);
  if (it == impl.entries.end()) return;
  it->second->bytes_read += bytes;
  it->second->last_activity_ns = MonotonicNanos();
  impl.stats.bytes_read += bytes;
}

void ConnectionManager::RecordWrite(ConnectionId id, std::size_t bytes) noexcept {
  auto& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.mutex);
  auto it = impl.entries.find(id);
  if (it == impl.entries.end()) return;
  it->second->bytes_written += bytes;
  it->second->last_activity_ns = MonotonicNanos();
  impl.stats.bytes_written += bytes;
}

}  // namespace transport
}  // namespace uvpp
