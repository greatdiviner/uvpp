// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

namespace uvpp {

/// A byte buffer with a separate size and capacity: "appended to, consumed from,
/// handed to libuv, then reused".
///
/// It exists because `std::string` cannot express "16 KiB of capacity, 0 bytes of
/// content, do not zero it". Every write in a libuv server is
/// alloc-copy-free, and per-write allocation is what the buffer is here to kill:
/// acquire one from a `ByteBufferPool`, fill it, write it, drop the last reference
/// and it goes back to the pool.
///
///     auto buffer = pool->Acquire(64 * 1024);
///     buffer->Append(header);
///     buffer->Append(body);
///     co_await stream->WriteShared(buffer);   // no copy, owner kept alive
///
/// Not thread-safe: a buffer is owned by one coroutine at a time. The *pool* is.
class UVPP_API ByteBuffer {
 public:
  ByteBuffer() noexcept = default;
  explicit ByteBuffer(std::size_t capacity) { Reserve(capacity); }

  ByteBuffer(const ByteBuffer&) = delete;
  ByteBuffer& operator=(const ByteBuffer&) = delete;
  ByteBuffer(ByteBuffer&&) noexcept = default;
  ByteBuffer& operator=(ByteBuffer&&) noexcept = default;
  ~ByteBuffer() = default;

  char* Data() noexcept { return data_.get(); }
  const char* Data() const noexcept { return data_.get(); }
  std::size_t Size() const noexcept { return size_; }
  std::size_t Capacity() const noexcept { return capacity_; }
  bool Empty() const noexcept { return size_ == 0; }

  std::string_view View() const noexcept {
    return size_ == 0 ? std::string_view() : std::string_view(data_.get(), size_);
  }
  std::span<const char> Bytes() const noexcept {
    return size_ == 0 ? std::span<const char>() : std::span<const char>(data_.get(), size_);
  }
  std::span<char> MutableBytes() noexcept {
    return size_ == 0 ? std::span<char>() : std::span<char>(data_.get(), size_);
  }

  /// Grows capacity to at least |capacity|; content and size are untouched.
  void Reserve(std::size_t capacity);
  /// Sets the size, zero filling whatever it grows by (never hands out stale bytes).
  void Resize(std::size_t size);
  void Append(std::string_view data);
  /// Forgets the content but keeps the capacity - the pool's reset.
  void Clear() noexcept { size_ = 0; }
  /// Drops |bytes| from the front (memmove), for a consuming cursor.
  void Consume(std::size_t bytes) noexcept;

 private:
  std::unique_ptr<char[]> data_;
  std::size_t size_ = 0;
  std::size_t capacity_ = 0;
};

/// A pool of `ByteBuffer`s in a few size classes (1, 4, 16, 64, 256 KiB).
///
/// Acquire() returns a `shared_ptr<ByteBuffer>` whose deleter puts the buffer back:
/// the last reference is the release. That is what makes a pooled buffer safe to
/// hand to libuv - a write in flight keeps the `shared_ptr`, so neither a
/// cancelled coroutine nor a closed socket can free bytes that libuv still holds.
///
/// Thread-safe, so several loops may share one pool. A loop with its own pool
/// avoids even that mutex (`Stream::SetWritePool`).
class UVPP_API ByteBufferPool : public std::enable_shared_from_this<ByteBufferPool> {
 public:
  struct Stats {
    std::size_t acquired = 0;  ///< Acquire() calls
    std::size_t reused = 0;    ///< served from a free list
    std::size_t released = 0;  ///< returned to a free list
    std::size_t dropped = 0;   ///< deleted instead (bin full, too large, pool gone)
    std::size_t in_use_buffers = 0;  ///< buffers currently held by callers
    std::size_t in_use_bytes = 0;    ///< capacity of buffers currently held
    std::size_t peak_in_use_bytes = 0;
    std::size_t cached_bytes = 0;    ///< capacity parked in free lists
    std::size_t watermark_events = 0;  ///< times live bytes crossed high watermark
    std::size_t watermark_bytes = 0;   ///< configured high watermark (0 = disabled)
  };


