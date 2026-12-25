// uvpp - P2P X25519/HKDF-SHA256 key schedule, AES-256-GCM KcpAuthProvider and
// k_path HMAC adapter (v4.08).  SPDX-License-Identifier: MIT

#include <uvpp/p2p/p2p_crypto.h>

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_P2P_CRYPTO) && UVPP_HAS_P2P_CRYPTO

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace uvpp {
namespace {

using Bytes32 = std::array<std::uint8_t, kP2pKeyBytes>;

void AppendU32(std::string* out, std::uint32_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
  out->push_back(static_cast<char>((v >> 16) & 0xFF));
  out->push_back(static_cast<char>((v >> 24) & 0xFF));
}

void AppendU64(std::string* out, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

Result<Bytes32> HmacSha256(std::span<const std::uint8_t> key,
                           std::span<const std::uint8_t> data) {
  if (key.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return Error(UV_E2BIG);
  }
  Bytes32 out{};
  unsigned int len = 0;
  const unsigned char* rc =
      ::HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data.data(),
             data.size(), out.data(), &len);
  if (rc == nullptr || len != out.size()) return Error(UV_EIO);
  return out;
}

Result<Bytes32> Sha256(std::span<const std::uint8_t> data) {
  Bytes32 out{};
  unsigned int len = 0;
  if (EVP_Digest(data.data(), data.size(), out.data(), &len, EVP_sha256(), nullptr) != 1 ||
      len != out.size()) {
    return Error(UV_EIO);
  }
  return out;
}

Result<Bytes32> HkdfExpandRaw(const Bytes32& prk, std::string_view label,
                              std::span<const std::uint8_t> context) {
  std::string info;
  info.reserve(label.size() + context.size() + 5);
  info.append(label);
  info.push_back('\0');
  if (context.size() > std::numeric_limits<std::uint32_t>::max()) return Error(UV_E2BIG);
  AppendU32(&info, static_cast<std::uint32_t>(context.size()));
  info.append(reinterpret_cast<const char*>(context.data()), context.size());
  Bytes32 out{};
  std::string input;
  input.reserve(prk.size() + info.size() + 1);
  std::uint8_t counter = 1;
  std::size_t produced = 0;
  while (produced < out.size()) {
    input.assign(reinterpret_cast<const char*>(prk.data()), prk.size());
    input.append(info);
    input.push_back(static_cast<char>(counter));
    auto block = HmacSha256(
        std::span<const std::uint8_t>(prk.data(), prk.size()),
        std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(input.data()), input.size()));
    if (!block) return Error(block.error());
    const std::size_t take = std::min<std::size_t>(block->size(), out.size() - produced);
    std::memcpy(out.data() + produced, block->data(), take);
    produced += take;
    ++counter;
    if (counter == 0 && produced < out.size()) return Error(UV_EINVAL);
  }
  return out;
}

}  // namespace

Result<P2pX25519KeyPair> GenerateP2pX25519KeyPair() {
  std::array<std::uint8_t, kP2pX25519KeyBytes> priv{};
  if (RAND_bytes(priv.data(), static_cast<int>(priv.size())) != 1) return Error(UV_EIO);
  EVP_PKEY* pkey =
      EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, priv.data(), priv.size());
  if (pkey == nullptr) return Error(UV_EIO);
  std::array<std::uint8_t, kP2pX25519KeyBytes> pub{};
  std::size_t pub_len = pub.size();
  const int ok = EVP_PKEY_get_raw_public_key(pkey, pub.data(), &pub_len);
  EVP_PKEY_free(pkey);
  if (ok != 1 || pub_len != pub.size()) return Error(UV_EIO);
  P2pX25519KeyPair pair;
  pair.private_key.assign(reinterpret_cast<const char*>(priv.data()), priv.size());
  pair.public_key.assign(reinterpret_cast<const char*>(pub.data()), pub.size());
  return pair;
}

