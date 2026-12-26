// Tests for pcdn::resource's authority catalog (T3): ResourceCatalog semantics,
// the in-memory implementation, the PostgreSQL implementation's SQL shape, and
// rebuilding the Redis index from the authority store (任务书 §5, §4.6).
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/catalog.h>
#include <uvpp/pcdn/resource/layout.h>
#include <uvpp/pcdn/resource/redis_index.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "fake_redis_port.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::pcdn::resource::BlockAuthority;
using uvpp::pcdn::resource::BlockKey;
using uvpp::pcdn::resource::BlockStatus;
using uvpp::pcdn::resource::CatalogEntry;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::FileMetaKey;
using uvpp::pcdn::resource::FileStatus;
using uvpp::pcdn::resource::MemoryCatalog;
using uvpp::pcdn::resource::PgCatalog;
using uvpp::pcdn::resource::PgCommandPort;
using uvpp::pcdn::resource::PgDecodeBytea;
using uvpp::pcdn::resource::PgDecodeDigest;
using uvpp::pcdn::resource::PgEncodeBytea;
using uvpp::pcdn::resource::PgResult;
using uvpp::pcdn::resource::PgSchemaSql;
using uvpp::pcdn::resource::RebuildOptions;
using uvpp::pcdn::resource::RebuildRedisIndex;
using uvpp::pcdn::resource::RedisIndex;
using uvpp::pcdn::resource::ReplicaRow;
using uvpp::pcdn::resource::ReplicaState;
using uvpp::pcdn::resource::ResourceCatalog;
using uvpp::pcdn::resource::ResourceRegistration;
using uvpp::pcdn::resource::VoteRow;
using uvpp::pcdn::resource::kBlockSize;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 11);
  }
  return digest;
}

// GCC 11.4 的协程 lowering 会把「聚合体临时量」析构两遍：`co_await f(T{a, b})` 里 T 的
// 临时量在挂起点与恢复后各析构一次，ASan 直接报 double-free（`auto r = co_await
// Make()` 不传参就正常；十行纯 <coroutine> 代码同样能复现，与本库无关）。
// 规避方式：不要在被 co_await 的表达式里构造聚合体临时量，先落成具名局部量再传。
Task<Result<uvpp::pcdn::resource::RegistrationResult>> RegisterNamed(
    uvpp::pcdn::resource::ResourceCatalog& catalog, std::string url, std::uint64_t total_size,
    std::uint64_t now) {
  uvpp::pcdn::resource::ResourceRegistration registration{std::move(url), total_size};
  co_return co_await catalog.RegisterResource(std::move(registration), now);
}

template <class Body>
bool RunOnLoop(LoopThread& thread, Body body) {
  struct Wrap {
    Body body;
    std::atomic<int>* done;
    Task<void> operator()() {
      co_await body();
      done->store(1, std::memory_order_release);
    }
  };
  std::atomic<int> done{0};
  // Wrap 必须比协程帧活得久：成员协程的隐式 this 指向它，写成临时对象会悬垂。
  Wrap wrap{std::move(body), &done};
  UVPP_GO(thread.loop(), wrap());
  return uvpp_test::WaitFor([&] { return done.load(std::memory_order_acquire) == 1; }, 5s);
}

/// `resource_catalog` 的一行（列顺序与实现里的 SELECT 一致）。
std::vector<std::optional<std::string>> ResourceRow(const std::string& hex) {
  return {std::optional<std::string>(hex), std::optional<std::string>("example.com/x"),
          std::optional<std::string>("https://example.com/x?q=1"),
          std::optional<std::string>("4096"), std::optional<std::string>("67108864"),
          std::optional<std::string>("8192"), std::optional<std::string>("1"),
          std::optional<std::string>("2"), std::optional<std::string>("1700000000"),
          std::optional<std::string>("1700000001")};
}

/// 记录所有语句与参数的假 PG，按预置脚本回行。
class RecordingPg : public PgCommandPort {
 public:
  struct Call {
    std::string sql;
    std::vector<std::string> params;
  };
  std::vector<Call> calls;
  std::vector<PgResult> script;
  std::size_t cursor = 0;
  bool fail = false;

