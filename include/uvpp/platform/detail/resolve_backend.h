// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <memory>

#include <uvpp/platform/detail/resolve_job.h>
#include <uvpp/platform/resolve.h>

namespace uvpp {

class Loop;

namespace detail {

/// Platform glue behind uvpp::Resolver. Exactly one implementation is compiled
/// in (resolve_windows.cc / resolve_apple.cc / resolve_threadpool.cc).
class UVPP_API ResolverBackend {
 public:
  virtual ~ResolverBackend() = default;

  /// Starts the helper thread (if the platform needs one). Returns false when
  /// the backend cannot be used, in which case the Resolver falls back to the
  /// thread pool implementation.
  virtual bool Start() = 0;

  /// Queues a lookup. Thread-safe, must not block (the OS call is issued
  /// asynchronously; only the thread pool flavour actually blocks a pool
  /// thread).
  virtual void Submit(std::shared_ptr<ResolveJob> job, const ResolveOptions& options) = 0;

  /// Stops all background activity, cancels outstanding jobs and joins the
  /// helper thread. Idempotent; called from ~Resolver and from ~Loop.
  virtual void Stop() = 0;

  virtual ResolveKind kind() const noexcept = 0;
};

/// Implemented by the platform translation unit that is compiled in.
std::unique_ptr<ResolverBackend> CreateResolverBackend(Loop* loop);

/// libuv thread pool flavour: always available, used as the fallback when the
/// native backend cannot start.
std::unique_ptr<ResolverBackend> CreateThreadPoolResolverBackend(Loop* loop);

}  // namespace detail
}  // namespace uvpp
