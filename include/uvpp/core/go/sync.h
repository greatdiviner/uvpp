// uvpp - go: WaitGroup, Event, Mutex, RWMutex, Semaphore, AsyncOnce.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/go/detail.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>

namespace uvpp {


/// Go's `sync.WaitGroup`.
///
///     WaitGroup wg;
///     for (auto& conn : connections) {
///       wg.Add(1);
///       UVPP_GO(loop, Serve(conn, &wg));   // body calls wg.Done() from a defer
///     }
///     UVPP_TRY_VOID(co_await wg;);         // waits for all of them
///
/// Add() must happen before the wait starts (Go's rule) and on the loop thread.
class WaitGroup {
  using Node = detail::ParkNode;

 public:
  WaitGroup() noexcept = default;
  WaitGroup(const WaitGroup&) = delete;
  WaitGroup& operator=(const WaitGroup&) = delete;

  void Add(int count = 1) noexcept { count_ += count; }

  void Done() noexcept {
    if (count_ <= 0) {
      return;
    }
    if (--count_ > 0) {
      return;
    }
    auto waiters = std::move(waiters_);
    waiters_.clear();
    for (auto& waiter : waiters) {
      if (waiter->done) {
        continue;
      }
      waiter->Finish(0);
      waiter->Wake();
    }
  }

  int Count() const noexcept { return count_; }

  class WaitAwaiter {
   public:
    WaitAwaiter(WaitGroup* group, CancelToken token) noexcept : group_(group), token_(std::move(token)) {}

    WaitAwaiter(WaitAwaiter&& other) noexcept
        : group_(other.group_),
          loop_(other.loop_),
          token_(std::move(other.token_)),
          node_(std::move(other.node_)),
          hook_(std::move(other.hook_)) {}

    ~WaitAwaiter() {
      hook_.Reset();
      if (node_ && !node_->done) {
        node_->done = true;
        node_->error = UV_ECANCELED;
        node_->waiter.handle = {};
      }
    }

    void OnLoop(Loop* loop) noexcept { loop_ = loop; }

    bool await_ready() const noexcept { return group_ == nullptr || group_->count_ <= 0; }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (group_ == nullptr || group_->count_ <= 0) {
        return false;
      }
      if (token_.cancelled()) {
        code_ = UV_ECANCELED;
        return false;
      }
      auto node = std::make_shared<Node>();
      node->waiter.Park(handle, loop_);
      node_ = node;
      group_->waiters_.push_back(node);
      if (token_.valid()) {
        auto* group = group_;
        hook_ = detail::HookRegistration(token_.state(), [group, node]() {
          if (detail::DropNode(group->waiters_, node) && !node->done) {
            node->Finish(UV_ECANCELED);
            node->Wake();
          }
        });
      }
      return true;
    }

    Result<void> await_resume() const noexcept {
      const int code = node_ ? node_->error : code_;
      return code < 0 ? Result<void>(Error(code)) : Result<void>{};
    }

   private:
    WaitGroup* group_ = nullptr;
    Loop* loop_ = nullptr;
    CancelToken token_;
    int code_ = 0;
    std::shared_ptr<Node> node_;
    detail::HookRegistration hook_;
  };

  WaitAwaiter Wait(CancelToken token) noexcept { return WaitAwaiter(this, std::move(token)); }
  WaitAwaiter Wait() noexcept { return WaitAwaiter(this, CancelToken{}); }

  /// `co_await wg;` - same as `co_await wg.Wait()`, and spelled like Go's wg.Wait().
  WaitAwaiter operator co_await() noexcept { return Wait(); }

 private:
  friend class WaitAwaiter;

  int count_ = 0;
  std::vector<std::shared_ptr<Node>> waiters_;
};

/// Go's `done` channel: a one-shot broadcast.
///
///     Event ready;
///     UVPP_GO(loop, Body(&ready));
///     co_await ready;      // resumes when Set() ran - immediately if it already did
///
/// Set() is idempotent and wakes current and future waiters alike, so it cannot
/// lose a wakeup the way a condition variable can; closing a `chan struct{}` in
/// Go means exactly this. Only Reset() while nobody is parked.
class Event {
  using Node = detail::ParkNode;

 public:
  Event() noexcept = default;
  Event(const Event&) = delete;
  Event& operator=(const Event&) = delete;

  void Set() noexcept {
    set_ = true;
    auto waiters = std::move(waiters_);
    waiters_.clear();
    for (auto& waiter : waiters) {
      if (waiter->done) {
        continue;
      }
      waiter->Finish(0);
      waiter->Wake();
    }
  }

