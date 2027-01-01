// uvpp - 房间成员表与扇出（PLAN-SIGNALING §14 L9 第十五片）单测。
//
// 只测 `RoomService` 本身：成员表上限、幂等进房、扇出计数。真链路（进房 → 扇出 → 对端
// 收到 `kPushDeliver`）在 `test_uvppd_rooms.cc`；这里用一张空连接表，所有成员都算"离线"，
// 正好把 `offline` 口径钉住。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/room_service.h>

#include "test_framework.h"

#include <string>

namespace {

namespace w = uvpp::signaling::wire;

using uvpp::Error;
using uvpp::Result;
using uvpp::signaling::IsRoomControlMsgType;
using uvpp::signaling::kRoomFanoutMsgType;
using uvpp::signaling::kRoomIdExtKey;
using uvpp::signaling::kRoomJoinMsgType;
using uvpp::signaling::LocalConnectionTable;
using uvpp::signaling::RoomActionResult;
using uvpp::signaling::RoomIdOf;
using uvpp::signaling::RoomService;
using uvpp::signaling::RoomServiceOptions;

std::shared_ptr<RoomService> MakeService(LocalConnectionTable* table,
                                         RoomServiceOptions options = {}) {
  auto created = RoomService::Create(table, options);
  CHECK_TRUE(static_cast<bool>(created));
  if (!created) return nullptr;
  return *created;
}

}  // namespace

UVPP_TEST(room_service, null_connection_table_is_rejected) {
  auto created = RoomService::Create(nullptr);
  CHECK_FALSE(static_cast<bool>(created));
  CHECK_EQ(created.error(), static_cast<int>(UV_EINVAL));
}

UVPP_TEST(room_service, join_is_idempotent_and_leave_frees_the_room) {
  LocalConnectionTable table;
  auto rooms = MakeService(&table);
  if (rooms == nullptr) return;

  auto first = rooms->Join("r1", "p1");
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_EQ(first->members, static_cast<std::size_t>(1));
  auto again = rooms->Join("r1", "p1");
  CHECK_TRUE(static_cast<bool>(again));
  CHECK_EQ(again->members, static_cast<std::size_t>(1));
  CHECK_EQ(rooms->stats().joins, static_cast<std::uint64_t>(2));
  CHECK_EQ(rooms->stats().join_duplicates, static_cast<std::uint64_t>(1));
  CHECK_EQ(rooms->member_total(), static_cast<std::size_t>(1));

  auto left = rooms->Leave("r1", "p1");
  CHECK_TRUE(static_cast<bool>(left));
  CHECK_EQ(left->members, static_cast<std::size_t>(0));
  CHECK_EQ(rooms->room_count(), static_cast<std::size_t>(0));  // 空房间立刻回收
  CHECK_EQ(rooms->member_total(), static_cast<std::size_t>(0));

  auto missed = rooms->Leave("r1", "p1");
  CHECK_TRUE(static_cast<bool>(missed));
  CHECK_EQ(rooms->stats().leave_misses, static_cast<std::uint64_t>(1));
}

UVPP_TEST(room_service, capacity_limits_reject_instead_of_dropping) {
  LocalConnectionTable table;
  RoomServiceOptions options;
  options.max_rooms = 1;
  options.max_members_per_room = 2;
  options.max_rooms_per_peer = 1;
  auto rooms = MakeService(&table, options);
  if (rooms == nullptr) return;

  CHECK_TRUE(static_cast<bool>(rooms->Join("r1", "p1")));
  CHECK_TRUE(static_cast<bool>(rooms->Join("r1", "p2")));
  auto full = rooms->Join("r1", "p3");
  CHECK_FALSE(static_cast<bool>(full));
  CHECK_EQ(full.error(), static_cast<int>(UV_ENOSPC));

  auto too_many_rooms = rooms->Join("r2", "p1");  // p1 已经占满 1 个房间
  CHECK_FALSE(static_cast<bool>(too_many_rooms));
  CHECK_EQ(too_many_rooms.error(), static_cast<int>(UV_ENOSPC));

  auto another_room = rooms->Join("r2", "p4");
  CHECK_FALSE(static_cast<bool>(another_room));  // 房间数也到顶了
  CHECK_EQ(another_room.error(), static_cast<int>(UV_ENOSPC));
  CHECK_EQ(rooms->stats().join_rejected, static_cast<std::uint64_t>(3));
  CHECK_EQ(rooms->member_total(), static_cast<std::size_t>(2));
}

UVPP_TEST(room_service, empty_and_malformed_arguments_are_invalid) {
  LocalConnectionTable table;
  auto rooms = MakeService(&table);
  if (rooms == nullptr) return;

  CHECK_EQ(rooms->Join("", "p1").error(), static_cast<int>(UV_EINVAL));
  CHECK_EQ(rooms->Join("r1", "").error(), static_cast<int>(UV_EINVAL));
  CHECK_EQ(rooms->Leave("", "p1").error(), static_cast<int>(UV_EINVAL));
  CHECK_EQ(rooms->Announce("", "p1", "t", "a", "bytes", 1).error(),
           static_cast<int>(UV_EINVAL));
  CHECK_EQ(rooms->Announce("r1", "p1", "t", "a", "", 1).error(), static_cast<int>(UV_EINVAL));
}

