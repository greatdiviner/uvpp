// ICE 的三件增强：中继数据面（真的从分配自己的五元组上收发）、ICE-Lite（只应答）、
// restart（换凭证重收集）与"判死的对不再重试"的预算。
//
// 中继那条用例不伪造 STUN：它用一条真的 UDP socket 扮演"中继的五元组"，
// 再把这条 socket 当成 `RelayAllocator` 的数据面。于是两个真实 Agent 之间隔着一个
// 第三方地址，与真实 TURN 的拓扑同形——只是去掉了一台服务器。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Channel;
using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::ice::Candidate;
using uvpp::ice::CandidateType;

uvpp::ice::AgentOptions OptionsFor(const std::string& ufrag, const std::string& password,
                                   uvpp::ice::Role role) {
  uvpp::ice::AgentOptions options;
  options.bind = Endpoint::LoopbackIpv4(0);
  options.local_ufrag = ufrag;
  options.local_password = password;
  options.role = role;
  options.include_loopback = true;
  options.ta = 2ms;
  options.rto = 150ms;
  options.attempts = 3;
  options.consent_interval = 0ms;  // 用例不跑 consent 循环：它只会拖长收尾
  return options;
}

/// 一条"中继"：socket 就是分配的五元组，收到的每个数据报都塞进收件箱。
struct RelayLink : uvpp::ice::RelayAllocator {
  std::shared_ptr<uvpp::Udp> socket;
  Endpoint address;
  std::shared_ptr<Channel<uvpp::ice::Packet>> inbox;
  int sent = 0;

  Task<uvpp::Result<Candidate>> AllocateRelay(uvpp::CancelToken) override {
    Candidate candidate;
    candidate.type = CandidateType::kRelay;
    candidate.address = address;
    candidate.base = address;
    candidate.component = 1;
    candidate.priority = uvpp::ice::CandidatePriority(CandidateType::kRelay, 0, 1);
    candidate.foundation = uvpp::ice::Foundation(candidate);
    co_return candidate;
  }

  Task<uvpp::Result<void>> SendViaRelay(const Endpoint& peer, std::string_view data,
                                        uvpp::CancelToken) override {
    ++sent;
    // `Udp::TrySend` 成功时返回字节数，失败才是负的错误码——这里判 `< 0`。
    const int rc = socket->TrySend(peer, data);
    if (rc < 0) {
      co_return uvpp::Error(rc);
    }
    co_return uvpp::Result<void>{};
  }

  int TrySendViaRelay(const Endpoint& peer, std::string_view data) override {
    ++sent;
    const int rc = socket->TrySend(peer, data);
    return rc < 0 ? rc : 0;
  }

  Task<uvpp::Result<uvpp::ice::Packet>> ReceiveViaRelay(uvpp::CancelToken token) override {
    co_return co_await inbox->Recv(token);
  }
};

