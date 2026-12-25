// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/result.h>
#include <uvpp/core/timer.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>

namespace uvpp {
namespace stall {

/// loop 阻塞看门狗：心跳线程 + 每 loop 定时器推进时间戳，两者差超过阈值报警。
///
/// C++20 无栈协程没有独立栈，不存在 Guard Page / 栈溢出；真正要防的是某个回调做
/// 同步 IO/重计算把 loop 拖停，以及 `Task` 未被回收导致的帧泄漏。Watchdog 只
/// 做"卡住检测"（回调里绝对不能阻塞 loop），帧计数由 `Loop::Metrics::live_coroutines`
/// 暴露并在 `Alert` 中一并带出。
struct UVPP_API WatchdogOptions {
  /// 超过多久没有看到 loop 定时器心跳就报 stall。默认 200ms。
  std::chrono::milliseconds stall_threshold{200};
  /// 定时器/心跳线程轮询间隔。默认 20ms。
  std::chrono::milliseconds poll_interval{20};
};

struct UVPP_API WatchdogAlert {
  /// 检测到阻塞时距上次 loop 心跳的间隔。
  std::uint64_t gap_ns = 0;
  /// 当时 loop 上仍存活的协程帧数（`Loop::LiveCoroutines()`）。
  std::size_t live_coroutines = 0;
};

struct UVPP_API WatchdogStats {
  std::uint64_t stalls = 0;
  std::uint64_t max_gap_ns = 0;
  std::uint64_t last_gap_ns = 0;
  std::uint64_t loop_beats = 0;
  std::size_t live_coroutines = 0;
  bool running = false;
};

class UVPP_API Watchdog {
 public:
  using AlertCallback = std::function<void(const WatchdogAlert&)>;

  static Result<std::shared_ptr<Watchdog>> Create(Loop* loop, WatchdogOptions options = {},
                                                  AlertCallback on_stall = {});

  Watchdog(const Watchdog&) = delete;
  Watchdog& operator=(const Watchdog&) = delete;
  ~Watchdog();

  /// 必须在 loop 线程调用（创建定时器）。重复调用是幂等的。
  int Start();
  /// 可在任意线程调用：停止定时器并回收心跳线程。
  void Stop();
  bool running() const noexcept { return running_.load(std::memory_order_acquire); }
  WatchdogStats stats() const;

 private:
  Watchdog(Loop* loop, WatchdogOptions options, AlertCallback callback);
  void HeartbeatLoop();

  Loop* loop_;
  WatchdogOptions options_;
  AlertCallback callback_;
  std::shared_ptr<Timer> timer_;
  std::thread heartbeat_;
  std::atomic<bool> running_{false};
  std::atomic<std::uint64_t> last_beat_ns_{0};
  std::atomic<std::uint64_t> stalls_{0};
  std::atomic<std::uint64_t> max_gap_ns_{0};
  std::atomic<std::uint64_t> last_gap_ns_{0};
  std::atomic<std::uint64_t> beats_{0};
  std::atomic<bool> in_stall_{false};
  std::atomic<std::size_t> live_coroutines_{0};
};

}  // namespace stall
}  // namespace uvpp
