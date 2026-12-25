// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/core/result.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#if !defined(UVPP_HAS_METRICS)
#define UVPP_HAS_METRICS 1
#endif

namespace uvpp {
namespace metrics {

enum class Kind : std::uint8_t { kCounter, kGauge, kHistogram };

/// 四类核心指标域 + 业务自定义。Registry 构造时自动预注册四类核心句柄。
enum class CoreCategory : std::uint8_t {
  kConnection = 0,
  kTransport = 1,
  kCache = 2,
  kHolePunch = 3,
  kCustom = 4,
};

struct MetricMeta {
  std::string name;
  /// 低基数标签串（如 `"tag=client"`）；未打标签的指标为空。
  std::string labels;
  std::string description;
  Kind kind = Kind::kCounter;
  CoreCategory category = CoreCategory::kCustom;
  std::vector<double> bounds;  ///< 仅 Histogram：升序桶上界
};

/// 预注册的累加计数器：热路径只有一次 relaxed 原子加，无锁、无堆分配。
class Counter {
 public:
  Counter() = default;
  Counter(const Counter&) = delete;
  Counter& operator=(const Counter&) = delete;

#if UVPP_HAS_METRICS
  void Inc(std::uint64_t delta = 1) noexcept { value_.fetch_add(delta, std::memory_order_relaxed); }
  void Add(std::uint64_t delta) noexcept { value_.fetch_add(delta, std::memory_order_relaxed); }
  std::uint64_t value() const noexcept { return value_.load(std::memory_order_relaxed); }
  void Reset() noexcept { value_.store(0, std::memory_order_relaxed); }

 private:
  friend class Registry;
  std::atomic<std::uint64_t> value_{0};
#else
  void Inc(std::uint64_t = 1) noexcept {}
  void Add(std::uint64_t = 0) noexcept {}
  std::uint64_t value() const noexcept { return 0; }
  void Reset() noexcept {}
#endif
};

/// 预注册的瞬时表 / 双向增减量。
class Gauge {
 public:
  Gauge() = default;
  Gauge(const Gauge&) = delete;
  Gauge& operator=(const Gauge&) = delete;

#if UVPP_HAS_METRICS
  void Set(std::int64_t value) noexcept { value_.store(value, std::memory_order_relaxed); }
  void Add(std::int64_t delta) noexcept { value_.fetch_add(delta, std::memory_order_relaxed); }
  void Inc() noexcept { Add(1); }
  void Dec() noexcept { Add(-1); }
  /// 减一但不在 0 以下回绕：用于"关闭事件可能丢失/乱序"的活跃连接计数。
  void DecNonNegative() noexcept {
    std::int64_t current = value_.load(std::memory_order_relaxed);
    while (current > 0 &&
           !value_.compare_exchange_weak(current, current - 1, std::memory_order_relaxed)) {
    }
  }
  std::int64_t value() const noexcept { return value_.load(std::memory_order_relaxed); }
  void Reset() noexcept { Set(0); }

 private:
  friend class Registry;
  std::atomic<std::int64_t> value_{0};
#else
  void Set(std::int64_t = 0) noexcept {}
  void Add(std::int64_t = 0) noexcept {}
  void Inc() noexcept {}
  void Dec() noexcept {}
  void DecNonNegative() noexcept {}
  std::int64_t value() const noexcept { return 0; }
  void Reset() noexcept {}
#endif
};

/// 固定桶直方图：`bounds` 升序，桶 i 覆盖 (bounds[i-1], bounds[i]]，最后多一个 +Inf 桶。
class Histogram {
 public:
  Histogram() = default;
  Histogram(const Histogram&) = delete;
  Histogram& operator=(const Histogram&) = delete;

#if UVPP_HAS_METRICS
  void Observe(double value) noexcept {
    const auto it = std::lower_bound(bounds_.begin(), bounds_.end(), value);
    const std::size_t index = static_cast<std::size_t>(it - bounds_.begin());
    bucket_counts_[index].fetch_add(1, std::memory_order_relaxed);
    count_.fetch_add(1, std::memory_order_relaxed);
    double old = sum_.load(std::memory_order_relaxed);
    while (!sum_.compare_exchange_weak(old, old + value, std::memory_order_relaxed)) {
    }
  }
  std::uint64_t count() const noexcept { return count_.load(std::memory_order_relaxed); }
  double sum() const noexcept { return sum_.load(std::memory_order_relaxed); }
  const std::vector<double>& bounds() const noexcept { return bounds_; }
  std::vector<std::uint64_t> buckets() const noexcept {
    std::vector<std::uint64_t> out(bucket_count_);
    for (std::size_t i = 0; i < bucket_count_; ++i) {
      out[i] = bucket_counts_[i].load(std::memory_order_relaxed);
    }
    return out;
  }
  void Reset() noexcept {
    for (std::size_t i = 0; i < bucket_count_; ++i) {
      bucket_counts_[i].store(0, std::memory_order_relaxed);
    }
    count_.store(0, std::memory_order_relaxed);
    sum_.store(0.0, std::memory_order_relaxed);
  }

