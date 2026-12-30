// v5.93.0: 信令对外协议层（PLAN-SIGNALING §14 L1）。
//
// 覆盖：
//   1. golden 字节：与规范源 proto/signaling/v1 + proto/tenant/v1（python protoc 侧由
//      scripts/ci/check_proto_golden.py 校验）逐字节一致，编码/解码/再编码稳定；
//   2. 全消息往返：字段、bytes、repeated、map、bool、枚举都保真；
//   3. 未知字段透传：解码跳过未知字段并把原字节留在 unknown_fields，再编码原样追加；
//   4. 枚举保号 + CheckPacketVersion 拒绝非 v1 / 非 Protobuf 编码；
//   5. 分帧：TCP 4 字节大端长度前缀（半包/粘包/非法长度/超大帧）、WSS 一帧一包、QUIC 一 stream 一包；
//   6. 硬上限：1 MiB 帧、64 KiB string、4096 repeated、256 map；畸形 wire 一律 UV_EPROTO。

#include <uvpp/signaling/signaling_wire.h>

#include "test_framework.h"

#include <uv.h>

#include <cstdint>
#include <string>
#include <vector>

namespace wire = uvpp::signaling::wire;

namespace {

std::string HexToBytes(const std::string& hex) {
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
    const int hi = nibble(hex[i]);
    const int lo = nibble(hex[i + 1]);
    if (hi < 0 || lo < 0) return std::string();
    out.push_back(static_cast<char>((hi << 4) | lo));
  }
  return out;
}

wire::SignalingPacket GoldenSignalingPacket() {
  wire::SignalingPacket p;
  p.header.packet_id = 7;
  p.header.version = 1;
  p.header.type = wire::PacketType::kTenantMessage;
  p.header.tenant_id = "chat";
  p.header.app_id = "ios";
  p.header.request_id = "req-1";
  p.header.session_id = 42;
  p.header.flags = 1;
  p.header.payload_encoding = 0;
  p.header.timestamp_ms = 1700000000000ull;
  p.header.trace_id = "t-1";
  p.payload = "hello";
  return p;
}

wire::RegisterRequest GoldenRegisterRequest() {
  wire::RegisterRequest r;
  r.peer_id = "peer-1";
  r.credential = "secret";
  r.session_token = "tok";
  r.last_seq = 9;
  r.client_register_id = "reg-1";
  r.client_version = 20261230;
  r.platform = "android";
  r.region = "cn-north";
  r.isp = "cmcc";
  r.device_id = "dev-1";
  r.ext["k"] = "v";
  return r;
}

wire::RegisterResponse GoldenRegisterResponse() {
  wire::RegisterResponse rr;
  rr.session_token = "tok-2";
  rr.session_id = 99;
  rr.server_time_ms = 1700000000123ull;
  rr.heartbeat_interval_sec = 30;
  rr.heartbeat_timeout_sec = 90;
  rr.endpoint_list_version = 5;
  wire::Endpoint ep;
  ep.endpoint_id = "ep-1";
  ep.host = "1.2.3.4";
  ep.port = 443;
  ep.transport = wire::TransportType::kTlsTcp;
  ep.weight = 100;
  ep.region = "cn-north";
  ep.priority = 1;
  ep.expire_at_ms = 1700000010000ull;
  rr.endpoints.push_back(ep);
  rr.resync_required = true;
  rr.tenant_config["chat"] = "on";
  return rr;
}

wire::TenantPacket GoldenTenantPacket() {
  wire::TenantPacket tp;
  tp.header.tenant_id = "chat";
  tp.header.app_id = "ios";
  tp.header.tenant_msg_type = "chat.send_message";
  tp.header.tenant_seq = 5;
  tp.header.client_msg_id = "m-1";
  tp.header.version = 1;
  tp.header.timestamp_ms = 1700000000000ull;
  tp.header.ext["k"] = "v";
  tp.payload = "hello";
  return tp;
}

}  // namespace

// ---------------------------------------------------------------------------
// golden
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_wire, golden_signaling_packet_matches_proto) {
  const std::string golden = HexToBytes(
      "0a280807100118072204636861742a03696f7332057265712d31382a40015080d095ffbc315a03742d31"
      "120568656c6c6f");
  CHECK_TRUE(!golden.empty());
  auto encoded = wire::EncodeSignalingPacket(GoldenSignalingPacket());
  CHECK_TRUE(static_cast<bool>(encoded));
  if (!encoded) return;
  CHECK_EQ(encoded.value(), golden);

  auto decoded = wire::DecodeSignalingPacket(golden);
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  CHECK_EQ(decoded.value().header.packet_id, 7u);
  CHECK_EQ(decoded.value().header.version, 1u);
  CHECK_EQ(static_cast<std::uint32_t>(decoded.value().header.type),
           static_cast<std::uint32_t>(wire::PacketType::kTenantMessage));
  CHECK_EQ(decoded.value().header.tenant_id, std::string("chat"));
  CHECK_EQ(decoded.value().header.app_id, std::string("ios"));
  CHECK_EQ(decoded.value().header.request_id, std::string("req-1"));
  CHECK_EQ(decoded.value().header.session_id, 42u);
  CHECK_EQ(decoded.value().header.flags, 1u);
  CHECK_EQ(decoded.value().header.timestamp_ms, 1700000000000ull);
  CHECK_EQ(decoded.value().header.trace_id, std::string("t-1"));
  CHECK_EQ(decoded.value().payload, std::string("hello"));
  // 再编码稳定。
  auto again = wire::EncodeSignalingPacket(decoded.value());
  CHECK_TRUE(static_cast<bool>(again));
  if (again) CHECK_EQ(again.value(), golden);
}

