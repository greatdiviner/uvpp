// uvpp - signaling Redis 介质单测（`sig:session:*` / `sig:conn:*`，PLAN-SIGNALING §14 L9 第四片）。
//
// 覆盖：会话写/读/删的键与 TTL 形状、坏值区分（ENOENT vs EIO）、
// 连接认领的接管判定、按 owner 释放（旧断开不删新路由）、续期只有 owner 能续。
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop.h>
#include <uvpp/signaling/redis_media.h>
#include <uvpp/signaling/protocol.h>

#include "test_framework.h"
#include "test_support.h"

#if UVPP_HAS_REDIS

#include <cstdio>
#include <chrono>
#include <exception>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <utility>
#include <vector>

namespace uvpp {
namespace signaling {
namespace {

using namespace std::chrono_literals;
namespace redis = uvpp::store::redis;

/// 一条命令跑完的最小驱动：任务不挂起，`RunNoWait()` 一轮即可。
template <class T>
struct Slot {
  void Set(Result<T> value) {
    std::lock_guard<std::mutex> lock(mutex);
    value_.emplace(std::move(value));
  }
  std::optional<Result<T>> Get() {
    std::lock_guard<std::mutex> lock(mutex);
    return value_;
  }

 private:
  std::mutex mutex;
  std::optional<Result<T>> value_;
};

template <class T>
Result<T> Drive(Loop* loop, Task<Result<T>> task, std::chrono::milliseconds budget = 5000ms) {
  auto slot = std::make_shared<Slot<T>>();
  UVPP_GO(loop, [](std::shared_ptr<Slot<T>> out, Task<Result<T>> body) -> Task<void> {
    auto value = co_await std::move(body);
    out->Set(std::move(value));
  }(slot, std::move(task)));

  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    if (auto value = slot->Get(); value.has_value()) return std::move(*value);
    std::this_thread::sleep_for(1ms);
  }
  return Result<T>{Error(UV_ETIMEDOUT)};
}

bool DriveOk(Loop* loop, Task<Result<void>> task, std::chrono::milliseconds budget = 5000ms) {
  auto slot = std::make_shared<Slot<int>>();
  UVPP_GO(loop, [](std::shared_ptr<Slot<int>> out, Task<Result<void>> body) -> Task<void> {
    auto value = co_await std::move(body);
    out->Set(value ? Result<int>{0} : Result<int>{Error(value.error())});
  }(slot, std::move(task)));

  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    if (auto value = slot->Get(); value.has_value()) return static_cast<bool>(*value);
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

/// 会话脚本里 `HSET` 的字段顺序（与 `src/signaling/redis_media.cc` 的脚本逐字对应）。
constexpr const char* kSessionFields[] = {
    "peer_id",  "session_id",      "token_hash", "issued_at_ms", "expires_at_ms",
    "revoked",  "tenant_id",       "app_id",     "device_id",    "platform",
    "region",   "isp",             "endpoint_id", "endpoint_host", "endpoint_port",
    "endpoint_transport", "endpoint_name"};

/// 最小 Redis 假件：只实现本层发出的 `EVAL` / `HGETALL` / `DEL`，把命令原样记下来。
/// 目的不是模拟 Redis，而是锁住「我们发出去的到底是什么」（尤其是 Lua 的 KEYS/ARGV 下标）。
class FakeRedis final : public SignalingRedisExecutor {
 public:
  Task<Result<redis::Reply>> Execute(const redis::Command& command) override {
    std::vector<std::string> argv;
    for (std::size_t i = 0; i < command.argc(); ++i) argv.emplace_back(command.Arg(i));
    commands.push_back(argv);
    if (argv.empty()) co_return Error(UV_EINVAL);

    const std::string& name = argv[0];
    if (name == "EVAL" && argv.size() >= 4) {
      // numkeys 必须真的按 Redis 的语义切开：合并脚本有两把键，老的"KEYS[1]=argv[3]、
      // ARGV 从 argv[4] 起"在这里会把 keystwo 当成第一个 ARGV。
      const std::size_t numkeys = static_cast<std::size_t>(std::stoul(argv[2]));
      if (numkeys == 0 || argv.size() < 3 + numkeys) co_return Error(UV_EINVAL);
      std::vector<std::string> keys;
      keys.reserve(numkeys);
      for (std::size_t i = 0; i < numkeys; ++i) keys.push_back(argv[3 + i]);
      const std::string& script = argv[1];
      const std::string* script_argv = argv.data() + 3 + numkeys;
      const std::size_t argc = argv.size() - 3 - numkeys;
      co_return Eval(script, keys, script_argv, argc);
    }
    if (name == "HGETALL" && argv.size() == 2) {
      const auto it = hashes.find(argv[1]);
      std::vector<redis::Reply> items;
      if (it != hashes.end()) {
        for (const auto& [field, value] : it->second) {
          items.push_back(redis::Reply::Bulk(field));
          items.push_back(redis::Reply::Bulk(value));
        }
      }
      co_return redis::Reply::Array(std::move(items));
    }
    if (name == "SET" && argv.size() >= 6 && argv[3] == "NX" && argv[4] == "PX") {
      if (strings.count(argv[1]) != 0) co_return redis::Reply::Nil();
      strings[argv[1]] = argv[2];
      string_expires[argv[1]] = std::stoll(argv[5]);
      co_return redis::Reply::Status("OK");
    }
    if (name == "DEL" && argv.size() == 2) {
      co_return redis::Reply::Integer(static_cast<std::int64_t>(hashes.erase(argv[1])));
    }
    co_return redis::Reply::Error("unsupported");
  }

  redis::Reply Eval(const std::string& script, const std::vector<std::string>& keys,
                    const std::string* args, std::size_t argc) {
    const std::string& key = keys[0];
    // 幂等 begin：读 state → 占位 / 回放。
    if (script.find("'inflight'") != std::string::npos) {
      if (argc < 2) return redis::Reply::Error("bad begin argc");
      const auto it = hashes.find(key);
      if (it == hashes.end()) {
        auto& hash = hashes[key];
        hash["state"] = "inflight";
        hash["result"] = "";
        expires[key] = std::stoll(args[0]);
        return redis::Reply::Array({redis::Reply::Bulk("new"), redis::Reply::Bulk("")});
      }
      if (Field(it->second, "state") == "inflight") {
        return redis::Reply::Array({redis::Reply::Bulk("inflight"), redis::Reply::Bulk("")});
      }
      expires[key] = std::stoll(args[1]);
      return redis::Reply::Array(
          {redis::Reply::Bulk("duplicate"), redis::Reply::Bulk(Field(it->second, "result"))});
    }
    // 幂等 commit：state=done + result + TTL。
    if (script.find("'state', 'done'") != std::string::npos) {
      if (argc < 2) return redis::Reply::Error("bad commit argc");
      auto& hash = hashes[key];
      hash["state"] = "done";
      hash["result"] = args[0];
      expires[key] = std::stoll(args[1]);
      return redis::Reply::Integer(1);
    }
    // 幂等 abort：无 ARGV 的 DEL。
    if (script.find("return redis.call('DEL'") != std::string::npos && argc == 0) {
      const auto removed = hashes.erase(key);
      expires.erase(key);
      return redis::Reply::Integer(static_cast<std::int64_t>(removed));
    }
    // claim 合并写路由：脚本里多一句 `SET KEYS[2]`，ARGV[9]/ARGV[10] 是路由的值与 TTL。
    // 假件里也按"一条命令"处理：连接写和路由写一起生效，这样测试看到的原子性和真 Redis 一致。
    if (script.find("HMGET") != std::string::npos &&
        script.find("'SET', KEYS[2]") != std::string::npos) {
      if (argc < 10 || keys.size() < 2) return redis::Reply::Error("bad claim+route argc");
      auto& hash = hashes[key];
      const std::string previous_connection = Field(hash, "connection_id");
      const std::string previous_node = Field(hash, "node");
      const std::string previous_session = Field(hash, "session_id");
      hash["connection_id"] = args[0];
      hash["session_id"] = args[1];
      hash["node"] = args[2];
      hash["transport"] = args[3];
      hash["endpoint_id"] = args[4];
      hash["region"] = args[5];
      hash["updated_ms"] = args[6];
      expires[key] = std::stoll(args[7]);
      strings[keys[1]] = args[8];
      string_expires[keys[1]] = std::stoll(args[9]);
      return redis::Reply::Array({redis::Reply::Bulk(previous_connection),
                                  redis::Reply::Bulk(previous_node),
                                  redis::Reply::Bulk(previous_session)});
    }
    // claim：开头就 HMGET 前主。
    if (script.find("HMGET") != std::string::npos) {
      if (argc < 8) return redis::Reply::Error("bad claim argc");
      auto& hash = hashes[key];
      const std::string previous_connection = Field(hash, "connection_id");
      const std::string previous_node = Field(hash, "node");
      const std::string previous_session = Field(hash, "session_id");
      hash["connection_id"] = args[0];
      hash["session_id"] = args[1];
      hash["node"] = args[2];
      hash["transport"] = args[3];
      hash["endpoint_id"] = args[4];
      hash["region"] = args[5];
      hash["updated_ms"] = args[6];
      expires[key] = std::stoll(args[7]);
      return redis::Reply::Array({redis::Reply::Bulk(previous_connection),
                                  redis::Reply::Bulk(previous_node),
                                  redis::Reply::Bulk(previous_session)});
    }
    // session save：HSET 17 对字段 + PEXPIRE（ARGV 下标 18）。
    if (script.find("'token_hash'") != std::string::npos) {
      constexpr std::size_t field_count = sizeof(kSessionFields) / sizeof(kSessionFields[0]);
      if (argc < field_count + 1) return redis::Reply::Error("bad session argc");
      auto& hash = hashes[key];
      for (std::size_t i = 0; i < field_count; ++i) hash[kSessionFields[i]] = args[i];
      try {
        expires[key] = std::stoll(args[field_count]);
      } catch (const std::exception& e) {
        std::fprintf(stderr, "session save ttl arg=[%s] argc=%zu field_count=%zu err=%s\n",
                     args[field_count].c_str(), argc, field_count, e.what());
        return redis::Reply::Error("bad ttl");
      }
      return redis::Reply::Integer(1);
    }
    // 合并心跳：连接 CAS 与路由 CAS 各一段，返回 {conn, route}。
    if (script.find("'GET', KEYS[2]") != std::string::npos) {
      if (argc < 5 || keys.size() < 2) return redis::Reply::Error("bad touch+route argc");
      std::int64_t conn = 0;
      const auto it = hashes.find(key);
      if (it != hashes.end() && Field(it->second, "connection_id") == args[0]) {
        it->second["updated_ms"] = args[1];
        expires[key] = std::stoll(args[2]);
        conn = 1;
      }
      std::int64_t route = 0;
      const auto route_it = strings.find(keys[1]);
      if (route_it != strings.end() && route_it->second == args[3]) {
        string_expires[keys[1]] = std::stoll(args[4]);
        route = 1;
      }
      return redis::Reply::Array({redis::Reply::Integer(conn), redis::Reply::Integer(route)});
    }
    // touch：HGET owner 后 HSET updated_ms + PEXPIRE。
    if (script.find("'updated_ms', ARGV[2]") != std::string::npos) {
      if (argc < 3) return redis::Reply::Error("bad touch argc");
      const auto it = hashes.find(key);
      if (it == hashes.end() || Field(it->second, "connection_id") != args[0]) {
        return redis::Reply::Integer(0);
      }
      it->second["updated_ms"] = args[1];
      expires[key] = std::stoll(args[2]);
      return redis::Reply::Integer(1);
    }
    // release：DEL 当且仅当 owner 仍是自己。
    if (script.find("return redis.call('DEL'") != std::string::npos) {
      if (argc < 1) return redis::Reply::Error("bad release argc");
      const auto it = hashes.find(key);
      if (it == hashes.end() || Field(it->second, "connection_id") != args[0]) {
        return redis::Reply::Integer(0);
      }
      hashes.erase(it);
      expires.erase(key);
      return redis::Reply::Integer(1);
    }
    return redis::Reply::Error("unknown script");
  }

  static std::string Field(const std::map<std::string, std::string>& hash, std::string_view name) {
    const auto it = hash.find(std::string(name));
    return it == hash.end() ? std::string() : it->second;
  }

  std::vector<std::vector<std::string>> commands;
  std::map<std::string, std::map<std::string, std::string>> hashes;
  std::map<std::string, std::int64_t> expires;
  std::map<std::string, std::string> strings;
  std::map<std::string, std::int64_t> string_expires;
};

AccessSessionRecord MakeSession(std::uint64_t session_id, std::string token_hash) {
  AccessSessionRecord record;
  record.peer_id = "peer-1";
  record.session_id = session_id;
  record.token_hash = std::move(token_hash);
  record.issued_at_ms = 1000;
  record.expires_at_ms = 2000;
  record.tenant_id = "tenant-a";
  record.app_id = "app-1";
  record.device_id = "device-1";
  record.platform = "android";
  record.region = "cn-xa";
  record.isp = "cmcc";
  record.observed_endpoint.endpoint_id = "ep-1";
  record.observed_endpoint.host = "203.0.113.9";
  record.observed_endpoint.port = 8443;
  record.observed_endpoint.transport = wire::TransportType::kTlsTcp;
  record.observed_name = "203.0.113.9:8443";
  return record;
}

ConnIdentity MakeConn(std::string connection_id, std::string node, std::uint64_t session_id) {
  ConnIdentity identity;
  identity.connection_id = std::move(connection_id);
  identity.session_id = session_id;
  identity.node = std::move(node);
  identity.transport = "tls";
  identity.endpoint_id = "ep-1";
  identity.region = "cn-xa";
  identity.updated_ms = 4242;
  return identity;
}

// ---------------------------------------------------------------------------
// 1. 会话：键形状、TTL、往返
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_redis_media, session_save_roundtrip_and_ttl) {
  int error = 0;
  auto loop = Loop::Create(&error);
  CHECK_TRUE(loop != nullptr);
  auto fake = std::make_shared<FakeRedis>();
  auto store = RedisAccessSessionStore::CreateWithExecutor(fake, 7 * 24h);
  CHECK_TRUE(store != nullptr);

  const auto record = MakeSession(0x00000000000000abULL, "deadbeef");
  CHECK_TRUE(DriveOk(loop.get(), store->Save("sig:session:00000000000000ab", record)));

  // 键形状：`sig:session:{16 hex}`，一条 EVAL（HSET + PEXPIRE）搞定，不留「无 TTL」窗口。
  CHECK_EQ(fake->commands.size(), std::size_t{1});
  if (!fake->commands.empty()) {
    const auto& argv = fake->commands.front();
    CHECK_EQ(argv[0], std::string("EVAL"));
    CHECK_EQ(argv[2], std::string("1"));
    CHECK_EQ(argv[3], std::string("sig:session:00000000000000ab"));
  }
  CHECK_EQ(fake->expires["sig:session:00000000000000ab"], std::int64_t{604800000});

  auto loaded = Drive(loop.get(), store->Load("sig:session:00000000000000ab"));
  CHECK_TRUE(static_cast<bool>(loaded));
  if (loaded) {
    CHECK_EQ(loaded->session_id, std::uint64_t{0xab});
    CHECK_EQ(loaded->peer_id, std::string("peer-1"));
    CHECK_EQ(loaded->token_hash, std::string("deadbeef"));
    CHECK_EQ(loaded->tenant_id, std::string("tenant-a"));
    CHECK_EQ(loaded->device_id, std::string("device-1"));
    CHECK_EQ(loaded->observed_endpoint.port, std::uint32_t{8443});
    CHECK_EQ(static_cast<int>(loaded->observed_endpoint.transport),
             static_cast<int>(wire::TransportType::kTlsTcp));
    CHECK_FALSE(loaded->revoked);
  }

  CHECK_TRUE(DriveOk(loop.get(), store->Remove("sig:session:00000000000000ab")));
  CHECK_TRUE(fake->hashes.empty());
  auto gone = Drive(loop.get(), store->Load("sig:session:00000000000000ab"));
  CHECK_FALSE(static_cast<bool>(gone));
  CHECK_EQ(gone.error(), UV_ENOENT);
}

// ---------------------------------------------------------------------------
// 2. 坏值区分：键不存在 = ENOENT，键内容坏 = EIO
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_redis_media, session_load_distinguishes_missing_from_corrupt) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto fake = std::make_shared<FakeRedis>();
  auto store = RedisAccessSessionStore::CreateWithExecutor(fake);

