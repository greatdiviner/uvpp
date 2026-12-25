// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/buffer.h>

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
  std::size_t capacity = 0;
  const bool from_free_list = pooled != nullptr;
  if (pooled) {
    pooled->Clear();
    capacity = pooled->Capacity();
  } else {
    capacity = index < kClassCount ? kClassCapacities[index] : min_capacity;
    pooled = std::make_unique<ByteBuffer>(capacity);
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (from_free_list) {
      stats_.cached_bytes = stats_.cached_bytes > capacity ? stats_.cached_bytes - capacity : 0;
    }
    stats_.in_use_buffers++;
    stats_.in_use_bytes += capacity;
    if (stats_.in_use_bytes > stats_.peak_in_use_bytes) {
      stats_.peak_in_use_bytes = stats_.in_use_bytes;
    }
    if (watermark_high_ != 0 && !over_watermark_ && stats_.in_use_bytes >= watermark_high_) {
      over_watermark_ = true;
      ++stats_.watermark_events;
    }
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
  const std::size_t capacity = buffer->Capacity();
  const std::size_t index = ClassOf(capacity);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stats_.in_use_buffers > 0) {
      --stats_.in_use_buffers;
    }
    stats_.in_use_bytes = stats_.in_use_bytes > capacity ? stats_.in_use_bytes - capacity : 0;
    if (over_watermark_ && stats_.in_use_bytes <= watermark_low_) {
      over_watermark_ = false;
    }
    if (index >= kClassCount || free_[index].size() >= max_per_class_) {
      ++stats_.dropped;
      return;  // |owned| frees it
    }
    buffer->Clear();
    stats_.cached_bytes += capacity;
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
    for (const auto& buffer : bin) {
      stats_.cached_bytes = stats_.cached_bytes > buffer->Capacity()
                                ? stats_.cached_bytes - buffer->Capacity()
                                : 0;
    }
    stats_.dropped += bin.size();
    bin.clear();
  }
}

void ByteBufferPool::SetWatermark(std::size_t high_bytes, std::size_t low_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  watermark_high_ = high_bytes;
  watermark_low_ = low_bytes > high_bytes ? high_bytes : low_bytes;
  stats_.watermark_bytes = high_bytes;
  if (watermark_high_ == 0) {
    over_watermark_ = false;
    return;
  }
  over_watermark_ = stats_.in_use_bytes >= watermark_high_;
  if (over_watermark_) {
    ++stats_.watermark_events;
  }
}

bool ByteBufferPool::OverWatermark() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return over_watermark_;
}

std::size_t ByteBufferPool::InUseBytes() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_.in_use_bytes;
}

std::size_t ByteBufferPool::InUseBuffers() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return stats_.in_use_buffers;
}

// --- BufferChain -------------------------------------------------------------

std::span<const char> BufferChain::Segment::Bytes() const noexcept {
  if (buffer == nullptr || length == 0) {
    return {};
  }
  const auto bytes = buffer->Bytes();
  if (offset >= bytes.size()) {
    return {};
  }
  return bytes.subspan(offset, std::min(length, bytes.size() - offset));
}

std::string_view BufferChain::Segment::View() const noexcept {
  const auto bytes = Bytes();
  return bytes.empty() ? std::string_view() : std::string_view(bytes.data(), bytes.size());
}

BufferChain::BufferChain(std::shared_ptr<const ByteBuffer> buffer) {
  Append(std::move(buffer));
}

void BufferChain::Append(std::shared_ptr<const ByteBuffer> buffer) {
  if (buffer == nullptr) {
    return;
  }
  const std::size_t size = buffer->Size();
  Append(std::move(buffer), 0, size);
}

void BufferChain::Append(std::shared_ptr<const ByteBuffer> buffer, std::size_t offset,
                         std::size_t length) {
  if (buffer == nullptr) {
    return;
  }
  const std::size_t available = buffer->Size();
  if (offset >= available) {
    return;
  }
  const std::size_t take = std::min(length, available - offset);
  if (take == 0) {
    return;
  }
  segments_.push_back(Segment{std::move(buffer), offset, take});
  size_ += take;
}

void BufferChain::Append(const BufferChain& other) {
  for (const auto& segment : other.segments_) {
    segments_.push_back(segment);
  }
  size_ += other.size_;
}

std::vector<uv_buf_t> BufferChain::BuildIoVec() const {
  std::vector<uv_buf_t> iov;
  iov.reserve(segments_.size());
  for (const auto& segment : segments_) {
    const auto bytes = segment.Bytes();
    if (bytes.empty()) {
      continue;
    }
    iov.push_back(uv_buf_init(const_cast<char*>(bytes.data()),
                              static_cast<unsigned int>(bytes.size())));
  }
  return iov;
}

std::vector<std::string_view> BufferChain::Views() const {
  std::vector<std::string_view> views;
  views.reserve(segments_.size());
  for (const auto& segment : segments_) {
    const auto view = segment.View();
    if (!view.empty()) {
      views.push_back(view);
    }
  }
  return views;
}

void BufferChain::Consume(std::size_t bytes) noexcept {
  while (bytes > 0 && !segments_.empty()) {
    Segment& front = segments_.front();
    if (bytes < front.length) {
      front.offset += bytes;
      front.length -= bytes;
      size_ -= bytes;
      return;
    }
    bytes -= front.length;
    size_ = size_ > front.length ? size_ - front.length : 0;
    segments_.erase(segments_.begin());
  }
}

std::size_t BufferChain::CopyTo(std::span<char> out) const noexcept {
  std::size_t copied = 0;
  for (const auto& segment : segments_) {
    if (copied >= out.size()) {
      break;
    }
    const auto bytes = segment.Bytes();
    const std::size_t take = std::min(bytes.size(), out.size() - copied);
    if (take != 0) {
      std::memcpy(out.data() + copied, bytes.data(), take);
      copied += take;
    }
  }
  return copied;
}

std::string BufferChain::Flatten() const {
  std::string out;
  out.resize(size_);
  (void)CopyTo(std::span<char>(out.data(), out.size()));
  return out;
}

}  // namespace uvpp
