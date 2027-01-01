// uvpp - `sig:route` 写侧（PushRouteWriter / SessionRouteKeeper，PLAN-SIGNALING §14 L9 第十九片）。
//
// 五组：
//   1. 内存写侧：PUT/TOUCH/RETRACT 的 owner 语义（错 owner 不许续、不许删）；
//   2. 记账装配：`ttl <= refresh` 与空 node_id 必须 `Create()` 就拒（那是"键先过期"的
//      配置，放过去会得到随机消失的路由）；
//   3. 注册/心跳：注册必写一次；心跳按 `refresh` 节流；被别的节点覆盖时抢回来（连接还活着，
//      路由就必须指着我们）；
//   4. 断开/扫描/收尾：按 owner 删、被接管时跳过；`Sweep` 只续"到点"的 peer；
//      写失败不记在线（排空对账要能看见残留）；
//   5. Redis 命令形状（`UVPP_HAS_REDIS`）：PUT 是 `SET ... PX`，续期/释放是 CAS `EVAL`。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/session_route.h>

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/redis_media.h>
#include <uvpp/store/redis/redis_client.h>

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
using uvpp::signaling::kSessionRouteRefresh;
using uvpp::signaling::kSessionRouteTtl;
using uvpp::signaling::MemoryPushRouteResolver;
using uvpp::signaling::MemoryPushRouteWriter;
using uvpp::signaling::PushDeliveryKeys;
using uvpp::signaling::PushRoute;
using uvpp::signaling::PushRouteWriter;
using uvpp::signaling::SessionRouteKeeper;
using uvpp::signaling::SessionRouteOptions;

