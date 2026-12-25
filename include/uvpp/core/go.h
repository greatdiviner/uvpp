// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/core/timer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace uvpp {

namespace detail {

/// One parked coroutine.
///
/// Unpark() does not resume inline when a loop is known: it posts, so a tight
/// send/receive ping-pong keeps a flat stack instead of recursing - the C++
/// equivalent of Go's scheduler making the receiver *runnable* instead of running
/// it on the sender's stack. The inline fallback only happens on the loop thread
/// when the queue refuses the task, so "Post said no" cannot become a lost
/// wakeup.
struct CoroWaiter {
  std::coroutine_handle<> handle{};
  Loop* loop = nullptr;
  std::chrono::steady_clock::time_point parked_at{};

  bool parked() const noexcept { return static_cast<bool>(handle); }

  void Park(std::coroutine_handle<> h, Loop* l) noexcept {
    handle = h;
    loop = l;
    parked_at = std::chrono::steady_clock::now();
  }

  void Unpark() noexcept {
    auto h = std::exchange(handle, std::coroutine_handle<>{});
    if (!h) {
      return;
    }
    if (Loop* metrics_loop = loop != nullptr ? loop : Loop::Current()) {
      metrics_loop->RecordParkWait(std::chrono::steady_clock::now() - parked_at);
    }
    if (loop != nullptr) {
      if (loop->Post([h]() { detail::ResumeCoroutine(h); })) {
        return;
      }
      if (loop->IsLoopThread()) {
        detail::ResumeCoroutine(h);
      }
      return;  // loop is shutting down: its teardown owns the frame now
    }
    detail::ResumeCoroutine(h);
  }
};

/// Shared state of one Select() wait: which case won, and who to resume.
///
/// A select case parks a normal channel node, but instead of resuming a single
/// coroutine it races to set `winner` from -1 to its case index.  The first
/// claim wins, so a channel that finds a stale select node can skip it without
/// performing its send/receive (Go's select performs exactly one ready case).
/// `woke` makes Wake() idempotent even when losing cases are cancelled later.
struct SelectState {
  Loop* loop = nullptr;
  std::coroutine_handle<> waiter{};
  std::chrono::steady_clock::time_point armed_at{};
  std::atomic<int> winner{-1};
  std::atomic<bool> woke{false};

  bool Claim(int index) noexcept {
    int expected = -1;
    return winner.compare_exchange_strong(expected, index, std::memory_order_acq_rel);
  }

  void Wake() noexcept {
    if (woke.exchange(true, std::memory_order_acq_rel)) return;
    auto handle = waiter;
    if (!handle) return;
    if (loop != nullptr) {
      if (armed_at != std::chrono::steady_clock::time_point{}) {
        loop->RecordParkWait(std::chrono::steady_clock::now() - armed_at);
        armed_at = {};
      }
      if (loop->Post([handle]() { ResumeCoroutine(handle); })) return;
      if (loop->IsLoopThread()) ResumeCoroutine(handle);
      return;
    }
    ResumeCoroutine(handle);
  }
};

/// Heap-allocated wait state of one pending primitive operation.
///
/// It is deliberately *not* a member the callbacks point at: an awaiter may be
/// moved (the promise does that whenever `co_await wg` has to fetch the awaiter
/// out of an operand) and may be destroyed while the primitive still refers to
/// it. Nodes are shared between the awaiter and the primitive, and the primitive
/// prunes the ones marked done, so neither side can dangle.
struct ParkNode {
  CoroWaiter waiter;
  int error = 0;
  bool done = false;
  /// Set only for nodes parked by Select: the shared race state and case index.
  SelectState* select_state = nullptr;
  int select_index = -1;

  bool live() const noexcept { return !done && (waiter.parked() || select_state != nullptr); }

  /// Claim this select case as the winner (always succeeds for normal nodes).
  bool TryClaim() noexcept {
    return select_state == nullptr || select_state->Claim(select_index);
  }

  void Finish(int code) noexcept {
    error = code;
    done = true;
  }

