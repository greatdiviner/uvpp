// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/cancel.h>

#include <uvpp/core/detail/frame_pool.h>
#include <uvpp/core/loop.h>

#include <uv.h>

namespace uvpp {
namespace detail {

void Op::Arm(std::coroutine_handle<> awaiting) noexcept {
  handle = awaiting;
  loop = Loop::Current();
  // Only when the durations are actually wanted: two clock reads per operation
  // cost more than the operation itself on hosts with an expensive clock (see
  // Loop::Options::timing_metrics and docs/BENCH-IO-PATH.md).
  if (loop != nullptr && loop->TimingMetricsEnabled()) {
    parked_at = std::chrono::steady_clock::now();
  }
}

void Op::Complete() noexcept {
  if (completed) {
    return;
  }
  completed = true;
  auto handle_now = std::exchange(handle, {});
  if (handle_now) {
    if (loop != nullptr && loop->TimingMetricsEnabled()) {
      loop->RecordParkWait(std::chrono::steady_clock::now() - parked_at);
    }
    ResumeCoroutine(handle_now);
  }
}

void CancelState::Cancel(int reason, const char* text) noexcept {
  const int effective = reason != 0 ? reason : UV_ECANCELED;
  int expected = 0;
  if (!cancel_reason.compare_exchange_strong(expected, effective, std::memory_order_acq_rel)) {
    return;  // already cancelled: the first cause wins, later calls are no-ops
  }
  cancel_text.store(text, std::memory_order_release);
  cancelled.store(true, std::memory_order_release);
  Loop* target = loop;
  if (target != nullptr) {
    target->RecordCancel();
  }
  if (target == nullptr) {
    // A loop-less source (and its derived children) still propagates to child
    // states synchronously; there is no loop to hop to.
    RunHooks();
    return;
  }
  // Hooks resume coroutines and touch libuv handles, so they must run on the
  // loop thread. Calling Cancel() from that thread (a timeout timer, a signal
  // handler wrapper) dispatches inline, which keeps the common path allocation
  // free and ordered with the rest of the loop's callbacks.
  if (target->IsLoopThread()) {
    RunHooks();
    return;
  }
  // Hold a strong reference to the state in the queued lambda: the CancelSource
  // (and the owner that called Cancel() cross-thread, e.g. a Connection dying on
  // another thread) may be gone before the loop gets around to running this.
  auto self = shared_from_this();
  target->Post([self]() { self->RunHooks(); });
}

void CancelState::Reset() noexcept {
  cancel_text.store(nullptr, std::memory_order_relaxed);
  cancel_reason.store(0, std::memory_order_relaxed);
  // Published last: a reader that sees `cancelled == false` must not find a
  // stale reason or text left over from the previous operation.
  cancelled.store(false, std::memory_order_release);
}

CancelCause CancelState::cause() const noexcept {
  return {cancel_reason.load(std::memory_order_acquire),
          cancel_text.load(std::memory_order_acquire)};
}

CancelState::~CancelState() {
  // Cut the link to the parent first: the hook holds a weak reference back to
  // this state, but it must not outlive the state it belongs to.
  if (parent != nullptr && parent_hook != nullptr) {
    parent->Remove(parent_hook);
  }
  parent_hook.reset();
  parent.reset();
}

void CancelState::AttachParent(const std::shared_ptr<CancelState>& parent_state) {
  if (parent_state == nullptr || parent_state.get() == this) {
    return;
  }
  parent = parent_state;
  // Weak on purpose: a strong capture would be a cycle (parent hook -> child ->
  // parent) and the pair would never be freed.
  std::weak_ptr<CancelState> weak = weak_from_this();
  std::weak_ptr<CancelState> weak_parent = parent_state;
  parent_hook = parent_state->Add([weak, weak_parent]() {
    if (auto self = weak.lock()) {
      const CancelCause cause = [&]() {
        if (auto parent = weak_parent.lock()) return parent->cause();
        return CancelCause{};
      }();
      self->Cancel(cause.reason, cause.text);
    }
  });
}

std::shared_ptr<CancelHook> CancelState::Add(std::function<void()> fn) {
  // One per interruptible operation: pooled, so the hot path costs no malloc.
  auto hook = std::allocate_shared<CancelHook>(FrameAllocator<CancelHook>{});
  hook->fn = std::move(fn);

  bool fire_now = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (cancelled.load(std::memory_order_acquire)) {
      fire_now = true;
    } else {
      hooks.push_back(hook);
    }
  }
  // Registered after the cancel: run it now, on this (loop) thread, so the
  // awaiter never parks for an event that already happened.
  if (fire_now) {
    hook->active = false;
    hook->fn();
  }
  return hook;
}

void CancelState::Remove(const std::shared_ptr<CancelHook>& hook) noexcept {
  if (hook == nullptr) {
    return;
  }
  hook->active = false;
  std::lock_guard<std::mutex> lock(mutex);
  for (auto it = hooks.begin(); it != hooks.end(); ++it) {
    if (it->get() == hook.get()) {
      hooks.erase(it);
      return;
    }
  }
}

void CancelState::RunHooks() noexcept {
  HookList pending;
  {
    std::lock_guard<std::mutex> lock(mutex);
    pending.swap(hooks);
  }
  for (auto& hook : pending) {
    if (hook != nullptr && hook->active) {
      hook->active = false;
      hook->fn();
    }
  }
}

HookRegistration::HookRegistration(std::shared_ptr<CancelState> state, std::function<void()> fn)
    : state_(std::move(state)) {
  if (state_ != nullptr) {
    hook_ = state_->Add(std::move(fn));
  }
}

HookRegistration::~HookRegistration() { Reset(); }

HookRegistration::HookRegistration(HookRegistration&& other) noexcept
    : state_(std::move(other.state_)), hook_(std::move(other.hook_)) {}

HookRegistration& HookRegistration::operator=(HookRegistration&& other) noexcept {
  if (this != &other) {
    Reset();
    state_ = std::move(other.state_);
    hook_ = std::move(other.hook_);
  }
  return *this;
}

void HookRegistration::Reset() noexcept {
  if (state_ != nullptr && hook_ != nullptr) {
    state_->Remove(hook_);
  }
  hook_.reset();
  state_.reset();
}

}  // namespace detail

CancelSource::CancelSource(Loop* loop)
    : state_(std::allocate_shared<detail::CancelState>(detail::FrameAllocator<detail::CancelState>{})) {
  state_->loop = loop != nullptr ? loop : Loop::Current();
}

CancelSource CancelSource::Derived(CancelToken parent, Loop* loop) {
  if (loop == nullptr && parent.valid()) {
    loop = parent.state()->loop;  // deliver where the parent delivers
  }
  CancelSource child(loop);
  child.state_->AttachParent(parent.state());
  return child;
}

}  // namespace uvpp
