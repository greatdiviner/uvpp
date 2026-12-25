// Tests for config::Snapshot / SnapshotStore (v3.55): checksum rejection, atomic swap,
// version monotonicity, rollback and gray tag expressions. SPDX-License-Identifier: MIT

#include <memory>
#include <string>

#include <uvpp/core/config.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/core/tlv.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

using uvpp::IsError;
using uvpp::config::Attributes;
using uvpp::config::MatchGray;
using uvpp::config::Snapshot;
using uvpp::config::SnapshotStore;

UVPP_TEST(config, snapshot_round_trip_and_checksum) {
  Snapshot snap;
  snap.version = 7;
  snap.gray = "canary && !beta";
  snap.values = {{"timeout_ms", "1500"}, {"cc", "bbr"}, {"empty", ""}};

  const std::string wire = snap.Serialize();
  auto parsed = Snapshot::Parse(wire);
  CHECK_TRUE(static_cast<bool>(parsed));
  CHECK_EQ(parsed->version, 7u);
  CHECK_EQ(parsed->gray, std::string("canary && !beta"));
  CHECK_EQ(parsed->values.size(), 3u);
  CHECK_EQ(*parsed->Find("timeout_ms"), std::string("1500"));
  CHECK_EQ(*parsed->Find("empty"), std::string(""));
  CHECK_TRUE(parsed->Find("missing") == nullptr);
  // 规范化编码：同一份配置重复序列化逐字节一致。
  CHECK_EQ(parsed->Serialize(), wire);

  // 篡改任意一个 payload 字节，校验和必须拒绝。
  std::string tampered = wire;
  tampered[0] = static_cast<char>(tampered[0] ^ 0x01);
  auto bad = Snapshot::Parse(tampered);
  CHECK_TRUE(IsError(bad, UV_EPROTO));
  // 截断/空串也拒绝。
  CHECK_TRUE(IsError(Snapshot::Parse(wire.substr(0, wire.size() - 1)), UV_EPROTO));
  CHECK_TRUE(IsError(Snapshot::Parse(""), UV_EPROTO));
}

UVPP_TEST(config, store_apply_reject_rollback) {
  SnapshotStore store;
  CHECK_TRUE(store.Current() == nullptr);
  CHECK_TRUE(IsError(store.Rollback(), UV_ENOENT));

  Snapshot v1;
  v1.version = 1;
  v1.values["window"] = "16";
  auto applied1 = store.Apply(v1.Serialize());
  CHECK_TRUE(static_cast<bool>(applied1));
  CHECK_EQ(store.Current()->version, 1u);
  CHECK_EQ(store.Applied(), 1u);

  // 坏快照：校验和失败，当前版本保持不变，rejected 增加。
  std::string bad_wire = v1.Serialize();
  bad_wire[1] = static_cast<char>(bad_wire[1] ^ 0x7f);
  auto rejected = store.Apply(bad_wire);
  CHECK_TRUE(IsError(rejected, UV_EPROTO));
  CHECK_EQ(store.Current()->version, 1u);
  CHECK_EQ(store.Rejected(), 1u);

  // 版本不递增：拒绝，保留上一版。
  Snapshot same;
  same.version = 1;
  same.values["window"] = "32";
  CHECK_TRUE(IsError(store.Apply(same.Serialize()), UV_EINVAL));
  CHECK_EQ(store.Current()->values.at("window"), std::string("16"));
  CHECK_EQ(store.Rejected(), 2u);

  Snapshot v2;
  v2.version = 2;
  v2.values["window"] = "32";
  CHECK_TRUE(static_cast<bool>(store.Apply(v2.Serialize())));
  CHECK_EQ(store.Current()->version, 2u);
  CHECK_EQ(store.HistoryDepth(), 1u);

  auto rolled = store.Rollback();
  CHECK_TRUE(static_cast<bool>(rolled));
  CHECK_EQ(store.Current()->version, 1u);
  CHECK_EQ(store.Current()->values.at("window"), std::string("16"));
  CHECK_EQ(store.HistoryDepth(), 0u);
  CHECK_TRUE(IsError(store.Rollback(), UV_ENOENT));

  // 回滚后可以再次升级到同一版本（当前已经是 1）。
  CHECK_TRUE(static_cast<bool>(store.Apply(v2.Serialize())));
  CHECK_EQ(store.Current()->version, 2u);
  CHECK_TRUE(IsError(store.Apply(std::shared_ptr<const Snapshot>()), UV_EINVAL));
}

