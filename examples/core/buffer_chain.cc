// BufferChain 零拷贝链式视图与池水位演示（v3.57）。
// SPDX-License-Identifier: MIT
#include <cstdio>
#include <string>

#include <uvpp/core/buffer.h>

int main() {
  auto pool = uvpp::ByteBufferPool::Create(4);
  pool->SetWatermark(uvpp::ByteBufferPool::ClassCapacity(0), 0);
  auto head = pool->Acquire(16);
  head->Append("header:");
  auto body = pool->Acquire(16);
  body->Append("payload-body");

  uvpp::BufferChain chain(head);
  chain.Append(body, 0, 7);  // "payload"
  const auto iov = chain.BuildIoVec();
  std::printf("segments=%zu size=%zu iov=%zu text=%s watermark=%d events=%zu\n",
              chain.SegmentCount(), chain.Size(), iov.size(), chain.Flatten().c_str(),
              pool->OverWatermark() ? 1 : 0, pool->Snapshot().watermark_events);
  chain.Consume(7);
  const auto rest = chain.Flatten();
  if (rest != "payload") {
    std::fprintf(stderr, "unexpected remainder: %s\n", rest.c_str());
    return 1;
  }
  return 0;
}
