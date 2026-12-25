// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/stall.h>

#include <uvpp/core/clock.h>

#include <algorithm>
#include <utility>

namespace uvpp {
namespace stall {

Result<std::shared_ptr<Watchdog>> Watchdog::Create(Loop* loop, WatchdogOptions options,
                                                   AlertCallback on_stall) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.stall_threshold.count() <= 0 || options.poll_interval.count() <= 0) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<Watchdog>(new Watchdog(loop, options, std::move(on_stall)));
}

Watchdog::Watchdog(Loop* loop, WatchdogOptions options, AlertCallback callback)
    : loop_(loop), options_(options), callback_(std::move(callback)) {}

Watchdog::~Watchdog() { Stop(); }

int Watchdog::Start() {
  if (running_.load(std::memory_order_acquire)) return 0;
  if (loop_ == nullptr) return UV_EINVAL;
  int error = 0;
  timer_ = Timer::Create(loop_, &error);
  if (!timer_) return error != 0 ? error : UV_ENOMEM;
  last_beat_ns_.store(MonotonicNanos(), std::memory_order_release);
  stalls_.store(0);
  max_gap_ns_.store(0);
  last_gap_ns_.store(0);
  beats_.store(0);
  in_stall_.store(false);
  const int started = timer_->Start(options_.poll_interval, options_.poll_interval, [this]() {
    const std::uint64_t now = MonotonicNanos();
    const std::uint64_t previous = last_beat_ns_.exchange(now, std::memory_order_acq_rel);
    const std::uint64_t gap = previous != 0 && now > previous ? now - previous : 0;
    last_gap_ns_.store(gap, std::memory_order_relaxed);
    std::uint64_t seen = max_gap_ns_.load(std::memory_order_relaxed);
    while (gap > seen && !max_gap_ns_.compare_exchange_weak(seen, gap)) {
    }
    ++beats_;
    live_coroutines_.store(loop_->LiveCoroutines(), std::memory_order_relaxed);
  });
  if (started < 0) {
    timer_.reset();
    return started;
  }
  running_.store(true, std::memory_order_release);
  heartbeat_ = std::thread([this]() { HeartbeatLoop(); });
  return 0;
}

void Watchdog::Stop() {
  if (!running_.exchange(false, std::memory_order_acq_rel)) {
    if (heartbeat_.joinable()) heartbeat_.join();
    return;
  }
  if (heartbeat_.joinable()) heartbeat_.join();
  if (timer_) {
    auto timer = std::move(timer_);
    if (loop_ == nullptr || !loop_->RunInLoop([timer]() {
          if (timer) timer->Stop();
        })) {
      // Loop 已停或投递失败时只能直接丢弃；Timer 析构会走 Handle 的关闭路径。
      if (timer) timer->Stop();
    }
  }
}

void Watchdog::HeartbeatLoop() {
  const std::uint64_t threshold = static_cast<std::uint64_t>(options_.stall_threshold.count()) *
                                  1'000'000ULL;
  const auto sleep_for = std::max(options_.poll_interval / 2, std::chrono::milliseconds(1));
  while (running_.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(sleep_for);
    if (!running_.load(std::memory_order_acquire)) break;
    const std::uint64_t now = MonotonicNanos();
    const std::uint64_t last = last_beat_ns_.load(std::memory_order_acquire);
    const std::uint64_t gap = last != 0 && now > last ? now - last : 0;
    if (gap > threshold) {
      last_gap_ns_.store(gap, std::memory_order_relaxed);
      std::uint64_t seen = max_gap_ns_.load(std::memory_order_relaxed);
      while (gap > seen && !max_gap_ns_.compare_exchange_weak(seen, gap)) {
      }
      if (!in_stall_.exchange(true, std::memory_order_acq_rel)) {
        ++stalls_;
        WatchdogAlert alert;
        alert.gap_ns = gap;
        alert.live_coroutines = loop_->LiveCoroutines();
        live_coroutines_.store(alert.live_coroutines, std::memory_order_relaxed);
        if (callback_) callback_(alert);
      }
    } else {
      in_stall_.store(false, std::memory_order_release);
    }
  }
}

WatchdogStats Watchdog::stats() const {
  WatchdogStats out;
  out.stalls = stalls_.load(std::memory_order_relaxed);
  out.max_gap_ns = max_gap_ns_.load(std::memory_order_relaxed);
  out.last_gap_ns = last_gap_ns_.load(std::memory_order_relaxed);
  out.loop_beats = beats_.load(std::memory_order_relaxed);
  out.live_coroutines = live_coroutines_.load(std::memory_order_relaxed);
  out.running = running_.load(std::memory_order_acquire);
  return out;
}

}  // namespace stall
}  // namespace uvpp
