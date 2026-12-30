
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/stun.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/resilience/rate_limit.h>
#include <uvpp/core/loop.h>
#include <uvpp/platform/random.h>
#include <uvpp/transport/udp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#if defined(UVPP_HAS_TLS)
#include <openssl/evp.h>
#endif

namespace uvpp {
namespace stun {
namespace {

constexpr std::uint8_t kCookieBytes[4] = {0x21, 0x12, 0xA4, 0x42};

void PutU16(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

void PutU32(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24) & 0xFF));
  out.push_back(static_cast<char>((value >> 16) & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

std::uint16_t GetU16(std::string_view bytes, std::size_t offset) {
  return static_cast<std::uint16_t>((static_cast<std::uint8_t>(bytes[offset]) << 8) |
                                    static_cast<std::uint8_t>(bytes[offset + 1]));
}

std::uint32_t GetU32(std::string_view bytes, std::size_t offset) {
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset])) << 24) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 2])) << 8) |
         static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 3]));
}

#if defined(UVPP_HAS_TLS)

const EVP_MD* DigestFor(IntegrityAlgorithm algorithm) {
  return algorithm == IntegrityAlgorithm::kSha256 ? EVP_sha256() : EVP_sha1();
}

/// HMAC，用两次单发摘要拼出来：H((K^opad) || H((K^ipad) || m))。
///
/// 为什么不直接调 `HMAC()`：那个函数在 OpenSSL 3.0 里已经标了 deprecated，
/// 而本库要求"clean 重编 0 警告"。EVP_MAC 那一套又要额外 fetch/params 两张表，
/// 为两个固定算法不值当。SHA-1 与 SHA-256 的 block 都是 64 字节，所以这里不用查表。
bool Hmac(IntegrityAlgorithm algorithm, std::string_view key, std::string_view data,
          std::string* out) {
  const EVP_MD* md = DigestFor(algorithm);
  constexpr std::size_t kBlock = 64;
  std::array<unsigned char, kBlock> padded{};
  if (key.size() > kBlock) {
    unsigned char hashed[EVP_MAX_MD_SIZE];
    unsigned int hashed_size = 0;
    if (EVP_Digest(key.data(), key.size(), hashed, &hashed_size, md, nullptr) != 1) {
      return false;
    }
    std::memcpy(padded.data(), hashed, hashed_size);
  } else if (!key.empty()) {
    std::memcpy(padded.data(), key.data(), key.size());
  }

  std::string inner;
  inner.reserve(kBlock + data.size());
  std::string outer;
  outer.reserve(kBlock + EVP_MAX_MD_SIZE);
  for (unsigned char byte : padded) {
    inner.push_back(static_cast<char>(byte ^ 0x36));
    outer.push_back(static_cast<char>(byte ^ 0x5C));
  }
  inner.append(data.data(), data.size());

  unsigned char inner_digest[EVP_MAX_MD_SIZE];
  unsigned int inner_size = 0;
  if (EVP_Digest(inner.data(), inner.size(), inner_digest, &inner_size, md, nullptr) != 1) {
    return false;
  }
  outer.append(reinterpret_cast<const char*>(inner_digest), inner_size);

  unsigned char final_digest[EVP_MAX_MD_SIZE];
  unsigned int final_size = 0;
  if (EVP_Digest(outer.data(), outer.size(), final_digest, &final_size, md, nullptr) != 1) {
    return false;
  }
  out->assign(reinterpret_cast<const char*>(final_digest), final_size);
  return true;
}

bool Md5Digest(std::string_view in, std::string* out) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  if (EVP_Digest(in.data(), in.size(), digest, &size, EVP_md5(), nullptr) != 1) {
    return false;
  }
  out->assign(reinterpret_cast<const char*>(digest), size);
  return true;
}

/// 比较摘要必须与内容无关：逐字节 early-return 会把"前几个字节对了"泄漏出去。
bool ConstantTimeEqual(std::string_view lhs, std::string_view rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  unsigned char diff = 0;
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    diff |= static_cast<unsigned char>(lhs[i]) ^ static_cast<unsigned char>(rhs[i]);
  }
  return diff == 0;
}

#endif  // UVPP_HAS_TLS

/// FINGERPRINT 用的 CRC-32（IEEE 802.3），与 STUN 的 `^ 0x5354554e` 配合。
std::uint32_t Crc32(std::string_view bytes) {
  static const std::array<std::uint32_t, 256> kTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
      std::uint32_t value = i;
      for (int bit = 0; bit < 8; ++bit) {
        value = (value & 1U) != 0U ? (value >> 1) ^ 0xEDB88320U : value >> 1;
      }
      table[i] = value;
    }
    return table;
  }();
  std::uint32_t crc = 0xFFFFFFFFU;
  for (char byte : bytes) {
    crc = kTable[(crc ^ static_cast<std::uint8_t>(byte)) & 0xFFU] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFU;
}

/// 把一个 message 的属性区编码成 body（每项 4 字节对齐）。
std::string EncodeAttributes(const std::vector<std::pair<std::uint16_t, std::string>>& attributes) {
  std::string body;
  for (const auto& attribute : attributes) {
    PutU16(body, attribute.first);
    PutU16(body, static_cast<std::uint16_t>(attribute.second.size()));
    body.append(attribute.second);
    while (body.size() % 4 != 0) {
      body.push_back('\0');
    }
  }
  return body;
}

/// The value of MAPPED-ADDRESS / XOR-MAPPED-ADDRESS / RESPONSE-ORIGIN / OTHER-ADDRESS:
/// reserved byte, family, port, address - with port and address optionally XORed
/// against the magic cookie (and the transaction id, for IPv6).
///
/// An empty string means "do not write this attribute" (invalid endpoint).
std::string EncodeAddress(const Endpoint& endpoint, bool xored, const TransactionId& id) {
  const int family = endpoint.family();
  if (family != AF_INET && family != AF_INET6) {
    return std::string();
  }
  std::uint8_t address[16] = {};
  std::size_t length = 0;
  if (family == AF_INET) {
    const auto* in = reinterpret_cast<const sockaddr_in*>(endpoint.raw());
    std::memcpy(address, &in->sin_addr, 4);
    length = 4;
  } else {
    const auto* in6 = reinterpret_cast<const sockaddr_in6*>(endpoint.raw());
    std::memcpy(address, &in6->sin6_addr, 16);
    length = 16;
  }

  std::uint16_t port = endpoint.port();
  if (xored) {
    port = static_cast<std::uint16_t>(port ^ (kMagicCookie >> 16));
    for (std::size_t i = 0; i < 4; ++i) {
      address[i] ^= kCookieBytes[i];
    }
    for (std::size_t i = 0; i < kTransactionIdSize; ++i) {
      address[4 + i] ^= id[i];
    }
  }

  std::string out;
  out.push_back(0);
  out.push_back(static_cast<char>(family == AF_INET ? 0x01 : 0x02));
  PutU16(out, port);
  out.append(reinterpret_cast<const char*>(address), length);
  return out;
}

