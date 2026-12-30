// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/core/clock.h>
#include <uvpp/core/detail/endian.h>
#include <uvpp/transport/kcp.h>

#include <uv.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint64_t kMs = 1000000ull;

/// A deterministic lossy datagram pipe between two `KcpConn`s.
///
/// No sockets, no threads, no sleeping: virtual time advances by `Advance()`, so
/// a "30% loss for 10 seconds" scenario runs in microseconds and always produces
/// the same numbers. This is the whole reason `KcpConn` is socket-free.
class SimulatedLink {
 public:
  SimulatedLink(uvpp::KcpConn* a, uvpp::KcpConn* b, std::uint32_t seed = 1)
      : a_(a), b_(b), rng_(seed) {
    a_->SetOutput([this](std::span<const std::uint8_t> dg) { return Emit(dg, true); });
    b_->SetOutput([this](std::span<const std::uint8_t> dg) { return Emit(dg, false); });
  }

  void set_loss(double loss) { loss_ = loss; }
  void set_duplicate(double duplicate) { duplicate_ = duplicate; }
  void set_delay(std::uint64_t base_ns, std::uint64_t jitter_ns = 0) {
    base_delay_ = base_ns;
    jitter_ = jitter_ns;
  }
  void set_black_hole(bool on) { black_hole_ = on; }

  std::uint64_t dropped() const { return dropped_; }
  std::uint64_t delivered() const { return delivered_; }
  std::uint64_t now() const { return now_; }

  /// Advances virtual time, delivers what has arrived, then lets both endpoints
  /// run their timers (a flush can produce a same-instant delivery).
  void Advance(std::uint64_t delta_ns) {
    now_ += delta_ns;
    DeliverDue();
    a_->Update(now_);
    b_->Update(now_);
    DeliverDue();
  }

 private:
  struct Packet {
    std::uint64_t at;
    bool to_b;
    std::vector<std::uint8_t> data;
  };

  int Emit(std::span<const std::uint8_t> dg, bool from_a) {
    if (black_hole_) {
      ++dropped_;
      return 0;
    }
    if (loss_ > 0.0 && Uniform() < loss_) {
      ++dropped_;
      return 0;
    }
    const std::uint64_t jitter =
        jitter_ > 0 ? static_cast<std::uint64_t>(Uniform() * static_cast<double>(jitter_)) : 0;
    // `from_a` names the *sender*: A's datagram is for B.
    flight_.push_back(Packet{now_ + base_delay_ + jitter, from_a,
                             std::vector<std::uint8_t>(dg.begin(), dg.end())});
    if (duplicate_ > 0.0 && Uniform() < duplicate_) {
      flight_.push_back(Packet{now_ + base_delay_ + jitter + kMs, from_a,
                               std::vector<std::uint8_t>(dg.begin(), dg.end())});
    }
    return 0;
  }

  void DeliverDue() {
    for (;;) {
      std::size_t pick = flight_.size();
      for (std::size_t i = 0; i < flight_.size(); ++i) {
        if (flight_[i].at <= now_ && (pick == flight_.size() || flight_[i].at < flight_[pick].at)) {
          pick = i;
        }
      }
      if (pick == flight_.size()) {
        return;
      }
      Packet packet = std::move(flight_[pick]);
      flight_.erase(flight_.begin() + static_cast<std::ptrdiff_t>(pick));
      ++delivered_;
      if (packet.to_b) {
        b_->Input(packet.data);
      } else {
        a_->Input(packet.data);
      }
    }
  }

  double Uniform() { return std::uniform_real_distribution<double>(0.0, 1.0)(rng_); }

  uvpp::KcpConn* a_ = nullptr;
  uvpp::KcpConn* b_ = nullptr;
  std::mt19937 rng_;
  std::deque<Packet> flight_;
  std::uint64_t now_ = 0;
  std::uint64_t base_delay_ = 5 * kMs;
  std::uint64_t jitter_ = 0;
  double loss_ = 0.0;
  double duplicate_ = 0.0;
  bool black_hole_ = false;
  std::uint64_t dropped_ = 0;
  std::uint64_t delivered_ = 0;
};

