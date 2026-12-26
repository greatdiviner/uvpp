// Tests for pcdn::resource's Redis index layer (T2): binary keyspace, cluster slots,
// block/file-meta TLV codecs, RESP framing, TTL policy, corruption tolerance and
// pipeline batching. Case numbering follows 任务书 §4 / §4.6.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/redis_index.h>
#include <uvpp/pcdn/resource/resource_codec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "fake_redis_port.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::pcdn::resource::BlockEntry;
using uvpp::pcdn::resource::BlockKey;
using uvpp::pcdn::resource::BlockKeyParts;
using uvpp::pcdn::resource::BlockStatus;
using uvpp::pcdn::resource::ClusterSlot;
using uvpp::pcdn::resource::Crc16Xmodem;
using uvpp::pcdn::resource::DecodeBlockEntry;
using uvpp::pcdn::resource::DecodeFileMeta;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::EncodeBlockEntry;
using uvpp::pcdn::resource::EncodeFileMeta;
using uvpp::pcdn::resource::EncodeReplicaInfo;
using uvpp::pcdn::resource::FileMeta;
using uvpp::pcdn::resource::FileStatus;
using uvpp::pcdn::resource::FileMetaKey;
using uvpp::pcdn::resource::FormatDigestHex;
using uvpp::pcdn::resource::kBlockKeyPrefix;
using uvpp::pcdn::resource::kFileMetaKeyPrefix;
using uvpp::pcdn::resource::kIndexFormatVersion;
using uvpp::pcdn::resource::ParseBlockKey;
using uvpp::pcdn::resource::ParseFileMetaKey;
using uvpp::pcdn::resource::ParseRedirect;
using uvpp::pcdn::resource::ParseReplies;
using uvpp::pcdn::resource::ParseReply;
using uvpp::pcdn::resource::RedisCommandPort;
using uvpp::pcdn::resource::RedisIndex;
using uvpp::pcdn::resource::RedisRedirect;
using uvpp::pcdn::resource::RedisReply;
using uvpp::pcdn::resource::ReplicaInfo;
using uvpp::pcdn::resource::ReplicaState;
using uvpp::pcdn::resource::TlvWriter;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 7);
  }
  return digest;
}

Digest MakeDigest(std::span<const std::uint8_t> bytes) {
  Digest digest{};
  std::memcpy(digest.data(), bytes.data(), std::min(bytes.size(), digest.size()));
  return digest;
}

ReplicaInfo MakeReplica(std::string node, ReplicaState state = ReplicaState::kReady) {
  ReplicaInfo replica;
  replica.node_id = std::move(node);
  replica.endpoint_ref = std::string("\x01\x02\x03\x04", 4);
  replica.state = state;
  return replica;
}

BlockEntry MakeBlock(const Digest& digest, std::uint32_t block_id, std::uint64_t total_size) {
  BlockEntry entry;
  entry.file_id_sha256 = digest;
  entry.block_id = block_id;
  entry.total_size = total_size;
  entry.block_sha256 = MakeDigest(static_cast<std::uint8_t>(block_id + 1));
  entry.status = BlockStatus::kConfirmed;
  entry.created_at = 1'700'000'000;
  entry.updated_at = 1'700'000'010;
  entry.confirmed_at = 1'700'000'005;
  entry.replicas.push_back(MakeReplica("node-a"));
  entry.replica_count = static_cast<std::uint32_t>(entry.replicas.size());
  return entry;
}

// ---------------------------------------------------------------------------
// RESP 假端口：在进程内真的执行 SET/GET/DEL/ASKING，应答按 RESP2 编码。
// ---------------------------------------------------------------------------

using uvpp_test::fake::Bulk;
using uvpp_test::fake::Err;
using uvpp_test::fake::FakeRedis;
using uvpp_test::fake::Int;
using uvpp_test::fake::Nil;
using uvpp_test::fake::ParseCommands;
using uvpp_test::fake::Status;

template <class Body>
bool RunOnLoop(LoopThread& thread, Body body) {
  struct Wrap {
    Body body;
    std::atomic<int>* done;
    Task<void> operator()() {
      co_await body();
      done->store(1, std::memory_order_release);
    }
  };
  std::atomic<int> done{0};
  // Wrap 必须比协程帧活得久：成员协程的隐式 this 指向它，写成临时对象会悬垂。
  Wrap wrap{std::move(body), &done};
  UVPP_GO(thread.loop(), wrap());
  return uvpp_test::WaitFor([&] { return done.load(std::memory_order_acquire) == 1; }, 5s);
}

// ---------------------------------------------------------------------------
// 键空间（§4.1、§4.2）
// ---------------------------------------------------------------------------

UVPP_TEST(redis_index, crc16_xmodem_known_vector) {
  // CRC-16/XMODEM 的标准校验值：多项式 0x1021、初值 0。
  CHECK_EQ(Crc16Xmodem("123456789"), std::uint16_t{0x31C3});
  CHECK_EQ(Crc16Xmodem(""), std::uint16_t{0x0000});
}

UVPP_TEST(redis_index, cluster_slot_matches_redis_reference_values) {
  // 与 `CLUSTER KEYSLOT` 的公开取值对齐：foo=12182、bar=5061、hello=866。
  CHECK_EQ(ClusterSlot("foo"), std::uint16_t{12182});
  CHECK_EQ(ClusterSlot("bar"), std::uint16_t{5061});
  CHECK_EQ(ClusterSlot("hello"), std::uint16_t{866});
}

