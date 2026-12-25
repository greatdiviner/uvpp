// uvpp - Go-style Select: wait on channels, timers, cancellation and handles.
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/go.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/core/timer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace uvpp {

namespace detail {

/// One erased case of Select().  attempt() either performs the case's ready
/// operation and claims `index` as the winner (returns true), or arms the case
/// and returns false.  SelectAwaiter invokes exactly one winning case.
struct SelectCase {
  std::function<bool(const std::shared_ptr<SelectState>&, int, Loop*)> attempt;
  std::function<void()> cleanup;
  std::function<void()> invoke;
  bool is_default = false;
};

}  // namespace detail

/// Select() awaiter: `co_await Select(...)` returns Result<std::size_t>, the
/// index of the chosen case.  The case callback has already received its result.
class UVPP_API SelectAwaiter {
 public:
  SelectAwaiter() : state_(std::make_shared<detail::SelectState>()) {}
  SelectAwaiter(SelectAwaiter&& other) noexcept
      : state_(std::move(other.state_)),
        cases_(std::move(other.cases_)),
        loop_(other.loop_),
        token_(std::move(other.token_)),
        hook_(std::move(other.hook_)),
        setup_error_(other.setup_error_),
        default_index_(other.default_index_),
        default_count_(other.default_count_) {
    other.state_.reset();
    other.cases_.clear();
  }
  SelectAwaiter& operator=(SelectAwaiter&&) = delete;
  SelectAwaiter(const SelectAwaiter&) = delete;
  SelectAwaiter& operator=(const SelectAwaiter&) = delete;
  ~SelectAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept {
    if (!token_.valid()) token_ = std::move(token);
  }

  void Add(detail::SelectCase select_case) {
    if (select_case.is_default) {
      default_index_ = static_cast<int>(cases_.size());
      ++default_count_;
    }
    cases_.push_back(std::move(select_case));
  }

  bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::size_t> await_resume() noexcept;

 private:
  void CleanupAll() noexcept;

  // state_ must be declared before cases_: cases_ (and their Select*Op objects)
  // are destroyed first, while state_ is still alive for Cancel().
  std::shared_ptr<detail::SelectState> state_;
  std::vector<detail::SelectCase> cases_;
  Loop* loop_ = nullptr;
  CancelToken token_;
  detail::HookRegistration hook_;
  int setup_error_ = 0;
  int default_index_ = -1;
  int default_count_ = 0;
};

inline SelectAwaiter::~SelectAwaiter() {
  hook_.Reset();
  if (state_) {
    state_->waiter = {};
    state_->woke.store(true, std::memory_order_release);
  }
  CleanupAll();
}

inline void SelectAwaiter::CleanupAll() noexcept {
  for (auto& select_case : cases_) {
    if (select_case.cleanup) select_case.cleanup();
  }
}

inline bool SelectAwaiter::await_suspend(std::coroutine_handle<> handle) {
  auto& state = *state_;
  if (cases_.empty() || default_count_ > 1) {
    setup_error_ = UV_EINVAL;
    return false;
  }
  if (token_.cancelled()) {
    setup_error_ = token_.reason() != 0 ? token_.reason() : UV_ECANCELED;
    return false;
  }
  Loop* loop = loop_ != nullptr ? loop_ : Loop::Current();
  state.loop = loop;

  // Go selects pseudo-randomly among ready cases.  Trying cases in a shuffled
  // order and stopping at the first ready one gives the same fairness while
  // guaranteeing at most one channel operation is performed.
  std::vector<std::size_t> order;
  order.reserve(cases_.size());
  for (std::size_t i = 0; i < cases_.size(); ++i) {
    if (!cases_[i].is_default) order.push_back(i);
  }
  static std::atomic<std::uint64_t> counter{0x9e3779b97f4a7c15ULL};
  std::uint64_t seed = counter.fetch_add(0x9e3779b97f4a7c15ULL, std::memory_order_relaxed);
  seed ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&state));
  auto next_random = [&seed]() {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
  };
  for (std::size_t i = order.size(); i > 1; --i) {
    const std::size_t j = static_cast<std::size_t>(next_random() % i);
    std::swap(order[i - 1], order[j]);
  }

  bool ready = false;
  for (std::size_t index : order) {
    if (state.winner.load(std::memory_order_acquire) != -1) {
      ready = true;
      break;
    }
    if (cases_[index].attempt && cases_[index].attempt(state_, static_cast<int>(index), loop)) {
      ready = true;
      break;
    }
  }
  if (!ready && state.winner.load(std::memory_order_acquire) == -1 && default_index_ >= 0) {
    if (state.Claim(default_index_)) ready = true;
  }
  if (ready || state.winner.load(std::memory_order_acquire) != -1) {
    return false;  // await_resume runs immediately and cleans up losers
  }

  if (token_.valid()) {
    std::weak_ptr<detail::SelectState> weak = state_;
    hook_ = detail::HookRegistration(token_.state(), [weak]() {
      auto locked = weak.lock();
      if (locked && locked->Claim(-2)) locked->Wake();
    });
  }
  if (state.winner.load(std::memory_order_acquire) != -1) {
    return false;  // the outer token cancelled while arming
  }

  state.loop = loop;
  state.armed_at = std::chrono::steady_clock::now();
  state.waiter = handle;
  return true;
}

