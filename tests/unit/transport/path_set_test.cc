// v3.70: PathSet multi-path evaluation/selection, PathStream transparent switch
// and MigrationCoordinator hints/fallback.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/mock_stream.h>
#include <uvpp/uvpp.h>

#include "../../test_framework.h"
#include "../../test_support.h"

#if defined(UVPP_HAS_TRANSPORT_MULTIPATH) && UVPP_HAS_TRANSPORT_MULTIPATH

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Task;
using uvpp::transport::MigrationCoordinator;
using uvpp::transport::MigrationHint;
using uvpp::transport::MigrationMode;
using uvpp::transport::MigrationOptions;
using uvpp::transport::MigrationOutcome;
using uvpp::transport::MigrationStats;
using uvpp::transport::NetworkKind;
using uvpp::transport::PathCandidate;
using uvpp::transport::PathHealth;
using uvpp::transport::PathId;
using uvpp::transport::PathMetrics;
using uvpp::transport::PathSelection;
using uvpp::transport::PathSet;
using uvpp::transport::PathSetOptions;
using uvpp::transport::PathSnapshot;
using uvpp::transport::PathStream;
using uvpp::transport::SwitchReason;
using uvpp::transport::SwitchReasonName;

constexpr int kPending = -1;

struct ProbeContext {
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};
};

Task<Result<PathMetrics>> FakeProbe(const PathCandidate& candidate,
                                    std::shared_ptr<ProbeContext> context,
                                    CancelToken token) {
  const int now = context->in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
  int observed = context->max_in_flight.load(std::memory_order_acquire);
  while (now > observed &&
         !context->max_in_flight.compare_exchange_weak(observed, now)) {
  }
  auto slept = co_await uvpp::SleepFor(20ms, token);
  context->in_flight.fetch_sub(1, std::memory_order_acq_rel);

  PathMetrics metrics;
  if (candidate.name == "slow") {
    metrics.reachable = true;
    metrics.rtt_ms = 60.0;
    metrics.loss_rate = 0.0;
    metrics.bandwidth_mbps = 10.0;
  } else if (candidate.name == "fast") {
    metrics.reachable = true;
    metrics.rtt_ms = 10.0;
    metrics.loss_rate = 0.0;
    metrics.bandwidth_mbps = 50.0;
  } else if (candidate.name == "dead") {
    metrics.reachable = false;
    metrics.status = UV_ETIMEDOUT;
  } else {
    metrics.reachable = true;
    metrics.rtt_ms = 30.0;
  }
  (void)slept;
  co_return metrics;
}

Task<void> RunEvaluate(std::shared_ptr<PathSet> set, uvpp_test::Cell<int>* status,
                       uvpp_test::Guarded<PathSelection>* out) {
  auto result = co_await set->Evaluate();
  if (!result) {
    *status = result.error();
    co_return;
  }
  out->with([&](PathSelection& slot) { slot = *result; });
  *status = 0;
}

Task<void> WriteOnce(std::shared_ptr<PathStream> stream, std::string data,
                     uvpp_test::Cell<int>* status) {
  auto result = co_await stream->Write(data);
  *status = result ? 0 : result.error();
}

Task<void> ReadOnce(std::shared_ptr<uvpp::Stream> stream, uvpp_test::Cell<int>* status,
                    uvpp_test::Text* text) {
  auto result = co_await stream->Read();
  if (!result) {
    *status = result.error();
    co_return;
  }
  text->append(result->data(), result->size());
  *status = 0;
}

Task<void> RunMigration(std::shared_ptr<MigrationCoordinator> coordinator,
                        NetworkKind from, NetworkKind to, uvpp_test::Cell<int>* status,
                        uvpp_test::Guarded<MigrationOutcome>* out) {
  auto result = co_await coordinator->OnNetworkSwitch(from, to);
  if (!result) {
    *status = result.error();
    co_return;
  }
  out->with([&](MigrationOutcome& slot) { slot = *result; });
  *status = 0;
}