UVPP_TEST(redis_index, cluster_slot_honours_hash_tag) {
  CHECK_EQ(ClusterSlot("foo{bar}zap"), ClusterSlot("bar"));
  // 空花括号不退化成 hash tag：按整串算。
  CHECK_EQ(ClusterSlot("foo{}zap"), static_cast<std::uint16_t>(Crc16Xmodem("foo{}zap") % 16384));
  // 只有 '{' 没有 '}'：按整串算。
  CHECK_EQ(ClusterSlot("foo{bar"), static_cast<std::uint16_t>(Crc16Xmodem("foo{bar") % 16384));
}

UVPP_TEST(redis_index, block_key_is_visible_ascii_prefix_hex_dot_decimal) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(i);  // 0x00 0x01 … 0x1f
  }
  const std::string hex = FormatDigestHex(digest);
  const std::string key = BlockKey(digest, 524287);
  CHECK_EQ(key.size(), kBlockKeyPrefix.size() + 64 + 1 + 6);
  CHECK_EQ(key, std::string("file_index:v1:") + hex + ".524287");
  // 可见 ASCII：无 NUL、无 CR/LF、无花括号。
  CHECK_TRUE(key.find('\0') == std::string::npos);
  CHECK_TRUE(key.find('\r') == std::string::npos);
  CHECK_TRUE(key.find('\n') == std::string::npos);
  CHECK_TRUE(key.find('{') == std::string::npos && key.find('}') == std::string::npos);
  for (const char c : key) {
    const unsigned char u = static_cast<unsigned char>(c);
    CHECK_TRUE(u >= 0x20 && u <= 0x7e);
  }

  auto parsed = ParseBlockKey(key);
  CHECK_TRUE(parsed.has_value());
  if (!parsed) return;
  CHECK_EQ(parsed->block_id, std::uint32_t{524287});
  CHECK_EQ(std::memcmp(parsed->file_id_sha256.data(), digest.data(), digest.size()), 0);
  // 摘要含 0x00 / ':' / '\r' 的二进制值经 hex 后无损往返，但 key 本身仍是纯 ASCII。
  Digest tricky = MakeDigest(0x00);
  tricky[5] = ':';
  tricky[6] = '\r';
  tricky[7] = '\n';
  tricky[8] = '{';
  tricky[9] = '}';
  auto tricky_parsed = ParseBlockKey(BlockKey(tricky, 0));
  CHECK_TRUE(tricky_parsed.has_value());
  if (tricky_parsed) {
    CHECK_EQ(std::memcmp(tricky_parsed->file_id_sha256.data(), tricky.data(), 32), 0);
  }
}

UVPP_TEST(redis_index, block_key_rejects_non_canonical_forms) {
  const Digest digest = MakeDigest(0x22);
  const std::string hex = FormatDigestHex(digest);
  const std::string base = BlockKey(digest, 0);
  CHECK_EQ(base, std::string("file_index:v1:") + hex + ".0");
  CHECK_TRUE(ParseBlockKey(base).has_value());

  // 前导零 block_id。
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex + ".01").error(), UV_EINVAL);
  // 大写 hex（整段与单个字符）。
  std::string upper = hex;
  for (char& c : upper) {
    if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
  }
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + upper + ".0").error(), UV_EINVAL);
  std::string one_upper = hex;
  one_upper[10] = 'A';
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + one_upper + ".0").error(), UV_EINVAL);
  // hex 长度不对 / 含非 hex 字符。
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex.substr(0, 63) + ".0").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex + "0.0").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex.substr(0, 63) + "g.0").error(), UV_EINVAL);
  // 多一个点号 / 冒号分隔 / 尾随垃圾。
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex + ".0.1").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex + ":0").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(base + "x").error(), UV_EINVAL);
  // 含空格或换行。
  CHECK_EQ(ParseBlockKey(" " + base).error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(base + " ").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex + ".0\n").error(), UV_EINVAL);
  // 版本不对 / 缺前缀 / 旧格式（32 字节原始摘要 + 冒号）。
  CHECK_EQ(ParseBlockKey(std::string("file_index:v2:") + hex + ".0").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(std::string("uvpp:file-index:v1:") + hex + ".0").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(std::string(kBlockKeyPrefix) + std::string(32, 'a')).error(), UV_EINVAL);
  // 十进制越界：10 位以内但值超 uint32。
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex + ".4294967296").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + hex + ".99999999999").error(), UV_EINVAL);
}

UVPP_TEST(redis_index, file_meta_key_roundtrip_and_rejects_block_key) {
  Digest digest = MakeDigest(0x33);
  digest[0] = 0x00;
  digest[1] = 0xAB;
  const std::string hex = FormatDigestHex(digest);
  const std::string key = FileMetaKey(digest);
  CHECK_EQ(key, std::string("file_meta:v1:") + hex);
  CHECK_EQ(key.size(), kFileMetaKeyPrefix.size() + 64);
  auto parsed = ParseFileMetaKey(key);
  CHECK_TRUE(parsed.has_value());
  CHECK_EQ(std::memcmp(parsed->data(), digest.data(), digest.size()), 0);
  CHECK_EQ(ParseFileMetaKey(BlockKey(digest, 0)).error(), UV_EINVAL);
  CHECK_EQ(ParseFileMetaKey(std::string(kFileMetaKeyPrefix)).error(), UV_EINVAL);
  // 大写 hex、多一个点号或尾随字符、旧前缀全部拒绝。
  std::string upper = hex;
  upper[0] = 'A';
  CHECK_EQ(ParseFileMetaKey(std::string("file_meta:v1:") + upper).error(), UV_EINVAL);
  CHECK_EQ(ParseFileMetaKey(key + ".0").error(), UV_EINVAL);
  CHECK_EQ(ParseFileMetaKey(key + "\n").error(), UV_EINVAL);
  CHECK_EQ(ParseFileMetaKey(std::string("uvpp:file-meta:v1:") + hex).error(), UV_EINVAL);
}

