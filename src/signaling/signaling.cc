// uvpp - signaling: wire format, sessions, server, client.
//
// SPDX-License-Identifier: MIT
#include <uvpp/signaling/signaling.h>

#include <uvpp/core/cancel.h>
#include <uvpp/core/clock.h>
#include <uvpp/core/codec.h>
#include <uvpp/core/coro_io.h>
#include <uvpp/transport/dialer.h>
#include <uvpp/core/go.h>
#include <uvpp/platform/random.h>
#include <uvpp/transport/stream_server.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/core/util.h>
#include <uvpp/transport/tcp_stream.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <limits>
#include <set>
#include <thread>
#include <tuple>

#if defined(UVPP_HAS_CRYPTO)
#include <openssl/evp.h>
#include <openssl/hmac.h>
#endif

namespace uvpp {
namespace signaling {
namespace {

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

void PutU32(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24) & 0xff));
  out.push_back(static_cast<char>((value >> 16) & 0xff));
  out.push_back(static_cast<char>((value >> 8) & 0xff));
  out.push_back(static_cast<char>(value & 0xff));
}

std::uint32_t GetU32(std::string_view in) {
  return (static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[0])) << 24) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[2])) << 8) |
         static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[3]));
}

/// seq 对比必须按「环形空间」比：u32 会回绕，`a > b` 在回绕点上是错的。
/// 差值的符号位就是答案（两个 seq 的差距永远远小于 2^31）。
bool SeqAfter(std::uint32_t a, std::uint32_t b) {
  return static_cast<std::int32_t>(a - b) > 0;
}

std::uint32_t NowMs() {
  return static_cast<std::uint32_t>(uvpp::MonotonicNanos() / 1'000'000ull);
}

std::int64_t NowUnix() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

/// TLV 数字字段：缺省给 fallback，但**格式坏了要报错**。
/// `Map::GetUint(tag, fallback)` 会把「格式坏了」也吞成 fallback，解码侧
/// 用它会悄悄接受畸形报文，所以这里显式区分两种情况。
Result<std::uint64_t> UintField(const tlv::Map& map, std::uint32_t tag, std::uint64_t fallback) {
  auto value = map.GetUint(tag);
  if (value) {
    return *value;
  }
  if (IsError(value, UV_ENOENT)) {
    return fallback;
  }
  return Error(value.error());
}

std::string StringField(const tlv::Map& map, std::uint32_t tag, std::string fallback = {}) {
  auto value = map.GetBytes(tag);
  if (!value) {
    return fallback;
  }
  return std::string(*value);
}

std::vector<std::string> ListField(const tlv::Map& map, std::uint32_t tag) {
  std::vector<std::string> out;
  for (const tlv::Field& field : map.fields()) {
    if (field.tag == tag) {
      out.emplace_back(field.value);
    }
  }
  return out;
}

std::uint8_t CapsBits(const Caps& caps) {
  std::uint8_t bits = 0;
  if (caps.fec) {
    bits |= 0x01;
  }
  if (caps.push) {
    bits |= 0x02;
  }
  return bits;
}

Caps CapsFromBits(std::uint64_t bits) {
  Caps caps;
  caps.fec = (bits & 0x01) != 0;
  caps.push = (bits & 0x02) != 0;
  return caps;
}

/// 3.55：把扩展能力编码成 `kCapsTlv` 的嵌套 TLV body；未知 `extra` 原样追加。
std::string EncodeCapsTlv(const Caps& caps) {
  std::string body;
  tlv::Writer writer(&body);
  writer.WriteUint(caps_tags::kFec, caps.fec ? 1 : 0);
  writer.WriteUint(caps_tags::kPush, caps.push ? 1 : 0);
  writer.WriteUint(caps_tags::kQuic, caps.quic ? 1 : 0);
  writer.WriteUint(caps_tags::kMetrics, caps.metrics ? 1 : 0);
  if (!caps.extra.empty()) {
    // extra 是一串合法 TLV 字段；逐字段校验后原样写入，不能塞进畸形字节。
    tlv::Reader reader(caps.extra);
    tlv::Field field;
    for (;;) {
      auto more = reader.Next(&field);
      if (!more) {
        break;  // 畸形 extra 不往线上写；正常路径永远进不来
      }
      if (!*more) {
        break;
      }
      writer.WriteRaw(field.raw);
    }
  }
  return body;
}

/// 解出 `kCapsTlv` 的子字段：已知项覆盖 legacy 位图，未知项按原字节收进 `extra`。
Result<void> DecodeCapsTlv(const tlv::Map& map, Caps* caps) {
  auto sub = map.GetBytes(tags::kCapsTlv);
  if (IsError(sub, UV_ENOENT)) {
    return Result<void>();
  }
  if (!sub) {
    return Error(sub.error());
  }
  auto inner = tlv::Map::Parse(*sub, tlv::Limits{}, /*allow_repeated=*/true);
  if (!inner) {
    return Error(inner.error());
  }
  for (const tlv::Field& field : inner->fields()) {
    switch (field.tag) {
      case caps_tags::kFec:
      case caps_tags::kPush:
      case caps_tags::kQuic:
      case caps_tags::kMetrics: {
        auto one = tlv::Map::Parse(field.raw);
        if (!one) {
          return Error(UV_EPROTO);
        }
        auto value = one->GetUint(field.tag);
        if (!value) {
          return Error(UV_EPROTO);
        }
        const bool on = *value != 0;
        if (field.tag == caps_tags::kFec) {
          caps->fec = on;
        } else if (field.tag == caps_tags::kPush) {
          caps->push = on;
        } else if (field.tag == caps_tags::kQuic) {
          caps->quic = on;
        } else {
          caps->metrics = on;
        }
        break;
      }
      default:
        caps->extra.append(field.raw.data(), field.raw.size());
        break;
    }
  }
  return Result<void>();
}

void WriteCapsFields(tlv::Writer* writer, const Caps& caps, bool include_block_bytes,
                     bool include_zero_max_p2p) {
  writer->WriteUint(tags::kCaps, CapsBits(caps));
  if (include_zero_max_p2p || caps.max_p2p != 0) {
    writer->WriteUint(tags::kMaxP2p, caps.max_p2p);
  }
  if (include_block_bytes) {
    writer->WriteUint(tags::kBlockBytes, caps.block_bytes);
  }
  if (caps.fec || caps.push || caps.quic || caps.metrics || !caps.extra.empty()) {
    writer->WriteBytes(tags::kCapsTlv, EncodeCapsTlv(caps));
  }
}

Caps IntersectCaps(const Caps& client, const Caps& server) {
  Caps out = server;
  out.fec = client.fec && server.fec;
  out.push = client.push && server.push;
  out.quic = client.quic && server.quic;
  out.metrics = client.metrics && server.metrics;
  if (client.max_p2p != 0 && (out.max_p2p == 0 || client.max_p2p < out.max_p2p)) {
    out.max_p2p = client.max_p2p;
  }
  // 业务自定义子字段无法解释，协商结果只保留服务端自己的声明。
  return out;
}

void WriteEndpointList(tlv::Writer* writer, std::uint32_t tag,
                       const std::vector<Endpoint>& endpoints) {
  for (const Endpoint& endpoint : endpoints) {
    if (endpoint.valid()) {
      writer->WriteString(tag, endpoint.ToString());
    }
  }
}

/// 取一个 "ip:port" 字段；缺失或解析出来不合理（0 端口、地址为空）都当缺失。
/// 不合法**不报错**：可达性上报里的坏字段由服务端按 `kBadRequest` 统一拒，
/// 放在这里报错只会让「字段缺一个」和「字段是垃圾」看起来一样。
Endpoint ReadEndpointField(const tlv::Map& map, std::uint32_t tag) {
  auto value = map.GetBytes(tag);
  if (!value) {
    return Endpoint{};
  }
  Endpoint endpoint = Endpoint::FromString(std::string(*value).c_str());
  if (!endpoint.valid() || endpoint.port() == 0) {
    return Endpoint{};
  }
  return endpoint;
}

std::vector<Endpoint> ReadEndpointList(const tlv::Map& map, std::uint32_t tag) {
  std::vector<Endpoint> out;
  for (const tlv::Field& field : map.fields()) {
    if (field.tag != tag) {
      continue;
    }
    Endpoint endpoint = Endpoint::FromString(std::string(field.value).c_str());
    if (endpoint.valid()) {
      out.push_back(endpoint);
    }
  }
  return out;
}

Result<ClientId> ReadClientId(const tlv::Map& map, std::uint32_t tag) {
  auto value = map.GetBytes(tag);
  if (!value) {
    if (IsError(value, UV_ENOENT)) {
      return ClientId{};
    }
    return Error(value.error());
  }
  if (value->size() != 8) {
    return Error(UV_EPROTO);
  }
  ClientId id;
  std::memcpy(id.bytes.data(), value->data(), 8);
  return id;
}

Result<SessionId> ReadSessionId(const tlv::Map& map, std::uint32_t tag) {
  auto value = map.GetBytes(tag);
  if (!value) {
    if (IsError(value, UV_ENOENT)) {
      return SessionId{};
    }
    return Error(value.error());
  }
  if (value->size() != 16) {
    return Error(UV_EPROTO);
  }
  SessionId id;
  std::memcpy(id.bytes.data(), value->data(), 16);
  return id;
}

MessageType TypeOf(const Message& message) {
  return std::visit(
      [](const auto& value) -> MessageType {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, Hello>) {
          return MessageType::kHello;
        } else if constexpr (std::is_same_v<T, HelloOk>) {
          return MessageType::kHelloOk;
        } else if constexpr (std::is_same_v<T, AllocateClientId>) {
          return MessageType::kAllocateClientId;
        } else if constexpr (std::is_same_v<T, Heartbeat>) {
          return MessageType::kHeartbeat;
        } else if constexpr (std::is_same_v<T, Ack>) {
          return MessageType::kAck;
        } else if constexpr (std::is_same_v<T, Resume>) {
          return MessageType::kResume;
        } else if constexpr (std::is_same_v<T, Reachability>) {
          return MessageType::kReachability;
        } else if constexpr (std::is_same_v<T, ReachabilityOk>) {
          return MessageType::kReachabilityOk;
        } else if constexpr (std::is_same_v<T, Rekey>) {
          return MessageType::kRekey;
        } else if constexpr (std::is_same_v<T, Bye>) {
          return MessageType::kBye;
        } else if constexpr (std::is_same_v<T, CatalogDelta>) {
          return MessageType::kCatalogDelta;
        } else if constexpr (std::is_same_v<T, CatalogSnapshot>) {
          return MessageType::kCatalogSnapshot;
        } else if constexpr (std::is_same_v<T, CatalogStatus>) {
          return MessageType::kCatalogStatus;
        } else if constexpr (std::is_same_v<T, Query>) {
          return MessageType::kQuery;
        } else if constexpr (std::is_same_v<T, Offers>) {
          return MessageType::kOffers;
        } else if constexpr (std::is_same_v<T, Subscribe>) {
          return MessageType::kSubscribe;
        } else if constexpr (std::is_same_v<T, Forward>) {
          return MessageType::kForward;
        } else if constexpr (std::is_same_v<T, SubscribeOk>) {
          return MessageType::kSubscribeOk;
        } else if constexpr (std::is_same_v<T, Notify>) {
          return MessageType::kNotify;
        } else if constexpr (std::is_same_v<T, Negotiate>) {
          return MessageType::kNegotiate;
        } else if constexpr (std::is_same_v<T, NegotiateAnswer>) {
          return MessageType::kNegotiateAnswer;
        } else if constexpr (std::is_same_v<T, NegotiateCancel>) {
          return MessageType::kNegotiateCancel;
        } else if constexpr (std::is_same_v<T, ErrorReply>) {
          return MessageType::kError;
        } else {
          return value.type;
        }
      },
      message);
}

/// 队列里的一条：帧 + 入队时间（TTL 用）。
struct Queued {
  Envelope envelope;
  std::chrono::steady_clock::time_point at;
};

/// 写循环的一条：编码好的帧 + 「写完就关」。
struct Outgoing {
  Envelope envelope;
  bool close_after = false;
};

/// 单写者：所有出帧都经过它，所以 seq 顺序 == 线序，也不会出现两个协程
/// 同时写同一个 socket 的半帧交错。
Task<void> RunWriter(std::shared_ptr<Stream> stream, std::shared_ptr<Channel<Outgoing>> out,
                     std::function<void(std::size_t)> on_written = {}, CancelToken token = {}) {
  for (;;) {
    auto next = co_await out->Recv(token);
    if (!next) {
      break;  // UV_EOF（队列关了）或取消
    }
    std::string bytes;
    EncodeFrame(next->envelope, &bytes);
    auto written = co_await stream->Write(bytes, token);
    if (!written) {
      break;
    }
    if (on_written) {
      on_written(bytes.size());
    }
    if (next->close_after) {
      co_await stream->Shutdown();
      stream->Close();
      break;
    }
  }
  out->Close();
}