  void Reset() noexcept { set_ = false; }
  bool IsSet() const noexcept { return set_; }

  class WaitAwaiter {
   public:
    WaitAwaiter(Event* event, CancelToken token) noexcept : event_(event), token_(std::move(token)) {}

    WaitAwaiter(WaitAwaiter&& other) noexcept
        : event_(other.event_),
          loop_(other.loop_),
          token_(std::move(other.token_)),
          node_(std::move(other.node_)),
          hook_(std::move(other.hook_)) {}

    ~WaitAwaiter() {
      hook_.Reset();
      if (node_ && !node_->done) {
        node_->done = true;
        node_->error = UV_ECANCELED;
        node_->waiter.handle = {};
      }
    }

    void OnLoop(Loop* loop) noexcept { loop_ = loop; }

    bool await_ready() const noexcept { return event_ == nullptr || event_->set_; }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (event_ == nullptr || event_->set_) {
        return false;
      }
      if (token_.cancelled()) {
        code_ = UV_ECANCELED;
        return false;
      }
      auto node = std::make_shared<Node>();
      node->waiter.Park(handle, loop_);
      node_ = node;
      event_->waiters_.push_back(node);
      if (token_.valid()) {
        auto* event = event_;
        hook_ = detail::HookRegistration(token_.state(), [event, node]() {
          if (detail::DropNode(event->waiters_, node) && !node->done) {
            node->Finish(UV_ECANCELED);
            node->Wake();
          }
        });
      }
      return true;
    }

    Result<void> await_resume() const noexcept {
      const int code = node_ ? node_->error : code_;
      return code < 0 ? Result<void>(Error(code)) : Result<void>{};
    }

   private:
    Event* event_ = nullptr;
    Loop* loop_ = nullptr;
    CancelToken token_;
    int code_ = 0;
    std::shared_ptr<Node> node_;
    detail::HookRegistration hook_;
  };

  WaitAwaiter Wait(CancelToken token) noexcept { return WaitAwaiter(this, std::move(token)); }
  WaitAwaiter Wait() noexcept { return WaitAwaiter(this, CancelToken{}); }

  /// `co_await ready;` - the point of the type.
  WaitAwaiter operator co_await() noexcept { return Wait(); }

 private:
  friend class WaitAwaiter;

  bool set_ = false;
  std::vector<std::shared_ptr<Node>> waiters_;
};

/// Go's `sync.Mutex`: fair (FIFO), loop-affine, coroutine aware.
///
///     Mutex m;
///     UVPP_TRY_VOID(co_await m.Lock());
///     UVPP_DEFER(m.Unlock());     // runs on every exit path, cancellation too
///
/// Unlock() transfers ownership straight to the next waiter, so a waking waiter
/// never races a newcomer for the lock.
class Mutex {
  using Node = detail::ParkNode;

 public:
  Mutex() noexcept = default;
  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  bool TryLock() noexcept {
    if (locked_) {
      return false;
    }
    locked_ = true;
    return true;
  }

  void Unlock() noexcept {
    while (!next_.empty()) {
      auto waiter = next_.front();
      next_.erase(next_.begin());
      if (waiter->done) {
        continue;
      }
      waiter->Finish(0);
      waiter->Wake();  // ownership stays taken
      return;
    }
    locked_ = false;
  }

  bool locked() const noexcept { return locked_; }

  class LockAwaiter {
   public:
    LockAwaiter(Mutex* mutex, CancelToken token) noexcept : mutex_(mutex), token_(std::move(token)) {}

    LockAwaiter(LockAwaiter&& other) noexcept
        : mutex_(other.mutex_),
          loop_(other.loop_),
          token_(std::move(other.token_)),
          node_(std::move(other.node_)),
          hook_(std::move(other.hook_)) {}

    ~LockAwaiter() {
      hook_.Reset();
      if (node_ && !node_->done) {
        node_->done = true;
        node_->error = UV_ECANCELED;
        node_->waiter.handle = {};
      }
    }

    void OnLoop(Loop* loop) noexcept { loop_ = loop; }