UVPP_TEST(redis_index, value_stays_binary_safe_under_visible_ascii_keys) {
  // rev17：key 是可见 ASCII，但 value 与 RESP 参数仍是任意字节：
  // 摘要全 0x00、含 CRLF，编解码后逐字节一致。
  Digest zero{};
  BlockEntry entry = MakeBlock(zero, 0, uvpp::pcdn::resource::kBlockSize);
  entry.block_sha256 = MakeDigest(0x00);
  entry.block_sha256[10] = '\r';
  entry.block_sha256[11] = '\n';
  entry.block_sha256[12] = '$';
  auto encoded = EncodeBlockEntry(entry);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeBlockEntry(*encoded);
  CHECK_TRUE(decoded.has_value());
  if (decoded) {
    CHECK_EQ(std::memcmp(decoded->file_id_sha256.data(), zero.data(), 32), 0);
    CHECK_EQ(std::memcmp(decoded->block_sha256.data(), entry.block_sha256.data(), 32), 0);
    CHECK_EQ(decoded->file_id_sha256[0], 0x00);
    CHECK_EQ(decoded->block_sha256[10], '\r');
    CHECK_EQ(decoded->block_sha256[11], '\n');
  }
}

UVPP_TEST(redis_index, format_digest_hex_is_64_lowercase_chars) {
  Digest digest{};
  digest[0] = 0xAB;
  digest[31] = 0x0F;
  const std::string hex = FormatDigestHex(digest);
  CHECK_EQ(hex.size(), std::size_t{64});
  CHECK_EQ(hex.substr(0, 2), std::string("ab"));
  CHECK_EQ(hex.substr(62, 2), std::string("0f"));
}

// ---------------------------------------------------------------------------
// 值编解码（§4.2–§4.4）
// ---------------------------------------------------------------------------

UVPP_TEST(redis_index, replica_info_roundtrip_all_optional_fields) {
  ReplicaInfo replica;
  replica.node_id = "node-1";
  replica.endpoint_ref = std::string("\x01\x02", 2);
  replica.state = ReplicaState::kChecking;
  replica.reported_hash = MakeDigest(0x44);
  replica.last_report_at = 1'700'000'000;
  replica.load = 0;  // 0 是合法负载，必须与"未上报"区分
  replica.weight = 100;
  replica.priority = 3;
  replica.capability_flags = 0xDEADBEEF;
  replica.verified = 1;
  replica.endpoint_type = 2;
  replica.zone_ref = "zone-a";

  auto encoded = EncodeReplicaInfo(replica);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeReplicaInfo(*encoded);
  CHECK_TRUE(decoded.has_value());
  if (!decoded) return;
  CHECK_EQ(decoded->node_id, replica.node_id);
  CHECK_EQ(static_cast<int>(decoded->state), static_cast<int>(replica.state));
  CHECK_TRUE(decoded->reported_hash.has_value());
  CHECK_TRUE(decoded->load.has_value());
  CHECK_EQ(*decoded->load, std::uint32_t{0});
  CHECK_EQ(*decoded->weight, std::uint32_t{100});
  CHECK_EQ(*decoded->capability_flags, std::uint64_t{0xDEADBEEF});
  CHECK_EQ(decoded->zone_ref, replica.zone_ref);

  // 只保留必填字段：可选项必须为空而不是 0。
  ReplicaInfo minimal = MakeReplica("n2");
  auto minimal_bytes = EncodeReplicaInfo(minimal);
  CHECK_TRUE(minimal_bytes.has_value());
  auto minimal_back = uvpp::pcdn::resource::DecodeReplicaInfo(*minimal_bytes);
  CHECK_TRUE(minimal_back.has_value());
  CHECK_FALSE(minimal_back->load.has_value());
  CHECK_FALSE(minimal_back->verified.has_value());
  CHECK_FALSE(minimal_back->reported_hash.has_value());
}

UVPP_TEST(redis_index, replica_info_requires_mandatory_fields) {
  TlvWriter partial;  // 缺 NodeId / EndpointRef / State
  partial.u32(0x0106, 5);
  const auto bytes = partial.take();
  CHECK_EQ(uvpp::pcdn::resource::DecodeReplicaInfo(bytes).error(), UV_EPROTO);
  CHECK_EQ(uvpp::pcdn::resource::DecodeReplicaInfo(std::span<const std::uint8_t>()).error(),
           UV_EPROTO);
}

UVPP_TEST(redis_index, block_entry_roundtrip) {
  const Digest digest = MakeDigest(0x55);
  BlockEntry entry = MakeBlock(digest, 3, 4 * uvpp::pcdn::resource::kBlockSize);
  entry.manifest_ref = std::string("\x00\x01", 2);
  entry.content_root_hash = MakeDigest(0x66);
  entry.schedule_hint = std::string("hint");

  auto encoded = EncodeBlockEntry(entry);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeBlockEntry(*encoded);
  CHECK_TRUE(decoded.has_value());
  if (!decoded) return;
  CHECK_EQ(decoded->block_id, std::uint32_t{3});
  CHECK_EQ(decoded->total_size, entry.total_size);
  CHECK_EQ(static_cast<int>(decoded->status), static_cast<int>(BlockStatus::kConfirmed));
  CHECK_EQ(std::memcmp(decoded->block_sha256.data(), entry.block_sha256.data(), 32), 0);
  CHECK_EQ(decoded->replica_count, std::uint32_t{1});
  CHECK_EQ(decoded->replicas.size(), std::size_t{1});
  CHECK_TRUE(decoded->content_root_hash.has_value());
  CHECK_EQ(decoded->schedule_hint, std::string("hint"));
}

