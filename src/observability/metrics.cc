// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/metrics.h>

#include <uv.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace uvpp {
namespace metrics {
namespace {

std::uint64_t UnixNanos() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::string EntryKey(const std::string& name, const std::string& labels) {
  if (labels.empty()) return name;
  std::string key;
  key.reserve(name.size() + 1 + labels.size());
  key.append(name);
  key.push_back('\x1f');
  key.append(labels);
  return key;
}

std::uint64_t HashName(const std::string& name) noexcept {
  std::uint64_t h = 1469598103934665603ULL;
  for (unsigned char c : name) {
    h ^= static_cast<std::uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

}  // namespace

struct Registry::Impl {
  struct Entry {
    MetricMeta meta;
    Counter* counter = nullptr;
    Gauge* gauge = nullptr;
    Histogram* histogram = nullptr;
  };

  mutable std::mutex mutex;
  std::unordered_map<std::string, std::size_t> names;
  std::vector<Entry> entries;
  std::vector<std::unique_ptr<Counter>> counters;
  std::vector<std::unique_ptr<Gauge>> gauges;
  std::vector<std::unique_ptr<Histogram>> histograms;
  CoreMetrics core;

  Counter* RegisterCounter(const std::string& name, const std::string& labels,
                           const std::string& description, CoreCategory category) {
    if (name.empty()) return nullptr;
    std::lock_guard<std::mutex> lock(mutex);
    const std::string key = EntryKey(name, labels);
    if (names.find(key) != names.end()) return nullptr;
    auto owned = std::make_unique<Counter>();
    Counter* raw = owned.get();
    counters.push_back(std::move(owned));
    Entry entry;
    entry.meta.name = name;
    entry.meta.labels = labels;
    entry.meta.description = description;
    entry.meta.kind = Kind::kCounter;
    entry.meta.category = category;
    entry.counter = raw;
    entries.push_back(std::move(entry));
    names.emplace(key, entries.size() - 1);
    return raw;
  }

  Gauge* RegisterGauge(const std::string& name, const std::string& labels,
                       const std::string& description, CoreCategory category) {
    if (name.empty()) return nullptr;
    std::lock_guard<std::mutex> lock(mutex);
    const std::string key = EntryKey(name, labels);
    if (names.find(key) != names.end()) return nullptr;
    auto owned = std::make_unique<Gauge>();
    Gauge* raw = owned.get();
    gauges.push_back(std::move(owned));
    Entry entry;
    entry.meta.name = name;
    entry.meta.labels = labels;
    entry.meta.description = description;
    entry.meta.kind = Kind::kGauge;
    entry.meta.category = category;
    entry.gauge = raw;
    entries.push_back(std::move(entry));
    names.emplace(key, entries.size() - 1);
    return raw;
  }

  Histogram* RegisterHistogram(const std::string& name, const std::string& labels,
                               std::vector<double> bounds, const std::string& description,
                               CoreCategory category) {
    if (name.empty()) return nullptr;
    for (std::size_t i = 1; i < bounds.size(); ++i) {
      if (!(bounds[i] > bounds[i - 1])) return nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex);
    const std::string key = EntryKey(name, labels);
    if (names.find(key) != names.end()) return nullptr;
    auto owned = std::make_unique<Histogram>();
    Histogram* raw = owned.get();
#if UVPP_HAS_METRICS
    raw->bounds_ = bounds;
    raw->bucket_count_ = bounds.size() + 1;
    raw->bucket_counts_ = std::make_unique<std::atomic<std::uint64_t>[]>(raw->bucket_count_);
    for (std::size_t i = 0; i < raw->bucket_count_; ++i) raw->bucket_counts_[i].store(0);
#endif
    histograms.push_back(std::move(owned));
    Entry entry;
    entry.meta.name = name;
    entry.meta.labels = labels;
    entry.meta.description = description;
    entry.meta.kind = Kind::kHistogram;
    entry.meta.category = category;
    entry.meta.bounds = std::move(bounds);
    entry.histogram = raw;
    entries.push_back(std::move(entry));
    names.emplace(key, entries.size() - 1);
    return raw;
  }
};

Registry::Registry() : impl_(std::make_unique<Impl>()) {
  auto& core = impl_->core;
  // 连接
  core.connections_attempts = impl_->RegisterCounter("uvpp.connections.attempts", "", "连接尝试数", CoreCategory::kConnection);
  core.connections_created = impl_->RegisterCounter("uvpp.connections.created", "", "新建连接数", CoreCategory::kConnection);
  core.connections_active = impl_->RegisterGauge("uvpp.connections.active", "", "活跃连接数", CoreCategory::kConnection);
  core.connections_closed = impl_->RegisterCounter("uvpp.connections.closed", "", "正常关闭连接数", CoreCategory::kConnection);
  core.connections_failed = impl_->RegisterCounter("uvpp.connections.failed", "", "连接失败数", CoreCategory::kConnection);
  core.connections_timeout = impl_->RegisterCounter("uvpp.connections.timeouts", "", "连接超时数", CoreCategory::kConnection);
  // 传输
  core.transport_tx_bytes = impl_->RegisterCounter("uvpp.transport.tx_bytes", "", "发送字节数", CoreCategory::kTransport);
  core.transport_rx_bytes = impl_->RegisterCounter("uvpp.transport.rx_bytes", "", "接收字节数", CoreCategory::kTransport);
  core.transport_tx_packets = impl_->RegisterCounter("uvpp.transport.tx_packets", "", "发送包数", CoreCategory::kTransport);
  core.transport_rx_packets = impl_->RegisterCounter("uvpp.transport.rx_packets", "", "接收包数", CoreCategory::kTransport);
  core.transport_rtt_ms = impl_->RegisterHistogram("uvpp.transport.rtt_ms", "", {1, 5, 10, 20, 50, 100, 250, 500, 1000}, "RTT（ms）", CoreCategory::kTransport);
  core.transport_jitter_ms = impl_->RegisterHistogram("uvpp.transport.jitter_ms", "", {1, 5, 10, 20, 50, 100, 250}, "jitter（ms）", CoreCategory::kTransport);
  core.transport_retransmits = impl_->RegisterCounter("uvpp.transport.retransmits", "", "重传包数", CoreCategory::kTransport);
  core.transport_packet_loss = impl_->RegisterCounter("uvpp.transport.packet_loss", "", "丢失包数", CoreCategory::kTransport);
  core.transport_queue_depth = impl_->RegisterGauge("uvpp.transport.queue_depth", "", "发送/接收队列深度", CoreCategory::kTransport);
  // 缓存
  core.cache_hits = impl_->RegisterCounter("uvpp.cache.hits", "", "缓存命中次数", CoreCategory::kCache);
  core.cache_misses = impl_->RegisterCounter("uvpp.cache.misses", "", "缓存未命中次数", CoreCategory::kCache);
  core.cache_evictions = impl_->RegisterCounter("uvpp.cache.evictions", "", "缓存淘汰次数", CoreCategory::kCache);
  core.cache_resident_bytes = impl_->RegisterGauge("uvpp.cache.resident_bytes", "", "缓存驻留字节", CoreCategory::kCache);
  // 打洞
  core.hole_punch_stun_requests = impl_->RegisterCounter("uvpp.hole_punch.stun_requests", "", "STUN/ICE 请求数", CoreCategory::kHolePunch);
  core.hole_punch_pairs_succeeded = impl_->RegisterCounter("uvpp.hole_punch.pairs_succeeded", "", "候选对连通成功数", CoreCategory::kHolePunch);
  core.hole_punch_pairs_failed = impl_->RegisterCounter("uvpp.hole_punch.pairs_failed", "", "候选对连通失败数", CoreCategory::kHolePunch);
  core.hole_punch_check_ms = impl_->RegisterHistogram("uvpp.hole_punch.check_ms", "", {5, 10, 25, 50, 100, 250, 500, 1000}, "连通性检查耗时（ms）", CoreCategory::kHolePunch);
  core.hole_punch_relay_fallbacks = impl_->RegisterCounter("uvpp.hole_punch.relay_fallbacks", "", "relay 降级次数", CoreCategory::kHolePunch);
}

Registry::~Registry() = default;

Counter* Registry::AddCounter(const std::string& name, const std::string& description,
                              CoreCategory category) {
  return impl_->RegisterCounter(name, "", description, category);
}

Gauge* Registry::AddGauge(const std::string& name, const std::string& description,
                          CoreCategory category) {
  return impl_->RegisterGauge(name, "", description, category);
}

Histogram* Registry::AddHistogram(const std::string& name, std::vector<double> bounds,
                                  const std::string& description, CoreCategory category) {
  return impl_->RegisterHistogram(name, "", std::move(bounds), description, category);
}

Counter* Registry::AddLabeledCounter(const std::string& name, const std::string& labels,
                                     const std::string& description, CoreCategory category) {
  return impl_->RegisterCounter(name, labels, description, category);
}

Gauge* Registry::AddLabeledGauge(const std::string& name, const std::string& labels,
                                 const std::string& description, CoreCategory category) {
  return impl_->RegisterGauge(name, labels, description, category);
}

Histogram* Registry::AddLabeledHistogram(const std::string& name, const std::string& labels,
                                         std::vector<double> bounds,
                                         const std::string& description, CoreCategory category) {
  return impl_->RegisterHistogram(name, labels, std::move(bounds), description, category);
}

const CoreMetrics& Registry::core() const noexcept { return impl_->core; }

std::vector<MetricMeta> Registry::metadata() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  std::vector<MetricMeta> out;
  out.reserve(impl_->entries.size());
  for (const auto& entry : impl_->entries) out.push_back(entry.meta);
  return out;
}

std::size_t Registry::size() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->entries.size();
}

namespace {

void AddCounterValue(Counter* counter, double value) noexcept {
  if (counter == nullptr || !(value > 0.0)) return;
  counter->Add(static_cast<std::uint64_t>(value + 0.5));
}

}  // namespace

BridgeSink::BridgeSink(Registry* registry) noexcept
    : core_(registry == nullptr ? nullptr : &registry->core()) {}

void BridgeSink::OnCounter(std::string_view name, double value, std::string_view,
                           std::string_view) {
  if (core_ == nullptr) {
    unmapped_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  bool handled = true;
  if (name == "transport.dial.attempts") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->connections_attempts, value);
  } else if (name == "transport.dial.success") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->connections_created, value);
    if (core_ != nullptr && core_->connections_active != nullptr && value > 0.0) {
      core_->connections_active->Add(static_cast<std::int64_t>(value + 0.5));
    }
  } else if (name == "transport.dial.failures") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->connections_failed, value);
  } else if (name == "transport.dial.timeouts") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->connections_timeout, value);
  } else if (name == "transport.bytes_written") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->transport_tx_bytes, value);
  } else if (name == "transport.bytes_read") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->transport_rx_bytes, value);
  } else if (name == "transport.packets_sent") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->transport_tx_packets, value);
  } else if (name == "transport.packets_received") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->transport_rx_packets, value);
  } else if (name == "transport.retransmits") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->transport_retransmits, value);
  } else if (name == "transport.packet_loss") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->transport_packet_loss, value);
  } else if (name == "cache.hits") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->cache_hits, value);
  } else if (name == "cache.misses") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->cache_misses, value);
  } else if (name == "cache.evictions") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->cache_evictions, value);
  } else if (name == "holepunch.stun.requests") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->hole_punch_stun_requests, value);
  } else if (name == "holepunch.pairs.succeeded") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->hole_punch_pairs_succeeded, value);
  } else if (name == "holepunch.pairs.failed") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->hole_punch_pairs_failed, value);
  } else if (name == "holepunch.relay.fallbacks") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->hole_punch_relay_fallbacks, value);
  } else {
    handled = false;
  }
  if (handled) {
    mapped_.fetch_add(1, std::memory_order_relaxed);
  } else {
    unmapped_.fetch_add(1, std::memory_order_relaxed);
  }
}