/// 关停看门狗：读循环退出后最多再给写循环 |grace| 把剩下的帧刷出去。
/// 对端彻底不读时 `Write` 会一直等可写，不设上限就会把会话永久钉在那里。
Task<void> DrainWatchdog(std::shared_ptr<std::atomic<bool>> done,
                         std::shared_ptr<CancelSource> drain, std::chrono::milliseconds grace,
                         CancelToken token) {
  co_await SleepFor(grace, std::move(token));
  if (!done->load()) {
    drain->Cancel();
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// ClientId / SessionId
// ---------------------------------------------------------------------------

std::uint64_t ClientId::value() const noexcept {
  std::uint64_t out = 0;
  for (std::uint8_t byte : bytes) {
    out = (out << 8) | byte;
  }
  return out;
}

ClientId ClientId::FromUint64(std::uint64_t value) noexcept {
  ClientId id;
  for (std::size_t i = 0; i < 8; ++i) {
    id.bytes[7 - i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xff);
  }
  return id;
}

std::string ClientId::ToString() const {
  std::string out;
  HexEncode(&out, bytes);
  return out;
}

Result<ClientId> ClientId::FromString(std::string_view text) {
  if (text.size() != 16) {
    return Error(UV_EINVAL);
  }
  std::vector<std::uint8_t> raw;
  int rc = HexDecode(&raw, text);
  if (rc < 0 || raw.size() != 8) {
    return Error(UV_EINVAL);
  }
  ClientId id;
  std::memcpy(id.bytes.data(), raw.data(), 8);
  return id;
}

std::string SessionId::ToString() const {
  std::string out;
  HexEncode(&out, bytes);
  return out;
}

Result<SessionId> SessionId::FromString(std::string_view text) {
  if (text.size() != 32) {
    return Error(UV_EINVAL);
  }
  std::vector<std::uint8_t> raw;
  int rc = HexDecode(&raw, text);
  if (rc < 0 || raw.size() != 16) {
    return Error(UV_EINVAL);
  }
  SessionId id;
  std::memcpy(id.bytes.data(), raw.data(), 16);
  return id;
}

// ---------------------------------------------------------------------------
// 枚举名
// ---------------------------------------------------------------------------

const char* ToString(Status status) noexcept {
  switch (status) {
    case Status::kOk:
      return "ok";
    case Status::kClientUnknown:
      return "client_unknown";
    case Status::kTokenRejected:
      return "token_rejected";
    case Status::kResourceNotFound:
      return "resource_not_found";
    case Status::kNoReplica:
      return "no_replica";
    case Status::kSyncing:
      return "syncing";
    case Status::kP2pDenied:
      return "p2p_denied";
    case Status::kPeerOffline:
      return "peer_offline";
    case Status::kCancelled:
      return "cancelled";
    case Status::kDuplicate:
      return "duplicate";
    case Status::kTimeout:
      return "timeout";
    case Status::kNotReady:
      return "not_ready";
    case Status::kResyncRequired:
      return "resync_required";
    case Status::kVersionUnsupported:
      return "version_unsupported";
    case Status::kQuotaExceeded:
      return "quota_exceeded";
    case Status::kUnsupported:
      return "unsupported";
    case Status::kBadRequest:
      return "bad_request";
    case Status::kSessionMoved:
      return "session_moved";
  }
  return "unknown";
}

const char* ToString(ByeReason reason) noexcept {
  switch (reason) {
    case ByeReason::kNormal:
      return "normal";
    case ByeReason::kShutdown:
      return "shutdown";
    case ByeReason::kMigrate:
      return "migrate";
    case ByeReason::kKicked:
      return "kicked";
    case ByeReason::kProtocolError:
      return "protocol_error";
    case ByeReason::kIdleTimeout:
      return "idle_timeout";
  }
  return "unknown";
}

const char* ToString(FallbackKind kind) noexcept {
  switch (kind) {
    case FallbackKind::kNone:
      return "none";
    case FallbackKind::kRelay:
      return "relay";
    case FallbackKind::kOrigin:
      return "origin";
  }
  return "unknown";
}

const char* ToString(MessageType type) noexcept {
  switch (type) {
    case MessageType::kHello:
      return "hello";
    case MessageType::kHelloOk:
      return "hello_ok";
    case MessageType::kAllocateClientId:
      return "allocate_client_id";
    case MessageType::kHeartbeat:
      return "heartbeat";
    case MessageType::kAck:
      return "ack";
    case MessageType::kResume:
      return "resume";
    case MessageType::kCatalogDelta:
      return "catalog_delta";
    case MessageType::kCatalogSnapshot:
      return "catalog_snapshot";
    case MessageType::kCatalogStatus:
      return "catalog_status";
    case MessageType::kQuery:
      return "query";
    case MessageType::kOffers:
      return "offers";
    case MessageType::kSubscribe:
      return "subscribe";
    case MessageType::kSubscribeOk:
      return "subscribe_ok";
    case MessageType::kForward:
      return "forward";
    case MessageType::kNegotiate:
      return "negotiate";
    case MessageType::kNegotiateAnswer:
      return "negotiate_answer";
    case MessageType::kNegotiateCancel:
      return "negotiate_cancel";
    case MessageType::kPolicy:
      return "policy";
    case MessageType::kStats:
      return "stats";
    case MessageType::kNotify:
      return "notify";
    case MessageType::kReachability:
      return "reachability";
    case MessageType::kReachabilityOk:
      return "reachability_ok";
    case MessageType::kRekey:
      return "rekey";
    case MessageType::kBye:
      return "bye";
    case MessageType::kError:
      return "error";
  }
  return "unknown";
}

bool IsKnownMessageType(MessageType type) noexcept {
  switch (type) {
    case MessageType::kHello:
    case MessageType::kHelloOk:
    case MessageType::kAllocateClientId:
    case MessageType::kHeartbeat:
    case MessageType::kAck:
    case MessageType::kResume:
    case MessageType::kCatalogDelta:
    case MessageType::kCatalogSnapshot:
    case MessageType::kCatalogStatus:
    case MessageType::kQuery:
    case MessageType::kOffers:
    case MessageType::kNegotiate:
    case MessageType::kNegotiateAnswer:
    case MessageType::kNegotiateCancel:
    case MessageType::kPolicy:
    case MessageType::kStats:
    case MessageType::kNotify:
    case MessageType::kSubscribe:
    case MessageType::kSubscribeOk:
    case MessageType::kForward:
    case MessageType::kRekey:
    case MessageType::kReachability:
    case MessageType::kReachabilityOk:
    case MessageType::kBye:
    case MessageType::kError:
      return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// 帧
// ---------------------------------------------------------------------------

Result<tlv::Map> Envelope::Fields(tlv::Limits limits) const {
  return tlv::Map::Parse(body, limits, /*allow_repeated=*/true);
}

void EncodeFrame(const Envelope& envelope, std::string* out) {
  const std::size_t total = kHeaderBytes + envelope.body.size();
  codec::AppendVarint(*out, total);
  out->push_back(static_cast<char>(envelope.version));
  out->push_back(static_cast<char>(static_cast<std::uint8_t>(envelope.type)));
  out->push_back(static_cast<char>(envelope.flags));
  out->push_back(0);  // reserved，必须为 0（留给未来的「压缩」「加密」位）
  PutU32(*out, envelope.seq);
  PutU32(*out, envelope.ack);
  PutU32(*out, envelope.request_id);
  PutU32(*out, static_cast<std::uint32_t>(envelope.body.size()));
  out->append(envelope.body);
}

Result<std::size_t> DecodeFrame(std::string_view in, Envelope* out, std::size_t max_message_bytes) {
  std::size_t pos = 0;
  std::uint64_t total = 0;
  int shift = 0;
  for (;;) {
    if (pos >= in.size()) {
      return Error(UV_EAGAIN);
    }
    const std::uint8_t byte = static_cast<std::uint8_t>(in[pos++]);
    total |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0) {
      break;
    }
    shift += 7;
    if (shift >= 64) {
      return Error(UV_EPROTO);  // 长度前缀本身就不可能合法
    }
  }
  if (total > max_message_bytes) {
    // 还没收全就已经知道超限：立刻报，不等对端把剩下的发完。
    return Error(UV_EMSGSIZE);
  }
  if (total < kHeaderBytes) {
    return Error(UV_EPROTO);
  }
  if (in.size() < pos + total) {
    return Error(UV_EAGAIN);
  }
  const std::string_view header = in.substr(pos, kHeaderBytes);
  Envelope envelope;
  envelope.version = static_cast<std::uint8_t>(header[0]);
  envelope.type = static_cast<MessageType>(static_cast<std::uint8_t>(header[1]));
  envelope.flags = static_cast<std::uint8_t>(header[2]);
  envelope.seq = GetU32(header.substr(4));
  envelope.ack = GetU32(header.substr(8));
  envelope.request_id = GetU32(header.substr(12));
  const std::uint32_t body_bytes = GetU32(header.substr(16));
  if (static_cast<std::uint64_t>(body_bytes) + kHeaderBytes != total) {
    return Error(UV_EPROTO);
  }
  envelope.body.assign(in.substr(pos + kHeaderBytes, body_bytes));
  *out = std::move(envelope);
  return pos + total;
}

Task<Result<Envelope>> FrameReader::Read(Stream& stream, CancelToken token) {
  for (;;) {
    if (!pending_.empty()) {
      Envelope envelope;
      auto used = DecodeFrame(pending_, &envelope, max_message_bytes_);
      if (used) {
        pending_.erase(0, *used);
        co_return envelope;
      }
      if (!IsError(used, UV_EAGAIN)) {
        co_return Error(used.error());
      }
    }
    auto chunk = co_await stream.Read(token);
    if (!chunk) {
      co_return Error(chunk.error());
    }
    if (chunk->empty()) {
      continue;
    }
    pending_.append(*chunk);
  }
}

void FrameReader::Reset() { pending_.clear(); }

// ---------------------------------------------------------------------------
// 消息编解码
// ---------------------------------------------------------------------------

namespace {

/// 一条副本编成**独立的一段 TLV body**，再作为 `kOp`/`kEntry` 的值写出去。
///
/// 嵌套是为了让外层 `Map` 保持"每个 tag 一个值"：如果把 `file_id`/`block_id`/`hash`
/// 摊平到外层，N 条副本就会变成 N 个重复 tag 的交叉，解码器只能靠顺序猜边界。
/// 嵌套的代价是每条多一次小拷贝（几十字节），换来的是"一条副本 = 一个可校验单元"。
void WriteReplicaBody(tlv::Writer* writer, const Replica& replica) {
  writer->WriteBytes(tags::kFileId, replica.file_id);
  writer->WriteUint(tags::kBlockId, replica.block_id);
  if (!replica.hash.empty()) {
    writer->WriteBytes(tags::kHash, replica.hash);
  }
  writer->WriteUint(tags::kSize, replica.size);
  if (replica.lease_s != 0) {
    writer->WriteUint(tags::kLeaseS, replica.lease_s);
  }
  writer->WriteUint(tags::kState, static_cast<std::uint64_t>(replica.state));
  if (replica.quality != 0) {
    writer->WriteUint(tags::kQuality, replica.quality);
  }
}

void WriteReplica(tlv::Writer* writer, std::uint32_t tag, const Replica& replica) {
  std::string body;
  tlv::Writer inner(&body);
  WriteReplicaBody(&inner, replica);
  if (!inner.ok()) {
    return;  // 粘滞失败：外层 writer 会在 size 上体现，不必二次报告
  }
  writer->WriteBytes(tag, body);
}

Result<Replica> ReadReplicaBody(std::string_view body) {
  auto map = tlv::Map::Parse(body, tlv::Limits{}, /*allow_repeated=*/false);
  if (!map) {
    return Error(map.error());
  }
  Replica replica;
  replica.file_id = StringField(*map, tags::kFileId);
  if (replica.file_id.empty()) {
    return Error(UV_EPROTO);  // file_id 是主键的一部分，空了就无从索引
  }
  auto block = UintField(*map, tags::kBlockId, 0);
  auto size = UintField(*map, tags::kSize, 0);
  auto lease = UintField(*map, tags::kLeaseS, 0);
  auto state = UintField(*map, tags::kState, 0);
  auto quality = UintField(*map, tags::kQuality, 0);
  if (!block || !size || !lease || !state || !quality) {
    return Error(UV_EPROTO);
  }
  replica.block_id = static_cast<std::uint32_t>(*block);
  replica.hash = StringField(*map, tags::kHash);
  replica.size = *size;
  replica.lease_s = static_cast<std::uint32_t>(*lease);
  replica.state = static_cast<ReplicaState>(static_cast<std::uint8_t>(*state));
  replica.quality = static_cast<std::uint32_t>(*quality);
  return replica;
}

/// 取一个 repeated tag 里的全部嵌套 body（顺序保留）。
std::vector<std::string_view> NestedFields(const tlv::Map& map, std::uint32_t tag) {
  std::vector<std::string_view> out;
  for (const tlv::Field& field : map.fields()) {
    if (field.tag == tag) {
      out.push_back(field.value);
    }
  }
  return out;
}

}  // namespace

std::uint8_t DefaultFlags(MessageType type) noexcept {
  switch (type) {
    case MessageType::kHello:
    case MessageType::kHelloOk:
    case MessageType::kAllocateClientId:
    case MessageType::kHeartbeat:
    case MessageType::kAck:
    case MessageType::kResume:
    case MessageType::kReachability:
    case MessageType::kReachabilityOk:
    case MessageType::kRekey:
    case MessageType::kBye:
    case MessageType::kError:
      return flags::kControl;
    case MessageType::kPolicy:
      // 策略必须能追上离线的客户端，所以既要可靠也是 control（不占数据配额）。
      return static_cast<std::uint8_t>(flags::kControl | flags::kReliable);
    default:
      return flags::kReliable;
  }
}

Envelope MakeEnvelope(const Message& message) {
  Envelope envelope;
  envelope.type = TypeOf(message);
  // 未建模的类型：body 本来就是一整块不透明的 TLV，原样带走。
  // 绝不能过 tlv::Writer —— 它写的是 field，会把「已经是 body」的字节再包一层。
  if (const auto* unknown = std::get_if<Unknown>(&message)) {
    envelope.flags = DefaultFlags(envelope.type);
    envelope.body = unknown->body;
    return envelope;
  }
  envelope.flags = DefaultFlags(envelope.type);
  tlv::Writer writer(&envelope.body);

  std::visit(
      [&writer](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, Hello>) {
          if (value.client_id.valid()) {
            writer.WriteBytes(tags::kClientId,
                              std::string_view(reinterpret_cast<const char*>(value.client_id.bytes.data()), 8));
          }
          if (value.session_hint.valid()) {
            writer.WriteBytes(tags::kSessionId,
                              std::string_view(reinterpret_cast<const char*>(value.session_hint.bytes.data()), 16));
          }
          writer.WriteString(tags::kToken, value.token);
          writer.WriteString(tags::kDeviceHint, value.device_hint);
          for (const std::string& label : value.labels) {
            writer.WriteString(tags::kLabel, label);
          }
          WriteCapsFields(&writer, value.caps, /*include_block_bytes=*/false,
                          /*include_zero_max_p2p=*/false);
          writer.WriteUint(tags::kLastServerSeq, value.last_server_seq);
          writer.WriteUint(tags::kNetType, value.net.type);
          writer.WriteUint(tags::kRttUs, value.net.rtt_us);
          writer.WriteUint(tags::kJitterUs, value.net.jitter_us);
          if (!value.node.empty()) {
            writer.WriteString(tags::kNode, value.node);
          }
        } else if constexpr (std::is_same_v<T, HelloOk>) {
          writer.WriteBytes(tags::kSessionId,
                            std::string_view(reinterpret_cast<const char*>(value.session_id.bytes.data()), 16));
          writer.WriteBytes(tags::kClientId,
                            std::string_view(reinterpret_cast<const char*>(value.client_id.bytes.data()), 8));
          writer.WriteUint(tags::kHeartbeatMs, value.heartbeat_ms);
          writer.WriteUint(tags::kMaxMessageBytes, value.max_message_bytes);
          WriteEndpointList(&writer, tags::kStun, value.stun);
          WriteEndpointList(&writer, tags::kTurn, value.turn);
          if (!value.policy.empty()) {
            writer.WriteBytes(tags::kPolicy, value.policy);
          }
          WriteCapsFields(&writer, value.caps, /*include_block_bytes=*/true,
                          /*include_zero_max_p2p=*/true);
          if (!value.node.empty()) {
            writer.WriteString(tags::kNode, value.node);
          }
          writer.WriteUint(tags::kServerSeq, value.server_seq);
        } else if constexpr (std::is_same_v<T, AllocateClientId>) {
          if (value.client_id.valid()) {
            writer.WriteBytes(tags::kClientId,
                              std::string_view(reinterpret_cast<const char*>(value.client_id.bytes.data()), 8));
          }
          writer.WriteString(tags::kToken, value.token);
          writer.WriteString(tags::kDeviceHint, value.device_hint);
          for (const std::string& label : value.labels) {
            writer.WriteString(tags::kLabel, label);
          }
        } else if constexpr (std::is_same_v<T, Heartbeat>) {
          writer.WriteUint(tags::kRttUs, value.rtt_us);
          writer.WriteUint(tags::kJitterUs, value.jitter_us);
          writer.WriteUint(tags::kLoadUpBps, value.load_up_bps);
          writer.WriteUint(tags::kP2pCount, value.p2p_count);
          writer.WriteUint(tags::kTs, value.ts);
        } else if constexpr (std::is_same_v<T, Ack>) {
          writer.WriteUint(tags::kServerSeq, value.seq);
        } else if constexpr (std::is_same_v<T, Resume>) {
          writer.WriteUint(tags::kLastServerSeq, value.last_server_seq);
        } else if constexpr (std::is_same_v<T, CatalogDelta>) {
          writer.WriteUint(tags::kBaseSeq, value.base_seq);
          writer.WriteUint(tags::kSeq, value.seq);
          if (value.epoch != 0) {
            writer.WriteUint(tags::kEpoch, value.epoch);
          }
          for (const CatalogOp& op : value.ops) {
            std::string op_body;
            tlv::Writer inner(&op_body);
            inner.WriteUint(tags::kChange, static_cast<std::uint64_t>(op.change));
            WriteReplicaBody(&inner, op.replica);
            if (inner.ok()) {
              writer.WriteBytes(tags::kOp, op_body);
            }
          }
        } else if constexpr (std::is_same_v<T, CatalogSnapshot>) {
          if (value.epoch != 0) {
            writer.WriteUint(tags::kEpoch, value.epoch);
          }
          for (const Replica& entry : value.entries) {
            WriteReplica(&writer, tags::kEntry, entry);
          }
        } else if constexpr (std::is_same_v<T, CatalogStatus>) {
          writer.WriteUint(tags::kAppliedSeq, value.applied_seq);
          if (value.epoch != 0) {
            writer.WriteUint(tags::kEpoch, value.epoch);
          }
          for (const Replica& entry : value.entries) {
            WriteReplica(&writer, tags::kEntry, entry);
          }
        } else if constexpr (std::is_same_v<T, Query>) {
          writer.WriteString(tags::kFileId, value.file_id);
          writer.WriteUint(tags::kBlockId, value.block_id);
          if (value.preference != 0) {
            writer.WriteUint(tags::kPref, value.preference);
          }
          if (value.max_offers != 0) {
            writer.WriteUint(tags::kMaxOffers, value.max_offers);
          }
          if (value.operator_id != 0) {
            writer.WriteUint(tags::kOperator, value.operator_id);
          }
          if (value.subscribe) {
            writer.WriteUint(tags::kWantSubscribe, 1);
            if (value.lease_s != 0) {
              writer.WriteUint(tags::kLeaseS, value.lease_s);
            }
          }
          if (!value.p2p_session_id.empty()) {
            writer.WriteString(tags::kP2pSessionId, value.p2p_session_id);
          }
        } else if constexpr (std::is_same_v<T, Offers>) {
          writer.WriteUint(tags::kStatus, static_cast<std::uint64_t>(value.status));
          writer.WriteString(tags::kFileId, value.file_id);
          writer.WriteUint(tags::kBlockId, value.block_id);
          writer.WriteUint(tags::kTotal, value.total);
          if (!value.p2p_session_id.empty()) {
            writer.WriteString(tags::kP2pSessionId, value.p2p_session_id);
          }
          for (const Offer& offer : value.offers) {
            std::string offer_body;
            tlv::Writer inner(&offer_body);
            if (offer.peer.valid()) {
              inner.WriteBytes(tags::kClientId,
                               std::string_view(reinterpret_cast<const char*>(offer.peer.bytes.data()), 8));
            }
            inner.WriteUint(tags::kScore, offer.score);
            inner.WriteUint(tags::kRttUs, offer.rtt_us);
            inner.WriteUint(tags::kLan, offer.lan ? 1 : 0);
            inner.WriteUint(tags::kOnline, offer.online ? 1 : 0);
            inner.WriteUint(tags::kQuality, offer.quality);
            inner.WriteUint(tags::kState, offer.state);
            if (!offer.ticket.empty()) {
              inner.WriteString(tags::kTicket, offer.ticket);
            }
            if (!offer.p2p_session_id.empty()) {
              inner.WriteString(tags::kP2pSessionId, offer.p2p_session_id);
            }
            if (inner.ok()) {
              writer.WriteBytes(tags::kOffer, offer_body);
            }
          }
        } else if constexpr (std::is_same_v<T, Subscribe>) {
          if (value.lease_s != 0) {
            writer.WriteUint(tags::kLeaseS, value.lease_s);
          }
          for (const SubscribeOp& op : value.ops) {
            std::string op_body;
            tlv::Writer inner(&op_body);
            inner.WriteString(tags::kFileId, op.file_id);
            inner.WriteUint(tags::kBlockId, op.block_id);
            inner.WriteUint(tags::kAction, static_cast<std::uint64_t>(op.action));
            if (inner.ok()) {
              writer.WriteBytes(tags::kSubOp, op_body);
            }
          }
        } else if constexpr (std::is_same_v<T, Forward>) {
          if (value.target.valid()) {
            writer.WriteBytes(tags::kTarget,
                              std::string_view(reinterpret_cast<const char*>(value.target.bytes.data()), 8));
          }
          if (!value.origin.empty()) {
            writer.WriteString(tags::kOrigin, value.origin);
          }
          std::string inner;
          EncodeFrame(value.inner, &inner);
          writer.WriteBytes(tags::kInner, inner);
        } else if constexpr (std::is_same_v<T, Rekey>) {
          writer.WriteUint(tags::kKeyId, value.key_id);
          writer.WriteUint(tags::kKeyAck, value.ack ? 1 : 0);
          if (!value.key.empty()) {
            writer.WriteBytes(tags::kSessionKey, value.key);
          }
        } else if constexpr (std::is_same_v<T, SubscribeOk>) {
          writer.WriteUint(tags::kActive, value.active);
          writer.WriteUint(tags::kLeaseS, value.lease_s);
        } else if constexpr (std::is_same_v<T, Notify>) {
          writer.WriteString(tags::kFileId, value.file_id);
          writer.WriteUint(tags::kBlockId, value.block_id);
          writer.WriteUint(tags::kEvent, static_cast<std::uint64_t>(value.event));
          if (value.owner.valid()) {
            writer.WriteBytes(tags::kClientId,
                              std::string_view(reinterpret_cast<const char*>(value.owner.bytes.data()), 8));
          }
          writer.WriteUint(tags::kNotifySeq, value.seq);
          writer.WriteUint(tags::kState, value.state);
        } else if constexpr (std::is_same_v<T, Negotiate>) {
          if (!value.p2p_session_id.empty()) {
            writer.WriteString(tags::kP2pSessionId, value.p2p_session_id);
          }
          if (!value.neg_id.empty()) {
            writer.WriteString(tags::kNegId, value.neg_id);
          }
          if (value.peer.valid()) {
            writer.WriteBytes(tags::kPeer,
                              std::string_view(reinterpret_cast<const char*>(value.peer.bytes.data()), 8));
          }
          if (!value.file_id.empty()) {
            writer.WriteString(tags::kFileId, value.file_id);
          }
          writer.WriteUint(tags::kBlockId, value.block_id);
          if (!value.ticket.empty()) {
            writer.WriteString(tags::kTicket, value.ticket);
          }
          if (!value.body.empty()) {
            writer.WriteString(tags::kBody, value.body);
          }
          writer.WriteUint(tags::kNegFlags, value.flags);
        } else if constexpr (std::is_same_v<T, NegotiateAnswer>) {
          if (!value.p2p_session_id.empty()) {
            writer.WriteString(tags::kP2pSessionId, value.p2p_session_id);
          }
          if (!value.neg_id.empty()) {
            writer.WriteString(tags::kNegId, value.neg_id);
          }
          writer.WriteUint(tags::kStatus, static_cast<std::uint64_t>(value.status));
          if (!value.body.empty()) {
            writer.WriteString(tags::kBody, value.body);
          }
          writer.WriteUint(tags::kFallbackKind, static_cast<std::uint64_t>(value.fallback_kind));
          if (value.fallback.valid()) {
            writer.WriteString(tags::kFallbackAddr, value.fallback.ToString());
          }
          if (!value.detail.empty()) {
            writer.WriteString(tags::kDetail, value.detail);
          }
        } else if constexpr (std::is_same_v<T, NegotiateCancel>) {
          if (!value.p2p_session_id.empty()) {
            writer.WriteString(tags::kP2pSessionId, value.p2p_session_id);
          }
          if (!value.neg_id.empty()) {
            writer.WriteString(tags::kNegId, value.neg_id);
          }
          writer.WriteUint(tags::kStatus, static_cast<std::uint64_t>(value.reason));
        } else if constexpr (std::is_same_v<T, Reachability>) {
          writer.WriteUint(tags::kReachKind, static_cast<std::uint64_t>(value.kind));
          if (value.local.valid()) {
            writer.WriteString(tags::kLocalAddr, value.local.ToString());
          }
          if (value.address.valid()) {
            writer.WriteString(tags::kMappedAddr, value.address.ToString());
          }
          writer.WriteUint(tags::kNatMapping, static_cast<std::uint64_t>(value.behavior.mapping));
          writer.WriteUint(tags::kNatFiltering, static_cast<std::uint64_t>(value.behavior.filtering));
        } else if constexpr (std::is_same_v<T, ReachabilityOk>) {
          if (value.observed.valid()) {
            writer.WriteString(tags::kObservedAddr, value.observed.ToString());
          }
        } else if constexpr (std::is_same_v<T, Bye>) {
          writer.WriteUint(tags::kReason, static_cast<std::uint64_t>(value.reason));
          if (!value.detail.empty()) {
            writer.WriteString(tags::kDetail, value.detail);
          }
        } else if constexpr (std::is_same_v<T, ErrorReply>) {
          writer.WriteUint(tags::kStatus, static_cast<std::uint64_t>(value.status));
          if (!value.detail.empty()) {
            writer.WriteString(tags::kDetail, value.detail);
          }
        } else {
          writer.WriteRaw(value.body);
        }
      },
      message);

  if (envelope.type == MessageType::kAck) {
    envelope.ack = std::get<Ack>(message).seq;
  }
  return envelope;
}

Result<Message> ParseMessage(const Envelope& envelope) {
  // 只有"建模过"的类型才解释体。其余（业务扩展 0x80+、未来版本新增）原样带走：
  // 它们的存在意义就是"本版本不解释"，所以体是不是合法 TLV 不该由这一层裁决——
  // 用 TLV 校验去否掉一个扩展类型的帧，等于让老节点把新协议的一条正常消息当成
  // 线格式损坏并断开连接。
  switch (envelope.type) {
    case MessageType::kHello:
    case MessageType::kHelloOk:
    case MessageType::kAllocateClientId:
    case MessageType::kHeartbeat:
    case MessageType::kAck:
    case MessageType::kResume:
    case MessageType::kReachability:
    case MessageType::kReachabilityOk:
    case MessageType::kCatalogDelta:
    case MessageType::kCatalogSnapshot:
    case MessageType::kCatalogStatus:
    case MessageType::kQuery:
    case MessageType::kOffers:
    case MessageType::kSubscribe:
    case MessageType::kSubscribeOk:
    case MessageType::kForward:
    case MessageType::kNotify:
    case MessageType::kNegotiate:
    case MessageType::kNegotiateAnswer:
    case MessageType::kNegotiateCancel:
    case MessageType::kRekey:
    case MessageType::kBye:
    case MessageType::kError:
      break;
    default: {
      Unknown unknown;
      unknown.type = envelope.type;
      unknown.body = envelope.body;
      return Message{std::move(unknown)};
    }
  }

  tlv::Limits limits;
  // 目录类消息天生是"一串条目"，字段数由帧的字节上限约束，而不是被 1024 这个
  // 全局防爆值卡住——64 KiB 的帧里塞不进 8192 个字段以外的东西。
  if (envelope.type == MessageType::kCatalogDelta || envelope.type == MessageType::kCatalogSnapshot ||
      envelope.type == MessageType::kCatalogStatus || envelope.type == MessageType::kOffers ||
      envelope.type == MessageType::kSubscribe) {
    limits.max_fields = 8192;
  }
  auto parsed = envelope.Fields(limits);
  if (!parsed) {
    return Error(parsed.error());
  }
  const tlv::Map& map = *parsed;

  switch (envelope.type) {
    case MessageType::kHello: {
      Hello hello;
      auto client = ReadClientId(map, tags::kClientId);
      if (!client) {
        return Error(client.error());
      }
      hello.client_id = *client;
      auto session = ReadSessionId(map, tags::kSessionId);
      if (!session) {
        return Error(session.error());
      }
      hello.session_hint = *session;
      hello.token = StringField(map, tags::kToken);
      hello.device_hint = StringField(map, tags::kDeviceHint);
      hello.labels = ListField(map, tags::kLabel);
      auto caps = UintField(map, tags::kCaps, 0);
      if (!caps) {
        return Error(caps.error());
      }
      hello.caps = CapsFromBits(*caps);
      auto decoded_caps = DecodeCapsTlv(map, &hello.caps);
      if (!decoded_caps) {
        return Error(decoded_caps.error());
      }
      auto max_p2p = UintField(map, tags::kMaxP2p, 0);
      if (!max_p2p) {
        return Error(UV_EPROTO);
      }
      hello.caps.max_p2p = static_cast<std::uint32_t>(*max_p2p);
      auto last = UintField(map, tags::kLastServerSeq, 0);
      if (!last) {
        return Error(last.error());
      }
      hello.last_server_seq = static_cast<std::uint32_t>(*last);
      auto net_type = UintField(map, tags::kNetType, 0);
      auto rtt = UintField(map, tags::kRttUs, 0);
      auto jitter = UintField(map, tags::kJitterUs, 0);
      if (!net_type || !rtt || !jitter) {
        return Error(UV_EPROTO);
      }
      hello.net.type = static_cast<std::uint32_t>(*net_type);
      hello.net.rtt_us = static_cast<std::uint32_t>(*rtt);
      hello.net.jitter_us = static_cast<std::uint32_t>(*jitter);
      hello.node = StringField(map, tags::kNode);
      return Message{std::move(hello)};
    }
    case MessageType::kHelloOk: {
      HelloOk ok;
      auto session = ReadSessionId(map, tags::kSessionId);
      if (!session) {
        return Error(session.error());
      }
      ok.session_id = *session;
      auto client = ReadClientId(map, tags::kClientId);
      if (!client) {
        return Error(client.error());
      }
      ok.client_id = *client;
      auto heartbeat = UintField(map, tags::kHeartbeatMs, 0);
      auto max_bytes = UintField(map, tags::kMaxMessageBytes, 0);
      if (!heartbeat || !max_bytes) {
        return Error(UV_EPROTO);
      }
      ok.heartbeat_ms = static_cast<std::uint32_t>(*heartbeat);
      ok.max_message_bytes = static_cast<std::uint32_t>(*max_bytes);
      ok.stun = ReadEndpointList(map, tags::kStun);
      ok.turn = ReadEndpointList(map, tags::kTurn);
      ok.policy = StringField(map, tags::kPolicy);
      auto caps = UintField(map, tags::kCaps, 0);
      if (!caps) {
        return Error(caps.error());
      }
      ok.caps = CapsFromBits(*caps);
      auto decoded_caps = DecodeCapsTlv(map, &ok.caps);
      if (!decoded_caps) {
        return Error(decoded_caps.error());
      }
      auto max_p2p = UintField(map, tags::kMaxP2p, 0);
      auto block_bytes = UintField(map, tags::kBlockBytes, 0);
      if (!max_p2p || !block_bytes) {
        return Error(UV_EPROTO);
      }
      ok.caps.max_p2p = static_cast<std::uint32_t>(*max_p2p);
      ok.caps.block_bytes = static_cast<std::uint32_t>(*block_bytes);
      ok.node = StringField(map, tags::kNode);
      auto server_seq = UintField(map, tags::kServerSeq, 0);
      if (!server_seq) {
        return Error(server_seq.error());
      }
      ok.server_seq = static_cast<std::uint32_t>(*server_seq);
      return Message{std::move(ok)};
    }
    case MessageType::kAllocateClientId: {
      AllocateClientId allocate;
      auto client = ReadClientId(map, tags::kClientId);
      if (!client) {
        return Error(client.error());
      }
      allocate.client_id = *client;
      allocate.token = StringField(map, tags::kToken);
      allocate.device_hint = StringField(map, tags::kDeviceHint);
      allocate.labels = ListField(map, tags::kLabel);
      return Message{std::move(allocate)};
    }
    case MessageType::kHeartbeat: {
      Heartbeat heartbeat;
      auto rtt = UintField(map, tags::kRttUs, 0);
      auto jitter = UintField(map, tags::kJitterUs, 0);
      auto load = UintField(map, tags::kLoadUpBps, 0);
      auto count = UintField(map, tags::kP2pCount, 0);
      auto ts = UintField(map, tags::kTs, 0);
      if (!rtt || !jitter || !load || !count || !ts) {
        return Error(UV_EPROTO);
      }
      heartbeat.rtt_us = static_cast<std::uint32_t>(*rtt);
      heartbeat.jitter_us = static_cast<std::uint32_t>(*jitter);
      heartbeat.load_up_bps = static_cast<std::uint32_t>(*load);
      heartbeat.p2p_count = static_cast<std::uint32_t>(*count);
      heartbeat.ts = *ts;
      return Message{heartbeat};
    }
    case MessageType::kAck: {
      Ack ack;
      ack.seq = envelope.ack;
      return Message{ack};
    }
    case MessageType::kResume: {
      Resume resume;
      auto last = UintField(map, tags::kLastServerSeq, 0);
      if (!last) {
        return Error(last.error());
      }
      resume.last_server_seq = static_cast<std::uint32_t>(*last);
      return Message{resume};
    }
    case MessageType::kReachability: {
      Reachability reach;
      auto kind = UintField(map, tags::kReachKind, 0);
      if (!kind) {
        return Error(kind.error());
      }
      if (*kind > static_cast<std::uint64_t>(ReachabilityKind::kMapped)) {
        return Error(UV_EPROTO);
      }
      reach.kind = static_cast<ReachabilityKind>(*kind);
      reach.local = ReadEndpointField(map, tags::kLocalAddr);
      reach.address = ReadEndpointField(map, tags::kMappedAddr);
      auto mapping = UintField(map, tags::kNatMapping, 0);
      if (!mapping) {
        return Error(mapping.error());
      }
      if (*mapping <= static_cast<std::uint64_t>(stun::Mapping::kUnknown)) {
        reach.behavior.mapping = static_cast<stun::Mapping>(*mapping);
      }
      auto filtering = UintField(map, tags::kNatFiltering, 0);
      if (!filtering) {
        return Error(filtering.error());
      }
      if (*filtering <= static_cast<std::uint64_t>(stun::Filtering::kUnknown)) {
        reach.behavior.filtering = static_cast<stun::Filtering>(*filtering);
      }
      return Message{reach};
    }
    case MessageType::kReachabilityOk: {
      ReachabilityOk ok;
      ok.observed = ReadEndpointField(map, tags::kObservedAddr);
      return Message{ok};
    }
    case MessageType::kCatalogDelta: {
      CatalogDelta delta;
      auto base = UintField(map, tags::kBaseSeq, 0);
      auto seq = UintField(map, tags::kSeq, 0);
      auto epoch = UintField(map, tags::kEpoch, 0);
      if (!base || !seq || !epoch) {
        return Error(UV_EPROTO);
      }
      delta.base_seq = static_cast<std::uint32_t>(*base);
      delta.seq = static_cast<std::uint32_t>(*seq);
      delta.epoch = static_cast<std::uint32_t>(*epoch);
      for (std::string_view op_body : NestedFields(map, tags::kOp)) {
        auto inner = tlv::Map::Parse(op_body, limits, /*allow_repeated=*/false);
        if (!inner) {
          return Error(inner.error());
        }
        CatalogOp op;
        auto change = UintField(*inner, tags::kChange, 0);
        if (!change) {
          return Error(UV_EPROTO);
        }
        op.change = static_cast<CatalogChange>(static_cast<std::uint8_t>(*change));
        auto replica = ReadReplicaBody(op_body);  // kChange 对它是未知 tag，跳过
        if (!replica) {
          return Error(replica.error());
        }
        op.replica = std::move(*replica);
        delta.ops.push_back(std::move(op));
      }
      return Message{std::move(delta)};
    }
    case MessageType::kCatalogSnapshot: {
      CatalogSnapshot snapshot;
      auto epoch = UintField(map, tags::kEpoch, 0);
      if (!epoch) {
        return Error(epoch.error());
      }
      snapshot.epoch = static_cast<std::uint32_t>(*epoch);
      for (std::string_view entry_body : NestedFields(map, tags::kEntry)) {
        auto replica = ReadReplicaBody(entry_body);
        if (!replica) {
          return Error(replica.error());
        }
        snapshot.entries.push_back(std::move(*replica));
      }
      return Message{std::move(snapshot)};
    }
    case MessageType::kCatalogStatus: {
      CatalogStatus status;
      auto applied = UintField(map, tags::kAppliedSeq, 0);
      auto epoch = UintField(map, tags::kEpoch, 0);
      if (!applied || !epoch) {
        return Error(UV_EPROTO);
      }
      status.applied_seq = static_cast<std::uint32_t>(*applied);
      status.epoch = static_cast<std::uint32_t>(*epoch);
      for (std::string_view entry_body : NestedFields(map, tags::kEntry)) {
        auto replica = ReadReplicaBody(entry_body);
        if (!replica) {
          return Error(replica.error());
        }
        status.entries.push_back(std::move(*replica));
      }
      return Message{std::move(status)};
    }
    case MessageType::kQuery: {
      Query query;
      query.file_id = StringField(map, tags::kFileId);
      auto block = UintField(map, tags::kBlockId, 0);
      auto pref = UintField(map, tags::kPref, 0);
      auto offers = UintField(map, tags::kMaxOffers, 0);
      auto op = UintField(map, tags::kOperator, 0);
      auto want = UintField(map, tags::kWantSubscribe, 0);
      auto lease = UintField(map, tags::kLeaseS, 0);
      if (!block || !pref || !offers || !op || !want || !lease) {
        return Error(UV_EPROTO);
      }
      query.block_id = static_cast<std::uint32_t>(*block);
      query.preference = static_cast<std::uint32_t>(*pref);
      query.max_offers = static_cast<std::uint32_t>(*offers);
      query.operator_id = static_cast<std::uint32_t>(*op);
      query.subscribe = *want != 0;
      query.lease_s = static_cast<std::uint32_t>(*lease);
      query.p2p_session_id = StringField(map, tags::kP2pSessionId);
      return Message{std::move(query)};
    }
    case MessageType::kOffers: {
      Offers offers;
      auto status = UintField(map, tags::kStatus, 0);
      auto block = UintField(map, tags::kBlockId, 0);
      auto total = UintField(map, tags::kTotal, 0);
      if (!status || !block || !total) {
        return Error(UV_EPROTO);
      }
      offers.status = static_cast<Status>(static_cast<std::uint16_t>(*status));
      offers.file_id = StringField(map, tags::kFileId);
      offers.block_id = static_cast<std::uint32_t>(*block);
      offers.total = static_cast<std::uint32_t>(*total);
      offers.p2p_session_id = StringField(map, tags::kP2pSessionId);
      for (std::string_view offer_body : NestedFields(map, tags::kOffer)) {
        auto inner = tlv::Map::Parse(offer_body, tlv::Limits{}, /*allow_repeated=*/false);
        if (!inner) {
          return Error(inner.error());
        }
        Offer offer;
        auto peer = ReadClientId(*inner, tags::kClientId);
        if (!peer) {
          return Error(peer.error());
        }
        offer.peer = *peer;
        auto score = UintField(*inner, tags::kScore, 0);
        auto rtt = UintField(*inner, tags::kRttUs, 0);
        auto lan = UintField(*inner, tags::kLan, 0);
        auto online = UintField(*inner, tags::kOnline, 1);
        auto quality = UintField(*inner, tags::kQuality, 0);
        auto state = UintField(*inner, tags::kState, 0);
        if (!score || !rtt || !lan || !online || !quality || !state) {
          return Error(UV_EPROTO);
        }
        offer.score = static_cast<std::uint32_t>(*score);
        offer.rtt_us = static_cast<std::uint32_t>(*rtt);
        offer.lan = *lan != 0;
        offer.online = *online != 0;
        offer.quality = static_cast<std::uint32_t>(*quality);
        offer.state = static_cast<std::uint32_t>(*state);
        offer.ticket = StringField(*inner, tags::kTicket);
        offer.p2p_session_id = StringField(*inner, tags::kP2pSessionId);
        offers.offers.push_back(std::move(offer));
      }
      return Message{std::move(offers)};
    }
    case MessageType::kSubscribe: {
      Subscribe subscribe;
      auto lease = UintField(map, tags::kLeaseS, 0);
      if (!lease) {
        return Error(UV_EPROTO);
      }
      subscribe.lease_s = static_cast<std::uint32_t>(*lease);
      for (std::string_view op_body : NestedFields(map, tags::kSubOp)) {
        auto inner = tlv::Map::Parse(op_body, tlv::Limits{}, /*allow_repeated=*/false);
        if (!inner) {
          return Error(inner.error());
        }
        SubscribeOp op;
        op.file_id = StringField(*inner, tags::kFileId);
        auto block = UintField(*inner, tags::kBlockId, 0);
        auto action = UintField(*inner, tags::kAction, 0);
        if (!block || !action) {
          return Error(UV_EPROTO);
        }
        op.block_id = static_cast<std::uint32_t>(*block);
        op.action = static_cast<SubscribeAction>(static_cast<std::uint8_t>(*action));
        subscribe.ops.push_back(std::move(op));
      }
      return Message{std::move(subscribe)};
    }
    case MessageType::kSubscribeOk: {
      SubscribeOk ok;
      auto active = UintField(map, tags::kActive, 0);
      auto lease = UintField(map, tags::kLeaseS, 0);
      if (!active || !lease) {
        return Error(UV_EPROTO);
      }
      ok.active = static_cast<std::uint32_t>(*active);
      ok.lease_s = static_cast<std::uint32_t>(*lease);
      return Message{std::move(ok)};
    }
    case MessageType::kNotify: {
      Notify notify;
      notify.file_id = StringField(map, tags::kFileId);
      auto block = UintField(map, tags::kBlockId, 0);
      auto event = UintField(map, tags::kEvent, 0);
      auto seq = UintField(map, tags::kNotifySeq, 0);
      auto state = UintField(map, tags::kState, 0);
      if (!block || !event || !seq || !state) {
        return Error(UV_EPROTO);
      }
      notify.block_id = static_cast<std::uint32_t>(*block);
      notify.event = static_cast<NotifyEvent>(static_cast<std::uint8_t>(*event));
      notify.seq = static_cast<std::uint32_t>(*seq);
      notify.state = static_cast<std::uint32_t>(*state);
      auto owner = ReadClientId(map, tags::kClientId);
      if (!owner) {
        return Error(owner.error());
      }
      notify.owner = *owner;
      return Message{std::move(notify)};
    }
    case MessageType::kNegotiate: {
      Negotiate negotiate;
      negotiate.p2p_session_id = StringField(map, tags::kP2pSessionId);
      negotiate.neg_id = StringField(map, tags::kNegId);
      negotiate.file_id = StringField(map, tags::kFileId);
      negotiate.ticket = StringField(map, tags::kTicket);
      negotiate.body = StringField(map, tags::kBody);
      auto peer = ReadClientId(map, tags::kPeer);
      if (!peer) {
        return Error(peer.error());
      }
      negotiate.peer = *peer;
      auto block = UintField(map, tags::kBlockId, 0);
      auto bits = UintField(map, tags::kNegFlags, 0);
      if (!block || !bits) {
        return Error(UV_EPROTO);
      }
      negotiate.block_id = static_cast<std::uint32_t>(*block);
      negotiate.flags = static_cast<std::uint32_t>(*bits);
      return Message{std::move(negotiate)};
    }
    case MessageType::kNegotiateAnswer: {
      NegotiateAnswer answer;
      answer.p2p_session_id = StringField(map, tags::kP2pSessionId);
      answer.neg_id = StringField(map, tags::kNegId);
      answer.body = StringField(map, tags::kBody);
      answer.detail = StringField(map, tags::kDetail);
      answer.fallback = ReadEndpointField(map, tags::kFallbackAddr);
      auto status = UintField(map, tags::kStatus, 0);
      auto kind = UintField(map, tags::kFallbackKind, 0);
      if (!status || !kind) {
        return Error(UV_EPROTO);
      }
      answer.status = static_cast<Status>(static_cast<std::uint16_t>(*status));
      auto fallback = static_cast<FallbackKind>(static_cast<std::uint8_t>(*kind));
      // 声明了兜底却没给地址 = 形状不合法：静默按"没有兜底"处理会让调用方
      // 在一个 invalid endpoint 上发起连接，失败原因显示在最难查的那一侧。
      if (fallback != FallbackKind::kNone && !answer.fallback.valid()) {
        return Error(UV_EPROTO);
      }
      answer.fallback_kind = fallback;
      return Message{std::move(answer)};
    }
    case MessageType::kNegotiateCancel: {
      NegotiateCancel cancel;
      cancel.p2p_session_id = StringField(map, tags::kP2pSessionId);
      cancel.neg_id = StringField(map, tags::kNegId);
      auto reason = UintField(map, tags::kStatus, 0);
      if (!reason) {
        return Error(reason.error());
      }
      cancel.reason = static_cast<Status>(static_cast<std::uint16_t>(*reason));
      return Message{std::move(cancel)};
    }
    case MessageType::kForward: {
      Forward forward;
      auto target = ReadClientId(map, tags::kTarget);
      if (!target) {
        return Error(target.error());
      }
      forward.target = *target;
      forward.origin = StringField(map, tags::kOrigin);
      // 内层必须是**一整帧**：解不出来就是这条转发坏了。不能"跳过继续"——
      // 跳过的转发等价于静默丢一条应答，发起方只会看到超时。
      auto inner = map.GetBytes(tags::kInner);
      if (!inner) {
        return Error(IsError(inner, UV_ENOENT) ? UV_EPROTO : inner.error());
      }
      if (inner->empty()) {
        return Error(UV_EPROTO);
      }
      auto consumed = DecodeFrame(*inner, &forward.inner, kDefaultMaxMessageBytes * 2);
      if (!consumed) {
        // 内层已经不处于"流里还可能长出来"的处境：外层帧是完整的，里面的字节集
        // 不会再多。所以 `UV_EAGAIN`（帧还没收全）在这里也只能是坏帧，统一报 `UV_EPROTO`。
        return Error(IsError(consumed, UV_EAGAIN) ? UV_EPROTO : consumed.error());
      }
      if (*consumed != inner->size()) {
        // 内层帧后面还有垃圾：要么是坏的，要么是把两帧拼在了一起——都不接受。
        return Error(UV_EPROTO);
      }
      return Message{std::move(forward)};
    }
    case MessageType::kRekey: {
      Rekey rekey;
      auto key_id = UintField(map, tags::kKeyId, 0);
      auto ack = UintField(map, tags::kKeyAck, 0);
      if (!key_id || !ack) {
        return Error(UV_EPROTO);
      }
      rekey.key_id = static_cast<std::uint32_t>(*key_id);
      rekey.ack = (*ack != 0);
      rekey.key = StringField(map, tags::kSessionKey);
      if (!rekey.ack && rekey.key.size() != 32) {
        return Error(UV_EPROTO);
      }
      if (rekey.ack && !rekey.key.empty()) {
        return Error(UV_EPROTO);
      }
      return Message{std::move(rekey)};
    }
    case MessageType::kBye: {
      Bye bye;
      auto reason = UintField(map, tags::kReason, 0);
      if (!reason) {
        return Error(reason.error());
      }
      bye.reason = static_cast<ByeReason>(static_cast<std::uint16_t>(*reason));
      bye.detail = StringField(map, tags::kDetail);
      return Message{bye};
    }
    case MessageType::kError: {
      ErrorReply error;
      auto status = UintField(map, tags::kStatus, 0);
      if (!status) {
        return Error(status.error());
      }
      error.status = static_cast<Status>(static_cast<std::uint16_t>(*status));
      error.detail = StringField(map, tags::kDetail);
      return Message{error};
    }
    default:
      break;
  }
  Unknown unknown;
  unknown.type = envelope.type;
  unknown.body = envelope.body;
  return Message{std::move(unknown)};
}


// ---------------------------------------------------------------------------
// 存储的参考实现
// ---------------------------------------------------------------------------

Task<Result<ClientRecord>> MemoryClientStore::FindByDevice(const UserId& user,
                                                           std::string_view device_hint) {
  if (device_hint.empty()) {
    co_return Error(UV_ENOENT);
  }
  for (const auto& [id, record] : records_) {
    if (record.user == user && record.device_hint == device_hint) {
      co_return record;
    }
  }
  co_return Error(UV_ENOENT);
}

Task<Result<ClientRecord>> MemoryClientStore::Find(const ClientId& id) {
  auto it = records_.find(id);
  if (it == records_.end()) {
    co_return Error(UV_ENOENT);
  }
  co_return it->second;
}

Task<Result<void>> MemoryClientStore::Insert(const ClientRecord& record) {
  auto inserted = records_.emplace(record.id, record);
  if (!inserted.second) {
    co_return Error(UV_EEXIST);
  }
  co_return Result<void>{};
}

Task<Result<void>> MemoryClientStore::SetState(const ClientId& id, ClientState state) {
  auto it = records_.find(id);
  if (it == records_.end()) {
    co_return Error(UV_ENOENT);
  }
  it->second.state = state;
  co_return Result<void>{};
}

void MemoryRoutingStore::Expire() {
  const auto now = std::chrono::steady_clock::now();
  for (auto it = records_.begin(); it != records_.end();) {
    if (it->second.expires <= now) {
      it = records_.erase(it);
    } else {
      ++it;
    }
  }
}

Task<Result<void>> MemoryRoutingStore::Upsert(const SessionRecord& record) {
  Expire();
  Entry entry;
  entry.record = record;
  entry.expires = std::chrono::steady_clock::now() + record.ttl;
  records_[record.client] = std::move(entry);
  co_return Result<void>{};
}

Task<Result<SessionRecord>> MemoryRoutingStore::Lookup(const ClientId& id) {
  Expire();
  auto it = records_.find(id);
  if (it == records_.end()) {
    co_return Error(UV_ENOENT);
  }
  co_return it->second.record;
}

Task<Result<void>> MemoryRoutingStore::Touch(const ClientId& id, std::chrono::milliseconds ttl) {
  Expire();
  auto it = records_.find(id);
  if (it == records_.end()) {
    co_return Error(UV_ENOENT);
  }
  it->second.record.ttl = ttl;
  it->second.expires = std::chrono::steady_clock::now() + ttl;
  co_return Result<void>{};
}

Task<Result<void>> MemoryRoutingStore::Remove(const SessionId& session) {
  for (auto it = records_.begin(); it != records_.end();) {
    if (it->second.record.session == session) {
      it = records_.erase(it);
    } else {
      ++it;
    }
  }
  co_return Result<void>{};
}

// ---------------------------------------------------------------------------
// 雪花发号
// ---------------------------------------------------------------------------

SnowflakeIds::SnowflakeIds(std::uint16_t node_id) : node_id_(static_cast<std::uint16_t>(node_id & 0x3ff)) {}

Result<ClientId> SnowflakeIds::Next() {
  constexpr std::uint32_t kSequenceMask = 0x0fff;  // 12 bit
  std::int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
  if (now_ms < last_ms_) {
    // 时钟回拨：绝不倒退发号（倒退还可能撞上已经持久化的 id），沿用上一毫秒
    // 继续把序列用满，用满就等时钟追上。
    now_ms = last_ms_;
  }
  if (now_ms == last_ms_) {
    sequence_ = (sequence_ + 1) & kSequenceMask;
    if (sequence_ == 0) {
      // 同一毫秒的 4096 个号用完了：等到下一毫秒（时钟回拨时就是等它追上）。
      while (now_ms <= last_ms_) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::system_clock::now().time_since_epoch())
                     .count();
      }
      last_ms_ = now_ms;
    }
  } else {
    last_ms_ = now_ms;
    sequence_ = 0;
  }
  const std::uint64_t id = (static_cast<std::uint64_t>(last_ms_ & 0x1ffffffffffLL) << 22) |
                           (static_cast<std::uint64_t>(node_id_) << 12) | sequence_;
  return ClientId::FromUint64(id);
}

