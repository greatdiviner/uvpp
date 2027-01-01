// uvpp - 跨节点 push 批次编解码 / 总线传输 / 收件箱（PLAN-SIGNALING §14 L9 第十七片）。
//
// 三组：
//   1. 编解码：二进制安全（payload 里的 `\0`）、越界与多余字节都判 `UV_EPROTO`；
//   2. 传输：空批次不发、超大批次 `UV_EMSGSIZE`、`presence` 决定 `Connected()`；
//   3. 收件箱：两台"节点"共享 `MemoryBus`，A 的协调器把房间扇出帧发到 B 的频道，
//      B 的 `LocalPushDispatcher` 收到同一批帧（空连接表 → 全部记 `offline`）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/push_node_link.h>

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/signaling/access.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/room_directory.h>
#include <uvpp/signaling/room_remote.h>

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
using uvpp::signaling::ClusterBusPushOptions;
using uvpp::signaling::ClusterBusPushTransport;
using uvpp::signaling::kPushNodeMaxBatchDeliveries;
using uvpp::signaling::LocalConnectionTable;
using uvpp::signaling::LocalPushDispatcher;
using uvpp::signaling::MemoryBus;
using uvpp::signaling::MemoryPushNodeTransport;
using uvpp::signaling::MemoryPushRouteResolver;
using uvpp::signaling::MemoryRoomDirectory;
using uvpp::signaling::PushCoordinator;
using uvpp::signaling::PushDeliveryOptions;
using uvpp::signaling::PushInboxChannel;
using uvpp::signaling::PushNodeInbox;
using uvpp::signaling::RoomActionResult;
using uvpp::signaling::RoomRemote;

class LoopFixture {
 public:
  explicit LoopFixture(const char* name = "uvpp.test.push_node_link") : thread_(name) {}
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

uvpp::signaling::wire::PushDeliver MakeDeliver(const std::string& peer, const std::string& payload) {
  uvpp::signaling::wire::PushDeliver deliver;
  deliver.push_id = "room-1";
  deliver.tenant_id = "t1";
  deliver.app_id = "app";
  deliver.target_peer_id = peer;
  deliver.seq = 7;
  deliver.tenant_packet = payload;
  deliver.expire_at_ms = 1234;
  deliver.flags = uvpp::signaling::wire::kPushFlagDroppable;
  return deliver;
}

}  // namespace

UVPP_TEST(push_node_link, channel_name_is_node_scoped) {
  CHECK_TRUE(PushInboxChannel("node-a") == "sig:push:node-a");
  CHECK_TRUE(PushInboxChannel("") == "sig:push:");
}