std::optional<Endpoint> DecodeAddress(std::string_view value, bool xored, const TransactionId& id) {
  if (value.size() < 4) {
    return std::nullopt;
  }
  const std::uint8_t family = static_cast<std::uint8_t>(value[1]);
  std::uint16_t port = GetU16(value, 2);
  if (xored) {
    port = static_cast<std::uint16_t>(port ^ (kMagicCookie >> 16));
  }

  if (family == 0x01) {
    if (value.size() < 8) {
      return std::nullopt;
    }
    std::uint8_t address[4];
    for (std::size_t i = 0; i < 4; ++i) {
      address[i] = static_cast<std::uint8_t>(value[4 + i]);
    }
    if (xored) {
      for (std::size_t i = 0; i < 4; ++i) {
        address[i] ^= kCookieBytes[i];
      }
    }
    sockaddr_in in{};
    in.sin_family = AF_INET;
    in.sin_port = htons(port);
    std::memcpy(&in.sin_addr, address, 4);
    Endpoint out;
    if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in), sizeof(in), &out) < 0) {
      return std::nullopt;
    }
    return out;
  }

  if (family == 0x02) {
    if (value.size() < 20) {
      return std::nullopt;
    }
    std::uint8_t address[16];
    for (std::size_t i = 0; i < 16; ++i) {
      address[i] = static_cast<std::uint8_t>(value[4 + i]);
    }
    if (xored) {
      for (std::size_t i = 0; i < 4; ++i) {
        address[i] ^= kCookieBytes[i];
      }
      for (std::size_t i = 0; i < kTransactionIdSize; ++i) {
        address[4 + i] ^= id[i];
      }
    }
    sockaddr_in6 in6{};
    in6.sin6_family = AF_INET6;
    in6.sin6_port = htons(port);
    std::memcpy(&in6.sin6_addr, address, 16);
    Endpoint out;
    if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in6), sizeof(in6), &out) < 0) {
      return std::nullopt;
    }
    return out;
  }

  return std::nullopt;
}

/// The same address with another port - what RESPONSE-PORT asks for.
Endpoint WithPort(const Endpoint& endpoint, std::uint16_t port) {
  Endpoint out;
  if (endpoint.family() == AF_INET) {
    sockaddr_in in{};
    std::memcpy(&in, endpoint.raw(), sizeof(in));
    in.sin_port = htons(port);
    (void)Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in), sizeof(in), &out);
  } else if (endpoint.family() == AF_INET6) {
    sockaddr_in6 in6{};
    std::memcpy(&in6, endpoint.raw(), sizeof(in6));
    in6.sin6_port = htons(port);
    (void)Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&in6), sizeof(in6), &out);
  }
  return out;
}

/// 96 bits from the platform CSPRNG; the fallback keeps `Encode` usable even if
/// `uv_random` fails (a weak transaction id weakens correlation, not memory safety).
TransactionId NewTransaction() {
  TransactionId id{};
  std::uint64_t words[2] = {0, 0};
  const int first = RandomUInt64(&words[0]);
  const int second = RandomUInt64(&words[1]);
  if (first < 0 || second < 0) {
    static std::atomic<std::uint64_t> counter{0};
    const auto now =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    words[0] = now;
    words[1] = counter.fetch_add(1, std::memory_order_relaxed);
  }
  std::memcpy(id.data(), words, kTransactionIdSize);
  return id;
}

}  // namespace

// --- Message -----------------------------------------------------------------

Result<Message> Message::Decode(std::string_view bytes) {
  if (bytes.size() < 20) {
    return Error(UV_EINVAL);
  }
  const std::uint16_t length = GetU16(bytes, 2);
  if (GetU32(bytes, 4) != kMagicCookie) {
    return Error(UV_EINVAL);
  }
  if (static_cast<std::size_t>(length) + 20 > bytes.size()) {
    return Error(UV_EINVAL);
  }

  Message message;
  message.type_ = static_cast<MessageType>(GetU16(bytes, 0));
  std::memcpy(message.transaction_.data(), bytes.data() + 8, kTransactionIdSize);

  const std::size_t end = 20 + length;
  std::size_t offset = 20;
  while (offset + 4 <= end) {
    const std::uint16_t type = GetU16(bytes, offset);
    const std::uint16_t size = GetU16(bytes, offset + 2);
    offset += 4;
    if (offset + size > end) {
      return Error(UV_EINVAL);
    }
    message.attributes_.push_back(Attr{type, std::string(bytes.substr(offset, size))});
    offset += (static_cast<std::size_t>(size) + 3u) & ~std::size_t{3};
  }
  return message;
}

std::string Message::Encode() const {
  std::string body;
  for (const Attr& attr : attributes_) {
    PutU16(body, attr.type);
    PutU16(body, static_cast<std::uint16_t>(attr.value.size()));
    body.append(attr.value);
    while (body.size() % 4 != 0) {
      body.push_back('\0');
    }
  }

  std::string out;
  out.reserve(20 + body.size());
  PutU16(out, static_cast<std::uint16_t>(type_));
  PutU16(out, static_cast<std::uint16_t>(body.size()));
  PutU32(out, kMagicCookie);
  out.append(reinterpret_cast<const char*>(transaction_.data()), transaction_.size());
  out.append(body);
  return out;
}

const Message::Attr* Message::Find(std::uint16_t type) const noexcept {
  for (const Attr& attr : attributes_) {
    if (attr.type == type) {
      return &attr;
    }
  }
  return nullptr;
}

bool Message::has(Attribute type) const noexcept { return Find(static_cast<std::uint16_t>(type)) != nullptr; }

std::optional<std::string_view> Message::raw(Attribute type) const noexcept {
  const Attr* attr = Find(static_cast<std::uint16_t>(type));
  if (attr == nullptr) {
    return std::nullopt;
  }
  return std::string_view(attr->value);
}

void Message::SetRawAttribute(std::uint16_t type, std::string value) {
  // Not Set(): that helper treats an empty value as "remove", which would make a
  // zero-length attribute (USE-CANDIDATE) impossible to express.
  Remove(static_cast<Attribute>(type));
  attributes_.push_back(Attr{type, std::move(value)});
}

