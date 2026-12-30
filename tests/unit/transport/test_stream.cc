// Tests for the transport layer: Stream / Listener, the framing helpers on top of
// them, and the TCP / pipe adapters.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::Listener;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Pipe;
using uvpp::PipeListener;
using uvpp::PipeStream;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;

int CurrentPid() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return ::getpid();
#endif
}

std::string UniquePipeName(const char* tag) {
  static std::atomic<int> counter{0};
  const int seq = counter.fetch_add(1);
#if defined(_WIN32)
  const std::string base =
      std::string("uvpp-stream-") + tag + "-" + std::to_string(CurrentPid()) + "-" + std::to_string(seq);
#else
  const std::string base = std::string("/tmp/uvpp-stream-") + tag + "-" + std::to_string(CurrentPid()) +
                           "-" + std::to_string(seq) + ".sock";
#endif
  return Pipe::Name(base);
}

void RemovePipeName(const std::string& name) {
#if !defined(_WIN32)
  std::remove(name.c_str());
#else
  (void)name;
#endif
}

/// A Stream with no kernel behind it: hands out pre-canned chunks and records what
/// was written. This is the point of the interface - framing and protocol code
/// become testable without sockets, ports or timing.
class MemoryStream final : public Stream {
 public:
  explicit MemoryStream(std::vector<std::string> chunks) : chunks_(std::move(chunks)) {}

  Loop* loop() const noexcept override { return nullptr; }
  bool IsOpen() const noexcept override { return true; }
  std::string LocalName() const override { return "memory"; }
  std::string PeerName() const override { return "memory"; }

  Task<Result<std::string>> ReadChunk(CancelToken) override {
    if (next_ >= chunks_.size()) {
      co_return uvpp::Error(UV_EOF);
    }
    co_return chunks_[next_++];
  }

  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts, CancelToken) override {
    std::size_t total = 0;
    for (const std::string_view& part : parts) {
      written_.append(part);
      total += part.size();
    }
    co_return total;
  }

  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const uvpp::ByteBuffer> owner,
                                        std::string_view slice, CancelToken) override {
    const std::string_view view = slice.empty() ? owner->View() : slice;
    written_.append(view);
    co_return view.size();
  }

  Task<Result<void>> Shutdown(CancelToken) override { co_return Result<void>{}; }
  Task<Result<void>> WaitClosed(CancelToken) override { co_return Result<void>{}; }
  void Close() noexcept override {}

  const std::string& written() const noexcept { return written_; }
  void clear_written() noexcept { written_.clear(); }

 private:
  std::vector<std::string> chunks_;
  std::string written_;
  std::size_t next_ = 0;
};

// --- framing ------------------------------------------------------------------

struct FramingReport {
  std::string head;
  std::string next;
  std::string line;
  std::string tail;
  int oversize = 0;
  int tail_eof = 0;
};

Task<void> ReadExactlyTwice(Stream* stream, std::string* head, std::string* next) {
  auto first = co_await stream->ReadExactly(3);
  if (!first) {
    co_return;
  }
  *head = *first;
  auto second = co_await stream->ReadExactly(5);
  if (!second) {
    co_return;
  }
  *next = *second;
}

Task<void> ReadLines(FramingReport* report) {
  // "ab" | "cdefg" | "h\nij\n" - the delimiter lands mid-chunk on purpose.
  MemoryStream stream({"ab", "cdefg", "h\nij\n"});
  auto first = co_await stream.ReadUntil("\n");
  if (first) {
    report->line = *first;
  }
  auto second = co_await stream.ReadUntil("\n");
  if (second) {
    report->next = *second;
  }
  // Too long without a delimiter: the helper must refuse to buffer forever.
  MemoryStream long_stream({"0123456789"});
  auto oversize = co_await long_stream.ReadUntil("\n", 4);
  report->oversize = oversize ? 0 : oversize.error();
  // A trailing, unterminated tail is data, not an error.
  MemoryStream tail_stream({"abc"});
  auto tail = co_await tail_stream.ReadUntil("\n");
  if (tail) {
    report->tail = *tail;
  }
  auto after = co_await tail_stream.ReadUntil("\n");
  report->tail_eof = after ? 0 : after.error();
}

// --- TCP ----------------------------------------------------------------------

/// Protocol code written once against Stream: echo whole lines.
Task<Result<void>> ServeLines(std::shared_ptr<Stream> stream, std::atomic<int>* lines) {
  UVPP_DEFER(stream->Close());
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (IsError(line, UV_EOF)) {
      co_return Result<void>{};
    }
    if (!line) {
      co_return uvpp::Error(line.error());
    }
    UVPP_TRY_VOID(co_await stream->Write(*line));
    lines->fetch_add(1, std::memory_order_relaxed);
  }
}

