// v5.40.0: PCP FILTER 选项（RFC 6887 §13.3）线格式 + 受控 `Pcp::MapFiltered`。
//
// 覆盖：
//   1. 编码：单条 FILTER 24 字节布局（code=3 | reserved | len=20 | reserved |
//      prefix_len | port | 128-bit 地址），IPv6 前缀与 IPv4-mapped 两种地址，
//      多条叠加（"清空 + 新过滤"= prefix_length 0 在前），以及输入校验
//      （IPv4 前缀必须 96..128、IPv6 0..128、prefix 0 时端口必须 0、lifetime 0 拒绝）；
//   2. 解码：`PcpDecodeMapFilters` 跳过其它选项、按序返回 FILTER；截断/长度非 4 倍数/
//      FILTER 长度不是 20/非 MAP 报文一律 nullopt；`PcpDecodeMap` 容忍应答尾部回显的选项；
//   3. 策略门：默认 `allow_filter=false` → `UV_EACCES` 且一个包都不发；打开后空列表、
//      lifetime 0、internal_port 0、非法 FILTER 都 `UV_EINVAL` 且不发包；
//   4. 回环假网关：`MapFiltered` 发出的就是 84 字节带 FILTER 的 MAP 请求，网关回显该
//      选项的应答仍被 `PcpDecodeMap` 接受；结果码 13 EXCESSIVE_REMOTE_PEERS → `UV_ENOSPC`。
//
// 全部跑在回环假网关上（真实网关对 FILTER 的支持情况 BLOCKED，见 PLAN §26）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Udp;
using uvpp::nat::MappingRequest;
using uvpp::nat::Pcp;
using uvpp::nat::PcpFilter;
using uvpp::nat::PcpOptions;
using uvpp::nat::Protocol;
using uvpp::nat::Mapping;
using uvpp::Task;
using uvpp::nat::pcp_peer_policy;

std::string NonceOf(std::uint8_t seed) {
  std::string nonce(12, '\0');
  for (std::size_t i = 0; i < nonce.size(); ++i) {
    nonce[i] = static_cast<char>(seed + i);
  }
  return nonce;
}

MappingRequest MapRequest(std::uint16_t internal_port = 51820) {
  MappingRequest request;
  request.protocol = Protocol::kUdp;
  request.internal_port = internal_port;
  request.suggested_external_port = 40000;
  request.lifetime_seconds = 3600;
  return request;
}

/// A 84-byte MAP reply: |request_wire|'s first 60 bytes with R set and the
/// external address filled in, plus whatever options |request_wire| carried.
/// `result` != 0 builds an error reply (no external address, options echoed as-is).
std::string MakeMapReply(const std::string& request_wire, std::uint16_t external_port,
                         std::uint8_t result = 0) {
  std::string reply = request_wire;
  reply[1] = static_cast<char>(static_cast<std::uint8_t>(reply[1]) | 0x80);
  reply[3] = static_cast<char>(result);
  if (result == 0) {
    // 198.51.100.40 as an IPv4-mapped IPv6 field.
    const std::string external = std::string("\0\0\0\0\0\0\0\0\0\0\xff\xff\xc6\x33\x64\x28", 16);
    reply.replace(44, 16, external);
    reply[42] = static_cast<char>((external_port >> 8) & 0xFF);
    reply[43] = static_cast<char>(external_port & 0xFF);
  }
  return reply;
}

Endpoint FilterRemoteV4(const char* text) { return Endpoint::FromString(text, 0); }

}  // namespace

