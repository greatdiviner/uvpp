// uvpp - Redis 房间目录（仅在 UVPP_REDIS=ON 时编译）。PLAN-SIGNALING §14 L9 第十六片。
//
// 用进程内的假 `RedisCommandExecutor` 钉命令形态，不依赖真 Redis：
//
//   1. `Plan*` 的 argv（键名、参数顺序）——抓包对照用；
//   2. join 写两条（正向 + 反向索引），重复 join 时 SADD 返回 0 且不再发 SCARD；
//   3. leave 只在真的删掉之后才发 SCARD，反查 `sig:proom:*` 能拿到房间列表；
//   4. `Members(room_key)` 走复合键（多租户隔离），Redis 报错 → `UV_EIO`；
//   5. `Create(nullptr)` 返回空指针（与其它 Redis 实现同一约定）。

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/redis_media.h>
#include <uvpp/signaling/room_directory.h>
#include <uvpp/store/redis/redis_resp.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#if UVPP_HAS_REDIS

namespace {

using namespace std::chrono_literals;

using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::RoomDirectoryKeys;
using uvpp::signaling::RoomMembershipResult;
using uvpp::store::redis::Command;
using uvpp::store::redis::Reply;

class LoopFixture {
 public:
  explicit LoopFixture(const char* name = "uvpp.test.room_directory_redis") : thread_(name) {}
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

/// 只实现房间目录用到的命令：SADD / SREM / SCARD / SMEMBERS。
class FakeRoomsRedis final : public uvpp::signaling::RedisCommandExecutor {
 public:
  std::map<std::string, std::set<std::string>> sets;
  std::vector<std::vector<std::string>> commands;
  int fail_next = 0;

  Task<Result<Reply>> Execute(const Command& command) override {
    std::vector<std::string> args;
    args.reserve(command.argc());
    for (std::size_t i = 0; i < command.argc(); ++i) {
      args.emplace_back(command.Arg(i));
    }
    commands.push_back(args);
    if (fail_next > 0) {
      --fail_next;
      co_return Reply::Error("ERR injected");
    }
    co_return Exec(args);
  }

 private:
  Reply Exec(const std::vector<std::string>& args) {
    if (args.empty()) return Reply::Error("ERR empty");
    const std::string& name = args[0];
    if (name == "SADD") {
      if (args.size() != 3) return Reply::Error("ERR argc");
      return Reply::Integer(sets[args[1]].insert(args[2]).second ? 1 : 0);
    }
    if (name == "SREM") {
      if (args.size() != 3) return Reply::Error("ERR argc");
      auto it = sets.find(args[1]);
      if (it == sets.end()) return Reply::Integer(0);
      return Reply::Integer(it->second.erase(args[2]) != 0 ? 1 : 0);
    }
    if (name == "SCARD") {
      auto it = sets.find(args[1]);
      return Reply::Integer(it == sets.end() ? 0
                                             : static_cast<std::int64_t>(it->second.size()));
    }
    if (name == "SMEMBERS") {
      std::vector<Reply> items;
      auto it = sets.find(args[1]);
      if (it != sets.end()) {
        for (const auto& member : it->second) {
          items.push_back(Reply::Bulk(member));
        }
      }
      return Reply::Array(std::move(items));
    }
    return Reply::Error("ERR unknown command");
  }
};

std::string JoinArgv(const std::vector<std::string>& argv) {
  std::string out;
  for (std::size_t i = 0; i < argv.size(); ++i) {
    if (i != 0) out.push_back(' ');
    out += argv[i];
  }
  return out;
}

std::string Last(const std::vector<std::vector<std::string>>& commands) {
  if (commands.empty()) return std::string();
  return JoinArgv(commands.back());
}

}  // namespace

UVPP_TEST(room_directory_redis, plan_shapes_are_stable) {
  const RoomDirectoryKeys keys;
  CHECK_TRUE(JoinArgv(uvpp::signaling::PlanRoomJoin(keys, "t1", "r1", "p1").argv) ==
             "SADD sig:room:t1/r1 p1");
  CHECK_TRUE(JoinArgv(uvpp::signaling::PlanRoomPeerIndex(keys, "t1", "p1", "r1").argv) ==
             "SADD sig:proom:t1/p1 r1");
  CHECK_TRUE(JoinArgv(uvpp::signaling::PlanRoomLeave(keys, "t1", "r1", "p1").argv) ==
             "SREM sig:room:t1/r1 p1");
  CHECK_TRUE(JoinArgv(uvpp::signaling::PlanRoomPeerIndexRemove(keys, "t1", "p1", "r1").argv) ==
             "SREM sig:proom:t1/p1 r1");
  CHECK_TRUE(JoinArgv(uvpp::signaling::PlanRoomMembers(keys, "t1", "r1").argv) ==
             "SMEMBERS sig:room:t1/r1");
  CHECK_TRUE(JoinArgv(uvpp::signaling::PlanRoomCard(keys, "t1", "r1").argv) ==
             "SCARD sig:room:t1/r1");
  CHECK_TRUE(JoinArgv(uvpp::signaling::PlanPeerRooms(keys, "t1", "p1").argv) ==
             "SMEMBERS sig:proom:t1/p1");
}

UVPP_TEST(room_directory_redis, null_executor_is_rejected) {
  CHECK_TRUE(uvpp::signaling::RedisRoomDirectory::Create(
                 std::shared_ptr<uvpp::signaling::RedisCommandExecutor>()) == nullptr);
}

UVPP_TEST(room_directory_redis, join_writes_both_indexes_and_reads_card_once) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto fake = std::make_shared<FakeRoomsRedis>();
  auto directory = uvpp::signaling::RedisRoomDirectory::Create(fake);
  CHECK_TRUE(directory != nullptr);

