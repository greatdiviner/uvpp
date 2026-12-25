// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/ice.h>

#include "../core/detail/sha1_internal.h"

#include <uvpp/core/go.h>
#include <uvpp/platform/interface.h>
#include <uvpp/core/loop.h>
#include <uvpp/platform/random.h>
#include <uvpp/p2p/stun.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/udp.h>
#include <uvpp/core/util.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uv.h>

namespace uvpp {
namespace ice {
namespace {

// ICE-specific STUN attributes (RFC 8445 §16). Everything else the codec already
// knows about comes from stun.h; these four are what a check carries on top of a
// plain binding request.
constexpr std::uint16_t kAttrUsername = 0x0006;
constexpr std::uint16_t kAttrMessageIntegrity = 0x0008;
constexpr std::uint16_t kAttrPriority = 0x0024;
constexpr std::uint16_t kAttrUseCandidate = 0x0025;
constexpr std::uint16_t kAttrFingerprint = 0x8028;
constexpr std::uint16_t kAttrIceControlled = 0x8029;
constexpr std::uint16_t kAttrIceControlling = 0x802A;

constexpr std::uint32_t kFingerprintXor = 0x5354554Eu;

constexpr std::size_t kHeaderSize = 20;
constexpr std::size_t kIntegritySize = 20;
constexpr std::size_t kFingerprintAttrSize = 8;

std::uint16_t ReadU16(std::string_view bytes, std::size_t offset) {
  return static_cast<std::uint16_t>((static_cast<std::uint8_t>(bytes[offset]) << 8) |
                                    static_cast<std::uint8_t>(bytes[offset + 1]));
}

std::uint32_t ReadU32(std::string_view bytes, std::size_t offset) {
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset])) << 24) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 2])) << 8) |
         static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 3]));
}

std::uint64_t ReadU64(std::string_view bytes, std::size_t offset) {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value = (value << 8) | static_cast<std::uint8_t>(bytes[offset + static_cast<std::size_t>(i)]);
  }
  return value;
}

void AppendU16(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

void AppendU32(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24) & 0xFF));
  out.push_back(static_cast<char>((value >> 16) & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

std::string EncodeU32(std::uint32_t value) {
  std::string out;
  AppendU32(out, value);
  return out;
}

std::string EncodeU64(std::uint64_t value) {
  std::string out;
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<char>((value >> shift) & 0xFF));
  }
  return out;
}

std::span<const std::uint8_t> Bytes(std::string_view text) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()),
                                       text.size());
}

bool ConstantTimeEqual(const unsigned char* a, const unsigned char* b, std::size_t size) {
  unsigned char diff = 0;
  for (std::size_t i = 0; i < size; ++i) {
    diff = static_cast<unsigned char>(diff | (a[i] ^ b[i]));
  }
  return diff == 0;
}

/// Patches the message length field (header bytes 2..3, big endian).
void PatchLength(std::string& wire, std::size_t attribute_bytes) {
  wire[2] = static_cast<char>((attribute_bytes >> 8) & 0xFF);
  wire[3] = static_cast<char>(attribute_bytes & 0xFF);
}

std::array<std::uint8_t, stun::kTransactionIdSize> RandomTransaction() {
  std::array<std::uint8_t, stun::kTransactionIdSize> id{};
  std::uint64_t first = 0;
  std::uint64_t second = 0;
  RandomUInt64(&first);
  RandomUInt64(&second);
  for (int i = 0; i < 8; ++i) {
    id[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((first >> (56 - i * 8)) & 0xFF);
  }
  for (int i = 0; i < 4; ++i) {
    id[static_cast<std::size_t>(8 + i)] = static_cast<std::uint8_t>((second >> (56 - i * 8)) & 0xFF);
  }
  return id;
}

std::string RandomHex(std::size_t bytes) {
  std::vector<std::uint8_t> raw(bytes, 0);
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < bytes; i += 8) {
    RandomUInt64(&value);
    for (std::size_t j = 0; j < 8 && i + j < bytes; ++j) {
      raw[i + j] = static_cast<std::uint8_t>((value >> (j * 8)) & 0xFF);
    }
  }
  std::string out;
  HexEncode(&out, raw);
  return out;
}

/// A STUN message plus the integrity/fingerprint tail RFC 5389 §15.4-15.5 defines.
///
/// Neither attribute can be produced by `stun::Message::Encode()` alone: both are
/// computed over the *encoded* message with the length field already counting the
/// attribute being computed, so they are appended here, after encoding:
///
///   1. MESSAGE-INTEGRITY: HMAC-SHA1 over the message up to (not including) the MI
///      attribute, with the length field set as if MI were present.
///   2. FINGERPRINT: CRC-32 XOR 0x5354554E over the message up to (not including)
///      FP, with the length field set as if FP were present.
std::string EncodeProtected(const stun::Message& message, std::string_view password,
                            bool with_integrity) {
  std::string wire = message.Encode();
  const std::size_t attributes = wire.size() - kHeaderSize;

  if (!with_integrity) {
    PatchLength(wire, attributes + kFingerprintAttrSize);
    const std::uint32_t crc = Crc32(Bytes(wire)) ^ kFingerprintXor;
    AppendU16(wire, kAttrFingerprint);
    AppendU16(wire, 4);
    AppendU32(wire, crc);
    return wire;
  }

  PatchLength(wire, attributes + 4 + kIntegritySize);
  unsigned char mac[20];
  ::uvpp::detail::HmacSha1(password, wire, mac);

  std::string out = wire;
  AppendU16(out, kAttrMessageIntegrity);
  AppendU16(out, static_cast<std::uint16_t>(kIntegritySize));
  out.append(reinterpret_cast<const char*>(mac), kIntegritySize);

  PatchLength(out, attributes + 4 + kIntegritySize + kFingerprintAttrSize);
  const std::uint32_t crc = Crc32(Bytes(out)) ^ kFingerprintXor;
  AppendU16(out, kAttrFingerprint);
  AppendU16(out, 4);
  AppendU32(out, crc);
  return out;
}

struct Scan {
  bool well_formed = true;
  std::size_t integrity = std::string::npos;
  std::size_t fingerprint = std::string::npos;
};

/// Walks the attribute list once, remembering where MI and FP are. Opening the
/// message with `stun::Message::Decode` is not enough: verifying either attribute
/// needs its byte offset, because both hashes cover a prefix of the wire.
Scan ScanAttributes(std::string_view wire) {
  Scan scan;
  std::size_t offset = kHeaderSize;
  while (offset + 4 <= wire.size()) {
    const std::uint16_t type = ReadU16(wire, offset);
    const std::uint16_t length = ReadU16(wire, offset + 2);
    if (offset + 4 + length > wire.size()) {
      scan.well_formed = false;
      return scan;
    }
    if (type == kAttrMessageIntegrity) {
      scan.integrity = offset;
    } else if (type == kAttrFingerprint) {
      scan.fingerprint = offset;
    }
    offset += 4 + ((static_cast<std::size_t>(length) + 3) & ~std::size_t(3));
  }
  return scan;
}

/// FINGERPRINT first (cheap, and it catches truncation), then MESSAGE-INTEGRITY.
bool VerifyProtected(std::string_view wire, std::string_view password, bool require_integrity) {
  if (wire.size() < kHeaderSize) {
    return false;
  }
  const Scan scan = ScanAttributes(wire);
  if (!scan.well_formed) {
    return false;
  }

  if (scan.fingerprint != std::string::npos) {
    if (scan.fingerprint + 4 + 4 > wire.size()) {
      return false;
    }
    std::string prefix(wire.substr(0, scan.fingerprint));
    PatchLength(prefix, (scan.fingerprint - kHeaderSize) + kFingerprintAttrSize);
    const std::uint32_t expected = Crc32(Bytes(prefix)) ^ kFingerprintXor;
    if (ReadU32(wire, scan.fingerprint + 4) != expected) {
      return false;
    }
  }

  if (scan.integrity == std::string::npos) {
    return !require_integrity;
  }
  if (ReadU16(wire, scan.integrity + 2) != kIntegritySize ||
      scan.integrity + 4 + kIntegritySize > wire.size()) {
    return false;
  }
  std::string prefix(wire.substr(0, scan.integrity));
  PatchLength(prefix, (scan.integrity - kHeaderSize) + 4 + kIntegritySize);
  unsigned char mac[20];
  ::uvpp::detail::HmacSha1(password, prefix, mac);
  return ConstantTimeEqual(mac,
                           reinterpret_cast<const unsigned char*>(wire.data() + scan.integrity + 4),
                           kIntegritySize);
}

