// uvpp - Go-style immutable Context on top of CancelToken / CancelSource.
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/timer.h>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace uvpp {

/// Go's `context.Context` in error-code form.
///
/// A Context is an immutable value: WithCancel/WithTimeout/WithDeadline return
/// a child whose cancellation is linked to the parent token, and WithValue
/// returns a child carrying one more typed value.  Copying a Context shares its
/// cancellation state and value chain, exactly like copying a Go context.
///
/// Differences from Go, deliberately: values are typed by C++ type instead of
/// comparable interface keys (the key is a string for easy logging/transport),
/// and a child with its own CancelSource exposes Cancel() directly instead of
/// returning a separate CancelFunc; copies of that child share the source.
///
///     Context root = Context::Background();
///     Context req = root.WithTimeout(loop, 2s).WithValue("tenant", std::string("acme"));
///     auto r = co_await conn->Read(req.Done());
///     if (req.IsTimeout()) { /* deadline fired */ }
///     const std::string* tenant = req.Value<std::string>("tenant");
class UVPP_API Context {
 public:
  struct ValueHolderBase {
    virtual ~ValueHolderBase() = default;
  };
  template <class T>
  struct ValueHolder final : ValueHolderBase {
    explicit ValueHolder(T v) : value(std::move(v)) {}
    T value;
  };
  struct ValueNode {
    std::shared_ptr<const ValueNode> parent;
    std::string key;
    std::shared_ptr<const ValueHolderBase> holder;
    const void* type_tag = nullptr;
  };

  Context() noexcept = default;
  explicit Context(CancelToken token) noexcept : token_(std::move(token)) {}

  /// A never-cancelled root context (Go's context.Background()).
  static Context Background() noexcept { return Context(); }

  /// Go's ctx.Done(): the token to pass to every interruptible operation.
  CancelToken Done() const noexcept { return token_; }
  CancelToken Token() const noexcept { return token_; }
  bool cancelled() const noexcept { return token_.cancelled(); }
  CancelCause cause() const noexcept { return token_.cause(); }
  int reason() const noexcept { return token_.reason(); }
  bool IsTimeout() const noexcept { return token_.cancelled() && token_.reason() == UV_ETIMEDOUT; }
  bool IsCanceled() const noexcept { return token_.cancelled() && token_.reason() == UV_ECANCELED; }

  /// Go's context.WithCancel(ctx).  The returned child owns the new source; call
  /// Cancel() on it (or on any copy) to stop this child and its descendants.
  Context WithCancel(Loop* loop = nullptr) const {
    Context child = *this;
    child.source_ = std::make_shared<CancelSource>(
        CancelSource::Derived(token_, ResolveLoop(loop)));
    child.token_ = child.source_->Token();
    child.timer_.reset();
    return child;
  }

  /// Go's context.WithTimeout(ctx, timeout): cancels with UV_ETIMEDOUT when the
  /// timer fires.  |loop| defaults to the parent's loop, then Loop::Current().
  Context WithTimeout(Loop* loop, std::chrono::milliseconds timeout) const {
    Context child = *this;
    child.source_ = std::make_shared<CancelSource>(
        CancelSource::Derived(token_, ResolveLoop(loop)));
    child.token_ = child.source_->Token();
    child.timer_.reset();
    if (timeout.count() <= 0) {
      child.source_->Cancel(UV_ETIMEDOUT, "context deadline exceeded");
      return child;
    }
    Loop* target = ResolveLoop(loop);
    if (target == nullptr) return child;  // no loop to arm; parent token still applies
    auto source = child.source_;
    child.timer_ = target->RunAfter(timeout, [source]() {
      source->Cancel(UV_ETIMEDOUT, "context deadline exceeded");
    });
    return child;
  }
  Context WithTimeout(std::chrono::milliseconds timeout) const {
    return WithTimeout(nullptr, timeout);
  }

  /// Go's context.WithDeadline(ctx, deadline) on the steady clock.
  Context WithDeadline(Loop* loop, std::chrono::steady_clock::time_point deadline) const {
    const auto now = std::chrono::steady_clock::now();
    if (deadline <= now) {
      Context child = WithCancel(loop);
      child.Cancel(UV_ETIMEDOUT, "context deadline exceeded");
      return child;
    }
    auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    if (delta.count() <= 0) delta = std::chrono::milliseconds(1);
    return WithTimeout(loop, delta);
  }

  /// Go's context.WithValue(ctx, key, value), with a string key and a C++ typed
  /// value.  The latest value for a key shadows ancestors.
  template <class T>
  Context WithValue(std::string key, T value) const {
    auto node = std::make_shared<ValueNode>();
    node->parent = values_;
    node->key = std::move(key);
    node->holder = std::make_shared<ValueHolder<std::decay_t<T>>>(std::move(value));
    node->type_tag = TypeTag<std::decay_t<T>>();
    Context child = *this;
    child.values_ = std::move(node);
    return child;
  }

  /// Go's ctx.Value(key): nullptr when the key is absent or holds another type.
  /// The pointer stays valid while this Context (or a copy) is alive.
  template <class T>
  const T* Value(std::string_view key) const noexcept {
    using U = std::decay_t<T>;
    for (const ValueNode* node = values_.get(); node != nullptr; node = node->parent.get()) {
      if (std::string_view(node->key) != key) continue;
      if (node->type_tag != TypeTag<U>()) return nullptr;
      return &static_cast<const ValueHolder<U>*>(node->holder.get())->value;
    }
    return nullptr;
  }

  /// Cancels this context's own source (no-op for Background or a value-only
  /// context copied from a parent without its own source).
  void Cancel(int reason = 0, const char* text = nullptr) noexcept {
    if (source_ != nullptr) source_->Cancel(reason, text);
  }

 private:
  template <class T>
  static const void* TypeTag() noexcept {
    static const char tag = 0;
    return &tag;
  }

  Loop* ResolveLoop(Loop* loop) const noexcept {
    if (loop != nullptr) return loop;
    if (token_.valid() && token_.state() != nullptr && token_.state()->loop != nullptr) {
      return token_.state()->loop;
    }
    return Loop::Current();
  }

  CancelToken token_;
  std::shared_ptr<CancelSource> source_;
  std::shared_ptr<Timer> timer_;
  std::shared_ptr<const ValueNode> values_;
};

}  // namespace uvpp