  Task<Result<PgResult>> Query(std::string_view sql, std::span<const std::string_view> params) override {
    Call call;
    call.sql.assign(sql.data(), sql.size());
    for (const auto& param : params) {
      call.params.emplace_back(param.data(), param.size());
    }
    calls.push_back(std::move(call));
    if (fail) {
      co_return Error(UV_ECONNREFUSED);
    }
    if (cursor < script.size()) {
      co_return Result<PgResult>(script[cursor++]);
    }
    co_return Result<PgResult>(PgResult{});
  }

  bool AnySqlContains(std::string_view needle) const {
    for (const auto& call : calls) {
      if (call.sql.find(needle) != std::string::npos) return true;
    }
    return false;
  }
};

// ---------------------------------------------------------------------------
// 内存目录
// ---------------------------------------------------------------------------

UVPP_TEST(resource_catalog, register_is_idempotent_and_rejects_size_change) {
  LoopThread thread("uvpp.catalog.register");
  CHECK_EQ(thread.Start(), 0);
  MemoryCatalog catalog;

  struct Ctx {
    MemoryCatalog* catalog;
    bool created_first = false;
    bool created_second = true;
    int shrink_error = 0;
    int bad_url_error = 0;
    int zero_size_error = 0;
    std::string file_id;
    Digest digest{};
    std::string source_url;
  } ctx{&catalog};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    auto first = co_await RegisterNamed(*ctx.catalog, "https://Example.COM/a/b?x=1", 1000, 1'700'000'000);
    ctx.created_first = first.has_value() && first->created;
    if (first) {
      ctx.file_id = first->entry.file_id;
      ctx.digest = first->entry.file_id_sha256;
      ctx.source_url = first->entry.source_url;
      ctx.created_second = false;
    }
    // 同 host+path、不同 scheme/query：同一个 digest，不新增行（§2.2）。
    auto second = co_await RegisterNamed(*ctx.catalog, "https://example.com/a/b?sig=2", 1000, 1'700'000'100);
    if (second) ctx.created_second = second->created;
    auto shrink = co_await RegisterNamed(*ctx.catalog, "https://example.com/a/b", 999, 1'700'000'200);
    if (!shrink) ctx.shrink_error = shrink.error();
    auto userinfo = co_await RegisterNamed(*ctx.catalog, "https://user:pw@example.com/a/b", 1000, 1'700'000'300);
    if (!userinfo) ctx.bad_url_error = userinfo.error();
    auto zero = co_await RegisterNamed(*ctx.catalog, "https://example.com/zero", 0, 1'700'000'400);
    if (!zero) ctx.zero_size_error = zero.error();
  }));

  CHECK_TRUE(ctx.created_first);
  CHECK_FALSE(ctx.created_second);
  CHECK_EQ(ctx.file_id, std::string("example.com/a/b"));
  CHECK_EQ(ctx.shrink_error, UV_EINVAL);
  CHECK_EQ(ctx.bad_url_error, UV_EINVAL);
  CHECK_EQ(ctx.zero_size_error, UV_EINVAL);
  CHECK_EQ(catalog.resource_count(), std::size_t{1});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource_catalog, list_pages_by_digest_order) {
  LoopThread thread("uvpp.catalog.list");
  CHECK_EQ(thread.Start(), 0);
  MemoryCatalog catalog;
  struct Ctx {
    MemoryCatalog* catalog;
    std::vector<CatalogEntry> page0;
    std::vector<CatalogEntry> page1;
    std::uint64_t block_count = 0;
  } ctx{&catalog};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    for (int i = 0; i < 3; ++i) {
      const std::string url = "https://example.com/file" + std::to_string(i);
      auto registered = co_await RegisterNamed(*ctx.catalog, url,
                                     uvpp::pcdn::resource::kBlockSize * static_cast<std::uint64_t>(i + 1),
                                     1'700'000'000);
      if (!registered) co_return;
      if (i == 0) ctx.block_count = registered->entry.block_count;
    }
    auto first = co_await ctx.catalog->ListResources(0, 2);
    if (first) ctx.page0 = *first;
    auto second = co_await ctx.catalog->ListResources(2, 2);
    if (second) ctx.page1 = *second;
  }));
  CHECK_EQ(ctx.page0.size(), std::size_t{2});
  CHECK_EQ(ctx.page1.size(), std::size_t{1});
  // 分页必须按 digest 升序且不重复：page0 的最大值 < page1 的最小值。
  CHECK_TRUE(ctx.page0[0].file_id_sha256 <= ctx.page0[1].file_id_sha256);
  CHECK_TRUE(ctx.page0[1].file_id_sha256 <= ctx.page1[0].file_id_sha256);
  CHECK_EQ(ctx.block_count, std::uint64_t{1});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource_catalog, block_authority_freezes_confirmed_hash) {
  LoopThread thread("uvpp.catalog.block");
  CHECK_EQ(thread.Start(), 0);
  MemoryCatalog catalog;
  const Digest digest = MakeDigest(0x21);

  struct Ctx {
    MemoryCatalog* catalog;
    Digest digest;
    int first_error = 0;
    int conflicting_error = 0;
    bool same_hash_ok = false;
    std::optional<BlockAuthority> stored;
    std::vector<BlockAuthority> page;
  } ctx{&catalog, digest};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    BlockAuthority authority;
    authority.file_id_sha256 = ctx.digest;
    authority.block_id = 0;
    authority.block_sha256 = MakeDigest(0x22);
    authority.total_size = 2 * kBlockSize;
    authority.block_length = kBlockSize;
    authority.status = BlockStatus::kConfirmed;
    authority.confirmed_at = 1'700'000'000;
    if (auto put = co_await ctx.catalog->PutBlockAuthority(authority); !put) {
      ctx.first_error = put.error();
      co_return;
    }
    // 同一 hash 的重复确认允许（心跳/重放），改 hash 不允许。
    if (auto again = co_await ctx.catalog->PutBlockAuthority(authority); again) {
      ctx.same_hash_ok = true;
    }
    BlockAuthority conflicting = authority;
    conflicting.block_sha256 = MakeDigest(0x23);
    if (auto put = co_await ctx.catalog->PutBlockAuthority(conflicting); !put) {
      ctx.conflicting_error = put.error();
    }
    BlockAuthority second;
    second.file_id_sha256 = ctx.digest;
    second.block_id = 1;
    second.block_sha256 = MakeDigest(0x24);
    second.total_size = 2 * kBlockSize;
    second.block_length = kBlockSize;
    second.status = BlockStatus::kDegraded;
    (void)co_await ctx.catalog->PutBlockAuthority(second);

    auto got = co_await ctx.catalog->GetBlockAuthority(ctx.digest, 0);
    if (got) ctx.stored = *got;
    auto list = co_await ctx.catalog->ListBlockAuthority(ctx.digest, 0, 8);
    if (list) ctx.page = *list;
  }));

  CHECK_EQ(ctx.first_error, 0);
  CHECK_TRUE(ctx.same_hash_ok);
  CHECK_EQ(ctx.conflicting_error, UV_EEXIST);
  CHECK_TRUE(ctx.stored.has_value());
  if (ctx.stored) {
    CHECK_EQ(std::memcmp(ctx.stored->block_sha256.data(), MakeDigest(0x22).data(), 32), 0);
  }
  CHECK_EQ(ctx.page.size(), std::size_t{2});
  CHECK_EQ(ctx.page[1].block_id, std::uint32_t{1});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource_catalog, deploy_task_votes_and_replicas_are_auditable) {
  LoopThread thread("uvpp.catalog.votes");
  CHECK_EQ(thread.Start(), 0);
  MemoryCatalog catalog;
  const Digest digest = MakeDigest(0x31);
  const std::string task_id("task-0001");

  struct Ctx {
    MemoryCatalog* catalog;
    Digest digest;
    std::string task_id;
    bool first_inserted = false;
    bool second_inserted = true;
    std::size_t votes = 0;
    int update_missing = 0;
    std::vector<ReplicaRow> replicas;
    int delete_replica_error = 0;
    bool task_found = false;
  } ctx{&catalog, digest, task_id};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    uvpp::pcdn::resource::DeployTaskRow task;
    task.task_id = ctx.task_id;
    task.file_id_sha256 = ctx.digest;
    task.block_id = 0;
    task.source_url = "https://example.com/x?token=abc";
    task.status = FileStatus::kDeploying;
    (void)co_await ctx.catalog->PutDeployTask(task);

    VoteRow vote;
    vote.task_id = ctx.task_id;
    vote.file_id_sha256 = ctx.digest;
    vote.block_id = 0;
    vote.node_id = "node-a";
    vote.reported_hash = MakeDigest(0x32);
    vote.actual_length = kBlockSize;
    auto inserted = co_await ctx.catalog->RecordVote(vote);
    ctx.first_inserted = inserted.has_value() && inserted->inserted;
    // 同一节点重复上报：忽略，不覆盖历史投票。
    vote.reported_hash = MakeDigest(0x33);
    auto duplicate = co_await ctx.catalog->RecordVote(vote);
    ctx.second_inserted = duplicate.has_value() && duplicate->inserted;

    auto votes = co_await ctx.catalog->ListVotes(ctx.task_id);
    if (votes) ctx.votes = votes->size();

    auto missing = co_await ctx.catalog->UpdateDeployTaskStatus("nope", FileStatus::kReady, 1);
    if (!missing) ctx.update_missing = missing.error();

    ReplicaRow replica;
    replica.file_id_sha256 = ctx.digest;
    replica.block_id = 0;
    replica.node_id = "node-a";
    replica.endpoint_ref = "1.2.3.4:9000";
    replica.state = ReplicaState::kReady;
    replica.reported_hash = MakeDigest(0x32);
    replica.load = 0;
    (void)co_await ctx.catalog->PutReplica(replica);
    replica.node_id = "node-b";
    replica.state = ReplicaState::kBad;
    replica.load.reset();
    (void)co_await ctx.catalog->PutReplica(replica);

    auto replicas = co_await ctx.catalog->ListReplicas(ctx.digest, 0);
    if (replicas) ctx.replicas = *replicas;
    if (auto del = co_await ctx.catalog->DeleteReplica(ctx.digest, 0, "node-b"); !del) {
      ctx.delete_replica_error = del.error();
    }
    auto again = co_await ctx.catalog->DeleteReplica(ctx.digest, 0, "node-b");
    if (!again) ctx.delete_replica_error = again.error();

    auto task_back = co_await ctx.catalog->GetDeployTask(ctx.task_id);
    ctx.task_found = task_back.has_value() && task_back->has_value();
  }));

  CHECK_TRUE(ctx.first_inserted);
  CHECK_FALSE(ctx.second_inserted);  // 幂等：重复投票不插
  CHECK_EQ(ctx.votes, std::size_t{1});
  CHECK_EQ(ctx.update_missing, UV_ENOENT);
  CHECK_EQ(ctx.replicas.size(), std::size_t{2});
  CHECK_TRUE(ctx.replicas[1].load.has_value() == false);  // 未上报保持"空"
  CHECK_EQ(ctx.delete_replica_error, UV_ENOENT);  // 第二次删除已经是空
  CHECK_TRUE(ctx.task_found);

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 重建：PG/内存 → Redis
// ---------------------------------------------------------------------------

