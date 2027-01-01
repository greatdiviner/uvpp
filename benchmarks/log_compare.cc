// 与 spdlog / quill 的同口径对比（`file_1t` 单线程消息落盘，200k 条 × 32 B）。
//
// 构建（两个竞品只作为 -I 路径，不进 submodule）：
//   cmake -DUVPP_BUILD_BENCHMARKS=ON -DUVPP_BENCH_COMPETITORS_DIR=/path/to/dir ..
//   其中 dir 下需要 `spdlog/include` 与 `quill/include`（`git clone --depth 1` 即可）。
//
// 口径（与 uvpp_bench_log 的 `file_1t` 一致，重点是**不要只量写循环**）：
//   - 三方都只写消息本身：uvpp `pattern="{message}"`、spdlog `set_pattern("%v")`、
//     quill `%(message)`，落盘字节数必须相同（这一版是 6 600 000 B，日志里会打印出来自校验）；
//   - 每轮重建 sink，5 轮取最好；
//   - **`loop` 与 `flush` 分两列打印**：异步日志库把成本挪到后台线程，只量 loop 会得出
//     "quill 只要 26 ns/条" 的结论，而把 200k 条真正写到盘上还要 6–12 ms；
//     uvpp 的环形 WAL 在 loop 内部就做背压，所以它的 loop 已经含着落盘成本。
//     判断"谁更快"看 `loop + flush`，判断"谁不阻塞调用线程"看 `flush`。

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_sinks.h>

#include <unistd.h>

#include <spdlog/spdlog.h>
#include <spdlog/async.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/pattern_formatter.h>

#include <quill/Backend.h>
#include <quill/Frontend.h>
#include <quill/LogMacros.h>
#include <quill/sinks/FileSink.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr int kRecords = 200000;
constexpr const char* kMessage = "order-12345 state=paid user=42  ";  // 32 B

double Ms(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

std::uint64_t DirBytes(const std::string& dir) {
  std::uint64_t total = 0;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    std::error_code se;
    if (e.is_regular_file(se)) total += e.file_size(se);
  }
  return total;
}

struct Result {
  double ms = 0.0;       // 写循环耗时（主口径）
  double flush_ms = 0.0; // 收尾刷盘耗时（单列，不混进主口径）
  std::uint64_t bytes = 0;
};

Result RunUvpp(const std::string& dir) {
  using uvpp::log::FileSink;
  using uvpp::log::Level;
  using uvpp::log::Logger;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  FileSink::Options o;
  o.directory = dir;
  o.module = "cmp";
  o.process = "worker";
  o.file_bytes = 1u << 30;  // 不轮转
  o.pattern = "{message}";  // 与竞品 "%v"/"%(message)" 同口径：只写消息本身
  o.quota_bytes = 0;
  auto created = FileSink::Create(o);
  if (!created) return {};
  auto sink = *created;
  Logger logger(Level::kTrace, sink.get());
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) (void)logger.Info("net.kcp", kMessage);
  const auto t1 = std::chrono::steady_clock::now();
  sink->Flush();
  const auto t2 = std::chrono::steady_clock::now();
  sink->Close();
  Result r;
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = DirBytes(dir);
  return r;
}

Result RunSpdlogSync(const std::string& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  const std::string path = dir + "/spdlog_sync.log";
  std::filesystem::create_directories(dir, ec);
  std::filesystem::create_directories(dir, ec);
  auto logger = spdlog::basic_logger_mt("cmp_sync_" + std::to_string(::getpid()), path, true);
  logger->set_pattern("%v");
  logger->set_level(spdlog::level::info);
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) logger->info("{}", kMessage);
  const auto t1 = std::chrono::steady_clock::now();
  logger->flush();
  const auto t2 = std::chrono::steady_clock::now();
  spdlog::drop(logger->name());
  std::this_thread::sleep_for(std::chrono::milliseconds(20));  // 让 sink 落盘
  Result r;
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = DirBytes(dir);
  return r;
}

