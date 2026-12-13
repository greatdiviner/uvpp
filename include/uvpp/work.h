// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <functional>
#include <memory>

#include <uvpp/handle.h>
#include <uvpp/loop.h>

namespace uvpp {

/// uv_queue_work(): runs a blocking function on libuv's thread pool and reports
/// the result back on the loop thread.
///
/// A work request is not a libuv *handle* - it cannot be closed - so it does not
/// derive from uvpp::Handle. The request is freed automatically once the after
/// callback has run, no matter whether the Work object still exists at that
/// point:
///
///     auto work = Work::Submit(loop, [] { /* blocking work */ },
///                              [](int status) { /* back on the loop */ });
///
/// Nothing inside |work| may touch the loop or objects owned by it; it runs on a
/// thread pool thread.
class Work {
 public:
  using WorkFn = std::function<void()>;
  /// status is 0 on success, UV_ECANCELED after a successful Cancel().
  using AfterFn = std::function<void(int status)>;

  Work(Loop* loop, WorkFn work, AfterFn after = {});
  ~Work();

  Work(const Work&) = delete;
  Work& operator=(const Work&) = delete;

  static std::shared_ptr<Work> Submit(Loop* loop, WorkFn work, AfterFn after = {});

  /// Best effort: only succeeds while the item is still queued, not once the
  /// pool thread picked it up.
  bool Cancel();

  bool IsDone() const noexcept;

 private:
  struct State;

  static void OnWork(uv_work_t* request);
  static void OnAfterWork(uv_work_t* request, int status);

  State* state_ = nullptr;
};

}  // namespace uvpp