UVPP_TEST(redis_index, block_entry_encode_rejects_inconsistent_input) {
  const Digest digest = MakeDigest(0x77);
  BlockEntry entry = MakeBlock(digest, 0, uvpp::pcdn::resource::kBlockSize);
  entry.replica_count = 2;  // 与 replicas.size() 不符
  CHECK_EQ(EncodeBlockEntry(entry).error(), UV_EINVAL);

  BlockEntry out_of_range = MakeBlock(digest, 1, uvpp::pcdn::resource::kBlockSize);
  CHECK_EQ(EncodeBlockEntry(out_of_range).error(), UV_EINVAL);  // 64 MiB 只有 1 块

  BlockEntry bad_version = MakeBlock(digest, 0, uvpp::pcdn::resource::kBlockSize);
  bad_version.index_version = 2;
  CHECK_EQ(EncodeBlockEntry(bad_version).error(), UV_EINVAL);
}

UVPP_TEST(redis_index, block_entry_decode_rejects_corruption) {
  const Digest digest = MakeDigest(0x88);
  const BlockEntry good = MakeBlock(digest, 1, 3 * uvpp::pcdn::resource::kBlockSize);
  auto encoded = EncodeBlockEntry(good);
  CHECK_TRUE(encoded.has_value());

  // 截断：任何前缀都必须被拒，而不是"读到多少算多少"。
  for (std::size_t cut : {std::size_t{1}, std::size_t{7}, encoded->size() / 2}) {
    CHECK_EQ(DecodeBlockEntry(std::span<const std::uint8_t>(encoded->data(), cut)).error(),
             UV_EPROTO);
  }

  // 版本不符：另一种方言写入的数据，当成损坏。
  {
    TlvWriter writer;
    writer.u16(0x0001, 2);
    writer.digest(0x0002, std::span<const std::uint8_t>(digest.data(), 32));
    writer.u32(0x0003, 1);
    writer.u64(0x0004, good.total_size);
    writer.digest(0x0005, std::span<const std::uint8_t>(good.block_sha256.data(), 32));
    writer.u8(0x0006, 2);
    writer.u32(0x0009, 0);
    CHECK_EQ(DecodeBlockEntry(writer.take()).error(), UV_ENOTSUP);
  }
  // replica_count 与实际副本数不符。
  {
    TlvWriter writer;
    writer.u16(0x0001, 1);
    writer.digest(0x0002, std::span<const std::uint8_t>(digest.data(), 32));
    writer.u32(0x0003, 1);
    writer.u64(0x0004, good.total_size);
    writer.digest(0x0005, std::span<const std::uint8_t>(good.block_sha256.data(), 32));
    writer.u8(0x0006, 2);
    writer.u32(0x0009, 1);  // 声明 1 个副本，但一个都没写
    CHECK_EQ(DecodeBlockEntry(writer.take()).error(), UV_EPROTO);
  }
  // 状态值越界。
  {
    TlvWriter writer;
    writer.u16(0x0001, 1);
    writer.digest(0x0002, std::span<const std::uint8_t>(digest.data(), 32));
    writer.u32(0x0003, 1);
    writer.u64(0x0004, good.total_size);
    writer.digest(0x0005, std::span<const std::uint8_t>(good.block_sha256.data(), 32));
    writer.u8(0x0006, 9);
    writer.u32(0x0009, 0);
    CHECK_EQ(DecodeBlockEntry(writer.take()).error(), UV_EPROTO);
  }
  // 关键字段重复。
  {
    TlvWriter writer;
    writer.u16(0x0001, 1);
    writer.digest(0x0002, std::span<const std::uint8_t>(digest.data(), 32));
    writer.u32(0x0003, 1);
    writer.u32(0x0003, 2);
    writer.u64(0x0004, good.total_size);
    writer.digest(0x0005, std::span<const std::uint8_t>(good.block_sha256.data(), 32));
    writer.u8(0x0006, 2);
    writer.u32(0x0009, 0);
    CHECK_EQ(DecodeBlockEntry(writer.take()).error(), UV_EPROTO);
  }
  // block_id 超出该文件块数：条目写错了文件。
  {
    TlvWriter writer;
    writer.u16(0x0001, 1);
    writer.digest(0x0002, std::span<const std::uint8_t>(digest.data(), 32));
    writer.u32(0x0003, 99);
    writer.u64(0x0004, uvpp::pcdn::resource::kBlockSize);
    writer.digest(0x0005, std::span<const std::uint8_t>(good.block_sha256.data(), 32));
    writer.u8(0x0006, 2);
    writer.u32(0x0009, 0);
    CHECK_EQ(DecodeBlockEntry(writer.take()).error(), UV_EPROTO);
  }
}

UVPP_TEST(redis_index, block_entry_decode_skips_unknown_tags) {
  const Digest digest = MakeDigest(0x99);
  const BlockEntry good = MakeBlock(digest, 0, uvpp::pcdn::resource::kBlockSize);
  auto encoded = EncodeBlockEntry(good);
  CHECK_TRUE(encoded.has_value());
  // 在尾部追加一个未知 Tag：老解码器必须能读，新字段对老版本是"透传"的。
  std::vector<std::uint8_t> extended = *encoded;
  const std::uint8_t extra[] = {0x7F, 0x00, 0x00, 0x00, 0x00, 0x02, 0xAA, 0xBB};
  extended.insert(extended.end(), std::begin(extra), std::end(extra));
  auto decoded = DecodeBlockEntry(extended);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->block_id, std::uint32_t{0});
}

