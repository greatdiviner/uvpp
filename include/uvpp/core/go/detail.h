// uvpp - go: internal park/wake helpers shared by channel and sync primitives.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>

#include <algorithm>
#include <coroutine>
#include <memory>
#include <utility>
#include <vector>

namespace uvpp {

namespace detail {

/// One parked coroutine.
///
/// Unpark() does not resume inline when a loop is known: it posts, so a tight
/// send/receive ping-pong keeps a flat stack instead of recursing - the C++
/// equivalent of Go's scheduler making the receiver *runnable* instead of running
/// it on the sender's stack. The inline fallback only happens on the loop thread
/// when the queue refuses the task, so "Post said no" cannot become a lost
/// wakeup.
struct CoroWaiter {
  std::coroutine_handle<> handle{};
  Loop* loop = nullptr;
  std::chrono::steady_clock::time_point parked_at{};

  bool parked() const noexcept { return static_cast<bool>(handle); }

  void Park(std::coroutine_handle<> h, Loop* l) noexcept {
    handle = h;
    loop = l;
    parked_at = std::chrono::steady_clock::now();
  }

  void Unpark() noexcept {
    auto h = std::exchange(handle, std::coroutine_handle<>{});
    if (!h) {
      return;
    }
    if (Loop* metrics_loop = loop != nullptr ? loop : Loop::Current()) {
      metrics_loop->RecordParkWait(std::chrono::steady_clock::now() - parked_at);
    }
    if (loop != nullptr) {
      if (loop->Post([h]() { detail::ResumeCoroutine(h); })) {
        return;
      }
      if (loop->IsLoopThread()) {
        detail::ResumeCoroutine(h);
      }
      return;  // loop is shutting down: its teardown owns the frame now
    }
    detail::ResumeCoroutine(h);
  }
};

/// Shared state of one Select() wait: which case won, and who to resume.
///
/// A select case parks a normal channel node, but instead of resuming a single
/// coroutine it races to set `winner` from -1 to its case index.  The first
/// claim wins, so a channel that finds a stale select node can skip it without
/// performing its send/receive (Go's select performs exactly one ready case).
/// `woke` makes Wake() idempotent even when losing cases are cancelled later.
struct SelectState {
  Loop* loop = nullptr;
  std::coroutine_handle<> waiter{};
  std::chrono::steady_clock::time_point armed_at{};
  std::atomic<int> winner{-1};
  std::atomic<bool> woke{false};

  bool Claim(int index) noexcept {
    int expected = -1;
    return winner.compare_exchange_strong(expected, index, std::memory_order_acq_rel);
  }

  void Wake() noexcept {
    if (woke.exchange(true, std::memory_order_acq_rel)) return;
    auto handle = waiter;
    if (!handle) return;
    if (loop != nullptr) {
      if (armed_at != std::chrono::steady_clock::time_point{}) {
        loop->RecordParkWait(std::chrono::steady_clock::now() - armed_at);
        armed_at = {};
      }
      if (loop->Post([handle]() { ResumeCoroutine(handle); })) return;
      if (loop->IsLoopThread()) ResumeCoroutine(handle);
      return;
    }
    ResumeCoroutine(handle);
  }
};

/// Heap-allocated wait state of one pending primitive operation.
///
/// It is deliberately *not* a member the callbacks point at: an awaiter may be
/// moved (the promise does that whenever `co_await wg` has to fetch the awaiter
/// out of an operand) and may be destroyed while the primitive still refers to
/// it. Nodes are shared between the awaiter and the primitive, and the primitive
/// prunes the ones marked done, so neither side can dangle.
struct ParkNode {
  CoroWaiter waiter;
  int error = 0;
  bool done = false;
  /// Set only for nodes parked by Select: the shared race state and case index.
  SelectState* select_state = nullptr;
  int select_index = -1;

  bool live() const noexcept { return !done && (waiter.parked() || select_state != nullptr); }

  /// Claim this select case as the winner (always succeeds for normal nodes).
  bool TryClaim() noexcept {
    return select_state == nullptr || select_state->Claim(select_index);
  }

  void Finish(int code) noexcept {
    error = code;
    done = true;
  }

  /// Wakes the coroutine (or the selector) that owns this node; the waiter
  /// reads |error| (or its value) afterwards.
  void Wake() noexcept {
    if (select_state != nullptr) {
      select_state->Wake();
      return;
    }
    waiter.Unpark();
  }
};

/// Removes |node| from |nodes|; used by the cancellation hooks.
template <class Node>
inline bool DropNode(std::vector<std::shared_ptr<Node>>& nodes, const std::shared_ptr<Node>& node) noexcept {
  auto it = std::find(nodes.begin(), nodes.end(), node);
  if (it == nodes.end()) {
    return false;
  }
  nodes.erase(it);
  return true;
}

/// Drops every node that can no longer be woken (finished, or its frame died).
template <class Node>
inline void PruneNodes(std::vector<std::shared_ptr<Node>>& nodes) noexcept {
  nodes.erase(std::remove_if(nodes.begin(), nodes.end(),
                             [](const std::shared_ptr<Node>& node) {
                               if (!node->live()) {
                                 node->done = true;
                                 return true;
                               }
                               return false;
                             }),
              nodes.end());
}

}  // namespace detail

}  // namespace uvpp
