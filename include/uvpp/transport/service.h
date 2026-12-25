// The service shell: an accept loop that tracks its connections, and a stop that
// is actually graceful - stop accepting, let the peers see EOF, wait, then close.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

namespace uvpp {

/// The live connections of one accepting loop.
///
/// A server needs three things that a bare accept loop does not give: a count of
/// what is currently being served, a way to tell every peer "no more data" *
/// before* closing, and a way to know when the last handler finished. This is
/// that bookkeeping, and nothing else - it does not own a loop, a listener or a
/// scheduling policy.
///
/// Not thread safe: `Add`/`Remove` and the stop helpers are loop-thread only.
class UVPP_API SessionSet {
 public:
  SessionSet() noexcept = default;
  ~SessionSet();

  SessionSet(const SessionSet&) = delete;
  SessionSet& operator=(const SessionSet&) = delete;

  /// Starts tracking |session|. Returns false once stopping started: the caller is
  /// expected to close it (a server that stopped accepting must not start a new
  /// conversation).
  bool Add(std::shared_ptr<Stream> session);

  /// Stops tracking |session| (compared by pointer). Wakes WaitEmpty() when the
  /// last one leaves.
  void Remove(const Stream* session);

  std::size_t size() const noexcept { return sessions_.size(); }
  bool empty() const noexcept { return sessions_.empty(); }

  /// Refuses further Add() calls. Idempotent.
  void StopAccepting() noexcept { stopping_ = true; }
  bool stopping() const noexcept { return stopping_; }

  /// Half-closes every tracked connection: the peer sees EOF, this side can still
  /// read what it was already sent. Returns how many Shutdown() calls were issued.
  ///
  /// The shutdowns are spawned, not awaited: a grace period is about giving the
  /// handlers time to finish, and making the caller wait per connection would
  /// serialize a broadcast.
  std::size_t ShutdownAll();

  /// Hard-closes every tracked connection. Returns how many were closed.
  std::size_t CloseAll() noexcept;

  /// Waits until no session is tracked. `UV_ECANCELED` when |token| fires first.
  Task<Result<void>> WaitEmpty(CancelToken token = {});

  /// A snapshot of what is tracked right now (handy for logs and for closing).
  std::vector<std::shared_ptr<Stream>> Snapshot() const;

  /// Waits until the close callback of every session in |snapshot| has run, so the
  /// loop owns no descriptors from them any more.
  static Task<void> WaitAllClosed(std::vector<std::shared_ptr<Stream>> snapshot,
                                  CancelToken token = {});

 private:
  std::vector<std::shared_ptr<Stream>> sessions_;
  std::vector<std::shared_ptr<detail::ParkNode>> waiters_;
  Loop* loop_ = nullptr;
  bool stopping_ = false;
};

/// What a stop actually achieved.
struct StopReport {
  std::size_t sessions = 0;  ///< sessions that were live when the stop started
  std::size_t forced = 0;    ///< sessions the grace period ran out on

  bool graceful() const noexcept { return forced == 0; }
};

/// The accept loop.
///
/// Each accepted connection is added to |sessions|, handed to |handler|, and
/// removed again when the handler returns (the stream is closed at that point if
/// the handler left it open). The loop ends when the listener reports `UV_EOF`
/// (closed) or any other accept error; it never spins on a dead listener.
///
/// `Serve` is a coroutine: run it with `UVPP_GO(loop, Serve(...))` or `Spawn`.
Task<void> Serve(std::shared_ptr<Listener> listener, SessionSet& sessions,
                 std::function<Task<void>(std::shared_ptr<Stream>)> handler,
                 CancelToken token = {});

/// Same, with a ceiling on concurrent sessions: a connection accepted while
/// `sessions.size() >= max_connections` is closed at once instead of queued (a
/// cap that queues is not a cap). `StreamServer` passes its policy through here.
Task<void> Serve(std::shared_ptr<Listener> listener, SessionSet& sessions,
                 std::function<Task<void>(std::shared_ptr<Stream>)> handler,
                 std::size_t max_connections, CancelToken token = {});

/// Graceful stop: the Go `http.Server.Shutdown` shape.
///
///     sessions.StopAccepting();          // Add() refuses new connections
///     listener->Close();                 // accept loop ends with UV_EOF
///     sessions.ShutdownAll();            // every peer sees EOF; handlers wrap up
///     co_await sessions.WaitEmpty(grace) // 等到最后一个 handler 返回
///     sessions.CloseAll();               // 超时的那部分强制关闭
///
/// Returns `forced > 0` (and `graceful() == false`) when the grace period expired
/// and connections had to be closed underneath their handlers. Once the forced
/// closes complete, this returns even if a handler is still unwinding - a handler
/// that never awaits anything would otherwise hang the stop forever.
Task<Result<StopReport>> GracefulStop(std::shared_ptr<Listener> listener, SessionSet& sessions,
                                      std::chrono::milliseconds grace, CancelToken token = {});

}  // namespace uvpp