UVPP_TEST(redis_index, file_meta_roundtrip_and_constant_checks) {
  const Digest digest = MakeDigest(0xAA);
  FileMeta meta;
  meta.file_id_sha256 = digest;
  meta.total_size = 3 * uvpp::pcdn::resource::kBlockSize + 123;
  meta.block_count = 4;
  meta.status = FileStatus::kReady;
  meta.created_at = 1'700'000'000;
  meta.catalog_ref = std::string("\x00catalog", 8);

  auto encoded = EncodeFileMeta(meta);
  CHECK_TRUE(encoded.has_value());
  auto decoded = DecodeFileMeta(*encoded);
  CHECK_TRUE(decoded.has_value());
  if (!decoded) return;
  CHECK_EQ(decoded->total_size, meta.total_size);
  CHECK_EQ(decoded->block_count, std::uint64_t{4});
  CHECK_EQ(static_cast<int>(decoded->status), static_cast<int>(FileStatus::kReady));
  CHECK_EQ(decoded->catalog_ref, meta.catalog_ref);

  // 固定常量不得来自线上数据。
  FileMeta wrong_block_size = meta;
  wrong_block_size.block_size = 4096;
  CHECK_EQ(EncodeFileMeta(wrong_block_size).error(), UV_EINVAL);
  FileMeta wrong_count = meta;
  wrong_count.block_count = 5;
  CHECK_EQ(EncodeFileMeta(wrong_count).error(), UV_EINVAL);

  // 解码侧同样要拦：手工构造一条 block_size 不对的 meta。
  TlvWriter writer;
  writer.u16(0x0001, 1);
  writer.digest(0x0002, std::span<const std::uint8_t>(digest.data(), 32));
  writer.u64(0x0003, uvpp::pcdn::resource::kBlockSize);
  writer.u64(0x0004, 4096);
  writer.u64(0x0005, uvpp::pcdn::resource::kPieceSize);
  writer.u64(0x0006, 1);
  writer.u8(0x0007, 2);
  CHECK_EQ(DecodeFileMeta(writer.take()).error(), UV_EPROTO);
}

// ---------------------------------------------------------------------------
// RESP 分帧
// ---------------------------------------------------------------------------

UVPP_TEST(redis_index, resp_command_is_binary_safe) {
  std::string payload("\x00\r\n$5\r\n", 8);  // 内含 CRLF 与伪造的长度前缀
  std::string out;
  std::vector<std::string_view> args{"SET", "k", payload};
  uvpp::pcdn::resource::AppendCommand(out, args);
  CHECK_EQ(out.substr(0, 4), std::string("*3\r\n"));
  // 长度按真实字节算：8 字节（含 NUL），不是遇到 CRLF 就截断。
  CHECK_TRUE(out.find("$" + std::to_string(payload.size()) + "\r\n") != std::string::npos);

  // 编码结果必须能被同一个 RESP 解析器按 3 条参数元素原样读回。
  auto parsed = ParseCommands(out);
  CHECK_TRUE(parsed.has_value());
  if (!parsed) return;
  CHECK_EQ(parsed->size(), std::size_t{1});
  CHECK_EQ((*parsed)[0].args.size(), std::size_t{3});
  CHECK_EQ((*parsed)[0].args[2], payload);
}

UVPP_TEST(redis_index, resp_parse_bulk_array_and_nil) {
  std::size_t consumed = 0;
  auto bulk = ParseReply(Bulk("ab\r\ncd"), consumed);
  CHECK_TRUE(bulk.has_value());
  CHECK_EQ(static_cast<int>(bulk->type), static_cast<int>(RedisReply::Type::kBulk));
  CHECK_EQ(bulk->text, std::string("ab\r\ncd"));
  CHECK_EQ(consumed, std::size_t{4 + 6 + 2});

  const std::string array = "*3\r\n" + Bulk("x") + Nil() + Int(-7);
  auto replies = ParseReplies(array, 1, &consumed);
  CHECK_TRUE(replies.has_value());
  if (!replies) return;
  CHECK_EQ(static_cast<int>((*replies)[0].type), static_cast<int>(RedisReply::Type::kArray));
  CHECK_EQ((*replies)[0].array.size(), std::size_t{3});
  CHECK_EQ((*replies)[0].array[0].text, std::string("x"));
  CHECK_EQ(static_cast<int>((*replies)[0].array[1].type), static_cast<int>(RedisReply::Type::kNil));
  CHECK_EQ((*replies)[0].array[2].integer, -7LL);

  auto resp3_null = ParseReply("_\r\n", consumed);
  CHECK_TRUE(resp3_null.has_value());
  CHECK_EQ(static_cast<int>(resp3_null->type), static_cast<int>(RedisReply::Type::kNil));
  CHECK_EQ(consumed, std::size_t{3});
}

