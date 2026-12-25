// uvpp::log 统一日志抽象与可替换 Sink 演示（v3.61）。
//
// SPDX-License-Identifier: MIT

#include <iostream>
#include <string>

#include <uvpp/observability/log.h>
#include <uvpp/uvpp.h>

int main() {
  uvpp::log::MemorySink memory;
  uvpp::log::Logger logger(uvpp::log::Level::kInfo);
  logger.SetSink(&memory);
  logger.Debug("uvpp", "filtered debug line");
  logger.Info("uvpp", "service started");
  logger.Warn("uvpp", "slow peer detected");
  logger.Error("uvpp", "dial timeout");

  const auto stats = logger.stats();
  std::cout << "written=" << stats.written << " filtered=" << stats.filtered
            << " failed=" << stats.failed << " mars_xlog="
            << (uvpp::log::MarsXlog::available() ? "on" : "off") << "\n";
  for (const auto& record : memory.records()) {
    std::cout << "  [" << uvpp::log::LevelName(record.level) << "][" << record.tag << "] "
              << record.message << "\n";
  }
  return memory.size() == 3 ? 0 : 1;
}
