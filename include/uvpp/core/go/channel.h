// uvpp - go: Channel<T> (Go's `chan T`, loop-affine).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/go/detail.h>

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace uvpp {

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

}  // namespace uvpp
