// Graceful shutdown the Go way: `signal.Notify(ch, SIGINT)` becomes
// `co_await NextSignal(sig)`, and a Deadline bounds the wait. Everything is
// sequential code, and every error is a value.
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <memory>

#include <uvpp/uvpp.h>

#include <csignal>

using namespace std::chrono_literals;

namespace {

using uvpp::Loop;
using uvpp::Result;
using uvpp::Signal;
using uvpp::Task;

/// A worker that would normally run forever (a server loop, a poll loop, ...).
Task<Result<void>> Worker(int* ticks) {
  for (;;) {
    // The cancellation point reports UV_ECANCELED after JoinHandle::Cancel();
    // ignoring it would make the loop run forever, which is exactly what a
    // shutdown path must not do.
    const auto slept = co_await uvpp::SleepFor(100ms);
    if (!slept) {
      co_return uvpp::Error(slept.error());
    }
    ++*ticks;
  }
}

/// Waits for the signal, then stops the worker. The worker observes the cancel
/// through its own token, so no flag and no shared state is needed.
Task<void> Supervisor(std::shared_ptr<Signal> sig, uvpp::JoinHandle worker, uvpp::Deadline& deadline) {
  // An armed watcher keeps the loop alive, so RunUntilIdle() would never return
  // without this: closing it here is part of the shutdown, not a detail.
  UVPP_DEFER(sig->Close());

  const auto delivered = co_await uvpp::NextSignal(sig.get(), deadline.Token());
  if (delivered) {
    std::printf("signal %d received\n", *delivered);
  } else if (delivered.error() == UV_ECANCELED) {
    std::printf("no signal before the deadline, giving up\n");
  } else {
    std::printf("signal wait failed: %s\n", uvpp::StrError(delivered.error()).c_str());
  }

  worker.Cancel();      // cooperative: the worker's SleepFor returns UV_ECANCELED
  co_await worker;      // join: the frame is gone once this returns
  co_return;
}

}  // namespace

int main() {
  int error = 0;
  auto loop = Loop::Create(&error);
  if (!loop) {
    std::printf("loop: %s\n", uvpp::StrError(error).c_str());
    return 1;
  }

#if defined(_WIN32)
  const int signum = SIGBREAK;  // libuv's Windows backend: SIGINT or SIGBREAK
#else
  const int signum = SIGINT;
#endif

  // No callback: deliveries go to the parked coroutine instead.
  auto sig = Signal::Create(loop.get(), signum, Signal::Callback{}, false, &error);
  if (!sig) {
    std::printf("signal: %s\n", uvpp::StrError(error).c_str());
    return 1;
  }

  // In production the deadline would be left out, so the wait is unbounded.
  uvpp::Deadline deadline(loop.get(), 5s);

  int ticks = 0;
  uvpp::JoinHandle worker = uvpp::Spawn(loop.get(), Worker(&ticks));
  UVPP_GO(loop.get(), Supervisor(sig, std::move(worker), deadline));

  std::printf("waiting for a signal, Ctrl-C to stop (5 s deadline)\n");
  loop->RunUntilIdle();

  std::printf("stopped after %d ticks\n", ticks);
  return 0;
}