    bool await_ready() const noexcept { return mutex_ == nullptr; }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (mutex_ == nullptr) {
        return false;
      }
      if (!mutex_->locked_) {
        mutex_->locked_ = true;
        return false;
      }
      if (token_.cancelled()) {
        code_ = UV_ECANCELED;
        return false;
      }
      auto node = std::make_shared<Node>();
      node->waiter.Park(handle, loop_);
      node_ = node;
      mutex_->next_.push_back(node);
      if (token_.valid()) {
        auto* mutex = mutex_;
        hook_ = detail::HookRegistration(token_.state(), [mutex, node]() {
          if (detail::DropNode(mutex->next_, node) && !node->done) {
            node->Finish(UV_ECANCELED);
            node->Wake();
          }
        });
      }
      return true;
    }

    Result<void> await_resume() const noexcept {
      const int code = node_ ? node_->error : code_;
      return code < 0 ? Result<void>(Error(code)) : Result<void>{};
    }

   private:
    Mutex* mutex_ = nullptr;
    Loop* loop_ = nullptr;
    CancelToken token_;
    int code_ = 0;
    std::shared_ptr<Node> node_;
    detail::HookRegistration hook_;
  };

  LockAwaiter Lock(CancelToken token) noexcept { return LockAwaiter(this, std::move(token)); }
  LockAwaiter Lock() noexcept { return LockAwaiter(this, CancelToken{}); }

 private:
  friend class LockAwaiter;

  bool locked_ = false;
  std::vector<std::shared_ptr<Node>> next_;
};


/// Go's `sync.RWMutex`: many readers or one writer, loop-affine and FIFO-fair.
///
/// New readers queue behind a waiting writer so a steady stream of readers cannot
/// starve writers. Cancellation removes a waiter without taking the lock;
/// `Unlock()`/`RUnlock()` transfer the lock straight to the next waiter so a
/// woken waiter never races a newcomer.
///
///     RWMutex rw;
///     UVPP_TRY_VOID(co_await rw.RLock());
///     UVPP_DEFER(rw.RUnlock());
///     ...
class RWMutex {
  struct WaitNode : detail::ParkNode {
    bool writer = false;
  };

 public:
  RWMutex() noexcept = default;
  RWMutex(const RWMutex&) = delete;
  RWMutex& operator=(const RWMutex&) = delete;

  bool TryRLock() noexcept {
    if (writer_ || !waiters_.empty()) {
      return false;
    }
    ++readers_;
    return true;
  }

  bool TryLock() noexcept {
    if (writer_ || readers_ != 0 || !waiters_.empty()) {
      return false;
    }
    writer_ = true;
    return true;
  }

  void RUnlock() noexcept {
    if (readers_ <= 0) {
      return;
    }
    if (--readers_ == 0) {
      GrantNext();
    }
  }

  void Unlock() noexcept {
    if (!writer_) {
      return;
    }
    writer_ = false;
    GrantNext();
  }

  std::size_t readers() const noexcept { return static_cast<std::size_t>(readers_); }
  bool writer_locked() const noexcept { return writer_; }
  std::size_t waiters() const noexcept { return waiters_.size(); }

  class LockAwaiter {
   public:
    LockAwaiter(RWMutex* mutex, bool writer, CancelToken token) noexcept
        : mutex_(mutex), writer_(writer), token_(std::move(token)) {}

    LockAwaiter(LockAwaiter&& other) noexcept
        : mutex_(other.mutex_),
          writer_(other.writer_),
          loop_(other.loop_),
          token_(std::move(other.token_)),
          code_(other.code_),
          granted_(other.granted_),
          node_(std::move(other.node_)),
          hook_(std::move(other.hook_)) {
      other.mutex_ = nullptr;
    }

    ~LockAwaiter() {
      hook_.Reset();
      if (node_ && !node_->done) {
        node_->done = true;
        node_->error = UV_ECANCELED;
        node_->waiter.handle = {};
        if (mutex_ != nullptr) {
          detail::DropNode(mutex_->waiters_, node_);
        }
      }
    }

    void OnLoop(Loop* loop) noexcept { loop_ = loop; }

    bool await_ready() const noexcept { return mutex_ == nullptr; }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (mutex_ == nullptr) {
        return false;
      }
      if (token_.cancelled()) {
        code_ = token_.reason() != 0 ? token_.reason() : UV_ECANCELED;
        return false;
      }
      if (mutex_->waiters_.empty()) {
        if (writer_) {
          if (!mutex_->writer_ && mutex_->readers_ == 0) {
            mutex_->writer_ = true;
            granted_ = true;
            return false;
          }
        } else if (!mutex_->writer_) {
          ++mutex_->readers_;
          granted_ = true;
          return false;
        }
      }
      auto node = std::make_shared<WaitNode>();
      node->writer = writer_;
      node->waiter.Park(handle, loop_);
      node_ = node;
      mutex_->waiters_.push_back(node);
      if (token_.valid()) {
        RWMutex* mutex = mutex_;
        hook_ = detail::HookRegistration(token_.state(), [mutex, node]() {
          if (detail::DropNode(mutex->waiters_, node) && !node->done) {
            node->Finish(UV_ECANCELED);
            node->Wake();
          }
        });
      }
      return true;
    }