// ---------------------------------------------------------------------------
// 票据签名
// ---------------------------------------------------------------------------

#if defined(UVPP_HAS_CRYPTO)
namespace {

namespace ticket_tags {
constexpr std::uint32_t kP2pSession = 0x40;
constexpr std::uint32_t kIssuer = 0x41;
constexpr std::uint32_t kPeer = 0x42;
constexpr std::uint32_t kFileId = 0x43;
constexpr std::uint32_t kBlockId = 0x44;
constexpr std::uint32_t kExpires = 0x45;
constexpr std::uint32_t kExtra = 0x46;
constexpr std::uint32_t kKeyId = 0x47;
}  // namespace ticket_tags

std::string HmacSha256(std::string_view key, std::string_view data) {
  std::string mac(32, '\0');
  unsigned int length = 0;
  ::HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
         reinterpret_cast<const unsigned char*>(data.data()), data.size(),
         reinterpret_cast<unsigned char*>(mac.data()), &length);
  mac.resize(length);
  return mac;
}

std::string Base64Url(std::string_view raw) {
  std::string out;
  Base64Encode(&out, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(raw.data()),
                                                   raw.size()),
               /*url_safe=*/true, /*padding=*/false);
  return out;
}

Result<std::string> FromBase64Url(std::string_view text) {
  std::vector<std::uint8_t> raw;
  int rc = Base64Decode(&raw, text);
  if (rc < 0) {
    return Error(UV_EPROTO);
  }
  return std::string(reinterpret_cast<const char*>(raw.data()), raw.size());
}

}  // namespace