std::shared_ptr<PathStream> CreatePathStream(LoopThread& thread,
                                             MockStream::Pair* initial,
                                             MockStream::Pair* next = nullptr) {
  std::shared_ptr<PathStream> stream;
  thread.RunInLoopSync([&]() {
    *initial = MockStream::CreatePair(thread.loop());
    if (next != nullptr) {
      *next = MockStream::CreatePair(thread.loop());
    }
    auto created = PathStream::Create(thread.loop(), initial->client);
    if (created) stream = *created;
  });
  return stream;
}

Task<Result<void>> QuicSuccess(std::atomic<int>* calls, CancelToken token) {
  co_await uvpp::SleepFor(5ms, token);
  calls->fetch_add(1, std::memory_order_acq_rel);
  if (token.cancelled()) co_return uvpp::Error(UV_ECANCELED);
  co_return Result<void>{};
}

Task<Result<void>> QuicFailure(std::atomic<int>* calls, CancelToken token) {
  co_await uvpp::SleepFor(5ms, token);
  calls->fetch_add(1, std::memory_order_acq_rel);
  co_return uvpp::Error(UV_EIO);
}

Task<Result<void>> QuicSlow(CancelToken token) {
  co_await uvpp::SleepFor(300ms, token);
  if (token.cancelled()) co_return uvpp::Error(UV_ECANCELED);
  co_return Result<void>{};
}

Task<Result<std::shared_ptr<uvpp::Stream>>> ReconnectStream(
    std::shared_ptr<uvpp::Stream> next, std::atomic<int>* calls, bool succeed,
    CancelToken token) {
  co_await uvpp::SleepFor(1ms, token);
  calls->fetch_add(1, std::memory_order_acq_rel);
  if (!succeed) co_return uvpp::Error(UV_ECONNREFUSED);
  co_return std::shared_ptr<uvpp::Stream>(next);
}

}  // namespace

UVPP_TEST(transport_path_set, evaluate_parallel_selects_primary_and_backups) {
  LoopThread thread("uvpp.pathset.eval");
  CHECK_EQ(thread.Start(), 0);
  auto context = std::make_shared<ProbeContext>();
  std::shared_ptr<PathSet> set;
  std::atomic<int> switch_events{0};

  thread.RunInLoopSync([&]() {
    PathSetOptions options;
    options.max_consecutive_failures = 1;
    auto ctx = context;
    options.probe = [ctx](const PathCandidate& candidate, CancelToken token) {
      return FakeProbe(candidate, ctx, token);
    };
    options.on_switch = [&switch_events](const uvpp::transport::PathSwitchEvent&) {
      switch_events.fetch_add(1, std::memory_order_acq_rel);
    };
    auto created = PathSet::Create(thread.loop(), std::move(options));
    CHECK_TRUE(created.has_value());
    if (!created) return;
    set = *created;
    PathCandidate slow;
    slow.id = 1;
    slow.name = "slow";
    slow.endpoint = Endpoint::LoopbackIpv4(10001);
    slow.cost = 5.0;
    PathCandidate fast;
    fast.id = 2;
    fast.name = "fast";
    fast.endpoint = Endpoint::LoopbackIpv4(10002);
    fast.cost = 1.0;
    PathCandidate dead;
    dead.id = 3;
    dead.name = "dead";
    dead.endpoint = Endpoint::LoopbackIpv4(10003);
    CHECK_EQ(set->AddPath(slow).value_or(0), 1u);
    CHECK_EQ(set->AddPath(fast).value_or(0), 2u);
    CHECK_EQ(set->AddPath(dead).value_or(0), 3u);
    CHECK_EQ(set->AddPath(slow).error(), UV_EEXIST);
  });
  CHECK_TRUE(set != nullptr);

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Guarded<PathSelection> selection;
  UVPP_GO(thread.loop(), RunEvaluate(set, &status, &selection));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 5s));
  CHECK_EQ(status.get(), 0);

  PathSelection chosen;
  selection.with([&](const PathSelection& slot) { chosen = slot; });
  CHECK_EQ(chosen.primary, 2u);
  CHECK_TRUE(!chosen.switched);
  CHECK_TRUE(chosen.reason == SwitchReason::kInitial);
  CHECK_EQ(chosen.backups.size(), 1u);
  if (!chosen.backups.empty()) CHECK_EQ(chosen.backups[0], 1u);
  CHECK_TRUE(context->max_in_flight.load() >= 2);
  CHECK_TRUE(switch_events.load() == 1);

  PathSnapshot snapshots[4];
  thread.RunInLoopSync([&]() {
    auto all = set->snapshot();
    for (std::size_t i = 0; i < all.size() && i < 3; ++i) {
      snapshots[i] = all[i];
    }
    CHECK_TRUE(set->Get(2).value().health == PathHealth::kHealthy);
    CHECK_TRUE(set->Get(3).value().health == PathHealth::kFailed);
    CHECK_TRUE(set->Get(99).error() == UV_ENOENT);
  });
  CHECK_TRUE(snapshots[0].health == PathHealth::kHealthy);
  CHECK_TRUE(snapshots[2].health == PathHealth::kFailed);
  CHECK_TRUE(snapshots[1].score < snapshots[0].score);
  CHECK_EQ(PathSet::Create(nullptr).error(), UV_EINVAL);
  auto stats = set->stats();
  CHECK_EQ(stats.evaluations, 1u);
  CHECK_EQ(stats.probes, 3u);
  CHECK_EQ(stats.probe_failures, 1u);
  CHECK_EQ(std::string(SwitchReasonName(SwitchReason::kDegraded)), "degraded");
}

