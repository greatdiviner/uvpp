// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/throttle.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

namespace uvpp {
namespace throttle {

namespace {

constexpr double kShareEpsilon = 1e-6;

std::size_t FloorToSize(double value) {
  if (!(value > 0.0)) {
    return 0;
  }
  if (value >= static_cast<double>(std::numeric_limits<std::size_t>::max())) {
    return std::numeric_limits<std::size_t>::max();
  }
  return static_cast<std::size_t>(value);
}

/// 从 |bucket| 里**部分**扣：`TokenBucket::TryTake` 是全有或全无，而整形需要的正是
/// "凑到多少先走多少"，否则一条 8 MiB 的分片要么整块等 8 秒、要么把桶炸掉。
std::size_t TakePartial(TokenBucket& bucket, std::size_t want, std::uint64_t now) {
  if (want == 0) {
    return 0;
  }
  const std::size_t available = FloorToSize(bucket.Available(now));
  const std::size_t take = std::min(want, available);
  if (take == 0) {
    return 0;
  }
  // `Available` 刚刚 refill 过，同一 tick 内必成功；万一失败就当没拿到。
  if (!bucket.TryTake(static_cast<double>(take), now)) {
    return 0;
  }
  return take;
}

TokenBucket MakeBucket(double share, const Options& options, std::uint64_t now) {
  // 每档一个桶，容量与速率都按份额切：三档之和正好等于组的总预算。份额为 0 的档
  // 速率与容量也是 0，于是它永远拿不到额度（"这一档关掉了"，不是"这一档饿着"）。
  return TokenBucket(share * options.rate_per_second, share * options.burst, now);
}

}  // namespace

// ---------------------------------------------------------------------------
// Limiter
// ---------------------------------------------------------------------------

Result<Limiter> Limiter::Create(Options options, std::uint64_t now_nanos) {
  if (!(options.rate_per_second > 0.0)) {
    return Error(UV_EINVAL);
  }
  if (options.burst <= 0.0) {
    // 默认给 100ms 的额度：足够覆盖一次调度抖动，又不至于让突发把拥塞控制打崩。
    options.burst = std::max(options.rate_per_second * 0.1, 64.0 * 1024.0);
  }
  double sum = 0.0;
  for (const double share : options.share) {
    if (share < 0.0 || share > 1.0) {
      return Error(UV_EINVAL);
    }
    sum += share;
  }
  if (sum > 1.0 + kShareEpsilon) {
    // 份额之和超过 1 意味着"承诺出去的比总量还多"，那些承诺迟早互相违约。
    return Error(UV_EINVAL);
  }
  return Limiter(std::move(options), now_nanos);
}

Limiter::Limiter(Options options, std::uint64_t now_nanos)
    : options_(std::move(options)),
      buckets_{MakeBucket(options_.share[0], options_, now_nanos),
               MakeBucket(options_.share[1], options_, now_nanos),
               MakeBucket(options_.share[2], options_, now_nanos)} {}

bool Limiter::MayBorrowFrom(Priority lender, Priority borrower) const noexcept {
  if (lender == borrower) {
    return false;
  }
  // 向下借（借更低的档）永远允许：低档的存在意义就是填满高档的空闲。
  if (PriorityIndex(lender) > PriorityIndex(borrower)) {
    return true;
  }
  // 向上借只有一种合法情形，而且要显式打开：纯后台链路里，预取可以吃满整条链路的
  // 空闲带宽（此时"不添堵"已经无从谈起，因为没有实时流量）。
  return options_.background_borrows && borrower == Priority::kBackground;
}

double Limiter::ReachableRate(Priority priority) const noexcept {
  double rate = 0.0;
  for (std::size_t i = 0; i < kPriorities; ++i) {
    const auto other = static_cast<Priority>(i);
    if (i == PriorityIndex(priority) || MayBorrowFrom(other, priority)) {
      rate += options_.share[i] * options_.rate_per_second;
    }
  }
  return rate;
}

std::size_t Limiter::reachable_capacity(Priority priority) const noexcept {
  double capacity = 0.0;
  for (std::size_t i = 0; i < kPriorities; ++i) {
    const auto other = static_cast<Priority>(i);
    if (i == PriorityIndex(priority) || MayBorrowFrom(other, priority)) {
      capacity += options_.share[i] * options_.burst;
    }
  }
  return FloorToSize(capacity);
}

std::size_t Limiter::TryTake(Priority priority, std::size_t want, std::uint64_t now_nanos) {
  if (want == 0) {
    return 0;
  }
  const std::size_t own_index = PriorityIndex(priority);
  std::size_t granted = TakePartial(buckets_[own_index], want, now_nanos);
  if (granted < want) {
    std::size_t borrowed = 0;
    for (std::size_t i = 0; i < kPriorities && granted < want; ++i) {
      if (i == own_index) {
        continue;
      }
      const auto lender = static_cast<Priority>(i);
      if (!MayBorrowFrom(lender, priority)) {
        continue;
      }
      const std::size_t got = TakePartial(buckets_[i], want - granted, now_nanos);
      borrowed += got;
      granted += got;
    }
    stats_.borrows += borrowed;
  }
  // 记在"使用者"名下，不是"出借者"名下：借来的字节是这一档送出去的。
  stats_.served[own_index] += granted;
  return granted;
}

std::uint64_t Limiter::NanosUntil(Priority priority, std::size_t want,
                                  std::uint64_t now_nanos) const {
  if (want == 0) {
    return 0;
  }
  // 夹到可达容量：超过它的请求永远等不来，而调用方本来就在按"凑到多少先走多少"循环，
  // 所以这里的目标应当是可兑现的那一部分。
  std::size_t target = std::min(want, reachable_capacity(priority));
  if (target == 0) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  double available = 0.0;
  for (std::size_t i = 0; i < kPriorities; ++i) {
    const auto other = static_cast<Priority>(i);
    if (i == PriorityIndex(priority) || MayBorrowFrom(other, priority)) {
      available += buckets_[i].Available(now_nanos);
    }
  }
  if (available >= static_cast<double>(target)) {
    return 0;
  }
  const double rate = ReachableRate(priority);
  if (!(rate > 0.0)) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  const double deficit = static_cast<double>(target) - available;
  const double nanos = deficit / rate * 1e9;
  if (nanos >= static_cast<double>(std::numeric_limits<std::uint64_t>::max())) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return static_cast<std::uint64_t>(std::ceil(nanos));
}

void Limiter::Refund(Priority priority, std::size_t bytes, std::uint64_t now_nanos) {
  if (bytes == 0) {
    return;
  }
  // 退回本档而不是"退回全局"：额度是按档记账的，退给别档会让借用规则变得不可推理。
  buckets_[PriorityIndex(priority)].Deposit(static_cast<double>(bytes), now_nanos);
  ++stats_.refunds;
  auto& served = stats_.served[PriorityIndex(priority)];
  served = served > bytes ? served - bytes : 0;
}

void Limiter::NoteWait(std::uint64_t nanos) {
  ++stats_.waits;
  stats_.waited_ns += nanos;
}

Stats Limiter::TakeStats() noexcept {
  Stats stats = stats_;
  stats_ = Stats{};
  return stats;
}

// ---------------------------------------------------------------------------
// RateLimitedStream
// ---------------------------------------------------------------------------

namespace {

std::size_t TotalOf(std::span<const std::string_view> parts) {
  std::size_t total = 0;
  for (const auto part : parts) {
    total += part.size();
  }
  return total;
}

}  // namespace

RateLimitedStream::RateLimitedStream(std::shared_ptr<Stream> inner,
                                     std::shared_ptr<Limiter> limiter)
    : inner_(std::move(inner)), limiter_(std::move(limiter)) {}

Result<std::shared_ptr<RateLimitedStream>> RateLimitedStream::Create(
    std::shared_ptr<Stream> inner, std::shared_ptr<Limiter> limiter) {
  if (!inner || !limiter) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<RateLimitedStream>(new RateLimitedStream(std::move(inner), std::move(limiter)));
}

Result<std::shared_ptr<RateLimitedStream>> RateLimitedStream::Create(std::shared_ptr<Stream> inner,
                                                                     Options options) {
  if (!inner) {
    return Error(UV_EINVAL);
  }
  auto limiter = Limiter::Create(options);
  if (!limiter) {
    return Error(limiter.error());
  }
  return std::shared_ptr<RateLimitedStream>(
      new RateLimitedStream(std::move(inner),
                            std::make_shared<Limiter>(std::move(*limiter))));
}

Task<Result<void>> RateLimitedStream::Reserve(std::size_t bytes, CancelToken token) {
  if (bytes == 0) {
    co_return Result<void>{};
  }
  std::size_t remaining = bytes;
  const Priority priority = priority_;
  while (remaining > 0) {
    if (token.cancelled()) {
      // 退额度不是礼貌，是正确性：弱网里取消是常态，一次取消吞掉一个 burst 会让
      // 这条流在接下来几秒里比配置值更慢，而运维只会看到"限速不准"。
      limiter_->Refund(priority, bytes - remaining);
      co_return Error(UV_ECANCELED);
    }
    const std::uint64_t now = MonotonicNanos();
    const std::size_t granted = limiter_->TryTake(priority, remaining, now);
    remaining -= granted;
    if (remaining == 0) {
      break;
    }
    const std::uint64_t wait_ns = limiter_->NanosUntil(priority, remaining, now);
    if (wait_ns == std::numeric_limits<std::uint64_t>::max()) {
      // 这一档的速率是 0（份额被配成 0）：它永远走不动。等着就是挂死，所以要报错。
      limiter_->Refund(priority, bytes - remaining);
      co_return Error(UV_EINVAL);
    }
    limiter_->NoteWait(wait_ns);
    // `SleepFor` 的粒度是毫秒，向上取整：少睡会让下一轮必然又拿不到，变成自旋。
    auto delay = std::chrono::milliseconds((wait_ns + 999999) / 1000000);
    if (delay.count() <= 0) {
      delay = std::chrono::milliseconds(1);
    }
    co_await SleepFor(delay, token);
  }
  co_return Result<void>{};
}

Loop* RateLimitedStream::loop() const noexcept { return inner_->loop(); }
bool RateLimitedStream::IsOpen() const noexcept { return inner_->IsOpen(); }
std::string RateLimitedStream::LocalName() const { return inner_->LocalName(); }
std::string RateLimitedStream::PeerName() const { return inner_->PeerName(); }
Endpoint RateLimitedStream::local_endpoint() const { return inner_->local_endpoint(); }
Endpoint RateLimitedStream::peer_endpoint() const { return inner_->peer_endpoint(); }

Task<Result<std::string>> RateLimitedStream::Read(CancelToken token) {
  co_return co_await inner_->Read(std::move(token));
}

Task<Result<std::size_t>> RateLimitedStream::WriteV(std::span<const std::string_view> parts,
                                                    CancelToken token) {
  UVPP_TRY_VOID(co_await Reserve(TotalOf(parts), token));
  co_return co_await inner_->WriteV(parts, std::move(token));
}

Task<Result<std::size_t>> RateLimitedStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                         std::string_view slice,
                                                         CancelToken token) {
  if (!owner) {
    co_return Error(UV_EINVAL);
  }
  const std::size_t bytes = slice.empty() ? owner->Size() : slice.size();
  UVPP_TRY_VOID(co_await Reserve(bytes, token));
  // 额度已经付过，所有权原样交给内层：这里不做拷贝，`WriteShared` 的意义就是零拷贝。
  co_return co_await inner_->WriteShared(std::move(owner), slice, std::move(token));
}

std::size_t RateLimitedStream::WriteQueueSize() const noexcept { return inner_->WriteQueueSize(); }

Task<Result<void>> RateLimitedStream::Drain(std::size_t low, CancelToken token) {
  co_return co_await inner_->Drain(low, std::move(token));
}

void RateLimitedStream::SetWritePool(std::shared_ptr<ByteBufferPool> pool) {
  inner_->SetWritePool(std::move(pool));
}

Task<Result<void>> RateLimitedStream::Shutdown(CancelToken token) {
  co_return co_await inner_->Shutdown(std::move(token));
}

Task<Result<void>> RateLimitedStream::WaitClosed(CancelToken token) {
  co_return co_await inner_->WaitClosed(std::move(token));
}

void RateLimitedStream::Close() noexcept { inner_->Close(); }

}  // namespace throttle
}  // namespace uvpp
