#pragma once

// Per-message profiler for the WebSocket echo path.
//
// The box this is tuned on has no `perf`, and every attempt to time a span that
// crosses a suspension point measured the *other* connections' waiting instead
// (see the CHANGELOG entries around v5.15.4 and v5.18.1). So the only usable
// measurements are spans with no `co_await` inside them - peek, unmask, encode,
// append, decode - and those are exactly what this counts.
//
// Runtime-gated by `UVPP_WS_PROF`: with the variable unset every instrumented
// site costs one predictable branch, which is why this can stay in the tree
// instead of behind a build option.
//
// Counters are only meaningful per process, single-threaded (the echo server is
// one loop on one thread).

#include <cstdint>

namespace uvpp {
namespace ws {
namespace detail {

struct ProfStats {
  std::uint64_t messages = 0;   // echo messages currently processed
  std::uint64_t peek = 0;       // frame peek + unmask, cycles
  std::uint64_t decode = 0;     // permessage-deflate inflate, cycles
  std::uint64_t write = 0;      // header build + batch append, cycles
  std::uint64_t encode = 0;     // permessage-deflate deflate, cycles
  std::uint64_t fills = 0;      // transport reads
  std::uint64_t read_bytes = 0;
};

/// True when `UVPP_WS_PROF` is set (read once).
bool ProfOn();

/// The counters for this process.
ProfStats& ProfStatsRef();

/// A cycle counter. On x86 this is `rdtsc`, which is what makes a 60-cycle span
/// measurable at all; elsewhere `uv_hrtime` in cycles at ~2.2 GHz.
std::uint64_t ProfCycles();

/// Effective TSC frequency in GHz, so the cycles can be read as microseconds.
double ProfTscGhz();

/// Prints "user-equivalent" cycles per message for each bucket. No-op when the
/// profiler is off.
void ProfDump();

/// RAII scoped accumulator: `ProfSpan span(&ProfStatsRef().peek);`.
struct ProfSpan {
  explicit ProfSpan(std::uint64_t* slot) : slot_(ProfOn() ? slot : nullptr) {
    if (slot_ != nullptr) start_ = ProfCycles();
  }
  ~ProfSpan() { Stop(); }

  /// Ends the span early (so one function can measure two disjoint spans).
  void Stop() {
    if (slot_ != nullptr) {
      *slot_ += ProfCycles() - start_;
      slot_ = nullptr;
    }
  }
  ProfSpan(const ProfSpan&) = delete;
  ProfSpan& operator=(const ProfSpan&) = delete;

 private:
  std::uint64_t* slot_ = nullptr;
  std::uint64_t start_ = 0;
};

}  // namespace detail
}  // namespace ws
}  // namespace uvpp
