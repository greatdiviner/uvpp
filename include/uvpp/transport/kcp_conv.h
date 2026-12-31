// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_KCP

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_set>

#if UVPP_HAS_KCP_CONV_MIGRATION

namespace uvpp {

// ---------------------------------------------------------------------------
// 64-bit conv allocation
// ---------------------------------------------------------------------------

/// CSPRNG seed source used to create an allocator. Returns 0 on success or a
/// negative libuv error; uvpp never falls back to time/rand/PID on failure.
using KcpSeedSource = std::function<int(std::uint32_t* seed)>;
UVPP_API KcpSeedSource DefaultKcpSeedSource();

struct KcpConvStats {
  std::uint64_t allocated = 0;
  std::uint64_t dup_on_alloc = 0;
  std::uint64_t reseed = 0;
  std::uint64_t csprng_fail = 0;
  std::uint64_t released = 0;
  std::size_t active = 0;
  std::uint64_t used = 0;
  std::uint32_t seed = 0;
};

/// One 32-bit half allocator.
///
/// State: seed (CSPRNG, once at creation), next, used. Allocation increments
/// next by one, checks the node-wide active set for this half, and only inserts
/// when free. When used reaches 2^32 the allocator reseeds (fail closed if the
/// CSPRNG fails). The active set is global to the node per half, not per peer.
class UVPP_API KcpConvHalfAllocator final {
 public:
  /// Creates an allocator seeded by |source| (default: OS CSPRNG). Fails closed
  /// when the seed cannot be obtained.
  static Result<std::shared_ptr<KcpConvHalfAllocator>> Create(KcpSeedSource source = {});
  /// Deterministic construction for tests only. |source| is used only on reseed.
  static Result<std::shared_ptr<KcpConvHalfAllocator>> CreateWithSeed(
      std::uint32_t seed, KcpSeedSource source = {}, std::uint64_t capacity = (1ull << 32));

  KcpConvHalfAllocator(const KcpConvHalfAllocator&) = delete;
  KcpConvHalfAllocator& operator=(const KcpConvHalfAllocator&) = delete;

  Result<std::uint32_t> Allocate();
  /// Idempotent removal from the half's active set.
  void Release(std::uint32_t value);
  bool IsActive(std::uint32_t value) const;
  KcpConvStats stats() const;
  std::uint32_t seed() const;
  std::uint32_t next() const;

 private:
  KcpConvHalfAllocator(std::uint32_t seed, KcpSeedSource source, std::uint64_t capacity);
  bool ReseedLocked();

  mutable std::mutex mutex_;
  std::uint32_t seed_ = 0;
  std::uint32_t next_ = 0;
  std::uint64_t used_ = 0;
  std::uint64_t capacity_ = (1ull << 32);
  std::unordered_set<std::uint32_t> active_;
  KcpSeedSource source_;
  KcpConvStats stats_;
};

/// Node-wide pair of high/low half allocators. An initiator allocates the high
/// 32 bits; a responder allocates the low 32 bits.
class UVPP_API KcpConvSpace final {
 public:
  static Result<std::shared_ptr<KcpConvSpace>> Create(KcpSeedSource source = {});
  static Result<std::shared_ptr<KcpConvSpace>> CreateWithSeeds(std::uint32_t high_seed,
                                                               std::uint32_t low_seed,
                                                               KcpSeedSource source = {});

  Result<std::uint32_t> AllocateHigh();
  Result<std::uint32_t> AllocateLow();
  void ReleaseHigh(std::uint32_t high);
  void ReleaseLow(std::uint32_t low);
  void ReleaseConv(std::uint64_t conv);
  bool IsHighActive(std::uint32_t high) const;
  bool IsLowActive(std::uint32_t low) const;
  KcpConvStats high_stats() const;
  KcpConvStats low_stats() const;

 private:
  KcpConvSpace(std::shared_ptr<KcpConvHalfAllocator> high,
               std::shared_ptr<KcpConvHalfAllocator> low);
  std::shared_ptr<KcpConvHalfAllocator> high_;
  std::shared_ptr<KcpConvHalfAllocator> low_;
};

}  // namespace uvpp

#endif  // UVPP_HAS_KCP_CONV_MIGRATION

#endif  // UVPP_HAS_KCP