void Message::Remove(Attribute type) {
  const auto wanted = static_cast<std::uint16_t>(type);
  attributes_.erase(std::remove_if(attributes_.begin(), attributes_.end(),
                                   [wanted](const Attr& attr) { return attr.type == wanted; }),
                    attributes_.end());
}

bool Message::has_message_integrity() const noexcept {
  return Find(static_cast<std::uint16_t>(Attribute::kMessageIntegrity)) != nullptr ||
         Find(static_cast<std::uint16_t>(Attribute::kMessageIntegritySha256)) != nullptr;
}

Result<void> Message::SetMessageIntegrity(const IntegrityKey& key) {
#if !defined(UVPP_HAS_TLS)
  (void)key;
  return Error(UV_ENOTSUP);
#else
  if (key.secret.empty()) {
    return Error(UV_EINVAL);
  }
  const bool had_fingerprint = Find(static_cast<std::uint16_t>(Attribute::kFingerprint)) != nullptr;
  Remove(Attribute::kMessageIntegrity);
  Remove(Attribute::kMessageIntegritySha256);
  Remove(Attribute::kFingerprint);

  std::vector<std::pair<std::uint16_t, std::string>> attributes;
  attributes.reserve(attributes_.size());
  for (const Attr& attr : attributes_) {
    attributes.emplace_back(attr.type, attr.value);
  }
  const std::string body = EncodeAttributes(attributes);
  const std::size_t mi_total = 4 + IntegrityDigestSize(key.algorithm);

  // HMAC 的输入 = 头（length 已经算上 MI）+ 属性区（不含 MI 自己）。
  // 顺序不能反：先把长度定死，再算摘要，才可能"一次成功"。
  std::string input;
  input.reserve(20 + body.size());
  PutU16(input, static_cast<std::uint16_t>(type_));
  PutU16(input, static_cast<std::uint16_t>(body.size() + mi_total));
  PutU32(input, kMagicCookie);
  input.append(reinterpret_cast<const char*>(transaction_.data()), transaction_.size());
  input.append(body);

  std::string digest;
  if (!Hmac(key.algorithm, key.secret, input, &digest)) {
    return Error(UV_EINVAL);
  }
  attributes_.push_back(Attr{IntegrityAttributeType(key.algorithm), std::move(digest)});

  if (had_fingerprint) {
    // FINGERPRINT 必须仍是最后一个，且它自己的 length 要把它算进去。
    std::vector<std::pair<std::uint16_t, std::string>> framed;
    framed.reserve(attributes_.size());
    for (const Attr& attr : attributes_) {
      framed.emplace_back(attr.type, attr.value);
    }
    const std::string framed_body = EncodeAttributes(framed);
    std::string head;
    head.reserve(20 + framed_body.size());
    PutU16(head, static_cast<std::uint16_t>(type_));
    PutU16(head, static_cast<std::uint16_t>(framed_body.size() + 8));
    PutU32(head, kMagicCookie);
    head.append(reinterpret_cast<const char*>(transaction_.data()), transaction_.size());
    head.append(framed_body);
    std::string value;
    PutU32(value, Crc32(head) ^ 0x5354554EU);
    attributes_.push_back(Attr{static_cast<std::uint16_t>(Attribute::kFingerprint), std::move(value)});
  }
  return Result<void>{};
#endif
}

Result<std::string> Message::EncodeWithIntegrity(const IntegrityKey& key) const {
  Message copy = *this;
  Result<void> signed_rc = copy.SetMessageIntegrity(key);
  if (!signed_rc) {
    return Error(signed_rc.error());
  }
  return copy.Encode();
}

Result<std::string> LongTermSecret(std::string_view username, std::string_view realm,
                                   std::string_view password) {
#if !defined(UVPP_HAS_TLS)
  (void)username;
  (void)realm;
  (void)password;
  return Error(UV_ENOTSUP);
#else
  if (username.empty() || realm.empty()) {
    return Error(UV_EINVAL);
  }
  std::string material;
  material.reserve(username.size() + realm.size() + password.size() + 2);
  material.append(username);
  material.push_back(':');
  material.append(realm);
  material.push_back(':');
  material.append(password);
  std::string secret;
  if (!Md5Digest(material, &secret)) {
    return Error(UV_EINVAL);
  }
  return secret;
#endif
}

Result<IntegrityAlgorithm> VerifyIntegrity(std::string_view wire, std::string_view secret) {
#if !defined(UVPP_HAS_TLS)
  (void)wire;
  (void)secret;
  return Error(UV_ENOTSUP);
#else
  if (wire.size() < 20 || GetU32(wire, 4) != kMagicCookie) {
    return Error(UV_EPROTO);
  }
  const std::uint16_t length = GetU16(wire, 2);
  const std::size_t end = 20 + static_cast<std::size_t>(length);
  if (end > wire.size()) {
    return Error(UV_EPROTO);
  }

  std::size_t offset = 20;
  std::size_t integrity_offset = 0;
  std::size_t integrity_size = 0;
  IntegrityAlgorithm algorithm = IntegrityAlgorithm::kSha1;
  bool found = false;
  while (offset + 4 <= end) {
    const std::uint16_t type = GetU16(wire, offset);
    const std::uint16_t size = GetU16(wire, offset + 2);
    const std::size_t value_offset = offset + 4;
    if (value_offset + size > end) {
      return Error(UV_EPROTO);
    }
    if (!found && (type == 0x0008U || type == 0x001CU)) {
      found = true;
      integrity_offset = offset;
      integrity_size = size;
      algorithm = type == 0x001CU ? IntegrityAlgorithm::kSha256 : IntegrityAlgorithm::kSha1;
    }
    offset = value_offset + ((static_cast<std::size_t>(size) + 3U) & ~std::size_t{3});
  }
  if (!found) {
    return Error(UV_ENOENT);
  }
  if (integrity_size != IntegrityDigestSize(algorithm)) {
    return Error(UV_EPROTO);
  }

  // 校验用的 length 是"到 MESSAGE-INTEGRITY 结尾"，而不是报文里的原值：
  // 原值可能还把 FINGERPRINT 与别的尾随属性算在内，那些不在 HMAC 覆盖范围里。
  const std::size_t adjusted = integrity_offset - 20 + 4 + integrity_size;
  if (adjusted > 0xFFFFU) {
    return Error(UV_EPROTO);
  }
  std::string input(wire.data(), integrity_offset);
  input[2] = static_cast<char>((adjusted >> 8) & 0xFFU);
  input[3] = static_cast<char>(adjusted & 0xFFU);

  std::string digest;
  if (!Hmac(algorithm, secret, input, &digest)) {
    return Error(UV_EINVAL);
  }
  if (!ConstantTimeEqual(digest, wire.substr(integrity_offset + 4, integrity_size))) {
    return Error(UV_EACCES);
  }
  return algorithm;
#endif
}