bool LooksLikeStun(std::string_view data) {
  if (data.size() < kHeaderSize) {
    return false;
  }
  if ((static_cast<std::uint8_t>(data[0]) & 0xC0) != 0) {
    return false;
  }
  if (ReadU32(data, 4) != stun::kMagicCookie) {
    return false;
  }
  const std::size_t length = ReadU16(data, 2);
  return kHeaderSize + length <= data.size();
}

/// Same address, same port. `Endpoint::operator==` is not enough here in spirit:
/// a candidate pair is about a transport address, so both parts must match.
bool SameAddress(const Endpoint& a, const Endpoint& b) { return a.valid() && b.valid() && a == b; }

/// The same endpoint with a different port - candidates share the socket's port
/// but carry the interface's address, so they cannot come from `Endpoint` alone.
Endpoint WithPort(const Endpoint& endpoint, unsigned short port) {
  Endpoint out;
  if (!endpoint.valid()) {
    return out;
  }
  sockaddr_storage storage{};
  std::memcpy(&storage, endpoint.raw(), endpoint.length());
  if (storage.ss_family == AF_INET) {
    reinterpret_cast<sockaddr_in*>(&storage)->sin_port = htons(port);
  } else if (storage.ss_family == AF_INET6) {
    reinterpret_cast<sockaddr_in6*>(&storage)->sin6_port = htons(port);
  } else {
    return out;
  }
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&storage), endpoint.length(), &out) !=
      0) {
    return Endpoint();
  }
  return out;
}

/// 0.0.0.0 / :: - the socket listens on every interface, so every interface address
/// is a candidate. A socket bound to one address has exactly one.
bool IsWildcard(const Endpoint& endpoint) {
  if (!endpoint.valid()) {
    return false;
  }
  if (endpoint.family() == AF_INET) {
    return reinterpret_cast<const sockaddr_in*>(endpoint.raw())->sin_addr.s_addr == INADDR_ANY;
  }
  if (endpoint.family() == AF_INET6) {
    return IN6_IS_ADDR_UNSPECIFIED(
        &reinterpret_cast<const sockaddr_in6*>(endpoint.raw())->sin6_addr);
  }
  return false;
}

struct Reply {
  Endpoint from;
  stun::Message message;
};

struct Pair {
  Candidate local;
  Candidate remote;
  std::uint64_t priority = 0;
  double score = 0.0;
  bool relay = false;
};

double CandidateTypeCost(CandidateType type) noexcept {
  switch (type) {
    case CandidateType::kHost: return 0.0;
    case CandidateType::kServerReflexive: return 1.0;
    case CandidateType::kPeerReflexive: return 2.0;
    case CandidateType::kRelay: return 10.0;
  }
  return 10.0;
}

}  // namespace

bool IsRelayPair(const Candidate& local, const Candidate& remote) noexcept {
  return local.type == CandidateType::kRelay || remote.type == CandidateType::kRelay;
}

double PairScore(const SelectionPolicy& policy, const Candidate& local,
                 const Candidate& remote) noexcept {
  double score =
      (CandidateTypeCost(local.type) + CandidateTypeCost(remote.type)) * policy.cost_weight;
  if (policy.quality) {
    const PathQuality quality = policy.quality(local, remote);
    if (quality.known) {
      const double rtt = quality.rtt_ms > 0.0 ? quality.rtt_ms : 0.0;
      const double loss = std::clamp(quality.loss_rate, 0.0, 1.0);
      score += rtt * policy.rtt_weight + loss * 1000.0 * policy.loss_weight;
    }
  }
  return score;
}

const char* ToString(CandidateType type) noexcept {
  switch (type) {
    case CandidateType::kHost: return "host";
    case CandidateType::kServerReflexive: return "srflx";
    case CandidateType::kPeerReflexive: return "prflx";
    case CandidateType::kRelay: return "relay";
  }
  return "unknown";
}

std::uint32_t TypePreference(CandidateType type) noexcept {
  switch (type) {
    case CandidateType::kHost: return 126;
    case CandidateType::kPeerReflexive: return 110;
    case CandidateType::kServerReflexive: return 100;
    case CandidateType::kRelay: return 0;
  }
  return 0;
}

std::uint32_t CandidatePriority(CandidateType type, std::uint32_t local_preference,
                                std::uint32_t component) noexcept {
  const std::uint32_t type_preference = TypePreference(type) & 0xFFu;
  const std::uint32_t local = local_preference & 0xFFFFu;
  const std::uint32_t clamped = (component == 0 ? 1u : std::min<std::uint32_t>(component, 256u));
  return (type_preference << 24) | (local << 8) | (256u - clamped);
}

RelayAllocator::~RelayAllocator() = default;

// 数据面默认实现：只有"收集候选"能力的分配器什么都不用写。
// 用 UV_ENOTSUP 而不是 UV_ENOENT，是因为调用方要能区分"这条路不存在"与"这个实现不支持它"。
Task<Result<void>> RelayAllocator::SendViaRelay(const Endpoint& peer, std::string_view data,
                                               CancelToken token) {
  (void)peer;
  (void)data;
  (void)token;
  co_return Error(UV_ENOTSUP);
}

int RelayAllocator::TrySendViaRelay(const Endpoint& peer, std::string_view data) {
  (void)peer;
  (void)data;
  return UV_ENOTSUP;
}

Task<Result<Packet>> RelayAllocator::ReceiveViaRelay(CancelToken token) {
  (void)token;
  co_return Error(UV_ENOTSUP);
}

std::string Foundation(const Candidate& candidate) {
  // FNV-1a: tiny, deterministic, and good enough that collisions do not happen by
  // accident. The foundation only has to group candidates that would produce the
  // same check - it is not a hash of the address alone, because a srflx candidate
  // gathered from a different server is a different check.
  std::uint32_t hash = 2166136261u;
  auto mix = [&hash](const void* data, std::size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
      hash ^= bytes[i];
      hash *= 16777619u;
    }
  };
  const std::uint8_t type = static_cast<std::uint8_t>(candidate.type);
  mix(&type, 1);
  const std::uint32_t component = candidate.component;
  mix(&component, sizeof component);
  if (candidate.base.valid()) {
    mix(candidate.base.raw(), candidate.base.length());
  }
  if (candidate.related.valid()) {
    mix(candidate.related.raw(), candidate.related.length());
  }

  static const char kHex[] = "0123456789abcdef";
  std::string out(8, '0');
  for (int i = 0; i < 8; ++i) {
    out[static_cast<std::size_t>(i)] = kHex[(hash >> (28 - i * 4)) & 0xF];
  }
  return out;
}

std::uint64_t PairPriority(Role local_role, std::uint32_t local_priority,
                           std::uint32_t remote_priority) noexcept {
  const std::uint64_t g = local_role == Role::kControlling ? local_priority : remote_priority;
  const std::uint64_t d = local_role == Role::kControlling ? remote_priority : local_priority;
  const std::uint64_t low = std::min(g, d);
  const std::uint64_t high = std::max(g, d);
  return (low << 32) + (high << 1) + (g > d ? 1ull : 0ull);
}