Result<std::shared_ptr<HmacTicketSigner>> HmacTicketSigner::Create(std::string_view current_key,
                                                                  std::string_view previous_key) {
  if (current_key.empty()) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<HmacTicketSigner>(
      new HmacTicketSigner(std::string(current_key), std::string(previous_key)));
}

HmacTicketSigner::HmacTicketSigner(std::string current, std::string previous)
    : current_(std::move(current)), previous_(std::move(previous)) {}

Result<std::string> HmacTicketSigner::Sign(const TicketClaims& claims, std::int64_t now_unix) {
  if (claims.expires_unix <= now_unix) {
    return Error(UV_EINVAL);
  }
  std::string payload;
  tlv::Writer writer(&payload);
  writer.WriteBytes(ticket_tags::kP2pSession, claims.p2p_session_id);
  writer.WriteBytes(ticket_tags::kIssuer,
                    std::string_view(reinterpret_cast<const char*>(claims.issuer.bytes.data()), 8));
  writer.WriteBytes(ticket_tags::kPeer,
                    std::string_view(reinterpret_cast<const char*>(claims.peer.bytes.data()), 8));
  writer.WriteString(ticket_tags::kFileId, claims.file_id);
  writer.WriteUint(ticket_tags::kBlockId, claims.block_id);
  writer.WriteUint(ticket_tags::kExpires, static_cast<std::uint64_t>(claims.expires_unix));
  if (!claims.extra.empty()) {
    writer.WriteString(ticket_tags::kExtra, claims.extra);
  }
  // kid=1 是当前密钥，0 是上一代：轮换期间两把都能验，新签的只用新的。
  writer.WriteUint(ticket_tags::kKeyId, 1);
  if (!writer.ok()) {
    return Error(UV_EMSGSIZE);
  }
  const std::string mac = HmacSha256(current_, payload);
  return Base64Url(payload) + "." + Base64Url(mac);
}

Result<TicketClaims> HmacTicketSigner::Verify(std::string_view ticket, std::int64_t now_unix) {
  const std::size_t dot = ticket.find('.');
  if (dot == std::string_view::npos) {
    return Error(UV_EPROTO);
  }
  auto payload = FromBase64Url(ticket.substr(0, dot));
  auto mac = FromBase64Url(ticket.substr(dot + 1));
  if (!payload || !mac) {
    return Error(UV_EPROTO);
  }
  auto map = tlv::Map::Parse(*payload, tlv::Limits{}, /*allow_repeated=*/true);
  if (!map) {
    return Error(UV_EPROTO);
  }
  const std::uint64_t kid = map->GetUint(ticket_tags::kKeyId, 1);
  const std::string* key = kid == 1 ? &current_ : &previous_;
  if (key->empty()) {
    return Error(UV_EACCES);
  }
  const std::string expected = HmacSha256(*key, *payload);
  if (expected.size() != mac->size() ||
      CRYPTO_memcmp(expected.data(), mac->data(), expected.size()) != 0) {
    return Error(UV_EACCES);
  }
  TicketClaims claims;
  auto session = map->GetBytes(ticket_tags::kP2pSession);
  auto issuer = map->GetBytes(ticket_tags::kIssuer);
  auto peer = map->GetBytes(ticket_tags::kPeer);
  auto expires = map->GetUint(ticket_tags::kExpires);
  if (!session || session->size() != 16 || !issuer || issuer->size() != 8 || !peer ||
      peer->size() != 8 || !expires) {
    return Error(UV_EPROTO);
  }
  claims.p2p_session_id = std::string(*session);
  std::memcpy(claims.issuer.bytes.data(), issuer->data(), 8);
  std::memcpy(claims.peer.bytes.data(), peer->data(), 8);
  claims.file_id = StringField(*map, ticket_tags::kFileId);
  claims.block_id = static_cast<std::uint32_t>(map->GetUint(ticket_tags::kBlockId, 0));
  claims.expires_unix = static_cast<std::int64_t>(*expires);
  claims.extra = StringField(*map, ticket_tags::kExtra);
  if (claims.expires_unix <= now_unix) {
    return Error(UV_EACCES);
  }
  return claims;
}
#endif  // UVPP_HAS_CRYPTO

// ---------------------------------------------------------------------------
// 应用层帧加密与密钥轮转（v3.56）
// ---------------------------------------------------------------------------

struct FrameCipher {
  std::array<std::uint8_t, 32> c2s{};
  std::array<std::uint8_t, 32> s2c{};
  std::uint64_t send_counter = 0;
  std::uint64_t recv_counter = 0;
  bool enabled = false;
};

std::shared_ptr<FrameCipher> MakeFrameCipher(std::string_view key, int* error) {
#if defined(UVPP_HAS_CRYPTO)
  if (key.empty()) {
    if (error != nullptr) *error = 0;
    return nullptr;
  }
  if (key.size() != 32) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  auto cipher = std::make_shared<FrameCipher>();
  const std::string c2s_key = HmacSha256(key, "uvpp-signaling-c2s");
  const std::string s2c_key = HmacSha256(key, "uvpp-signaling-s2c");
  std::memcpy(cipher->c2s.data(), c2s_key.data(), 32);
  std::memcpy(cipher->s2c.data(), s2c_key.data(), 32);
  cipher->enabled = true;
  if (error != nullptr) *error = 0;
  return cipher;
#else
  (void)key;
  if (!key.empty() && error != nullptr) *error = UV_ENOTSUP;
  return nullptr;
#endif
}

