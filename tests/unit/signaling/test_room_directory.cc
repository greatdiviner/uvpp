// uvpp - 房间目录（内存实现）单测。PLAN-SIGNALING §14 L9 第十六片。
//
// 钉三件事：复合键（多租户房间隔离）、双向索引（连接关闭按 peer 反查）、幂等语义
// （重复 join / 重复 leave 都不能改变成员数）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/room_directory.h>

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>

#include <chrono>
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
using uvpp::signaling::MemoryRoomDirectory;
using uvpp::signaling::RoomDirectory;
using uvpp::signaling::RoomMemberKey;

class LoopFixture {
 public:
  explicit LoopFixture(const char* name = "uvpp.test.room_directory") : thread_(name) {}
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

MemoryRoomDirectory* Directory(std::shared_ptr<RoomDirectory>& holder) {
  return static_cast<MemoryRoomDirectory*>(holder.get());
}

}  // namespace

UVPP_TEST(room_directory, member_key_is_tenant_scoped) {
  CHECK_TRUE(RoomMemberKey("t1", "room-1") == "t1/room-1");
  CHECK_TRUE(RoomMemberKey("", "room-1") == "room-1");
  CHECK_TRUE(RoomMemberKey("t1", "room-1") != RoomMemberKey("t2", "room-1"));
}

UVPP_TEST(room_directory, keys_prefix_room_and_peer_sets) {
  uvpp::signaling::RoomDirectoryKeys keys;
  CHECK_TRUE(keys.Room("t1", "room-1") == "sig:room:t1/room-1");
  CHECK_TRUE(keys.Peer("t1", "peer-1") == "sig:proom:t1/peer-1");
  CHECK_TRUE(keys.Prefixed("t1/room-1") == "sig:room:t1/room-1");
}

UVPP_TEST(room_directory, join_is_idempotent_and_tenant_isolated) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<RoomDirectory> directory = std::make_shared<MemoryRoomDirectory>();

  Result<uvpp::signaling::RoomMembershipResult> joined = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "room-1", "p1"), &joined));
  CHECK_TRUE(static_cast<bool>(joined));
  CHECK_TRUE(joined->joined);
  CHECK_EQ(joined->members, static_cast<std::size_t>(1));

  Result<uvpp::signaling::RoomMembershipResult> again = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "room-1", "p1"), &again));
  CHECK_TRUE(static_cast<bool>(again));
  CHECK_FALSE(again->joined);
  CHECK_EQ(again->members, static_cast<std::size_t>(1));

  // 同房号不同租户是两个房间：p2 在 t2/room-1 里，t1/room-1 仍然是 1 个人。
  Result<uvpp::signaling::RoomMembershipResult> other = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t2", "room-1", "p2"), &other));
  CHECK_TRUE(other->joined);
  CHECK_EQ(other->members, static_cast<std::size_t>(1));

  Result<std::vector<std::string>> members = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->RoomMembers("t1", "room-1"), &members));
  CHECK_EQ(members->size(), static_cast<std::size_t>(1));
  CHECK_TRUE((*members)[0] == "p1");

  CHECK_EQ(Directory(directory)->room_count(), static_cast<std::size_t>(2));
  CHECK_EQ(Directory(directory)->member_total(), static_cast<std::size_t>(2));

  fixture.Stop();
}

UVPP_TEST(room_directory, provider_members_uses_composite_key) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<RoomDirectory> directory = std::make_shared<MemoryRoomDirectory>();

  Result<uvpp::signaling::RoomMembershipResult> a = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "room-1", "p1"), &a));
  Result<uvpp::signaling::RoomMembershipResult> b = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "room-1", "p2"), &b));

  // PushRoomMemberProvider 拿到的就是 RoomMemberKey 的复合键（PushCoordinator 直传）。
  Result<std::vector<std::string>> via_provider = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Members(RoomMemberKey("t1", "room-1")), &via_provider));
  CHECK_EQ(via_provider->size(), static_cast<std::size_t>(2));

  Result<std::vector<std::string>> bare = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Members("room-1"), &bare));
  CHECK_EQ(bare->size(), static_cast<std::size_t>(0));

  fixture.Stop();
}

UVPP_TEST(room_directory, leave_frees_both_indexes) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<RoomDirectory> directory = std::make_shared<MemoryRoomDirectory>();

  Result<uvpp::signaling::RoomMembershipResult> ignored = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "room-1", "p1"), &ignored));
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "room-2", "p1"), &ignored));

  Result<std::vector<std::string>> rooms = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->PeerRooms("t1", "p1"), &rooms));
  CHECK_EQ(rooms->size(), static_cast<std::size_t>(2));

  Result<uvpp::signaling::RoomMembershipResult> left = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Leave("t1", "room-1", "p1"), &left));
  CHECK_TRUE(left->members_known);
  CHECK_EQ(left->members, static_cast<std::size_t>(0));
  CHECK_EQ(Directory(directory)->room_count(), static_cast<std::size_t>(1));
  CHECK_EQ(Directory(directory)->member_total(), static_cast<std::size_t>(1));

  // 重复 leave 幂等：成员数不变、也不报错。
  Result<uvpp::signaling::RoomMembershipResult> again = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Leave("t1", "room-1", "p1"), &again));
  CHECK_FALSE(again->members_known);
  CHECK_EQ(Directory(directory)->member_total(), static_cast<std::size_t>(1));

  Result<std::vector<std::string>> after = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->PeerRooms("t1", "p1"), &after));
  CHECK_EQ(after->size(), static_cast<std::size_t>(1));
  CHECK_TRUE((*after)[0] == "room-2");

  fixture.Stop();
}

UVPP_TEST(room_directory, empty_arguments_are_rejected) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<RoomDirectory> directory = std::make_shared<MemoryRoomDirectory>();

  Result<uvpp::signaling::RoomMembershipResult> joined = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "", "p1"), &joined));
  CHECK_FALSE(static_cast<bool>(joined));
  CHECK_EQ(joined.error(), static_cast<int>(UV_EINVAL));
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "room-1", ""), &joined));
  CHECK_EQ(joined.error(), static_cast<int>(UV_EINVAL));

  Result<std::vector<std::string>> members = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Members(""), &members));
  CHECK_EQ(members.error(), static_cast<int>(UV_EINVAL));

  fixture.Stop();
}

UVPP_TEST(room_directory, temporary_arguments_are_copied_at_call_site) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<RoomDirectory> directory = std::make_shared<MemoryRoomDirectory>();

  // 回归：协程体在 co_await 之后才跑，`string_view` 指向的临时量那时已经销毁了。
  // 公开层必须在**调用点**就拷贝（`JoinOwned` 只收 std::string），否则这里会拿到空成员表。
  Result<uvpp::signaling::RoomMembershipResult> joined = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture,
                     directory->Join(std::string("t1"), std::string("room-1"),
                                     std::string("p1")),
                     &joined));
  CHECK_TRUE(joined);

  Result<std::vector<std::string>> members = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture,
                     directory->RoomMembers(std::string("t1"), std::string("room-1")), &members));
  CHECK_EQ(members->size(), static_cast<std::size_t>(1));

  // provider 接口拿到的复合键同样是临时量。
  Result<std::vector<std::string>> via_provider = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Members(RoomMemberKey("t1", "room-1")), &via_provider));
  CHECK_EQ(via_provider->size(), static_cast<std::size_t>(1));

  fixture.Stop();
}