Endpoint BindRelay(LoopThread& thread, RelayLink* link) {
  thread.RunInLoopSync([&]() {
    int error = 0;
    link->socket = uvpp::Udp::Create(thread.loop(), &error);
    if (!link->socket) return;
    if (link->socket->Bind(Endpoint::LoopbackIpv4(0)) != 0) return;
    link->address = link->socket->Local();
    link->inbox = std::make_shared<Channel<uvpp::ice::Packet>>(32);
    uvpp::Udp* raw = link->socket.get();
    auto inbox = link->inbox;
    link->socket->RecvStart([raw, inbox](int status, const Endpoint& from, std::string_view data) {
      if (status != 0) return;
      auto sent = inbox->TrySend(uvpp::ice::Packet{from, std::string(data)});
      (void)sent;
    });
  });
  return link->address;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 中继数据面：两个 Agent 之间隔着一个第三方地址，双向都通
// ---------------------------------------------------------------------------
UVPP_TEST(ice_relay, checks_and_data_run_over_the_allocation) {
  LoopThread thread("uvpp.ice.relay");
  CHECK_EQ(thread.Start(), 0);

  RelayLink link;
  const Endpoint relayed = BindRelay(thread, &link);
  CHECK_TRUE(relayed.valid());

  std::shared_ptr<uvpp::ice::Agent> client;   // 只有中继候选的一侧（Controlling）
  std::shared_ptr<uvpp::ice::Agent> peer;     // 有主机候选的一侧（Controlled）
  thread.RunInLoopSync([&]() {
    auto built_client = uvpp::ice::Agent::Create(
        thread.loop(), OptionsFor("cli", "cli-password-000000", uvpp::ice::Role::kControlling));
    if (built_client) client = *built_client;
    auto built_peer = uvpp::ice::Agent::Create(
        thread.loop(), OptionsFor("srv", "srv-password-000000", uvpp::ice::Role::kControlled));
    if (built_peer) peer = *built_peer;
  });
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(peer != nullptr);
  CHECK_EQ(peer->GatherHostCandidates().value_or(0), static_cast<std::size_t>(1));

  // 客户端刻意**不**收集主机候选：这一版要证明 check 走的是中继，而不是顺手走了 LAN。
  uvpp_test::Cell<int> gather{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* agent, RelayLink* relay,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto candidate = co_await agent->GatherRelay(*relay);
      *result = candidate ? 0 : candidate.error();
    }(client.get(), &link, &gather));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return gather.get() != -1; }, 10s));
  CHECK_EQ(gather.get(), 0);
  CHECK_EQ(client->local_candidates().size(), static_cast<std::size_t>(1));
  CHECK_TRUE(client->relay_ready());

  // 交换凭证与候选（真实部署里这一步走 signaling）。
  client->SetRemoteCredentials(peer->local_ufrag(), peer->local_password());
  client->SetRemoteCandidates(peer->local_candidates());
  peer->SetRemoteCredentials(client->local_ufrag(), client->local_password());
  peer->SetRemoteCandidates(client->local_candidates());

  uvpp_test::Guarded<uvpp::ice::SelectedPair> client_pair;
  uvpp_test::Cell<int> client_status{-1};
  uvpp_test::Guarded<uvpp::ice::SelectedPair> peer_pair;
  uvpp_test::Cell<int> peer_status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* agent,
                              uvpp_test::Guarded<uvpp::ice::SelectedPair>* pair,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto selected = co_await agent->Connect();
      if (!selected) {
        *result = selected.error();
        co_return;
      }
      pair->with([&](uvpp::ice::SelectedPair& slot) { slot = *selected; });
      *result = 0;
    }(peer.get(), &peer_pair, &peer_status));

    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* agent,
                              uvpp_test::Guarded<uvpp::ice::SelectedPair>* pair,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto selected = co_await agent->Connect();
      if (!selected) {
        *result = selected.error();
        co_return;
      }
      pair->with([&](uvpp::ice::SelectedPair& slot) { slot = *selected; });
      *result = 0;
    }(client.get(), &client_pair, &client_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&] { return client_status.get() != -1 && peer_status.get() != -1; }, 20s));
  CHECK_EQ(client_status.get(), 0);
  CHECK_EQ(peer_status.get(), 0);

  const uvpp::ice::SelectedPair chosen = client_pair.with(
      [](const uvpp::ice::SelectedPair& slot) { return slot; });
  CHECK_EQ(static_cast<int>(chosen.local.type), static_cast<int>(CandidateType::kRelay));
  CHECK_TRUE(chosen.remote.address == peer->local_candidates().front().address);

  const uvpp::ice::SelectedPair peer_chosen = peer_pair.with(
      [](const uvpp::ice::SelectedPair& slot) { return slot; });
  CHECK_TRUE(peer_chosen.remote.address == relayed);  // 对端看到的我们是中继地址

  // 检查确实从中继上走了：socket 那条腿上必须有报文，且没有被记账成"跳过"。
  CHECK_TRUE(link.sent > 0);
  CHECK_TRUE(client->stats().relay_checks > 0);
  CHECK_EQ(client->stats().relay_pairs_skipped, static_cast<std::uint64_t>(0));
  CHECK_EQ(client->stats().checks_sent, client->stats().relay_checks);

  // 客户端 → 对端
  CHECK_EQ(client->Send("ping"), 0);
  CHECK_EQ(client->stats().relay_data_sent, static_cast<std::uint64_t>(1));
  uvpp_test::Cell<int> peer_recv{-1};
  uvpp_test::Guarded<std::string> peer_payload;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* agent, uvpp_test::Guarded<std::string>* payload,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto packet = co_await agent->Receive();
      if (!packet) {
        *result = packet.error();
        co_return;
      }
      payload->with([&](std::string& slot) { slot = packet->data; });
      *result = 0;
    }(peer.get(), &peer_payload, &peer_recv));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return peer_recv.get() != -1; }, 10s));
  CHECK_EQ(peer_recv.get(), 0);
  CHECK_EQ(peer_payload.with([](const std::string& s) { return s; }), std::string("ping"));

  // 对端 → 客户端（这一条要经过中继的读取协程才回得来）
  CHECK_EQ(peer->Send("pong"), 0);
  uvpp_test::Cell<int> client_recv{-1};
  uvpp_test::Guarded<std::string> client_payload;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* agent, uvpp_test::Guarded<std::string>* payload,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto packet = co_await agent->Receive();
      if (!packet) {
        *result = packet.error();
        co_return;
      }
      payload->with([&](std::string& slot) { slot = packet->data; });
      *result = 0;
    }(client.get(), &client_payload, &client_recv));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return client_recv.get() != -1; }, 10s));
  CHECK_EQ(client_recv.get(), 0);
  CHECK_EQ(client_payload.with([](const std::string& s) { return s; }), std::string("pong"));
  CHECK_EQ(client->stats().relay_data_received, static_cast<std::uint64_t>(1));

  thread.RunInLoopSync([&]() {
    client->Close();
    peer->Close();
    link.socket->Close();
  });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 2. 只有"收集"能力的分配器：中继对被明确跳过并记账，而不是白等
