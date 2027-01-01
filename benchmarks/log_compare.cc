// 与 spdlog / quill 的同口径对比：四个格子，全部 200k 条 × 32 B。
//
//   file        单线程写文件，只写消息本身，不轮转、不压缩
//   file_2t     同 file，但两个线程各写 100k 条、共用同一个 sink（查缓存行争用）
//   json        结构化 JSON 输出（三方各自的 JSON 形态，只比时间、不比字节）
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
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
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

// JSON 格子三方 schema 天生不同（键名、字段数、时间格式都不一样），字节数不可能像纯文本格子
// 那样逐字节对齐；能对齐的是**记录条数**——每个 sink 落下来的换行数必须正好 kRecords。
std::uint64_t DirLines(const std::string& dir) {
  std::uint64_t lines = 0;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    std::error_code se;
    if (!e.is_regular_file(se)) continue;
    const std::string path = e.path().string();
    if (path.find(".uvpp-wal.") != std::string::npos) continue;  // 未落盘侧车不算产物
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) continue;
    char buf[64 << 10];
    std::size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
      for (std::size_t i = 0; i < n; ++i) {
        if (buf[i] == '\n') ++lines;
      }
    }
    std::fclose(f);
  }
  return lines;
}

// 两个线程共用一个 sink 的起跑闸：让两边的写循环尽量重叠，而不是一前一后。
struct StartGate {
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  void ArriveAndWait() {
    ready.fetch_add(1, std::memory_order_acq_rel);
    while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
  }
  void WaitForBoth() {
    while (ready.load(std::memory_order_acquire) < 2) std::this_thread::yield();
  }
};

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
  if (cell == "json") {
    // schema 对齐到"真实 JSON 日志的最小集合"：时间 + 级别 + 正文。uvpp 用 `json_minimal`
    // （它还会带 tag，比竞品多一个字段，所以下面是按条比、不是按字节比）。
    o.json = true;
    o.json_minimal = true;
  }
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
  if (cell == "file_2t") {
    // 同一个 sink、两个 Logger（Logger 是薄包装，绑同一个 sink 就是把锁争用全暴露出来）。
    constexpr int kPerThread = kRecords / 2;
    StartGate gate;
    std::thread a([&] {
      Logger logger(Level::kTrace, sink.get());
      gate.ArriveAndWait();
      for (int i = 0; i < kPerThread; ++i) (void)logger.Info("net.kcp", kMessage);
    });
    std::thread b([&] {
      Logger logger(Level::kTrace, sink.get());
      gate.ArriveAndWait();
      for (int i = 0; i < kPerThread; ++i) (void)logger.Info("net.kcp", kMessage);
    });
    gate.WaitForBoth();
    const auto t0 = std::chrono::steady_clock::now();
    gate.go.store(true, std::memory_order_release);
    a.join();
    b.join();
    const auto t1 = std::chrono::steady_clock::now();
    sink->Flush();
    const auto t2 = std::chrono::steady_clock::now();
    sink->Close();
    r.ms = Ms(t0, t1);
    r.flush_ms = Ms(t1, t2);
    r.bytes = DirBytes(dir);
    return r;
  }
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
  if (cell == "json") {
    // spdlog 的 JSON 就是 pattern：没有 schema、没有转义保证，格式化在调用线程完成。
    logger->set_pattern(R"json({"t":"%Y-%m-%dT%H:%M:%S.%e","level":"%l","msg":"%v"})json");
  }
  logger->set_level(spdlog::level::info);
  if (cell == "flush_each") logger->flush_on(spdlog::level::info);

  Result r;
  if (cell == "file_2t") {
    constexpr int kPerThread = kRecords / 2;
    StartGate gate;
    auto* shared = logger.get();  // _mt sink：spdlog 的线程安全就是一把全局 sink 锁
    std::thread a([&] {
      gate.ArriveAndWait();
      for (int i = 0; i < kPerThread; ++i) shared->info("{}", kMessage);
    });
    std::thread b([&] {
      gate.ArriveAndWait();
      for (int i = 0; i < kPerThread; ++i) shared->info("{}", kMessage);
    });
    gate.WaitForBoth();
    const auto t0 = std::chrono::steady_clock::now();
    gate.go.store(true, std::memory_order_release);
    a.join();
    b.join();
    const auto t1 = std::chrono::steady_clock::now();
    logger->flush();
    const auto t2 = std::chrono::steady_clock::now();
    spdlog::drop(name);
    r.ms = Ms(t0, t1);
    r.flush_ms = Ms(t1, t2);
    r.bytes = DirBytes(dir);
    return r;
  }

  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) logger->info("{}", kMessage);
  const auto t1 = std::chrono::steady_clock::now();
  logger->flush();
  const auto t2 = std::chrono::steady_clock::now();
  spdlog::drop(name);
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
      logger_name, sink, quill::PatternFormatterOptions{"%(message)"},
      // 这台 VM 的 TSC 在虚拟化下失真（历史记录见 docs/LOG-BENCHMARK.md），落到系统时钟源。
      quill::ClockSource::system());
  logger->set_log_level(quill::LogLevel::TraceL3);

  Result r;
  if (cell == "json") {
    // quill 的 JSON 同样是 pattern（格式化在 backend 线程），schema 与 spdlog/uvpp 各不相同。
    std::shared_ptr<quill::Sink> json_sink = quill::Frontend::create_or_get_sink<quill::FileSink>(
        dir + "/quill.json.log", [] {
          quill::FileSinkConfig cfg;
          cfg.set_open_mode('w');
          return cfg;
        }());
    quill::Logger* jlog = quill::Frontend::create_or_get_logger(
        logger_name + "_json", std::move(json_sink),
        quill::PatternFormatterOptions{R"json({"t":"%(time)","level":"%(log_level)","msg":"%(message)"})json"},
        quill::ClockSource::system());
    jlog->set_log_level(quill::LogLevel::TraceL3);
    const auto jt0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kRecords; ++i) LOG_INFO(jlog, "{}", kMessage);
    const auto jt1 = std::chrono::steady_clock::now();
    jlog->flush_log();
    const auto jt2 = std::chrono::steady_clock::now();
    r.ms = Ms(jt0, jt1);
    r.flush_ms = Ms(jt1, jt2);
    r.bytes = DirBytes(dir);
    return r;
  }
  if (cell == "file_2t") {
    // quill 的线程模型是"每线程一个 Logger，共用一个 Sink"，所以这里给两个 Logger。
    quill::Logger* second = quill::Frontend::create_or_get_logger(
        logger_name + "_b", sink, quill::PatternFormatterOptions{"%(message)"},
        quill::ClockSource::system());
    second->set_log_level(quill::LogLevel::TraceL3);
    constexpr int kPerThread = kRecords / 2;
    StartGate gate;
    std::thread a([&] {
      gate.ArriveAndWait();
      for (int i = 0; i < kPerThread; ++i) LOG_INFO(logger, "{}", kMessage);
    });
    std::thread b([&] {
      gate.ArriveAndWait();
      for (int i = 0; i < kPerThread; ++i) LOG_INFO(second, "{}", kMessage);
    });
    gate.WaitForBoth();
    const auto t0 = std::chrono::steady_clock::now();
    gate.go.store(true, std::memory_order_release);
    a.join();
    b.join();
    const auto t1 = std::chrono::steady_clock::now();
    logger->flush_log();
    second->flush_log();
    const auto t2 = std::chrono::steady_clock::now();
    r.ms = Ms(t0, t1);
    r.flush_ms = Ms(t1, t2);
    r.bytes = DirBytes(dir);
    return r;
  }

  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) {
    LOG_INFO(logger, "{}", kMessage);
    if (cell == "flush_each") logger->flush_log();
  }
  const auto t1 = std::chrono::steady_clock::now();
  logger->flush_log();
  const auto t2 = std::chrono::steady_clock::now();
  r.ms = Ms(t0, t1);
  r.flush_ms = Ms(t1, t2);
  r.bytes = DirBytes(dir);
  return r;
}

