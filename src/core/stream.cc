// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/detail/stream_state.h>

#include <climits>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cstdint>
#include <unistd.h>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <uvpp/core/detail/handle_core.h>
#include <uvpp/core/stream.h>

namespace uvpp {
namespace detail {
namespace {

/// uv_buf_t::len cannot express more than 4 GiB - 1, on any platform.
constexpr std::size_t kMaxUvBufLength = 0xFFFFFFFFu;

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
/// Optional "resume span" profiler (`UVPP_EVENT_PROF=1`).
///
/// Why this span and not a per-message one: libuv calls the read callback, the
/// callback resumes the coroutine, and that coroutine runs until it suspends
/// again - so the time inside `callback(...)` is a *synchronous* run between two
/// suspensions. It never crosses a wait, which is exactly the mistake that
/// produced the 258 us/message reading in the earlier probe.
///
/// Why CLOCK_MONOTONIC and not rdtsc: on this VM `rdtsc` traps (4082 ns per
/// call), so a rdtsc-paired span measures the trap, not the work.
struct ResumeProf {
  bool on = false;
  std::uint64_t events = 0;
  std::uint64_t ns = 0;

  ResumeProf() {
    const char* env = std::getenv("UVPP_EVENT_PROF");
    on = env != nullptr && env[0] != '\0' && env[0] != '0';
  }
  ~ResumeProf() {
    if (!on || events == 0) return;
    const double us = static_cast<double>(ns) / 1000.0;
    std::fprintf(stderr, "[resume] events=%llu busy=%.0fus per_event=%.3fus\n",
                 static_cast<unsigned long long>(events), us, us / events);
  }
};

ResumeProf& ResumeProfRef() {
  static ResumeProf prof;
  return prof;
}
#endif

inline std::uint64_t ResumeNowNs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

/// One in-flight uv_write() request. Lives until libuv reports completion, which
/// includes the "handle got closed" case (libuv then calls back with
/// UV_ECANCELED), just like the core reference of a handle.
///
/// |owner| is the lifetime story of the bytes: uv_write() never copies, it only
/// remembers the pointer until the callback. Owning a shared_ptr to the buffer
/// (pooled, or one the caller handed to WriteShared) means the write can be
/// cancelled, abandoned or outlived by its handle and libuv still writes into
/// live memory.
struct WriteRequest {
  uv_write_t request{};
  std::shared_ptr<const ByteBuffer> owner;
  std::function<void(int)> callback;
};

/// The empty payload uv_write() needs for a zero length write.
char kEmptyPayload = 0;

struct ShutdownRequest {
  uv_shutdown_t request{};
  std::function<void(int)> callback;
};

/// Wakes the coroutines parked in Drain() whose watermark the queue has fallen to.
///
/// Called *after* the completion callback, because resuming a coroutine there may
/// itself queue another write: the decision "is the queue low now" has to be made
/// after that, not before. The waiters are collected under the mutex and resumed
/// without it - a resumed coroutine may call Drain() again, and parking is
/// exactly what takes the same mutex.
void NotifyDrainWaiters(HandleCore* core, uv_stream_t* stream) {
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return;
  }
  std::vector<std::shared_ptr<Op>> ready;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    const std::size_t queued = uv_stream_get_write_queue_size(stream);
    auto& parked = state->write_drains;
    for (auto it = parked.begin(); it != parked.end();) {
      if (queued <= it->low) {
        ready.push_back(std::move(it->slot));
        it = parked.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& slot : ready) {
    slot->Complete();
  }
}

void OnWrite(uv_write_t* request, int status) {
  // uv_write_t is the first member, so the addresses coincide.
  std::unique_ptr<WriteRequest> holder(reinterpret_cast<WriteRequest*>(request));
  auto* stream = reinterpret_cast<uv_stream_t*>(request->handle);
  auto* core = stream != nullptr ? static_cast<HandleCore*>(request->handle->data) : nullptr;

  if (holder->callback) {
    holder->callback(status);
  }
  holder->owner.reset();  // release before waking anyone: a woken write may reuse it
  if (core != nullptr && stream != nullptr) {
    if (uv_is_closing(reinterpret_cast<uv_handle_t*>(stream))) {
      // Closing discards whatever is still queued, so the queue does fall to zero -
      // but the bytes were thrown away, not drained. Reporting success here would
      // let an application believe a peer received data that never left.
      StreamFailDrainWaiters(core);
    } else {
      NotifyDrainWaiters(core, stream);
    }
  }
}

void OnShutdown(uv_shutdown_t* request, int status) {
  std::unique_ptr<ShutdownRequest> holder(reinterpret_cast<ShutdownRequest*>(request));
  if (holder->callback) {
    holder->callback(status);
  }
}

void OnAlloc(uv_handle_t* handle, std::size_t suggested_size, uv_buf_t* buf) {
  auto* core = static_cast<HandleCore*>(handle->data);
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    buf->base = nullptr;
    buf->len = 0;
    return;
  }

