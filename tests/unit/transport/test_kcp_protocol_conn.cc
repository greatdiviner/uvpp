// v4.17: KCP v2 kernel wrapper (29-byte header / conv64) and demux integration.
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::Endpoint;
#if UVPP_HAS_KCP
using uvpp::KcpAuthProvider;
using uvpp::KcpOptions;
using uvpp::KcpConn;
using uvpp::KcpControlMessage;
using uvpp::KcpDemux;
using uvpp::KcpFrameOptions;
using uvpp::KcpWireHeader;
using uvpp::KcpFrameKeys;
using uvpp::KcpSessionOptions;
#endif  // UVPP_HAS_KCP

constexpr std::uint64_t kMsNanos = 1000000ull;

std::span<const std::uint8_t> Bytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

std::string ToString(std::span<const std::uint8_t> b) {
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

Endpoint Ep(const char* ip, unsigned short port) {
  return Endpoint::FromString((std::string(ip) + ":" + std::to_string(port)).c_str());
}

/// Deterministic AEAD double: XOR keystream + 16-byte keyed MAC over plaintext.
/// Keystream depends only on key + AAD (so decryption can be streamed before
/// verifying), and the 16-byte tag is appended after the ciphertext.
class FakeAead16 final : public KcpAuthProvider {
 public:
  uvpp::Result<std::string> DeriveKey(std::string_view token) const override {
    if (token.empty()) return uvpp::Error(UV_EACCES);
    return std::string("derived:") + std::string(token);
  }

  uvpp::Result<std::string> Seal(std::span<const std::uint8_t> plaintext,
                                 std::string_view key, std::string_view aad) const override {
    std::string out(plaintext.size(), '\0');
    const std::uint64_t seed = Mix(Mix(1469598103934665603ull, key), aad);
    for (std::size_t i = 0; i < plaintext.size(); ++i) {
      out[i] = static_cast<char>(plaintext[i] ^
                                 static_cast<std::uint8_t>((seed >> ((i % 8) * 8)) & 0xFF));
    }
    out.append(Mac(key, aad, plaintext));
    return out;
  }

  uvpp::Result<std::string> Open(std::span<const std::uint8_t> sealed,
                                 std::string_view key, std::string_view aad) const override {
    if (sealed.size() < 16) return uvpp::Error(UV_EPROTO);
    const std::size_t n = sealed.size() - 16;
    std::string plain(reinterpret_cast<const char*>(sealed.data()), n);
    const std::uint64_t seed = Mix(Mix(1469598103934665603ull, key), aad);
    for (std::size_t i = 0; i < n; ++i) {
      plain[i] = static_cast<char>(plain[i] ^
                                   static_cast<std::uint8_t>((seed >> ((i % 8) * 8)) & 0xFF));
    }
    const auto plain_bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(plain.data()), plain.size());
    const std::string mac = Mac(key, aad, plain_bytes);
    if (std::memcmp(mac.data(), sealed.data() + n, 16) != 0) return uvpp::Error(UV_EPROTO);
    return plain;
  }

 private:
  static std::uint64_t Mix(std::uint64_t h, std::string_view s) {
    for (unsigned char c : s) {
      h ^= c;
      h *= 1099511628211ull;
      h ^= h >> 32;
    }
    return h;
  }
  static std::uint64_t Mix(std::uint64_t h, std::span<const std::uint8_t> s) {
    return Mix(h, std::string_view(reinterpret_cast<const char*>(s.data()), s.size()));
  }
  static std::string Mac(std::string_view key, std::string_view aad,
                         std::span<const std::uint8_t> plain) {
    std::uint64_t h = Mix(Mix(1469598103934665603ull, key), aad);
    h = Mix(h, plain);
    std::string mac(16, '\0');
    for (int i = 0; i < 16; ++i) {
      h ^= h >> 33;
      h *= 0xff51afd7ed558ccdull;
      mac[i] = static_cast<char>((h >> 56) & 0xFF);
    }
    return mac;
  }
};

KcpFrameKeys Keys() {
  KcpFrameKeys keys;
  for (int i = 0; i < 4; ++i) {
    keys.key[i] = "v2-phase-" + std::to_string(i);
  }
  return keys;
}

KcpFrameOptions FrameConfig() {
  KcpFrameOptions cfg;
  cfg.ciphertext = true;
  cfg.keys = Keys();
  cfg.provider = std::make_shared<FakeAead16>();
  return cfg;
}