  Result<RoomMembershipResult> joined = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "r1", "p1"), &joined));
  CHECK_TRUE(joined);
  CHECK_EQ(joined->members, static_cast<std::size_t>(1));
  CHECK_TRUE(fake->sets["sig:room:t1/r1"].count("p1") == 1);
  CHECK_TRUE(fake->sets["sig:proom:t1/p1"].count("r1") == 1);
  CHECK_EQ(fake->commands.size(), static_cast<std::size_t>(3));
  CHECK_TRUE(Last(fake->commands) == "SCARD sig:room:t1/r1");

  Result<RoomMembershipResult> second = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "r1", "p2"), &second));
  CHECK_EQ(second->members, static_cast<std::size_t>(2));

  // 重复 join：SADD 返回 0、仍然补一次反向索引，但不发 SCARD（省 RTT）。
  fake->commands.clear();
  Result<RoomMembershipResult> again = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "r1", "p1"), &again));
  CHECK_TRUE(again);
  CHECK_FALSE(again->joined);
  CHECK_FALSE(again->members_known);
  CHECK_EQ(fake->commands.size(), static_cast<std::size_t>(2));

  fixture.Stop();
}

UVPP_TEST(room_directory_redis, leave_only_reads_card_when_something_was_removed) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto fake = std::make_shared<FakeRoomsRedis>();
  auto directory = uvpp::signaling::RedisRoomDirectory::Create(fake);
  Result<RoomMembershipResult> ignored = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "r1", "p1"), &ignored));
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "r1", "p2"), &ignored));

  Result<RoomMembershipResult> left = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Leave("t1", "r1", "p1"), &left));
  CHECK_TRUE(left);
  CHECK_TRUE(left->members_known);
  CHECK_EQ(left->members, static_cast<std::size_t>(1));
  CHECK_TRUE(fake->sets["sig:room:t1/r1"].count("p1") == 0);
  CHECK_TRUE(fake->sets["sig:proom:t1/p1"].empty());

  fake->commands.clear();
  Result<RoomMembershipResult> miss = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Leave("t1", "r1", "p1"), &miss));
  CHECK_FALSE(miss->members_known);
  CHECK_EQ(fake->commands.size(), static_cast<std::size_t>(2));

  fixture.Stop();
}

UVPP_TEST(room_directory_redis, members_and_peer_rooms_use_tenant_scoped_keys) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto fake = std::make_shared<FakeRoomsRedis>();
  auto directory = uvpp::signaling::RedisRoomDirectory::Create(fake);
  Result<RoomMembershipResult> ignored = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "r1", "p1"), &ignored));
  CHECK_TRUE(RunSync(fixture, directory->Join("t2", "r1", "p1"), &ignored));

  Result<std::vector<std::string>> t1_members = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->RoomMembers("t1", "r1"), &t1_members));
  CHECK_EQ(t1_members->size(), static_cast<std::size_t>(1));

  // provider 接口：复合键直接拼前缀，不重复加租户。
  fake->commands.clear();
  Result<std::vector<std::string>> via_provider = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Members("t2/r1"), &via_provider));
  CHECK_TRUE(fake->commands.size() == 1);
  CHECK_TRUE(JoinArgv(fake->commands[0]) == "SMEMBERS sig:room:t2/r1");

  Result<std::vector<std::string>> rooms = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->PeerRooms("t2", "p1"), &rooms));
  CHECK_EQ(rooms->size(), static_cast<std::size_t>(1));
  CHECK_TRUE((*rooms)[0] == "r1");

  fixture.Stop();
}

UVPP_TEST(room_directory_redis, redis_error_becomes_eio) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto fake = std::make_shared<FakeRoomsRedis>();
  auto directory = uvpp::signaling::RedisRoomDirectory::Create(fake);
  fake->fail_next = 1;
  Result<RoomMembershipResult> joined = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->Join("t1", "r1", "p1"), &joined));
  CHECK_FALSE(static_cast<bool>(joined));
  CHECK_EQ(joined.error(), static_cast<int>(UV_EIO));

  fake->fail_next = 1;
  Result<std::vector<std::string>> members = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, directory->RoomMembers("t1", "r1"), &members));
  CHECK_EQ(members.error(), static_cast<int>(UV_EIO));

  fixture.Stop();
}

#endif  // UVPP_HAS_REDIS
