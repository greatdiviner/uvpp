// uvpp log::FileSink example: file output always enabled with an mmap WAL,
// so lines survive even an abrupt process crash (v5.91).
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_sinks.h>
#include <uvpp/uvpp.h>

int main() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "uvpp-file-logging-example";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);

  uvpp::log::FileSink::Options options;
  options.directory = dir.string();
  options.module = "uvpp";
  options.process = "demo";
  options.ring_bytes = 64 * 1024;
  options.flush_interval = std::chrono::milliseconds{50};

  auto created = uvpp::log::FileSink::Create(options);
  if (!created) {
    std::cerr << "file sink unavailable: " << created.error() << "\n";
    return 1;
  }
  auto sink = std::move(*created);
  auto stats = sink->stats();
  std::cout << "mmap=" << sink->mmap_path() << "\n"
            << "archive=" << stats.current_path << "\n";

#ifndef _WIN32
  // 子进程不 Flush、不 Close，_exit 模拟崩溃；父进程重开同一配置恢复全部日志行。
  const pid_t pid = ::fork();
  if (pid == 0) {
    uvpp::log::Logger crash_logger(uvpp::log::Level::kTrace, sink.get());
    for (int i = 0; i < 5; ++i) {
      crash_logger.Info("demo", "line before crash " + std::to_string(i));
    }
    ::_exit(0);
  }
  ::waitpid(pid, nullptr, 0);
  sink->Close();

  auto reopened = uvpp::log::FileSink::Create(options);
  if (!reopened) return 2;
  sink = std::move(*reopened);
  uvpp::log::Logger logger(uvpp::log::Level::kTrace, sink.get());
  logger.Info("demo", "line after recovery");
  sink->Flush();
  stats = sink->stats();
  std::cout << "recovered=" << stats.recovered
            << " written=" << stats.written
            << " dropped=" << stats.dropped << "\n";
  sink->Close();
  fs::remove_all(dir, ec);
  return 0;
#else
  uvpp::log::Logger logger(uvpp::log::Level::kTrace, sink.get());
  logger.Info("demo", "line through unified FileSink");
  sink->Flush();
  stats = sink->stats();
  std::cout << "written=" << stats.written
            << " dropped=" << stats.dropped << "\n";
  sink->Close();
  fs::remove_all(dir, ec);
  return 0;
#endif
}
