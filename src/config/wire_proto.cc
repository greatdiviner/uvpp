// uvpp - config::ConfigEntry <-> v1::ConfigCacheValue（protobuf-lite）。
//
// 只在 UVPP_HAS_WIRE_PROTOBUF=1 时编译。设计边界见 include/uvpp/config/wire_proto.h。
//
// SPDX-License-Identifier: MIT

#include <uvpp/config/wire_proto.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <uvpp/config/options.h>
#include <uvpp/core/error.h>
#include <uvpp/proto.h>
#include <uvpp/v1/config.pb.h>

#include <uv.h>

#include <google/protobuf/io/coded_stream.h>

#include <cstdint>
#include <string>

namespace uvpp {
namespace config {
namespace {

// 上限按"旧编码能装的极限"给：legacy 也能承载 256 KiB 文档，新编码不能更小气。
constexpr std::size_t kMaxValueBytes = kMaxDocBytes + 4096;

Result<v1::ConfigCacheValue> ParseValue(std::string_view value) {
  if (value.empty() || value.front() != kProtoValuePrefix)
    return Result<v1::ConfigCacheValue>{Error(UV_EINVAL)};  // 不是新编码
  const auto body = value.substr(1);
  if (body.empty()) return Result<v1::ConfigCacheValue>{Error(UV_EPROTO)};  // 只有前缀不是值
  if (body.size() > kMaxValueBytes) return Result<v1::ConfigCacheValue>{Error(UV_EMSGSIZE)};

  v1::ConfigCacheValue parsed;
  google::protobuf::io::CodedInputStream input(
      reinterpret_cast<const std::uint8_t*>(body.data()), static_cast<int>(body.size()));
  input.SetTotalBytesLimit(static_cast<int>(kMaxValueBytes));
  input.SetRecursionLimit(proto::kMaxNestingDepth);
  if (!parsed.ParseFromCodedStream(&input)) return Result<v1::ConfigCacheValue>{Error(UV_EPROTO)};
  if (!input.ConsumedEntireMessage()) return Result<v1::ConfigCacheValue>{Error(UV_EPROTO)};
  return parsed;
}

}  // namespace

Result<std::string> EncodeCacheValueProto(const ConfigEntry& entry,
                                          std::uint64_t current_revision) {
  if (entry.ns.size() > kMaxNamespaceLength) return Result<std::string>{Error(UV_EMSGSIZE)};
  if (entry.key.size() > kMaxKeyLength) return Result<std::string>{Error(UV_EMSGSIZE)};
  if (entry.doc.size() > kMaxDocBytes) return Result<std::string>{Error(UV_EMSGSIZE)};

  v1::ConfigCacheValue value;
  auto* out = value.mutable_entry();
  out->set_ns(entry.ns);
  out->set_key(entry.key);
  out->set_doc(entry.doc);
  out->set_revision(entry.revision);
  out->set_schema_ver(entry.schema_ver);
  value.set_current_revision(current_revision);

  std::string bytes;
  bytes.push_back(kProtoValuePrefix);
  if (!value.AppendToString(&bytes)) return Result<std::string>{Error(UV_EIO)};
  if (bytes.size() - 1 > kMaxValueBytes) return Result<std::string>{Error(UV_EMSGSIZE)};
  return bytes;
}

Result<ConfigEntry> DecodeCacheValueProto(std::string_view ns, std::string_view key,
                                          std::string_view value) {
  auto parsed = ParseValue(value);
  if (!parsed) return Result<ConfigEntry>{Error(parsed.error())};
  const auto& doc = parsed.value().entry();
  // 值里带了 ns/key 就必须和 Redis 键一致；不一致说明键下挂了别人的文档。
  if (!doc.ns().empty() && std::string_view(doc.ns()) != ns)
    return Result<ConfigEntry>{Error(UV_EINVAL)};
  if (!doc.key().empty() && std::string_view(doc.key()) != key)
    return Result<ConfigEntry>{Error(UV_EINVAL)};
  if (doc.doc().size() > kMaxDocBytes) return Result<ConfigEntry>{Error(UV_EMSGSIZE)};

  ConfigEntry entry;
  entry.ns.assign(ns);
  entry.key.assign(key);
  entry.doc = doc.doc();
  entry.revision = doc.revision();
  entry.schema_ver = doc.schema_ver();
  return entry;
}

Result<std::uint64_t> DecodeCacheStampProto(std::string_view value) {
  auto parsed = ParseValue(value);
  if (!parsed) return Result<std::uint64_t>{Error(parsed.error())};
  return parsed.value().current_revision();
}

}  // namespace config
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF