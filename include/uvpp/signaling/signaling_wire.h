// uvpp - 信令对外协议层（任务书 v1.1 §10；PLAN-SIGNALING §14 L1）。
//
// 两层消息：
//   SignalingPacket { SignalingHeader header; bytes payload; }
//   TenantPacket    { TenantHeader header;    bytes payload; }
// 当 `SignalingHeader.type == TENANT_MESSAGE` 时 `SignalingPacket.payload` 就是
// 序列化后的 `TenantPacket`；其余类型的 payload 是对应外层消息体
// （HandshakeRequest / RegisterResponse / ...）。
//
// 编解码是**手写 proto3 wire 子集**（varint / fixed32 / fixed64 / length-delimited，
// 未知字段跳过并按原字节保留）：
//   * 不依赖 libprotobuf / protoc：任何构型（含 UVPP_PROTOBUF=OFF）都能编译，OFF 构建
//     无需生成器（PLAN-SIGNALING §14.2 裁决 1）；
//   * 规范源 .proto 在 proto/signaling/v1/signaling.proto 与 proto/tenant/v1/tenant.proto，
//     由 golden 字节串与 Python protoc 实现双向校验（tests/proto_golden/signaling_v1.golden）；
//   * 编码是规范 proto3：零值标量/空串/空 repeated/空 map 不写，map 按 key 升序写，
//     未识别字段原样追加在末尾（解码→再编码保真）。
//
// 硬上限（超了报错，不截断）：
//   单帧 ≤ 1 MiB、单个 string 字段 ≤ 64 KiB、单个 repeated 字段 ≤ 4096 项、
//   map ≤ 256 项、嵌套深度 ≤ 8。
//
// 分帧：
//   * TLS/TCP：4 字节大端长度前缀 + 一个 SignalingPacket（`TcpFrameDecoder` 处理半包/粘包）；
//   * WSS    ：一个二进制帧 = 一个 SignalingPacket（无前缀）；
//   * QUIC   ：一条 stream = 一个 SignalingPacket（裸 QUIC 报文，不加自定义包头）。
//
// `SignalingHeader.payload_encoding` v1 只接受 0（Protobuf）；其它值不接受，也不回退 JSON，
// 由 `CheckPacketVersion()` 返回 `ErrorCode::kProtocolVersionUnsupported` 供调用方回 Error 包。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace signaling {
namespace wire {

// ---------------------------------------------------------------------------
// 常量与上限
// ---------------------------------------------------------------------------

/// 外层协议版本（SignalingHeader.version 当前值）。
inline constexpr std::uint32_t kProtocolVersion = 1u;
/// 单帧上限（含外层与租户 payload）：1 MiB。
inline constexpr std::size_t kMaxFrameBytes = 1u << 20;
/// 单个 string 字段上限：64 KiB。
inline constexpr std::size_t kMaxStringBytes = 64u << 10;
/// 单个 repeated 字段最多项数。
inline constexpr std::size_t kMaxRepeatedItems = 4096;
/// map 字段最多条目数。
inline constexpr std::size_t kMaxMapEntries = 256;
/// 嵌套消息深度上限。
inline constexpr std::size_t kMaxNestingDepth = 8;

/// SignalingHeader.flags 位定义。
inline constexpr std::uint32_t kHeaderFlagAckRequired = 1u << 0;
inline constexpr std::uint32_t kHeaderFlagCompressed = 1u << 1;
inline constexpr std::uint32_t kHeaderFlagEncrypted = 1u << 2;

/// SignalingHeader.payload_encoding 取值（v1 只接受 kPayloadProtobuf）。
inline constexpr std::uint32_t kPayloadProtobuf = 0u;
inline constexpr std::uint32_t kPayloadJson = 1u;       // 预留，未协商不得启用
inline constexpr std::uint32_t kPayloadEncrypted = 2u;  // 预留

/// PushDeliver.flags 位定义。
inline constexpr std::uint32_t kPushFlagAckRequired = 1u << 0;
inline constexpr std::uint32_t kPushFlagDroppable = 1u << 1;

// ---------------------------------------------------------------------------
// 枚举（数值与 proto/signaling/v1/signaling.proto 一一对应，只增不删不复用）
// ---------------------------------------------------------------------------

enum class TransportType : std::uint32_t {
  kUnspecified = 0,
  kTlsTcp = 1,
  kQuic = 2,
  kWss = 3,
};

enum class PacketType : std::uint32_t {
  kUnspecified = 0,
  kHandshakeRequest = 1,
  kHandshakeResponse = 2,
  kRegisterRequest = 3,
  kRegisterResponse = 4,
  kHeartbeatRequest = 5,
  kHeartbeatResponse = 6,
  kTenantMessage = 7,
  kPushDeliver = 8,
  kMigrateNotify = 9,
  kKickNotify = 10,
  kConfigPush = 11,
  kAck = 20,
  kError = 21,
};

enum class ErrorCode : std::uint32_t {
  kUnspecified = 0,
  kProtocolVersionUnsupported = 1001,
  kHandshakeFailed = 1002,
  kPeerAuthFailed = 2001,
  kPeerIdRetired = 2002,
  kPeerRateLimited = 2003,
  kPeerBanned = 2004,
  kSessionInvalid = 2005,
  kSessionExpired = 2006,
  kTenantNotFound = 3001,
  kTenantUnauthorized = 3002,
  kMessageTooLarge = 3003,
  kRateLimited = 4001,
  kServerBusy = 4002,
  kOverloaded = 4003,
  kInternalError = 5000,
};

// ---------------------------------------------------------------------------
// 消息（字段号见 proto/signaling/v1/signaling.proto；`unknown_fields` 保留未识别字段原字节）
// ---------------------------------------------------------------------------

struct SignalingHeader {
  std::uint64_t packet_id = 0;
  std::uint32_t version = 0;
  PacketType type = PacketType::kUnspecified;
  std::string tenant_id;
  std::string app_id;
  std::string request_id;
  std::uint64_t session_id = 0;
  std::uint32_t flags = 0;
  std::uint32_t payload_encoding = 0;
  std::uint64_t timestamp_ms = 0;
  std::string trace_id;
  std::string unknown_fields;
};

struct SignalingPacket {
  SignalingHeader header;
  std::string payload;
  std::string unknown_fields;
};

struct HandshakeRequest {
  std::uint32_t client_version = 0;
  std::string platform;
  std::string device_id;
  std::uint32_t supported_transports = 0;
  std::string network_type;
  std::uint64_t client_time_ms = 0;
  std::string nonce;  // bytes
  std::vector<std::string> supported_compressions;
  std::string unknown_fields;
};

struct HandshakeResponse {
  std::uint32_t server_version = 0;
  std::uint64_t server_time_ms = 0;
  std::uint32_t heartbeat_interval_sec = 0;
  std::uint32_t heartbeat_timeout_sec = 0;
  std::uint32_t max_frame_bytes = 0;
  std::string server_nonce;  // bytes
  std::vector<std::string> supported_compressions;
  std::string session_challenge;
  std::string unknown_fields;
};

struct RegisterRequest {
  std::string peer_id;
  std::string credential;  // bytes
  std::string session_token;
  std::uint64_t last_seq = 0;
  std::string client_register_id;
  std::uint32_t client_version = 0;
  std::string platform;
  std::string region;
  std::string isp;
  std::string device_id;
  std::map<std::string, std::string> ext;
  std::string unknown_fields;
};

struct Endpoint {
  std::string endpoint_id;
  std::string host;
  std::uint32_t port = 0;
  TransportType transport = TransportType::kUnspecified;
  std::uint32_t weight = 0;
  std::string region;
  std::string zone;
  std::string isp;
  std::uint32_t priority = 0;
  std::uint64_t expire_at_ms = 0;
  std::string unknown_fields;
};

struct RegisterResponse {
  std::string session_token;
  std::uint64_t session_id = 0;
  std::uint64_t server_time_ms = 0;
  std::uint32_t heartbeat_interval_sec = 0;
  std::uint32_t heartbeat_timeout_sec = 0;
  std::uint64_t endpoint_list_version = 0;
  std::vector<Endpoint> endpoints;
  bool resync_required = false;
  std::map<std::string, std::string> tenant_config;
  std::string unknown_fields;
};

struct HeartbeatRequest {
  std::uint64_t client_time_ms = 0;
  std::uint64_t last_seq = 0;
  std::uint32_t send_queue_depth = 0;
  std::string unknown_fields;
};

struct HeartbeatResponse {
  std::uint64_t server_time_ms = 0;
  std::uint64_t server_seq = 0;
  std::uint32_t heartbeat_interval_sec = 0;
  std::string unknown_fields;
};

struct MigrateNotify {
  std::string reason;
  std::uint32_t delay_min_ms = 0;
  std::uint32_t delay_max_ms = 0;
  std::uint64_t deadline_ms = 0;
  std::uint64_t endpoint_list_version = 0;
  std::vector<Endpoint> preferred_endpoints;
  std::string unknown_fields;
};

struct KickNotify {
  std::string reason;
  std::string message;
  std::string unknown_fields;
};

struct ConfigPush {
  std::uint64_t endpoint_list_version = 0;
  std::vector<Endpoint> endpoints;
  std::uint32_t heartbeat_interval_sec = 0;
  std::map<std::string, std::string> tenant_config;
  std::string unknown_fields;
};

struct Ack {
  std::string request_id;
  std::uint64_t packet_id = 0;
  std::uint32_t code = 0;
  std::string message;
  std::string unknown_fields;
};

struct Error {
  std::uint32_t code = 0;
  std::string message;
  std::string request_id;
  bool retryable = false;
  std::uint32_t retry_after_ms = 0;
  std::string unknown_fields;
};

struct PushDeliver {
  std::string push_id;
  std::string tenant_id;
  std::string app_id;
  std::string target_peer_id;
  std::uint64_t seq = 0;
  std::string tenant_packet;  // bytes（序列化后的 TenantPacket）
  std::uint64_t expire_at_ms = 0;
  std::uint32_t flags = 0;
  std::string unknown_fields;
};

struct TenantHeader {
  std::string tenant_id;
  std::string app_id;
  std::string tenant_msg_type;
  std::uint64_t tenant_seq = 0;
  std::string client_msg_id;
  std::uint32_t version = 0;
  std::uint64_t timestamp_ms = 0;
  std::map<std::string, std::string> ext;
  std::string unknown_fields;
};

struct TenantPacket {
  TenantHeader header;
  std::string payload;  // bytes（租户自定义 Protobuf）
  std::string unknown_fields;
};

// ---------------------------------------------------------------------------
// 消息编解码（参数/返回都是序列化字节，不含任何传输分帧前缀）
// ---------------------------------------------------------------------------

#define UVPP_SIGNALING_WIRE_DECLARE(Message)                                  \
  UVPP_API Result<std::string> Encode##Message(const Message& message);       \
  UVPP_API Result<Message> Decode##Message(std::string_view bytes);

UVPP_SIGNALING_WIRE_DECLARE(SignalingHeader)
UVPP_SIGNALING_WIRE_DECLARE(SignalingPacket)
UVPP_SIGNALING_WIRE_DECLARE(HandshakeRequest)
UVPP_SIGNALING_WIRE_DECLARE(HandshakeResponse)
UVPP_SIGNALING_WIRE_DECLARE(RegisterRequest)
UVPP_SIGNALING_WIRE_DECLARE(Endpoint)
UVPP_SIGNALING_WIRE_DECLARE(RegisterResponse)
UVPP_SIGNALING_WIRE_DECLARE(HeartbeatRequest)
UVPP_SIGNALING_WIRE_DECLARE(HeartbeatResponse)
UVPP_SIGNALING_WIRE_DECLARE(MigrateNotify)
UVPP_SIGNALING_WIRE_DECLARE(KickNotify)
UVPP_SIGNALING_WIRE_DECLARE(ConfigPush)
UVPP_SIGNALING_WIRE_DECLARE(Ack)
UVPP_SIGNALING_WIRE_DECLARE(Error)
UVPP_SIGNALING_WIRE_DECLARE(PushDeliver)
UVPP_SIGNALING_WIRE_DECLARE(TenantHeader)
UVPP_SIGNALING_WIRE_DECLARE(TenantPacket)

#undef UVPP_SIGNALING_WIRE_DECLARE

// ---------------------------------------------------------------------------
// 协议版本 / 编码兼容判定
// ---------------------------------------------------------------------------

/// 0 = 可继续处理；非 0 = 应回 `Error{code=…}` 的 `ErrorCode`。
/// v1 只接受 `version == 1` 且 `payload_encoding == 0`（Protobuf）；其它值（含 0 版本 /
/// JSON / 加密信封）一律回 `kProtocolVersionUnsupported`（1001），不回退成 JSON。
UVPP_API std::uint32_t CheckPacketVersion(const SignalingHeader& header) noexcept;

/// 枚举名/值保号：把数值转回枚举（未知值原样保留在缺省分支返回 false）。
UVPP_API bool ParsePacketType(std::uint32_t value, PacketType* out) noexcept;
UVPP_API bool ParseTransportType(std::uint32_t value, TransportType* out) noexcept;
UVPP_API bool ParseErrorCode(std::uint32_t value, ErrorCode* out) noexcept;

// ---------------------------------------------------------------------------
// 传输分帧
// ---------------------------------------------------------------------------
//
// TCP   ：[len_be32][SignalingPacket 字节]；len ∈ (0, max_frame_bytes]。
// WSS   ：一帧 = 一个 SignalingPacket（无前缀；Encoded bytes 直接当二进制消息发）。
// QUIC  ：一条 stream = 一个 SignalingPacket（裸 QUIC payload，不加自定义包头）。
//
// `EncodeFramedPacket()` 按 TransportType 选择是否加 4 字节长度前缀；
// `FrameDecoder` 是流式解码器：TCP 支持任意切分（半包/粘包），WSS/QUIC 每次
// `Append()` 必须是一整帧（超一帧或空帧即错）。任何尺寸超限都不截断，直接报错。

/// 给一段已序列化的 SignalingPacket 字节加 TCP 4 字节大端长度前缀。
/// 空帧或 > max_frame_bytes → `UV_EMSGSIZE` / `UV_EINVAL`。
UVPP_API Result<std::string> EncodeTcpFrame(std::string_view packet_bytes,
                                            std::size_t max_frame_bytes = kMaxFrameBytes);

/// 整包编码：SignalingPacket → 字节（≤ kMaxFrameBytes，超限 `UV_EMSGSIZE`）。
UVPP_API Result<std::string> EncodeSignalingPacketFrame(const SignalingPacket& packet);

/// 按传输类型编码：TCP 加 4 字节长度前缀；WSS / QUIC 原样返回（裸 SignalingPacket）。
/// TransportType::kUnspecified → `UV_EINVAL`。
UVPP_API Result<std::string> EncodeFramedPacket(TransportType transport,
                                                const SignalingPacket& packet,
                                                std::size_t max_frame_bytes = kMaxFrameBytes);

/// 流式分帧解码器（TCP：半包/粘包；WSS/QUIC：一帧一包）。
class UVPP_API FrameDecoder {
 public:
  explicit FrameDecoder(TransportType transport, std::size_t max_frame_bytes = kMaxFrameBytes);

