// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kcp_conv.h>

#include <uv.h>
#include <uvpp/platform/random.h>

#include <algorithm>
#include <limits>

namespace uvpp {

// ---------------------------------------------------------------------------
// Conv allocator
// ---------------------------------------------------------------------------

KcpSeedSource DefaultKcpSeedSource() {
  return [](std::uint32_t* seed) -> int {
    if (seed == nullptr) return UV_EINVAL;
    return RandomBytes(seed, sizeof(*seed));
  };
}

KcpConvHalfAllocator::KcpConvHalfAllocator(std::uint32_t seed, KcpSeedSource source,
                                       std::uint64_t capacity)
    : seed_(seed), next_(seed), capacity_(capacity == 0 ? (1ull << 32) : capacity),
      source_(std::move(source)) {
  if (!source_) source_ = DefaultKcpSeedSource();
  stats_.seed = seed;
}

Result<std::shared_ptr<KcpConvHalfAllocator>> KcpConvHalfAllocator::Create(
    KcpSeedSource source) {
  if (!source) source = DefaultKcpSeedSource();
  std::uint32_t seed = 0;
  const int rc = source(&seed);
  if (rc != 0) return Error(rc);
  return std::shared_ptr<KcpConvHalfAllocator>(new KcpConvHalfAllocator(seed, std::move(source), 1ull << 32));
}

Result<std::shared_ptr<KcpConvHalfAllocator>> KcpConvHalfAllocator::CreateWithSeed(
    std::uint32_t seed, KcpSeedSource source, std::uint64_t capacity) {
  if (!source) source = DefaultKcpSeedSource();
  return std::shared_ptr<KcpConvHalfAllocator>(
      new KcpConvHalfAllocator(seed, std::move(source), capacity));
}

bool KcpConvHalfAllocator::ReseedLocked() {
  std::uint32_t fresh = 0;
  if (!source_ || source_(&fresh) != 0) {
    ++stats_.csprng_fail;
    return false;
  }
  seed_ = fresh;
  next_ = fresh;
  used_ = 0;
  stats_.seed = fresh;
  ++stats_.reseed;
  return true;
}

Result<std::uint32_t> KcpConvHalfAllocator::Allocate() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (;;) {
    if (used_ >= capacity_) {
      if (!ReseedLocked()) return Error(UV_EIO);
    }
    ++next_;  // unsigned wrap is intentional
    ++used_;
    const std::uint32_t candidate = next_;
    if (active_.find(candidate) != active_.end()) {
      ++stats_.dup_on_alloc;
      continue;
    }
    active_.insert(candidate);
    ++stats_.allocated;
    stats_.active = active_.size();
    stats_.used = used_;
    stats_.seed = seed_;
    return candidate;
  }
}

void KcpConvHalfAllocator::Release(std::uint32_t value) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (active_.erase(value) != 0) {
    ++stats_.released;
    stats_.active = active_.size();
  }
}

bool KcpConvHalfAllocator::IsActive(std::uint32_t value) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return active_.find(value) != active_.end();
}

KcpConvStats KcpConvHalfAllocator::stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  KcpConvStats copy = stats_;
  copy.active = active_.size();
  copy.used = used_;
  copy.seed = seed_;
  return copy;
}

std::uint32_t KcpConvHalfAllocator::seed() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return seed_;
}

std::uint32_t KcpConvHalfAllocator::next() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return next_;
}

KcpConvSpace::KcpConvSpace(std::shared_ptr<KcpConvHalfAllocator> high,
                               std::shared_ptr<KcpConvHalfAllocator> low)
    : high_(std::move(high)), low_(std::move(low)) {}

Result<std::shared_ptr<KcpConvSpace>> KcpConvSpace::Create(KcpSeedSource source) {
  auto high = KcpConvHalfAllocator::Create(source);
  if (!high) return Error(high.error());
  auto low = KcpConvHalfAllocator::Create(std::move(source));
  if (!low) return Error(low.error());
  return std::shared_ptr<KcpConvSpace>(new KcpConvSpace(std::move(*high), std::move(*low)));
}

Result<std::shared_ptr<KcpConvSpace>> KcpConvSpace::CreateWithSeeds(
    std::uint32_t high_seed, std::uint32_t low_seed, KcpSeedSource source) {
  auto high = KcpConvHalfAllocator::CreateWithSeed(high_seed, source);
  if (!high) return Error(high.error());
  auto low = KcpConvHalfAllocator::CreateWithSeed(low_seed, std::move(source));
  if (!low) return Error(low.error());
  return std::shared_ptr<KcpConvSpace>(new KcpConvSpace(std::move(*high), std::move(*low)));
}

Result<std::uint32_t> KcpConvSpace::AllocateHigh() { return high_->Allocate(); }
Result<std::uint32_t> KcpConvSpace::AllocateLow() { return low_->Allocate(); }
void KcpConvSpace::ReleaseHigh(std::uint32_t high) { high_->Release(high); }
void KcpConvSpace::ReleaseLow(std::uint32_t low) { low_->Release(low); }
void KcpConvSpace::ReleaseConv(std::uint64_t conv) {
  high_->Release(static_cast<std::uint32_t>(conv >> 32));
  low_->Release(static_cast<std::uint32_t>(conv & 0xFFFFFFFFu));
}
bool KcpConvSpace::IsHighActive(std::uint32_t high) const { return high_->IsActive(high); }
bool KcpConvSpace::IsLowActive(std::uint32_t low) const { return low_->IsActive(low); }
KcpConvStats KcpConvSpace::high_stats() const { return high_->stats(); }
KcpConvStats KcpConvSpace::low_stats() const { return low_->stats(); }

}  // namespace uvpp
