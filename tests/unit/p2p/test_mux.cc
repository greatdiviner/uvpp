// p2p::Mux 测试：多流复用、每流窗口、单流关流、畸形报文。
//
// SPDX-License-Identifier: MIT

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/p2p/p2p_mux.h>

#include "test_framework.h"

namespace {

namespace p2p = uvpp::p2p;

std::vector<std::byte> Bytes(std::uint8_t seed, std::size_t size) {
  std::vector<std::byte> out(size);
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<std::byte>((seed + i) & 0xFF);
  }
  return out;
}

/// 把 from 的所有待发报文喂给 to（单向一趟）。
void PumpOneWay(p2p::Mux& from, p2p::Mux& to) {
  while (from.HasOutbound()) {
    std::vector<std::byte> frame = from.NextOutbound();
    (void)to.OnDatagram(frame);
  }
}

/// 双向往返直到双方都不再有待发报文。
void Pump(p2p::Mux& a, p2p::Mux& b) {
  for (int i = 0; i < 1000; ++i) {
    if (!a.HasOutbound() && !b.HasOutbound()) {
      return;
    }
    PumpOneWay(a, b);
    PumpOneWay(b, a);
  }
}

/// 手工拼一个帧：给"对端违约 / 畸形报文"这类用例用。
std::vector<std::byte> Frame(std::uint8_t type, std::uint32_t stream, std::span<const std::byte> payload,
                             std::uint32_t length_override = 0, bool has_override = false) {
  std::vector<std::byte> out(p2p::kMuxHeaderSize + payload.size());
  out[0] = static_cast<std::byte>(type);
  const std::uint32_t length =
      has_override ? length_override : static_cast<std::uint32_t>(payload.size());
  out[4] = static_cast<std::byte>((stream >> 24) & 0xFF);
  out[5] = static_cast<std::byte>((stream >> 16) & 0xFF);
  out[6] = static_cast<std::byte>((stream >> 8) & 0xFF);
  out[7] = static_cast<std::byte>(stream & 0xFF);
  out[8] = static_cast<std::byte>((length >> 24) & 0xFF);
  out[9] = static_cast<std::byte>((length >> 16) & 0xFF);
  out[10] = static_cast<std::byte>((length >> 8) & 0xFF);
  out[11] = static_cast<std::byte>(length & 0xFF);
  if (!payload.empty()) {
    std::memcpy(out.data() + p2p::kMuxHeaderSize, payload.data(), payload.size());
  }
  return out;
}

/// 写一次并断言成功，返回写进去的字节数（值返回，避免 `CHECK_EQ` 绑到临时 `Result` 上）。
std::size_t Wrote(p2p::Mux& mux, std::uint32_t stream, std::span<const std::byte> data) {
  auto result = mux.Write(stream, data);
  CHECK_TRUE(static_cast<bool>(result));
  return result ? *result : static_cast<std::size_t>(0);
}

/// 读一次并断言成功，返回读到的字节数。
std::size_t ReadSome(p2p::Mux& mux, std::uint32_t stream, std::span<std::byte> out) {
  auto result = mux.Read(stream, out);
  CHECK_TRUE(static_cast<bool>(result));
  return result ? *result : static_cast<std::size_t>(0);
}

/// 一对角色相反、参数相同的 mux：a 是 client，b 是 server。
p2p::MuxOptions ClientOptions() {
  p2p::MuxOptions options;
  options.role = p2p::Role::kClient;
  return options;
}
p2p::MuxOptions ServerOptions() {
  p2p::MuxOptions options;
  options.role = p2p::Role::kServer;
  return options;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 打开 → 写 → 对端 Accept → 读：数据与顺序一致
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, open_write_accept_read_roundtrip) {
  p2p::Mux a(ClientOptions());
  p2p::Mux b(ServerOptions());
  auto stream = a.Open();
  CHECK_TRUE(static_cast<bool>(stream));
  CHECK_TRUE((*stream % 2) == 1);  // 本端开的流是奇数 id

  const std::vector<std::byte> payload = Bytes(0x10, 5000);
  auto written = a.Write(*stream, payload);
  CHECK_TRUE(static_cast<bool>(written));
  CHECK_EQ(*written, payload.size());

  Pump(a, b);
  CHECK_TRUE(b.HasPendingAccept());
  auto accepted = b.Accept();
  CHECK_TRUE(static_cast<bool>(accepted));
  CHECK_EQ(*accepted, *stream);
  CHECK_FALSE(b.HasPendingAccept());
  CHECK_EQ(b.stats().streams_accepted, static_cast<std::uint64_t>(1));

  std::vector<std::byte> received(payload.size());
  std::size_t got = 0;
  while (got < received.size()) {
    auto n = b.Read(*accepted, std::span<std::byte>(received.data() + got, received.size() - got));
    CHECK_TRUE(static_cast<bool>(n));
    CHECK_TRUE(*n > 0);
    got += *n;
  }
  CHECK_TRUE(std::memcmp(received.data(), payload.data(), payload.size()) == 0);
  // 默认 max_datagram=1200、头 12 字节 → 每帧 1188 字节数据，5000 字节要 5 帧。
  CHECK_TRUE(a.stats().frames_out >= 6);  // 5 数据帧 + 至少 1 个 kOpen
}