    Result<void> await_resume() const noexcept {
      if (granted_) {
        return {};
      }
      const int code = node_ ? node_->error : code_;
      return code < 0 ? Result<void>(Error(code)) : Result<void>{};
    }

   private:
    RWMutex* mutex_ = nullptr;
    bool writer_ = false;
    Loop* loop_ = nullptr;
    CancelToken token_;
    int code_ = 0;
    bool granted_ = false;
    std::shared_ptr<WaitNode> node_;
    detail::HookRegistration hook_;
  };

  LockAwaiter Lock(CancelToken token = {}) noexcept { return LockAwaiter(this, true, std::move(token)); }
  LockAwaiter RLock(CancelToken token = {}) noexcept { return LockAwaiter(this, false, std::move(token)); }

 private:
  void GrantNext() noexcept {
    while (!waiters_.empty()) {
      auto waiter = waiters_.front();
      if (waiter->done) {
        waiters_.erase(waiters_.begin());
        continue;
      }
      if (waiter->writer) {
        if (writer_ || readers_ != 0) {
          return;
        }
        waiters_.erase(waiters_.begin());
        writer_ = true;
        waiter->Finish(0);
        waiter->Wake();
        return;
      }
      if (writer_) {
        return;
      }
      waiters_.erase(waiters_.begin());
      ++readers_;
      waiter->Finish(0);
      waiter->Wake();
      // Keep waking contiguous readers; a writer behind them waits for the
      // last RUnlock().
    }
  }

  int readers_ = 0;
  bool writer_ = false;
  std::vector<std::shared_ptr<WaitNode>> waiters_;
};

/// A counting semaphore, loop-affine and FIFO - Go's `semaphore.Weighted` for the
/// common "N permits" case, shaped like Mutex so the two read the same.
///
///     Semaphore slots(8);                       // at most 8 concurrent requests
///     UVPP_GO(loop, [&]() -> Task<void> {
///       UVPP_DEFER(slots.Release());
///       UVPP_TRY_VOID(co_await slots.Acquire(token));
///       ...
///     }());
///
/// Unlike Mutex a permit is not "ownership": Release() does not have to be called
/// by the acquirer, which is what makes it usable for rate limiting across a
/// fan-out. Acquire() takes the permit immediately when one is free (no
/// suspension), otherwise it queues behind the earlier waiters.
class Semaphore {
  using Node = detail::ParkNode;

 public:
  explicit Semaphore(std::ptrdiff_t permits = 0) noexcept
      : permits_(permits > 0 ? permits : 0) {}

  Semaphore(const Semaphore&) = delete;
  Semaphore& operator=(const Semaphore&) = delete;

  /// Takes one permit if one is free. Never suspends, never queues.
  bool TryAcquire() noexcept {
    if (permits_ <= 0) {
      return false;
    }
    --permits_;
    return true;
  }

  /// Returns |count| permits and wakes up to that many waiters (FIFO).
  /// Returns the number of permits left.
  std::ptrdiff_t Release(std::ptrdiff_t count = 1) noexcept {
    if (count <= 0) {
      return permits_;
    }
    permits_ += count;
    while (permits_ > 0 && !waiters_.empty()) {
      auto waiter = waiters_.front();
      waiters_.erase(waiters_.begin());
      if (waiter->done) {
        continue;
      }
      --permits_;  // the permit goes straight to the waiter
      waiter->Finish(0);
      waiter->Wake();
    }
    return permits_;
  }

  std::ptrdiff_t count() const noexcept { return permits_; }
  std::size_t waiters() const noexcept { return waiters_.size(); }

  class AcquireAwaiter {
   public:
    AcquireAwaiter(Semaphore* semaphore, CancelToken token) noexcept
        : semaphore_(semaphore), token_(std::move(token)) {}

    AcquireAwaiter(AcquireAwaiter&& other) noexcept
        : semaphore_(other.semaphore_),
          loop_(other.loop_),
          token_(std::move(other.token_)),
          node_(std::move(other.node_)),
          hook_(std::move(other.hook_)) {}