Task<void> AcceptLines(std::shared_ptr<Listener> listener, std::atomic<int>* accepted,
                       std::atomic<int>* lines, std::atomic<int>* exit_code) {
  for (;;) {
    auto connection = co_await listener->Accept();
    if (!connection) {
      exit_code->store(connection.error());
      co_return;
    }
    accepted->fetch_add(1, std::memory_order_relaxed);
    UVPP_GO(uvpp::Loop::Current(), ServeLines(*connection, lines));
  }
}

Task<void> PingTcpStream(Endpoint target, std::atomic<int>* status, std::string* received) {
  int create_error = 0;
  auto client = Tcp::Create(uvpp::Loop::Current(), &create_error);
  if (!client) {
    status->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  auto stream = TcpStream::Create(client);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(client.get(), target);
  if (!connected) {
    status->store(connected.error());
    co_return;
  }

  const std::string payload = "ping-stream\n";
  auto written = co_await stream->Write(payload);
  if (!written) {
    status->store(written.error());
    co_return;
  }
  auto echo = co_await stream->ReadExactly(payload.size());
  if (!echo) {
    status->store(echo.error());
    co_return;
  }
  received->assign(*echo);
  status->store(0);
}

Task<void> PingPipeStream(std::string name, std::atomic<int>* status, std::string* received) {
  int create_error = 0;
  auto client = Pipe::Create(uvpp::Loop::Current(), &create_error);
  if (!client) {
    status->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  auto stream = PipeStream::Create(client);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectPipe(client.get(), name);
  if (!connected) {
    status->store(connected.error());
    co_return;
  }
  const std::string payload = "ping-pipe\n";
  auto written = co_await stream->Write(payload);
  if (!written) {
    status->store(written.error());
    co_return;
  }
  auto echo = co_await stream->ReadExactly(payload.size());
  if (!echo) {
    status->store(echo.error());
    co_return;
  }
  received->assign(*echo);
  status->store(0);
}


// --- pooled / vectored writes and back pressure -------------------------------

using uvpp::ByteBuffer;
using uvpp::ByteBufferPool;

/// Sends |parts| through one `WriteV` and checks the echo is byte-identical.
Task<void> PingVectored(std::shared_ptr<Stream> stream, Endpoint target, std::shared_ptr<Tcp> client,
                        std::shared_ptr<ByteBufferPool> pool, std::atomic<int>* status,
                        std::string* received, std::size_t* reported) {
  stream->SetWritePool(pool);
  auto connected = co_await uvpp::ConnectTo(client.get(), target);
  if (!connected) {
    status->store(connected.error());
    co_return;
  }
  // 17 segments on purpose: the try_write fast path takes at most 16 iovecs, so
  // this pins the coalescing path (the fast path has its own test below).
  const std::string_view parts[17] = {"h", "e", "a", "d", ":", "b", "o", "d", "y",
                                      "-", "t", "a", "i", "l", "\n", "", ""};
  auto written = co_await stream->WriteV(parts);
  if (!written) {
    status->store(written.error());
    co_return;
  }
  *reported = *written;
  auto echo = co_await stream->ReadExactly(*written);
  if (!echo) {
    status->store(echo.error());
    co_return;
  }
  *received = *echo;
  status->store(0);
}

/// The fast path: three segments, small enough for the socket buffer, so
/// `uv_try_write` takes them straight from the caller's memory - no request
/// object, no pooled buffer, no copy.
Task<void> PingVectoredFast(std::shared_ptr<Stream> stream, Endpoint target, std::shared_ptr<Tcp> client,
                            std::shared_ptr<ByteBufferPool> pool, std::atomic<int>* status,
                            std::string* received, std::size_t* reported) {
  stream->SetWritePool(pool);
  auto connected = co_await uvpp::ConnectTo(client.get(), target);
  if (!connected) {
    status->store(connected.error());
    co_return;
  }
  const std::string_view parts[3] = {"head:", "body-", "tail\n"};
  auto written = co_await stream->WriteV(parts);
  if (!written) {
    status->store(written.error());
    co_return;
  }
  *reported = *written;
  auto echo = co_await stream->ReadExactly(*written);
  if (!echo) {
    status->store(echo.error());
    co_return;
  }
  *received = *echo;
  status->store(0);
}

/// The zero-copy shape: the request owns the buffer, the coroutine owns nothing
/// after the call, and the bytes still arrive intact.
Task<void> PingShared(std::shared_ptr<Stream> stream, Endpoint target, std::shared_ptr<Tcp> client,
                      std::shared_ptr<ByteBufferPool> pool, std::atomic<int>* status,
                      std::string* received, bool* released_after_yield) {
  stream->SetWritePool(pool);
  auto connected = co_await uvpp::ConnectTo(client.get(), target);
  if (!connected) {
    status->store(connected.error());
    co_return;
  }
  std::shared_ptr<ByteBuffer> buffer = pool->Acquire(64);
  buffer->Append("zero-copy\n");
  std::weak_ptr<ByteBuffer> weak = buffer;
  // Hand the only reference we have to the write: from here on the in-flight
  // request is what keeps the bytes alive.
  auto written = co_await stream->WriteShared(std::move(buffer));
  if (!written) {
    status->store(written.error());
    co_return;
  }
  // The request still owns the bytes inside the completion callback (that is what
  // makes a zero-copy write safe); one loop turn later they are gone.
  // Assertions never live inside a coroutine: the test framework reports by
  // throwing, and a throw out of a coroutine calls std::terminate.
  co_await uvpp::SchedYield();
  *released_after_yield = weak.expired();
  auto echo = co_await stream->ReadExactly(*written);
  if (!echo) {
    status->store(echo.error());
    co_return;
  }
  *received = *echo;
  status->store(0);
}

struct PressureReport {
  std::size_t peak_queue = 0;
  std::size_t written = 0;
  int status = -1;
};

/// Writes |total| bytes in |chunk| sized vectored writes, recording the highest
/// write-queue level it ever saw.
Task<void> FastWriter(std::shared_ptr<Stream> stream, std::shared_ptr<Tcp> client, Endpoint target,
                      std::size_t total, std::size_t chunk, PressureReport* report) {
  auto connected = co_await uvpp::ConnectTo(client.get(), target);
  if (!connected) {
    report->status = connected.error();
    co_return;
  }
  const std::string filler(chunk, 'x');
  std::size_t remaining = total;
  while (remaining > 0) {
    const std::size_t take = std::min(remaining, filler.size());
    const std::string_view parts[2] = {std::string_view(filler.data(), take), std::string_view()};
    auto written = co_await stream->WriteV(std::span<const std::string_view>(parts, 1));
    if (!written) {
      report->status = written.error();
      co_return;
    }
    report->peak_queue = std::max(report->peak_queue, stream->WriteQueueSize());
    report->written += *written;
    remaining -= take;
  }
  report->status = 0;
}

/// Reads slowly (one chunk per millisecond) so the writer's queue actually builds.
Task<void> SlowReader(std::shared_ptr<Stream> stream, std::size_t total, std::atomic<int>* read_bytes,
                      std::atomic<int>* status) {
  UVPP_DEFER(stream->Close());
  std::size_t got = 0;
  co_await uvpp::SleepFor(30ms);  // let the writer pile something up
  while (got < total) {
    auto chunk = co_await stream->Read();
    if (!chunk) {
      status->store(chunk.error());
      read_bytes->store(static_cast<int>(got));
      co_return;
    }
    got += chunk->size();
    read_bytes->store(static_cast<int>(got));
    co_await uvpp::SleepFor(1ms);
  }
  status->store(0);
}

/// Accepts one connection and hands it to |serve|.
Task<void> AcceptOne(std::shared_ptr<Listener> listener, std::shared_ptr<Stream>* out,
                     std::atomic<int>* done) {
  auto connection = co_await listener->Accept();
  if (!connection) {
    done->store(connection.error());
    co_return;
  }
  *out = *connection;
  done->store(0);
}

Task<void> CancelSoon(std::shared_ptr<uvpp::CancelSource> source, std::size_t delay_ms) {
  co_await uvpp::SleepFor(std::chrono::milliseconds(delay_ms));
  source->Cancel();
}

/// Enough bytes that the kernel cannot swallow them. A write of this size to a peer
/// that never reads stays pending, which is what makes "the queue is not empty"
/// deterministic instead of a timing race: a few hundred KiB would be absorbed by
/// the loopback buffers and the drain would never park.
constexpr std::size_t kBacklog = 32u * 1024 * 1024;

/// Queues a backlog on a peer that is not reading, then drains it.
///
/// The bytes are submitted fire-and-forget on purpose: `Stream::Write()` returns
/// only after libuv handed the bytes over, so a coroutine that awaited a write is
/// always already drained. `Drain()` exists for the other producer shape - a
/// callback or another thread queued the work and wants to wait for the queue to
/// fall.
Task<void> DrainAfterQueuing(std::shared_ptr<Stream> stream, std::shared_ptr<Tcp> client,
                             Endpoint target, std::size_t bytes, std::atomic<int>* drain_status,
                             std::size_t* left, std::size_t* queued_before,
                             std::shared_ptr<uvpp::CancelSource> cancel_after,
                             std::size_t cancel_ms) {
  auto connected = co_await uvpp::ConnectTo(client.get(), target);
  if (!connected) {
    drain_status->store(connected.error());
    co_return;
  }
  stream->SetWriteHighWatermark(0);  // let the queue grow: the test wants a backlog
  auto buffer = ByteBufferPool::Default()->Acquire(bytes);
  buffer->Resize(bytes);  // zero-filled: only the byte count matters here
  const int submitted = client->WriteShared(std::move(buffer), {}, [](int) {});
  if (submitted < 0) {
    drain_status->store(submitted);
    co_return;
  }
  *queued_before = stream->WriteQueueSize();
  if (cancel_after) {
    UVPP_GO(uvpp::Loop::Current(), CancelSoon(cancel_after, cancel_ms));
  }
  // Hoisted on purpose: GCC 11 miscompiles a conditional operator that produces a
  // class temporary *inside* a co_await operand - it evaluates the first branch
  // before testing the condition, so a null `cancel_after` would call
  // CancelSource::Token() on nullptr. The same code in a named local is fine.
  uvpp::CancelToken drain_token = cancel_after ? cancel_after->Token() : uvpp::CancelToken();
  auto drained = co_await stream->Drain(0, std::move(drain_token));
  drain_status->store(drained ? 0 : drained.error());
  *left = stream->WriteQueueSize();
  if (cancel_after) {
    stream->Close();  // release the peer that never reads
  }
}

/// 先连上，再停在 Read() 里：连接被本地关掉时必须拿到 UV_EOF，而不是永远挂着。
Task<void> ConnectThenRead(std::shared_ptr<Tcp> tcp, std::shared_ptr<Stream> stream, Endpoint target,
                           std::atomic<int>* status) {
  auto connected = co_await uvpp::ConnectTo(tcp.get(), target);
  if (!connected) {
    status->store(connected.error());
    co_return;
  }
  auto chunk = co_await stream->Read();
  status->store(chunk ? 0 : chunk.error());
}

Task<void> CloseSoon(std::shared_ptr<Stream> stream, std::size_t delay_ms) {
  co_await uvpp::SleepFor(std::chrono::milliseconds(delay_ms));
  stream->Close();
}

/// 对端：accept 之后先等 |delay_ms|，再连发 |count| 段 |payload|。写完不关连接，
/// 让读侧可以继续挂起（否则第二次读会直接读到 EOF，测不出想测的东西）。
Task<void> AcceptThenWrite(std::shared_ptr<Listener> listener, std::size_t delay_ms,
                           std::size_t count, std::string payload, std::atomic<int>* accepted,
                           std::atomic<int>* written) {
  auto connection = co_await listener->Accept();
  if (!connection) {
    co_return;
  }
  accepted->fetch_add(1, std::memory_order_relaxed);
  auto stream = *connection;
  UVPP_DEFER(stream->Close());
  if (delay_ms != 0) {
    co_await uvpp::SleepFor(std::chrono::milliseconds(delay_ms));
  }
  for (std::size_t i = 0; i < count; ++i) {
    auto wrote = co_await stream->Write(payload);
    if (!wrote) {
      co_return;
    }
    written->fetch_add(1, std::memory_order_relaxed);
  }
  co_await uvpp::SleepFor(2s);  // 保持连接，别让对端在第二次读之前读到 EOF
}

/// 连上后读三段 |bytes| 字节，并在每次读之前记下 `Tcp::ReadSlotPtr()` 的地址：
/// 流自有读槽的全部意义就是这三次是同一个地址，而不是三个堆对象。
Task<void> ReadThreeChunksThroughTheSlot(std::shared_ptr<Tcp> client,
                                        std::shared_ptr<Stream> stream, Endpoint target,
                                        std::vector<std::string>* chunks,
                                        std::vector<const void*>* slots,
                                        std::atomic<int>* status) {
  auto connected = co_await uvpp::ConnectTo(client.get(), target);
  if (!connected) {
    status->store(connected.error());
    co_return;
  }
  for (int i = 0; i < 3; ++i) {
    slots->push_back(client->ReadSlotPtr());
    auto chunk = co_await stream->ReadExactly(64);
    if (!chunk) {
      status->store(chunk.error());
      co_return;
    }
    chunks->push_back(*chunk);
  }
  status->store(0);
}

/// 停在 Read(token) 里等对端，随后 token 被取消：第一次读必须报 UV_ECANCELED，
/// 第二次读（无 token）必须还能拿到稍后到达的那段数据——槽被上一条读取消过，
/// 不能带着 aborted 状态留给下一条。
Task<void> CancelTheReadThenReadAgain(Endpoint target, std::atomic<int>* first_status,
                                      std::atomic<int>* second_status, std::string* payload) {
  int create_error = 0;
  auto client = Tcp::Create(uvpp::Loop::Current(), &create_error);
  if (!client) {
    first_status->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  auto stream = TcpStream::Create(client);
  UVPP_DEFER(stream->Close());
  auto connected = co_await uvpp::ConnectTo(client.get(), target);
  if (!connected) {
    first_status->store(connected.error());
    co_return;
  }
  auto source = std::make_shared<uvpp::CancelSource>(uvpp::Loop::Current());
  UVPP_GO(uvpp::Loop::Current(), CancelSoon(source, 20));
  auto cancelled = co_await stream->Read(source->Token());
  first_status->store(cancelled ? 0 : cancelled.error());
  auto later = co_await stream->Read();
  second_status->store(later ? 0 : later.error());
  if (later) {
    *payload = *later;
  }
}

}  // namespace

UVPP_TEST(stream, read_exactly_keeps_the_surplus_for_the_next_call) {
  auto loop = Loop::Create();
  CHECK_TRUE(loop != nullptr);

  std::string head;
  std::string next;
  MemoryStream stream({"ab", "cdefg", "hij"});
  UVPP_GO(loop.get(), ReadExactlyTwice(&stream, &head, &next));
  loop->RunUntilIdle();

  CHECK_EQ(head, std::string("abc"));
  CHECK_EQ(next, std::string("defgh"));
}

UVPP_TEST(stream, read_until_frames_lines_and_refuses_to_grow_forever) {
  auto loop = Loop::Create();
  CHECK_TRUE(loop != nullptr);

  FramingReport report;
  UVPP_GO(loop.get(), ReadLines(&report));
  loop->RunUntilIdle();

  CHECK_EQ(report.line, std::string("abcdefgh\n"));  // "ab"+"cdefg"+"h\n" assembled
  CHECK_EQ(report.next, std::string("ij\n"));
  CHECK_EQ(report.oversize, static_cast<int>(UV_EMSGSIZE));
  CHECK_EQ(report.tail, std::string("abc"));   // unterminated tail is still data
  CHECK_EQ(report.tail_eof, static_cast<int>(UV_EOF));
}

UVPP_TEST(stream, tcp_accepts_and_echoes_through_the_interface) {
  LoopThread thread("uvpp.stream.tcp");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accepted{0};
  std::atomic<int> lines{0};
  std::atomic<int> exit_code{0};
  std::atomic<int> status{-1};
  std::string received;
  Endpoint bound;
  std::shared_ptr<TcpListener> listener;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptLines(listener, &accepted, &lines, &exit_code));
  }));
  CHECK_TRUE(listener != nullptr);
  CHECK_TRUE(bound.valid());

  UVPP_GO(thread.loop(), PingTcpStream(bound, &status, &received));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }, 5s));
  CHECK_EQ(status.load(), 0);
  CHECK_EQ(received, std::string("ping-stream\n"));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return lines.load() == 1; }, 5s));
  CHECK_EQ(accepted.load(), 1);

  // Closing the listener must end the accept loop with UV_EOF, not hang it.
  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return exit_code.load() != 0; }, 5s));
  CHECK_EQ(exit_code.load(), static_cast<int>(UV_EOF));

  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, pipe_accepts_and_echoes_through_the_interface) {
  LoopThread thread("uvpp.stream.pipe");
  CHECK_EQ(thread.Start(), 0);

  const std::string name = UniquePipeName("echo");
  std::atomic<int> accepted{0};
  std::atomic<int> lines{0};
  std::atomic<int> exit_code{0};
  std::atomic<int> status{-1};
  std::string received;
  std::shared_ptr<PipeListener> listener;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = PipeListener::Listen(name, 8);
    if (!created) {
      return;
    }
    listener = *created;
    UVPP_GO(thread.loop(), AcceptLines(listener, &accepted, &lines, &exit_code));
  }));
  CHECK_TRUE(listener != nullptr);

  UVPP_GO(thread.loop(), PingPipeStream(name, &status, &received));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }, 5s));
  CHECK_EQ(status.load(), 0);
  CHECK_EQ(received, std::string("ping-pipe\n"));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return lines.load() == 1; }, 5s));

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return exit_code.load() != 0; }, 5s));
  CHECK_EQ(exit_code.load(), static_cast<int>(UV_EOF));

  listener.reset();
  thread.Stop();
  thread.Join();
  RemovePipeName(name);
}