using Runner = Result (*)(const std::string&, const std::string&);

/// 细粒度时钟单次成本（ns）：取 20k 次的平均值，用来判断本机是否还在走 vDSO 快路径。
constexpr double kClockSanityNs = 200.0;  ///< 细时钟超过这个就当本机不可比

double ProbeFineClockNanos() {
  constexpr int kIters = 20000;
  struct timespec ts {};
  std::int64_t acc = 0;
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kIters; ++i) {
    ::clock_gettime(CLOCK_REALTIME, &ts);
    acc += ts.tv_nsec;
  }
  const auto t1 = std::chrono::steady_clock::now();
  volatile std::int64_t sink = acc;  // 防止累加被优化掉
  (void)sink;
  return std::chrono::duration<double, std::nano>(t1 - t0).count() / kIters;
}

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
  // 自校验：`file`/`file_2t`/`flush_each` 三个格子磁盘上必须正好是 6 600 000 B（200k × 33 B），
  // 少一个字节就是丢了记录，数字不可用。`quota_gzip` 不适用——滚动/配额场景下磁盘字节本来就
  // 被上限（spdlog/quill 16 × 256 KiB、uvpp 4 MiB 配额 + gzip）压着，字节数少是设计。
  // `json` 只对齐条数：三方 schema 不同，字节数不可比（见文件头注释）。
  const std::string c = cell;
  const std::string last_dir = "/tmp/cmp-" + c + "-" + std::string(name) + "-4";
  if (c == "json") {
    const std::uint64_t lines = DirLines(last_dir);
    if (lines != static_cast<std::uint64_t>(kRecords)) warn = "  ⚠ 条数不符，数字不可用";
  } else if (c != "console" && c != "quota_gzip" && bytes != static_cast<std::uint64_t>(kRecords) * 33) {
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
  // 节拍源自检：竞品（spdlog / quill）每条记录都要取一次细粒度时钟，而某些虚拟化环境里
  // clock_gettime(REALTIME) 会退回 trap 到宿主（实测 4 µs/次，粗时钟仍 5 ns/次）——那时竞品的
  // "每记录成本" 里绝大部分是时钟，不是日志库。这个数必须打出来并给判定，否则表格会在一次
  // 云主机重启后悄悄变成假数据。
  const double clock_ns = ProbeFineClockNanos();
  std::fprintf(stderr, "cmp  records=%d  message=32B  shard=256KiB  quota=4MiB  fine_clock=%.0f ns/call\n",
               kRecords, clock_ns);
  if (clock_ns > kClockSanityNs) {
    std::fprintf(stderr,
                 "\n  ⚠ 本机细粒度时钟 %.0f ns/次（>%.0f）：竞品每条记录都要取它，"
                 "三个数字不再可比，请换到有 vDSO 快路径的机器取数。\n"
                 "    uvpp 默认用粗时钟（ClockSource::kCoarse），这一格不受影响。\n\n",
                 clock_ns, kClockSanityNs);
  }
  std::fprintf(stderr, "\n");
  struct Cell {
    const char* name;
    bool async_spdlog;
  };
  const Cell cells[] = {{"file", true},
                        {"file_2t", false},
                        {"json", false},
                        {"flush_each", true},
                        {"console", false},
                        {"quota_gzip", false}};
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
