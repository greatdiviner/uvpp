// v5.105.0: signaling push delivery pipeline (PLAN-SIGNALING §14 L6).
//
// Covers the OFF-build core (memory ports):
//   1. single-peer push fields/flags and request validation;
//   2. room fan-out dedup + one batched route lookup -> per-node aggregation,
//      same push_id ACK ledger keyed per peer;
//   3. disconnected stream / failed send -> sig:deliver fallback, replay on
//      reconnect, UV_ENOTCONN keeps fallback intact;
//   4. ACK timeout retry resends the same push_id/body, duplicate ACK is
//      idempotent, failed retry queues fallback;
//   5. memory fallback store strict limit drops oldest and removes by id;
//   6. LocalPushDispatcher backpressure wiring through AccessConnection:
//      critical evicts oldest droppable, droppable drop-new without a victim,
//      hard-water rejection, offline/malformed and draining counters.

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::AccessConnection;
using uvpp::signaling::AccessOptions;
using uvpp::signaling::AccessServer;
using uvpp::signaling::LocalPushBatchResult;
using uvpp::signaling::LocalPushDispatcher;
using uvpp::signaling::MemoryPushFallbackStore;
using uvpp::signaling::MemoryPushNodeTransport;
using uvpp::signaling::MemoryPushRoomMemberProvider;
using uvpp::signaling::MemoryPushRouteResolver;
using uvpp::signaling::PushAckLedger;
using uvpp::signaling::PushAckOptions;
using uvpp::signaling::PushCoordinator;
using uvpp::signaling::PushDeliveryKeys;
using uvpp::signaling::PushDeliveryOptions;
using uvpp::signaling::PushFallbackEntry;
using uvpp::signaling::PushFlushResult;
using uvpp::signaling::PushNodeBatch;
using uvpp::signaling::PushRedeliveryReport;
using uvpp::signaling::PushRequest;
using uvpp::signaling::PushResponse;
using uvpp::signaling::PushTargetKind;
using namespace uvpp::signaling::wire;

class LoopFixture {
 public:
  explicit LoopFixture(const char* name = "uvpp.test.push_delivery") : thread_(name) {}
  int Start() { return thread_.Start(); }
  Loop* loop() const noexcept { return thread_.loop(); }
  bool RunInLoopSync(const std::function<void()>& fn) { return thread_.RunInLoopSync(fn); }
  void Stop() {
    thread_.Stop();
    thread_.Join();
  }

 private:
  LoopThread thread_;
};

PushRequest MakeRequest(PushTargetKind kind, std::string target_id, std::string push_id) {
  PushRequest request;
  request.tenant_id = "tenant-a";
  request.app_id = "app-a";
  request.target = kind;
  request.target_id = std::move(target_id);
  request.push_id = std::move(push_id);
  request.tenant_packet = "tenant-packet-bytes";
  request.seq = 7;
  request.ack_required = true;
  request.droppable = false;
  return request;
}

struct PushState {
  uvpp_test::Cell<int> status{-1000000};
  PushResponse response;
};

Task<void> DoPush(std::shared_ptr<PushCoordinator> coordinator, PushRequest request,
                  std::uint64_t now_ms, PushState* state) {
  auto pushed = co_await coordinator->Push(std::move(request), now_ms);
  if (!pushed) {
    state->status = pushed.error();
    co_return;
  }
  state->response = pushed.value();
  state->status = 0;
  co_return;
}

struct FlushState {
  uvpp_test::Cell<int> status{-1000000};
  PushFlushResult result;
};

Task<void> DoReplay(std::shared_ptr<PushCoordinator> coordinator, std::string node_id,
                    std::uint64_t now_ms, FlushState* state) {
  auto replayed = co_await coordinator->ReplayFallback(std::move(node_id), now_ms);
  if (!replayed) {
    state->status = replayed.error();
    co_return;
  }
  state->result = replayed.value();
  state->status = 0;
  co_return;
}

struct RetryState {
  uvpp_test::Cell<int> status{-1000000};
  PushRedeliveryReport report;
};

