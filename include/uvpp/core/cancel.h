// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/detail/frame_pool.h>
#include <uvpp/core/export.h>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace uvpp {

class Loop;

/// Why a token was cancelled. `reason` is 0 while live, otherwise a libuv
/// error code (default `UV_ECANCELED`) or an application-defined code; `text`
/// is an optional static string owned by the caller. A child derived from a
/// cancelled parent inherits the parent's whole cause.
struct CancelCause {
  int reason = 0;
  const char* text = nullptr;

  bool cancelled() const noexcept { return reason != 0; }
};


namespace detail {

/// One pending operation, shared between an awaiter and the libuv callback that
/// completes it.
///
/// The callback owns a shared_ptr to it, the awaiter owns another one. That is
/// what makes abandoning an operation safe: if the coroutine frame goes away
/// while the request is still in flight (loop teardown, a failed join), the
/// slot is a null handle and the late callback simply completes an Op nobody is
/// waiting for - instead of resuming a freed frame, which is the classic way
/// coroutine wrappers crash.
struct UVPP_API Op {
  std::coroutine_handle<> handle{};
  bool completed = false;
  Loop* loop = nullptr;
  std::chrono::steady_clock::time_point parked_at{};

  /// Arms the op with the awaiting coroutine and starts its wait-duration
  /// measurement on the current loop (metrics only; no behavioural change).
  void Arm(std::coroutine_handle<> awaiting) noexcept;

  /// Resumes the coroutine exactly once; a no-op if it was abandoned, or if a
  /// second completion arrives (e.g. a cancelled write that still finishes).
  /// Records wait duration/percentile bucket before resuming through the
  /// measured scheduling-slice helper.
  void Complete() noexcept;

  /// Called from the awaiter's destructor: never touch the frame again.
  void Abandon() noexcept { handle = {}; }

  bool abandoned() const noexcept { return !completed && !handle; }
};

using OpPtr = std::shared_ptr<Op>;

struct CancelHook {
  std::function<void()> fn;
  bool active = true;
};

using HookPtr = std::shared_ptr<CancelHook>;

/// Hooks are pushed and drained on every interruptible operation; taking them
/// from the frame pool keeps the first push (the only one that grows the list in
/// the common single-operation case) off malloc.
using HookList = std::vector<HookPtr, FrameAllocator<HookPtr>>;

/// Shared state behind CancelSource / CancelToken.
///
/// States form a tree when a child is derived from a parent (Go's
/// `context.WithCancel(parent)`): the child registers one hook on the parent, so
/// cancelling the parent cancels the child, and the hook is removed by the
/// child's destructor (it holds the parent alive for exactly that long, which is
/// also why the hook keeps a *weak* reference back to the child - a strong one
/// would be a cycle).
struct UVPP_API CancelState : std::enable_shared_from_this<CancelState> {
  std::atomic<bool> cancelled{false};
  std::atomic<int> cancel_reason{0};
  std::atomic<const char*> cancel_text{nullptr};
  Loop* loop = nullptr;

  std::mutex mutex;
  HookList hooks;

  std::shared_ptr<CancelState> parent;
  std::shared_ptr<CancelHook> parent_hook;

  ~CancelState();

  /// Cancels this state whenever |parent| is cancelled. Idempotent; a parent
  /// that is already cancelled cancels this state before returning.
  void AttachParent(const std::shared_ptr<CancelState>& parent_state);

  /// Marks the state cancelled and runs every live hook. Thread-safe: hooks are
  /// dispatched on the loop thread (via Loop::Post) when Cancel() is called from
  /// anywhere else, because they resume coroutines and touch libuv handles.
  /// Cancels once; later calls keep the first cause. `reason == 0` means
  /// `UV_ECANCELED`; |text| must stay alive for as long as anyone can inspect
  /// the cause (a string literal is the intended use).
  void Cancel(int reason = 0, const char* text = nullptr) noexcept;
  CancelCause cause() const noexcept;

