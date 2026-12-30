// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/detail/frame_pool.h>
#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/result.h>
#include <uvpp/core/timer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace uvpp {

template <class T>
class Task;

namespace detail {

/// 协程上下文钩子：由可观测性（日志 LogContext）模块注册，核心 task 不直接依赖日志头。
/// 每个协程 promise 持有一个不透明槽位；挂起时把线程本地上下文栈移入槽位，恢复时换回，
/// 使 LogContext/ContextScope/ScopedField 在 co_await 跨线程迁移后仍保持一致且互不串扰。
struct CoroutineContextHooks {
  void (*capture)(void*& slot) noexcept;
  void (*save_and_clear)(void*& slot) noexcept;
  void (*restore)(void*& slot) noexcept;
  void (*clear_tls)() noexcept;
  void (*destroy)(void*& slot) noexcept;
};

UVPP_API void RegisterCoroutineContextHooks(const CoroutineContextHooks* hooks) noexcept;
UVPP_API const CoroutineContextHooks* GetCoroutineContextHooks() noexcept;

inline void CaptureCoroContext(void*& slot) noexcept {
  const CoroutineContextHooks* hooks = GetCoroutineContextHooks();
  if (hooks != nullptr) hooks->capture(slot);
}
inline void SaveAndClearCoroContext(void*& slot) noexcept {
  const CoroutineContextHooks* hooks = GetCoroutineContextHooks();
  if (hooks != nullptr) hooks->save_and_clear(slot);
}
inline void RestoreCoroContext(void*& slot) noexcept {
  const CoroutineContextHooks* hooks = GetCoroutineContextHooks();
  if (hooks != nullptr) hooks->restore(slot);
}
inline void ClearCoroContextTls() noexcept {
  const CoroutineContextHooks* hooks = GetCoroutineContextHooks();
  if (hooks != nullptr) hooks->clear_tls();
}
inline void DestroyCoroContext(void*& slot) noexcept {
  if (slot == nullptr) return;
  const CoroutineContextHooks* hooks = GetCoroutineContextHooks();
  if (hooks != nullptr) hooks->destroy(slot);
  slot = nullptr;
}

template <class T>
struct TaskPromise;

/// 保存 awaiter（可能来自左值引用，也可能是右值/按值返回）。
template <class A>
struct AwaiterHolder {
  A value;
  template <class U>
  explicit AwaiterHolder(U&& input) noexcept : value(std::forward<U>(input)) {}
  A& get() noexcept { return value; }
};

template <class A>
struct AwaiterHolder<A&> {
  A* ptr;
  explicit AwaiterHolder(A& input) noexcept : ptr(&input) {}
  A& get() noexcept { return *ptr; }
};

/// Per-coroutine state shared by every Task<T> / Task<void> promise.
///
/// Ownership is an explicit reference count, not a shared_ptr held by the frame:
/// a frame owning a shared_ptr to its own control block could never be freed
/// (the classic self-cycle). |refs| counts *owners*: the Task object, a
/// JoinHandle, or the frame itself once it was spawned.
///
///   1. promise ctor      : refs = 1            (owned by whoever got the Task)
///   2. co_await task     : the Task keeps its ref until the co_await statement
///                          ends, then releases it (refs -> 0, frame destroyed)
///   3. Spawn() detached  : the frame takes the ref ("self_owned"), plus one more
///                          ref per JoinHandle
///   4. final_suspend     : a self_owned frame drops its own ref; the last owner
///                          destroys the frame
struct TaskPromiseBase {
#if defined(UVPP_DEBUG_FRAMES)
  static void DbgFrame(const char* what, const void* frame, int refs = -1, int extra = -1) noexcept {
    std::fprintf(stderr, "frame %s %p refs=%d extra=%d\n", what, frame, refs, extra);
  }
#else
  static void DbgFrame(const char*, const void*, int = -1, int = -1) noexcept {}
#endif
  std::coroutine_handle<> continuation{};  ///< the coroutine that co_awaits us
  std::coroutine_handle<> waiter{};        ///< the coroutine awaiting our JoinHandle
  std::function<void()> on_done;           ///< used by WhenAny

  Loop* loop = nullptr;
  std::shared_ptr<CancelState> cancel_state;
  void* context_slot = nullptr;

  std::atomic<int> refs{1};
  bool self_owned = false;
  bool done = false;
  bool cancelled = false;
  bool registered = false;

  // Coroutine frames come from a per-thread free list instead of the general
  // heap: same layout, same lifetime, one pointer swap instead of malloc/free
  // per operation. See detail/frame_pool.h.
  static void* operator new(std::size_t size) noexcept { return FramePool::Allocate(size); }
  static void operator delete(void* p, std::size_t size) noexcept {
    FramePool::Deallocate(p, size);
  }
  static void operator delete(void* p) noexcept { FramePool::Deallocate(p, 0); }

  TaskPromiseBase() {
    CaptureCoroContext(context_slot);
    DbgFrame("ctor", this, refs.load());
  }
  ~TaskPromiseBase() { DestroyCoroContext(context_slot); }
  TaskPromiseBase(const TaskPromiseBase&) = delete;
  TaskPromiseBase& operator=(const TaskPromiseBase&) = delete;

  void SaveContextAndClear() noexcept { SaveAndClearCoroContext(context_slot); }
  void RestoreContext() noexcept { RestoreCoroContext(context_slot); }

  struct InitialAwaiter {
    TaskPromiseBase* promise;
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept { promise->RestoreContext(); }
  };
  InitialAwaiter initial_suspend() noexcept { return {this}; }

