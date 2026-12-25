// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/tlv.h>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace trace {

/// 128 位链路追踪 ID（32 个小写十六进制字符）。只作为诊断标签，绝不作为鉴权依据。
struct UVPP_API TraceId {
  std::uint64_t hi = 0;
  std::uint64_t lo = 0;

  bool valid() const noexcept { return hi != 0 || lo != 0; }
  /// 32 位小写十六进制；无效 ID 返回 32 个 '0'。
  std::string ToHex() const;
  /// 解析 32 位十六进制（大小写均可）；长度错误/非十六进制返回 `UV_EINVAL`。
  static Result<TraceId> Parse(std::string_view hex);
  /// 生成随机 128 位 trace id（等价于 `trace::Generate()`）。
  static TraceId Generate();

  friend bool operator==(const TraceId& a, const TraceId& b) noexcept {
    return a.hi == b.hi && a.lo == b.lo;
  }
  friend bool operator!=(const TraceId& a, const TraceId& b) noexcept { return !(a == b); }
};

/// 生成随机 128 位 ID（系统随机源；失败时退化为单调时钟 + 进程内计数混合，仍非全零）。
UVPP_API TraceId Generate();

/// 64 位 span id（16 位小写十六进制）。0 表示无效。
struct UVPP_API SpanId {
  std::uint64_t value = 0;

  bool valid() const noexcept { return value != 0; }
  std::string ToHex() const;
  static Result<SpanId> Parse(std::string_view hex);
  static SpanId Generate();

  friend bool operator==(const SpanId& a, const SpanId& b) noexcept {
    return a.value == b.value;
  }
  friend bool operator!=(const SpanId& a, const SpanId& b) noexcept {
    return a.value != b.value;
  }
};

/// W3C Trace Context 风格的 span 上下文；日志自动读取它填充 trace/span 字段。
struct UVPP_API SpanContext {
  TraceId trace{};
  SpanId span{};
  SpanId parent{};
  std::uint8_t flags = 0x01;

  bool valid() const noexcept { return trace.valid() && span.valid(); }
};

/// 当前线程/协程上下文：有有效 span 时优先于仅设置 trace id 的旧 `Scope`。
UVPP_API SpanContext CurrentSpanContext() noexcept;

/// RAII 设置当前 span 上下文，同时让 `trace::Current()` 返回它的 trace id；析构恢复。
class UVPP_API SpanScope {
 public:
  explicit SpanScope(SpanContext context) noexcept;
  SpanScope(TraceId trace, SpanId span, SpanId parent = {}) noexcept;
  ~SpanScope();
  SpanScope(const SpanScope&) = delete;
  SpanScope& operator=(const SpanScope&) = delete;

  const SpanContext& context() const noexcept { return context_; }

 private:
  SpanContext context_;
  SpanContext previous_span_;
  TraceId previous_trace_;
};

/// 解析 W3C `traceparent`：`00-<32hex trace>-<16hex span>-<2hex flags>`。
/// 非法版本/全零 trace 或 span/长度不符返回 `UV_EINVAL`。
UVPP_API Result<SpanContext> ParseTraceparent(std::string_view value);

/// 生成规范 `traceparent` 字符串；无效上下文返回空串。
UVPP_API std::string FormatTraceparent(const SpanContext& context);

/// 诊断事件：节点名 + 消息 + 产生时的 trace id。
struct UVPP_API Event {
  TraceId trace;
  std::string node;
  std::string message;
  std::uint64_t timestamp_ns = 0;
};

/// 线程安全的进程内事件记录器（测试/诊断用，不引入 OpenTelemetry/OTLP）。
class UVPP_API Recorder {
 public:
  /// 用当前线程 trace 上下文记录一条事件。
  void Log(std::string node, std::string message);
  /// 显式指定 trace id 记录（节点自行从 carrier 解出后使用）。
  void LogWith(const TraceId& trace, std::string node, std::string message);
  /// 拷贝当前全部事件。
  std::vector<Event> Events() const;
  std::size_t size() const;
  void Clear();
  /// 过滤：返回同一 trace id 的全部事件，按记录顺序。
  std::vector<Event> ForTrace(const TraceId& trace) const;

 private:
  mutable std::mutex mutex_;
  std::vector<Event> events_;
};

/// 线程局部当前 trace 上下文；`Scope` RAII 设置/恢复。
UVPP_API TraceId Current() noexcept;
UVPP_API void SetCurrent(TraceId id) noexcept;
class UVPP_API Scope {
 public:
  explicit Scope(TraceId id) noexcept : previous_(Current()) { SetCurrent(id); }
  ~Scope() { SetCurrent(previous_); }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  TraceId previous_;
};

/// 跨节点文本头/载体：键固定为 `x-uvpp-trace-id`。
inline constexpr const char* kHeaderName = "x-uvpp-trace-id";
using Carrier = std::map<std::string, std::string>;
/// 把 trace id 写进 carrier（空/无效 id 时移除键）。
UVPP_API void Inject(const TraceId& id, Carrier* carrier);
/// 从 carrier 提取 trace id；缺失或非法返回无效 id（不报错，坏头按无 trace 处理）。
UVPP_API TraceId Extract(const Carrier& carrier);

/// 把 trace id 写入 TLV 字段（tag `signaling::tags::kTraceId` 的语义等价物，
/// 这里使用通用 tag 值 0x7F，仅在本模块读写）。
inline constexpr std::uint32_t kTlvTag = 0x7F;
UVPP_API void WriteField(tlv::Writer* writer, const TraceId& id);
/// 从 TLV map 提取 trace id；缺失/非法返回无效 id。
UVPP_API TraceId ReadField(const tlv::Map& map);

}  // namespace trace
}  // namespace uvpp