UVPP_TEST(signaling_wire, golden_register_request_and_response_match_proto) {
  const std::string req_golden = HexToBytes(
      "0a06706565722d3112067365637265741a03746f6b20092a057265672d3130eed2d4093a07616e64726f6964"
      "4208636e2d6e6f7274684a04636d636352056465762d315a060a016b120176");
  auto req = wire::EncodeRegisterRequest(GoldenRegisterRequest());
  CHECK_TRUE(static_cast<bool>(req));
  if (req) CHECK_EQ(req.value(), req_golden);
  auto req_dec = wire::DecodeRegisterRequest(req_golden);
  CHECK_TRUE(static_cast<bool>(req_dec));
  if (req_dec) {
    CHECK_EQ(req_dec.value().peer_id, std::string("peer-1"));
    CHECK_EQ(req_dec.value().credential, std::string("secret"));
    CHECK_EQ(req_dec.value().last_seq, 9u);
    CHECK_EQ(req_dec.value().client_version, 20261230u);
    CHECK_EQ(req_dec.value().ext.size(), std::size_t{1});
    if (!req_dec.value().ext.empty()) {
      CHECK_EQ(req_dec.value().ext.at("k"), std::string("v"));
    }
  }

  const std::string resp_golden = HexToBytes(
      "0a05746f6b2d32106318fbd095ffbc31201e285a30053a290a0465702d311207312e322e332e3418bb032001"
      "28643208636e2d6e6f727468480150909e96ffbc3140014a0a0a046368617412026f6e");
  auto resp = wire::EncodeRegisterResponse(GoldenRegisterResponse());
  CHECK_TRUE(static_cast<bool>(resp));
  if (resp) CHECK_EQ(resp.value(), resp_golden);
  auto resp_dec = wire::DecodeRegisterResponse(resp_golden);
  CHECK_TRUE(static_cast<bool>(resp_dec));
  if (resp_dec) {
    CHECK_EQ(resp_dec.value().session_token, std::string("tok-2"));
    CHECK_EQ(resp_dec.value().session_id, 99u);
    CHECK_EQ(resp_dec.value().endpoint_list_version, 5u);
    CHECK_TRUE(resp_dec.value().resync_required);
    CHECK_EQ(resp_dec.value().endpoints.size(), std::size_t{1});
    if (!resp_dec.value().endpoints.empty()) {
      CHECK_EQ(resp_dec.value().endpoints.at(0).host, std::string("1.2.3.4"));
      CHECK_EQ(resp_dec.value().endpoints.at(0).port, 443u);
      CHECK_EQ(static_cast<std::uint32_t>(resp_dec.value().endpoints.at(0).transport),
               static_cast<std::uint32_t>(wire::TransportType::kTlsTcp));
    }
    CHECK_EQ(resp_dec.value().tenant_config.size(), std::size_t{1});
    if (!resp_dec.value().tenant_config.empty()) {
      CHECK_EQ(resp_dec.value().tenant_config.at("chat"), std::string("on"));
    }
  }
}

UVPP_TEST(signaling_wire, golden_tenant_packet_matches_proto) {
  const std::string golden = HexToBytes(
      "0a360a04636861741203696f731a11636861742e73656e645f6d65737361676520052a036d2d3130013880d0"
      "95ffbc3142060a016b120176120568656c6c6f");
  auto encoded = wire::EncodeTenantPacket(GoldenTenantPacket());
  CHECK_TRUE(static_cast<bool>(encoded));
  if (encoded) CHECK_EQ(encoded.value(), golden);
  auto decoded = wire::DecodeTenantPacket(golden);
  CHECK_TRUE(static_cast<bool>(decoded));
  if (decoded) {
    CHECK_EQ(decoded.value().header.tenant_id, std::string("chat"));
    CHECK_EQ(decoded.value().header.tenant_msg_type, std::string("chat.send_message"));
    CHECK_EQ(decoded.value().header.tenant_seq, 5u);
    CHECK_EQ(decoded.value().header.timestamp_ms, 1700000000000ull);
    CHECK_EQ(decoded.value().payload, std::string("hello"));
  }
}

