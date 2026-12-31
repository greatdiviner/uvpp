// uvpp - shared Protobuf control-plane message registry (uvpp::proto).
//
// Every module registers its (module, msg_type) slots once at startup; the
// registry is the single place that maps a wire id back to a protobuf-lite
// message type. P2+ services (registry/config/index/heat/deploy/signaling)
// register their own lite messages here instead of carrying per-service
// dispatch tables.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/features.h>

#if UVPP_HAS_PROTOBUF
#include <uvpp/core/result.h>
#include <uvpp/proto/envelope.h>
#include <uvpp/v1/envelope.pb.h>

#include <google/protobuf/message_lite.h>

#include <uv.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>

namespace uvpp {
namespace proto {

/// (module, msg_type) -> protobuf-lite message codec.
///
/// `msg_type` is module-scoped, starts at 1, and is never reused after
/// retirement (see proto/lock + scripts/ci/check_proto_frozen.py).
class UVPP_API MessageRegistry {
 public:
  using MessagePtr = std::shared_ptr<google::protobuf::MessageLite>;
  using DecodeFn = std::function<Result<MessagePtr>(std::span<const std::uint8_t>)>;

  MessageRegistry() = default;

  /// Register a protobuf-lite message type. Returns false when:
  ///   * module is MODULE_UNSPECIFIED or msg_type == 0
  ///   * name is empty / too long / the slot is already taken
  ///   * payload size cap exceeded at decode time is reported by Decode (not here)
  template <class Msg>
  bool Register(v1::Module module, std::uint32_t msg_type, std::string name) {
    static_assert(std::is_base_of<google::protobuf::MessageLite, Msg>::value,
                  "MessageRegistry::Register requires a protobuf-lite message type");
    static_assert(std::is_default_constructible<Msg>::value,
                  "MessageRegistry::Register requires a default-constructible message type");
    return RegisterErased(
        module, msg_type, std::move(name),
        [](std::span<const std::uint8_t> payload) -> Result<MessagePtr> {
          if (payload.size() > kMaxEnvelopeBytes) return Error(UV_EMSGSIZE);
          auto message = std::make_shared<Msg>();
          if (!message->ParseFromArray(payload.data(), static_cast<int>(payload.size())))
            return Error(UV_EPROTO);
          return MessagePtr(std::move(message));
        });
  }

  /// Whether the slot is registered.
  bool Contains(v1::Module module, std::uint32_t msg_type) const;
  /// Registered name, if any (e.g. "pcdn.index.AnnounceRequest").
  std::optional<std::string> Name(v1::Module module, std::uint32_t msg_type) const;

  /// Decode a business payload by slot. Returns:
  ///   * UV_ENOTSUP when the slot is not registered
  ///   * UV_EMSGSIZE when the payload exceeds kMaxEnvelopeBytes
  ///   * UV_EPROTO when the bytes are not a valid message for the slot
  Result<MessagePtr> Decode(v1::Module module, std::uint32_t msg_type,
                            std::span<const std::uint8_t> payload) const;

  /// Number of registered slots.
  std::size_t size() const;

 private:
  bool RegisterErased(v1::Module module, std::uint32_t msg_type, std::string name,
                      DecodeFn decode);

  struct Entry {
    std::string name;
    DecodeFn decode;
  };

  // key = (module << 32) | msg_type; Module is an int32 enum on the wire.
  std::unordered_map<std::uint64_t, Entry> entries_;
};

}  // namespace proto
}  // namespace uvpp

#endif  // UVPP_HAS_PROTOBUF