Task<void> DoRetry(std::shared_ptr<PushCoordinator> coordinator, std::uint64_t now_ms,
                   RetryState* state) {
  auto retried = co_await coordinator->RetryUnacked(now_ms);
  if (!retried) {
    state->status = retried.error();
    co_return;
  }
  state->report = retried.value();
  state->status = 0;
  co_return;
}

const PushNodeBatch* FindBatch(const MemoryPushNodeTransport& transport, const std::string& node) {
  for (const auto& batch : transport.batches()) {
    if (batch.node_id == node) {
      return &batch;
    }
  }
  return nullptr;
}

// ---------------------------------------------------------------------------
// 1. Single target + validation
// ---------------------------------------------------------------------------

UVPP_TEST(push_delivery, single_target_fills_wire_and_validates_requests) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto routes = std::make_shared<MemoryPushRouteResolver>();
  routes->SetRoute("peer-a", "node-1");
  auto rooms = std::make_shared<MemoryPushRoomMemberProvider>();
  auto transport = std::make_shared<MemoryPushNodeTransport>();
  transport->SetConnected("node-1", true);

  PushDeliveryOptions options;
  CHECK_EQ(PushDeliveryKeys{}.Deliver("node-1"), std::string("sig:deliver:node-1"));
  CHECK_EQ(PushDeliveryKeys{}.Route("peer-a"), std::string("sig:route:peer-a"));

  auto created = PushCoordinator::Create(options, routes, rooms, transport);
  CHECK_TRUE(created);
  auto coordinator = *created;

  PushState state;
  PushRequest request = MakeRequest(PushTargetKind::kPeer, "peer-a", "push-single");
  request.expire_at_ms = 99'000;
  UVPP_GO(fixture.loop(), DoPush(coordinator, request, 1000, &state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state.status.get() != -1000000; }));
  CHECK_EQ(state.status.get(), 0);
  CHECK_EQ(state.response.push_id, std::string("push-single"));
  CHECK_EQ(state.response.resolved_peers, std::size_t{1});
  CHECK_EQ(state.response.online_targets, std::size_t{1});
  CHECK_EQ(state.response.offline_targets, std::size_t{0});
  CHECK_EQ(state.response.aggregated_nodes, std::size_t{1});
  CHECK_EQ(state.response.batches_sent, std::size_t{1});
  CHECK_EQ(state.response.deliveries_sent, std::size_t{1});
  CHECK_EQ(state.response.fallback_queued, std::size_t{0});
  CHECK_TRUE(!state.response.fallback_used);

  CHECK_EQ(transport->batches().size(), std::size_t{1});
  const auto& batch = transport->batches()[0];
  CHECK_EQ(batch.node_id, std::string("node-1"));
  CHECK_EQ(batch.deliveries.size(), std::size_t{1});
  if (!batch.deliveries.empty()) {
    const auto& deliver = batch.deliveries[0];
    CHECK_EQ(deliver.push_id, std::string("push-single"));
    CHECK_EQ(deliver.tenant_id, std::string("tenant-a"));
    CHECK_EQ(deliver.app_id, std::string("app-a"));
    CHECK_EQ(deliver.target_peer_id, std::string("peer-a"));
    CHECK_EQ(deliver.seq, std::uint64_t{7});
    CHECK_EQ(deliver.tenant_packet, std::string("tenant-packet-bytes"));
    CHECK_EQ(deliver.expire_at_ms, std::uint64_t{99'000});
    CHECK_EQ(deliver.flags, static_cast<std::uint32_t>(kPushFlagAckRequired));
  }
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{1});
  CHECK_TRUE(coordinator->ack_ledger().Contains("peer-a", "push-single"));

  // Non-ACK droppable push: flags reflect droppable and it is not ledgered.
  PushState noack_state;
  PushRequest noack = MakeRequest(PushTargetKind::kPeer, "peer-a", "push-noack");
  noack.ack_required = false;
  noack.droppable = true;
  UVPP_GO(fixture.loop(), DoPush(coordinator, noack, 1100, &noack_state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return noack_state.status.get() != -1000000; }));
  CHECK_EQ(noack_state.status.get(), 0);
  CHECK_EQ(transport->batches().size(), std::size_t{2});
  if (transport->batches().size() == 2 && !transport->batches()[1].deliveries.empty()) {
    CHECK_EQ(transport->batches()[1].deliveries[0].flags,
             static_cast<std::uint32_t>(kPushFlagDroppable));
  }
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{1});

  // Validation and reserved target kinds.
  PushState invalid_state;
  UVPP_GO(fixture.loop(), DoPush(coordinator, MakeRequest(PushTargetKind::kPeer, "peer-a", ""),
                                 1200, &invalid_state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return invalid_state.status.get() != -1000000; }));
  CHECK_EQ(invalid_state.status.get(), static_cast<int>(UV_EINVAL));

  PushState empty_target;
  UVPP_GO(fixture.loop(), DoPush(coordinator, MakeRequest(PushTargetKind::kPeer, "", "p-empty"),
                                 1200, &empty_target));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return empty_target.status.get() != -1000000; }));
  CHECK_EQ(empty_target.status.get(), static_cast<int>(UV_EINVAL));

  PushState tag_state;
  UVPP_GO(fixture.loop(), DoPush(coordinator, MakeRequest(PushTargetKind::kTag, "tag-a", "p-tag"),
                                 1200, &tag_state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return tag_state.status.get() != -1000000; }));
  CHECK_EQ(tag_state.status.get(), static_cast<int>(UV_ENOTSUP));

  PushState broadcast_state;
  UVPP_GO(fixture.loop(),
          DoPush(coordinator, MakeRequest(PushTargetKind::kBroadcast, "all", "p-broadcast"), 1200,
                 &broadcast_state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return broadcast_state.status.get() != -1000000; }));
  CHECK_EQ(broadcast_state.status.get(), static_cast<int>(UV_ENOTSUP));

  fixture.Stop();
}