// ---------------------------------------------------------------------------
// 全消息往返
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_wire, all_message_bodies_roundtrip) {
  // HandshakeRequest / HandshakeResponse
  {
    wire::HandshakeRequest h;
    h.client_version = 3;
    h.platform = "web";
    h.device_id = "dev";
    h.supported_transports = 0b111;
    h.network_type = "wifi";
    h.client_time_ms = 123456789;
    h.nonce = std::string("\x00\x01\xff", 3);  // 二进制 bytes
    h.supported_compressions = {"gzip", "", "zstd"};  // repeated string 允许空元素
    auto enc = wire::EncodeHandshakeRequest(h);
    CHECK_TRUE(static_cast<bool>(enc));
    if (!enc) return;
    auto dec = wire::DecodeHandshakeRequest(enc.value());
    CHECK_TRUE(static_cast<bool>(dec));
    if (dec) {
      CHECK_EQ(dec.value().client_version, 3u);
      CHECK_EQ(dec.value().supported_transports, 7u);
      CHECK_EQ(dec.value().nonce, std::string("\x00\x01\xff", 3));
      CHECK_EQ(dec.value().supported_compressions.size(), std::size_t{3});
      if (dec.value().supported_compressions.size() == 3) {
        CHECK_EQ(dec.value().supported_compressions[1], std::string());
        CHECK_EQ(dec.value().supported_compressions[2], std::string("zstd"));
      }
    }
  }
  {
    wire::HandshakeResponse h;
    h.server_version = 1;
    h.server_time_ms = 999;
    h.heartbeat_interval_sec = 30;
    h.heartbeat_timeout_sec = 90;
    h.max_frame_bytes = 1048576;
    h.server_nonce = "nonce";
    h.supported_compressions = {"gzip"};
    h.session_challenge = "chal";
    auto enc = wire::EncodeHandshakeResponse(h);
    CHECK_TRUE(static_cast<bool>(enc));
    if (!enc) return;
    auto dec = wire::DecodeHandshakeResponse(enc.value());
    CHECK_TRUE(static_cast<bool>(dec));
    if (dec) {
      CHECK_EQ(dec.value().heartbeat_timeout_sec, 90u);
      CHECK_EQ(dec.value().max_frame_bytes, 1048576u);
      CHECK_EQ(dec.value().server_nonce, std::string("nonce"));
      CHECK_EQ(dec.value().session_challenge, std::string("chal"));
    }
  }
  // HeartbeatRequest / Response
  {
    wire::HeartbeatRequest h;
    h.client_time_ms = 1;
    h.last_seq = 100;
    h.send_queue_depth = 5;
    auto enc = wire::EncodeHeartbeatRequest(h);
    CHECK_TRUE(static_cast<bool>(enc));
    auto dec = wire::DecodeHeartbeatRequest(enc.value());
    CHECK_TRUE(static_cast<bool>(dec));
    if (dec) CHECK_EQ(dec.value().last_seq, 100u);

    wire::HeartbeatResponse hr;
    hr.server_time_ms = 2;
    hr.server_seq = 101;
    hr.heartbeat_interval_sec = 30;
    auto e2 = wire::EncodeHeartbeatResponse(hr);
    CHECK_TRUE(static_cast<bool>(e2));
    auto d2 = wire::DecodeHeartbeatResponse(e2.value());
    CHECK_TRUE(static_cast<bool>(d2));
    if (d2) CHECK_EQ(d2.value().server_seq, 101u);
  }
  // MigrateNotify（含 repeated Endpoint）/ KickNotify / ConfigPush（含 map）
  {
    wire::MigrateNotify m;
    m.reason = "UPGRADE";
    m.delay_min_ms = 100;
    m.delay_max_ms = 300;
    m.deadline_ms = 9999;
    m.endpoint_list_version = 7;
    wire::Endpoint ep;
    ep.endpoint_id = "ep";
    ep.host = "::1";
    ep.port = 443;
    ep.transport = wire::TransportType::kQuic;
    ep.weight = 10;
    ep.zone = "z1";
    ep.isp = "telecom";
    m.preferred_endpoints = {ep, ep};
    auto enc = wire::EncodeMigrateNotify(m);
    CHECK_TRUE(static_cast<bool>(enc));
    if (!enc) return;
    auto dec = wire::DecodeMigrateNotify(enc.value());
    CHECK_TRUE(static_cast<bool>(dec));
    if (dec) {
      CHECK_EQ(dec.value().reason, std::string("UPGRADE"));
      CHECK_EQ(dec.value().preferred_endpoints.size(), std::size_t{2});
      if (!dec.value().preferred_endpoints.empty()) {
        CHECK_EQ(static_cast<std::uint32_t>(dec.value().preferred_endpoints[0].transport),
                 static_cast<std::uint32_t>(wire::TransportType::kQuic));
        CHECK_EQ(dec.value().preferred_endpoints[0].isp, std::string("telecom"));
      }
    }

    wire::KickNotify k;
    k.reason = "DUPLICATE_LOGIN";
    k.message = "bye";
    auto ke = wire::EncodeKickNotify(k);
    CHECK_TRUE(static_cast<bool>(ke));
    auto kd = wire::DecodeKickNotify(ke.value());
    CHECK_TRUE(static_cast<bool>(kd));
    if (kd) CHECK_EQ(kd.value().reason, std::string("DUPLICATE_LOGIN"));

    wire::ConfigPush c;
    c.endpoint_list_version = 8;
    c.endpoints = {ep};
    c.heartbeat_interval_sec = 15;
    c.tenant_config["a"] = "1";
    c.tenant_config["b"] = "2";
    auto ce = wire::EncodeConfigPush(c);
    CHECK_TRUE(static_cast<bool>(ce));
    auto cd = wire::DecodeConfigPush(ce.value());
    CHECK_TRUE(static_cast<bool>(cd));
    if (cd) {
      CHECK_EQ(cd.value().endpoint_list_version, 8u);
      CHECK_EQ(cd.value().tenant_config.size(), std::size_t{2});
      if (cd.value().tenant_config.size() == 2)
        CHECK_EQ(cd.value().tenant_config.at("b"), std::string("2"));
    }
  }
  // Ack / Error / PushDeliver
  {
    wire::Ack a;
    a.request_id = "r1";
    a.packet_id = 55;
    a.code = 0;
    a.message = "ok";
    auto ae = wire::EncodeAck(a);
    CHECK_TRUE(static_cast<bool>(ae));
    auto ad = wire::DecodeAck(ae.value());
    CHECK_TRUE(static_cast<bool>(ad));
    if (ad) CHECK_EQ(ad.value().packet_id, 55u);

    wire::Error e;
    e.code = static_cast<std::uint32_t>(wire::ErrorCode::kRateLimited);
    e.message = "slow down";
    e.request_id = "r2";
    e.retryable = true;
    e.retry_after_ms = 1500;
    auto ee = wire::EncodeError(e);
    CHECK_TRUE(static_cast<bool>(ee));
    auto ed = wire::DecodeError(ee.value());
    CHECK_TRUE(static_cast<bool>(ed));
    if (ed) {
      CHECK_EQ(ed.value().code, 4001u);
      CHECK_TRUE(ed.value().retryable);
      CHECK_EQ(ed.value().retry_after_ms, 1500u);
    }

    wire::PushDeliver p;
    p.push_id = "p1";
    p.tenant_id = "chat";
    p.app_id = "ios";
    p.target_peer_id = "peer-2";
    p.seq = 77;
    p.tenant_packet = std::string("\x0a\x02hi", 4);
    p.expire_at_ms = 123456;
    p.flags = wire::kPushFlagAckRequired;
    auto pe = wire::EncodePushDeliver(p);
    CHECK_TRUE(static_cast<bool>(pe));
    auto pd = wire::DecodePushDeliver(pe.value());
    CHECK_TRUE(static_cast<bool>(pd));
    if (pd) {
      CHECK_EQ(pd.value().tenant_packet, std::string("\x0a\x02hi", 4));
      CHECK_EQ(pd.value().flags, 1u);
    }
  }
  // Endpoint 单独编解码与 SignalingHeader 单独编解码
  {
    wire::Endpoint ep;
    ep.endpoint_id = "id";
    ep.host = "h";
    ep.port = 1;
    ep.transport = wire::TransportType::kWss;
    ep.weight = 2;
    ep.region = "r";
    ep.zone = "z";
    ep.isp = "i";
    ep.priority = 3;
    ep.expire_at_ms = 4;
    auto enc = wire::EncodeEndpoint(ep);
    CHECK_TRUE(static_cast<bool>(enc));
    auto dec = wire::DecodeEndpoint(enc.value());
    CHECK_TRUE(static_cast<bool>(dec));
    if (dec) CHECK_EQ(static_cast<std::uint32_t>(dec.value().transport), 3u);

    auto h_enc = wire::EncodeSignalingHeader(GoldenSignalingPacket().header);
    CHECK_TRUE(static_cast<bool>(h_enc));
    auto h_dec = wire::DecodeSignalingHeader(h_enc.value());
    CHECK_TRUE(static_cast<bool>(h_dec));
    if (h_dec) CHECK_EQ(h_dec.value().request_id, std::string("req-1"));
  }
}

