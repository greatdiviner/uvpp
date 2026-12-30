// uvpp - 信令可靠性与安全护栏测试（PLAN-SIGNALING §14 L8）。
//
// 覆盖：上行幂等单次生效、序号窗口内补 / 窗口外 resync、三档限流与 retry_after、
// nonce 重放拒绝、日志脱敏与 trace_id 贯穿。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/guard.h>
#include <uvpp/signaling/reliability.h>

#include "test_framework.h"

#include <chrono>
#include <string>

namespace uvpp {
namespace signaling {
namespace {

wire::TenantPacket MakeTenantPacket(std::string msg_id, std::uint64_t seq,
                                    std::string payload = "payload-secret") {
  wire::TenantPacket packet;
  packet.header.tenant_id = "tenant-a";
  packet.header.tenant_msg_type = "chat.message";
  packet.header.client_msg_id = std::move(msg_id);
  packet.header.tenant_seq = seq;
  packet.payload = std::move(payload);
  return packet;
}

// ---------------------------------------------------------------------------
// 键名
// ---------------------------------------------------------------------------

UVPP_TEST(SignalingReliabilityKeys, BuildsProcessedAndNonceKeys) {
  ReliabilityKeys keys;
  CHECK_EQ(keys.Processed("msg-1"), std::string("sig:processed:msg-1"));
  CHECK_EQ(keys.Nonce("abcdef0123456789"), std::string("sig:nonce:abcdef0123456789"));

  ReliabilityKeys custom;
  custom.prefix = "sigx";
  CHECK_EQ(custom.Processed("m"), std::string("sigx:processed:m"));
}

// ---------------------------------------------------------------------------
// 上行幂等
// ---------------------------------------------------------------------------

UVPP_TEST(SignalingIdempotency, DuplicateClientMsgIdTakesEffectOnce) {
  MemoryIdempotencyStore store;

  auto first = store.Begin("msg-1", 1000);
  CHECK(first.state == IdempotencyState::kNew);
  CHECK_TRUE(first.should_process());
  store.Commit("msg-1", "ok-1", 1000);

  auto second = store.Begin("msg-1", 1500);
  CHECK(second.state == IdempotencyState::kDuplicate);
  CHECK_FALSE(second.should_process());
  CHECK_EQ(second.result, std::string("ok-1"));
  CHECK_EQ(store.stats().duplicates, std::uint64_t{1});
  CHECK_EQ(store.size(), std::size_t{1});
}

UVPP_TEST(SignalingIdempotency, InFlightAndAbortAllowsRetry) {
  MemoryIdempotencyStore store;
  auto first = store.Begin("msg-2", 1000);
  CHECK(first.state == IdempotencyState::kNew);

  auto concurrent = store.Begin("msg-2", 1010);
  CHECK(concurrent.state == IdempotencyState::kInFlight);
  CHECK_GE(concurrent.retry_after_ms, 1u);

  store.Abort("msg-2");
  auto retry = store.Begin("msg-2", 1020);
  CHECK(retry.state == IdempotencyState::kNew);
}

UVPP_TEST(SignalingIdempotency, InFlightExpiresAndAllowsNewAttempt) {
  IdempotencyOptions options;
  options.in_flight_ttl = std::chrono::milliseconds(50);
  MemoryIdempotencyStore store(options);

  CHECK(store.Begin("msg-3", 1000).state == IdempotencyState::kNew);
  CHECK(store.Begin("msg-3", 1040).state == IdempotencyState::kInFlight);
  CHECK(store.Begin("msg-3", 1060).state == IdempotencyState::kNew);
}

UVPP_TEST(SignalingIdempotency, PurgeExpiredHonorsTtl) {
  IdempotencyOptions options;
  options.ttl = std::chrono::milliseconds(100);
  MemoryIdempotencyStore store(options);

  CHECK(store.Begin("msg-4", 1000).state == IdempotencyState::kNew);
  store.Commit("msg-4", "r", 1000);
  CHECK(store.Begin("msg-4", 1050).state == IdempotencyState::kDuplicate);

  CHECK_EQ(store.PurgeExpired(1200), std::size_t{1});
  CHECK(store.Begin("msg-4", 1201).state == IdempotencyState::kNew);
}

UVPP_TEST(SignalingIdempotency, MaxEntriesEvictsOldest) {
  IdempotencyOptions options;
  options.max_entries = 2;
  MemoryIdempotencyStore store(options);

  const char* ids[] = {"a", "b", "c"};
  for (const char* id : ids) {
    CHECK(store.Begin(id, 1000).state == IdempotencyState::kNew);
    store.Commit(id, "r", 1000);
  }
  CHECK_EQ(store.size(), std::size_t{2});
  CHECK_GE(store.stats().evicted, std::uint64_t{1});
}

// ---------------------------------------------------------------------------
// 序号窗口
// ---------------------------------------------------------------------------

UVPP_TEST(SignalingSeqWindow, InOrderDuplicateAndGap) {
  SeqWindow window;

  CHECK(window.Observe("t/peer", 1, 1000).event == SeqEvent::kInOrder);
  auto advance = window.Observe("t/peer", 2, 1001);
  CHECK(advance.event == SeqEvent::kInOrder);
  CHECK_EQ(advance.expected, std::uint64_t{3});

  auto duplicate = window.Observe("t/peer", 1, 1002);
  CHECK(duplicate.event == SeqEvent::kDuplicate);
  CHECK_FALSE(duplicate.accepted);

  auto gap = window.Observe("t/peer", 5, 1003);
  CHECK(gap.event == SeqEvent::kGap);
  CHECK_EQ(gap.missing_from, std::uint64_t{3});
  CHECK_EQ(gap.missing_count, std::uint64_t{2});
  CHECK_FALSE(gap.accepted);

  // 补拉后按顺序接上。
  CHECK(window.Observe("t/peer", 3, 1004).event == SeqEvent::kInOrder);
  CHECK(window.Observe("t/peer", 4, 1005).event == SeqEvent::kInOrder);
  auto healed = window.Observe("t/peer", 5, 1006);
  CHECK(healed.event == SeqEvent::kInOrder);
  CHECK_EQ(healed.last_delivered, std::uint64_t{5});
}

UVPP_TEST(SignalingSeqWindow, TooOldRequiresResyncUntilReset) {
  SeqWindowOptions options;
  options.window_frames = 4;
  SeqWindow window(options);

  for (std::uint64_t seq = 1; seq <= 10; ++seq) {
    CHECK(window.Observe("s", seq, 1000 + seq).event == SeqEvent::kInOrder);
  }
  // 1 已滑出窗口 → 无法补拉，只能 resync。
  auto stale = window.Observe("s", 1, 1100);
  CHECK(stale.event == SeqEvent::kResyncRequired);
  CHECK_TRUE(stale.resync_required);
  CHECK_TRUE(window.RequiresResync("s"));

  // resync 标志持续生效，即使序号正确也拒绝。
  CHECK(window.Observe("s", 11, 1101).event == SeqEvent::kResyncRequired);

  window.ResetScope("s", 11);
  CHECK_FALSE(window.RequiresResync("s"));
  CHECK(window.Observe("s", 11, 1102).event == SeqEvent::kInOrder);
}

UVPP_TEST(SignalingSeqWindow, HugeJumpBeyondWindowRequiresResync) {
  SeqWindowOptions options;
  options.window_frames = 8;
  SeqWindow window(options);

  CHECK(window.Observe("s", 1, 1000).event == SeqEvent::kInOrder);
  auto jump = window.Observe("s", 100, 1001);
  CHECK(jump.event == SeqEvent::kResyncRequired);
  CHECK_TRUE(window.RequiresResync("s"));
}

UVPP_TEST(SignalingSeqWindow, ScopesAreIndependentAndExpire) {
  SeqWindowOptions options;
  options.ttl = std::chrono::milliseconds(100);
  SeqWindow window(options);

  CHECK(window.Observe("a", 1, 1000).event == SeqEvent::kInOrder);
  CHECK(window.Observe("b", 1, 1000).event == SeqEvent::kInOrder);
  CHECK(window.Observe("a", 2, 1001).event == SeqEvent::kInOrder);

  std::uint64_t last = 0;
  CHECK_TRUE(window.LastDelivered("a", &last));
  CHECK_EQ(last, std::uint64_t{2});
  CHECK_TRUE(window.LastDelivered("b", &last));
  CHECK_EQ(last, std::uint64_t{1});

  // TTL 内继续推进：a 正常接续，b 的 1 仍是窗口内重复。
  CHECK(window.Observe("a", 3, 1050).event == SeqEvent::kInOrder);
  CHECK(window.Observe("b", 1, 1050).event == SeqEvent::kDuplicate);
  CHECK_EQ(window.scope_count(), std::size_t{2});

  // 两个作用域都空闲超 TTL 后被回收；a 再出现时按新作用域从 first_seq 起算。
  CHECK(window.Observe("a", 1, 1200).event == SeqEvent::kInOrder);
  CHECK_EQ(window.scope_count(), std::size_t{1});
}

UVPP_TEST(SignalingSeqWindow, InvalidZeroSeqRejected) {
  SeqWindow window;
  CHECK(window.Observe("s", 0, 1000).event == SeqEvent::kInvalid);
  CHECK_FALSE(window.RequiresResync("s"));
  CHECK(window.Observe("s", 1, 1001).event == SeqEvent::kInOrder);
}

// ---------------------------------------------------------------------------
// 三档限流
// ---------------------------------------------------------------------------

UVPP_TEST(SignalingRateLimiter, ConnectionTierLimitsAndRecovers) {
  ThreeTierRateLimitOptions options;
  options.connection = TierRateLimit{10.0, 2.0};
  options.tenant = TierRateLimit{1000.0, 1000.0};
  options.server = TierRateLimit{100000.0, 100000.0};
  ThreeTierRateLimiter limiter(options);

  CHECK(limiter.Allow("conn-1", "tenant-a", 1000).allowed);
  CHECK(limiter.Allow("conn-1", "tenant-a", 1000).allowed);

  auto denied = limiter.Allow("conn-1", "tenant-a", 1000);
  CHECK_FALSE(denied.allowed);
  CHECK(denied.tier == GuardTier::kConnection);
  CHECK_EQ(static_cast<std::uint32_t>(denied.code),
           static_cast<std::uint32_t>(wire::ErrorCode::kRateLimited));
  // 缺 1 个令牌、10/s → 100 ms。
  CHECK_EQ(denied.retry_after_ms, 100u);

  // 100 ms 后补满一个令牌。
  CHECK(limiter.Allow("conn-1", "tenant-a", 1100).allowed);

  // 另一条连接不受影响（每连接独立桶）。
  CHECK(limiter.Allow("conn-2", "tenant-a", 1100).allowed);
  CHECK_EQ(limiter.stats().limited_connection, std::uint64_t{1});
}

UVPP_TEST(SignalingRateLimiter, TenantTierIsPerTenant) {
  ThreeTierRateLimitOptions options;
  options.connection = TierRateLimit{1000.0, 1000.0};
  options.tenant = TierRateLimit{10.0, 1.0};
  options.server = TierRateLimit{1000.0, 1000.0};
  ThreeTierRateLimiter limiter(options);

  CHECK(limiter.Allow("c1", "tenant-a", 500).allowed);

  auto tenant_denied = limiter.Allow("c2", "tenant-a", 500);
  CHECK_FALSE(tenant_denied.allowed);
  CHECK(tenant_denied.tier == GuardTier::kTenant);
  CHECK_EQ(tenant_denied.retry_after_ms, 100u);

  // 另一个租户的桶是独立的。
  CHECK(limiter.Allow("c3", "tenant-b", 500).allowed);
  CHECK_EQ(limiter.stats().limited_tenant, std::uint64_t{1});
}

UVPP_TEST(SignalingRateLimiter, ServerTierCapsNodeWideRate) {
  ThreeTierRateLimitOptions options;
  options.connection = TierRateLimit{1000.0, 1000.0};
  options.tenant = TierRateLimit{1000.0, 1000.0};
  options.server = TierRateLimit{10.0, 1.0};
  ThreeTierRateLimiter limiter(options);

  CHECK(limiter.Allow("c1", "tenant-a", 500).allowed);
  auto denied = limiter.Allow("c2", "tenant-b", 500);
  CHECK_FALSE(denied.allowed);
  CHECK(denied.tier == GuardTier::kServer);
  CHECK_EQ(denied.retry_after_ms, 100u);
  CHECK_EQ(limiter.stats().limited_server, std::uint64_t{1});
}

UVPP_TEST(SignalingRateLimiter, EmptyKeysSkipTheirTier) {
  ThreeTierRateLimitOptions options;
  options.connection = TierRateLimit{0.0, 0.0};
  options.tenant = TierRateLimit{0.0, 0.0};
  options.server = TierRateLimit{1000.0, 1000.0};
  ThreeTierRateLimiter limiter(options);

  CHECK(limiter.AllowServer(1000).allowed);
  // 空 connection/tenant key 不建桶、不扣减。
  CHECK_EQ(limiter.connection_key_count(), std::size_t{0});
  CHECK_EQ(limiter.tenant_key_count(), std::size_t{0});

  // 显式给 key 时按 0 容量拒绝。
  CHECK_FALSE(limiter.AllowConnection("c1", 1000).allowed);
  CHECK_EQ(limiter.connection_key_count(), std::size_t{1});
}

UVPP_TEST(SignalingRateLimiter, EvictsBucketsBeyondLimit) {
  ThreeTierRateLimitOptions options;
  options.max_connection_keys = 2;
  ThreeTierRateLimiter limiter(options);

  for (int i = 0; i < 5; ++i) {
    limiter.Allow("conn-" + std::to_string(i), "tenant-a", 1000 + static_cast<std::uint64_t>(i));
  }
  CHECK(limiter.connection_key_count() <= std::size_t{2});
  CHECK_GE(limiter.stats().evicted, std::uint64_t{1});
}

// ---------------------------------------------------------------------------
// nonce 防重放
// ---------------------------------------------------------------------------

UVPP_TEST(SignalingNonceGuard, FreshThenReplay) {
  NonceReplayGuard guard;
  const std::string nonce = "0123456789abcdef0123456789abcdef";

  auto fresh = guard.Check(nonce, 1'000'000);
  CHECK(fresh.state == NonceState::kFresh);
  CHECK_TRUE(fresh.accepted());
  CHECK_EQ(fresh.expires_at_ms, std::uint64_t{1'000'000 + 300'000});

  auto replay = guard.Check(nonce, 1'000'100);
  CHECK(replay.state == NonceState::kReplay);
  CHECK_TRUE(replay.replay());
  CHECK_GE(replay.retry_after_ms, 1u);
  CHECK_EQ(guard.stats().replays, std::uint64_t{1});
}

UVPP_TEST(SignalingNonceGuard, ExpiredAndInvalid) {
  NonceGuardOptions options;
  options.window = std::chrono::milliseconds(1000);
  NonceReplayGuard guard(options);

  const std::string nonce = "0123456789abcdef";
  CHECK(guard.Check(nonce, 10'000).state == NonceState::kFresh);

  // 超窗后同一 nonce 可重新登记（原记录已过期）。
  CHECK(guard.Check(nonce, 12'000).state == NonceState::kFresh);

  CHECK(guard.Check("", 12'000).state == NonceState::kInvalid);
  CHECK(guard.Check("short", 12'000).state == NonceState::kInvalid);
  CHECK_GE(guard.stats().invalid, std::uint64_t{2});
}

UVPP_TEST(SignalingNonceGuard, TimestampSkewBeyondWindowIsExpired) {
  NonceGuardOptions options;
  options.window = std::chrono::milliseconds(5 * 60 * 1000);
  NonceReplayGuard guard(options);
  const std::string nonce = "fedcba9876543210";

  CHECK(guard.CheckAt(nonce, 1'000'000, 1'000'000 + 300'001).state == NonceState::kExpired);
  CHECK(guard.CheckAt(nonce, 1'000'001 + 300'000, 1'000'000).state == NonceState::kExpired);
  CHECK(guard.CheckAt(nonce, 1'000'000, 1'000'000 + 299'000).state == NonceState::kFresh);
  CHECK(guard.CheckAt(nonce, 1'000'000, 1'000'000).state == NonceState::kReplay);
}

// ---------------------------------------------------------------------------
// trace_id 与脱敏
// ---------------------------------------------------------------------------

UVPP_TEST(SignalingTrace, GenerateParseRoundtrip) {
  const auto trace = TraceIds::New(42);
  CHECK_EQ(trace.trace_id.size(), std::size_t{32});
  CHECK_EQ(trace.span_id.size(), std::size_t{16});

  const auto formatted = TraceIds::Format(trace);
  CHECK_FALSE(formatted.empty());

  const auto parsed = TraceIds::Parse(trace.trace_id + "/" + trace.span_id);
  CHECK_TRUE(parsed.has_value());
  if (parsed.has_value()) {
    CHECK_EQ(parsed->trace_id, trace.trace_id);
    CHECK_EQ(parsed->span_id, trace.span_id);
  }

  const auto traceparent = TraceIds::ToTraceparent(trace);
  CHECK_EQ(traceparent.size(), std::size_t{55});
  const auto from_w3c = TraceIds::Parse(traceparent);
  CHECK_TRUE(from_w3c.has_value());
  if (from_w3c.has_value()) {
    CHECK_EQ(from_w3c->trace_id, trace.trace_id);
    CHECK_EQ(from_w3c->span_id, trace.span_id);
    CHECK_EQ(from_w3c->flags, std::uint8_t{1});
  }

  CHECK_FALSE(TraceIds::Parse("not-a-trace").has_value());
  CHECK_FALSE(TraceIds::Parse("zzzz/1234").has_value());

  TraceContext empty;
  CHECK_TRUE(TraceIds::Format(empty).empty());
  const auto ensured = TraceIds::Ensure(empty, trace);
  CHECK_EQ(ensured.trace_id, trace.trace_id);
  CHECK_EQ(ensured.span_id, trace.span_id);
}

UVPP_TEST(SignalingRedactor, PeerHashIsStableAndSalted) {
  LogRedactor plain("");
  LogRedactor salted("tenant-a-salt");

  const std::string first = plain.Peer("peer-1234567890");
  CHECK_EQ(first, plain.Peer("peer-1234567890"));
  CHECK_EQ(first.rfind("peer#", 0), std::size_t{0});
  CHECK_EQ(first.size(), std::size_t{5 + 16});
  CHECK_EQ(first.find("peer-1234567890"), std::string::npos);

  CHECK(first != salted.Peer("peer-1234567890"));
  CHECK_EQ(plain.Peer(""), std::string("peer#-"));
  CHECK_EQ(plain.Session("sess-abc").rfind("sess#", 0), std::size_t{0});
}

UVPP_TEST(SignalingRedactor, PacketSummaryNeverLeaksPayload) {
  LogRedactor redactor("salt");
  wire::Packet packet;
  packet.header.type = wire::PacketType::kTenantMessage;
  packet.header.tenant_id = "tenant-a";
  packet.header.trace_id = TraceIds::New(7).trace_id;
  packet.payload = "top-secret-payload";

  const std::string summary = redactor.PacketSummary(packet);
  CHECK(summary.find("TenantMessage") != std::string::npos);
  CHECK(summary.find("bytes=18") != std::string::npos);
  CHECK(summary.find("tenant=tenant-a") != std::string::npos);
  CHECK(summary.find("trace_id=") != std::string::npos);
  CHECK_EQ(summary.find("top-secret-payload"), std::string::npos);

  auto tenant = MakeTenantPacket("client-msg-1", 7, "another-secret");
  const std::string tenant_summary = redactor.TenantPacketSummary(tenant);
  CHECK(tenant_summary.find("seq=7") != std::string::npos);
  CHECK(tenant_summary.find("chat.message") != std::string::npos);
  CHECK_EQ(tenant_summary.find("another-secret"), std::string::npos);
  CHECK_EQ(tenant_summary.find("client-msg-1"), std::string::npos);
}

// ---------------------------------------------------------------------------
// 组合准入流水线
// ---------------------------------------------------------------------------

UVPP_TEST(SignalingGuard, RegisterAdmissionRateThenNonce) {
  GuardOptions options;
  options.rate_limit.connection = TierRateLimit{1000.0, 2.0};
  options.rate_limit.tenant = TierRateLimit{1000.0, 1000.0};
  options.rate_limit.server = TierRateLimit{100000.0, 100000.0};
  SignalingGuard guard(options);

  const std::string nonce = "0123456789abcdef0123456789abcdef";
  auto first = guard.AdmitRegister("conn-1", "tenant-a", nonce, 1000, 1000);
  CHECK_TRUE(first.allowed);
  CHECK_EQ(first.error.code, static_cast<std::uint32_t>(wire::ErrorCode::kUnspecified));

  auto replay = guard.AdmitRegister("conn-1", "tenant-a", nonce, 1000, 1000);
  CHECK_FALSE(replay.allowed);
  CHECK_TRUE(replay.nonce_replayed());
  CHECK_EQ(replay.error.code, static_cast<std::uint32_t>(wire::ErrorCode::kPeerAuthFailed));
  CHECK_TRUE(replay.error.retryable);

  auto limited = guard.AdmitRegister("conn-1", "tenant-a", "another-nonce-000000", 1000, 1000);
  CHECK_FALSE(limited.allowed);
  CHECK_TRUE(limited.rate_limited());
  CHECK_EQ(limited.error.code, static_cast<std::uint32_t>(wire::ErrorCode::kRateLimited));
  CHECK_GE(limited.error.retry_after_ms, 1u);
}

UVPP_TEST(SignalingGuard, TenantPacketDeduplicatesAndHealsGap) {
  SignalingGuard guard;

  auto first = guard.OnTenantPacket("tenant-a/peer-1", MakeTenantPacket("m1", 1), 1000);
  CHECK_TRUE(first.process);
  guard.CompleteTenantPacket("m1", "ok-1", 1000);

  auto duplicate = guard.OnTenantPacket("tenant-a/peer-1", MakeTenantPacket("m1", 1), 1001);
  CHECK_FALSE(duplicate.process);
  CHECK_TRUE(duplicate.duplicate);
  CHECK_EQ(duplicate.idempotency.result, std::string("ok-1"));

  auto second = guard.OnTenantPacket("tenant-a/peer-1", MakeTenantPacket("m2", 2), 1002);
  CHECK_TRUE(second.process);

  auto gap = guard.OnTenantPacket("tenant-a/peer-1", MakeTenantPacket("m4", 4), 1003);
  CHECK_FALSE(gap.process);
  CHECK_TRUE(gap.gap);
  CHECK_EQ(gap.seq.missing_from, std::uint64_t{3});
  CHECK_EQ(gap.seq.missing_count, std::uint64_t{1});

  // 缺口里的 m3 先补上，再重放 m4：两者都按序生效。
  auto backfill = guard.OnTenantPacket("tenant-a/peer-1", MakeTenantPacket("m3", 3), 1004);
  CHECK_TRUE(backfill.process);
  auto replayed = guard.OnTenantPacket("tenant-a/peer-1", MakeTenantPacket("m4", 4), 1005);
  CHECK_TRUE(replayed.process);
  CHECK_EQ(replayed.seq.last_delivered, std::uint64_t{4});
}

UVPP_TEST(SignalingGuard, TenantPacketResyncWhenWindowMissed) {
  SeqWindowOptions seq_options;
  seq_options.window_frames = 2;
  GuardOptions options;
  options.seq = seq_options;
  SignalingGuard guard(options);

  for (std::uint64_t seq = 1; seq <= 6; ++seq) {
    auto outcome = guard.OnTenantPacket("s", MakeTenantPacket("m" + std::to_string(seq), seq),
                                        1000 + seq);
    CHECK_TRUE(outcome.process);
  }

  auto stale = guard.OnTenantPacket("s", MakeTenantPacket("m-old", 1), 1100);
  CHECK_FALSE(stale.process);
  CHECK_TRUE(stale.resync_required);
  CHECK_EQ(stale.error.code, static_cast<std::uint32_t>(wire::ErrorCode::kSessionInvalid));
  CHECK_TRUE(guard.RequiresResync("s"));

  guard.ResyncScope("s", 7);
  CHECK_FALSE(guard.RequiresResync("s"));
  auto resumed = guard.OnTenantPacket("s", MakeTenantPacket("m7", 7), 1200);
  CHECK_TRUE(resumed.process);
}

UVPP_TEST(SignalingGuard, InFlightDuplicateReportsRetryAfter) {
  SignalingGuard guard;
  auto first = guard.OnTenantPacket("s", MakeTenantPacket("m1", 1), 1000);
  CHECK_TRUE(first.process);

  // 相同 msg_id + 相同 seq：幂等层先命中「处理中」。
  auto concurrent = guard.OnTenantPacket("s", MakeTenantPacket("m1", 1), 1001);
  CHECK_FALSE(concurrent.process);
  CHECK_FALSE(concurrent.duplicate);
  CHECK_GE(concurrent.error.retry_after_ms, 1u);

  guard.FailTenantPacket("m1");
  auto retry = guard.OnTenantPacket("s", MakeTenantPacket("m1", 1), 1002);
  // 幂等占位已释放，但序号 1 已交付 → 按重复丢弃（不重复生效）。
  CHECK_FALSE(retry.process);
  CHECK_TRUE(retry.duplicate);
}

}  // namespace
}  // namespace signaling
}  // namespace uvpp
