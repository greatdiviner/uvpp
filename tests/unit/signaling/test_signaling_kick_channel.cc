// uvpp - 跨节点踢线通道单元测试（PLAN-SIGNALING §14 L9 第十片）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/kick_channel.h>
#include <uvpp/signaling/uvppd_daemon.h>

#include "../support/test_framework.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace {

namespace redis = uvpp::store::redis;

using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::DecodeKickNotice;
using uvpp::signaling::EncodeKickNotice;
using uvpp::signaling::KickChannelName;
using uvpp::signaling::KickNotice;
using uvpp::signaling::KickPublisher;
using uvpp::signaling::KickReconnectDelay;
using uvpp::signaling::KickReconnectOptions;
using uvpp::signaling::UvppdDaemon;
using uvpp::signaling::UvppdOptions;
using uvpp::signaling::PlanKickPublish;
using uvpp::signaling::SignalingMediaKeys;
using uvpp::signaling::SignalingRedisExecutor;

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
Result<T> Drive(uvpp::Loop* loop, Task<Result<T>> task,
                std::chrono::milliseconds budget = 5000ms) {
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
  return Result<T>{uvpp::Error(UV_ETIMEDOUT)};
}

/// 只记 argv 的假件：`PUBLISH` 回一个整数（订阅者数）。
class FakePublish final : public SignalingRedisExecutor {
 public:
  Task<Result<redis::Reply>> Execute(const redis::Command& command) override {
    argv.clear();
    for (std::size_t i = 0; i < command.argc(); ++i) argv.emplace_back(command.Arg(i));
    if (argv.empty()) co_return uvpp::Error(UV_EINVAL);
    if (argv[0] != "PUBLISH") co_return redis::Reply::Error("unsupported");
    co_return redis::Reply::Integer(subscribers);
  }

  std::vector<std::string> argv;
  std::int64_t subscribers = 1;
};

KickNotice SampleNotice() {
  KickNotice notice;
  notice.node_id = "node-b";
  notice.connection_id = "c42";
  notice.peer_id = "peer-1";
  notice.session_id = "sess-1";
  notice.reason = "takeover";
  return notice;
}

}  // namespace

UVPP_TEST(signaling_kick, channel_name_defaults_to_sig_kick) {
  CHECK_EQ(KickChannelName(), std::string("sig:kick"));
  SignalingMediaKeys keys;
  keys.prefix = "pcdn";
  CHECK_EQ(KickChannelName(keys), std::string("pcdn:kick"));
}

UVPP_TEST(signaling_kick, round_trips_notice) {
  const auto notice = SampleNotice();
  auto decoded = DecodeKickNotice(EncodeKickNotice(notice));
  CHECK_TRUE(static_cast<bool>(decoded));
  CHECK_EQ(decoded->node_id, std::string("node-b"));
  CHECK_EQ(decoded->connection_id, std::string("c42"));
  CHECK_EQ(decoded->peer_id, std::string("peer-1"));
  CHECK_EQ(decoded->session_id, std::string("sess-1"));
  CHECK_EQ(decoded->reason, std::string("takeover"));
}

// 长度前缀的意义就在这一条：分隔符出现在值里也不能串位。
UVPP_TEST(signaling_kick, stays_binary_safe_with_separators_in_reason) {
  KickNotice notice = SampleNotice();
  notice.reason = std::string("a|b\nc\0d", 8);
  auto decoded = DecodeKickNotice(EncodeKickNotice(notice));
  CHECK_TRUE(static_cast<bool>(decoded));
  CHECK_EQ(decoded->reason, notice.reason);
}

UVPP_TEST(signaling_kick, rejects_truncated_and_trailing_bytes) {
  const std::string encoded = EncodeKickNotice(SampleNotice());
  auto truncated = DecodeKickNotice(std::string_view(encoded).substr(0, encoded.size() - 1));
  CHECK_FALSE(static_cast<bool>(truncated));
  CHECK_EQ(truncated.error(), static_cast<int>(UV_EPROTO));

  auto trailing = DecodeKickNotice(encoded + "x");
  CHECK_FALSE(static_cast<bool>(trailing));
  CHECK_EQ(trailing.error(), static_cast<int>(UV_EPROTO));

  auto garbage = DecodeKickNotice("not-a-length-prefixed-payload");
  CHECK_FALSE(static_cast<bool>(garbage));
}

UVPP_TEST(signaling_kick, plan_publishes_on_the_channel_with_encoded_payload) {
  const auto notice = SampleNotice();
  const auto plan = PlanKickPublish(notice);
  CHECK_EQ(plan.channel, std::string("sig:kick"));
  CHECK_EQ(plan.payload, EncodeKickNotice(notice));
  CHECK_EQ(plan.command.argv.size(), static_cast<std::size_t>(3));
  CHECK_EQ(plan.command.argv[0], std::string("PUBLISH"));
  CHECK_EQ(plan.command.argv[1], std::string("sig:kick"));
  CHECK_EQ(plan.command.argv[2], plan.payload);
}