struct Agent::Impl : std::enable_shared_from_this<Impl> {
  static constexpr std::size_t kNpos = std::string::npos;

  struct Pending {
    std::shared_ptr<Channel<Reply>> channel;
    std::string password;  ///< empty: the transaction is not protected (STUN gathering)
  };

  Loop* loop = nullptr;
  AgentOptions options;
  std::shared_ptr<Udp> socket;
  Endpoint bound;

  std::vector<Candidate> local;
  std::vector<Candidate> remote;

  Role role = Role::kControlling;
  std::uint64_t tiebreaker = 0;

  std::map<std::array<std::uint8_t, stun::kTransactionIdSize>, Pending> pending;
  std::shared_ptr<Channel<Packet>> incoming;
  std::shared_ptr<Channel<SelectedPair>> nominated;

  std::optional<SelectedPair> selected;
  bool connected = false;
  bool closed = false;
  /// False once `Disconnect()` closed the data queue; `Select()` opens a new one so
  /// a re-connect after a consent failure is not permanently deaf.
  bool incoming_alive = true;

  CancelSource closed_source;
  CancelSource consent_source;
  bool consent_started = false;
  int consent_strikes = 0;

  Stats stats;
  /// `BuildPairs` 是 const，但跳过计数得累加，所以 mutable。
  mutable std::uint64_t relay_skipped = 0;

  /// 中继分配器（裸指针：`GatherRelay` 的契约是"分配器必须比 agent 活得久"）。
  RelayAllocator* relay = nullptr;
  /// 中继数据面是否可用。拿到 UV_ENOTSUP 之前都当可用，否则第一次 BuildPairs
  /// 就会把所有 relay 对判死——那正好是"实现其实支持、只是还没试过"的情况。
  bool relay_data = true;
  bool relay_reader_started = false;

  /// 失败过的对：key = 本地 foundation + "|" + 对端 foundation，值 = 失败轮数。
  /// RFC 8445 §6.1.4：判死的对不再重试，否则一次 Connect 会在同一条死路上耗光预算。
  std::map<std::string, int> pair_failures;

  /// Trickle：远端候选增量通知与"对端候选已结束"标记。
  Event remote_event;
  bool remote_complete = false;
  bool local_complete_signaled = false;

  int Start();
  void OnDatagram(int status, const Endpoint& from, std::string_view data);
  void HandleStun(const Endpoint& from, std::string_view data);
  void HandleRequest(const Endpoint& from, const stun::Message& message, std::string_view raw);
  void HandleResponse(const Endpoint& from, const stun::Message& message, std::string_view raw);

  std::string Username() const { return options.remote_ufrag + ":" + options.local_ufrag; }
  std::string UsernameForReceive() const {
    return options.local_ufrag + ":" + options.remote_ufrag;
  }

  Candidate LocalCandidateFor(const Endpoint& peer) const;
  void EnsureRemoteCandidate(const Endpoint& from, std::uint32_t priority);
  std::uint32_t SelectionPriority(CandidateType type, std::uint32_t local_preference,
                                  std::uint32_t component,
                                  std::uint32_t fallback) const;
  std::string SelectionFoundation(const Candidate& candidate,
                                  std::string fallback) const;
  void AnnounceLocalCandidate(const Candidate& candidate);
  void NotifyRemoteUpdate();
  bool HasRelayPairForPolicy() const;
  std::vector<Pair> BuildPairs() const;
  SelectedPair Select(const Pair& pair);
  void Disconnect();
  void Close();
  void StartConsent();

  stun::Message BuildCheck(const Candidate& local_candidate, bool use_candidate) const;

  // The coroutine half. Static members rather than free functions because `Impl`
  // is a private nested type: friendship would have to be declared for every one
  // of them, and a helper that is only reachable from here belongs here.
  static Task<Result<stun::Message>> DoTransaction(std::shared_ptr<Impl> impl,
                                                   const Candidate* local, Endpoint to,
                                                   std::string wire,
                                                   stun::TransactionId transaction,
                                                   std::string password, int attempts,
                                                   std::chrono::milliseconds rto,
                                                   CancelToken token);
  static Task<void> RelayReader(std::shared_ptr<Impl> impl, CancelToken token);
  static Task<Result<SelectedPair>> ConnectControlling(std::shared_ptr<Impl> impl,
                                                       CancelToken token);
  static Task<Result<SelectedPair>> ConnectControlled(std::shared_ptr<Impl> impl,
                                                      CancelToken token);
  static Task<Result<std::size_t>> GatherReflexiveCandidates(std::shared_ptr<Impl> impl,
                                                             std::vector<Endpoint> servers,
                                                             CancelToken token);
  static Task<Result<SelectedPair>> Connect(std::shared_ptr<Impl> impl, CancelToken token);
  static Task<void> ConsentLoop(std::shared_ptr<Impl> impl, CancelToken token);
};

int Agent::Impl::Start() {
  int error = 0;
  socket = Udp::Create(loop, &error);
  if (!socket) {
    return error != 0 ? error : UV_ENOMEM;
  }
  int rc = socket->Bind(options.bind);
  if (rc != 0) {
    socket->Close();
    socket.reset();
    return rc;
  }
  bound = socket->Local();

  std::weak_ptr<Impl> weak = weak_from_this();
  rc = socket->RecvStart([weak](int status, const Endpoint& from, std::string_view data) {
    auto self = weak.lock();
    if (!self) {
      return;
    }
    self->OnDatagram(status, from, data);
  });
  if (rc != 0) {
    socket->Close();
    socket.reset();
    return rc;
  }
  return 0;
}

void Agent::Impl::OnDatagram(int status, const Endpoint& from, std::string_view data) {
  if (closed) {
    return;
  }
  if (status < 0) {
    return;
  }
  if (LooksLikeStun(data)) {
    HandleStun(from, data);
    return;
  }
  // Data is only forwarded on the validated path. Anything else is either a stray
  // datagram or an attempt to bypass the check, and both are dropped the same way.
  if (connected && selected.has_value() && SameAddress(from, selected->remote.address)) {
    auto sent = incoming->TrySend(Packet{from, std::string(data)});
    if (sent) {
      ++stats.data_received;
      if (selected->local.type == CandidateType::kRelay) {
        ++stats.relay_data_received;
      }
    } else {
      ++stats.data_dropped;
    }
    return;
  }
  ++stats.data_dropped;
}

void Agent::Impl::HandleStun(const Endpoint& from, std::string_view data) {
  auto decoded = stun::Message::Decode(data);
  if (!decoded) {
    ++stats.malformed;
    return;
  }
  switch (decoded->type()) {
    case stun::MessageType::kBindingRequest:
      HandleRequest(from, *decoded, data);
      return;
    case stun::MessageType::kBindingSuccess:
    case stun::MessageType::kBindingError:
      HandleResponse(from, *decoded, data);
      return;
  }
  ++stats.malformed;
}

