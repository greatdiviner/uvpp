// 与 spdlog / quill 的同口径对比：四个格子，全部 200k 条 × 32 B。
//
//   file        单线程写文件，只写消息本身，不轮转、不压缩
//   flush_each  同 file，但每条记录之后都要求"已经交给文件系统"
//   console     输出到标准输出的 Sink（进程 stdout 重定向到 /dev/null，只量库的开销）
//   quota_gzip  小分片 + 配额上限 + 旧文件 gzip 归档（竞品没有"配额 + 压缩"，取最接近的滚动文件）
//
// 构建（竞品只作为 -I 路径，不进 submodule）：
//   cmake -DUVPP_BUILD_BENCHMARKS=ON -DUVPP_BENCH_COMPETITORS_DIR=/path/to/dir ..
//   dir 下需要 `spdlog/include` 与 `quill/include`（`git clone --depth 1` 即可）。
//
// 口径（重点是**不要只量写循环**）：
//   - 每个格子三方都只写消息本身：uvpp `pattern="{message}"`、spdlog `set_pattern("%v")`、
//     quill `%(message)`；结果行会打印落盘字节数，必须相同才可比（脚本自校验）；
//   - 每轮重建 sink，5 轮取最好；
//   - **`loop` 与 `flush` 分两列**：异步日志库把成本挪到后台线程，只量 loop 会得出
//     "quill 只要 14 ns/条" 的结论，而把 200k 条真正写到盘上还要 6–12 ms；uvpp 的环形 WAL
//     在 loop 内部就背压，所以它的 loop 已经含着落盘成本。看"谁更快"用 loop+flush，
//     看"谁不阻塞调用线程"看 flush。
//   - 结论行只在这台机器这次运行内有效，跨机器跨时间不可比（见 docs/LOG-BENCHMARK.md）。
#include <uvpp/observability/log.h>
#include <uvpp/observability/log_sinks.h>

#include <spdlog/spdlog.h>
#include <spdlog/async.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_sinks.h>

#include <quill/Backend.h>
#include <quill/Frontend.h>
#include <quill/LogMacros.h>
#include <quill/sinks/ConsoleSink.h>
#include <quill/sinks/FileSink.h>
#include <quill/sinks/RotatingFileSink.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kRecords = 200000;
constexpr const char* kMessage = "order-12345 state=paid user=42  ";  // 32 B
constexpr std::size_t kShardBytes = 256u << 10;
constexpr std::size_t kQuotaBytes = 4u << 20;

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
  double ms = 0.0;        // 写循环（主口径的一半）
  double flush_ms = 0.0;  // 收尾：把"已受理"变成"已落盘"
  std::uint64_t bytes = 0;
};

// ---------------------------------------------------------------- uvpp

Result RunUvpp(const std::string& dir, const std::string& cell) {
  using uvpp::log::ConsoleSink;
  using uvpp::log::FileSink;
  using uvpp::log::Level;
  using uvpp::log::Logger;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);

  Result r;
  if (cell == "console") {
    static std::FILE* devnull = std::fopen("/dev/null", "w");
    ConsoleSink::Options o;
    o.pattern = "{message}";
    o.stream_override = devnull;
    o.color = uvpp::log::ColorMode::kNever;
    auto created = ConsoleSink::Create(o);
    if (!created) return r;
    auto sink = *created;
    Logger logger(Level::kTrace, sink.get());
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kRecords; ++i) (void)logger.Info("net.kcp", kMessage);
    const auto t1 = std::chrono::steady_clock::now();
    sink->Flush();
    const auto t2 = std::chrono::steady_clock::now();
    r.ms = Ms(t0, t1);
    r.flush_ms = Ms(t1, t2);
    return r;
  }

  FileSink::Options o;
  o.directory = dir;
  o.module = "cmp";
  o.process = "worker";
  o.pattern = "{message}";
  o.quota_bytes = 0;
  o.compress_old = false;
  o.async_compress = false;
  o.file_bytes = 1u << 30;  // 不轮转
  if (cell == "flush_each") o.flush_each = true;
  if (cell == "quota_gzip") {
    // 配额比正文小：一定要真的压缩归档，而不是"写满就停"。
    o.file_bytes = kShardBytes;
    o.quota_bytes = kQuotaBytes;
    o.compress_old = true;
    o.async_compress = true;
    o.archive_format = uvpp::log::ArchiveFormat::kGzip;
    o.max_archives = 4;
    o.flush_interval = std::chrono::milliseconds(50);
  }
  auto created = FileSink::Create(o);
  if (!created) return r;
  auto sink = *created;
  Logger logger(Level::kTrace, sink.get());
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) (void)logger.Info("net.kcp", kMessage);
  const auto t1 = std::chrono::steady_clock::now();
  sink->Flush();
  const auto t2 = std::chrono::steady_clock::now();
  sink->Close();
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = DirBytes(dir);
  return r;
}