// ---------------------------------------------------------------------------
// 2. 每流窗口：写满只返回窗口大小的字节数；对端读走后回 kWindow 再续
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, window_credits_gate_the_sender_and_refill_on_read) {
  p2p::MuxOptions options;
  options.window = 64;
  options.max_datagram = 32;  // 每帧 20 字节数据
  p2p::Mux a(options);
  options.role = p2p::Role::kServer;
  p2p::Mux b(options);

  auto stream = a.Open();
  CHECK_TRUE(static_cast<bool>(stream));
  const std::vector<std::byte> payload = Bytes(0x20, 100);

  // 对端窗口 64：只能先写进 64 字节。
  auto first = a.Write(*stream, payload);
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_EQ(*first, static_cast<std::size_t>(64));
  auto full = a.Write(*stream, std::span<const std::byte>(payload.data() + 64, 36));
  CHECK_TRUE(static_cast<bool>(full));
  CHECK_EQ(*full, static_cast<std::size_t>(0));  // 窗口满：0 不是错误

  Pump(a, b);
  auto accepted = b.Accept();
  CHECK_TRUE(static_cast<bool>(accepted));
  CHECK_EQ(b.RecvBuffered(*accepted), static_cast<std::size_t>(64));

  // 读走一半以上（32 = 窗口/2）：B 回一个 kWindow(32)，A 的发送额度回来 32。
  std::vector<std::byte> chunk(32);
  auto read = b.Read(*accepted, chunk);
  CHECK_TRUE(static_cast<bool>(read));
  CHECK_EQ(*read, static_cast<std::size_t>(32));
  Pump(a, b);
  CHECK_EQ(a.SendWindow(*stream), static_cast<std::uint32_t>(32));

  auto second = a.Write(*stream, std::span<const std::byte>(payload.data() + 64, 36));
  CHECK_TRUE(static_cast<bool>(second));
  CHECK_EQ(*second, static_cast<std::size_t>(32));

  // 把第二个 32 字节送到 B，再一次性读尽 64 字节 → 回一个 kWindow(64) → A 的总额度回到 64。
  Pump(a, b);
  std::vector<std::byte> rest(64);
  auto drained = b.Read(*accepted, rest);
  CHECK_TRUE(static_cast<bool>(drained));
  CHECK_EQ(*drained, static_cast<std::size_t>(64));
  Pump(a, b);
  CHECK_EQ(a.SendWindow(*stream), static_cast<std::uint32_t>(64));
}

// ---------------------------------------------------------------------------
// 3. 对端超过窗口：只 Reset 那一条流，同通路别的流照常跑
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, a_window_violation_resets_only_that_stream) {
  p2p::MuxOptions wide;
  wide.window = 4096;  // A 以为对端窗口 4096
  p2p::MuxOptions narrow;
  narrow.window = 32;  // B 实际只宣布 32
  wide.role = p2p::Role::kClient;
  narrow.role = p2p::Role::kServer;
  p2p::Mux a(wide);
  p2p::Mux b(narrow);

  auto s1 = a.Open();
  auto s2 = a.Open();
  CHECK_TRUE(static_cast<bool>(s1));
  CHECK_TRUE(static_cast<bool>(s2));
  Pump(a, b);
  CHECK_TRUE(static_cast<bool>(b.Accept()));
  CHECK_TRUE(static_cast<bool>(b.Accept()));

  // s1：A 按自己的假设连发 64 字节 → B 只给了 32 的窗口 → 违约 → B Reset s1。
  const std::vector<std::byte> big = Bytes(1, 64);
  CHECK_EQ(Wrote(a, *s1, big), static_cast<std::size_t>(64));
  Pump(a, b);
  CHECK_EQ(b.stats().window_violations, static_cast<std::uint64_t>(1));
  CHECK_FALSE(b.StreamExists(*s1));

  // s2 不受影响：小消息照常到达。
  const std::vector<std::byte> small = Bytes(2, 16);
  CHECK_EQ(Wrote(a, *s2, small), static_cast<std::size_t>(16));
  Pump(a, b);
  std::vector<std::byte> out(16);
  auto n = b.Read(*s2, out);
  CHECK_TRUE(static_cast<bool>(n));
  CHECK_EQ(*n, static_cast<std::size_t>(16));
  CHECK_TRUE(std::memcmp(out.data(), small.data(), 16) == 0);

  // 回到 A 侧：s1 已经被 B 的 kReset 关掉，s2 还活着。
  CHECK_FALSE(a.StreamExists(*s1));
  CHECK_TRUE(a.StreamExists(*s2));
}

