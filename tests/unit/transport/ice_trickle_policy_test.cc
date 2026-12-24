// v3.69: ICE Trickle candidate callbacks/incremental remote candidates and
// SelectionPolicy ordering/relay fallback.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "../../test_framework.h"
#include "../../test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::Channel;
using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::ice::Agent;
using uvpp::ice::AgentOptions;
using uvpp::ice::Candidate;
using uvpp::ice::CandidatePair;
using uvpp::ice::CandidateType;
using uvpp::ice::PathQuality;
using uvpp::ice::Role;
using uvpp::ice::SelectedPair;
using uvpp::ice::SelectionPolicy;

constexpr int kPending = -1;

AgentOptions OptionsFor(const std::string& ufrag, const std::string& password, Role role) {
  AgentOptions options;
  options.bind = Endpoint::LoopbackIpv4(0);
  options.local_ufrag = ufrag;
  options.local_password = password;
  options.role = role;
  options.include_loopback = true;
  options.ta = 1ms;
  options.rto = 100ms;
  options.attempts = 2;
  options.consent_interval = 1000ms;
  return options;
}

std::shared_ptr<Agent> CreateAgent(LoopThread& thread, AgentOptions options) {
  std::shared_ptr<Agent> agent;
  thread.RunInLoopSync([&]() {
    auto created = Agent::Create(thread.loop(), std::move(options));
    if (created) agent = *created;
  });
  return agent;
}

void StartConnect(LoopThread& thread, std::shared_ptr<Agent> agent, uvpp_test::Cell<int>* status,
                  uvpp_test::Guarded<SelectedPair>* selected = nullptr) {
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(),
            [](std::shared_ptr<Agent> target, uvpp_test::Cell<int>* out,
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

bool WaitStatus(uvpp_test::Cell<int>& status, std::chrono::milliseconds timeout = 10s) {
  return uvpp_test::WaitFor([&] { return status.get() != kPending; }, timeout);
}

void StartConnectCancelled(LoopThread& thread, std::shared_ptr<Agent> agent,
                           uvpp_test::Cell<int>* status, CancelToken token) {
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(),
            [](std::shared_ptr<Agent> target, uvpp_test::Cell<int>* out, CancelToken cancel)
                -> Task<void> {
              auto pair = co_await target->Connect(cancel);
              *out = pair ? 0 : pair.error();
            }(std::move(agent), status, token));
  });
}

Candidate HostCandidate(const Endpoint& address) {
  Candidate candidate;
  candidate.type = CandidateType::kHost;
  candidate.address = address;
  candidate.base = address;
  candidate.component = 1;
  return candidate;
}

Candidate RelayCandidate(const Endpoint& address) {
  Candidate candidate;
  candidate.type = CandidateType::kRelay;
  candidate.address = address;
  candidate.base = address;
  candidate.component = 1;
  return candidate;
}

struct DummyRelay : uvpp::ice::RelayAllocator {
  Endpoint address = Endpoint::LoopbackIpv4(49876);
  std::shared_ptr<Channel<uvpp::ice::Packet>> inbox =
      std::make_shared<Channel<uvpp::ice::Packet>>(8);

  Task<Result<Candidate>> AllocateRelay(CancelToken) override {
    Candidate candidate;
    candidate.type = CandidateType::kRelay;
    candidate.address = address;
    candidate.base = address;
    candidate.component = 1;
    candidate.priority = uvpp::ice::CandidatePriority(CandidateType::kRelay, 0, 1);
    candidate.foundation = uvpp::ice::Foundation(candidate);
    co_return candidate;
  }

  Task<Result<uvpp::ice::Packet>> ReceiveViaRelay(CancelToken token) override {
    co_return co_await inbox->Recv(token);
  }
};

}  // namespace

