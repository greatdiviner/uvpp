// uvpp - store::postgres private timeout utility (RAII deadline for one operation).
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file postgres/pg_timeout.h
/// @brief 一条操作的预算：派生 `CancelSource` + 一次性 `Timer`，作用域结束自动解除。
///
/// 与 `store::redis::Timeout` 同形（`PLAN-POSTGRES` §6：`pg_timeout.h` 与 redis 同形）。
/// uvpp 没有 `Deadline` 类型，`core/cancel.h` 给出的参考形状是"自己派生 `CancelSource`
/// 再挂一个 `Timer`"，本类把这个形状打包，避免协程忘了停表。

#include <uv.h>

#include <chrono>
#include <memory>
#include <utility>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/timer.h>

namespace uvpp {
namespace store {
namespace postgres {

/// 作用域绑定的截止时间。
///
/// * `Arm(loop, parent, budget)`：从 `parent` 派生，`budget > 0` 时启动一次性 `Timer`，
///   以 `UV_ETIMEDOUT` 取消派生出的 token。
/// * `budget <= 0` 不挂表，token 只镜像 `parent`。
/// * `expired()` 只在**本对象**的表赢了竞速时为真；父级取消带的是父级原因，不会误判成超时。
class UVPP_API Timeout {
 public:
  Timeout() noexcept = default;
  ~Timeout() { Disarm(); }

  Timeout(Timeout&& other) noexcept
      : source_(std::move(other.source_)), timer_(std::move(other.timer_)) {}
  Timeout& operator=(Timeout&& other) noexcept {
    if (this != &other) {
      Disarm();
      source_ = std::move(other.source_);
      timer_ = std::move(other.timer_);
    }
    return *this;
  }
  Timeout(const Timeout&) = delete;
  Timeout& operator=(const Timeout&) = delete;

  static Result<Timeout> Arm(Loop* loop, CancelToken parent, std::chrono::milliseconds budget) {
    if (loop == nullptr) return Error(UV_EINVAL);
    Timeout result;
    result.source_ = std::make_shared<CancelSource>(CancelSource::Derived(parent, loop));
    if (budget.count() > 0) {
      int create_error = 0;
      auto timer = Timer::Create(loop, &create_error);
      if (!timer) return Error(create_error < 0 ? create_error : UV_ENOMEM);
      std::shared_ptr<CancelSource> source = result.source_;
      const int started = timer->Start(budget, [source]() {
        source->Cancel(UV_ETIMEDOUT, "postgres: operation timed out");
      });
      if (started < 0) return Error(started);
      result.timer_ = std::move(timer);
    }
    return Result<Timeout>(std::move(result));
  }

  bool armed() const noexcept { return source_ != nullptr; }
  CancelToken token() const noexcept { return source_ ? source_->Token() : CancelToken{}; }
  bool cancelled() const noexcept { return source_ != nullptr && source_->cancelled(); }
  bool expired() const noexcept {
    return source_ != nullptr && source_->cause().reason == UV_ETIMEDOUT;
  }

  void Disarm() noexcept {
    if (timer_) {
      timer_->Stop();
      timer_.reset();
    }
  }

 private:
  std::shared_ptr<CancelSource> source_;
  std::shared_ptr<Timer> timer_;
};

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