  auto missing = Drive(loop.get(), store->Load("sig:session:00000000000000ff"));
  CHECK_EQ(missing.error(), UV_ENOENT);

  // 有键但没有 session_id：存储坏了，不能当成「token 过期」让客户端重新注册。
  fake->hashes["sig:session:00000000000000ff"]["peer_id"] = "peer-1";
  auto corrupt = Drive(loop.get(), store->Load("sig:session:00000000000000ff"));
  CHECK_FALSE(static_cast<bool>(corrupt));
  CHECK_EQ(corrupt.error(), UV_EIO);
}

// ---------------------------------------------------------------------------
// 3. 连接：接管判定 + 按 owner 释放 + 只有 owner 能续
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_redis_media, conn_claim_takeover_release_and_touch) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto fake = std::make_shared<FakeRedis>();
  auto registry = RedisConnRegistry::CreateWithExecutor(fake);
  CHECK_TRUE(registry != nullptr);
  const ClientId client = ClientId::FromUint64(0x1122334455667788ULL);

  auto first = Drive(loop.get(), registry->Claim(client, MakeConn("c1", "node-a", 0xab)));
  CHECK_TRUE(static_cast<bool>(first));
  if (first) {
    CHECK_FALSE(first->taken_over);
    CHECK_TRUE(first->previous_connection_id.empty());
  }
  CHECK_EQ(registry->keys().Conn(client), std::string("sig:conn:1122334455667788"));
  CHECK_EQ(fake->expires["sig:conn:1122334455667788"], std::int64_t{45000});

  // 同一条连接重复认领不是接管（否则每次重连都会误发 KickNotify）。
  auto same = Drive(loop.get(), registry->Claim(client, MakeConn("c1", "node-a", 0xab)));
  CHECK_TRUE(static_cast<bool>(same));
  if (same) CHECK_FALSE(same->taken_over);

  // 新连接接管：前主可见，才能给旧连接发 KickNotify。
  auto second = Drive(loop.get(), registry->Claim(client, MakeConn("c2", "node-b", 0xcd)));
  CHECK_TRUE(static_cast<bool>(second));
  if (second) {
    CHECK_TRUE(second->taken_over);
    CHECK_EQ(second->previous_connection_id, std::string("c1"));
    CHECK_EQ(second->previous_node, std::string("node-a"));
  }

  // 旧连接断开：释放必须失败，且新路由仍在（验收点 7 的核心）。
  auto released_old = Drive(loop.get(), registry->ReleaseIfOwner(client, "c1"));
  CHECK_TRUE(static_cast<bool>(released_old));
  if (released_old) CHECK_FALSE(*released_old);
  auto current = Drive(loop.get(), registry->Lookup(client));
  CHECK_TRUE(static_cast<bool>(current));
  if (current) CHECK_EQ(current->connection_id, std::string("c2"));

  // 续期只有 owner 能续。
  auto touch_old = Drive(loop.get(), registry->Touch(client, "c1", 9000));
  CHECK_TRUE(static_cast<bool>(touch_old));
  if (touch_old) CHECK_FALSE(*touch_old);
  auto touch_new = Drive(loop.get(), registry->Touch(client, "c2", 9000));
  CHECK_TRUE(static_cast<bool>(touch_new));
  if (touch_new) CHECK_TRUE(*touch_new);
  CHECK_EQ(fake->expires["sig:conn:1122334455667788"], std::int64_t{45000});

  // 新连接自己断开：删掉。
  auto released_new = Drive(loop.get(), registry->ReleaseIfOwner(client, "c2"));
  CHECK_TRUE(static_cast<bool>(released_new));
  if (released_new) CHECK_TRUE(*released_new);
  CHECK_TRUE(fake->hashes.empty());
}