void Message::Set(std::uint16_t type, std::string value) {
  Remove(static_cast<Attribute>(type));
  if (!value.empty()) {
    attributes_.push_back(Attr{type, std::move(value)});
  }
}

std::optional<Endpoint> Message::Address(std::uint16_t type, bool xored) const {
  const Attr* attr = Find(type);
  if (attr == nullptr) {
    return std::nullopt;
  }
  return DecodeAddress(attr->value, xored, transaction_);
}

std::optional<Endpoint> Message::mapped_address() const {
  return Address(static_cast<std::uint16_t>(Attribute::kMappedAddress), false);
}

Result<Endpoint> Message::xor_mapped_address() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kXorMappedAddress));
  if (attr == nullptr) {
    return Error(UV_EPROTO);
  }
  std::optional<Endpoint> address = DecodeAddress(attr->value, true, transaction_);
  if (!address) {
    return Error(UV_EPROTO);
  }
  return *address;
}

Result<std::string> EncodeXorAddress(const Endpoint& address, const TransactionId& id) {
  std::string value = EncodeAddress(address, true, id);
  if (value.empty()) {
    return Error(UV_EINVAL);
  }
  return value;
}

Result<Endpoint> Message::xor_address(Attribute type) const {
  const Attr* attr = Find(static_cast<std::uint16_t>(type));
  if (attr == nullptr) {
    return Error(UV_ENOENT);
  }
  std::optional<Endpoint> address = DecodeAddress(attr->value, true, transaction_);
  if (!address) {
    return Error(UV_EPROTO);
  }
  return *address;
}

std::optional<Endpoint> Message::other_address() const {
  return Address(static_cast<std::uint16_t>(Attribute::kOtherAddress), false);
}

std::optional<Endpoint> Message::response_origin() const {
  return Address(static_cast<std::uint16_t>(Attribute::kResponseOrigin), false);
}

std::optional<std::string> Message::software() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kSoftware));
  if (attr == nullptr) {
    return std::nullopt;
  }
  return attr->value;
}

std::optional<Message::ChangeRequest> Message::change_request() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kChangeRequest));
  if (attr == nullptr || attr->value.size() < 4) {
    return std::nullopt;
  }
  const std::uint32_t flags = GetU32(attr->value, 0);
  ChangeRequest change;
  change.change_ip = (flags & 0x04u) != 0;
  change.change_port = (flags & 0x02u) != 0;
  return change;
}

std::optional<std::uint16_t> Message::response_port() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kResponsePort));
  if (attr == nullptr || attr->value.size() < 2) {
    return std::nullopt;
  }
  return GetU16(attr->value, 0);
}

std::optional<std::uint32_t> Message::cache_timeout() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kCacheTimeout));
  if (attr == nullptr || attr->value.size() < 4) {
    return std::nullopt;
  }
  return GetU32(attr->value, 0);
}

std::optional<Message::ErrorInfo> Message::error() const {
  const Attr* attr = Find(static_cast<std::uint16_t>(Attribute::kErrorCode));
  if (attr == nullptr || attr->value.size() < 4) {
    return std::nullopt;
  }
  ErrorInfo info;
  const auto value = [&attr](std::size_t index) {
    return static_cast<std::uint8_t>(attr->value[index]);
  };
  info.code = static_cast<int>((value(2) & 0x07u) * 100u + value(3));
  info.reason.assign(attr->value, 4, std::string::npos);
  return info;
}

void Message::SetMappedAddress(const Endpoint& address) {
  Set(static_cast<std::uint16_t>(Attribute::kMappedAddress), EncodeAddress(address, false, transaction_));
}

void Message::SetXorMappedAddress(const Endpoint& address) {
  Set(static_cast<std::uint16_t>(Attribute::kXorMappedAddress),
      EncodeAddress(address, true, transaction_));
}

void Message::SetOtherAddress(const Endpoint& address) {
  Set(static_cast<std::uint16_t>(Attribute::kOtherAddress), EncodeAddress(address, false, transaction_));
}

void Message::SetResponseOrigin(const Endpoint& address) {
  Set(static_cast<std::uint16_t>(Attribute::kResponseOrigin),
      EncodeAddress(address, false, transaction_));
}

void Message::SetChangeRequest(bool change_ip, bool change_port) {
  std::uint32_t flags = 0;
  if (change_ip) {
    flags |= 0x04u;
  }
  if (change_port) {
    flags |= 0x02u;
  }
  if (flags == 0) {
    Remove(Attribute::kChangeRequest);
    return;
  }
  std::string value;
  PutU32(value, flags);
  Set(static_cast<std::uint16_t>(Attribute::kChangeRequest), std::move(value));
}

void Message::SetResponsePort(std::uint16_t port) {
  std::string value;
  PutU16(value, port);
  Set(static_cast<std::uint16_t>(Attribute::kResponsePort), std::move(value));
}

void Message::SetCacheTimeout(std::uint32_t seconds) {
  std::string value;
  PutU32(value, seconds);
  Set(static_cast<std::uint16_t>(Attribute::kCacheTimeout), std::move(value));
}

void Message::SetSoftware(std::string_view software) {
  Set(static_cast<std::uint16_t>(Attribute::kSoftware), std::string(software));
}

void Message::SetError(int code, std::string_view reason) {
  const int clamped = std::clamp(code, 300, 699);
  std::string value;
  value.push_back(0);
  value.push_back(0);
  value.push_back(static_cast<char>(clamped / 100));
  value.push_back(static_cast<char>(clamped % 100));
  value.append(reason);
  Set(static_cast<std::uint16_t>(Attribute::kErrorCode), std::move(value));
}

// --- classification ----------------------------------------------------------