 private:
  friend class Registry;
  std::vector<double> bounds_;
  std::unique_ptr<std::atomic<std::uint64_t>[]> bucket_counts_;
  std::size_t bucket_count_ = 0;
  std::atomic<std::uint64_t> count_{0};
  std::atomic<double> sum_{0.0};
#else
  void Observe(double = 0.0) noexcept {}
  std::uint64_t count() const noexcept { return 0; }
  double sum() const noexcept { return 0.0; }
  const std::vector<double>& bounds() const noexcept {
    static const std::vector<double> empty;
    return empty;
  }
  std::vector<std::uint64_t> buckets() const noexcept { return {}; }
  void Reset() noexcept {}
#endif
};

/// 四类核心指标的预注册句柄集合，由 `Registry::core()` 返回。
struct CoreMetrics {
  // 连接：尝试 / 新建 / 活跃 / 关闭 / 失败 / 超时
  Counter* connections_attempts = nullptr;
  Counter* connections_created = nullptr;
  Gauge* connections_active = nullptr;
  Counter* connections_closed = nullptr;
  Counter* connections_failed = nullptr;
  Counter* connections_timeout = nullptr;
  // 传输：收发字节/包数、RTT/jitter、重传/丢包、队列深度
  Counter* transport_tx_bytes = nullptr;
  Counter* transport_rx_bytes = nullptr;
  Counter* transport_tx_packets = nullptr;
  Counter* transport_rx_packets = nullptr;
  Histogram* transport_rtt_ms = nullptr;
  Histogram* transport_jitter_ms = nullptr;
  Counter* transport_retransmits = nullptr;
  Counter* transport_packet_loss = nullptr;
  Gauge* transport_queue_depth = nullptr;
  // 缓存：命中 / 未命中 / 淘汰 / 驻留字节
  Counter* cache_hits = nullptr;
  Counter* cache_misses = nullptr;
  Counter* cache_evictions = nullptr;
  Gauge* cache_resident_bytes = nullptr;
  // 打洞：STUN/ICE 候选对成功失败、检查耗时、relay 降级次数
  Counter* hole_punch_stun_requests = nullptr;
  Counter* hole_punch_pairs_succeeded = nullptr;
  Counter* hole_punch_pairs_failed = nullptr;
  Histogram* hole_punch_check_ms = nullptr;
  Counter* hole_punch_relay_fallbacks = nullptr;
};

/// 指标注册表：所有句柄在初始化阶段预注册，之后热路径直接操作句柄原子变量。
class UVPP_API Registry {
 public:
  Registry();
  ~Registry();
  Registry(const Registry&) = delete;
  Registry& operator=(const Registry&) = delete;

  /// 预注册指标；重名或非法参数（空名字、非升序 bounds）返回 nullptr。
  Counter* AddCounter(const std::string& name, const std::string& description = "",
                      CoreCategory category = CoreCategory::kCustom);
  Gauge* AddGauge(const std::string& name, const std::string& description = "",
                  CoreCategory category = CoreCategory::kCustom);
  Histogram* AddHistogram(const std::string& name, std::vector<double> bounds,
                          const std::string& description = "",
                          CoreCategory category = CoreCategory::kCustom);

  /// 带低基数标签的预注册；唯一键是 (name, labels)。同名不同标签可以并存，
  /// 同一 (name, labels) 重复注册返回 nullptr。标签必须由固定枚举拼接，禁止租户名等高基数值。
  Counter* AddLabeledCounter(const std::string& name, const std::string& labels,
                             const std::string& description = "",
                             CoreCategory category = CoreCategory::kCustom);
  Gauge* AddLabeledGauge(const std::string& name, const std::string& labels,
                         const std::string& description = "",
                         CoreCategory category = CoreCategory::kCustom);
  Histogram* AddLabeledHistogram(const std::string& name, const std::string& labels,
                                 std::vector<double> bounds,
                                 const std::string& description = "",
                                 CoreCategory category = CoreCategory::kCustom);

  const CoreMetrics& core() const noexcept;
  std::vector<MetricMeta> metadata() const;
  std::size_t size() const;