  template <class Stored>
  class ContextAwaiter {
   public:
    template <class U>
    ContextAwaiter(TaskPromiseBase* promise, U&& awaiter) noexcept
        : promise_(promise), holder_(std::forward<U>(awaiter)) {}

    bool await_ready() noexcept { return holder_.get().await_ready(); }

    template <class Promise>
    auto await_suspend(std::coroutine_handle<Promise> handle) noexcept
        -> decltype(std::declval<Stored&>().await_suspend(handle)) {
      auto& awaiter = holder_.get();
      using Return = decltype(awaiter.await_suspend(handle));
      if constexpr (std::is_void_v<Return>) {
        awaiter.await_suspend(handle);
        promise_->SaveContextAndClear();
        suspended_ = true;
      } else if constexpr (std::is_same_v<std::remove_cvref_t<Return>, bool>) {
        const bool did_suspend = awaiter.await_suspend(handle);
        if (did_suspend) {
          promise_->SaveContextAndClear();
          suspended_ = true;
        }
        return did_suspend;
      } else {
        Return next = awaiter.await_suspend(handle);
        promise_->SaveContextAndClear();
        suspended_ = true;
        return next;
      }
    }

    decltype(auto) await_resume() noexcept {
      if (suspended_) {
        promise_->RestoreContext();
        suspended_ = false;
      }
      return holder_.get().await_resume();
    }

   private:
    TaskPromiseBase* promise_;
    AwaiterHolder<Stored> holder_;
    bool suspended_ = false;
  };

  /// Hands out this coroutine's cancellation state, creating it on first use.
  /// Every coroutine has one: it is what JoinHandle::Cancel() and the default
  /// argument of every interruptible awaiter use.
  CancelToken MakeToken() noexcept {
    if (cancel_state == nullptr) {
      cancel_state = std::allocate_shared<CancelState>(FrameAllocator<CancelState>{});
      cancel_state->loop = loop;
    }
    return CancelToken(cancel_state);
  }

  void CancelFromOwner() noexcept {
    cancelled = true;
    MakeToken();
    cancel_state->Cancel();
  }

  /// Injects this coroutine's loop and token into an awaiter that understands
  /// them. Opt-in: the awaiter declares OnLoop() / OnToken(), the promise fills
  /// them in. That is why `co_await SleepFor(50ms)` needs no Loop* argument and
  /// why every awaiter is cancellable for free.
  template <class Awaiter>
  void Inject(Awaiter& awaiter) noexcept {
    using Type = std::remove_cvref_t<Awaiter>;
    if constexpr (requires(Type& a) { a.OnLoop(static_cast<Loop*>(nullptr)); }) {
      awaiter.OnLoop(loop != nullptr ? loop : Loop::Current());
    }
    if constexpr (requires(Type& a) { a.OnToken(CancelToken{}); }) {
      awaiter.OnToken(MakeToken());
    }
  }

  /// Loop/token injection plus support for operands that carry their own
  /// `operator co_await` (Event, WaitGroup): the injection has to reach the
  /// awaiter they produce, not the operand.
  ///
  /// The operand case returns an lvalue reference (no copy, no move - that is what
  /// lets a non-movable awaiter work). The operand-with-operator-co_await case
  /// returns the awaiter by value; those awaiters are movable by construction.
  template <class Awaiter>
  auto await_transform(Awaiter&& awaiter) noexcept {
    using Type = std::remove_cvref_t<Awaiter>;
    if constexpr (requires(Type& a) { a.operator co_await(); }) {
      using Inner = std::remove_cvref_t<decltype(awaiter.operator co_await())>;
      Inner inner = awaiter.operator co_await();
      Inject(inner);
      return ContextAwaiter<Inner>(this, std::move(inner));
    } else {
      // 直接 awaiter（如 SleepFor/ConnectTo 返回的不可移动 prvalue）沿用原有借用语义：
      // 操作数临时量活到 co_await 完整表达式结束，包装器只保存引用，绝不拷贝/移动它。
      Inject(awaiter);
      return ContextAwaiter<Type&>(this, awaiter);
    }
  }

  struct FinalAwaiter {
    bool await_ready() const noexcept { return false; }

    template <class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
      Promise& promise = handle.promise();
      TaskPromiseBase::DbgFrame("final", handle.address(), promise.refs.load(), promise.self_owned ? 1 : 0);
      promise.done = true;
      if (promise.self_owned && promise.loop != nullptr) {
        promise.loop->RecordTaskCompleted();
      }
      UnregisterFrame(handle);

      auto waiter = std::exchange(promise.waiter, {});
      auto continuation = std::exchange(promise.continuation, {});
      auto on_done = std::move(promise.on_done);
      promise.on_done = nullptr;
      ClearCoroContextTls();

      std::coroutine_handle<> next =
          waiter ? waiter : (continuation ? continuation : std::noop_coroutine());

      if (on_done) {
        on_done();
      }

      // Everything below is the last use of |promise|: dropping the last
      // reference destroys the frame we are currently suspended in.
      if (promise.self_owned) {
        if (promise.refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
          UnregisterFrame(handle);  // a destroyed frame must leave the teardown registry
          handle.destroy();
        }
      }
      return next;
    }

    void await_resume() const noexcept {}
  };

  FinalAwaiter final_suspend() noexcept { return {}; }

  /// uvpp is built without exceptions, so this is unreachable in a library-only
  /// program. The language requires it; terminate rather than continue with a
  /// broken frame.
  void unhandled_exception() noexcept { std::terminate(); }