UVPP_TEST(push_node_link, batch_round_trips_binary_safe) {
  std::vector<uvpp::signaling::wire::PushDeliver> batch;
  batch.push_back(MakeDeliver("p1", std::string("a\0b", 3)));
  batch.push_back(MakeDeliver("p2", ""));
  batch.push_back(MakeDeliver("p3", "payload"));

  auto encoded = uvpp::signaling::EncodePushNodeBatch(batch);
  CHECK_TRUE(static_cast<bool>(encoded));
  if (!encoded) return;

  auto decoded = uvpp::signaling::DecodePushNodeBatch(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  CHECK_EQ(decoded->size(), static_cast<std::size_t>(3));
  CHECK_TRUE((*decoded)[0].target_peer_id == "p1");
  CHECK_TRUE((*decoded)[0].tenant_packet.size() == 3);
  CHECK_TRUE((*decoded)[0].tenant_packet[1] == '\0');
  CHECK_TRUE((*decoded)[1].tenant_packet.empty());
  CHECK_EQ((*decoded)[2].seq, static_cast<std::uint64_t>(7));
  CHECK_EQ((*decoded)[2].expire_at_ms, static_cast<std::uint64_t>(1234));
  CHECK_EQ((*decoded)[2].flags, uvpp::signaling::wire::kPushFlagDroppable);
}

UVPP_TEST(push_node_link, empty_batch_round_trips) {
  std::vector<uvpp::signaling::wire::PushDeliver> batch;
  auto encoded = uvpp::signaling::EncodePushNodeBatch(batch);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = uvpp::signaling::DecodePushNodeBatch(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  CHECK_EQ(decoded->size(), static_cast<std::size_t>(0));
}

UVPP_TEST(push_node_link, truncated_or_padded_frames_are_protocol_errors) {
  std::vector<uvpp::signaling::wire::PushDeliver> batch;
  batch.push_back(MakeDeliver("p1", "payload"));
  auto encoded = uvpp::signaling::EncodePushNodeBatch(batch);
  CHECK_TRUE(static_cast<bool>(encoded));
  const std::string bytes = encoded.value();

  // 截断：任何前缀（至少短一个字节）都必须报错，而不是"解出 0 条"。
  CHECK_EQ(uvpp::signaling::DecodePushNodeBatch(bytes.substr(0, bytes.size() - 1)).error(),
           static_cast<int>(UV_EPROTO));
  CHECK_EQ(uvpp::signaling::DecodePushNodeBatch(std::string_view()).error(),
           static_cast<int>(UV_EPROTO));
  // 魔数不对。
  std::string bad_magic = bytes;
  bad_magic[0] = 'X';
  CHECK_EQ(uvpp::signaling::DecodePushNodeBatch(bad_magic).error(),
           static_cast<int>(UV_EPROTO));
  // 版本不对。
  std::string bad_version = bytes;
  bad_version[4] = static_cast<char>(9);
  CHECK_EQ(uvpp::signaling::DecodePushNodeBatch(bad_version).error(),
           static_cast<int>(UV_EPROTO));
  // 末尾多一个字节 = 编码错了，不能静默忽略。
  std::string padded = bytes;
  padded.push_back('\0');
  CHECK_EQ(uvpp::signaling::DecodePushNodeBatch(padded).error(), static_cast<int>(UV_EPROTO));
}

UVPP_TEST(push_node_link, transport_rejects_missing_bus_and_oversize_batches) {
  CHECK_FALSE(static_cast<bool>(ClusterBusPushTransport::Create(nullptr)));

  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto bus = std::make_shared<MemoryBus>();
  ClusterBusPushOptions options;
  options.max_batch_bytes = 16;  // 一个字段都塞不下
  auto transport = *ClusterBusPushTransport::Create(bus, options);

  std::vector<uvpp::signaling::wire::PushDeliver> batch;
  batch.push_back(MakeDeliver("p1", "payload"));
  Result<void> sent = Error(UV_EIO);
  CHECK_TRUE(RunVoid(fixture, transport->Send("node-b", batch), &sent));
  CHECK_FALSE(static_cast<bool>(sent));
  CHECK_EQ(sent.error(), static_cast<int>(UV_EMSGSIZE));
  CHECK_EQ(transport->stats().oversize_batches, static_cast<std::uint64_t>(1));

  // 空批次：成功且不发布。
  std::vector<uvpp::signaling::wire::PushDeliver> empty;
  CHECK_TRUE(RunVoid(fixture, transport->Send("node-b", empty), &sent));
  CHECK_TRUE(static_cast<bool>(sent));
  CHECK_EQ(transport->stats().sent_batches, static_cast<std::uint64_t>(0));

  fixture.Stop();
}

UVPP_TEST(push_node_link, presence_drives_connected) {
  auto bus = std::make_shared<MemoryBus>();
  auto always = *ClusterBusPushTransport::Create(bus);
  CHECK_TRUE(always->Connected("node-b"));
  CHECK_FALSE(always->Connected(""));

  ClusterBusPushOptions options;
  options.presence = [](std::string_view node) { return node == "node-b"; };
  auto filtered = *ClusterBusPushTransport::Create(bus, options);
  CHECK_TRUE(filtered->Connected("node-b"));
  CHECK_FALSE(filtered->Connected("node-c"));
}

UVPP_TEST(push_node_link, inbox_rejects_missing_inputs) {
  auto bus = std::make_shared<MemoryBus>();
  LocalConnectionTable table;
  LocalPushDispatcher dispatcher(&table);
  CHECK_FALSE(static_cast<bool>(PushNodeInbox::Create(nullptr, "node-b", &dispatcher)));
  CHECK_FALSE(static_cast<bool>(PushNodeInbox::Create(bus, "", &dispatcher)));
  CHECK_FALSE(static_cast<bool>(PushNodeInbox::Create(bus, "node-b", nullptr)));
}

UVPP_TEST(push_node_link, inbox_counts_malformed_payloads_without_detaching) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto bus = std::make_shared<MemoryBus>();
  LocalConnectionTable table;
  LocalPushDispatcher dispatcher(&table);
  auto inbox = *PushNodeInbox::Create(bus, "node-b", &dispatcher);
  inbox->Start();
  CHECK_TRUE(inbox->attached());
  CHECK_TRUE(bus->subscribed(PushInboxChannel("node-b")));
  inbox->Start();  // 幂等

  Result<void> published = Error(UV_EIO);
  CHECK_TRUE(RunVoid(fixture, bus->Publish(PushInboxChannel("node-b"), "garbage"), &published));
  CHECK_TRUE(published);
  CHECK_EQ(inbox->stats().batches, static_cast<std::uint64_t>(1));
  CHECK_EQ(inbox->stats().malformed, static_cast<std::uint64_t>(1));

  // 坏帧之后仍然活着：合法帧照样投递。
  std::vector<uvpp::signaling::wire::PushDeliver> batch;
  batch.push_back(MakeDeliver("p1", "payload"));
  auto encoded = uvpp::signaling::EncodePushNodeBatch(batch);
  CHECK_TRUE(static_cast<bool>(encoded));
  CHECK_TRUE(RunVoid(fixture, bus->Publish(PushInboxChannel("node-b"), encoded.value()),
                     &published));
  CHECK_EQ(inbox->stats().batches, static_cast<std::uint64_t>(2));
  CHECK_EQ(inbox->stats().frames, static_cast<std::uint64_t>(1));
  CHECK_EQ(inbox->stats().offline, static_cast<std::uint64_t>(1));  // 空连接表

  inbox->Stop();
  CHECK_FALSE(inbox->attached());
  CHECK_FALSE(bus->subscribed(PushInboxChannel("node-b")));

  fixture.Stop();
}

UVPP_TEST(push_node_link, transport_to_inbox_two_nodes_over_memory_bus) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto bus = std::make_shared<MemoryBus>();

  LocalConnectionTable b_table;
  LocalPushDispatcher b_dispatcher(&b_table);
  auto b_inbox = *PushNodeInbox::Create(bus, "node-b", &b_dispatcher);
  b_inbox->Start();

  // A 节点：路由说 p2 在 node-b，传输是本片实现（同一块 MemoryBus）。
  auto routes = std::make_shared<MemoryPushRouteResolver>();
  routes->SetRoute("p2", "node-b");
  auto transport = *ClusterBusPushTransport::Create(bus);
  auto directory = std::make_shared<MemoryRoomDirectory>();
  auto coordinator = *PushCoordinator::Create(PushDeliveryOptions{}, routes, directory,
                                              transport);
  auto rooms = *RoomRemote::Create(directory, coordinator);

  Result<RoomActionResult> ignored = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, rooms->Join("t1", "room-1", "p1"), &ignored));
  CHECK_TRUE(RunSync(fixture, rooms->Join("t1", "room-1", "p2"), &ignored));

  Result<RoomActionResult> announced = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, rooms->Announce("t1", "room-1", "p1", "app", "payload", 1000),
                     &announced));
  CHECK_TRUE(announced);
  CHECK_EQ(announced->delivered, static_cast<std::size_t>(1));  // 只有 p2 在 node-b
  CHECK_EQ(announced->offline, static_cast<std::size_t>(0));    // p1 是发送者，被排除

  // 帧真的过了总线：B 的收件箱收到 1 批 1 帧，并在空连接表上判成 offline。
  CHECK_EQ(b_inbox->stats().batches, static_cast<std::uint64_t>(1));
  CHECK_EQ(b_inbox->stats().frames, static_cast<std::uint64_t>(1));
  CHECK_EQ(b_inbox->stats().offline, static_cast<std::uint64_t>(1));
  CHECK_EQ(b_inbox->stats().malformed, static_cast<std::uint64_t>(0));
  CHECK_EQ(transport->stats().sent_batches, static_cast<std::uint64_t>(1));
  CHECK_EQ(transport->stats().sent_frames, static_cast<std::uint64_t>(1));

  b_inbox->Stop();
  fixture.Stop();
}

UVPP_TEST(push_node_link, max_batch_deliveries_is_enforced_on_send) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto bus = std::make_shared<MemoryBus>();
  ClusterBusPushOptions options;
  options.max_batch_deliveries = 2;
  auto transport = *ClusterBusPushTransport::Create(bus, options);

  std::vector<uvpp::signaling::wire::PushDeliver> batch;
  batch.push_back(MakeDeliver("p1", "x"));
  batch.push_back(MakeDeliver("p2", "x"));
  batch.push_back(MakeDeliver("p3", "x"));
  CHECK_TRUE(batch.size() <= kPushNodeMaxBatchDeliveries);

  Result<void> sent = Error(UV_EIO);
  CHECK_TRUE(RunVoid(fixture, transport->Send("node-b", batch), &sent));
  CHECK_FALSE(static_cast<bool>(sent));
  CHECK_EQ(sent.error(), static_cast<int>(UV_EMSGSIZE));

  fixture.Stop();
}