#if defined(UVPP_HAS_CRYPTO)
std::string FrameAad(const Envelope& envelope) {
  std::string aad = "uvpp-signaling-frame";
  aad.push_back(static_cast<char>(envelope.version));
  aad.push_back(static_cast<char>(envelope.type));
  aad.push_back(static_cast<char>(envelope.flags & ~flags::kEncrypted));
  PutU32(aad, envelope.seq);
  PutU32(aad, envelope.ack);
  PutU32(aad, envelope.request_id);
  return aad;
}

void MakeNonce(std::uint64_t counter, std::uint8_t out[12]) {
  std::memset(out, 0, 12);
  for (int i = 0; i < 8; ++i) {
    out[4 + i] = static_cast<std::uint8_t>((counter >> (8 * (7 - i))) & 0xff);
  }
}

int AesGcmSeal(const std::uint8_t key[32], const std::uint8_t nonce[12],
               std::string_view aad, std::string_view plaintext, std::string* out) {
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) return UV_ENOMEM;
  int rc = UV_EPROTO;
  int len = 0;
  if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1 ||
      EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, nonce) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  if (!aad.empty() &&
      EVP_EncryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(aad.data()),
                        static_cast<int>(aad.size())) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  std::string ciphertext(plaintext.size() + 16, '\0');
  int produced = 0;
  if (!plaintext.empty() &&
      EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(ciphertext.data()), &len,
                        reinterpret_cast<const unsigned char*>(plaintext.data()),
                        static_cast<int>(plaintext.size())) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  produced += len;
  if (EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(ciphertext.data()) + produced,
                          &len) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  produced += len;
  if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16,
                          ciphertext.data() + produced) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  ciphertext.resize(static_cast<std::size_t>(produced) + 16);
  *out = std::move(ciphertext);
  EVP_CIPHER_CTX_free(ctx);
  return 0;
}

int AesGcmOpen(const std::uint8_t key[32], const std::uint8_t nonce[12],
               std::string_view aad, std::string_view wire, std::string* out) {
  if (wire.size() < 16) return UV_EPROTO;
  const std::string_view ciphertext = wire.substr(0, wire.size() - 16);
  const unsigned char* tag = reinterpret_cast<const unsigned char*>(wire.data() + ciphertext.size());
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) return UV_ENOMEM;
  int rc = UV_EPROTO;
  int len = 0;
  if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1 ||
      EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, nonce) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  if (!aad.empty() &&
      EVP_DecryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(aad.data()),
                        static_cast<int>(aad.size())) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  std::string plaintext(ciphertext.size(), '\0');
  int produced = 0;
  if (!ciphertext.empty() &&
      EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(plaintext.data()), &len,
                        reinterpret_cast<const unsigned char*>(ciphertext.data()),
                        static_cast<int>(ciphertext.size())) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  produced += len;
  if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, const_cast<unsigned char*>(tag)) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  if (EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(plaintext.data()) + produced,
                          &len) != 1) {
    EVP_CIPHER_CTX_free(ctx);
    return rc;
  }
  produced += len;
  plaintext.resize(static_cast<std::size_t>(produced));
  *out = std::move(plaintext);
  EVP_CIPHER_CTX_free(ctx);
  return 0;
}
#endif  // UVPP_HAS_CRYPTO

int SealEnvelope(FrameCipher* cipher, bool server_to_client, Envelope* envelope) {
  if (cipher == nullptr || !cipher->enabled || envelope->encrypted()) {
    return 0;
  }
#if defined(UVPP_HAS_CRYPTO)
  const auto& key = server_to_client ? cipher->s2c : cipher->c2s;
  std::uint8_t nonce[12];
  MakeNonce(cipher->send_counter, nonce);
  const std::string aad = FrameAad(*envelope);
  std::string sealed;
  const int rc = AesGcmSeal(key.data(), nonce, aad, envelope->body, &sealed);
  if (rc < 0) return rc;
  ++cipher->send_counter;
  envelope->flags = static_cast<std::uint8_t>(envelope->flags | flags::kEncrypted);
  envelope->body = std::move(sealed);
  return 0;
#else
  (void)server_to_client;
  (void)envelope;
  return UV_ENOTSUP;
#endif
}

int OpenEnvelope(FrameCipher* cipher, bool server_to_client, Envelope* envelope) {
  const bool enabled = cipher != nullptr && cipher->enabled;
  if (!enabled) {
    // 没配密钥却收到密文帧：不猜，按协议错误断开。
    if (envelope->encrypted()) return UV_EPROTO;
    return 0;
  }
  if (!envelope->encrypted()) {
    return UV_EPROTO;  // 已启用加密时明文帧是降级攻击
  }
#if defined(UVPP_HAS_CRYPTO)
  const auto& key = server_to_client ? cipher->s2c : cipher->c2s;
  std::uint8_t nonce[12];
  MakeNonce(cipher->recv_counter, nonce);
  const std::string aad = FrameAad(*envelope);
  std::string plaintext;
  const int rc = AesGcmOpen(key.data(), nonce, aad, envelope->body, &plaintext);
  if (rc < 0) return rc;
  ++cipher->recv_counter;
  envelope->flags = static_cast<std::uint8_t>(envelope->flags & ~flags::kEncrypted);
  envelope->body = std::move(plaintext);
  return 0;
#else
  (void)server_to_client;
  (void)envelope;
  return UV_ENOTSUP;
#endif
}

namespace detail {

// ---------------------------------------------------------------------------
// ServerImpl：监听、路由表、离线队列
// ---------------------------------------------------------------------------

struct SessionImpl;

struct ServerImpl : public std::enable_shared_from_this<ServerImpl> {
  /// 每个客户端一份的服务端状态。**跟 ClientId 走，不跟连接走**：seq 连续、
  /// 未确认的可靠消息、去重窗口都必须跨重连存活，否则「续传」和「去重」不成立。
  struct ClientSlot {
    std::uint32_t next_seq = 1;
    std::uint32_t last_ack = 0;
    /// 已分配 seq、尚未被 ack 的可靠消息，按 seq 升序。在线时它们是「在途」，
    /// 离线时它们就是「待补发」——同一份数据，两种解释。
    std::deque<Queued> pending;
    std::deque<std::uint32_t> dedupe;
    std::weak_ptr<Session> live;
  };

  Loop* loop = nullptr;
  ServerOptions options;
  ServerDependencies deps;
  std::shared_ptr<StreamServer> streams;
  std::map<ClientId, ClientSlot> slots;
  ServerStats stats;
  std::vector<std::weak_ptr<Session>> sessions;
  bool serving = false;

  ClientSlot& Slot(const ClientId& id) { return slots[id]; }

  /// 入队并守住上限：超了丢最旧的**非 control** 消息（并且是记数丢，不静默）。
  void Enqueue(ClientSlot& slot, Queued queued) {
    slot.pending.push_back(std::move(queued));
    const std::size_t limit = options.offline_queue == 0 ? 1 : options.offline_queue;
    while (slot.pending.size() > limit) {
      auto victim = std::find_if(slot.pending.begin(), slot.pending.end(),
                                 [](const Queued& queued_item) {
                                   return !queued_item.envelope.control();
                                 });
      if (victim == slot.pending.end()) {
        victim = slot.pending.begin();
      }
      slot.pending.erase(victim);
      ++stats.offline_dropped;
    }
  }

  /// 取出 seq 在 |after| 之后、还没过 TTL 的消息（原 seq、原字节）。
  std::vector<Envelope> TakeReplay(ClientSlot& slot, std::uint32_t after) {
    std::vector<Envelope> replay;
    const auto cutoff = std::chrono::steady_clock::now() - options.offline_ttl;
    for (auto it = slot.pending.begin(); it != slot.pending.end();) {
      if (it->at < cutoff || !SeqAfter(it->envelope.seq, after)) {
        it = slot.pending.erase(it);
        continue;
      }
      replay.push_back(it->envelope);
      ++it;
    }
    return replay;
  }

  std::vector<std::shared_ptr<Session>> LiveSessions() {
    std::vector<std::shared_ptr<Session>> live;
    live.reserve(sessions.size());
    for (auto it = sessions.begin(); it != sessions.end();) {
      auto session = it->lock();
      if (!session) {
        it = sessions.erase(it);
        continue;
      }
      live.push_back(std::move(session));
      ++it;
    }
    return live;
  }

  /// |wrap_tls| = false 用于 ServeStream()：调用方已经终结了 TLS（如 WSS Upgrade）。
  Task<void> Handle(std::shared_ptr<Stream> stream, bool wrap_tls = true);

  /// ServeStream() 接管的流（weak）：Shutdown()/Close() 宽限期到后要能强关它们。
  std::vector<std::weak_ptr<Stream>> attached;
};

// ---------------------------------------------------------------------------
// SessionImpl：一条连接的读循环 + 写循环 + 状态机
// ---------------------------------------------------------------------------

struct SessionImpl : public std::enable_shared_from_this<SessionImpl> {
  std::shared_ptr<ServerImpl> server;
  std::shared_ptr<Stream> stream;
  std::weak_ptr<Session> owner;
  FrameReader reader;
  std::shared_ptr<Channel<Outgoing>> out;
  CancelSource cancel;
  std::uint32_t peer_seq = 0;
  ClientId client_id;
  SessionId session_id;
  UserId user;
  bool ready = false;
  bool closing = false;
  std::size_t replayed = 0;
  /// 这条连接的对端地址（KCP 下是观察到的出口 IP:port，不是客户端自述）。
  Endpoint peer;
  /// 客户端上报的可达性；`observed` 由服务端填。
  bool have_reachability = false;
  Reachability reachability;
  /// v3.55：协商后的能力（hello.caps ∩ server.options.caps）。
  Caps negotiated_caps;
  /// v3.56：应用层帧加密与密钥编号。
  std::shared_ptr<FrameCipher> cipher;
  /// 密钥轮转期间保留旧密钥解密：客户端处理 rekey 前已在途的旧密钥帧
  /// 仍然合法；收到新密钥 ack 后立刻丢弃，不接受长期降级。
  std::shared_ptr<FrameCipher> previous_cipher;
  std::uint32_t key_id = 0;

  SessionImpl(std::shared_ptr<ServerImpl> server_in, std::shared_ptr<Stream> stream_in)
      : server(std::move(server_in)),
        stream(std::move(stream_in)),
        reader(server->options.max_message_bytes),
        out(std::make_shared<Channel<Outgoing>>(64)),
        cancel(server->loop) {
    cipher = MakeFrameCipher(server->options.cipher_key, nullptr);
  }

  Loop* loop() const noexcept { return server->loop; }

  ServerImpl::ClientSlot* Slot() {
    if (!client_id.valid()) {
      return nullptr;
    }
    return &server->Slot(client_id);
  }

  std::uint32_t NextSeq() {
    if (auto* slot = Slot()) {
      return slot->next_seq++;
    }
    return local_seq_++;
  }

  std::uint32_t last_ack() const noexcept {
    if (!client_id.valid()) {
      return 0;
    }
    auto it = server->slots.find(client_id);
    return it == server->slots.end() ? 0 : it->second.last_ack;
  }

  std::uint32_t next_seq() const noexcept {
    if (!client_id.valid()) {
      return local_seq_;
    }
    auto it = server->slots.find(client_id);
    return it == server->slots.end() ? 1 : it->second.next_seq;
  }

  // --- 出帧 ---------------------------------------------------------------

  Result<void> PostRaw(Envelope envelope, bool close_after = false) {
    if (closing) {
      return Error(UV_EPIPE);
    }
    envelope.version = kProtocolVersion;
    envelope.ack = peer_seq;
    if (close_after) {
      closing = true;
    }
    const int seal_rc = SealEnvelope(cipher.get(), /*server_to_client=*/true, &envelope);
    if (seal_rc < 0) {
      return Error(seal_rc);
    }
    auto queued = out->TrySend(Outgoing{std::move(envelope), close_after});
    if (!queued) {
      // 队列满 = 对端不读。等它只会拖垮整个节点，所以直接关。
      stream->Close();
      closing = true;
      return queued;
    }
    return Result<void>{};
  }

  Result<void> Post(Envelope envelope, bool close_after = false) {
    if (closing) {
      return Error(UV_EPIPE);
    }
    envelope.version = kProtocolVersion;
    envelope.seq = NextSeq();
    envelope.ack = peer_seq;
    // 可靠 + 不是应答：进在途表，等 ack 出队，断线时自然成为待补发。
    if (envelope.reliable() && !envelope.response()) {
      if (auto* slot = Slot()) {
        server->Enqueue(*slot, Queued{envelope, std::chrono::steady_clock::now()});
      }
    }
    return PostRaw(std::move(envelope), close_after);
  }

  Result<void> SendMessage(const Message& message, std::uint8_t flags) {
    Envelope envelope = MakeEnvelope(message);
    envelope.flags = flags;
    return Post(std::move(envelope));
  }

  void SendError(Status status, std::uint32_t request_id, std::string detail = {}) {
    ErrorReply error;
    error.status = status;
    error.detail = std::move(detail);
    Envelope envelope = MakeEnvelope(error);
    envelope.flags = flags::kControl;
    envelope.request_id = request_id;
    Post(std::move(envelope));
  }

  /// 回错误但**不关**连接，并打上 `kResponse`：这是"你这条消息不合法"，
  /// 不是"链路坏了"。请求方 `Request()` 靠 `kResponse` 配对，缺这一位就只能等超时——
  /// 把一个可以立即纠正的调用错误，变成一次 5 秒的挂起。
  void SendErrorResponse(Status status, std::uint32_t request_id, std::string detail = {}) {
    ErrorReply error;
    error.status = status;
    error.detail = std::move(detail);
    Envelope envelope = MakeEnvelope(error);
    envelope.flags = static_cast<std::uint8_t>(flags::kControl | flags::kResponse);
    envelope.request_id = request_id;
    Post(std::move(envelope));
  }

  /// 回错误并关连接：握手阶段的致命错误（版本不对、token 不对）都属于这类。
  void Reject(Status status, std::uint32_t request_id, std::string detail = {}) {
    ++server->stats.rejected;
    ErrorReply error;
    error.status = status;
    error.detail = std::move(detail);
    Envelope envelope = MakeEnvelope(error);
    envelope.flags = flags::kControl;
    envelope.request_id = request_id;
    Post(std::move(envelope), /*close_after=*/true);
  }

  void RequestClose(ByeReason reason, std::string detail = {}) {
    if (closing) {
      return;
    }
    Bye bye;
    bye.reason = reason;
    bye.detail = std::move(detail);
    Envelope envelope = MakeEnvelope(bye);
    envelope.flags = flags::kControl;
    Post(std::move(envelope), /*close_after=*/true);
  }

  // --- 去重 ---------------------------------------------------------------

  bool SeenRequest(std::uint32_t request_id) {
    auto* slot = Slot();
    if (slot == nullptr || request_id == 0) {
      return false;
    }
    const std::size_t window = server->options.dedupe_window;
    auto found = std::find(slot->dedupe.begin(), slot->dedupe.end(), request_id);
    if (found != slot->dedupe.end()) {
      ++server->stats.duplicates;
      return true;
    }
    slot->dedupe.push_back(request_id);
    while (slot->dedupe.size() > (window == 0 ? 1 : window)) {
      slot->dedupe.pop_front();
    }
    return false;
  }

  // --- 循环 ---------------------------------------------------------------

  Task<void> Run() {
    // 帧里必须自己持有一个强引用：`Run` 只保存 `this`，一旦 `Session` 门面
    // （或者上层 handler）先走掉，读/写循环收尾时就会踩到已经释放的 impl。
    const std::shared_ptr<SessionImpl> self = shared_from_this();
    // 写循环是唯一的写者：所有出帧都走 out 队列，seq 顺序 == 线序，也不会有半帧交错。
    // 读循环决定连接寿命；它退出后关掉队列，写循环把剩下的帧（多半是 bye）刷完再退。
    auto drain = std::make_shared<CancelSource>(loop());
    auto drained = std::make_shared<std::atomic<bool>>(false);
    TaskGroup group(loop());
    group.Spawn(WriteLoop(drain->Token()));
    co_await ReadLoop();
    out->Close();
    UVPP_GO(loop(), DrainWatchdog(drained, drain, server->options.shutdown_grace, cancel.Token()));
    co_await group;
    drained->store(true);
    drain->Cancel();  // 让还在睡的看门狗立刻收摊
    Finish();
  }

  Task<void> WriteLoop(CancelToken token) {
    // 回调只拿 `this`，不 `shared_from_this()`：`Run()` 的帧里有 `self` 覆盖整条
    // 写循环（`group` 就是在那个帧里 join 的），所以 `this` 在回调可能被调用的
    // 一切时刻都有效。反过来，让这个 `std::function` 再持有一个强引用，会让 impl
    // 的引用计数在写循环收尾时正好多减一次——ASan 报的是 `~Session` 上的
    // heap-use-after-free：门面还活着，它指向的对象却已经没了。规则：协程帧里用到
    // 的对象由帧持有，不要让传出去的回调替它续命。
    co_await RunWriter(
        stream, out,
        [this](std::size_t bytes) {
          server->stats.frames_out++;
          server->stats.bytes_out += bytes;
        },
        std::move(token));
  }

  Result<void> StartRekey() {
    if (!cipher) {
      return Error(UV_ENOTSUP);
    }
    std::string new_key(32, '\0');
    if (RandomBytes(new_key.data(), new_key.size()) != 0) {
      return Error(UV_EIO);
    }
    int err = 0;
    auto next = MakeFrameCipher(new_key, &err);
    if (!next) {
      return Error(err != 0 ? err : UV_EINVAL);
    }
    const std::uint32_t next_id = key_id + 1;
    Rekey rekey;
    rekey.key_id = next_id;
    rekey.key = new_key;
    Envelope envelope = MakeEnvelope(rekey);
    envelope.flags = static_cast<std::uint8_t>(flags::kControl);
    auto posted = Post(std::move(envelope));
    if (!posted) {
      return posted;
    }
    previous_cipher = cipher;
    cipher = std::move(next);
    key_id = next_id;
    return Result<void>();
  }

