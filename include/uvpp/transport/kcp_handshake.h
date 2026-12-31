// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_KCP

#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/kcp_conv.h>
#include <uvpp/transport/kcp_wire.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>

#if UVPP_HAS_KCP_CONV_MIGRATION

namespace uvpp {

// ---------------------------------------------------------------------------
// Control frames + responder negotiation
// ---------------------------------------------------------------------------

struct KcpControlMessage {
  std::uint8_t cmd = 0;
  /// PING: conv_hi. PONG: conv_lo.
  std::uint32_t half_conv = 0;
  std::uint64_t nonce = 0;
  std::string public_key;
  /// CONFIRM: complete conv64. PATH_CHALLENGE/RESPONSE: nonce in |nonce|.
  std::uint64_t conv = 0;
  std::string data;
};

UVPP_API Result<std::string> EncodeKcpControl(const KcpControlMessage& message);
UVPP_API Result<KcpControlMessage> DecodeKcpControl(std::span<const std::uint8_t> frame);

struct KcpNegotiatorOptions {
  std::chrono::milliseconds ping_rate_limit{5000};
  std::chrono::milliseconds idempotency_ttl{10000};
  std::chrono::milliseconds half_open_timeout{10000};
  std::size_t max_pending_pings = 4096;
  std::size_t max_public_key_size = 256;
  std::string local_public_key;
};

struct KcpNegotiatorStats {
  std::uint64_t pings_accepted = 0;
  std::uint64_t idempotent_hits = 0;
  std::uint64_t ping_rate_limited = 0;
  std::uint64_t ping_queue_overflow = 0;
  std::uint64_t malformed = 0;
  std::uint64_t half_open_created = 0;
  std::uint64_t half_open_established = 0;
  std::uint64_t half_open_timeout = 0;
  std::uint64_t csprng_fail = 0;
  std::uint64_t conv_dup_on_alloc = 0;
  std::uint64_t conv_reseed = 0;
  std::size_t active_half_open = 0;
  std::size_t pending_keys = 0;
};

/// Responder-side PING/PONG negotiator.
///
/// Order on PING: expire old state -> queue bound -> per-source rate limit ->
/// idempotent (conv_hi, nonce) lookup -> allocate conv_lo in low_set -> answer.
/// Any refusal (rate limit, queue full, CSPRNG failure) is silent: no reply.
class UVPP_API KcpNegotiator final {
 public:
  static Result<std::shared_ptr<KcpNegotiator>> Create(
      KcpNegotiatorOptions options = {}, KcpSeedSource seed_source = {});

  KcpNegotiator(const KcpNegotiator&) = delete;
  KcpNegotiator& operator=(const KcpNegotiator&) = delete;

  /// Handles one incoming PING frame. Returns an encoded PONG on success and
  /// nullopt when silently dropped (never an error packet).
  std::optional<std::string> HandlePing(std::span<const std::uint8_t> frame,
                                        const Endpoint& src, std::uint64_t now_ms);
  /// Called once the initiator's CONFIRM or first authenticated data arrives.
  bool MarkEstablished(std::uint64_t conv, std::uint64_t now_ms = 0);
  /// Reclaims expired half-open allocations and idempotency records.
  void Sweep(std::uint64_t now_ms);
  std::size_t ActiveHalfOpen() const;
  std::size_t PendingKeys() const;
  KcpNegotiatorStats stats() const;
  std::shared_ptr<KcpConvSpace> space() const { return space_; }

 private:
  struct PendingKey {
    std::uint32_t conv_hi = 0;
    std::uint64_t nonce = 0;
    std::uint32_t conv_lo = 0;
    std::uint64_t created_ms = 0;
    bool operator==(const PendingKey& o) const noexcept {
      return conv_hi == o.conv_hi && nonce == o.nonce;
    }
  };
  struct PendingKeyHash {
    std::size_t operator()(const PendingKey& k) const noexcept {
      std::uint64_t h = (static_cast<std::uint64_t>(k.conv_hi) << 32) ^ k.nonce;
      h ^= h >> 33;
      h *= 0xff51afd7ed558ccdull;
      h ^= h >> 33;
      return static_cast<std::size_t>(h);
    }
  };
  struct HalfOpen {
    std::uint32_t conv_hi = 0;
    std::uint32_t conv_lo = 0;
    std::uint64_t created_ms = 0;
  };
  struct RateRecord {
    std::uint64_t last_ms = 0;
    bool seen = false;
  };

  KcpNegotiator(KcpNegotiatorOptions options, std::shared_ptr<KcpConvSpace> space);

  void SweepLocked(std::uint64_t now_ms);

  KcpNegotiatorOptions options_;
  std::shared_ptr<KcpConvSpace> space_;
  std::unordered_map<PendingKey, PendingKey, PendingKeyHash> idempotency_;
  std::unordered_map<std::string, RateRecord> rate_;
  std::unordered_map<std::uint64_t, HalfOpen> half_open_;
  KcpNegotiatorStats stats_;
};

}  // namespace uvpp

#endif  // UVPP_HAS_KCP_CONV_MIGRATION

#endif  // UVPP_HAS_KCP
