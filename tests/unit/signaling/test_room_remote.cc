// uvpp - 跨节点房间（`RoomRemote`）单测。PLAN-SIGNALING §14 L9 第十六片。
//
// 两个"节点"共享同一个 `RoomDirectory`（内存实现冒充 Redis 里的成员表），各有自己的
// `PushCoordinator` + `MemoryPushNodeTransport`。测的是这一片真正新增的语义：
//
//   1. 成员表在目录里，任何节点扇出都能看到**所有**成员（不再只是本节点连接）；
//   2. `exclude_peers` 让 announce 不回给发送者；
//   3. 没有路由的成员计 `offline`（连接已断），不是错误；
//   4. `max_targets` 之外的目标只计 `over_cap`，不截断成员表；
//   5. 关连接按 peer 反查目录退房（`DropPeer`）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/room_remote.h>

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;

using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::MemoryPushNodeTransport;
using uvpp::signaling::MemoryPushRouteResolver;
using uvpp::signaling::MemoryRoomDirectory;
using uvpp::signaling::PushCoordinator;
using uvpp::signaling::PushDeliveryOptions;
using uvpp::signaling::RoomActionResult;
using uvpp::signaling::RoomDirectory;
using uvpp::signaling::RoomRemote;
using uvpp::signaling::RoomRemoteOptions;

class LoopFixture {
 public:
  explicit LoopFixture(const char* name = "uvpp.test.room_remote") : thread_(name) {}
  int Start() { return thread_.Start(); }
  Loop* loop() const noexcept { return thread_.loop(); }
  void Stop() {
    thread_.Stop();
    thread_.Join();
  }

 private:
  LoopThread thread_;
};

template <class T>
bool RunSync(LoopFixture& fixture, Task<Result<T>> task, Result<T>* out) {
  auto done = std::make_shared<bool>(false);
  auto slot = std::make_shared<std::optional<Result<T>>>();
  UVPP_GO(fixture.loop(),
          [](std::shared_ptr<std::optional<Result<T>>> slot, Task<Result<T>> body,
             std::shared_ptr<bool> done) -> Task<void> {
            slot->emplace(co_await std::move(body));
            *done = true;
            co_return;
          }(slot, std::move(task), done));
  if (!uvpp_test::WaitFor([&]() { return *done; }, 5000ms)) {
    return false;
  }
  *out = std::move(**slot);
  return true;
}

/// 一个"节点"：自己的路由表 + 节点传输。扇出帧落在 `transport->batches` 里，
/// 这样不用真连接也能数出"这个节点收到了几帧"。
struct TestNode {
  std::shared_ptr<MemoryPushRouteResolver> routes;
  std::shared_ptr<MemoryPushNodeTransport> transport;
  std::shared_ptr<PushCoordinator> push;
  std::shared_ptr<RoomRemote> rooms;
};

TestNode MakeNode(const std::shared_ptr<RoomDirectory>& directory, PushDeliveryOptions options = {}) {
  TestNode node;
  node.routes = std::make_shared<MemoryPushRouteResolver>();
  node.transport = std::make_shared<MemoryPushNodeTransport>();
  node.push = *PushCoordinator::Create(options, node.routes, directory, node.transport);
  node.rooms = *RoomRemote::Create(directory, node.push);
  node.transport->SetConnected("node-a", true);
  node.transport->SetConnected("node-b", true);
  return node;
}

std::size_t CountDeliveries(const std::shared_ptr<MemoryPushNodeTransport>& transport) {
  std::size_t count = 0;
  for (const auto& batch : transport->batches()) {
    count += batch.deliveries.size();
  }
  return count;
}

}  // namespace

UVPP_TEST(room_remote, create_rejects_missing_directory_or_coordinator) {
  auto directory = std::make_shared<MemoryRoomDirectory>();
  CHECK_FALSE(static_cast<bool>(RoomRemote::Create(nullptr, nullptr)));
  auto push = PushCoordinator::Create(PushDeliveryOptions{},
                                      std::make_shared<MemoryPushRouteResolver>(),
                                      directory,
                                      std::make_shared<MemoryPushNodeTransport>());
  CHECK_TRUE(static_cast<bool>(push));
  CHECK_FALSE(static_cast<bool>(RoomRemote::Create(directory, nullptr)));
  CHECK_FALSE(static_cast<bool>(RoomRemote::Create(nullptr, *push)));
  CHECK_TRUE(static_cast<bool>(RoomRemote::Create(directory, *push)));
}