void BridgeSink::OnGauge(std::string_view name, double value, std::string_view,
                         std::string_view) {
  if (core_ == nullptr) {
    unmapped_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  bool handled = true;
  if (name == "transport.queue_depth") {
    if (core_ != nullptr && core_->transport_queue_depth != nullptr) {
      core_->transport_queue_depth->Set(static_cast<std::int64_t>(value));
    }
  } else if (name == "cache.resident_bytes") {
    if (core_ != nullptr && core_->cache_resident_bytes != nullptr) {
      core_->cache_resident_bytes->Set(static_cast<std::int64_t>(value));
    }
  } else {
    handled = false;
  }
  if (handled) {
    mapped_.fetch_add(1, std::memory_order_relaxed);
  } else {
    unmapped_.fetch_add(1, std::memory_order_relaxed);
  }
}

void BridgeSink::OnHistogram(std::string_view name, double value, std::string_view,
                             std::string_view) {
  if (core_ == nullptr) {
    unmapped_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  bool handled = true;
  if (name == "transport.rtt_ms") {
    if (core_ != nullptr && core_->transport_rtt_ms != nullptr) {
      core_->transport_rtt_ms->Observe(value);
    }
  } else if (name == "transport.jitter_ms") {
    if (core_ != nullptr && core_->transport_jitter_ms != nullptr) {
      core_->transport_jitter_ms->Observe(value);
    }
  } else if (name == "holepunch.check_ms") {
    if (core_ != nullptr && core_->hole_punch_check_ms != nullptr) {
      core_->hole_punch_check_ms->Observe(value);
    }
  } else {
    handled = false;
  }
  if (handled) {
    mapped_.fetch_add(1, std::memory_order_relaxed);
  } else {
    unmapped_.fetch_add(1, std::memory_order_relaxed);
  }
}

void BridgeSink::OnEvent(std::string_view name, std::string_view, std::string_view) {
  if (core_ == nullptr) {
    unmapped_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  bool handled = true;
  if (name == "transport.closed") {
    if (core_ != nullptr) {
      AddCounterValue(core_->connections_closed, 1.0);
      if (core_->connections_active != nullptr) core_->connections_active->DecNonNegative();
    }
  } else if (name == "transport.timeout") {
    AddCounterValue(core_ == nullptr ? nullptr : core_->connections_timeout, 1.0);
  } else {
    handled = false;
  }
  if (handled) {
    mapped_.fetch_add(1, std::memory_order_relaxed);
  } else {
    unmapped_.fetch_add(1, std::memory_order_relaxed);
  }
}

BridgeSink::Stats BridgeSink::stats() const noexcept {
  Stats out;
  out.mapped = mapped_.load(std::memory_order_relaxed);
  out.unmapped = unmapped_.load(std::memory_order_relaxed);
  return out;
}

namespace sampling {

SamplePolicy All() {
  return [](const MetricSample&) { return true; };
}

SamplePolicy None() {
  return [](const MetricSample&) { return false; };
}

SamplePolicy Probability(double probability) {
  return [probability](const MetricSample& sample) {
    if (probability <= 0.0) return false;
    if (probability >= 1.0) return true;
    const std::uint64_t h = HashName(sample.name);
    const double unit = static_cast<double>(h % 1000000ULL) / 1000000.0;
    return unit < probability;
  };
}

SamplePolicy MaxKeys(std::size_t max_keys) {
  struct State {
    std::mutex mutex;
    std::uint64_t last_sequence = 0;
    std::size_t count = 0;
  };
  auto state = std::make_shared<State>();
  return [state, max_keys](const MetricSample& sample) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (sample.sequence != state->last_sequence) {
      state->last_sequence = sample.sequence;
      state->count = 0;
    }
    if (state->count >= max_keys) return false;
    ++state->count;
    return true;
  };
}

}  // namespace sampling

struct Reporter::Impl {
  struct HistPrev {
    std::uint64_t count = 0;
    double sum = 0.0;
    std::vector<std::uint64_t> buckets;
  };

  Registry* registry = nullptr;
  ReporterOptions options;
  std::thread thread;
  mutable std::mutex mutex;
  std::condition_variable cv;
  bool stop = false;
  bool running = false;
  std::uint64_t sequence = 0;
  std::unordered_map<std::string, std::uint64_t> prev_counters;
  std::unordered_map<std::string, HistPrev> prev_hists;
  std::atomic<std::uint64_t> reports{0};
  std::atomic<std::uint64_t> emitted{0};
  std::atomic<std::uint64_t> filtered{0};
  std::atomic<std::uint64_t> callback_failures{0};
};

Reporter::Reporter(Registry* registry, ReporterOptions options)
    : impl_(std::make_unique<Impl>()) {
  impl_->registry = registry;
  impl_->options = std::move(options);
}

Reporter::~Reporter() { Stop(); }

Result<std::unique_ptr<Reporter>> Reporter::Create(Registry* registry, ReporterOptions options) {
  if (registry == nullptr || options.interval.count() <= 0) return Error(UV_EINVAL);
  std::unique_ptr<Reporter> reporter(new Reporter(registry, std::move(options)));
  return reporter;
}

ReportBatch Reporter::BuildBatch() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  ReportBatch batch;
  batch.sequence = ++impl_->sequence;
  batch.timestamp_ns = UnixNanos();
  batch.delta = impl_->options.delta;

  struct View {
    MetricMeta meta;
    Counter* counter = nullptr;
    Gauge* gauge = nullptr;
    Histogram* histogram = nullptr;
  };
  std::vector<View> views;
  {
    Registry::Impl* registry = impl_->registry->impl_.get();
    std::lock_guard<std::mutex> registry_lock(registry->mutex);
    views.reserve(registry->entries.size());
    for (const auto& entry : registry->entries) {
      views.push_back(View{entry.meta, entry.counter, entry.gauge, entry.histogram});
    }
  }

  for (const auto& view : views) {
    MetricSample sample;
    sample.name = view.meta.name;
    sample.labels = view.meta.labels;
    sample.kind = view.meta.kind;
    sample.category = view.meta.category;
    sample.sequence = batch.sequence;
    sample.is_delta = batch.delta && view.meta.kind != Kind::kGauge;

    const std::string sample_key = EntryKey(sample.name, sample.labels);
    if (view.meta.kind == Kind::kCounter && view.counter != nullptr) {
      const std::uint64_t current = view.counter->value();
      if (batch.delta) {
        const auto it = impl_->prev_counters.find(sample_key);
        const std::uint64_t previous = it == impl_->prev_counters.end() ? 0 : it->second;
        sample.counter_value = current >= previous ? current - previous : current;
        impl_->prev_counters[sample_key] = current;
      } else {
        sample.counter_value = current;
      }
    } else if (view.meta.kind == Kind::kGauge && view.gauge != nullptr) {
      sample.gauge_value = view.gauge->value();
    } else if (view.meta.kind == Kind::kHistogram && view.histogram != nullptr) {
      sample.histogram_bounds = view.meta.bounds;
      const auto current_buckets = view.histogram->buckets();
      const std::uint64_t current_count = view.histogram->count();
      const double current_sum = view.histogram->sum();
      if (batch.delta) {
        const auto it = impl_->prev_hists.find(sample_key);
        if (it == impl_->prev_hists.end()) {
          sample.histogram_buckets = current_buckets;
          sample.histogram_count = current_count;
          sample.histogram_sum = current_sum;
        } else {
          const Impl::HistPrev& previous = it->second;
          sample.histogram_buckets.resize(current_buckets.size());
          for (std::size_t i = 0; i < current_buckets.size(); ++i) {
            const std::uint64_t prev =
                i < previous.buckets.size() ? previous.buckets[i] : 0;
            sample.histogram_buckets[i] = current_buckets[i] >= prev ? current_buckets[i] - prev
                                                                     : current_buckets[i];
          }
          sample.histogram_count = current_count >= previous.count ? current_count - previous.count
                                                                   : current_count;
          sample.histogram_sum =
              current_sum >= previous.sum ? current_sum - previous.sum : current_sum;
        }
        Impl::HistPrev now;
        now.count = current_count;
        now.sum = current_sum;
        now.buckets = current_buckets;
        impl_->prev_hists[sample_key] = std::move(now);
      } else {
        sample.histogram_buckets = current_buckets;
        sample.histogram_count = current_count;
        sample.histogram_sum = current_sum;
      }
    }

    if (impl_->options.sample && !impl_->options.sample(sample)) {
      impl_->filtered.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    impl_->emitted.fetch_add(1, std::memory_order_relaxed);
    batch.samples.push_back(std::move(sample));
  }
  return batch;
}

int Reporter::ReportNow() {
  ReportBatch batch = BuildBatch();
  const auto callback = impl_->options.callback;
  if (callback) callback(batch);
  impl_->reports.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

int Reporter::Start() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->running) return 0;
  impl_->stop = false;
  impl_->running = true;
  impl_->thread = std::thread([this]() { Loop(); });
  return 0;
}

void Reporter::Stop() {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->running && !impl_->thread.joinable()) return;
    impl_->stop = true;
    impl_->running = false;
  }
  impl_->cv.notify_all();
  if (impl_->thread.joinable()) impl_->thread.join();
}

bool Reporter::running() const noexcept {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->running;
}

void Reporter::Loop() {
  std::unique_lock<std::mutex> lock(impl_->mutex);
  while (!impl_->stop) {
    if (impl_->cv.wait_for(lock, impl_->options.interval, [this]() { return impl_->stop; })) {
      break;
    }
    lock.unlock();
    ReportNow();
    lock.lock();
  }
}

ReporterStats Reporter::stats() const noexcept {
  ReporterStats out;
  out.reports = impl_->reports.load(std::memory_order_relaxed);
  out.emitted_samples = impl_->emitted.load(std::memory_order_relaxed);
  out.filtered_samples = impl_->filtered.load(std::memory_order_relaxed);
  out.callback_failures = impl_->callback_failures.load(std::memory_order_relaxed);
  return out;
}

}  // namespace metrics
}  // namespace uvpp