  /// Drops the frame from its loop's registry (no-op if it was never added).
  template <class Promise>
  static void UnregisterFrame(std::coroutine_handle<Promise> handle) noexcept {
    Promise& promise = handle.promise();
    if (!promise.registered) {
      return;
    }
    promise.registered = false;
    if (promise.loop != nullptr) {
      promise.loop->UnregisterCoroutine(handle.address());
    }
  }

  /// The frame that co_awaits this one, or null for a root (a spawned task).
  /// The teardown needs it to destroy parents before their children: destroying a
  /// child first would leave the parent's `Task` decrementing freed memory.
  template <class Promise>
  static void* ContinuationOf(void* address) noexcept {
    auto next = std::coroutine_handle<Promise>::from_address(address).promise().continuation;
    return next ? next.address() : nullptr;
  }

  /// Reports a frame's owner count to the teardown without knowing its type.
  template <class Promise>
  static unsigned RefCountOf(void* address) noexcept {
    return std::coroutine_handle<Promise>::from_address(address).promise().refs.load(
        std::memory_order_relaxed);
  }

  /// Drops one owner reference *and* the frame's link to its loop, so that a
  /// frame which outlives the loop can still be released safely afterwards.
  /// Used by the loop teardown for frames an outside owner still holds.
  template <class Promise>
  static void ReleaseOf(void* address) noexcept {
    auto handle = std::coroutine_handle<Promise>::from_address(address);
    Promise& promise = handle.promise();
    promise.registered = false;
    promise.loop = nullptr;
    if (promise.refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      handle.destroy();
    }
  }

  /// Adds the frame to its loop's registry so the loop can destroy what is still
  /// suspended when it shuts down; Loop::LiveCoroutines() is the diagnostic.
  template <class Promise>
  void RegisterWithLoop(std::coroutine_handle<Promise> handle) noexcept {
    if (registered || loop == nullptr) {
      return;
    }
    registered = loop->RegisterCoroutine(handle.address(), &RefCountOf<Promise>, &ContinuationOf<Promise>,
                                         &ReleaseOf<Promise>);
  }

  template <class Promise>
  void UnregisterSelf(std::coroutine_handle<Promise> handle) noexcept {
    UnregisterFrame(handle);
  }
};

/// Type-erased frame operations, so JoinHandle does not have to be a template.
struct FrameOps {
  void (*release)(std::coroutine_handle<>);
  bool (*done)(std::coroutine_handle<>);
  bool (*cancelled)(std::coroutine_handle<>);
  void (*set_waiter)(std::coroutine_handle<>, std::coroutine_handle<>);
  void (*set_on_done)(std::coroutine_handle<>, std::function<void()>);
  void (*cancel)(std::coroutine_handle<>);
  CancelToken (*token)(std::coroutine_handle<>);
};

template <class Promise>
struct FrameOpsFor {
  static void Release(std::coroutine_handle<> handle) noexcept {
    auto typed = std::coroutine_handle<Promise>::from_address(handle.address());
    int before = typed.promise().refs.fetch_sub(1, std::memory_order_acq_rel);
    TaskPromiseBase::DbgFrame("release", handle.address(), before, before == 1 ? 1 : 0);
    if (before == 1) {
      TaskPromiseBase::UnregisterFrame(typed);
      typed.destroy();
      TaskPromiseBase::DbgFrame("released-destroy", handle.address(), 0, 0);
    }
  }
  static bool Done(std::coroutine_handle<> handle) noexcept {
    return std::coroutine_handle<Promise>::from_address(handle.address()).promise().done;
  }
  static bool Cancelled(std::coroutine_handle<> handle) noexcept {
    return std::coroutine_handle<Promise>::from_address(handle.address()).promise().cancelled;
  }
  static void SetWaiter(std::coroutine_handle<> handle, std::coroutine_handle<> waiter) noexcept {
    std::coroutine_handle<Promise>::from_address(handle.address()).promise().waiter = waiter;
  }
  static void SetOnDone(std::coroutine_handle<> handle, std::function<void()> fn) noexcept {
    std::coroutine_handle<Promise>::from_address(handle.address()).promise().on_done = std::move(fn);
  }
  static void Cancel(std::coroutine_handle<> handle) noexcept {
    std::coroutine_handle<Promise>::from_address(handle.address()).promise().CancelFromOwner();
  }
  static CancelToken Token(std::coroutine_handle<> handle) noexcept {
    return std::coroutine_handle<Promise>::from_address(handle.address()).promise().MakeToken();
  }

  static const FrameOps* Get() noexcept {
    static const FrameOps ops = {&Release, &Done, &Cancelled, &SetWaiter, &SetOnDone, &Cancel, &Token};
    return &ops;
  }
};

/// A frame handle that owns exactly one reference.
class FrameRef {
 public:
  FrameRef() noexcept = default;
  FrameRef(std::coroutine_handle<> handle, const FrameOps* ops) noexcept : handle_(handle), ops_(ops) {}

  FrameRef(FrameRef&& other) noexcept : handle_(std::exchange(other.handle_, {})), ops_(other.ops_) {}

  FrameRef& operator=(FrameRef&& other) noexcept {
    if (this != &other) {
      Reset();
      handle_ = std::exchange(other.handle_, {});
      ops_ = other.ops_;
    }
    return *this;
  }

  FrameRef(const FrameRef&) = delete;
  FrameRef& operator=(const FrameRef&) = delete;

  ~FrameRef() { Reset(); }