Mapping ClassifyMapping(const MappingProbe& probe) {
  if (!probe.to_primary.valid() || !probe.to_alternate_ip.valid() ||
      !probe.to_alternate_port.valid()) {
    return Mapping::kUnknown;
  }
  const bool same_ip = probe.to_primary == probe.to_alternate_ip;
  const bool same_port = probe.to_alternate_ip == probe.to_alternate_port;
  if (same_ip) {
    // Different address AND different port still map to one port: nothing is
    // destination dependent. The X1==X2, X2!=X3 case (depends on port only) is not
    // in RFC 5780's taxonomy; it is bucketed with the strictest behaviour because
    // the peer still has to be told which port to aim at.
    return same_port ? Mapping::kEndpointIndependent : Mapping::kAddressAndPortDependent;
  }
  // Different destination IP already produced a different port.
  return same_port ? Mapping::kAddressDependent : Mapping::kAddressAndPortDependent;
}

Filtering ClassifyFiltering(const FilteringProbe& probe) {
  if (!probe.change_ip_probed) {
    return Filtering::kUnknown;
  }
  if (probe.change_ip_answered) {
    return Filtering::kEndpointIndependent;
  }
  if (!probe.change_port_probed) {
    return Filtering::kUnknown;
  }
  return probe.change_port_answered ? Filtering::kAddressDependent
                                    : Filtering::kAddressAndPortDependent;
}

// --- client ------------------------------------------------------------------

namespace {

/// One datagram as the receive callback saw it.
struct Inbox {
  Endpoint from;
  std::string payload;
};

}  // namespace

struct Client::Impl {
  /// One bound socket per address family, created on first use. All probes of the
  /// same family share it, which is what makes three destinations observe one
  /// mapping.
  struct Family {
    std::shared_ptr<Udp> socket;
    std::shared_ptr<Channel<Inbox>> inbox;
  };

  Result<std::shared_ptr<Family>> Open(int family);

  Loop* loop = nullptr;
  ClientOptions options;
  std::shared_ptr<Family> v4;
  std::shared_ptr<Family> v6;
};

Result<std::shared_ptr<Client::Impl::Family>> Client::Impl::Open(int family) {
  auto opened = std::make_shared<Family>();
  opened->inbox = std::make_shared<Channel<Inbox>>(64);

  int rc = 0;
  opened->socket = Udp::Create(loop, &rc);
  if (!opened->socket) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  rc = opened->socket->Bind(family == AF_INET6 ? Endpoint::AnyIpv6(0) : Endpoint::AnyIpv4(0));
  if (rc < 0) {
    return Error(rc);
  }

  std::weak_ptr<Channel<Inbox>> weak = opened->inbox;
  rc = opened->socket->RecvStart([weak](int status, const Endpoint& from, std::string_view data) {
    if (status != 0) {
      return;
    }
    auto inbox = weak.lock();
    if (!inbox) {
      return;
    }
    (void)inbox->TrySend(Inbox{from, std::string(data)});
  });
  if (rc < 0) {
    return Error(rc);
  }
  return opened;
}

Client::Client(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Client::~Client() = default;

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, ClientOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  if (options.attempts < 1) {
    options.attempts = 1;
  }
  if (options.timeout.count() <= 0) {
    options.timeout = std::chrono::milliseconds(1);
  }
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->options = options;
  return std::shared_ptr<Client>(new Client(std::move(impl)));
}

Loop* Client::loop() const noexcept { return impl_->loop; }

const ClientOptions& Client::options() const noexcept { return impl_->options; }

void Client::set_options(ClientOptions options) noexcept {
  if (options.attempts < 1) {
    options.attempts = 1;
  }
  if (options.timeout.count() <= 0) {
    options.timeout = std::chrono::milliseconds(1);
  }
  impl_->options = options;
}

Endpoint Client::local_endpoint() const {
  if (impl_->v4) {
    return impl_->v4->socket->Local();
  }
  if (impl_->v6) {
    return impl_->v6->socket->Local();
  }
  return Endpoint();
}

Udp* Client::socket(int family) const {
  if (family == AF_INET6) {
    return impl_->v6 ? impl_->v6->socket.get() : nullptr;
  }
  if (family == AF_INET) {
    return impl_->v4 ? impl_->v4->socket.get() : nullptr;
  }
  return nullptr;
}

Task<Result<Reply>> Client::ExchangeRto(const Endpoint& to, const Message& request,
                                         std::chrono::milliseconds rto, CancelToken token) {
  const int family = to.family() == AF_INET6 ? AF_INET6 : AF_INET;
  std::shared_ptr<Impl::Family>* slot = family == AF_INET6 ? &impl_->v6 : &impl_->v4;
  if (!*slot) {
    UVPP_TRY(opened, impl_->Open(family));
    *slot = std::move(*opened);
  }
  Impl::Family& transport = **slot;

  const std::string wire = request.Encode();
  const int sent = transport.socket->TrySend(to, wire);
  if (sent < 0) {
    co_return Error(sent);
  }

  Deadline deadline(impl_->loop, rto, token);
  for (;;) {
    Result<Inbox> datagram = co_await transport.inbox->Recv(deadline.Token());
    if (!datagram) {
      co_return Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
    }
    Result<Message> decoded = Message::Decode((*datagram).payload);
    if (!decoded) {
      continue;  // garbage: still waiting for ours
    }
    // The transaction id is the correlation, not the source address: a filtering
    // probe *expects* the answer to come from somewhere else.
    if ((*decoded).transaction() != request.transaction()) {
      continue;
    }
    if ((*decoded).type() == MessageType::kBindingRequest) {
      continue;  // someone else's request, not an answer
    }
    co_return Reply{(*datagram).from, std::move(*decoded)};
  }
}

Result<Udp*> Client::EnsureSocket(int family) {
  if (family != AF_INET && family != AF_INET6) {
    return Error(UV_EINVAL);
  }
  std::shared_ptr<Impl::Family>* slot = family == AF_INET6 ? &impl_->v6 : &impl_->v4;
  if (!*slot) {
    Result<std::shared_ptr<Impl::Family>> opened = impl_->Open(family);
    if (!opened) {
      return Error(opened.error());
    }
    *slot = std::move(*opened);
  }
  return (*slot)->socket.get();
}

Task<Result<Reply>> Client::Exchange(const Endpoint& to, const Message& request, CancelToken token) {
  if (!to.valid()) {
    co_return Error(UV_EINVAL);
  }
  Result<Reply> last = Error(UV_ETIMEDOUT);
  for (int attempt = 0; attempt < impl_->options.attempts; ++attempt) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    last = co_await ExchangeRto(to, request, impl_->options.timeout, token);
    if (last) {
      co_return last;
    }
    if (last.error() == UV_ECANCELED) {
      co_return last;
    }
  }
  co_return last;
}

