// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/task.h>

#include <utility>
#include <vector>

namespace uvpp {

namespace detail {
namespace {
std::atomic<const CoroutineContextHooks*> g_coro_context_hooks{nullptr};
}  // namespace

void RegisterCoroutineContextHooks(const CoroutineContextHooks* hooks) noexcept {
  g_coro_context_hooks.store(hooks, std::memory_order_release);
}

const CoroutineContextHooks* GetCoroutineContextHooks() noexcept {
  return g_coro_context_hooks.load(std::memory_order_acquire);
}
}  // namespace detail

namespace {

/// Shared with the timer callback (and possibly a cancellation hook), never with
/// the frame itself: |fired| tells await_resume() whether the sleep ran out or
/// was cancelled.
struct SleepOp : detail::Op {
  bool fired = false;
};

namespace {

/// Resumes a joiner on a clean stack.
///
/// A join can complete from *inside* another coroutine's frame: one member fails,
/// cancels its siblings, they finish inline, and the last one wakes the joiner.
/// Resuming the joiner right there would run it on top of the very frames it is
/// about to destroy (a group's destructor drops the member handles), so the wake
/// is posted and the joiner runs in the next loop iteration instead.
void WakeJoiner(std::coroutine_handle<> handle) noexcept {
  if (!handle) {
    return;
  }
  Loop* loop = Loop::Current();
  if (loop != nullptr && loop->Post([handle]() { detail::ResumeCoroutine(handle); })) {
    return;
  }
  detail::ResumeCoroutine(handle);
}

}  // namespace

struct AnyWaitState {
  std::size_t index = 0;
  std::coroutine_handle<> waiter{};
};

constexpr std::size_t kNoIndex = static_cast<std::size_t>(-1);

/// Awaits the first of N join handles: "which worker finished first".
struct AnyAwaiter {
  explicit AnyAwaiter(std::vector<JoinHandle> in) : handles(std::move(in)) {}

  bool await_ready() noexcept {
    if (handles.empty()) {
      return true;
    }
    for (std::size_t i = 0; i < handles.size(); ++i) {
      if (!handles[i].valid() || handles[i].done()) {
        picked = i;
        return true;
      }
    }
    return false;
  }

  bool await_suspend(std::coroutine_handle<> waiter) {
    state = std::make_shared<AnyWaitState>();
    state->waiter = waiter;
    for (std::size_t i = 0; i < handles.size(); ++i) {
      auto wait_state = state;
      handles[i].SetOnDone([wait_state, i]() {
        if (wait_state->waiter) {
          wait_state->index = i;
          auto woken = std::exchange(wait_state->waiter, {});
          WakeJoiner(woken);
        }
      });
    }
    return true;
  }

  Result<std::size_t> await_resume() noexcept {
    if (handles.empty()) {
      return Error(UV_EINVAL);
    }
    if (picked != kNoIndex) {
      return picked;
    }
    if (state != nullptr) {
      return state->index;
    }
    return Error(UV_EINVAL);
  }

  std::vector<JoinHandle> handles;
  std::shared_ptr<AnyWaitState> state;
  std::size_t picked = kNoIndex;
};

}  // namespace

struct TaskGroup::WaitState {
  std::size_t remaining = 0;
  std::coroutine_handle<> waiter{};
};

// --- SleepFor -----------------------------------------------------------------

SleepAwaiter::~SleepAwaiter() {
  hook_.Reset();
  if (op_) {
    op_->Abandon();
  }
}

bool SleepAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (loop_ == nullptr) {
    return false;
  }
  if (token_.cancelled()) {
    return false;  // await_resume() reports UV_ECANCELED
  }

  auto op = std::make_shared<SleepOp>();
  op->Arm(handle);
  timer_ = loop_->RunAfter(delay_, [op]() {
    op->fired = true;
    op->Complete();
  });
  if (!timer_) {
    op->Abandon();
    return false;  // could not arm the timer: resume immediately
  }
  op_ = op;

  if (token_.valid()) {
    hook_ = detail::HookRegistration(token_.state(), [op]() { op->Complete(); });
  }
  return true;
}

Result<void> SleepAwaiter::await_resume() const noexcept {
  if (op_) {
    const auto* sleep_op = static_cast<const SleepOp*>(op_.get());
    return sleep_op->fired ? Result<void>{} : Result<void>(Error(UV_ECANCELED));
  }
  return token_.cancelled() ? Result<void>(Error(UV_ECANCELED)) : Result<void>{};
}

// --- SchedYield ---------------------------------------------------------------

YieldAwaiter::~YieldAwaiter() {
  if (op_) {
    op_->Abandon();
  }
}

bool YieldAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (loop_ == nullptr) {
    return false;
  }
  auto op = std::make_shared<detail::Op>();
  op->Arm(handle);
  // A failed Post() (loop shutting down, queue full) means "cannot yield right
  // now": returning false resumes the coroutine instead of parking it forever.
  if (!loop_->Post([op]() { op->Complete(); })) {
    op->Abandon();
    return false;
  }
  op_ = op;
  return true;
}

// --- Deadline -----------------------------------------------------------------

Deadline::Deadline(Loop* loop, std::chrono::milliseconds timeout)
    : source_(std::make_shared<CancelSource>(loop)) {
  Loop* target = loop != nullptr ? loop : Loop::Current();
  if (target == nullptr) {
    return;
  }
  auto source = source_;
  timer_ = target->RunAfter(timeout, [source]() { source->Cancel(UV_ETIMEDOUT, "deadline"); });
}

