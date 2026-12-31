// uvpp::log 统一日志抽象与可替换 Sink（v3.61）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/observability/log.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

namespace {

using uvpp::log::Level;
using uvpp::log::Logger;
using uvpp::log::MemorySink;
using uvpp::log::Record;
using uvpp::log::Sink;

struct FailingSink final : Sink {
  std::atomic<int> calls{0};
  int Write(const Record&) noexcept override {
    calls.fetch_add(1);
    return UV_EIO;
  }
};

}  // namespace

UVPP_TEST(log, inline_default_text_matches_generic_format) {
  // 头文件内联渲染必须与通用 `TextFormatter::FormatDefaultFast` 逐字节一致（时间戳除外）。
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
                        ("uvpp-inline-" + std::to_string(static_cast<long long>(uv_os_getpid())));
  fs::remove_all(base);
  auto make = [&](const char* name) {
    uvpp::log::FileSink::Options opts;
    opts.directory = (base / name).string();
    opts.quota_bytes = 1u << 20;
    opts.file_bytes = 1u << 20;
    opts.compress_old = false;
    opts.flush_each = true;
    return uvpp::log::FileSink::Create(opts);
  };
  auto fast = make("fast");
  auto generic = make("generic");
  CHECK_TRUE(fast);
  CHECK_TRUE(generic);
  if (!fast || !generic) {
    fs::remove_all(base);
    return;
  }
  struct Case {
    bool warn;
    std::string tag;
    std::string msg;
  };
  const std::vector<Case> cases = {
      {false, "net.kcp", "payload"},
      {false, "a", std::string(400, 'x')},
      {true, "mod.sub", ""},
      {true, "t", "space and tab\there"},
  };
  uvpp::log::Logger logger(uvpp::log::Level::kTrace, (*fast).get());
  uvpp::log::Sink* raw = (*generic).get();
  for (const auto& c : cases) {
    if (c.warn) {
      logger.Warn(c.tag, c.msg);
    } else {
      logger.Info(c.tag, c.msg);
    }
    uvpp::log::Record rec;
    rec.level = c.warn ? uvpp::log::Level::kWarn : uvpp::log::Level::kInfo;
    rec.tag = c.tag.c_str();
    rec.message = c.msg;
    raw->Write(rec);
  }
  logger.Flush();
  raw->Flush();
  auto lines = [](const fs::path& dir) {
    std::string all;
    for (const auto& entry : fs::directory_iterator(dir)) {
      if (!entry.is_regular_file()) continue;
      std::ifstream in(entry.path(), std::ios::binary);
      all.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const std::size_t nul = all.find('\0');
    if (nul != std::string::npos) all.resize(nul);
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < all.size()) {
      const std::size_t eol = all.find('\n', pos);
      if (eol == std::string::npos) break;
      out.push_back(all.substr(pos, eol - pos));
      pos = eol + 1;
    }
    return out;
  };
  const auto fast_lines = lines(base / "fast");
  const auto generic_lines = lines(base / "generic");
  fs::remove_all(base);
  CHECK_EQ(fast_lines.size(), cases.size());
  CHECK_EQ(generic_lines.size(), cases.size());
  const std::size_t kTimestamp = 23;  // "YYYY-MM-DD HH:MM:SS.mmm"
  for (std::size_t i = 0; i < fast_lines.size() && i < generic_lines.size(); ++i) {
    CHECK_TRUE(fast_lines[i].size() > kTimestamp);
    CHECK_TRUE(generic_lines[i].size() > kTimestamp);
    if (fast_lines[i].size() <= kTimestamp || generic_lines[i].size() <= kTimestamp) continue;
    CHECK_EQ(fast_lines[i].substr(kTimestamp), generic_lines[i].substr(kTimestamp));
  }
}

