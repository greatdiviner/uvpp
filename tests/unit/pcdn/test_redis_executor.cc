// Tests for RedisExecutor / MemoryRedis / PCDN KeyBuilder wiring (任务书 §16、§18.8 的离线口径).
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"
#include "memory_redis.h"

#include <uv.h>

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/redis_executor.h>
#include <uvpp/pcdn/resource/redis_index.h>
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/store/redis/redis_resp.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::pcdn::resource::BlockEntry;
using uvpp::pcdn::resource::BlockStatus;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::ExecutorCommandPort;
using uvpp::pcdn::resource::KeyBuilder;
using uvpp::pcdn::resource::ParseBlockKey;
using uvpp::pcdn::resource::ParseFileMetaKey;
using uvpp::pcdn::resource::RedisIndex;
using uvpp::store::redis::Command;
using uvpp::store::redis::Reply;
using uvpp_test::MemoryRedis;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 7);
  }
  return digest;
}

Digest DigestOf(std::uint8_t fill) {
  Digest digest{};
  digest.fill(fill);
  return digest;
}

BlockEntry MakeBlock(const Digest& digest, std::uint32_t block_id) {
  BlockEntry entry;
  entry.file_id_sha256 = digest;
  entry.block_id = block_id;
  entry.total_size = (static_cast<std::uint64_t>(block_id) + 1) * uvpp::pcdn::resource::kBlockSize;
  entry.block_sha256 = MakeDigest(static_cast<std::uint8_t>(block_id + 3));
  entry.status = BlockStatus::kConfirmed;
  entry.created_at = 1'700'000'000;
  entry.updated_at = 1'700'000'010;
  entry.confirmed_at = 1'700'000'005;
  entry.replica_count = 0;
  return entry;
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
  Wrap wrap{std::move(body), &done};
  UVPP_GO(thread.loop(), wrap());
  return uvpp_test::WaitFor([&] { return done.load(std::memory_order_acquire) == 1; }, 10000ms);
}

UVPP_TEST(redis_executor, memory_redis_binary_safe_and_ttl) {
  std::int64_t now = 1'000;
  MemoryRedis redis([&] { return now; });
  const std::string key("k\x00:\r\n\xe4\xb8\xad", 8);
  const std::string value("v\x00:\r\n\xf0\x9f\x98\x80", 10);
  redis.Set(key, value);
  CHECK(redis.Get(key).has_value());
  CHECK_EQ(*redis.Get(key), value);
  CHECK_TRUE(redis.Exists(key));

  redis.Set("short", "lived", 500);
  CHECK_TRUE(redis.Exists("short"));
  now += 499;
  CHECK_TRUE(redis.Exists("short"));
  now += 1;
  CHECK_FALSE(redis.Exists("short"));
  CHECK_FALSE(redis.Get("short").has_value());
}

