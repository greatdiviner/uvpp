// v5.68.0: PG 权威存储（`pcdn::resource::PgIndexStore`）的 SQL 形状与行解码测试。
//
// 跑在假 PostgreSQL 服务端上（不连库）：
//   1. UpsertFile：BEGIN → file_stat upsert → 每副本一条 block_replica upsert → COMMIT，
//      且 ON CONFLICT 子句不覆写目录侧的 endpoint_ref；
//   2. Replicas / FileStat：列解码（hex→bytea、NULL 块哈希、lease ms、hash_algo 枚举）；
//   3. DeleteReplicas（逐块 / 整节点）与 DeleteExpired 的 affected_rows 汇总；
//   4. SampleFiles 与 LoadProfiles（IN 列表、缺失节点回默认画像、按输入顺序对齐）。
// 真库集成由 `PGTEST_DSN` 门控（本文件不含真库用例，沿用 test_pg_catalog_contract 的约定）。
//
// SPDX-License-Identifier: MIT

#include "../store/fake_pg_server.h"
#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

namespace {

using namespace std::chrono_literals;
namespace resource = uvpp::pcdn::resource;
using resource::BlockHashAlgo;
using resource::Digest;
using resource::FileStatRecord;
using resource::NodeProfile;
using resource::PgIndexStore;
using resource::ReplicaRecord;
using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::store::postgres::ConnectionOptions;
using uvpp::store::postgres::Pool;
using uvpp::store::postgres::PoolOptions;
using uvpp_test::Cell;
using FakeResult = FakePgServer::Result;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 7 + 1);
  }
  return digest;
}

std::string HexOf(std::string_view raw) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(raw.size() * 2);
  for (const char ch : raw) {
    const std::uint8_t byte = static_cast<std::uint8_t>(ch);
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0F]);
  }
  return out;
}

std::string HexOf(const Digest& digest) {
  return HexOf(std::string_view(reinterpret_cast<const char*>(digest.data()), digest.size()));
}

ConnectionOptions FakeOptions(std::uint16_t port) {
  ConnectionOptions options;
  options.host = "127.0.0.1";
  options.hostaddr = "127.0.0.1";
  options.port = port;
  options.dbname = "uvpp";
  options.user = "uvpp";
  options.sslmode = "disable";
  options.application_name = "uvpp-test";
  options.connect_timeout = 3000ms;
  options.session_timeout = 3000ms;
  options.command_timeout = 3000ms;
  options.cancel_timeout = 500ms;
  return options;
}

FakeResult StandardCommandsThen(const std::string& sql, const FakeResult& fallback) {
  if (sql.rfind("SET", 0) == 0) return FakeResult::Command("SET");
  if (sql.rfind("BEGIN", 0) == 0) return FakeResult::Command("BEGIN");
  if (sql.rfind("COMMIT", 0) == 0) return FakeResult::Command("COMMIT");
  if (sql.rfind("ROLLBACK", 0) == 0) return FakeResult::Command("ROLLBACK");
  return fallback;
}

/// 服务端线程与测试线程共享的 SQL 记录。
struct SqlLog {
  std::mutex mutex;
  std::vector<std::string> sqls;

  void Add(const std::string& sql) {
    std::lock_guard<std::mutex> lock(mutex);
    sqls.push_back(sql);
  }
  std::size_t Count(std::string_view needle) {
    std::lock_guard<std::mutex> lock(mutex);
    std::size_t n = 0;
    for (const auto& sql : sqls) {
      if (sql.find(needle) != std::string::npos) ++n;
    }
    return n;
  }
  bool Found(std::string_view needle) { return Count(needle) > 0; }
  std::vector<std::string> Snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    return sqls;
  }
};

std::shared_ptr<Pool> MakePool(Loop* loop, std::uint16_t port) {
  PoolOptions options;
  options.max_total = 1;
  options.max_idle = 1;
  options.validate_on_acquire = false;
  options.acquire_timeout = 3000ms;
  auto created = Pool::Create(loop, FakeOptions(port), options);
  if (!created) return nullptr;
  return created.value();
}

template <class T>
bool RunOnLoop(Loop* loop, Task<Result<T>> task, Result<T>* out) {
  struct Slot {
    std::optional<Result<T>> value;
  };
  auto slot = std::make_shared<Slot>();
  auto done = std::make_shared<Cell<bool>>(false);
  UVPP_GO(loop, [](std::shared_ptr<Slot> s, Task<Result<T>> body,
                    std::shared_ptr<Cell<bool>> flag) -> Task<void> {
    s->value.emplace(co_await std::move(body));
    *flag = true;
    co_return;
  }(slot, std::move(task), done));
  if (!uvpp_test::WaitFor([&]() { return done->get(); }, 6000ms)) return false;
  *out = std::move(*slot->value);
  return true;
}