// ---------------------------------------------------------------------------
// 4. 键前缀可配置（多环境共用一个 Redis 集群时靠它隔离）
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_redis_media, keys_prefix_is_configurable) {
  SignalingMediaKeys keys;
  keys.prefix = "uvppdev";
  CHECK_EQ(keys.Session(0x1f), std::string("uvppdev:session:000000000000001f"));
  CHECK_EQ(keys.Conn(ClientId::FromUint64(0x00ff)), std::string("uvppdev:conn:00000000000000ff"));

  const auto fake = std::make_shared<FakeRedis>();
  CHECK_TRUE(RedisConnRegistry::CreateWithExecutor(fake, keys) != nullptr);
  CHECK_TRUE(RedisAccessSessionStore::CreateWithExecutor(fake) != nullptr);
  CHECK_TRUE(RedisConnRegistry::CreateWithExecutor(nullptr) == nullptr);
  CHECK_TRUE(RedisAccessSessionStore::CreateWithExecutor(nullptr) == nullptr);
}

// ---------------------------------------------------------------------------
// 5. 租约：claim → 接管踢线 → 只有 owner 能续 → 旧断开不删新路由
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_redis_media, conn_lease_claims_kicks_and_releases) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto fake = std::make_shared<FakeRedis>();
  auto registry = RedisConnRegistry::CreateWithExecutor(fake);

  std::vector<std::pair<std::string, std::string>> kicks;
  ConnLeaseOptions options;
  options.node = "node-a";
  options.region = "cn-xa";
  options.endpoint_id = "ep-1";
  options.kick = [&kicks](std::string_view node, std::string_view connection) {
    kicks.emplace_back(std::string(node), std::string(connection));
  };
  auto lease = ConnLease::Create(registry, options);
  CHECK_TRUE(lease != nullptr);

  auto first = Drive(loop.get(), lease->OnRegistered("peer-1", "c1", 7, "tls", 1000));
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_EQ(lease->stats().claims, std::uint64_t{1});
  CHECK_EQ(lease->stats().takeovers, std::uint64_t{0});
  CHECK_TRUE(kicks.empty());

  // 同一个 peer 的第二条连接：接管 + 踢线回调（前主是 c1 / node-a）。
  auto second = Drive(loop.get(), lease->OnRegistered("peer-1", "c2", 8, "wss", 2000));
  CHECK_TRUE(static_cast<bool>(second));
  CHECK_EQ(lease->stats().takeovers, std::uint64_t{1});
  CHECK_EQ(kicks.size(), std::size_t{1});
  if (!kicks.empty()) {
    CHECK_EQ(kicks.front().first, std::string("node-a"));
    CHECK_EQ(kicks.front().second, std::string("c1"));
  }

  auto touch_old = Drive(loop.get(), lease->OnHeartbeat("peer-1", "c1", 3000));
  CHECK_TRUE(static_cast<bool>(touch_old));
  if (touch_old) CHECK_FALSE(touch_old->connection);
  CHECK_EQ(lease->stats().touch_misses, std::uint64_t{1});

  auto touch_new = Drive(loop.get(), lease->OnHeartbeat("peer-1", "c2", 3000));
  CHECK_TRUE(static_cast<bool>(touch_new));
  if (touch_new) {
    CHECK_TRUE(touch_new->connection);
    CHECK_FALSE(touch_new->route_merged);  // 老路径：不合并、不碰路由
  }
  CHECK_EQ(lease->stats().touches, std::uint64_t{1});

  // 旧连接断开：不得删掉新路由。
  auto closed_old = Drive(loop.get(), lease->OnClosed("peer-1", "c1"));
  CHECK_TRUE(static_cast<bool>(closed_old));
  if (closed_old) CHECK_FALSE(*closed_old);
  CHECK_EQ(lease->stats().release_skipped, std::uint64_t{1});
  CHECK_TRUE(!fake->hashes.empty());

  auto closed_new = Drive(loop.get(), lease->OnClosed("peer-1", "c2"));
  CHECK_TRUE(static_cast<bool>(closed_new));
  if (closed_new) CHECK_TRUE(*closed_new);
  CHECK_EQ(lease->stats().releases, std::uint64_t{1});
  CHECK_TRUE(fake->hashes.empty());
  CHECK_TRUE(ConnLease::Create(nullptr, options) == nullptr);
}

