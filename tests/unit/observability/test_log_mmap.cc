// uvpp::log::MmapSink 自研 mmap 环形缓冲日志插件（v3.63）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_mmap.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace std::chrono_literals;

#if defined(UVPP_HAS_LOG_MMAP) && UVPP_HAS_LOG_MMAP
namespace {

using uvpp::log::Level;
using uvpp::log::Logger;
using uvpp::log::MemorySink;
using uvpp::log::MmapSink;
using uvpp::log::MmapSinkStats;
using uvpp::log::Record;

std::filesystem::path UniqueDir(const std::string& tag) {
  static std::atomic<int> counter{0};
  const auto base = std::filesystem::temp_directory_path();
  const auto name = "uvpp-mmap-" + tag + "-" +
                    std::to_string(reinterpret_cast<std::uintptr_t>(&counter)) + "-" +
                    std::to_string(counter.fetch_add(1));
  std::error_code ec;
  std::filesystem::remove_all(base / name, ec);
  return base / name;
}

MmapSink::Options BaseOptions(const std::filesystem::path& dir) {
  MmapSink::Options options;
  options.log_dir = dir.string();
  options.cache_dir = (dir / "cache").string();
  options.name_prefix = "uvpp";
  options.ring_bytes = 4096;
  options.max_file_bytes = 0;
  options.max_keep_files = 0;
  options.max_keep_days = 0;
  options.flush_interval = 0ms;
  options.sync_flush = true;
  return options;
}

std::string ReadArchives(const std::filesystem::path& dir, const std::string& prefix = "uvpp_") {
  std::string all;
  std::error_code ec;
  std::filesystem::directory_iterator it(dir, ec);
  if (ec) return all;
  for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
    if (ec) break;
    if (!it->is_regular_file(ec)) continue;
    const std::string name = it->path().filename().string();
    if (name.rfind(prefix, 0) != 0 || it->path().extension() != ".log") continue;
    std::ifstream in(it->path(), std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    all += content;
  }
  return all;
}

std::size_t CountArchives(const std::filesystem::path& dir, const std::string& prefix = "uvpp_") {
  std::size_t count = 0;
  std::error_code ec;
  std::filesystem::directory_iterator it(dir, ec);
  if (ec) return 0;
  for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
    if (ec) break;
    if (!it->is_regular_file(ec)) continue;
    const std::string name = it->path().filename().string();
    if (name.rfind(prefix, 0) == 0 && it->path().extension() == ".log") ++count;
  }
  return count;
}

void RemoveDir(const std::filesystem::path& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

Record MakeRecord(Level level, const std::string& tag, const std::string& message, std::uint64_t ts) {
  Record record;
  record.level = level;
  record.timestamp_ns = ts;
  record.thread_id = 7;
  record.tag = tag.c_str();
  record.message = message;
  return record;
}

}  // namespace

UVPP_TEST(mmap_log, normal_write_flush_and_archive_text) {
  const auto dir = UniqueDir("normal");
  auto options = BaseOptions(dir);
  auto created = MmapSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto sink = std::move(*created);
  CHECK_TRUE(sink->available());
  CHECK_TRUE(sink->mmap_path().find("uvpp.mmap") != std::string::npos);

  MemorySink memory;
  Logger logger(Level::kTrace);
  logger.SetSink(sink.get());
  for (int i = 0; i < 5; ++i) {
    CHECK_EQ(logger.Info("netuv", "hello-line-" + std::to_string(i)), 0);
  }
  CHECK_EQ(logger.stats().written, std::uint64_t{5});
  auto stats = sink->stats();
  CHECK_EQ(stats.frames_enqueued, std::uint64_t{5});
  CHECK_EQ(stats.frames_flushed, std::uint64_t{0});

  CHECK_EQ(sink->Flush(), 0);
  stats = sink->stats();
  CHECK_EQ(stats.frames_flushed, std::uint64_t{5});
  CHECK_TRUE(stats.archive_bytes > 0);
  CHECK_TRUE(stats.flushes >= 1);
  const std::string text = ReadArchives(dir);
  for (int i = 0; i < 5; ++i) {
    CHECK_TRUE(text.find("hello-line-" + std::to_string(i)) != std::string::npos);
  }
  CHECK_TRUE(text.find("[netuv]") != std::string::npos);
  CHECK_TRUE(text.find("[INFO]") != std::string::npos);

  // 第二次 Flush 没有新帧，不重复写。
  CHECK_EQ(sink->Flush(), 0);
  const std::string text2 = ReadArchives(dir);
  CHECK_EQ(text2.size(), text.size());
  sink->Close();
  sink->Close();  // 幂等
  RemoveDir(dir);
}

UVPP_TEST(mmap_log, size_rolling_and_retention_cleanup) {
  const auto dir = UniqueDir("roll");
  auto options = BaseOptions(dir);
  options.max_file_bytes = 160;
  options.max_keep_files = 2;
  auto created = MmapSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto sink = std::move(*created);
  for (int i = 0; i < 24; ++i) {
    const std::string message = "rolling-message-" + std::to_string(i) + "-abcdefghijklmnopqrstuvwxyz";
    CHECK_EQ(sink->Write(MakeRecord(Level::kInfo, "roll", message, 1700000000000000000ULL + i)), 0);
  }
  CHECK_EQ(sink->Flush(), 0);
  const auto stats = sink->stats();
  CHECK_EQ(stats.frames_flushed, std::uint64_t{24});
  CHECK_TRUE(stats.archive_rolls > 0);
  CHECK_TRUE(CountArchives(dir) <= 2);
  const std::string text = ReadArchives(dir);
  CHECK_TRUE(text.find("rolling-message-23-") != std::string::npos);
  sink->Close();
  RemoveDir(dir);
}