  bool valid() const noexcept { return static_cast<bool>(handle_); }
  bool done() const noexcept { return !valid() || ops_->done(handle_); }
  bool cancelled() const noexcept { return valid() && ops_->cancelled(handle_); }
  void set_waiter(std::coroutine_handle<> waiter) noexcept { ops_->set_waiter(handle_, waiter); }
  void set_on_done(std::function<void()> fn) noexcept { ops_->set_on_done(handle_, std::move(fn)); }
  void cancel() noexcept { if (valid()) ops_->cancel(handle_); }
  CancelToken token() const noexcept { return valid() ? ops_->token(handle_) : CancelToken{}; }

  void Reset() noexcept {
    if (handle_) {
      auto handle = std::exchange(handle_, {});
      ops_->release(handle);
      ops_ = nullptr;
    }
  }

 private:
  std::coroutine_handle<> handle_{};
  const FrameOps* ops_ = nullptr;
};

template <class T>
struct TaskPromise : TaskPromiseBase {
  std::optional<T> result;

  void return_value(T value) { result.emplace(std::move(value)); }

  Task<T> get_return_object() noexcept;
};

template <>
struct TaskPromise<void> : TaskPromiseBase {
  void return_void() noexcept {}

  Task<void> get_return_object() noexcept;
};

}  // namespace detail

/// A lazy coroutine that produces a T.
///
/// Lazy: nothing runs until it is co_awaited or handed to Spawn()/UVPP_GO().
/// Move-only; the frame is destroyed when the last owner lets go, which is what
/// makes dropping a task run its `defer` blocks.
///
/// Errors are values (`Result<T>`), never exceptions:
///
///     Task<Result<void>> Fetch(Tcp* tcp) {
///       UVPP_TRY_VOID(co_await ConnectTo(tcp, Endpoint::FromString("127.0.0.1:80")));
///       co_return Result<void>{};
///     }
template <class T>
class Task {
 public:
  using value_type = T;
  using promise_type = detail::TaskPromise<T>;
  using Handle = std::coroutine_handle<promise_type>;

  Task() noexcept = default;
  Task(Task&& other) noexcept : handle_(std::exchange(other.handle_, Handle{})) {}

  Task& operator=(Task&& other) noexcept {
    if (this != &other) {
      Reset();
      handle_ = std::exchange(other.handle_, Handle{});
    }
    return *this;
  }

  ~Task() { Reset(); }

  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  bool valid() const noexcept { return static_cast<bool>(handle_); }
  bool done() const noexcept { return handle_ && handle_.promise().done; }

  /// Transfers ownership of the frame; the caller must resume()/destroy() it, or
  /// hand it to Spawn().
  Handle release() noexcept { return std::exchange(handle_, Handle{}); }

  // --- awaiter --------------------------------------------------------------

  bool await_ready() const noexcept { return !handle_ || handle_.promise().done; }

  std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting) noexcept {
    detail::TaskPromiseBase::DbgFrame("suspend-child", handle_.address(), 0, 0);
    handle_.promise().continuation = awaiting;
    return handle_;  // symmetric transfer: start the child right now
  }

  decltype(auto) await_resume() {
    // Precondition: this Task owns a frame that ran to completion, and the value
    // has not been consumed yet. Awaiting a task twice is a programming error.
    promise_type& promise = handle_.promise();
    if constexpr (std::is_void_v<T>) {
      return;
    } else {
      T value = std::move(*promise.result);
      promise.result.reset();
      return value;
    }
  }

  /// This coroutine's own cancellation (what JoinHandle::Cancel() triggers).
  CancelToken Token() noexcept { return handle_ ? handle_.promise().MakeToken() : CancelToken{}; }

 private:
  template <class U>
  friend struct detail::TaskPromise;

  explicit Task(Handle handle) noexcept : handle_(handle) {}

  void Reset() noexcept {
    if (handle_) {
      auto handle = std::exchange(handle_, Handle{});
      detail::FrameOpsFor<promise_type>::Release(handle);
    }
  }

  Handle handle_{};
};

namespace detail {

template <class T>
inline Task<T> TaskPromise<T>::get_return_object() noexcept {
  auto handle = std::coroutine_handle<TaskPromise<T>>::from_promise(*this);
#if defined(UVPP_DEBUG_FRAMES)
  std::fprintf(stderr, "obj %p T=%s\n", handle.address(), __PRETTY_FUNCTION__);
#endif
  loop = loop != nullptr ? loop : Loop::Current();
  if (registered || loop == nullptr) {
    return Task<T>(handle);
  }
  registered = loop->RegisterCoroutine(handle.address(), &TaskPromiseBase::RefCountOf<TaskPromise<T>>,
                                      &TaskPromiseBase::ContinuationOf<TaskPromise<T>>,
                                      &TaskPromiseBase::ReleaseOf<TaskPromise<T>>);
  return Task<T>(handle);
}

inline Task<void> TaskPromise<void>::get_return_object() noexcept {
  auto handle = std::coroutine_handle<TaskPromise<void>>::from_promise(*this);
#if defined(UVPP_DEBUG_FRAMES)
  std::fprintf(stderr, "obj %p T=%s\n", handle.address(), __PRETTY_FUNCTION__);
#endif
  loop = loop != nullptr ? loop : Loop::Current();
  if (registered || loop == nullptr) {
    return Task<void>(handle);
  }
  registered = loop->RegisterCoroutine(handle.address(), &TaskPromiseBase::RefCountOf<TaskPromise<void>>,
                                      &TaskPromiseBase::ContinuationOf<TaskPromise<void>>,
                                      &TaskPromiseBase::ReleaseOf<TaskPromise<void>>);
  return Task<void>(handle);
}

}  // namespace detail

