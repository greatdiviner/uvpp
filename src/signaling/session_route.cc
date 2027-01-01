// uvpp - `sig:route` 写侧实现（内存 + Redis），以及会话路由记账。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/session_route.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 内存实现
// ---------------------------------------------------------------------------

std::shared_ptr<MemoryPushRouteWriter> MemoryPushRouteWriter::Create(
    std::shared_ptr<MemoryPushRouteResolver> routes) {
  if (routes == nullptr) {
    return nullptr;
  }
  return std::shared_ptr<MemoryPushRouteWriter>(new MemoryPushRouteWriter(std::move(routes)));
}

Task<Result<void>> MemoryPushRouteWriter::Put(std::string_view peer_id, std::string_view node_id,
                                              std::chrono::milliseconds /*ttl*/) {
  if (peer_id.empty() || node_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  routes_->SetRoute(std::string(peer_id), std::string(node_id));
  co_return Result<void>{};
}

Task<Result<bool>> MemoryPushRouteWriter::Touch(std::string_view peer_id, std::string_view node_id,
                                                std::chrono::milliseconds /*ttl*/) {
  if (peer_id.empty() || node_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  // 进程内表没有 TTL：续期只是核对 owner。
  // 注意：`co_await X({std::string(peer_id)})` 里带 braced-init 实参会让 GCC 11 在
  // `build_special_member_call` 上直接 ICE，参数必须先落成具名容器再传。
  const std::vector<std::string> peers{std::string(peer_id)};
  auto route = co_await routes_->ResolveBatch(peers);
  if (!route) {
    co_return Error(route.error());
  }
  const auto it = route->find(std::string(peer_id));
  const bool same = it != route->end() && it->second.node_id == node_id;
  co_return Result<bool>{same};
}

Task<Result<bool>> MemoryPushRouteWriter::Retract(std::string_view peer_id,
                                                  std::string_view node_id) {
  if (peer_id.empty() || node_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::vector<std::string> peers{std::string(peer_id)};
  auto route = co_await routes_->ResolveBatch(peers);
  if (!route) {
    co_return Error(route.error());
  }
  const auto it = route->find(std::string(peer_id));
  if (it == route->end() || it->second.node_id != node_id) {
    co_return Result<bool>{false};  // 已经被接管：旧断开不得删新路由
  }
  co_return Result<bool>{routes_->RemoveRoute(peer_id)};
}

#if UVPP_HAS_REDIS

// ---------------------------------------------------------------------------
// Redis 实现
// ---------------------------------------------------------------------------

namespace {

/// 续期：值仍是本节点才刷 TTL。返回 1/0（与 `sig:conn` 的 touch 同一形状）。
constexpr char kRouteTouchScript[] =
    "if redis.call('GET', KEYS[1]) == ARGV[1] then "
    "redis.call('PEXPIRE', KEYS[1], ARGV[2]) "
    "return 1 end "
    "return 0";

/// 释放：值仍是本节点才删。返回 1/0。
constexpr char kRouteRetractScript[] =
    "if redis.call('GET', KEYS[1]) == ARGV[1] then "
    "return redis.call('DEL', KEYS[1]) end "
    "return 0";

std::string FormatMs(std::chrono::milliseconds value) {
  return std::to_string(value.count() > 0 ? value.count() : 0);
}

}  // namespace

PlannedRedisCommand PlanRoutePut(std::string_view key, std::string_view node_id,
                                 std::chrono::milliseconds ttl) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(6);
  argv.emplace_back("SET");
  argv.emplace_back(key);
  argv.emplace_back(node_id);
  argv.emplace_back("PX");
  argv.push_back(FormatMs(ttl));
  return planned;
}

PlannedRedisCommand PlanRouteTouch(std::string_view key, std::string_view node_id,
                                   std::chrono::milliseconds ttl) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(6);
  argv.emplace_back("EVAL");
  argv.emplace_back(kRouteTouchScript);
  argv.emplace_back("1");
  argv.emplace_back(key);
  argv.emplace_back(node_id);
  argv.push_back(FormatMs(ttl));
  return planned;
}

PlannedRedisCommand PlanRouteRetract(std::string_view key, std::string_view node_id) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(5);
  argv.emplace_back("EVAL");
  argv.emplace_back(kRouteRetractScript);
  argv.emplace_back("1");
  argv.emplace_back(key);
  argv.emplace_back(node_id);
  return planned;
}