// ---------------------------------------------------------------------------
// 未知字段透传 + 枚举保号 + 版本判定
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_wire, unknown_fields_pass_through_roundtrip) {
  const std::string golden = HexToBytes(
      "0a280807100118072204636861742a03696f7332057265712d31382a40015080d095ffbc315a03742d31"
      "120568656c6c6f");
  // 追加一个未来字段：field 99 varint 1234（tag = 99<<3|0 = 0x318 → 变长 98 06）
  std::string extended = golden;
  extended.append("\x98\x06\xd2\x09", 4);
  auto decoded = wire::DecodeSignalingPacket(extended);
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  CHECK_TRUE(!decoded.value().unknown_fields.empty());
  CHECK_EQ(decoded.value().header.request_id, std::string("req-1"));
  auto reencoded = wire::EncodeSignalingPacket(decoded.value());
  CHECK_TRUE(static_cast<bool>(reencoded));
  if (reencoded) CHECK_EQ(reencoded.value(), extended);  // 未知字段原样保留在末尾
}

UVPP_TEST(signaling_wire, unknown_enum_values_are_preserved_and_parsers_check_known) {
  // PacketType 98 未来枚举：解码不拒、原值保留、再编码不变。
  wire::SignalingHeader h;
  h.version = 1;
  h.type = static_cast<wire::PacketType>(98);
  auto enc = wire::EncodeSignalingHeader(h);
  CHECK_TRUE(static_cast<bool>(enc));
  if (!enc) return;
  auto dec = wire::DecodeSignalingHeader(enc.value());
  CHECK_TRUE(static_cast<bool>(dec));
  if (dec) CHECK_EQ(static_cast<std::uint32_t>(dec.value().type), 98u);

  // 枚举保号：数值与任务书 §10.2 冻结表一致。
  CHECK_EQ(static_cast<std::uint32_t>(wire::PacketType::kHandshakeRequest), 1u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::PacketType::kTenantMessage), 7u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::PacketType::kConfigPush), 11u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::PacketType::kAck), 20u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::PacketType::kError), 21u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::ErrorCode::kProtocolVersionUnsupported), 1001u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::ErrorCode::kPeerAuthFailed), 2001u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::ErrorCode::kMessageTooLarge), 3003u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::ErrorCode::kRateLimited), 4001u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::ErrorCode::kInternalError), 5000u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::TransportType::kTlsTcp), 1u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::TransportType::kQuic), 2u);
  CHECK_EQ(static_cast<std::uint32_t>(wire::TransportType::kWss), 3u);

  wire::PacketType pt = wire::PacketType::kUnspecified;
  CHECK_TRUE(wire::ParsePacketType(7, &pt));
  CHECK_EQ(static_cast<std::uint32_t>(pt), 7u);
  CHECK_TRUE(!wire::ParsePacketType(98, &pt));
  wire::TransportType tt = wire::TransportType::kUnspecified;
  CHECK_TRUE(wire::ParseTransportType(2, &tt));
  CHECK_TRUE(!wire::ParseTransportType(9, &tt));
  wire::ErrorCode ec = wire::ErrorCode::kUnspecified;
  CHECK_TRUE(wire::ParseErrorCode(3003, &ec));
  CHECK_TRUE(!wire::ParseErrorCode(1, &ec));
}