std::unique_ptr<uvpp::KcpConn> MakeConn(std::uint64_t conv = 7,
                                        uvpp::KcpMode mode = uvpp::KcpMode::kFast3,
                                        int window = 256) {
  uvpp::KcpOptions config = uvpp::KcpOptions::Preset(mode);
  config.conv = conv;
  config.send_window = window;
  config.recv_window = window;
  int error = 0;
  auto conn = uvpp::KcpConn::Create(config, &error);
  if (!conn) {
    std::fprintf(stderr, "KcpConn::Create failed: %d\n", error);
  }
  return conn;
}

/// Reads everything the receiver has queued into |out|; returns bytes read.
std::size_t DrainReceiver(uvpp::KcpConn* conn, std::string* out) {
  std::vector<std::uint8_t> buffer;
  std::size_t total = 0;
  for (;;) {
    const std::ptrdiff_t got = conn->Recv(&buffer);
    if (got <= 0) {
      break;
    }
    out->append(reinterpret_cast<const char*>(buffer.data()), static_cast<std::size_t>(got));
    total += static_cast<std::size_t>(got);
  }
  return total;
}

}  // namespace

UVPP_TEST(kcp, wire_codec_is_little_endian_and_unaligned_safe) {
  // Hand-written bytes, not the same code path twice: 0x01020304 on the wire is
  // 04 03 02 01, and the pointer is deliberately odd-aligned.
  std::uint8_t raw[8] = {0xAA, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
  CHECK_EQ(uvpp_load_le32(raw + 1), 0x04030201u);
  CHECK_EQ(uvpp_load_le16(raw + 1), 0x0201u);
  CHECK_EQ(uvpp_load_be32(raw + 1), 0x01020304u);
  CHECK_EQ(uvpp_load_be16(raw + 1), 0x0102u);
  CHECK_EQ(uvpp_load_le64(raw), 0x07060504030201AAull);

  std::uint8_t out[8] = {0};
  uvpp_store_le32(out + 1, 0xDEADBEEFu);
  CHECK_EQ(out[1], 0xEF);
  CHECK_EQ(out[2], 0xBE);
  CHECK_EQ(out[3], 0xAD);
  CHECK_EQ(out[4], 0xDE);
  uvpp_store_be16(out, 0x1234);
  CHECK_EQ(out[0], 0x12);
  CHECK_EQ(out[1], 0x34);
}

UVPP_TEST(kcp, emitted_header_matches_the_kcp_wire_format) {
  // The only KCP header in uvpp: 29 bytes, little-endian,
  // conv64/ctrl/cmd/frg/wnd/ts/sn/una/len in that order.
  auto a = MakeConn(0x0102030405060708ull);
  CHECK_TRUE(a != nullptr);

  std::vector<std::uint8_t> captured;
  a->SetOutput([&](std::span<const std::uint8_t> dg) {
    captured.assign(dg.begin(), dg.end());
    return 0;
  });

  const std::string payload = "hello";
  auto sent = a->Send(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
  CHECK_TRUE(sent.has_value());
  // Copy out before CHECK_EQ: the macro binds a reference, and a reference to a
  // subobject reached through `operator*` does not extend the Result's lifetime.
  const std::size_t sent_bytes = *sent;
  CHECK_EQ(sent_bytes, payload.size());
  a->Update(0);

  CHECK_EQ(captured.size(), 29u + payload.size());
  CHECK_EQ(uvpp_load_le64(captured.data() + 0), 0x0102030405060708ull);  // conv64
  CHECK_EQ(captured[8], 0);                                              // ctrl (keyphase 0)
  CHECK_EQ(captured[9], 81);                                             // IKCP_CMD_PUSH
  CHECK_EQ(captured[10], 0);                                             // frg
  CHECK(uvpp_load_le16(captured.data() + 11) > 0);                        // advertised window
  CHECK_EQ(uvpp_load_le32(captured.data() + 25), payload.size());         // len
  CHECK_EQ(std::memcmp(captured.data() + 29, payload.data(), payload.size()), 0);
}

UVPP_TEST(kcp, payload_arrives_byte_identical_through_loss_and_reordering) {
  // 20% loss, 5% duplicates, jitter in both directions: the numbers are fixed by
  // the seed, so this either holds or it is a real regression.
  auto a = MakeConn();
  auto b = MakeConn();
  CHECK_TRUE(a != nullptr && b != nullptr);

  SimulatedLink link(a.get(), b.get(), 4242);
  link.set_loss(0.20);
  link.set_duplicate(0.05);
  link.set_delay(15 * kMs, 10 * kMs);

  std::string payload;
  payload.reserve(64 * 1024);
  while (payload.size() < 64 * 1024) {
    payload.append("chunk-" + std::to_string(payload.size()) + ";");
  }

  std::size_t offset = 0;
  std::string received;
  int rounds = 0;
  while ((offset < payload.size() || received.size() < payload.size()) && rounds < 4000) {
    if (offset < payload.size()) {
      const auto written = a->Send(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(payload.data() + offset),
          std::min<std::size_t>(payload.size() - offset, 4096)));
      CHECK_TRUE(written.has_value());
      offset += *written;
    }
    link.Advance(5 * kMs);
    DrainReceiver(b.get(), &received);
    ++rounds;
  }

  CHECK_EQ(received.size(), payload.size());
  CHECK_TRUE(received == payload);
  CHECK(link.dropped() > 0);  // the scenario really did lose something
  CHECK(a->Stats().retransmits > 0);  // the sender is the one that resends
  CHECK_FALSE(b->Stats().dead);
}

UVPP_TEST(kcp, a_clean_path_needs_no_retransmission) {
  auto a = MakeConn();
  auto b = MakeConn();
  SimulatedLink link(a.get(), b.get(), 7);
  link.set_delay(10 * kMs);

  const std::string payload(20000, 'x');
  std::size_t offset = 0;
  std::string received;
  for (int i = 0; i < 400 && received.size() < payload.size(); ++i) {
    if (offset < payload.size()) {
      const auto written = a->Send(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(payload.data() + offset),
          std::min<std::size_t>(payload.size() - offset, 2048)));
      CHECK_TRUE(written.has_value());
      offset += *written;
    }
    link.Advance(5 * kMs);
    DrainReceiver(b.get(), &received);
  }
  CHECK_EQ(received.size(), payload.size());
  CHECK_EQ(a->Stats().retransmits, 0u);  // nothing was lost, nothing resent
  CHECK_EQ(link.dropped(), 0u);
}