inline Result<std::size_t> SelectAwaiter::await_resume() noexcept {
  auto& state = *state_;
  hook_.Reset();
  state.waiter = {};
  state.woke.store(true, std::memory_order_release);
  if (setup_error_ != 0) {
    CleanupAll();
    return Error(setup_error_);
  }
  const int winner = state.winner.load(std::memory_order_acquire);
  if (winner < 0) {
    int code = UV_ECANCELED;
    if (winner == -2 && token_.valid()) {
      code = token_.reason() != 0 ? token_.reason() : UV_ECANCELED;
    }
    CleanupAll();
    return Error(code);
  }
  const std::size_t index = static_cast<std::size_t>(winner);
  for (std::size_t i = 0; i < cases_.size(); ++i) {
    if (i != index && cases_[i].cleanup) cases_[i].cleanup();
  }
  if (index < cases_.size() && cases_[index].invoke) cases_[index].invoke();
  CleanupAll();  // idempotent: releases the winner's node/callback too
  return index;
}

/// Wait until one of the cases is ready: Go's `select { case ...: }`.
///
///     auto chosen = co_await Select(
///         SelectRecv<int>(events, [](Result<int> v) { ... }),
///         SelectSend<int>(jobs, 7, [](Result<void> r) { ... }),
///         SelectSleep(50ms, []() { ... }),
///         SelectCancel(ctx.Done(), []() { ... }),
///         SelectDefault([]() { ... }));
///
/// Exactly one ready case's callback runs.  Closed channels count as ready
/// (recv yields UV_EOF, send yields UV_EPIPE); a default case runs only when no
/// other case is ready.  If the coroutine's own token cancels while waiting,
/// Select returns that cancellation error (UV_ECANCELED or UV_ETIMEDOUT) and no
/// case callback runs.  Lose/win arbitration is atomic at the Channel level, so
/// losing cases never consume/send a value.
template <class... Cases>
SelectAwaiter Select(Cases&&... cases) {
  SelectAwaiter awaiter;
  (awaiter.Add(std::forward<Cases>(cases)), ...);
  return awaiter;
}

/// Explicit-token overload: `co_await Select(ctx.Done(), cases...)` bounds the
/// whole wait (including cases that are not individually cancelled) and takes
/// precedence over the coroutine's own token.  Cancellation yields that token's
/// reason (UV_ECANCELED / UV_ETIMEDOUT from Deadline / Context).
template <class... Cases>
SelectAwaiter Select(CancelToken token, Cases&&... cases) {
  SelectAwaiter awaiter;
  awaiter.OnToken(std::move(token));
  (awaiter.Add(std::forward<Cases>(cases)), ...);
  return awaiter;
}

template <class T, class Fn>
detail::SelectCase SelectRecv(Channel<T>& channel, Fn&& fn) {
  struct Holder {
    Channel<T>* channel;
    std::decay_t<Fn> fn;
    std::unique_ptr<typename Channel<T>::SelectRecvOp> op;
  };
  auto holder = std::make_shared<Holder>(
      Holder{&channel, std::forward<Fn>(fn), nullptr});
  detail::SelectCase out;
  out.attempt = [holder](const std::shared_ptr<detail::SelectState>& state, int index,
                         Loop*) -> bool {
    holder->op = std::make_unique<typename Channel<T>::SelectRecvOp>(holder->channel);
    const int status = holder->op->Try();
    if (status == UV_EAGAIN) {
      holder->op->Arm(state.get(), index);
      return false;
    }
    if (!state->Claim(index)) return false;
    return true;
  };
  out.cleanup = [holder]() {
    if (holder->op) {
      holder->op->Cancel();
      holder->op.reset();
    }
  };
  out.invoke = [holder]() {
    if (holder->op) holder->fn(holder->op->Take());
  };
  return out;
}