std::string BuildPlainFrame(const KcpWireHeader& header, std::span<const std::uint8_t> payload) {
  std::string frame(uvpp::kKcpWireHeaderSize + payload.size(), '\0');
  auto* out = reinterpret_cast<std::uint8_t*>(frame.data());
  KcpWireHeader wire = header;
  wire.len = static_cast<std::uint32_t>(payload.size());
  uvpp::EncodeKcpWireHeader(wire, out);
  if (!payload.empty()) std::memcpy(out + uvpp::kKcpWireHeaderSize, payload.data(), payload.size());
  return frame;
}

uvpp::Result<std::string> SealPlainFrame(std::span<const std::uint8_t> plain_frame,
                                         const Endpoint& src, const Endpoint& dst,
                                         const KcpFrameOptions& cfg, std::uint8_t phase = 0) {
  KcpWireHeader h;
  if (!uvpp::DecodeKcpWireHeader(plain_frame, &h)) return uvpp::Error(UV_EPROTO);
  if (plain_frame.size() < uvpp::kKcpWireHeaderSize + h.len) return uvpp::Error(UV_EPROTO);
  auto payload = plain_frame.subspan(uvpp::kKcpWireHeaderSize, h.len);
  return uvpp::EncodeKcpFrame(h, payload, src, dst, cfg, phase);
}

bool SingleFrame(const std::string& frame, KcpWireHeader* header, std::string* payload) {
  if (frame.size() < uvpp::kKcpWireHeaderSize) return false;
  if (!uvpp::DecodeKcpWireHeader(Bytes(frame), header)) return false;
  if (frame.size() != uvpp::kKcpWireHeaderSize + header->len) return false;
  *payload = frame.substr(uvpp::kKcpWireHeaderSize);
  return true;
}

struct EndpointQueue {
  std::deque<std::string> q;
  void Attach(KcpConn* conn) {
    conn->SetOutput([this](std::span<const std::uint8_t> datagram) {
      q.push_back(ToString(datagram));
      return 0;
    });
  }
  void DeliverTo(KcpConn* peer) {
    while (!q.empty()) {
      std::string frame = std::move(q.front());
      q.pop_front();
      peer->Input(Bytes(frame));
    }
  }
};

}  // namespace

UVPP_TEST(kcp_protocol_conn, create_conv64_and_29b_frame) {
  int error = 0;
  KcpOptions zero;
  zero.conv = 0;
  CHECK_EQ(KcpConn::Create(zero, &error), nullptr);
  CHECK_EQ(error, UV_EINVAL);

  constexpr std::uint64_t kConv = 0x1122334455667788ull;
  KcpOptions opt = KcpOptions::Preset(uvpp::KcpMode::kFast2);
  opt.conv = kConv;
  auto conn = KcpConn::Create(opt, &error);
  CHECK_TRUE(conn != nullptr);
  CHECK_EQ(error, 0);
  CHECK_EQ(conn->conv(), kConv);
  CHECK_EQ(conn->Mtu(), 1200);

  EndpointQueue out;
  out.Attach(conn.get());
  auto sent = conn->Send(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>("hello"), 5));
  CHECK_TRUE(sent.has_value());
  CHECK_EQ(*sent, 5u);
  conn->Update(1000ull * kMsNanos);

  CHECK_EQ(out.q.size(), 1u);
  const std::string frame = out.q.front();
  CHECK_EQ(frame.size(), uvpp::kKcpWireHeaderSize + 5);
  KcpWireHeader h;
  std::string payload;
  CHECK_TRUE(SingleFrame(frame, &h, &payload));
  CHECK_EQ(h.conv, kConv);
  CHECK_EQ(h.cmd, 81u);
  CHECK_EQ(h.len, 5u);
  CHECK_EQ(h.key_phase(), 0u);
  CHECK_EQ(payload, "hello");

  // Wrong 64-bit conv, reserved ctrl bits and truncated payload are rejected by
  // the kernel without mutating state.
  KcpWireHeader bad = h;
  bad.conv = kConv + 1;
  std::string wrong = BuildPlainFrame(bad, Bytes(payload));
  CHECK_EQ(conn->Input(Bytes(wrong)), UV_EPROTO);
  bad = h;
  bad.ctrl = 0x01;  // bit0 reserved, must be zero
  wrong = BuildPlainFrame(bad, Bytes(payload));
  CHECK_EQ(conn->Input(Bytes(wrong)), UV_EPROTO);
  bad = h;
  bad.len = 10;
  std::string truncated(uvpp::kKcpWireHeaderSize + 2, '\0');
  uvpp::EncodeKcpWireHeader(bad, reinterpret_cast<std::uint8_t*>(truncated.data()));
  CHECK_EQ(conn->Input(Bytes(truncated)), UV_EINVAL);
}

