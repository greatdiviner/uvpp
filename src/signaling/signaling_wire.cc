// uvpp - 信令对外协议层编解码（任务书 v1.1 §10；PLAN-SIGNALING §14 L1）。
//
// 手写 proto3 wire 子集：varint / fixed32 / fixed64 / length-delimited；未知字段按原字节
// 保留在 `unknown_fields`，再编码时原样追加。实现与 proto/signaling/v1/signaling.proto、
// proto/tenant/v1/tenant.proto 的字段号逐一对齐，golden 字节见
// tests/proto_golden/signaling_v1.golden。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_wire.h>

#include <uvpp/core/error.h>

#include <utility>

#include <uv.h>

namespace uvpp {
namespace signaling {
namespace wire {
namespace {

constexpr std::uint32_t kWireVarint = 0;
constexpr std::uint32_t kWireFixed64 = 1;
constexpr std::uint32_t kWireLengthDelimited = 2;
constexpr std::uint32_t kWireFixed32 = 5;

constexpr std::uint32_t MakeTag(std::uint32_t field, std::uint32_t wire_type) noexcept {
  return (field << 3) | wire_type;
}

// ---------------------------------------------------------------------------
// Writer：规范 proto3 编码。零值标量/空串/空字节不写；嵌套消息字段总是写（可空）。
// ---------------------------------------------------------------------------
struct Writer {
  std::string out;
  std::size_t max_bytes;
  int err = 0;

  explicit Writer(std::size_t max = kMaxFrameBytes) : max_bytes(max) {}

  void Fail(int code) {
    if (err == 0) err = code;
  }

  void PutVarint(std::uint64_t v) {
    while (v >= 0x80u) {
      out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
      v >>= 7;
    }
    out.push_back(static_cast<char>(v));
  }

  void CheckSize() {
    if (out.size() > max_bytes) Fail(UV_EMSGSIZE);
  }

  void Varint(std::uint32_t field, std::uint64_t value) {
    if (err != 0 || value == 0) return;
    PutVarint(MakeTag(field, kWireVarint));
    PutVarint(value);
    CheckSize();
  }

  void Bool(std::uint32_t field, bool value) {
    if (!value) return;
    Varint(field, 1);
  }

  void LenDelim(std::uint32_t field, std::string_view value) {
    if (err != 0) return;
    if (value.size() > max_bytes) {
      Fail(UV_EMSGSIZE);
      return;
    }
    PutVarint(MakeTag(field, kWireLengthDelimited));
    PutVarint(value.size());
    out.append(value.data(), value.size());
    CheckSize();
  }

  /// string 类型字段：空串不写，单个字符串 > 64 KiB 报错。
  void Str(std::uint32_t field, std::string_view value) {
    if (err != 0 || value.empty()) return;
    if (value.size() > kMaxStringBytes) {
      Fail(UV_EMSGSIZE);
      return;
    }
    LenDelim(field, value);
  }

  /// repeated string 用：空串是合法元素，必须写出（只受 64 KiB / 整帧上限约束）。
  void StrAlways(std::uint32_t field, std::string_view value) {
    if (err != 0) return;
    if (value.size() > kMaxStringBytes) {
      Fail(UV_EMSGSIZE);
      return;
    }
    LenDelim(field, value);
  }

  /// bytes 类型字段：空不写，长度只受整帧上限约束。
  void Bytes(std::uint32_t field, std::string_view value) {
    if (err != 0 || value.empty()) return;
    LenDelim(field, value);
  }

  /// 嵌套消息字段：总是写出（即使空消息）。
  void Message(std::uint32_t field, std::string_view encoded) {
    if (err != 0) return;
    LenDelim(field, encoded);
  }

  void Raw(std::string_view bytes) {
    if (err != 0 || bytes.empty()) return;
    if (out.size() + bytes.size() > max_bytes) {
      Fail(UV_EMSGSIZE);
      return;
    }
    out.append(bytes.data(), bytes.size());
  }
};

// ---------------------------------------------------------------------------
// Reader：越界/畸形一律 UV_EPROTO；超过硬上限 UV_EMSGSIZE。
// ---------------------------------------------------------------------------
struct Reader {
  const std::uint8_t* p = nullptr;
  const std::uint8_t* end = nullptr;
  int err = 0;

  explicit Reader(std::string_view bytes) noexcept {
    p = reinterpret_cast<const std::uint8_t*>(bytes.data());
    end = p + bytes.size();
  }

  bool Fail(int code) {
    if (err == 0) err = code;
    return false;
  }

  bool Empty() const noexcept { return p >= end; }
  std::size_t Remaining() const noexcept { return static_cast<std::size_t>(end - p); }

  bool ReadVarint(std::uint64_t& out) {
    std::uint64_t result = 0;
    int shift = 0;
    for (int i = 0; i < 10; ++i) {
      if (p >= end) return Fail(UV_EPROTO);
      const std::uint8_t b = *p++;
      if (i == 9 && b > 1u) return Fail(UV_EPROTO);  // 第 10 字节只有 bit0 合法
      result |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
      if ((b & 0x80u) == 0) {
        out = result;
        return true;
      }
      shift += 7;
    }
    return Fail(UV_EPROTO);
  }