UVPP_TEST(nat_pcp_filter, filter_codec_layout_and_rules) {
  const Endpoint client = Endpoint::LoopbackIpv4(51820);
  const std::string nonce = NonceOf(0x31);
  const MappingRequest request = MapRequest();

  // IPv6 /64 filter on one port.
  PcpFilter v6;
  v6.remote = Endpoint::FromString("[2001:db8:1:2::5]:3478", 0);
  CHECK_TRUE(v6.remote.valid());
  v6.prefix_length = 64;
  v6.remote_port = 3478;
  CHECK_TRUE(uvpp::nat::PcpFilterValid(v6));

  const std::string base = uvpp::nat::PcpEncodeMap(request, nonce, client);
  CHECK_EQ(base.size(), 60u);
  const std::string single = uvpp::nat::PcpEncodeMapFiltered(request, nonce, client, {v6});
  CHECK_EQ(single.size(), 84u);
  CHECK_TRUE(single.compare(0, 60, base) == 0);
  const auto* b = reinterpret_cast<const unsigned char*>(single.data()) + 60;
  CHECK_EQ(static_cast<unsigned>(b[0]), 3u);       // option code FILTER
  CHECK_EQ(static_cast<unsigned>(b[1]), 0u);       // reserved
  CHECK_EQ(static_cast<unsigned>(b[2]), 0u);       // option length = 20, big endian
  CHECK_EQ(static_cast<unsigned>(b[3]), 20u);
  CHECK_EQ(static_cast<unsigned>(b[4]), 0u);       // reserved
  CHECK_EQ(static_cast<unsigned>(b[5]), 64u);      // prefix length
  CHECK_EQ(static_cast<unsigned>(b[6]), 0x0Du);    // port 3478 = 0x0D96
  CHECK_EQ(static_cast<unsigned>(b[7]), 0x96u);
  const unsigned char expect_v6[16] = {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01, 0x00, 0x02,
                                       0,    0,    0,    0,    0,    0,    0,    5};
  for (std::size_t i = 0; i < 16; ++i) {
    CHECK_EQ(static_cast<unsigned>(b[8 + i]), static_cast<unsigned>(expect_v6[i]));
  }

  // Decode round trip: address/port/prefix all come back.
  auto decoded = uvpp::nat::PcpDecodeMapFilters(single);
  CHECK_TRUE(decoded.has_value());
  if (decoded.has_value()) {
    CHECK_EQ(decoded->size(), 1u);
    CHECK_EQ(static_cast<unsigned>((*decoded)[0].prefix_length), 64u);
    CHECK_EQ((*decoded)[0].remote_port, 3478u);
    CHECK_TRUE((*decoded)[0].remote.valid());
    CHECK_EQ((*decoded)[0].remote.family(), AF_INET6);
    CHECK_EQ((*decoded)[0].remote.port(), 3478u);
    CHECK_TRUE((*decoded)[0].remote.ToString().find("2001:db8:1:2::5") != std::string::npos);
    CHECK_TRUE((*decoded)[0].remote.ToString().find("3478") != std::string::npos);
  }

  // IPv4 filter: on the wire it is the IPv4-mapped address, prefix length is 96 + n.
  PcpFilter v4;
  v4.remote = FilterRemoteV4("203.0.113.7:3478");
  v4.prefix_length = 128;
  v4.remote_port = 3478;
  CHECK_TRUE(uvpp::nat::PcpFilterValid(v4));
  const std::string v4_wire = uvpp::nat::PcpEncodeFilter(v4);
  CHECK_EQ(v4_wire.size(), 24u);
  if (v4_wire.size() == 24) {
    const unsigned char expect_v4[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 203, 0, 113, 7};
    for (std::size_t i = 0; i < 16; ++i) {
      CHECK_EQ(static_cast<unsigned>(static_cast<unsigned char>(v4_wire[8 + i])),
               static_cast<unsigned>(expect_v4[i]));
    }
    CHECK_EQ(static_cast<unsigned>(static_cast<unsigned char>(v4_wire[5])), 128u);
  }

  // Reject per RFC §13.3: IPv4 only 96..128, IPv6 at most 128, prefix 0 needs port 0.
  PcpFilter bad_v4 = v4;
  bad_v4.prefix_length = 24;  // a "/24" typed the IPv6 way: the wire value would be 120
  CHECK_FALSE(uvpp::nat::PcpFilterValid(bad_v4));
  CHECK_TRUE(uvpp::nat::PcpEncodeFilter(bad_v4).empty());

  PcpFilter bad_v6 = v6;
  bad_v6.prefix_length = 129;
  CHECK_FALSE(uvpp::nat::PcpFilterValid(bad_v6));

  PcpFilter no_addr;
  no_addr.prefix_length = 64;
  CHECK_FALSE(uvpp::nat::PcpFilterValid(no_addr));  // remote invalid

  PcpFilter clear;
  clear.prefix_length = 0;
  clear.remote_port = 0;
  CHECK_TRUE(uvpp::nat::PcpFilterValid(clear));
  const std::string clear_wire = uvpp::nat::PcpEncodeFilter(clear);
  CHECK_EQ(clear_wire.size(), 24u);
  for (std::size_t i = 4; i < 24; ++i) {
    CHECK_EQ(static_cast<unsigned>(static_cast<unsigned char>(clear_wire[i])), 0u);
  }
  PcpFilter clear_with_port = clear;
  clear_with_port.remote_port = 3478;
  CHECK_FALSE(uvpp::nat::PcpFilterValid(clear_with_port));

  // Multiple filters: clear-then-set is `{prefix 0, new}`, in that wire order.
  const std::string two = uvpp::nat::PcpEncodeMapFiltered(request, nonce, client, {clear, v6});
  CHECK_EQ(two.size(), 108u);
  auto two_decoded = uvpp::nat::PcpDecodeMapFilters(two);
  CHECK_TRUE(two_decoded.has_value());
  if (two_decoded.has_value()) {
    CHECK_EQ(two_decoded->size(), 2u);
    CHECK_EQ(static_cast<unsigned>((*two_decoded)[0].prefix_length), 0u);
    CHECK_EQ((*two_decoded)[0].remote_port, 0u);
    CHECK_FALSE((*two_decoded)[0].remote.valid());
    CHECK_EQ(static_cast<unsigned>((*two_decoded)[1].prefix_length), 64u);
    CHECK_EQ((*two_decoded)[1].remote_port, 3478u);
  }

  // Map-level refusals.
  MappingRequest delete_request = request;
  delete_request.lifetime_seconds = 0;
  CHECK_TRUE(uvpp::nat::PcpEncodeMapFiltered(delete_request, nonce, client, {v6}).empty());
  CHECK_TRUE(uvpp::nat::PcpEncodeMapFiltered(request, "short", client, {v6}).empty());
  CHECK_TRUE(uvpp::nat::PcpEncodeMapFiltered(request, nonce, client, {bad_v4}).empty());
  // No filters at all is just the bare 60-byte MAP request.
  CHECK_EQ(uvpp::nat::PcpEncodeMapFiltered(request, nonce, client, {}), base);
}