// ---------------------------------------------------------------------------
// 2. Room fan-out + per-node aggregation + per-peer ACK
// ---------------------------------------------------------------------------

UVPP_TEST(push_delivery, room_target_batches_routes_by_node_and_acks_per_peer) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto routes = std::make_shared<MemoryPushRouteResolver>();
  routes->SetRoute("peer-a", "node-1");
  routes->SetRoute("peer-b", "node-1");
  routes->SetRoute("peer-c", "node-2");
  auto rooms = std::make_shared<MemoryPushRoomMemberProvider>();
  rooms->SetMembers("room-1", {"peer-a", "peer-b", "peer-c", "peer-offline", "peer-a"});
  auto transport = std::make_shared<MemoryPushNodeTransport>();
  transport->SetConnected("node-1", true);
  transport->SetConnected("node-2", true);

  auto created = PushCoordinator::Create(PushDeliveryOptions{}, routes, rooms, transport);
  CHECK_TRUE(created);
  auto coordinator = *created;

  PushState state;
  PushRequest request = MakeRequest(PushTargetKind::kRoom, "room-1", "push-room");
  request.droppable = true;
  UVPP_GO(fixture.loop(), DoPush(coordinator, request, 2000, &state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state.status.get() != -1000000; }));
  CHECK_EQ(state.status.get(), 0);
  CHECK_EQ(state.response.resolved_peers, std::size_t{4});
  CHECK_EQ(state.response.online_targets, std::size_t{3});
  CHECK_EQ(state.response.offline_targets, std::size_t{1});
  CHECK_EQ(state.response.aggregated_nodes, std::size_t{2});
  CHECK_EQ(state.response.batches_sent, std::size_t{2});
  CHECK_EQ(state.response.deliveries_sent, std::size_t{3});
  CHECK_EQ(transport->batches().size(), std::size_t{2});

  const auto* node1 = FindBatch(*transport, "node-1");
  CHECK_TRUE(node1 != nullptr);
  if (node1) {
    CHECK_EQ(node1->deliveries.size(), std::size_t{2});
    if (node1->deliveries.size() == 2) {
      CHECK_EQ(node1->deliveries[0].target_peer_id, std::string("peer-a"));
      CHECK_EQ(node1->deliveries[1].target_peer_id, std::string("peer-b"));
      for (const auto& deliver : node1->deliveries) {
        CHECK_EQ(deliver.push_id, std::string("push-room"));
        CHECK_EQ(deliver.flags, static_cast<std::uint32_t>(kPushFlagAckRequired | kPushFlagDroppable));
      }
    }
  }
  const auto* node2 = FindBatch(*transport, "node-2");
  CHECK_TRUE(node2 != nullptr);
  if (node2 && !node2->deliveries.empty()) {
    CHECK_EQ(node2->deliveries.size(), std::size_t{1});
    CHECK_EQ(node2->deliveries[0].target_peer_id, std::string("peer-c"));
    CHECK_EQ(node2->deliveries[0].push_id, std::string("push-room"));
  }

  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{3});
  CHECK_TRUE(coordinator->HandleAck("peer-a", "push-room"));
  CHECK_TRUE(!coordinator->HandleAck("peer-a", "push-room"));
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{2});
  Ack ack;
  ack.request_id = "push-room";
  ack.code = 0;
  CHECK_TRUE(coordinator->HandleAckPacket("peer-b", ack));
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{1});
  CHECK_TRUE(coordinator->ack_ledger().Contains("peer-c", "push-room"));
  CHECK_EQ(coordinator->ack_ledger().stats().duplicate_acks, std::uint64_t{1});

  fixture.Stop();
}