UVPP_TEST(room_service, announce_to_empty_room_is_a_successful_noop) {
  LocalConnectionTable table;
  auto rooms = MakeService(&table);
  if (rooms == nullptr) return;

  auto announced = rooms->Announce("r1", "p1", "t1", "a1", "tenant-bytes", 1000);
  CHECK_TRUE(static_cast<bool>(announced));
  CHECK_EQ(announced->members, static_cast<std::size_t>(0));
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(0));
  CHECK_EQ(rooms->stats().broadcasts, static_cast<std::uint64_t>(1));
}

UVPP_TEST(room_service, announce_skips_sender_and_counts_offline_members) {
  LocalConnectionTable table;  // 空表：所有成员都"不在本节点"
  auto rooms = MakeService(&table);
  if (rooms == nullptr) return;

  CHECK_TRUE(static_cast<bool>(rooms->Join("r1", "p1")));
  CHECK_TRUE(static_cast<bool>(rooms->Join("r1", "p2")));
  CHECK_TRUE(static_cast<bool>(rooms->Join("r1", "p3")));

  // 发送者是 p1：目标只有 p2 / p3，两个都不在线 → offline=2、delivered=0。
  auto announced = rooms->Announce("r1", "p1", "t1", "a1", "tenant-bytes", 1000);
  CHECK_TRUE(static_cast<bool>(announced));
  CHECK_EQ(announced->members, static_cast<std::size_t>(3));
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(0));
  CHECK_EQ(announced->offline, static_cast<std::size_t>(2));
  CHECK_EQ(rooms->stats().fanout_frames, static_cast<std::uint64_t>(2));
  CHECK_EQ(rooms->stats().offline, static_cast<std::uint64_t>(2));
}

UVPP_TEST(room_service, announce_respects_fanout_cap_without_touching_membership) {
  LocalConnectionTable table;
  RoomServiceOptions options;
  options.max_fanout_per_message = 2;
  auto rooms = MakeService(&table, options);
  if (rooms == nullptr) return;

  for (int i = 1; i <= 5; ++i) {
    CHECK_TRUE(static_cast<bool>(rooms->Join("r1", "p" + std::to_string(i))));
  }
  // 5 人房间、发送者 1 个 → 4 个目标，但上限 2：投递 2、超限 2。
  auto announced = rooms->Announce("r1", "p1", "t1", "a1", "tenant-bytes", 1000);
  CHECK_TRUE(static_cast<bool>(announced));
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(0));  // 全部离线，帧照样建了
  CHECK_EQ(announced->offline, static_cast<std::size_t>(2));
  CHECK_EQ(announced->over_cap, static_cast<std::size_t>(2));
  CHECK_EQ(rooms->stats().fanout_frames, static_cast<std::uint64_t>(2));
  CHECK_EQ(rooms->members("r1"), static_cast<std::size_t>(5));  // 成员表不被截断
}

UVPP_TEST(room_service, drop_peer_leaves_every_room) {
  LocalConnectionTable table;
  auto rooms = MakeService(&table);
  if (rooms == nullptr) return;

  CHECK_TRUE(static_cast<bool>(rooms->Join("r1", "p1")));
  CHECK_TRUE(static_cast<bool>(rooms->Join("r2", "p1")));
  CHECK_TRUE(static_cast<bool>(rooms->Join("r2", "p2")));

  CHECK_EQ(rooms->DropPeer("p1"), static_cast<std::size_t>(2));
  CHECK_EQ(rooms->member_total(), static_cast<std::size_t>(1));
  CHECK_EQ(rooms->members("r1"), static_cast<std::size_t>(0));
  CHECK_EQ(rooms->members("r2"), static_cast<std::size_t>(1));
  CHECK_EQ(rooms->DropPeer("p1"), static_cast<std::size_t>(0));  // 幂等
  CHECK_EQ(rooms->stats().evicted_on_close, static_cast<std::uint64_t>(2));
}

UVPP_TEST(room_service, control_message_types_and_room_id_ext) {
  CHECK_TRUE(IsRoomControlMsgType(kRoomJoinMsgType));
  CHECK_TRUE(IsRoomControlMsgType("room.leave"));
  CHECK_TRUE(IsRoomControlMsgType(kRoomFanoutMsgType));
  CHECK_FALSE(IsRoomControlMsgType("chat.send"));
  CHECK_FALSE(IsRoomControlMsgType(""));

  w::TenantPacket tenant;
  CHECK_EQ(RoomIdOf(tenant), std::string());
  tenant.header.ext[std::string(kRoomIdExtKey)] = "room-7";
  CHECK_EQ(RoomIdOf(tenant), std::string("room-7"));
}

UVPP_TEST(room_service, describe_carries_the_counters) {
  RoomActionResult action;
  action.room_id = "room-1";
  action.members = 8;
  action.delivered = 7;
  action.dropped = 1;
  action.offline = 2;
  action.over_cap = 3;
  const std::string text = action.Describe();
  CHECK(text.find("room=room-1") != std::string::npos);
  CHECK(text.find("members=8") != std::string::npos);
  CHECK(text.find("delivered=7") != std::string::npos);
  CHECK(text.find("dropped=1") != std::string::npos);
  CHECK(text.find("offline=2") != std::string::npos);
  CHECK(text.find("over_cap=3") != std::string::npos);

  RoomActionResult empty;
  CHECK(empty.Describe().find("room=-") != std::string::npos);
}