  /// Wakes the coroutine (or the selector) that owns this node; the waiter
  /// reads |error| (or its value) afterwards.
  void Wake() noexcept {
    if (select_state != nullptr) {
      select_state->Wake();
      return;
    }
    waiter.Unpark();
  }
};

/// Removes |node| from |nodes|; used by the cancellation hooks.
template <class Node>
inline bool DropNode(std::vector<std::shared_ptr<Node>>& nodes, const std::shared_ptr<Node>& node) noexcept {
  auto it = std::find(nodes.begin(), nodes.end(), node);
  if (it == nodes.end()) {
    return false;
  }
  nodes.erase(it);
  return true;
}

/// Drops every node that can no longer be woken (finished, or its frame died).
template <class Node>
inline void PruneNodes(std::vector<std::shared_ptr<Node>>& nodes) noexcept {
  nodes.erase(std::remove_if(nodes.begin(), nodes.end(),
                             [](const std::shared_ptr<Node>& node) {
                               if (!node->live()) {
                                 node->done = true;
                                 return true;
                               }
                               return false;
                             }),
              nodes.end());
}

}  // namespace detail

/// Go's `chan T`, in-process and loop-affine.
///
/// |capacity| == 0 is an unbuffered channel: a send completes only when a
/// receiver takes the value (a direct handoff, like Go). After Close() every
/// Recv() returns UV_EOF and every Send() UV_EPIPE - Go's io.EOF and "send on
/// closed channel" in error-code form.
///
/// Not thread safe: like every other uvpp object a Channel belongs to one loop
/// thread, and a coroutine parked on it must not outlive it. A cross-thread
/// producer hops with Loop::Post() first.
///
///     Channel<int> jobs(16);
///     UVPP_GO(loop, Producer(&jobs));
///     for (;;) {
///       auto job = co_await jobs.Recv();
///       if (IsError(job, UV_EOF)) break;    // closed and drained
///       if (!job) break;                    // cancelled / real error
///       co_await handle(*job);
///     }
template <class T>
class Channel {
  struct SendNode : detail::ParkNode {
    std::optional<T> value;
  };
  struct RecvNode : detail::ParkNode {
    std::optional<T> value;
  };

 public:
  explicit Channel(std::size_t capacity = 0) noexcept : capacity_(capacity) {}

  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;

  class SendAwaiter {
   public:
    SendAwaiter(Channel* channel, T value) : channel_(channel), value_(std::move(value)) {}
    SendAwaiter(Channel* channel, T value, CancelToken token)
        : channel_(channel), value_(std::move(value)), token_(std::move(token)) {}

    SendAwaiter(SendAwaiter&& other) noexcept
        : channel_(other.channel_),
          loop_(other.loop_),
          value_(std::move(other.value_)),
          token_(std::move(other.token_)),
          node_(std::move(other.node_)),
          hook_(std::move(other.hook_)) {}

    ~SendAwaiter() {
      hook_.Reset();
      Abandon();
    }

    void OnLoop(Loop* loop) noexcept { loop_ = loop; }
    void OnToken(CancelToken token) noexcept {
      if (!token_.valid()) {
        token_ = std::move(token);
      }
    }

    bool await_ready() const noexcept { return channel_ == nullptr; }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (channel_ == nullptr) {
        return false;
      }
      if (channel_->closed_) {
        error_ = UV_EPIPE;
        return false;
      }
      if (token_.cancelled()) {
        error_ = UV_ECANCELED;
        return false;
      }

      auto node = std::make_shared<SendNode>();
      node->value.emplace(std::move(value_));
      const int status = channel_->OfferSend(node);
      if (status != UV_EAGAIN) {
        error_ = status;
        return false;
      }

      node->waiter.Park(handle, loop_);
      node_ = node;
      channel_->senders_.push_back(node);
      if (token_.valid()) {
        auto* channel = channel_;
        hook_ = detail::HookRegistration(token_.state(), [channel, node]() { channel->CancelSend(node); });
      }
      return true;
    }

    Result<void> await_resume() const noexcept {
      // A finished node carries the verdict: a cancelled send must NOT report
      // success, or the caller would believe the value was delivered. Without a
      // verdict the refusal came from the immediate path (UV_EPIPE, UV_EAGAIN).
      const int code = (node_ && node_->done) ? node_->error : error_;
      return code < 0 ? Result<void>(Error(code)) : Result<void>{};
    }