UVPP_TEST(signaling_kick, publisher_reports_subscriber_count) {
  auto fake = std::make_shared<FakePublish>();
  auto publisher = KickPublisher::CreateWithExecutor(fake);
  CHECK_TRUE(publisher != nullptr);

  const auto notice = SampleNotice();
  const auto plan = PlanKickPublish(notice);
  int error = 0;
  auto loop = uvpp::Loop::Create(&error);
  CHECK_TRUE(loop != nullptr);
  auto reply = Drive(loop.get(), publisher->Publish(notice));
  CHECK_TRUE(static_cast<bool>(reply));
  CHECK_EQ(*reply, static_cast<std::int64_t>(1));
  CHECK_EQ(fake->argv.size(), static_cast<std::size_t>(3));
  CHECK_EQ(fake->argv[0], std::string("PUBLISH"));
  CHECK_EQ(fake->argv[1], plan.channel);
  CHECK_EQ(fake->argv[2], plan.payload);
}

UVPP_TEST(signaling_kick, publisher_rejects_empty_connection_id) {
  auto fake = std::make_shared<FakePublish>();
  auto publisher = KickPublisher::CreateWithExecutor(fake);
  KickNotice notice = SampleNotice();
  notice.connection_id.clear();
  int error = 0;
  auto loop = uvpp::Loop::Create(&error);
  auto reply = Drive(loop.get(), publisher->Publish(notice));
  CHECK_FALSE(static_cast<bool>(reply));
  CHECK_EQ(reply.error(), static_cast<int>(UV_EINVAL));
  CHECK_TRUE(fake->argv.empty());
}

UVPP_TEST(signaling_kick, reconnect_delay_doubles_then_clamps) {
  KickReconnectOptions policy;  // base 200 ms / max 10 s
  CHECK_EQ(KickReconnectDelay(0, policy).count(), static_cast<std::int64_t>(200));
  CHECK_EQ(KickReconnectDelay(1, policy).count(), static_cast<std::int64_t>(400));
  CHECK_EQ(KickReconnectDelay(2, policy).count(), static_cast<std::int64_t>(800));
  CHECK_EQ(KickReconnectDelay(3, policy).count(), static_cast<std::int64_t>(1600));
  CHECK_EQ(KickReconnectDelay(4, policy).count(), static_cast<std::int64_t>(3200));
  CHECK_EQ(KickReconnectDelay(5, policy).count(), static_cast<std::int64_t>(6400));
  // 12800 已经越过 10 s 天花板：封顶，不再翻倍。
  CHECK_EQ(KickReconnectDelay(6, policy).count(), static_cast<std::int64_t>(10000));
  CHECK_EQ(KickReconnectDelay(7, policy).count(), static_cast<std::int64_t>(10000));
}

UVPP_TEST(signaling_kick, reconnect_delay_survives_huge_attempts) {
  KickReconnectOptions policy;
  // 大 attempt 不能溢出成负数或绕回 base：一直停在天花板上。
  CHECK_EQ(KickReconnectDelay(31, policy).count(), static_cast<std::int64_t>(10000));
  CHECK_EQ(KickReconnectDelay(63, policy).count(), static_cast<std::int64_t>(10000));
  CHECK_EQ(KickReconnectDelay(1000, policy).count(), static_cast<std::int64_t>(10000));
}

UVPP_TEST(signaling_kick, reconnect_delay_handles_degenerate_policies) {
  KickReconnectOptions zero_base;
  zero_base.base_delay = std::chrono::milliseconds(0);
  // base <= 0 当作 1 ms：退避不能退化成忙等。
  CHECK_EQ(KickReconnectDelay(0, zero_base).count(), static_cast<std::int64_t>(1));
  CHECK_EQ(KickReconnectDelay(3, zero_base).count(), static_cast<std::int64_t>(8));

  KickReconnectOptions inverted;
  inverted.base_delay = std::chrono::milliseconds(500);
  inverted.max_delay = std::chrono::milliseconds(100);
  // max < base：以 base 为准，不会反而变快。
  CHECK_EQ(KickReconnectDelay(0, inverted).count(), static_cast<std::int64_t>(500));
  CHECK_EQ(KickReconnectDelay(9, inverted).count(), static_cast<std::int64_t>(500));
}

UVPP_TEST(signaling_kick, daemon_attach_channel_rejects_bad_endpoint) {
  int error = 0;
  auto loop = uvpp::Loop::Create(&error);
  CHECK_TRUE(loop != nullptr);
  auto daemon = UvppdDaemon::Create(loop.get(), UvppdOptions{});
  CHECK_TRUE(static_cast<bool>(daemon));

  uvpp::store::redis::Connection::Options options;
  uvpp::store::redis::Connection::DialOptions dial;
  auto empty = (*daemon)->AttachKickChannel("", options, dial);
  CHECK_FALSE(static_cast<bool>(empty));
  CHECK_EQ(empty.error(), static_cast<int>(UV_EINVAL));

  auto garbage = (*daemon)->AttachKickChannel("not-an-endpoint", options, dial);
  CHECK_FALSE(static_cast<bool>(garbage));
  CHECK_EQ(garbage.error(), static_cast<int>(UV_EINVAL));
}
