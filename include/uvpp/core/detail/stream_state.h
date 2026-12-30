// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include <uvpp/core/buffer.h>
#include <uvpp/core/cancel.h>

namespace uvpp {

struct HandleCore;

namespace detail {

/// Smallest buffer handed to uv_read_start(); libuv treats a zero sized buffer
/// as an error.
constexpr std::size_t kMinStreamReadBuffer = 1024;
constexpr std::size_t kDefaultStreamReadBuffer = 16 * 1024;

/// Everything a uv_stream_t needs that is not the libuv handle itself.
///
/// Tcp and Pipe are the same handle kind to libuv (uv_stream_t), so they share
/// the read path (alloc/read callbacks over one reusable buffer), the write path
/// (heap allocated uv_write_t requests), the write-queue watermark and the
/// connect path (uv_connect_t).
/// Only creation, bind/listen and the connect syscall differ, and those stay in
/// the concrete class. The point of the split is that there is exactly one
/// implementation of the read/write state machine, so a fix lands in both.
/// The one reader a stream can have, owned by the stream itself.
///
/// A chunk used to cost a `shared_ptr<IoSlot<std::string>>` plus a
/// `std::function` that captured it - and a lambda capturing a `shared_ptr` is not
/// trivially copyable, so that function allocated too. This slot lives in
/// StreamState: the same object OnRead already dereferences on every callback, so
/// the callback can capture a plain pointer (trivially copyable, stays inside
/// std::function's inline buffer) and the slot costs nothing per chunk. The stream
/// owns it, which is the same lifetime the read buffer already relies on.
///
/// One reader at a time is the documented contract of ReadFrom(); a second
/// concurrent reader would replace the callback, exactly as before.
struct ReadSlot : Op {
  /// Chunks already read out of the kernel, in arrival order. Every chunk libuv
  /// hands over must be kept: the bytes live in the read buffer, which libuv
  /// reuses on the next allocation, so a chunk that is "declined" is gone for
  /// good. A single-slot design that refused an arriving chunk whenever one was
  /// already pending lost every other chunk on a slow reader - and the reader
  /// then waited forever for bytes that had already been thrown away.
  std::vector<std::string> chunks;
  /// `chunks[0, head)` has been taken; kept so taking the front costs no erase.
  std::size_t head = 0;

  /// Queue depth at which the read is stopped. This is the whole backpressure
  /// mechanism: the slot stops pulling from the kernel, the kernel's receive
  /// buffer fills, and TCP advertises a smaller window. It is also what lets the
  /// read stay registered between `ReadFrom` calls - with a reader that keeps
  /// up, the queue goes 0 -> 1 -> 0 and the read is never stopped, so a
  /// keep-alive loop pays no `epoll_ctl` per request.
  static constexpr std::size_t kDefaultDepth = 4;
  std::size_t depth = kDefaultDepth;

  int status = 0;
  bool aborted = false;

  /// The read callback is registered with libuv right now. See `depth`.
  bool listening = false;

  /// Raw libuv handle, so the read callback can stop reading without touching
  /// the `Stream` wrapper: closing a handle runs
  /// `StreamFailReadWaiters() -> callback`, which can happen after the coroutine
  /// frame (and the wrapper it owns) is gone.
  uv_stream_t* uv_stream = nullptr;

  /// When set, an arriving chunk is appended here instead of becoming a
  /// `std::string` of its own. This is what `ReadInto()` uses: the bytes go from
  /// libuv's buffer straight into the caller's buffer, so a read costs one copy
  /// instead of a malloc plus two copies. Only honoured while nothing is queued,
  /// so arrival order is never reordered; the awaited coroutine clears it before
  /// anyone else can see it.
  std::string* sink = nullptr;

  /// `Stream::ReadBorrowed`: the chunk is recorded as a view into libuv's read
  /// buffer instead of being copied. Only honoured when nothing is queued, and
  /// the view is valid until the handle reads again - the caller has to consume
  /// it before it next suspends.
  std::string_view borrowed;
  bool borrow = false;

  std::size_t queued() const noexcept { return chunks.size() - head; }
  bool HasCachedChunk() const noexcept { return queued() != 0 || status != 0; }
  [[deprecated("use HasCachedChunk")]] bool has_cached_chunk() const noexcept { return HasCachedChunk(); }

  /// Arms the slot for the next chunk: the previous read is finished with.
  /// Queued chunks are deliberately kept - they belong to the caller, not to
  /// this arm.
  void Rearm(std::coroutine_handle<> awaiting) noexcept {
    completed = false;
    aborted = false;
    status = 0;
    Arm(awaiting);
  }

  std::string TakeFront() noexcept {
    std::string out = std::move(chunks[head]);
    chunks[head].clear();
    ++head;
    if (head == chunks.size()) {
      chunks.clear();
      head = 0;
    } else if (head >= 32 && head * 2 >= chunks.size()) {
      chunks.erase(chunks.begin(), chunks.begin() + static_cast<std::ptrdiff_t>(head));
      head = 0;
    }
    return out;
  }

  void ClearQueued() noexcept {
    chunks.clear();
    head = 0;
  }

  /// A read that never started (ReadStart rejected it): complete it so the
  /// awaiter observes |rc| instead of suspending.
  void Fail(int rc) noexcept {
    handle = {};
    status = rc;
    completed = true;
  }