Task<Result<FailoverReply>> Client::ExchangeAny(const std::vector<Endpoint>& servers,
                                               const Message& request, FailoverOptions options,
                                               CancelToken token) {
  if (servers.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (options.initial_rto.count() <= 0 || options.attempts_per_server <= 0 ||
      options.backoff < 1.0 || options.max_rto.count() <= 0) {
    co_return Error(UV_EINVAL);
  }

  int last_error = UV_ETIMEDOUT;
  for (std::size_t index = 0; index < servers.size(); ++index) {
    if (!servers[index].valid()) {
      last_error = UV_EINVAL;
      continue;
    }
    std::chrono::milliseconds rto = options.initial_rto;
    for (int attempt = 1; attempt <= options.attempts_per_server; ++attempt) {
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      Result<Reply> reply = co_await ExchangeRto(servers[index], request, rto, token);
      if (reply) {
        co_return FailoverReply{std::move(*reply), servers[index], index, attempt, rto};
      }
      last_error = reply.error();
      if (last_error == UV_ECANCELED) {
        co_return Error(last_error);
      }
      // 指数退避，夹到上限：主备切换前先把这一个服务器打到"确实不响"。
      const auto next = std::chrono::milliseconds(
          static_cast<long long>(static_cast<double>(rto.count()) * options.backoff));
      rto = next > options.max_rto ? options.max_rto : next;
    }
  }
  co_return Error(last_error);
}

Task<Result<RawDatagram>> Client::ReceiveRaw(int family, CancelToken token) {
  std::shared_ptr<Impl::Family>* slot = family == AF_INET6 ? &impl_->v6 : &impl_->v4;
  if (!*slot) {
    co_return Error(UV_ENOENT);
  }
  Result<Inbox> datagram = co_await (*slot)->inbox->Recv(token);
  if (!datagram) {
    // 收件箱只在 client 析构时关闭；那之前失败只可能是取消或 loop 停了。
    co_return Error(token.cancelled() ? UV_ECANCELED : UV_EOF);
  }
  RawDatagram out;
  out.from = (*datagram).from;
  out.payload = std::move((*datagram).payload);
  co_return out;
}

Task<Result<Endpoint>> Client::BindAt(const Endpoint& target, CancelToken token) {
  Message request(MessageType::kBindingRequest, NewTransaction());
  request.SetSoftware("uvpp-stun");
  UVPP_TRY(reply, co_await Exchange(target, request, std::move(token)));
  if ((*reply).message.type() == MessageType::kBindingError) {
    co_return Error(UV_EPROTO);
  }
  if (auto mapped = (*reply).message.xor_mapped_address(); mapped) {
    co_return *mapped;
  }
  if (auto mapped = (*reply).message.mapped_address(); mapped) {
    co_return *mapped;
  }
  co_return Error(UV_EPROTO);
}

Task<Result<Endpoint>> Client::Bind(const Server& server, CancelToken token) {
  const Endpoint& target = server.primary.valid() ? server.primary : server.alternate_ip;
  if (!target.valid()) {
    co_return Error(UV_EINVAL);
  }
  co_return co_await BindAt(target, std::move(token));
}

Task<Result<Behavior>> Client::Discover(const Server& server, CancelToken token) {
  if (!server.primary.valid()) {
    co_return Error(UV_EINVAL);
  }

  Behavior behavior;
  UVPP_TRY(reflexive, co_await BindAt(server.primary, token));
  behavior.reflexive = *reflexive;

  MappingProbe mapping;
  mapping.to_primary = *reflexive;
  if (server.alternate_ip.valid()) {
    Result<Endpoint> seen = co_await BindAt(server.alternate_ip, token);
    if (seen) {
      mapping.to_alternate_ip = *seen;
    } else if (seen.error() == UV_ECANCELED) {
      co_return Error(seen.error());
    }
  }
  if (server.alternate_port.valid()) {
    Result<Endpoint> seen = co_await BindAt(server.alternate_port, token);
    if (seen) {
      mapping.to_alternate_port = *seen;
    } else if (seen.error() == UV_ECANCELED) {
      co_return Error(seen.error());
    }
  }
  behavior.mapping = ClassifyMapping(mapping);

  if (server.alternate_ip.valid() && server.alternate_port.valid()) {
    FilteringProbe filtering;
    filtering.change_ip_probed = true;
    {
      Message request(MessageType::kBindingRequest, NewTransaction());
      request.SetChangeRequest(true, false);
      Result<Reply> reply = co_await Exchange(server.primary, request, token);
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      filtering.change_ip_answered = reply &&
                                     (*reply).message.type() == MessageType::kBindingSuccess &&
                                     (*reply).from != server.primary;
    }
    if (!filtering.change_ip_answered) {
      filtering.change_port_probed = true;
      Message request(MessageType::kBindingRequest, NewTransaction());
      request.SetChangeRequest(true, true);
      Result<Reply> reply = co_await Exchange(server.primary, request, token);
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      filtering.change_port_answered = reply &&
                                       (*reply).message.type() == MessageType::kBindingSuccess &&
                                       (*reply).from != server.primary;
    }
    behavior.filtering = ClassifyFiltering(filtering);
  }

  co_return behavior;
}

// --- responder ---------------------------------------------------------------

namespace {

Endpoint EndpointWithPort(const Endpoint& endpoint, std::uint16_t port) {
  if (!endpoint.valid()) {
    return Endpoint();
  }
  alignas(sockaddr_storage) unsigned char storage[sizeof(sockaddr_storage)] = {};
  std::memcpy(storage, endpoint.raw(), endpoint.length());
  if (endpoint.family() == AF_INET) {
    reinterpret_cast<sockaddr_in*>(storage)->sin_port = htons(port);
  } else if (endpoint.family() == AF_INET6) {
    reinterpret_cast<sockaddr_in6*>(storage)->sin6_port = htons(port);
  } else {
    return Endpoint();
  }
  Endpoint out;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(storage), endpoint.length(), &out) != 0) {
    return Endpoint();
  }
  return out;
}

}  // namespace

struct Responder::Impl : std::enable_shared_from_this<Responder::Impl> {
  struct Slot {
    std::shared_ptr<Udp> socket;
    Endpoint bound;
    Endpoint advertised;
  };

  struct DedupEntry {
    Endpoint to;
    std::string wire;
    int slot = 0;
    std::uint64_t expires_ns = 0;
  };

  struct SourceEntry {
    TokenBucket bucket;
    std::uint64_t last_used_ns = 0;
  };

  void OnDatagram(int index, const Endpoint& from, std::string_view data);

