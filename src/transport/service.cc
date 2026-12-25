// The service shell: connection tracking + graceful stop.
//
// SPDX-License-Identifier: MIT

#include "uvpp/transport/service.h"

#include <utility>

#include "uvpp/core/go.h"
#include "uvpp/core/loop.h"

namespace uvpp {
namespace {

/// Wakes every parked waiter with |code| and empties the list. Waiters that are
/// already gone (cancelled, or their frame died) are skipped.
void WakeAll(std::vector<std::shared_ptr<detail::ParkNode>>& waiters, int code) noexcept {
  auto pending = std::move(waiters);
  waiters.clear();
  for (auto& node : pending) {
    if (node->done) {
      continue;
    }
    node->Finish(code);
    node->Wake();
  }
}

}  // namespace

SessionSet::~SessionSet() = default;

bool SessionSet::Add(std::shared_ptr<Stream> session) {
  if (!session || stopping_) {
    return false;
  }
  if (loop_ == nullptr) {
    loop_ = session->loop();
  }
  sessions_.push_back(std::move(session));
  return true;
}

void SessionSet::Remove(const Stream* session) {
  for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
    if (it->get() == session) {
      sessions_.erase(it);
      break;
    }
  }
  if (sessions_.empty()) {
    WakeAll(waiters_, 0);
  }
}

std::size_t SessionSet::ShutdownAll() {
  Loop* loop = loop_ != nullptr ? loop_ : Loop::Current();
  std::size_t started = 0;
  for (auto& session : sessions_) {
    if (!session || !session->IsOpen()) {
      continue;
    }
    if (loop != nullptr) {
      // Fire and forget: a broadcast must not serialize on per-connection awaits.
      // The handler notices the EOF that this produces and returns on its own.
      (void)Spawn(loop, session->Shutdown());
    } else {
      session->Close();
    }
    ++started;
  }
  return started;
}

std::size_t SessionSet::CloseAll() noexcept {
  std::size_t closed = 0;
  for (auto& session : sessions_) {
    if (session) {
      session->Close();
      ++closed;
    }
  }
  return closed;
}

std::vector<std::shared_ptr<Stream>> SessionSet::Snapshot() const { return sessions_; }

Task<Result<void>> SessionSet::WaitEmpty(CancelToken token) {
  // A local class inside a member function has the same access as the function,
  // so the waiter can touch waiters_ without widening the public interface.
  struct Waiter {
    SessionSet* set = nullptr;
    CancelToken token;
    Loop* loop = nullptr;
    std::shared_ptr<detail::ParkNode> node;
    detail::HookRegistration hook;
    int code = 0;

    void OnLoop(Loop* injected) noexcept { loop = injected; }
    void OnToken(CancelToken injected) noexcept {
      if (!token.valid()) {
        token = std::move(injected);
      }
    }

    bool await_ready() const noexcept { return set == nullptr || set->sessions_.empty(); }

    bool await_suspend(std::coroutine_handle<> handle) {
      if (set == nullptr || set->sessions_.empty()) {
        return false;
      }
      if (token.cancelled()) {
        code = UV_ECANCELED;
        return false;
      }
      auto parked = std::make_shared<detail::ParkNode>();
      parked->waiter.Park(handle, loop);
      node = parked;
      set->waiters_.push_back(parked);
      if (token.valid()) {
        auto* target = set;
        hook = detail::HookRegistration(token.state(), [target, parked]() {
          auto& waiters = target->waiters_;
          for (auto it = waiters.begin(); it != waiters.end(); ++it) {
            if (it->get() != parked.get()) {
              continue;
            }
            waiters.erase(it);
            if (!parked->done) {
              parked->Finish(UV_ECANCELED);
              parked->Wake();
            }
            return;
          }
        });
      }
      return true;
    }

    Result<void> await_resume() const noexcept {
      const int result = node ? node->error : code;
      return result < 0 ? Result<void>(Error(result)) : Result<void>{};
    }

    ~Waiter() { hook.Reset(); }
  } waiter;
  waiter.set = this;
  waiter.token = std::move(token);

  co_return co_await waiter;
}