UVPP_TEST(stream, writev_sends_segments_as_one_pooled_write) {
  LoopThread thread("uvpp.stream.writev");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accepted{0};
  std::atomic<int> lines{0};
  std::atomic<int> exit_code{0};
  std::atomic<int> status{-1};
  std::string received;
  std::size_t reported = 0;
  auto pool = ByteBufferPool::Create(8);
  Endpoint bound;
  std::shared_ptr<TcpListener> listener;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptLines(listener, &accepted, &lines, &exit_code));
  }));
  CHECK_TRUE(listener != nullptr);

  std::shared_ptr<Tcp> client;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    UVPP_GO(thread.loop(), PingVectored(stream, bound, client, pool, &status, &received, &reported));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }, 5s));
  CHECK_EQ(status.load(), 0);
  CHECK_EQ(received, std::string("head:body-tail\n"));  // order preserved, one write
  CHECK_EQ(reported, std::size_t{15});
  // The segments must not cost one allocation per write. They are now joined in
  // the stream's batch buffer and go out on the loop turn, so zero pool events
  // is the normal answer and one is the ceiling.
  CHECK_TRUE(pool->Snapshot().acquired <= 1);
  CHECK_EQ(pool->Snapshot().reused, std::size_t{0});

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return exit_code.load() != 0; }, 5s));
  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, writev_fast_path_skips_the_pool_and_the_request_object) {
  LoopThread thread("uvpp.stream.writev.fast");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accepted{0};
  std::atomic<int> lines{0};
  std::atomic<int> exit_code{0};
  std::atomic<int> status{-1};
  std::string received;
  std::size_t reported = 0;
  auto pool = ByteBufferPool::Create(8);
  Endpoint bound;
  std::shared_ptr<TcpListener> listener;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptLines(listener, &accepted, &lines, &exit_code));
  }));
  CHECK_TRUE(listener != nullptr);

  std::shared_ptr<Tcp> client;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    UVPP_GO(thread.loop(),
            PingVectoredFast(stream, bound, client, pool, &status, &received, &reported));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }, 5s));
  CHECK_EQ(status.load(), 0);
  CHECK_EQ(received, std::string("head:body-tail\n"));
  CHECK_EQ(reported, std::size_t{15});
  // `uv_try_write` took all three segments straight from the caller's memory:
  // nothing was queued, so the pool was never asked for a buffer.
  CHECK_EQ(pool->Snapshot().acquired, std::size_t{0});

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return exit_code.load() != 0; }, 5s));
  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, write_shared_hands_buffer_ownership_to_the_request) {
  LoopThread thread("uvpp.stream.shared");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accepted{0};
  std::atomic<int> lines{0};
  std::atomic<int> exit_code{0};
  std::atomic<int> status{-1};
  std::string received;
  bool released_after_yield = false;
  auto pool = ByteBufferPool::Create(8);
  Endpoint bound;
  std::shared_ptr<TcpListener> listener;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptLines(listener, &accepted, &lines, &exit_code));
  }));
  CHECK_TRUE(listener != nullptr);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    UVPP_GO(thread.loop(),
            PingShared(stream, bound, client, pool, &status, &received, &released_after_yield));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }, 5s));
  CHECK_EQ(status.load(), 0);
  CHECK_EQ(received, std::string("zero-copy\n"));
  CHECK_TRUE(released_after_yield);
  // Exactly one buffer was ever taken from the pool, and it went back.
  CHECK_EQ(pool->Snapshot().acquired, std::size_t{1});
  CHECK_EQ(pool->Snapshot().released, std::size_t{1});

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return exit_code.load() != 0; }, 5s));
  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, high_watermark_bounds_the_write_queue_against_a_slow_peer) {
  LoopThread thread("uvpp.stream.watermark");
  CHECK_EQ(thread.Start(), 0);

  constexpr std::size_t kTotal = 2 * 1024 * 1024;
  constexpr std::size_t kChunk = 64 * 1024;
  constexpr std::size_t kWatermark = 256 * 1024;

  std::atomic<int> accept_done{-1};
  std::atomic<int> read_bytes{0};
  std::atomic<int> reader_status{-1};
  PressureReport report;
  std::shared_ptr<Stream> server_side;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0), 4);
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptOne(listener, &server_side, &accept_done));
  }));
  CHECK_TRUE(listener != nullptr);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    stream->SetWriteHighWatermark(kWatermark);
    UVPP_GO(thread.loop(), FastWriter(stream, client, bound, kTotal, kChunk, &report));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return accept_done.load() == 0; }, 5s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), SlowReader(server_side, kTotal, &read_bytes, &reader_status));
  }));

  // |report| is filled by the writer coroutine (loop thread): poll and assert
  // it on that same thread instead of racing the main thread against it.
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() {
        bool finished = false;
        thread.RunInLoopSync([&]() { finished = report.status != -1; });
        return finished;
      },
      20s));
  thread.RunInLoopSync([&]() {
    CHECK_EQ(report.status, 0);
    CHECK_EQ(report.written, kTotal);
    // The gate keeps the queue around the watermark: at most one chunk
    // overshoot, instead of "everything the writer produced, buffered in RAM".
    CHECK(report.peak_queue <= kWatermark + kChunk);
  });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reader_status.load() != -1; }, 20s));
  CHECK_EQ(reader_status.load(), 0);
  CHECK_EQ(read_bytes.load(), static_cast<int>(kTotal));

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, drain_returns_only_when_the_queue_is_empty) {
  LoopThread thread("uvpp.stream.drain");
  CHECK_EQ(thread.Start(), 0);

  constexpr std::size_t kTotal = kBacklog;
  std::atomic<int> accept_done{-1};
  std::atomic<int> read_bytes{0};
  std::atomic<int> reader_status{-1};
  std::atomic<int> drain_status{-1};
  std::size_t left = 1;
  std::size_t queued_before = 0;
  std::shared_ptr<Stream> server_side;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0), 4);
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptOne(listener, &server_side, &accept_done));
  }));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    UVPP_GO(thread.loop(),
            DrainAfterQueuing(stream, client, bound, kTotal, &drain_status, &left, &queued_before,
                              nullptr, 0));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return accept_done.load() == 0; }, 5s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), SlowReader(server_side, kTotal, &read_bytes, &reader_status));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return drain_status.load() != -1; }, 20s));
  CHECK_EQ(drain_status.load(), 0);
  thread.RunInLoopSync([&]() {
    CHECK(queued_before > 0);        // the drain really parked: bytes were pending
    CHECK_EQ(left, std::size_t{0});  // "drained" means the queue really is empty
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reader_status.load() != -1; }, 20s));
  CHECK_EQ(read_bytes.load(), static_cast<int>(kTotal));

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, drain_can_be_cancelled_while_it_waits) {
  LoopThread thread("uvpp.stream.drain.cancel");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accept_done{-1};
  std::atomic<int> drain_status{-1};
  std::size_t left = 0;
  std::size_t queued_before = 0;
  std::shared_ptr<Stream> server_side;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0), 4);
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptOne(listener, &server_side, &accept_done));
  }));

  uvpp::CancelSource cancel(thread.loop());
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    // Queue never drains (the peer accepts but never reads): only cancellation
    // can end this wait, and it must report UV_ECANCELED rather than hang.
    UVPP_GO(thread.loop(),
            DrainAfterQueuing(stream, client, bound, kBacklog, &drain_status, &left, &queued_before,
                              std::make_shared<uvpp::CancelSource>(cancel), 20));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return drain_status.load() != -1; }, 10s));
  CHECK_EQ(drain_status.load(), static_cast<int>(UV_ECANCELED));
  CHECK(queued_before > 0);  // it really was parked when the cancel arrived

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  server_side.reset();
  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, drain_fails_when_the_stream_closes_underneath_it) {
  LoopThread thread("uvpp.stream.drain.close");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accept_done{-1};
  std::atomic<int> drain_status{-1};
  std::size_t left = 0;
  std::size_t queued_before = 0;
  std::shared_ptr<Stream> server_side;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0), 4);
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptOne(listener, &server_side, &accept_done));
  }));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    UVPP_GO(thread.loop(),
            DrainAfterQueuing(stream, client, bound, kBacklog, &drain_status, &left, &queued_before,
                              nullptr, 0));
    // Close from a different coroutine while the drain is parked: the waiter must
    // be released (UV_ECANCELED), not left waiting for a queue that will never fall.
    UVPP_GO(thread.loop(), [](std::shared_ptr<Stream> target) -> Task<void> {
      co_await uvpp::SleepFor(20ms);
      target->Close();
    }(stream));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return drain_status.load() != -1; }, 10s));
  CHECK_EQ(drain_status.load(), static_cast<int>(UV_ECANCELED));
  CHECK(queued_before > 0);  // it really was parked when the stream went away

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  server_side.reset();
  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, read_fails_when_the_stream_closes_underneath_it) {
  LoopThread thread("uvpp.stream.read.close");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accept_done{-1};
  std::atomic<int> read_status{-1};
  std::shared_ptr<Stream> server_side;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0), 4);
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptOne(listener, &server_side, &accept_done));
  }));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    UVPP_GO(thread.loop(), ConnectThenRead(client, stream, bound, &read_status));
    // 对端一个字节都不发，读协程就这么停在 Read() 里。
    // 本地 Close() 必须把它放行（UV_EOF），不能让它等到 loop 停掉。
    UVPP_GO(thread.loop(), CloseSoon(stream, 20));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return accept_done.load() == 0; }, 10s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read_status.load() != -1; }, 10s));
  CHECK_EQ(read_status.load(), static_cast<int>(UV_EOF));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    if (server_side) {
      server_side->Close();
    }
    listener->Close();
  }));
  server_side.reset();
  listener.reset();
  thread.Stop();
  thread.Join();
}


