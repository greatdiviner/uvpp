// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <uvpp/core/loop.h>

namespace uvpp {

/// An event loop that lives on its own thread.
///
/// Start() spawns the thread (uv_thread_create - a plain C call that cannot
/// throw), Stop() asks the loop to leave Run(), Join() waits for it. The
/// destructor does Stop() + Join(); the Loop itself is destroyed on the thread
/// that owns this object *after* the loop thread has exited, so no libuv call
/// ever races with another thread.
///
/// Every handle must be created on the loop thread; MakeOnLoop() does that for
/// you:
///
///     uvpp::LoopThread thread("worker");
///     int rc = thread.Start();
///     auto timer = thread.MakeOnLoop<uvpp::Timer>(&rc);
///
/// Stop() may be called from the loop thread itself (for instance from a task);
/// in that case Join() is a no-op to avoid joining the current thread.
class UVPP_API LoopThread {
 public:
  // Same GCC 11 constraint as Loop::Create(): no `Loop::Options options = {}`.
  explicit LoopThread(std::string name = {});
  LoopThread(std::string name, Loop::Options options);
  ~LoopThread();

  LoopThread(const LoopThread&) = delete;
  LoopThread& operator=(const LoopThread&) = delete;

  /// Creates the loop and starts the thread. Returns 0, or a negative libuv
  /// code when the loop or the thread could not be created (UV_EALREADY when
  /// already started).
  int Start();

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
  ///
  /// |Args| are forwarded to T::Create(); the trailing `int* error` parameter is
  /// mandatory so the failure code travels back to the caller:
  ///
  ///     int rc = 0;
  ///     auto timer = thread.MakeOnLoop<uvpp::Timer>(&rc);
  template <typename T, typename... Args>
  std::shared_ptr<T> MakeOnLoop(Args&&... args) {
    std::shared_ptr<T> result;
    const bool ok = RunInLoopSync([this, &result, &args...]() {
      result = T::Create(args...);
    });
    if (!ok) {
      return nullptr;
    }
    return result;
  }

  const std::string& name() const noexcept { return name_; }

 private:
  static void ThreadEntry(void* arg);
  void ThreadMain();

  std::string name_;
  Loop::Options options_;

  std::mutex mutex_;
  std::shared_ptr<Loop> loop_;
  std::atomic<Loop*> loop_ptr_{nullptr};
  uv_thread_t thread_{};
  bool started_ = false;
};

}  // namespace uvpp