// ---------------------------------------------------------------------------
UVPP_TEST(ice_relay, an_allocator_without_a_data_plane_is_skipped_and_counted) {
  LoopThread thread("uvpp.ice.relay.nodata");
  CHECK_EQ(thread.Start(), 0);

  // 只实现 AllocateRelay 的分配器：其余三个方法走基类的 UV_ENOTSUP。
  struct CollectOnly : uvpp::ice::RelayAllocator {
    Endpoint address;
    Task<uvpp::Result<Candidate>> AllocateRelay(uvpp::CancelToken) override {
      Candidate candidate;
      candidate.type = CandidateType::kRelay;
      candidate.address = address;
      candidate.component = 1;
      candidate.priority = uvpp::ice::CandidatePriority(CandidateType::kRelay, 0, 1);
      candidate.foundation = uvpp::ice::Foundation(candidate);
      co_return candidate;
    }
  };

  std::shared_ptr<uvpp::ice::Agent> agent;
  thread.RunInLoopSync(
      [&]() {
        auto built = uvpp::ice::Agent::Create(
            thread.loop(), OptionsFor("a", "a-password-000000", uvpp::ice::Role::kControlling));
        if (built) agent = *built;
      });
  CHECK_TRUE(agent != nullptr);

  CollectOnly allocator;
  allocator.address = Endpoint::LoopbackIpv4(49152);
  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* target, CollectOnly* relay,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto candidate = co_await target->GatherRelay(*relay);
      *result = candidate ? 0 : candidate.error();
    }(agent.get(), &allocator, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  agent->SetRemoteCredentials("peer", "peer-password-000000");
  const auto added = agent->AddRemoteCandidate(Candidate{
      CandidateType::kHost, Endpoint::LoopbackIpv4(5000), Endpoint(), Endpoint(), 1, 0, ""});
  CHECK_TRUE(static_cast<bool>(added));

  // 读取协程会先在 UV_ENOTSUP 上退出，于是这条对在 BuildPairs 里就被判成"打不了"。
  CHECK_TRUE(uvpp_test::WaitFor([&] { return !agent->relay_ready(); }, 10s));

  uvpp_test::Cell<int> connected{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* target,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto pair = co_await target->Connect();
      *result = pair ? 0 : pair.error();
    }(agent.get(), &connected));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return connected.get() != -1; }, 10s));
  CHECK_EQ(connected.get(), UV_ENOENT);  // 一条可检查的对都没有
  CHECK_EQ(agent->stats().relay_pairs_skipped, static_cast<std::uint64_t>(1));
  CHECK_EQ(agent->stats().checks_sent, static_cast<std::uint64_t>(0));

  thread.RunInLoopSync([&]() { agent->Close(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 3. ICE-Lite：只应答、不发起、不提名
// ---------------------------------------------------------------------------
UVPP_TEST(ice_relay, a_lite_agent_only_answers_and_learns_from_the_nomination) {
  LoopThread thread("uvpp.ice.lite");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::ice::Agent> full;
  std::shared_ptr<uvpp::ice::Agent> lite;
  thread.RunInLoopSync([&]() {
    auto built_full = uvpp::ice::Agent::Create(
        thread.loop(), OptionsFor("full", "full-password-0000", uvpp::ice::Role::kControlling));
    if (built_full) full = *built_full;
    auto built_lite = uvpp::ice::Agent::Create(
        thread.loop(), OptionsFor("lite", "lite-password-0000", uvpp::ice::Role::kLite));
    if (built_lite) lite = *built_lite;
  });
  CHECK_TRUE(full != nullptr);
  CHECK_TRUE(lite != nullptr);
  CHECK_EQ(static_cast<int>(lite->role()), static_cast<int>(uvpp::ice::Role::kLite));

  const auto full_hosts = full->GatherHostCandidates();
  const auto lite_hosts = lite->GatherHostCandidates();
  CHECK_TRUE(static_cast<bool>(full_hosts));
  CHECK_TRUE(static_cast<bool>(lite_hosts));
  CHECK_TRUE(*full_hosts > 0);
  CHECK_TRUE(*lite_hosts > 0);

  full->SetRemoteCredentials(lite->local_ufrag(), lite->local_password());
  full->SetRemoteCandidates(lite->local_candidates());
  lite->SetRemoteCredentials(full->local_ufrag(), full->local_password());
  lite->SetRemoteCandidates(full->local_candidates());

  uvpp_test::Cell<int> full_status{-1};
  uvpp_test::Cell<int> lite_status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* agent,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto pair = co_await agent->Connect();
      *result = pair ? 0 : pair.error();
    }(lite.get(), &lite_status));
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* agent,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto pair = co_await agent->Connect();
      *result = pair ? 0 : pair.error();
    }(full.get(), &full_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&] { return full_status.get() != -1 && lite_status.get() != -1; }, 20s));
  CHECK_EQ(full_status.get(), 0);
  CHECK_EQ(lite_status.get(), 0);

  // Lite 一侧的核心断言：一个检查都没发出去，但应答了不少。
  CHECK_EQ(lite->stats().checks_sent, static_cast<std::uint64_t>(0));
  CHECK_TRUE(lite->stats().requests_answered > 0);
  CHECK_TRUE(full->stats().checks_sent > 0);
  CHECK_TRUE(lite->selected_pair().has_value());
  CHECK_TRUE(lite->selected_pair()->remote.valid());

  thread.RunInLoopSync([&]() {
    full->Close();
    lite->Close();
  });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 4. restart：换凭证、重收集、丢通路，但保留对端候选与中继分配
