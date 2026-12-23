// uvpp::throttle::WeightedQueue + p2p::CookieGuard 演示（v3.58）。
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <iostream>
#include <string>

#include <uvpp/uvpp.h>

using uvpp::BufferChain;
using uvpp::ByteBufferPool;
using uvpp::Endpoint;
using uvpp::MonotonicNanos;
using uvpp::throttle::Priority;
using uvpp::throttle::WeightedQueue;

int main() {
  auto pool = ByteBufferPool::Create(8);
  uvpp::throttle::WeightedQueueOptions options;
  options.weights = {4.0, 1.0, 1.0};
  options.max_queued_bytes = 1 << 20;
  options.pacing_rate_per_second = 100000.0;
  options.pacing_burst = 4096.0;
  auto created = WeightedQueue::Create(options);
  if (!created) {
    std::cerr << "WeightedQueue::Create failed: " << created.error() << "\n";
    return 1;
  }
  WeightedQueue queue = std::move(*created);
  const std::string slice(1024, 'x');
  for (int i = 0; i < 5; ++i) {
    auto buffer = pool->Acquire(2048);
    buffer->Append(slice);
    auto pushed = queue.Push(i < 4 ? Priority::kHigh : Priority::kNormal, BufferChain(buffer));
    if (!pushed) {
      std::cerr << "Push failed: " << pushed.error() << "\n";
      return 1;
    }
  }
  std::uint64_t now = MonotonicNanos();
  int popped = 0;
  BufferChain out;
  while (!queue.Empty()) {
    if (queue.TryPop(&out, now)) {
      ++popped;
      continue;
    }
    now += queue.NanosUntilNext(now);
  }
  std::cout << "popped " << popped << " weighted slices\n";

  uvpp::p2p::CookieGuardOptions guard_options;
  guard_options.secret = "example-secret";
  auto guard_created = uvpp::p2p::CookieGuard::Create(guard_options);
  if (!guard_created) {
    std::cerr << "CookieGuard::Create failed: " << guard_created.error() << "\n";
    return 1;
  }
  auto& guard = *guard_created;
  const Endpoint peer = Endpoint::LoopbackIpv4(4000);
  const std::string cookie = guard.Issue(peer);
  const bool ok = guard.Verify(peer, cookie) &&
                  guard.RequiresProbe(64, 2048);
  std::cout << (ok ? "cookie guard ok\n" : "cookie guard failed\n");
  return ok ? 0 : 1;
}