UVPP_TEST(transport_path_set, report_degrades_switches_and_respects_auto_switch) {
  LoopThread thread("uvpp.pathset.report");
  CHECK_EQ(thread.Start(), 0);
  auto context = std::make_shared<ProbeContext>();
  std::shared_ptr<PathSet> set;
  std::shared_ptr<PathSet> fixed;
  std::vector<uvpp::transport::PathSwitchEvent> events;

  auto make_options = [&]() {
    PathSetOptions options;
    options.max_consecutive_failures = 1;
    auto ctx = context;
    options.probe = [ctx](const PathCandidate& candidate, CancelToken token) {
      return FakeProbe(candidate, ctx, token);
    };
    return options;
  };

  thread.RunInLoopSync([&]() {
    auto options = make_options();
    options.on_switch = [&events](const uvpp::transport::PathSwitchEvent& event) {
      events.push_back(event);
    };
    auto created = PathSet::Create(thread.loop(), std::move(options));
    CHECK_TRUE(created.has_value());
    if (!created) return;
    set = *created;
    PathCandidate a;
    a.id = 10;
    a.name = "slow";
    a.endpoint = Endpoint::LoopbackIpv4(11001);
    PathCandidate b;
    b.id = 20;
    b.name = "fast";
    b.endpoint = Endpoint::LoopbackIpv4(11002);
    CHECK_EQ(set->AddPath(a).value_or(0), 10u);
    CHECK_EQ(set->AddPath(b).value_or(0), 20u);

    auto fixed_options = make_options();
    fixed_options.auto_switch = false;
    auto created_fixed = PathSet::Create(thread.loop(), std::move(fixed_options));
    CHECK_TRUE(created_fixed.has_value());
    if (!created_fixed) return;
    fixed = *created_fixed;
    CHECK_EQ(fixed->AddPath(a).value_or(0), 10u);
    CHECK_EQ(fixed->AddPath(b).value_or(0), 20u);
  });

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Guarded<PathSelection> selection;
  UVPP_GO(thread.loop(), RunEvaluate(set, &status, &selection));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 5s));
  CHECK_EQ(status.get(), 0);
  selection.with([&](const PathSelection& slot) { CHECK_EQ(slot.primary, 20u); });

  // Make the current primary degraded (reachable but RTT over budget).
  PathMetrics degraded;
  degraded.reachable = true;
  degraded.rtt_ms = 900.0;
  degraded.loss_rate = 0.05;
  uvpp_test::Guarded<PathSelection> after_report;
  uvpp_test::Cell<int> report_status{kPending};
  thread.RunInLoopSync([&]() {
    auto reported = set->Report(20, degraded);
    if (!reported) {
      report_status = reported.error();
    } else {
      after_report.with([&](PathSelection& slot) { slot = *reported; });
      report_status = 0;
    }
    auto missing = set->Report(999, degraded);
    CHECK_EQ(missing.error(), UV_ENOENT);
  });
  CHECK_EQ(report_status.get(), 0);
  after_report.with([&](const PathSelection& slot) {
    CHECK_EQ(slot.previous, 20u);
    CHECK_EQ(slot.primary, 10u);
    CHECK_TRUE(slot.switched);
    CHECK_TRUE(slot.reason == SwitchReason::kDegraded);
  });
  CHECK_EQ(events.size(), 2u);
  if (events.size() >= 2) {
    CHECK_EQ(events.back().previous, 20u);
    CHECK_EQ(events.back().primary, 10u);
  }
  CHECK_EQ(set->stats().switches, 1u);

  // auto_switch=false keeps a still-viable primary even when a backup scores
  // better, but still fails over when the primary becomes unreachable.
  uvpp_test::Cell<int> fixed_status{kPending};
  UVPP_GO(thread.loop(), RunEvaluate(fixed, &fixed_status, &selection));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return fixed_status.get() != kPending; }, 5s));
  CHECK_EQ(fixed_status.get(), 0);
  selection.with([&](const PathSelection& slot) { CHECK_EQ(slot.primary, 20u); });

  PathMetrics fast_degraded;
  fast_degraded.reachable = true;
  fast_degraded.rtt_ms = 900.0;
  uvpp_test::Guarded<PathSelection> kept;
  thread.RunInLoopSync([&]() {
    auto preserved = fixed->Report(20, fast_degraded);
    CHECK_TRUE(preserved.has_value());
    if (preserved) kept.with([&](PathSelection& slot) { slot = *preserved; });
  });
  kept.with([&](const PathSelection& slot) {
    CHECK_EQ(slot.primary, 20u);
    CHECK_TRUE(!slot.switched);
  });

  PathMetrics unreachable;
  unreachable.reachable = false;
  unreachable.status = UV_EHOSTUNREACH;
  thread.RunInLoopSync([&]() {
    auto failed_over = fixed->Report(20, unreachable);
    CHECK_TRUE(failed_over.has_value());
    if (failed_over) kept.with([&](PathSelection& slot) { slot = *failed_over; });
  });
  kept.with([&](const PathSelection& slot) {
    CHECK_EQ(slot.previous, 20u);
    CHECK_EQ(slot.primary, 10u);
    CHECK_TRUE(slot.switched);
    CHECK_TRUE(slot.reason == SwitchReason::kFailed);
  });
}