  bool ReadTag(std::uint32_t& field, std::uint32_t& wire_type) {
    std::uint64_t tag = 0;
    if (!ReadVarint(tag)) return false;
    if (tag == 0 || tag > 0xFFFFFFFFull) return Fail(UV_EPROTO);
    field = static_cast<std::uint32_t>(tag >> 3);
    wire_type = static_cast<std::uint32_t>(tag & 0x7u);
    if (field == 0) return Fail(UV_EPROTO);
    if (wire_type == 3 || wire_type == 4 || wire_type > 5) return Fail(UV_EPROTO);
    return true;
  }

  bool ReadLengthSlice(std::string_view& out) {
    std::uint64_t len = 0;
    if (!ReadVarint(len)) return false;
    if (len > Remaining()) return Fail(UV_EPROTO);
    out = std::string_view(reinterpret_cast<const char*>(p), static_cast<std::size_t>(len));
    p += static_cast<std::size_t>(len);
    return true;
  }

  bool ReadStringInto(std::string& out) {
    std::string_view sv;
    if (!ReadLengthSlice(sv)) return false;
    if (sv.size() > kMaxStringBytes) return Fail(UV_EMSGSIZE);
    out.assign(sv.data(), sv.size());
    return true;
  }

  bool ReadBytesInto(std::string& out) {
    std::string_view sv;
    if (!ReadLengthSlice(sv)) return false;
    out.assign(sv.data(), sv.size());
    return true;
  }

