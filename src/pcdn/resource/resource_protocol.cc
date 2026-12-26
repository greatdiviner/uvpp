// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/resource_protocol.h>

#include <uv.h>

#include <uvpp/core/util/codec.h>

namespace uvpp {
namespace pcdn {
namespace resource {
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

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