UVPP_TEST(transport_path_stream, switch_retries_parked_read_without_duplicate_data) {
  LoopThread thread("uvpp.pathstream.switch");
  CHECK_EQ(thread.Start(), 0);
  MockStream::Pair first;
  MockStream::Pair second;
  auto stream = CreatePathStream(thread, &first, &second);
  CHECK_TRUE(stream != nullptr);

  uvpp_test::Cell<int> write_status{kPending};
  UVPP_GO(thread.loop(), WriteOnce(stream, "abc", &write_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return write_status.get() != kPending; }, 5s));
  CHECK_EQ(write_status.get(), 0);

  uvpp_test::Cell<int> first_read{kPending};
  uvpp_test::Text first_text;
  UVPP_GO(thread.loop(), ReadOnce(first.server, &first_read, &first_text));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return first_read.get() != kPending; }, 5s));
  CHECK_EQ(first_read.get(), 0);
  CHECK_EQ(first_text.str(), std::string("abc"));

  // Park a PathStream.Read on the old path.
  uvpp_test::Cell<int> parked{kPending};
  uvpp_test::Text switched_text;
  UVPP_GO(thread.loop(), ReadOnce(stream, &parked, &switched_text));
  std::this_thread::sleep_for(20ms);

  uvpp_test::Cell<int> switch_status{kPending};
  thread.RunInLoopSync([&]() {
    auto switched = stream->SwitchTo(second.client);
    switch_status = switched ? 0 : switched.error();
  });
  CHECK_EQ(switch_status.get(), 0);
  CHECK_TRUE(!first.client->IsOpen());
  CHECK_TRUE(stream->generation() >= 2);

  // The retried read completes on the new path only; old bytes are never replayed.
  thread.RunInLoopSync([&]() {
    first.client->Feed("stale");
    second.client->Feed("new");
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return parked.get() != kPending; }, 5s));
  CHECK_EQ(parked.get(), 0);
  CHECK_EQ(switched_text.str(), std::string("new"));
  CHECK_EQ(second.client->ReadableSize(), 0u);

  // A subsequent write/read uses the new stream exclusively.
  uvpp_test::Cell<int> second_write{kPending};
  UVPP_GO(thread.loop(), WriteOnce(stream, "xyz", &second_write));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return second_write.get() != kPending; }, 5s));
  CHECK_EQ(second_write.get(), 0);
  CHECK_EQ(second.server->ReadableSize(), 3u);
  CHECK_EQ(first.server->ReadableSize(), 0u);

  uvpp_test::Cell<int> next_read{kPending};
  uvpp_test::Text next_text;
  thread.RunInLoopSync([&]() { second.client->Feed("next"); });
  UVPP_GO(thread.loop(), ReadOnce(stream, &next_read, &next_text));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return next_read.get() != kPending; }, 5s));
  CHECK_EQ(next_read.get(), 0);
  CHECK_EQ(next_text.str(), std::string("next"));

  thread.RunInLoopSync([&]() { stream->Close(); });
  CHECK_TRUE(!stream->IsOpen());
}