std::shared_ptr<RedisPushRouteWriter> RedisPushRouteWriter::Create(
    std::shared_ptr<SignalingRedisExecutor> executor, PushDeliveryKeys keys) {
  if (executor == nullptr) {
    return nullptr;
  }
  return std::shared_ptr<RedisPushRouteWriter>(
      new RedisPushRouteWriter(std::move(executor), std::move(keys)));
}

std::shared_ptr<RedisPushRouteWriter> RedisPushRouteWriter::Create(
    std::shared_ptr<store::redis::Client> client, PushDeliveryKeys keys) {
  if (client == nullptr) {
    return nullptr;
  }
  return Create(std::make_shared<ClientSignalingRedisExecutor>(std::move(client)), std::move(keys));
}

Task<Result<store::redis::Reply>> RedisPushRouteWriter::Exec(
    const store::redis::Command& command) {
  if (executor_ == nullptr) {
    co_return Error(UV_EINVAL);
  }
  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    co_return Error(UV_EIO);
  }
  co_return *reply;
}

/// CAS 结果：Redis 整数 1/0。把"形状不对"也当成错误——严格解析在这里同样适用。
Task<Result<bool>> RedisPushRouteWriter::ExecCas(const store::redis::Command& command) {
  auto reply = co_await Exec(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->type() != store::redis::Reply::Type::kInteger) {
    co_return Error(UV_EIO);
  }
  co_return reply->AsInt() != 0;
}

Task<Result<void>> RedisPushRouteWriter::Put(std::string_view peer_id, std::string_view node_id,
                                             std::chrono::milliseconds ttl) {
  if (peer_id.empty() || node_id.empty() || ttl.count() <= 0) {
    co_return Error(UV_EINVAL);
  }
  auto reply = co_await Exec(ToCommand(PlanRoutePut(keys_.Route(peer_id), node_id, ttl)));
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->type() != store::redis::Reply::Type::kStatus) {
    co_return Error(UV_EIO);
  }
  co_return Result<void>{};
}

Task<Result<bool>> RedisPushRouteWriter::Touch(std::string_view peer_id, std::string_view node_id,
                                               std::chrono::milliseconds ttl) {
  if (peer_id.empty() || node_id.empty() || ttl.count() <= 0) {
    co_return Error(UV_EINVAL);
  }
  co_return co_await ExecCas(ToCommand(PlanRouteTouch(keys_.Route(peer_id), node_id, ttl)));
}