UVPP_TEST(redis_index, resp_parse_distinguishes_eagain_from_protocol_error) {
  std::size_t consumed = 0;
  // 数据没到齐：继续读，不是断连。
  CHECK_EQ(ParseReply("$5\r\nab", consumed).error(), UV_EAGAIN);
  CHECK_EQ(ParseReply("+OK", consumed).error(), UV_EAGAIN);
  CHECK_EQ(ParseReply("", consumed).error(), UV_EAGAIN);
  // 协议坏：长度字段非数字、bulk 结尾不是 CRLF、未知类型字节。
  CHECK_EQ(ParseReply("$abc\r\n", consumed).error(), UV_EPROTO);
  CHECK_EQ(ParseReply("$2\r\nabXY", consumed).error(), UV_EPROTO);
  CHECK_EQ(ParseReply("?foo\r\n", consumed).error(), UV_EPROTO);
  CHECK_EQ(ParseReply("$-3\r\n", consumed).error(), UV_EPROTO);
  // pipeline 应答数量不足 → EAGAIN（由索引层升级成硬错误）。
  CHECK_EQ(ParseReplies(Bulk("a"), 2).error(), UV_EAGAIN);
}

UVPP_TEST(redis_index, resp_error_and_redirect_parsing) {
  std::size_t consumed = 0;
  auto error = ParseReply("-MOVED 3999 10.0.0.9:6381\r\n", consumed);
  CHECK_TRUE(error.has_value());
  CHECK_EQ(static_cast<int>(error->type), static_cast<int>(RedisReply::Type::kError));
  CHECK_FALSE(error->ok());

  auto moved = ParseRedirect(error->text);
  CHECK_TRUE(moved.has_value());
  CHECK_FALSE(moved->ask);
  CHECK_EQ(moved->slot, std::uint16_t{3999});
  CHECK_EQ(moved->endpoint, std::string("10.0.0.9:6381"));

  auto ask = ParseRedirect("ASK 12 127.0.0.1:7000");
  CHECK_TRUE(ask.has_value());
  CHECK_TRUE(ask->ask);
  CHECK_EQ(ask->slot, std::uint16_t{12});

  CHECK_EQ(ParseRedirect("ERR unknown").error(), UV_EINVAL);
  CHECK_EQ(ParseRedirect("MOVED 16384 h:1").error(), UV_EINVAL);
  CHECK_EQ(ParseRedirect("MOVED").error(), UV_EINVAL);
}

// ---------------------------------------------------------------------------
// 索引仓库（协程 + 假端口）
// ---------------------------------------------------------------------------

