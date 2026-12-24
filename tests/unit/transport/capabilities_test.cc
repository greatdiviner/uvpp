// v3.68: transport capability bitmap encoding and negotiation.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <chrono>
#include <memory>
#include <string>

#include <uvpp/mock_stream.h>
#include <uvpp/tlv.h>
#include <uvpp/uvpp.h>

#include "../../test_framework.h"
#include "../../test_support.h"

#if defined(UVPP_HAS_TRANSPORT_NEGOTIATE) && UVPP_HAS_TRANSPORT_NEGOTIATE

using namespace std::chrono_literals;

namespace {

using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Task;
using uvpp::transport::Capabilities;
using uvpp::transport::CapabilityPolicy;
using uvpp::transport::ConnectionTag;
using uvpp::transport::DecodeCapabilities;
using uvpp::transport::EncodeCapabilities;
using uvpp::transport::ExchangeCapabilities;
using uvpp::transport::LegacyCapabilities;
using uvpp::transport::LocalCapabilities;
using uvpp::transport::Negotiate;
using uvpp::transport::NegotiationResult;
namespace cap = uvpp::transport::cap;

struct ExchangeOutcome {
  std::atomic<int> done{0};
  int status = 0;
  NegotiationResult result;
};

Task<void> RunExchange(std::shared_ptr<uvpp::Stream> stream, Capabilities local,
                       ExchangeOutcome* out) {
  auto result = co_await ExchangeCapabilities(*stream, local);
  if (!result) {
    out->status = result.error();
  } else {
    out->status = 0;
    out->result = *result;
  }
  out->done.store(1, std::memory_order_release);
}

}  // namespace