UVPP_TEST(signaling_wire, packet_version_check_rejects_non_v1_or_non_protobuf) {
  wire::SignalingHeader h;
  h.version = wire::kProtocolVersion;
  h.payload_encoding = wire::kPayloadProtobuf;
  CHECK_EQ(wire::CheckPacketVersion(h), 0u);

  h.version = 2;
  CHECK_EQ(wire::CheckPacketVersion(h),
           static_cast<std::uint32_t>(wire::ErrorCode::kProtocolVersionUnsupported));

  h.version = wire::kProtocolVersion;
  h.payload_encoding = wire::kPayloadJson;
  CHECK_EQ(wire::CheckPacketVersion(h),
           static_cast<std::uint32_t>(wire::ErrorCode::kProtocolVersionUnsupported));
}

// ---------------------------------------------------------------------------
// 分帧
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_wire, tcp_frame_prefix_is_4byte_big_endian) {
  const std::string body = "abc";
  auto framed = wire::EncodeTcpFrame(body);
  CHECK_TRUE(static_cast<bool>(framed));
  if (!framed) return;
  CHECK_EQ(framed.value().size(), std::size_t{7});
  CHECK_EQ(static_cast<std::uint8_t>(framed.value()[0]), 0u);
  CHECK_EQ(static_cast<std::uint8_t>(framed.value()[1]), 0u);
  CHECK_EQ(static_cast<std::uint8_t>(framed.value()[2]), 0u);
  CHECK_EQ(static_cast<std::uint8_t>(framed.value()[3]), 3u);
  CHECK_EQ(framed.value().substr(4), body);
  CHECK_EQ(wire::EncodeTcpFrame("").error(), UV_EINVAL);

  auto framed_packet = wire::EncodeFramedPacket(wire::TransportType::kTlsTcp, GoldenSignalingPacket());
  CHECK_TRUE(static_cast<bool>(framed_packet));
  if (framed_packet) {
    const std::string raw = wire::EncodeSignalingPacket(GoldenSignalingPacket()).value();
    CHECK_EQ(framed_packet.value().size(), raw.size() + 4);
    CHECK_EQ(framed_packet.value().substr(4), raw);
  }
}