UVPP_TEST(transport_migration, keep_old_and_quic_migration_paths) {
  LoopThread thread("uvpp.migration.quic");
  CHECK_EQ(thread.Start(), 0);
  MockStream::Pair initial;
  auto stream = CreatePathStream(thread, &initial);
  CHECK_TRUE(stream != nullptr);

  std::shared_ptr<MigrationCoordinator> keep;
  std::atomic<int> hints{0};
  thread.RunInLoopSync([&]() {
    MigrationOptions options;
    options.mode = MigrationMode::kKeepOldConnection;
    options.on_hint = [&hints](const MigrationHint&) {
      hints.fetch_add(1, std::memory_order_acq_rel);
    };
    auto created = MigrationCoordinator::Create(thread.loop(), stream, std::move(options));
    CHECK_TRUE(created.has_value());
    if (created) keep = *created;
  });
  CHECK_TRUE(keep != nullptr);

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Guarded<MigrationOutcome> outcome;
  UVPP_GO(thread.loop(), RunMigration(keep, NetworkKind::kWifi, NetworkKind::kCellular,
                                      &status, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 5s));
  CHECK_EQ(status.get(), 0);
  outcome.with([&](const MigrationOutcome& value) {
    CHECK_TRUE(value.kept_old);
    CHECK_TRUE(!value.migrated);
    CHECK_EQ(value.status, 0);
  });
  CHECK_EQ(hints.load(), 1);
  CHECK_EQ(keep->stats().hints, 1u);
  CHECK_EQ(keep->stats().kept_old, 1u);
  CHECK_TRUE(stream->current() == initial.client);

  std::shared_ptr<MigrationCoordinator> migrate;
  std::atomic<int> quic_calls{0};
  thread.RunInLoopSync([&]() {
    auto created = MigrationCoordinator::Create(thread.loop(), stream);
    CHECK_TRUE(created.has_value());
    if (!created) return;
    migrate = *created;
    migrate->SetQuicMigrator([&quic_calls](const MigrationHint&, CancelToken token) {
      return QuicSuccess(&quic_calls, token);
    });
  });
  CHECK_TRUE(migrate != nullptr);
  status = kPending;
  UVPP_GO(thread.loop(), RunMigration(migrate, NetworkKind::kWifi, NetworkKind::kCellular,
                                      &status, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 5s));
  CHECK_EQ(status.get(), 0);
  outcome.with([&](const MigrationOutcome& value) {
    CHECK_TRUE(value.migrated);
    CHECK_TRUE(value.used_quic);
    CHECK_TRUE(!value.fallback_to_old);
    CHECK_EQ(value.status, 0);
  });
  CHECK_EQ(quic_calls.load(), 1);
  CHECK_EQ(migrate->stats().migrated, 1u);
  CHECK_TRUE(stream->current() == initial.client);
}

