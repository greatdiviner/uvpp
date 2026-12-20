// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/export.h>
#include <uvpp/loop.h>
#include <uvpp/timer.h>

#include <chrono>
#include <coroutine>
#include <exception>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace uvpp {

template <class T>
class Task;

namespace detail {

/// Shared half of every Task promise: continuation, detach flag and the final
/// suspend point that decides who runs next.
///
/// The frame is *not* destroyed at the final suspend point of an awaited task:
/// the Task object that owns it is what destroys it, right after the awaiting
/// coroutine consumed the value. A detached task (UVPP_GO) has no owner, so it
/// destroys its own frame instead - which is the standard way to implement
/// fire-and-forget coroutines and makes `defer` run at that exact moment.
struct TaskPromiseBase {
  std::coroutine_handle<> continuation{};
  bool detached = false;

  std::suspend_always initial_suspend() noexcept { return {}; }

  struct FinalAwaiter {
    bool await_ready() const noexcept { return false; }

    template <class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
      Promise& promise = handle.promise();
      if (promise.detached) {
        handle.destroy();
        return std::noop_coroutine();
      }
      if (promise.continuation) {
        return std::exchange(promise.continuation, {});
      }
      // Nobody awaits us and nobody detached us: stay suspended, the owner
      // Task destroys the frame.
      return std::noop_coroutine();
    }

    void await_resume() const noexcept {}
  };

  FinalAwaiter final_suspend() noexcept { return {}; }

  /// uvpp is built without exceptions, so this is unreachable in a library-only
  /// program. It exists because the language requires it, and it terminates
  /// rather than silently continuing with a broken frame.
  void unhandled_exception() noexcept { std::terminate(); }
};

}  // namespace detail

/// A lazy coroutine that produces a T.
///
/// Lazy: nothing runs until it is co_awaited or handed to Spawn()/UVPP_GO().
/// Move-only, and the frame is destroyed by the destructor when nobody consumed
/// it - which is what makes a dropped task run its `defer` blocks.
///
/// Errors are returned as values (int codes); there is no exception path in or
/// out of a Task.
///
///     Task<int> Fetch(Tcp* tcp) {
///       int rc = co_await ConnectTo(tcp, Endpoint::FromString("127.0.0.1:80"));
///       if (rc < 0) co_return rc;
///       co_return co_await WriteTo(tcp, "GET / HTTP/1.0\r\n\r\n");
///     }
template <class T>
class Task {
 public:
  struct promise_type : detail::TaskPromiseBase {
    void return_value(T value) { result.emplace(std::move(value)); }

    Task get_return_object() noexcept {
      return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    std::optional<T> result;
  };

  using Handle = std::coroutine_handle<promise_type>;

  Task() noexcept = default;

  Task(Task&& other) noexcept : handle_(std::exchange(other.handle_, Handle{})) {}

  Task& operator=(Task&& other) noexcept {
    if (this != &other) {
      Destroy();
      handle_ = std::exchange(other.handle_, Handle{});
    }
    return *this;
  }

  ~Task() { Destroy(); }

  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  bool valid() const noexcept { return static_cast<bool>(handle_); }
  bool done() const noexcept { return handle_ && handle_.done(); }

  /// Gives up ownership of the frame. The caller must resume() or destroy() it.
  Handle release() noexcept { return std::exchange(handle_, Handle{}); }

  // --- awaiter --------------------------------------------------------------

  bool await_ready() const noexcept { return !handle_ || handle_.done(); }

  std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) noexcept {
    handle_.promise().continuation = awaiting;
    return handle_;  // symmetric transfer: the child starts running now
  }

  T await_resume() {
    // Precondition: this Task owns a frame that ran to completion. Awaiting a
    // moved-from Task is a programming error - valid() is the test.
    T value = std::move(*handle_.promise().result);
    handle_.promise().result.reset();
    return value;
  }

 private:
  explicit Task(Handle handle) noexcept : handle_(handle) {}

  void Destroy() noexcept {
    if (handle_) {
      handle_.destroy();
      handle_ = Handle{};
    }
  }

  Handle handle_{};
};

/// Task<void>: same contract, no value.
template <>
class Task<void> {
 public:
  struct promise_type : detail::TaskPromiseBase {
    void return_void() noexcept {}

    Task get_return_object() noexcept {
      return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }
  };

  using Handle = std::coroutine_handle<promise_type>;

  Task() noexcept = default;

  Task(Task&& other) noexcept : handle_(std::exchange(other.handle_, Handle{})) {}

  Task& operator=(Task&& other) noexcept {
    if (this != &other) {
      Destroy();
      handle_ = std::exchange(other.handle_, Handle{});
    }
    return *this;
  }

  ~Task() { Destroy(); }

  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  bool valid() const noexcept { return static_cast<bool>(handle_); }
  bool done() const noexcept { return handle_ && handle_.done(); }

  Handle release() noexcept { return std::exchange(handle_, Handle{}); }

  bool await_ready() const noexcept { return !handle_ || handle_.done(); }