// ---------------------------------------------------------------------------
// 5b. 「认领 + 写路由」合并成一条 EVAL（L9 第二十一片）
// ---------------------------------------------------------------------------
//
// 为什么值得单测：这条脚本的 ARGV 下标是**跨模块契约**——`ConnLease` 只负责拼前 8 个，
// 后 2 个（路由值、路由 TTL）由认领方补，`sig:route` 的读侧（`PushRouteResolver`）看的
// 就是这条命令写下的值。下标错一位，跨节点扇出就会把 peer 判成 offline，而且没有任何报错。

UVPP_TEST(signaling_redis_media, conn_claim_plan_puts_two_keys_and_two_extra_args) {
  ConnIdentity identity;
  identity.connection_id = "c1";
  identity.session_id = 7;
  identity.node = "node-a";
  identity.transport = "tls";
  identity.endpoint_id = "ep-1";
  identity.region = "cn-xa";
  identity.updated_ms = 1000;

  const auto planned = PlanConnClaimWithRoute("sig:conn:00000000000000ff", identity, 45000ms,
                                              "sig:route:peer-1", 60000ms);
  CHECK_EQ(planned.argv.size(), std::size_t{15});
  CHECK_EQ(planned.argv[0], std::string("EVAL"));
  CHECK_EQ(planned.argv[2], std::string("2"));                    // numkeys
  CHECK_EQ(planned.argv[3], std::string("sig:conn:00000000000000ff"));
  CHECK_EQ(planned.argv[4], std::string("sig:route:peer-1"));      // KEYS[2] 是路由键
  CHECK_EQ(planned.argv[5], std::string("c1"));                  // ARGV[1]
  CHECK_EQ(planned.argv[11], std::string("1000"));                // ARGV[7] updated_ms
  CHECK_EQ(planned.argv[12], std::string("45000"));               // ARGV[8] conn ttl
  CHECK_EQ(planned.argv[13], std::string("node-a"));              // ARGV[9] 路由值 = 本节点
  CHECK_EQ(planned.argv[14], std::string("60000"));               // ARGV[10] route ttl
  // 老的两键版本不该带 KEYS[2]，否则拿旧脚本跑新参数会静默丢路由。
  const auto plain = PlanConnClaim("sig:conn:00000000000000ff", identity, 45000ms);
  CHECK_EQ(plain.argv[2], std::string("1"));
  CHECK_EQ(plain.argv.size(), std::size_t{12});
}