UVPP_TEST(signaling_wire, tcp_decoder_handles_half_and_sticky_packets) {
  const std::string raw = wire::EncodeSignalingPacket(GoldenSignalingPacket()).value();
  auto f1 = wire::EncodeTcpFrame(raw);
  auto f2 = wire::EncodeTcpFrame(std::string("second"));
  CHECK_TRUE(static_cast<bool>(f1) && static_cast<bool>(f2));
  if (!f1 || !f2) return;
  const std::string stream = f1.value() + f2.value();

  // 粘包：一次喂两帧，Next 两次按顺序拿到。
  wire::FrameDecoder dec(wire::TransportType::kTlsTcp);
  CHECK_TRUE(static_cast<bool>(dec.Append(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(stream.data()), stream.size()))));
  auto n1 = dec.Next();
  CHECK_TRUE(static_cast<bool>(n1) && n1.value().has_value());
  if (n1 && n1.value()) CHECK_EQ(n1.value().value(), raw);
  auto n2 = dec.Next();
  CHECK_TRUE(static_cast<bool>(n2) && n2.value().has_value());
  if (n2 && n2.value()) CHECK_EQ(n2.value().value(), std::string("second"));
  auto n3 = dec.Next();
  CHECK_TRUE(static_cast<bool>(n3) && !n3.value().has_value());

  // 半包：逐字节喂入，最后一字节才出帧。
  wire::FrameDecoder half(wire::TransportType::kTlsTcp);
  std::optional<std::string> got;
  for (std::size_t i = 0; i < f1.value().size(); ++i) {
    auto one = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(f1.value().data() + i), 1);
    CHECK_TRUE(static_cast<bool>(half.Append(one)));
    auto next = half.Next();
    CHECK_TRUE(static_cast<bool>(next));
    if (next && next.value()) got = next.value();
    if (i + 1 < f1.value().size()) CHECK_TRUE(!got.has_value());
  }
  CHECK_TRUE(got.has_value());
  if (got) CHECK_EQ(got.value(), raw);
  CHECK_EQ(half.buffered_bytes(), std::size_t{0});

  // 头部 2 字节先到、其余后到。
  wire::FrameDecoder split(wire::TransportType::kTlsTcp);
  CHECK_TRUE(static_cast<bool>(split.Append(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(f1.value().data()), 2))));
  auto none = split.Next();
  CHECK_TRUE(static_cast<bool>(none) && !none.value().has_value());
  CHECK_TRUE(static_cast<bool>(split.Append(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(f1.value().data() + 2), f1.value().size() - 2))));
  auto done = split.Next();
  CHECK_TRUE(static_cast<bool>(done) && done.value().has_value());
  if (done && done.value()) CHECK_EQ(done.value().value(), raw);
}

UVPP_TEST(signaling_wire, tcp_decoder_rejects_illegal_length_and_oversize) {
  // 长度 0：非法长度，粘性错误，必须 Reset 才能继续。
  {
    wire::FrameDecoder dec(wire::TransportType::kTlsTcp);
    const std::string bad("\x00\x00\x00\x00", 4);
    CHECK_TRUE(static_cast<bool>(dec.Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))));
    auto next = dec.Next();
    CHECK_TRUE(!next);
    CHECK_EQ(next.error(), UV_EPROTO);
    CHECK_TRUE(dec.failed());
    auto again = dec.Append(std::span<const std::uint8_t>());
    CHECK_TRUE(!again);
    dec.Reset();
    CHECK_TRUE(!dec.failed());
  }
  // 长度 > 1 MiB：只给 4 字节前缀就要报错（不能等数据凑齐再拒）。
  {
    wire::FrameDecoder dec(wire::TransportType::kTlsTcp);
    const std::string bad("\x00\x10\x00\x01", 4);  // 0x100001 = 1048577
    CHECK_TRUE(static_cast<bool>(dec.Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))));
    auto next = dec.Next();
    CHECK_TRUE(!next);
    CHECK_EQ(next.error(), UV_EMSGSIZE);
    CHECK_TRUE(dec.failed());
  }
  // 自定义上限：超过 max_frame_bytes 同样拒。
  {
    wire::FrameDecoder dec(wire::TransportType::kTlsTcp, 8);
    const std::string bad("\x00\x00\x00\x09", 4);
    CHECK_TRUE(static_cast<bool>(dec.Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))));
    CHECK_EQ(dec.Next().error(), UV_EMSGSIZE);
  }
}

