// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "detail/filter_internal.h"

#include <uvpp/core/result.h>

#include <uv.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#if UVPP_HAS_FILTER_CRYPTO

#include <openssl/evp.h>

namespace uvpp {
namespace filter {
namespace internal {

// ---------------------------------------------------------------------------
// Per-message AEAD
// ---------------------------------------------------------------------------
//
// Why this cannot be a `StreamFilter`: a nonce must never repeat under one key,
// and the only unit both sides can count identically is a message. A byte-level
// cipher over a stream would have to encrypt "whatever chunk arrived", which makes
// the ciphertext boundary meaningless and nonce management either impossible or
// catastrophically wrong.
//
// Why the nonce is not on the wire: the transport is an ordered stream, so both
// sides count messages; `nonce_prefix(4) || sequence(8, big endian)` is therefore
// unambiguous and saves 12 bytes per message. The prefix exists so two connections
// that share a key still never share a nonce - the usual deployment is a random
// prefix per connection, negotiated or derived at handshake time.
//
// What happens on failure: nothing recoverable. A message that fails to
// authenticate means either corruption or an attacker, and in both cases the
// sequence numbers can no longer be trusted, so the filter is poisoned and every
// later call returns `UV_EPROTO`. The caller closes the connection.

namespace {

constexpr std::size_t kTagSize = 16;
constexpr std::size_t kNonceSize = 12;

bool AllZero(const std::array<std::uint8_t, 32>& key) {
  for (const std::uint8_t byte : key) {
    if (byte != 0) return false;
  }
  return true;
}

/// `nonce_prefix(4) || sequence(8, big endian)`.
std::string MakeNonce(const std::array<std::uint8_t, 4>& prefix, std::uint64_t sequence) {
  std::string nonce(kNonceSize, '\0');
  for (std::size_t i = 0; i < 4; ++i) nonce[i] = static_cast<char>(prefix[i]);
  for (std::size_t i = 0; i < 8; ++i) {
    nonce[4 + i] = static_cast<char>((sequence >> (56 - 8 * i)) & 0xff);
  }
  return nonce;
}

class AeadFilter final : public MessageFilter {
 public:
  AeadFilter(std::shared_ptr<Codec> inner, const EVP_CIPHER* cipher, AeadOptions options)
      : MessageFilter(std::move(inner), Stage::kCipher),
        cipher_(cipher),
        options_(std::move(options)) {}

  /// The tag travels inside the frame, so the plaintext ceiling is the frame
  /// ceiling minus the tag - otherwise the largest legal message could not be sent.
  std::size_t max_message_size() const noexcept override {
    const std::size_t inner_max = MessageFilter::max_message_size();
    return inner_max > kTagSize ? inner_max - kTagSize : 0;
  }

  /// A poisoned filter must not wait for more bytes: the connection is dead, and
  /// parking here would turn "detected an attack" into "hangs until timeout".
  Task<Result<std::string>> ReadMessage(CancelToken token = {}) override {
    if (poisoned_) co_return Error(UV_EPROTO);
    co_return co_await MessageFilter::ReadMessage(std::move(token));
  }

 protected:
  Result<std::string> Encode(std::string_view plain) override {
    if (poisoned_) return Error(UV_EPROTO);
    if (plain.size() > max_message_size()) return Error(UV_EMSGSIZE);
    if (plain.size() > static_cast<std::size_t>(0x7ffffff0)) return Error(UV_EMSGSIZE);

    const std::string nonce = MakeNonce(options_.nonce_prefix, send_sequence_);
    std::string out(plain.size() + kTagSize, '\0');

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) return Error(UV_ENOMEM);

    int produced = 0;
    int total = 0;
    bool ok = EVP_EncryptInit_ex(ctx, cipher_, nullptr, nullptr, nullptr) == 1;
    ok = ok && EVP_EncryptInit_ex(ctx, nullptr, nullptr, options_.key.data(),
                                  reinterpret_cast<const unsigned char*>(nonce.data())) == 1;
    if (ok && !options_.aad.empty()) {
      ok = EVP_EncryptUpdate(ctx, nullptr, &produced,
                             reinterpret_cast<const unsigned char*>(options_.aad.data()),
                             static_cast<int>(options_.aad.size())) == 1;
    }
    if (ok && !plain.empty()) {
      ok = EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &produced,
                             reinterpret_cast<const unsigned char*>(plain.data()),
                             static_cast<int>(plain.size())) == 1;
      total = produced;
    }
    if (ok) {
      ok = EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.data()) + total,
                               &produced) == 1;
      total += produced;
    }
    if (ok) {
      ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, static_cast<int>(kTagSize),
                               reinterpret_cast<unsigned char*>(out.data()) + total) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return Error(UV_EIO);
    ++send_sequence_;
    return out;
  }