  std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) noexcept {
    handle_.promise().continuation = awaiting;
    return handle_;
  }

  void await_resume() noexcept {}

 private:
  explicit Task(Handle handle) noexcept : handle_(handle) {}

  void Destroy() noexcept {
    if (handle_) {
      handle_.destroy();
      handle_ = Handle{};
    }
  }

  Handle handle_{};
};

/// Starts |task| as a detached coroutine on |loop|: fire and forget, like `go`.
///
/// The task runs on the loop thread. Called from that thread it starts
/// immediately, from anywhere else it is queued; if the loop is already shutting
/// down the task is destroyed without running (its `defer` blocks still run).
///
/// There is no join and no cancellation: a detached task owns its own frame and
/// destroys it when it finishes. Close the loop to stop everything.
template <class T>
void Spawn(Loop* loop, Task<T> task) {
  if (!task.valid()) {
    return;
  }

  auto holder = std::make_shared<Task<T>>(std::move(task));
  auto start = [holder]() {
    auto handle = holder->release();
    if (!handle) {
      return;
    }
    handle.promise().detached = true;
    handle.resume();  // the frame destroys itself at final_suspend()
  };

  if (loop == nullptr) {
    auto handle = holder->release();
    if (handle) {
      handle.destroy();
    }
    return;
  }
  if (loop->IsLoopThread()) {
    start();
    return;
  }
  if (loop->Post(start)) {
    return;
  }
  // Loop is shutting down: nobody will ever run the body.
  auto handle = holder->release();
  if (handle) {
    handle.destroy();
  }
}

/// Runs the body at scope exit - including when the scope is a coroutine frame
/// that is being destroyed, which is what makes it behave like Go's defer.
///
/// The body may not co_await: it is a plain lambda, synchrounous by design, so
/// that cleanup never suspends while the owning frame is going away.
template <class F>
class DeferScope {
 public:
  explicit DeferScope(F f) noexcept : f_(std::move(f)) {}

  ~DeferScope() {
    if (active_) {
      f_();
    }
  }

  DeferScope(const DeferScope&) = delete;
  DeferScope& operator=(const DeferScope&) = delete;

  /// Cancels the deferred call.
  void Dismiss() noexcept { active_ = false; }

 private:
  F f_;
  bool active_ = true;
};

template <class F>
[[nodiscard]] DeferScope<F> MakeDefer(F f) noexcept(std::is_nothrow_move_constructible_v<F>) {
  return DeferScope<F>(std::move(f));
}

/// Suspends the coroutine for |delay|. Returns immediately for <= 0.
class UVPP_API SleepAwaiter {
 public:
  SleepAwaiter(Loop* loop, std::chrono::milliseconds delay) noexcept;

  bool await_ready() const noexcept { return delay_.count() <= 0; }
  bool await_suspend(std::coroutine_handle<> handle);
  void await_resume() const noexcept {}

 private:
  Loop* loop_ = nullptr;
  std::chrono::milliseconds delay_;
  std::shared_ptr<Timer> timer_;
  std::coroutine_handle<> handle_{};
};

inline SleepAwaiter Sleep(Loop* loop, std::chrono::milliseconds delay) noexcept {
  return SleepAwaiter(loop, delay);
}

/// Yields to the loop: the coroutine resumes on a later tick, after the tasks
/// already queued (the cooperative equivalent of `runtime.Gosched()`).
///
/// Named SchedYield() and not Yield(): <windows.h>/winnt.h defines a function
/// like macro called Yield(), so a public name of that spelling would be
/// rewritten away in every consumer that includes Windows headers.
class UVPP_API YieldAwaiter {
 public:
  explicit YieldAwaiter(Loop* loop) noexcept : loop_(loop) {}

  bool await_ready() const noexcept { return loop_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  void await_resume() const noexcept {}

 private:
  Loop* loop_ = nullptr;
};

inline YieldAwaiter SchedYield(Loop* loop) noexcept { return YieldAwaiter(loop); }

}  // namespace uvpp

/// Starts a detached task on a loop: `UVPP_GO(loop, Body(loop, conn));`
///
/// Deliberately macro-based and prefixed instead of a lowercase `go`: `go` is a
/// perfectly ordinary variable name, and a function-like macro with that name
/// would break unrelated code in every translation unit that includes this
/// header.
#define UVPP_GO(loop, ...) ::uvpp::Spawn((loop), (__VA_ARGS__))

#define UVPP_DEFER_CAT_INNER(a, b) a##b
#define UVPP_DEFER_CAT(a, b) UVPP_DEFER_CAT_INNER(a, b)

/// Runs the statement at scope exit: `UVPP_DEFER(client->Close());`
///
/// Works in ordinary functions and in coroutines (the scope then ends when the
/// frame is destroyed). Multiple defers run in reverse order of declaration,
/// like Go. __COUNTER__ keeps several defers on one line distinct.
#define UVPP_DEFER(...)                                                              \
  [[maybe_unused]] auto UVPP_DEFER_CAT(uvpp_defer_, __COUNTER__) =                    \
      ::uvpp::MakeDefer([&]() { __VA_ARGS__; })