  Task<void> ReadLoop();
  Task<void> Dispatch(const Envelope& envelope);
  Task<void> OnAllocate(const Envelope& envelope);
  Task<void> OnHello(const Envelope& envelope);
  Task<void> OnHeartbeat(const Envelope& envelope);
  void OnAck(const Envelope& envelope);
  void OnResume(const Envelope& envelope);
  Task<void> OnReachability(const Envelope& envelope);
  Task<void> OnService(const Envelope& envelope);

  Task<void> Greet(const Hello& hello, const UserId& user_id, const ClientId& id,
                   std::uint32_t request_id);

  void Finish();

  /// 等这条会话的连接真的关掉（bye 刷完之后它自己会关）。
  Task<void> WaitClosed(CancelToken token) { co_await stream->WaitClosed(token); }

  std::uint32_t local_seq_ = 1;
};

// ---------------------------------------------------------------------------
// SessionImpl：状态机
// ---------------------------------------------------------------------------

Task<void> SessionImpl::ReadLoop() {
  for (;;) {
    bool timed_out = false;
    Result<Envelope> frame = Error(UV_EOF);
    if (server->options.idle_timeout.count() > 0) {
      Deadline idle(loop(), server->options.idle_timeout, cancel.Token());
      frame = co_await reader.Read(*stream, idle.Token());
      timed_out = idle.expired() && !cancel.cancelled();
    } else {
      frame = co_await reader.Read(*stream, cancel.Token());
    }
    if (!frame) {
      if (IsError(frame, UV_EOF) || cancel.cancelled()) {
        break;
      }
      if (timed_out) {
        RequestClose(ByeReason::kIdleTimeout);
        // 让写循环把 bye 发完：读已经失败，但写还在跑。
        co_await SleepFor(std::chrono::milliseconds(1));
        break;
      }
      ++server->stats.malformed;
      // 帧层坏了（长度前缀自相矛盾 / 超限）：不试图继续读，直说再关。
      RequestClose(ByeReason::kProtocolError);
      co_await SleepFor(std::chrono::milliseconds(1));
      break;
    }
    if (OpenEnvelope(cipher.get(), /*server_to_client=*/false, &*frame) < 0) {
      bool recovered = false;
      if (previous_cipher != nullptr) {
        Envelope old_frame = *frame;
        if (OpenEnvelope(previous_cipher.get(), /*server_to_client=*/false, &old_frame) >= 0) {
          *frame = std::move(old_frame);
          recovered = true;
        }
      }
      if (!recovered) {
        ++server->stats.malformed;
        RequestClose(ByeReason::kProtocolError);
        co_await SleepFor(std::chrono::milliseconds(1));
        break;
      }
    }
    ++server->stats.bytes_in;
    co_await Dispatch(*frame);
    if (closing) {
      break;
    }
  }
  co_return;
}

Task<void> SessionImpl::OnReachability(const Envelope& envelope) {
  auto parsed = ParseMessage(envelope);
  if (!parsed) {
    ++server->stats.malformed;
    SendErrorResponse(Status::kBadRequest, envelope.request_id);
    co_return;
  }
  auto* reach = std::get_if<Reachability>(&*parsed);
  if (reach == nullptr) {
    SendErrorResponse(Status::kBadRequest, envelope.request_id);
    co_return;
  }
  // 形状校验在服务端做，因为「一条用不了的可达性」比「没有可达性」更糟：前者会让
  // 别人去连一个不存在的端口。三种情形各自必须带哪一半，见 `ReachabilityKind`。
  const bool address_required = reach->kind != ReachabilityKind::kNatted;
  if (!reach->local.valid() || reach->local.port() == 0) {
    SendErrorResponse(Status::kBadRequest, envelope.request_id);
    co_return;
  }
  if (address_required && (!reach->address.valid() || reach->address.port() == 0)) {
    SendErrorResponse(Status::kBadRequest, envelope.request_id);
    co_return;
  }
  reachability = *reach;
  reachability.observed = peer;
  have_reachability = true;
  ++server->stats.reachability_reports;

  Message reply = ReachabilityOk{peer};
  Envelope out = MakeEnvelope(reply);
  out.request_id = envelope.request_id;
  out.flags = static_cast<std::uint8_t>(flags::kResponse | flags::kControl);
  auto sent = PostRaw(std::move(out));
  if (!sent) {
    closing = true;
  }
  co_return;
}

Task<void> SessionImpl::Dispatch(const Envelope& envelope) {
  ++server->stats.frames_in;
  if (envelope.version != kProtocolVersion) {
    Reject(Status::kVersionUnsupported, envelope.request_id);
    co_return;
  }
  if (SeqAfter(envelope.seq, peer_seq)) {
    peer_seq = envelope.seq;
  }

  if (!ready) {
    if (envelope.type == MessageType::kAllocateClientId) {
      co_await OnAllocate(envelope);
      co_return;
    }
    if (envelope.type == MessageType::kHello) {
      co_await OnHello(envelope);
      co_return;
    }
    // 握手之前只有申领和 hello：其他一律 kNotReady（连接留着，客户端可以补上）。
    SendError(Status::kNotReady, envelope.request_id);
    co_return;
  }

  switch (envelope.type) {
    case MessageType::kHeartbeat:
      co_await OnHeartbeat(envelope);
      co_return;
    case MessageType::kAck:
      OnAck(envelope);
      co_return;
    case MessageType::kResume:
      OnResume(envelope);
      co_return;
    case MessageType::kReachability:
      co_await OnReachability(envelope);
      co_return;
    case MessageType::kRekey: {
      auto parsed = ParseMessage(envelope);
      if (!parsed) {
        SendErrorResponse(Status::kBadRequest, envelope.request_id);
        co_return;
      }
      auto* rekey = std::get_if<Rekey>(&*parsed);
      if (rekey == nullptr || !rekey->ack || rekey->key_id != key_id) {
        SendErrorResponse(Status::kBadRequest, envelope.request_id);
        co_return;
      }
      previous_cipher.reset();
      co_return;
    }
    case MessageType::kBye:
      // 对端主动走：不回头再发一个 bye。
      closing = true;
      co_return;
    case MessageType::kHello:
      co_await OnHello(envelope);
      co_return;
    default:
      break;
  }

  // 业务消息：request_id 是「副作用坐标」，重复到达就不执行第二遍。
  if (!envelope.response() && envelope.request_id != 0 && SeenRequest(envelope.request_id)) {
    SendError(Status::kDuplicate, envelope.request_id);
    co_return;
  }
  co_await OnService(envelope);
}

Task<void> SessionImpl::OnAllocate(const Envelope& envelope) {
  auto parsed = ParseMessage(envelope);
  if (!parsed) {
    ++server->stats.malformed;
    Reject(Status::kUnsupported, envelope.request_id);
    co_return;
  }
  auto* allocate = std::get_if<AllocateClientId>(&*parsed);
  if (allocate == nullptr || allocate->token.empty()) {
    Reject(Status::kTokenRejected, envelope.request_id);
    co_return;
  }
  auto verified = co_await server->deps.auth->Verify(allocate->token, nullptr);
  if (!verified) {
    Reject(Status::kTokenRejected, envelope.request_id);
    co_return;
  }

  ClientId id;
  if (!allocate->device_hint.empty()) {
    auto existing = co_await server->deps.clients->FindByDevice(*verified, allocate->device_hint);
    if (existing && existing->state == ClientState::kActive) {
      id = existing->id;
    }
  }
  if (!id.valid()) {
    auto made = server->deps.ids->Next();
    if (!made) {
      Reject(Status::kQuotaExceeded, envelope.request_id);
      co_return;
    }
    ClientRecord record;
    record.id = *made;
    record.user = *verified;
    record.device_hint = allocate->device_hint;
    record.state = ClientState::kActive;
    record.created_unix = NowUnix();
    auto inserted = co_await server->deps.clients->Insert(record);
    if (!inserted) {
      Reject(Status::kQuotaExceeded, envelope.request_id);
      co_return;
    }
    id = record.id;
  }

  client_id = id;
  user = *verified;

  AllocateClientId reply;
  reply.client_id = id;
  Envelope out_envelope = MakeEnvelope(reply);
  out_envelope.flags = static_cast<std::uint8_t>(flags::kControl | flags::kResponse);
  out_envelope.request_id = envelope.request_id;
  Post(std::move(out_envelope));
  co_return;
}

Task<void> SessionImpl::OnHello(const Envelope& envelope) {
  auto parsed = ParseMessage(envelope);
  if (!parsed) {
    ++server->stats.malformed;
    Reject(Status::kUnsupported, envelope.request_id);
    co_return;
  }
  auto* hello = std::get_if<Hello>(&*parsed);
  if (hello == nullptr) {
    Reject(Status::kUnsupported, envelope.request_id);
    co_return;
  }
  if (hello->token.empty()) {
    Reject(Status::kTokenRejected, envelope.request_id);
    co_return;
  }

  UserId user_id;
  ClientId id = hello->client_id;
  if (id.valid()) {
    // 「我回来了」：token 必须真的属于这个 client_id，否则拿到别人 token 的人
    // 就能接管别人的会话。
    auto verified = co_await server->deps.auth->Verify(hello->token, &id);
    if (!verified) {
      Reject(Status::kTokenRejected, envelope.request_id);
      co_return;
    }
    auto found = co_await server->deps.clients->Find(id);
    if (!found || found->state != ClientState::kActive) {
      Reject(Status::kClientUnknown, envelope.request_id);
      co_return;
    }
    if (found->user != *verified) {
      Reject(Status::kTokenRejected, envelope.request_id);
      co_return;
    }
    user_id = *verified;
  } else {
    auto verified = co_await server->deps.auth->Verify(hello->token, nullptr);
    if (!verified) {
      Reject(Status::kTokenRejected, envelope.request_id);
      co_return;
    }
    user_id = *verified;
    if (!hello->device_hint.empty()) {
      auto existing = co_await server->deps.clients->FindByDevice(user_id, hello->device_hint);
      if (existing && existing->state == ClientState::kActive) {
        id = existing->id;
      }
    }
    if (!id.valid()) {
      auto made = server->deps.ids->Next();
      if (!made) {
        Reject(Status::kQuotaExceeded, envelope.request_id);
        co_return;
      }
      ClientRecord record;
      record.id = *made;
      record.user = user_id;
      record.device_hint = hello->device_hint;
      record.state = ClientState::kActive;
      record.created_unix = NowUnix();
      auto inserted = co_await server->deps.clients->Insert(record);
      if (!inserted) {
        Reject(Status::kQuotaExceeded, envelope.request_id);
        co_return;
      }
      id = record.id;
    }
  }

  co_await Greet(*hello, user_id, id, envelope.request_id);
}

Task<void> SessionImpl::Greet(const Hello& hello, const UserId& user_id, const ClientId& id,
                              std::uint32_t request_id) {
  client_id = id;
  user = user_id;
  negotiated_caps = IntersectCaps(hello.caps, server->options.caps);

  SessionId fresh;
  for (std::size_t half = 0; half < 2; ++half) {
    std::uint64_t random = 0;
    if (RandomUInt64(&random) != 0) {
      Reject(Status::kUnsupported, request_id, "no entropy");
      co_return;
    }
    for (std::size_t byte = 0; byte < 8; ++byte) {
      fresh.bytes[half * 8 + byte] =
          static_cast<std::uint8_t>((random >> (8 * (7 - byte))) & 0xff);
    }
  }
  session_id = fresh;
  ready = true;

  auto* slot = Slot();
  if (slot == nullptr) {
    Reject(Status::kUnsupported, request_id);
    co_return;
  }
  slot->live = owner;

  SessionRecord record;
  record.session = session_id;
  record.client = client_id;
  record.node = server->options.node;
  record.ttl = std::chrono::milliseconds(server->options.heartbeat.count() * 5 / 2);
  auto upserted = co_await server->deps.routing->Upsert(record);
  if (!upserted) {
    Reject(Status::kQuotaExceeded, request_id, "routing store");
    co_return;
  }

  HelloOk ok;
  ok.session_id = session_id;
  ok.client_id = client_id;
  ok.heartbeat_ms = static_cast<std::uint32_t>(server->options.heartbeat.count());
  ok.max_message_bytes = static_cast<std::uint32_t>(server->options.max_message_bytes);
  ok.stun = server->options.stun_servers;
  ok.turn = server->options.turn_servers;
  ok.policy = server->options.policy;
  ok.caps = negotiated_caps;
  ok.node = server->options.node;
  ok.server_seq = slot->next_seq;
  Envelope greeting = MakeEnvelope(ok);
  greeting.flags = static_cast<std::uint8_t>(flags::kControl | flags::kResponse);
  greeting.request_id = request_id;
  Post(std::move(greeting));

  // 续传：不同节点的 seq 不连续，跨节点时从队列头补（客户端会照单全收）。
  std::uint32_t after = hello.last_server_seq;
  if (!hello.node.empty() && hello.node != server->options.node) {
    after = 0;
  }
  if (SeqAfter(after, slot->next_seq)) {
    after = slot->next_seq - 1;  // 编造的「我收到了第 1000 条」不许压掉整个队列
  }
  auto replay = server->TakeReplay(*slot, after);
  for (Envelope& envelope : replay) {
    PostRaw(std::move(envelope));
    ++replayed;
    ++server->stats.offline_replayed;
  }
  // 共享离线队列（跨节点/全局离线）：按 seq 有界重放，落后于客户端已确认位点的
  // 条目直接丢弃（与本地 TakeReplay 同一判据），随后清空该客户端的队列。
  if (server->deps.offline) {
    auto stored = co_await server->deps.offline->Replay(client_id, kSharedOfflineLimit);
    if (stored) {
      for (Envelope& envelope : *stored) {
        if (!SeqAfter(envelope.seq, after)) {
          continue;
        }
        PostRaw(std::move(envelope));
        ++replayed;
        ++server->stats.offline_replayed;
      }
      co_await server->deps.offline->Clear(client_id);
    }
  }
  ++server->stats.handshakes;
  co_return;
}

Task<void> SessionImpl::OnHeartbeat(const Envelope& envelope) {
  auto parsed = ParseMessage(envelope);
  if (!parsed) {
    SendError(Status::kUnsupported, envelope.request_id);
    co_return;
  }
  auto* beat = std::get_if<Heartbeat>(&*parsed);
  if (beat == nullptr) {
    SendError(Status::kUnsupported, envelope.request_id);
    co_return;
  }
  Heartbeat reply;
  reply.ts = beat->ts;
  reply.rtt_us = beat->rtt_us;
  reply.jitter_us = beat->jitter_us;
  reply.load_up_bps = beat->load_up_bps;
  reply.p2p_count = beat->p2p_count;
  Envelope out_envelope = MakeEnvelope(reply);
  out_envelope.flags = static_cast<std::uint8_t>(flags::kControl | flags::kResponse);
  out_envelope.request_id = envelope.request_id;
  Post(std::move(out_envelope));

  // 心跳续路由 TTL；记录已过期就补一条（节点长时间停顿后仍能自愈）。
  const auto ttl = std::chrono::milliseconds(server->options.heartbeat.count() * 5 / 2);
  auto touched = co_await server->deps.routing->Touch(client_id, ttl);
  if (IsError(touched, UV_ENOENT)) {
    SessionRecord record;
    record.session = session_id;
    record.client = client_id;
    record.node = server->options.node;
    record.ttl = ttl;
    co_await server->deps.routing->Upsert(record);
  }
  co_return;
}

void SessionImpl::OnAck(const Envelope& envelope) {
  auto* slot = Slot();
  if (slot == nullptr) {
    return;
  }
  if (SeqAfter(envelope.ack, slot->last_ack)) {
    slot->last_ack = envelope.ack;
  }
  while (!slot->pending.empty() &&
         !SeqAfter(slot->pending.front().envelope.seq, slot->last_ack)) {
    slot->pending.pop_front();
  }
}

void SessionImpl::OnResume(const Envelope& envelope) {
  auto parsed = ParseMessage(envelope);
  if (!parsed) {
    return;
  }
  auto* resume = std::get_if<Resume>(&*parsed);
  if (resume == nullptr) {
    return;
  }
  auto* slot = Slot();
  if (slot == nullptr) {
    return;
  }
  auto replay = server->TakeReplay(*slot, resume->last_server_seq);
  for (Envelope& queued : replay) {
    PostRaw(std::move(queued));
    ++replayed;
    ++server->stats.offline_replayed;
  }
}

Task<void> SessionImpl::OnService(const Envelope& envelope) {
  auto session = owner.lock();
  if (!server->deps.service || !session) {
    // "这台节点没有能处理它的业务线"是一条**可立即纠正的调用错误**：必须带上
    // `kResponse` 让 `Request()` 当场配对。用 `SendError`（无 `kResponse`）会让
    // 调用方白等满一个 `request_timeout`，把"没装这个服务"报成"网络超时"。
    SendErrorResponse(Status::kUnsupported, envelope.request_id);
    co_return;
  }
  auto handled = co_await server->deps.service->Handle(session, envelope);
  if (!handled) {
    ++server->stats.malformed;
    SendErrorResponse(Status::kUnsupported, envelope.request_id);
    co_return;
  }
  if (handled->deferred) {
    // 业务线自己会答复（协商超时、异步取数都是这一类）。这里**必须**什么都不发：
    // 补一个 `kUnsupported` 会让成功的异步业务先收到一个失败。
    co_return;
  }
  if (!handled->message) {
    SendErrorResponse(Status::kUnsupported, envelope.request_id);
    co_return;
  }
  Envelope reply = MakeEnvelope(*handled->message);
  reply.flags = static_cast<std::uint8_t>(reply.flags | flags::kResponse);
  reply.request_id = envelope.request_id;
  Post(std::move(reply));
}

void SessionImpl::Finish() {
  out->Close();
  stream->Close();
  cancel.Cancel();
  if (client_id.valid()) {
    auto it = server->slots.find(client_id);
    if (it != server->slots.end()) {
      it->second.live.reset();
    }
  }
  ++server->stats.sessions_closed;
  if (server->options.on_session_closed) {
    // 会话已经不可能再收到帧了（读循环已退出、写队列已关），现在通知业务是安全的：
    // 回调里要摘的副本/订阅，不会再有同一条连接的消息冒出来重建它们。
    ClosedSession closed;
    closed.client = client_id;
    closed.session = session_id;
    closed.user = user;
    closed.ready = ready;
    server->options.on_session_closed(closed);
  }
}

// ---------------------------------------------------------------------------
// 会话/服务的构造入口
// ---------------------------------------------------------------------------

struct SessionFactory {
  static std::shared_ptr<Session> Create(std::shared_ptr<ServerImpl> server,
                                         std::shared_ptr<Stream> stream) {
    auto impl = std::make_shared<SessionImpl>(std::move(server), std::move(stream));
    // 观察到的对端地址：KCP 下这是数据报的源地址，也就是 NAT 分配给这个客户端的
    // 出口 `IP:port`——客户端自己看不见、也自述不了的那一半信息。
    impl->peer = Endpoint::FromString(impl->stream->PeerName().c_str());
    auto session = std::shared_ptr<Session>(new Session());
    impl->owner = session;
    session->impl_ = std::move(impl);
    return session;
  }