// ---------------------------------------------------------------------------
// 3. Stream fallback + reconnect replay
// ---------------------------------------------------------------------------

UVPP_TEST(push_delivery, disconnected_stream_queues_fallback_and_replays_on_reconnect) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto routes = std::make_shared<MemoryPushRouteResolver>();
  routes->SetRoute("peer-a", "node-1");
  routes->SetRoute("peer-b", "node-1");
  auto rooms = std::make_shared<MemoryPushRoomMemberProvider>();
  rooms->SetMembers("room-1", {"peer-a", "peer-b"});
  auto transport = std::make_shared<MemoryPushNodeTransport>();
  auto fallback = std::make_shared<MemoryPushFallbackStore>(8);

  auto created = PushCoordinator::Create(PushDeliveryOptions{}, routes, rooms, transport, fallback);
  CHECK_TRUE(created);
  auto coordinator = *created;

  // Node stream never connected: push goes straight to sig:deliver:{node}.
  PushState first;
  UVPP_GO(fixture.loop(),
          DoPush(coordinator, MakeRequest(PushTargetKind::kPeer, "peer-a", "push-p1"), 3000, &first));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first.status.get() != -1000000; }));
  CHECK_EQ(first.status.get(), 0);
  CHECK_TRUE(first.response.fallback_used);
  CHECK_EQ(first.response.fallback_queued, std::size_t{1});
  CHECK_EQ(first.response.batches_sent, std::size_t{0});
  CHECK_EQ(fallback->Size("node-1"), std::size_t{1});
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{0});

  PushState room_state;
  UVPP_GO(fixture.loop(),
          DoPush(coordinator, MakeRequest(PushTargetKind::kRoom, "room-1", "push-room-fb"), 3100,
                 &room_state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return room_state.status.get() != -1000000; }));
  CHECK_EQ(room_state.status.get(), 0);
  CHECK_EQ(room_state.response.fallback_queued, std::size_t{2});
  CHECK_EQ(fallback->Size("node-1"), std::size_t{3});

  // Still disconnected: replay returns UV_ENOTCONN and leaves entries intact.
  FlushState offline;
  UVPP_GO(fixture.loop(), DoReplay(coordinator, "node-1", 3200, &offline));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return offline.status.get() != -1000000; }));
  CHECK_EQ(offline.status.get(), static_cast<int>(UV_ENOTCONN));
  CHECK_EQ(fallback->Size("node-1"), std::size_t{3});

  // Reconnect: all three entries replay as one aggregated batch in order.
  transport->SetConnected("node-1", true);
  FlushState online;
  UVPP_GO(fixture.loop(), DoReplay(coordinator, "node-1", 3300, &online));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return online.status.get() != -1000000; }));
  CHECK_EQ(online.status.get(), 0);
  CHECK_EQ(online.result.replayed, std::size_t{3});
  CHECK_EQ(online.result.batches_sent, std::size_t{1});
  CHECK_EQ(fallback->Size("node-1"), std::size_t{0});
  CHECK_EQ(transport->batches().size(), std::size_t{1});
  if (!transport->batches().empty()) {
    const auto& batch = transport->batches()[0];
    CHECK_EQ(batch.node_id, std::string("node-1"));
    CHECK_EQ(batch.deliveries.size(), std::size_t{3});
    if (batch.deliveries.size() == 3) {
      CHECK_EQ(batch.deliveries[0].push_id, std::string("push-p1"));
      CHECK_EQ(batch.deliveries[0].target_peer_id, std::string("peer-a"));
      CHECK_EQ(batch.deliveries[1].push_id, std::string("push-room-fb"));
      CHECK_EQ(batch.deliveries[2].push_id, std::string("push-room-fb"));
    }
  }
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{3});

  // Connected but Send fails: batch falls back, not ledgered until replayed.
  transport->SetFailNext("node-1", 1);
  PushState fail_state;
  UVPP_GO(fixture.loop(), DoPush(coordinator, MakeRequest(PushTargetKind::kPeer, "peer-a", "p-send-fail"),
                                 3400, &fail_state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return fail_state.status.get() != -1000000; }));
  CHECK_EQ(fail_state.status.get(), 0);
  CHECK_TRUE(fail_state.response.fallback_used);
  CHECK_EQ(fail_state.response.fallback_queued, std::size_t{1});
  CHECK_EQ(fallback->Size("node-1"), std::size_t{1});
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{3});
  CHECK_TRUE(!coordinator->ack_ledger().Contains("peer-a", "p-send-fail"));

  fixture.Stop();
}