    ~AcquireAwaiter() {
      hook_.Reset();
      if (node_ && !node_->done) {
        node_->done = true;
        node_->error = UV_ECANCELED;
        node_->waiter.handle = {};
      }
    }

    void OnLoop(Loop* loop) noexcept { loop_ = loop; }

    bool await_ready() const noexcept { return semaphore_ == nullptr; }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (semaphore_ == nullptr) {
        return false;
      }
      if (semaphore_->permits_ > 0) {
        --semaphore_->permits_;
        return false;
      }
      if (token_.cancelled()) {
        code_ = UV_ECANCELED;
        return false;
      }
      auto node = std::make_shared<Node>();
      node->waiter.Park(handle, loop_);
      node_ = node;
      semaphore_->waiters_.push_back(node);
      if (token_.valid()) {
        auto* semaphore = semaphore_;
        hook_ = detail::HookRegistration(token_.state(), [semaphore, node]() {
          if (detail::DropNode(semaphore->waiters_, node) && !node->done) {
            node->Finish(UV_ECANCELED);
            node->Wake();
          }
        });
      }
      return true;
    }

    Result<void> await_resume() const noexcept {
      const int code = node_ ? node_->error : code_;
      return code < 0 ? Result<void>(Error(code)) : Result<void>{};
    }

   private:
    Semaphore* semaphore_ = nullptr;
    Loop* loop_ = nullptr;
    CancelToken token_;
    int code_ = 0;
    std::shared_ptr<Node> node_;
    detail::HookRegistration hook_;
  };

  AcquireAwaiter Acquire(CancelToken token) noexcept {
    return AcquireAwaiter(this, std::move(token));
  }
  AcquireAwaiter Acquire() noexcept { return AcquireAwaiter(this, CancelToken{}); }

 private:
  friend class AcquireAwaiter;

  std::ptrdiff_t permits_ = 0;
  std::vector<std::shared_ptr<Node>> waiters_;
};

/// Runs one initialisation at most once, however many coroutines race for it -
/// Go's `sync.Once`, but abortable and cancellable.
///
/// The first caller performs |fn|; the others park on an internal lock and, when
/// it is their turn, see the recorded verdict instead of running |fn| again. A
/// real failure is sticky (Go semantics: retrying an expensive failing init is
/// how thundering herds start), while a *cancelled* attempt is not recorded, so a
/// shutdown during warm-up does not poison the next attempt.
///
///     AsyncOnce init;
///     UVPP_TRY_VOID(co_await init.Do([&]() -> Task<Result<void>> {
///       co_await LoadConfig(token);
///     }));
///
/// The AsyncOnce itself may go away while an attempt is still running: the state
/// is shared with the attempt.
class AsyncOnce {
  struct State {
    Mutex mutex;
    bool done = false;
    int error = 0;
  };

 public:
  AsyncOnce() noexcept = default;
  AsyncOnce(const AsyncOnce&) = delete;
  AsyncOnce& operator=(const AsyncOnce&) = delete;

  /// |fn| is a nullary callable returning a Task; a failure anywhere inside it
  /// becomes the verdict of every caller.
  template <class Fn>
  Task<Result<void>> Do(Fn fn) {
    return Run(std::move(fn), state_);
  }

  /// True once an attempt finished successfully (or failed for good).
  bool done() const noexcept { return state_->done; }

  /// The recorded failure, 0 when there is none.
  int error() const noexcept { return state_->error; }

 private:
  template <class Fn>
  Task<Result<void>> Run(Fn fn, std::shared_ptr<State> state) {
    {
      // The lock is the queue: whoever holds it is the attempt, everybody else
      // waits here and then reads the verdict below.
      auto locked = co_await state->mutex.Lock();
      if (!locked) {
        co_return locked;
      }
    }
    // Unlocks when the frame goes away, including the cancellation path, so a
    // destroyed attempt cannot wedge the Once.
    UVPP_DEFER(state->mutex.Unlock());

    if (state->done) {
      co_return state->error == 0 ? Result<void>{} : Result<void>(Error(state->error));
    }

    auto task = fn();
    auto result = co_await task;
    if (result) {
      state->done = true;
      state->error = 0;
    } else if (result.error() != UV_ECANCELED) {
      state->done = true;  // sticky: do not retry a real failure
      state->error = result.error();
    }
    co_return result ? Result<void>{} : Result<void>(Error(result.error()));
  }

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace uvpp