Result<std::string> DeriveP2pX25519SharedSecret(
    std::span<const std::uint8_t> local_private_key,
    std::span<const std::uint8_t> peer_public_key) {
  if (local_private_key.size() != kP2pX25519KeyBytes ||
      peer_public_key.size() != kP2pX25519KeyBytes) {
    return Error(UV_EINVAL);
  }
  EVP_PKEY* local = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr,
                                                 local_private_key.data(),
                                                 local_private_key.size());
  EVP_PKEY* peer = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr,
                                               peer_public_key.data(),
                                               peer_public_key.size());
  EVP_PKEY_CTX* ctx = (local && peer) ? EVP_PKEY_CTX_new(local, nullptr) : nullptr;
  Result<std::string> result = Error(UV_EIO);
  if (local && peer && ctx && EVP_PKEY_derive_init(ctx) == 1 &&
      EVP_PKEY_derive_set_peer(ctx, peer) == 1) {
    std::array<std::uint8_t, kP2pX25519KeyBytes> shared{};
    std::size_t len = shared.size();
    if (EVP_PKEY_derive(ctx, shared.data(), &len) == 1 &&
        len == shared.size()) {
      bool all_zero = true;
      for (std::uint8_t b : shared) {
        if (b != 0) {
          all_zero = false;
          break;
        }
      }
      if (!all_zero) {
        result = std::string(reinterpret_cast<const char*>(shared.data()), shared.size());
      } else {
        result = Error(UV_EPROTO);
      }
    }
  }
  if (ctx) EVP_PKEY_CTX_free(ctx);
  if (peer) EVP_PKEY_free(peer);
  if (local) EVP_PKEY_free(local);
  return result;
}

Result<std::string> EncodeUvnpTranscriptV2(
    const P2pOffer& offer, const P2pAnswer& answer,
    std::span<const P2pCandidateSignal> candidates, const P2pSelect& select,
    const P2pCommit& commit) {
#if defined(UVPP_HAS_P2P_PROTOBUF_WIRE) && UVPP_HAS_P2P_PROTOBUF_WIRE
  // Encode each message as its complete v2 UVNP packet and length-prefix it.
  auto enc_offer = EncodeUvnpNegotiationPacket(offer);
  if (!enc_offer) return Error(enc_offer.error());
  auto enc_answer = EncodeUvnpNegotiationPacket(answer);
  if (!enc_answer) return Error(enc_answer.error());
  auto enc_select = EncodeUvnpNegotiationPacket(select);
  if (!enc_select) return Error(enc_select.error());
  auto enc_commit = EncodeUvnpNegotiationPacket(commit);
  if (!enc_commit) return Error(enc_commit.error());
  if (candidates.size() > kP2pMaxCandidates) return Error(UV_E2BIG);

  constexpr std::string_view kDomain = "uvpp-p2p-transcript/2";
  std::string out;
  out.reserve(kDomain.size() + 64 + enc_offer->size() + enc_answer->size() +
              enc_select->size() + enc_commit->size() + candidates.size() * 80);
  out.append(kDomain);
  out.push_back('\0');
  AppendU32(&out, static_cast<std::uint32_t>(candidates.size()));
  for (const auto& candidate : candidates) {
    auto enc = EncodeUvnpNegotiationPacket(candidate);
    if (!enc) return Error(enc.error());
    AppendU32(&out, static_cast<std::uint32_t>(enc->size()));
    out.append(*enc);
  }
  for (const std::string* part : {&*enc_offer, &*enc_answer, &*enc_select, &*enc_commit}) {
    AppendU32(&out, static_cast<std::uint32_t>(part->size()));
    out.append(*part);
  }
  return out;
#else
  (void)offer;
  (void)answer;
  (void)candidates;
  (void)select;
  (void)commit;
  return Error(UV_ENOTSUP);
#endif
}