// ---------------------------------------------------------------------------
// 4. ACK timeout retry / idempotency
// ---------------------------------------------------------------------------

UVPP_TEST(push_delivery, ack_timeout_retry_reuses_same_push_id_and_duplicate_ack_is_idempotent) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto routes = std::make_shared<MemoryPushRouteResolver>();
  routes->SetRoute("peer-a", "node-1");
  auto rooms = std::make_shared<MemoryPushRoomMemberProvider>();
  auto transport = std::make_shared<MemoryPushNodeTransport>();
  transport->SetConnected("node-1", true);
  auto fallback = std::make_shared<MemoryPushFallbackStore>(8);

  PushDeliveryOptions options;
  options.ack_timeout = 1000ms;
  auto created = PushCoordinator::Create(options, routes, rooms, transport, fallback);
  CHECK_TRUE(created);
  auto coordinator = *created;

  PushState pushed;
  UVPP_GO(fixture.loop(),
          DoPush(coordinator, MakeRequest(PushTargetKind::kPeer, "peer-a", "push-ack"), 10'000,
                 &pushed));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return pushed.status.get() != -1000000; }));
  CHECK_EQ(pushed.status.get(), 0);
  CHECK_EQ(transport->batches().size(), std::size_t{1});
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{1});

  // Before timeout: no retry.
  RetryState early;
  UVPP_GO(fixture.loop(), DoRetry(coordinator, 10'500, &early));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return early.status.get() != -1000000; }));
  CHECK_EQ(early.status.get(), 0);
  CHECK_EQ(early.report.due, std::size_t{0});
  CHECK_EQ(early.report.redelivered, std::size_t{0});
  CHECK_EQ(transport->batches().size(), std::size_t{1});

  // At timeout: resend with identical push_id and body.
  RetryState due;
  UVPP_GO(fixture.loop(), DoRetry(coordinator, 11'000, &due));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return due.status.get() != -1000000; }));
  CHECK_EQ(due.status.get(), 0);
  CHECK_EQ(due.report.due, std::size_t{1});
  CHECK_EQ(due.report.redelivered, std::size_t{1});
  CHECK_EQ(transport->batches().size(), std::size_t{2});
  if (transport->batches().size() == 2) {
    const auto& original = transport->batches()[0].deliveries[0];
    const auto& resent = transport->batches()[1].deliveries[0];
    CHECK_EQ(resent.push_id, original.push_id);
    CHECK_EQ(resent.target_peer_id, original.target_peer_id);
    CHECK_EQ(resent.seq, original.seq);
    CHECK_EQ(resent.tenant_packet, original.tenant_packet);
    CHECK_EQ(resent.flags, original.flags);
  }
  CHECK_EQ(coordinator->ack_ledger().stats().timeouts, std::uint64_t{1});

  // ACK clears the ledger; duplicate ACK is harmless.
  CHECK_TRUE(!coordinator->HandleAck("peer-b", "push-ack"));
  CHECK_TRUE(coordinator->HandleAck("peer-a", "push-ack"));
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{0});
  CHECK_TRUE(!coordinator->HandleAck("peer-a", "push-ack"));
  CHECK_EQ(coordinator->ack_ledger().stats().acked, std::uint64_t{1});
  CHECK_EQ(coordinator->ack_ledger().stats().duplicate_acks, std::uint64_t{1});
  CHECK_EQ(coordinator->ack_ledger().stats().unknown_acks, std::uint64_t{1});
  RetryState after_ack;
  UVPP_GO(fixture.loop(), DoRetry(coordinator, 20'000, &after_ack));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return after_ack.status.get() != -1000000; }));
  CHECK_EQ(after_ack.report.due, std::size_t{0});
  CHECK_EQ(transport->batches().size(), std::size_t{2});

  // Retry while node is disconnected goes to fallback, keeping the same push_id.
  PushState second;
  UVPP_GO(fixture.loop(),
          DoPush(coordinator, MakeRequest(PushTargetKind::kPeer, "peer-a", "push-retry-fb"), 30'000,
                 &second));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.status.get() != -1000000; }));
  CHECK_EQ(second.status.get(), 0);
  transport->SetConnected("node-1", false);
  RetryState retry_fb;
  UVPP_GO(fixture.loop(), DoRetry(coordinator, 31'000, &retry_fb));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return retry_fb.status.get() != -1000000; }));
  CHECK_EQ(retry_fb.status.get(), 0);
  CHECK_EQ(retry_fb.report.due, std::size_t{1});
  CHECK_EQ(retry_fb.report.fallback_queued, std::size_t{1});
  CHECK_EQ(fallback->Size("node-1"), std::size_t{1});
  transport->SetConnected("node-1", true);
  FlushState replay;
  UVPP_GO(fixture.loop(), DoReplay(coordinator, "node-1", 32'000, &replay));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return replay.status.get() != -1000000; }));
  CHECK_EQ(replay.status.get(), 0);
  CHECK_EQ(replay.result.replayed, std::size_t{1});
  CHECK_TRUE(!transport->batches().empty());
  if (!transport->batches().empty()) {
    CHECK_EQ(transport->batches().back().deliveries.back().push_id,
             std::string("push-retry-fb"));
  }
  CHECK_TRUE(coordinator->HandleAckPacket("peer-a", Ack{"push-retry-fb", 0, 0, {}, {}}));
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{0});

  fixture.Stop();
}


Task<void> AppendFallbackDeliver(MemoryPushFallbackStore* store, PushDeliver deliver,
                                 uvpp_test::Cell<int>* status) {
  auto appended = co_await store->Append("node-1", deliver);
  *status = appended ? 0 : appended.error();
  co_return;
}

Task<void> PeekFallbackDeliver(MemoryPushFallbackStore* store,
                               std::vector<PushFallbackEntry>* entries,
                               uvpp_test::Cell<int>* status) {
  auto peeked = co_await store->Peek("node-1", 10);
  if (!peeked) {
    *status = peeked.error();
    co_return;
  }
  *entries = peeked.value();
  *status = 0;
  co_return;
}

Task<void> RemoveFallbackEntry(MemoryPushFallbackStore* store, std::string entry_id,
                               uvpp_test::Cell<int>* status) {
  std::vector<std::string> ids;
  ids.push_back(std::move(entry_id));
  auto removed = co_await store->Remove("node-1", ids);
  *status = removed ? 0 : removed.error();
  co_return;
}

Task<void> ClearFallbackNode(MemoryPushFallbackStore* store, uvpp_test::Cell<int>* status) {
  auto cleared = co_await store->Clear("node-1");
  *status = cleared ? 0 : cleared.error();
  co_return;
}

// ---------------------------------------------------------------------------
// 5. Memory fallback store boundedness
// ---------------------------------------------------------------------------

UVPP_TEST(push_delivery, fallback_store_drops_oldest_at_limit_and_removes_by_id) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  MemoryPushFallbackStore store(2);

  for (const char* id : {"fp1", "fp2", "fp3"}) {
    uvpp_test::Cell<int> state{-1000000};
    PushDeliver deliver;
    deliver.push_id = id;
    deliver.target_peer_id = "peer-a";
    deliver.tenant_id = "tenant-a";
    UVPP_GO(fixture.loop(), AppendFallbackDeliver(&store, deliver, &state));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return state.get() != -1000000; }));
    CHECK_EQ(state.get(), 0);
  }
  CHECK_EQ(store.Size("node-1"), std::size_t{2});

  uvpp_test::Cell<int> peek_state{-1000000};
  std::vector<PushFallbackEntry> entries;
  UVPP_GO(fixture.loop(), PeekFallbackDeliver(&store, &entries, &peek_state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return peek_state.get() != -1000000; }));
  CHECK_EQ(peek_state.get(), 0);
  CHECK_EQ(entries.size(), std::size_t{2});
  if (entries.size() == 2) {
    CHECK_EQ(entries[0].deliver.push_id, std::string("fp2"));
    CHECK_EQ(entries[1].deliver.push_id, std::string("fp3"));
    CHECK_EQ(entries[0].entry_id, std::string("2"));
    uvpp_test::Cell<int> remove_state{-1000000};
    UVPP_GO(fixture.loop(), RemoveFallbackEntry(&store, entries[0].entry_id, &remove_state));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return remove_state.get() != -1000000; }));
    CHECK_EQ(remove_state.get(), 0);
    CHECK_EQ(store.Size("node-1"), std::size_t{1});
  }

  uvpp_test::Cell<int> clear_state{-1000000};
  UVPP_GO(fixture.loop(), ClearFallbackNode(&store, &clear_state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return clear_state.get() != -1000000; }));
  CHECK_EQ(clear_state.get(), 0);
  CHECK_EQ(store.Size("node-1"), std::size_t{0});
  fixture.Stop();
}

