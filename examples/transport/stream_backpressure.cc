// The write path: pooled buffers, a vectored write, and the high-water mark that
// bounds memory when several producers write to one slow peer.
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::ByteBuffer;
using uvpp::ByteBufferPool;
using uvpp::Endpoint;
using uvpp::JoinHandle;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Spawn;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::WaitGroup;

constexpr std::size_t kPerWriter = 1024 * 1024;  // each producer sends 1 MiB
constexpr std::size_t kWriters = 4;              // four producers on one stream
constexpr std::size_t kSlice = 64 * 1024;        // one write per 64 KiB slice
constexpr std::size_t kWatermark = 256 * 1024;   // stop feeding above this

/// Reads far slower than the producers write, so the kernel eventually refuses
/// bytes and the write queue starts to grow - the situation the mark exists for.
Task<void> SlowReader(std::shared_ptr<Stream> stream, const std::size_t want,
                      std::atomic<std::size_t>* received, std::atomic<int>* finished) {
  UVPP_DEFER(stream->Close());
  std::size_t total = 0;
  while (total < want) {
    auto chunk = co_await stream->Read();
    if (!chunk || chunk->empty()) {
      break;  // EOF or error: the producer is done either way
    }
    total += chunk->size();
    received->store(total);
    co_await uvpp::SleepFor(1ms);
  }
  finished->store(1);
}

Task<void> ServeOne(std::shared_ptr<uvpp::Listener> listener, std::atomic<std::size_t>* received,
                    std::atomic<int>* finished) {
  auto connection = co_await listener->Accept();
  if (!connection) {
    finished->store(1);
    co_return;
  }
  UVPP_GO(Loop::Current(), SlowReader(*connection, kWriters * kPerWriter, received, finished));
}

/// Watches the queue while the producers run: the peak is what the watermark is
/// supposed to bound, so the example measures it instead of asserting it.
Task<void> Sampler(std::shared_ptr<Stream> stream, std::atomic<std::size_t>* peak,
                   std::atomic<int>* stop) {
  while (stop->load() == 0) {
    const std::size_t queued = stream->WriteQueueSize();
    std::size_t seen = peak->load();
    while (queued > seen && !peak->compare_exchange_weak(seen, queued)) {
    }
    co_await uvpp::SleepFor(1ms);
  }
}

/// One producer: borrows a pooled body and writes it in slices.
///
/// Every slice is `WriteShared` - the request keeps the pooled buffer alive, so
/// there is one copy into the pool and zero copies after that. `Write` suspends
/// this coroutine (not the loop) while the queue is above the high-water mark,
/// which is what keeps four producers from turning into 4 MiB of queued memory.
Task<void> Producer(std::shared_ptr<Stream> stream, std::shared_ptr<ByteBuffer> body,
                    std::atomic<std::size_t>* sent, std::atomic<int>* failed, WaitGroup* group) {
  UVPP_DEFER(group->Done());
  const std::string_view bytes(body->Data(), body->Size());
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const std::size_t len = std::min(kSlice, bytes.size() - offset);
    auto written = co_await stream->WriteShared(body, bytes.substr(offset, len));
    if (!written) {
      failed->store(written.error());
      co_return;
    }
    offset += len;
    sent->fetch_add(len);
  }
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }

  std::atomic<std::size_t> received{0};
  std::atomic<std::size_t> peak_queue{0};
  std::atomic<int> reader_done{0};
  std::atomic<int> stop_sampler{0};
  std::atomic<int> ok{0};

  auto main_task = [&]() -> Task<void> {
    auto listening = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!listening) {
      std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listening.error()).c_str());
      co_return;
    }
    std::shared_ptr<TcpListener> server = *listening;
    const Endpoint bound = server->handle()->Local();
    std::printf("write path demo: %zu producers x %zu KiB, watermark %zu KiB\n", kWriters,
                kPerWriter / 1024, kWatermark / 1024);
    UVPP_GO(Loop::Current(), ServeOne(server, &received, &reader_done));

    int error = 0;
    auto socket = Tcp::Create(Loop::Current(), &error);
    if (!socket) {
      std::fprintf(stderr, "socket: %s\n", uvpp::StrError(error != 0 ? error : UV_EINVAL).c_str());
      server->Close();
      Loop::Current()->Stop();
      co_return;
    }
    auto connected = co_await uvpp::ConnectTo(socket.get(), bound);
    if (!connected) {
      std::fprintf(stderr, "connect: %s\n", uvpp::StrError(connected.error()).c_str());
      socket->Close();
      server->Close();
      Loop::Current()->Stop();
      co_return;
    }
    std::shared_ptr<Stream> stream = TcpStream::Create(socket);
    stream->SetWriteHighWatermark(kWatermark);

    JoinHandle sampler = Spawn(Loop::Current(), Sampler(stream, &peak_queue, &stop_sampler));

    // Four producers, four pooled bodies: each buffer is borrowed from the pool,
    // handed to the write requests as a shared owner, and recycled when the last
    // request finishes with it.
    std::atomic<std::size_t> sent{0};
    std::atomic<int> failed{0};
    WaitGroup group;
    for (std::size_t i = 0; i < kWriters; ++i) {
      auto body = ByteBufferPool::Default()->Acquire(kPerWriter);
      body->Resize(kPerWriter);
      std::memset(body->Data(), static_cast<int>('a' + (i % 26)), kPerWriter);
      group.Add(1);
      // Fire and forget: the WaitGroup, not the handle, is what we join on.
      (void)Spawn(Loop::Current(), Producer(stream, std::move(body), &sent, &failed, &group));
    }
    co_await group;

    stop_sampler.store(1);
    co_await sampler;  // the sampler borrows the stream: join before closing

    // "Everything was handed to the kernel" and "the queue is empty" are different
    // statements; Drain is how the second one is waited for.
    auto drained = co_await stream->Drain(0);
    std::printf("  sent %zu bytes, failed=%d, drained=%s, peak queue %zu KiB (watermark %zu KiB)\n",
                sent.load(), failed.load(), drained ? "yes" : "no", peak_queue.load() / 1024,
                kWatermark / 1024);

    for (int i = 0; i < 1000 && reader_done.load() == 0; ++i) {
      co_await uvpp::SleepFor(5ms);
    }
    std::printf("  peer received %zu KiB\n", received.load() / 1024);
    ok.store(drained && failed.load() == 0 && sent.load() == kWriters * kPerWriter &&
                     received.load() == kWriters * kPerWriter
                 ? 1
                 : 0);
    stream->Close();
    server->Close();
    Loop::Current()->Stop();
  };
  UVPP_GO(loop.get(), main_task());
  loop->Run();
  std::printf("%s\n", ok.load() == 1 ? "done" : "failed");
  return ok.load() == 1 ? 0 : 1;
}