/// Type-erased, *joinable* handle to a spawned coroutine: what Go's `go` does not
/// give you and what this layer adds.
///
///     JoinHandle worker = Spawn(loop, Serve(conn));
///     ...
///     UVPP_TRY_VOID(co_await worker);   // waits; UV_ECANCELED if cancelled
class UVPP_API JoinHandle {
 public:
  using Handle = detail::FrameRef;

  JoinHandle() noexcept = default;
  explicit JoinHandle(Handle frame) noexcept : frame_(std::move(frame)) {}

  bool valid() const noexcept { return frame_.valid(); }
  bool done() const noexcept { return frame_.done(); }
  bool cancelled() const noexcept { return frame_.cancelled(); }

  /// Asks the coroutine to stop: every interruptible co_await inside it returns
  /// UV_ECANCELED and the body unwinds, running its `defer` blocks.
  void Cancel() noexcept { frame_.cancel(); }

  /// The coroutine's own cancellation token, for callers that pass it explicitly
  /// instead of relying on JoinHandle::Cancel().
  CancelToken Token() const noexcept { return frame_.token(); }

  /// `co_await handle` - Result<void> is UV_ECANCELED when it was cancelled.
  bool await_ready() const noexcept { return !frame_.valid() || frame_.done(); }

  bool await_suspend(std::coroutine_handle<> waiter) noexcept {
    if (!frame_.valid()) {
      return false;
    }
    frame_.set_waiter(waiter);
    return true;
  }

  Result<void> await_resume() const noexcept {
    if (frame_.cancelled()) {
      return Error(UV_ECANCELED);
    }
    return {};
  }

  /// Used by WhenAny(): fires when the coroutine reaches its final suspend point.
  void SetOnDone(std::function<void()> fn) noexcept { frame_.set_on_done(std::move(fn)); }

  detail::FrameRef& frame() noexcept { return frame_; }
  const detail::FrameRef& frame() const noexcept { return frame_; }

 private:
  detail::FrameRef frame_;
};

/// Starts |task| on |loop|: Go's `go` with a handle.
///
/// The task runs on the loop thread. Called from that thread it starts
/// immediately, from anywhere else it is queued. If the loop is already shutting
/// down the task is destroyed without running (its `defer` blocks still run).
///
/// The returned handle owns the frame: drop it and the coroutine keeps running
/// to completion on its own (fire and forget), co_await it to join, Cancel() it
/// to ask it to stop early.
template <class T>
[[nodiscard]] JoinHandle Spawn(Loop* loop, Task<T> task) {
  if (!task.valid()) {
    return JoinHandle();
  }
  using promise_type = typename Task<T>::promise_type;
  auto handle = task.release();

  promise_type& promise = handle.promise();
  promise.loop = loop;
  promise.self_owned = true;
  promise.refs.fetch_add(1, std::memory_order_relaxed);  // the JoinHandle's reference
  if (promise.cancel_state != nullptr && promise.cancel_state->loop == nullptr) {
    promise.cancel_state->loop = loop;
  }
  promise.RegisterWithLoop(handle);

  auto start = [handle]() mutable {
    if (handle.promise().done) {
      return;
    }
    uvpp::detail::ResumeCoroutine(handle);
  };

  if (loop == nullptr) {
    detail::FrameOpsFor<promise_type>::Release(handle);
    return JoinHandle();
  }

  bool started = false;
  if (loop->IsLoopThread()) {
    loop->RecordTaskSpawned();
    start();
    started = true;
  } else if (loop->Post(start)) {
    loop->RecordTaskSpawned();
    started = true;
  }

  if (!started) {
    // The loop is shutting down: nobody will ever run the body. Destroying the
    // frame here runs its `defer` blocks, which is the documented behaviour.
    detail::FrameOpsFor<promise_type>::Release(handle);
    return JoinHandle();
  }

  return JoinHandle(detail::FrameRef(handle, detail::FrameOpsFor<promise_type>::Get()));
}

/// Fire-and-forget startup: Go's `go f()`.  Same as Spawn() but discards the
/// returned JoinHandle, so the frame keeps itself alive until it finishes.
template <class T>
void Go(Loop* loop, Task<T> task) {
  (void)Spawn(loop, std::move(task));
}

/// Explicitly detaches a spawned coroutine: the handle's join reference is
/// dropped while the coroutine keeps running.  Equivalent to letting the
/// JoinHandle go out of scope, spelled out where intent matters.
inline void Detach(JoinHandle handle) noexcept { (void)handle; }

/// Explicit join helper for symmetry with Go()/Detach(): `Result<void>` with
/// UV_ECANCELED if the task was cancelled.  Same as `co_await handle`.
inline Task<Result<void>> Join(JoinHandle handle) {
  co_return co_await handle;
}

namespace detail {
template <class Fn>
Task<void> CallOnLoop(Fn fn) {
  fn();
  co_return;
}
}  // namespace detail

/// Explicit cross-thread entry: run |fn| on |loop|'s thread and return a
/// JoinHandle.  |fn| is a plain synchronous callable returning void; it is
/// posted to the loop (or run immediately if already on that thread), so it can
/// touch loop-affine objects without the caller having to know the thread rules.
/// Use Spawn() when the work is itself a coroutine.
template <class Fn>
  requires std::invocable<Fn&> && std::is_void_v<std::invoke_result_t<Fn&>>
JoinHandle GoOn(Loop* loop, Fn fn) {
  return Spawn(loop, detail::CallOnLoop(std::move(fn)));
}

