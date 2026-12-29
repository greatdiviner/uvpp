// v5.80.0: config 投影值的 Protobuf 编码（P2，docs/PLAN-PROTOBUF.md §5）。
//
// 只在 `UVPP_WIRE_PROTOBUF=1` 的构建树里编译。测五件事：
//   1. 往返：多行文档、revision、schema 都原样带回，首字节是 `0x00` 标记；
//   2. 判新：`DecodeCacheStampProto` 只取"写入时当前 revision"；
//   3. 一致：值里的 ns/key 与 Redis 键不一致就拒（键下挂了别人的文档是损坏）；
//   4. 拒绝：无前缀、前缀后坏字节、超长文档都报错；
//   5. 互斥：旧文本值（数字开头）不会被新解码器误收。
//
// SPDX-License-Identifier: MIT

#include <uvpp/config.h>
#include <uvpp/config/wire_proto.h>

#include "test_framework.h"

namespace config = uvpp::config;

#include <uv.h>

#include <cstdint>
#include <string>

namespace {

config::ConfigEntry MakeEntry(std::string_view key, std::string_view doc, std::uint32_t schema) {
  config::ConfigEntry entry;
  entry.ns = "signaling";
  entry.key.assign(key);
  entry.doc.assign(doc);
  entry.revision = 42;
  entry.schema_ver = schema;
  return entry;
}

}  // namespace

UVPP_TEST(config_wire_proto, value_roundtrip_keeps_doc_and_revisions) {
  const auto entry = MakeEntry("router.max", "{\n  \"v\": 4096\n}", 3);
  auto encoded = config::EncodeCacheValueProto(entry, 50);
  CHECK_TRUE(static_cast<bool>(encoded));
  if (!encoded) return;
  CHECK_TRUE(!encoded.value().empty());
  CHECK_EQ(encoded.value().front(), config::kProtoValuePrefix);

  auto stamp = config::DecodeCacheStampProto(encoded.value());
  CHECK_TRUE(static_cast<bool>(stamp));
  if (stamp) CHECK_EQ(stamp.value(), 50u);

  auto decoded = config::DecodeCacheValueProto("signaling", "router.max", encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  CHECK_EQ(decoded.value().ns, std::string("signaling"));
  CHECK_EQ(decoded.value().key, std::string("router.max"));
  CHECK_EQ(decoded.value().doc, std::string("{\n  \"v\": 4096\n}"));  // 换行不能丢
  CHECK_EQ(decoded.value().revision, 42u);
  CHECK_EQ(decoded.value().schema_ver, 3u);
}

UVPP_TEST(config_wire_proto, empty_doc_is_legal) {
  auto entry = MakeEntry("empty", "", 1);
  entry.revision = 0;
  auto encoded = config::EncodeCacheValueProto(entry, 0);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = config::DecodeCacheValueProto("signaling", "empty", encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (decoded) CHECK_TRUE(decoded.value().doc.empty());
}

UVPP_TEST(config_wire_proto, namespace_or_key_mismatch_is_refused) {
  auto encoded = config::EncodeCacheValueProto(MakeEntry("router.max", "1", 1), 2);
  CHECK_TRUE(static_cast<bool>(encoded));
  CHECK_EQ(config::DecodeCacheValueProto("other-ns", "router.max", encoded.value()).error(),
           UV_EINVAL);
  CHECK_EQ(config::DecodeCacheValueProto("signaling", "router.min", encoded.value()).error(),
           UV_EINVAL);
}

UVPP_TEST(config_wire_proto, rejects_legacy_and_broken_values) {
  // 旧文本值以数字开头，新解码器不能误收（分流靠首字节）。
  CHECK_TRUE(!config::DecodeCacheValueProto("signaling", "a", "42 50 3\n{}"));
  CHECK_TRUE(!config::DecodeCacheStampProto("42 50 3\n{}"));
  // 空值、只有前缀、前缀后坏字节。
  CHECK_EQ(config::DecodeCacheValueProto("signaling", "a", "").error(), UV_EINVAL);
  const std::string only_prefix(1, config::kProtoValuePrefix);
  CHECK_EQ(config::DecodeCacheValueProto("signaling", "a", only_prefix).error(), UV_EPROTO);
  std::string junk;
  junk.push_back(config::kProtoValuePrefix);
  junk.append("\xff\xff\xff\xff");
  CHECK_EQ(config::DecodeCacheValueProto("signaling", "a", junk).error(), UV_EPROTO);
}

// 反向互读：新值交给旧解码器读，只允许"读不懂"（退回未命中、下次回源），不允许崩溃。
UVPP_TEST(config_wire_proto, legacy_reader_rejects_new_value_without_crash) {
  auto encoded = config::EncodeCacheValueProto(MakeEntry("a", "1", 1), 2);
  CHECK_TRUE(static_cast<bool>(encoded));
  CHECK_EQ(config::DecodeCacheValue("signaling", "a", encoded.value()).error(), UV_EINVAL);
}

UVPP_TEST(config_wire_proto, oversized_doc_and_names_are_refused) {
  auto big_doc = MakeEntry("big", std::string(config::kMaxDocBytes + 1, 'x'), 1);
  CHECK_EQ(config::EncodeCacheValueProto(big_doc, 1).error(), UV_EMSGSIZE);

  auto long_key = MakeEntry(std::string(config::kMaxKeyLength + 1, 'k'), "1", 1);
  CHECK_EQ(config::EncodeCacheValueProto(long_key, 1).error(), UV_EMSGSIZE);

  auto long_ns = MakeEntry("k", "1", 1);
  long_ns.ns = std::string(config::kMaxNamespaceLength + 1, 'n');
  CHECK_EQ(config::EncodeCacheValueProto(long_ns, 1).error(), UV_EMSGSIZE);
}
