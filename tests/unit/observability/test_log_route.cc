// v5.79 日志路由：稳定进程名、{process} 模板字段、RouterSink 与 SetupProcessLogger。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <uv.h>

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_format.h>
#include <uvpp/observability/log_mmap.h>
#include <uvpp/observability/log_route.h>
#include <uvpp/observability/log_sinks.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using namespace uvpp;
using namespace uvpp::log;

std::filesystem::path UniqueDir(const std::string& tag) {
  static int counter = 0;
  const auto base = std::filesystem::temp_directory_path();
  const auto name = "uvpp-route-" + tag + "-" +
                    std::to_string(reinterpret_cast<std::uintptr_t>(&counter)) + "-" +
                    std::to_string(counter++);
  std::error_code ec;
  std::filesystem::remove_all(base / name, ec);
  return base / name;
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string ReadLogFiles(const std::filesystem::path& dir, const std::string& prefix = "") {
  std::string all;
  std::error_code ec;
  std::filesystem::directory_iterator it(dir, ec);
  if (ec) return all;
  for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
    if (ec) break;
    if (!it->is_regular_file(ec)) continue;
    const std::string name = it->path().filename().string();
    if (!prefix.empty() && name.rfind(prefix, 0) != 0) continue;
    if (it->path().extension() != ".log") continue;
    all += ReadFile(it->path());
  }
  return all;
}

void RemoveDir(const std::filesystem::path& dir) {
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

std::string CurrentYear() {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &now);
#else
  localtime_r(&now, &tm);
#endif
  char buf[16] = {};
  std::strftime(buf, sizeof(buf), "%Y", &tm);
  return buf;
}

struct FixedRecord {
  Record record;
  std::string tag;
  std::string message;
};

void FormatText(const TextFormatter& formatter, const Record& record, std::string* out) {
  std::vector<char> buffer(4096);
  std::size_t written = 0;
  const int rc = formatter.Format(record, std::span<char>(buffer.data(), buffer.size()), &written);
  CHECK_EQ(rc, 0);
  if (rc == 0) out->assign(buffer.data(), written);
}

}  // namespace