/// Runs the body at scope exit - including when the scope is a coroutine frame
/// that is being destroyed, which is what makes it behave like Go's defer.
///
/// The body may not co_await: it is a plain lambda, synchronously executed, so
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

  void Dismiss() noexcept { active_ = false; }

 private:
  F f_;
  bool active_ = true;
};

template <class F>
[[nodiscard]] DeferScope<F> MakeDefer(F f) noexcept(std::is_nothrow_move_constructible_v<F>) {
  return DeferScope<F>(std::move(f));
}

/// Suspends until |delay| elapsed or the coroutine is cancelled.
///
/// The loop and this coroutine's own token are injected by the promise, so no
/// argument is needed: `co_await SleepFor(50ms)`.
class UVPP_API SleepAwaiter {
 public:
  explicit SleepAwaiter(std::chrono::milliseconds delay) noexcept : delay_(delay) {}
  SleepAwaiter(std::chrono::milliseconds delay, CancelToken token) noexcept
      : token_(std::move(token)), delay_(delay) {}

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() const noexcept { return delay_.count() <= 0; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<void> await_resume() const noexcept;

  ~SleepAwaiter();

 private:
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::chrono::milliseconds delay_;
  std::shared_ptr<Timer> timer_;
  detail::OpPtr op_;
  detail::HookRegistration hook_;
};

inline SleepAwaiter SleepFor(std::chrono::milliseconds delay) noexcept { return SleepAwaiter(delay); }
inline SleepAwaiter SleepFor(std::chrono::milliseconds delay, CancelToken token) noexcept {
  return SleepAwaiter(delay, std::move(token));
}

/// Yields to the loop: the coroutine resumes on a later tick, after the tasks
/// already queued (the cooperative equivalent of `runtime.Gosched()`).
///
/// Named SchedYield() and not Yield(): winnt.h defines a function-like macro
/// called Yield(), which would rewrite a public name of that spelling away.
class UVPP_API YieldAwaiter {
 public:
  YieldAwaiter() noexcept = default;

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return loop_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  void await_resume() const noexcept {}

  ~YieldAwaiter();

 private:
  Loop* loop_ = nullptr;
  detail::OpPtr op_;
};

inline YieldAwaiter SchedYield() noexcept { return YieldAwaiter(); }

/// Cancels a CancelSource after a timeout - Go's `context.WithTimeout`.
///
///     Deadline deadline(loop, 500ms);
///     Result<std::string> r = co_await reader.Read(deadline.Token());
///     if (IsError(r, UV_ECANCELED)) { /* timed out */ }
class UVPP_API Deadline {
 public:
  /// |loop| must be the loop the operations run on; pass Loop::Current() (the
  /// default) when constructing on the loop thread.
  explicit Deadline(Loop* loop, std::chrono::milliseconds timeout);
  /// Also cancelled when |parent| is cancelled - `context.WithTimeout(parent)`.
  /// The child cancelling does not touch the parent.
  Deadline(Loop* loop, std::chrono::milliseconds timeout, CancelToken parent);
  ~Deadline();

  Deadline(const Deadline&) = delete;
  Deadline& operator=(const Deadline&) = delete;

  CancelToken Token() const noexcept { return source_->Token(); }
  bool expired() const noexcept { return source_->cancelled(); }

  /// Re-arms the deadline for another operation, reusing the source and the
  /// timer. Constructing a `Deadline` per request costs a `CancelSource`
  /// allocation plus `uv_timer_init`/`uv_close`; an HTTP keep-alive loop, which
  /// needs a fresh deadline per request on one connection, pays that on every
  /// request unless it resets one instead. Only safe once the previous
  /// operation is fully done and no awaiter still holds the old token.
  void Reset(std::chrono::milliseconds timeout);

 private:
  std::shared_ptr<CancelSource> source_;
  std::shared_ptr<Timer> timer_;
};

/// A set of spawned coroutines that stop together.
///
///     TaskGroup group(loop);
///     for (auto& conn : connections) group.Spawn(Serve(conn));
///     UVPP_TRY_VOID(co_await group.Wait());
///
/// The destructor cancels every coroutine that is still running, then drops the
/// handles (the frames finish their cancellation path on their own).
class UVPP_API TaskGroup {
 public:
  explicit TaskGroup(Loop* loop) noexcept : loop_(loop) {}
  ~TaskGroup();

  TaskGroup(const TaskGroup&) = delete;
  TaskGroup& operator=(const TaskGroup&) = delete;

  template <class T>
  void Spawn(Task<T> task) {
    handles_.push_back(uvpp::Spawn(loop_, std::move(task)));
  }

  void Cancel() noexcept {
    for (auto& handle : handles_) {
      handle.Cancel();
    }
  }

  std::size_t size() const noexcept { return handles_.size(); }

  bool await_ready() const noexcept;
  bool await_suspend(std::coroutine_handle<> waiter) noexcept;
  Result<void> await_resume() noexcept;

 private:
  struct WaitState;
  Loop* loop_ = nullptr;
  std::vector<JoinHandle> handles_;
  std::shared_ptr<WaitState> wait_state_;
};

namespace detail {

/// Async counting gate used by ErrGroup::SetLimit().  Loop-affine: Acquire()
/// takes a slot immediately when one is free, otherwise parks in FIFO order;
/// Release() transfers the slot straight to the next waiter or decrements the
/// active count.  A cancelled waiter is removed without consuming a slot.
class UVPP_API ErrGroupGate {
 public:
  struct Waiter {
    std::coroutine_handle<> handle{};
    Loop* loop = nullptr;
    int error = 0;
    bool done = false;
  };

  explicit ErrGroupGate(std::size_t max_active = 0) noexcept : limit(max_active) {}