UVPP_TEST(room_remote, announce_reaches_members_on_other_nodes) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto directory = std::make_shared<MemoryRoomDirectory>();
  auto a = MakeNode(directory);
  auto b = MakeNode(directory);

  // p1 在 a、p2 在 b、p3 在 a：房间成员跨两个节点。
  a.routes->SetRoute("p1", "node-a");
  a.routes->SetRoute("p3", "node-a");
  b.routes->SetRoute("p2", "node-b");
  // 路由表是每个协调器自己的（真实现里都是 Redis 里同一份 sig:route:*）。
  b.routes->SetRoute("p1", "node-a");
  b.routes->SetRoute("p3", "node-a");

  Result<RoomActionResult> joined = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", "p1"), &joined));
  CHECK_TRUE(joined);
  CHECK_EQ(joined->members, static_cast<std::size_t>(1));
  CHECK_TRUE(RunSync(fixture, b.rooms->Join("t1", "room-1", "p2"), &joined));
  CHECK_EQ(joined->members, static_cast<std::size_t>(2));
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", "p3"), &joined));
  CHECK_EQ(joined->members, static_cast<std::size_t>(3));

  // b 上的 p2 announce：p1 与 p3 都在 a → a 的传输收到 2 帧，b 自己收 0 帧。
  Result<RoomActionResult> announced = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, b.rooms->Announce("t1", "room-1", "p2", "app", "payload", 1000),
                     &announced));
  CHECK_TRUE(announced);
  CHECK_EQ(announced->members, static_cast<std::size_t>(3));
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(2));
  CHECK_EQ(announced->offline, static_cast<std::size_t>(0));
  CHECK_EQ(announced->dropped, static_cast<std::size_t>(0));
  CHECK_EQ(announced->rejected, static_cast<std::size_t>(0));

  // 一个节点一个协调器：**b 的**协调器把帧发到 **b 的**传输里（路由说 p1/p3 在 node-a），
  // 帧落在 b.transport 而不是 a.transport。
  CHECK_EQ(CountDeliveries(b.transport), static_cast<std::size_t>(2));
  CHECK_EQ(CountDeliveries(a.transport), static_cast<std::size_t>(0));
  CHECK_EQ(b.transport->batches().size(), static_cast<std::size_t>(1));
  CHECK_EQ(b.rooms->stats().excluded, static_cast<std::uint64_t>(1));
  CHECK_EQ(b.rooms->stats().aggregated_nodes, static_cast<std::uint64_t>(1));

  // 帧体是上行 TenantPacket 原字节，target 是成员 peer。
  const std::string& first_target = b.transport->batches()[0].deliveries[0].target_peer_id;
  CHECK_TRUE(first_target == "p1" || first_target == "p3");
  CHECK_TRUE(b.transport->batches()[0].deliveries[0].tenant_packet == "payload");

  fixture.Stop();
}

UVPP_TEST(room_remote, members_without_route_are_counted_offline) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto directory = std::make_shared<MemoryRoomDirectory>();
  auto a = MakeNode(directory);
  a.routes->SetRoute("p1", "node-a");
  // p2 进了房但连接已经断了（没有路由）→ offline，不是错误。

  Result<RoomActionResult> ignored = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", "p1"), &ignored));
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", "p2"), &ignored));

  Result<RoomActionResult> announced = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Announce("t1", "room-1", "p1", "app", "payload", 1000),
                     &announced));
  CHECK_TRUE(announced);
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(0));
  CHECK_EQ(announced->offline, static_cast<std::size_t>(1));
  CHECK_EQ(CountDeliveries(a.transport), static_cast<std::size_t>(0));

  fixture.Stop();
}

UVPP_TEST(room_remote, over_cap_targets_are_counted_not_dropped_silently) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto directory = std::make_shared<MemoryRoomDirectory>();
  auto a = MakeNode(directory);
  RoomRemoteOptions options;
  options.max_fanout_per_message = 2;
  a.rooms = *RoomRemote::Create(directory, a.push, options);

  Result<RoomActionResult> ignored = Error(UV_EIO);
  const std::vector<std::string> peers = {"p0", "p1", "p2", "p3", "p4"};
  for (const auto& peer : peers) {
    a.routes->SetRoute(peer, "node-a");
    CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", peer), &ignored));
  }

  Result<RoomActionResult> announced = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Announce("t1", "room-1", "p0", "app", "payload", 1000),
                     &announced));
  CHECK_TRUE(announced);
  CHECK_EQ(announced->members, static_cast<std::size_t>(5));
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(2));
  CHECK_EQ(announced->over_cap, static_cast<std::size_t>(2));
  CHECK_EQ(a.rooms->stats().over_cap, static_cast<std::uint64_t>(2));

  // 成员表没被截断：再 fanout 一次还是 4 个候选（5 人减发送者），仍然只发 2 帧。
  Result<RoomActionResult> again = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Announce("t1", "room-1", "p0", "app", "payload", 2000),
                     &again));
  CHECK_EQ(again->members, static_cast<std::size_t>(5));
  CHECK_EQ(again->delivered, static_cast<std::size_t>(2));
  CHECK_EQ(again->over_cap, static_cast<std::size_t>(2));

  fixture.Stop();
}

