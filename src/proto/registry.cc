// uvpp - shared Protobuf control-plane message registry.
//
// SPDX-License-Identifier: MIT

#include <uvpp/proto/registry.h>

#include <uvpp/core/error.h>

#include <uv.h>

#include <utility>

namespace uvpp {
namespace proto {
namespace {

std::uint64_t SlotKey(v1::Module module, std::uint32_t msg_type) {
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<int>(module))) << 32) |
         static_cast<std::uint64_t>(msg_type);
}

}  // namespace

bool MessageRegistry::RegisterErased(v1::Module module, std::uint32_t msg_type, std::string name,
                                     DecodeFn decode) {
  if (module == v1::MODULE_UNSPECIFIED || !v1::Module_IsValid(static_cast<int>(module)))
    return false;
  if (msg_type == 0) return false;
  if (name.empty() || name.size() > kMaxMsgNameBytes) return false;
  if (!decode) return false;
  auto [it, inserted] =
      entries_.emplace(SlotKey(module, msg_type), Entry{std::move(name), std::move(decode)});
  return inserted;
}

bool MessageRegistry::Contains(v1::Module module, std::uint32_t msg_type) const {
  return entries_.find(SlotKey(module, msg_type)) != entries_.end();
}

std::optional<std::string> MessageRegistry::Name(v1::Module module, std::uint32_t msg_type) const {
  auto it = entries_.find(SlotKey(module, msg_type));
  if (it == entries_.end()) return std::nullopt;
  return it->second.name;
}

Result<MessageRegistry::MessagePtr> MessageRegistry::Decode(
    v1::Module module, std::uint32_t msg_type, std::span<const std::uint8_t> payload) const {
  auto it = entries_.find(SlotKey(module, msg_type));
  if (it == entries_.end()) return Error(UV_ENOTSUP);
  if (payload.size() > kMaxEnvelopeBytes) return Error(UV_EMSGSIZE);
  return it->second.decode(payload);
}

std::size_t MessageRegistry::size() const { return entries_.size(); }

}  // namespace proto
}  // namespace uvpp