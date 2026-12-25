// uvpp log::MmapSink example: self-contained mmap ring-buffer logger (v3.63).
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_mmap.h>
#include <uvpp/uvpp.h>

int main() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "uvpp-mmap-logging-example";
  std::error_code ec;
  fs::remove_all(dir, ec);

  uvpp::log::MmapSink::Options options;
  options.log_dir = dir.string();
  options.name_prefix = "uvpp";
  options.ring_bytes = 64 * 1024;
  options.max_file_bytes = 4096;
  options.flush_interval = std::chrono::milliseconds{50};

  auto created = uvpp::log::MmapSink::Create(options);
  if (!created) {
    std::cerr << "mmap sink unavailable: " << created.error()
              << " (build with -DUVPP_LOG_MMAP=ON)\n";
    return 1;
  }
  auto sink = std::move(*created);
  uvpp::log::Logger logger(uvpp::log::Level::kTrace, sink.get());
  logger.Info("demo", "first line through MmapSink");
  logger.Warn("netuv", "second line before rolling");
  logger.Error("p2p", "third line for crash-safe buffering");
  if (sink->Flush() != 0) return 2;
  const auto stats = sink->stats();
  std::cout << "mmap=" << sink->mmap_path() << "\n"
            << "enqueued=" << stats.frames_enqueued
            << " flushed=" << stats.frames_flushed
            << " dropped_full=" << stats.frames_dropped_full
            << " archive_rolls=" << stats.archive_rolls << "\n";
  sink->Close();
  fs::remove_all(dir, ec);
  return 0;
}