// ---------------------------------------------------------------------------
// 4. Reset 一条流：对端立刻收到 resets 事件；别的流不受影响
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, reset_closes_one_stream_without_touching_the_other) {
  p2p::Mux a(ClientOptions());
  p2p::Mux b(ServerOptions());
  auto keep = a.Open();
  auto drop = a.Open();
  Pump(a, b);
  CHECK_TRUE(static_cast<bool>(b.Accept()));
  CHECK_TRUE(static_cast<bool>(b.Accept()));

  CHECK_TRUE(static_cast<bool>(a.Reset(*drop, UV_ECANCELED)));
  CHECK_FALSE(a.StreamExists(*drop));
  CHECK_TRUE(a.StreamExists(*keep));
  Pump(a, b);

  const std::vector<std::uint32_t> resets = b.TakeResets();
  CHECK_EQ(resets.size(), static_cast<std::size_t>(1));
  CHECK_EQ(resets[0], *drop);
  CHECK_FALSE(b.StreamExists(*drop));

  // 另一条流仍然可读写。
  const std::vector<std::byte> data = Bytes(9, 12);
  CHECK_EQ(Wrote(a, *keep, data), static_cast<std::size_t>(12));
  Pump(a, b);
  std::vector<std::byte> out(12);
  CHECK_EQ(ReadSome(b, *keep, out), static_cast<std::size_t>(12));
  CHECK_TRUE(std::memcmp(out.data(), data.data(), 12) == 0);
}

// ---------------------------------------------------------------------------
// 5. 半关：Close 只关写方向，对端还能回写；双方都关且读尽后回收
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, close_is_a_half_close_and_stream_is_reaped_when_done) {
  p2p::Mux a(ClientOptions());
  p2p::Mux b(ServerOptions());
  auto stream = a.Open();
  const std::vector<std::byte> request = Bytes(0x30, 20);
  CHECK_EQ(Wrote(a, *stream, request), static_cast<std::size_t>(20));
  CHECK_TRUE(static_cast<bool>(a.Close(*stream)));
  Pump(a, b);

  auto accepted = b.Accept();
  CHECK_TRUE(static_cast<bool>(accepted));
  CHECK_EQ(static_cast<int>(b.StateOf(*accepted).value()), static_cast<int>(p2p::StreamState::kRemoteFin));

  // B 读尽数据后流还在（它这一半没关）。
  std::vector<std::byte> in(32);
  CHECK_EQ(ReadSome(b, *accepted, in), static_cast<std::size_t>(20));
  CHECK_TRUE(b.StreamExists(*accepted));

  // B 回写仍然有效（A 只是关了写，读还开着）。
  const std::vector<std::byte> response = Bytes(0x40, 30);
  CHECK_EQ(Wrote(b, *accepted, response), static_cast<std::size_t>(30));
  Pump(a, b);
  std::vector<std::byte> out(32);
  CHECK_EQ(ReadSome(a, *stream, out), static_cast<std::size_t>(30));

  // A 已经半关：再写是 UV_EPIPE。
  CHECK_EQ(a.Write(*stream, request).error(), UV_EPIPE);

  // B 也关：两边都关且数据读尽 → 双方的流都在各自 Close/Pump 时回收。
  CHECK_TRUE(static_cast<bool>(b.Close(*accepted)));
  CHECK_EQ(b.stats().streams_closed, static_cast<std::uint64_t>(1));
  CHECK_FALSE(b.StreamExists(*accepted));
  Pump(a, b);
  CHECK_FALSE(a.StreamExists(*stream));
  CHECK_EQ(a.stats().streams_closed, static_cast<std::uint64_t>(1));
}