// ---------------------------------------------------------------------------
UVPP_TEST(ice_relay, restart_changes_credentials_and_keeps_remote_candidates) {
  LoopThread thread("uvpp.ice.restart");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::ice::Agent> agent;
  thread.RunInLoopSync([&]() {
    uvpp::ice::AgentOptions options = OptionsFor("", "", uvpp::ice::Role::kControlling);
    options.local_ufrag.clear();     // 让 agent 自己生成
    options.local_password.clear();
    auto built = uvpp::ice::Agent::Create(thread.loop(), options);
    if (built) agent = *built;
  });
  CHECK_TRUE(agent != nullptr);
  CHECK_EQ(agent->GatherHostCandidates().value_or(0), static_cast<std::size_t>(1));

  const std::string ufrag = agent->local_ufrag();
  const std::string password = agent->local_password();
  CHECK_TRUE(!ufrag.empty());
  CHECK_TRUE(!password.empty());

  // 没有对端凭证就没有会话可谈重启。
  CHECK_EQ(agent->Restart().error(), UV_EINVAL);

  agent->SetRemoteCredentials("peer", "peer-password-000000");
  const auto added = agent->AddRemoteCandidate(Candidate{
      CandidateType::kHost, Endpoint::LoopbackIpv4(5001), Endpoint(), Endpoint(), 1, 0, ""});
  CHECK_TRUE(static_cast<bool>(added));
  CHECK_EQ(agent->remote_candidates().size(), static_cast<std::size_t>(1));

  const auto restarted = agent->Restart();
  CHECK_TRUE(static_cast<bool>(restarted));
  CHECK_TRUE(agent->local_ufrag() != ufrag);
  CHECK_TRUE(agent->local_password() != password);
  CHECK_TRUE(!agent->connected());
  CHECK_TRUE(!agent->selected_pair().has_value());
  CHECK_EQ(agent->remote_candidates().size(), static_cast<std::size_t>(1));  // 对端没变
  CHECK_EQ(agent->local_candidates().size(), static_cast<std::size_t>(1));   // 重新收集过

  thread.RunInLoopSync([&]() { agent->Close(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 5. 判死的对不再重试：第二次 Connect 不会为一个死地址再花一分钱
// ---------------------------------------------------------------------------
UVPP_TEST(ice_relay, a_dead_pair_is_not_retried_after_the_budget) {
  LoopThread thread("uvpp.ice.budget");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::ice::Agent> agent;
  thread.RunInLoopSync([&]() {
    uvpp::ice::AgentOptions options =
        OptionsFor("a", "a-password-000000", uvpp::ice::Role::kControlling);
    options.attempts = 1;          // 一次就判死，用例才跑得快
    options.rto = 100ms;
    options.max_pair_failures = 1;
    auto built = uvpp::ice::Agent::Create(thread.loop(), options);
    if (built) agent = *built;
  });
  CHECK_TRUE(agent != nullptr);
  CHECK_EQ(agent->GatherHostCandidates().value_or(0), static_cast<std::size_t>(1));

  agent->SetRemoteCredentials("peer", "peer-password-000000");
  // 环回上没人监听的端口：检查会超时（KCP 之外的 UDP 没有 RST 可等）。
  const auto added = agent->AddRemoteCandidate(Candidate{
      CandidateType::kHost, Endpoint::LoopbackIpv4(9), Endpoint(), Endpoint(), 1, 0, ""});
  CHECK_TRUE(static_cast<bool>(added));

  uvpp_test::Cell<int> first{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* target,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto pair = co_await target->Connect();
      *result = pair ? 0 : pair.error();
    }(agent.get(), &first));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return first.get() != -1; }, 20s));
  CHECK_EQ(first.get(), UV_ETIMEDOUT);
  const std::uint64_t after_first = agent->stats().checks_sent;
  CHECK_EQ(after_first, static_cast<std::uint64_t>(1));

  uvpp_test::Cell<int> second{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* target,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto pair = co_await target->Connect();
      *result = pair ? 0 : pair.error();
    }(agent.get(), &second));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return second.get() != -1; }, 10s));
  CHECK_EQ(second.get(), UV_ETIMEDOUT);
  CHECK_EQ(agent->stats().checks_sent, after_first);  // 一个包都没再发

  thread.RunInLoopSync([&]() { agent->Close(); });
  thread.Stop();
  thread.Join();
}
