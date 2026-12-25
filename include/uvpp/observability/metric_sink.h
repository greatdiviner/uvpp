// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstddef>
#include <string_view>

namespace uvpp {
namespace metrics {

/// Unified callback surface for counters, gauges, histograms and discrete events.
///
/// It is deliberately an abstract pull-free sink: modules call the methods below
/// at their own cadence and the application decides whether to batch, sample,
/// forward or drop. No third-party metrics dependency is pulled in.
///
/// Threading: a sink may be called from the loop thread or from an application
/// thread depending on the producer; implementations that are not thread-safe
/// must be wrapped by the caller. Calls are null-safe: a null sink means "off".
class UVPP_API MetricSink {
 public:
  virtual ~MetricSink() = default;

  /// Monotonic additive value. |labels| is an opaque label string supplied by
  /// the producer (for example "kind=tcp").
  virtual void OnCounter(std::string_view name, double value, std::string_view labels,
                         std::string_view unit) = 0;
  /// Instantaneous value.
  virtual void OnGauge(std::string_view name, double value, std::string_view labels,
                       std::string_view unit) = 0;
  /// One observation of a distribution.
  virtual void OnHistogram(std::string_view name, double value, std::string_view labels,
                           std::string_view unit) = 0;
  /// Discrete event with free-form detail.
  virtual void OnEvent(std::string_view name, std::string_view labels,
                       std::string_view detail) = 0;
};

/// A sink that ignores every point; useful as a default target.
class UVPP_API NullMetricSink final : public MetricSink {
 public:
  void OnCounter(std::string_view, double, std::string_view, std::string_view) override {}
  void OnGauge(std::string_view, double, std::string_view, std::string_view) override {}
  void OnHistogram(std::string_view, double, std::string_view, std::string_view) override {}
  void OnEvent(std::string_view, std::string_view, std::string_view) override {}
};

/// Convenience helpers that tolerate a null sink.
inline void EmitCounter(MetricSink* sink, std::string_view name, double value,
                        std::string_view labels = {}, std::string_view unit = {}) {
  if (sink != nullptr) sink->OnCounter(name, value, labels, unit);
}
inline void EmitGauge(MetricSink* sink, std::string_view name, double value,
                      std::string_view labels = {}, std::string_view unit = {}) {
  if (sink != nullptr) sink->OnGauge(name, value, labels, unit);
}
inline void EmitHistogram(MetricSink* sink, std::string_view name, double value,
                          std::string_view labels = {}, std::string_view unit = {}) {
  if (sink != nullptr) sink->OnHistogram(name, value, labels, unit);
}
inline void EmitEvent(MetricSink* sink, std::string_view name, std::string_view labels = {},
                      std::string_view detail = {}) {
  if (sink != nullptr) sink->OnEvent(name, labels, detail);
}

}  // namespace metrics
}  // namespace uvpp