  /// Clears the cancelled flag and the cause so the state can represent a new
  /// operation. Only safe when no awaiter from the previous operation can still
  /// be parked on a token handed out before this call -- an HTTP keep-alive
  /// loop, where one request is in flight at a time, is the intended user.
  void Reset() noexcept;

  HookPtr Add(std::function<void()> fn);

  void Remove(const HookPtr& hook) noexcept;

  void RunHooks() noexcept;
};

/// RAII registration of one hook; unregisters on destruction, so an awaiter can
/// be destroyed at any point without leaving a dangling callback behind.
class UVPP_API HookRegistration {
 public:
  HookRegistration() = default;
  HookRegistration(std::shared_ptr<CancelState> state, std::function<void()> fn);
  ~HookRegistration();

  HookRegistration(HookRegistration&& other) noexcept;
  HookRegistration& operator=(HookRegistration&& other) noexcept;
  HookRegistration(const HookRegistration&) = delete;
  HookRegistration& operator=(const HookRegistration&) = delete;

  void Reset() noexcept;
  explicit operator bool() const noexcept { return hook_ != nullptr; }

 private:
  std::shared_ptr<CancelState> state_;
  HookPtr hook_;
};

}  // namespace detail

/// Read-only half of a cancellation: hand it to every operation that should be
/// interruptible.
///
///     // There is no Deadline type in uvpp: pair a CancelSource with a Timer
///     // yourself (store::redis::Timeout and store::postgres::Timeout are
///     // the two reference shapes).
///     CancelSource source(loop);
///     UVPP_TRY(n, co_await ReadFrom(&conn, source.Token()));
class CancelToken {
 public:
  CancelToken() noexcept = default;
  explicit CancelToken(std::shared_ptr<detail::CancelState> state) noexcept
      : state_(std::move(state)) {}

  // Left implicitly declared on purpose: a user-declared destructor or copy
  // constructor would suppress the move operations and every token would become a
  // shared_ptr copy.
  CancelToken(const CancelToken&) noexcept = default;
  CancelToken& operator=(const CancelToken&) noexcept = default;
  CancelToken(CancelToken&&) noexcept = default;
  CancelToken& operator=(CancelToken&&) noexcept = default;
  ~CancelToken() = default;

  bool cancelled() const noexcept { return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire); }
  bool valid() const noexcept { return state_ != nullptr; }
  int reason() const noexcept {
    return state_ != nullptr ? state_->cancel_reason.load(std::memory_order_acquire) : 0;
  }
  CancelCause cause() const noexcept {
    if (state_ == nullptr) return {};
    return {state_->cancel_reason.load(std::memory_order_acquire),
            state_->cancel_text.load(std::memory_order_acquire)};
  }

  const std::shared_ptr<detail::CancelState>& state() const noexcept { return state_; }

 private:
  std::shared_ptr<detail::CancelState> state_;
};

/// The writable half: Cancel() is thread-safe and may be called from any thread,
/// at most once is meaningful (further calls are no-ops).
class UVPP_API CancelSource {
 public:
  /// |loop| is where cancellation is delivered; pass Loop::Current() (the
  /// default) when constructing on the loop thread.
  explicit CancelSource(Loop* loop = nullptr);

  CancelToken Token() const noexcept { return CancelToken(state_); }
  void Cancel(int reason = 0, const char* text = nullptr) noexcept { state_->Cancel(reason, text); }
  bool cancelled() const noexcept { return state_->cancelled.load(std::memory_order_acquire); }
  CancelCause cause() const noexcept { return state_->cause(); }

  /// Re-arms this source for another operation; see `CancelState::Reset`.
  void Reset() noexcept { state_->Reset(); }

  /// A child source that is cancelled when |parent| is cancelled - Go's
  /// `context.WithCancel(parent)`. Cancelling the child does not affect the
  /// parent, and a child may have children of its own.
  ///
  ///     CancelSource request = CancelSource::Derived(conn.Token());
  ///     UVPP_GO(loop, Serve(conn, request.Token()));   // dies with the conn
  static CancelSource Derived(CancelToken parent, Loop* loop = nullptr);

 private:
  std::shared_ptr<detail::CancelState> state_;
};

}  // namespace uvpp