UVPP_TEST(mmap_log, ring_full_drops_with_count_and_fallback_then_recovers_space) {
  const auto dir = UniqueDir("full");
  auto options = BaseOptions(dir);
  options.ring_bytes = 1024;
  MemorySink fallback;
  options.fallback = &fallback;
  auto created = MmapSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto sink = std::move(*created);
  const std::string big(300, 'x');
  int dropped = 0;
  for (int i = 0; i < 12; ++i) {
    const int rc = sink->Write(MakeRecord(Level::kWarn, "full", big + std::to_string(i), 1700000000000000000ULL + i));
    if (rc == UV_ENOBUFS) ++dropped;
  }
  const auto stats = sink->stats();
  CHECK_TRUE(stats.frames_dropped_full > 0);
  CHECK_EQ(static_cast<std::uint64_t>(dropped), stats.frames_dropped_full);
  CHECK_EQ(stats.fallback_writes, stats.frames_dropped_full);
  CHECK_EQ(fallback.size(), static_cast<std::size_t>(stats.frames_dropped_full));
  CHECK_EQ(stats.frames_enqueued + stats.frames_dropped_full, std::uint64_t{12});

  CHECK_EQ(sink->Flush(), 0);
  CHECK_EQ(sink->Write(MakeRecord(Level::kInfo, "space", "after-flush", 1700000000000001000ULL)), 0);
  CHECK_EQ(sink->Flush(), 0);
  const std::string text = ReadArchives(dir);
  CHECK_TRUE(text.find("after-flush") != std::string::npos);
  sink->Close();
  RemoveDir(dir);
}

UVPP_TEST(mmap_log, background_flusher_drains_periodically) {
  const auto dir = UniqueDir("bg");
  auto options = BaseOptions(dir);
  options.sync_flush = false;
  options.flush_interval = 20ms;
  options.ring_bytes = 8192;
  auto created = MmapSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto sink = std::move(*created);
  for (int i = 0; i < 4; ++i) {
    CHECK_EQ(sink->Write(MakeRecord(Level::kInfo, "bg", "background-" + std::to_string(i),
                                    1700000000000000000ULL + i)),
             0);
  }
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return ReadArchives(dir).find("background-3") != std::string::npos;
  }, 3s));
  const auto stats = sink->stats();
  CHECK_EQ(stats.frames_flushed, std::uint64_t{4});
  CHECK_TRUE(stats.flushes >= 1);
  sink->Close();
  RemoveDir(dir);
}

UVPP_TEST(mmap_log, crash_without_close_recovers_pending_frames_to_archive) {
#ifndef _WIN32
  const auto dir = UniqueDir("crash");
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const pid_t pid = ::fork();
  CHECK_TRUE(pid >= 0);
  if (pid == 0) {
    auto options = BaseOptions(dir);
    options.sync_flush = false;
    auto created = MmapSink::Create(options);
    if (!created) ::_exit(2);
    auto sink = std::move(*created);
    if (sink->Write(MakeRecord(Level::kError, "crash", "before-crash-line-1", 1700000000000000001ULL)) != 0) ::_exit(3);
    if (sink->Write(MakeRecord(Level::kError, "crash", "before-crash-line-2", 1700000000000000002ULL)) != 0) ::_exit(4);
    // 不 Flush、不 Close，直接退出模拟崩溃。
    ::_exit(0);
  }
  int status = 0;
  CHECK_TRUE(::waitpid(pid, &status, 0) == pid);
  CHECK_TRUE(WIFEXITED(status));
  CHECK_EQ(WEXITSTATUS(status), 0);

  auto options = BaseOptions(dir);
  options.sync_flush = false;
  auto reopened = MmapSink::Create(options);
  CHECK_TRUE(reopened);
  if (!reopened) return;
  auto sink = std::move(*reopened);
  const auto stats = sink->stats();
  CHECK_EQ(stats.recovered_frames, std::uint64_t{2});
  CHECK_EQ(sink->Flush(), 0);
  sink->Close();
  const std::string text = ReadArchives(dir);
  CHECK_TRUE(text.find("before-crash-line-1") != std::string::npos);
  CHECK_TRUE(text.find("before-crash-line-2") != std::string::npos);
  RemoveDir(dir);
#endif
}
#endif  // defined(UVPP_HAS_LOG_MMAP) && UVPP_HAS_LOG_MMAP

UVPP_TEST(mmap_log, build_switch_controls_availability) {
#if defined(UVPP_HAS_LOG_MMAP) && UVPP_HAS_LOG_MMAP
  CHECK_TRUE(uvpp::log::MmapSink::available());
#else
  CHECK_FALSE(uvpp::log::MmapSink::available());
  uvpp::log::MmapSink::Options options;
  options.log_dir = "/tmp/uvpp-mmap-unused";
  auto created = uvpp::log::MmapSink::Create(options);
  CHECK_FALSE(created);
  CHECK_EQ(created.error(), UV_ENOTSUP);
#endif
}
