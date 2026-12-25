// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/migration.h
/// @brief Network-change hints and connection migration / fallback coordination.
///
/// A `MigrationCoordinator` watches a `transport::PathStream`. On a Wi-Fi /
/// cellular switch hint it either keeps the old connection (business policy),
/// performs an in-place migration (an optional QUIC migration hook, or
/// `ice::Agent::Restart()`), or reconnects and swaps the `PathStream` to a new
/// stream. If every migration attempt fails the old stream is left untouched
/// and the outcome reports `fallback_to_old`; bytes already delivered through
/// the `PathStream` are never replayed.
#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/path_set.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace uvpp {

class Loop;

namespace ice {
class Agent;
}

namespace transport {

enum class NetworkKind : std::uint8_t {
  kUnknown = 0,
  kWifi = 1,
  kCellular = 2,
  kEthernet = 3,
  kOther = 4,
};
UVPP_API const char* NetworkKindName(NetworkKind kind) noexcept;

enum class MigrationTrigger : std::uint8_t {
  kNetworkSwitch = 0,
  kPrimaryDegraded = 1,
  kManual = 2,
};
UVPP_API const char* MigrationTriggerName(MigrationTrigger trigger) noexcept;

/// A hint that the underlying network changed. `generation` is filled by the
/// coordinator with a monotonically increasing sequence number.
struct MigrationHint {
  NetworkKind from = NetworkKind::kUnknown;
  NetworkKind to = NetworkKind::kUnknown;
  MigrationTrigger trigger = MigrationTrigger::kNetworkSwitch;
  std::string interface_name;
  bool roaming = false;
  std::uint64_t generation = 0;
};

enum class MigrationMode : std::uint8_t {
  kKeepOldConnection = 0,       ///< observe hints only; never migrate
  kMigrateImmediately = 1,      ///< QUIC / ICE in-place, then reconnect
};

struct MigrationOptions {
  MigrationMode mode = MigrationMode::kMigrateImmediately;
  bool reconnect_on_failure = true;
  std::chrono::milliseconds timeout{2000};
  /// Optional observer called for every hint, before any migration action.
  std::function<void(const MigrationHint&)> on_hint;
};

struct MigrationOutcome {
  bool kept_old = false;         ///< policy chose to keep the old connection
  bool migrated = false;         ///< in-place QUIC/ICE migration succeeded
  bool used_quic = false;        ///< QUIC migration hook ran successfully
  bool used_ice_restart = false; ///< ice::Agent::Restart() succeeded
  bool reconnected = false;      ///< a new stream was dialed and swapped in
  bool fallback_to_old = false;  ///< all attempts failed; old stream still active
  int status = 0;                ///< 0 on success, last error code on fallback
  MigrationTrigger trigger = MigrationTrigger::kNetworkSwitch;
};

struct MigrationStats {
  std::uint64_t hints = 0;
  std::uint64_t kept_old = 0;
  std::uint64_t migrated = 0;
  std::uint64_t reconnected = 0;
  std::uint64_t fallback_to_old = 0;
  std::uint64_t failures = 0;
};

class UVPP_API MigrationCoordinator final
    : public std::enable_shared_from_this<MigrationCoordinator> {
 public:
  /// In-place QUIC migration hook. Actual msquic connection migration (when the
  /// negotiated QUIC version supports it) is bound here by the QUIC layer.
  using QuicMigrator =
      std::function<Task<Result<void>>(const MigrationHint&, CancelToken)>;
  /// Reconnect hook: dial a fresh stream for the hint; swapped in on success.
  using ReconnectFn =
      std::function<Task<Result<std::shared_ptr<Stream>>>(const MigrationHint&, CancelToken)>;
  using MigrationCallback = std::function<void(const MigrationHint&, const MigrationOutcome&)>;

  static Result<std::shared_ptr<MigrationCoordinator>> Create(
      Loop* loop, std::shared_ptr<PathStream> stream, MigrationOptions options = {});

  MigrationCoordinator(const MigrationCoordinator&) = delete;
  MigrationCoordinator& operator=(const MigrationCoordinator&) = delete;
  ~MigrationCoordinator();

  void SetQuicMigrator(QuicMigrator migrator);
  /// Use an ICE agent's full `Restart()` as an in-place migration step.
  void SetIceAgent(std::shared_ptr<ice::Agent> agent);
  void SetReconnect(ReconnectFn reconnect);
  void SetOnMigration(MigrationCallback callback);

  /// Process one hint: keep old, migrate in place, or reconnect; always rolled
  /// back to the old stream when nothing succeeds. Cancellation propagates via
  /// the token; a timeout turns into a fallback outcome with `UV_ETIMEDOUT`.
  Task<Result<MigrationOutcome>> OnHint(MigrationHint hint, CancelToken token = {});
  Task<Result<MigrationOutcome>> OnNetworkSwitch(NetworkKind from, NetworkKind to,
                                                 std::string interface_name = {},
                                                 bool roaming = false,
                                                 CancelToken token = {});

  const MigrationStats& stats() const noexcept;
  const MigrationOptions& options() const noexcept;
  std::shared_ptr<PathStream> stream() const noexcept;
  Loop* loop() const noexcept;
  void Close();

 private:
  struct Impl;
  explicit MigrationCoordinator(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace transport
}  // namespace uvpp