UVPP_TEST(log_route, process_name_default_validation_and_record_field) {
  CHECK_TRUE(SetProcessName("main"));
  CHECK_EQ(std::string(ProcessName()), std::string("main"));

  CHECK_TRUE(SetProcessName("klink"));
  CHECK_EQ(std::string(ProcessName()), std::string("klink"));
  CHECK_FALSE(SetProcessName(""));
  CHECK_FALSE(SetProcessName("a/b"));
  CHECK_FALSE(SetProcessName("a b"));
  CHECK_FALSE(SetProcessName("x\\y"));
  CHECK_FALSE(SetProcessName(std::string(65, 'a')));
  // 非法值的设置不能破坏当前进程名
  CHECK_EQ(std::string(ProcessName()), std::string("klink"));

  MemorySink memory;
  Logger logger(Level::kTrace, &memory);
  CHECK_EQ(logger.Info("conn.link", "hello"), 0);
  const auto records = memory.records();
  CHECK_EQ(records.size(), std::size_t{1});
  if (records.size() == 1) {
    CHECK_EQ(records[0].process_name, std::string("klink"));
    CHECK_TRUE(records[0].process_id != 0);
  }

  // AsyncSink 走 CopyRecord/ViewStored 往返，process_name 必须保留
  auto inner = std::make_shared<MemorySink>();
  auto queued = AsyncSink::Create(inner);
  CHECK_TRUE(queued);
  if (queued) {
    Logger async_logger(Level::kTrace);
    async_logger.SetSink(*queued);
    CHECK_EQ(async_logger.Info("conn.link", "queued-line"), 0);
    (*queued)->Flush();
    const auto queued_records = inner->records();
    CHECK_EQ(queued_records.size(), std::size_t{1});
    if (queued_records.size() == 1) {
      CHECK_EQ(queued_records[0].process_name, std::string("klink"));
    }
    (*queued)->Close();
  }

  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, pattern_process_field_and_json_output) {
  CHECK_TRUE(SetProcessName("klink"));
  FixedRecord fr;
  fr.tag = "conn.link";
  fr.message = "m";
  fr.record.level = Level::kInfo;
  fr.record.timestamp_ns = 1700000000123456789ULL;
  fr.record.thread_id = 7;
  fr.record.process_id = 777;
  fr.record.process_name = "klink";
  fr.record.tag = fr.tag.c_str();
  fr.record.message = fr.message;
  fr.record.logger_name = "uvpp";

  TextFormatterOptions topts;
  topts.pattern = "{process}|{module}|{proc}|{pid}|{message}";
  auto text = TextFormatter::Create(topts);
  CHECK_TRUE(text);
  if (text) {
    std::string out;
    FormatText(**text, fr.record, &out);
    CHECK_EQ(out, std::string("klink|conn.link|klink|777|m"));
  }

  JsonFormatterOptions jopts;
  auto json = JsonFormatter::Create(jopts);
  CHECK_TRUE(json);
  if (json) {
    std::vector<char> buffer(4096);
    std::size_t written = 0;
    CHECK_EQ((*json)->Format(fr.record, std::span<char>(buffer.data(), buffer.size()), &written), 0);
    const std::string out(buffer.data(), written);
    CHECK_TRUE(out.find("\"process\":\"klink\"") != std::string::npos);
  }

  JsonFormatterOptions oopts;
  oopts.otel_fields = true;
  auto otel = JsonFormatter::Create(oopts);
  CHECK_TRUE(otel);
  if (otel) {
    std::vector<char> buffer(4096);
    std::size_t written = 0;
    CHECK_EQ((*otel)->Format(fr.record, std::span<char>(buffer.data(), buffer.size()), &written), 0);
    const std::string out(buffer.data(), written);
    CHECK_TRUE(out.find("\"process\":\"klink\"") != std::string::npos);
  }
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, expand_path_template_tokens) {
  CHECK_TRUE(SetProcessName("klink"));
  const std::string path = ExpandPathTemplate("logs/{process}/conn-{date}.log");
  CHECK_TRUE(path.rfind("logs/klink/conn-", 0) == 0);
  CHECK_TRUE(path.size() > std::strlen("logs/klink/conn-.log"));
  CHECK_EQ(ExpandPathTemplate("{date:%Y}"), CurrentYear());
  CHECK_EQ(ExpandPathTemplate("{pid}"), std::to_string(static_cast<unsigned long long>(uv_os_getpid())));
  CHECK_EQ(ExpandPathTemplate("{unknown}/{process}"), std::string("{unknown}/klink"));
  CHECK_EQ(ExpandPathTemplate("open{brace"), std::string("open{brace"));
  CHECK_EQ(ExpandPathTemplate("plain/path.log"), std::string("plain/path.log"));
  CHECK_TRUE(SetProcessName("main"));
  CHECK_EQ(ExpandPathTemplate("d/{process}"), std::string("d/main"));
}

