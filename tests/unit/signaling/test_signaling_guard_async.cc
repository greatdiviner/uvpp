// uvpp - 租户包准入的协程版测试（`SignalingGuardAsync`，PLAN-SIGNALING §14 L9 第七片）。
//
// 覆盖：幂等命中回放、序号缺口时释放占位、Redis 出错时 fail-closed（绝不放行业务）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop.h>
#include <uvpp/signaling/guard_async.h>
#include <uvpp/signaling/guard.h>

#include "test_framework.h"

#if UVPP_HAS_REDIS

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace uvpp {
namespace signaling {
namespace {

using namespace std::chrono_literals;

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

bool DriveOk(Loop* loop, Task<Result<void>> task) {
  auto slot = std::make_shared<Slot<int>>();
  UVPP_GO(loop, [](std::shared_ptr<Slot<int>> out, Task<Result<void>> body) -> Task<void> {
    auto value = co_await std::move(body);
    out->Set(value ? Result<int>{0} : Result<int>{Error(value.error())});
  }(slot, std::move(task)));

  const auto deadline = std::chrono::steady_clock::now() + 5000ms;
  while (std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    if (auto value = slot->Get(); value.has_value()) return static_cast<bool>(*value);
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

/// 内存版异步幂等端口：只需实现状态机，命令形状由 `signaling_redis_media` 那组用例锁。
class FakeIdempotency final : public AsyncIdempotencyStore {
 public:
  Task<Result<IdempotencyDecision>> Begin(std::string_view client_msg_id,
                                          std::uint64_t /*now_ms*/) override {
    const std::string key(client_msg_id);
    if (fail) co_return Error(UV_EIO);
    IdempotencyDecision decision;
    const auto it = entries.find(key);
    if (it == entries.end()) {
      entries[key] = Entry{false, ""};
      decision.state = IdempotencyState::kNew;
      ++begun;
    } else if (!it->second.done) {
      decision.state = IdempotencyState::kInFlight;
      decision.retry_after_ms = 15000;
      ++in_flight;
    } else {
      decision.state = IdempotencyState::kDuplicate;
      decision.result = it->second.result;
      ++duplicates;
    }
    co_return decision;
  }

  Task<Result<void>> Commit(std::string_view client_msg_id, std::string result,
                            std::uint64_t /*now_ms*/) override {
    auto& entry = entries[std::string(client_msg_id)];
    entry.done = true;
    entry.result = std::move(result);
    ++committed;
    co_return Result<void>{};
  }

  Task<Result<void>> Abort(std::string_view client_msg_id) override {
    if (entries.erase(std::string(client_msg_id)) != 0) ++aborted;
    co_return Result<void>{};
  }

  Task<Result<bool>> RememberNonce(std::string_view /*nonce_hex*/,
                                   std::uint64_t /*now_ms*/) override {
    co_return true;
  }

  struct Entry {
    bool done = false;
    std::string result;
  };

  bool fail = false;
  std::map<std::string, Entry> entries;
  std::uint64_t begun = 0;
  std::uint64_t in_flight = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t committed = 0;
  std::uint64_t aborted = 0;
};

wire::TenantPacket MakeTenantPacket(std::string msg_id, std::uint64_t seq) {
  wire::TenantPacket packet;
  packet.header.tenant_id = "tenant-a";
  packet.header.tenant_msg_type = "chat.message";
  packet.header.client_msg_id = std::move(msg_id);
  packet.header.tenant_seq = seq;
  packet.payload = "payload";
  return packet;
}

// ---------------------------------------------------------------------------
// 1. 首次放行 → 业务提交 → 同名重放（回放结果，不执行）
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_guard_async, first_packet_processes_then_duplicate_replays) {
  int error = 0;
  auto loop = Loop::Create(&error);
  SignalingGuard guard;
  auto fake = std::make_shared<FakeIdempotency>();
  SignalingGuardAsync async(guard, fake);

  auto first = Drive(loop.get(), async.OnTenantPacket("scope-1", MakeTenantPacket("m1", 1), 1000));
  CHECK_TRUE(static_cast<bool>(first));
  if (first) CHECK_TRUE(first->process);
  CHECK_TRUE(DriveOk(loop.get(), async.CompleteTenantPacket("m1", "ack-1", 1100)));

  // 同 msg_id、更大序号：幂等命中，直接回放，不消耗序号窗口。
  auto replay = Drive(loop.get(), async.OnTenantPacket("scope-1", MakeTenantPacket("m1", 2), 1200));
  CHECK_TRUE(static_cast<bool>(replay));
  if (replay) {
    CHECK_FALSE(replay->process);
    CHECK_TRUE(replay->duplicate);
    CHECK_EQ(replay->idempotency.result, std::string("ack-1"));
  }
  CHECK_EQ(fake->duplicates, std::uint64_t{1});

  // 新 msg_id、连续序号：仍应放行（重放没有推进窗口）。
  auto next = Drive(loop.get(), async.OnTenantPacket("scope-1", MakeTenantPacket("m2", 2), 1300));
  CHECK_TRUE(static_cast<bool>(next));
  if (next) CHECK_TRUE(next->process);
}

// ---------------------------------------------------------------------------
// 2. 占位期内的并发：kInFlight，回可重试错误
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_guard_async, in_flight_placeholder_asks_client_to_retry) {
  int error = 0;
  auto loop = Loop::Create(&error);
  SignalingGuard guard;
  auto fake = std::make_shared<FakeIdempotency>();
  SignalingGuardAsync async(guard, fake);

  CHECK_TRUE(static_cast<bool>(
      Drive(loop.get(), async.OnTenantPacket("s", MakeTenantPacket("m1", 1), 1000))));
  auto busy = Drive(loop.get(), async.OnTenantPacket("s", MakeTenantPacket("m1", 1), 1000));
  CHECK_TRUE(static_cast<bool>(busy));
  if (busy) {
    CHECK_FALSE(busy->process);
    CHECK_TRUE(busy->error.retryable);
    CHECK_EQ(busy->error.retry_after_ms, std::uint32_t{15000});
  }
}

// ---------------------------------------------------------------------------
// 3. 序号缺口：不执行、释放占位（同一 msg_id 可重试）
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_guard_async, gap_aborts_placeholder_and_blocks) {
  int error = 0;
  auto loop = Loop::Create(&error);
  SignalingGuard guard;
  auto fake = std::make_shared<FakeIdempotency>();
  SignalingGuardAsync async(guard, fake);

  auto gap = Drive(loop.get(), async.OnTenantPacket("s", MakeTenantPacket("m1", 5), 1000));
  CHECK_TRUE(static_cast<bool>(gap));
  if (gap) {
    CHECK_FALSE(gap->process);
    CHECK_TRUE(gap->gap);
    CHECK_TRUE(gap->error.retryable);
  }
  CHECK_EQ(fake->aborted, std::uint64_t{1});
  CHECK_TRUE(fake->entries.empty());

  // 释放后同一 msg_id 再进来仍是 kNew，可正常处理。
  auto retry = Drive(loop.get(), async.OnTenantPacket("s", MakeTenantPacket("m1", 1), 1100));
  CHECK_TRUE(static_cast<bool>(retry));
  if (retry) CHECK_TRUE(retry->process);
}

// ---------------------------------------------------------------------------
// 4. Redis 出错：fail-closed（回错误，绝不当新消息放行）
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_guard_async, idempotency_error_is_fail_closed) {
  int error = 0;
  auto loop = Loop::Create(&error);
  SignalingGuard guard;
  auto fake = std::make_shared<FakeIdempotency>();
  fake->fail = true;
  SignalingGuardAsync async(guard, fake);

  auto result = Drive(loop.get(), async.OnTenantPacket("s", MakeTenantPacket("m1", 1), 1000));
  CHECK_FALSE(static_cast<bool>(result));
  if (!result) CHECK_EQ(result.error(), static_cast<int>(UV_EIO));

  // 没有 client_msg_id 的包跳过幂等层，不因 Redis 故障被拒。
  fake->fail = false;
  auto bare = Drive(loop.get(), async.OnTenantPacket("s", MakeTenantPacket("", 1), 1200));
  CHECK_TRUE(static_cast<bool>(bare));
  if (bare) CHECK_TRUE(bare->process);
}

}  // namespace
}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