Result RunSpdlogAsync(const std::string& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  const std::string path = dir + "/spdlog_async.log";
  std::filesystem::create_directories(dir, ec);
  std::filesystem::create_directories(dir, ec);
  // 每轮一个自有线程池：全局池被重新 init 时会把上一轮还没写出去的队列直接扔掉（量到 0 字节）。
  auto pool = std::make_shared<spdlog::details::thread_pool>(262144, 1);
  auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path, true);
  auto logger = std::make_shared<spdlog::async_logger>(
      "cmp_async_" + std::to_string(::getpid()), sink, std::move(pool),
      spdlog::async_overflow_policy::block);
  logger->set_pattern("%v");
  spdlog::register_logger(logger);
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) logger->info("{}", kMessage);
  const auto t1 = std::chrono::steady_clock::now();
  logger->flush();
  const auto t2 = std::chrono::steady_clock::now();
  spdlog::drop(logger->name());
  std::this_thread::sleep_for(std::chrono::milliseconds(20));  // 让 sink 落盘
  Result r;
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = DirBytes(dir);
  return r;
}

Result RunQuill(const std::string& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  static int seq = 0;
  ++seq;
  // 注意：quill 按 **logger 名** 缓存，重名会拿回第一轮那个已绑死旧 sink 的 logger，
  // 所以每轮的名字都必须唯一（否则 5 轮全写进第一轮的文件，字节数直接变成 0）。
  const std::string sink_name = dir + "/quill.log";
  auto sink = quill::Frontend::create_or_get_sink<quill::FileSink>(sink_name,
                                                                   []() {
                                                                     quill::FileSinkConfig cfg;
                                                                     cfg.set_open_mode('w');
                                                                     return cfg;
                                                                   }());
  quill::Logger* logger = quill::Frontend::create_or_get_logger(
      "cmp_quill_" + std::to_string(seq), std::move(sink),
      quill::PatternFormatterOptions{"%(message)"},
      // 这台 VM 的 TSC 不可靠（虚拟化下 TSC 会失真，历史记录见 docs/LOG-BENCHMARK.md），
      // 与 spdlog / uvpp 一样落到系统时钟源。
      quill::ClockSource::system());
  logger->set_log_level(quill::LogLevel::TraceL3);
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) LOG_INFO(logger, "{}", kMessage);
  const auto t1 = std::chrono::steady_clock::now();
  logger->flush_log();
  const auto t2 = std::chrono::steady_clock::now();
  // 后端是独立线程：flush_log 只保证"已提交"，落盘还要等它把缓冲写出去。
  // 这里最多等 2 s，等到文件大小不再变化为止（否则量到的字节数是假的）。
  std::uint64_t last = DirBytes(dir);
  for (int i = 0; i < 200 && last < static_cast<std::uint64_t>(kRecords) * 33; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const std::uint64_t now = DirBytes(dir);
    if (now == last && i > 5) break;
    last = now;
  }
  Result r;
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = last;
  return r;
}

template <typename Fn>
void Report(const char* name, Fn&& fn) {
  std::vector<double> v;
  std::vector<double> f;
  std::uint64_t bytes = 0;
  for (int round = 0; round < 5; ++round) {
    const Result r = fn("/tmp/cmp-" + std::string(name) + "-" + std::to_string(round));
    if (r.ms <= 0.0) {
      std::printf("%-16s FAILED (nothing written)\n", name);
      return;
    }
    v.push_back(r.ms);
    f.push_back(r.flush_ms);
    bytes = r.bytes;
  }
  std::sort(v.begin(), v.end());
  std::sort(f.begin(), f.end());
  std::printf("%-16s best %8.2f ms   median %8.2f ms   %6.1f ns/rec   flush %7.2f ms   %8llu B\n",
              name, v.front(), v[v.size() / 2], v.front() * 1e6 / kRecords, f.front(),
              static_cast<unsigned long long>(bytes));
}

}  // namespace

int main() {
  // 机器类与 calib 不打在这里：这两个数是"同一台机器同一时刻"的相对值，跨机器不可比。
  quill::Backend::start();
  std::printf("cmp  records=%d  message=32B  file sink, no rotation\n\n", kRecords);
  Report("uvpp", RunUvpp);
  Report("spdlog-sync", RunSpdlogSync);
  Report("spdlog-async", RunSpdlogAsync);
  Report("quill", RunQuill);
  return 0;
}
