// uvpp - shared Protobuf control-plane envelope: validation + encode/decode.
//
// Rules (docs/PLAN-PROTOBUF.md §2/§4):
//   * wire_version != 1 / payload_encoding != 0 / unknown enum -> UV_ENOTSUP
//   * MODULE_UNSPECIFIED / msg_type == 0 / empty msg_name        -> UV_EINVAL
//   * over-long strings, too many ext entries, frame > 4 MiB     -> UV_EMSGSIZE
//   * malformed wire bytes                                       -> UV_EPROTO
// Fail closed: unknown versions are never guessed at.
//
// SPDX-License-Identifier: MIT

#include <uvpp/proto/envelope.h>

#include <uvpp/core/error.h>

#include <uv.h>

#include <google/protobuf/io/coded_stream.h>

#include <limits>
#include <utility>

namespace uvpp {
namespace proto {
namespace {

bool KnownModule(v1::Module module) { return v1::Module_IsValid(static_cast<int>(module)); }

Result<void> CheckString(std::size_t size, std::size_t limit) {
  if (size > limit) return Error(UV_EMSGSIZE);
  return Result<void>{};
}

// Shared parse path: size cap first (so a hostile hint never reaches the
// allocator), then CodedInputStream with the global recursion limit.
template <class Message>
Result<Message> ParseBounded(std::span<const std::uint8_t> bytes) {
  if (bytes.size() > kMaxEnvelopeBytes) return Error(UV_EMSGSIZE);
  if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    return Error(UV_EMSGSIZE);
  if (bytes.empty()) return Error(UV_EPROTO);

  Message message;
  google::protobuf::io::CodedInputStream input(
      reinterpret_cast<const std::uint8_t*>(bytes.data()), static_cast<int>(bytes.size()));
  input.SetTotalBytesLimit(static_cast<int>(kMaxEnvelopeBytes));
  input.SetRecursionLimit(kMaxNestingDepth);
  if (!message.ParseFromCodedStream(&input)) return Error(UV_EPROTO);
  if (!input.ConsumedEntireMessage()) return Error(UV_EPROTO);
  return message;
}

template <class Message>
Result<std::string> SerializeBounded(const Message& message) {
  std::string out;
  if (!message.SerializeToString(&out)) return Error(UV_EIO);
  if (out.size() > kMaxEnvelopeBytes) return Error(UV_EMSGSIZE);
  return out;
}

}  // namespace

Result<void> Validate(const v1::EnvelopeHeader& header) {
  if (!KnownModule(header.module())) return Error(UV_ENOTSUP);
  if (header.wire_version() != kWireVersion) return Error(UV_ENOTSUP);
  if (header.payload_encoding() != kPayloadEncodingProtobuf) return Error(UV_ENOTSUP);
  if (header.module() == v1::MODULE_UNSPECIFIED) return Error(UV_EINVAL);
  if (header.msg_type() == 0) return Error(UV_EINVAL);
  Result<void> trace = CheckString(header.trace_id().size(), kMaxTraceIdBytes);
  if (!trace) return trace;
  return Result<void>{};
}

Result<void> Validate(const v1::ModuleHeader& header) {
  if (!KnownModule(header.module())) return Error(UV_ENOTSUP);
  if (header.module() == v1::MODULE_UNSPECIFIED) return Error(UV_EINVAL);
  if (header.msg_name().empty()) return Error(UV_EINVAL);
  Result<void> tenant = CheckString(header.tenant_id().size(), kMaxTenantIdBytes);
  if (!tenant) return tenant;
  Result<void> name = CheckString(header.msg_name().size(), kMaxMsgNameBytes);
  if (!name) return name;
  Result<void> client = CheckString(header.client_msg_id().size(), kMaxClientMsgIdBytes);
  if (!client) return client;
  if (header.ext_size() > static_cast<int>(kMaxExtEntries)) return Error(UV_EMSGSIZE);
  for (const auto& kv : header.ext()) {
    Result<void> key = CheckString(kv.first.size(), kMaxExtKeyBytes);
    if (!key) return key;
    Result<void> value = CheckString(kv.second.size(), kMaxExtValueBytes);
    if (!value) return value;
  }
  return Result<void>{};
}

Result<std::string> Encode(const v1::Envelope& envelope) {
  Result<void> header = Validate(envelope.header());
  if (!header) return Error(header.error());
  if (envelope.payload().size() > kMaxEnvelopeBytes) return Error(UV_EMSGSIZE);
  return SerializeBounded(envelope);
}

Result<std::string> EncodeModulePacket(const v1::ModulePacket& packet) {
  Result<void> header = Validate(packet.header());
  if (!header) return Error(header.error());
  if (packet.payload().size() > kMaxEnvelopeBytes) return Error(UV_EMSGSIZE);
  return SerializeBounded(packet);
}

Result<v1::Envelope> Decode(std::span<const std::uint8_t> bytes) {
  Result<v1::Envelope> parsed = ParseBounded<v1::Envelope>(bytes);
  if (!parsed) return parsed;
  Result<void> header = Validate(parsed.value().header());
  if (!header) return Error(header.error());
  return parsed;
}

Result<v1::ModulePacket> DecodeModulePacket(std::span<const std::uint8_t> bytes) {
  Result<v1::ModulePacket> parsed = ParseBounded<v1::ModulePacket>(bytes);
  if (!parsed) return parsed;
  Result<void> header = Validate(parsed.value().header());
  if (!header) return Error(header.error());
  return parsed;
}

Result<v1::Envelope> Decode(std::string_view bytes) {
  return Decode(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                              bytes.size()));
}

Result<v1::ModulePacket> DecodeModulePacket(std::string_view bytes) {
  return DecodeModulePacket(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

}  // namespace proto
}  // namespace uvpp