UVPP_TEST(kcp_protocol_conn, stream_loopback_preserves_64bit_conv_and_single_frame_datagrams) {
  constexpr std::uint64_t kConv = 0xFEDCBA9876543210ull;
  KcpOptions opt = KcpOptions::Preset(uvpp::KcpMode::kFast3);
  opt.conv = kConv;
  auto a = KcpConn::Create(opt);
  auto b = KcpConn::Create(opt);
  CHECK_TRUE(a != nullptr);
  CHECK_TRUE(b != nullptr);

  std::vector<std::string> a_frames;
  std::vector<std::string> b_frames;
  std::size_t max_frame = 0;
  a->SetOutput([&](std::span<const std::uint8_t> d) {
    std::string s = ToString(d);
    KcpWireHeader h;
    std::string payload;
    if (!SingleFrame(s, &h, &payload) || h.conv != kConv) return -42;
    max_frame = std::max(max_frame, s.size());
    a_frames.push_back(std::move(s));
    return 0;
  });
  b->SetOutput([&](std::span<const std::uint8_t> d) {
    std::string s = ToString(d);
    KcpWireHeader h;
    std::string payload;
    if (!SingleFrame(s, &h, &payload) || h.conv != kConv) return -42;
    b_frames.push_back(std::move(s));
    return 0;
  });

  std::string message(5000, '\0');
  for (std::size_t i = 0; i < message.size(); ++i) {
    message[i] = static_cast<char>((i * 131 + 17) & 0xFF);
  }
  auto sent = a->Send(Bytes(message));
  CHECK_TRUE(sent.has_value());
  CHECK_EQ(*sent, message.size());

  std::string received;
  std::vector<std::uint8_t> chunk;
  bool sent_all = false;
  std::uint64_t now = 0;
  for (int tick = 0; tick < 400 && received.size() < message.size(); ++tick) {
    now += 10ull * kMsNanos;
    if (!sent_all) {
      a->Update(now);
      sent_all = true;
    }
    for (auto& f : a_frames) b->Input(Bytes(f));
    a_frames.clear();
    b->Update(now);
    for (auto& f : b_frames) a->Input(Bytes(f));
    b_frames.clear();
    for (;;) {
      auto n = b->Recv(&chunk);
      if (n == 0) break;
      CHECK_TRUE(n > 0);
      received.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
    }
  }
  CHECK_EQ(received, message);
  CHECK_TRUE(max_frame <= 1200u);
  CHECK_TRUE(a->Stats().datagrams_sent > 0u);
  CHECK_TRUE(b->Stats().datagrams_received > 0u);
  CHECK_TRUE(b->Stats().bytes_received > 0u);
}

UVPP_TEST(kcp_protocol_conn, lossy_link_retransmits) {
  constexpr std::uint64_t kConv = 0x0000000100000002ull;
  KcpOptions opt = KcpOptions::Preset(uvpp::KcpMode::kFast2);
  opt.conv = kConv;
  auto a = KcpConn::Create(opt);
  auto b = KcpConn::Create(opt);
  CHECK_TRUE(a != nullptr);
  CHECK_TRUE(b != nullptr);

  std::deque<std::string> aq;
  std::deque<std::string> bq;
  a->SetOutput([&](std::span<const std::uint8_t> d) {
    aq.push_back(ToString(d));
    return 0;
  });
  b->SetOutput([&](std::span<const std::uint8_t> d) {
    bq.push_back(ToString(d));
    return 0;
  });

  // Drop the first data PUSH frame (and only that one) to force a retransmit.
  bool dropped = false;
  auto deliver = [&](std::deque<std::string>& from, KcpConn* dst) {
    while (!from.empty()) {
      std::string f = std::move(from.front());
      from.pop_front();
      if (!dropped) {
        KcpWireHeader h;
        std::string p;
        if (SingleFrame(f, &h, &p) && h.cmd == 81) {
          dropped = true;
          continue;
        }
      }
      dst->Input(Bytes(f));
    }
  };

  auto sent = a->Send(Bytes("retransmit-me"));
  CHECK_TRUE(sent.has_value());
  std::vector<std::uint8_t> out;
  std::string received;
  std::uint64_t now = 0;
  for (int tick = 0; tick < 200 && received.empty(); ++tick) {
    now += 10ull * kMsNanos;
    a->Update(now);
    deliver(aq, b.get());
    b->Update(now);
    deliver(bq, a.get());
    auto n = b->Recv(&out);
    if (n > 0) received.append(reinterpret_cast<const char*>(out.data()), out.size());
  }
  CHECK_TRUE(dropped);
  CHECK_EQ(received, "retransmit-me");
  CHECK_TRUE(a->Stats().retransmits > 0u);
}