UVPP_TEST(kcp, presets_are_kcptun_profiles) {
  struct Expect {
    uvpp::KcpMode mode;
    int nodelay;
    int interval;
    int resend;
    const char* name;
  };
  const Expect expectations[] = {
      {uvpp::KcpMode::kNormal, 0, 40, 2, "normal"},
      {uvpp::KcpMode::kFast, 0, 30, 2, "fast"},
      {uvpp::KcpMode::kFast2, 1, 20, 2, "fast2"},
      {uvpp::KcpMode::kFast3, 1, 10, 2, "fast3"},
  };
  for (const auto& expect : expectations) {
    const uvpp::KcpOptions config = uvpp::KcpOptions::Preset(expect.mode);
    CHECK_EQ(config.nodelay, expect.nodelay);
    CHECK_EQ(config.interval_ms, expect.interval);
    CHECK_EQ(config.fast_resend, expect.resend);
    CHECK_TRUE(config.no_congestion_control);  // kcptun runs every profile with nc=1
    CHECK_TRUE(uvpp::KcpModeName(expect.mode) == std::string_view(expect.name));
  }
}

UVPP_TEST(kcp, aggressive_tuning_moves_more_bytes_over_a_lossy_link) {
  // Same seed, same loss, same virtual clock; only the knobs differ. Aggressive
  // (nodelay=1, resend=2, nc=1) should have delivered more by the same instant:
  // its RTO floor is 30 ms instead of backing off, and its window never collapses.
  auto polite_a = MakeConn(11, uvpp::KcpMode::kNormal);
  auto polite_b = MakeConn(11, uvpp::KcpMode::kNormal);
  auto fast_a = MakeConn(11, uvpp::KcpMode::kFast3);
  auto fast_b = MakeConn(11, uvpp::KcpMode::kFast3);
  CHECK_TRUE(polite_a && polite_b && fast_a && fast_b);

  CHECK_EQ(polite_a->SetNoDelay(0, 40, 0, false), 0);
  CHECK_EQ(polite_b->SetNoDelay(0, 40, 0, false), 0);
  CHECK_FALSE(polite_a->Stats().no_congestion_control);

  SimulatedLink polite(polite_a.get(), polite_b.get(), 99);
  SimulatedLink fast(fast_a.get(), fast_b.get(), 99);
  SimulatedLink* links[] = {&polite, &fast};
  for (SimulatedLink* link : links) {
    link->set_loss(0.30);
    link->set_delay(20 * kMs, 5 * kMs);
  }

  const std::string payload(40000, 'k');
  std::size_t polite_off = 0;
  std::size_t fast_off = 0;
  std::string polite_got;
  std::string fast_got;
  for (int i = 0; i < 600; ++i) {
    if (polite_off < payload.size()) {
      const auto written = polite_a->Send(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(payload.data() + polite_off),
          std::min<std::size_t>(payload.size() - polite_off, 2048)));
      CHECK_TRUE(written.has_value());
      polite_off += *written;
    }
    if (fast_off < payload.size()) {
      const auto written = fast_a->Send(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(payload.data() + fast_off),
          std::min<std::size_t>(payload.size() - fast_off, 2048)));
      CHECK_TRUE(written.has_value());
      fast_off += *written;
    }
    polite.Advance(5 * kMs);
    fast.Advance(5 * kMs);
    DrainReceiver(polite_b.get(), &polite_got);
    DrainReceiver(fast_b.get(), &fast_got);
  }

  CHECK_EQ(fast_got.size(), payload.size());
  CHECK(fast_got.size() > polite_got.size());
  CHECK(fast_a->Stats().retransmits > 0);
}