UVPP_TEST(log_route, router_sink_first_match_exclusive_and_fallback) {
  auto conn = std::make_shared<MemorySink>();
  auto msg = std::make_shared<MemorySink>();
  auto fallback = std::make_shared<MemorySink>();
  RouterSink::Options options;
  options.fallback = fallback;
  auto created = RouterSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto router = *created;

  RouteRule klink_conn;
  klink_conn.process = "klink";
  klink_conn.modules = {"conn."};
  klink_conn.sink = conn;
  CHECK_TRUE(router->AddRule(klink_conn));
  RouteRule any_msg;
  any_msg.modules = {"msg."};
  any_msg.sink = msg;
  CHECK_TRUE(router->AddRule(any_msg));
  CHECK_EQ(router->rule_count(), std::size_t{2});

  RouteRule bad;
  bad.sink = nullptr;
  CHECK_FALSE(router->AddRule(bad));
  bad.sink = msg;
  bad.process = "a/b";
  CHECK_FALSE(router->AddRule(bad));
  bad.process.clear();
  bad.modules = {""};
  CHECK_FALSE(router->AddRule(bad));
  CHECK_EQ(router->rule_count(), std::size_t{2});

  Logger logger(Level::kTrace, router.get());
  CHECK_TRUE(SetProcessName("klink"));
  CHECK_EQ(logger.Info("conn.link", "k-conn"), 0);
  CHECK_EQ(logger.Info("msg.push", "k-msg"), 0);
  CHECK_EQ(logger.Info("live.room", "k-live"), 0);

  // 同一个 conn. 模块换到 main 进程：klink 规则不匹配，落到兜底而不是 conn 目的地
  CHECK_TRUE(SetProcessName("main"));
  CHECK_EQ(logger.Info("conn.link", "m-conn"), 0);

  CHECK_EQ(conn->size(), std::size_t{1});
  CHECK_EQ(msg->size(), std::size_t{1});
  CHECK_EQ(fallback->size(), std::size_t{2});
  if (conn->size() == 1) CHECK_EQ(conn->records()[0].message, std::string("k-conn"));
  if (fallback->size() == 2) {
    CHECK_EQ(fallback->records()[0].message, std::string("k-live"));
    CHECK_EQ(fallback->records()[1].message, std::string("m-conn"));
  }
  const RouterSink::Stats stats = router->stats();
  CHECK_EQ(stats.routed, std::uint64_t{2});
  CHECK_EQ(stats.fallback, std::uint64_t{2});
  CHECK_EQ(stats.unmatched, std::uint64_t{0});
  CHECK_EQ(stats.failed, std::uint64_t{0});

  // 没有兜底时未命中只计数，不写任何目的地
  auto bare = RouterSink::Create();
  CHECK_TRUE(bare);
  if (bare) {
    Logger bare_logger(Level::kTrace, bare->get());
    CHECK_EQ(bare_logger.Info("other.tag", "dropped"), 0);
    CHECK_EQ((*bare)->stats().unmatched, std::uint64_t{1});
    CHECK_EQ((*bare)->stats().routed, std::uint64_t{0});
  }
}

UVPP_TEST(log_route, open_file_destination_expands_template_creates_dirs_and_wraps_async) {
  const auto root = UniqueDir("filedest");
  CHECK_TRUE(SetProcessName("klink"));
  FileSink::Options options;
  options.path = (root / "{process}" / "conn-{date:%Y}.log").string();
  options.pattern = "{process}|{module}|{message}";
  options.flush_each = true;
  auto created = OpenFileDestination(options, /*async_=*/true);
  CHECK_TRUE(created);
  if (created) {
    Logger logger(Level::kTrace);
    logger.SetSink(*created);
    CHECK_EQ(logger.Info("conn.link", "hello-file"), 0);
    auto* queued = dynamic_cast<AsyncSink*>(created->get());
    CHECK_TRUE(queued != nullptr);
    if (queued != nullptr) queued->Flush();

    const std::filesystem::path file = root / "klink" / ("conn-" + CurrentYear() + ".log");
    CHECK_TRUE(std::filesystem::exists(file));
    const std::string content = ReadFile(file);
    CHECK_TRUE(content.find("klink|conn.link|hello-file") != std::string::npos);
  }
  CHECK_TRUE(SetProcessName("main"));
  RemoveDir(root);
}