UVPP_TEST(signaling_redis_media, conn_lease_merged_claim_writes_route_in_same_command) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto fake = std::make_shared<FakeRedis>();
  auto registry = RedisConnRegistry::CreateWithExecutor(fake);

  ConnLeaseOptions options;
  options.node = "node-a";
  options.region = "cn-xa";
  options.endpoint_id = "ep-1";
  options.route_key_prefix = "sig:route:";
  options.route_ttl = 60000ms;
  CHECK_TRUE(options.route_merged());
  auto lease = ConnLease::Create(registry, options);
  CHECK_TRUE(lease->route_merged());

  auto claim = Drive(loop.get(), lease->OnRegistered("peer-1", "c1", 7, "tls", 1000));
  CHECK_TRUE(static_cast<bool>(claim));
  CHECK_EQ(lease->stats().claims, std::uint64_t{1});
  CHECK_EQ(lease->stats().route_writes, std::uint64_t{1});
  // 两条键都在：一次命令里同时生效，永远看不到"路由在但租约不在"的中间态。
  CHECK_TRUE(fake->hashes.count(registry->keys().Conn(registry->keys().ClientIdForPeer("peer-1"))) ==
             1u);
  CHECK_EQ(fake->strings.count("sig:route:peer-1"), std::size_t{1});
  if (fake->strings.count("sig:route:peer-1") != 0) {
    CHECK_EQ(fake->strings["sig:route:peer-1"], std::string("node-a"));
    CHECK_EQ(fake->string_expires["sig:route:peer-1"], std::int64_t{60000});
  }
  // 只发一条命令：合并的意义就在于省掉那条独立的 SET，而不是"写完再补一条"。
  CHECK_EQ(fake->commands.size(), std::size_t{1});

  // 不合并时（内存部署/不写路由）不该出现路由键。
  auto fake2 = std::make_shared<FakeRedis>();
  auto plain = ConnLease::Create(RedisConnRegistry::CreateWithExecutor(fake2), ConnLeaseOptions{
      .node = "node-a", .region = "cn-xa", .endpoint_id = "ep-1"});
  CHECK_FALSE(plain->route_merged());
  auto claim2 = Drive(loop.get(), plain->OnRegistered("peer-1", "c1", 7, "tls", 1000));
  CHECK_TRUE(static_cast<bool>(claim2));
  CHECK_EQ(plain->stats().route_writes, std::uint64_t{0});
  CHECK_TRUE(fake2->strings.empty());
}