   private:
    friend class uvpp::Channel<T>;

    /// The frame is going away: never resume it, and let the channel prune the
    /// node on its next pass.
    void Abandon() noexcept {
      if (!node_) {
        return;
      }
      if (!node_->done) {
        node_->done = true;
        node_->error = UV_ECANCELED;
      }
      node_->waiter.handle = {};
    }

    Channel* channel_ = nullptr;
    Loop* loop_ = nullptr;
    T value_;
    int error_ = 0;
    CancelToken token_;
    std::shared_ptr<SendNode> node_;
    detail::HookRegistration hook_;
  };

  class RecvAwaiter {
   public:
    explicit RecvAwaiter(Channel* channel) noexcept : channel_(channel) {}
    RecvAwaiter(Channel* channel, CancelToken token) noexcept
        : channel_(channel), token_(std::move(token)) {}

    RecvAwaiter(RecvAwaiter&& other) noexcept
        : channel_(other.channel_),
          loop_(other.loop_),
          token_(std::move(other.token_)),
          node_(std::move(other.node_)),
          hook_(std::move(other.hook_)) {}

    ~RecvAwaiter() {
      hook_.Reset();
      Abandon();
    }

    void OnLoop(Loop* loop) noexcept { loop_ = loop; }
    void OnToken(CancelToken token) noexcept {
      if (!token_.valid()) {
        token_ = std::move(token);
      }
    }

    bool await_ready() const noexcept { return channel_ == nullptr; }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (channel_ == nullptr) {
        return false;
      }
      if (token_.cancelled()) {
        error_ = UV_ECANCELED;
        return false;
      }

      auto node = std::make_shared<RecvNode>();
      const int status = channel_->OfferRecv(node);
      if (status != UV_EAGAIN) {
        node_ = node;
        error_ = status < 0 ? status : 0;
        return false;
      }

      node->waiter.Park(handle, loop_);
      node_ = node;
      channel_->receivers_.push_back(node);
      if (token_.valid()) {
        auto* channel = channel_;
        hook_ = detail::HookRegistration(token_.state(), [channel, node]() { channel->CancelRecv(node); });
      }
      return true;
    }

    Result<T> await_resume() noexcept {
      const int code = (node_ && node_->done) ? node_->error : error_;
      if (code < 0) {
        return Error(code);  // UV_ECANCELED, UV_EOF, ...
      }
      if (!node_ || !node_->value) {
        return Error(UV_EAGAIN);
      }
      return std::move(*node_->value);
    }

   private:
    friend class uvpp::Channel<T>;

    void Abandon() noexcept {
      if (!node_) {
        return;
      }
      if (!node_->done) {
        node_->done = true;
        node_->error = UV_ECANCELED;
      }
      node_->waiter.handle = {};
    }

    Channel* channel_ = nullptr;
    Loop* loop_ = nullptr;
    int error_ = 0;
    CancelToken token_;
    std::shared_ptr<RecvNode> node_;
    detail::HookRegistration hook_;
  };

  /// Type-erased select case state for one receive: Try() attempts the channel
  /// once without parking, Arm() parks the same node as a select case, and
  /// Cancel() withdraws it. Used by SelectRecv() in <uvpp/core/select.h>.
  class SelectRecvOp {
   public:
    explicit SelectRecvOp(Channel* channel) noexcept : channel_(channel) {}
    SelectRecvOp(const SelectRecvOp&) = delete;
    SelectRecvOp& operator=(const SelectRecvOp&) = delete;
    SelectRecvOp(SelectRecvOp&&) noexcept = default;
    SelectRecvOp& operator=(SelectRecvOp&&) noexcept = default;
    ~SelectRecvOp() { Cancel(); }

    /// 0/EOF ready, or UV_EAGAIN meaning "not ready, call Arm()".
    int Try() {
      node_ = std::make_shared<RecvNode>();
      const int status = channel_->OfferRecv(node_);
      error_ = status;
      return status;
    }

    void Arm(detail::SelectState* state, int index) noexcept {
      if (!node_ || error_ != UV_EAGAIN) return;
      node_->select_state = state;
      node_->select_index = index;
      channel_->receivers_.push_back(node_);
    }

    void Cancel() noexcept {
      if (node_ && !node_->done && node_->select_state != nullptr) {
        channel_->CancelRecv(node_);
      }
      node_.reset();
    }

    Result<T> Take() {
      const int code = (node_ && node_->done) ? node_->error : error_;
      if (code < 0) return Error(code);
      if (!node_ || !node_->value) return Error(UV_EAGAIN);
      return std::move(*node_->value);
    }

   private:
    Channel* channel_ = nullptr;
    std::shared_ptr<RecvNode> node_;
    int error_ = UV_EAGAIN;
  };

  /// Type-erased select case state for one send; same lifecycle as SelectRecvOp.
  class SelectSendOp {
   public:
    SelectSendOp(Channel* channel, T value) : channel_(channel) {
      node_ = std::make_shared<SendNode>();
      node_->value.emplace(std::move(value));
    }
    SelectSendOp(const SelectSendOp&) = delete;
    SelectSendOp& operator=(const SelectSendOp&) = delete;
    SelectSendOp(SelectSendOp&&) noexcept = default;
    SelectSendOp& operator=(SelectSendOp&&) noexcept = default;
    ~SelectSendOp() { Cancel(); }

    int Try() {
      if (tried_) return error_;
      tried_ = true;
      error_ = channel_->OfferSend(node_);
      return error_;
    }

    void Arm(detail::SelectState* state, int index) noexcept {
      if (!node_ || error_ != UV_EAGAIN) return;
      node_->select_state = state;
      node_->select_index = index;
      channel_->senders_.push_back(node_);
    }

    void Cancel() noexcept {
      if (node_ && !node_->done && node_->select_state != nullptr) {
        channel_->CancelSend(node_);
      }
      node_.reset();
    }

    Result<void> Take() const noexcept {
      const int code = (node_ && node_->done) ? node_->error : error_;
      return code < 0 ? Result<void>(Error(code)) : Result<void>{};
    }

   private:
    Channel* channel_ = nullptr;
    std::shared_ptr<SendNode> node_;
    int error_ = UV_EAGAIN;
    bool tried_ = false;
  };

  /// Sending/receiving parks the coroutine; an optional token bounds the wait
  /// (a Deadline is a token). Without one the coroutine's own token is injected
  /// by the promise, so JoinHandle::Cancel() still reaches a parked channel op.
  SendAwaiter Send(T value) { return SendAwaiter(this, std::move(value)); }
  SendAwaiter Send(T value, CancelToken token) {
    return SendAwaiter(this, std::move(value), std::move(token));
  }
  RecvAwaiter Recv() noexcept { return RecvAwaiter(this); }
  RecvAwaiter Recv(CancelToken token) noexcept { return RecvAwaiter(this, std::move(token)); }

  /// Non-blocking send: UV_EAGAIN when nobody waits and the buffer is full.
  Result<void> TrySend(T value) {
    if (closed_) {
      return Error(UV_EPIPE);
    }
    auto node = std::make_shared<SendNode>();
    node->value.emplace(std::move(value));
    const int status = OfferSend(node);
    return status < 0 ? Result<void>(Error(status)) : Result<void>{};
  }

  /// Non-blocking receive: UV_EAGAIN when the channel is empty and still open.
  Result<T> TryRecv() {
    auto node = std::make_shared<RecvNode>();
    const int status = OfferRecv(node);
    if (status < 0) {
      return Error(status);
    }
    return std::move(*node->value);
  }

  /// No more sends: parked receivers get UV_EOF, parked senders UV_EPIPE, and
  /// values already buffered stay readable until drained (Go does the same).
  void Close() {
    closed_ = true;

    while (!receivers_.empty()) {
      auto node = receivers_.front();
      receivers_.erase(receivers_.begin());
      if (node->done) {
        continue;
      }
      if (!node->TryClaim()) continue;  // a losing Select case: skip it
      if (queue_.empty()) {
        node->Finish(UV_EOF);
      } else {
        node->value.emplace(std::move(queue_.front()));
        queue_.pop_front();
        node->Finish(0);
      }
      node->Wake();
    }

    while (!senders_.empty()) {
      auto node = senders_.front();
      senders_.erase(senders_.begin());
      if (node->done) {
        continue;
      }
      if (!node->TryClaim()) continue;  // a losing Select case: skip it
      node->Finish(UV_EPIPE);
      node->Wake();
    }
  }

  bool closed() const noexcept { return closed_; }
  std::size_t size() const noexcept { return queue_.size(); }
  std::size_t capacity() const noexcept { return capacity_; }
  /// Go-style aliases: len(ch) / cap(ch).
  std::size_t Len() const noexcept { return queue_.size(); }
  std::size_t Cap() const noexcept { return capacity_; }

  /// Go's `for v := range ch`: receives until Close() drains the channel, then
  /// returns success (UV_EOF is end-of-range, not an error). |fn| is called for
  /// each value; it may return void, a Result, or a Task<Result<...>> (awaited).
  /// Cancellation of |token| (or the coroutine) stops the loop with that error.
  template <class Fn>
  Task<Result<void>> Range(Fn fn, CancelToken token = {}) {
    for (;;) {
      auto item = co_await Recv(token);
      if (IsError(item, UV_EOF)) co_return Result<void>{};
      if (!item) co_return Error(item.error());
      using R = std::invoke_result_t<Fn&, T&&>;
      if constexpr (std::is_void_v<R>) {
        fn(std::move(*item));
      } else if constexpr (requires { typename R::promise_type; }) {
        auto task = fn(std::move(*item));
        using V = typename R::value_type;
        if constexpr (std::is_void_v<V>) {
          co_await std::move(task);
        } else {
          auto outcome = co_await std::move(task);
          if constexpr (requires { outcome.error(); }) {
            if (!outcome) co_return Error(outcome.error());
          }
        }
      } else {
        auto outcome = fn(std::move(*item));
        if constexpr (requires { outcome.error(); }) {
          if (!outcome) co_return Error(outcome.error());
        }
      }
    }
  }

  /// Receivers currently parked (diagnostics for tests).
  ///
  /// It prunes dead nodes while it counts, so it mutates the park list and is
  /// therefore a loop-thread call like every other Channel operation.
  std::size_t ParkedReceivers() noexcept {
    PruneReceivers();
    return receivers_.size();
  }
  std::size_t ParkedSenders() noexcept {
    PruneSenders();
    return senders_.size();
  }

 private:
  friend class SendAwaiter;
  friend class RecvAwaiter;

  void PruneSenders() noexcept { detail::PruneNodes(senders_); }
  void PruneReceivers() noexcept { detail::PruneNodes(receivers_); }

  void CancelSend(const std::shared_ptr<SendNode>& node) noexcept {
    if (!detail::DropNode(senders_, node) || node->done) {
      return;  // already handed off: the handoff wins
    }
    node->Finish(UV_ECANCELED);
    node->Wake();
  }

  void CancelRecv(const std::shared_ptr<RecvNode>& node) noexcept {
    if (!detail::DropNode(receivers_, node) || node->done) {
      return;
    }
    node->Finish(UV_ECANCELED);
    node->Wake();
  }

  /// 0 when |node| went somewhere, UV_EAGAIN when the caller has to park,
  /// a negative code when the channel refuses it.
  int OfferSend(const std::shared_ptr<SendNode>& node) {
    if (closed_) {
      return UV_EPIPE;
    }
    PruneReceivers();
    while (!receivers_.empty()) {
      auto receiver = receivers_.front();
      receivers_.erase(receivers_.begin());
      if (receiver->done) continue;
      if (!receiver->TryClaim()) continue;  // a losing Select case: skip it
      receiver->value.emplace(std::move(*node->value));
      node->value.reset();
      receiver->Finish(0);
      receiver->Wake();
      return 0;
    }
    if (capacity_ > 0 && queue_.size() < capacity_) {
      queue_.push_back(std::move(*node->value));
      node->value.reset();
      return 0;
    }
    return UV_EAGAIN;
  }

  /// 0 when |node| was filled, UV_EAGAIN when it has to park, UV_EOF when closed
  /// and empty.
  int OfferRecv(const std::shared_ptr<RecvNode>& node) {
    PruneSenders();
    if (!queue_.empty()) {
      node->value.emplace(std::move(queue_.front()));
      queue_.pop_front();
      // Refill the freed slot from a parked sender, so capacity is honoured.
      while (!senders_.empty()) {
        auto sender = senders_.front();
        senders_.erase(senders_.begin());
        if (sender->done) continue;
        if (!sender->TryClaim()) continue;  // a losing Select case: skip it
        queue_.push_back(std::move(*sender->value));
        sender->value.reset();
        sender->Finish(0);
        sender->Wake();
        break;
      }
      node->Finish(0);
      return 0;
    }
    while (!senders_.empty()) {
      auto sender = senders_.front();
      senders_.erase(senders_.begin());
      if (sender->done) continue;
      if (!sender->TryClaim()) continue;  // a losing Select case: skip it
      // Unbuffered handoff: the value goes straight from sender to receiver.
      node->value.emplace(std::move(*sender->value));
      sender->value.reset();
      sender->Finish(0);
      sender->Wake();
      node->Finish(0);
      return 0;
    }
    if (closed_) {
      return UV_EOF;
    }
    return UV_EAGAIN;
  }

  std::deque<T> queue_;
  std::vector<std::shared_ptr<RecvNode>> receivers_;
  std::vector<std::shared_ptr<SendNode>> senders_;
  std::size_t capacity_ = 0;
  bool closed_ = false;
};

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