  static Task<void> Run(std::shared_ptr<Session> session) {
    // 按值传：帧里留住门面，Run 期间 impl 一定活着。
    co_await session->impl_->Run();
  }

  static Task<void> WaitClosed(const std::shared_ptr<Session>& session, CancelToken token) {
    if (session->impl_) {
      co_await session->impl_->WaitClosed(std::move(token));
    }
  }
};

Task<void> HandleStream(std::shared_ptr<ServerImpl> self, std::shared_ptr<Stream> stream,
                        bool wrap_tls = true) {
  co_await self->Handle(std::move(stream), wrap_tls);
}

Task<void> ServerImpl::Handle(std::shared_ptr<Stream> stream, bool wrap_tls) {
  ++stats.accepted;
#if defined(UVPP_HAS_TLS)
  if (wrap_tls && options.tls) {
    int error = 0;
    auto tls = TlsStream::Create(stream, options.tls, &error);
    if (!tls) {
      stream->Close();
      co_return;
    }
    auto handshake = co_await tls->Handshake();
    if (!handshake) {
      tls->Close();
      co_return;
    }
    stream = std::move(tls);
  }
#endif
  if (!wrap_tls) attached.push_back(stream);
  auto session = SessionFactory::Create(shared_from_this(), std::move(stream));
  sessions.push_back(session);
  co_await SessionFactory::Run(session);
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Session 的公共门面
// ---------------------------------------------------------------------------

Session::Session() = default;
Session::~Session() = default;

ClientId Session::client_id() const noexcept { return impl_ ? impl_->client_id : ClientId{}; }
SessionId Session::session_id() const noexcept { return impl_ ? impl_->session_id : SessionId{}; }
const UserId& Session::user_id() const noexcept {
  static const UserId kEmpty;
  return impl_ ? impl_->user : kEmpty;
}
std::string Session::peer_name() const { return impl_ ? impl_->stream->PeerName() : std::string(); }
Endpoint Session::peer_endpoint() const { return impl_ ? impl_->peer : Endpoint{}; }
std::optional<Reachability> Session::reachability() const {
  if (!impl_ || !impl_->have_reachability) {
    return std::nullopt;
  }
  return impl_->reachability;
}
const Caps& Session::capabilities() const noexcept {
  static const Caps kEmpty;
  return impl_ ? impl_->negotiated_caps : kEmpty;
}
std::uint32_t Session::key_id() const noexcept { return impl_ ? impl_->key_id : 0; }
bool Session::ready() const noexcept { return impl_ && impl_->ready; }
std::uint32_t Session::last_ack() const noexcept { return impl_ ? impl_->last_ack() : 0; }
std::uint32_t Session::next_seq() const noexcept { return impl_ ? impl_->next_seq() : 0; }
std::size_t Session::replayed() const noexcept { return impl_ ? impl_->replayed : 0; }

Result<void> Session::Send(const Message& message) { return Send(message, DefaultFlags(TypeOf(message))); }

Result<void> Session::Send(const Message& message, std::uint8_t flags) {
  if (!impl_) {
    return Error(UV_EPIPE);
  }
  return impl_->SendMessage(message, flags);
}

Result<void> Session::SendFrame(Envelope envelope) {
  if (!impl_) {
    return Error(UV_EPIPE);
  }
  return impl_->Post(std::move(envelope));
}

Result<void> Session::Reply(std::uint32_t request_id, const Message& message,
                           std::uint8_t reply_flags) {
  if (!impl_) {
    return Error(UV_EPIPE);
  }
  Envelope envelope = MakeEnvelope(message);
  envelope.flags = static_cast<std::uint8_t>(reply_flags | flags::kResponse);
  envelope.request_id = request_id;
  return impl_->Post(std::move(envelope));
}

void Session::Close(ByeReason reason, std::string detail) {
  if (impl_) {
    impl_->RequestClose(reason, std::move(detail));
  }
}

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------

Server::Server() = default;
Server::~Server() = default;

Result<std::shared_ptr<Server>> Server::Create(Loop* loop, ServerOptions options,
                                               ServerDependencies dependencies) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  // 没有 AuthVerifier 就没有身份：一个「谁都能连」的信令节点不是默认值，
  // 是安全事故。宁可构造失败（并且是可诊断的 UV_ENOTSUP）。
  if (!dependencies.auth) {
    return Error(UV_ENOTSUP);
  }
  if (options.max_message_bytes <= kHeaderBytes) {
    return Error(UV_EINVAL);
  }
  if (!options.cipher_key.empty()) {
    int cipher_error = 0;
    if (!MakeFrameCipher(options.cipher_key, &cipher_error)) {
      return Error(cipher_error != 0 ? cipher_error : UV_EINVAL);
    }
  }
  if (!options.bind.valid()) {
    return Error(UV_EINVAL);
  }
  // 节点名进 `neg_id` 的归属前缀（`MakeNegId`），所以它必须是一个**不含分隔符的单段**：
  // 带 `/` 的名字会让"这条应答该回哪个节点"变成猜谜，而猜错的后果是一条应答永久
  // 找不到它的挂起项（发起方只会看到超时）。空名字允许，构造期会填成 `bind`。
  if (!options.node.empty()) {
    if (options.node.size() > 64) {
      return Error(UV_EINVAL);
    }
    for (const char c : options.node) {
      const auto byte = static_cast<unsigned char>(c);
      if (c == '/' || byte <= 0x20 || byte == 0x7f) {
        return Error(UV_EINVAL);
      }
    }
  }
  if (!dependencies.clients) {
    dependencies.clients = std::make_shared<MemoryClientStore>();
  }
  if (!dependencies.routing) {
    dependencies.routing = std::make_shared<MemoryRoutingStore>();
  }
  if (!dependencies.ids) {
    dependencies.ids = std::make_shared<SnowflakeIds>(0);
  }

  auto impl = std::make_shared<detail::ServerImpl>();
  impl->loop = loop;
  impl->options = std::move(options);
  impl->deps = std::move(dependencies);
  if (impl->options.node.empty()) {
    impl->options.node = impl->options.bind.ToString();
  }

  StreamServerOptions listen;
  listen.shutdown_grace = impl->options.shutdown_grace;
  listen.max_connections = impl->options.max_connections;
  // 监听句柄不能强引用 impl：`StreamServer` 是 `impl` 的成员，而监听回调又存在
  // `StreamServer` 里，两个强引用正好成环——`Server` 一析构整棵树就永远活着
  // （ASan 的泄漏报告里每个 `signaling::Server` 都漏一份 impl）。这里只拿
  // weak_ptr，接入时再升级：升级失败说明服务端已经在收尾，直接关掉这条新连接。
  std::weak_ptr<detail::ServerImpl> weak = impl;
  // 故意写成**非协程** lambda：协程 lambda 的帧只保存闭包对象的 this，
  // 闭包随 std::function 销毁后捕获的 weak_ptr 就悬空了。这里只是把
  // Task 交出去，捕获的生命周期与调用同长。
  auto handler = [weak](std::shared_ptr<Stream> stream) -> Task<void> {
    auto owner = weak.lock();
    if (!owner) {
      stream->Close();
      co_return;
    }
    co_await detail::HandleStream(owner, std::move(stream));
  };

#if defined(UVPP_HAS_KCP)
  if (impl->options.transport == Transport::kKcp) {
    // KCP 服务端没有"监听句柄"：一个 socket、按 conv 分流，未知 conv 现建成会话。
    // 会话层完全不变——这正是把传输抽象成 `Stream` 的回报。
    auto streams = StreamServer::ListenKcp(loop, impl->options.bind, std::move(handler),
                                           impl->options.kcp, impl->options.socket, listen);
    if (!streams) {
      return Error(streams.error());
    }
    impl->streams = *streams;
  } else
#endif
  {
    auto streams = StreamServer::Listen(loop, impl->options.bind, std::move(handler), listen);
    if (!streams) {
      return Error(streams.error());
    }
    impl->streams = *streams;
  }

  auto server = std::shared_ptr<Server>(new Server());
  server->impl_ = std::move(impl);
  return server;
}

Task<Result<void>> Server::ServeStream(std::shared_ptr<Stream> stream) {
  if (!impl_ || !stream) co_return Error(UV_EINVAL);
  co_await detail::HandleStream(impl_, std::move(stream), /*wrap_tls=*/false);
  co_return Result<void>{};
}

Task<Result<void>> Server::Serve(CancelToken token) {
  if (!impl_) {
    co_return Error(UV_EINVAL);
  }
  impl_->serving = true;
  auto served = co_await impl_->streams->Serve(token);
  impl_->serving = false;
  co_return served;
}

Task<Result<StopReport>> Server::Shutdown(std::chrono::milliseconds grace) {
  if (!impl_) {
    co_return Error(UV_EINVAL);
  }
  impl_->serving = false;
  const auto effective = grace.count() < 0 ? impl_->options.shutdown_grace : grace;
  const auto started = MonotonicNanos();
  auto live = impl_->LiveSessions();
  for (const auto& session : live) {
    session->Close(ByeReason::kShutdown);
  }
  // 关停不是「把连接掐掉」：先让每个会话把自己的 bye 刷上线、自己关连接。
  // 只有超出宽限期的那部分才交给 StreamServer 强制关闭。
  {
    Deadline deadline(impl_->loop, effective);
    for (const auto& session : live) {
      co_await detail::SessionFactory::WaitClosed(session, deadline.Token());
    }
  }
  const auto spent_ns = MonotonicNanos() - started;
  const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::nanoseconds(spent_ns));
  const auto remaining = spent >= effective ? std::chrono::milliseconds(0) : effective - spent;
  auto served = co_await impl_->streams->Shutdown(remaining);
  // ServeStream() 接管的外部流（WSS）不归 StreamServer 管：宽限期到后在这里强关。
  for (auto it = impl_->attached.begin(); it != impl_->attached.end();) {
    auto stream = it->lock();
    if (!stream) {
      it = impl_->attached.erase(it);
      continue;
    }
    if (stream->IsOpen()) stream->Close();
    ++it;
  }
  co_return served;
}

void Server::Close() {
  if (!impl_) {
    return;
  }
  impl_->serving = false;
  for (auto& weak : impl_->attached) {
    if (auto stream = weak.lock()) stream->Close();
  }
  impl_->attached.clear();
  impl_->streams->Close();
}

Task<Result<Server::Delivery>> Server::Deliver(const ClientId& client, const Message& message,
                                               std::uint8_t delivery_flags) {
  if (!impl_) {
    co_return Error(UV_EINVAL);
  }
  auto& slot = impl_->Slot(client);
  auto live = slot.live.lock();
  if (live && live->ready()) {
    Envelope envelope = MakeEnvelope(message);
    envelope.flags = delivery_flags;
    auto posted = live->SendFrame(std::move(envelope));
    if (posted) {
      ++impl_->stats.delivered;
      co_return Delivery::kSent;
    }
    // 发不出去（队列满/正在关）：落回离线队列，别把消息丢了。
  }
  if ((delivery_flags & flags::kReliable) == 0) {
    ++impl_->stats.not_online;
    co_return Delivery::kNotOnline;
  }
  Envelope envelope = MakeEnvelope(message);
  envelope.version = kProtocolVersion;
  envelope.flags = delivery_flags;
  envelope.seq = slot.next_seq++;
  envelope.ack = slot.last_ack;
  if (impl_->deps.offline) {
    auto pushed = co_await impl_->deps.offline->Push(client, envelope);
    if (!pushed) co_return Error(pushed.error());
    ++impl_->stats.offline_queued;
    co_return Delivery::kQueued;
  }
  impl_->Enqueue(slot, Queued{envelope, std::chrono::steady_clock::now()});
  ++impl_->stats.offline_queued;
  co_return Delivery::kQueued;
}

Task<Result<Server::Delivery>> Server::DeliverFrame(const ClientId& client, Envelope envelope) {
  if (!impl_) {
    co_return Error(UV_EINVAL);
  }
  if (envelope.version != kProtocolVersion) {
    // 版本的语义在两端都成立才成立：把一条别的版本的帧塞进我们的 seq/ack 流，
    // 只会让对端的续传位点错乱。
    co_return Error(UV_EPROTO);
  }
  const std::uint8_t delivery_flags = envelope.flags;
  auto& slot = impl_->Slot(client);
  auto live = slot.live.lock();
  if (live && live->ready()) {
    // 头字段（seq/ack）由会话在出帧时统一盖，这里只保证体与标志位原样过去。
    auto posted = live->SendFrame(std::move(envelope));
    if (posted) {
      ++impl_->stats.delivered;
      co_return Delivery::kSent;
    }
  }
  if ((delivery_flags & flags::kReliable) == 0) {
    ++impl_->stats.not_online;
    co_return Delivery::kNotOnline;
  }
  envelope.seq = slot.next_seq++;
  envelope.ack = slot.last_ack;
  if (impl_->deps.offline) {
    auto pushed = co_await impl_->deps.offline->Push(client, envelope);
    if (!pushed) co_return Error(pushed.error());
    ++impl_->stats.offline_queued;
    co_return Delivery::kQueued;
  }
  impl_->Enqueue(slot, Queued{std::move(envelope), std::chrono::steady_clock::now()});
  ++impl_->stats.offline_queued;
  co_return Delivery::kQueued;
}

Task<Result<Server::Delivery>> Server::DeliverReply(const ClientId& client,
                                                    std::uint32_t request_id,
                                                    const Message& message,
                                                    std::uint8_t delivery_flags) {
  if (!impl_) {
    co_return Error(UV_EINVAL);
  }
  auto& slot = impl_->Slot(client);
  auto live = slot.live.lock();
  if (live && live->ready()) {
    auto posted = live->Reply(request_id, message, delivery_flags);
    if (posted) {
      ++impl_->stats.delivered;
      co_return Delivery::kSent;
    }
  }
  if ((delivery_flags & flags::kReliable) == 0) {
    ++impl_->stats.not_online;
    co_return Delivery::kNotOnline;
  }
  Envelope envelope = MakeEnvelope(message);
  envelope.version = kProtocolVersion;
  envelope.flags = static_cast<std::uint8_t>(delivery_flags | flags::kResponse);
  envelope.request_id = request_id;
  envelope.seq = slot.next_seq++;
  envelope.ack = slot.last_ack;
  if (impl_->deps.offline) {
    auto pushed = co_await impl_->deps.offline->Push(client, envelope);
    if (!pushed) co_return Error(pushed.error());
    ++impl_->stats.offline_queued;
    co_return Delivery::kQueued;
  }
  impl_->Enqueue(slot, Queued{envelope, std::chrono::steady_clock::now()});
  ++impl_->stats.offline_queued;
  co_return Delivery::kQueued;
}

Task<Result<void>> Server::Migrate(const ClientId& client, std::string reconnect_to) {
  if (!impl_) {
    co_return Error(UV_EINVAL);
  }
  auto& slot = impl_->Slot(client);
  auto live = slot.live.lock();
  if (!live) {
    co_return Error(UV_ENOENT);
  }
  // 先给策略（不透明），再给 bye：两句都必须到，所以 policy 是可靠的。
  std::string body;
  tlv::Writer writer(&body);
  writer.WriteString(tags::kPolicy, reconnect_to);
  Envelope policy;
  policy.type = MessageType::kPolicy;
  policy.flags = static_cast<std::uint8_t>(flags::kControl | flags::kReliable);
  policy.body = std::move(body);
  auto posted = live->SendFrame(std::move(policy));
  if (!posted) {
    co_return Error(posted.error());
  }
  live->Close(ByeReason::kMigrate, std::move(reconnect_to));
  co_return Result<void>{};
}

Endpoint Server::local_endpoint() const { return impl_ ? impl_->streams->local_endpoint() : Endpoint{}; }
const std::string& Server::node() const noexcept {
  static const std::string empty;
  return impl_ ? impl_->options.node : empty;
}
std::size_t Server::session_count() const { return impl_ ? impl_->LiveSessions().size() : 0; }
std::vector<ClientId> Server::Clients() const {
  std::vector<ClientId> out;
  if (!impl_) {
    return out;
  }
  for (const auto& session : impl_->LiveSessions()) {
    if (session && session->ready()) {
      out.push_back(session->client_id());
    }
  }
  return out;
}

Task<Result<std::size_t>> Server::Rekey() {
  if (!impl_) {
    co_return Error(UV_EINVAL);
  }
  std::size_t count = 0;
  for (const auto& session : impl_->LiveSessions()) {
    if (session && session->impl_ && session->impl_->StartRekey()) {
      ++count;
    }
  }
  co_return count;
}
bool Server::serving() const noexcept { return impl_ && impl_->serving; }
const ServerOptions& Server::options() const noexcept {
  static const ServerOptions kEmpty;
  return impl_ ? impl_->options : kEmpty;
}
ServerStats Server::stats() const { return impl_ ? impl_->stats : ServerStats{}; }
Loop* Server::loop() const noexcept { return impl_ ? impl_->loop : nullptr; }

// ---------------------------------------------------------------------------
// ClientImpl
// ---------------------------------------------------------------------------

namespace detail {

struct ClientImpl : public std::enable_shared_from_this<ClientImpl> {
  ClientImpl(Loop* loop_in, ClientOptions options_in)
      : loop(loop_in),
        options(std::move(options_in)),
        reader(options.max_message_bytes),
        cancel(std::make_shared<CancelSource>(loop_in)) {
    // 带着已知身份启动：第一次连接就走 hello（而不是先申领一个），
    // 否则「我要回到原来的 client_id」这件事在重连边界上做不到。
    client_id = options.client_id;
  }