Result<P2pKeySchedule> DeriveP2pKeySchedule(const P2pKeyScheduleInput& input) {
  if (input.transcript.empty() || input.session_id == 0 ||
      input.local_private_key.size() != kP2pX25519KeyBytes ||
      input.peer_public_key.size() != kP2pX25519KeyBytes) {
    return Error(UV_EINVAL);
  }
  if (input.psk.size() > 1024) return Error(UV_E2BIG);
  auto shared = DeriveP2pX25519SharedSecret(
      std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(input.local_private_key.data()),
          input.local_private_key.size()),
      std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(input.peer_public_key.data()),
          input.peer_public_key.size()));
  if (!shared) return Error(shared.error());
  auto transcript_hash = Sha256(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(input.transcript.data()),
      input.transcript.size()));
  if (!transcript_hash) return Error(transcript_hash.error());

  // salt = SHA256("uvpp-p2p-salt/1" || session_id(8) || transcript_hash)
  std::string salt_input("uvpp-p2p-salt/1", 15);
  AppendU64(&salt_input, input.session_id);
  salt_input.append(reinterpret_cast<const char*>(transcript_hash->data()),
                    transcript_hash->size());
  auto salt = Sha256(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(salt_input.data()), salt_input.size()));
  if (!salt) return Error(salt.error());

  // IKM = len-prefixed shared secret || len-prefixed PSK.
  std::string ikm;
  ikm.reserve(4 + shared->size() + 4 + input.psk.size());
  AppendU32(&ikm, static_cast<std::uint32_t>(shared->size()));
  ikm.append(*shared);
  AppendU32(&ikm, static_cast<std::uint32_t>(input.psk.size()));
  ikm.append(input.psk);
  auto prk = HmacSha256(*salt, std::span<const std::uint8_t>(
                                     reinterpret_cast<const std::uint8_t*>(ikm.data()),
                                     ikm.size()));
  if (!prk) return Error(prk.error());

  P2pKeySchedule out;
  out.transcript_hash = *transcript_hash;
  const std::array<std::uint8_t, 0> no_context{};
  auto derive = [&](std::string_view label, Bytes32* dst) -> Result<void> {
    auto v = HkdfExpandRaw(*prk, label, no_context);
    if (!v) return Error(v.error());
    *dst = *v;
    return Result<void>{};
  };
  if (auto rc = derive("uvpp-p2p v1 confirm", &out.confirm_key); !rc) return Error(rc.error());
  if (auto rc = derive("uvpp-p2p v1 path", &out.path_key); !rc) return Error(rc.error());
  if (auto rc = derive("uvpp-p2p v1 cookie", &out.cookie_key); !rc) return Error(rc.error());
  if (auto rc = derive("uvpp-p2p v1 migrate", &out.migrate_key); !rc) return Error(rc.error());
  if (auto rc = derive("uvpp-p2p v1 i2r", &out.initiator_to_responder); !rc) {
    return Error(rc.error());
  }
  if (auto rc = derive("uvpp-p2p v1 r2i", &out.responder_to_initiator); !rc) {
    return Error(rc.error());
  }
  auto tag = HmacSha256(out.confirm_key, out.transcript_hash);
  if (!tag) return Error(tag.error());
  out.confirm_tag = *tag;
  return out;
}

Result<void> VerifyP2pConfirmTag(const P2pKeySchedule& schedule,
                                 std::span<const std::uint8_t> peer_tag) {
  if (peer_tag.size() != schedule.confirm_tag.size()) return Error(UV_EACCES);
  if (CRYPTO_memcmp(peer_tag.data(), schedule.confirm_tag.data(), peer_tag.size()) != 0) {
    return Error(UV_EACCES);
  }
  return Result<void>{};
}

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP
p2p::PathProbeAuth MakeP2pPathProbeAuth(std::span<const std::uint8_t> path_key) {
  p2p::PathProbeAuth auth;
  if (path_key.size() != kP2pKeyBytes) return auth;
  std::array<std::uint8_t, kP2pKeyBytes> key{};
  std::memcpy(key.data(), path_key.data(), key.size());
  auth.sign = [key](std::span<const std::uint8_t> input)
      -> Result<std::array<std::uint8_t, kUvnpProbeMacBytes>> {
    auto mac = HmacSha256(key, input);
    if (!mac) return Error(mac.error());
    std::array<std::uint8_t, kUvnpProbeMacBytes> out{};
    std::memcpy(out.data(), mac->data(), out.size());
    return out;
  };
  auth.verify = [key](std::span<const std::uint8_t> input,
                      const std::array<std::uint8_t, kUvnpProbeMacBytes>& mac) {
    auto expected = HmacSha256(key, input);
    if (!expected) return false;
    return CRYPTO_memcmp(expected->data(), mac.data(), mac.size()) == 0;
  };
  return auth;
}
#endif

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

Result<std::shared_ptr<P2pAeadAuthProvider>> P2pAeadAuthProvider::Create(
    std::span<const std::uint8_t> base_key) {
  if (base_key.size() != kP2pKeyBytes) return Error(UV_EINVAL);
  std::array<std::uint8_t, kP2pKeyBytes> key{};
  std::memcpy(key.data(), base_key.data(), key.size());
  return std::shared_ptr<P2pAeadAuthProvider>(new P2pAeadAuthProvider(key));
}