  std::size_t limit = 0;
  std::size_t active = 0;
  std::vector<std::shared_ptr<Waiter>> waiters;

  static void WakeWaiter(std::coroutine_handle<> handle, Loop* loop) noexcept {
    if (!handle) {
      return;
    }
    if (loop != nullptr) {
      if (loop->Post([handle]() { uvpp::detail::ResumeCoroutine(handle); })) {
        return;
      }
      if (loop->IsLoopThread()) {
        uvpp::detail::ResumeCoroutine(handle);
      }
      return;
    }
    uvpp::detail::ResumeCoroutine(handle);
  }

  void Release() noexcept {
    while (!waiters.empty()) {
      auto waiter = waiters.front();
      waiters.erase(waiters.begin());
      if (waiter->done) {
        continue;
      }
      waiter->done = true;
      waiter->error = 0;
      WakeWaiter(waiter->handle, waiter->loop);
      return;
    }
    if (active > 0) {
      --active;
    }
  }

  class AcquireAwaiter {
   public:
    AcquireAwaiter(ErrGroupGate* gate, CancelToken token) noexcept
        : gate_(gate), token_(std::move(token)) {}

    AcquireAwaiter(AcquireAwaiter&& other) noexcept
        : gate_(other.gate_),
          loop_(other.loop_),
          token_(std::move(other.token_)),
          code_(other.code_),
          acquired_(other.acquired_),
          node_(std::move(other.node_)),
          hook_(std::move(other.hook_)) {
      other.gate_ = nullptr;
    }

    ~AcquireAwaiter() {
      hook_.Reset();
      if (node_ && !node_->done && gate_ != nullptr) {
        node_->done = true;
        auto it = std::find(gate_->waiters.begin(), gate_->waiters.end(), node_);
        if (it != gate_->waiters.end()) {
          gate_->waiters.erase(it);
        }
      }
    }

    void OnLoop(Loop* loop) noexcept { loop_ = loop; }
    void OnToken(CancelToken token) noexcept {
      if (!token_.valid()) token_ = std::move(token);
    }

    bool await_ready() const noexcept { return gate_ == nullptr; }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (gate_ == nullptr || gate_->limit == 0) {
        acquired_ = true;
        return false;
      }
      if (token_.cancelled()) {
        code_ = token_.reason() != 0 ? token_.reason() : UV_ECANCELED;
        return false;
      }
      if (gate_->active < gate_->limit) {
        ++gate_->active;
        acquired_ = true;
        return false;
      }
      auto node = std::make_shared<Waiter>();
      node->handle = handle;
      node->loop = loop_;
      node_ = node;
      gate_->waiters.push_back(node);
      if (token_.valid()) {
        ErrGroupGate* gate = gate_;
        hook_ = HookRegistration(token_.state(), [gate, node]() {
          auto it = std::find(gate->waiters.begin(), gate->waiters.end(), node);
          if (it != gate->waiters.end() && !node->done) {
            gate->waiters.erase(it);
            node->error = UV_ECANCELED;
            node->done = true;
            WakeWaiter(node->handle, node->loop);
          }
        });
      }
      return true;
    }

    Result<void> await_resume() noexcept {
      hook_.Reset();
      if (acquired_) {
        return {};
      }
      const int code = code_ != 0 ? code_ : (node_ ? node_->error : 0);
      return code < 0 ? Result<void>(Error(code)) : Result<void>{};
    }

   private:
    ErrGroupGate* gate_ = nullptr;
    Loop* loop_ = nullptr;
    CancelToken token_;
    int code_ = 0;
    bool acquired_ = false;
    std::shared_ptr<Waiter> node_;
    HookRegistration hook_;
  };

  AcquireAwaiter Acquire(CancelToken token = {}) noexcept {
    return AcquireAwaiter(this, std::move(token));
  }
};

/// Shared state of one ErrGroup: the first failure, and the source that cancels
/// the siblings once it is recorded.
struct UVPP_API ErrGroupState {
  std::atomic<int> error{0};
  std::shared_ptr<CancelSource> source;
  std::shared_ptr<ErrGroupGate> gate;
  bool aggregate = false;
  std::vector<int> errors;

  /// Records |code| as the group's failure and cancels the siblings. Later
  /// failures are ignored, and so is a cancellation the group itself caused.
  void Fail(int code) noexcept;
};

/// Wraps a group member so the group can see the verdict. JoinHandle erases the
/// task's value type, so the group cannot read the child's Result any other way.
template <class Fn>
  requires std::invocable<Fn&>
Task<void> RunInGroup(Fn fn, std::shared_ptr<ErrGroupState> state) {
  auto task = fn();
  auto result = co_await task;
  if (!result) {
    state->Fail(result.error());
  }
}

/// The same, for a member that wants the group's token handed to it - the
/// `fn(CancelToken)` form, so a member cannot forget to observe cancellation.
template <class Fn>
  requires(!std::invocable<Fn&>) && std::invocable<Fn&, CancelToken>
Task<void> RunInGroup(Fn fn, std::shared_ptr<ErrGroupState> state) {
  auto task = fn(state->source->Token());
  auto result = co_await task;
  if (!result) {
    state->Fail(result.error());
  }
}

/// Wraps one member behind ErrGroup::SetLimit(): waits for a slot (observing
/// the group's token), runs the member, and always returns the slot even when
/// the member is cancelled or fails.
template <class Fn>
Task<void> RunInGroupLimited(Fn fn, std::shared_ptr<ErrGroupState> state) {
  auto acquired = co_await state->gate->Acquire(state->source->Token());
  if (!acquired) {
    co_return;  // cancelled while queued: not a member failure
  }
  DeferScope release([gate = state->gate]() { gate->Release(); });
  co_await RunInGroup(std::move(fn), state);
}

}  // namespace detail