/// A periodic tick source - Go's `time.Ticker`, delivered through a one-element
/// channel exactly like Go does.
///
/// The buffer is what makes it safe to be slow: ticks that nobody collected are
/// merged into the next one (and counted in `dropped()`), instead of queueing up
/// an unbounded backlog of stale ticks.
///
///     Ticker ticker(loop, std::chrono::seconds(1));
///     for (;;) {
///       auto tick = co_await ticker.Tick(token);   // Result<uint64_t>
///       if (!tick) break;                          // cancelled or stopped (UV_EOF)
///       co_await Flush();
///     }
///
/// Create it on (or before) the loop thread; Stop() closes the channel, so a
/// pending Tick() finishes with UV_EOF.
class Ticker {
 public:
  struct State {
    Loop* loop = nullptr;
    std::shared_ptr<Channel<std::uint64_t>> values;
    std::shared_ptr<Timer> timer;
    std::uint64_t ticks = 0;
    std::uint64_t dropped = 0;
  };

  Ticker(Loop* loop, std::chrono::milliseconds period)
      : state_(std::make_shared<State>()),
        period_(period) {
    state_->values = std::make_shared<Channel<std::uint64_t>>(1);
    state_->loop = loop != nullptr ? loop : Loop::Current();
    StartTimer();
  }