  ~FrameDecoder();
  FrameDecoder(const FrameDecoder&) = delete;
  FrameDecoder& operator=(const FrameDecoder&) = delete;

  /// 喂入字节。返回本次新解出的**完整帧**（已去掉长度前缀），按到达顺序 push。
  /// TCP 下可任意切分；WSS/QUIC 下一个非空 buffer 视为一整帧（必须 ≤ max_frame_bytes）。
  /// 帧长度非法（0 或超限）或粘性错误状态下调用 → 返回错误并进入失败态（需 Reset）。
  Result<void> Append(std::span<const std::uint8_t> bytes);

  /// 取下一帧；没有完整帧返回 `std::nullopt`。
  Result<std::optional<std::string>> Next();

  /// 失败态：只有 Reset() 能恢复（长度前缀已经不可信，不能继续按它同步流）。
  bool failed() const noexcept { return failed_; }
  /// 清空缓冲与错误状态。
  void Reset();

  /// 已缓存但尚未组成完整帧的字节数（TCP 半包诊断用）。
  std::size_t buffered_bytes() const noexcept { return buffer_.size(); }
  TransportType transport() const noexcept { return transport_; }

 private:
  TransportType transport_;
  std::size_t max_frame_bytes_;
  std::string buffer_;
  std::size_t read_offset_ = 0;
  std::vector<std::string> ready_;
  std::size_t ready_pos_ = 0;
  bool failed_ = false;
  int fail_err_ = 0;

  void Fail(int err);
};

/// 便捷函数：WSS 二进制帧 / QUIC stream 整包解码（校验尺寸后转 `DecodeSignalingPacket`）。
UVPP_API Result<SignalingPacket> DecodeWssFrame(std::string_view frame_bytes,
                                                std::size_t max_frame_bytes = kMaxFrameBytes);
UVPP_API Result<SignalingPacket> DecodeQuicStreamFrame(std::string_view stream_bytes,
                                                      std::size_t max_frame_bytes = kMaxFrameBytes);

}  // namespace wire
}  // namespace signaling
}  // namespace uvpp