/// Optional ErrGroup tuning; both defaults keep the classic Go behaviour.
struct ErrGroupOptions {
  /// Maximum members running at once; 0 = unlimited.  Must be set before Go().
  std::size_t limit = 0;
  /// When true, every non-cancellation failure is appended to errors() instead
  /// of only remembering the first error.  The group result is still the first
  /// failure (Result carries one code).
  bool aggregate_errors = false;
};

/// Go's `errgroup.Group`, with the cancellation that Go adds on top of it.
///
/// Every member runs concurrently; the first member to fail decides the group's
/// error and cancels the rest, and `co_await group` returns after every member
/// has finished (with that first error). A cancellation that the group itself
/// issued - because a sibling failed, or because someone called Cancel() - is
/// not reported as a failure, so awaiting a group you cancelled yourself
/// succeeds.
///
///     ErrGroup group(loop);
///     for (auto& shard : shards) {
///       group.Go([&shard, token = group.Token()]() { return Fetch(shard, token); });
///     }
///     UVPP_TRY_VOID(co_await group);   // first failure, everything cancelled
///
/// The group is single-loop and must be awaited on its loop thread; every Go()
/// must happen before that await.
class UVPP_API ErrGroup {
 public:
  explicit ErrGroup(Loop* loop = nullptr);
  ErrGroup(Loop* loop, ErrGroupOptions options);

  ~ErrGroup();

  ErrGroup(const ErrGroup&) = delete;
  ErrGroup& operator=(const ErrGroup&) = delete;

  /// Adds a member and starts it. |fn| is a callable returning a Task, either
  /// nullary or taking the group's CancelToken; only whether it succeeds matters,
  /// so the task's value type is free. The token-taking form is the reliable one:
  /// a member that never looks at it cannot be cancelled by its siblings'
  /// failures (Go has the same requirement - you have to thread the ctx in).
  ///
  /// The group owns the member's handle from here on (per-member cancel is not
  /// part of Go's errgroup either: Cancel() stops the whole group).
  template <class Fn>
  requires std::invocable<Fn&> || std::invocable<Fn&, CancelToken>
  void Go(Fn&& fn) {
    auto callable = std::decay_t<Fn>(std::forward<Fn>(fn));
    if (state_->gate != nullptr && state_->gate->limit > 0) {
      handles_.push_back(
          uvpp::Spawn(loop_, detail::RunInGroupLimited(std::move(callable), state_)));
    } else {
      handles_.push_back(uvpp::Spawn(loop_, detail::RunInGroup(std::move(callable), state_)));
    }
  }

  /// Sets the concurrency ceiling; 0 = unlimited.  Call before Go().
  void SetLimit(std::size_t limit) noexcept {
    if (state_->gate != nullptr) {
      state_->gate->limit = limit;
    }
  }
  std::size_t limit() const noexcept {
    return state_->gate != nullptr ? state_->gate->limit : 0;
  }
  /// Every recorded failure when aggregate_errors is on (first error first).
  std::vector<int> errors() const;

  /// Cancels every member. Failure already recorded stays recorded.
  void Cancel() noexcept { state_->source->Cancel(); }

  /// The token to hand to every member (already cancelled when the group failed
  /// or was cancelled): `group.Go([token = group.Token()]{ return Work(token); });`
  CancelToken Token() const noexcept { return state_->source->Token(); }

  bool cancelled() const noexcept { return state_->source->cancelled(); }

  std::size_t size() const noexcept { return handles_.size(); }

  bool await_ready() const noexcept;
  bool await_suspend(std::coroutine_handle<> waiter) noexcept;
  Result<void> await_resume() noexcept;

 private:
  struct WaitState;

  Loop* loop_ = nullptr;
  std::shared_ptr<detail::ErrGroupState> state_;
  std::vector<JoinHandle> handles_;
  std::shared_ptr<WaitState> wait_state_;
};

/// Waits for all handles. They already run concurrently; this only joins.
UVPP_API Task<Result<void>> WhenAll(std::vector<JoinHandle> handles);

/// Waits for the first handle to finish and returns its index.
UVPP_API Task<Result<std::size_t>> WhenAny(std::vector<JoinHandle> handles);

}  // namespace uvpp

/// Starts a detached task on a loop: `UVPP_GO(loop, Body(loop, conn));`
///
/// Deliberately macro-based and prefixed instead of a lowercase `go`: `go` is a
/// perfectly ordinary variable name, and a function-like macro with that name
/// would break unrelated code in every translation unit that includes this
/// header.
#define UVPP_GO(loop, ...) static_cast<void>(::uvpp::Spawn((loop), (__VA_ARGS__)))

#define UVPP_DEFER_CAT_INNER(a, b) a##b
#define UVPP_DEFER_CAT(a, b) UVPP_DEFER_CAT_INNER(a, b)

/// Runs the statement at scope exit: `UVPP_DEFER(client->Close());`
///
/// Works in ordinary functions and in coroutines (the scope then ends when the
/// frame is destroyed). Multiple defers run in reverse order of declaration,
/// like Go. __COUNTER__ keeps several defers on one line distinct.
#define UVPP_DEFER(...)                                                     \
  [[maybe_unused]] auto UVPP_DEFER_CAT(uvpp_defer_, __COUNTER__) =           \
      ::uvpp::MakeDefer([&]() { __VA_ARGS__; })