  Loop* loop = nullptr;
  ResponderSpec spec;
  ResponderOptions options;
  std::array<Slot, 4> slots;  // A:P1, A2:P1, A2:P2, A:P2
  std::optional<TokenBucket> global_bucket;
  std::unordered_map<std::string, SourceEntry> source_buckets;
  std::unordered_map<std::string, DedupEntry> dedup;
  std::atomic<std::size_t> requests{0};
  std::atomic<std::size_t> answered{0};
  std::atomic<std::size_t> malformed{0};
  std::atomic<std::size_t> rate_limited{0};
  std::atomic<std::size_t> unauthorized{0};
  std::atomic<std::size_t> answered_v4{0};
  std::atomic<std::size_t> answered_v6{0};
  bool closed = false;
};

void Responder::Impl::OnDatagram(int index, const Endpoint& from, std::string_view data) {
  if (closed) {
    return;
  }
  const std::uint64_t now = MonotonicNanos();

  // Entry-side admission control: a UDP listener is exposed to reflection and
  // flood traffic. Excess packets are dropped silently (no error amplification),
  // before any parsing or allocation.
  if (options.global_pps > 0.0) {
    if (!global_bucket.has_value()) {
      global_bucket.emplace(options.global_pps, std::max(1000.0, options.global_pps * 0.05), now);
    }
    if (!global_bucket->TryTake(1.0, now)) {
      rate_limited.fetch_add(1, std::memory_order_relaxed);
      return;
    }
  }
  if (options.per_source_pps > 0.0) {
    const std::string key = from.ToString();
    auto it = source_buckets.find(key);
    if (it == source_buckets.end()) {
      if (source_buckets.size() >= 4096) {
        for (auto bucket = source_buckets.begin(); bucket != source_buckets.end();) {
          if (now - bucket->second.last_used_ns > 10'000'000'000ULL) {
            bucket = source_buckets.erase(bucket);
          } else {
            ++bucket;
          }
        }
        if (source_buckets.size() >= 8192) {
          source_buckets.clear();
        }
      }
      it = source_buckets
               .emplace(key, SourceEntry{TokenBucket(options.per_source_pps, options.per_source_burst, now), now})
               .first;
    }
    it->second.last_used_ns = now;
    if (!it->second.bucket.TryTake(1.0, now)) {
      rate_limited.fetch_add(1, std::memory_order_relaxed);
      return;
    }
  }

  // MESSAGE-INTEGRITY admission (optional). Checked on the raw datagram, before
  // parsing/allocating: a request without a valid signature is dropped silently.
  std::optional<IntegrityAlgorithm> verified_algorithm;
  if (!options.integrity_secret.empty()) {
    Result<IntegrityAlgorithm> verified = VerifyIntegrity(data, options.integrity_secret);
    if (!verified) {
      unauthorized.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    verified_algorithm = *verified;
  }

  requests.fetch_add(1, std::memory_order_relaxed);

  Result<Message> decoded = Message::Decode(data);
  if (!decoded) {
    malformed.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const Message& request = *decoded;
  if (request.type() != MessageType::kBindingRequest) {
    return;  // an answer to something else: not ours to answer again
  }

  std::string dedup_key;
  if (options.dedup && options.cache_timeout_seconds > 0) {
    dedup_key = from.ToString();
    dedup_key.push_back('|');
    dedup_key.append(reinterpret_cast<const char*>(request.transaction().data()),
                     request.transaction().size());
    auto existing = dedup.find(dedup_key);
    if (existing != dedup.end()) {
      if (now < existing->second.expires_ns) {
        // Same transaction retransmitted inside the 5 s window: replay the exact
        // answer instead of re-encoding a new one (and count no extra work).
        if (existing->second.slot >= 0 && slots[existing->second.slot].socket) {
          const int rc = slots[existing->second.slot].socket->TrySend(existing->second.to,
                                                                      existing->second.wire);
          if (rc >= 0) {
            answered.fetch_add(1, std::memory_order_relaxed);
            if (existing->second.to.family() == AF_INET) {
              answered_v4.fetch_add(1, std::memory_order_relaxed);
            } else {
              answered_v6.fetch_add(1, std::memory_order_relaxed);
            }
          }
        }
        return;
      }
      dedup.erase(existing);
    }
  }

  // CHANGE-REQUEST picks the socket the answer must leave from - that is the whole
  // point of the attribute, and the only way a client can tell filtering aside.
  // Slot index encodes A/A2 and P1/P2 as two bits:
  //   0 = A:P1, 1 = A2:P1, 2 = A2:P2, 3 = A:P2
  int target = index;
  if (auto change = request.change_request(); change && change->any()) {
    bool alt_ip = (index == 1 || index == 2);
    bool alt_port = (index >= 2);
    if (change->change_ip) {
      alt_ip = !alt_ip;
    }
    if (change->change_port) {
      alt_port = !alt_port;
    }
    const int wanted = alt_ip ? (alt_port ? 2 : 1) : (alt_port ? 3 : 0);
    if (wanted >= 0 && wanted < 4 && slots[wanted].socket) {
      target = wanted;
    }
  }

  Message reply(MessageType::kBindingSuccess, request.transaction());
  reply.SetMappedAddress(from);
  reply.SetXorMappedAddress(from);
  reply.SetResponseOrigin(slots[target].advertised);
  // OTHER-ADDRESS advertises the opposite corner of the 2x2 relative to where the
  // request arrived; fall back to the first available alternate for older
  // three-socket setups.
  int other = -1;
  {
    const bool alt_ip = !(index == 1 || index == 2);
    const bool alt_port = !(index >= 2);
    const int wanted = alt_ip ? (alt_port ? 2 : 1) : (alt_port ? 3 : 0);
    if (slots[wanted].socket) {
      other = wanted;
    } else if (slots[2].socket && index != 2) {
      other = 2;
    } else if (slots[1].socket && index != 1) {
      other = 1;
    }
  }
  if (other >= 0) {
    reply.SetOtherAddress(slots[other].advertised);
  }
  if (!options.software.empty()) {
    reply.SetSoftware(options.software);
  }
  if (options.cache_timeout_seconds > 0) {
    reply.SetCacheTimeout(options.cache_timeout_seconds);
  }

  Endpoint to = from;
  if (auto port = request.response_port(); port) {
    to = WithPort(from, *port);
  }
  std::string wire;
  if (verified_algorithm) {
    Result<std::string> signed_wire =
        reply.EncodeWithIntegrity(IntegrityKey{options.integrity_secret, *verified_algorithm});
    if (!signed_wire) {
      return;
    }
    wire = std::move(*signed_wire);
  } else {
    wire = reply.Encode();
  }
  int rc = slots[target].socket->TrySend(to, wire);
  if (rc == UV_EAGAIN) {
    // The socket buffer is momentarily full: queue a copy instead of dropping the
    // answer (a dropped answer looks like packet loss to the client).
    rc = slots[target].socket->SendTo(to, wire);
  }
  if (rc >= 0) {
    answered.fetch_add(1, std::memory_order_relaxed);
    if (to.family() == AF_INET) {
      answered_v4.fetch_add(1, std::memory_order_relaxed);
    } else {
      answered_v6.fetch_add(1, std::memory_order_relaxed);
    }
    if (!dedup_key.empty()) {
      if (dedup.size() > 4096) {
        for (auto entry = dedup.begin(); entry != dedup.end();) {
          if (now >= entry->second.expires_ns) {
            entry = dedup.erase(entry);
          } else {
            ++entry;
          }
        }
        if (dedup.size() > 8192) {
          dedup.clear();
        }
      }
      dedup[std::move(dedup_key)] = DedupEntry{to, wire, target, now + 5'000'000'000ULL};
    }
  }
}

Responder::Responder(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Responder::~Responder() = default;

Result<std::shared_ptr<Responder>> Responder::Listen(Loop* loop, const ResponderSpec& spec,
                                                     ResponderOptions options) {
  if (loop == nullptr || !spec.primary.valid()) {
    return Error(UV_EINVAL);
  }
#if !defined(UVPP_HAS_TLS)
  if (!options.integrity_secret.empty()) {
    return Error(UV_ENOTSUP);  // HMAC needs OpenSSL
  }
#endif

  auto impl = std::make_shared<Impl>();
  impl->loop = loop;
  impl->options = std::move(options);

  const LocalEndpoint* wanted[4] = {&spec.primary, &spec.alternate_ip, &spec.alternate_port,
                                    &spec.primary_alternate_port};
  for (int i = 0; i < 4; ++i) {
    if (!wanted[i]->valid()) {
      continue;
    }
    int rc = 0;
    std::shared_ptr<Udp> socket = Udp::Create(loop, &rc);
    if (!socket) {
      return Error(rc != 0 ? rc : UV_ENOMEM);
    }
    rc = socket->Bind(wanted[i]->bind, options.reuse_addr ? UV_UDP_REUSEADDR : 0);
    if (rc < 0) {
      return Error(rc);
    }
    impl->slots[i].socket = std::move(socket);
    impl->slots[i].bound = impl->slots[i].socket->Local();
    impl->slots[i].advertised =
        wanted[i]->advertise.valid() ? wanted[i]->advertise : impl->slots[i].bound;
  }

  // Auto-complete the 2x2 with A:P2 when the caller supplied the classic three
  // coordinates (A:P1, A2:P1, A2:P2). Binding failure is non-fatal: the service
  // stays on the three-socket contract, where change-port-alone is honestly
  // ignored rather than faked.
  if (!impl->slots[3].socket && impl->slots[0].socket && impl->slots[2].socket) {
    const Endpoint derived = EndpointWithPort(impl->slots[0].bound, impl->slots[2].bound.port());
    if (derived.valid() && derived != impl->slots[0].bound) {
      int rc = 0;
      std::shared_ptr<Udp> socket = Udp::Create(loop, &rc);
      if (socket &&
          socket->Bind(derived, options.reuse_addr ? UV_UDP_REUSEADDR : 0) >= 0) {
        impl->slots[3].socket = std::move(socket);
        impl->slots[3].bound = impl->slots[3].socket->Local();
        impl->slots[3].advertised = impl->slots[3].bound;
      }
    }
  }

  // Every bind succeeded: now start receiving. Doing it after the loop keeps a
  // failed Listen from leaving a half-open service behind.
  for (int i = 0; i < 4; ++i) {
    if (!impl->slots[i].socket) {
      continue;
    }
    std::weak_ptr<Impl> weak = impl;
    const int rc = impl->slots[i].socket->RecvStart(
        [weak, i](int status, const Endpoint& from, std::string_view data) {
          if (status != 0) {
            return;
          }
          if (auto self = weak.lock()) {
            self->OnDatagram(i, from, data);
          }
        });
    if (rc < 0) {
      return Error(rc);
    }
  }

  impl->spec.primary.bind = impl->slots[0].bound;
  impl->spec.primary.advertise = impl->slots[0].advertised;
  if (impl->slots[1].socket) {
    impl->spec.alternate_ip.bind = impl->slots[1].bound;
    impl->spec.alternate_ip.advertise = impl->slots[1].advertised;
  }
  if (impl->slots[2].socket) {
    impl->spec.alternate_port.bind = impl->slots[2].bound;
    impl->spec.alternate_port.advertise = impl->slots[2].advertised;
  }
  if (impl->slots[3].socket) {
    impl->spec.primary_alternate_port.bind = impl->slots[3].bound;
    impl->spec.primary_alternate_port.advertise = impl->slots[3].advertised;
  }

  return std::shared_ptr<Responder>(new Responder(std::move(impl)));
}

void Responder::Close() noexcept {
  if (!impl_ || impl_->closed) {
    return;
  }
  impl_->closed = true;
  for (auto& slot : impl_->slots) {
    if (slot.socket) {
      slot.socket->RecvStop();
      slot.socket.reset();
    }
  }
}

const ResponderSpec& Responder::spec() const noexcept { return impl_->spec; }

std::size_t Responder::requests() const noexcept {
  return impl_->requests.load(std::memory_order_relaxed);
}

std::size_t Responder::answered() const noexcept {
  return impl_->answered.load(std::memory_order_relaxed);
}

std::size_t Responder::malformed() const noexcept {
  return impl_->malformed.load(std::memory_order_relaxed);
}

std::size_t Responder::rate_limited() const noexcept {
  return impl_->rate_limited.load(std::memory_order_relaxed);
}

std::size_t Responder::unauthorized() const noexcept {
  return impl_->unauthorized.load(std::memory_order_relaxed);
}

std::size_t Responder::answered_ipv4() const noexcept {
  return impl_->answered_v4.load(std::memory_order_relaxed);
}

std::size_t Responder::answered_ipv6() const noexcept {
  return impl_->answered_v6.load(std::memory_order_relaxed);
}

Loop* Responder::loop() const noexcept { return impl_->loop; }

}  // namespace stun
}  // namespace uvpp