void Agent::Impl::HandleRequest(const Endpoint& from, const stun::Message& message,
                                std::string_view raw) {
  ++stats.checks_received;

  auto user = message.raw(static_cast<stun::Attribute>(kAttrUsername));
  if (!user.has_value() || *user != UsernameForReceive()) {
    ++stats.rejected;
    return;
  }
  if (!VerifyProtected(raw, options.local_password, true)) {
    ++stats.rejected;
    return;
  }

  // Role conflict (RFC 8445 §7.3.1.1): both sides think they are the same role.
  // The tiebreaker decides, and the larger one keeps controlling.
  if (auto attr = message.raw(static_cast<stun::Attribute>(kAttrIceControlling));
      attr.has_value() && attr->size() == 8) {
    if (role == Role::kControlling) {
      const std::uint64_t theirs = ReadU64(*attr, 0);
      if (theirs >= tiebreaker) {
        role = Role::kControlled;
        ++stats.role_conflicts;
      }
    }
  } else if (auto attr = message.raw(static_cast<stun::Attribute>(kAttrIceControlled));
             attr.has_value() && attr->size() == 8) {
    if (role == Role::kControlled) {
      const std::uint64_t theirs = ReadU64(*attr, 0);
      if (tiebreaker > theirs) {
        role = Role::kControlling;
        ++stats.role_conflicts;
      }
    }
  }

  std::uint32_t priority = 0;
  if (auto attr = message.raw(static_cast<stun::Attribute>(kAttrPriority));
      attr.has_value() && attr->size() == 4) {
    priority = ReadU32(*attr, 0);
  }
  EnsureRemoteCandidate(from, priority);

  stun::Message ok(stun::MessageType::kBindingSuccess, message.transaction());
  ok.SetXorMappedAddress(from);
  const std::string wire = EncodeProtected(ok, options.local_password, true);
  if (socket->SendTo(from, wire) == 0) {
    ++stats.requests_answered;
  }

  // The controlled agent learns the path from the nomination, not from its own
  // checks: a USE-CANDIDATE request is the peer saying "use this one".
  // Lite 与 controlled 一样"只认提名"：它永远不发检查，通路是靠对端的 USE-CANDIDATE
  // 学到的。少了这一条，Lite agent 会老实回答每一个检查、却永远选不出一条通路。
  const bool answers_nomination = role == Role::kControlled || role == Role::kLite;
  if (answers_nomination &&
      message.raw(static_cast<stun::Attribute>(kAttrUseCandidate)).has_value()) {
    Pair pair;
    pair.local = LocalCandidateFor(from);
    pair.remote.address = from;  // EnsureRemoteCandidate() above guaranteed a match
    for (const Candidate& candidate : remote) {
      if (SameAddress(candidate.address, from)) {
        pair.remote = candidate;
        break;
      }
    }
    pair.priority = PairPriority(role, pair.local.priority, pair.remote.priority);
    if (!selected.has_value()) {
      const SelectedPair chosen = Select(pair);
#if UVPP_HAS_METRICS
      if (options.metrics != nullptr) {
        if (options.metrics->hole_punch_pairs_succeeded != nullptr) {
          options.metrics->hole_punch_pairs_succeeded->Inc();
        }
        if (options.metrics->hole_punch_relay_fallbacks != nullptr &&
            (pair.local.type == CandidateType::kRelay ||
             pair.remote.type == CandidateType::kRelay)) {
          options.metrics->hole_punch_relay_fallbacks->Inc();
        }
      }
      metrics::EmitCounter(options.metric_sink.get(), "holepunch.pairs.succeeded", 1.0,
                           "tag=p2p_peer,transport=p2p", "count");
      if (pair.local.type == CandidateType::kRelay || pair.remote.type == CandidateType::kRelay) {
        metrics::EmitCounter(options.metric_sink.get(), "holepunch.relay.fallbacks", 1.0,
                             "tag=p2p_peer,transport=p2p", "count");
      }
#endif
      auto sent = nominated->TrySend(chosen);
      (void)sent;
    }
  }
}

void Agent::Impl::HandleResponse(const Endpoint& from, const stun::Message& message,
                                std::string_view raw) {
  auto it = pending.find(message.transaction());
  if (it == pending.end()) {
    return;  // a reply to a transaction that already timed out: not an error
  }
  if (!it->second.password.empty() && !VerifyProtected(raw, it->second.password, true)) {
    ++stats.rejected;
    return;
  }
  auto channel = it->second.channel;
  auto sent = channel->TrySend(Reply{from, message});
  (void)sent;
}

Candidate Agent::Impl::LocalCandidateFor(const Endpoint& peer) const {
  if (local.empty()) {
    Candidate fallback;
    fallback.address = bound;
    fallback.base = bound;
    return fallback;
  }
  InterfaceList interfaces;
  if (interfaces.Refresh() == 0) {
    if (const InterfaceAddress* chosen = interfaces.FindFor(peer)) {
      for (const Candidate& candidate : local) {
        if (SameAddress(candidate.address, WithPort(chosen->address, candidate.address.port()))) {
          return candidate;
        }
      }
    }
  }
  for (const Candidate& candidate : local) {
    if (candidate.type == CandidateType::kHost) {
      return candidate;
    }
  }
  return local.front();
}

void Agent::Impl::EnsureRemoteCandidate(const Endpoint& from, std::uint32_t priority) {
  for (const Candidate& candidate : remote) {
    if (SameAddress(candidate.address, from)) {
      return;
    }
  }
  Candidate candidate;
  candidate.type = CandidateType::kPeerReflexive;
  candidate.address = from;
  candidate.base = from;
  candidate.component = 1;
  candidate.priority =
      priority != 0 ? priority : CandidatePriority(CandidateType::kPeerReflexive, 65535);
  candidate.foundation = Foundation(candidate);
  remote.push_back(candidate);
  ++stats.peer_reflexive;
  NotifyRemoteUpdate();
}

std::uint32_t Agent::Impl::SelectionPriority(CandidateType type, std::uint32_t local_preference,
                                             std::uint32_t component,
                                             std::uint32_t fallback) const {
  if (options.selection.priority) {
    const std::uint32_t custom = options.selection.priority(type, local_preference, component);
    if (custom != 0) return custom;
  }
  return fallback;
}

std::string Agent::Impl::SelectionFoundation(const Candidate& candidate,
                                             std::string fallback) const {
  if (options.selection.foundation) {
    std::string custom = options.selection.foundation(candidate);
    if (!custom.empty()) return custom;
  }
  return fallback;
}

void Agent::Impl::AnnounceLocalCandidate(const Candidate& candidate) {
  if (options.on_local_candidate) {
    options.on_local_candidate(candidate);
  }
}

void Agent::Impl::NotifyRemoteUpdate() { remote_event.Set(); }

bool Agent::Impl::HasRelayPairForPolicy() const {
  for (const Candidate& l : local) {
    if (l.type == CandidateType::kRelay && (relay == nullptr || !relay_data)) {
      continue;
    }
    for (const Candidate& r : remote) {
      if (l.address.family() != r.address.family()) continue;
      if (l.component != r.component) continue;
      if (IsRelayPair(l, r)) return true;
    }
  }
  return false;
}

std::vector<Pair> Agent::Impl::BuildPairs() const {
  std::vector<Pair> pairs;
  for (const Candidate& l : local) {
    if (l.type == CandidateType::kRelay && (relay == nullptr || !relay_data)) {
      // relay 候选只能从分配自己的五元组上打：没有分配器、或分配器没有数据面时，
      // 明确记账跳过，而不是让每个 relay 对都白等一轮超时。
      ++relay_skipped;
      continue;
    }
    for (const Candidate& r : remote) {
      if (l.address.family() != r.address.family()) {
        continue;
      }
      if (l.component != r.component) {
        continue;
      }
      const bool relay_pair = IsRelayPair(l, r);
      if (relay_pair && !options.selection.allow_relay) {
        continue;
      }
      Pair pair;
      pair.local = l;
      pair.remote = r;
      pair.priority = PairPriority(role, l.priority, r.priority);
      pair.score = PairScore(options.selection, l, r);
      pair.relay = relay_pair;
      pairs.push_back(std::move(pair));
    }
  }
  const SelectionPolicy& policy = options.selection;
  std::sort(pairs.begin(), pairs.end(), [&policy](const Pair& a, const Pair& b) {
    if (policy.prefer_direct && policy.relay_fallback && a.relay != b.relay) {
      return !a.relay;
    }
    if (a.score != b.score) return a.score < b.score;
    if (a.priority != b.priority) return a.priority > b.priority;
    if (a.local.foundation != b.local.foundation) return a.local.foundation < b.local.foundation;
    if (a.remote.foundation != b.remote.foundation) return a.remote.foundation < b.remote.foundation;
    const std::string la = a.local.address.ToString();
    const std::string lb = b.local.address.ToString();
    if (la != lb) return la < lb;
    return a.remote.address.ToString() < b.remote.address.ToString();
  });
  return pairs;
}