UVPP_TEST(transport_migration, ice_restart_used_when_quic_hook_absent) {
  LoopThread thread("uvpp.migration.ice");
  CHECK_EQ(thread.Start(), 0);
  MockStream::Pair initial;
  auto stream = CreatePathStream(thread, &initial);
  CHECK_TRUE(stream != nullptr);

  uvpp::ice::AgentOptions agent_options;
  agent_options.bind = Endpoint::LoopbackIpv4(0);
  agent_options.remote_ufrag = "peer";
  agent_options.remote_password = "peerpassword";
  agent_options.include_loopback = true;

  std::shared_ptr<MigrationCoordinator> coordinator;
  thread.RunInLoopSync([&]() {
    auto agent = uvpp::ice::Agent::Create(thread.loop(), agent_options);
    CHECK_TRUE(agent.has_value());
    if (!agent) return;
    auto created = MigrationCoordinator::Create(thread.loop(), stream);
    CHECK_TRUE(created.has_value());
    if (!created) return;
    coordinator = *created;
    coordinator->SetIceAgent(*agent);
  });
  CHECK_TRUE(coordinator != nullptr);

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Guarded<MigrationOutcome> outcome;
  UVPP_GO(thread.loop(), RunMigration(coordinator, NetworkKind::kCellular,
                                      NetworkKind::kWifi, &status, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 5s));
  CHECK_EQ(status.get(), 0);
  outcome.with([&](const MigrationOutcome& value) {
    CHECK_TRUE(value.migrated);
    CHECK_TRUE(value.used_ice_restart);
    CHECK_TRUE(!value.used_quic);
    CHECK_EQ(value.status, 0);
  });
  CHECK_EQ(coordinator->stats().migrated, 1u);
}

UVPP_TEST(transport_migration, failure_falls_back_to_intact_old_stream) {
  LoopThread thread("uvpp.migration.fallback");
  CHECK_EQ(thread.Start(), 0);
  MockStream::Pair initial;
  auto stream = CreatePathStream(thread, &initial);
  CHECK_TRUE(stream != nullptr);

  std::shared_ptr<MigrationCoordinator> coordinator;
  std::atomic<int> quic_calls{0};
  std::atomic<int> reconnect_calls{0};
  thread.RunInLoopSync([&]() {
    auto created = MigrationCoordinator::Create(thread.loop(), stream);
    CHECK_TRUE(created.has_value());
    if (!created) return;
    coordinator = *created;
    coordinator->SetQuicMigrator([&quic_calls](const MigrationHint&, CancelToken token) {
      return QuicFailure(&quic_calls, token);
    });
    coordinator->SetReconnect([&reconnect_calls](const MigrationHint&, CancelToken token) {
      return ReconnectStream(nullptr, &reconnect_calls, false, token);
    });
  });
  CHECK_TRUE(coordinator != nullptr);

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Guarded<MigrationOutcome> outcome;
  UVPP_GO(thread.loop(), RunMigration(coordinator, NetworkKind::kWifi,
                                      NetworkKind::kCellular, &status, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 5s));
  CHECK_EQ(status.get(), 0);
  outcome.with([&](const MigrationOutcome& value) {
    CHECK_TRUE(!value.migrated);
    CHECK_TRUE(!value.reconnected);
    CHECK_TRUE(value.fallback_to_old);
    CHECK_EQ(value.status, UV_ECONNREFUSED);
  });
  CHECK_EQ(quic_calls.load(), 1);
  CHECK_EQ(reconnect_calls.load(), 1);
  CHECK_EQ(coordinator->stats().fallback_to_old, 1u);
  CHECK_EQ(coordinator->stats().failures, 1u);
  CHECK_TRUE(stream->current() == initial.client);
  CHECK_TRUE(initial.client->IsOpen());

  // The old path still carries data after the failed migration.
  uvpp_test::Cell<int> read_status{kPending};
  uvpp_test::Text text;
  thread.RunInLoopSync([&]() { initial.client->Feed("old"); });
  UVPP_GO(thread.loop(), ReadOnce(stream, &read_status, &text));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return read_status.get() != kPending; }, 5s));
  CHECK_EQ(read_status.get(), 0);
  CHECK_EQ(text.str(), std::string("old"));
}

