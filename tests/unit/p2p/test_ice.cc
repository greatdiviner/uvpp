// ICE: the priority arithmetic, host/reflexive gathering, connectivity checks
// between two real agents on loopback, role conflict, nomination, consent
// freshness, and the data path on the selected pair.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <uv.h>

#include <uvpp/observability/metrics.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::Udp;
using uvpp::ice::Agent;
using uvpp::ice::AgentOptions;
using uvpp::ice::Candidate;
using uvpp::ice::CandidateType;
using uvpp::ice::Role;
using uvpp::ice::SelectedPair;

constexpr int kPending = -1;

std::shared_ptr<Agent> CreateAgent(LoopThread& thread, Role role,
                                   std::chrono::milliseconds consent = 5000ms,
                                   std::chrono::milliseconds rto = 50ms, int attempts = 3,
                                   const uvpp::metrics::CoreMetrics* metrics = nullptr) {
  std::shared_ptr<Agent> agent;
  thread.RunInLoopSync([&]() {
    AgentOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.include_loopback = true;
    options.role = role;
    options.consent_interval = consent;
    options.rto = rto;
    options.attempts = attempts;
    options.metrics = metrics;
    auto created = Agent::Create(thread.loop(), options);
    if (created) {
      agent = *created;
    }
  });
  return agent;
}

/// Gathers the agent's host candidates and returns how many were added.
std::size_t Gather(Agent& agent) {
  auto gathered = agent.GatherHostCandidates();
  return gathered ? *gathered : std::size_t{0};
}

/// Copies |from|'s host candidates onto |to| as its remote candidate list.
void ShareCandidates(Agent& from, Agent& to) {
  std::vector<Candidate> candidates = from.local_candidates();
  to.SetRemoteCandidates(std::move(candidates));
}

void StartConnect(LoopThread& thread, std::shared_ptr<Agent> agent, uvpp_test::Cell<int>* status,
                  uvpp_test::Guarded<SelectedPair>* selected = nullptr) {
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Agent> target, uvpp_test::Cell<int>* out,
                              uvpp_test::Guarded<SelectedPair>* pair_out) -> Task<void> {
      auto pair = co_await target->Connect();
      if (!pair) {
        *out = pair.error();
        co_return;
      }
      if (pair_out != nullptr) {
        const SelectedPair chosen = *pair;
        pair_out->with([&](SelectedPair& slot) { slot = chosen; });
      }
      *out = 0;
    }(std::move(agent), status, selected));
  });
}

void StartConnectCancelled(LoopThread& thread, std::shared_ptr<Agent> agent,
                           uvpp_test::Cell<int>* status, CancelToken token) {
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Agent> target, uvpp_test::Cell<int>* out,
                              CancelToken cancel) -> Task<void> {
      auto pair = co_await target->Connect(cancel);
      *out = pair ? 0 : pair.error();
    }(std::move(agent), status, token));
  });
}

bool WaitStatus(uvpp_test::Cell<int>& status, std::chrono::milliseconds timeout = 10s) {
  return uvpp_test::WaitFor([&] { return status.get() != kPending; }, timeout);
}

/// Reads a value the loop thread owns, on the loop thread.
template <class T>
T ReadOnLoop(LoopThread& thread, const std::function<T()>& read) {
  T value{};
  thread.RunInLoopSync([&]() { value = read(); });
  return value;
}

bool StartStunServer(LoopThread& thread, std::shared_ptr<uvpp::stun::Responder>* out,
                     Endpoint* bound) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    uvpp::stun::ResponderSpec spec;
    spec.primary.bind = Endpoint::LoopbackIpv4(0);
    auto listened = uvpp::stun::Responder::Listen(thread.loop(), spec);
    if (!listened) {
      return;
    }
    *out = *listened;
    *bound = (*out)->spec().primary.bind;
    ok = true;
  });
  return ok;
}

}  // namespace