UVPP_TEST(transport_capabilities, encode_decode_roundtrip_and_unknown_passthrough) {
  Capabilities local = LocalCapabilities();
  local.transports = cap::kTcp | cap::kKcp | cap::kWs;
  local.encryption = cap::kPlain | cap::kTls;
  local.fec = cap::kFecNone | cap::kFecReedSolomon;
  local.compression = cap::kCompressionNone | cap::kCompressionDeflate;
  local.congestion = cap::kCcCubic;
  local.multipath = cap::kMultipathNone | cap::kMultipathParallel;
  local.roles = cap::kRoleClient | cap::kRoleServer;

  std::string encoded = EncodeCapabilities(local);
  CHECK_TRUE(!encoded.empty());
  auto decoded = DecodeCapabilities(encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_TRUE(*decoded == local);

  // Unknown TLV field survives decode/re-encode verbatim.
  std::string extra;
  uvpp::tlv::Writer writer(&extra);
  writer.WriteUint(500, 42);
  CHECK_TRUE(writer.ok());
  std::string with_unknown = encoded + extra;
  auto extended = DecodeCapabilities(with_unknown);
  CHECK_TRUE(extended.has_value());
  CHECK_EQ(extended->unknown_fields.size(), 1u);
  const std::string reencoded = EncodeCapabilities(*extended);
  auto redecoded = DecodeCapabilities(reencoded);
  CHECK_TRUE(redecoded.has_value());
  CHECK_EQ(redecoded->unknown_fields.size(), 1u);
  CHECK_EQ(redecoded->unknown_fields[0], extended->unknown_fields[0]);

  CHECK_TRUE(!DecodeCapabilities("").has_value());
  CHECK_TRUE(!DecodeCapabilities("not-tlv").has_value());
  std::string zero_version;
  uvpp::tlv::Writer bad(&zero_version);
  bad.WriteUint(1, 0);
  CHECK_TRUE(!DecodeCapabilities(zero_version).has_value());
  CHECK_TRUE(!DecodeCapabilities("\xff\xff").has_value());
}

UVPP_TEST(transport_capabilities, negotiate_intersection_and_legacy_degrade) {
  Capabilities a;
  a.transports = cap::kTcp | cap::kKcp | cap::kQuic;
  a.encryption = cap::kPlain | cap::kTls | cap::kMtls;
  a.fec = cap::kFecNone | cap::kFecReedSolomon;
  a.compression = cap::kCompressionNone | cap::kCompressionDeflate;
  a.congestion = cap::kCcCubic | cap::kCcBbr;
  a.multipath = cap::kMultipathNone | cap::kMultipathParallel;
  a.roles = cap::kRoleClient | cap::kRoleServer | cap::kRoleP2p;

  Capabilities b;
  b.transports = cap::kTcp | cap::kQuic;
  b.encryption = cap::kPlain | cap::kTls;
  b.fec = cap::kFecNone;
  b.compression = cap::kCompressionNone;
  b.congestion = cap::kCcBbr;
  b.multipath = cap::kMultipathNone | cap::kMultipathMigration;
  b.roles = cap::kRoleClient | cap::kRoleServer;

  auto result = Negotiate(a, b);
  CHECK_TRUE(result.compatible);
  CHECK_TRUE(!result.legacy_peer);
  CHECK_EQ(result.agreed.transports, cap::kTcp | cap::kQuic);
  CHECK_EQ(result.agreed.encryption, cap::kPlain | cap::kTls);
  CHECK_EQ(result.agreed.fec, cap::kFecNone);
  CHECK_EQ(result.agreed.compression, cap::kCompressionNone);
  CHECK_EQ(result.agreed.congestion, cap::kCcBbr);
  CHECK_EQ(result.agreed.multipath, cap::kMultipathNone);
  CHECK_EQ(result.agreed.roles, cap::kRoleClient | cap::kRoleServer);
  CHECK_TRUE(!result.compatible || result.agreed.transports != 0);

  // No common transport is not compatible.
  Capabilities pipe_only;
  pipe_only.transports = cap::kPipe;
  pipe_only.roles = cap::kRoleClient;
  auto incompatible = Negotiate(a, pipe_only);
  CHECK_TRUE(!incompatible.compatible);

  // Legacy peer: only TCP/plain baseline survives, and legacy_peer is flagged.
  auto legacy = Negotiate(a, false);
  CHECK_TRUE(legacy.legacy_peer);
  CHECK_EQ(legacy.agreed.transports, cap::kTcp);
  CHECK_EQ(legacy.agreed.encryption, cap::kPlain);
  CHECK_EQ(legacy.agreed.roles, cap::kRoleClient | cap::kRoleServer | cap::kRoleP2p);
  CHECK_TRUE(legacy.compatible);
  CHECK_EQ(LegacyCapabilities().version, 0);
}

UVPP_TEST(transport_capabilities, policy_defaults_are_per_scenario) {
  auto policy = CapabilityPolicy::Default();
  CHECK_EQ(static_cast<int>(policy.client.version), static_cast<int>(cap::kVersion));
  CHECK_TRUE((policy.client.roles & cap::kRoleClient) != 0);
  CHECK_TRUE((policy.client.roles & cap::kRoleP2p) == 0);
  CHECK_TRUE((policy.server_to_server.roles & cap::kRoleServer) != 0);
  CHECK_TRUE((policy.p2p.roles & cap::kRoleP2p) != 0);
  CHECK_TRUE((policy.p2p.roles & cap::kRoleClient) == 0);
  CHECK_TRUE(policy.p2p.transports != 0);
  CHECK_EQ(policy.For(ConnectionTag::kP2pPeer).roles, policy.p2p.roles);
  CHECK_EQ(policy.For(ConnectionTag::kServerToServer).roles, policy.server_to_server.roles);
  CHECK_EQ(policy.For(ConnectionTag::kUnknown).roles, policy.client.roles);

  Capabilities peer = LocalCapabilities();
  peer.roles = cap::kRoleP2p;
  auto negotiated = policy.NegotiateFor(ConnectionTag::kP2pPeer, peer);
  CHECK_TRUE(negotiated.compatible);
  CHECK_EQ(negotiated.agreed.roles, cap::kRoleP2p);
}

UVPP_TEST(transport_capabilities, exchange_over_stream) {
  LoopThread thread("uvpp.cap.exchange");
  CHECK_EQ(thread.Start(), 0);
  MockStream::Pair pair;
  thread.RunInLoopSync([&]() { pair = MockStream::CreatePair(thread.loop()); });
  CHECK_TRUE(pair.client != nullptr);
  CHECK_TRUE(pair.server != nullptr);

  Capabilities a = LocalCapabilities();
  a.transports = cap::kTcp | cap::kKcp;
  a.compression = cap::kCompressionNone | cap::kCompressionDeflate;
  Capabilities b = LocalCapabilities();
  b.transports = cap::kTcp | cap::kQuic;
  b.compression = cap::kCompressionNone;

  ExchangeOutcome out_a;
  ExchangeOutcome out_b;
  UVPP_GO(thread.loop(), RunExchange(pair.client, a, &out_a));
  UVPP_GO(thread.loop(), RunExchange(pair.server, b, &out_b));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return out_a.done.load() == 1 && out_b.done.load() == 1; }, 5s));
  CHECK_EQ(out_a.status, 0);
  CHECK_EQ(out_b.status, 0);
  CHECK_TRUE(out_a.result.compatible);
  CHECK_TRUE(out_b.result.compatible);
  CHECK_EQ(out_a.result.agreed.transports, cap::kTcp);
  CHECK_EQ(out_b.result.agreed.transports, cap::kTcp);
  CHECK_EQ(out_a.result.agreed.compression, cap::kCompressionNone);
  CHECK_EQ(out_b.result.agreed.compression, cap::kCompressionNone);

  // Malformed peer packet (length says 4 bytes of garbage) is rejected.
  ExchangeOutcome bad_out;
  thread.RunInLoopSync([&]() {
    pair.server->Feed(std::string("\x00\x00\x00\x04xxxx", 8));
  });
  UVPP_GO(thread.loop(), RunExchange(pair.server, a, &bad_out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return bad_out.done.load() == 1; }, 5s));
  CHECK_EQ(bad_out.status, UV_EPROTO);
}

#endif  // UVPP_HAS_TRANSPORT_NEGOTIATE