SelectedPair Agent::Impl::Select(const Pair& pair) {
  SelectedPair chosen;
  chosen.local = pair.local;
  chosen.remote = pair.remote;
  chosen.role = role;
  chosen.priority = pair.priority;
  chosen.consented = true;
  selected = chosen;
  connected = true;
  if (!incoming_alive) {
    incoming = std::make_shared<Channel<Packet>>(options.data_queue);
    incoming_alive = true;
  }
  return chosen;
}

void Agent::Impl::Disconnect() {
  if (!connected) {
    return;
  }
  connected = false;
  selected.reset();
  // A parked Receive() wakes with UV_EOF: "the path you were reading from is gone"
  // is the one thing the caller must not be able to miss.
  incoming->Close();
  incoming_alive = false;
}

void Agent::Impl::Close() {
  if (closed) {
    return;
  }
  closed = true;
  consent_source.Cancel();
  closed_source.Cancel();
  if (socket) {
    socket->RecvStop();
    socket->Close();
  }
  for (auto& entry : pending) {
    entry.second.channel->Close();
  }
  pending.clear();
  nominated->Close();
  incoming->Close();
  remote_event.Set();
}

stun::Message Agent::Impl::BuildCheck(const Candidate& local_candidate, bool use_candidate) const {
  stun::Message message(stun::MessageType::kBindingRequest, RandomTransaction());
  message.SetRawAttribute(kAttrUsername, Username());
  message.SetRawAttribute(kAttrPriority, EncodeU32(local_candidate.priority));
  if (role == Role::kControlling) {
    message.SetRawAttribute(kAttrIceControlling, EncodeU64(tiebreaker));
  } else {
    message.SetRawAttribute(kAttrIceControlled, EncodeU64(tiebreaker));
  }
  if (use_candidate) {
    message.SetRawAttribute(kAttrUseCandidate, std::string());
  }
  return message;
}

Task<Result<stun::Message>> Agent::Impl::DoTransaction(std::shared_ptr<Impl> impl,
                                                       const Candidate* local, Endpoint to,
                                                       std::string wire,
                                                       stun::TransactionId transaction,
                                                       std::string password, int attempts,
                                                       std::chrono::milliseconds rto,
                                                       CancelToken token) {
  auto channel = std::make_shared<Channel<Reply>>(1);
  Pending entry;
  entry.channel = channel;
  entry.password = std::move(password);
  impl->pending[transaction] = entry;
  // Erased on every exit path: a transaction that timed out must not keep a
  // channel alive for a reply that will never be looked at again.
  auto cleanup = MakeDefer([impl, transaction]() { impl->pending.erase(transaction); });

  std::chrono::milliseconds wait = rto;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    int rc = 0;
    if (local != nullptr && local->type == CandidateType::kRelay) {
      // 检查必须从分配自己的五元组上发出，否则服务器看到的源地址与它分配的映射
      // 不一致，检查会静默失败（服务器直接丢包）。
      if (impl->relay == nullptr) {
        co_return Error(UV_ENOTSUP);
      }
      auto sent = co_await impl->relay->SendViaRelay(to, wire, token);
      rc = sent ? 0 : sent.error();
      if (rc == 0) {
        ++impl->stats.relay_checks;
      }
    } else {
      rc = impl->socket->SendTo(to, wire);
    }
    if (rc != 0) {
      co_return Error(rc);
    }
    ++impl->stats.checks_sent;
#if UVPP_HAS_METRICS
    if (impl->options.metrics != nullptr &&
        impl->options.metrics->hole_punch_stun_requests != nullptr) {
      impl->options.metrics->hole_punch_stun_requests->Inc();
    }
    metrics::EmitCounter(impl->options.metric_sink.get(), "holepunch.stun.requests", 1.0,
                         "tag=p2p_peer,transport=p2p", "count");
#endif

    Deadline deadline(impl->loop, wait, token);
    auto reply = co_await channel->Recv(deadline.Token());
    if (reply) {
      co_return reply->message;
    }
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (!deadline.expired() && !IsError(reply, UV_ECANCELED)) {
      co_return Error(reply.error());
    }
    // Timed out: RFC 8445 §14 doubles RTO, capped so a dead peer costs seconds,
    // not minutes.
    wait = std::min<std::chrono::milliseconds>(wait * 2, std::chrono::milliseconds(3000));
  }
  co_return Error(UV_ETIMEDOUT);
}