  std::size_t want = state->read_buffer_size;
  if (want < kMinStreamReadBuffer) {
    want = kMinStreamReadBuffer;
  }
  // Honour libuv's hint when it asks for something bigger (large TLS records,
  // jumbo frames, ...) but never grow unbounded.
  if (suggested_size > want && suggested_size <= 256 * 1024) {
    want = suggested_size;
  }
  if (state->read_buffer.size() < want) {
    state->read_buffer.resize(want);
  }

  buf->base = state->read_buffer.data();
  // uv_buf_t::len is a 32 bit unsigned on Windows and size_t elsewhere.
  buf->len = static_cast<unsigned>(state->read_buffer.size() > kMaxUvBufLength
                                       ? kMaxUvBufLength
                                       : state->read_buffer.size());
}

void OnRead(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  auto* core = static_cast<HandleCore*>(stream->data);
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    return;
  }

  std::function<void(int, std::string_view)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = state->read_callback;
  }

  if (nread > 0) {
    if (callback) {
#if defined(__x86_64__) || defined(__i386__)
      ResumeProf& prof = ResumeProfRef();
      if (prof.on) {
        const std::uint64_t t0 = ResumeNowNs();
        callback(0, std::string_view(buf->base, static_cast<std::size_t>(nread)));
        prof.ns += ResumeNowNs() - t0;
        ++prof.events;
        return;
      }
#endif
      callback(0, std::string_view(buf->base, static_cast<std::size_t>(nread)));
    }
    return;
  }
  if (nread == 0) {
    // Nothing to read (spurious wakeup after a short read).
    return;
  }

  // EOF or error: libuv has already stopped reading this stream.
  if (callback) {
    callback(static_cast<int>(nread), std::string_view());
  }
}

}  // namespace

int StreamReadStart(HandleCore* core, uv_stream_t* stream,
                    std::function<void(int, std::string_view)> on_read) {
  if (core == nullptr || stream == nullptr) {
    return UV_EBADF;
  }
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return UV_EINVAL;
  }

  if (state->read_buffer_size < kMinStreamReadBuffer) {
    state->read_buffer_size = kMinStreamReadBuffer;
  }
  // Deliberately not preallocated. libuv calls `OnAlloc` only when bytes are
  // actually available, so an idle connection - a keep-alive socket, a parked
  // websocket, the 100k空连接 case - holds no read buffer at all. Eagerly
  // sizing this to 16 KiB cost 25 KiB of RSS per connection, which is what puts
  // 100k connections over a 2 GB budget.

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    state->read_callback = std::move(on_read);
  }
  // Remembered for the callback, which may need to stop reading without being
  // allowed to touch the Stream wrapper (see ReadSlot::uv_stream).
  state->read_slot.uv_stream = stream;
  const int rc = uv_read_start(stream, &OnAlloc, &OnRead);
  if (rc < 0) {
    // A rejected ReadStart (closing handle, invalid state) must not leave the
    // armed callback behind: OnClosed -> StreamFailReadWaiters would later resume
    // a coroutine that already continued synchronously on the immediate error,
    // whose frame is freed by then (heap-use-after-free on TLS error paths).
    std::lock_guard<std::mutex> lock(core->mutex);
    state->read_callback = nullptr;
  }
  return rc;
}

void StreamReadStop(HandleCore* core, uv_stream_t* stream) {
  if (core == nullptr || stream == nullptr) {
    return;
  }
  uv_read_stop(stream);
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return;
  }
  // The next `ReadFrom` has to register again, and the raw handle must not
  // outlive the close that is usually the reason this runs.
  state->read_slot.listening = false;
  state->read_slot.uv_stream = nullptr;
  std::function<void(int, std::string_view)> dropped;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    dropped = std::move(state->read_callback);
    state->read_callback = nullptr;
  }
  // |dropped| is destroyed here: one chunk per Read(), nobody else may be called.
}

void StreamSetReadBufferSize(HandleCore* core, std::size_t bytes) {
  if (core == nullptr) {
    return;
  }
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return;
  }
  state->read_buffer_size = bytes < kMinStreamReadBuffer ? kMinStreamReadBuffer : bytes;
  if (state->read_buffer.size() < state->read_buffer_size) {
    state->read_buffer.resize(state->read_buffer_size);
  }
}

int StreamWrite(HandleCore* core, uv_stream_t* stream, std::string_view data,
                std::function<void(int)> done) {
  if (stream == nullptr) {
    return UV_EBADF;
  }
  return StreamWriteV(core, &data, 1, std::move(done));
}