UVPP_TEST(signaling_wire, wss_and_quic_frames_are_one_packet_no_prefix) {
  const std::string raw = wire::EncodeSignalingPacket(GoldenSignalingPacket()).value();
  auto wss = wire::EncodeFramedPacket(wire::TransportType::kWss, GoldenSignalingPacket());
  auto quic = wire::EncodeFramedPacket(wire::TransportType::kQuic, GoldenSignalingPacket());
  CHECK_TRUE(static_cast<bool>(wss) && static_cast<bool>(quic));
  if (wss) CHECK_EQ(wss.value(), raw);
  if (quic) CHECK_EQ(quic.value(), raw);

  auto dw = wire::DecodeWssFrame(raw);
  CHECK_TRUE(static_cast<bool>(dw));
  if (dw) CHECK_EQ(dw.value().header.request_id, std::string("req-1"));
  auto dq = wire::DecodeQuicStreamFrame(raw);
  CHECK_TRUE(static_cast<bool>(dq));
  if (dq) CHECK_EQ(dq.value().payload, std::string("hello"));

  CHECK_EQ(wire::DecodeWssFrame("").error(), UV_EPROTO);
  CHECK_EQ(wire::DecodeQuicStreamFrame("").error(), UV_EPROTO);
  const std::string huge(wire::kMaxFrameBytes + 1, 'x');
  CHECK_EQ(wire::DecodeWssFrame(huge).error(), UV_EMSGSIZE);
  CHECK_EQ(wire::DecodeQuicStreamFrame(huge).error(), UV_EMSGSIZE);
  CHECK_EQ(wire::EncodeFramedPacket(wire::TransportType::kUnspecified,
                                    GoldenSignalingPacket()).error(),
           UV_EINVAL);

  // FrameDecoder 的 WSS/QUIC 模式：一次 Append = 一整帧；空帧/超限立即报错。
  wire::FrameDecoder dec(wire::TransportType::kWss);
  CHECK_TRUE(static_cast<bool>(dec.Append(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(raw.data()), raw.size()))));
  auto next = dec.Next();
  CHECK_TRUE(static_cast<bool>(next) && next.value().has_value());
  if (next && next.value()) CHECK_EQ(next.value().value(), raw);
  auto empty = dec.Next();
  CHECK_TRUE(static_cast<bool>(empty) && !empty.value().has_value());
  CHECK_EQ(dec.Append(std::span<const std::uint8_t>()).error(), UV_EPROTO);
  CHECK_TRUE(dec.failed());

  wire::FrameDecoder qdec(wire::TransportType::kQuic);
  CHECK_EQ(qdec.Append(std::span<const std::uint8_t>(
                           reinterpret_cast<const std::uint8_t*>(huge.data()),
                           huge.size()))
               .error(),
           UV_EMSGSIZE);
}

// ---------------------------------------------------------------------------
// 上限与畸形输入
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_wire, frame_limit_is_1mib) {
  // 解码：> 1 MiB 的输入在解析前直接拒。
  const std::string over(wire::kMaxFrameBytes + 1, '\0');
  CHECK_EQ(wire::DecodeSignalingPacket(over).error(), UV_EMSGSIZE);
  CHECK_EQ(wire::DecodeTenantPacket(over).error(), UV_EMSGSIZE);

  // 编码：payload 顶到超过 1 MiB 总量即拒。
  wire::SignalingPacket p = GoldenSignalingPacket();
  p.payload.assign(wire::kMaxFrameBytes, 'x');
  CHECK_EQ(wire::EncodeSignalingPacket(p).error(), UV_EMSGSIZE);
  CHECK_EQ(wire::EncodeSignalingPacketFrame(p).error(), UV_EMSGSIZE);
  CHECK_EQ(wire::EncodeFramedPacket(wire::TransportType::kTlsTcp, p).error(), UV_EMSGSIZE);
  CHECK_EQ(wire::EncodeTcpFrame(std::string(wire::kMaxFrameBytes + 1, 'x')).error(),
           UV_EMSGSIZE);

  // 合法边界：payload 刚好使整帧 ≤ 1 MiB 能编能解（bytes 字段不受 64 KiB 字符串上限约束）。
  wire::SignalingPacket ok;
  ok.header.version = 1;
  ok.header.type = wire::PacketType::kTenantMessage;
  ok.payload.assign(300000, 'y');
  auto enc = wire::EncodeSignalingPacket(ok);
  CHECK_TRUE(static_cast<bool>(enc));
  if (enc) {
    CHECK_TRUE(enc.value().size() <= wire::kMaxFrameBytes);
    auto dec = wire::DecodeSignalingPacket(enc.value());
    CHECK_TRUE(static_cast<bool>(dec));
    if (dec) CHECK_EQ(dec.value().payload.size(), std::size_t{300000});
  }
}