UVPP_TEST(ice, priority_arithmetic_matches_rfc_8445) {
  CHECK_EQ(uvpp::ice::TypePreference(CandidateType::kHost), 126u);
  CHECK_EQ(uvpp::ice::TypePreference(CandidateType::kServerReflexive), 100u);
  CHECK_EQ(uvpp::ice::TypePreference(CandidateType::kPeerReflexive), 110u);
  CHECK_EQ(uvpp::ice::TypePreference(CandidateType::kRelay), 0u);

  // (2^24)*type + (2^8)*local + (256 - component)
  CHECK_EQ(uvpp::ice::CandidatePriority(CandidateType::kHost, 65535, 1),
           (126u << 24) | (65535u << 8) | 255u);
  CHECK_EQ(uvpp::ice::CandidatePriority(CandidateType::kRelay, 0, 1), 255u);
  CHECK_EQ(uvpp::ice::CandidatePriority(CandidateType::kHost, 0, 256), 126u << 24);
  // Out-of-range values are clamped rather than allowed to bleed into another field.
  CHECK_EQ(uvpp::ice::CandidatePriority(CandidateType::kHost, 0, 0), (126u << 24) | 255u);
  CHECK_EQ(uvpp::ice::CandidatePriority(CandidateType::kHost, 0, 300), (126u << 24) | 0u);

  // Host > peer-reflexive > server-reflexive > relay: a direct path always beats a
  // mapped one when both work.
  CHECK_TRUE(uvpp::ice::CandidatePriority(CandidateType::kHost, 0) >
             uvpp::ice::CandidatePriority(CandidateType::kPeerReflexive, 65535));
  CHECK_TRUE(uvpp::ice::CandidatePriority(CandidateType::kPeerReflexive, 0) >
             uvpp::ice::CandidatePriority(CandidateType::kServerReflexive, 65535));
  CHECK_TRUE(uvpp::ice::CandidatePriority(CandidateType::kServerReflexive, 0) >
             uvpp::ice::CandidatePriority(CandidateType::kRelay, 65535));

  // Pair priority: both agents compute the same number for the same pair.
  CHECK_EQ(uvpp::ice::PairPriority(Role::kControlling, 100, 200),
           uvpp::ice::PairPriority(Role::kControlled, 200, 100));
  CHECK_EQ(uvpp::ice::PairPriority(Role::kControlling, 200, 100),
           (100ull << 32) + (200ull << 1) + 1ull);
  CHECK_EQ(uvpp::ice::PairPriority(Role::kControlling, 100, 200),
           (100ull << 32) + (200ull << 1));
}

UVPP_TEST(ice, foundation_groups_candidates_that_share_a_check) {
  Candidate a;
  a.type = CandidateType::kServerReflexive;
  a.base = Endpoint::FromString("127.0.0.1:5000");
  a.related = a.base;
  a.address = Endpoint::FromString("203.0.113.7:5000");
  a.component = 1;

  Candidate b = a;
  b.address = Endpoint::FromString("203.0.113.8:5000");  // same base, other mapping

  CHECK_EQ(a.foundation.empty(), true);
  const std::string fa = uvpp::ice::Foundation(a);
  const std::string fb = uvpp::ice::Foundation(b);
  CHECK_EQ(fa.size(), std::size_t{8});
  CHECK_EQ(fa, fb);
  CHECK_EQ(uvpp::ice::Foundation(a), fa);  // deterministic

  Candidate other_component = a;
  other_component.component = 2;
  CHECK_TRUE(uvpp::ice::Foundation(other_component) != fa);

  Candidate other_base = a;
  other_base.base = Endpoint::FromString("127.0.0.1:5001");
  other_base.related = other_base.base;
  CHECK_TRUE(uvpp::ice::Foundation(other_base) != fa);

  Candidate host = a;
  host.type = CandidateType::kHost;
  CHECK_TRUE(uvpp::ice::Foundation(host) != fa);
}