UVPP_TEST(log, adaptive_reserve_keeps_tail_records_intact) {
  // 快路径的“预留量”等于上一条的实际长度：短记录之后紧跟一条长记录时，
  // 空间预检按短长度通过、渲染容量被夹到剩余配额，长记录可能不够放。
  // 要求：所有行完整、按顺序、无截断，长记录不得越界写坏后续内容。
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
                       ("uvpp-reserve-" + std::to_string(static_cast<long long>(uv_os_getpid())));
  fs::remove_all(dir);
  uvpp::log::FileSink::Options opts;
  opts.directory = dir.string();
  opts.quota_bytes = 4u << 20;
  opts.file_bytes = 1u << 20;
  opts.compress_old = false;
  opts.flush_each = true;
  const std::size_t kLong = 3000;
  const std::string long_body(kLong, 'L');
  auto created = uvpp::log::FileSink::Create(opts);
  CHECK_TRUE(created);
  if (!created) return;
  auto sink = *created;
  uvpp::log::Logger logger(uvpp::log::Level::kTrace, sink.get());
  // 总量约 470 KB（`file_bytes` 1 MB），不刻意填满；归档文件按 `file_bytes` 预分配。
  const int kRounds = 150;
  for (int i = 0; i < kRounds; ++i) {
    logger.Info("net.io", "S" + std::to_string(i));       // 短记录
    logger.Info("net.io", "L" + std::to_string(i) + long_body);  // 长记录
  }
  sink->Flush();
  std::string all;
  for (const auto& entry : fs::directory_iterator(dir)) {
    if (!entry.is_regular_file()) continue;
    std::ifstream in(entry.path(), std::ios::binary);
    all.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  fs::remove_all(dir);
  // 归档文件按 `file_bytes` 预分配，尾部是 0 填充：只保留到第一个 0 为止的有效文本。
  const std::size_t nul = all.find('\0');
  if (nul != std::string::npos) all.resize(nul);
  std::size_t shorts = 0;
  std::size_t longs = 0;
  std::size_t short_in_order = 0;
  std::size_t long_in_order = 0;
  std::size_t pos = 0;
  while (pos < all.size()) {
    const std::size_t eol = all.find('\n', pos);
    CHECK_TRUE(eol != std::string::npos);
    if (eol == std::string::npos) break;
    const std::string_view line(all.data() + pos, eol - pos);
    const std::size_t tag_at = line.find("] [net.io] ");
    if (tag_at != std::string_view::npos) {
      const std::string_view body = line.substr(tag_at + 11);
      if (!body.empty() && body[0] == 'S') {
        ++shorts;
        if (body == "S" + std::to_string(short_in_order)) ++short_in_order;
      } else if (!body.empty() && body[0] == 'L') {
        ++longs;
        // 长记录必须完整到 3000 个 'L' 结尾，截断会被抓出来。
        if (body.size() == std::to_string(long_in_order).size() + 1 + kLong &&
            body.substr(body.size() - 8) == std::string(8, 'L')) {
          ++long_in_order;
        }
      }
    }
    pos = eol + 1;
  }
  CHECK_EQ(shorts, static_cast<std::size_t>(kRounds));
  CHECK_EQ(longs, static_cast<std::size_t>(kRounds));
  CHECK_EQ(short_in_order, static_cast<std::size_t>(kRounds));
  CHECK_EQ(long_in_order, static_cast<std::size_t>(kRounds));
}

UVPP_TEST(log, trace_active_keeps_default_text_fast_path) {
  // 默认文本模板不含 trace/span 位，因此有活动 trace 时仍走“格式化直写 WAL”快路径；
  // 输出必须仍是不带 trace 字段的 `时间戳 [级别] [tag] 消息`，且逐字节与无 trace 一致。
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
                        ("uvpp-trace-fast-" + std::to_string(static_cast<long long>(uv_os_getpid())));
  fs::remove_all(base);
  auto dump = [&](const char* name, bool with_trace) {
    uvpp::log::FileSink::Options opts;
    opts.directory = (base / name).string();
    opts.quota_bytes = 1u << 20;
    opts.compress_old = false;
    opts.file_bytes = 1u << 20;
    opts.flush_each = true;
    opts.ring_bytes = 4096;
    opts.flush_interval = std::chrono::milliseconds(0);
    auto created = uvpp::log::FileSink::Create(opts);
    CHECK_TRUE(created);
    if (!created) return std::string();
    auto sink = *created;
    Logger logger(Level::kTrace, sink.get());
    uvpp::log::LogContext ctx;
    ctx.service_name = "svc";
    uvpp::log::SetCurrentContext(ctx);
    if (with_trace) {
      uvpp::trace::SpanScope scope(uvpp::trace::TraceId{0x0123456789abcdefULL, 0xfedcba9876543210ULL},
                                   uvpp::trace::SpanId{0xdeadbeefULL});
      logger.Info("net.kcp", "payload");
    } else {
      logger.Info("net.kcp", "payload");
    }
    sink->Flush();
    sink->Close();
    std::string out;
    for (const auto& entry : fs::directory_iterator(opts.directory)) {
      if (!entry.is_regular_file()) continue;
      std::ifstream in(entry.path(), std::ios::binary);
      out.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    uvpp::log::SetCurrentContext(uvpp::log::LogContext{});
    return out;
  };
  const std::string plain = dump("plain", false);
  const std::string traced = dump("traced", true);
  fs::remove_all(base);
  CHECK_TRUE(plain.find("] [net.kcp] payload") != std::string::npos);
  CHECK_TRUE(traced.find("] [net.kcp] payload") != std::string::npos);
  CHECK_TRUE(traced.find("deadbeef") == std::string::npos);
  CHECK_TRUE(traced.find("0123456789abcdef") == std::string::npos);
}

UVPP_TEST(log, context_fields_follow_context_changes) {
  // 六个上下文字符串按“上下文版本号”缓存，必须随 SetCurrentContext / ContextScope 精确更新。
  using uvpp::log::ContextScope;
  using uvpp::log::SetCurrentContext;
  MemorySink sink;
  Logger logger(Level::kTrace, &sink);

  uvpp::log::LogContext first;
  first.request_id = "r1";
  first.service_name = "svc1";
  SetCurrentContext(first);
  logger.Info("t", "one");

  {
    uvpp::log::LogContext inner;
    inner.request_id = "r2";
    inner.service_name = "svc2";
    ContextScope scope(inner);
    logger.Info("t", "inner");
  }
  logger.Info("t", "outer");

  const auto& records = sink.records();
  CHECK_EQ(records.size(), static_cast<std::size_t>(3));
  CHECK_TRUE(records[0].request_id == "r1");
  CHECK_TRUE(records[0].service_name == "svc1");
  CHECK_TRUE(records[1].request_id == "r2");
  CHECK_TRUE(records[1].service_name == "svc2");
  CHECK_TRUE(records[2].request_id == "r1");
  CHECK_TRUE(records[2].service_name == "svc1");
  SetCurrentContext(uvpp::log::LogContext{});
}

UVPP_TEST(log, clock_source_defaults_to_coarse_and_switches) {
  // 默认使用内核粗粒度时钟（成本 ~6 ns/次），可切回精确时钟；两种来源都必须产出
  // 合理的时间戳（> 2023-11-14），切换只影响之后的记录。
  using uvpp::log::ClockSource;
  using uvpp::log::GetClockSource;
  using uvpp::log::SetClockSource;
  CHECK_TRUE(GetClockSource() == ClockSource::kCoarse);

  MemorySink sink;
  Logger logger(Level::kInfo, &sink);
  logger.Info("bench", "coarse");
  SetClockSource(ClockSource::kPrecise);
  CHECK_TRUE(GetClockSource() == ClockSource::kPrecise);
  logger.Info("bench", "precise");
  SetClockSource(ClockSource::kCoarse);
  CHECK_TRUE(GetClockSource() == ClockSource::kCoarse);

  const auto& records = sink.records();
  CHECK_EQ(records.size(), static_cast<std::size_t>(2));
  constexpr std::uint64_t kFloor = 1700000000000000000ULL;  // 2023-11-14T22:13:20Z
  CHECK_TRUE(records[0].timestamp_ns > kFloor);
  CHECK_TRUE(records[1].timestamp_ns > kFloor);
}

UVPP_TEST(log, stats_are_exact_across_threads) {
  // 统计改为每线程槽后，多线程写入的 written 必须精确等于所有线程的条数之和。
  MemorySink sink;
  Logger logger(Level::kInfo, &sink);
  constexpr int kThreads = 4;
  constexpr int kPerThread = 5000;
  std::vector<std::thread> pool;
  for (int t = 0; t < kThreads; ++t) {
    pool.emplace_back([&logger, t]() {
      for (int i = 0; i < kPerThread; ++i) logger.Info("mt.stats", "m");
      (void)t;
    });
  }
  for (auto& th : pool) th.join();
  CHECK_EQ(logger.stats().written,
           static_cast<std::uint64_t>(kThreads) * static_cast<std::uint64_t>(kPerThread));
  CHECK_EQ(sink.size(), static_cast<std::size_t>(kThreads) * kPerThread);
  logger.ResetStats();
  CHECK_EQ(logger.stats().written, std::uint64_t{0});
}

UVPP_TEST(log, levels_filter_and_stats) {
  MemorySink memory;
  Logger logger(Level::kInfo, &memory);
  CHECK_TRUE(logger.Enabled(Level::kInfo));
  CHECK_FALSE(logger.Enabled(Level::kDebug));

  CHECK_EQ(logger.Debug("uvpp", "filtered"), 0);
  CHECK_EQ(logger.Info("uvpp", "hello"), 0);
  CHECK_EQ(logger.Warn("uvpp", "careful"), 0);
  CHECK_EQ(logger.Error("uvpp", "failed"), 0);
  CHECK_EQ(logger.Fatal("uvpp", "fatal"), 0);

  const auto records = memory.records();
  CHECK_EQ(records.size(), std::size_t{4});
  if (records.size() == 4) {
    CHECK_EQ(records[0].message, std::string("hello"));
    CHECK_TRUE(records[0].level == Level::kInfo);
    CHECK_EQ(records[0].tag, std::string("uvpp"));
    CHECK_EQ(records[1].message, std::string("careful"));
    CHECK_TRUE(records[2].level == Level::kError);
    CHECK_TRUE(records[3].level == Level::kFatal);
    CHECK_TRUE(records[0].timestamp_ns > 0);
    CHECK_TRUE(records[0].thread_id != 0);
  }

  const auto stats = logger.stats();
  CHECK_EQ(stats.filtered, std::uint64_t{1});
  CHECK_EQ(stats.written, std::uint64_t{4});
  CHECK_EQ(stats.failed, std::uint64_t{0});
  CHECK_EQ(stats.no_sink, std::uint64_t{0});

  logger.SetLevel(Level::kTrace);
  CHECK_EQ(logger.Trace("uvpp", "trace"), 0);
  CHECK_EQ(logger.stats().written, std::uint64_t{5});
  CHECK_EQ(logger.stats().filtered, std::uint64_t{1});
  CHECK_EQ(std::string(uvpp::log::LevelName(Level::kWarn)), std::string("WARN"));
}

UVPP_TEST(log, custom_sink_replaces_backend_without_changing_call_sites) {
  MemorySink memory;
  Logger logger(Level::kInfo);
  logger.SetSink(&memory);
  CHECK_EQ(logger.Info("netuv", "first backend"), 0);
  CHECK_EQ(memory.size(), std::size_t{1});

  // 外部业务替换后端：调用点不变，之前的后端不再收到日志。
  FailingSink failing;
  logger.SetSink(&failing);
  CHECK_EQ(logger.Info("netuv", "second backend"), UV_EIO);
  CHECK_EQ(failing.calls.load(), 1);
  CHECK_EQ(memory.size(), std::size_t{1});

  const auto stats = logger.stats();
  CHECK_EQ(stats.written, std::uint64_t{1});
  CHECK_EQ(stats.failed, std::uint64_t{1});

  // 卸载 Sink 后进入 no_sink，不影响业务返回码。
  logger.SetSink(nullptr);
  CHECK_EQ(logger.Info("netuv", "dropped"), 0);
  CHECK_EQ(logger.stats().no_sink, std::uint64_t{1});
  logger.ResetStats();
  CHECK_EQ(logger.stats().written, std::uint64_t{0});
  CHECK_EQ(logger.stats().failed, std::uint64_t{0});
}

UVPP_TEST(log, default_logger_free_functions_route_to_sink) {
  MemorySink memory;
  auto& logger = uvpp::log::Default();
  const auto old_level = logger.level();
  logger.SetSink(&memory);
  logger.SetLevel(Level::kTrace);
  CHECK_EQ(uvpp::log::Info("uvpp", "through default logger"), 0);
  CHECK_EQ(memory.size(), std::size_t{1});
  logger.SetSink(nullptr);
  logger.SetLevel(old_level);
}