  Result<std::string> Decode(std::string_view wire) override {
    if (poisoned_) return Error(UV_EPROTO);
    if (wire.size() < kTagSize) {
      poisoned_ = true;  // not even a tag: the stream is not what we think it is
      return Error(UV_EPROTO);
    }
    const std::size_t plain_size = wire.size() - kTagSize;
    if (plain_size > max_message_size()) return Error(UV_EMSGSIZE);

    const std::string nonce = MakeNonce(options_.nonce_prefix, recv_sequence_);
    std::string out(plain_size, '\0');

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) return Error(UV_ENOMEM);

    int produced = 0;
    int total = 0;
    bool ok = EVP_DecryptInit_ex(ctx, cipher_, nullptr, nullptr, nullptr) == 1;
    ok = ok && EVP_DecryptInit_ex(ctx, nullptr, nullptr, options_.key.data(),
                                  reinterpret_cast<const unsigned char*>(nonce.data())) == 1;
    if (ok && !options_.aad.empty()) {
      ok = EVP_DecryptUpdate(ctx, nullptr, &produced,
                             reinterpret_cast<const unsigned char*>(options_.aad.data()),
                             static_cast<int>(options_.aad.size())) == 1;
    }
    if (ok && plain_size > 0) {
      ok = EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &produced,
                             reinterpret_cast<const unsigned char*>(wire.data()),
                             static_cast<int>(plain_size)) == 1;
      total = produced;
    }
    if (ok) {
      ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, static_cast<int>(kTagSize),
                               const_cast<char*>(wire.data()) + plain_size) == 1;
    }
    if (ok) {
      // This is the authentication check: a forgery fails here, not earlier.
      ok = EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.data()) + total,
                               &produced) == 1;
      total += produced;
    }
    EVP_CIPHER_CTX_free(ctx);

    if (!ok) {
      // Fail closed and stay closed: one bad tag means the sequence numbers are
      // unreliable, so continuing would risk nonce reuse.
      poisoned_ = true;
      return Error(UV_EPROTO);
    }
    out.resize(static_cast<std::size_t>(total));
    ++recv_sequence_;
    return out;
  }

 private:
  const EVP_CIPHER* cipher_;
  AeadOptions options_;
  std::uint64_t send_sequence_ = 0;
  std::uint64_t recv_sequence_ = 0;
  bool poisoned_ = false;
};

}  // namespace

std::shared_ptr<Codec> CreateAead(std::shared_ptr<Codec> inner, Cipher cipher, AeadOptions options,
                                  int* error) {
  if (error != nullptr) *error = 0;
  if (AllZero(options.key)) {
    if (error != nullptr) *error = UV_EINVAL;  // an all-zero key is a bug, not a default
    return nullptr;
  }

  const EVP_CIPHER* evp = nullptr;
  switch (cipher) {
    case Cipher::kAes256Gcm:
      evp = EVP_aes_256_gcm();
      break;
    case Cipher::kChaCha20Poly1305:
      evp = EVP_chacha20_poly1305();
      break;
    case Cipher::kNone:
      if (error != nullptr) *error = UV_EINVAL;
      return nullptr;
  }
  if (evp == nullptr) {
    if (error != nullptr) *error = UV_ENOTSUP;  // this OpenSSL build lacks the cipher
    return nullptr;
  }
  return std::make_shared<AeadFilter>(std::move(inner), evp, std::move(options));
}

}  // namespace internal
}  // namespace filter
}  // namespace uvpp

#else  // !UVPP_HAS_FILTER_CRYPTO

namespace uvpp {
namespace filter {
namespace internal {

std::shared_ptr<Codec> CreateAead(std::shared_ptr<Codec>, Cipher, AeadOptions, int* error) {
  if (error != nullptr) *error = UV_ENOTSUP;
  return nullptr;
}

}  // namespace internal
}  // namespace filter
}  // namespace uvpp

#endif  // UVPP_HAS_FILTER_CRYPTO