// ---------------------------------------------------------------------------
// 6. 未知流的数据帧：回 kReset(UV_ENOENT)，不计入别的流
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, data_for_an_unknown_stream_is_answered_with_reset) {
  p2p::Mux b;
  const std::vector<std::byte> data = Bytes(5, 8);
  // 一条本端从没见过的偶数流来了数据（对端的 kReset 还在路上时就会发生）。
  auto rc = b.OnDatagram(Frame(2, 2, data));
  CHECK_TRUE(static_cast<bool>(rc));
  CHECK_EQ(b.stats().unknown_stream, static_cast<std::uint64_t>(1));
  CHECK_EQ(b.streams(), static_cast<std::size_t>(0));

  // 回的帧必须是 kReset(UV_ENOENT)，且原样带着那个流号。
  CHECK_TRUE(b.HasOutbound());
  const std::vector<std::byte> reply = b.NextOutbound();
  CHECK_EQ(reply.size(), static_cast<std::size_t>(p2p::kMuxHeaderSize + 4));
  CHECK_EQ(static_cast<int>(reply[0]), static_cast<int>(p2p::FrameType::kReset));
  CHECK_EQ(static_cast<int>(b.OnDatagram(Frame(2, 2, data)).error()), 0);  // 再来一次同样回应
}

// ---------------------------------------------------------------------------
// 7. 畸形报文：短包、长度不符、未知类型、保留位非 0、stream 0、对端开奇数流
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, malformed_datagrams_are_rejected_without_touching_state) {
  p2p::Mux mux;
  const std::vector<std::byte> empty;

  auto too_short = mux.OnDatagram(std::span<const std::byte>(empty));
  CHECK_EQ(too_short.error(), UV_EPROTO);
  CHECK_EQ(mux.stats().malformed, static_cast<std::uint64_t>(1));

  auto bad_length = mux.OnDatagram(Frame(2, 2, Bytes(1, 4), 99, /*has_override=*/true));
  CHECK_EQ(bad_length.error(), UV_EPROTO);

  auto unknown_type = mux.OnDatagram(Frame(9, 2, empty));
  CHECK_EQ(unknown_type.error(), UV_EPROTO);

  std::vector<std::byte> flag_set = Frame(2, 2, Bytes(1, 4));
  flag_set[1] = std::byte{1};
  CHECK_EQ(mux.OnDatagram(flag_set).error(), UV_EPROTO);

  auto stream_zero = mux.OnDatagram(Frame(2, 0, Bytes(1, 4)));
  CHECK_EQ(stream_zero.error(), UV_EPROTO);

  // 对端只能开偶数流；奇数流的 kOpen 是畸形的。
  std::vector<std::byte> payload(4, std::byte{0});
  payload[3] = std::byte{64};
  auto odd_open = mux.OnDatagram(Frame(1, 3, payload));
  CHECK_EQ(odd_open.error(), UV_EPROTO);

  CHECK_EQ(mux.stats().malformed, static_cast<std::uint64_t>(6));
  CHECK_EQ(mux.streams(), static_cast<std::size_t>(0));  // 一个畸形报文也没建出流来
}

// ---------------------------------------------------------------------------
// 8. 流数上限：Open 返回 UV_EMFILE；对端开超了被 kReset
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, max_streams_caps_open_and_refuses_peer_opens) {
  p2p::MuxOptions tiny;
  tiny.max_streams = 2;
  tiny.role = p2p::Role::kClient;
  p2p::Mux a(tiny);
  tiny.role = p2p::Role::kServer;
  p2p::Mux b(tiny);

  CHECK_TRUE(static_cast<bool>(a.Open()));
  CHECK_TRUE(static_cast<bool>(a.Open()));
  auto third = a.Open();
  CHECK_EQ(third.error(), UV_EMFILE);

  // 对端（b）已经开了 2 条，a 再对它开第 3 条：a 的 Open 会先被自己的上限挡住；
  // 造一个"对方不守上限"的场面：直接用大上限的 mux 给 tiny 的开 3 条。
  p2p::MuxOptions big;
  big.max_streams = 16;
  big.role = p2p::Role::kClient;
  p2p::Mux c(big);
  (void)c.Open();
  (void)c.Open();
  (void)c.Open();
  Pump(c, b);
  CHECK_TRUE(b.HasPendingAccept());
  CHECK_EQ(b.stats().streams_accepted, static_cast<std::uint64_t>(0));
  // b 只接受了前两条（容量 2），第三条被 kReset 回去 → c 收到后那条流消失。
  CHECK_EQ(b.streams(), static_cast<std::size_t>(2));
  CHECK_TRUE(static_cast<bool>(b.Accept()));
  CHECK_TRUE(static_cast<bool>(b.Accept()));
  CHECK_FALSE(b.HasPendingAccept());
  CHECK_TRUE(static_cast<bool>(c.TakeResets().size() == 1));
}