Deadline::Deadline(Loop* loop, std::chrono::milliseconds timeout, CancelToken parent)
    : source_(std::make_shared<CancelSource>(CancelSource::Derived(std::move(parent), loop))) {
  Loop* target = loop != nullptr ? loop : Loop::Current();
  if (target == nullptr) {
    return;
  }
  auto source = source_;
  timer_ = target->RunAfter(timeout, [source]() { source->Cancel(UV_ETIMEDOUT, "deadline"); });
}

void Deadline::Reset(std::chrono::milliseconds timeout) {
  if (!source_ || !timer_) return;
  source_->Reset();
  auto source = source_;
  timer_->Start(timeout, [source]() { source->Cancel(UV_ETIMEDOUT, "deadline"); });
}

Deadline::~Deadline() {
  // Cancelling the timer is enough: it must not fire after we are gone. The
  // source itself is shared with every awaiter that uses its token.
  if (timer_) {
    timer_->Close();
  }
}

// --- TaskGroup ----------------------------------------------------------------

TaskGroup::~TaskGroup() {
  Cancel();
  handles_.clear();
}

bool TaskGroup::await_ready() const noexcept {
  for (const auto& handle : handles_) {
    if (handle.valid() && !handle.done()) {
      return false;
    }
  }
  return true;
}

bool TaskGroup::await_suspend(std::coroutine_handle<> waiter) noexcept {
  auto state = std::make_shared<WaitState>();
  state->waiter = waiter;
  wait_state_ = state;

  std::size_t pending = 0;
  for (auto& handle : handles_) {
    if (!handle.valid() || handle.done()) {
      continue;
    }
    ++pending;
    handle.SetOnDone([state]() {
      if (--state->remaining == 0 && state->waiter) {
        auto woken = std::exchange(state->waiter, {});
        WakeJoiner(woken);
      }
    });
  }
  state->remaining = pending;
  if (pending == 0) {
    wait_state_.reset();
    return false;
  }
  return true;
}

Result<void> TaskGroup::await_resume() noexcept {
  wait_state_.reset();
  for (const auto& handle : handles_) {
    if (handle.cancelled()) {
      return Error(UV_ECANCELED);
    }
  }
  return {};
}

// --- ErrGroup -----------------------------------------------------------------

namespace detail {

void ErrGroupState::Fail(int code) noexcept {
  if (code >= 0) {
    return;
  }
  if (code == UV_ECANCELED && source != nullptr && source->cancelled()) {
    return;  // a sibling's failure (or the user) cancelled this member
  }
  if (aggregate) {
    errors.push_back(code);
  }
  int expected = 0;
  if (!error.compare_exchange_strong(expected, code, std::memory_order_acq_rel)) {
    return;  // first failure wins
  }
  if (source != nullptr) {
    source->Cancel(code, "group member failed");
  }
}

}  // namespace detail

struct ErrGroup::WaitState {
  std::size_t remaining = 0;
  std::coroutine_handle<> waiter{};
};

ErrGroup::ErrGroup(Loop* loop) : ErrGroup(loop, ErrGroupOptions{}) {}

ErrGroup::ErrGroup(Loop* loop, ErrGroupOptions options)
    : loop_(loop != nullptr ? loop : Loop::Current()) {
  state_ = std::make_shared<detail::ErrGroupState>();
  state_->source = std::make_shared<CancelSource>(loop_);
  state_->gate = std::make_shared<detail::ErrGroupGate>(options.limit);
  state_->aggregate = options.aggregate_errors;
}

std::vector<int> ErrGroup::errors() const {
  return state_->errors;
}

ErrGroup::~ErrGroup() {
  Cancel();
  handles_.clear();
}

bool ErrGroup::await_ready() const noexcept {
  for (const auto& handle : handles_) {
    if (handle.valid() && !handle.done()) {
      return false;
    }
  }
  return true;
}

bool ErrGroup::await_suspend(std::coroutine_handle<> waiter) noexcept {
  auto state = std::make_shared<WaitState>();
  state->waiter = waiter;
  wait_state_ = state;

  std::size_t pending = 0;
  for (auto& handle : handles_) {
    if (!handle.valid() || handle.done()) {
      continue;
    }
    ++pending;
    handle.SetOnDone([state]() {
      if (--state->remaining == 0 && state->waiter) {
        auto woken = std::exchange(state->waiter, {});
        WakeJoiner(woken);
      }
    });
  }
  state->remaining = pending;
  if (pending == 0) {
    wait_state_.reset();
    return false;
  }
  return true;
}

Result<void> ErrGroup::await_resume() noexcept {
  wait_state_.reset();
  const int code = state_->error.load(std::memory_order_acquire);
  return code < 0 ? Result<void>(Error(code)) : Result<void>{};
}

// --- WhenAll / WhenAny --------------------------------------------------------

Task<Result<void>> WhenAll(std::vector<JoinHandle> handles) {
  for (auto& handle : handles) {
    auto joined = co_await handle;
    if (!joined) {
      co_return Error(joined.error());
    }
  }
  co_return Result<void>{};
}

Task<Result<std::size_t>> WhenAny(std::vector<JoinHandle> handles) {
  co_return co_await AnyAwaiter(std::move(handles));
}

}  // namespace uvpp
