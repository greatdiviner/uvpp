// uvpp log routing example: route logs by stable process name x module (v5.81).
//
// SPDX-License-Identifier: MIT

#include <filesystem>
#include <iostream>
#include <memory>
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

  // 进程维度用跨重启稳定的进程名（main / klink / ...），不是 PID。
  if (!SetProcessName("klink")) return 1;

  // 每个模块目的地：路径模板展开 {process}/{date}，父目录自动创建。
  auto conn = OpenFileDestination(
      FileSink::Options{.path = (root / "conn" / "{process}" / "conn.log").string()});
  if (!conn) return 3;
  auto live = OpenFileDestination(
      FileSink::Options{.path = (root / "live" / "{process}" / "live-{date}.log").string()});
  if (!live) return 4;
  auto fallback = OpenFileDestination(
      FileSink::Options{.path = (root / "{process}" / "default.log").string()});
  if (!fallback) return 5;
  auto router = RouterSink::Create(RouterSink::Options{.fallback = *fallback});
  if (!router) return 2;

  // 首匹配互斥：长连接模块 → conn.log，直播模块 → live-<date>.log，其余 → default.log。
  if (!(*router)->AddRule(RouteRule{.process = "klink", .modules = {"conn.", "net."}, .sink = *conn})) return 6;
  if (!(*router)->AddRule(RouteRule{.process = "klink", .modules = {"live."}, .sink = *live})) return 7;

  Logger logger(Level::kInfo, router->get());
  logger.Info("conn.link", "dial ok");
  logger.Info("live.room", "join room 42");
  logger.Info("misc.boot", "process up");

  router->get()->Flush();
  const auto stats = router->get()->stats();
  std::cout << "routed=" << stats.routed << " fallback=" << stats.fallback
            << " unmatched=" << stats.unmatched << " failed=" << stats.failed << "\n";
  for (const auto& entry : fs::recursive_directory_iterator(root)) {
    if (entry.is_regular_file()) {
      std::cout << "  " << fs::relative(entry.path(), root).generic_string()
                << " (" << entry.file_size() << " bytes)\n";
    }
  }
  fs::remove_all(root, ec);
  return stats.routed == 2 && stats.fallback == 1 && stats.failed == 0 ? 0 : 8;
}