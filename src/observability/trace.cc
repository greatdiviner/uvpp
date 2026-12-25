// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/trace.h>

#include <uv.h>

#include <uvpp/core/clock.h>
#include <uvpp/platform/random.h>

#include <atomic>
#include <cctype>
#include <chrono>

namespace uvpp {
namespace trace {

namespace {

thread_local TraceId g_current{};
thread_local SpanContext g_span{};

int HexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

}  // namespace

std::string TraceId::ToHex() const {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out(32, '0');
  std::uint64_t parts[2] = {hi, lo};
  for (int p = 0; p < 2; ++p) {
    for (int i = 0; i < 16; ++i) {
      out[static_cast<std::size_t>(p * 16 + (15 - i))] =
          kDigits[(parts[p] >> (i * 4)) & 0xF];
    }
  }
  return out;
}

Result<TraceId> TraceId::Parse(std::string_view hex) {
  if (hex.size() != 32) return uvpp::Error(UV_EINVAL);
  TraceId id;
  for (std::size_t i = 0; i < 8; ++i) {
    const int a = HexValue(hex[i * 2]);
    const int b = HexValue(hex[i * 2 + 1]);
    if (a < 0 || b < 0) return uvpp::Error(UV_EINVAL);
    id.hi = (id.hi << 8) | static_cast<std::uint64_t>((a << 4) | b);
  }
  for (std::size_t i = 0; i < 8; ++i) {
    const int a = HexValue(hex[16 + i * 2]);
    const int b = HexValue(hex[16 + i * 2 + 1]);
    if (a < 0 || b < 0) return uvpp::Error(UV_EINVAL);
    id.lo = (id.lo << 8) | static_cast<std::uint64_t>((a << 4) | b);
  }
  return id;
}

TraceId Generate() {
  TraceId id;
  std::uint8_t bytes[16] = {};
  const int rc = RandomBytes(bytes, sizeof(bytes));
  if (rc >= 0) {
    for (int i = 0; i < 8; ++i) {
      id.hi = (id.hi << 8) | bytes[i];
      id.lo = (id.lo << 8) | bytes[i + 8];
    }
  }
  if (!id.valid()) {
    static std::atomic<std::uint64_t> counter{0};
    const std::uint64_t now = MonotonicNanos();
    id.hi = now ^ 0x9e3779b97f4a7c15ULL;
    id.lo = (counter.fetch_add(1) + 1) * 0xbf58476d1ce4e5b9ULL;
    if (!id.valid()) id.lo = 1;
  }
  return id;
}

TraceId TraceId::Generate() { return trace::Generate(); }

std::string SpanId::ToHex() const {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out(16, '0');
  for (int i = 0; i < 16; ++i) {
    out[static_cast<std::size_t>(15 - i)] = kDigits[(value >> (i * 4)) & 0xF];
  }
  return out;
}

Result<SpanId> SpanId::Parse(std::string_view hex) {
  if (hex.size() != 16) return uvpp::Error(UV_EINVAL);
  SpanId id;
  for (std::size_t i = 0; i < 8; ++i) {
    const int a = HexValue(hex[i * 2]);
    const int b = HexValue(hex[i * 2 + 1]);
    if (a < 0 || b < 0) return uvpp::Error(UV_EINVAL);
    id.value = (id.value << 8) | static_cast<std::uint64_t>((a << 4) | b);
  }
  return id;
}

SpanId SpanId::Generate() {
  SpanId id;
  std::uint8_t bytes[8] = {};
  const int rc = RandomBytes(bytes, sizeof(bytes));
  if (rc >= 0) {
    for (int i = 0; i < 8; ++i) id.value = (id.value << 8) | bytes[i];
  }
  if (!id.valid()) {
    static std::atomic<std::uint64_t> counter{0};
    id.value = (counter.fetch_add(1) + 1) * 0x9e3779b97f4a7c15ULL;
    if (!id.valid()) id.value = 1;
  }
  return id;
}

SpanContext CurrentSpanContext() noexcept {
  SpanContext ctx = g_span;
  if (g_current.valid()) {
    if (!ctx.trace.valid()) {
      ctx.trace = g_current;
    } else if (ctx.trace != g_current) {
      // 旧 trace::Scope 覆盖了 trace id 时，span 仍可保留但 trace 以 Current() 为准。
      ctx.trace = g_current;
    }
  }
  return ctx;
}

SpanScope::SpanScope(SpanContext context) noexcept
    : context_(context), previous_span_(g_span), previous_trace_(g_current) {
  g_span = context_;
  if (context_.trace.valid()) g_current = context_.trace;
}

SpanScope::SpanScope(TraceId trace, SpanId span, SpanId parent) noexcept
    : SpanScope(SpanContext{trace, span, parent, 0x01}) {}

SpanScope::~SpanScope() {
  g_span = previous_span_;
  g_current = previous_trace_;
}

Result<SpanContext> ParseTraceparent(std::string_view value) {
  // 支持 version 00 的 55 字符规范格式；更高版本按规范为 55+ 字符，这里只接受标准 55 字符。
  if (value.size() != 55) return uvpp::Error(UV_EINVAL);
  if (value[2] != '-' || value[35] != '-' || value[52] != '-') return uvpp::Error(UV_EINVAL);
  const int v1 = HexValue(value[0]);
  const int v2 = HexValue(value[1]);
  if (v1 < 0 || v2 < 0) return uvpp::Error(UV_EINVAL);
  const unsigned version = static_cast<unsigned>((v1 << 4) | v2);
  if (version == 0xff) return uvpp::Error(UV_EINVAL);
  auto trace = TraceId::Parse(value.substr(3, 32));
  if (!trace) return uvpp::Error(UV_EINVAL);
  auto span = SpanId::Parse(value.substr(36, 16));
  if (!span) return uvpp::Error(UV_EINVAL);
  const int f1 = HexValue(value[53]);
  const int f2 = HexValue(value[54]);
  if (f1 < 0 || f2 < 0) return uvpp::Error(UV_EINVAL);
  if (!trace->valid() || !span->valid()) return uvpp::Error(UV_EINVAL);
  SpanContext ctx;
  ctx.trace = *trace;
  ctx.span = *span;
  ctx.flags = static_cast<std::uint8_t>((f1 << 4) | f2);
  return ctx;
}

std::string FormatTraceparent(const SpanContext& context) {
  if (!context.valid()) return {};
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(55);
  out += "00-";
  out += context.trace.ToHex();
  out += '-';
  out += context.span.ToHex();
  out += '-';
  out.push_back(kDigits[(context.flags >> 4) & 0xF]);
  out.push_back(kDigits[context.flags & 0xF]);
  return out;
}


TraceId Current() noexcept { return g_current; }
void SetCurrent(TraceId id) noexcept { g_current = id; }

void Recorder::Log(std::string node, std::string message) {
  LogWith(Current(), std::move(node), std::move(message));
}

void Recorder::LogWith(const TraceId& trace, std::string node, std::string message) {
  Event event;
  event.trace = trace;
  event.node = std::move(node);
  event.message = std::move(message);
  event.timestamp_ns = MonotonicNanos();
  const std::lock_guard<std::mutex> lock(mutex_);
  events_.push_back(std::move(event));
}

std::vector<Event> Recorder::Events() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return events_;
}

std::size_t Recorder::size() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return events_.size();
}