  /// Cancellation: the coroutine has to observe UV_ECANCELED.
  void Cancel() noexcept {
    aborted = true;
    Complete();
  }
};

struct UVPP_API StreamState {
  std::function<void(int, std::string_view)> read_callback;
  /// The parked reader, if the caller took the allocating-free path (see ReadSlot).
  ReadSlot read_slot;
  std::vector<char> read_buffer;
  std::size_t read_buffer_size = kDefaultStreamReadBuffer;

  uv_connect_t connect_request{};
  std::function<void(int)> connect_callback;

  /// Where coalesced writes get their bytes. Null means `ByteBufferPool::Default()`.
  std::shared_ptr<ByteBufferPool> write_pool;

  /// Coroutines parked in `Drain()`: "wake me when the write queue is <= low".
  /// Guarded by HandleCore::mutex, like the rest of the cross-thread state.
  struct DrainWaiter {
    std::size_t low = 0;
    std::shared_ptr<Op> slot;
  };
  std::vector<DrainWaiter> write_drains;
};

// --- reading -----------------------------------------------------------------

/// Starts reading. |on_read| runs on the loop thread; the data view points into
/// the stream's reusable buffer and is only valid during the call.
int StreamReadStart(HandleCore* core, uv_stream_t* stream,
                    std::function<void(int, std::string_view)> on_read);
void StreamReadStop(HandleCore* core, uv_stream_t* stream);

/// Size of the per-stream read buffer; clamped to at least 1 KiB.
void StreamSetReadBufferSize(HandleCore* core, std::size_t bytes);

// --- writing -----------------------------------------------------------------

/// Copies |data| into a request and queues it (one segment through StreamWriteV).
int StreamWrite(HandleCore* core, uv_stream_t* stream, std::string_view data,
                std::function<void(int)> done);

/// Queues |count| segments as *one* write: they are coalesced into a single
/// pooled buffer and handed to `uv_write` in one call, so a header + body pair
/// costs one request and one writev(), not two of each.
int StreamWriteV(HandleCore* core, const std::string_view* parts, std::size_t count,
                 std::function<void(int)> done);

/// Queues one write of bytes the caller owns. `uv_write` does not copy, so
/// |owner| is kept alive by the request until libuv finished - that is what makes
/// a zero-copy write safe against cancellation and handle teardown.
/// |slice| must be a view into |owner| (empty means "the whole buffer").
int StreamWriteShared(HandleCore* core, std::shared_ptr<const ByteBuffer> owner, std::string_view slice,
                      std::function<void(int)> done);

/// uv_stream_get_write_queue_size(): bytes queued but not accepted by the kernel.
std::size_t StreamWriteQueueSize(HandleCore* core);

/// Parks |slot| until the write queue is at most |low| bytes. Returns 0 when that
/// is already true (nothing parked), 1 when parked, a negative code otherwise.
int StreamAwaitDrain(HandleCore* core, std::size_t low, const std::shared_ptr<Op>& slot);

/// Removes a parked drain slot (cancellation, or an awaiter that went away).
void StreamRemoveDrain(HandleCore* core, const Op* slot);

/// Sets the pool coalesced writes acquire from (null restores the default).
void StreamSetWritePool(HandleCore* core, std::shared_ptr<ByteBufferPool> pool);

/// Fails every parked drain waiter: the handle is closing and the queue will
/// never fall on its own. Called from the stream cores' OnClosed().
void StreamFailDrainWaiters(HandleCore* core) noexcept;

/// Fails a parked read with UV_EOF: libuv stops reading when the handle closes
/// but never calls the read callback, so without this a coroutine parked in
/// `Read()` would hang until the loop itself stopped. Called from OnClosed().
void StreamFailReadWaiters(HandleCore* core) noexcept;
/// Hands |data| to the kernel if it has room right now, without queueing.
int StreamTryWrite(HandleCore* core, uv_stream_t* stream, std::string_view data);

/// Same, for |count| segments: one `uv_try_write` with an iovec array, so the
/// bytes go straight from the caller's memory to the socket. Nothing is queued,
/// nothing is copied, and no request object is allocated - uv_try_write() never
/// retains a buffer past the call, which is what makes the caller's lifetime
/// sufficient. Returns the bytes accepted, or a negative uvpp/libuv code.
int StreamTryWriteV(HandleCore* core, uv_stream_t* stream,
                    const std::string_view* parts, std::size_t count);
int StreamShutdown(HandleCore* core, uv_stream_t* stream, std::function<void(int)> done);

// --- connecting --------------------------------------------------------------

/// Stores |done| and returns the request for uv_tcp_connect()/uv_pipe_connect().
uv_connect_t* StreamBeginConnect(HandleCore* core, std::function<void(int)> done);
/// Clears the callback after the connect call itself failed.
void StreamCancelConnect(HandleCore* core);
/// Completion routine shared by every stream type.
void StreamOnConnect(uv_connect_t* request, int status);

// --- socket options ----------------------------------------------------------

/// uv_send_buffer_size() / uv_recv_buffer_size(): the *kernel* buffer, not the
/// uvpp read buffer. |bytes| == 0 asks the OS to go back to its default.
int StreamSetKernelBuffer(uv_handle_t* node, bool send, std::size_t bytes);

}  // namespace detail
}  // namespace uvpp