UVPP_TEST(signaling_redis_media, conn_touch_plan_renews_both_leases_in_one_command) {
  const auto planned = PlanConnTouchWithRoute("sig:conn:00000000000000ff", "c1", 3000, 45000ms,
                                              "sig:route:peer-1", "node-a", 60000ms);
  CHECK_EQ(planned.argv.size(), std::size_t{10});
  CHECK_EQ(planned.argv[0], std::string("EVAL"));
  CHECK_EQ(planned.argv[2], std::string("2"));
  CHECK_EQ(planned.argv[3], std::string("sig:conn:00000000000000ff"));
  CHECK_EQ(planned.argv[4], std::string("sig:route:peer-1"));
  CHECK_EQ(planned.argv[5], std::string("c1"));      // ARGV[1]
  CHECK_EQ(planned.argv[6], std::string("3000"));    // ARGV[2] updated_ms
  CHECK_EQ(planned.argv[7], std::string("45000"));   // ARGV[3] conn ttl
  CHECK_EQ(planned.argv[8], std::string("node-a"));  // ARGV[4] 路由值
  CHECK_EQ(planned.argv[9], std::string("60000"));   // ARGV[5] route ttl
}

UVPP_TEST(signaling_redis_media, merged_heartbeat_renews_route_and_reports_lost_route) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto fake = std::make_shared<FakeRedis>();
  auto registry = RedisConnRegistry::CreateWithExecutor(fake);

  ConnLeaseOptions options;
  options.node = "node-a";
  options.region = "cn-xa";
  options.endpoint_id = "ep-1";
  options.route_key_prefix = "sig:route:";
  options.route_ttl = 60000ms;
  auto lease = ConnLease::Create(registry, options);

  auto claim = Drive(loop.get(), lease->OnRegistered("peer-1", "c1", 7, "tls", 1000));
  CHECK_TRUE(static_cast<bool>(claim));

  // 心跳：一条命令续两条键，租约与路由都归位。
  auto touch = Drive(loop.get(), lease->OnHeartbeat("peer-1", "c1", 20000));
  CHECK_TRUE(static_cast<bool>(touch));
  if (touch) {
    CHECK_TRUE(touch->connection);
    CHECK_TRUE(touch->route);
    CHECK_TRUE(touch->route_merged);
    CHECK_TRUE(touch->ok());
  }
  CHECK_EQ(lease->stats().touches, std::uint64_t{1});
  CHECK_EQ(lease->stats().route_writes, std::uint64_t{2});  // claim 一次 + 心跳一次
  CHECK_EQ(fake->commands.size(), std::size_t{2});          // 两次往返，不是三次

  // 路由键被别人抢走：连接续上了、路由没续上——这正是需要"抢回"的信号。
  fake->strings["sig:route:peer-1"] = "node-b";
  auto lost = Drive(loop.get(), lease->OnHeartbeat("peer-1", "c1", 40000));
  CHECK_TRUE(static_cast<bool>(lost));
  if (lost) {
    CHECK_TRUE(lost->connection);
    CHECK_FALSE(lost->route);
    CHECK_FALSE(lost->ok());
  }

  // 连接被接管：两个位都不该是"续上了"，上层据此不再续路由。
  auto takeover = Drive(loop.get(), lease->OnRegistered("peer-1", "c2", 8, "wss", 50000));
  CHECK_TRUE(static_cast<bool>(takeover));
  auto stale = Drive(loop.get(), lease->OnHeartbeat("peer-1", "c1", 60000));
  CHECK_TRUE(static_cast<bool>(stale));
  if (stale) {
    CHECK_FALSE(stale->connection);
    CHECK_TRUE(stale->route);  // 路由还是 node-a 的（值没变），但这一位不该被单独使用
  }
  CHECK_EQ(lease->stats().touch_misses, std::uint64_t{1});
}