UVPP_TEST(room_remote, join_over_member_limit_rolls_back) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto directory = std::make_shared<MemoryRoomDirectory>();
  auto a = MakeNode(directory);
  RoomRemoteOptions options;
  options.max_members_per_room = 2;
  a.rooms = *RoomRemote::Create(directory, a.push, options);

  Result<RoomActionResult> joined = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", "p1"), &joined));
  CHECK_TRUE(joined);
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", "p2"), &joined));
  CHECK_TRUE(joined);

  Result<RoomActionResult> rejected = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", "p3"), &rejected));
  CHECK_FALSE(static_cast<bool>(rejected));
  CHECK_EQ(rejected.error(), static_cast<int>(UV_ENOSPC));

  // 回滚干净：p3 不在房间里，成员数仍是 2。
  Result<std::vector<std::string>> members = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->RoomMembers("t1", "room-1"), &members));
  CHECK_EQ(members->size(), static_cast<std::size_t>(2));
  CHECK_EQ(a.rooms->stats().join_rejected, static_cast<std::uint64_t>(1));

  fixture.Stop();
}

UVPP_TEST(room_remote, drop_peer_leaves_every_room) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto directory = std::make_shared<MemoryRoomDirectory>();
  auto a = MakeNode(directory);

  Result<RoomActionResult> ignored = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-1", "p1"), &ignored));
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-2", "p1"), &ignored));
  CHECK_TRUE(RunSync(fixture, a.rooms->Join("t1", "room-3", "p2"), &ignored));

  Result<std::size_t> dropped = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->DropPeer("t1", "p1"), &dropped));
  CHECK_EQ(*dropped, static_cast<std::size_t>(2));

  Result<std::vector<std::string>> rooms = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->PeerRooms("t1", "p1"), &rooms));
  CHECK_EQ(rooms->size(), static_cast<std::size_t>(0));

  // 别的 peer 不受影响。
  Result<std::vector<std::string>> members = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->RoomMembers("t1", "room-3"), &members));
  CHECK_EQ(members->size(), static_cast<std::size_t>(1));

  fixture.Stop();
}

UVPP_TEST(room_remote, empty_announce_on_empty_room_is_success) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto directory = std::make_shared<MemoryRoomDirectory>();
  auto a = MakeNode(directory);

  Result<RoomActionResult> announced = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Announce("t1", "nobody", "p1", "app", "payload", 1000),
                     &announced));
  CHECK_TRUE(announced);
  CHECK_EQ(announced->members, static_cast<std::size_t>(0));
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(0));

  Result<RoomActionResult> empty_payload = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Announce("t1", "nobody", "p1", "app", "", 1000),
                     &empty_payload));
  CHECK_EQ(empty_payload.error(), static_cast<int>(UV_EINVAL));

  fixture.Stop();
}

UVPP_TEST(room_remote, temporary_arguments_are_copied_at_call_site) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto directory = std::make_shared<MemoryRoomDirectory>();
  auto a = MakeNode(directory);
  a.routes->SetRoute("p1", "node-a");
  a.routes->SetRoute("p2", "node-a");

  Result<RoomActionResult> ignored = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, a.rooms->Join(std::string("t1"), std::string("room-1"),
                                            std::string("p1")),
                     &ignored));
  CHECK_TRUE(RunSync(fixture, a.rooms->Join(std::string("t1"), std::string("room-1"),
                                            std::string("p2")),
                     &ignored));

  // 与 daemon 的真实形态一致：租户/房间/发送者/载荷都是临时字符串。
  Result<RoomActionResult> announced = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture,
                     a.rooms->Announce(std::string("t1"), std::string("room-1"),
                                       std::string("p1"), std::string("app"),
                                       std::string("payload"), 1000),
                     &announced));
  CHECK_TRUE(announced);
  CHECK_EQ(announced->members, static_cast<std::size_t>(2));
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(1));
  CHECK_EQ(CountDeliveries(a.transport), static_cast<std::size_t>(1));

  fixture.Stop();
}
