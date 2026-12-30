// uvpp - P2P session key schedule (X25519 + HKDF-SHA256), AES-256-GCM KCP
// auth provider and k_path MAC adapter (UVNP v4.08).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/p2p/p2p_negotiate.h>
#include <uvpp/p2p/p2p_wire.h>
#include <uvpp/core/result.h>

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP
#include <uvpp/p2p/p2p_path.h>
#endif
#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
#include <uvpp/transport/kcp_auth.h>
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_P2P_CRYPTO) && UVPP_HAS_P2P_CRYPTO

inline constexpr std::size_t kP2pKeyBytes = 32;
inline constexpr std::size_t kP2pX25519KeyBytes = 32;
inline constexpr std::size_t kP2pAeadNonceBytes = 12;
inline constexpr std::size_t kP2pAeadTagBytes = 16;
inline constexpr std::size_t kP2pPathMacBytes = kUvnpProbeMacBytes;

struct UVPP_API X25519KeyPair {
  /// Raw 32-byte X25519 private scalar and 32-byte public key (binary).
  std::string private_key;
  std::string public_key;
};
using P2pX25519KeyPair [[deprecated("use X25519KeyPair")]] = X25519KeyPair;


/// Generates an ephemeral X25519 key pair using OpenSSL CSPRNG.
UVPP_API Result<X25519KeyPair> GenerateP2pX25519KeyPair();

/// X25519(local_private, peer_public) -> 32-byte shared secret.  Rejects wrong
/// key sizes, invalid points and the all-zero low-order result (fail closed).
UVPP_API Result<std::string> DeriveP2pX25519SharedSecret(
    std::span<const std::uint8_t> local_private_key,
    std::span<const std::uint8_t> peer_public_key);

/// Deterministic transcript covering the full v2 (Protobuf) Offer/Answer,
/// every Candidate signal in arrival order, P2pSelect and Commit.  Domain
/// separator prevents cross-protocol reuse.
UVPP_API Result<std::string> EncodeUvnpTranscriptV2(
    const Offer& offer, const Answer& answer,
    std::span<const CandidateSignal> candidates, const P2pSelect& select,
    const Commit& commit);

struct UVPP_API KeySchedule {
  std::array<std::uint8_t, kP2pKeyBytes> transcript_hash{};
  std::array<std::uint8_t, kP2pKeyBytes> confirm_key{};
  std::array<std::uint8_t, kP2pKeyBytes> confirm_tag{};
  std::array<std::uint8_t, kP2pKeyBytes> path_key{};
  std::array<std::uint8_t, kP2pKeyBytes> cookie_key{};
  std::array<std::uint8_t, kP2pKeyBytes> migrate_key{};
  std::array<std::uint8_t, kP2pKeyBytes> initiator_to_responder{};
  std::array<std::uint8_t, kP2pKeyBytes> responder_to_initiator{};

  const std::array<std::uint8_t, kP2pKeyBytes>& send_key(bool initiator) const noexcept {
    return initiator ? initiator_to_responder : responder_to_initiator;
  }
  const std::array<std::uint8_t, kP2pKeyBytes>& recv_key(bool initiator) const noexcept {
    return initiator ? responder_to_initiator : initiator_to_responder;
  }
};
using P2pKeySchedule [[deprecated("use KeySchedule")]] = KeySchedule;


struct UVPP_API KeyScheduleInput {
  /// Canonical transcript bytes (typically from EncodeUvnpTranscriptV2).
  std::string transcript;
  /// Local X25519 private key and authenticated peer public key (32B each).
  std::string local_private_key;
  std::string peer_public_key;
  /// Optional pre-shared secret mixed into HKDF-Extract; empty = none.
  std::string psk;
  /// Binds the schedule to one negotiation session.
  std::uint64_t session_id = 0;
};
using P2pKeyScheduleInput [[deprecated("use KeyScheduleInput")]] = KeyScheduleInput;


/// X25519 + HKDF-SHA256 key schedule.  Both peers compute the same values from
/// the same transcript and (local_priv, peer_pub) pair.  Outputs:
/// transcript_hash=SHA256(transcript), confirm/path/cookie/migrate and
/// directional i2r/r2i keys (all HKDF-Expand, 32 bytes).  confirm_tag is
/// HMAC-SHA256(confirm_key, transcript_hash) for Commit/PSK verification.
UVPP_API Result<KeySchedule> DeriveP2pKeySchedule(const KeyScheduleInput& input);

/// Constant-time compare of a peer-supplied confirm tag.
UVPP_API Result<void> VerifyP2pConfirmTag(const KeySchedule& schedule,
                                          std::span<const std::uint8_t> peer_tag);

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP
/// Builds the PathProbe k_path HMAC-SHA256 (truncated to 16 bytes) adapter.
UVPP_API p2p::PathProbeAuth MakeP2pPathProbeAuth(std::span<const std::uint8_t> path_key);
#endif

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
/// AES-256-GCM implementation of KcpAuthProvider.  Base key = k_migrate (32B);
/// DeriveKey(session_token) uses HKDF-SHA256(salt=token, ikm=base_key).
/// Seal format: nonce(12) || ciphertext || tag(16); Open verifies AAD + tag
/// and fails closed with UV_EACCES on tampering.
class UVPP_API AeadAuthProvider final : public KcpAuthProvider {
 public:
  static Result<std::shared_ptr<AeadAuthProvider>> Create(
      std::span<const std::uint8_t> base_key);

  Result<std::string> DeriveKey(std::string_view session_token) const override;
  Result<std::string> Seal(std::span<const std::uint8_t> plaintext,
                           std::string_view key, std::string_view aad) const override;
  Result<std::string> Open(std::span<const std::uint8_t> sealed,
                           std::string_view key, std::string_view aad) const override;

 private:
  explicit AeadAuthProvider(std::array<std::uint8_t, kP2pKeyBytes> base_key)
      : base_key_(base_key) {}
  std::array<std::uint8_t, kP2pKeyBytes> base_key_{};
};
using P2pAeadAuthProvider [[deprecated("use AeadAuthProvider")]] = AeadAuthProvider;

#endif  // UVPP_HAS_KCP_CONV_MIGRATION

#endif  // UVPP_HAS_P2P_NEGOTIATION && UVPP_HAS_P2P_CRYPTO

}  // namespace uvpp