 private:
  friend class Reporter;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// 把既有的 `MetricSink` 事件源（如 `transport::Router`）汇聚进 `Registry` 的预注册核心句柄。
/// 热路径只做句柄原子操作与短名匹配：不加锁、不做 map 查找、不堆分配；未识别的事件只累计
/// `unmapped`，不会阻塞或影响生产者。线程安全，回调可直接在 IO 线程上调用。
class UVPP_API BridgeSink final : public MetricSink {
 public:
  struct Stats {
    std::uint64_t mapped = 0;
    std::uint64_t unmapped = 0;
  };

  /// `registry` 必须比本对象活得久；传 nullptr 时所有事件进入 `unmapped`。
  explicit BridgeSink(Registry* registry) noexcept;

  void OnCounter(std::string_view name, double value, std::string_view labels,
                 std::string_view unit) override;
  void OnGauge(std::string_view name, double value, std::string_view labels,
               std::string_view unit) override;
  void OnHistogram(std::string_view name, double value, std::string_view labels,
                   std::string_view unit) override;
  void OnEvent(std::string_view name, std::string_view labels,
               std::string_view detail) override;

  Stats stats() const noexcept;

 private:
  const CoreMetrics* core_ = nullptr;
  std::atomic<std::uint64_t> mapped_{0};
  std::atomic<std::uint64_t> unmapped_{0};
};

/// 一次批量上报中的单个指标样本。根据 `kind` 读取对应字段。
struct MetricSample {
  std::string name;
  /// 低基数标签串；未打标签时为空，Reporter 差量账目按 (name, labels) 独立计算。
  std::string labels;
  Kind kind = Kind::kCounter;
  CoreCategory category = CoreCategory::kCustom;
  bool is_delta = true;  ///< counter/histogram 为 true 表示本次差量；gauge 恒为当前值
  std::uint64_t sequence = 0;

  std::uint64_t counter_value = 0;
  std::int64_t gauge_value = 0;
  double histogram_sum = 0.0;
  std::uint64_t histogram_count = 0;
  std::vector<std::uint64_t> histogram_buckets;
  std::vector<double> histogram_bounds;
};

struct ReportBatch {
  std::uint64_t sequence = 0;
  std::uint64_t timestamp_ns = 0;
  bool delta = true;
  std::vector<MetricSample> samples;
};

/// 业务层采样策略：返回 true 才上报该样本。库不强制采样，全量/概率/按 key 上限/只采异常
/// 都由业务决定（可使用 `sampling::*` 辅助或直接传自定义回调）。
using SamplePolicy = std::function<bool(const MetricSample& sample)>;

namespace sampling {
UVPP_API SamplePolicy All();
UVPP_API SamplePolicy None();
/// 对 metric name 做稳定哈希，按 `probability`（0..1）确定性采样。
UVPP_API SamplePolicy Probability(double probability);
/// 每个上报批次最多放行 `max_keys` 个指标（按注册顺序）。
UVPP_API SamplePolicy MaxKeys(std::size_t max_keys);
}  // namespace sampling

struct ReporterOptions {
  std::chrono::milliseconds interval{1000};
  /// true：counter/histogram 上报自上次上报以来的差量；false：上报累计值。
  bool delta = true;
  /// 空表示全量上报。
  SamplePolicy sample;
  /// 业务上报出口（可以是写本地文件、网络、队列等）；Reporter 不内置网络发送/重试。
  std::function<void(const ReportBatch&)> callback;
};

struct ReporterStats {
  std::uint64_t reports = 0;
  std::uint64_t emitted_samples = 0;
  std::uint64_t filtered_samples = 0;
  std::uint64_t callback_failures = 0;
};

/// 定时批量上报器：后台线程按 interval 拉取快照/差量并交给业务回调。
class UVPP_API Reporter {
 public:
  static Result<std::unique_ptr<Reporter>> Create(Registry* registry, ReporterOptions options);
  ~Reporter();
  Reporter(const Reporter&) = delete;
  Reporter& operator=(const Reporter&) = delete;

  /// 启动周期上报；重复调用幂等。
  int Start();
  /// 停止并回收线程；可在任意线程调用。
  void Stop();
  bool running() const noexcept;

  /// 立即同步构造一次上报并调用 callback（不依赖后台线程，便于测试/优雅停机补报）。
  int ReportNow();

  ReporterStats stats() const noexcept;

 private:
  Reporter(Registry* registry, ReporterOptions options);
  void Loop();
  ReportBatch BuildBatch();

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace metrics
}  // namespace uvpp