UVPP_TEST(resource_catalog, rebuild_repopulates_redis_and_hides_plaintext) {
  LoopThread thread("uvpp.catalog.rebuild");
  CHECK_EQ(thread.Start(), 0);
  MemoryCatalog catalog;
  uvpp_test::fake::FakeRedis redis;
  RedisIndex index(redis);

  const std::string url_a = "https://cdn.example.com/video/a.mp4?sig=deadbeef&exp=1700000000";
  const std::string url_b = "http://mirror.Example.NET/audio/b.mp3?token=secret-value";

  struct Ctx {
    MemoryCatalog* catalog;
    RedisIndex* index;
    std::string url_a;
    std::string url_b;
    Digest digest_a{};
    Digest digest_b{};
    std::uint64_t total_a = 3 * kBlockSize + 4096;
    std::uint64_t total_b = kBlockSize;
    int rebuild_error = 0;
    uvpp::pcdn::resource::RebuildReport report;
    std::optional<uvpp::pcdn::resource::BlockEntry> block_a0;
    std::optional<uvpp::pcdn::resource::BlockEntry> block_a2;
    std::optional<uvpp::pcdn::resource::FileMeta> meta_a;
    bool metadata_visible = false;
  } ctx{&catalog, &index, url_a, url_b};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    auto a = co_await RegisterNamed(*ctx.catalog, ctx.url_a, ctx.total_a, 1);
    auto b = co_await RegisterNamed(*ctx.catalog, ctx.url_b, ctx.total_b, 1);
    if (!a || !b) co_return;
    ctx.digest_a = a->entry.file_id_sha256;
    ctx.digest_b = b->entry.file_id_sha256;
    (void)co_await ctx.catalog->UpdateResourceStatus(ctx.digest_a, FileStatus::kReady, 2);
    (void)co_await ctx.catalog->UpdateResourceStatus(ctx.digest_b, FileStatus::kReady, 2);

    // 权威表写入 4 个 block（A 有 4 块，B 有 1 块）。
    for (std::uint32_t id = 0; id < 4; ++id) {
      auto layout = uvpp::pcdn::resource::BlockLayout::At(ctx.total_a, id);
      if (!layout) co_return;
      BlockAuthority authority;
      authority.file_id_sha256 = ctx.digest_a;
      authority.block_id = id;
      authority.block_sha256 = MakeDigest(static_cast<std::uint8_t>(0x40 + id));
      authority.total_size = ctx.total_a;
      authority.block_length = layout->length;
      authority.status = BlockStatus::kConfirmed;
      authority.confirmed_at = 1'700'000'000;
      if (auto put = co_await ctx.catalog->PutBlockAuthority(authority); !put) {
        ctx.rebuild_error = put.error();
        co_return;
      }
      ReplicaRow replica;
      replica.file_id_sha256 = ctx.digest_a;
      replica.block_id = id;
      replica.node_id = "node-" + std::to_string(id);
      replica.endpoint_ref = "10.0.0." + std::to_string(id + 1) + ":9000";
      replica.state = ReplicaState::kReady;
      replica.reported_hash = authority.block_sha256;
      replica.load = 7;
      (void)co_await ctx.catalog->PutReplica(replica);
    }
    auto b_layout = uvpp::pcdn::resource::BlockLayout::At(ctx.total_b, 0);
    if (!b_layout) co_return;
    BlockAuthority authority_b;
    authority_b.file_id_sha256 = ctx.digest_b;
    authority_b.block_id = 0;
    authority_b.block_sha256 = MakeDigest(0x5A);
    authority_b.total_size = ctx.total_b;
    authority_b.block_length = b_layout->length;
    authority_b.status = BlockStatus::kConfirmed;
    (void)co_await ctx.catalog->PutBlockAuthority(authority_b);

    RebuildOptions options;
    options.resources_per_page = 1;   // 强制走多页，验证分页边界
    options.blocks_per_page = 2;      // 强制 block 分页
    auto report = co_await RebuildRedisIndex(*ctx.catalog, *ctx.index, options);
    if (!report) {
      ctx.rebuild_error = report.error();
      co_return;
    }
    ctx.report = *report;

    auto meta = co_await ctx.index->GetFileMeta(ctx.digest_a);
    if (meta) ctx.meta_a = *meta;
    const std::uint32_t ids[] = {0, 2};
    auto blocks = co_await ctx.index->GetBlocks(ctx.digest_a, ids);
    if (blocks) {
      ctx.block_a0 = (*blocks)[0];
      ctx.block_a2 = (*blocks)[1];
    }
    ctx.metadata_visible = ctx.block_a0.has_value() && ctx.block_a2.has_value();
  }));

  CHECK_EQ(ctx.rebuild_error, 0);
  CHECK_EQ(ctx.report.resources, std::uint64_t{2});
  CHECK_EQ(ctx.report.blocks_written, std::uint64_t{5});
  CHECK_EQ(ctx.report.replicas_attached, std::uint64_t{4});
  CHECK_TRUE(ctx.metadata_visible);
  CHECK_TRUE(ctx.meta_a.has_value());
  if (ctx.block_a0) {
    CHECK_EQ(ctx.block_a0->replica_count, std::uint32_t{1});
    CHECK_EQ(ctx.block_a0->replicas[0].node_id, std::string("node-0"));
    CHECK_EQ(static_cast<int>(ctx.block_a0->status), static_cast<int>(BlockStatus::kConfirmed));
  }
  // 最后一块不满：布局算出来的长度必须和权威表一致。
  if (ctx.block_a2) {
    CHECK_EQ(ctx.block_a2->block_id, std::uint32_t{2});
    CHECK_EQ(ctx.block_a2->total_size, ctx.total_a);
  }

  // §4.6：整库扫描，Redis 里不得出现 file_id、完整 URL、query 的明文。
  const std::string file_id_a = "cdn.example.com/video/a.mp4";
  const std::string file_id_b = "mirror.example.net/audio/b.mp3";
  CHECK_FALSE(redis.ContainsBytes(file_id_a));
  CHECK_FALSE(redis.ContainsBytes(file_id_b));
  CHECK_FALSE(redis.ContainsBytes("https://cdn.example.com"));
  CHECK_FALSE(redis.ContainsBytes("deadbeef"));
  CHECK_FALSE(redis.ContainsBytes("secret-value"));
  CHECK_FALSE(redis.ContainsBytes("?sig="));
  CHECK_TRUE(redis.ContainsBytes(std::string(FileMetaKey(ctx.digest_a))));
  CHECK_TRUE(redis.ContainsBytes(std::string(BlockKey(ctx.digest_a, 0))));

  // 重建后能再读出来：证明 key 与 value 两侧的编码是互逆的。
  CHECK_EQ(index.stats().corrupt, std::uint64_t{0});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource_catalog, rebuild_skips_inconsistent_authority_blocks) {
  LoopThread thread("uvpp.catalog.rebuild.skip");
  CHECK_EQ(thread.Start(), 0);
  MemoryCatalog catalog;
  uvpp_test::fake::FakeRedis redis;
  RedisIndex index(redis);

  struct Ctx {
    MemoryCatalog* catalog;
    RedisIndex* index;
    int error = 0;
    uvpp::pcdn::resource::RebuildReport report;
  } ctx{&catalog, &index};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    auto registered = co_await RegisterNamed(*ctx.catalog, "https://example.com/skip", kBlockSize, 1);
    if (!registered) co_return;
    const Digest digest = registered->entry.file_id_sha256;
    (void)co_await ctx.catalog->UpdateResourceStatus(digest, FileStatus::kReady, 2);

    BlockAuthority good;
    good.file_id_sha256 = digest;
    good.block_id = 0;
    good.block_sha256 = MakeDigest(0x61);
    good.total_size = kBlockSize;
    good.block_length = kBlockSize;
    good.status = BlockStatus::kConfirmed;
    (void)co_await ctx.catalog->PutBlockAuthority(good);

    // 另一份资源（两块的布局）的 block 0，block_length 与固定布局不符：
    // 宁可跳过，也不写一条自相矛盾的索引。注意 block 主键是 (digest, block_id)，
    // 用同一份 digest 造"坏块"会把上面那条好块覆盖掉。
    auto other = co_await RegisterNamed(*ctx.catalog, "https://example.com/skip2", 2 * kBlockSize, 1);
    if (!other) co_return;
    const Digest other_digest = other->entry.file_id_sha256;
    (void)co_await ctx.catalog->UpdateResourceStatus(other_digest, FileStatus::kReady, 2);
    BlockAuthority bad;
    bad.file_id_sha256 = other_digest;
    bad.block_id = 0;
    bad.block_sha256 = MakeDigest(0x62);
    bad.total_size = 2 * kBlockSize;
    bad.block_length = 1;  // 真实布局是 kBlockSize
    bad.status = BlockStatus::kConfirmed;
    (void)co_await ctx.catalog->PutBlockAuthority(bad);

    auto report = co_await RebuildRedisIndex(*ctx.catalog, *ctx.index, RebuildOptions{});
    if (!report) {
      ctx.error = report.error();
      co_return;
    }
    ctx.report = *report;
  }));

  CHECK_EQ(ctx.error, 0);
  CHECK_EQ(ctx.report.blocks_written, std::uint64_t{1});
  CHECK_EQ(ctx.report.blocks_skipped_no_hash, std::uint64_t{1});
  CHECK_EQ(index.stats().corrupt, std::uint64_t{0});

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// PostgreSQL 实现（只验证语句形状与映射，不连库）
// ---------------------------------------------------------------------------