  bool Skip(std::uint32_t wire_type) {
    switch (wire_type) {
      case kWireVarint: {
        std::uint64_t v = 0;
        return ReadVarint(v);
      }
      case kWireFixed64:
        if (Remaining() < 8) return Fail(UV_EPROTO);
        p += 8;
        return true;
      case kWireFixed32:
        if (Remaining() < 4) return Fail(UV_EPROTO);
        p += 4;
        return true;
      case kWireLengthDelimited: {
        std::string_view sv;
        return ReadLengthSlice(sv);
      }
      default:
        return Fail(UV_EPROTO);
    }
  }
};

template <typename M>
Result<M> ReaderFail(const Reader& r) {
  return Result<M>{::uvpp::Error(r.err != 0 ? r.err : UV_EPROTO)};
}

bool CheckDepth(int depth) { return depth <= static_cast<int>(kMaxNestingDepth); }

// 公用的字段读取宏（在 Decode*Impl 的 while 循环 + switch 里用）。
#define WIRE_RD_U64(fieldno, target)                                                      \
  case fieldno:                                                                           \
    if (wt == kWireVarint) {                                                              \
      std::uint64_t v = 0;                                                                \
      if (!r.ReadVarint(v)) return ReaderFail<M>(r);                                      \
      target = v;                                                                         \
      continue;                                                                           \
    }                                                                                     \
    break;

#define WIRE_RD_U32(fieldno, target)                                                      \
  case fieldno:                                                                           \
    if (wt == kWireVarint) {                                                              \
      std::uint64_t v = 0;                                                                \
      if (!r.ReadVarint(v)) return ReaderFail<M>(r);                                      \
      if (v > 0xFFFFFFFFull) return Result<M>{::uvpp::Error(UV_EPROTO)};                          \
      target = static_cast<std::uint32_t>(v);                                             \
      continue;                                                                           \
    }                                                                                     \
    break;

#define WIRE_RD_ENUM(fieldno, target, EnumType)                                           \
  case fieldno:                                                                           \
    if (wt == kWireVarint) {                                                              \
      std::uint64_t v = 0;                                                                \
      if (!r.ReadVarint(v)) return ReaderFail<M>(r);                                      \
      if (v > 0xFFFFFFFFull) return Result<M>{::uvpp::Error(UV_EPROTO)};                          \
      target = static_cast<EnumType>(static_cast<std::uint32_t>(v));                      \
      continue;                                                                           \
    }                                                                                     \
    break;

#define WIRE_RD_BOOL(fieldno, target)                                                     \
  case fieldno:                                                                           \
    if (wt == kWireVarint) {                                                              \
      std::uint64_t v = 0;                                                                \
      if (!r.ReadVarint(v)) return ReaderFail<M>(r);                                      \
      target = (v != 0);                                                                  \
      continue;                                                                           \
    }                                                                                     \
    break;

#define WIRE_RD_STRING(fieldno, target)                                                   \
  case fieldno:                                                                           \
    if (wt == kWireLengthDelimited) {                                                     \
      if (!r.ReadStringInto(target)) return ReaderFail<M>(r);                             \
      continue;                                                                           \
    }                                                                                     \
    break;

#define WIRE_RD_BYTES(fieldno, target)                                                    \
  case fieldno:                                                                           \
    if (wt == kWireLengthDelimited) {                                                     \
      if (!r.ReadBytesInto(target)) return ReaderFail<M>(r);                              \
      continue;                                                                           \
    }                                                                                     \
    break;

// ---------------------------------------------------------------------------
// map<string,string> 条目
// ---------------------------------------------------------------------------
Result<std::pair<std::string, std::string>> DecodeStringMapEntryImpl(std::string_view bytes,
                                                                    int depth) {
  using M = std::pair<std::string, std::string>;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M entry;
  while (!r.Empty()) {
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, entry.first)
      WIRE_RD_STRING(2, entry.second)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
  }
  return Result<M>{std::move(entry)};
}

void WriteMapField(Writer& w, std::uint32_t field,
                   const std::map<std::string, std::string>& entries) {
  if (w.err != 0) return;
  if (entries.size() > kMaxMapEntries) {
    w.Fail(UV_EMSGSIZE);
    return;
  }
  for (const auto& kv : entries) {
    Writer entry(kMaxFrameBytes);
    entry.Str(1, kv.first);
    entry.Str(2, kv.second);
    if (entry.err != 0) {
      w.Fail(entry.err);
      return;
    }
    w.Message(field, entry.out);
  }
}

// ---------------------------------------------------------------------------
// 前向声明
// ---------------------------------------------------------------------------
Result<SignalingHeader> DecodeSignalingHeaderImpl(std::string_view bytes, int depth);
Result<Endpoint> DecodeEndpointImpl(std::string_view bytes, int depth);
Result<TenantHeader> DecodeTenantHeaderImpl(std::string_view bytes, int depth);

// ---------------------------------------------------------------------------
// 各消息 Impl
// ---------------------------------------------------------------------------

void EncodeSignalingHeaderImpl(Writer& w, const SignalingHeader& m) {
  w.Varint(1, m.packet_id);
  w.Varint(2, m.version);
  w.Varint(3, static_cast<std::uint32_t>(m.type));
  w.Str(4, m.tenant_id);
  w.Str(5, m.app_id);
  w.Str(6, m.request_id);
  w.Varint(7, m.session_id);
  w.Varint(8, m.flags);
  w.Varint(9, m.payload_encoding);
  w.Varint(10, m.timestamp_ms);
  w.Str(11, m.trace_id);
  w.Raw(m.unknown_fields);
}

Result<SignalingHeader> DecodeSignalingHeaderImpl(std::string_view bytes, int depth) {
  using M = SignalingHeader;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_U64(1, m.packet_id)
      WIRE_RD_U32(2, m.version)
      WIRE_RD_ENUM(3, m.type, PacketType)
      WIRE_RD_STRING(4, m.tenant_id)
      WIRE_RD_STRING(5, m.app_id)
      WIRE_RD_STRING(6, m.request_id)
      WIRE_RD_U64(7, m.session_id)
      WIRE_RD_U32(8, m.flags)
      WIRE_RD_U32(9, m.payload_encoding)
      WIRE_RD_U64(10, m.timestamp_ms)
      WIRE_RD_STRING(11, m.trace_id)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeSignalingPacketImpl(Writer& w, const SignalingPacket& m) {
  Writer header(kMaxFrameBytes);
  EncodeSignalingHeaderImpl(header, m.header);
  if (header.err != 0) {
    w.Fail(header.err);
    return;
  }
  w.Message(1, header.out);
  w.Bytes(2, m.payload);
  w.Raw(m.unknown_fields);
}

Result<SignalingPacket> DecodeSignalingPacketImpl(std::string_view bytes, int depth) {
  using M = SignalingPacket;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      case 1:
        if (wt == kWireLengthDelimited) {
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto sub = DecodeSignalingHeaderImpl(sv, depth + 1);
          if (!sub) return Result<M>{::uvpp::Error(sub.error())};
          m.header = std::move(sub.value());
          continue;
        }
        break;
      WIRE_RD_BYTES(2, m.payload)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeHandshakeRequestImpl(Writer& w, const HandshakeRequest& m) {
  if (m.supported_compressions.size() > kMaxRepeatedItems) {
    w.Fail(UV_EMSGSIZE);
    return;
  }
  w.Varint(1, m.client_version);
  w.Str(2, m.platform);
  w.Str(3, m.device_id);
  w.Varint(4, m.supported_transports);
  w.Str(5, m.network_type);
  w.Varint(6, m.client_time_ms);
  w.Bytes(7, m.nonce);
  for (const auto& s : m.supported_compressions) w.StrAlways(8, s);
  w.Raw(m.unknown_fields);
}

Result<HandshakeRequest> DecodeHandshakeRequestImpl(std::string_view bytes, int depth) {
  using M = HandshakeRequest;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_U32(1, m.client_version)
      WIRE_RD_STRING(2, m.platform)
      WIRE_RD_STRING(3, m.device_id)
      WIRE_RD_U32(4, m.supported_transports)
      WIRE_RD_STRING(5, m.network_type)
      WIRE_RD_U64(6, m.client_time_ms)
      WIRE_RD_BYTES(7, m.nonce)
      case 8:
        if (wt == kWireLengthDelimited) {
          if (m.supported_compressions.size() >= kMaxRepeatedItems)
            return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string s;
          if (!r.ReadStringInto(s)) return ReaderFail<M>(r);
          m.supported_compressions.push_back(std::move(s));
          continue;
        }
        break;
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeHandshakeResponseImpl(Writer& w, const HandshakeResponse& m) {
  if (m.supported_compressions.size() > kMaxRepeatedItems) {
    w.Fail(UV_EMSGSIZE);
    return;
  }
  w.Varint(1, m.server_version);
  w.Varint(2, m.server_time_ms);
  w.Varint(3, m.heartbeat_interval_sec);
  w.Varint(4, m.heartbeat_timeout_sec);
  w.Varint(5, m.max_frame_bytes);
  w.Bytes(6, m.server_nonce);
  for (const auto& s : m.supported_compressions) w.StrAlways(7, s);
  w.Str(8, m.session_challenge);
  w.Raw(m.unknown_fields);
}

Result<HandshakeResponse> DecodeHandshakeResponseImpl(std::string_view bytes, int depth) {
  using M = HandshakeResponse;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_U32(1, m.server_version)
      WIRE_RD_U64(2, m.server_time_ms)
      WIRE_RD_U32(3, m.heartbeat_interval_sec)
      WIRE_RD_U32(4, m.heartbeat_timeout_sec)
      WIRE_RD_U32(5, m.max_frame_bytes)
      WIRE_RD_BYTES(6, m.server_nonce)
      case 7:
        if (wt == kWireLengthDelimited) {
          if (m.supported_compressions.size() >= kMaxRepeatedItems)
            return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string s;
          if (!r.ReadStringInto(s)) return ReaderFail<M>(r);
          m.supported_compressions.push_back(std::move(s));
          continue;
        }
        break;
      WIRE_RD_STRING(8, m.session_challenge)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeRegisterRequestImpl(Writer& w, const RegisterRequest& m) {
  w.Str(1, m.peer_id);
  w.Bytes(2, m.credential);
  w.Str(3, m.session_token);
  w.Varint(4, m.last_seq);
  w.Str(5, m.client_register_id);
  w.Varint(6, m.client_version);
  w.Str(7, m.platform);
  w.Str(8, m.region);
  w.Str(9, m.isp);
  w.Str(10, m.device_id);
  WriteMapField(w, 11, m.ext);
  w.Raw(m.unknown_fields);
}

Result<RegisterRequest> DecodeRegisterRequestImpl(std::string_view bytes, int depth) {
  using M = RegisterRequest;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, m.peer_id)
      WIRE_RD_BYTES(2, m.credential)
      WIRE_RD_STRING(3, m.session_token)
      WIRE_RD_U64(4, m.last_seq)
      WIRE_RD_STRING(5, m.client_register_id)
      WIRE_RD_U32(6, m.client_version)
      WIRE_RD_STRING(7, m.platform)
      WIRE_RD_STRING(8, m.region)
      WIRE_RD_STRING(9, m.isp)
      WIRE_RD_STRING(10, m.device_id)
      case 11:
        if (wt == kWireLengthDelimited) {
          if (m.ext.size() >= kMaxMapEntries) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto entry = DecodeStringMapEntryImpl(sv, depth + 1);
          if (!entry) return Result<M>{::uvpp::Error(entry.error())};
          m.ext[entry.value().first] = entry.value().second;
          continue;
        }
        break;
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeEndpointImpl(Writer& w, const Endpoint& m) {
  w.Str(1, m.endpoint_id);
  w.Str(2, m.host);
  w.Varint(3, m.port);
  w.Varint(4, static_cast<std::uint32_t>(m.transport));
  w.Varint(5, m.weight);
  w.Str(6, m.region);
  w.Str(7, m.zone);
  w.Str(8, m.isp);
  w.Varint(9, m.priority);
  w.Varint(10, m.expire_at_ms);
  w.Raw(m.unknown_fields);
}

Result<Endpoint> DecodeEndpointImpl(std::string_view bytes, int depth) {
  using M = Endpoint;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, m.endpoint_id)
      WIRE_RD_STRING(2, m.host)
      WIRE_RD_U32(3, m.port)
      WIRE_RD_ENUM(4, m.transport, TransportType)
      WIRE_RD_U32(5, m.weight)
      WIRE_RD_STRING(6, m.region)
      WIRE_RD_STRING(7, m.zone)
      WIRE_RD_STRING(8, m.isp)
      WIRE_RD_U32(9, m.priority)
      WIRE_RD_U64(10, m.expire_at_ms)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void WriteEndpointList(Writer& w, std::uint32_t field, const std::vector<Endpoint>& list) {
  if (w.err != 0) return;
  if (list.size() > kMaxRepeatedItems) {
    w.Fail(UV_EMSGSIZE);
    return;
  }
  for (const auto& ep : list) {
    Writer sub(kMaxFrameBytes);
    EncodeEndpointImpl(sub, ep);
    if (sub.err != 0) {
      w.Fail(sub.err);
      return;
    }
    w.Message(field, sub.out);
  }
}

void EncodeRegisterResponseImpl(Writer& w, const RegisterResponse& m) {
  w.Str(1, m.session_token);
  w.Varint(2, m.session_id);
  w.Varint(3, m.server_time_ms);
  w.Varint(4, m.heartbeat_interval_sec);
  w.Varint(5, m.heartbeat_timeout_sec);
  w.Varint(6, m.endpoint_list_version);
  WriteEndpointList(w, 7, m.endpoints);
  w.Bool(8, m.resync_required);
  WriteMapField(w, 9, m.tenant_config);
  w.Raw(m.unknown_fields);
}

Result<RegisterResponse> DecodeRegisterResponseImpl(std::string_view bytes, int depth) {
  using M = RegisterResponse;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, m.session_token)
      WIRE_RD_U64(2, m.session_id)
      WIRE_RD_U64(3, m.server_time_ms)
      WIRE_RD_U32(4, m.heartbeat_interval_sec)
      WIRE_RD_U32(5, m.heartbeat_timeout_sec)
      WIRE_RD_U64(6, m.endpoint_list_version)
      case 7:
        if (wt == kWireLengthDelimited) {
          if (m.endpoints.size() >= kMaxRepeatedItems)
            return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto ep = DecodeEndpointImpl(sv, depth + 1);
          if (!ep) return Result<M>{::uvpp::Error(ep.error())};
          m.endpoints.push_back(std::move(ep.value()));
          continue;
        }
        break;
      WIRE_RD_BOOL(8, m.resync_required)
      case 9:
        if (wt == kWireLengthDelimited) {
          if (m.tenant_config.size() >= kMaxMapEntries)
            return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto entry = DecodeStringMapEntryImpl(sv, depth + 1);
          if (!entry) return Result<M>{::uvpp::Error(entry.error())};
          m.tenant_config[entry.value().first] = entry.value().second;
          continue;
        }
        break;
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeHeartbeatRequestImpl(Writer& w, const HeartbeatRequest& m) {
  w.Varint(1, m.client_time_ms);
  w.Varint(2, m.last_seq);
  w.Varint(3, m.send_queue_depth);
  w.Raw(m.unknown_fields);
}

Result<HeartbeatRequest> DecodeHeartbeatRequestImpl(std::string_view bytes, int depth) {
  using M = HeartbeatRequest;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_U64(1, m.client_time_ms)
      WIRE_RD_U64(2, m.last_seq)
      WIRE_RD_U32(3, m.send_queue_depth)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeHeartbeatResponseImpl(Writer& w, const HeartbeatResponse& m) {
  w.Varint(1, m.server_time_ms);
  w.Varint(2, m.server_seq);
  w.Varint(3, m.heartbeat_interval_sec);
  w.Raw(m.unknown_fields);
}

Result<HeartbeatResponse> DecodeHeartbeatResponseImpl(std::string_view bytes, int depth) {
  using M = HeartbeatResponse;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_U64(1, m.server_time_ms)
      WIRE_RD_U64(2, m.server_seq)
      WIRE_RD_U32(3, m.heartbeat_interval_sec)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeMigrateNotifyImpl(Writer& w, const MigrateNotify& m) {
  w.Str(1, m.reason);
  w.Varint(2, m.delay_min_ms);
  w.Varint(3, m.delay_max_ms);
  w.Varint(4, m.deadline_ms);
  w.Varint(5, m.endpoint_list_version);
  WriteEndpointList(w, 6, m.preferred_endpoints);
  w.Raw(m.unknown_fields);
}

Result<MigrateNotify> DecodeMigrateNotifyImpl(std::string_view bytes, int depth) {
  using M = MigrateNotify;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, m.reason)
      WIRE_RD_U32(2, m.delay_min_ms)
      WIRE_RD_U32(3, m.delay_max_ms)
      WIRE_RD_U64(4, m.deadline_ms)
      WIRE_RD_U64(5, m.endpoint_list_version)
      case 6:
        if (wt == kWireLengthDelimited) {
          if (m.preferred_endpoints.size() >= kMaxRepeatedItems)
            return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto ep = DecodeEndpointImpl(sv, depth + 1);
          if (!ep) return Result<M>{::uvpp::Error(ep.error())};
          m.preferred_endpoints.push_back(std::move(ep.value()));
          continue;
        }
        break;
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeKickNotifyImpl(Writer& w, const KickNotify& m) {
  w.Str(1, m.reason);
  w.Str(2, m.message);
  w.Raw(m.unknown_fields);
}

Result<KickNotify> DecodeKickNotifyImpl(std::string_view bytes, int depth) {
  using M = KickNotify;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, m.reason)
      WIRE_RD_STRING(2, m.message)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeConfigPushImpl(Writer& w, const ConfigPush& m) {
  w.Varint(1, m.endpoint_list_version);
  WriteEndpointList(w, 2, m.endpoints);
  w.Varint(3, m.heartbeat_interval_sec);
  WriteMapField(w, 4, m.tenant_config);
  w.Raw(m.unknown_fields);
}

Result<ConfigPush> DecodeConfigPushImpl(std::string_view bytes, int depth) {
  using M = ConfigPush;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_U64(1, m.endpoint_list_version)
      case 2:
        if (wt == kWireLengthDelimited) {
          if (m.endpoints.size() >= kMaxRepeatedItems)
            return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto ep = DecodeEndpointImpl(sv, depth + 1);
          if (!ep) return Result<M>{::uvpp::Error(ep.error())};
          m.endpoints.push_back(std::move(ep.value()));
          continue;
        }
        break;
      WIRE_RD_U32(3, m.heartbeat_interval_sec)
      case 4:
        if (wt == kWireLengthDelimited) {
          if (m.tenant_config.size() >= kMaxMapEntries)
            return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto entry = DecodeStringMapEntryImpl(sv, depth + 1);
          if (!entry) return Result<M>{::uvpp::Error(entry.error())};
          m.tenant_config[entry.value().first] = entry.value().second;
          continue;
        }
        break;
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeAckImpl(Writer& w, const Ack& m) {
  w.Str(1, m.request_id);
  w.Varint(2, m.packet_id);
  w.Varint(3, m.code);
  w.Str(4, m.message);
  w.Raw(m.unknown_fields);
}

Result<Ack> DecodeAckImpl(std::string_view bytes, int depth) {
  using M = Ack;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, m.request_id)
      WIRE_RD_U64(2, m.packet_id)
      WIRE_RD_U32(3, m.code)
      WIRE_RD_STRING(4, m.message)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeErrorImpl(Writer& w, const Error& m) {
  w.Varint(1, m.code);
  w.Str(2, m.message);
  w.Str(3, m.request_id);
  w.Bool(4, m.retryable);
  w.Varint(5, m.retry_after_ms);
  w.Raw(m.unknown_fields);
}

Result<Error> DecodeErrorImpl(std::string_view bytes, int depth) {
  using M = Error;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_U32(1, m.code)
      WIRE_RD_STRING(2, m.message)
      WIRE_RD_STRING(3, m.request_id)
      WIRE_RD_BOOL(4, m.retryable)
      WIRE_RD_U32(5, m.retry_after_ms)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodePushDeliverImpl(Writer& w, const PushDeliver& m) {
  w.Str(1, m.push_id);
  w.Str(2, m.tenant_id);
  w.Str(3, m.app_id);
  w.Str(4, m.target_peer_id);
  w.Varint(5, m.seq);
  w.Bytes(6, m.tenant_packet);
  w.Varint(7, m.expire_at_ms);
  w.Varint(8, m.flags);
  w.Raw(m.unknown_fields);
}

Result<PushDeliver> DecodePushDeliverImpl(std::string_view bytes, int depth) {
  using M = PushDeliver;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, m.push_id)
      WIRE_RD_STRING(2, m.tenant_id)
      WIRE_RD_STRING(3, m.app_id)
      WIRE_RD_STRING(4, m.target_peer_id)
      WIRE_RD_U64(5, m.seq)
      WIRE_RD_BYTES(6, m.tenant_packet)
      WIRE_RD_U64(7, m.expire_at_ms)
      WIRE_RD_U32(8, m.flags)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeTenantHeaderImpl(Writer& w, const TenantHeader& m) {
  w.Str(1, m.tenant_id);
  w.Str(2, m.app_id);
  w.Str(3, m.tenant_msg_type);
  w.Varint(4, m.tenant_seq);
  w.Str(5, m.client_msg_id);
  w.Varint(6, m.version);
  w.Varint(7, m.timestamp_ms);
  WriteMapField(w, 8, m.ext);
  w.Raw(m.unknown_fields);
}

Result<TenantHeader> DecodeTenantHeaderImpl(std::string_view bytes, int depth) {
  using M = TenantHeader;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      WIRE_RD_STRING(1, m.tenant_id)
      WIRE_RD_STRING(2, m.app_id)
      WIRE_RD_STRING(3, m.tenant_msg_type)
      WIRE_RD_U64(4, m.tenant_seq)
      WIRE_RD_STRING(5, m.client_msg_id)
      WIRE_RD_U32(6, m.version)
      WIRE_RD_U64(7, m.timestamp_ms)
      case 8:
        if (wt == kWireLengthDelimited) {
          if (m.ext.size() >= kMaxMapEntries) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto entry = DecodeStringMapEntryImpl(sv, depth + 1);
          if (!entry) return Result<M>{::uvpp::Error(entry.error())};
          m.ext[entry.value().first] = entry.value().second;
          continue;
        }
        break;
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

void EncodeTenantPacketImpl(Writer& w, const TenantPacket& m) {
  Writer header(kMaxFrameBytes);
  EncodeTenantHeaderImpl(header, m.header);
  if (header.err != 0) {
    w.Fail(header.err);
    return;
  }
  w.Message(1, header.out);
  w.Bytes(2, m.payload);
  w.Raw(m.unknown_fields);
}

Result<TenantPacket> DecodeTenantPacketImpl(std::string_view bytes, int depth) {
  using M = TenantPacket;
  if (!CheckDepth(depth)) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  if (bytes.size() > kMaxFrameBytes) return Result<M>{::uvpp::Error(UV_EMSGSIZE)};
  Reader r(bytes);
  M m;
  while (!r.Empty()) {
    const std::uint8_t* start = r.p;
    std::uint32_t field = 0;
    std::uint32_t wt = 0;
    if (!r.ReadTag(field, wt)) return ReaderFail<M>(r);
    switch (field) {
      case 1:
        if (wt == kWireLengthDelimited) {
          std::string_view sv;
          if (!r.ReadLengthSlice(sv)) return ReaderFail<M>(r);
          auto sub = DecodeTenantHeaderImpl(sv, depth + 1);
          if (!sub) return Result<M>{::uvpp::Error(sub.error())};
          m.header = std::move(sub.value());
          continue;
        }
        break;
      WIRE_RD_BYTES(2, m.payload)
      default:
        break;
    }
    if (!r.Skip(wt)) return ReaderFail<M>(r);
    m.unknown_fields.append(reinterpret_cast<const char*>(start),
                            static_cast<std::size_t>(r.p - start));
  }
  return Result<M>{std::move(m)};
}

#undef WIRE_RD_U64
#undef WIRE_RD_U32
#undef WIRE_RD_ENUM
#undef WIRE_RD_BOOL
#undef WIRE_RD_STRING
#undef WIRE_RD_BYTES

template <typename M, typename EncodeFn>
Result<std::string> FinishEncode(EncodeFn&& fn) {
  Writer w(kMaxFrameBytes);
  fn(w);
  if (w.err != 0) return Result<std::string>{::uvpp::Error(w.err)};
  return Result<std::string>{std::move(w.out)};
}

}  // namespace

// ---------------------------------------------------------------------------
// 公开接口
// ---------------------------------------------------------------------------

#define UVPP_DEFINE_WIRE_CODEC(Message)                                            \
  Result<std::string> Encode##Message(const Message& message) {                    \
    return FinishEncode<Message>(                                                 \
        [&](Writer& w) { Encode##Message##Impl(w, message); });                    \
  }                                                                               \
  Result<Message> Decode##Message(std::string_view bytes) {                        \
    return Decode##Message##Impl(bytes, 0);                                        \
  }

UVPP_DEFINE_WIRE_CODEC(SignalingHeader)
UVPP_DEFINE_WIRE_CODEC(SignalingPacket)
UVPP_DEFINE_WIRE_CODEC(HandshakeRequest)
UVPP_DEFINE_WIRE_CODEC(HandshakeResponse)
UVPP_DEFINE_WIRE_CODEC(RegisterRequest)
UVPP_DEFINE_WIRE_CODEC(Endpoint)
UVPP_DEFINE_WIRE_CODEC(RegisterResponse)
UVPP_DEFINE_WIRE_CODEC(HeartbeatRequest)
UVPP_DEFINE_WIRE_CODEC(HeartbeatResponse)
UVPP_DEFINE_WIRE_CODEC(MigrateNotify)
UVPP_DEFINE_WIRE_CODEC(KickNotify)
UVPP_DEFINE_WIRE_CODEC(ConfigPush)
UVPP_DEFINE_WIRE_CODEC(Ack)
UVPP_DEFINE_WIRE_CODEC(Error)
UVPP_DEFINE_WIRE_CODEC(PushDeliver)
UVPP_DEFINE_WIRE_CODEC(TenantHeader)
UVPP_DEFINE_WIRE_CODEC(TenantPacket)

#undef UVPP_DEFINE_WIRE_CODEC

std::uint32_t CheckPacketVersion(const SignalingHeader& header) noexcept {
  if (header.version != kProtocolVersion) {
    return static_cast<std::uint32_t>(ErrorCode::kProtocolVersionUnsupported);
  }
  if (header.payload_encoding != kPayloadProtobuf) {
    return static_cast<std::uint32_t>(ErrorCode::kProtocolVersionUnsupported);
  }
  return 0;
}

bool ParsePacketType(std::uint32_t value, PacketType* out) noexcept {
  switch (static_cast<PacketType>(value)) {
    case PacketType::kUnspecified:
    case PacketType::kHandshakeRequest:
    case PacketType::kHandshakeResponse:
    case PacketType::kRegisterRequest:
    case PacketType::kRegisterResponse:
    case PacketType::kHeartbeatRequest:
    case PacketType::kHeartbeatResponse:
    case PacketType::kTenantMessage:
    case PacketType::kPushDeliver:
    case PacketType::kMigrateNotify:
    case PacketType::kKickNotify:
    case PacketType::kConfigPush:
    case PacketType::kAck:
    case PacketType::kError:
      if (out != nullptr) *out = static_cast<PacketType>(value);
      return true;
    default:
      return false;
  }
}

bool ParseTransportType(std::uint32_t value, TransportType* out) noexcept {
  switch (static_cast<TransportType>(value)) {
    case TransportType::kUnspecified:
    case TransportType::kTlsTcp:
    case TransportType::kQuic:
    case TransportType::kWss:
      if (out != nullptr) *out = static_cast<TransportType>(value);
      return true;
    default:
      return false;
  }
}

bool ParseErrorCode(std::uint32_t value, ErrorCode* out) noexcept {
  switch (static_cast<ErrorCode>(value)) {
    case ErrorCode::kUnspecified:
    case ErrorCode::kProtocolVersionUnsupported:
    case ErrorCode::kHandshakeFailed:
    case ErrorCode::kPeerAuthFailed:
    case ErrorCode::kPeerIdRetired:
    case ErrorCode::kPeerRateLimited:
    case ErrorCode::kPeerBanned:
    case ErrorCode::kSessionInvalid:
    case ErrorCode::kSessionExpired:
    case ErrorCode::kTenantNotFound:
    case ErrorCode::kTenantUnauthorized:
    case ErrorCode::kMessageTooLarge:
    case ErrorCode::kRateLimited:
    case ErrorCode::kServerBusy:
    case ErrorCode::kOverloaded:
    case ErrorCode::kInternalError:
      if (out != nullptr) *out = static_cast<ErrorCode>(value);
      return true;
    default:
      return false;
  }
}

// ---------------------------------------------------------------------------
// 分帧
// ---------------------------------------------------------------------------

Result<std::string> EncodeTcpFrame(std::string_view packet_bytes, std::size_t max_frame_bytes) {
  if (packet_bytes.empty()) return Result<std::string>{::uvpp::Error(UV_EINVAL)};
  if (max_frame_bytes == 0 || max_frame_bytes > kMaxFrameBytes)
    max_frame_bytes = kMaxFrameBytes;
  if (packet_bytes.size() > max_frame_bytes) return Result<std::string>{::uvpp::Error(UV_EMSGSIZE)};
  const std::uint32_t len = static_cast<std::uint32_t>(packet_bytes.size());
  std::string out;
  out.reserve(4 + packet_bytes.size());
  out.push_back(static_cast<char>((len >> 24) & 0xFFu));
  out.push_back(static_cast<char>((len >> 16) & 0xFFu));
  out.push_back(static_cast<char>((len >> 8) & 0xFFu));
  out.push_back(static_cast<char>(len & 0xFFu));
  out.append(packet_bytes.data(), packet_bytes.size());
  return Result<std::string>{std::move(out)};
}

Result<std::string> EncodeSignalingPacketFrame(const SignalingPacket& packet) {
  auto bytes = EncodeSignalingPacket(packet);
  if (!bytes) return Result<std::string>{::uvpp::Error(bytes.error())};
  if (bytes.value().size() > kMaxFrameBytes) return Result<std::string>{::uvpp::Error(UV_EMSGSIZE)};
  return bytes;
}

Result<std::string> EncodeFramedPacket(TransportType transport, const SignalingPacket& packet,
                                       std::size_t max_frame_bytes) {
  if (max_frame_bytes == 0 || max_frame_bytes > kMaxFrameBytes)
    max_frame_bytes = kMaxFrameBytes;
  auto encoded = EncodeSignalingPacket(packet);
  if (!encoded) return Result<std::string>{::uvpp::Error(encoded.error())};
  if (encoded.value().empty() || encoded.value().size() > max_frame_bytes)
    return Result<std::string>{::uvpp::Error(UV_EMSGSIZE)};
  switch (transport) {
    case TransportType::kTlsTcp:
      return EncodeTcpFrame(encoded.value(), max_frame_bytes);
    case TransportType::kWss:
    case TransportType::kQuic:
      return Result<std::string>{std::move(encoded.value())};
    case TransportType::kUnspecified:
    default:
      return Result<std::string>{::uvpp::Error(UV_EINVAL)};
  }
}

FrameDecoder::FrameDecoder(TransportType transport, std::size_t max_frame_bytes)
    : transport_(transport) {
  max_frame_bytes_ = (max_frame_bytes == 0 || max_frame_bytes > kMaxFrameBytes)
                         ? kMaxFrameBytes
                         : max_frame_bytes;
}

FrameDecoder::~FrameDecoder() = default;

void FrameDecoder::Fail(int err) {
  if (!failed_) {
    failed_ = true;
    fail_err_ = err != 0 ? err : UV_EPROTO;
  }
}

void FrameDecoder::Reset() {
  buffer_.clear();
  read_offset_ = 0;
  ready_.clear();
  ready_pos_ = 0;
  failed_ = false;
  fail_err_ = 0;
}

Result<void> FrameDecoder::Append(std::span<const std::uint8_t> bytes) {
  if (failed_) return Result<void>{::uvpp::Error(fail_err_)};
  if (transport_ == TransportType::kUnspecified) {
    Fail(UV_EINVAL);
    return Result<void>{::uvpp::Error(fail_err_)};
  }
  if (transport_ == TransportType::kTlsTcp) {
    if (!bytes.empty()) {
      buffer_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    return Result<void>{};
  }
  // WSS / QUIC：一次 Append 就是一整帧（一帧一包）。
  if (bytes.empty()) {
    Fail(UV_EPROTO);
    return Result<void>{::uvpp::Error(fail_err_)};
  }
  if (bytes.size() > max_frame_bytes_) {
    Fail(UV_EMSGSIZE);
    return Result<void>{::uvpp::Error(fail_err_)};
  }
  ready_.emplace_back(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  return Result<void>{};
}

Result<std::optional<std::string>> FrameDecoder::Next() {
  if (ready_pos_ < ready_.size()) {
    return Result<std::optional<std::string>>{std::move(ready_[ready_pos_++])};
  }
  if (failed_) return Result<std::optional<std::string>>{::uvpp::Error(fail_err_)};
  if (transport_ != TransportType::kTlsTcp) {
    return Result<std::optional<std::string>>{std::optional<std::string>{}};
  }
  const std::size_t avail = buffer_.size() - read_offset_;
  if (avail < 4) return Result<std::optional<std::string>>{std::optional<std::string>{}};
  const std::uint8_t* hdr =
      reinterpret_cast<const std::uint8_t*>(buffer_.data() + read_offset_);
  const std::uint32_t len = (static_cast<std::uint32_t>(hdr[0]) << 24) |
                            (static_cast<std::uint32_t>(hdr[1]) << 16) |
                            (static_cast<std::uint32_t>(hdr[2]) << 8) |
                            static_cast<std::uint32_t>(hdr[3]);
  if (len == 0) {
    Fail(UV_EPROTO);
    return Result<std::optional<std::string>>{::uvpp::Error(fail_err_)};
  }
  if (len > max_frame_bytes_) {
    Fail(UV_EMSGSIZE);
    return Result<std::optional<std::string>>{::uvpp::Error(fail_err_)};
  }
  if (avail < 4 + static_cast<std::size_t>(len)) {
    return Result<std::optional<std::string>>{std::optional<std::string>{}};
  }
  std::string frame(buffer_.data() + read_offset_ + 4, len);
  read_offset_ += 4 + len;
  if (read_offset_ == buffer_.size()) {
    buffer_.clear();
    read_offset_ = 0;
  } else if (read_offset_ >= 64 * 1024) {
    buffer_.erase(0, read_offset_);
    read_offset_ = 0;
  }
  return Result<std::optional<std::string>>{std::move(frame)};
}

Result<SignalingPacket> DecodeWssFrame(std::string_view frame_bytes,
                                       std::size_t max_frame_bytes) {
  if (max_frame_bytes == 0 || max_frame_bytes > kMaxFrameBytes)
    max_frame_bytes = kMaxFrameBytes;
  if (frame_bytes.empty()) return Result<SignalingPacket>{::uvpp::Error(UV_EPROTO)};
  if (frame_bytes.size() > max_frame_bytes) return Result<SignalingPacket>{::uvpp::Error(UV_EMSGSIZE)};
  return DecodeSignalingPacket(frame_bytes);
}

Result<SignalingPacket> DecodeQuicStreamFrame(std::string_view stream_bytes,
                                              std::size_t max_frame_bytes) {
  if (max_frame_bytes == 0 || max_frame_bytes > kMaxFrameBytes)
    max_frame_bytes = kMaxFrameBytes;
  if (stream_bytes.empty()) return Result<SignalingPacket>{::uvpp::Error(UV_EPROTO)};
  if (stream_bytes.size() > max_frame_bytes) return Result<SignalingPacket>{::uvpp::Error(UV_EMSGSIZE)};
  return DecodeSignalingPacket(stream_bytes);
}

}  // namespace wire
}  // namespace signaling
}  // namespace uvpp
