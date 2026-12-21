// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/cancel.h>

#include <uvpp/loop.h>

namespace uvpp {
namespace detail {

void CancelState::Cancel() noexcept {
  if (cancelled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  Loop* target = loop;
  if (target == nullptr) {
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
  auto self = this;
  // The state is kept alive by the CancelSource that owns it, and by every
  // awaiter that registered a hook, so it cannot die before the queued lambda
  // runs unless the loop itself is gone - in which case nothing will run and
  // nobody is waiting any more either.
  target->Post([self]() { self->RunHooks(); });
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
  parent_hook = parent_state->Add([weak]() {
    if (auto self = weak.lock()) {
      self->Cancel();
    }
  });
}

std::shared_ptr<CancelHook> CancelState::Add(std::function<void()> fn) {
  auto hook = std::make_shared<CancelHook>();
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
  std::vector<std::shared_ptr<CancelHook>> pending;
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

CancelSource::CancelSource(Loop* loop) : state_(std::make_shared<detail::CancelState>()) {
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