Result<std::string> P2pAeadAuthProvider::DeriveKey(std::string_view session_token) const {
  if (session_token.empty() || session_token.size() > 4096) return Error(UV_EACCES);
  auto salt = Sha256(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(session_token.data()), session_token.size()));
  if (!salt) return Error(salt.error());
  // HKDF-Extract(salt=token_hash, ikm=base_key)
  auto prk = HmacSha256(*salt, base_key_);
  if (!prk) return Error(prk.error());
  const std::array<std::uint8_t, 0> no_context{};
  auto out = HkdfExpandRaw(*prk, "uvpp-kcp-aead-v1", no_context);
  if (!out) return Error(out.error());
  return std::string(reinterpret_cast<const char*>(out->data()), out->size());
}

Result<std::string> P2pAeadAuthProvider::Seal(std::span<const std::uint8_t> plaintext,
                                              std::string_view key,
                                              std::string_view aad) const {
  if (key.size() != kP2pKeyBytes) return Error(UV_EINVAL);
  std::array<std::uint8_t, kP2pAeadNonceBytes> nonce{};
  if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) return Error(UV_EIO);
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) return Error(UV_ENOMEM);
  Result<std::string> result = Error(UV_EIO);
  std::string out(kP2pAeadNonceBytes + plaintext.size() + kP2pAeadTagBytes, '\0');
  std::memcpy(out.data(), nonce.data(), nonce.size());
  auto* ciphertext = reinterpret_cast<unsigned char*>(out.data() + kP2pAeadNonceBytes);
  int len = 0;
  bool ok =
      EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(nonce.size()),
                          nullptr) == 1 &&
      EVP_EncryptInit_ex(ctx, nullptr, nullptr,
                         reinterpret_cast<const unsigned char*>(key.data()), nonce.data()) == 1;
  if (ok && !aad.empty()) {
    ok = EVP_EncryptUpdate(ctx, nullptr, &len,
                           reinterpret_cast<const unsigned char*>(aad.data()),
                           static_cast<int>(aad.size())) == 1;
  }
  if (ok && !plaintext.empty()) {
    ok = EVP_EncryptUpdate(ctx, ciphertext, &len, plaintext.data(),
                           static_cast<int>(plaintext.size())) == 1 &&
         len == static_cast<int>(plaintext.size());
  }
  int final_len = 0;
  if (ok) ok = EVP_EncryptFinal_ex(ctx, ciphertext + plaintext.size(), &final_len) == 1 &&
               final_len == 0;
  if (ok) {
    ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, static_cast<int>(kP2pAeadTagBytes),
                             out.data() + kP2pAeadNonceBytes + plaintext.size()) == 1;
  }
  EVP_CIPHER_CTX_free(ctx);
  if (ok) result = std::move(out);
  return result;
}

Result<std::string> P2pAeadAuthProvider::Open(std::span<const std::uint8_t> sealed,
                                              std::string_view key,
                                              std::string_view aad) const {
  if (key.size() != kP2pKeyBytes) return Error(UV_EINVAL);
  if (sealed.size() < kP2pAeadNonceBytes + kP2pAeadTagBytes) return Error(UV_EACCES);
  const std::size_t cipher_len = sealed.size() - kP2pAeadNonceBytes - kP2pAeadTagBytes;
  const unsigned char* nonce = sealed.data();
  const unsigned char* ciphertext = sealed.data() + kP2pAeadNonceBytes;
  const unsigned char* tag = sealed.data() + kP2pAeadNonceBytes + cipher_len;
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) return Error(UV_ENOMEM);
  bool ok =
      EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kP2pAeadNonceBytes, nullptr) == 1 &&
      EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                         reinterpret_cast<const unsigned char*>(key.data()), nonce) == 1;
  int len = 0;
  if (ok && !aad.empty()) {
    ok = EVP_DecryptUpdate(ctx, nullptr, &len,
                           reinterpret_cast<const unsigned char*>(aad.data()),
                           static_cast<int>(aad.size())) == 1;
  }
  std::string out(cipher_len, '\0');
  if (ok && cipher_len > 0) {
    ok = EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &len,
                           ciphertext, static_cast<int>(cipher_len)) == 1 &&
         len == static_cast<int>(cipher_len);
  }
  if (ok) {
    ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, static_cast<int>(kP2pAeadTagBytes),
                             const_cast<unsigned char*>(tag)) == 1;
  }
  int final_len = 0;
  if (ok) ok = EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.data()) + cipher_len,
                                   &final_len) == 1 &&
               final_len == 0;
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) return Error(UV_EACCES);
  return out;
}

#endif  // UVPP_HAS_KCP_CONV_MIGRATION

}  // namespace uvpp

#endif
