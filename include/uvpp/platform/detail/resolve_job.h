// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <uvpp/platform/resolve.h>

namespace uvpp {
namespace detail {

/// Shared state of one resolution.
///
/// Owned jointly by the ResolveRequest handed to the user and by the backend
/// record of the platform resolver, so a dropped request keeps running (and
/// stays safe) until the OS reports completion.
///
/// Exactly one thread "wins" the completion; Complete() and RequestCancel()
/// are the only mutating entry points and both are thread-safe.
struct UVPP_API ResolveJob : std::enable_shared_from_this<ResolveJob> {
  ResolveJob(Loop* in_loop, std::string in_host, Resolver::Callback in_callback,
             std::shared_ptr<std::atomic<std::size_t>> in_pending);

  Loop* loop;
  const std::string host;

  /// Delivers the outcome on the loop thread. The first call wins, later ones
  /// (for instance completion racing with a cancel) are ignored.
  void Complete(int in_status, std::vector<Address> in_addresses);

  /// Marks the job done without waiting for the OS, used when a backend is torn
  /// down. Equivalent to Complete(UV_ECANCELED, {}).
  void CompleteCancelled() { Complete(UV_ECANCELED, {}); }

  /// Asks the backend to abandon the query. Returns false when it is already
  /// done. |on_cancel| is cleared by the backend before it is destroyed.
  bool RequestCancel();

  /// Installs the backend hook used by RequestCancel(). Guarded by |mutex|.
  void SetCancelHook(std::function<void(ResolveJob*)> hook);

  bool IsDone() const;

  int status() const;
  std::vector<Address> addresses() const;

 private:
  mutable std::mutex mutex_;
  bool done_ = false;
  int status_ = 0;
  std::vector<Address> addresses_;
  Resolver::Callback callback_;
  std::function<void(ResolveJob*)> on_cancel_;
  std::shared_ptr<std::atomic<std::size_t>> pending_;
};

}  // namespace detail
}  // namespace uvpp