Task<Result<SelectedPair>> Agent::Impl::ConnectControlling(std::shared_ptr<Impl> impl,
                                                          CancelToken token) {
  // 本次 Connect 已经尝试过的对（key = 本地 foundation + "|" + 对端 foundation）。
  // Trickle 会在检查过程中不断把新候选并入 pairs，attempted 保证每条对只打一轮。
  std::set<std::string> attempted;

  // Two pacing limits, both needed: `ta` spaces two adjacent checks, the rate cap
  // bounds a whole sweep. A list of a hundred pairs would otherwise be a burst.
  std::chrono::milliseconds gap = impl->options.ta;
  if (impl->options.max_checks_per_second > 0) {
    const auto rate_gap = std::chrono::milliseconds(1000 / impl->options.max_checks_per_second);
    if (rate_gap > gap) {
      gap = rate_gap;
    }
  }

  for (;;) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (impl->closed) {
      co_return Error(UV_EBADF);
    }

    std::vector<Pair> pairs = impl->BuildPairs();
    const Pair* next = nullptr;
    std::string next_key;
    for (const Pair& candidate : pairs) {
      const std::string key =
          candidate.local.foundation + "|" + candidate.remote.foundation;
      if (attempted.count(key) != 0) continue;
      // A pair that already failed `max_pair_failures` sweeps is dead: retrying it in
      // every Connect() only spends the budget that a live pair needs.
      if (impl->options.max_pair_failures > 0) {
        const auto seen = impl->pair_failures.find(key);
        if (seen != impl->pair_failures.end() &&
            seen->second >= impl->options.max_pair_failures) {
          continue;
        }
      }
      next = &candidate;
      next_key = key;
      break;
    }

    if (next == nullptr) {
      const bool policy_blocked_relay =
          !impl->options.selection.allow_relay && impl->HasRelayPairForPolicy();
      if (pairs.empty()) {
        // Trickle: 远端候选还没到齐时，Controlling 等待增量通知，而不是立刻报空表。
        if (impl->options.trickle && !impl->remote_complete) {
          impl->remote_event.Reset();
          if (!impl->remote_complete) {
            auto waited = co_await impl->remote_event.Wait(token);
            if (!waited) {
              if (token.cancelled()) co_return Error(UV_ECANCELED);
              if (impl->closed) co_return Error(UV_EBADF);
              co_return Error(waited.error());
            }
            continue;
          }
        }
        if (policy_blocked_relay) co_return Error(UV_EHOSTUNREACH);
        co_return Error(UV_ENOENT);
      }
      if (impl->options.trickle && !impl->remote_complete) {
        impl->remote_event.Reset();
        if (!impl->remote_complete) {
          auto waited = co_await impl->remote_event.Wait(token);
          if (!waited) {
            if (token.cancelled()) co_return Error(UV_ECANCELED);
            if (impl->closed) co_return Error(UV_EBADF);
            co_return Error(waited.error());
          }
          continue;
        }
      }
      if (policy_blocked_relay) co_return Error(UV_EHOSTUNREACH);
      co_return Error(UV_ETIMEDOUT);
    }

    // Copy the pair: a Trickle update can rebuild the vector while we are parked in
    // a transaction, and the check must keep using the pair it started with.
    const Pair pair = *next;
    const std::string key = next_key;
    attempted.insert(key);

    // Ta pacing: a candidate list must not turn into a burst that a NAT reads as
    // an attack (RFC 8445 §6.1.4).
    co_await SleepFor(gap, token);
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }

    stun::Message check = impl->BuildCheck(pair.local, false);
    const stun::TransactionId transaction = check.transaction();
    std::string wire = EncodeProtected(check, impl->options.remote_password, true);
    const auto check_started = std::chrono::steady_clock::now();
    auto reply = co_await DoTransaction(impl, &pair.local, pair.remote.address, wire, transaction,
                                       impl->options.remote_password, impl->options.attempts,
                                       impl->options.rto, token);
    const double check_ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - check_started)
                                .count();
    if (!reply) {
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      if (reply.error() == UV_ENOTSUP && pair.local.type == CandidateType::kRelay) {
        // 分配器没有数据面：把中继整个关掉并记账，剩下的 relay 对全部跳过。
        ++impl->relay_skipped;
        impl->relay_data = false;
        continue;
      }
      ++impl->stats.checks_failed;
      ++impl->pair_failures[key];
#if UVPP_HAS_METRICS
      if (impl->options.metrics != nullptr) {
        if (impl->options.metrics->hole_punch_pairs_failed != nullptr) {
          impl->options.metrics->hole_punch_pairs_failed->Inc();
        }
        if (impl->options.metrics->hole_punch_check_ms != nullptr) {
          impl->options.metrics->hole_punch_check_ms->Observe(check_ms);
        }
      }
      metrics::EmitCounter(impl->options.metric_sink.get(), "holepunch.pairs.failed", 1.0,
                           "tag=p2p_peer,transport=p2p", "count");
      metrics::EmitHistogram(impl->options.metric_sink.get(), "holepunch.check_ms", check_ms,
                             "tag=p2p_peer,transport=p2p", "ms");
#endif
      continue;
    }
    ++impl->stats.checks_succeeded;

    // Where the peer saw us. A different address than the pair predicted means the
    // path works but the candidate was not the one we assumed - RFC 8445
    // §7.2.5.3.1 turns that into a peer-reflexive candidate rather than a failure.
    auto mapped = reply->xor_mapped_address();
    if (mapped.has_value() && !SameAddress(*mapped, pair.remote.address)) {
      ++impl->stats.peer_reflexive;
    }

    if (impl->role == Role::kControlling) {
      stun::Message nomination = impl->BuildCheck(pair.local, true);
      const stun::TransactionId nom_transaction = nomination.transaction();
      std::string nom_wire = EncodeProtected(nomination, impl->options.remote_password, true);
      auto nom_reply =
          co_await DoTransaction(impl, &pair.local, pair.remote.address, nom_wire,
                                 nom_transaction, impl->options.remote_password,
                                 impl->options.attempts, impl->options.rto, token);
      if (!nom_reply) {
        if (token.cancelled()) {
          co_return Error(UV_ECANCELED);
        }
        ++impl->stats.checks_failed;
        ++impl->pair_failures[key];
#if UVPP_HAS_METRICS
        if (impl->options.metrics != nullptr) {
          if (impl->options.metrics->hole_punch_pairs_failed != nullptr) {
            impl->options.metrics->hole_punch_pairs_failed->Inc();
          }
          if (impl->options.metrics->hole_punch_check_ms != nullptr) {
            impl->options.metrics->hole_punch_check_ms->Observe(
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - check_started)
                    .count());
          }
        }
        const double nom_check_ms = std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - check_started)
                                        .count();
        metrics::EmitCounter(impl->options.metric_sink.get(), "holepunch.pairs.failed", 1.0,
                             "tag=p2p_peer,transport=p2p", "count");
        metrics::EmitHistogram(impl->options.metric_sink.get(), "holepunch.check_ms", nom_check_ms,
                               "tag=p2p_peer,transport=p2p", "ms");
#endif
        continue;
      }
    }

    const SelectedPair chosen = impl->Select(pair);
    impl->StartConsent();
#if UVPP_HAS_METRICS
    if (impl->options.metrics != nullptr) {
      if (impl->options.metrics->hole_punch_pairs_succeeded != nullptr) {
        impl->options.metrics->hole_punch_pairs_succeeded->Inc();
      }
      if (impl->options.metrics->hole_punch_check_ms != nullptr) {
        impl->options.metrics->hole_punch_check_ms->Observe(check_ms);
      }
      if (impl->options.metrics->hole_punch_relay_fallbacks != nullptr &&
          (pair.local.type == CandidateType::kRelay ||
           pair.remote.type == CandidateType::kRelay)) {
        impl->options.metrics->hole_punch_relay_fallbacks->Inc();
      }
    }
    metrics::EmitCounter(impl->options.metric_sink.get(), "holepunch.pairs.succeeded", 1.0,
                         "tag=p2p_peer,transport=p2p", "count");
    metrics::EmitHistogram(impl->options.metric_sink.get(), "holepunch.check_ms", check_ms,
                           "tag=p2p_peer,transport=p2p", "ms");
    if (pair.local.type == CandidateType::kRelay || pair.remote.type == CandidateType::kRelay) {
      metrics::EmitCounter(impl->options.metric_sink.get(), "holepunch.relay.fallbacks", 1.0,
                           "tag=p2p_peer,transport=p2p", "count");
    }
#endif
    co_return chosen;
  }
}

Task<Result<SelectedPair>> Agent::Impl::ConnectControlled(std::shared_ptr<Impl> impl,
                                                         CancelToken token) {
  if (impl->selected.has_value()) {
    co_return *impl->selected;
  }
  auto nominated = co_await impl->nominated->Recv(token);
  if (!nominated) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    co_return Error(nominated.error());
  }
  impl->StartConsent();
  co_return *nominated;
}

Task<void> Agent::Impl::ConsentLoop(std::shared_ptr<Impl> impl, CancelToken token) {
  const std::chrono::milliseconds interval = impl->options.consent_interval;
  while (!token.cancelled()) {
    co_await SleepFor(interval, token);
    if (token.cancelled() || impl->closed) {
      co_return;
    }
    if (!impl->selected.has_value()) {
      co_return;
    }
    const SelectedPair current = *impl->selected;

    stun::Message check = impl->BuildCheck(current.local, false);
    const stun::TransactionId transaction = check.transaction();
    std::string wire = EncodeProtected(check, impl->options.remote_password, true);
    auto reply = co_await DoTransaction(impl, &current.local, current.remote.address, wire,
                                       transaction, impl->options.remote_password, 2,
                                       impl->options.rto, token);
    if (token.cancelled() || impl->closed) {
      co_return;
    }
    ++impl->stats.consent_checks;
    if (reply) {
      impl->consent_strikes = 0;
      if (impl->selected.has_value()) {
        impl->selected->consented = true;
      }
      continue;
    }
    // Three strikes, not one: a single lost datagram is normal on a mobile path,
    // three in a row with retransmission means the path is gone.
    if (++impl->consent_strikes >= 3) {
      ++impl->stats.consent_failures;
      impl->Disconnect();
      co_return;
    }
  }
}

void Agent::Impl::StartConsent() {
  if (consent_started || options.consent_interval.count() <= 0 || closed) {
    return;
  }
  consent_started = true;
  UVPP_GO(loop, ConsentLoop(shared_from_this(), consent_source.Token()));
}