template <class T, class Fn>
detail::SelectCase SelectSend(Channel<T>& channel, T value, Fn&& fn) {
  struct Holder {
    Channel<T>* channel;
    T value;
    std::decay_t<Fn> fn;
    std::unique_ptr<typename Channel<T>::SelectSendOp> op;
  };
  auto holder = std::make_shared<Holder>(
      Holder{&channel, std::move(value), std::forward<Fn>(fn), nullptr});
  detail::SelectCase out;
  out.attempt = [holder](const std::shared_ptr<detail::SelectState>& state, int index,
                         Loop*) -> bool {
    holder->op = std::make_unique<typename Channel<T>::SelectSendOp>(
        holder->channel, std::move(holder->value));
    const int status = holder->op->Try();
    if (status == UV_EAGAIN) {
      holder->op->Arm(state.get(), index);
      return false;
    }
    if (!state->Claim(index)) return false;
    return true;
  };
  out.cleanup = [holder]() {
    if (holder->op) {
      holder->op->Cancel();
      holder->op.reset();
    }
  };
  out.invoke = [holder]() {
    if (holder->op) holder->fn(holder->op->Take());
  };
  return out;
}

template <class Fn>
detail::SelectCase SelectSleep(std::chrono::milliseconds delay, Fn&& fn) {
  struct Holder {
    std::chrono::milliseconds delay;
    std::decay_t<Fn> fn;
    std::shared_ptr<Timer> timer;
  };
  auto holder = std::make_shared<Holder>(Holder{delay, std::forward<Fn>(fn), nullptr});
  detail::SelectCase out;
  out.attempt = [holder](const std::shared_ptr<detail::SelectState>& state, int index,
                         Loop* loop) -> bool {
    if (holder->delay.count() <= 0 || loop == nullptr) {
      return state->Claim(index);
    }
    std::weak_ptr<detail::SelectState> weak = state;
    holder->timer = loop->RunAfter(holder->delay, [weak, index]() {
      auto locked = weak.lock();
      if (locked && locked->Claim(index)) locked->Wake();
    });
    return false;
  };
  out.cleanup = [holder]() {
    if (holder->timer) {
      holder->timer->Stop();
      holder->timer.reset();
    }
  };
  out.invoke = [holder]() { holder->fn(); };
  return out;
}

template <class Fn>
detail::SelectCase SelectCancel(CancelToken token, Fn&& fn) {
  struct Holder {
    CancelToken token;
    std::decay_t<Fn> fn;
    detail::HookRegistration hook;
  };
  auto holder = std::make_shared<Holder>(
      Holder{std::move(token), std::forward<Fn>(fn), detail::HookRegistration{}});
  detail::SelectCase out;
  out.attempt = [holder](const std::shared_ptr<detail::SelectState>& state, int index,
                         Loop*) -> bool {
    if (holder->token.cancelled()) return state->Claim(index);
    if (!holder->token.valid()) return false;
    std::weak_ptr<detail::SelectState> weak = state;
    holder->hook = detail::HookRegistration(holder->token.state(), [weak, index]() {
      auto locked = weak.lock();
      if (locked && locked->Claim(index)) locked->Wake();
    });
    return false;
  };
  out.cleanup = [holder]() { holder->hook.Reset(); };
  out.invoke = [holder]() { holder->fn(); };
  return out;
}

template <class Fn>
detail::SelectCase SelectHandle(JoinHandle handle, Fn&& fn) {
  struct Holder {
    JoinHandle handle;
    std::decay_t<Fn> fn;
  };
  auto holder = std::make_shared<Holder>(Holder{std::move(handle), std::forward<Fn>(fn)});
  detail::SelectCase out;
  out.attempt = [holder](const std::shared_ptr<detail::SelectState>& state, int index,
                         Loop*) -> bool {
    if (!holder->handle.valid() || holder->handle.done()) {
      return state->Claim(index);
    }
    std::weak_ptr<detail::SelectState> weak = state;
    holder->handle.SetOnDone([weak, index]() {
      auto locked = weak.lock();
      if (locked && locked->Claim(index)) locked->Wake();
    });
    return false;
  };
  out.cleanup = [holder]() {
    if (holder->handle.valid()) holder->handle.SetOnDone(nullptr);
  };
  out.invoke = [holder]() {
    Result<void> result;
    if (holder->handle.cancelled()) result = Error(UV_ECANCELED);
    holder->fn(result);
  };
  return out;
}

inline detail::SelectCase SelectDefault(std::function<void()> fn = {}) {
  detail::SelectCase out;
  out.is_default = true;
  out.invoke = [fn = std::move(fn)]() {
    if (fn) fn();
  };
  return out;
}

}  // namespace uvpp