UVPP_TEST(transport_migration, reconnect_swaps_stream_and_timeout_falls_back) {
  LoopThread thread("uvpp.migration.reconnect");
  CHECK_EQ(thread.Start(), 0);
  MockStream::Pair initial;
  MockStream::Pair replacement;
  auto stream = CreatePathStream(thread, &initial, &replacement);
  CHECK_TRUE(stream != nullptr);

  std::atomic<int> quic_calls{0};
  std::atomic<int> reconnect_calls{0};
  std::shared_ptr<MigrationCoordinator> coordinator;
  thread.RunInLoopSync([&]() {
    auto created = MigrationCoordinator::Create(thread.loop(), stream);
    CHECK_TRUE(created.has_value());
    if (!created) return;
    coordinator = *created;
    coordinator->SetQuicMigrator([&quic_calls](const MigrationHint&, CancelToken token) {
      return QuicFailure(&quic_calls, token);
    });
    coordinator->SetReconnect(
        [&reconnect_calls, replacement = replacement.client](const MigrationHint&,
                                                           CancelToken token) mutable {
          return ReconnectStream(replacement, &reconnect_calls, true, token);
        });
  });
  CHECK_TRUE(coordinator != nullptr);

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Guarded<MigrationOutcome> outcome;
  UVPP_GO(thread.loop(), RunMigration(coordinator, NetworkKind::kWifi,
                                      NetworkKind::kCellular, &status, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 5s));
  CHECK_EQ(status.get(), 0);
  outcome.with([&](const MigrationOutcome& value) {
    CHECK_TRUE(!value.migrated);
    CHECK_TRUE(value.reconnected);
    CHECK_TRUE(!value.fallback_to_old);
    CHECK_EQ(value.status, 0);
  });
  CHECK_EQ(reconnect_calls.load(), 1);
  CHECK_EQ(coordinator->stats().reconnected, 1u);
  CHECK_TRUE(stream->current() == replacement.client);
  CHECK_TRUE(!initial.client->IsOpen());

  uvpp_test::Cell<int> write_status{kPending};
  UVPP_GO(thread.loop(), WriteOnce(stream, "new", &write_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return write_status.get() != kPending; }, 5s));
  CHECK_EQ(write_status.get(), 0);
  CHECK_EQ(replacement.server->ReadableSize(), 3u);

  // A slowly migrating path times out and falls back to the current stream.
  std::shared_ptr<MigrationCoordinator> slow;
  thread.RunInLoopSync([&]() {
    MigrationOptions options;
    options.timeout = 30ms;
    auto created = MigrationCoordinator::Create(thread.loop(), stream, std::move(options));
    CHECK_TRUE(created.has_value());
    if (!created) return;
    slow = *created;
    slow->SetQuicMigrator([](const MigrationHint&, CancelToken token) {
      return QuicSlow(token);
    });
  });
  CHECK_TRUE(slow != nullptr);
  status = kPending;
  UVPP_GO(thread.loop(), RunMigration(slow, NetworkKind::kWifi, NetworkKind::kCellular,
                                      &status, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 5s));
  CHECK_EQ(status.get(), 0);
  outcome.with([&](const MigrationOutcome& value) {
    CHECK_TRUE(value.fallback_to_old);
    CHECK_EQ(value.status, UV_ETIMEDOUT);
  });
  CHECK_TRUE(stream->current() == replacement.client);
  CHECK_EQ(slow->stats().fallback_to_old, 1u);
}

#endif  // UVPP_HAS_TRANSPORT_MULTIPATH
