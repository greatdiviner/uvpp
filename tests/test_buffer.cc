// Tests for ByteBuffer / ByteBufferPool - the buffers the write path borrows.
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::ByteBuffer;
using uvpp::ByteBufferPool;

bool AllZero(std::span<const char> bytes) {
  return std::all_of(bytes.begin(), bytes.end(), [](char value) { return value == 0; });
}

}  // namespace

UVPP_TEST(buffer, byte_buffer_appends_consumes_and_zero_fills) {
  ByteBuffer buffer;
  CHECK_EQ(buffer.Size(), std::size_t{0});
  CHECK_EQ(buffer.Capacity(), std::size_t{0});
  CHECK(buffer.Empty());

  buffer.Append("hello");
  buffer.Append(std::string_view(" world"));
  CHECK_EQ(std::string(buffer.View()), std::string("hello world"));
  CHECK_EQ(buffer.Size(), std::size_t{11});
  CHECK(buffer.Capacity() >= 11);

  const std::size_t capacity = buffer.Capacity();
  buffer.Consume(6);
  CHECK_EQ(std::string(buffer.View()), std::string("world"));
  CHECK_EQ(buffer.Capacity(), capacity);  // consuming never reallocates

  buffer.Consume(100);  // over-consume clamps instead of wrapping
  CHECK(buffer.Empty());

  buffer.Resize(4);
  CHECK_EQ(buffer.Size(), std::size_t{4});
  CHECK(AllZero(buffer.Bytes()));  // grown bytes are zeroed, never stale

  buffer.Clear();
  CHECK(buffer.Empty());
  CHECK_EQ(buffer.Capacity(), capacity);
}

UVPP_TEST(buffer, pool_recycles_by_size_class) {
  auto pool = ByteBufferPool::Create(2);
  CHECK(pool != nullptr);

  std::shared_ptr<ByteBuffer> first = pool->Acquire(100);
  CHECK(first != nullptr);
  CHECK_EQ(first->Capacity(), ByteBufferPool::ClassCapacity(0));  // rounded up to 1 KiB
  CHECK(first->Empty());
  first->Append("dirty");
  first.reset();  // last reference: back to the pool

  CHECK_EQ(pool->Snapshot().released, std::size_t{1});

  std::shared_ptr<ByteBuffer> second = pool->Acquire(100);
  CHECK(second != nullptr);
  CHECK_EQ(second->Capacity(), ByteBufferPool::ClassCapacity(0));
  CHECK(second->Empty());  // cleared on acquire, the pool never leaks content
  CHECK_EQ(pool->Snapshot().reused, std::size_t{1});

  // A different size class is a different bin: no reuse across classes.
  std::shared_ptr<ByteBuffer> large = pool->Acquire(3000);
  CHECK_EQ(large->Capacity(), ByteBufferPool::ClassCapacity(1));
  CHECK_EQ(pool->Snapshot().reused, std::size_t{1});
}

UVPP_TEST(buffer, pool_caps_each_bin_and_skips_oversized_buffers) {
  auto pool = ByteBufferPool::Create(1);
  // Bin 0 holds at most one buffer: the second release is dropped, not kept.
  auto one = pool->Acquire(64);
  auto two = pool->Acquire(64);
  one.reset();
  two.reset();
  CHECK_EQ(pool->Snapshot().released, std::size_t{1});
  CHECK_EQ(pool->Snapshot().dropped, std::size_t{1});

  // Bigger than every class: allocated exactly, never pooled.
  auto huge = pool->Acquire(300 * 1024);
  CHECK_EQ(huge->Capacity(), std::size_t{300 * 1024});
  const std::size_t dropped = pool->Snapshot().dropped;
  huge.reset();
  CHECK_EQ(pool->Snapshot().dropped, dropped + 1);
}

UVPP_TEST(buffer, buffers_outlive_their_pool) {
  // A loop can be torn down before the pool someone handed it: releasing into a
  // dead pool must simply free the buffer.
  std::shared_ptr<ByteBuffer> survivor;
  {
    auto pool = ByteBufferPool::Create(4);
    survivor = pool->Acquire(64);
    survivor->Append("still here");
  }
  CHECK_EQ(std::string(survivor->View()), std::string("still here"));
  survivor.reset();  // no pool left: plain delete
}