UVPP_TEST(config, gray_expression_evaluation) {
  Attributes attrs{{"canary", "1"}, {"region", "cn-xa"}, {"tier", "gold"}};
  CHECK_TRUE(MatchGray("", attrs));
  CHECK_TRUE(MatchGray("  *  ", attrs));
  CHECK_TRUE(MatchGray("canary", attrs));
  CHECK_TRUE(MatchGray("canary && !beta", attrs));
  CHECK_FALSE(MatchGray("canary && beta", attrs));
  CHECK_TRUE(MatchGray("beta || region=cn-xa", attrs));
  CHECK_TRUE(MatchGray("(beta || canary) && tier=gold", attrs));
  CHECK_FALSE(MatchGray("(beta || canary) && tier=silver", attrs));
  CHECK_FALSE(MatchGray("canary &&", attrs));
  CHECK_FALSE(MatchGray("canary & beta", attrs));
  CHECK_TRUE(MatchGray("!missing", attrs));
  CHECK_FALSE(MatchGray("canary=1 && region=cn-xb", attrs));

  Attributes off{{"canary", "0"}};
  CHECK_FALSE(MatchGray("canary", off));
  CHECK_TRUE(MatchGray("canary=0", off));

  Snapshot snap;
  snap.gray = "region=cn-xa && !canary";
  CHECK_FALSE(snap.Matches(attrs));
  Attributes quiet{{"region", "cn-xa"}};
  CHECK_TRUE(snap.Matches(quiet));
  snap.gray.clear();
  CHECK_TRUE(snap.Matches(quiet));
}


UVPP_TEST(config, signaling_caps_tlv_round_trip_and_old_peer_downgrade) {
  uvpp::signaling::Hello hello;
  hello.client_id = uvpp::signaling::ClientId::FromUint64(0x1122334455667788ull);
  hello.token = "good:alice";
  hello.caps.fec = true;
  hello.caps.push = true;
  hello.caps.quic = true;
  hello.caps.metrics = true;
  hello.caps.max_p2p = 8;
  // 一个未来版本才有的 caps 子字段：本端不认识，但解码再编码必须逐字节保留。
  std::string unknown_sub;
  uvpp::tlv::Writer sub_writer(&unknown_sub);
  sub_writer.WriteUint(0x77, 42);
  hello.caps.extra = unknown_sub;

  auto envelope = uvpp::signaling::MakeEnvelope(hello);
  auto parsed = uvpp::signaling::ParseMessage(envelope);
  CHECK_TRUE(static_cast<bool>(parsed));
  const auto* back = std::get_if<uvpp::signaling::Hello>(&*parsed);
  CHECK_TRUE(back != nullptr);
  CHECK_TRUE(back->caps.fec);
  CHECK_TRUE(back->caps.push);
  CHECK_TRUE(back->caps.quic);
  CHECK_TRUE(back->caps.metrics);
  CHECK_EQ(back->caps.extra, unknown_sub);
  CHECK_EQ(back->caps.max_p2p, 8u);

  // 再编码一轮：未知子字段不能丢。
  auto round_trip = uvpp::signaling::MakeEnvelope(*back);
  auto parsed2 = uvpp::signaling::ParseMessage(round_trip);
  CHECK_TRUE(static_cast<bool>(parsed2));
  const auto* back2 = std::get_if<uvpp::signaling::Hello>(&*parsed2);
  CHECK_TRUE(back2 != nullptr);
  CHECK_EQ(back2->caps.extra, unknown_sub);

  // 模拟老端：撕掉不认识的顶层 kCapsTlv，只留 legacy 位图与 max_p2p。
  auto fields = uvpp::tlv::Map::Parse(envelope.body);
  CHECK_TRUE(static_cast<bool>(fields));
  std::string stripped;
  uvpp::tlv::Writer writer(&stripped);
  for (const auto& field : fields->fields()) {
    if (field.tag != uvpp::signaling::tags::kCapsTlv) {
      writer.WriteRaw(field.raw);
    }
  }
  uvpp::signaling::Envelope old_envelope = envelope;
  old_envelope.body = stripped;
  auto old_parsed = uvpp::signaling::ParseMessage(old_envelope);
  CHECK_TRUE(static_cast<bool>(old_parsed));
  const auto* old_hello = std::get_if<uvpp::signaling::Hello>(&*old_parsed);
  CHECK_TRUE(old_hello != nullptr);
  CHECK_TRUE(old_hello->caps.fec);
  CHECK_TRUE(old_hello->caps.push);
  CHECK_FALSE(old_hello->caps.quic);      // 新能力降级关闭
  CHECK_FALSE(old_hello->caps.metrics);
  CHECK_TRUE(old_hello->caps.extra.empty());

  // 未知/畸形 kCapsTlv 必须拒绝，而不是静默接受垃圾。
  uvpp::signaling::Envelope malformed = envelope;
  std::string bad_body;
  uvpp::tlv::Writer bad_writer(&bad_body);
  bad_writer.WriteBytes(uvpp::signaling::tags::kCapsTlv, std::string("\x80", 1));
  malformed.body = bad_body;
  auto rejected = uvpp::signaling::ParseMessage(malformed);
  CHECK_TRUE(IsError(rejected, UV_EPROTO));
}