UVPP_TEST(ice_policy, pair_score_and_custom_priority_foundation) {
  SelectionPolicy policy;
  const Candidate host = HostCandidate(Endpoint::LoopbackIpv4(4000));
  const Candidate srflx = Candidate{CandidateType::kServerReflexive, Endpoint::LoopbackIpv4(4001),
                                    Endpoint(), Endpoint(), 1, 0, ""};
  const Candidate relay = RelayCandidate(Endpoint::LoopbackIpv4(4002));

  CHECK_TRUE(!uvpp::ice::IsRelayPair(host, host));
  CHECK_TRUE(!uvpp::ice::IsRelayPair(host, srflx));
  CHECK_TRUE(uvpp::ice::IsRelayPair(host, relay));
  CHECK_TRUE(uvpp::ice::IsRelayPair(relay, host));

  const double host_host = uvpp::ice::PairScore(policy, host, host);
  const double host_srflx = uvpp::ice::PairScore(policy, host, srflx);
  const double host_relay = uvpp::ice::PairScore(policy, host, relay);
  CHECK_EQ(host_host, 0.0);
  CHECK_TRUE(host_srflx > host_host);
  CHECK_TRUE(host_relay > host_srflx);

  // RTT/loss hints reorder pairs once weights make them matter.
  policy.quality = [](const Candidate&, const Candidate& remote) {
    PathQuality quality;
    quality.known = true;
    if (remote.type == CandidateType::kHost) {
      quality.rtt_ms = 200.0;
    } else {
      quality.rtt_ms = 10.0;
      quality.loss_rate = 0.0;
    }
    return quality;
  };
  CHECK_TRUE(uvpp::ice::PairScore(policy, host, srflx) <
             uvpp::ice::PairScore(policy, host, host));
  PathQuality lossy;
  lossy.known = true;
  lossy.rtt_ms = 0.0;
  lossy.loss_rate = 0.05;
  policy.quality = [&](const Candidate&, const Candidate& remote) {
    if (remote.type == CandidateType::kHost) return lossy;
    return PathQuality{true, 0.0, 0.0};
  };
  CHECK_TRUE(uvpp::ice::PairScore(policy, host, host) >
             uvpp::ice::PairScore(policy, host, srflx));

  // Custom priority/foundation hooks apply to gathered locals and remote candidates.
  LoopThread thread("uvpp.ice.policy.hooks");
  CHECK_EQ(thread.Start(), 0);
  AgentOptions options = OptionsFor("hooks", "hooks-password-000000", Role::kControlling);
  options.selection.priority = [](CandidateType type, std::uint32_t, std::uint32_t) {
    return type == CandidateType::kHost ? std::uint32_t{12345} : std::uint32_t{0};
  };
  options.selection.foundation = [](const Candidate& candidate) {
    return "custom-" + std::to_string(candidate.address.port());
  };
  auto agent = CreateAgent(thread, options);
  CHECK_TRUE(agent != nullptr);
  thread.RunInLoopSync([&]() {
    CHECK_EQ(agent->GatherHostCandidates().value_or(0), std::size_t{1});
    Candidate remote = HostCandidate(Endpoint::LoopbackIpv4(5001));
    CHECK_TRUE(static_cast<bool>(agent->AddRemoteCandidate(remote)));
  });
  CHECK_EQ(agent->local_candidates().size(), 1u);
  CHECK_EQ(agent->local_candidates()[0].priority, 12345u);
  CHECK_TRUE(agent->local_candidates()[0].foundation.rfind("custom-", 0) == 0);
  CHECK_EQ(agent->remote_candidates().size(), 1u);
  CHECK_EQ(agent->remote_candidates()[0].priority, 12345u);
  CHECK_TRUE(agent->remote_candidates()[0].foundation.rfind("custom-", 0) == 0);

  thread.RunInLoopSync([&]() { agent->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice_policy, candidate_pairs_order_is_independent_of_arrival_order) {
  LoopThread thread("uvpp.ice.policy.pairs");
  CHECK_EQ(thread.Start(), 0);

  auto make_agent = [&](const char* ufrag, int arrival_order) {
    AgentOptions options = OptionsFor(ufrag, "pairs-password-000000", Role::kControlling);
    options.include_loopback = true;
    options.selection.quality = [](const Candidate&, const Candidate& remote) {
      PathQuality quality;
      quality.known = true;
      switch (remote.address.port()) {
        case 41001: quality.rtt_ms = 500.0; break;
        case 41002: quality.rtt_ms = 10.0; break;
        default: quality.rtt_ms = 1.0; break;
      }
      return quality;
    };
    auto agent = CreateAgent(thread, options);
    CHECK_TRUE(agent != nullptr);
    thread.RunInLoopSync([&]() {
      CHECK_EQ(agent->GatherHostCandidates().value_or(0), std::size_t{1});
      std::vector<Candidate> remotes = {
          HostCandidate(Endpoint::LoopbackIpv4(41001)),
          Candidate{CandidateType::kServerReflexive, Endpoint::LoopbackIpv4(41002), Endpoint(),
                    Endpoint(), 1, 0, ""},
          RelayCandidate(Endpoint::LoopbackIpv4(41003)),
      };
      if (arrival_order == 0) {
        for (const auto& remote : remotes) {
          CHECK_TRUE(static_cast<bool>(agent->AddRemoteCandidate(remote)));
        }
      } else {
        for (auto it = remotes.rbegin(); it != remotes.rend(); ++it) {
          CHECK_TRUE(static_cast<bool>(agent->AddRemoteCandidate(*it)));
        }
      }
    });
    return agent;
  };

  auto forward = make_agent("pairs-a", 0);
  auto reverse = make_agent("pairs-b", 1);
  const std::vector<CandidatePair> a = forward->candidate_pairs();
  const std::vector<CandidatePair> b = reverse->candidate_pairs();
  CHECK_EQ(a.size(), 3u);
  CHECK_EQ(b.size(), 3u);
  CHECK_EQ(a.size(), b.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    CHECK_EQ(a[i].remote.address.port(), b[i].remote.address.port());
  }
  // Default policy: direct pairs (ordered by score) precede relay fallback.
  CHECK_EQ(a[0].remote.address.port(), 41002);
  CHECK_EQ(a[1].remote.address.port(), 41001);
  CHECK_EQ(a[2].remote.address.port(), 41003);
  CHECK_TRUE(a[2].relay);
  CHECK_TRUE(!a[0].relay && !a[1].relay);

  // allow_relay=false removes relay pairs from the plan.
  AgentOptions no_relay_options =
      OptionsFor("pairs-c", "pairs-password-000000", Role::kControlling);
  no_relay_options.selection.allow_relay = false;
  auto no_relay = CreateAgent(thread, no_relay_options);
  CHECK_TRUE(no_relay != nullptr);
  thread.RunInLoopSync([&]() {
    (void)no_relay->GatherHostCandidates();
    (void)no_relay->AddRemoteCandidate(HostCandidate(Endpoint::LoopbackIpv4(41004)));
    (void)no_relay->AddRemoteCandidate(RelayCandidate(Endpoint::LoopbackIpv4(41005)));
    const auto pairs = no_relay->candidate_pairs();
    CHECK_EQ(pairs.size(), 1u);
    CHECK_TRUE(!pairs[0].relay);
    no_relay->Close();
  });

  thread.RunInLoopSync([&]() {
    forward->Close();
    reverse->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice_trickle, local_candidate_callbacks_and_end_signal) {
  LoopThread thread("uvpp.ice.trickle.callbacks");
  CHECK_EQ(thread.Start(), 0);

  uvpp_test::Guarded<std::vector<Candidate>> gathered;
  std::atomic<int> complete{0};
  AgentOptions options = OptionsFor("trickle", "trickle-password-000000", Role::kControlling);
  options.trickle = true;
  options.on_local_candidate = [&](const Candidate& candidate) {
    gathered.with([&](std::vector<Candidate>& out) { out.push_back(candidate); });
  };
  options.on_local_candidates_complete = [&]() { complete.fetch_add(1); };
  auto agent = CreateAgent(thread, options);
  CHECK_TRUE(agent != nullptr);

  thread.RunInLoopSync([&]() {
    CHECK_EQ(agent->GatherHostCandidates().value_or(0), std::size_t{1});
    agent->SignalEndOfLocalCandidates();
    agent->SignalEndOfLocalCandidates();
  });
  CHECK_EQ(gathered.with([](const std::vector<Candidate>& out) { return out.size(); }), 1u);
  CHECK_EQ(complete.load(), 1);
  CHECK_TRUE(!agent->remote_candidates_complete());

  thread.RunInLoopSync([&]() {
    agent->SetRemoteCredentials("peer", "peer-password-000000");
    CHECK_TRUE(static_cast<bool>(agent->Restart()));  // resets local-complete marker
    CHECK_TRUE(!agent->remote_candidates_complete());
    CHECK_EQ(agent->GatherHostCandidates().value_or(0), std::size_t{0});
    agent->SignalEndOfRemoteCandidates();
    agent->SignalEndOfLocalCandidates();
  });
  CHECK_TRUE(agent->remote_candidates_complete());
  CHECK_EQ(gathered.with([](const std::vector<Candidate>& out) { return out.size(); }), 2u);
  CHECK_EQ(complete.load(), 2);

  thread.RunInLoopSync([&]() { agent->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice_trickle, controlling_connect_waits_for_incremental_remote_candidates) {
  LoopThread thread("uvpp.ice.trickle.wait");
  CHECK_EQ(thread.Start(), 0);

  AgentOptions ctrl_opts = OptionsFor("ctrl", "ctrl-password-000000", Role::kControlling);
  ctrl_opts.trickle = true;
  AgentOptions peer_opts = OptionsFor("peer", "peer-password-000000", Role::kControlled);
  peer_opts.trickle = true;
  auto controlling = CreateAgent(thread, ctrl_opts);
  auto controlled = CreateAgent(thread, peer_opts);
  CHECK_TRUE(controlling != nullptr);
  CHECK_TRUE(controlled != nullptr);
  thread.RunInLoopSync([&]() {
    CHECK_EQ(controlling->GatherHostCandidates().value_or(0), std::size_t{1});
    CHECK_EQ(controlled->GatherHostCandidates().value_or(0), std::size_t{1});
    controlling->SetRemoteCredentials(controlled->local_ufrag(), controlled->local_password());
    controlled->SetRemoteCredentials(controlling->local_ufrag(), controlling->local_password());
  });

  uvpp_test::Cell<int> ctrl_status{kPending};
  uvpp_test::Cell<int> peer_status{kPending};
  uvpp_test::Guarded<SelectedPair> ctrl_pair;
  StartConnect(thread, controlled, &peer_status);
  StartConnect(thread, controlling, &ctrl_status, &ctrl_pair);
  std::this_thread::sleep_for(30ms);
  CHECK_EQ(ctrl_status.get(), kPending);

  thread.RunInLoopSync([&]() {
    const auto local = controlling->local_endpoint();
    CHECK_TRUE(local.valid());
    const auto remote = controlled->local_candidates();
    CHECK_TRUE(!remote.empty());
    CHECK_TRUE(static_cast<bool>(controlling->AddRemoteCandidate(remote.front())));
  });
  CHECK_TRUE(WaitStatus(ctrl_status));
  CHECK_EQ(ctrl_status.get(), 0);
  CHECK_TRUE(WaitStatus(peer_status));
  CHECK_EQ(peer_status.get(), 0);
  const SelectedPair chosen = ctrl_pair.with([](const SelectedPair& pair) { return pair; });
  CHECK_EQ(chosen.remote.address.port(), controlled->local_endpoint().port());

  thread.RunInLoopSync([&]() {
    controlling->Close();
    controlled->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice_trickle, new_candidate_added_while_checking_is_used) {
  LoopThread thread("uvpp.ice.trickle.inflight");
  CHECK_EQ(thread.Start(), 0);

  AgentOptions ctrl_opts = OptionsFor("ctrl2", "ctrl2-password-000000", Role::kControlling);
  ctrl_opts.trickle = true;
  ctrl_opts.rto = 100ms;
  ctrl_opts.attempts = 2;
  AgentOptions peer_opts = OptionsFor("peer2", "peer2-password-000000", Role::kControlled);
  peer_opts.trickle = true;
  auto controlling = CreateAgent(thread, ctrl_opts);
  auto controlled = CreateAgent(thread, peer_opts);
  CHECK_TRUE(controlling != nullptr);
  CHECK_TRUE(controlled != nullptr);
  thread.RunInLoopSync([&]() {
    CHECK_EQ(controlling->GatherHostCandidates().value_or(0), std::size_t{1});
    CHECK_EQ(controlled->GatherHostCandidates().value_or(0), std::size_t{1});
    controlling->SetRemoteCredentials(controlled->local_ufrag(), controlled->local_password());
    controlled->SetRemoteCredentials(controlling->local_ufrag(), controlling->local_password());
    // A slow dead pair first: Connect parks in its transaction while the real
    // candidate arrives later.
    CHECK_TRUE(static_cast<bool>(
        controlling->AddRemoteCandidate(HostCandidate(Endpoint::LoopbackIpv4(9)))));
  });

  uvpp_test::Cell<int> ctrl_status{kPending};
  uvpp_test::Cell<int> peer_status{kPending};
  uvpp_test::Guarded<SelectedPair> ctrl_pair;
  StartConnect(thread, controlled, &peer_status);
  StartConnect(thread, controlling, &ctrl_status, &ctrl_pair);
  std::this_thread::sleep_for(20ms);
  CHECK_EQ(ctrl_status.get(), kPending);
  thread.RunInLoopSync([&]() {
    CHECK_TRUE(static_cast<bool>(
        controlling->AddRemoteCandidate(controlled->local_candidates().front())));
  });

  CHECK_TRUE(WaitStatus(ctrl_status, 15s));
  CHECK_EQ(ctrl_status.get(), 0);
  CHECK_TRUE(WaitStatus(peer_status, 15s));
  CHECK_EQ(peer_status.get(), 0);
  const SelectedPair chosen = ctrl_pair.with([](const SelectedPair& pair) { return pair; });
  CHECK_EQ(chosen.remote.address.port(), controlled->local_endpoint().port());
  CHECK_TRUE(controlling->stats().checks_failed >= 1);

  thread.RunInLoopSync([&]() {
    controlling->Close();
    controlled->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice_policy, relay_policy_gives_explicit_error_and_fallback_order) {
  LoopThread thread("uvpp.ice.policy.relay");
  CHECK_EQ(thread.Start(), 0);

  // Only a usable relay candidate, the policy forbids relay: explicit error, no checks.
  DummyRelay relay;
  AgentOptions relay_only = OptionsFor("relayonly", "relayonly-password-000000",
                                       Role::kControlling);
  relay_only.include_loopback = false;
  relay_only.bind = Endpoint::LoopbackIpv4(0);
  relay_only.selection.allow_relay = false;
  auto agent = CreateAgent(thread, relay_only);
  CHECK_TRUE(agent != nullptr);
  thread.RunInLoopSync([&]() {
    agent->SetRemoteCredentials("peer", "peer-password-000000");
    CHECK_TRUE(static_cast<bool>(agent->AddRemoteCandidate(HostCandidate(Endpoint::LoopbackIpv4(9)))));
  });
  uvpp_test::Cell<int> gather{kPending};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Agent* target, DummyRelay* allocator,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto candidate = co_await target->GatherRelay(*allocator);
      *result = candidate ? 0 : candidate.error();
    }(agent.get(), &relay, &gather));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return gather.get() != kPending; }, 5s));
  CHECK_EQ(gather.get(), 0);
  CHECK_TRUE(agent->candidate_pairs().empty());

  uvpp_test::Cell<int> status{kPending};
  StartConnect(thread, agent, &status);
  CHECK_TRUE(WaitStatus(status));
  CHECK_EQ(status.get(), UV_EHOSTUNREACH);
  CHECK_EQ(agent->stats().checks_sent, std::uint64_t{0});
  thread.RunInLoopSync([&]() { agent->Close(); });

  // Host + relay local candidates: direct pair is ordered before relay fallback.
  DummyRelay relay2;
  AgentOptions both_options = OptionsFor("bothpairs", "bothpairs-password-000000",
                                         Role::kControlling);
  both_options.selection.quality = [](const Candidate&, const Candidate& remote) {
    PathQuality quality;
    quality.known = true;
    quality.rtt_ms = remote.type == CandidateType::kRelay ? 0.1 : 500.0;
    return quality;
  };
  auto both = CreateAgent(thread, both_options);
  CHECK_TRUE(both != nullptr);
  uvpp_test::Cell<int> gather2{kPending};
  thread.RunInLoopSync([&]() {
    CHECK_EQ(both->GatherHostCandidates().value_or(0), std::size_t{1});
    CHECK_TRUE(static_cast<bool>(both->AddRemoteCandidate(HostCandidate(Endpoint::LoopbackIpv4(9)))));
    UVPP_GO(thread.loop(), [](Agent* target, DummyRelay* allocator,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto candidate = co_await target->GatherRelay(*allocator);
      *result = candidate ? 0 : candidate.error();
    }(both.get(), &relay2, &gather2));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return gather2.get() != kPending; }, 5s));
  CHECK_EQ(gather2.get(), 0);
  const auto pairs = both->candidate_pairs();
  CHECK_EQ(pairs.size(), 2u);
  CHECK_TRUE(!pairs[0].relay);
  CHECK_TRUE(pairs[1].relay);
  thread.RunInLoopSync([&]() { both->Close(); });

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice_trickle, wait_finishes_with_explicit_errors_on_end_and_cancel) {
  LoopThread thread("uvpp.ice.trickle.errors");
  CHECK_EQ(thread.Start(), 0);

  // No remote candidate and the peer signals end-of-candidates -> UV_ENOENT.
  AgentOptions options = OptionsFor("wait1", "wait1-password-000000", Role::kControlling);
  options.trickle = true;
  options.rto = 30ms;
  options.attempts = 1;
  auto empty = CreateAgent(thread, options);
  CHECK_TRUE(empty != nullptr);
  thread.RunInLoopSync([&]() {
    CHECK_EQ(empty->GatherHostCandidates().value_or(0), std::size_t{1});
    empty->SetRemoteCredentials("peer", "peer-password-000000");
  });
  uvpp_test::Cell<int> status{kPending};
  StartConnect(thread, empty, &status);
  std::this_thread::sleep_for(15ms);
  CHECK_EQ(status.get(), kPending);
  thread.RunInLoopSync([&]() { empty->SignalEndOfRemoteCandidates(); });
  CHECK_TRUE(WaitStatus(status));
  CHECK_EQ(status.get(), UV_ENOENT);

  // Cancelling while parked waiting for Trickle candidates -> UV_ECANCELED.
  options.local_ufrag = "wait2";
  options.local_password = "wait2-password-000000";
  auto waiting = CreateAgent(thread, options);
  CHECK_TRUE(waiting != nullptr);
  uvpp::CancelSource source;
  thread.RunInLoopSync([&]() {
    CHECK_EQ(waiting->GatherHostCandidates().value_or(0), std::size_t{1});
    waiting->SetRemoteCredentials("peer", "peer-password-000000");
    source = uvpp::CancelSource(thread.loop());
  });
  uvpp_test::Cell<int> cancel_status{kPending};
  StartConnectCancelled(thread, waiting, &cancel_status, source.Token());
  std::this_thread::sleep_for(15ms);
  CHECK_EQ(cancel_status.get(), kPending);
  thread.RunInLoopSync([&]() { source.Cancel(UV_ECANCELED); });
  CHECK_TRUE(WaitStatus(cancel_status));
  CHECK_EQ(cancel_status.get(), UV_ECANCELED);

  // One unreachable candidate already tried, then end-of-candidates -> UV_ETIMEDOUT.
  options.local_ufrag = "wait3";
  options.local_password = "wait3-password-000000";
  auto failing = CreateAgent(thread, options);
  CHECK_TRUE(failing != nullptr);
  uvpp_test::Cell<int> fail_status{kPending};
  thread.RunInLoopSync([&]() {
    CHECK_EQ(failing->GatherHostCandidates().value_or(0), std::size_t{1});
    failing->SetRemoteCredentials("peer", "peer-password-000000");
    CHECK_TRUE(static_cast<bool>(
        failing->AddRemoteCandidate(HostCandidate(Endpoint::LoopbackIpv4(9)))));
  });
  StartConnect(thread, failing, &fail_status);
  std::this_thread::sleep_for(10ms);
  thread.RunInLoopSync([&]() { failing->SignalEndOfRemoteCandidates(); });
  CHECK_TRUE(WaitStatus(fail_status, 15s));
  CHECK_EQ(fail_status.get(), UV_ETIMEDOUT);

  thread.RunInLoopSync([&]() {
    empty->Close();
    waiting->Close();
    failing->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ice_policy, ipv6_host_pair_connects_with_trickle) {
  LoopThread thread("uvpp.ice.policy.ipv6");
  CHECK_EQ(thread.Start(), 0);

  AgentOptions ctrl_opts = OptionsFor("v6ctrl", "v6ctrl-password-000000", Role::kControlling);
  ctrl_opts.bind = Endpoint::LoopbackIpv6(0);
  ctrl_opts.trickle = true;
  AgentOptions peer_opts = OptionsFor("v6peer", "v6peer-password-000000", Role::kControlled);
  peer_opts.bind = Endpoint::LoopbackIpv6(0);
  peer_opts.trickle = true;
  auto controlling = CreateAgent(thread, ctrl_opts);
  auto controlled = CreateAgent(thread, peer_opts);
  CHECK_TRUE(controlling != nullptr);
  CHECK_TRUE(controlled != nullptr);
  thread.RunInLoopSync([&]() {
    CHECK_EQ(controlling->GatherHostCandidates().value_or(0), std::size_t{1});
    CHECK_EQ(controlled->GatherHostCandidates().value_or(0), std::size_t{1});
    controlling->SetRemoteCredentials(controlled->local_ufrag(), controlled->local_password());
    controlled->SetRemoteCredentials(controlling->local_ufrag(), controlling->local_password());
  });
  uvpp_test::Cell<int> ctrl_status{kPending};
  uvpp_test::Cell<int> peer_status{kPending};
  uvpp_test::Guarded<SelectedPair> ctrl_pair;
  StartConnect(thread, controlled, &peer_status);
  StartConnect(thread, controlling, &ctrl_status, &ctrl_pair);
  thread.RunInLoopSync([&]() {
    CHECK_TRUE(static_cast<bool>(
        controlling->AddRemoteCandidate(controlled->local_candidates().front())));
  });
  CHECK_TRUE(WaitStatus(ctrl_status));
  CHECK_EQ(ctrl_status.get(), 0);
  CHECK_TRUE(WaitStatus(peer_status));
  CHECK_EQ(peer_status.get(), 0);
  const SelectedPair chosen = ctrl_pair.with([](const SelectedPair& pair) { return pair; });
  CHECK_EQ(chosen.remote.address.family(), AF_INET6);
  CHECK_EQ(chosen.remote.address.port(), controlled->local_endpoint().port());
  CHECK_TRUE(controlling->candidate_pairs().front().remote.address.family() == AF_INET6);

  thread.RunInLoopSync([&]() {
    controlling->Close();
    controlled->Close();
  });
  thread.Stop();
  thread.Join();
}