// ---------------------------------------------------------------------------
// 6. Access local dispatcher backpressure wiring
// ---------------------------------------------------------------------------

SignalingPacket MakeHandshakeRequestPacket() {
  HandshakeRequest request;
  request.client_version = 1;
  request.platform = "test";
  request.device_id = "dev-1";
  SignalingPacket packet;
  packet.header.version = kProtocolVersion;
  packet.header.type = PacketType::kHandshakeRequest;
  packet.header.packet_id = 1;
  packet.header.request_id = "hs-1";
  packet.header.payload_encoding = kPayloadProtobuf;
  auto payload = EncodeHandshakeRequest(request);
  if (payload) {
    packet.payload = *payload;
  }
  return packet;
}

Task<void> PushHandshakeClient(std::shared_ptr<uvpp::Stream> stream,
                               std::shared_ptr<uvpp_test::Cell<int>> status) {
  SignalingPacket packet = MakeHandshakeRequestPacket();
  auto encoded = EncodeFramedPacket(TransportType::kTlsTcp, packet);
  if (!encoded) {
    *status = encoded.error();
    co_return;
  }
  auto written = co_await stream->Write(*encoded);
  if (!written) {
    *status = written.error();
    co_return;
  }
  FrameDecoder decoder(TransportType::kTlsTcp);
  auto chunk = co_await stream->Read();
  if (!chunk) {
    *status = chunk.error();
    co_return;
  }
  auto appended = decoder.Append(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(chunk->data()), chunk->size()));
  if (!appended) {
    *status = appended.error();
    co_return;
  }
  auto next = decoder.Next();
  if (!next || !next->has_value()) {
    *status = UV_EPROTO;
    co_return;
  }
  auto reply = DecodeSignalingPacket(**next);
  if (!reply) {
    *status = reply.error();
    co_return;
  }
  *status = reply->header.type == PacketType::kHandshakeResponse ? 0 : UV_EPROTO;
  co_return;
}