UVPP_TEST(nat_pcp_filter, filter_option_parsing_robustness) {
  const Endpoint client = Endpoint::LoopbackIpv4(51820);
  const std::string nonce = NonceOf(0x42);
  const MappingRequest request = MapRequest();
  PcpFilter filter;
  filter.remote = Endpoint::FromString("203.0.113.7:3478", 0);
  filter.prefix_length = 128;
  filter.remote_port = 3478;
  const std::string wire = uvpp::nat::PcpEncodeMapFiltered(request, nonce, client, {filter});
  CHECK_EQ(wire.size(), 84u);

  // An unknown option ahead of the FILTER (THIRD_PARTY, code 1, length 16) is skipped.
  std::string mixed = uvpp::nat::PcpEncodeMap(request, nonce, client);
  mixed.push_back(1);
  mixed.push_back(0);
  mixed.push_back(0);
  mixed.push_back(16);
  mixed.append(16, '\x7F');
  mixed.append(wire.substr(60));
  auto decoded = uvpp::nat::PcpDecodeMapFilters(mixed);
  CHECK_TRUE(decoded.has_value());
  if (decoded.has_value()) {
    CHECK_EQ(decoded->size(), 1u);
    CHECK_EQ((*decoded)[0].remote_port, 3478u);
    CHECK_EQ((*decoded)[0].remote.ToString(), std::string("203.0.113.7:3478"));
  }

  // Not a MAP message / too short.
  CHECK_FALSE(uvpp::nat::PcpDecodeMapFilters(wire.substr(0, 59)).has_value());
  std::string announce(24, '\0');
  announce[0] = 2;
  CHECK_FALSE(uvpp::nat::PcpDecodeMapFilters(announce).has_value());

  // Truncated TLV header, non-multiple-of-4 length, overrun, wrong FILTER length.
  std::string truncated = wire.substr(0, 63);
  CHECK_FALSE(uvpp::nat::PcpDecodeMapFilters(truncated).has_value());
  std::string bad_len = wire;
  bad_len[63] = 18;  // option length 18 (% 4 != 0)
  CHECK_FALSE(uvpp::nat::PcpDecodeMapFilters(bad_len).has_value());
  std::string overrun = wire.substr(0, 80);  // declares 20, only 16 present
  CHECK_FALSE(uvpp::nat::PcpDecodeMapFilters(overrun).has_value());
  std::string wrong_filter = uvpp::nat::PcpEncodeMap(request, nonce, client);
  wrong_filter.push_back(3);
  wrong_filter.push_back(0);
  wrong_filter.push_back(0);
  wrong_filter.push_back(16);
  wrong_filter.append(16, '\0');
  CHECK_FALSE(uvpp::nat::PcpDecodeMapFilters(wrong_filter).has_value());

  // A reply echoing the FILTER option still parses as a MAP reply.
  const std::string reply = MakeMapReply(wire, 40000);
  CHECK_EQ(reply.size(), 84u);
  auto map_reply = uvpp::nat::PcpDecodeMap(nonce, client, reply);
  CHECK_TRUE(map_reply.has_value());
  if (map_reply.has_value()) {
    CHECK_EQ(map_reply->result, 0);
    CHECK_EQ(map_reply->external_port, 40000u);
    CHECK_EQ(map_reply->external_address.ToString(), std::string("198.51.100.40:40000"));
  }
  auto echoed = uvpp::nat::PcpDecodeMapFilters(reply);
  CHECK_TRUE(echoed.has_value());
  if (echoed.has_value()) {
    CHECK_EQ(echoed->size(), 1u);
    CHECK_EQ((*echoed)[0].remote_port, 3478u);
  }
  // A FILTER option is only valid on MAP: an echoed option on a non-MAP opcode is ignored.
  std::string wrong_opcode = reply;
  wrong_opcode[1] = static_cast<char>(0x82);  // R=1, opcode 2 (PEER)
  CHECK_FALSE(uvpp::nat::PcpDecodeMapFilters(wrong_opcode).has_value());
}