UVPP_TEST(pg_index_store, upsert_is_one_transaction_with_catalog_safe_conflict) {
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("INSERT INTO file_stat") != std::string::npos) {
      return FakeResult::Command("INSERT 0 1");
    }
    if (sql.find("INSERT INTO block_replica") != std::string::npos) {
      return FakeResult::Command("INSERT 0 1");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.index.upsert");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgIndexStore store(*pool);

  FileStatRecord stat;
  stat.file_id_sha256 = MakeDigest(1);
  stat.total_size = 2 * resource::kBlockSize;
  stat.block_count = 2;
  std::vector<ReplicaRecord> replicas;
  for (std::uint32_t i = 0; i < 2; ++i) {
    ReplicaRecord record;
    record.file_id_sha256 = stat.file_id_sha256;
    record.block_id = i;
    record.node_id = "node-a";
    record.block_sha256 = MakeDigest(static_cast<std::uint8_t>(20 + i));
    record.hash_algo = i == 0 ? BlockHashAlgo::kSha256 : BlockHashAlgo::kBlake3;
    record.block_length = resource::kBlockSize;
    record.lease_expire_unix_ms = 1'800'000'060'000ull + i;
    replicas.push_back(record);
  }

  Result<void> upserted = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.UpsertFile(stat, replicas), &upserted));
  CHECK_TRUE(static_cast<bool>(upserted));

  // 一个事务：BEGIN ... COMMIT，中间 1 条 file_stat + 2 条 block_replica
  const auto sqls = log.Snapshot();
  std::size_t begin = 0, commit = 0, file_stat = 0, replica = 0;
  std::size_t first_write = sqls.size(), last_write = 0;
  for (std::size_t i = 0; i < sqls.size(); ++i) {
    const auto& sql = sqls[i];
    if (sql.rfind("BEGIN", 0) == 0) ++begin;
    if (sql.rfind("COMMIT", 0) == 0) ++commit;
    if (sql.find("INSERT INTO file_stat") != std::string::npos) {
      ++file_stat;
      first_write = std::min(first_write, i);
      last_write = std::max(last_write, i);
    }
    if (sql.find("INSERT INTO block_replica") != std::string::npos) {
      ++replica;
      first_write = std::min(first_write, i);
      last_write = std::max(last_write, i);
    }
  }
  CHECK_EQ(begin, 1u);
  CHECK_EQ(commit, 1u);
  CHECK_EQ(file_stat, 1u);
  CHECK_EQ(replica, 2u);

  // 事务边界：BEGIN 写在最前、COMMIT 在所有写之后
  std::size_t begin_index = sqls.size(), commit_index = 0;
  for (std::size_t i = 0; i < sqls.size(); ++i) {
    if (sqls[i].rfind("BEGIN", 0) == 0 && begin_index == sqls.size()) begin_index = i;
    if (sqls[i].rfind("COMMIT", 0) == 0) commit_index = i;
  }
  CHECK_TRUE(first_write > begin_index);
  CHECK_TRUE(last_write < commit_index);

  // 冲突子句：file_stat 更新 total_size/block_count；block_replica 不碰 endpoint_ref/state
  CHECK_TRUE(log.Found("ON CONFLICT (file_id_sha256) DO UPDATE SET total_size = EXCLUDED.total_size"));
  CHECK_TRUE(log.Found("block_replica (file_id_sha256, block_id, node_id, endpoint_ref, state,"));
  CHECK_TRUE(log.Found("lease_expire = EXCLUDED.lease_expire"));
  CHECK_TRUE(!log.Found("endpoint_ref = EXCLUDED.endpoint_ref"));
  CHECK_TRUE(!log.Found("state = EXCLUDED.state"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_index_store, replicas_and_file_stat_decode_rows) {
  const Digest file = MakeDigest(2);
  const Digest hash0 = MakeDigest(40);
  const std::string node = "node-a";
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log, &hash0, &node](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("FROM file_stat") != std::string::npos) {
      return FakeResult::Rows({{"total_size", 20}, {"block_count", 23}},
                              {{std::string("134217828"), std::string("3")}});
    }
    if (sql.find("FROM block_replica") != std::string::npos) {
      // 第一行：完整数据（blake3）；第二行：目录侧老行（block_sha256 NULL、无租约）
      return FakeResult::Rows({{"block_id", 23},
                               {"node_id", 25},
                               {"block_sha256", 25},
                               {"hash_algo", 23},
                               {"block_length", 20},
                               {"lease", 20}},
                              {{std::string("1"), HexOf(node), HexOf(hash0), std::string("2"),
                                std::string("67108864"), std::string("1800000000000")},
                               {std::string("2"), HexOf("node-b"), std::nullopt,
                                std::string("1"), std::string("0"), std::string("0")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.index.decode");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgIndexStore store(*pool);

  Result<std::optional<FileStatRecord>> stat = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.FileStat(file), &stat));
  CHECK_TRUE(static_cast<bool>(stat));
  CHECK_TRUE(stat.value().has_value());
  CHECK_EQ(stat.value()->total_size, 134217828ull);
  CHECK_EQ(stat.value()->block_count, 3u);
  CHECK_TRUE(stat.value()->file_id_sha256 == file);

  Result<std::vector<ReplicaRecord>> rows = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.Replicas(file, {}), &rows));
  CHECK_TRUE(static_cast<bool>(rows));
  CHECK_EQ(rows.value().size(), 2u);
  if (rows.value().size() == 2) {
    const auto& first = rows.value()[0];
    CHECK_EQ(first.block_id, 1u);
    CHECK_EQ(first.node_id, node);
    CHECK_TRUE(first.block_sha256 == hash0);
    CHECK_TRUE(first.hash_algo == BlockHashAlgo::kBlake3);
    CHECK_EQ(first.block_length, 67108864ull);
    CHECK_EQ(first.lease_expire_unix_ms, 1800000000000ull);
    CHECK_TRUE(first.file_id_sha256 == file);

    const auto& second = rows.value()[1];
    CHECK_EQ(second.block_id, 2u);
    CHECK_EQ(second.node_id, std::string("node-b"));
    CHECK_TRUE(second.block_sha256 == Digest{});
    CHECK_TRUE(second.hash_algo == BlockHashAlgo::kSha256);
    CHECK_EQ(second.lease_expire_unix_ms, 0u);  // NULL 租约 = 不在租，不是永不过期
  }

  // 按块过滤的 SQL 带 block_id 条件
  Result<std::vector<ReplicaRecord>> filtered = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.Replicas(file, std::vector<std::uint32_t>{1, 2}),
                       &filtered));
  CHECK_TRUE(static_cast<bool>(filtered));
  CHECK_EQ(log.Count("AND block_id = $2::integer"), 2u);

  // 没有 file_stat 行 → nullopt
  FakePgServer empty_server;
  empty_server.SetHandler([](const std::string& sql) -> FakeResult {
    if (sql.find("FROM file_stat") != std::string::npos) {
      return FakeResult::Rows({{"total_size", 20}, {"block_count", 23}}, {});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });
  auto pool2 = MakePool(thread.loop(), empty_server.port());
  CHECK_TRUE(pool2 != nullptr);
  if (pool2) {
    PgIndexStore store2(*pool2);
    Result<std::optional<FileStatRecord>> none = Error(UV_EIO);
    CHECK_TRUE(RunOnLoop(thread.loop(), store2.FileStat(file), &none));
    CHECK_TRUE(static_cast<bool>(none));
    CHECK_TRUE(!none.value().has_value());
  }

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_index_store, delete_paths_and_expired_return_affected_rows) {
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("DELETE FROM block_replica WHERE ctid IN") != std::string::npos) {
      return FakeResult::Command("DELETE 3");
    }
    if (sql.find("DELETE FROM block_replica") != std::string::npos) {
      return FakeResult::Command("DELETE 1");
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.index.delete");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgIndexStore store(*pool);
  const Digest file = MakeDigest(3);

  // 逐块删：两条 DELETE，各 affected 1 → 汇总 2
  Result<std::size_t> removed = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.DeleteReplicas(file, "node-a",
                                                          std::vector<std::uint32_t>{0, 1}),
                       &removed));
  CHECK_TRUE(static_cast<bool>(removed));
  CHECK_EQ(removed.value(), 2u);
  CHECK_EQ(log.Count("AND block_id = $3::integer"), 2u);

  // 整节点撤：一条 DELETE（不带 block_id 条件）
  CHECK_TRUE(RunOnLoop(thread.loop(), store.DeleteReplicas(file, "node-a", {}), &removed));
  CHECK_TRUE(static_cast<bool>(removed));
  CHECK_EQ(removed.value(), 1u);
  std::size_t whole_node_deletes = 0;
  for (const auto& sql : log.Snapshot()) {
    if (sql == "DELETE FROM block_replica WHERE file_id_sha256 = $1::bytea AND node_id = $2::bytea") {
      ++whole_node_deletes;
    }
  }
  CHECK_EQ(whole_node_deletes, 1u);

  // 过期清理：ctid 子查询 + LIMIT，affected_rows = 3
  Result<std::size_t> expired = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.DeleteExpired(1'800'000'000'000ull, 200), &expired));
  CHECK_TRUE(static_cast<bool>(expired));
  CHECK_EQ(expired.value(), 3u);
  CHECK_TRUE(log.Found("lease_expire IS NOT NULL AND lease_expire <= to_timestamp($1::bigint / 1000.0)"));
  CHECK_TRUE(log.Found("LIMIT $2::integer"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(pg_index_store, sample_files_and_load_profiles) {
  const Digest file0 = MakeDigest(5);
  const Digest file1 = MakeDigest(6);
  SqlLog log;
  FakePgServer server;
  server.SetHandler([&log, &file0, &file1](const std::string& sql) -> FakeResult {
    log.Add(sql);
    if (sql.find("ORDER BY random() LIMIT") != std::string::npos) {
      return FakeResult::Rows({{"file", 25}}, {{HexOf(file0)}, {HexOf(file1)}});
    }
    if (sql.find("FROM node_load WHERE node_id IN") != std::string::npos) {
      return FakeResult::Rows({{"node_id", 25},
                               {"zone", 25},
                               {"load", 23},
                               {"priority", 23},
                               {"weight", 23},
                               {"heat", 23}},
                              {{std::string("node-b"), std::string("xa"), std::string("120"),
                                std::string("7"), std::string("3"), std::string("400")}});
    }
    return StandardCommandsThen(sql, FakeResult::Command("OK"));
  });

  LoopThread thread("uvpp.pg.index.sample");
  CHECK_EQ(thread.Start(), 0);
  auto pool = MakePool(thread.loop(), server.port());
  CHECK_TRUE(pool != nullptr);
  if (!pool) {
    thread.Stop();
    thread.Join();
    return;
  }
  PgIndexStore store(*pool);

  Result<std::vector<Digest>> files = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.SampleFiles(100), &files));
  CHECK_TRUE(static_cast<bool>(files));
  CHECK_EQ(files.value().size(), 2u);
  if (files.value().size() == 2) {
    CHECK_TRUE(files.value()[0] == file0);
    CHECK_TRUE(files.value()[1] == file1);
  }

  // 输入顺序 [node-a, node-b]：node-a 没行 → 默认画像；node-b 对齐到下标 1
  const std::vector<std::string> ids = {"node-a", "node-b"};
  Result<std::vector<NodeProfile>> profiles = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.LoadProfiles(ids), &profiles));
  CHECK_TRUE(static_cast<bool>(profiles));
  CHECK_EQ(profiles.value().size(), 2u);
  if (profiles.value().size() == 2) {
    CHECK_EQ(profiles.value()[0].zone, std::string(""));
    CHECK_EQ(profiles.value()[0].load, 0u);
    CHECK_EQ(profiles.value()[1].zone, std::string("xa"));
    CHECK_EQ(profiles.value()[1].load, 120u);
    CHECK_EQ(profiles.value()[1].priority, 7u);
    CHECK_EQ(profiles.value()[1].weight, 3u);
    CHECK_EQ(profiles.value()[1].heat, 400u);
  }
  CHECK_EQ(log.Count("FROM node_load WHERE node_id IN ($1::text,$2::text)"), 1u);

  // 空输入不发 SQL，直接回空向量
  const std::size_t before = log.Snapshot().size();
  Result<std::vector<NodeProfile>> none = Error(UV_EIO);
  CHECK_TRUE(RunOnLoop(thread.loop(), store.LoadProfiles(std::vector<std::string>{}), &none));
  CHECK_TRUE(static_cast<bool>(none));
  CHECK_EQ(none.value().size(), 0u);
  CHECK_EQ(log.Snapshot().size(), before);

  thread.Stop();
  thread.Join();
}

}  // namespace

#endif  // UVPP_HAS_POSTGRES