UVPP_TEST(kcp_protocol_conn, aead_demux_integration_and_tamper_does_not_reach_kernel) {
  constexpr std::uint64_t kConv = 0xA1B2C3D4E5F60718ull;
  const Endpoint a_ep = Ep("10.0.0.1", 1111);
  const Endpoint b_ep = Ep("10.0.0.2", 2222);
  KcpOptions opt = KcpOptions::Preset(uvpp::KcpMode::kFast2);
  opt.conv = kConv;
  auto a = KcpConn::Create(opt);
  auto b = KcpConn::Create(opt);
  CHECK_TRUE(a != nullptr);
  CHECK_TRUE(b != nullptr);

  KcpFrameOptions cfg = FrameConfig();
  KcpDemux demux_b;
  KcpSessionOptions sb;
  sb.conv = kConv;
  sb.ciphertext = true;
  sb.frame = cfg;
  sb.local = b_ep;
  sb.current_path = a_ep;
  CHECK_TRUE(demux_b.AddSession(sb).has_value());
  demux_b.SetFrameInputCallback([&](std::uint64_t conv, const KcpWireHeader& h,
                                    std::span<const std::uint8_t> payload) {
    if (conv != kConv) return;
    b->Input(Bytes(BuildPlainFrame(h, payload)));
  });

  std::string wire;
  a->SetOutput([&](std::span<const std::uint8_t> plain) {
    auto sealed = SealPlainFrame(plain, a_ep, b_ep, cfg, /*phase=*/2);
    if (!sealed) return sealed.error();
    wire = *sealed;
    return 0;
  });

  CHECK_TRUE(a->Send(Bytes("secure-v2")).has_value());
  a->Update(1000ull * kMsNanos);
  CHECK_FALSE(wire.empty());
  KcpWireHeader wh;
  CHECK_TRUE(uvpp::DecodeKcpWireHeader(Bytes(wire), &wh));
  CHECK_EQ(wh.conv, kConv);
  CHECK_EQ(wh.key_phase(), 2u);

  // Tampered ciphertext must be rejected before KcpConn sees anything.
  std::string tampered = wire;
  tampered.back() = static_cast<char>(tampered.back() ^ 0x5A);
  const auto before = b->Stats().datagrams_received;
  demux_b.OnDatagram(Bytes(tampered), a_ep, b_ep, 1000);
  CHECK_EQ(b->Stats().datagrams_received, before);
  CHECK_EQ(demux_b.stats().aead_fail, 1u);
  CHECK_EQ(demux_b.AuthFailureCount(a_ep), 1u);

  demux_b.OnDatagram(Bytes(wire), a_ep, b_ep, 1001);
  CHECK_EQ(b->Stats().datagrams_received, before + 1);
  CHECK_EQ(demux_b.stats().ciphertext_accepted, 1u);

  // B replies with a keyphase-1 frame; the reconstructed header preserves it
  // for the kernel while AEAD authenticates the reverse direction.
  std::string reply_wire;
  b->SetOutput([&](std::span<const std::uint8_t> plain) {
    auto sealed = SealPlainFrame(plain, b_ep, a_ep, cfg, /*phase=*/1);
    if (!sealed) return sealed.error();
    reply_wire = *sealed;
    return 0;
  });
  std::vector<std::uint8_t> out;
  std::string received;
  std::uint64_t now = 1000ull * kMsNanos;
  for (int tick = 0; tick < 100 && received.empty(); ++tick) {
    now += 10ull * kMsNanos;
    b->Update(now);
    if (!reply_wire.empty()) {
      KcpDemux demux_a;
      KcpSessionOptions sa = sb;
      sa.local = a_ep;
      sa.current_path = b_ep;
      if (demux_a.AddSession(sa)) {
        demux_a.SetInputCallback([&](std::uint64_t, std::span<const std::uint8_t> payload) {
          (void)payload;  // ack-only path is exercised via kernel below
        });
      }
      // Feed the reply back through B's own demux only after re-encrypting from
      // A's perspective would be wrong; instead verify the raw reply at A's
      // kernel by reconstructing its plaintext frame when AEAD succeeds.
      auto opened = uvpp::DecodeKcpFrame(Bytes(reply_wire), b_ep, a_ep, cfg);
      CHECK_TRUE(opened.has_value());
      a->Input(Bytes(BuildPlainFrame(opened->header,
          std::span<const std::uint8_t>(
              reinterpret_cast<const std::uint8_t*>(opened->plaintext.data()),
              opened->plaintext.size()))));
      reply_wire.clear();
    }
    auto n = b->Recv(&out);
    if (n > 0) received.append(reinterpret_cast<const char*>(out.data()), out.size());
  }
  CHECK_EQ(received, "secure-v2");
}