  Loop* loop = nullptr;
  ClientOptions options;
  FrameReader reader;
  std::shared_ptr<Stream> stream;
  std::shared_ptr<Channel<Outgoing>> out;
  std::shared_ptr<Channel<Envelope>> inbox;
  std::shared_ptr<CancelSource> cancel;
  std::map<std::uint32_t, std::shared_ptr<Channel<Message>>> pending;
  std::uint32_t next_request_id = 1;
  std::uint32_t next_seq = 1;
  std::uint32_t last_server_seq = 0;
  std::uint32_t peer_seq = 0;
  std::uint32_t last_rtt_us = 0;
  std::chrono::milliseconds heartbeat_interval{15'000};
  ClientId client_id;
  SessionId session_id;
  std::string node;
  std::string migration;
  bool connected = false;
  bool closed = false;
  std::shared_ptr<FrameCipher> cipher;
  std::uint32_t key_id = 0;
  ClientStats stats;

  Result<void> Post(Envelope envelope, bool close_after = false) {
    if (!out || closed) {
      return Error(UV_EPIPE);
    }
    envelope.version = kProtocolVersion;
    envelope.seq = next_seq++;
    envelope.ack = peer_seq;
    const int seal_rc = SealEnvelope(cipher.get(), /*server_to_client=*/false, &envelope);
    if (seal_rc < 0) {
      return Error(seal_rc);
    }
    auto queued = out->TrySend(Outgoing{std::move(envelope), close_after});
    if (!queued) {
      return queued;
    }
    return Result<void>{};
  }

  Result<void> SendMessage(const Message& message, std::uint8_t message_flags) {
    Envelope envelope = MakeEnvelope(message);
    envelope.flags = message_flags;
    return Post(std::move(envelope));
  }

  Task<Result<HelloOk>> Connect(CancelToken token);
  Task<Result<Message>> Request(Message message, CancelToken token);
  Task<Result<void>> Close();
  Task<void> ReadLoop(std::shared_ptr<CancelSource> source);
  Task<void> HeartbeatLoop(std::shared_ptr<CancelSource> source);
};

// 读循环 / 心跳循环的驱动壳：把 impl 的 shared_ptr 放进帧里，这样即使用户
// 丢掉 Client，正在跑的循环也不会踩到已释放的对象。
Task<void> DriveRead(std::shared_ptr<ClientImpl> self, std::shared_ptr<CancelSource> source);
Task<void> DriveHeartbeat(std::shared_ptr<ClientImpl> self, std::shared_ptr<CancelSource> source);

Task<Result<Message>> ClientImpl::Request(Message message, CancelToken token) {
  if (!stream || closed) {
    co_return Error(UV_ENOTCONN);
  }
  std::uint32_t id = next_request_id++;
  if (next_request_id == 0) {
    next_request_id = 1;  // request_id 0 表示「不配对」
  }
  if (id == 0) {
    id = next_request_id++;
  }
  auto channel = std::make_shared<Channel<Message>>(1);
  pending[id] = channel;

  Envelope envelope = MakeEnvelope(message);
  envelope.request_id = id;
  envelope.flags = static_cast<std::uint8_t>(envelope.flags | flags::kAckRequested);
  auto posted = Post(std::move(envelope));
  if (!posted) {
    pending.erase(id);
    co_return Error(posted.error());
  }
  ++stats.requests;

  Result<Message> reply = Error(UV_ETIMEDOUT);
  if (options.request_timeout.count() > 0) {
    Deadline deadline(loop, options.request_timeout, token);
    reply = co_await channel->Recv(deadline.Token());
    if (IsError(reply, UV_ECANCELED)) {
      reply = deadline.expired() ? Error(UV_ETIMEDOUT) : Error(UV_ECANCELED);
    }
  } else {
    reply = co_await channel->Recv(token);
  }
  pending.erase(id);

  if (reply) {
    ++stats.responses;
    if (std::holds_alternative<ErrorReply>(*reply)) {
      ++stats.errors;
    }
    co_return std::move(*reply);
  }
  if (IsError(reply, UV_ETIMEDOUT)) {
    ++stats.timeouts;
  }
  if (IsError(reply, UV_EOF)) {
    co_return Error(UV_ENOTCONN);
  }
  co_return Error(reply.error());
}

Task<Result<HelloOk>> ClientImpl::Connect(CancelToken token) {
  if (connected) {
    co_return Error(UV_EALREADY);
  }
  if (!options.server.valid()) {
    co_return Error(UV_EINVAL);
  }
  {
    int cipher_error = 0;
    cipher = MakeFrameCipher(options.cipher_key, &cipher_error);
    if (!options.cipher_key.empty() && !cipher) {
      co_return Error(cipher_error != 0 ? cipher_error : UV_EINVAL);
    }
    key_id = 0;
  }

  int error = 0;
  std::shared_ptr<Stream> new_stream;
#if defined(UVPP_HAS_KCP)
  if (options.transport == Transport::kKcp) {
    // KCP 的"建连"是本地动作（bind + 记住 peer），所以没有 TCP 那样的三次握手，
    // 也没有"连不上的超时"——真正证明可达的是第一次 `hello` 的往返。
    if (options.shared_socket) {
      // 节点已经把 KCP/NAT/映射都压在同一个端口上：信令必须复用那个 socket，
      // 否则服务端看到的出口与 NAT 检测的结论不是同一个端口。
      auto kcp_stream = co_await options.shared_socket->DialKcp(options.server, options.kcp, token);
      if (!kcp_stream) {
        co_return Error(kcp_stream.error());
      }
      new_stream = std::move(*kcp_stream);
    } else {
      auto kcp_stream = KcpStream::Dial(loop, options.server, options.kcp, options.socket);
      if (!kcp_stream) {
        co_return Error(kcp_stream.error());
      }
      new_stream = std::move(*kcp_stream);
    }
  } else
#endif
  {
    auto tcp = Tcp::Create(loop, &error);
    if (!tcp) {
      co_return Error(error);
    }
    auto connected_rc = co_await ConnectTo(tcp.get(), options.server, token);
    if (!connected_rc) {
      tcp->Close();
      co_return Error(connected_rc.error());
    }
    new_stream = TcpStream::Create(std::move(tcp));
  }

#if defined(UVPP_HAS_TLS)
  if (options.tls) {
    auto tls = TlsStream::Create(new_stream, options.tls, &error);
    if (!tls) {
      new_stream->Close();
      co_return Error(error);
    }
    auto handshake = co_await tls->Handshake(token);
    if (!handshake) {
      tls->Close();
      co_return Error(handshake.error());
    }
    new_stream = std::move(tls);
  }
#endif

  const bool reconnect = stream != nullptr;
  reader.Reset();  // 死连接上的半帧不能喂给新连接
  stream = new_stream;
  out = std::make_shared<Channel<Outgoing>>(64);
  if (!inbox) {
    inbox = std::make_shared<Channel<Envelope>>(options.inbox == 0 ? 1 : options.inbox);
  }
  closed = false;
  cancel = std::make_shared<CancelSource>(loop);
  auto source = cancel;

  UVPP_GO(loop, RunWriter(new_stream, out, [impl = shared_from_this()](std::size_t bytes) {
            impl->stats.frames_out++;
            impl->stats.bytes_out += bytes;
          }));
  UVPP_GO(loop, detail::DriveRead(shared_from_this(), source));

  if (!client_id.valid()) {
    AllocateClientId allocate;
    allocate.token = options.token;
    allocate.device_hint = options.device_hint;
    allocate.labels = options.labels;
    auto granted = co_await Request(Message{allocate}, token);
    if (!granted) {
      co_return Error(granted.error());
    }
    auto* reply = std::get_if<AllocateClientId>(&*granted);
    if (reply == nullptr || !reply->client_id.valid()) {
      co_return Error(UV_EPROTO);
    }
    client_id = reply->client_id;
  }

  Hello hello;
  hello.client_id = client_id;
  hello.token = options.token;
  hello.device_hint = options.device_hint;
  hello.labels = options.labels;
  hello.caps = options.caps;
  hello.last_server_seq = last_server_seq;
  hello.node = node;
  auto greeted = co_await Request(Message{hello}, token);
  if (!greeted) {
    co_return Error(greeted.error());
  }
  if (auto* failure = std::get_if<ErrorReply>(&*greeted)) {
    co_return Error(failure->status == Status::kTokenRejected ? UV_EACCES : UV_EPROTO);
  }
  auto* ok = std::get_if<HelloOk>(&*greeted);
  if (ok == nullptr || !ok->client_id.valid() || !ok->session_id.valid()) {
    co_return Error(UV_EPROTO);
  }
  client_id = ok->client_id;
  session_id = ok->session_id;
  if (!node.empty() && node != ok->node) {
    // 换了节点：seq 不连续，重新对齐（服务端也是这么理解的）。
    last_server_seq = 0;
  }
  node = ok->node;
  if (ok->heartbeat_ms > 0) {
    heartbeat_interval = std::chrono::milliseconds(ok->heartbeat_ms);
  }
  if (ok->max_message_bytes > 0) {
    // 自己的上限和对端声明的上限取小的：两边都不会因为「对方允许更大」而放大缓冲。
    std::size_t limit = std::min<std::size_t>(options.max_message_bytes, ok->max_message_bytes);
    reader.SetMaxMessageBytes(limit);
  }
  connected = true;
  if (reconnect) {
    ++stats.reconnects;
  }
  UVPP_GO(loop, detail::DriveHeartbeat(shared_from_this(), source));
  co_return *ok;
}

Task<void> ClientImpl::ReadLoop(std::shared_ptr<CancelSource> source) {
  for (;;) {
    auto frame = co_await reader.Read(*stream, source->Token());
    if (!frame) {
      break;
    }
    if (OpenEnvelope(cipher.get(), /*server_to_client=*/true, &*frame) < 0) {
      break;
    }
    ++stats.frames_in;
    stats.bytes_in += kHeaderBytes + frame->body.size();
    if (SeqAfter(frame->seq, peer_seq)) {
      peer_seq = frame->seq;
    }
    if (SeqAfter(frame->seq, last_server_seq)) {
      last_server_seq = frame->seq;
    }

    auto parsed = ParseMessage(*frame);
    if (!parsed) {
      break;  // 线格式坏了：按断线处理，让上层重连
    }
    if (auto* rekey = std::get_if<Rekey>(&*parsed)) {
      if (rekey->ack) {
        continue;
      }
      int cipher_error = 0;
      auto next = MakeFrameCipher(rekey->key, &cipher_error);
      if (!next) {
        break;
      }
      cipher = std::move(next);
      key_id = rekey->key_id;
      Rekey ack;
      ack.key_id = key_id;
      ack.ack = true;
      auto acked = Post(MakeEnvelope(ack));
      if (!acked) {
        break;
      }
      continue;
    }
    if (frame->response() && frame->request_id != 0) {
      auto it = pending.find(frame->request_id);
      if (it != pending.end()) {
        auto waiter = it->second;
        pending.erase(it);
        waiter->TrySend(std::move(*parsed));
        continue;
      }
    }
    if (auto* bye = std::get_if<Bye>(&*parsed)) {
      if (bye->reason == ByeReason::kMigrate && !bye->detail.empty()) {
        migration = bye->detail;
      }
    }
    auto queued = inbox->TrySend(*frame);
    if (!queued) {
      // 收件箱满了：等业务读走，背压传回 TCP（丢帧是不可接受的）。
      co_await inbox->Send(std::move(*frame));
    }
  }
  connected = false;
  co_return;
}

Task<void> ClientImpl::HeartbeatLoop(std::shared_ptr<CancelSource> source) {
  for (;;) {
    auto slept = co_await SleepFor(heartbeat_interval, source->Token());
    if (!slept) {
      break;
    }
    Heartbeat beat;
    beat.ts = NowMs();
    auto reply = co_await Request(Message{beat}, source->Token());
    if (!reply) {
      if (IsError(reply, UV_ECANCELED)) {
        break;
      }
      continue;
    }
    auto* echo = std::get_if<Heartbeat>(&*reply);
    if (echo == nullptr) {
      continue;
    }
    const std::uint32_t elapsed = NowMs() - static_cast<std::uint32_t>(echo->ts);
    const std::uint32_t rtt_us = elapsed * 1000;
    if (stats.rtt_us == 0) {
      stats.rtt_us = rtt_us;
    } else {
      stats.rtt_us = (stats.rtt_us * 7 + rtt_us) / 8;
    }
    const std::uint32_t diff = rtt_us > last_rtt_us ? rtt_us - last_rtt_us : last_rtt_us - rtt_us;
    stats.jitter_us = (stats.jitter_us * 3 + diff) / 4;
    last_rtt_us = rtt_us;
  }
  co_return;
}

Task<void> DriveRead(std::shared_ptr<ClientImpl> self, std::shared_ptr<CancelSource> source) {
  co_await self->ReadLoop(std::move(source));
}

Task<void> DriveHeartbeat(std::shared_ptr<ClientImpl> self, std::shared_ptr<CancelSource> source) {
  co_await self->HeartbeatLoop(std::move(source));
}

Task<Result<void>> ClientImpl::Close() {
  if (closed) {
    co_return Result<void>{};
  }
  if (stream) {
    Bye bye;
    bye.reason = ByeReason::kNormal;
    Post(MakeEnvelope(bye), /*close_after=*/true);
    Deadline deadline(loop, std::chrono::milliseconds(1'000));
    co_await stream->WaitClosed(deadline.Token());
  }
  closed = true;
  if (cancel) {
    cancel->Cancel();
  }
  if (inbox) {
    inbox->Close();
  }
  connected = false;
  co_return Result<void>{};
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Client 的公共门面
// ---------------------------------------------------------------------------

Client::Client() = default;
Client::~Client() = default;

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, ClientOptions options) {
  if (loop == nullptr || !options.server.valid()) {
    return Error(UV_EINVAL);
  }
  if (!options.cipher_key.empty()) {
    int cipher_error = 0;
    if (!MakeFrameCipher(options.cipher_key, &cipher_error)) {
      return Error(cipher_error != 0 ? cipher_error : UV_EINVAL);
    }
  }
  auto impl = std::make_shared<detail::ClientImpl>(loop, std::move(options));
  auto client = std::shared_ptr<Client>(new Client());
  client->impl_ = std::move(impl);
  return client;
}

Task<Result<HelloOk>> Client::Connect(CancelToken token) { co_return co_await impl_->Connect(token); }

Result<void> Client::Send(const Message& message, std::uint8_t message_flags) {
  return impl_->SendMessage(message, message_flags);
}

Result<void> Client::SendFrame(Envelope envelope) { return impl_->Post(std::move(envelope)); }

Task<Result<ReachabilityOk>> Client::ReportReachability(Reachability reachability, CancelToken token) {
  auto answer = co_await Request(Message{reachability}, token);
  if (!answer) {
    co_return Error(answer.error());
  }
  if (auto* error = std::get_if<ErrorReply>(&*answer)) {
    // 协议级拒绝：形状不合法是调用方的 bug（`UV_EINVAL`），其余是"这条链路/这个节点
    // 做不了"（`UV_EPROTO`）。业务状态码本身在 `ErrorReply::status` 里，需要细分的
    // 调用方可以自己收 `Receive()`。
    co_return Error(error->status == Status::kBadRequest ? UV_EINVAL : UV_EPROTO);
  }
  auto* ok = std::get_if<ReachabilityOk>(&*answer);
  if (ok == nullptr) {
    co_return Error(UV_EPROTO);
  }
  co_return *ok;
}

Task<Result<Message>> Client::Request(const Message& message, CancelToken token) {
  co_return co_await impl_->Request(message, std::move(token));
}

Task<Result<Message>> Client::Request(const Message& message, std::chrono::milliseconds timeout) {
  if (timeout.count() <= 0) {
    co_return co_await impl_->Request(message, CancelToken{});
  }
  Deadline deadline(impl_->loop, timeout);
  co_return co_await impl_->Request(message, deadline.Token());
}

Task<Result<Envelope>> Client::Receive(CancelToken token) {
  if (!impl_->inbox) {
    co_return Error(UV_ENOTCONN);
  }
  co_return co_await impl_->inbox->Recv(token);
}

Task<Result<void>> Client::Close() { co_return co_await impl_->Close(); }

ClientId Client::client_id() const noexcept { return impl_->client_id; }
std::uint32_t Client::key_id() const noexcept { return impl_ ? impl_->key_id : 0; }
SessionId Client::session_id() const noexcept { return impl_->session_id; }
const std::string& Client::node() const noexcept { return impl_->node; }
bool Client::connected() const noexcept { return impl_->connected; }
const std::string& Client::migration_target() const noexcept { return impl_->migration; }
ClientStats Client::stats() const { return impl_->stats; }
std::size_t Client::max_message_bytes() const noexcept { return impl_->options.max_message_bytes; }
Loop* Client::loop() const noexcept { return impl_->loop; }

// ---------------------------------------------------------------------------
// ServiceChain
// ---------------------------------------------------------------------------

Result<std::shared_ptr<ServiceChain>> ServiceChain::Create(std::vector<std::shared_ptr<Service>> services) {
  auto chain = std::shared_ptr<ServiceChain>(new ServiceChain());
  for (std::shared_ptr<Service>& service : services) {
    chain->Add(std::move(service));
  }
  return chain;
}

void ServiceChain::Add(std::shared_ptr<Service> service) {
  if (service) {
    services_.push_back(std::move(service));
  }
}

Task<Result<ServiceReply>> ServiceChain::Handle(std::shared_ptr<Session> session,
                                                 const Envelope& request) {
  // 顺序即优先级，且**错误立即上抛**：一条业务线说"这条消息我处理了但失败了"，
  // 就不该再让后面的业务线去猜它能不能处理——那会把一次明确的业务失败变成
  // 一条看起来无关的 `kUnsupported`。
  for (const std::shared_ptr<Service>& service : services_) {
    auto reply = co_await service->Handle(session, request);
    if (!reply) {
      co_return Error(reply.error());
    }
    if (!reply->ignored()) {
      // `Of` 和 `Deferred` 都是终局：别的业务线不该再为同一条请求答复两次。
      co_return reply;
    }
  }
  co_return ServiceReply::Ignored();
}

}  // namespace signaling
}  // namespace uvpp