UVPP_TEST(redis_executor, memory_redis_run_commands_and_ttl) {
  std::int64_t now = 0;
  MemoryRedis redis([&] { return now; });
  LoopThread thread("uvpp.redis.exec1");
  CHECK_EQ(thread.Start(), 0);
  int err = 0;
  bool got_value = false;
  bool expired = true;
  bool ok = RunOnLoop(thread, [&]() -> Task<void> {
    Command set = Command::Of({"SET", "a", "1", "PX", "100"});
    Command get = Command::Of({"GET", "a"});
    Command exists = Command::Of({"EXISTS", "a"});
    std::vector<Command> batch;
    batch.push_back(std::move(set));
    batch.push_back(std::move(get));
    batch.push_back(std::move(exists));
    auto first = co_await redis.Run(batch, {});
    err = first ? 0 : first.error();
    if (first && first->outcomes.size() == 3) {
      got_value = first->outcomes[1].reply.View() == "1";
    }
    now = 100;
    Command exists2 = Command::Of({"EXISTS", "a"});
    std::vector<Command> batch2;
    batch2.push_back(std::move(exists2));
    auto second = co_await redis.Run(batch2, {});
    if (second && second->outcomes.size() == 1) {
      expired = second->outcomes[0].reply.AsInt() == 0;
    }
  });
  CHECK_TRUE(ok);
  CHECK_EQ(err, 0);
  CHECK_TRUE(got_value);
  CHECK_TRUE(expired);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_executor, memory_redis_hash_and_cancel) {
  MemoryRedis redis;
  LoopThread thread("uvpp.redis.exec2");
  CHECK_EQ(thread.Start(), 0);
  std::int64_t hset_count = -1;
  std::size_t hgetall_items = 0;
  int cancelled = 0;
  bool ok = RunOnLoop(thread, [&]() -> Task<void> {
    Command hset = Command::Of({"HSET", "h", "f1", "v1", "f2", "v2"});
    std::vector<Command> one;
    one.push_back(std::move(hset));
    auto r = co_await redis.Run(one, {});
    if (r && !r->outcomes.empty()) hset_count = r->outcomes[0].reply.AsInt();

    Command hgetall = Command::Of({"HGETALL", "h"});
    std::vector<Command> two;
    two.push_back(std::move(hgetall));
    auto r2 = co_await redis.Run(two, {});
    if (r2 && !r2->outcomes.empty()) hgetall_items = r2->outcomes[0].reply.Items().size();

    CancelSource source(thread.loop());
    source.Cancel();
    Command get = Command::Of({"GET", "h"});
    std::vector<Command> three;
    three.push_back(std::move(get));
    auto r3 = co_await redis.Run(three, source.Token());
    cancelled = r3 ? 0 : r3.error();
  });
  CHECK_TRUE(ok);
  CHECK_EQ(hset_count, 2);
  CHECK_EQ(hgetall_items, std::size_t{4});
  CHECK_EQ(cancelled, UV_ECANCELED);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_executor, memory_redis_scan_paginates_with_match) {
  MemoryRedis redis;
  LoopThread thread("uvpp.redis.exec3");
  CHECK_EQ(thread.Start(), 0);
  for (int i = 0; i < 17; ++i) {
    redis.Set("file_index:v1:key" + std::to_string(i), std::to_string(i));
  }
  redis.Set("other:key", "x");
  std::vector<std::string> seen;
  std::string cursor = "0";
  int pages = 0;
  bool ok = RunOnLoop(thread, [&]() -> Task<void> {
    do {
      Command scan = Command::Of({"SCAN", cursor, "MATCH", "file_index:v1:*", "COUNT", "5"});
      std::vector<Command> batch;
      batch.push_back(std::move(scan));
      auto res = co_await redis.Run(batch, {});
      if (!res || res->outcomes.empty()) co_return;
      const auto& items = res->outcomes[0].reply.Items();
      if (items.size() != 2) co_return;
      cursor.assign(items[0].View().data(), items[0].View().size());
      for (const auto& key : items[1].Items()) {
        seen.emplace_back(key.View().data(), key.View().size());
      }
      ++pages;
    } while (cursor != "0" && pages < 20);
  });
  CHECK_TRUE(ok);
  CHECK_EQ(seen.size(), std::size_t{17});
  CHECK_EQ(pages, 4);  // 17 keys / COUNT 5 -> 4 pages
  std::set<std::string> unique(seen.begin(), seen.end());
  CHECK_EQ(unique.size(), std::size_t{17});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_executor, key_builder_boundaries_and_rejections) {
  const Digest zero = DigestOf(0x00);
  const Digest colon = DigestOf(':');
  const Digest cr = DigestOf('\r');
  CHECK_EQ(KeyBuilder::BlockKey(zero, 0),
           "file_index:v1:" + uvpp::pcdn::resource::FormatDigestHex(zero) + ".0");
  CHECK_EQ(KeyBuilder::FileMetaKey(zero), "file_meta:v1:" + uvpp::pcdn::resource::FormatDigestHex(zero));
  auto parsed = ParseBlockKey(KeyBuilder::BlockKey(colon, 4294967295u));
  CHECK_TRUE(parsed.has_value());
  if (parsed) {
    CHECK_TRUE(parsed->file_id_sha256 == colon);
    CHECK_EQ(parsed->block_id, 4294967295u);
  }
  auto meta = ParseFileMetaKey(KeyBuilder::FileMetaKey(cr));
  CHECK_TRUE(meta.has_value());
  if (meta) CHECK_TRUE(*meta == cr);

  const std::string hex = uvpp::pcdn::resource::FormatDigestHex(zero);
  CHECK_EQ(ParseBlockKey("file_index:v1:" + hex + ".01").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey(std::string("file_index:v1:") + "ABC" + hex.substr(3) + ".0").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey("file_index:v1:" + hex + ".0.1").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey("file_index:v1:" + hex + ".0 ").error(), UV_EINVAL);
  CHECK_EQ(ParseBlockKey("file_index:v1:" + hex + ".0\n").error(), UV_EINVAL);
}