  /// |max_per_class| caps how many buffers of one size class are kept; the rest
  /// are freed on release. 32 * (1+4+16+64+256) KiB is the worst case, ~10 MiB.
  static std::shared_ptr<ByteBufferPool> Create(std::size_t max_per_class = 32);

  /// The process-wide pool a stream falls back to when it was given none.
  static std::shared_ptr<ByteBufferPool> Default();

  /// A buffer with at least |min_capacity| bytes of capacity and size 0.
  std::shared_ptr<ByteBuffer> Acquire(std::size_t min_capacity);

  Stats Snapshot() const;
  /// Configure memory watermark (bytes held by live buffers). Crossing `high`
  /// increments `watermark_events` and raises `OverWatermark()`; falling back to
  /// `low` clears it so a slow oscillation does not spam alerts.
  void SetWatermark(std::size_t high_bytes, std::size_t low_bytes = 0);
  bool OverWatermark() const noexcept;
  std::size_t InUseBytes() const noexcept;
  std::size_t InUseBuffers() const noexcept;
  /// Frees every pooled buffer (keep-alive traffic dropped after a burst).
  void Trim();
  std::size_t MaxPerClass() const noexcept { return max_per_class_; }

  /// Size classes, exposed for tests and for reasoning about memory use.
  static constexpr std::size_t kClassCount = 5;
  static std::size_t ClassCapacity(std::size_t index) noexcept;

 private:
  explicit ByteBufferPool(std::size_t max_per_class) : max_per_class_(max_per_class) {}

  /// Returns |buffer| to its bin, or deletes it. Called by the shared_ptr deleter.
  void Release(ByteBuffer* buffer) noexcept;
  static std::size_t ClassOf(std::size_t capacity) noexcept;

  std::size_t max_per_class_;
  mutable std::mutex mutex_;
  std::vector<std::unique_ptr<ByteBuffer>> free_[kClassCount];
  Stats stats_;
  std::size_t watermark_high_ = 0;
  std::size_t watermark_low_ = 0;
  bool over_watermark_ = false;
};

/// A zero-copy chain view over reference-counted `ByteBuffer`s.
///
/// Segments keep the owning `shared_ptr<const ByteBuffer>` alive, so a chain can
/// safely outlive the caller that filled the buffers. `BuildIoVec()` produces the
/// scatter/gather layout for `writev`/`uv_write`; `Consume()` advances a cursor
/// without touching payload bytes; `CopyTo()`/`Flatten()` materialise only when a
/// caller truly needs contiguous memory.
class UVPP_API BufferChain {
 public:
  struct Segment {
    std::shared_ptr<const ByteBuffer> buffer;
    std::size_t offset = 0;
    std::size_t length = 0;

    std::span<const char> Bytes() const noexcept;
    std::string_view View() const noexcept;
  };

  BufferChain() = default;
  explicit BufferChain(std::shared_ptr<const ByteBuffer> buffer);

  void Append(std::shared_ptr<const ByteBuffer> buffer);
  void Append(std::shared_ptr<const ByteBuffer> buffer, std::size_t offset, std::size_t length);
  void Append(const BufferChain& other);

  bool Empty() const noexcept { return Size() == 0; }
  std::size_t Size() const noexcept { return size_; }
  std::size_t SegmentCount() const noexcept { return segments_.size(); }
  const std::vector<Segment>& Segments() const noexcept { return segments_; }

  /// Scatter/gather view for libuv (`uv_buf_t` points into live segment memory).
  std::vector<uv_buf_t> BuildIoVec() const;
  /// Contiguous views over each segment (for `WriteV`-style APIs).
  std::vector<std::string_view> Views() const;

  /// Drops |bytes| from the front; segments fully consumed are released.
  void Consume(std::size_t bytes) noexcept;
  /// Copies up to out.size() bytes into |out|, advancing the chain? No: const.
  /// Returns bytes written without consuming.
  std::size_t CopyTo(std::span<char> out) const noexcept;
  std::string Flatten() const;
  void Clear() noexcept {
    segments_.clear();
    size_ = 0;
  }

 private:
  std::vector<Segment> segments_;
  std::size_t size_ = 0;
};

}  // namespace uvpp