void Recorder::Clear() {
  const std::lock_guard<std::mutex> lock(mutex_);
  events_.clear();
}

std::vector<Event> Recorder::ForTrace(const TraceId& trace) const {
  const std::lock_guard<std::mutex> lock(mutex_);
  std::vector<Event> out;
  for (const Event& event : events_) {
    if (event.trace == trace) out.push_back(event);
  }
  return out;
}

void Inject(const TraceId& id, Carrier* carrier) {
  if (carrier == nullptr) return;
  if (id.valid()) {
    (*carrier)[kHeaderName] = id.ToHex();
  } else {
    carrier->erase(kHeaderName);
  }
}

TraceId Extract(const Carrier& carrier) {
  auto it = carrier.find(kHeaderName);
  if (it == carrier.end()) return TraceId{};
  auto parsed = TraceId::Parse(it->second);
  return parsed ? *parsed : TraceId{};
}

void WriteField(tlv::Writer* writer, const TraceId& id) {
  if (writer == nullptr || !id.valid()) return;
  writer->WriteBytes(kTlvTag, id.ToHex());
}

TraceId ReadField(const tlv::Map& map) {
  auto bytes = map.GetBytes(kTlvTag);
  if (!bytes) return TraceId{};
  auto parsed = TraceId::Parse(*bytes);
  return parsed ? *parsed : TraceId{};
}

}  // namespace trace
}  // namespace uvpp