Task<void> WriteChainReport(MemoryStream* stream, uvpp::ByteBufferPool* pool, std::string* chain_out,
                            std::string* views_out, std::size_t* chain_total, std::size_t* views_total) {
  auto a = pool->Acquire(16);
  a->Append("header:");
  auto b = pool->Acquire(16);
  b->Append("payload-");
  auto c = pool->Acquire(16);
  c->Append("tail-ignored");
  uvpp::BufferChain chain;
  chain.Append(a);
  chain.Append(b);
  chain.Append(c, 0, 4);  // "tail"
  auto written = co_await stream->WriteChain(chain);
  if (written) {
    *chain_total = *written;
  }
  *chain_out = stream->written();

  // The same chain rendered through the contiguous-views path writes identical bytes.
  stream->clear_written();
  auto views = chain.Views();
  auto via_views = co_await stream->WriteV(std::span<const std::string_view>(views), {});
  if (via_views) {
    *views_total = *via_views;
  }
  *views_out = stream->written();
  co_return;
}

UVPP_TEST(stream, write_chain_matches_segment_writes_byte_for_byte) {
  auto loop = Loop::Create();
  CHECK_TRUE(loop != nullptr);
  auto pool = uvpp::ByteBufferPool::Create(4);
  MemoryStream stream({});
  std::string chain_out;
  std::string views_out;
  std::size_t chain_total = 0;
  std::size_t views_total = 0;
  UVPP_GO(loop.get(), WriteChainReport(&stream, pool.get(), &chain_out, &views_out, &chain_total,
                                       &views_total));
  loop->RunUntilIdle();
  CHECK_EQ(chain_total, std::string("header:payload-tail").size());
  CHECK_EQ(views_total, chain_total);
  CHECK_EQ(chain_out, std::string("header:payload-tail"));
  CHECK_EQ(views_out, chain_out);
}