UVPP_TEST(kcp_protocol_conn, authenticated_source_migration_keeps_conv) {
  constexpr std::uint64_t kConv = 0xDEADBEEF12345678ull;
  const Endpoint a1 = Ep("10.0.0.1", 4000);
  const Endpoint a2 = Ep("10.0.0.1", 5000);  // NAT port rebind
  const Endpoint b_ep = Ep("10.0.0.2", 2222);
  KcpOptions opt = KcpOptions::Preset(uvpp::KcpMode::kFast2);
  opt.conv = kConv;
  auto a = KcpConn::Create(opt);
  auto b = KcpConn::Create(opt);
  CHECK_TRUE(a != nullptr);
  CHECK_TRUE(b != nullptr);

  KcpFrameOptions cfg = FrameConfig();
  KcpDemux demux;
  KcpSessionOptions s;
  s.conv = kConv;
  s.ciphertext = true;
  s.frame = cfg;
  s.local = b_ep;
  s.current_path = a1;
  CHECK_TRUE(demux.AddSession(s).has_value());
  demux.SetFrameInputCallback([&](std::uint64_t, const KcpWireHeader& h,
                                  std::span<const std::uint8_t> payload) {
    b->Input(Bytes(BuildPlainFrame(h, payload)));
  });
  std::vector<std::string> challenges;
  demux.SetChallengeSender([&](const Endpoint& dst, std::span<const std::uint8_t> frame) {
    if (dst == a2) challenges.push_back(ToString(frame));
    return true;
  });

  std::string wire;
  a->SetOutput([&](std::span<const std::uint8_t> plain) {
    auto sealed = SealPlainFrame(plain, a2, b_ep, cfg, 0);
    if (!sealed) return sealed.error();
    wire = *sealed;
    return 0;
  });

  CHECK_TRUE(a->Send(Bytes("after-nat-rebind")).has_value());
  a->Update(2000ull * kMsNanos);
  CHECK_FALSE(wire.empty());
  const auto before = b->Stats().datagrams_received;
  demux.OnDatagram(Bytes(wire), a2, b_ep, 2000);
  CHECK_EQ(b->Stats().datagrams_received, before + 1);
  CHECK_EQ(challenges.size(), 1u);
  auto challenge_msg = uvpp::DecodeKcpControl(Bytes(challenges.front()));
  CHECK_TRUE(challenge_msg.has_value());
  CHECK_EQ(challenge_msg->cmd, uvpp::kKcpCmdPathChallenge);
  CHECK_EQ(challenge_msg->conv, kConv);  // conv frozen across migration

  KcpControlMessage response;
  response.cmd = uvpp::kKcpCmdPathResponse;
  response.conv = kConv;
  response.nonce = challenge_msg->nonce;
  auto encoded = uvpp::EncodeKcpControl(response);
  CHECK_TRUE(encoded.has_value());
  demux.OnDatagram(Bytes(*encoded), a2, b_ep, 2001);
  auto info = demux.FindSession(kConv);
  CHECK_TRUE(info.has_value());
  CHECK_TRUE(info->current_path == a2);
  CHECK_EQ(demux.stats().path_challenge_ok, 1u);

  // A forged packet from a third address cannot inject a path candidate.
  std::string forged = wire;
  forged[forged.size() - 1] ^= 0x33;
  const auto fail_before = demux.stats().aead_fail;
  const std::size_t challenge_count = challenges.size();
  demux.OnDatagram(Bytes(forged), Ep("10.0.0.9", 6666), b_ep, 2002);
  CHECK_EQ(demux.stats().aead_fail, fail_before + 1);
  CHECK_EQ(challenges.size(), challenge_count);
}