// ---------------------------------------------------------------------------
// 6. peer → 派生键：稳定、16 hex、不同 peer 不同键
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_redis_media, peer_keys_are_stable_and_distinct) {
  SignalingMediaKeys keys;
  const auto a1 = keys.ClientIdForPeer("peer-1");
  const auto a2 = keys.ClientIdForPeer("peer-1");
  const auto b = keys.ClientIdForPeer("peer-2");
  CHECK_TRUE(a1.valid());
  CHECK_TRUE(a1 == a2);
  CHECK_FALSE(a1 == b);

  const std::string conn_key = keys.ConnForPeer("peer-1");
  CHECK_EQ(conn_key.size(), std::string("sig:conn:").size() + 16);
  CHECK_EQ(conn_key.compare(0, 9, "sig:conn:"), 0);
  CHECK_EQ(conn_key, keys.Conn(a1));
}

// ---------------------------------------------------------------------------
// 7. 幂等：占位 → 提交 → 回放 → 放弃后可重试
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_redis_media, idempotency_begin_commit_replay_and_abort) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto fake = std::make_shared<FakeRedis>();
  auto store = RedisIdempotencyStore::CreateWithExecutor(fake);
  CHECK_TRUE(store != nullptr);

  auto begun = Drive(loop.get(), store->Begin("msg-1", 1000));
  CHECK_TRUE(static_cast<bool>(begun));
  if (begun) CHECK_TRUE(begun->should_process());
  CHECK_EQ(store->stats().begun, std::uint64_t{1});

  // 占位期内同名请求：kInFlight（提示稍后重试），不执行。
  auto again = Drive(loop.get(), store->Begin("msg-1", 1200));
  CHECK_TRUE(static_cast<bool>(again));
  if (again) {
    CHECK_TRUE(again->in_flight());
    CHECK_GE(again->retry_after_ms, std::uint32_t{1});
  }
  CHECK_EQ(store->stats().in_flight, std::uint64_t{1});

  CHECK_TRUE(DriveOk(loop.get(), store->Commit("msg-1", "ack-1", 1300)));
  CHECK_EQ(store->stats().committed, std::uint64_t{1});

  // 已提交：回放上次结果。
  auto replay = Drive(loop.get(), store->Begin("msg-1", 2000));
  CHECK_TRUE(static_cast<bool>(replay));
  if (replay) {
    CHECK_TRUE(replay->duplicate());
    CHECK_EQ(replay->result, std::string("ack-1"));
  }
  CHECK_EQ(store->stats().duplicates, std::uint64_t{1});

  // 放弃后可重新处理。
  CHECK_TRUE(DriveOk(loop.get(), store->Abort("msg-1")));
  CHECK_EQ(store->stats().aborted, std::uint64_t{1});
  auto fresh = Drive(loop.get(), store->Begin("msg-1", 3000));
  CHECK_TRUE(static_cast<bool>(fresh));
  if (fresh) CHECK_TRUE(fresh->should_process());

  // 键形状与 TTL：`sig:processed:{id}`，占位 TTL 在前、已提交 TTL 在后。
  bool saw_begin = false;
  for (const auto& command : fake->commands) {
    if (command.size() >= 6 && command[0] == "EVAL" && command[1].find("'inflight'") != std::string::npos) {
      CHECK_EQ(command[3], std::string("sig:processed:msg-1"));
      CHECK_EQ(command[4], std::string("30000"));
      CHECK_EQ(command[5], std::string("86400000"));
      saw_begin = true;
      break;
    }
  }
  CHECK_TRUE(saw_begin);
  CHECK_TRUE(RedisIdempotencyStore::CreateWithExecutor(nullptr) == nullptr);
}