UVPP_TEST(log_route, setup_process_logger_routes_process_and_module) {
  const auto root = UniqueDir("setup");
  ProcessLoggerOptions options;
  options.process_name = "klink";
  options.min_level = Level::kTrace;
  options.default_path = (root / "{process}" / "default.log").string();
  options.default_file.flush_each = true;

  RouteSpec main_conn;
  main_conn.process = "main";
  main_conn.modules = {"conn."};
  main_conn.file.path = (root / "{process}" / "main-conn.log").string();
  main_conn.file.flush_each = true;

  RouteSpec conn;
  conn.modules = {"conn."};
  conn.file.path = (root / "{process}" / "conn.log").string();
  conn.file.pattern = "{process}|{module}|{message}";
  conn.file.flush_each = true;

  RouteSpec msg;
  msg.modules = {"msg."};
  msg.file.path = (root / "{process}" / "msg.log").string();
  msg.file.flush_each = true;
  msg.file.json = true;

  options.routes = {main_conn, conn, msg};
  CHECK_TRUE(SetupProcessLogger(options));
  CHECK_EQ(std::string(ProcessName()), std::string("klink"));

  CHECK_EQ(UVPP_LOG_INFO("conn.link", "c-line"), 0);
  CHECK_EQ(UVPP_LOG_INFO("msg.push", "m-line"), 0);
  CHECK_EQ(UVPP_LOG_INFO("live.room", "l-line"), 0);

  if (auto* router = dynamic_cast<RouterSink*>(Default().sink())) router->Flush();

  const std::string conn_log = ReadFile(root / "klink" / "conn.log");
  CHECK_TRUE(conn_log.find("klink|conn.link|c-line") != std::string::npos);
  CHECK_TRUE(conn_log.find("m-line") == std::string::npos);

  const std::string msg_log = ReadFile(root / "klink" / "msg.log");
  CHECK_TRUE(msg_log.find("\"message\":\"m-line\"") != std::string::npos);
  CHECK_TRUE(msg_log.find("\"process\":\"klink\"") != std::string::npos);
  CHECK_TRUE(msg_log.find("c-line") == std::string::npos);

  const std::string default_log = ReadFile(root / "klink" / "default.log");
  CHECK_TRUE(default_log.find("l-line") != std::string::npos);
  // 互斥：命中 conn./msg. 的记录不会重复写进兜底文件
  CHECK_TRUE(default_log.find("c-line") == std::string::npos);
  CHECK_TRUE(default_log.find("m-line") == std::string::npos);
  // 别的进程的规则文件没有被创建
  CHECK_FALSE(std::filesystem::exists(root / "klink" / "main-conn.log"));

  ResetDefault();
  CHECK_TRUE(SetProcessName("main"));
  RemoveDir(root);
}

#if defined(UVPP_HAS_LOG_MMAP) && UVPP_HAS_LOG_MMAP
UVPP_TEST(log_route, mmap_destination_template_and_filters) {
  const auto root = UniqueDir("mmapdest");
  CHECK_TRUE(SetProcessName("klink"));
  MmapSink::Options options;
  options.log_dir = (root / "{process}").string();
  options.name_prefix = "conn";
  options.tag_prefixes = {"conn."};
  options.level = Level::kWarn;
  options.ring_bytes = 4096;
  options.max_file_bytes = 0;
  options.max_keep_files = 0;
  options.max_keep_days = 0;
  options.flush_interval = std::chrono::milliseconds(0);
  options.sync_flush = true;
  auto created = OpenMmapDestination(options);
  CHECK_TRUE(created);
  if (created) {
    Logger logger(Level::kTrace);
    logger.SetSink(*created);
    CHECK_EQ(logger.Info("conn.a", "info-filtered"), 0);
    CHECK_EQ(logger.Warn("conn.a", "warn-kept"), 0);
    CHECK_EQ(logger.Warn("msg.b", "other-module-filtered"), 0);
    auto* mmap = dynamic_cast<MmapSink*>(created->get());
    CHECK_TRUE(mmap != nullptr);
    if (mmap != nullptr) CHECK_EQ(mmap->Flush(), 0);
    const std::string text = ReadLogFiles(root / "klink", "conn_");
    CHECK_TRUE(text.find("warn-kept") != std::string::npos);
    CHECK_TRUE(text.find("info-filtered") == std::string::npos);
    CHECK_TRUE(text.find("other-module-filtered") == std::string::npos);
  }
  CHECK_TRUE(SetProcessName("main"));
  RemoveDir(root);
}
#endif