int StreamWriteV(HandleCore* core, const std::string_view* parts, std::size_t count,
                 std::function<void(int)> done) {
  if (core == nullptr) {
    return UV_EBADF;
  }
  auto* stream = reinterpret_cast<uv_stream_t*>(core->node);
  if (stream == nullptr) {
    return UV_EBADF;
  }
  if (core->close_requested.load(std::memory_order_acquire)) {
    return UV_ECANCELED;
  }

  std::size_t total = 0;
  for (std::size_t i = 0; i < count; ++i) {
    // uv_buf_t::len is a 32 bit unsigned on every platform.
    if (parts[i].size() > UINT_MAX || total > UINT_MAX - parts[i].size()) {
      return UV_EINVAL;
    }
    total += parts[i].size();
  }

  auto* request = new WriteRequest();
  request->callback = std::move(done);

  if (total == 0) {
    // Nothing to copy and nothing to own: uv_write() with a zero length buffer.
    uv_buf_t buf = uv_buf_init(&kEmptyPayload, 0);
    const int rc = uv_write(&request->request, stream, &buf, 1, &OnWrite);
    if (rc < 0) {
      delete request;
    }
    return rc;
  }

  const std::shared_ptr<ByteBufferPool> pool = [&] {
    StreamState* state = core->stream_state();
    if (state != nullptr && state->write_pool) {
      return state->write_pool;
    }
    return ByteBufferPool::Default();
  }();
  std::shared_ptr<ByteBuffer> buffer = pool->Acquire(total);
  for (std::size_t i = 0; i < count; ++i) {
    buffer->Append(parts[i]);
  }
  request->owner = buffer;

  uv_buf_t buf = uv_buf_init(buffer->Data(), static_cast<unsigned>(buffer->Size()));
  const int rc = uv_write(&request->request, stream, &buf, 1, &OnWrite);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

int StreamWriteShared(HandleCore* core, std::shared_ptr<const ByteBuffer> owner, std::string_view slice,
                      std::function<void(int)> done) {
  if (core == nullptr || !owner) {
    return UV_EBADF;
  }
  auto* stream = reinterpret_cast<uv_stream_t*>(core->node);
  if (stream == nullptr) {
    return UV_EBADF;
  }
  if (core->close_requested.load(std::memory_order_acquire)) {
    return UV_ECANCELED;
  }
  if (slice.empty()) {
    slice = owner->View();
  } else {
    // The slice must be a view into |owner|: the request keeps that buffer alive
    // and nothing else, so a view into someone else's memory would dangle.
    const char* base = owner->Data();
    const char* end = base + owner->Size();
    if (slice.data() < base || slice.data() > end || slice.size() > static_cast<std::size_t>(end - slice.data())) {
      return UV_EINVAL;
    }
  }
  if (slice.size() > UINT_MAX) {
    return UV_EINVAL;
  }

  auto* request = new WriteRequest();
  request->callback = std::move(done);
  request->owner = std::move(owner);

  uv_buf_t buf = uv_buf_init(slice.empty() ? &kEmptyPayload : const_cast<char*>(slice.data()),
                             static_cast<unsigned>(slice.size()));
  const int rc = uv_write(&request->request, stream, &buf, 1, &OnWrite);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

std::size_t StreamWriteQueueSize(HandleCore* core) {
  if (core == nullptr) {
    return 0;
  }
  auto* stream = reinterpret_cast<uv_stream_t*>(core->node);
  return stream == nullptr ? 0 : uv_stream_get_write_queue_size(stream);
}

int StreamAwaitDrain(HandleCore* core, std::size_t low, const std::shared_ptr<Op>& slot) {
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr || !slot) {
    return UV_EBADF;
  }
  auto* stream = reinterpret_cast<uv_stream_t*>(core->node);
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    if (stream == nullptr || uv_stream_get_write_queue_size(stream) <= low) {
      return 0;  // already low: nothing to park
    }
    state->write_drains.push_back(StreamState::DrainWaiter{low, slot});
  }
  return 1;
}

void StreamRemoveDrain(HandleCore* core, const Op* slot) {
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr || slot == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  auto& parked = state->write_drains;
  for (auto it = parked.begin(); it != parked.end(); ++it) {
    if (it->slot.get() == slot) {
      parked.erase(it);
      return;
    }
  }
}

void StreamSetWritePool(HandleCore* core, std::shared_ptr<ByteBufferPool> pool) {
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    return;
  }
  state->write_pool = std::move(pool);
}

void StreamFailDrainWaiters(HandleCore* core) noexcept {
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    return;
  }
  std::vector<std::shared_ptr<Op>> parked;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    for (auto& waiter : state->write_drains) {
      parked.push_back(std::move(waiter.slot));
    }
    state->write_drains.clear();
  }
  // The waiter derives "the stream went away" from the handle state (IsClosing or
  // !IsOpen), so there is nothing to write into the slot besides "you may run".
  for (auto& slot : parked) {
    slot->Complete();
  }
}

