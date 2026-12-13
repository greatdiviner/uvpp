// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uv.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <uvpp/loop.h>

namespace uvpp {

/// An event loop that lives on its own thread.
///
/// Start() spawns the thread, Stop() asks the loop to leave Run(), Join() waits
/// for it. The destructor does Stop() + Join(); the Loop itself is destroyed on
/// the thread that owns this object *after* the loop thread has exited, so no
/// libuv call ever races with another thread.
///
/// Every handle must be created on the loop thread; MakeOnLoop() does that for
/// you:
///
///     uvpp::LoopThread thread("worker");
///     thread.Start();
///     auto timer = thread.MakeOnLoop<uvpp::Timer>(thread.loop());
///
/// Stop() may be called from the loop thread itself (for instance from a task);
/// in that case Join() is a no-op to avoid joining the current thread.
class LoopThread {
 public:
  explicit LoopThread(std::string name = {}, Loop::Options options = {});
  ~LoopThread();

  LoopThread(const LoopThread&) = delete;
  LoopThread& operator=(const LoopThread&) = delete;

  /// Starts the thread. Throws uvpp::Error when the loop cannot be created.
  void Start();

  /// Thread-safe, idempotent.
  void Stop();

  /// Waits for the loop thread to finish. No-op when called on the loop thread.
  void Join();

  bool IsRunning() const noexcept;

  /// Valid from Start() until Join() (null before Start() and afterwards).
  Loop* loop() const noexcept { return loop_ptr_.load(std::memory_order_acquire); }

  bool Post(Loop::Task task);
  bool RunInLoopSync(Loop::Task task, std::chrono::milliseconds timeout = std::chrono::seconds(5));

  /// Creates a handle on the loop thread and returns it.
  /// |Args| are forwarded to the handle constructor.
  template <typename T, typename... Args>
  std::shared_ptr<T> MakeOnLoop(Args&&... args) {
    std::shared_ptr<T> result;
    const bool ok = RunInLoopSync([this, &result, &args...]() {
      result = std::make_shared<T>(args...);
    });
    if (!ok) {
      return nullptr;
    }
    return result;
  }

  const std::string& name() const noexcept { return name_; }

 private:
  static void ThreadMain(const std::shared_ptr<Loop>& loop, const std::string& name);

  std::string name_;
  Loop::Options options_;

  std::mutex mutex_;
  std::shared_ptr<Loop> loop_;
  std::atomic<Loop*> loop_ptr_{nullptr};
  std::thread thread_;
};

}  // namespace uvpp