UVPP_TEST(redis_index, put_get_block_roundtrip_with_ttl_policy) {
  LoopThread thread("uvpp.redis.put");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  RedisIndex index(redis);
  const Digest digest = MakeDigest(0x01);

  struct Ctx {
    RedisIndex* index;
    FakeRedis* redis;
    Digest digest;
    int put_error = 0;
    int get_error = 0;
    bool hit = false;
    Digest hash{};
  } ctx{&index, &redis, digest};

  const bool ran = RunOnLoop(thread, [&]() -> Task<void> {
    auto put = co_await ctx.index->PutBlock(MakeBlock(ctx.digest, 2, 4 * uvpp::pcdn::resource::kBlockSize));
    if (!put) {
      ctx.put_error = put.error();
      co_return;
    }
    auto got = co_await ctx.index->GetBlock(ctx.digest, 2);
    if (!got) {
      ctx.get_error = got.error();
      co_return;
    }
    if (*got) {
      ctx.hit = true;
      ctx.hash = (**got).block_sha256;
    }
  });
  CHECK_TRUE(ran);
  CHECK_EQ(ctx.put_error, 0);
  CHECK_EQ(ctx.get_error, 0);
  CHECK_TRUE(ctx.hit);

  const std::string key = BlockKey(digest, 2);
  CHECK_TRUE(redis.data.count(key) == 1);
  // 稳定态用长 TTL：7 天 = 604800000 ms。
  CHECK_EQ(redis.ttl_ms[key], std::string("604800000"));
  CHECK_EQ(index.stats().round_trips, std::uint64_t{2});
  CHECK_EQ(index.stats().hits, std::uint64_t{1});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, transient_status_uses_short_ttl) {
  LoopThread thread("uvpp.redis.ttl");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  RedisIndex::Options options;
  options.transient_ttl = 90s;
  RedisIndex index(redis, options);
  const Digest digest = MakeDigest(0x02);

  int error = 0;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    int* error;
  } ctx{&index, digest, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    BlockEntry entry = MakeBlock(ctx.digest, 0, uvpp::pcdn::resource::kBlockSize);
    entry.status = BlockStatus::kDisputed;
    auto put = co_await ctx.index->PutBlock(entry);
    if (!put) *ctx.error = put.error();
  }));
  CHECK_EQ(error, 0);
  CHECK_EQ(redis.ttl_ms[BlockKey(digest, 0)], std::string("90000"));

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, corrupt_values_are_ignored_as_miss) {
  LoopThread thread("uvpp.redis.corrupt");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  RedisIndex index(redis);
  const Digest digest = MakeDigest(0x03);

  // 三条不同的坏数据：截断、key/value 不一致、完全不是 TLV。
  redis.PutRaw(BlockKey(digest, 0), std::string("\x00\x01\x00\x04", 4));
  auto other = EncodeBlockEntry(MakeBlock(digest, 2, 4 * uvpp::pcdn::resource::kBlockSize));
  CHECK_TRUE(other.has_value());
  redis.PutRaw(BlockKey(digest, 1), std::string(other->begin(), other->end()));
  redis.PutRaw(BlockKey(digest, 2), std::string("not-a-tlv"));

  std::vector<std::optional<BlockEntry>> got;
  int error = 0;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    std::vector<std::optional<BlockEntry>>* got;
    int* error;
  } ctx{&index, digest, &got, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    const std::uint32_t ids[] = {0, 1, 2, 3};
    auto result = co_await ctx.index->GetBlocks(ctx.digest, ids);
    if (!result) {
      *ctx.error = result.error();
      co_return;
    }
    *ctx.got = std::move(*result);
  }));
  CHECK_EQ(error, 0);
  CHECK_EQ(got.size(), std::size_t{4});
  for (const auto& item : got) {
    CHECK_FALSE(item.has_value());  // 损坏一律当 miss，不返回半个条目
  }
  CHECK_EQ(index.stats().corrupt, std::uint64_t{3});
  CHECK_EQ(index.stats().misses, std::uint64_t{1});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, batch_reads_are_chunked_and_stay_aligned) {
  LoopThread thread("uvpp.redis.batch");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  RedisIndex::Options options;
  options.max_commands_per_round_trip = 2;
  RedisIndex index(redis, options);
  const Digest digest = MakeDigest(0x04);
  const std::uint64_t total = 6 * uvpp::pcdn::resource::kBlockSize;

  int error = 0;
  std::vector<std::optional<BlockEntry>> got;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    std::uint64_t total;
    std::vector<std::optional<BlockEntry>>* got;
    int* error;
  } ctx{&index, digest, total, &got, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    for (std::uint32_t id = 0; id < 5; ++id) {
      auto put = co_await ctx.index->PutBlock(MakeBlock(ctx.digest, id, ctx.total));
      if (!put) {
        *ctx.error = put.error();
        co_return;
      }
    }
    const std::uint32_t ids[] = {0, 1, 2, 3, 4};
    auto result = co_await ctx.index->GetBlocks(ctx.digest, ids);
    if (!result) {
      *ctx.error = result.error();
      co_return;
    }
    *ctx.got = std::move(*result);
  }));
  CHECK_EQ(error, 0);
  CHECK_EQ(got.size(), std::size_t{5});
  for (std::uint32_t id = 0; id < 5; ++id) {
    CHECK_TRUE(got[id].has_value());
    if (got[id]) CHECK_EQ((*got[id]).block_id, id);
  }
  // 5 条 GET、每批 2 条 → 3 趟往返（最后一趟 1 条）。
  CHECK_EQ(index.stats().round_trips, std::uint64_t{5 + 3});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, cluster_mode_keeps_one_slot_per_pipeline) {
  LoopThread thread("uvpp.redis.cluster");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  RedisIndex::Options options;
  options.cluster_mode = true;
  RedisIndex index(redis, options);
  const Digest digest = MakeDigest(0x05);

  int error = 0;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    int* error;
  } ctx{&index, digest, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    const std::uint32_t ids[] = {0, 1, 2, 3, 4, 5, 6, 7};
    auto result = co_await ctx.index->GetBlocks(ctx.digest, ids);
    if (!result) *ctx.error = result.error();
  }));
  CHECK_EQ(error, 0);

  // 每条 pipeline 只含一个 slot：cluster 下这是避免 CROSSSLOT 的硬要求。
  CHECK_FALSE(redis.pipelines.empty());
  for (const auto& pipeline : redis.pipelines) {
    auto parsed = ParseCommands(pipeline);
    CHECK_TRUE(parsed.has_value());
    if (!parsed) continue;
    std::optional<std::uint16_t> slot;
    for (const auto& command : *parsed) {
      if (command.args.size() != 2 || command.args[0] != "GET") continue;
      const auto current = ClusterSlot(command.args[1]);
      if (!slot) {
        slot = current;
      } else {
        CHECK_EQ(*slot, current);
      }
    }
  }
  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, moved_redirect_is_reported_not_swallowed) {
  LoopThread thread("uvpp.redis.moved");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  redis.forced_error = "MOVED 3999 10.0.0.9:6381";
  RedisIndex index(redis);
  const Digest digest = MakeDigest(0x06);

  int error = 0;
  RedisRedirect redirect;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    RedisRedirect* redirect;
    int* error;
  } ctx{&index, digest, &redirect, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    auto got = co_await ctx.index->GetBlock(ctx.digest, 0,
                                            RedisIndex::FetchOptions{},
                                            ctx.redirect);
    if (!got) {
      *ctx.error = got.error();
      co_return;
    }
  }));
  CHECK_EQ(error, RedisIndex::kRedirect);
  CHECK_EQ(redirect.slot, std::uint16_t{3999});
  CHECK_EQ(redirect.endpoint, std::string("10.0.0.9:6381"));
  CHECK_FALSE(redirect.ask);
  CHECK_EQ(index.stats().redirects, std::uint64_t{1});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, ask_redirect_sends_asking_first) {
  LoopThread thread("uvpp.redis.ask");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  RedisIndex index(redis);
  const Digest digest = MakeDigest(0x07);

  int error = 0;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    int* error;
  } ctx{&index, digest, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    RedisIndex::FetchOptions fetch;
    fetch.asking = true;
    auto got = co_await ctx.index->GetBlock(ctx.digest, 1, fetch, nullptr);
    if (!got) *ctx.error = got.error();
  }));
  CHECK_EQ(error, 0);
  CHECK_EQ(redis.pipelines.size(), std::size_t{1});
  const std::string& pipeline = redis.pipelines[0];
  const auto asking_at = pipeline.find("*1\r\n$6\r\nASKING\r\n");
  const auto get_at = pipeline.find("*2\r\n$3\r\nGET\r\n");
  CHECK_TRUE(asking_at != std::string::npos);
  CHECK_TRUE(get_at != std::string::npos);
  CHECK_TRUE(asking_at < get_at);  // ASKING 必须在同一条 pipeline 的命令之前

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, transport_failure_is_error_not_miss) {
  LoopThread thread("uvpp.redis.down");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  redis.fail_transport = true;
  redis.transport_error = UV_ECONNREFUSED;
  RedisIndex index(redis);
  const Digest digest = MakeDigest(0x08);

  int error = 0;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    int* error;
  } ctx{&index, digest, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    auto got = co_await ctx.index->GetBlock(ctx.digest, 0);
    if (!got) *ctx.error = got.error();
  }));
  // Redis 挂了必须冒泡成错误：降级成 miss 会让上层误判"全库没有 block"并触发全量重部署。
  CHECK_EQ(error, UV_ECONNREFUSED);
  CHECK_EQ(index.stats().errors, std::uint64_t{1});
  CHECK_EQ(index.stats().misses, std::uint64_t{0});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, retryable_server_errors_map_to_eagain) {
  LoopThread thread("uvpp.redis.loading");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  redis.forced_error = "LOADING Redis is loading the dataset in memory";
  RedisIndex index(redis);
  const Digest digest = MakeDigest(0x09);

  int error = 0;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    int* error;
  } ctx{&index, digest, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    BlockEntry entry = MakeBlock(ctx.digest, 0, uvpp::pcdn::resource::kBlockSize);
    auto put = co_await ctx.index->PutBlock(entry);
    if (!put) *ctx.error = put.error();
  }));
  CHECK_EQ(error, UV_EAGAIN);

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, delete_block_file_meta_and_full_file) {
  LoopThread thread("uvpp.redis.delete");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  RedisIndex index(redis);
  const Digest digest = MakeDigest(0x0A);
  const std::uint64_t total = 3 * uvpp::pcdn::resource::kBlockSize;

  int error = 0;
  bool meta_after = true;
  struct Ctx {
    RedisIndex* index;
    FakeRedis* redis;
    Digest digest;
    std::uint64_t total;
    int* error;
    bool* meta_after;
  } ctx{&index, &redis, digest, total, &error, &meta_after};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    FileMeta meta;
    meta.file_id_sha256 = ctx.digest;
    meta.total_size = ctx.total;
    meta.block_count = 3;
    meta.status = FileStatus::kReady;
    if (auto put = co_await ctx.index->PutFileMeta(meta); !put) {
      *ctx.error = put.error();
      co_return;
    }
    for (std::uint32_t id = 0; id < 3; ++id) {
      if (auto put = co_await ctx.index->PutBlock(MakeBlock(ctx.digest, id, ctx.total)); !put) {
        *ctx.error = put.error();
        co_return;
      }
    }
    if (auto del = co_await ctx.index->DeleteBlock(ctx.digest, 1); !del) {
      *ctx.error = del.error();
      co_return;
    }
    auto meta_got = co_await ctx.index->GetFileMeta(ctx.digest);
    if (!meta_got) {
      *ctx.error = meta_got.error();
      co_return;
    }
    if (auto wiped = co_await ctx.index->DeleteFile(ctx.digest, 3); !wiped) {
      *ctx.error = wiped.error();
      co_return;
    }
    auto after = co_await ctx.index->GetFileMeta(ctx.digest);
    if (!after) {
      *ctx.error = after.error();
      co_return;
    }
    *ctx.meta_after = after->has_value();
  }));
  CHECK_EQ(error, 0);
  CHECK_FALSE(meta_after);
  CHECK_TRUE(redis.data.empty());  // file meta + 3 个 block 全清

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, file_meta_corruption_is_ignored) {
  LoopThread thread("uvpp.redis.meta");
  CHECK_EQ(thread.Start(), 0);
  FakeRedis redis;
  RedisIndex index(redis);
  const Digest digest = MakeDigest(0x0B);
  // 值里的 digest 与 key 不一致：写串了行，读到比读不到更危险。
  FileMeta other;
  other.file_id_sha256 = MakeDigest(0x0C);
  other.total_size = uvpp::pcdn::resource::kBlockSize;
  other.block_count = 1;
  other.status = FileStatus::kReady;
  auto encoded = EncodeFileMeta(other);
  CHECK_TRUE(encoded.has_value());
  redis.PutRaw(FileMetaKey(digest), std::string(encoded->begin(), encoded->end()));

  int error = 0;
  bool hit = true;
  struct Ctx {
    RedisIndex* index;
    Digest digest;
    int* error;
    bool* hit;
  } ctx{&index, digest, &error, &hit};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    auto meta = co_await ctx.index->GetFileMeta(ctx.digest);
    if (!meta) {
      *ctx.error = meta.error();
      co_return;
    }
    *ctx.hit = meta->has_value();
  }));
  CHECK_EQ(error, 0);
  CHECK_FALSE(hit);
  CHECK_EQ(index.stats().corrupt, std::uint64_t{1});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_index, scheduler_visible_status_helpers) {
  using uvpp::pcdn::resource::IsSchedulable;
  using uvpp::pcdn::resource::IsWeightedDown;
  CHECK_TRUE(IsSchedulable(BlockStatus::kConfirmed));
  CHECK_TRUE(IsSchedulable(BlockStatus::kDegraded));
  CHECK_FALSE(IsSchedulable(BlockStatus::kPendingVerification));
  CHECK_FALSE(IsSchedulable(BlockStatus::kDisputed));
  CHECK_FALSE(IsSchedulable(BlockStatus::kDisabled));
  CHECK_FALSE(IsSchedulable(BlockStatus::kDeleted));
  CHECK_TRUE(IsWeightedDown(BlockStatus::kDegraded));
  CHECK_FALSE(IsWeightedDown(BlockStatus::kConfirmed));
}

}  // namespace