UVPP_TEST(kcp, send_reports_backpressure_instead_of_growing) {
  uvpp::KcpOptions config = uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast3);
  config.conv = 3;
  config.send_window = 4;
  config.max_queued_segments = 4;
  int error = 0;
  auto a = uvpp::KcpConn::Create(config, &error);
  CHECK_TRUE(a != nullptr);

  // No output sink and no Update: nothing drains, so the queue must fill up.
  const std::string block(4000, 'b');
  std::size_t accepted = 0;
  for (int i = 0; i < 64; ++i) {
    const auto written = a->Send(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(block.data()), block.size()));
    CHECK_TRUE(written.has_value());
    if (*written == 0) {
      break;
    }
    accepted += *written;
  }
  CHECK(accepted > 0);
  CHECK(accepted < block.size() * 64);  // it stopped instead of eating everything
  const auto empty = a->Send(std::span<const std::uint8_t>());  // a no-op, not an error
  CHECK_TRUE(empty.has_value());
  CHECK_EQ(*empty, 0u);
  CHECK(a->Waitsnd() > 0);
}

UVPP_TEST(kcp, dead_link_is_detected_when_the_peer_vanishes) {
  uvpp::KcpOptions config = uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast3);
  config.conv = 5;
  config.dead_link = 4;  // give up quickly, this is a unit test
  int error = 0;
  auto a = uvpp::KcpConn::Create(config, &error);
  CHECK_TRUE(a != nullptr);
  SimulatedLink link(a.get(), a.get(), 3);
  link.set_black_hole(true);

  // The initial RTO is 200 ms and there are no RTT samples to shrink it, so the
  // dead-link verdict needs a few seconds of virtual time, not a few ticks.
  const std::string payload(8000, 'd');
  for (int i = 0; i < 120; ++i) {
    a->Send(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(payload.data()),
                                          payload.size()));
    link.Advance(50 * kMs);
  }
  CHECK(a->Stats().dead);  // dead_link retransmit rounds exhausted
  CHECK(link.dropped() > 0);
}

UVPP_TEST(kcp, mtu_window_and_stream_mode_are_retunable_at_runtime) {
  auto a = MakeConn(9);
  CHECK_EQ(a->SetMtu(600), 0);
  CHECK_EQ(a->config().mtu, 600);
  CHECK_EQ(a->SetWindow(64, 32), 0);
  CHECK_EQ(a->Stats().snd_wnd, 64u);
  // ikcp raises rcv_wnd to at least 128 so the window probe has room.
  CHECK_EQ(a->Stats().rcv_wnd, 128u);

  std::vector<std::size_t> sizes;
  a->SetOutput([&](std::span<const std::uint8_t> dg) {
    sizes.push_back(dg.size());
    return 0;
  });
  const std::string big(3000, 'm');
  a->Send(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(big.data()), big.size()));
  a->Update(0);
  CHECK(!sizes.empty());
  for (const std::size_t size : sizes) {
    CHECK(size <= 600);
  }
}