class LoopFixture {
 public:
  explicit LoopFixture(const char* name = "uvpp.test.session_route") : thread_(name) {}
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

bool RunVoid(LoopFixture& fixture, Task<Result<void>> task, Result<void>* out) {
  auto done = std::make_shared<bool>(false);
  auto slot = std::make_shared<std::optional<Result<void>>>();
  UVPP_GO(fixture.loop(),
          [](std::shared_ptr<std::optional<Result<void>>> slot, Task<Result<void>> body,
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

/// `RetractAll()` 返回 `Task<void>`（收尾不计错误），单独一个等待器。
bool RunBare(LoopFixture& fixture, Task<void> task) {
  auto done = std::make_shared<bool>(false);
  UVPP_GO(fixture.loop(),
          [](std::shared_ptr<bool> done, Task<void> body) -> Task<void> {
            co_await std::move(body);
            *done = true;
            co_return;
          }(done, std::move(task)));
  return uvpp_test::WaitFor([&]() { return *done; }, 5000ms);
}

/// 可编排失败的写侧：验三份 failures 计数与"失败不记在线"。
class ScriptedRouteWriter final : public PushRouteWriter {
 public:
  bool fail_put = false;
  bool fail_touch = false;
  bool fail_retract = false;
  std::shared_ptr<MemoryPushRouteResolver> routes = std::make_shared<MemoryPushRouteResolver>();

  Task<Result<void>> Put(std::string_view peer_id, std::string_view node_id,
                         std::chrono::milliseconds) override {
    if (fail_put) co_return Error(UV_EIO);
    routes->SetRoute(std::string(peer_id), std::string(node_id));
    co_return Result<void>{};
  }
  Task<Result<bool>> Touch(std::string_view peer_id, std::string_view node_id,
                           std::chrono::milliseconds) override {
    if (fail_touch) co_return Error(UV_EIO);
    // `co_await X({...})` 的 braced-init 实参会让 GCC 11 ICE：先落成具名 vector。
    const std::vector<std::string> peers{std::string(peer_id)};
    auto resolved = co_await routes->ResolveBatch(peers);
    if (!resolved) co_return Error(resolved.error());
    const auto it = resolved->find(std::string(peer_id));
    const bool same = it != resolved->end() && it->second.node_id == node_id;
    co_return same;
  }
  Task<Result<bool>> Retract(std::string_view peer_id, std::string_view node_id) override {
    if (fail_retract) co_return Error(UV_EIO);
    const std::vector<std::string> peers{std::string(peer_id)};
    auto resolved = co_await routes->ResolveBatch(peers);
    if (!resolved) co_return Error(resolved.error());
    const auto it = resolved->find(std::string(peer_id));
    if (it == resolved->end() || it->second.node_id != node_id) co_return false;
    co_return routes->RemoveRoute(peer_id);
  }
};

struct Harness {
  LoopFixture fixture;
  std::shared_ptr<MemoryPushRouteResolver> routes = std::make_shared<MemoryPushRouteResolver>();
  std::shared_ptr<MemoryPushRouteWriter> writer = MemoryPushRouteWriter::Create(routes);
  std::shared_ptr<SessionRouteKeeper> keeper;

  explicit Harness(std::string node = "node-a") {
    SessionRouteOptions options;
    options.node_id = std::move(node);
    keeper = SessionRouteKeeper::Create(writer, options);
  }

  /// 路由表现在说这个 peer 挂在哪个节点（空串 = 没有路由）。
  std::string node_of(const std::string& peer) {
    Result<std::map<std::string, PushRoute>> resolved = Error(UV_EIO);
    if (!RunSync(fixture, routes->ResolveBatch({peer}), &resolved) || !resolved) {
      return "<resolve-failed>";
    }
    const auto it = resolved->find(peer);
    return it == resolved->end() ? std::string() : it->second.node_id;
  }
};

// ---------------------------------------------------------------------------
// 1. 内存写侧
// ---------------------------------------------------------------------------

UVPP_TEST(session_route, memory_writer_put_touch_retract_owner_semantics) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto routes = std::make_shared<MemoryPushRouteResolver>();
  auto writer = MemoryPushRouteWriter::Create(routes);
  CHECK_TRUE(writer != nullptr);

  Result<void> put = Error(UV_EIO);
  CHECK_TRUE(RunVoid(fixture, writer->Put("peer-1", "node-a", kSessionRouteTtl), &put));
  CHECK_TRUE(put.has_value());
  CHECK_EQ(routes->size(), std::size_t{1});

  Result<bool> touch = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, writer->Touch("peer-1", "node-a", kSessionRouteTtl), &touch));
  CHECK_TRUE(touch.has_value());
  CHECK_TRUE(*touch);

  // 不是 owner：续期不许成功（否则旧节点的断开事件能续别人的路由的命）。
  CHECK_TRUE(RunSync(fixture, writer->Touch("peer-1", "node-b", kSessionRouteTtl), &touch));
  CHECK_TRUE(touch.has_value());
  CHECK_FALSE(*touch);

  // 不是 owner：释放也不许成功，路由必须原地保留。
  CHECK_TRUE(RunSync(fixture, writer->Retract("peer-1", "node-b"), &touch));
  CHECK_TRUE(touch.has_value());
  CHECK_FALSE(*touch);
  CHECK_EQ(routes->size(), std::size_t{1});

  CHECK_TRUE(RunSync(fixture, writer->Retract("peer-1", "node-a"), &touch));
  CHECK_TRUE(touch.has_value());
  CHECK_TRUE(*touch);
  CHECK_EQ(routes->size(), std::size_t{0});

  // 已经没了：再删一次是"没删到"，不是错误。
  CHECK_TRUE(RunSync(fixture, writer->Retract("peer-1", "node-a"), &touch));
  CHECK_TRUE(touch.has_value());
  CHECK_FALSE(*touch);

  // 空 id 一律参数错误（不写空键）。
  CHECK_TRUE(RunVoid(fixture, writer->Put("", "node-a", kSessionRouteTtl), &put));
  CHECK_EQ(put.error(), static_cast<int>(UV_EINVAL));
  CHECK_TRUE(RunSync(fixture, writer->Retract("", "node-a"), &touch));
  CHECK_EQ(touch.error(), static_cast<int>(UV_EINVAL));
  CHECK_EQ(routes->size(), std::size_t{0});
  fixture.Stop();
}

// ---------------------------------------------------------------------------
// 2. 记账装配
// ---------------------------------------------------------------------------

UVPP_TEST(session_route, keeper_rejects_ttl_not_above_refresh) {
  auto routes = std::make_shared<MemoryPushRouteResolver>();
  auto writer = MemoryPushRouteWriter::Create(routes);

  SessionRouteOptions ok;
  ok.node_id = "node-a";
  ok.ttl = 60s;
  ok.refresh = 20s;
  CHECK_TRUE(SessionRouteKeeper::Create(writer, ok) != nullptr);

  SessionRouteOptions equal = ok;
  equal.ttl = 20s;  // == refresh：键会在下一次续期前过期
  CHECK_TRUE(SessionRouteKeeper::Create(writer, equal) == nullptr);

  SessionRouteOptions inverted = ok;
  inverted.ttl = 10s;
  inverted.refresh = 20s;
  CHECK_TRUE(SessionRouteKeeper::Create(writer, inverted) == nullptr);

  SessionRouteOptions anonymous = ok;
  anonymous.node_id.clear();
  CHECK_TRUE(SessionRouteKeeper::Create(writer, anonymous) == nullptr);

  SessionRouteOptions zero = ok;
  zero.refresh = 0ms;
  CHECK_TRUE(SessionRouteKeeper::Create(writer, zero) == nullptr);

  CHECK_TRUE(SessionRouteKeeper::Create(nullptr, ok) == nullptr);
  CHECK_EQ(kSessionRouteRefresh.count(), static_cast<std::chrono::milliseconds::rep>(20'000));
  CHECK_TRUE(kSessionRouteTtl > kSessionRouteRefresh);
}

// ---------------------------------------------------------------------------
// 3. 注册 / 心跳
// ---------------------------------------------------------------------------

UVPP_TEST(session_route, register_publishes_route_and_tracks_peer) {
  Harness h;
  CHECK_EQ(h.fixture.Start(), 0);
  CHECK_TRUE(h.keeper != nullptr);

  Result<void> registered = Error(UV_EIO);
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered("peer-1", 1000), &registered));
  CHECK_TRUE(registered.has_value());
  CHECK_EQ(h.node_of("peer-1"), std::string("node-a"));
  CHECK_TRUE(h.keeper->tracked("peer-1"));
  CHECK_EQ(h.keeper->live(), std::size_t{1});
  CHECK_EQ(h.keeper->stats().published, std::uint64_t{1});

  // 重复注册是幂等覆盖（重连后重复注册不该多算一条在线）。
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered("peer-1", 1100), &registered));
  CHECK_TRUE(registered.has_value());
  CHECK_EQ(h.keeper->live(), std::size_t{1});
  CHECK_EQ(h.keeper->stats().published, std::uint64_t{2});

  // 空 peer：参数错误，不写键、不记在线。
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered("", 1200), &registered));
  CHECK_EQ(registered.error(), static_cast<int>(UV_EINVAL));
  CHECK_EQ(h.keeper->live(), std::size_t{1});
  CHECK_EQ(h.routes->size(), std::size_t{1});
  h.fixture.Stop();
}