UVPP_TEST(ice, host_gathering_matches_the_socket) {
  LoopThread thread("uvpp.ice.gather");
  CHECK_EQ(thread.Start(), 0);

  auto agent = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(agent != nullptr);

  std::vector<Candidate> local;
  Endpoint bound;
  std::size_t first = 0;
  std::size_t second = 0;
  thread.RunInLoopSync([&]() {
    first = Gather(*agent);
    second = Gather(*agent);  // idempotent: the same addresses are not added twice
    local = agent->local_candidates();
    bound = agent->local_endpoint();
  });

  // Pinned to 127.0.0.1: one address can send, so exactly one candidate.
  CHECK_EQ(first, std::size_t{1});
  CHECK_EQ(second, std::size_t{0});
  CHECK_EQ(local.size(), std::size_t{1});
  CHECK_TRUE(bound.valid());
  if (!local.empty()) {
    const Candidate& candidate = local.front();
    CHECK_EQ(static_cast<int>(candidate.type), static_cast<int>(CandidateType::kHost));
    CHECK_EQ(candidate.address.ToString(), bound.ToString());
    CHECK_EQ(candidate.address.port(), bound.port());
    CHECK_EQ(candidate.priority, uvpp::ice::CandidatePriority(CandidateType::kHost, 65535u));
    CHECK_EQ(candidate.component, 1u);
    CHECK_EQ(candidate.foundation.size(), std::size_t{8});
  }

  // Loopback is only gathered when asked for, and a wildcard socket has no pinned
  // address to filter against.
  std::shared_ptr<Agent> wildcard;
  thread.RunInLoopSync([&]() {
    AgentOptions options;
    options.bind = Endpoint::AnyIpv4(0);
    options.include_loopback = false;
    auto created = Agent::Create(thread.loop(), options);
    if (created) {
      wildcard = *created;
    }
  });
  CHECK_TRUE(wildcard != nullptr);
  std::vector<Candidate> others;
  Endpoint wildcard_bound;
  thread.RunInLoopSync([&]() {
    Gather(*wildcard);
    others = wildcard->local_candidates();
    wildcard_bound = wildcard->local_endpoint();
  });
  for (const Candidate& candidate : others) {
    CHECK_FALSE(candidate.address.ToString() ==
                Endpoint::LoopbackIpv4(wildcard_bound.port()).ToString());
  }

  thread.RunInLoopSync([&]() {
    agent->Close();
    wildcard->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, remote_candidates_are_validated) {
  LoopThread thread("uvpp.ice.validate");
  CHECK_EQ(thread.Start(), 0);

  auto agent = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(agent != nullptr);

  int invalid_address = 0;
  int foreign_family = 0;
  int wrong_component = 0;
  int accepted = 0;
  int duplicate = 0;
  int recomputed_priority = 0;
  std::size_t count = 0;
  thread.RunInLoopSync([&]() {
    Candidate empty;
    auto r1 = agent->AddRemoteCandidate(empty);
    invalid_address = r1 ? 0 : r1.error();

    Candidate v6;
    v6.address = Endpoint::LoopbackIpv6(9000);
    auto r2 = agent->AddRemoteCandidate(v6);
    foreign_family = r2 ? 0 : r2.error();

    Candidate no_component;
    no_component.address = Endpoint::FromString("127.0.0.1:9000");
    no_component.component = 0;
    auto r3 = agent->AddRemoteCandidate(no_component);
    wrong_component = r3 ? 0 : r3.error();

    Candidate ok;
    ok.address = Endpoint::FromString("127.0.0.1:9000");
    auto r4 = agent->AddRemoteCandidate(ok);
    accepted = r4 ? 0 : r4.error();

    auto r5 = agent->AddRemoteCandidate(ok);
    duplicate = r5 ? 0 : r5.error();

    if (!agent->remote_candidates().empty()) {
      recomputed_priority =
          agent->remote_candidates().front().priority != 0 ? 1 : 0;
    }
    count = agent->remote_candidates().size();
  });

  CHECK_EQ(invalid_address, UV_EINVAL);
  CHECK_EQ(foreign_family, UV_EINVAL);
  CHECK_EQ(wrong_component, UV_EINVAL);
  CHECK_EQ(accepted, 0);
  CHECK_EQ(duplicate, UV_EEXIST);
  CHECK_EQ(recomputed_priority, 1);
  CHECK_EQ(count, std::size_t{1});

  thread.RunInLoopSync([&]() {
    agent->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, connect_without_a_remote_candidate_reports_enoent) {
  LoopThread thread("uvpp.ice.enoent");
  CHECK_EQ(thread.Start(), 0);

  auto agent = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(agent != nullptr);
  uvpp_test::Cell<int> status{kPending};
  thread.RunInLoopSync([&]() {
    agent->SetRemoteCredentials("peerufrag", "peerpassword");
    Gather(*agent);
    StartConnect(thread, agent, &status);
  });
  CHECK_TRUE(WaitStatus(status));
  CHECK_EQ(status.get(), UV_ENOENT);

  thread.RunInLoopSync([&]() {
    agent->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, connect_requires_both_credentials) {
  LoopThread thread("uvpp.ice.einval");
  CHECK_EQ(thread.Start(), 0);

  auto agent = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(agent != nullptr);
  uvpp_test::Cell<int> status{kPending};
  thread.RunInLoopSync([&]() {
    Gather(*agent);
    Candidate remote;
    remote.address = Endpoint::FromString("127.0.0.1:9000");
    (void)agent->AddRemoteCandidate(remote);
    StartConnect(thread, agent, &status);
  });
  CHECK_TRUE(WaitStatus(status));
  CHECK_EQ(status.get(), UV_EINVAL);

  thread.RunInLoopSync([&]() {
    agent->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, host_pair_connects_and_carries_data) {
  LoopThread thread("uvpp.ice.pair");
  CHECK_EQ(thread.Start(), 0);

  auto controlling = CreateAgent(thread, Role::kControlling);
  auto controlled = CreateAgent(thread, Role::kControlled);
  CHECK_TRUE(controlling != nullptr);
  CHECK_TRUE(controlled != nullptr);

  Endpoint controlling_local;
  Endpoint controlled_local;
  uvpp_test::Cell<int> controlling_status{kPending};
  uvpp_test::Cell<int> controlled_status{kPending};
  uvpp_test::Guarded<SelectedPair> controlling_pair;
  uvpp_test::Guarded<SelectedPair> controlled_pair;

  thread.RunInLoopSync([&]() {
    CHECK_EQ(Gather(*controlling), std::size_t{1});
    CHECK_EQ(Gather(*controlled), std::size_t{1});
    controlling_local = controlling->local_endpoint();
    controlled_local = controlled->local_endpoint();

    controlling->SetRemoteCredentials(controlled->local_ufrag(), controlled->local_password());
    controlled->SetRemoteCredentials(controlling->local_ufrag(), controlling->local_password());
    ShareCandidates(*controlled, *controlling);
    ShareCandidates(*controlling, *controlled);

    StartConnect(thread, controlling, &controlling_status, &controlling_pair);
    StartConnect(thread, controlled, &controlled_status, &controlled_pair);
  });

  CHECK_TRUE(WaitStatus(controlling_status));
  CHECK_TRUE(WaitStatus(controlled_status));
  CHECK_EQ(controlling_status.get(), 0);
  CHECK_EQ(controlled_status.get(), 0);

  // Both sides agree on the path, and it is the socket each one actually owns.
  const SelectedPair chosen_by_controlling =
      controlling_pair.with([](const SelectedPair& pair) { return pair; });
  const SelectedPair chosen_by_controlled =
      controlled_pair.with([](const SelectedPair& pair) { return pair; });
  CHECK_EQ(chosen_by_controlling.remote.address.ToString(), controlled_local.ToString());
  CHECK_EQ(chosen_by_controlled.remote.address.ToString(), controlling_local.ToString());
  CHECK_EQ(chosen_by_controlling.local.address.ToString(), controlling_local.ToString());
  CHECK_EQ(chosen_by_controlled.local.address.ToString(), controlled_local.ToString());
  CHECK_EQ(static_cast<int>(chosen_by_controlling.role), static_cast<int>(Role::kControlling));
  CHECK_EQ(static_cast<int>(chosen_by_controlled.role), static_cast<int>(Role::kControlled));
  CHECK_TRUE(chosen_by_controlling.consented);

  // Data on the selected pair, both directions.
  uvpp_test::Cell<int> send_status{-1};
  thread.RunInLoopSync([&]() { send_status = controlling->Send("ping"); });
  CHECK_EQ(send_status.get(), 0);

  uvpp_test::Cell<int> receive_status{kPending};
  uvpp_test::Text received;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Agent* agent, uvpp_test::Cell<int>* status,
                              uvpp_test::Text* out) -> Task<void> {
      auto packet = co_await agent->Receive();
      if (!packet) {
        *status = packet.error();
        co_return;
      }
      out->assign(packet->data.data(), packet->data.size());
      *status = 0;
    }(controlled.get(), &receive_status, &received));
  });
  CHECK_TRUE(WaitStatus(receive_status));
  CHECK_EQ(receive_status.get(), 0);
  CHECK_EQ(received.str(), std::string("ping"));

  thread.RunInLoopSync([&]() {
    send_status = controlled->Send("pong");
  });
  CHECK_EQ(send_status.get(), 0);
  uvpp_test::Cell<int> back_status{kPending};
  uvpp_test::Text back;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Agent* agent, uvpp_test::Cell<int>* status,
                              uvpp_test::Text* out) -> Task<void> {
      auto packet = co_await agent->Receive();
      if (!packet) {
        *status = packet.error();
        co_return;
      }
      out->assign(packet->data.data(), packet->data.size());
      *status = 0;
    }(controlling.get(), &back_status, &back));
  });
  CHECK_TRUE(WaitStatus(back_status));
  CHECK_EQ(back_status.get(), 0);
  CHECK_EQ(back.str(), std::string("pong"));

  const uvpp::ice::Stats controlling_stats =
      ReadOnLoop<uvpp::ice::Stats>(thread, [&]() { return controlling->stats(); });
  const uvpp::ice::Stats controlled_stats =
      ReadOnLoop<uvpp::ice::Stats>(thread, [&]() { return controlled->stats(); });
  CHECK_TRUE(controlling_stats.checks_succeeded >= 1);
  CHECK_TRUE(controlled_stats.checks_received >= 1);
  CHECK_TRUE(controlled_stats.requests_answered >= 1);
  CHECK_TRUE(controlling_stats.data_sent >= 1);
  CHECK_TRUE(controlled_stats.data_received >= 1);
  CHECK_EQ(controlling_stats.rejected, std::uint64_t{0});
  CHECK_EQ(controlled_stats.rejected, std::uint64_t{0});
  CHECK_EQ(controlling_stats.malformed, std::uint64_t{0});

  thread.RunInLoopSync([&]() {
    controlling->Close();
    controlled->Close();
  });
  thread.Stop();
  thread.Join();
}