Task<void> SessionSet::WaitAllClosed(std::vector<std::shared_ptr<Stream>> snapshot,
                                     CancelToken token) {
  for (auto& session : snapshot) {
    if (!session) {
      continue;
    }
    (void)co_await session->WaitClosed(token);
  }
}

Task<void> Serve(std::shared_ptr<Listener> listener, SessionSet& sessions,
                 std::function<Task<void>(std::shared_ptr<Stream>)> handler, CancelToken token) {
  co_await Serve(std::move(listener), sessions, std::move(handler), static_cast<std::size_t>(-1),
                 std::move(token));
}

Task<void> Serve(std::shared_ptr<Listener> listener, SessionSet& sessions,
                 std::function<Task<void>(std::shared_ptr<Stream>)> handler,
                 std::size_t max_connections, CancelToken token) {
  if (!listener) {
    co_return;
  }
  Loop* loop = listener->loop();
  for (;;) {
    auto accepted = co_await listener->Accept(token);
    if (!accepted) {
      // UV_EOF means the listener was closed (a normal stop); anything else is a
      // real error. Either way the accept loop is over - retrying a dead listener
      // only spins.
      co_return;
    }
    std::shared_ptr<Stream> stream = *accepted;
    if (sessions.size() >= max_connections) {
      stream->Close();  // at the cap: refuse now, do not queue
      continue;
    }
    if (!sessions.Add(stream)) {
      stream->Close();  // stopping: refuse the connection instead of serving it
      continue;
    }
    if (loop == nullptr) {
      loop = stream->loop();
    }
    // The handler is wrapped so the bookkeeping happens even when the handler
    // forgets to close: Remove() first (so WaitEmpty sees the truth), then Close().
    struct Session {
      static Task<void> Run(std::shared_ptr<Stream> connection, SessionSet* set,
                            std::function<Task<void>(std::shared_ptr<Stream>)> serve) {
        if (serve) {
          co_await serve(connection);
        }
        set->Remove(connection.get());
        connection->Close();
      }
    };
    if (loop == nullptr) {
      sessions.Remove(stream.get());
      stream->Close();
      co_return;
    }
    (void)Spawn(loop, Session::Run(std::move(stream), &sessions, handler));
  }
}

Task<Result<StopReport>> GracefulStop(std::shared_ptr<Listener> listener, SessionSet& sessions,
                                      std::chrono::milliseconds grace, CancelToken token) {
  StopReport report;
  report.sessions = sessions.size();
  sessions.StopAccepting();          // no new conversations, even if an accept is in flight
  if (listener) {
    listener->Close();               // the accept loop ends with UV_EOF
  }
  if (report.sessions == 0) {
    co_return report;
  }

  sessions.ShutdownAll();            // every peer sees EOF; handlers can finish

  Loop* loop = Loop::Current();
  if (loop == nullptr && listener) {
    loop = listener->loop();
  }
  if (loop == nullptr) {
    co_return Error(UV_EINVAL);
  }

  Deadline deadline(loop, grace);
  const auto drained = co_await sessions.WaitEmpty(deadline.Token());
  if (drained) {
    co_return report;
  }

  // The grace period expired (or the caller asked us to abort waiting). Close what
  // is left and wait for the descriptors to be gone: a handler that never awaits
  // anything must not be able to hang the stop forever.
  report.forced = sessions.size();
  auto remaining = sessions.Snapshot();
  sessions.CloseAll();
  co_await SessionSet::WaitAllClosed(std::move(remaining));
  if (!deadline.expired()) {
    co_return Error(token.valid() ? UV_ECANCELED : drained.error());
  }
  co_return report;
}

}  // namespace uvpp