// -------------------------------------------------------------- spdlog

Result RunSpdlogSync(const std::string& dir, const std::string& cell) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  const std::string name = "cmp_sync_" + std::to_string(::getpid());

  std::shared_ptr<spdlog::logger> logger;
  std::string path;
  if (cell == "console") {
    // stdout_sink 与库自带控制台路径等价；进程 stdout 已整体重定向到 /dev/null。
    logger = std::make_shared<spdlog::logger>(name,
                                              std::make_shared<spdlog::sinks::stdout_sink_mt>());
    spdlog::register_logger(logger);
  } else if (cell == "quota_gzip") {
    // spdlog 没有"配额 + 压缩"，取最接近的滚动文件：256 KiB × 16 个备份。
    path = dir + "/spdlog_rot.log";
    logger = std::make_shared<spdlog::logger>(
        name, std::make_shared<spdlog::sinks::rotating_file_sink_mt>(path, kShardBytes, 16));
    spdlog::register_logger(logger);
  } else {
    path = dir + "/spdlog.log";
    logger = std::make_shared<spdlog::logger>(name,
                                              std::make_shared<spdlog::sinks::basic_file_sink_mt>(
                                                  path, true));
    spdlog::register_logger(logger);
  }
  logger->set_pattern("%v");
  logger->set_level(spdlog::level::info);
  if (cell == "flush_each") logger->flush_on(spdlog::level::info);

  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) logger->info("{}", kMessage);
  const auto t1 = std::chrono::steady_clock::now();
  logger->flush();
  const auto t2 = std::chrono::steady_clock::now();
  spdlog::drop(name);
  Result r;
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = DirBytes(dir);
  return r;
}

Result RunSpdlogAsync(const std::string& dir, const std::string& cell) {
  if (cell != "file" && cell != "flush_each") return {};  // 异步语义与这两格不对应
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  const std::string path = dir + "/spdlog_async.log";
  // 每轮一个自有线程池：全局池被重新 init 时会把上一轮没写出去的队列直接扔掉（量到 0 字节）。
  auto pool = std::make_shared<spdlog::details::thread_pool>(262144, 1);
  auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path, true);
  auto logger = std::make_shared<spdlog::async_logger>(
      "cmp_async_" + std::to_string(::getpid()), sink, std::move(pool),
      spdlog::async_overflow_policy::block);
  logger->set_pattern("%v");
  spdlog::register_logger(logger);
  if (cell == "flush_each") logger->flush_on(spdlog::level::info);

  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) logger->info("{}", kMessage);
  const auto t1 = std::chrono::steady_clock::now();
  logger->flush();
  const auto t2 = std::chrono::steady_clock::now();
  spdlog::drop(logger->name());
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  Result r;
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = DirBytes(dir);
  return r;
}

// --------------------------------------------------------------- quill