// ---------------------------------------------------------------------------
// 窗口背压：暂停补额 → 对端发送额度耗尽停发 → 恢复后一次性 WindowUpdate
// ---------------------------------------------------------------------------

UVPP_TEST(p2p_mux, receive_pause_withholds_window_updates_until_resumed) {
  p2p::MuxOptions opts;
  opts.window = 8;  // 小窗口便于把额度打满
  opts.max_datagram = 64;
  opts.role = p2p::Role::kClient;
  p2p::Mux sender(opts);
  opts.role = p2p::Role::kServer;
  p2p::Mux receiver(opts);
  auto a = sender.Open();
  CHECK_TRUE(static_cast<bool>(a));
  Pump(sender, receiver);
  auto accepted = receiver.Accept();
  CHECK_TRUE(static_cast<bool>(accepted));
  const std::uint32_t stream = *accepted;

  const std::string first8 = "12345678";
  auto w1 = sender.Write(stream, std::span<const std::byte>(
                                     reinterpret_cast<const std::byte*>(first8.data()), first8.size()));
  CHECK_TRUE(static_cast<bool>(w1));
  CHECK_EQ(*w1, std::size_t{8});
  Pump(sender, receiver);
  CHECK_EQ(receiver.RecvBuffered(stream), std::size_t{8});
  // No credit left at the sender: Write must accept 0 bytes (pause, not error).
  const std::string more = "abcdefgh";
  auto blocked = sender.Write(stream, std::span<const std::byte>(
                                        reinterpret_cast<const std::byte*>(more.data()), more.size()));
  CHECK_TRUE(static_cast<bool>(blocked));
  CHECK_EQ(*blocked, std::size_t{0});
  CHECK_EQ(sender.SendWindow(stream), std::uint32_t{0});

  // Receiver reads everything while paused: credits accumulate but no kWindow
  // is emitted, so the upstream stays throttled.
  CHECK_TRUE(static_cast<bool>(receiver.PauseReceive(stream)));
  CHECK_TRUE(receiver.ReceivePaused(stream));
  std::byte sink[8];
  auto r1 = receiver.Read(stream, sink);
  CHECK_TRUE(static_cast<bool>(r1));
  CHECK_EQ(*r1, std::size_t{8});
  CHECK_EQ(receiver.PendingWindow(stream), std::uint32_t{8});
  CHECK_FALSE(receiver.HasOutbound());
  Pump(receiver, sender);
  CHECK_EQ(sender.SendWindow(stream), std::uint32_t{0});
  auto still_blocked = sender.Write(stream, std::span<const std::byte>(
                                              reinterpret_cast<const std::byte*>(more.data()), more.size()));
  CHECK_TRUE(static_cast<bool>(still_blocked));
  CHECK_EQ(*still_blocked, std::size_t{0});

  // Resume flushes one aggregate WindowUpdate; the sender can send again.
  CHECK_TRUE(static_cast<bool>(receiver.ResumeReceive(stream)));
  CHECK_FALSE(receiver.ReceivePaused(stream));
  CHECK_EQ(receiver.PendingWindow(stream), std::uint32_t{0});
  CHECK_TRUE(receiver.HasOutbound());
  Pump(receiver, sender);
  CHECK_EQ(sender.SendWindow(stream), std::uint32_t{8});
  auto resumed = sender.Write(stream, std::span<const std::byte>(
                                          reinterpret_cast<const std::byte*>(more.data()), more.size()));
  CHECK_TRUE(static_cast<bool>(resumed));
  CHECK_EQ(*resumed, std::size_t{8});
  CHECK_EQ(receiver.stats().window_updates_sent, static_cast<std::uint64_t>(1));
  CHECK_EQ(sender.stats().window_updates_received, static_cast<std::uint64_t>(1));

  // Unknown stream and manual pause without a read are harmless error paths.
  CHECK_EQ(receiver.PauseReceive(999).error(), UV_ENOENT);
  CHECK_EQ(receiver.ResumeReceive(999).error(), UV_ENOENT);
  CHECK_FALSE(receiver.ReceivePaused(999));
}