UVPP_TEST(redis_executor, command_port_runs_redis_index_over_memory_redis) {
  MemoryRedis mem;
  ExecutorCommandPort port(mem);
  RedisIndex index(port);
  const Digest digest = DigestOf(0x00);
  LoopThread thread("uvpp.redis.exec4");
  CHECK_EQ(thread.Start(), 0);
  int put_error = -9999;
  int get_error = -9999;
  bool hit = false;
  std::uint64_t got_block_id = 9999;
  std::uint64_t got_size = 0;
  bool delete_hit = true;
  bool ok = RunOnLoop(thread, [&]() -> Task<void> {
    auto put = co_await index.PutBlock(MakeBlock(digest, 7));
    put_error = put ? 0 : put.error();
    auto got = co_await index.GetBlock(digest, 7);
    get_error = got ? 0 : got.error();
    if (got && got->has_value()) {
      hit = true;
      got_block_id = (*got)->block_id;
      got_size = (*got)->total_size;
    }
    auto del = co_await index.DeleteBlock(digest, 7);
    if (del) {
      auto after = co_await index.GetBlock(digest, 7);
      if (after) delete_hit = after->has_value();
    }
  });
  CHECK_TRUE(ok);
  CHECK_EQ(put_error, 0);
  CHECK_EQ(get_error, 0);
  CHECK_TRUE(hit);
  CHECK_EQ(got_block_id, std::uint64_t{7});
  CHECK_EQ(got_size, std::uint64_t{8} * uvpp::pcdn::resource::kBlockSize);
  CHECK_FALSE(delete_hit);
  CHECK_FALSE(mem.Get("file_index:v1:" + uvpp::pcdn::resource::FormatDigestHex(digest) + ".7").has_value());
  // Acceptance §19-10: PCDN 批量读不得使用跨 slot 的 MGET。
  for (const auto& op : mem.ops) CHECK(op != "MGET");
  CHECK_GE(index.stats().round_trips, 3u);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_executor, boundary_digests_roundtrip_through_index) {
  MemoryRedis mem;
  ExecutorCommandPort port(mem);
  RedisIndex index(port);
  const std::array<Digest, 3> digests = {DigestOf(0x00), DigestOf(':'), DigestOf('\r')};
  LoopThread thread("uvpp.redis.exec5");
  CHECK_EQ(thread.Start(), 0);
  bool all_ok = true;
  bool binary_safe = true;
  bool ok = RunOnLoop(thread, [&]() -> Task<void> {
    for (std::size_t i = 0; i < digests.size(); ++i) {
      auto put = co_await index.PutBlock(MakeBlock(digests[i], static_cast<std::uint32_t>(i + 1)));
      if (!put) all_ok = false;
      auto got = co_await index.GetBlock(digests[i], static_cast<std::uint32_t>(i + 1));
      if (!got || !got->has_value() || (*got)->file_id_sha256 != digests[i]) all_ok = false;
      const std::string key = KeyBuilder::BlockKey(digests[i], static_cast<std::uint32_t>(i + 1));
      for (const char c : key) {
        if (c == '\r' || c == '\n' || c == '\0') binary_safe = false;
      }
      if (!ParseBlockKey(key)) binary_safe = false;
    }
  });
  CHECK_TRUE(ok);
  CHECK_TRUE(all_ok);
  CHECK_TRUE(binary_safe);
  CHECK_EQ(mem.Size(), std::size_t{3});
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_executor, scan_100k_visible_ascii_keys_all_parse) {
  MemoryRedis mem;
  const std::string hex = uvpp::pcdn::resource::FormatDigestHex(DigestOf(0x00));
  for (std::uint32_t i = 0; i < 100000; ++i) {
    mem.Set("file_index:v1:" + hex + "." + std::to_string(i), "v");
  }
  LoopThread thread("uvpp.redis.exec6");
  CHECK_EQ(thread.Start(), 0);
  std::size_t total = 0;
  bool all_parsed = true;
  bool all_visible_ascii = true;
  std::string cursor = "0";
  bool ok = RunOnLoop(thread, [&]() -> Task<void> {
    do {
      Command scan = Command::Of({"SCAN", cursor, "MATCH", "file_index:v1:*", "COUNT", "1000"});
      std::vector<Command> batch;
      batch.push_back(std::move(scan));
      auto res = co_await mem.Run(batch, {});
      if (!res || res->outcomes.empty()) co_return;
      const auto& items = res->outcomes[0].reply.Items();
      if (items.size() != 2) co_return;
      cursor.assign(items[0].View().data(), items[0].View().size());
      for (const auto& key : items[1].Items()) {
        ++total;
        const std::string_view view = key.View();
        for (const char c : view) {
          if (static_cast<unsigned char>(c) < 0x21 || static_cast<unsigned char>(c) > 0x7e) {
            all_visible_ascii = false;
          }
        }
        if (!ParseBlockKey(view)) all_parsed = false;
      }
    } while (cursor != "0");
  });
  CHECK_TRUE(ok);
  CHECK_EQ(total, std::size_t{100000});
  CHECK_TRUE(all_parsed);
  CHECK_TRUE(all_visible_ascii);
  thread.Stop();
  thread.Join();
}

}  // namespace