  ~Ticker() { Stop(); }

  Ticker(const Ticker&) = delete;
  Ticker& operator=(const Ticker&) = delete;

  /// Waits for the next tick and returns its sequence number (1, 2, 3, ...).
  Channel<std::uint64_t>::RecvAwaiter Tick(CancelToken token = {}) {
    return state_->values->Recv(std::move(token));
  }

  /// Stops the timer and closes the channel: pending and later Tick() calls
  /// return UV_EOF, buffered ticks are still delivered first.
  void Stop() noexcept {
    if (state_->timer) {
      state_->timer->Stop();
      state_->timer.reset();
    }
    state_->values->Close();
  }

  /// Go's `Ticker.Reset(d)`: stops the old periodic timer and starts a new one
  /// with |period|.  A stopped (closed) ticker cannot be reopened; a
  /// non-positive period leaves the ticker stopped.
  void Reset(std::chrono::milliseconds period) noexcept {
    if (state_->timer) {
      state_->timer->Stop();
      state_->timer.reset();
    }
    period_ = period;
    if (state_->values->closed() || state_->loop == nullptr || period_.count() <= 0) {
      return;
    }
    StartTimer();
  }

  std::uint64_t ticks() const noexcept { return state_->ticks; }
  std::uint64_t dropped() const noexcept { return state_->dropped; }
  std::chrono::milliseconds period() const noexcept { return period_; }