UVPP_TEST(push_delivery, local_dispatcher_wires_send_queue_backpressure_and_draining) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto state = std::make_shared<uvpp_test::Cell<int>>(-1000000);
  auto server_holder = std::make_shared<std::shared_ptr<AccessServer>>();
  AccessOptions options;
  options.heartbeat_timeout = 5s;
  options.heartbeat_check_interval = 20ms;
  options.send_queue_limits.high_water_count = 1;
  options.send_queue_limits.high_water_bytes = 1'000'000;
  options.send_queue_limits.hard_water_count = 1;
  options.send_queue_limits.hard_water_bytes = 2'000'000;

  CHECK_TRUE(fixture.RunInLoopSync([&]() {
    auto handler = [](std::shared_ptr<AccessConnection> conn,
                      SignalingPacket packet) -> Task<void> {
      conn->BindIdentity("peer-a", 42);
      HandshakeResponse response;
      response.server_version = 1;
      response.heartbeat_interval_sec = 15;
      response.heartbeat_timeout_sec = 45;
      response.max_frame_bytes = static_cast<std::uint32_t>(kMaxFrameBytes);
      auto payload = EncodeHandshakeResponse(response);
      if (!payload) co_return;
      SignalingPacket reply;
      reply.header.version = kProtocolVersion;
      reply.header.type = PacketType::kHandshakeResponse;
      reply.header.packet_id = 1;
      reply.header.request_id = packet.header.request_id;
      reply.header.payload_encoding = kPayloadProtobuf;
      reply.payload = *payload;
      (void)conn->SendPacket(reply, false);
      co_return;
    };
    auto created = AccessServer::Create(fixture.loop(), options, std::move(handler));
    if (created) {
      *server_holder = *created;
    }
  }));
  CHECK_TRUE(*server_holder != nullptr);
  auto server = *server_holder;

  auto pair = MockStream::CreatePair(fixture.loop());
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(), server->AcceptStream(TransportType::kTlsTcp, pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 1; }));
  UVPP_GO(fixture.loop(), PushHandshakeClient(pair.client, state));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->get() != -1000000; }));
  CHECK_EQ(state->get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return server->connections().FindByPeer("peer-a") != nullptr;
  }));

  auto make_deliver = [](std::string peer, std::string push_id, bool droppable) {
    PushDeliver deliver;
    deliver.push_id = std::move(push_id);
    deliver.tenant_id = "tenant-a";
    deliver.app_id = "app-a";
    deliver.target_peer_id = std::move(peer);
    deliver.seq = 1;
    deliver.tenant_packet = "payload";
    deliver.flags = kPushFlagAckRequired | (droppable ? kPushFlagDroppable : 0u);
    return deliver;
  };

  auto result_holder = std::make_shared<LocalPushBatchResult>();
  CHECK_TRUE(fixture.RunInLoopSync([&]() {
    LocalPushDispatcher dispatcher(&server->connections());
    std::vector<PushDeliver> batch;
    batch.push_back(make_deliver("peer-a", "d1-droppable", true));
    batch.push_back(make_deliver("peer-a", "d2-critical", false));
    batch.push_back(make_deliver("peer-a", "d3-droppable", true));
    batch.push_back(make_deliver("peer-a", "d4-critical", false));
    batch.push_back(make_deliver("peer-missing", "d5", true));
    batch.push_back(make_deliver("", "d6", true));
    auto delivered = dispatcher.DeliverBatch(batch);
    CHECK_TRUE(delivered);
    if (delivered) {
      *result_holder = *delivered;
    }

    LocalPushDispatcher drained(&server->connections());
    drained.SetDraining(true);
    auto rejected = drained.DeliverBatch({make_deliver("peer-a", "d8", false)});
    CHECK_TRUE(rejected);
    if (rejected) {
      CHECK_EQ(rejected->draining_rejected, std::size_t{1});
      CHECK_EQ(rejected->accepted, std::size_t{0});
    }
  }));

  CHECK_EQ(result_holder->total, std::size_t{6});
  CHECK_EQ(result_holder->accepted, std::size_t{2});
  CHECK_EQ(result_holder->dropped_new, std::size_t{1});
  CHECK_EQ(result_holder->dropped_oldest, std::size_t{1});
  CHECK_EQ(result_holder->rejected, std::size_t{1});
  CHECK_EQ(result_holder->not_online, std::size_t{1});
  CHECK_EQ(result_holder->malformed, std::size_t{1});
  CHECK_EQ(result_holder->draining_rejected, std::size_t{0});

  fixture.Stop();
}

}  // namespace
