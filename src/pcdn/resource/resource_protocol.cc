// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/resource_protocol.h>

#include <uv.h>

#include <uvpp/core/util/codec.h>

#if defined(UVPP_HAS_PROTOBUF) && UVPP_HAS_PROTOBUF
#include <uvpp/proto/envelope.h>
#include <uvpp/v1/envelope.pb.h>

#include <google/protobuf/io/coded_stream.h>

#include <cstring>
#include <string>
#include <utility>
#endif

namespace uvpp {
namespace pcdn {
namespace resource {

bool IsKnownMessageType(std::uint16_t type) noexcept {
  switch (static_cast<MessageType>(type)) {
    case MessageType::kDeployBlockRequest:
    case MessageType::kDeployBlockResponse:
    case MessageType::kResourceNodeListRequest:
    case MessageType::kResourceNodeListResponse:
    case MessageType::kResourceBindRequest:
    case MessageType::kResourceBindResponse:
    case MessageType::kBlockRequest:
    case MessageType::kBlockResponse:
    case MessageType::kPieceRequest:
    case MessageType::kPieceResponse:
    case MessageType::kDeleteBlockCommandRequest:
    case MessageType::kDeleteBlockCommandResponse:
      return true;
  }
  return false;
}

const char* MessageTypeName(std::uint16_t type) noexcept {
  switch (static_cast<MessageType>(type)) {
    case MessageType::kDeployBlockRequest: return "DeployBlockRequest";
    case MessageType::kDeployBlockResponse: return "DeployBlockResponse";
    case MessageType::kResourceNodeListRequest: return "ResourceNodeListRequest";
    case MessageType::kResourceNodeListResponse: return "ResourceNodeListResponse";
    case MessageType::kResourceBindRequest: return "ResourceBindRequest";
    case MessageType::kResourceBindResponse: return "ResourceBindResponse";
    case MessageType::kBlockRequest: return "BlockRequest";
    case MessageType::kBlockResponse: return "BlockResponse";
    case MessageType::kPieceRequest: return "PieceRequest";
    case MessageType::kPieceResponse: return "PieceResponse";
    case MessageType::kDeleteBlockCommandRequest: return "DeleteBlockCommandRequest";
    case MessageType::kDeleteBlockCommandResponse: return "DeleteBlockCommandResponse";
  }
  return "unknown";
}

const char* StatusName(std::uint16_t status) noexcept {
  switch (static_cast<Status>(status)) {
    case Status::kOk: return "OK";
    case Status::kError: return "Error";
    case Status::kBadArgument: return "BadArgument";
    case Status::kResourceNotFound: return "ResourceNotFound";
    case Status::kResourceIdentityMismatch: return "ResourceIdentityMismatch";
    case Status::kBlockNotFound: return "BlockNotFound";
    case Status::kPieceNotFound: return "PieceNotFound";
    case Status::kLayoutError: return "LayoutError";
    case Status::kHashMismatch: return "HashMismatch";
    case Status::kTicketInvalid: return "TicketInvalid";
    case Status::kTicketExpired: return "TicketExpired";
    case Status::kPermissionDenied: return "PermissionDenied";
    case Status::kNodeUnavailable: return "NodeUnavailable";
    case Status::kNodeOverloaded: return "NodeOverloaded";
    case Status::kDataIncomplete: return "DataIncomplete";
    case Status::kInternal: return "Internal";
    case Status::kRetryRequired: return "RetryRequired";
    case Status::kRateLimited: return "RateLimited";
    case Status::kUnsupported: return "Unsupported";
  }
  return "unknown";
}

#if defined(UVPP_HAS_PROTOBUF) && UVPP_HAS_PROTOBUF

// ---------------------------------------------------------------------------
// protobuf 构型（PLAN-PROTOBUF §5 P3b）：控制头收进 uvpp.v1.EnvelopeHeader，
// payload 保持裸字节。字段映射见 resource_protocol.h 的头注释。
// ---------------------------------------------------------------------------
namespace {

/// 裸解析：不做 header 语义判定，由调用方按"宽容（PeekHeader）/ 严格（DecodeEnvelope）"分别判。
/// 不复用 `proto::Decode` 是因为它一上来就把版本不符报成 `UV_ENOTSUP`，
/// 而 `PeekHeader` 恰恰要在版本不符时也能把 header 交出来（好回一条同版本的 kUnsupported）。
Result<v1::Envelope> ParseRaw(std::span<const std::uint8_t> in) {
  if (in.empty()) return Error(UV_EPROTO);
  v1::Envelope parsed;
  google::protobuf::io::CodedInputStream input(in.data(), static_cast<int>(in.size()));
  input.SetTotalBytesLimit(static_cast<int>(proto::kMaxEnvelopeBytes));
  input.SetRecursionLimit(proto::kMaxNestingDepth);
  if (!parsed.ParseFromCodedStream(&input)) return Error(UV_EPROTO);
  if (!input.ConsumedEntireMessage()) return Error(UV_EPROTO);
  return parsed;
}

/// header -> 公开的 `Header`。只做位宽收拢；语义判定在 `DecodeEnvelope`。
Result<Header> ToHeader(const v1::Envelope& parsed) {
  const auto& header = parsed.header();
  if (header.wire_version() > 0xFF || header.flags() > 0xFF || header.msg_type() > 0xFFFF ||
      header.status() > 0xFFFF) {
    // 旧协议里这几个字段是 u8/u16；超出说明是别的版本或别家实现，不能静默截断。
    return Error(UV_EPROTO);
  }
  Header out;
  out.version = static_cast<std::uint8_t>(header.wire_version());
  out.flags = static_cast<std::uint8_t>(header.flags());
  out.type = static_cast<MessageType>(static_cast<std::uint16_t>(header.msg_type()));
  out.request_id = header.request_id();
  out.status = static_cast<Status>(static_cast<std::uint16_t>(header.status()));
  out.payload_length = static_cast<std::uint32_t>(parsed.payload().size());
  return out;
}

bool FitsLimits(std::size_t size, Limits limits) {
  return size <= limits.max_message_bytes && size <= kMaxMessageBytes;
}

}  // namespace

Result<Header> PeekHeader(std::span<const std::uint8_t> in, Limits limits) {
  if (!FitsLimits(in.size(), limits)) return Error(UV_EMSGSIZE);
  auto parsed = ParseRaw(in);
  if (!parsed) return Error(parsed.error());
  return ToHeader(parsed.value());
}

Result<Envelope> DecodeEnvelope(std::span<const std::uint8_t> in, Limits limits) {
  if (!FitsLimits(in.size(), limits)) return Error(UV_EMSGSIZE);
  auto parsed = ParseRaw(in);
  if (!parsed) return Error(parsed.error());
  auto header = ToHeader(parsed.value());
  if (!header) return Error(header.error());

  // 版本是唯一"可以回话"的失败，所以先判它；其余一律当错配。
  if (header->version != kVersion) return Error(UV_ENOTSUP);
  if (parsed->header().module() != v1::MODULE_INDEX) return Error(UV_ENOTSUP);
  if (parsed->header().payload_encoding() != proto::kPayloadEncodingProtobuf) {
    return Error(UV_ENOTSUP);
  }
  // v1 的 flags 必须是 0：协议里没定义任何标志位，出现即视为错配（与旧构型同口径）。
  if (header->flags != 0) return Error(UV_EPROTO);
  if (header->payload_length > limits.max_message_bytes) return Error(UV_EMSGSIZE);

  Envelope envelope;
  envelope.version = header->version;
  envelope.flags = header->flags;
  envelope.type = header->type;
  envelope.request_id = header->request_id;
  envelope.status = header->status;
  // payload 不再指向输入缓冲（protobuf 解析已把它拷进消息对象），搬一份出来由 Envelope 持有。
  auto owner = std::make_shared<const std::string>(parsed->payload());
  envelope.owned_payload = owner;
  envelope.payload = std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(owner->data()), owner->size());
  return envelope;
}

Result<void> EncodeEnvelope(const Envelope& envelope, std::vector<std::uint8_t>* out) {
  if (out == nullptr) return Error(UV_EINVAL);
  if (envelope.payload.size() > kMaxMessageBytes) return Error(UV_EMSGSIZE);

  v1::Envelope message;
  auto* header = message.mutable_header();
  header->set_wire_version(envelope.version == 0 ? kVersion : envelope.version);
  header->set_module(v1::MODULE_INDEX);
  header->set_msg_type(static_cast<std::uint32_t>(envelope.type));
  header->set_request_id(envelope.request_id);
  header->set_status(static_cast<std::uint32_t>(envelope.status));
  header->set_flags(envelope.flags);
  header->set_payload_encoding(proto::kPayloadEncodingProtobuf);
  if (!envelope.payload.empty()) {
    message.set_payload(reinterpret_cast<const char*>(envelope.payload.data()),
                        envelope.payload.size());
  }

  std::string bytes;
  if (!message.SerializeToString(&bytes)) return Error(UV_EIO);
  if (bytes.size() > kMaxMessageBytes) return Error(UV_EMSGSIZE);
  out->assign(bytes.begin(), bytes.end());
  return Result<void>{};
}

Result<std::vector<std::uint8_t>> EncodeEnvelope(const Envelope& envelope) {
  std::vector<std::uint8_t> out;
  auto status = EncodeEnvelope(envelope, &out);
  if (!status) return Error(status.error());
  return out;
}

#else  // !UVPP_HAS_PROTOBUF：v1 定长头，保持不变（OFF 构型与旧抓包对照）

namespace {

using util::codec::reader;
using util::codec::writer;

/// 定长头逐字段解码。`strict` 为 false 时跳过版本判定（`PeekHeader` 用）。
Result<Header> DecodeHeader(std::span<const std::uint8_t> in, Limits limits, bool strict_version) {
  if (in.size() < kEnvelopeHeaderBytes) return Error(UV_EPROTO);

  reader r(in);
  auto magic = r.u16_be();
  if (!magic) return Error(magic.error());
  if (*magic != kMagic) return Error(UV_EPROTO);

  auto version = r.u8();
  if (!version) return Error(version.error());
  if (*version != kVersion) {
    // 版本是唯一"可以回话"的失败：上层用 PeekHeader 拿到 version/type 后回 kUnsupported。
    if (strict_version) return Error(UV_ENOTSUP);
  }

  Header header;
  header.version = *version;

  auto flags = r.u8();
  if (!flags) return Error(flags.error());
  // v1 的 Flags 必须是 0：未知非关键标志在 v1 里不存在，出现即视为协议错配。
  if (*flags != 0) return Error(UV_EPROTO);
  header.flags = *flags;

  auto type = r.u16_be();
  if (!type) return Error(type.error());
  header.type = static_cast<MessageType>(*type);

  auto request_id = r.u64_be();
  if (!request_id) return Error(request_id.error());
  header.request_id = *request_id;

  auto status = r.u16_be();
  if (!status) return Error(status.error());
  header.status = static_cast<Status>(*status);

  auto payload_length = r.u32_be();
  if (!payload_length) return Error(payload_length.error());
  header.payload_length = *payload_length;

  // 声明长度必须与实际剩余严格相等：多一个字节也是错位，少一个字节是截断。
  if (header.payload_length != r.remaining()) return Error(UV_EPROTO);
  if (header.payload_length > limits.max_message_bytes ||
      in.size() > limits.max_message_bytes) {
    return Error(UV_EMSGSIZE);
  }
  return header;
}

}  // namespace

Result<Header> PeekHeader(std::span<const std::uint8_t> in, Limits limits) {
  return DecodeHeader(in, limits, /*strict_version=*/false);
}

Result<Envelope> DecodeEnvelope(std::span<const std::uint8_t> in, Limits limits) {
  auto header = DecodeHeader(in, limits, /*strict_version=*/true);
  if (!header) return Error(header.error());

  Envelope envelope;
  envelope.version = header->version;
  envelope.flags = header->flags;
  envelope.type = header->type;
  envelope.request_id = header->request_id;
  envelope.status = header->status;
  envelope.payload = in.subspan(kEnvelopeHeaderBytes, header->payload_length);
  return envelope;
}

Result<void> EncodeEnvelope(const Envelope& envelope, std::vector<std::uint8_t>* out) {
  if (out == nullptr) return Error(UV_EINVAL);
  if (envelope.payload.size() > kMaxMessageBytes - kEnvelopeHeaderBytes) {
    return Error(UV_EMSGSIZE);
  }

  out->clear();
  out->reserve(kEnvelopeHeaderBytes + envelope.payload.size());

  // 头先写到栈上的定长缓冲，再一次性 append：writer 绑的是固定 span，
  // 直接绑 vector::data() 会在扩容时被挪走。
  const auto append = [out](const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    out->insert(out->end(), bytes, bytes + size);
  };

  std::uint8_t head[kEnvelopeHeaderBytes];
  {
    writer hw(head);
    hw.u16_be(kMagic)
        .u8(envelope.version == 0 ? kVersion : envelope.version)
        .u8(envelope.flags)
        .u16_be(static_cast<std::uint16_t>(envelope.type))
        .u64_be(envelope.request_id)
        .u16_be(static_cast<std::uint16_t>(envelope.status))
        .u32_be(static_cast<std::uint32_t>(envelope.payload.size()));
    if (!hw.ok()) return Error(hw.error());
  }
  append(head, sizeof(head));
  append(envelope.payload.data(), envelope.payload.size());
  return Result<void>{};
}

Result<std::vector<std::uint8_t>> EncodeEnvelope(const Envelope& envelope) {
  std::vector<std::uint8_t> out;
  auto status = EncodeEnvelope(envelope, &out);
  if (!status) return Error(status.error());
  return out;
}

#endif  // UVPP_HAS_PROTOBUF

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