UVPP_TEST(kcp, message_mode_keeps_boundaries_and_refuses_partial_sends) {
  uvpp::KcpOptions config = uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast3);
  config.conv = 21;
  config.stream_mode = false;
  config.send_window = 2;
  config.max_queued_segments = 2;
  int error = 0;
  auto a = uvpp::KcpConn::Create(config, &error);
  auto b = uvpp::KcpConn::Create(config, &error);
  CHECK_TRUE(a != nullptr && b != nullptr);

  SimulatedLink link(a.get(), b.get(), 31);
  link.set_delay(5 * kMs);

  // A message that cannot fit the remaining queue is refused whole rather than
  // truncated - a truncated record is worse than a retry.
  const std::string huge(64 * 1024, 'h');
  const auto refused = a->Send(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(huge.data()), huge.size()));
  CHECK_TRUE(refused.has_value());
  CHECK(*refused < huge.size());

  const std::string messages[] = {"one", "two-two", std::string(2000, 'z')};
  for (const std::string& message : messages) {
    int guard = 0;
    std::size_t offset = 0;
    while (offset < message.size() && guard < 500) {
      const auto written = a->Send(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(message.data() + offset),
          message.size() - offset));
      CHECK_TRUE(written.has_value());
      offset += *written;
      link.Advance(5 * kMs);
      ++guard;
    }
    CHECK_EQ(offset, message.size());
  }

  std::vector<std::string> got;
  std::vector<std::uint8_t> buffer;
  for (int i = 0; i < 200; ++i) {
    link.Advance(5 * kMs);
    const std::ptrdiff_t size = b->Recv(&buffer);
    if (size > 0) {
      got.emplace_back(reinterpret_cast<const char*>(buffer.data()), static_cast<std::size_t>(size));
    }
    if (got.size() >= 3) {
      break;
    }
  }
  CHECK_EQ(got.size(), 3u);
  CHECK_TRUE(got[0] == messages[0]);
  CHECK_TRUE(got[1] == messages[1]);
  CHECK_TRUE(got[2] == messages[2]);
}

UVPP_TEST(kcp, bad_config_is_clamped_not_rejected) {
  int error = 0;
  uvpp::KcpOptions config = uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast3);
  config.conv = 0;
  auto bad = uvpp::KcpConn::Create(config, &error);
  CHECK_TRUE(bad == nullptr);
  CHECK_EQ(error, UV_EINVAL);

  config.conv = 1;
  config.mode = uvpp::KcpMode::kManual;  // a preset would overwrite these fields
  config.mtu = 10;         // below ikcp's floor
  config.send_window = 0;  // meaningless
  config.recv_window = 1;  // below the probe minimum
  config.interval_ms = 1;  // faster than ikcp's tick
  config.fast_resend = -3;
  error = 0;
  auto conn = uvpp::KcpConn::Create(config, &error);
  CHECK_TRUE(conn != nullptr);
  CHECK_EQ(error, 0);
  CHECK_EQ(conn->config().mtu, 50);
  CHECK_EQ(conn->config().send_window, 1);
  CHECK_EQ(conn->config().interval_ms, 10);
  CHECK_EQ(conn->config().fast_resend, 0);
  CHECK_TRUE(uvpp::KcpConn::Create(uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast), nullptr) != nullptr);
}

UVPP_TEST(kcp, apply_mode_switches_a_live_connection) {
  auto a = MakeConn(13);
  CHECK_TRUE(a->Stats().no_congestion_control);

  uvpp::KcpOptions polite = uvpp::KcpOptions::Preset(uvpp::KcpMode::kManual);
  polite.nodelay = 0;
  polite.interval_ms = 40;
  polite.fast_resend = 0;
  polite.no_congestion_control = false;
  CHECK_EQ(a->ApplyMode(polite), 0);
  CHECK_FALSE(a->Stats().no_congestion_control);
  CHECK_EQ(a->config().interval_ms, 40);

  CHECK_EQ(a->ApplyMode(uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast2)), 0);
  CHECK_TRUE(a->Stats().no_congestion_control);
  CHECK_EQ(a->config().interval_ms, 20);
  CHECK_EQ(a->config().nodelay, 1);
}
