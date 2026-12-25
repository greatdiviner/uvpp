// uvpp::trace + uvpp::stall::Watchdog 演示（v3.60）。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <iostream>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

int main() {
  uvpp::trace::Recorder recorder;
  const uvpp::trace::TraceId root = uvpp::trace::TraceId::Generate();

  // 节点 A：生成 trace，写入本地日志，再通过 HTTP 头传给 B。
  {
    uvpp::trace::Scope scope(root);
    recorder.Log("A", "accept request");
  }
  uvpp::trace::Carrier headers;
  uvpp::trace::Inject(root, &headers);

  // 节点 B：从文本头提取，再写入 TLV 字段传给 C。
  const uvpp::trace::TraceId at_b = uvpp::trace::Extract(headers);
  {
    uvpp::trace::Scope scope(at_b);
    recorder.Log("B", "route to backend");
  }
  std::string body;
  uvpp::tlv::Writer writer(&body);
  writer.WriteString(1, "payload");
  uvpp::trace::WriteField(&writer, at_b);
  auto map = uvpp::tlv::Map::Parse(body);
  if (!map) {
    std::cerr << "tlv parse failed\n";
    return 1;
  }
  const uvpp::trace::TraceId at_c = uvpp::trace::ReadField(*map);
  {
    uvpp::trace::Scope scope(at_c);
    recorder.Log("C", "handler done");
  }
  const auto events = recorder.ForTrace(root);
  std::cout << "trace=" << root.ToHex() << " events=" << events.size() << "\n";
  for (const auto& event : events) std::cout << "  " << event.node << ": " << event.message << "\n";

  // Watchdog：在 loop 上正常运行一段时间，读取心跳与存活协程帧计数。
  uvpp::LoopThread thread("uvpp.example.trace_watchdog");
  if (thread.Start() != 0) return 1;
  uvpp::stall::WatchdogOptions options;
  options.stall_threshold = 100ms;
  options.poll_interval = 10ms;
  std::shared_ptr<uvpp::stall::Watchdog> watchdog;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stall::Watchdog::Create(thread.loop(), options);
    if (created) {
      watchdog = *created;
      (void)watchdog->Start();
    }
  });
  std::this_thread::sleep_for(80ms);
  if (watchdog) {
    const auto stats = watchdog->stats();
    std::cout << "watchdog beats=" << stats.loop_beats << " stalls=" << stats.stalls
              << " live_coroutines=" << stats.live_coroutines << "\n";
    thread.RunInLoopSync([&]() { watchdog->Stop(); });
  }
  thread.Stop();
  thread.Join();
  return events.size() == 3 ? 0 : 1;
}