// ---------------------------------------------------------------------------
// 8. nonce：一次有效、TTL 5 min、键 `sig:nonce:{hex}`
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_redis_media, nonce_is_single_use) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto fake = std::make_shared<FakeRedis>();
  auto store = RedisIdempotencyStore::CreateWithExecutor(fake);

  auto first = Drive(loop.get(), store->RememberNonce("aabbccdd", 1000));
  CHECK_TRUE(static_cast<bool>(first));
  if (first) CHECK_TRUE(*first);
  auto second = Drive(loop.get(), store->RememberNonce("aabbccdd", 2000));
  CHECK_TRUE(static_cast<bool>(second));
  if (second) CHECK_FALSE(*second);
  auto other = Drive(loop.get(), store->RememberNonce("11223344", 3000));
  CHECK_TRUE(static_cast<bool>(other));
  if (other) CHECK_TRUE(*other);

  CHECK_EQ(store->stats().nonce_accepted, std::uint64_t{2});
  CHECK_EQ(store->stats().nonce_replays, std::uint64_t{1});

  bool saw_set = false;
  for (const auto& command : fake->commands) {
    if (command.size() == 6 && command[0] == "SET") {
      CHECK_EQ(command[1], std::string("sig:nonce:aabbccdd"));
      CHECK_EQ(command[3], std::string("NX"));
      CHECK_EQ(command[4], std::string("PX"));
      CHECK_EQ(command[5], std::string("300000"));
      saw_set = true;
      break;
    }
  }
  CHECK_TRUE(saw_set);
}

}  // namespace
}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