UVPP_TEST(resource_catalog, pg_bytea_codec_roundtrip) {
  const Digest digest = MakeDigest(0x71);
  auto encoded = PgEncodeBytea(digest);
  CHECK_TRUE(encoded.has_value());
  CHECK_EQ(encoded->substr(0, 2), std::string("\\x"));
  CHECK_EQ(encoded->size(), std::size_t{2 + 64});
  auto decoded = PgDecodeDigest(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(std::memcmp(decoded->data(), digest.data(), 32), 0);
  // 假实现可能直接回二进制：两种形态都要能读。
  auto raw = PgDecodeDigest(std::string_view(reinterpret_cast<const char*>(digest.data()), 32));
  CHECK_TRUE(raw.has_value());
  CHECK_EQ(PgDecodeDigest("\\xabcd").error(), UV_EPROTO);
  CHECK_EQ(PgDecodeBytea("\\x0").error(), UV_EPROTO);
}

UVPP_TEST(resource_catalog, pg_register_uses_parameterized_bytea_and_never_inlines_url) {
  LoopThread thread("uvpp.catalog.pg.register");
  CHECK_EQ(thread.Start(), 0);
  RecordingPg pg;
  PgCatalog catalog(pg);
  const std::string url = "https://example.com/pg/a?token=topsecret";

  struct Ctx {
    PgCatalog* catalog;
    std::string url;
    int error = 0;
    bool created = false;
    RecordingPg* pg;
  } ctx{&catalog, url, 0, false, &pg};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    ctx.pg->script.push_back(PgResult{{{"t"}}, "INSERT 0 1", 1});
    auto result =
        co_await RegisterNamed(*ctx.catalog, ctx.url, 4096, 1);
    if (!result) {
      ctx.error = result.error();
      co_return;
    }
    ctx.created = result->created;
  }));

  CHECK_EQ(ctx.error, 0);
  CHECK_TRUE(ctx.created);
  CHECK_EQ(pg.calls.size(), std::size_t{1});
  const auto& call = pg.calls[0];
  // 参数化：digest 走 $1::bytea，URL 只作为参数，绝不出现在 SQL 文本里。
  CHECK_TRUE(call.sql.find("$1::bytea") != std::string::npos);
  CHECK_TRUE(call.sql.find("resource_catalog") != std::string::npos);
  CHECK_TRUE(call.sql.find("topsecret") == std::string::npos);
  CHECK_EQ(call.params.size(), std::size_t{8});
  CHECK_EQ(call.params[2], ctx.url);
  CHECK_EQ(call.params[3], std::string("4096"));

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource_catalog, pg_block_authority_conflict_surfaces_as_eexist) {
  LoopThread thread("uvpp.catalog.pg.block");
  CHECK_EQ(thread.Start(), 0);
  RecordingPg pg;
  PgCatalog catalog(pg);

  struct Ctx {
    PgCatalog* catalog;
    int conflict = 0;
    int ok_error = 0;
    RecordingPg* pg;
  } ctx{&catalog, 0, 0, &pg};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    BlockAuthority authority;
    authority.file_id_sha256 = MakeDigest(0x72);
    authority.block_id = 1;
    authority.block_sha256 = MakeDigest(0x73);
    authority.total_size = 2 * kBlockSize;
    authority.block_length = kBlockSize;
    authority.status = BlockStatus::kConfirmed;

    // 第一条：upsert 返回一行（写了）。
    ctx.pg->script.push_back(PgResult{{{std::string("1")}}, "INSERT 0 1", 1});
    if (auto put = co_await ctx.catalog->PutBlockAuthority(authority); !put) {
      ctx.ok_error = put.error();
    }
    // 第二条：SQL 的 WHERE 拦下（已确认 hash 不同）→ 零行 → UV_EEXIST。
    ctx.pg->script.push_back(PgResult{});
    authority.block_sha256 = MakeDigest(0x74);
    if (auto put = co_await ctx.catalog->PutBlockAuthority(authority); !put) {
      ctx.conflict = put.error();
    }
  }));

  CHECK_EQ(ctx.ok_error, 0);
  CHECK_EQ(ctx.conflict, UV_EEXIST);
  CHECK_EQ(pg.calls.size(), std::size_t{2});
  // 冻结规则必须写在 SQL 里，而不是只写在文档里。
  CHECK_TRUE(pg.calls[1].sql.find("block_index_authority.status <> 2") != std::string::npos);
  CHECK_TRUE(pg.calls[1].sql.find("$3::bytea") != std::string::npos);

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource_catalog, pg_find_and_list_map_rows) {
  LoopThread thread("uvpp.catalog.pg.find");
  CHECK_EQ(thread.Start(), 0);
  RecordingPg pg;
  PgCatalog catalog(pg);
  const Digest digest = MakeDigest(0x75);
  auto hex = PgEncodeBytea(digest);
  CHECK_TRUE(hex.has_value());

  struct Ctx {
    PgCatalog* catalog;
    Digest digest;
    std::string hex;
    int error = 0;
    bool found = false;
    std::uint64_t block_count = 0;
    std::size_t listed = 0;
    RecordingPg* pg;
  } ctx{&catalog, digest, hex->substr(2), 0, false, 0, 0, &pg};

  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    ctx.pg->script.push_back(PgResult{{ResourceRow(ctx.hex)}, "SELECT 1", 1});
    auto found = co_await ctx.catalog->FindResource(ctx.digest);
    if (!found) {
      ctx.error = found.error();
      co_return;
    }
    if (*found) {
      ctx.found = true;
      ctx.block_count = (**found).block_count;
    }
    ctx.pg->script.push_back(PgResult{{ResourceRow(ctx.hex)}, "SELECT 1", 1});
    auto list = co_await ctx.catalog->ListResources(0, 10);
    if (list) ctx.listed = list->size();
  }));

  CHECK_EQ(ctx.error, 0);
  CHECK_TRUE(ctx.found);
  CHECK_EQ(ctx.block_count, std::uint64_t{1});
  CHECK_EQ(ctx.listed, std::size_t{1});
  CHECK_TRUE(pg.calls[0].sql.find("WHERE file_id_sha256 = $1::bytea") != std::string::npos);
  CHECK_TRUE(pg.calls[1].sql.find("ORDER BY file_id_sha256 LIMIT $1::bigint OFFSET $2::bigint") !=
             std::string::npos);

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource_catalog, pg_transport_failure_propagates) {
  LoopThread thread("uvpp.catalog.pg.down");
  CHECK_EQ(thread.Start(), 0);
  RecordingPg pg;
  pg.fail = true;
  PgCatalog catalog(pg);

  int error = 0;
  struct Ctx {
    PgCatalog* catalog;
    int* error;
  } ctx{&catalog, &error};
  CHECK_TRUE(RunOnLoop(thread, [&]() -> Task<void> {
    auto found = co_await ctx.catalog->FindResource(MakeDigest(0x76));
    if (!found) *ctx.error = found.error();
  }));
  CHECK_EQ(error, UV_ECONNREFUSED);

  thread.RunInLoopSync([&] {});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resource_catalog, pg_schema_declares_all_authority_tables) {
  const std::string_view schema = PgSchemaSql();
  for (const std::string_view table : {"resource_catalog", "block_index_authority",
                                       "deployment_task", "block_vote", "block_replica"}) {
    CHECK_TRUE(schema.find(table) != std::string_view::npos);
  }
  CHECK_TRUE(schema.find("UNIQUE (task_id, node_id)") != std::string_view::npos);
  CHECK_TRUE(schema.find("CREATE INDEX IF NOT EXISTS") != std::string_view::npos);
}

UVPP_TEST(resource_catalog, interface_is_polymorphic) {
  // 两种实现都必须能通过接口使用（T3 的"接口 + 两种实现"要求）。
  MemoryCatalog memory;
  RecordingPg pg;
  PgCatalog postgres(pg);
  ResourceCatalog* catalogs[] = {&memory, &postgres};
  for (ResourceCatalog* catalog : catalogs) {
    CHECK_TRUE(catalog != nullptr);
  }
}

}  // namespace
