// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <new>

namespace uvpp::detail {

/// Size-bucketed, per-thread free lists for coroutine frames.
///
/// A coroutine frame is allocated when the coroutine starts and freed when it
/// finishes, so a server that runs one coroutine per operation pays a
/// malloc/free pair per operation - six of them on the echo read/write path.
/// In a saturated I/O loop the same handful of frame sizes recycle constantly,
/// which makes that pair pure overhead: a per-thread free list turns it into two
/// pointer swaps.
///
/// This is an allocator change only. Frame layout, alignment and lifetime are
/// untouched: every block is still a plain heap block of at least the requested
/// size, and a frame freed on a different thread simply lands in that thread's
/// list (wasteful, never unsafe).
///
/// Bounded on purpose: at most kCap blocks are cached per bucket, so a one-off
/// burst does not pin memory for the lifetime of the process.
class FramePool {
 public:
  /// Bucket granularity. 16 is what malloc already guarantees, and no promise
  /// type in this library asks for more, so blocks stay correctly aligned.
  static constexpr std::size_t kUnit = 16;
  /// Buckets cover frames up to kUnit * kBins == 2048 bytes; bigger frames go
  /// straight to the heap.
  static constexpr std::size_t kBins = 128;
  static constexpr std::size_t kCap = 128;

  static void* Allocate(std::size_t size) noexcept {
    if (size == 0 || size > kUnit * kBins) {
      return ::operator new(size == 0 ? 1 : size);
    }
    const std::size_t bin = (size + kUnit - 1) / kUnit - 1;
    Node* node = heads()[bin];
    if (node == nullptr) {
      return ::operator new((bin + 1) * kUnit);
    }
    heads()[bin] = node->next;
    --counts()[bin];
    return node;
  }

  static void Deallocate(void* p, std::size_t size) noexcept {
    if (p == nullptr) {
      return;
    }
    if (size == 0 || size > kUnit * kBins) {
      ::operator delete(p);
      return;
    }
    const std::size_t bin = (size + kUnit - 1) / kUnit - 1;
    if (counts()[bin] >= kCap) {
      ::operator delete(p);
      return;
    }
    Node* node = static_cast<Node*>(p);
    node->next = heads()[bin];
    heads()[bin] = node;
    ++counts()[bin];
  }

  /// Blocks this thread currently caches (diagnostics only).
  static std::size_t Cached() noexcept {
    std::size_t total = 0;
    for (std::size_t i = 0; i < kBins; ++i) {
      total += counts()[i];
    }
    return total;
  }

 private:
  struct Node {
    Node* next;
  };

  static Node** heads() noexcept {
    static thread_local Node* h[kBins] = {};
    return h;
  }
  static unsigned* counts() noexcept {
    static thread_local unsigned c[kBins] = {};
    return c;
  }
};

/// Standard allocator that draws from the pool above. Used where a shared object
/// is created per operation (the cancellation state and its hooks): the control
/// block and the object land in one pooled block instead of one malloc each.
template <class T>
struct FrameAllocator {
  using value_type = T;

  FrameAllocator() noexcept = default;
  template <class U>
  FrameAllocator(const FrameAllocator<U>&) noexcept {}

  T* allocate(std::size_t n) {
    return static_cast<T*>(FramePool::Allocate(n * sizeof(T)));
  }
  void deallocate(T* p, std::size_t n) noexcept {
    FramePool::Deallocate(p, n * sizeof(T));
  }

  template <class U>
  bool operator==(const FrameAllocator<U>&) const noexcept { return true; }
  template <class U>
  bool operator!=(const FrameAllocator<U>&) const noexcept { return false; }
};

}  // namespace uvpp::detail