UVPP_TEST(nat_pcp_filter, pcp_map_filtered_policy_and_gateway) {
  uvpp_test::Guarded<std::string> last_wire;
  std::atomic<int> datagrams{0};
  uvpp_test::Cell<int> status{-9999};
  uvpp_test::Guarded<Mapping> mapped;
  uvpp_test::Cell<int> step_denied{0};
  uvpp_test::Cell<int> step_invalid{0};
  uvpp_test::Cell<int> step_excess{0};

  LoopThread thread("uvpp.nat_pcp_filter");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<Udp> gateway;
  thread.RunInLoopSync([&]() {
    int rc = 0;
    gateway = Udp::Create(thread.loop(), &rc);
    CHECK_TRUE(gateway != nullptr);
    if (gateway) {
      CHECK_EQ(gateway->Bind(Endpoint::LoopbackIpv4(0)), 0);
    }
  });
  CHECK_TRUE(gateway != nullptr);
  std::weak_ptr<Udp> weak_gateway = gateway;
  uvpp_test::Guarded<std::string>* wire_slot = &last_wire;
  std::atomic<int>* count_slot = &datagrams;
  CHECK_EQ(gateway->RecvStart([weak_gateway, wire_slot, count_slot](int cb_status,
                                                                    const Endpoint& from,
                                                                    std::string_view data) {
    if (cb_status != 0) {
      return;
    }
    auto gw = weak_gateway.lock();
    if (!gw) {
      return;
    }
    count_slot->fetch_add(1, std::memory_order_acq_rel);
    const std::string request(data);
    wire_slot->with([&](std::string& slot) { slot = request; });
    if (request.size() < 60) {
      return;
    }
    const auto* b = reinterpret_cast<const unsigned char*>(request.data());
    if (b[0] != 2 || (b[1] & 0x7F) != 1) {
      return;
    }
    // internal_port at offset 40..41: 55555 makes the gateway answer result 13.
    const std::uint16_t internal_port =
        static_cast<std::uint16_t>((static_cast<unsigned>(b[40]) << 8) | b[41]);
    const std::string reply =
        MakeMapReply(request, 40000, internal_port == 55555 ? 13 : 0);
    (void)gw->TrySend(from, reply);
  }), 0);

  // MakeMapReply only touched the first 60 bytes (R/result/address/port); the options
  // stay echoed exactly as the client sent them.
  std::shared_ptr<Pcp> client;
  PcpOptions options;
  options.gateway = gateway->Local();
  options.initial_timeout = 20ms;
  options.attempts = 2;
  thread.RunInLoopSync([&]() {
    auto created = Pcp::Create(thread.loop(), options);
    CHECK_TRUE(created.has_value());
    if (created) {
      client = *created;
    }
  });
  CHECK_TRUE(client != nullptr);

  PcpFilter filter;
  filter.remote = Endpoint::FromString("203.0.113.7:3478", 0);
  filter.prefix_length = 128;
  filter.remote_port = 3478;
  PcpFilter bad_filter = filter;
  bad_filter.prefix_length = 24;
  MappingRequest excess_request = MapRequest(55555);

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Pcp> pcp, PcpFilter ok, PcpFilter bad,
                              MappingRequest excess_request, uvpp_test::Cell<int>* st,
                              uvpp_test::Cell<int>* denied, uvpp_test::Cell<int>* invalid,
                              uvpp_test::Cell<int>* excess, uvpp_test::Guarded<Mapping>* out)
               -> Task<void> {
      // 1. Policy off by default: refused before a single packet is sent.
      MappingRequest request = MapRequest();
      auto blocked = co_await pcp->MapFiltered(request, {ok});
      *denied = blocked ? 0 : blocked.error();

      pcp_peer_policy policy;
      policy.allow_filter = true;
      pcp->SetPeerPolicy(policy);

      // 2. Input validation after the policy gate: all EINVAL, still nothing sent.
      auto empty = co_await pcp->MapFiltered(request, {});
      auto bad_one = co_await pcp->MapFiltered(request, {bad});
      MappingRequest del = request;
      del.lifetime_seconds = 0;
      auto del_one = co_await pcp->MapFiltered(del, {ok});
      MappingRequest zero_port = request;
      zero_port.internal_port = 0;
      auto zero = co_await pcp->MapFiltered(zero_port, {ok});
      if (!empty && !bad_one && !del_one && !zero) {
        if (empty.error() == UV_EINVAL && bad_one.error() == UV_EINVAL &&
            del_one.error() == UV_EINVAL && zero.error() == UV_EINVAL) {
          *invalid = 1;
        } else {
          *invalid = -1;
        }
      }

      // 3. Valid filtered map: gateway sees the FILTER option, reply is accepted.
      auto ok_map = co_await pcp->MapFiltered(request, {ok});
      if (!ok_map) {
        *st = ok_map.error();
        co_return;
      }
      out->with([&](Mapping& slot) { slot = *ok_map; });

      // 4. Result code 13 (EXCESSIVE_REMOTE_PEERS) surfaces as UV_ENOSPC.
      auto too_many = co_await pcp->MapFiltered(excess_request, {ok});
      *excess = too_many ? 0 : too_many.error();
      *st = 0;
    }(client, filter, bad_filter, excess_request, &status, &step_denied, &step_invalid,
      &step_excess, &mapped));
  });

  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -9999; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(step_denied.get(), static_cast<int>(UV_EACCES));
  CHECK_EQ(step_invalid.get(), 1);
  CHECK_EQ(step_excess.get(), static_cast<int>(UV_ENOSPC));
  // 1 + 4 refused calls sent nothing; the two that reached the gateway did.
  CHECK_EQ(datagrams.load(std::memory_order_acquire), 2);

  const Mapping lease = mapped.with([](const Mapping& v) { return v; });
  CHECK_EQ(lease.external_port, 40000u);
  CHECK_EQ(lease.internal_port, 51820u);
  CHECK_TRUE(lease.external_address.valid());
  CHECK_EQ(lease.external_address.ToString(), std::string("198.51.100.40:40000"));

  const std::string observed = last_wire.with([](const std::string& v) { return v; });
  CHECK_EQ(observed.size(), 84u);
  auto observed_filters = uvpp::nat::PcpDecodeMapFilters(observed);
  CHECK_TRUE(observed_filters.has_value());
  if (observed_filters.has_value()) {
    CHECK_EQ(observed_filters->size(), 1u);
    CHECK_EQ((*observed_filters)[0].remote_port, 3478u);
    CHECK_EQ((*observed_filters)[0].remote.ToString(), std::string("203.0.113.7:3478"));
  }
  gateway->RecvStop();
}