Task<Result<bool>> RedisPushRouteWriter::Retract(std::string_view peer_id,
                                                 std::string_view node_id) {
  if (peer_id.empty() || node_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  co_return co_await ExecCas(ToCommand(PlanRouteRetract(keys_.Route(peer_id), node_id)));
}

#endif  // UVPP_HAS_REDIS

// ---------------------------------------------------------------------------
// 会话路由记账
// ---------------------------------------------------------------------------

std::shared_ptr<SessionRouteKeeper> SessionRouteKeeper::Create(
    std::shared_ptr<PushRouteWriter> writer, SessionRouteOptions options) {
  if (writer == nullptr || !options.validate()) {
    return nullptr;
  }
  return std::shared_ptr<SessionRouteKeeper>(new SessionRouteKeeper(std::move(writer), std::move(options)));
}

Task<Result<void>> SessionRouteKeeper::OnRegistered(std::string_view peer_id,
                                                    std::uint64_t now_ms) {
  if (peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  auto put = co_await writer_->Put(peer_id, options_.node_id, options_.ttl);
  if (!put) {
    stats_.publish_failures += 1;
    // 失败也不记online：排空对账必须能看见"这条还没写成功"。
    co_return Error(put.error());
  }
  stats_.published += 1;
  last_refresh_ms_[std::string(peer_id)] = now_ms;
  co_return Result<void>{};
}

void SessionRouteKeeper::MarkPublished(std::string_view peer_id, std::uint64_t now_ms) {
  if (peer_id.empty()) return;
  stats_.published += 1;
  last_refresh_ms_[std::string(peer_id)] = now_ms;
}

void SessionRouteKeeper::MarkRefreshed(std::string_view peer_id, std::uint64_t now_ms) {
  if (peer_id.empty()) return;
  stats_.refreshed += 1;
  last_refresh_ms_[std::string(peer_id)] = now_ms;
}

Task<Result<void>> SessionRouteKeeper::MarkReclaimed(std::string_view peer_id,
                                                     std::uint64_t now_ms) {
  if (peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  auto put = co_await writer_->Put(peer_id, options_.node_id, options_.ttl);
  if (!put) {
    stats_.publish_failures += 1;
    co_return Error(put.error());
  }
  stats_.reclaimed += 1;
  last_refresh_ms_[std::string(peer_id)] = now_ms;
  co_return Result<void>{};
}

Task<Result<bool>> SessionRouteKeeper::OnHeartbeat(std::string_view peer_id,
                                                   std::uint64_t now_ms) {
  if (peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::string key(peer_id);
  const auto it = last_refresh_ms_.find(key);
  if (it == last_refresh_ms_.end()) {
    // 没登记过（注册帧丢了或来自别的路径）：顺手补一次写，别让在线客户端没路由。
    auto put = co_await writer_->Put(peer_id, options_.node_id, options_.ttl);
    if (!put) {
      stats_.publish_failures += 1;
      co_return Error(put.error());
    }
    stats_.published += 1;
    last_refresh_ms_[key] = now_ms;
    co_return Result<bool>{true};
  }
  // 到点才续：`now < last`（时钟回退）也按"该续了"处理，别让一次校时把续期永久停住。
  const bool due = now_ms < it->second ||
                   now_ms - it->second >= static_cast<std::uint64_t>(options_.refresh.count());
  if (!due) {
    stats_.throttled += 1;
    co_return Result<bool>{true};
  }

  auto touched = co_await writer_->Touch(peer_id, options_.node_id, options_.ttl);
  if (!touched) {
    stats_.refresh_failures += 1;
    co_return Error(touched.error());
  }
  if (*touched) {
    stats_.refreshed += 1;
    it->second = now_ms;
    co_return Result<bool>{true};
  }
  // 被别的节点接管了：我们的连接还活着，所以必须抢回来（否则扇出会飘到对面去）。
  auto put = co_await writer_->Put(peer_id, options_.node_id, options_.ttl);
  if (!put) {
    stats_.publish_failures += 1;
    co_return Error(put.error());
  }
  stats_.reclaimed += 1;
  it->second = now_ms;
  co_return Result<bool>{true};
}

Task<Result<bool>> SessionRouteKeeper::OnDetached(std::string_view peer_id) {
  if (peer_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::string key(peer_id);
  auto retracted = co_await writer_->Retract(peer_id, options_.node_id);
  if (!retracted) {
    stats_.retract_failures += 1;
    // 失败时**保留**在线标记：排空对账要看到它，别把残留当干净。
    co_return Error(retracted.error());
  }
  last_refresh_ms_.erase(key);
  if (*retracted) {
    stats_.retracted += 1;
  } else {
    stats_.retract_skipped += 1;
  }
  co_return Result<bool>{*retracted};
}

Task<Result<std::size_t>> SessionRouteKeeper::Sweep(std::uint64_t now_ms) {
  stats_.sweeps += 1;
  std::size_t renewed = 0;
  const auto due_after = static_cast<std::uint64_t>(options_.refresh.count());
  // 先拷一份 peer 列表：续期过程中可能有人注册/断开，改动这张表就会迭代失效。
  std::vector<std::string> peers;
  peers.reserve(last_refresh_ms_.size());
  for (const auto& entry : last_refresh_ms_) {
    if (now_ms < entry.second || now_ms - entry.second >= due_after) {
      peers.push_back(entry.first);
    }
  }
  for (const std::string& peer : peers) {
    auto heartbeat = co_await OnHeartbeat(peer, now_ms);
    if (!heartbeat) {
      continue;  // 已记账（refresh_failures / publish_failures），不让一条失败拖垮整轮
    }
    if (*heartbeat) {
      renewed += 1;
    }
  }
  co_return renewed;
}

Task<void> SessionRouteKeeper::RetractAll() {
  std::vector<std::string> peers;
  peers.reserve(last_refresh_ms_.size());
  for (const auto& entry : last_refresh_ms_) {
    peers.push_back(entry.first);
  }
  for (const std::string& peer : peers) {
    (void)co_await OnDetached(peer);
  }
  co_return;
}

}  // namespace signaling
}  // namespace uvpp
