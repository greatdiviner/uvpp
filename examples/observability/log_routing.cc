// uvpp log routing example: flat per-module quota logs + runtime stats handle (v5.86).
//
// SPDX-License-Identifier: MIT

#include <filesystem>
#include <iostream>
#include <string>

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_route.h>
#include <uvpp/uvpp.h>

int main() {
  namespace fs = std::filesystem;
  using namespace uvpp::log;

  const fs::path root = fs::temp_directory_path() / "uvpp-log-routing-example";
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root, ec);

  // 进程维度用跨重启稳定的进程名（main / worker / ...），不是 PID。
  if (!SetProcessName("worker")) return 1;

  ProcessLoggerOptions options;
  options.process_name = "worker";
  options.min_level = Level::kInfo;
  // 所有日志平铺在同一个目录下，文件名 <module>.<process>.<yyyymmdd>.<seq>.log。
  options.directory = root.string();
  options.default_flat.file.flush_each = true;

  RouteSpec conn;
  conn.modules = {"conn.", "net."};
  conn.kind = RouteKind::kFlat;
  conn.flat.file_bytes = 1u << 20;    // 单文件 1 MiB 写满后切下一个序号
  conn.flat.quota_bytes = 3u << 20;   // 本模块×进程最多 3 个活跃 .log（3 MiB）
  conn.flat.compress_old = true;      // 超配额时最旧的 .log 压成归档
  conn.flat.archive_format = ArchiveFormat::kGzip;  // .log.gz（默认 kZip -> .log.zip）
  conn.flat.async_compress = true;    // 默认 true：压缩在后台线程执行，不阻塞写日志
  conn.flat.file.flush_each = true;
  options.routes.push_back(conn);

  RouteSpec live;
  live.modules = {"live."};
  live.kind = RouteKind::kFlat;
  live.flat.file_bytes = 1u << 20;
  live.flat.quota_bytes = 4u << 20;   // 其他模块可以有自己的配额：最多 4 个文件
  live.flat.compress_old = true;
  live.flat.file.flush_each = true;
  options.routes.push_back(live);

  auto setup = SetupProcessLogger(options);
  if (!setup) return 2;
  auto handle = *setup;

  if (UVPP_LOG_INFO("conn.link", "dial ok") != 0) return 3;
  if (UVPP_LOG_INFO("live.room", "join room 42") != 0) return 4;
  if (UVPP_LOG_INFO("misc.boot", "process up") != 0) return 5;

  auto* router = dynamic_cast<RouterSink*>(Default().sink());
  if (router != nullptr) router->Flush();

  const ProcessLoggerStats st = handle.stats();
  std::cout << "router routed=" << st.router.routed << " fallback=" << st.router.fallback
            << " failed=" << st.router.failed << "\n";
  for (const auto& dst : st.destinations) {
    std::cout << "  [" << dst.process << "][" << dst.module << "] written="
              << dst.flat.written << " compressed=" << dst.flat.compressed
              << " active=" << dst.flat.active_files << "/" << dst.flat.active_bytes << "B "
              << "quota=" << dst.flat.quota_bytes << "B archives=" << dst.flat.archived_files
              << "\n";
  }

  for (const auto& entry : fs::directory_iterator(root)) {
    if (entry.is_regular_file()) {
      std::cout << "  " << entry.path().filename().generic_string()
                << " (" << entry.file_size() << " bytes)\n";
    }
  }
  ResetDefault();
  fs::remove_all(root, ec);
  return 0;
}