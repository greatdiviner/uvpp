// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file tap.h
/// @brief Non-invasive traffic mirroring decorator for any `Stream` (v3.73, opt-in).
///
/// `tap::Tap` wraps a `Stream` and forwards every operation unchanged.  When
/// explicitly enabled it copies read/written chunks to a synchronous sink
/// according to deterministic sampling and a capture-byte budget.  The sink is
/// an observer only: it never sees exceptions, never changes results, and
/// disabling the tap makes the decorator a plain pass-through.

#include <uvpp/core/buffer.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/context.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#if defined(UVPP_HAS_TAP) && UVPP_HAS_TAP

namespace uvpp {
namespace tap {

enum class Direction : std::uint8_t {
  kInbound = 0,   ///< bytes delivered by Read()
  kOutbound = 1,  ///< bytes accepted by WriteV()/WriteShared()
};

UVPP_API const char* DirectionName(Direction direction) noexcept;

struct UVPP_API Event {
  std::uint64_t sequence = 0;       ///< per-Tap monotonically increasing capture sequence
  Direction direction = Direction::kInbound;
  std::uint64_t timestamp_ns = 0;   ///< MonotonicNanos() at capture
  transport::ConnectionContext context;
  std::string data;                 ///< captured bytes (possibly truncated to budget)
  bool truncated = false;
};

/// Synchronous observer; must not block.  It is invoked after the original
/// operation succeeded and cannot influence its result.
using Sink = std::function<void(const Event&)>;

struct UVPP_API Options {
  /// Master switch.  Default off: Wrap() still decorates, but captures nothing.
  bool enabled = false;
  /// Deterministic sampling: capture the 1st, (1+every)-th, ... event.
  /// 0 is rejected; 1 captures every event.
  std::uint32_t sample_every = 1;
  /// Total bytes copied to events over the tap's lifetime (0 = unlimited).
  std::size_t max_capture_bytes = 64 * 1024;
  /// Optional capture filter by connection tag ("按标签采样").
  bool filter_by_tag = false;
  transport::ConnectionTag required_tag = transport::ConnectionTag::kUnknown;
  /// Copied into every captured event (role/tenant/transport labels).
  transport::ConnectionContext context;
};

struct UVPP_API Stats {
  std::uint64_t events_seen = 0;         ///< enabled events that passed tag filter
  std::uint64_t captured_events = 0;     ///< sink actually invoked
  std::uint64_t captured_bytes = 0;
  std::uint64_t sampled_out = 0;         ///< skipped by sample_every
  std::uint64_t suppressed_events = 0;   ///< dropped after capture budget exhausted
  std::uint64_t truncated_events = 0;    ///< captured with data truncated
  std::uint64_t tag_filtered = 0;        ///< skipped by required_tag filter
};

class UVPP_API Tap final : public Stream {
 public:
  static Result<std::shared_ptr<Tap>> Wrap(std::shared_ptr<Stream> inner, Sink sink,
                                           Options options = {});

  void SetEnabled(bool enabled) noexcept { options_.enabled = enabled; }
  bool enabled() const noexcept { return options_.enabled; }
  void SetSink(Sink sink) { sink_ = std::move(sink); }
  /// 0 is ignored (keeps the previous value).
  void SetSampleEvery(std::uint32_t every) noexcept {
    if (every != 0) options_.sample_every = every;
  }
  const Options& options() const noexcept { return options_; }
  Stats stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = {}; }
  const std::shared_ptr<Stream>& inner() const noexcept { return inner_; }

  Loop* loop() const noexcept override { return inner_->loop(); }
  bool IsOpen() const noexcept override { return inner_->IsOpen(); }
  std::string LocalName() const override { return inner_->LocalName(); }
  std::string PeerName() const override { return inner_->PeerName(); }
  Endpoint local_endpoint() const override { return inner_->local_endpoint(); }
  Endpoint peer_endpoint() const override { return inner_->peer_endpoint(); }

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;
  std::size_t WriteQueueSize() const noexcept override { return inner_->WriteQueueSize(); }
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override {
    co_return co_await inner_->Drain(low, token);
  }
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override {
    inner_->SetWritePool(std::move(pool));
  }
  Task<Result<void>> Shutdown(CancelToken token = {}) override {
    co_return co_await inner_->Shutdown(token);
  }
  Task<Result<void>> WaitClosed(CancelToken token = {}) override {
    co_return co_await inner_->WaitClosed(token);
  }
  void Close() noexcept override { inner_->Close(); }

 private:
  Tap(std::shared_ptr<Stream> inner, Sink sink, Options options);
  void Capture(Direction direction, std::string_view data);

  std::shared_ptr<Stream> inner_;
  Sink sink_;
  Options options_;
  Stats stats_;
  std::uint64_t next_sequence_ = 0;
};

}  // namespace tap
}  // namespace uvpp

#endif  // UVPP_HAS_TAP
