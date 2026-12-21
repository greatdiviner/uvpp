// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/buffer.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace uvpp {
namespace {

constexpr std::size_t kClassCapacities[ByteBufferPool::kClassCount] = {1024, 4096, 16384, 65536, 262144};

}  // namespace

// --- Buffer -------------------------------------------------------------------

void ByteBuffer::Reserve(std::size_t capacity) {
  if (capacity <= capacity_) {
    return;
  }
  std::unique_ptr<char[]> grown(new char[capacity]);
  if (size_ != 0) {
    std::memcpy(grown.get(), data_.get(), size_);
  }
  data_ = std::move(grown);
  capacity_ = capacity;
}

void ByteBuffer::Resize(std::size_t size) {
  if (size > capacity_) {
    Reserve(size);
  }
  if (size > size_) {
    std::memset(data_.get() + size_, 0, size - size_);
  }
  size_ = size;
}

void ByteBuffer::Append(std::string_view data) {
  if (data.empty()) {
    return;
  }
  const std::size_t needed = size_ + data.size();
  if (needed > capacity_) {
    // 1.5x growth, so a buffer built by many small appends does not memcpy per
    // append. Reserve() itself stays exact: the pool relies on class capacities.
    const std::size_t grown = capacity_ + capacity_ / 2;
    Reserve(std::max(needed, grown));
  }
  std::memcpy(data_.get() + size_, data.data(), data.size());
  size_ = needed;
}

void ByteBuffer::Consume(std::size_t bytes) noexcept {
  if (bytes == 0) {
    return;
  }
  if (bytes >= size_) {
    size_ = 0;
    return;
  }
  std::memmove(data_.get(), data_.get() + bytes, size_ - bytes);
  size_ -= bytes;
}

// --- ByteBufferPool ---------------------------------------------------------------

std::size_t ByteBufferPool::ClassCapacity(std::size_t index) noexcept {
  return index < kClassCount ? kClassCapacities[index] : 0;
}

std::size_t ByteBufferPool::ClassOf(std::size_t capacity) noexcept {
  for (std::size_t i = 0; i < kClassCount; ++i) {
    if (capacity <= kClassCapacities[i]) {
      return i;
    }
  }
  return kClassCount;  // not pooled
}

std::shared_ptr<ByteBufferPool> ByteBufferPool::Create(std::size_t max_per_class) {
  return std::shared_ptr<ByteBufferPool>(new ByteBufferPool(max_per_class == 0 ? 1 : max_per_class));
}

std::shared_ptr<ByteBufferPool> ByteBufferPool::Default() {
  static std::shared_ptr<ByteBufferPool> pool = Create();
  return pool;
}

std::shared_ptr<ByteBuffer> ByteBufferPool::Acquire(std::size_t min_capacity) {
  const std::size_t index = ClassOf(min_capacity);
  std::unique_ptr<ByteBuffer> pooled;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.acquired;
    if (index < kClassCount && !free_[index].empty()) {
      pooled = std::move(free_[index].back());
      free_[index].pop_back();
      ++stats_.reused;
    }
  }
  if (pooled) {
    pooled->Clear();
  } else {
    pooled = std::make_unique<ByteBuffer>(index < kClassCount ? kClassCapacities[index] : min_capacity);
  }

  // The deleter is the release path. Holding the pool weakly means a Buffer can
  // outlive its pool (a loop torn down after the pool) without crashing: it is
  // simply deleted instead of recycled.
  std::weak_ptr<ByteBufferPool> weak = weak_from_this();
  return std::shared_ptr<ByteBuffer>(pooled.release(), [weak](ByteBuffer* buffer) {
    if (auto pool = weak.lock()) {
      pool->Release(buffer);
      return;
    }
    delete buffer;
  });
}

void ByteBufferPool::Release(ByteBuffer* buffer) noexcept {
  std::unique_ptr<ByteBuffer> owned(buffer);
  if (buffer == nullptr) {
    return;
  }
  const std::size_t index = ClassOf(buffer->Capacity());
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= kClassCount || free_[index].size() >= max_per_class_) {
      ++stats_.dropped;
      return;  // |owned| frees it
    }
    buffer->Clear();
    free_[index].push_back(std::move(owned));
    ++stats_.released;
  }
}

ByteBufferPool::Stats ByteBufferPool::Snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_;
}

void ByteBufferPool::Trim() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& bin : free_) {
    stats_.dropped += bin.size();
    bin.clear();
  }
}

}  // namespace uvpp