UVPP_TEST(signaling_wire, string_repeated_and_map_limits_are_enforced) {
  // string 字段 64 KiB 边界：65536 允许，65537 拒。
  wire::KickNotify k;
  k.reason.assign(wire::kMaxStringBytes, 'a');
  auto ok = wire::EncodeKickNotify(k);
  CHECK_TRUE(static_cast<bool>(ok));
  if (ok) {
    auto dec = wire::DecodeKickNotify(ok.value());
    CHECK_TRUE(static_cast<bool>(dec));
    if (dec) CHECK_EQ(dec.value().reason.size(), wire::kMaxStringBytes);
  }
  k.reason.assign(wire::kMaxStringBytes + 1, 'a');
  CHECK_EQ(wire::EncodeKickNotify(k).error(), UV_EMSGSIZE);

  // 解码侧同样拒：手工拼一个 len=65537 的 string 字段（field 2 of KickNotify）。
  // tag=0x12, varint len = 65537 = 0x10001 → 81 80 04。
  std::string bad_wire;
  bad_wire.push_back('\x12');
  bad_wire.append("\x81\x80\x04", 3);
  bad_wire.append(wire::kMaxStringBytes + 1, 'a');
  CHECK_EQ(wire::DecodeKickNotify(bad_wire).error(), UV_EMSGSIZE);

  // repeated 上限 4096。
  wire::HandshakeRequest h;
  h.supported_compressions.assign(wire::kMaxRepeatedItems + 1, "gzip");
  CHECK_EQ(wire::EncodeHandshakeRequest(h).error(), UV_EMSGSIZE);
  h.supported_compressions.assign(wire::kMaxRepeatedItems, "gzip");
  auto h_ok = wire::EncodeHandshakeRequest(h);
  CHECK_TRUE(static_cast<bool>(h_ok));

  // map 上限 256。
  wire::RegisterRequest r;
  for (std::size_t i = 0; i <= wire::kMaxMapEntries; ++i) {
    r.ext["k" + std::to_string(i)] = "v";
  }
  CHECK_EQ(wire::EncodeRegisterRequest(r).error(), UV_EMSGSIZE);
  r.ext.erase(r.ext.begin());  // 256 项
  auto r_ok = wire::EncodeRegisterRequest(r);
  CHECK_TRUE(static_cast<bool>(r_ok));
  if (r_ok) {
    auto dec = wire::DecodeRegisterRequest(r_ok.value());
    CHECK_TRUE(static_cast<bool>(dec));
    if (dec) CHECK_EQ(dec.value().ext.size(), wire::kMaxMapEntries);
  }
}

UVPP_TEST(signaling_wire, malformed_wire_is_rejected) {
  // 截断的 varint（packet_id=1 的 tag 后只有续延字节）。
  CHECK_EQ(wire::DecodeSignalingHeader(std::string("\x08\x80", 2)).error(), UV_EPROTO);
  // 字段号 0（tag=0）。
  CHECK_EQ(wire::DecodeSignalingHeader(std::string("\x00", 1)).error(), UV_EPROTO);
  // wire type 3（group，不支持）。
  CHECK_EQ(wire::DecodeSignalingHeader(std::string("\x0b", 1)).error(), UV_EPROTO);
  // wire type 6/7 非法。
  CHECK_EQ(wire::DecodeSignalingHeader(std::string("\x0e", 1)).error(), UV_EPROTO);
  // length-delimited 长度超过剩余字节（截断）。
  CHECK_EQ(wire::DecodeKickNotify(std::string("\x0a\x05he", 4)).error(), UV_EPROTO);
  // 嵌套子消息截断。
  CHECK_EQ(wire::DecodeSignalingPacket(std::string("\x0a\x10\x08", 3)).error(), UV_EPROTO);
  // 10 字节溢出 varint（>64 位）——tag 字段。
  const std::string overflow("\xff\xff\xff\xff\xff\xff\xff\xff\xff\x02", 10);
  CHECK_EQ(wire::DecodeSignalingHeader(overflow).error(), UV_EPROTO);
  // uint32 字段写入 > UINT32_MAX → UV_EPROTO。
  CHECK_EQ(wire::DecodeSignalingHeader(std::string("\x10\x80\x80\x80\x80\x10", 6)).error(),
           UV_EPROTO);
  // 已知字段但线类型不匹配（field 2 of KickNotify 是 string 却给 varint）：按未知字段跳过并保留，
  // 不破坏解码。
  auto decoded = wire::DecodeKickNotify(std::string("\x10\x07", 2));
  CHECK_TRUE(static_cast<bool>(decoded));
  if (decoded) {
    CHECK_TRUE(decoded.value().message.empty());
    CHECK_TRUE(!decoded.value().unknown_fields.empty());
  }
  // fixed32 / fixed64 未知字段可跳过。
  auto with_fixed = wire::DecodeKickNotify(std::string("\x15\x01\x02\x03\x04\x19\x01\x02\x03\x04\x05\x06\x07\x08", 14));
  CHECK_TRUE(static_cast<bool>(with_fixed));
  // 空输入合法：所有字段为默认值（proto3 语义），但版本判定会拒（version=0）。
  auto empty = wire::DecodeSignalingPacket("");
  CHECK_TRUE(static_cast<bool>(empty));
  if (empty)
    CHECK_EQ(wire::CheckPacketVersion(empty.value().header),
             static_cast<std::uint32_t>(wire::ErrorCode::kProtocolVersionUnsupported));
}
