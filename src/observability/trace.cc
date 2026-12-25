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
  if (hex.size() != 32) return Error(UV_EINVAL);
  TraceId id;
  for (std::size_t i = 0; i < 8; ++i) {
    const int a = HexValue(hex[i * 2]);
    const int b = HexValue(hex[i * 2 + 1]);
    if (a < 0 || b < 0) return Error(UV_EINVAL);
    id.hi = (id.hi << 8) | static_cast<std::uint64_t>((a << 4) | b);
  }
  for (std::size_t i = 0; i < 8; ++i) {
    const int a = HexValue(hex[16 + i * 2]);
    const int b = HexValue(hex[16 + i * 2 + 1]);
    if (a < 0 || b < 0) return Error(UV_EINVAL);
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
