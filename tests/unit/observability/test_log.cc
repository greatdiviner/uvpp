// uvpp::log 统一日志抽象 + 可选 Mars xlog 适配（v3.61）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <string>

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

UVPP_TEST(log, mars_xlog_component_is_optional_and_off_by_default) {
#if defined(UVPP_HAS_MARS_XLOG) && UVPP_HAS_MARS_XLOG
  CHECK_TRUE(uvpp::log::MarsXlog::available());
#else
  CHECK_FALSE(uvpp::log::MarsXlog::available());
  uvpp::log::MarsXlog::Options options;
  options.log_dir = "/tmp/uvpp-xlog-unused";
  options.cache_dir = "/tmp/uvpp-xlog-unused-cache";
  auto created = uvpp::log::MarsXlog::Create(options);
  CHECK_FALSE(created);
  CHECK_EQ(created.error(), UV_ENOTSUP);
#endif
}