void StreamFailReadWaiters(HandleCore* core) noexcept {
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    return;
  }
  std::function<void(int, std::string_view)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = std::move(state->read_callback);
    state->read_callback = nullptr;
  }
  state->read_slot.listening = false;
  state->read_slot.uv_stream = nullptr;
  // EOF is the honest answer: the stream is gone, and no more bytes will come.
  // The callback runs on the loop thread, exactly like a real read completion.
  if (callback) {
    callback(UV_EOF, std::string_view());
  }
}

int StreamTryWrite(HandleCore* core, uv_stream_t* stream, std::string_view data) {
  if (core == nullptr || stream == nullptr) {
    return UV_EBADF;
  }
  if (data.empty()) {
    return 0;
  }
  if (data.size() > UINT_MAX) {
    return UV_EINVAL;
  }
  uv_buf_t buf = uv_buf_init(const_cast<char*>(data.data()), static_cast<unsigned>(data.size()));
  return uv_try_write(stream, &buf, 1);
}

int StreamTryWriteV(HandleCore* core, uv_stream_t* stream,
                    const std::string_view* parts, std::size_t count) {
  if (core == nullptr || stream == nullptr) {
    return UV_EBADF;
  }
  if (parts == nullptr || count == 0) {
    return 0;
  }
  if (core->close_requested.load(std::memory_order_acquire)) {
    return UV_ECANCELED;
  }
  // 16 segments is already more than any header+body pair needs; past that the
  // stack array stops being worth it and the caller takes the coalescing path.
  constexpr std::size_t kMaxTrySegments = 16;
  if (count > kMaxTrySegments) {
    return UV_EINVAL;
  }
  uv_buf_t bufs[kMaxTrySegments];
  for (std::size_t i = 0; i < count; ++i) {
    if (parts[i].size() > UINT_MAX) {
      return UV_EINVAL;
    }
    bufs[i] = uv_buf_init(const_cast<char*>(parts[i].data()),
                          static_cast<unsigned>(parts[i].size()));
  }
  return uv_try_write(stream, bufs, static_cast<unsigned>(count));
}

int StreamShutdown(HandleCore* core, uv_stream_t* stream, std::function<void(int)> done) {
  if (core == nullptr || stream == nullptr) {
    return UV_EBADF;
  }

  auto* request = new ShutdownRequest();
  request->callback = std::move(done);

  const int rc = uv_shutdown(&request->request, stream, &OnShutdown);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

uv_connect_t* StreamBeginConnect(HandleCore* core, std::function<void(int)> done) {
  if (core == nullptr) {
    return nullptr;
  }
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    state->connect_callback = std::move(done);
  }
  state->connect_request.data = core;
  return &state->connect_request;
}

void StreamCancelConnect(HandleCore* core) {
  if (core == nullptr) {
    return;
  }
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  state->connect_callback = nullptr;
}

void StreamOnConnect(uv_connect_t* request, int status) {
  auto* core = static_cast<HandleCore*>(request->data);
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    return;
  }

  std::function<void(int)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = std::move(state->connect_callback);
    state->connect_callback = nullptr;
  }

  if (callback) {
    callback(status);
  }
}

int StreamSetKernelBuffer(uv_handle_t* node, bool send, std::size_t bytes) {
  if (node == nullptr) {
    return UV_EBADF;
  }
  // int is 32 bit on every platform libuv supports, while size_t is not.
  if (bytes > static_cast<std::size_t>(INT_MAX)) {
    return UV_EINVAL;
  }
  int value = static_cast<int>(bytes);
  return send ? uv_send_buffer_size(node, &value) : uv_recv_buffer_size(node, &value);
}

}  // namespace detail

Task<Result<std::size_t>> Stream::SendFile(int in_fd, std::int64_t offset,
                                           std::size_t length, CancelToken token) {
  if (in_fd < 0) co_return Error(UV_EBADF);
  std::size_t total = 0;
  char buffer[64 * 1024];
  while (total < length) {
    const std::size_t want = std::min(sizeof(buffer), length - total);
    const ssize_t got = ::pread(in_fd, buffer, want,
                                static_cast<off_t>(offset + static_cast<std::int64_t>(total)));
    if (got < 0) {
      if (errno == EINTR) continue;
      co_return Error(UV_EIO);
    }
    if (got == 0) break;  // the file ended before `length` bytes
    auto wrote = co_await Write(std::string_view(buffer, static_cast<std::size_t>(got)), token);
    if (!wrote) co_return Error(wrote.error());
    total += static_cast<std::size_t>(got);
  }
  co_return total;
}

}  // namespace uvpp