Agent::Agent(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Agent::~Agent() = default;

Result<std::shared_ptr<Agent>> Agent::Create(Loop* loop, AgentOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  if (!options.bind.valid()) {
    return Error(UV_EINVAL);
  }

  auto impl = std::make_shared<Impl>();
  impl->loop = loop;
  impl->role = options.role;
  impl->options = std::move(options);
  impl->incoming = std::make_shared<Channel<Packet>>(impl->options.data_queue);
  impl->nominated = std::make_shared<Channel<SelectedPair>>(1);
  impl->closed_source = CancelSource(loop);
  impl->consent_source = CancelSource::Derived(impl->closed_source.Token(), loop);

  if (impl->options.local_ufrag.empty()) {
    impl->options.local_ufrag = RandomHex(4);
  }
  if (impl->options.local_password.empty()) {
    impl->options.local_password = RandomHex(12);
  }
  RandomUInt64(&impl->tiebreaker);

  const int rc = impl->Start();
  if (rc != 0) {
    return Error(rc);
  }
  return std::shared_ptr<Agent>(new Agent(std::move(impl)));
}

Result<void> Agent::Restart() {
  if (impl_->closed) {
    return Error(UV_EBADF);
  }
  if (impl_->options.remote_ufrag.empty()) {
    // 没有对端凭证就没有"会话"可重启：调用方还没开始过一轮协商。
    return Error(UV_EINVAL);
  }

  // 1. 停掉旧的 consent 循环（它握着旧通路的地址），换一条新的子上下文。
  impl_->consent_source.Cancel();
  impl_->consent_source = CancelSource::Derived(impl_->closed_source.Token(), impl_->loop);
  impl_->consent_started = false;
  impl_->consent_strikes = 0;

  // 2. 丢掉已选通路。Disconnect() 关掉数据队列，下一轮 Select() 会重新开一个。
  impl_->Disconnect();
  impl_->selected.reset();
  impl_->connected = false;

  // 3. 换一套本地凭证。旧凭证下的检查必须全部作废——这正是 restart 的意义。
  impl_->options.local_ufrag = RandomHex(4);
  impl_->options.local_password = RandomHex(12);

  // 4. 重新收集本地候选：host 全清，relay 候选**保留**（重新分配只会浪费一个配额，
  //    而且中继地址与本地端口无关，restart 之后它照样能用）。
  std::vector<Candidate> kept;
  for (const Candidate& candidate : impl_->local) {
    if (candidate.type == CandidateType::kRelay) {
      kept.push_back(candidate);
    }
  }
  impl_->local = std::move(kept);

  // 5. 失败计数清零：对端可能换了地址，判死的对要重新给一次机会。
  impl_->pair_failures.clear();
  impl_->remote_complete = false;
  impl_->local_complete_signaled = false;
  impl_->remote_event.Reset();

  // 对端候选**保留**：restart 换的是我们这一侧的凭证与端口，对端的地址没有变。
  const auto gathered = GatherHostCandidates();
  if (!gathered) {
    return Error(gathered.error());
  }
  return Result<void>{};
}

Loop* Agent::loop() const noexcept { return impl_->loop; }

const AgentOptions& Agent::options() const noexcept { return impl_->options; }

const std::string& Agent::local_ufrag() const noexcept { return impl_->options.local_ufrag; }

const std::string& Agent::local_password() const noexcept { return impl_->options.local_password; }

Result<std::size_t> Agent::GatherHostCandidates() {
  if (impl_->closed) {
    return Error(UV_EBADF);
  }
  const int family = impl_->bound.family();
  const unsigned short port = impl_->bound.port();
  InterfaceList interfaces;
  const int rc = interfaces.Refresh();
  if (rc != 0) {
    return Error(rc);
  }

  // A socket pinned to one address cannot send from the others, so gathering them
  // would produce candidates that only ever fail their checks.
  const bool wildcard = IsWildcard(impl_->bound);
  std::size_t added = 0;
  std::uint32_t ordinal = 0;
  for (const InterfaceAddress& entry : interfaces.entries()) {
    if (entry.family() != family) {
      continue;
    }
    if (entry.internal && !impl_->options.include_loopback) {
      continue;
    }
    const Endpoint address = WithPort(entry.address, port);
    if (!address.valid()) {
      continue;
    }
    if (!wildcard && !SameAddress(address, impl_->bound)) {
      continue;
    }
    bool duplicate = false;
    for (const Candidate& candidate : impl_->local) {
      if (SameAddress(candidate.address, address)) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      ++ordinal;
      continue;
    }
    Candidate candidate;
    candidate.type = CandidateType::kHost;
    candidate.address = address;
    candidate.base = address;
    candidate.component = 1;
    // Local preference: higher for the interfaces earlier in the OS list, which is
    // the only ordering hint the platform gives without a full route lookup.
    const std::uint32_t local_preference = 65535u - std::min(ordinal, 4095u);
    candidate.priority = impl_->SelectionPriority(
        CandidateType::kHost, local_preference, candidate.component,
        CandidatePriority(CandidateType::kHost, local_preference, candidate.component));
    candidate.foundation =
        impl_->SelectionFoundation(candidate, Foundation(candidate));
    impl_->local.push_back(std::move(candidate));
    impl_->AnnounceLocalCandidate(impl_->local.back());
    ++added;
    ++ordinal;
  }
  return added;
}

Task<Result<std::size_t>> Agent::Impl::GatherReflexiveCandidates(std::shared_ptr<Impl> impl,
                                                                std::vector<Endpoint> servers,
                                                                CancelToken token) {
  if (impl->closed) {
    co_return Error(UV_EBADF);
  }
  std::size_t added = 0;
  for (const Endpoint& server : servers) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (!server.valid()) {
      continue;
    }
    stun::Message request(stun::MessageType::kBindingRequest, RandomTransaction());
    const stun::TransactionId transaction = request.transaction();
    // A public STUN server knows no credentials, so no MESSAGE-INTEGRITY; the
    // fingerprint still catches a truncated or misdirected reply.
    std::string wire = EncodeProtected(request, std::string_view(), false);
    auto reply = co_await DoTransaction(impl, nullptr, server, wire, transaction, std::string(),
                                       2, impl->options.rto, token);
    if (!reply) {
      if (token.cancelled()) {
        co_return Error(UV_ECANCELED);
      }
      continue;
    }
    Endpoint mapped;
    auto xored = reply->xor_mapped_address();
    if (xored) {
      mapped = *xored;
    } else {
      auto plain = reply->mapped_address();
      if (plain) {
        mapped = *plain;
      }
    }
    if (!mapped.valid()) {
      continue;
    }

    Candidate candidate;
    candidate.type = CandidateType::kServerReflexive;
    candidate.address = mapped;
    const Candidate local = impl->LocalCandidateFor(server);
    candidate.base = local.address;
    candidate.related = local.address;
    candidate.component = 1;
    const std::uint32_t local_preference =
        65535u - std::min<std::uint32_t>(
                      static_cast<std::uint32_t>(impl->local.size()), 4095u);
    candidate.priority = impl->SelectionPriority(
        CandidateType::kServerReflexive, local_preference, candidate.component,
        CandidatePriority(CandidateType::kServerReflexive, local_preference,
                          candidate.component));
    candidate.foundation = impl->SelectionFoundation(candidate, Foundation(candidate));

    bool duplicate = false;
    for (const Candidate& existing : impl->local) {
      if (SameAddress(existing.address, candidate.address)) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      continue;
    }
    impl->local.push_back(std::move(candidate));
    impl->AnnounceLocalCandidate(impl->local.back());
    ++added;
  }
  co_return added;
}

Task<Result<std::size_t>> Agent::GatherReflexive(const std::vector<Endpoint>& servers,
                                                 CancelToken token) {
  auto impl = impl_;
  std::vector<Endpoint> copy = servers;
  co_return co_await Impl::GatherReflexiveCandidates(std::move(impl), std::move(copy), token);
}

