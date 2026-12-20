// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/task.h>

#include <utility>

namespace uvpp {

SleepAwaiter::SleepAwaiter(Loop* loop, std::chrono::milliseconds delay) noexcept
    : loop_(loop), delay_(delay) {}

bool SleepAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (loop_ == nullptr) {
    return false;
  }
  handle_ = handle;
  timer_ = loop_->RunAfter(delay_, [this]() {
    // Copy the timer first: resuming the coroutine may destroy this awaiter
    // (the frame it lives in was the only owner of the timer), and a Timer must
    // not be released from inside its own callback. keep_alive outlives
    // resume() and goes away right after the callback returns.
    auto keep_alive = timer_;
    handle_.resume();
    (void)keep_alive;
  });
  if (!timer_) {
    handle_ = {};
    return false;  // could not arm the timer: resume immediately
  }
  return true;
}

bool YieldAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (loop_ == nullptr) {
    return false;
  }
  // A failed Post() (loop shutting down, queue full) means "cannot yield right
  // now": returning false resumes the coroutine instead of parking it forever.
  return loop_->Post([handle]() { handle.resume(); });
}

}  // namespace uvpp