Result RunQuill(const std::string& dir, const std::string& cell) {
  // quill 没有"每条记录都保证落盘"的模式：唯一等价做法是每条都调 flush_log()，实测约 0.5 ms/条
  // （200k 条要接近 2 分钟，其中每次都是一次提交 + fsync），拿它当竞品数字是误导，直接标 n/a。
  if (cell == "flush_each") return {};
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  // quill 按 **logger 名** 缓存：重名会拿回第一轮那个绑死旧 sink 的 logger（5 轮全写进第一轮
  // 的文件、字节数直接变 0），所以每轮名字必须唯一。
  static int seq = 0;
  ++seq;
  const std::string logger_name = "cmp_quill_" + std::to_string(seq);

  std::shared_ptr<quill::Sink> sink;
  if (cell == "console") {
    sink = quill::Frontend::create_or_get_sink<quill::ConsoleSink>("quill_console_" + std::to_string(seq));
  } else if (cell == "quota_gzip") {
    // quill 也没有"配额 + 压缩"，取最接近的滚动文件（同样的 256 KiB）。
    quill::RotatingFileSinkConfig cfg;
    cfg.set_open_mode('w');
    cfg.set_rotation_max_file_size(kShardBytes);
    cfg.set_max_backup_files(16);
    sink = quill::Frontend::create_or_get_sink<quill::RotatingFileSink>(dir + "/quill_rot.log", cfg);
  } else {
    quill::FileSinkConfig cfg;
    cfg.set_open_mode('w');
    sink = quill::Frontend::create_or_get_sink<quill::FileSink>(dir + "/quill.log", cfg);
  }

  quill::Logger* logger = quill::Frontend::create_or_get_logger(
      logger_name, std::move(sink), quill::PatternFormatterOptions{"%(message)"},
      // 这台 VM 的 TSC 在虚拟化下失真（历史记录见 docs/LOG-BENCHMARK.md），落到系统时钟源。
      quill::ClockSource::system());
  logger->set_log_level(quill::LogLevel::TraceL3);

  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) {
    LOG_INFO(logger, "{}", kMessage);
    if (cell == "flush_each") logger->flush_log();
  }
  const auto t1 = std::chrono::steady_clock::now();
  logger->flush_log();
  const auto t2 = std::chrono::steady_clock::now();
  Result r;
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = DirBytes(dir);
  return r;
}

using Runner = Result (*)(const std::string&, const std::string&);

void Report(const char* cell, const char* name, Runner fn) {
  std::vector<double> v;
  std::vector<double> f;
  std::uint64_t bytes = 0;
  for (int round = 0; round < 5; ++round) {
    const Result r = fn("/tmp/cmp-" + std::string(cell) + "-" + std::string(name) + "-" +
                            std::to_string(round), cell);
    if (r.ms <= 0.0) {
      std::fprintf(stderr, "%-12s %-14s n/a\n", cell, name);
      return;
    }
    v.push_back(r.ms);
    f.push_back(r.flush_ms);
    bytes = r.bytes;
  }
  std::sort(v.begin(), v.end());
  std::sort(f.begin(), f.end());
  const char* warn = "";
  // 自校验：`file`/`flush_each` 两个格子磁盘上必须正好是 6 600 000 B（200k × 33 B），
  // 少一个字节就是丢了记录，数字不可用。`quota_gzip` 不适用——滚动/配额场景下磁盘字节本来就
  // 被上限（spdlog/quill 16 × 256 KiB、uvpp 4 MiB 配额 + gzip）压着，字节数少是设计。
  const std::string c = cell;
  if (c != "console" && c != "quota_gzip" && bytes != static_cast<std::uint64_t>(kRecords) * 33) {
    warn = "  ⚠ 字节不足，已丢记录，数字不可用";
  }
  std::fprintf(stderr, "%-12s %-14s loop %8.2f ms  flush %7.2f ms  total %8.2f ms  %6.1f ns/rec  %9llu B%s\n",
               cell, name, v.front(), f.front(), v.front() + f.front(),
               v.front() * 1e6 / kRecords, static_cast<unsigned long long>(bytes), warn);
}

}  // namespace

int main(int argc, char** argv) {
  // 结果一律走 stderr：console 格子会把 stdout 写满（且整体重定向到 /dev/null）。
  if (::dup2(::open("/dev/null", O_WRONLY), STDOUT_FILENO) < 0) return 1;
  const std::string only = argc > 1 ? argv[1] : "";
  quill::Backend::start();
  std::fprintf(stderr, "cmp  records=%d  message=32B  shard=256KiB  quota=4MiB\n\n", kRecords);
  struct Cell {
    const char* name;
    bool async_spdlog;
  };
  const Cell cells[] = {{"file", true}, {"flush_each", true}, {"console", false}, {"quota_gzip", false}};
  for (const Cell& c : cells) {
    if (!only.empty() && only != c.name) continue;
    Report(c.name, "uvpp", RunUvpp);
    Report(c.name, "spdlog-sync", RunSpdlogSync);
    if (c.async_spdlog) Report(c.name, "spdlog-async", RunSpdlogAsync);
    Report(c.name, "quill", RunQuill);
    std::fprintf(stderr, "\n");
  }
  return 0;
}