 private:
  void StartTimer() {
    if (state_->loop == nullptr || period_.count() <= 0 || state_->values->closed()) {
      return;
    }
    std::weak_ptr<State> weak = state_;  // the timer must not own its own state
    state_->timer = state_->loop->RunEvery(period_, [weak]() {
      auto state = weak.lock();
      if (!state) {
        return;
      }
      ++state->ticks;
      if (!state->values->TrySend(state->ticks)) {
        ++state->dropped;  // subscriber is behind: merge this tick into the next
      }
    });
  }

  std::shared_ptr<State> state_;
  std::chrono::milliseconds period_{0};
};

/// Go's `time.After`: a cancellable one-shot wait, shaped as a Task so it can be
/// composed with `co_await` / `Select`.  A non-positive delay completes without
/// suspending; cancellation returns `UV_ECANCELED` (or the token's reason).
inline Task<Result<void>> After(std::chrono::milliseconds delay, CancelToken token = {}) {
  co_return co_await SleepFor(delay, std::move(token));
}

/// Handle returned by `AfterFunc()`: `Stop()` cancels a pending callback and
/// returns whether it was still pending; a fired or stopped timer cannot be
/// restarted (create a new one).
class AfterFuncTimer {
 public:
  struct State {
    std::function<void()> fn;
    std::shared_ptr<Timer> timer;
    std::atomic<bool> stopped{false};
    std::atomic<bool> fired{false};
  };

