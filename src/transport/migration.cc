// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/migration.h>

#include <uvpp/p2p/ice.h>

#include <utility>

namespace uvpp {
namespace transport {

const char* NetworkKindName(NetworkKind kind) noexcept {
  switch (kind) {
    case NetworkKind::kUnknown: return "unknown";
    case NetworkKind::kWifi: return "wifi";
    case NetworkKind::kCellular: return "cellular";
    case NetworkKind::kEthernet: return "ethernet";
    case NetworkKind::kOther: return "other";
  }
  return "unknown";
}

const char* MigrationTriggerName(MigrationTrigger trigger) noexcept {
  switch (trigger) {
    case MigrationTrigger::kNetworkSwitch: return "network_switch";
    case MigrationTrigger::kPrimaryDegraded: return "primary_degraded";
    case MigrationTrigger::kManual: return "manual";
  }
  return "network_switch";
}

struct MigrationCoordinator::Impl {
  Loop* loop = nullptr;
  std::shared_ptr<PathStream> stream;
  MigrationOptions options;
  QuicMigrator quic_migrator;
  std::shared_ptr<ice::Agent> ice_agent;
  ReconnectFn reconnect;
  MigrationCallback callback;
  MigrationStats stats;
  std::uint64_t hint_generation = 0;
  bool closed = false;
};

MigrationCoordinator::MigrationCoordinator(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
MigrationCoordinator::~MigrationCoordinator() = default;

Result<std::shared_ptr<MigrationCoordinator>> MigrationCoordinator::Create(
    Loop* loop, std::shared_ptr<PathStream> stream, MigrationOptions options) {
  if (loop == nullptr || !stream) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->loop = loop;
  impl->stream = std::move(stream);
  impl->options = std::move(options);
  return std::shared_ptr<MigrationCoordinator>(
      new MigrationCoordinator(std::move(impl)));
}

void MigrationCoordinator::SetQuicMigrator(QuicMigrator migrator) {
  impl_->quic_migrator = std::move(migrator);
}

void MigrationCoordinator::SetIceAgent(std::shared_ptr<ice::Agent> agent) {
  impl_->ice_agent = std::move(agent);
}

void MigrationCoordinator::SetReconnect(ReconnectFn reconnect) {
  impl_->reconnect = std::move(reconnect);
}

void MigrationCoordinator::SetOnMigration(MigrationCallback callback) {
  impl_->callback = std::move(callback);
}

Task<Result<MigrationOutcome>> MigrationCoordinator::OnHint(MigrationHint hint,
                                                            CancelToken token) {
  if (impl_->closed) co_return Error(UV_EBADF);
  hint.generation = ++impl_->hint_generation;
  ++impl_->stats.hints;
  if (impl_->options.on_hint) {
    impl_->options.on_hint(hint);
  }

  MigrationOutcome outcome;
  outcome.trigger = hint.trigger;
  if (impl_->options.mode == MigrationMode::kKeepOldConnection) {
    outcome.kept_old = true;
    outcome.status = 0;
    ++impl_->stats.kept_old;
    if (impl_->callback) {
      impl_->callback(hint, outcome);
    }
    co_return outcome;
  }

  Deadline deadline(impl_->loop, impl_->options.timeout, token);
  const CancelToken attempt_token = deadline.Token();
  int last_error = 0;
  bool deadline_expired = false;

  if (impl_->quic_migrator && !attempt_token.cancelled()) {
    auto migrated = co_await impl_->quic_migrator(hint, attempt_token);
    if (migrated) {
      outcome.migrated = true;
      outcome.used_quic = true;
    } else {
      last_error = migrated.error();
      if (attempt_token.cancelled() && !token.cancelled()) {
        deadline_expired = true;
        last_error = UV_ETIMEDOUT;
      }
    }
  }

  if (!outcome.migrated && impl_->ice_agent && !attempt_token.cancelled() &&
      !token.cancelled()) {
    auto restarted = impl_->ice_agent->Restart();
    if (restarted) {
      outcome.migrated = true;
      outcome.used_ice_restart = true;
    } else {
      last_error = restarted.error();
    }
  }

  if (!outcome.migrated && impl_->options.reconnect_on_failure && impl_->reconnect) {
    if (token.cancelled()) {
      ++impl_->stats.failures;
      co_return Error(UV_ECANCELED);
    }
    if (attempt_token.cancelled()) {
      if (deadline_expired || !token.cancelled()) {
        last_error = UV_ETIMEDOUT;
      }
    } else {
      auto dialed = co_await impl_->reconnect(hint, attempt_token);
      if (!dialed) {
        last_error = dialed.error();
        if (attempt_token.cancelled() && !token.cancelled()) {
          last_error = UV_ETIMEDOUT;
        }
      } else if (!*dialed) {
        last_error = UV_EINVAL;
      } else {
        auto next = *dialed;
        auto switched = impl_->stream->SwitchTo(next);
        if (switched) {
          outcome.reconnected = true;
        } else {
          last_error = switched.error();
          if (next) {
            next->Close();
          }
        }
      }
    }
  }

  if (outcome.migrated || outcome.reconnected) {
    outcome.status = 0;
    if (outcome.migrated) ++impl_->stats.migrated;
    if (outcome.reconnected) ++impl_->stats.reconnected;
  } else {
    if (token.cancelled()) {
      ++impl_->stats.failures;
      co_return Error(UV_ECANCELED);
    }
    outcome.fallback_to_old = true;
    outcome.status = last_error != 0 ? last_error : UV_ENOTSUP;
    ++impl_->stats.fallback_to_old;
    ++impl_->stats.failures;
  }

  if (impl_->callback) {
    impl_->callback(hint, outcome);
  }
  co_return outcome;
}

Task<Result<MigrationOutcome>> MigrationCoordinator::OnNetworkSwitch(
    NetworkKind from, NetworkKind to, std::string interface_name, bool roaming,
    CancelToken token) {
  MigrationHint hint;
  hint.from = from;
  hint.to = to;
  hint.trigger = MigrationTrigger::kNetworkSwitch;
  hint.interface_name = std::move(interface_name);
  hint.roaming = roaming;
  co_return co_await OnHint(std::move(hint), std::move(token));
}

const MigrationStats& MigrationCoordinator::stats() const noexcept {
  return impl_->stats;
}

const MigrationOptions& MigrationCoordinator::options() const noexcept {
  return impl_->options;
}

std::shared_ptr<PathStream> MigrationCoordinator::stream() const noexcept {
  return impl_->stream;
}

Loop* MigrationCoordinator::loop() const noexcept { return impl_->loop; }

void MigrationCoordinator::Close() { impl_->closed = true; }

}  // namespace transport
}  // namespace uvpp