Task<Result<Candidate>> Agent::GatherRelay(RelayAllocator& allocator, CancelToken token) {
  auto impl = impl_;
  if (impl->closed) {
    co_return Error(UV_EBADF);
  }
  Result<Candidate> candidate = co_await allocator.AllocateRelay(token);
  if (!candidate) {
    co_return Error(candidate.error());
  }
  if (!candidate->valid()) {
    co_return Error(UV_EINVAL);
  }
  candidate->type = CandidateType::kRelay;
  if (candidate->component == 0) {
    candidate->component = 1;
  }
  candidate->priority = impl->SelectionPriority(
      CandidateType::kRelay, 0, candidate->component,
      candidate->priority != 0
          ? candidate->priority
          : CandidatePriority(CandidateType::kRelay, 0, candidate->component));
  candidate->foundation = impl->SelectionFoundation(
      *candidate, candidate->foundation.empty() ? Foundation(*candidate)
                                                : candidate->foundation);
  for (const Candidate& existing : impl->local) {
    if (SameAddress(existing.address, candidate->address)) {
      co_return *candidate;  // 已经收过同一个中继地址
    }
  }
  Candidate stored = *candidate;
  impl->local.push_back(std::move(stored));
  impl->AnnounceLocalCandidate(impl->local.back());

  // 数据面接线：从这里开始，凡"本地是 relay 候选"的对都走分配器自己的五元组。
  // 读取协程与 socket 的收包回调喂的是同一个分派函数，所以 STUN 应答、迟到应答、
  // 业务数据三条路径只有一份逻辑。
  impl->relay = &allocator;
  if (!impl->relay_reader_started) {
    impl->relay_reader_started = true;
    UVPP_GO(impl->loop, Impl::RelayReader(impl, impl->closed_source.Token()));
  }
  co_return *candidate;
}

Task<void> Agent::Impl::RelayReader(std::shared_ptr<Impl> impl, CancelToken token) {
  while (!token.cancelled() && !impl->closed) {
    if (impl->relay == nullptr) {
      co_return;
    }
    auto packet = co_await impl->relay->ReceiveViaRelay(token);
    if (!packet) {
      if (packet.error() == UV_ENOTSUP) {
        // 只有收集能力的分配器：把中继数据面整个关掉，让 BuildPairs 去记账。
        impl->relay_data = false;
        co_return;
      }
      if (token.cancelled() || impl->closed || packet.error() == UV_EOF ||
          packet.error() == UV_ECANCELED) {
        co_return;
      }
      // 一次读错误不等于这条路没了（收件箱瞬时忙）；歇一拍再试，避免空转。
      co_await SleepFor(std::chrono::milliseconds(10), token);
      continue;
    }
    if (impl->closed) {
      co_return;
    }
    impl->OnDatagram(0, packet->from, packet->data);
  }
}

bool Agent::relay_ready() const noexcept {
  return impl_->relay != nullptr && impl_->relay_data;
}

const std::vector<Candidate>& Agent::local_candidates() const noexcept { return impl_->local; }

Endpoint Agent::local_endpoint() const { return impl_->bound; }

void Agent::SetRemoteCredentials(std::string ufrag, std::string password) {
  impl_->options.remote_ufrag = std::move(ufrag);
  impl_->options.remote_password = std::move(password);
}

Result<void> Agent::AddRemoteCandidate(Candidate candidate) {
  if (impl_->closed) {
    return Error(UV_EBADF);
  }
  if (!candidate.address.valid()) {
    return Error(UV_EINVAL);
  }
  if (candidate.address.family() != impl_->bound.family()) {
    return Error(UV_EINVAL);
  }
  if (candidate.component == 0) {
    return Error(UV_EINVAL);
  }
  const std::uint32_t local_preference =
      65535u - std::min<std::uint32_t>(
                    static_cast<std::uint32_t>(impl_->remote.size()), 4095u);
  if (candidate.priority == 0) {
    candidate.priority = impl_->SelectionPriority(
        candidate.type, local_preference, candidate.component,
        CandidatePriority(candidate.type, local_preference, candidate.component));
  }
  if (candidate.foundation.empty()) {
    candidate.foundation =
        impl_->SelectionFoundation(candidate, Foundation(candidate));
  }
  for (const Candidate& existing : impl_->remote) {
    if (SameAddress(existing.address, candidate.address)) {
      return Error(UV_EEXIST);
    }
  }
  impl_->remote.push_back(std::move(candidate));
  impl_->NotifyRemoteUpdate();
  return Result<void>{};
}

void Agent::SetRemoteCandidates(std::vector<Candidate> candidates) {
  impl_->remote.clear();
  for (Candidate& candidate : candidates) {
    auto added = AddRemoteCandidate(std::move(candidate));
    (void)added;
  }
  impl_->NotifyRemoteUpdate();
}

const std::vector<Candidate>& Agent::remote_candidates() const noexcept { return impl_->remote; }

std::vector<CandidatePair> Agent::candidate_pairs() const {
  std::vector<CandidatePair> out;
  for (const Pair& pair : impl_->BuildPairs()) {
    CandidatePair view;
    view.local = pair.local;
    view.remote = pair.remote;
    view.priority = pair.priority;
    view.score = pair.score;
    view.relay = pair.relay;
    out.push_back(std::move(view));
  }
  return out;
}

void Agent::SignalEndOfLocalCandidates() {
  if (impl_->closed || impl_->local_complete_signaled) return;
  impl_->local_complete_signaled = true;
  if (impl_->options.on_local_candidates_complete) {
    impl_->options.on_local_candidates_complete();
  }
}

void Agent::SignalEndOfRemoteCandidates() {
  impl_->remote_complete = true;
  impl_->NotifyRemoteUpdate();
}

bool Agent::remote_candidates_complete() const noexcept { return impl_->remote_complete; }

Task<Result<SelectedPair>> Agent::Impl::Connect(std::shared_ptr<Impl> impl, CancelToken token) {
  if (impl->closed) {
    co_return Error(UV_EBADF);
  }
  if (impl->options.remote_ufrag.empty() || impl->options.remote_password.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (impl->remote.empty() && !impl->options.trickle) {
    co_return Error(UV_ENOENT);
  }
  if (impl->role == Role::kControlling) {
    co_return co_await ConnectControlling(std::move(impl), token);
  }
  co_return co_await ConnectControlled(std::move(impl), token);
}

Task<Result<SelectedPair>> Agent::Connect(CancelToken token) {
  auto impl = impl_;
  co_return co_await Impl::Connect(std::move(impl), token);
}

std::optional<SelectedPair> Agent::selected_pair() const { return impl_->selected; }

bool Agent::connected() const noexcept { return impl_->connected; }

Role Agent::role() const noexcept { return impl_->role; }

int Agent::Send(std::string_view data) {
  if (impl_->closed) {
    return UV_EBADF;
  }
  if (!impl_->connected || !impl_->selected.has_value()) {
    return UV_ENOTCONN;
  }
  const SelectedPair& current = *impl_->selected;
  if (current.local.type == CandidateType::kRelay) {
    if (impl_->relay == nullptr) {
      return UV_ENOTSUP;
    }
    // 通路选定后 permission 已经在检查阶段建立好，所以这里是同步发送
    // （`Agent::Send()` 没有协程上下文，也不该为一个已经就绪的通路去等）。
    const int relayed = impl_->relay->TrySendViaRelay(current.remote.address, data);
    if (relayed == 0) {
      ++impl_->stats.data_sent;
      ++impl_->stats.relay_data_sent;
    }
    return relayed;
  }
  const int rc = impl_->socket->SendTo(current.remote.address, data);
  if (rc == 0) {
    ++impl_->stats.data_sent;
  }
  return rc;
}

Task<Result<Packet>> Agent::Receive(CancelToken token) {
  auto impl = impl_;
  co_return co_await impl->incoming->Recv(token);
}

void Agent::Close() { impl_->Close(); }

const Stats& Agent::stats() const noexcept {
  impl_->stats.relay_pairs_skipped = impl_->relay_skipped;
  return impl_->stats;
}

}  // namespace ice
}  // namespace uvpp