UVPP_TEST(stream, read_slot_is_reused_across_reads) {
  LoopThread thread("uvpp.stream.slot.reuse");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accepted{0};
  std::atomic<int> written{0};
  std::atomic<int> status{-1};
  std::vector<std::string> chunks;
  std::vector<const void*> slots;
  Endpoint bound;
  std::shared_ptr<TcpListener> listener;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0), 4);
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), AcceptThenWrite(listener, 0, 3, std::string(64, 'r'), &accepted,
                                           &written));
  }));
  CHECK_TRUE(listener != nullptr);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_error = 0;
    auto client = Tcp::Create(thread.loop(), &create_error);
    if (!client) {
      return;
    }
    auto stream = TcpStream::Create(client);
    UVPP_GO(thread.loop(),
            ReadThreeChunksThroughTheSlot(client, stream, bound, &chunks, &slots, &status));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }, 10s));
  CHECK_EQ(status.load(), 0);
  CHECK_EQ(chunks.size(), static_cast<std::size_t>(3));
  for (const std::string& chunk : chunks) {
    CHECK_EQ(chunk.size(), static_cast<std::size_t>(64));
    CHECK_EQ(chunk, std::string(64, 'r'));
  }

  // 三次读看到的是同一个槽：地址不变，说明没有为每个 chunk 再造一个 IoSlot。
  CHECK_EQ(slots.size(), static_cast<std::size_t>(3));
  CHECK_TRUE(slots[0] != nullptr);
  CHECK_EQ(slots[0], slots[1]);
  CHECK_EQ(slots[1], slots[2]);

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  listener.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream, cancelled_read_reports_ecanceled_and_the_slot_rearms) {
  LoopThread thread("uvpp.stream.slot.cancel");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> accepted{0};
  std::atomic<int> written{0};
  std::atomic<int> first{-1};
  std::atomic<int> second{-1};
  std::string payload;
  Endpoint bound;
  std::shared_ptr<TcpListener> listener;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0), 4);
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    // 150 ms 之后才发：第一次读一定先停在槽上，取消才有东西可取消。
    UVPP_GO(thread.loop(),
            AcceptThenWrite(listener, 150, 1, std::string("late!"), &accepted, &written));
  }));
  CHECK_TRUE(listener != nullptr);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), CancelTheReadThenReadAgain(bound, &first, &second, &payload));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.load() != -1; }, 10s));
  CHECK_EQ(first.load(), static_cast<int>(UV_ECANCELED));
  // 槽受同一条流复用：上一条读被取消后必须能被下一条重新挂起并收数据。
  CHECK_EQ(second.load(), 0);
  CHECK_EQ(payload, std::string("late!"));

  CHECK_TRUE(thread.RunInLoopSync([&]() { listener->Close(); }));
  listener.reset();
  thread.Stop();
  thread.Join();
}