  AfterFuncTimer() noexcept = default;

  AfterFuncTimer(Loop* loop, std::chrono::milliseconds delay, std::function<void()> fn) {
    if (!fn) {
      return;
    }
    Loop* target = loop != nullptr ? loop : Loop::Current();
    if (target == nullptr) {
      return;
    }
    state_ = std::make_shared<State>();
    state_->fn = std::move(fn);
    auto state = state_;
    const auto wait = delay.count() < 0 ? std::chrono::milliseconds{0} : delay;
    state_->timer = target->RunAfter(wait, [state]() {
      if (state->stopped.load()) {
        return;
      }
      state->fired.store(true);
      auto fn = std::move(state->fn);
      state->timer.reset();  // break state -> timer -> callback -> state cycle
      if (fn) {
        fn();
      }
    });
  }

  ~AfterFuncTimer() { Stop(); }

  AfterFuncTimer(const AfterFuncTimer&) = delete;
  AfterFuncTimer& operator=(const AfterFuncTimer&) = delete;
  AfterFuncTimer(AfterFuncTimer&&) noexcept = default;
  AfterFuncTimer& operator=(AfterFuncTimer&&) noexcept = default;

  /// True while the timer exists and has not fired nor been stopped.
  bool active() const noexcept { return state_ && !state_->stopped.load() && !state_->fired.load(); }
  bool fired() const noexcept { return state_ && state_->fired.load(); }

  /// Cancels the callback if it has not run yet.  Like Ticker::Stop(), call on
  /// the timer's loop thread (active()/fired() may be read from any thread).
  bool Stop() noexcept {
    if (!state_ || state_->stopped.load() || state_->fired.load()) {
      return false;
    }
    state_->stopped.store(true);
    if (state_->timer) {
      state_->timer->Stop();
      state_->timer.reset();
    }
    state_->fn = nullptr;
    return true;
  }

 private:
  std::shared_ptr<State> state_;
};

/// Go's `time.AfterFunc`: run |fn| on the loop thread after |delay|.  The timer
/// keeps itself alive until it fires even if the returned handle is dropped, so
/// dropping the handle does not silently cancel the callback; call Stop() to
/// cancel it explicitly.
template <class Fn>
AfterFuncTimer AfterFunc(Loop* loop, std::chrono::milliseconds delay, Fn&& fn) {
  return AfterFuncTimer(loop, delay, std::function<void()>(std::forward<Fn>(fn)));
}

}  // namespace uvpp