#if UVPP_HAS_METRICS
UVPP_TEST(ice, checks_update_core_metrics) {
  LoopThread thread("uvpp.ice.metrics");
  CHECK_EQ(thread.Start(), 0);
  uvpp::metrics::Registry registry;
  const auto& core = registry.core();

  auto controlling = CreateAgent(thread, Role::kControlling, 5000ms, 50ms, 3, &core);
  auto controlled = CreateAgent(thread, Role::kControlled, 5000ms, 50ms, 3, &core);
  CHECK_TRUE(controlling != nullptr && controlled != nullptr);

  uvpp_test::Cell<int> controlling_status{kPending};
  uvpp_test::Cell<int> controlled_status{kPending};
  thread.RunInLoopSync([&]() {
    CHECK_EQ(Gather(*controlling), std::size_t{1});
    CHECK_EQ(Gather(*controlled), std::size_t{1});
    controlling->SetRemoteCredentials(controlled->local_ufrag(), controlled->local_password());
    controlled->SetRemoteCredentials(controlling->local_ufrag(), controlling->local_password());
    ShareCandidates(*controlled, *controlling);
    ShareCandidates(*controlling, *controlled);
    StartConnect(thread, controlling, &controlling_status);
    StartConnect(thread, controlled, &controlled_status);
  });
  CHECK_TRUE(WaitStatus(controlling_status));
  CHECK_TRUE(WaitStatus(controlled_status));
  CHECK_EQ(controlling_status.get(), 0);
  CHECK_EQ(controlled_status.get(), 0);

  CHECK_TRUE(core.hole_punch_stun_requests->value() >= 2);
  CHECK_TRUE(core.hole_punch_pairs_succeeded->value() >= 1);
  CHECK_EQ(core.hole_punch_pairs_failed->value(), std::uint64_t{0});
  CHECK_TRUE(core.hole_punch_check_ms->count() >= 1);
  CHECK_EQ(core.hole_punch_relay_fallbacks->value(), std::uint64_t{0});

  thread.RunInLoopSync([&]() {
    controlling->Close();
    controlled->Close();
  });
  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_METRICS

UVPP_TEST(ice, wrong_password_fails_every_check) {
  LoopThread thread("uvpp.ice.badkey");
  CHECK_EQ(thread.Start(), 0);

  auto controlling = CreateAgent(thread, Role::kControlling);
  auto controlled = CreateAgent(thread, Role::kControlled);
  CHECK_TRUE(controlling != nullptr);
  CHECK_TRUE(controlled != nullptr);

  uvpp_test::Cell<int> status{kPending};
  std::uint64_t rejected = 0;
  thread.RunInLoopSync([&]() {
    Gather(*controlling);
    Gather(*controlled);
    // The username is right (so the request is not rejected on that ground) but the
    // integrity key is wrong: the answer never validates.
    controlling->SetRemoteCredentials(controlled->local_ufrag(), "not-the-password");
    controlled->SetRemoteCredentials(controlling->local_ufrag(), controlling->local_password());
    ShareCandidates(*controlled, *controlling);
    ShareCandidates(*controlling, *controlled);
    StartConnect(thread, controlling, &status);
  });

  CHECK_TRUE(WaitStatus(status, 20s));
  CHECK_EQ(status.get(), UV_ETIMEDOUT);
  rejected = ReadOnLoop<std::uint64_t>(thread, [&]() { return controlled->stats().rejected; });
  CHECK_TRUE(rejected >= 1);

  thread.RunInLoopSync([&]() {
    controlling->Close();
    controlled->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, cancelling_a_check_returns_cancelled) {
  LoopThread thread("uvpp.ice.cancel");
  CHECK_EQ(thread.Start(), 0);

  auto agent = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(agent != nullptr);

  uvpp_test::Cell<int> status{kPending};
  uvpp::CancelSource source;
  thread.RunInLoopSync([&]() {
    source = CancelSource(thread.loop());
    Gather(*agent);
    agent->SetRemoteCredentials("peerufrag", "peerpassword");
    Candidate remote;
    remote.address = Endpoint::FromString("127.0.0.1:9");  // discard port: nobody answers
    (void)agent->AddRemoteCandidate(remote);
    StartConnectCancelled(thread, agent, &status, source.Token());
  });

  std::this_thread::sleep_for(100ms);
  thread.RunInLoopSync([&]() { source.Cancel(); });

  CHECK_TRUE(WaitStatus(status));
  CHECK_EQ(status.get(), UV_ECANCELED);

  thread.RunInLoopSync([&]() {
    agent->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, role_conflict_settles_on_one_controlling_agent) {
  LoopThread thread("uvpp.ice.role");
  CHECK_EQ(thread.Start(), 0);

  // Both sides start out controlling: the tiebreaker has to break the tie.
  auto first = CreateAgent(thread, Role::kControlling);
  auto second = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(first != nullptr);
  CHECK_TRUE(second != nullptr);

  uvpp_test::Cell<int> first_status{kPending};
  uvpp_test::Cell<int> second_status{kPending};
  thread.RunInLoopSync([&]() {
    Gather(*first);
    Gather(*second);
    first->SetRemoteCredentials(second->local_ufrag(), second->local_password());
    second->SetRemoteCredentials(first->local_ufrag(), first->local_password());
    ShareCandidates(*second, *first);
    ShareCandidates(*first, *second);
    StartConnect(thread, first, &first_status);
    StartConnect(thread, second, &second_status);
  });

  CHECK_TRUE(WaitStatus(first_status, 20s));
  CHECK_TRUE(WaitStatus(second_status, 20s));
  CHECK_EQ(first_status.get(), 0);
  CHECK_EQ(second_status.get(), 0);

  const std::uint64_t conflicts =
      ReadOnLoop<std::uint64_t>(thread, [&]() {
        return first->stats().role_conflicts + second->stats().role_conflicts;
      });
  CHECK_TRUE(conflicts >= 1);
  const bool roles_differ = ReadOnLoop<bool>(thread, [&]() {
    return first->role() != second->role();
  });
  CHECK_TRUE(roles_differ);

  thread.RunInLoopSync([&]() {
    first->Close();
    second->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, reflexive_gathering_reuses_the_socket_port) {
  LoopThread thread("uvpp.ice.srflx");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::stun::Responder> responder;
  Endpoint server;
  CHECK_TRUE(StartStunServer(thread, &responder, &server));

  auto agent = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(agent != nullptr);

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<std::size_t> added{0};
  uvpp_test::Guarded<std::vector<Candidate>> candidates;
  Endpoint bound;
  thread.RunInLoopSync([&]() {
    bound = agent->local_endpoint();
    UVPP_GO(thread.loop(), [](Agent* target, Endpoint stun_server, uvpp_test::Cell<int>* out,
                              uvpp_test::Cell<std::size_t>* count,
                              uvpp_test::Guarded<std::vector<Candidate>>* list) -> Task<void> {
      auto gathered = co_await target->GatherReflexive({stun_server});
      if (!gathered) {
        *out = gathered.error();
        co_return;
      }
      *count = *gathered;
      const std::vector<Candidate> local = target->local_candidates();
      list->with([&](std::vector<Candidate>& slot) { slot = local; });
      *out = 0;
    }(agent.get(), server, &status, &added, &candidates));
  });

  CHECK_TRUE(WaitStatus(status));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(added.get(), std::size_t{1});

  // No host candidates were gathered, so this reflexive candidate stands alone and
  // it must carry the *socket's* port - that is what makes it usable for data.
  const std::vector<Candidate> local =
      candidates.with([](const std::vector<Candidate>& list) { return list; });
  CHECK_EQ(local.size(), std::size_t{1});
  if (!local.empty()) {
    const Candidate& candidate = local.front();
    CHECK_EQ(static_cast<int>(candidate.type),
             static_cast<int>(CandidateType::kServerReflexive));
    CHECK_EQ(candidate.address.port(), bound.port());
    CHECK_EQ(candidate.address.ToString(), std::string("127.0.0.1:") +
                                              std::to_string(bound.port()));
  }

  thread.RunInLoopSync([&]() {
    agent->Close();
    responder->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, peer_reflexive_candidate_is_learned_from_a_check) {
  LoopThread thread("uvpp.ice.prflx");
  CHECK_EQ(thread.Start(), 0);

  auto controlling = CreateAgent(thread, Role::kControlling);
  auto controlled = CreateAgent(thread, Role::kControlled);
  CHECK_TRUE(controlling != nullptr);
  CHECK_TRUE(controlled != nullptr);

  uvpp_test::Cell<int> status{kPending};
  Endpoint controlling_local;
  thread.RunInLoopSync([&]() {
    Gather(*controlling);
    Gather(*controlled);
    controlling_local = controlling->local_endpoint();
    controlling->SetRemoteCredentials(controlled->local_ufrag(), controlled->local_password());
    controlled->SetRemoteCredentials(controlling->local_ufrag(), controlling->local_password());
    // Only the controlling side knows a candidate; the controlled side learns one
    // from the source address of the inbound check.
    ShareCandidates(*controlled, *controlling);
    StartConnect(thread, controlling, &status);
  });

  CHECK_TRUE(WaitStatus(status, 20s));
  CHECK_EQ(status.get(), 0);

  std::size_t remote_size = 0;
  std::uint64_t learned = 0;
  bool connected = false;
  std::string selected_remote;
  thread.RunInLoopSync([&]() {
    remote_size = controlled->remote_candidates().size();
    learned = controlled->stats().peer_reflexive;
    connected = controlled->connected();
    if (controlled->selected_pair().has_value()) {
      selected_remote = controlled->selected_pair()->remote.address.ToString();
    }
  });
  CHECK_EQ(remote_size, std::size_t{1});
  CHECK_TRUE(learned >= 1);
  CHECK_TRUE(connected);
  CHECK_EQ(selected_remote, controlling_local.ToString());

  thread.RunInLoopSync([&]() {
    controlling->Close();
    controlled->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, consent_failure_disconnects_the_path) {
  LoopThread thread("uvpp.ice.consent");
  CHECK_EQ(thread.Start(), 0);

  auto controlling = CreateAgent(thread, Role::kControlling, 100ms, 30ms, 2);
  auto controlled = CreateAgent(thread, Role::kControlled, 100ms, 30ms, 2);
  CHECK_TRUE(controlling != nullptr);
  CHECK_TRUE(controlled != nullptr);

  uvpp_test::Cell<int> controlling_status{kPending};
  uvpp_test::Cell<int> controlled_status{kPending};
  thread.RunInLoopSync([&]() {
    Gather(*controlling);
    Gather(*controlled);
    controlling->SetRemoteCredentials(controlled->local_ufrag(), controlled->local_password());
    controlled->SetRemoteCredentials(controlling->local_ufrag(), controlling->local_password());
    ShareCandidates(*controlled, *controlling);
    ShareCandidates(*controlling, *controlled);
    StartConnect(thread, controlling, &controlling_status);
    StartConnect(thread, controlled, &controlled_status);
  });
  CHECK_TRUE(WaitStatus(controlling_status));
  CHECK_TRUE(WaitStatus(controlled_status));
  CHECK_EQ(controlling_status.get(), 0);
  CHECK_EQ(controlled_status.get(), 0);

  // The peer vanishes. Three silent consent checks later the path is declared dead,
  // without the caller having to poll the socket.
  thread.RunInLoopSync([&]() { controlled->Close(); });

  const bool disconnected = uvpp_test::WaitFor(
      [&]() {
        bool alive = true;
        bool still_connected = true;
        thread.RunInLoopSync([&]() {
          alive = controlling->connected();
          still_connected = controlling->selected_pair().has_value();
        });
        return !alive && !still_connected;
      },
      15s);
  CHECK_TRUE(disconnected);

  const std::uint64_t failures =
      ReadOnLoop<std::uint64_t>(thread, [&]() { return controlling->stats().consent_failures; });
  CHECK_TRUE(failures >= 1);

  thread.RunInLoopSync([&]() { controlling->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, close_wakes_a_parked_receive_with_eof) {
  LoopThread thread("uvpp.ice.close");
  CHECK_EQ(thread.Start(), 0);

  auto agent = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(agent != nullptr);

  uvpp_test::Cell<int> status{kPending};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Agent* target, uvpp_test::Cell<int>* out) -> Task<void> {
      auto packet = co_await target->Receive();
      *out = packet ? 0 : packet.error();
    }(agent.get(), &status));
    agent->Close();
  });

  CHECK_TRUE(WaitStatus(status));
  CHECK_EQ(status.get(), UV_EOF);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice, data_before_connect_is_dropped) {
  LoopThread thread("uvpp.ice.drop");
  CHECK_EQ(thread.Start(), 0);

  auto agent = CreateAgent(thread, Role::kControlling);
  CHECK_TRUE(agent != nullptr);

  Endpoint target;
  std::shared_ptr<Udp> sender;
  thread.RunInLoopSync([&]() {
    Gather(*agent);
    target = agent->local_endpoint();

    int error = 0;
    auto created = Udp::Create(thread.loop(), &error);
    if (!created) {
      return;
    }
    sender = created;
    (void)sender->Bind(Endpoint::LoopbackIpv4(0));
    (void)sender->SendTo(target, std::string_view("junk"));
  });

  const bool dropped = uvpp_test::WaitFor(
      [&]() {
        std::uint64_t drops = 0;
        thread.RunInLoopSync([&]() { drops = agent->stats().data_dropped; });
        return drops >= 1;
      },
      10s);
  CHECK_TRUE(dropped);

  std::uint64_t received = 0;
  thread.RunInLoopSync([&]() { received = agent->stats().data_received; });
  CHECK_EQ(received, std::uint64_t{0});

  thread.RunInLoopSync([&]() {
    agent->Close();
  });
  thread.Stop();
  thread.Join();
}