UVPP_TEST(session_route, heartbeat_throttled_until_refresh_interval) {
  Harness h;
  CHECK_EQ(h.fixture.Start(), 0);
  Result<void> registered = Error(UV_EIO);
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered("peer-1", 10'000), &registered));
  CHECK_TRUE(registered.has_value());

  // 没到点：只记 throttled，不碰写侧。
  Result<bool> beat = Error(UV_EIO);
  CHECK_TRUE(RunSync(h.fixture, h.keeper->OnHeartbeat("peer-1", 15'000), &beat));
  CHECK_TRUE(beat.has_value());
  CHECK_TRUE(*beat);
  CHECK_EQ(h.keeper->stats().throttled, std::uint64_t{1});
  CHECK_EQ(h.keeper->stats().refreshed, std::uint64_t{0});

  // 到点：续期一次。
  CHECK_TRUE(RunSync(h.fixture, h.keeper->OnHeartbeat("peer-1", 30'000), &beat));
  CHECK_TRUE(beat.has_value());
  CHECK_TRUE(*beat);
  CHECK_EQ(h.keeper->stats().refreshed, std::uint64_t{1});
  CHECK_EQ(h.node_of("peer-1"), std::string("node-a"));

  // 时钟回退（now < last）：按"该续了"处理，不能因为一次校时把续期永久停住。
  CHECK_TRUE(RunSync(h.fixture, h.keeper->OnHeartbeat("peer-1", 1'000), &beat));
  CHECK_TRUE(beat.has_value());
  CHECK_TRUE(*beat);
  CHECK_EQ(h.keeper->stats().refreshed, std::uint64_t{2});

  // 从未注册过的 peer（注册帧丢了）：心跳顺手补一次写，别让活着的连接没有路由。
  CHECK_TRUE(RunSync(h.fixture, h.keeper->OnHeartbeat("peer-2", 31'000), &beat));
  CHECK_TRUE(beat.has_value());
  CHECK_TRUE(*beat);
  CHECK_EQ(h.node_of("peer-2"), std::string("node-a"));
  CHECK_TRUE(h.keeper->tracked("peer-2"));
  CHECK_EQ(h.keeper->live(), std::size_t{2});
  h.fixture.Stop();
}

UVPP_TEST(session_route, heartbeat_reclaims_route_taken_by_another_node) {
  Harness h;
  CHECK_EQ(h.fixture.Start(), 0);
  Result<void> registered = Error(UV_EIO);
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered("peer-1", 1000), &registered));
  CHECK_TRUE(registered.has_value());

  // 另一个节点抢先写了同一个 peer（真集群里是同一 peer 在那边重连）。
  h.routes->SetRoute("peer-1", "node-b");
  CHECK_EQ(h.node_of("peer-1"), std::string("node-b"));

  Result<bool> beat = Error(UV_EIO);
  CHECK_TRUE(RunSync(h.fixture, h.keeper->OnHeartbeat("peer-1", 1000 + 20'000), &beat));
  CHECK_TRUE(beat.has_value());
  CHECK_TRUE(*beat);
  CHECK_EQ(h.keeper->stats().reclaimed, std::uint64_t{1});
  CHECK_EQ(h.keeper->stats().refreshed, std::uint64_t{0});
  // 我们的连接还活着，所以必须抢回来（否则扇出会飘到对面去）。
  CHECK_EQ(h.node_of("peer-1"), std::string("node-a"));
  h.fixture.Stop();
}

// ---------------------------------------------------------------------------
// 4. 断开 / 扫描 / 收尾
// ---------------------------------------------------------------------------

UVPP_TEST(session_route, detach_retracts_own_route_and_skips_foreign) {
  Harness h;
  CHECK_EQ(h.fixture.Start(), 0);
  Result<void> registered = Error(UV_EIO);
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered("peer-1", 1000), &registered));
  CHECK_TRUE(registered.has_value());

  Result<bool> detached = Error(UV_EIO);
  CHECK_TRUE(RunSync(h.fixture, h.keeper->OnDetached("peer-1"), &detached));
  CHECK_TRUE(detached.has_value());
  CHECK_TRUE(*detached);
  CHECK_EQ(h.keeper->stats().retracted, std::uint64_t{1});
  CHECK_EQ(h.keeper->live(), std::size_t{0});
  CHECK_FALSE(h.keeper->tracked("peer-1"));
  CHECK_EQ(h.routes->size(), std::size_t{0});

  // 新一轮：被接管后旧连接的断开事件不得删新路由。
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered("peer-1", 2000), &registered));
  CHECK_TRUE(registered.has_value());
  h.routes->SetRoute("peer-1", "node-b");
  CHECK_TRUE(RunSync(h.fixture, h.keeper->OnDetached("peer-1"), &detached));
  CHECK_TRUE(detached.has_value());
  CHECK_FALSE(*detached);
  CHECK_EQ(h.keeper->stats().retract_skipped, std::uint64_t{1});
  CHECK_EQ(h.node_of("peer-1"), std::string("node-b"));
  // 本地在线集合仍然清掉：本连接确实没了，对账口径是"本进程还认为在线的"。
  CHECK_FALSE(h.keeper->tracked("peer-1"));
  h.fixture.Stop();
}

UVPP_TEST(session_route, sweep_renews_only_due_peers) {
  Harness h;
  CHECK_EQ(h.fixture.Start(), 0);
  for (const char* peer : {"peer-1", "peer-2", "peer-3"}) {
    Result<void> registered = Error(UV_EIO);
    CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered(peer, 5000), &registered));
    CHECK_TRUE(registered.has_value());
  }

  // 刚写过：一个都不该续。
  Result<std::size_t> renewed = Error(UV_EIO);
  CHECK_TRUE(RunSync(h.fixture, h.keeper->Sweep(6000), &renewed));
  CHECK_TRUE(renewed.has_value());
  CHECK_EQ(*renewed, std::size_t{0});
  CHECK_EQ(h.keeper->stats().sweeps, std::uint64_t{1});

  // 到点：三条一起续。
  CHECK_TRUE(RunSync(h.fixture, h.keeper->Sweep(5000 + 20'000), &renewed));
  CHECK_TRUE(renewed.has_value());
  CHECK_EQ(*renewed, std::size_t{3});
  CHECK_EQ(h.keeper->stats().refreshed, std::uint64_t{3});
  CHECK_EQ(h.keeper->live(), std::size_t{3});
  h.fixture.Stop();
}

UVPP_TEST(session_route, retract_all_clears_online_set_and_keys) {
  Harness h;
  CHECK_EQ(h.fixture.Start(), 0);
  for (const char* peer : {"peer-1", "peer-2"}) {
    Result<void> registered = Error(UV_EIO);
    CHECK_TRUE(RunVoid(h.fixture, h.keeper->OnRegistered(peer, 1000), &registered));
    CHECK_TRUE(registered.has_value());
  }
  CHECK_EQ(h.routes->size(), std::size_t{2});

  CHECK_TRUE(RunBare(h.fixture, h.keeper->RetractAll()));
  CHECK_EQ(h.keeper->live(), std::size_t{0});
  CHECK_EQ(h.routes->size(), std::size_t{0});
  CHECK_EQ(h.keeper->stats().retracted, std::uint64_t{2});
  h.fixture.Stop();
}

UVPP_TEST(session_route, failed_writes_are_counted_and_peer_left_untracked) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto writer = std::make_shared<ScriptedRouteWriter>();
  SessionRouteOptions options;
  options.node_id = "node-a";
  auto keeper = SessionRouteKeeper::Create(writer, options);
  CHECK_TRUE(keeper != nullptr);

  writer->fail_put = true;
  Result<void> registered = Error(UV_EIO);
  CHECK_TRUE(RunVoid(fixture, keeper->OnRegistered("peer-1", 1000), &registered));
  CHECK_FALSE(registered.has_value());
  CHECK_EQ(registered.error(), static_cast<int>(UV_EIO));
  CHECK_EQ(keeper->stats().publish_failures, std::uint64_t{1});
  // 写失败不记在线：排空对账必须能看见"这条还没写成功"。
  CHECK_FALSE(keeper->tracked("peer-1"));
  CHECK_EQ(keeper->live(), std::size_t{0});

  // 心跳补写同样失败：记账归 publish_failures，不当成"续期失败"。
  Result<bool> beat = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, keeper->OnHeartbeat("peer-1", 2000), &beat));
  CHECK_FALSE(beat.has_value());
  CHECK_EQ(keeper->stats().publish_failures, std::uint64_t{2});
  CHECK_EQ(keeper->live(), std::size_t{0});

  // 写通了以后，续期失败与删除失败各自记账。
  writer->fail_put = false;
  CHECK_TRUE(RunVoid(fixture, keeper->OnRegistered("peer-1", 3000), &registered));
  CHECK_TRUE(registered.has_value());
  CHECK_EQ(keeper->live(), std::size_t{1});

  writer->fail_touch = true;
  CHECK_TRUE(RunSync(fixture, keeper->OnHeartbeat("peer-1", 3000 + 20'000), &beat));
  CHECK_FALSE(beat.has_value());
  CHECK_EQ(keeper->stats().refresh_failures, std::uint64_t{1});
  CHECK_TRUE(keeper->tracked("peer-1"));  // 续期失败仍在线，下轮再试

  writer->fail_retract = true;
  Result<bool> detached = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, keeper->OnDetached("peer-1"), &detached));
  CHECK_FALSE(detached.has_value());
  CHECK_EQ(keeper->stats().retract_failures, std::uint64_t{1});
  // 删除失败保留在线标记：残留要让排空对账看见，不能当干净。
  CHECK_TRUE(keeper->tracked("peer-1"));
  CHECK_EQ(keeper->live(), std::size_t{1});

  // 恢复后重试能清干净。
  writer->fail_retract = false;
  CHECK_TRUE(RunSync(fixture, keeper->OnDetached("peer-1"), &detached));
  CHECK_TRUE(detached.has_value());
  CHECK_TRUE(*detached);
  CHECK_EQ(keeper->live(), std::size_t{0});
  CHECK_EQ(keeper->stats().retracted, std::uint64_t{1});
  fixture.Stop();
}

// ---------------------------------------------------------------------------
// 5. Redis 命令形状（形状单测，不需要真 Redis）
// ---------------------------------------------------------------------------

#if UVPP_HAS_REDIS
UVPP_TEST(session_route, redis_plan_argv_shapes) {
  PushDeliveryKeys keys;
  CHECK_EQ(keys.Route("peer-1"), std::string("sig:route:peer-1"));

  const auto put = uvpp::signaling::PlanRoutePut(keys.Route("peer-1"), "node-a", 60s);
  CHECK_EQ(put.argv.size(), std::size_t{5});
  CHECK_EQ(put.argv[0], std::string("SET"));
  CHECK_EQ(put.argv[1], std::string("sig:route:peer-1"));
  CHECK_EQ(put.argv[2], std::string("node-a"));
  CHECK_EQ(put.argv[3], std::string("PX"));
  CHECK_EQ(put.argv[4], std::string("60000"));

  // 续期/释放都是 CAS：值必须仍是本节点才动手。
  const auto touch = uvpp::signaling::PlanRouteTouch(keys.Route("peer-1"), "node-a", 60s);
  CHECK_EQ(touch.argv.size(), std::size_t{6});
  CHECK_EQ(touch.argv[0], std::string("EVAL"));
  CHECK_TRUE(touch.argv[1].find("PEXPIRE") != std::string::npos);
  CHECK_TRUE(touch.argv[1].find("GET") != std::string::npos);
  CHECK_EQ(touch.argv[2], std::string("1"));
  CHECK_EQ(touch.argv[3], std::string("sig:route:peer-1"));
  CHECK_EQ(touch.argv[4], std::string("node-a"));
  CHECK_EQ(touch.argv[5], std::string("60000"));

  const auto retract = uvpp::signaling::PlanRouteRetract(keys.Route("peer-1"), "node-a");
  CHECK_EQ(retract.argv.size(), std::size_t{5});
  CHECK_EQ(retract.argv[0], std::string("EVAL"));
  CHECK_TRUE(retract.argv[1].find("DEL") != std::string::npos);
  CHECK_EQ(retract.argv[2], std::string("1"));
  CHECK_EQ(retract.argv[3], std::string("sig:route:peer-1"));
  CHECK_EQ(retract.argv[4], std::string("node-a"));
}

UVPP_TEST(session_route, redis_writer_factory_rejects_null_inputs) {
  // 两个 `Create` 重载（executor / client）在 `nullptr` 上是二义的：显式给类型。
  std::shared_ptr<uvpp::signaling::SignalingRedisExecutor> no_executor;
  CHECK_TRUE(uvpp::signaling::RedisPushRouteWriter::Create(no_executor) == nullptr);
  std::shared_ptr<uvpp::store::redis::Client> no_client;
  CHECK_TRUE(uvpp::signaling::RedisPushRouteWriter::Create(no_client) == nullptr);
}
#endif  // UVPP_HAS_REDIS


// ---------------------------------------------------------------------------
// MarkPublished：路由已经在合并认领脚本里写掉了（L9 第二十一片）
// ---------------------------------------------------------------------------
//
// 这条口径很容易写错：合并路径下 keeper **不能**再发一次 `SET`（白跑一次 RTT，而且两个
// TTL 起点不同会让续期节奏打架），但它必须把 peer 记进在线集合——`live()` 是排空对账的
// 唯一依据，漏记就等于"路由还活着而进程以为自己是干净的"，上一片刚修好的洞会重新打开。

UVPP_TEST(session_route, mark_refreshed_and_mark_reclaimed_split_bookkeeping_from_commands) {
  Harness h;
  CHECK_EQ(h.fixture.Start(), 0);

  h.keeper->MarkPublished("peer-1", 1000);
  CHECK_EQ(h.routes->size(), std::size_t{0});

  // 合并心跳续上了：只推进节流时钟，不发命令，但记账必须算"续过"。
  h.keeper->MarkRefreshed("peer-1", 21'000);
  CHECK_EQ(h.keeper->stats().refreshed, std::uint64_t{1});
  CHECK_EQ(h.keeper->stats().reclaimed, std::uint64_t{0});
  CHECK_EQ(h.routes->size(), std::size_t{0});
  CHECK_EQ(h.keeper->live(), std::size_t{1});
  // 时钟推到 21 s 之后，keeper 自己的节流就认为"刚续过"——不会立刻再补一次 Touch。
  Result<bool> beat = Error(UV_EIO);
  CHECK_TRUE(RunSync(h.fixture, h.keeper->OnHeartbeat("peer-1", 21'500), &beat));
  CHECK_TRUE(beat.has_value());
  CHECK_EQ(h.keeper->stats().throttled, std::uint64_t{1});

  // 合并心跳发现路由丢了：必须抢回来（这是唯一会因心跳发 Put 的路径）。
  Result<void> reclaimed = Error(UV_EIO);
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->MarkReclaimed("peer-1", 41'000), &reclaimed));
  CHECK_TRUE(reclaimed.has_value());
  CHECK_EQ(h.keeper->stats().reclaimed, std::uint64_t{1});
  CHECK_EQ(h.node_of("peer-1"), std::string("node-a"));
  CHECK_EQ(h.keeper->live(), std::size_t{1});

  // 空 peer 一律参数错误，不能静默把空键写进 Redis。
  Result<void> bad = Error(UV_EIO);
  CHECK_TRUE(RunVoid(h.fixture, h.keeper->MarkReclaimed("", 42'000), &bad));
  CHECK_FALSE(bad.has_value());
  CHECK_EQ(bad.error(), static_cast<int>(UV_EINVAL));
  h.fixture.Stop();
}

UVPP_TEST(session_route, mark_published_records_online_set_without_writing_again) {
  Harness harness;
  CHECK_EQ(harness.fixture.Start(), 0);
  CHECK_TRUE(harness.keeper != nullptr);

  harness.keeper->MarkPublished("peer-1", 1000);
  CHECK_TRUE(harness.keeper->tracked("peer-1"));
  CHECK_EQ(harness.keeper->live(), std::size_t{1});
  CHECK_EQ(harness.keeper->stats().published, std::uint64_t{1});
  // 没有再发一次写：写侧里根本没这条路由（合并路径下是租约脚本写的，keeper 不碰）。
  CHECK_EQ(harness.routes->size(), std::size_t{0});

  // 记进去之后，心跳续期就按正常路径走（这时才真的去 Touch）。
  Result<bool> refreshed = Error(UV_EIO);
  CHECK_TRUE(RunSync(harness.fixture, harness.keeper->OnHeartbeat("peer-1", 30000), &refreshed));
  CHECK_TRUE(refreshed.has_value());
  CHECK_EQ(harness.keeper->stats().throttled, std::uint64_t{0});

  // 空 peer 是编程错误，不能静默污染在线集合。
  harness.keeper->MarkPublished("", 40000);
  CHECK_EQ(harness.keeper->live(), std::size_t{1});
  harness.fixture.Stop();
}

}  // namespace
