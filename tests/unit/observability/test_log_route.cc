// v5.79 日志路由：稳定进程名、{process} 模板字段、RouterSink 与 SetupProcessLogger。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <thread>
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
#include <uvpp/observability/log_route.h>
#include <uvpp/observability/log_sinks.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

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

std::string CurrentDate() {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &now);
#else
  localtime_r(&now, &tm);
#endif
  char buf[16] = {};
  std::strftime(buf, sizeof(buf), "%Y%m%d", &tm);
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

  CHECK_TRUE(SetProcessName("worker"));
  CHECK_EQ(std::string(ProcessName()), std::string("worker"));
  CHECK_FALSE(SetProcessName(""));
  CHECK_FALSE(SetProcessName("a/b"));
  CHECK_FALSE(SetProcessName("a b"));
  CHECK_FALSE(SetProcessName("x\\y"));
  CHECK_FALSE(SetProcessName(std::string(65, 'a')));
  // 非法值的设置不能破坏当前进程名
  CHECK_EQ(std::string(ProcessName()), std::string("worker"));

  MemorySink memory;
  Logger logger(Level::kTrace, &memory);
  CHECK_EQ(logger.Info("conn.link", "hello"), 0);
  const auto records = memory.records();
  CHECK_EQ(records.size(), std::size_t{1});
  if (records.size() == 1) {
    CHECK_EQ(records[0].process_name, std::string("worker"));
    CHECK_TRUE(records[0].process_id != 0);
  }

  // CopyRecord 往返必须保留 process_name
  Record record{};
  record.tag = "conn.link";
  record.message = "copied-line";
  record.process_name = ProcessName();
  const StoredRecord copied = CopyRecord(record);
  CHECK_EQ(copied.process_name, std::string("worker"));
  CHECK_EQ(copied.message, std::string("copied-line"));

  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, pattern_process_field_and_json_output) {
  CHECK_TRUE(SetProcessName("worker"));
  FixedRecord fr;
  fr.tag = "conn.link";
  fr.message = "m";
  fr.record.level = Level::kInfo;
  fr.record.timestamp_ns = 1700000000123456789ULL;
  fr.record.thread_id = 7;
  fr.record.process_id = 777;
  fr.record.process_name = "worker";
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
    CHECK_EQ(out, std::string("worker|conn.link|worker|777|m"));
  }

  JsonFormatterOptions jopts;
  auto json = JsonFormatter::Create(jopts);
  CHECK_TRUE(json);
  if (json) {
    std::vector<char> buffer(4096);
    std::size_t written = 0;
    CHECK_EQ((*json)->Format(fr.record, std::span<char>(buffer.data(), buffer.size()), &written), 0);
    const std::string out(buffer.data(), written);
    CHECK_TRUE(out.find("\"process\":\"worker\"") != std::string::npos);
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
    CHECK_TRUE(out.find("\"process\":\"worker\"") != std::string::npos);
  }
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, expand_path_template_tokens) {
  CHECK_TRUE(SetProcessName("worker"));
  const std::string path = ExpandPathTemplate("logs/{process}/conn-{date}.log");
  CHECK_TRUE(path.rfind("logs/worker/conn-", 0) == 0);
  CHECK_TRUE(path.size() > std::strlen("logs/worker/conn-.log"));
  CHECK_EQ(ExpandPathTemplate("{date:%Y}"), CurrentYear());
  CHECK_EQ(ExpandPathTemplate("{pid}"), std::to_string(static_cast<unsigned long long>(uv_os_getpid())));
  CHECK_EQ(ExpandPathTemplate("{unknown}/{process}"), std::string("{unknown}/worker"));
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

  RouteRule worker_conn;
  worker_conn.process = "worker";
  worker_conn.modules = {"conn."};
  worker_conn.sink = conn;
  CHECK_TRUE(router->AddRule(worker_conn));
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
  CHECK_TRUE(SetProcessName("worker"));
  CHECK_EQ(logger.Info("conn.link", "k-conn"), 0);
  CHECK_EQ(logger.Info("msg.push", "k-msg"), 0);
  CHECK_EQ(logger.Info("live.room", "k-live"), 0);

  // 同一个 conn. 模块换到 main 进程：worker 规则不匹配，落到兜底而不是 conn 目的地
  CHECK_TRUE(SetProcessName("main"));
  CHECK_EQ(logger.Info("conn.link", "m-conn"), 0);

  CHECK_EQ(conn->size(), std::size_t{1});
  CHECK_EQ(msg->size(), std::size_t{1});
  CHECK_EQ(fallback->size(), std::size_t{2});
  // `records()` 返回**快照拷贝**：必须先把快照落到局部变量里再取引用。
  // 直接写 `records()[0].message` 会拿到临时 vector 内部的 `std::string&`，
  // 临时在语句结束即析构，ASan 下就是 heap-use-after-free（v7.24.3 抓到）。
  const auto conn_recs = conn->records();
  const auto fallback_recs = fallback->records();
  if (conn_recs.size() == 1) CHECK_EQ(conn_recs[0].message, std::string("k-conn"));
  if (fallback_recs.size() == 2) {
    CHECK_EQ(fallback_recs[0].message, std::string("k-live"));
    CHECK_EQ(fallback_recs[1].message, std::string("m-conn"));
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

UVPP_TEST(log_route, router_min_level_filter_and_runtime_update) {
  CHECK_TRUE(SetProcessName("main"));
  auto conn = std::make_shared<MemorySink>();
  auto fallback = std::make_shared<MemorySink>();
  RouterSink::Options options;
  options.fallback = fallback;
  auto created = RouterSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto router = *created;
  RouteRule rule;
  rule.modules = {"conn."};
  rule.sink = conn;
  CHECK_TRUE(router->AddRule(rule));
  CHECK_FALSE(router->SetRuleLevel(1, Level::kWarn));
  CHECK_TRUE(router->SetRuleLevel(0, Level::kTrace));

  ResetDefault();
  SetSink(router);
  SetLevel(Level::kTrace);
  int evaluated = 0;
  auto bump = [&]() -> int {
    ++evaluated;
    return 42;
  };
  CHECK_EQ(UVPP_LOGF_INFO("conn.link", "v=%d", bump()), 0);
  CHECK_EQ(evaluated, 1);
  CHECK_EQ(conn->size(), std::size_t{1});

  // 运行期收紧到 WARN：标签匹配的模块直接在宏入口被跳过，参数不求值、不写目的地。
  CHECK_TRUE(router->SetRuleLevel(0, Level::kWarn));
  CHECK_EQ(UVPP_LOGF_INFO("conn.link", "v=%d", bump()), 0);
  CHECK_EQ(evaluated, 1);
  CHECK_EQ(conn->size(), std::size_t{1});
  CHECK_EQ(router->stats().routed, std::uint64_t{1});
  CHECK_EQ(router->stats().fallback, std::uint64_t{0});

  // 未命中的其他模块仍走兜底，不受 conn. 规则级别影响。
  CHECK_EQ(UVPP_LOGF_INFO("other.tag", "f=%d", bump()), 0);
  CHECK_EQ(evaluated, 2);
  CHECK_EQ(fallback->size(), std::size_t{1});
  CHECK_EQ(router->stats().fallback, std::uint64_t{1});

  // 兜底也可在运行期单独收紧与放宽。
  CHECK_TRUE(router->SetFallbackLevel(Level::kError));
  CHECK_EQ(UVPP_LOGF_INFO("other.tag", "f=%d", bump()), 0);
  CHECK_EQ(evaluated, 2);
  CHECK_EQ(fallback->size(), std::size_t{1});
  CHECK_TRUE(router->SetFallbackLevel(Level::kTrace));

  // 放宽回 INFO 后恢复写入。
  CHECK_TRUE(router->SetRuleLevel(0, Level::kInfo));
  CHECK_EQ(UVPP_LOGF_INFO("conn.link", "v=%d", bump()), 0);
  CHECK_EQ(evaluated, 3);
  CHECK_EQ(conn->size(), std::size_t{2});
  CHECK_EQ(router->stats().routed, std::uint64_t{2});

  ResetDefault();
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, open_file_destination_expands_template_and_flat_layout) {
  const auto root = UniqueDir("filedest");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = (root / "{process}").string();
  options.module = "conn";
  options.pattern = "{process}|{module}|{message}";
  options.flush_each = true;
  auto created = OpenFileDestination(options);
  CHECK_TRUE(created);
  if (created) {
    Logger logger(Level::kTrace);
    logger.SetSink(*created);
    CHECK_EQ(logger.Info("conn.link", "hello-file"), 0);
    auto* durable = dynamic_cast<FileSink*>(created->get());
    CHECK_TRUE(durable != nullptr);
    if (durable != nullptr) {
      durable->Flush();
      CHECK_TRUE(durable->stats().dropped == 0);
    }

    const std::filesystem::path dir = root / "worker";
    CHECK_TRUE(std::filesystem::is_directory(dir));
    const std::string prefix = "conn.worker." + CurrentDate() + ".";
    const std::string content = ReadLogFiles(dir, prefix);
    CHECK_TRUE(content.find("worker|conn.link|hello-file") != std::string::npos);
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
      const std::string name = entry.path().filename().string();
      if (!name.empty() && name[0] == '.') continue;
      CHECK_TRUE(name.rfind(prefix, 0) == 0);
      CHECK_TRUE(name.size() > 4 && name.substr(name.size() - 4) == ".log");
    }
  }
  CHECK_TRUE(SetProcessName("main"));
  RemoveDir(root);
}

UVPP_TEST(log_route, setup_process_logger_routes_process_and_module) {
  const auto root = UniqueDir("setup");
  ProcessLoggerOptions options;
  options.process_name = "worker";
  options.min_level = Level::kTrace;
  options.directory = root.string();
  options.default_file.flush_each = true;

  RouteSpec main_conn;
  main_conn.process = "main";
  main_conn.modules = {"conn."};
  main_conn.file.flush_each = true;

  RouteSpec conn;
  conn.modules = {"conn."};
  conn.file.pattern = "{process}|{module}|{message}";
  conn.file.flush_each = true;

  RouteSpec msg;
  msg.modules = {"msg."};
  msg.file.json = true;
  msg.file.flush_each = true;

  options.routes = {main_conn, conn, msg};
  auto setup = SetupProcessLogger(options);
  CHECK_TRUE(setup);
  if (!setup) return;
  auto handle = *setup;
  CHECK_TRUE(handle.valid());
  CHECK_EQ(std::string(ProcessName()), std::string("worker"));

  CHECK_EQ(UVPP_LOG_INFO("conn.link", "c-line"), 0);
  CHECK_EQ(UVPP_LOG_INFO("msg.push", "m-line"), 0);
  CHECK_EQ(UVPP_LOG_INFO("live.room", "l-line"), 0);

  handle.Flush();  // 刷新所有 FileSink 的 mmap WAL 与后台压缩队列

  const ProcessLoggerStats live = handle.stats();
  CHECK_EQ(live.router.routed, std::uint64_t{2});
  CHECK_EQ(live.router.fallback, std::uint64_t{1});
  CHECK_EQ(live.router.failed, std::uint64_t{0});
  CHECK_EQ(live.destinations.size(), std::size_t{3});
  bool saw_conn = false;
  bool saw_msg = false;
  bool saw_default = false;
  for (const ProcessLogDestinationStats& dst : live.destinations) {
    CHECK_EQ(dst.process, std::string("worker"));
    CHECK_EQ(dst.file.enqueued, std::uint64_t{1});
    CHECK_EQ(dst.file.flushed, std::uint64_t{1});
    CHECK_EQ(dst.file.written, std::uint64_t{1});
    CHECK_EQ(dst.file.failed, std::uint64_t{0});
    CHECK_EQ(dst.file.quota_bytes, std::uint64_t{3u << 20});
    CHECK_TRUE(dst.file.active_files >= 1);
    CHECK_TRUE(dst.file.active_bytes > 0);
    if (dst.module == "conn") saw_conn = true;
    if (dst.module == "msg") saw_msg = true;
    if (dst.module == "default") saw_default = true;
  }
  CHECK_TRUE(saw_conn);
  CHECK_TRUE(saw_msg);
  CHECK_TRUE(saw_default);

  const std::string date = CurrentDate();
  const std::filesystem::path conn_file = root / ("conn.worker." + date + ".1.log");
  const std::filesystem::path msg_file = root / ("msg.worker." + date + ".1.log");
  const std::filesystem::path default_file = root / ("default.worker." + date + ".1.log");
  CHECK_TRUE(std::filesystem::exists(conn_file));
  CHECK_TRUE(std::filesystem::exists(msg_file));
  CHECK_TRUE(std::filesystem::exists(default_file));

  // 所有日志直接平铺在根目录下，没有子目录；隐藏的 .mmap 是持久化 WAL 缓存。
  std::size_t log_files = 0;
  std::size_t mmap_files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.is_directory());
    if (!entry.is_regular_file()) continue;
    const std::string name = entry.path().filename().string();
    if (name.size() > 5 && name.substr(name.size() - 5) == ".mmap") ++mmap_files;
    else ++log_files;
  }
  CHECK_EQ(log_files, std::size_t{3});
  CHECK_EQ(mmap_files, std::size_t{3});

  const std::string conn_log = ReadFile(conn_file);
  CHECK_TRUE(conn_log.find("worker|conn.link|c-line") != std::string::npos);
  CHECK_TRUE(conn_log.find("m-line") == std::string::npos);

  const std::string msg_log = ReadFile(msg_file);
  CHECK_TRUE(msg_log.find("\"message\":\"m-line\"") != std::string::npos);
  CHECK_TRUE(msg_log.find("\"process\":\"worker\"") != std::string::npos);
  CHECK_TRUE(msg_log.find("c-line") == std::string::npos);

  const std::string default_log = ReadFile(default_file);
  CHECK_TRUE(default_log.find("l-line") != std::string::npos);
  CHECK_TRUE(default_log.find("c-line") == std::string::npos);
  CHECK_TRUE(default_log.find("m-line") == std::string::npos);
  // 别的进程的规则文件没有被创建（目录里没有任何带 main 段或子目录的文件）。
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_TRUE(entry.path().filename().string().find(".main.") == std::string::npos);
  }

  ResetDefault();
  CHECK_TRUE(SetProcessName("main"));
  RemoveDir(root);
}

UVPP_TEST(log_route, process_logger_runtime_module_level) {
  const auto root = UniqueDir("runtime_level");
  ProcessLoggerOptions options;
  options.process_name = "worker";
  options.min_level = Level::kTrace;
  options.directory = root.string();
  options.default_file.flush_each = true;
  RouteSpec conn;
  conn.modules = {"conn."};
  conn.file.pattern = "{process}|{module}|{message}";
  conn.file.flush_each = true;
  RouteSpec msg;
  msg.modules = {"msg."};
  msg.file.pattern = "{process}|{module}|{message}";
  msg.file.flush_each = true;
  options.routes = {conn, msg};
  auto setup = SetupProcessLogger(options);
  CHECK_TRUE(setup);
  if (!setup) return;
  auto handle = *setup;
  CHECK_TRUE(handle.valid());
  CHECK_TRUE(handle.SetModuleLevel("conn", Level::kWarn));
  CHECK_FALSE(handle.SetModuleLevel("missing", Level::kWarn));
  CHECK_EQ(UVPP_LOG_INFO("conn.link", "c-drop"), 0);
  CHECK_EQ(UVPP_LOG_INFO("msg.push", "m-keep"), 0);
  CHECK_EQ(UVPP_LOG_INFO("live.room", "l-keep"), 0);
  handle.Flush();
  const std::string date = CurrentDate();
  const std::string conn_log = ReadFile(root / ("conn.worker." + date + ".1.log"));
  const std::string msg_log = ReadFile(root / ("msg.worker." + date + ".1.log"));
  const std::string default_log = ReadFile(root / ("default.worker." + date + ".1.log"));
  CHECK_TRUE(conn_log.find("c-drop") == std::string::npos);
  CHECK_TRUE(conn_log.find("|conn.link|") == std::string::npos);
  CHECK_TRUE(msg_log.find("m-keep") != std::string::npos);
  CHECK_TRUE(default_log.find("l-keep") != std::string::npos);
  // 放宽后恢复写入。
  CHECK_TRUE(handle.SetModuleLevel("conn", Level::kInfo));
  CHECK_EQ(UVPP_LOG_INFO("conn.link", "c-back"), 0);
  handle.Flush();
  const std::string conn_log2 = ReadFile(root / ("conn.worker." + date + ".1.log"));
  CHECK_TRUE(conn_log2.find("c-back") != std::string::npos);
  ResetDefault();
  CHECK_TRUE(SetProcessName("main"));
  RemoveDir(root);
}

UVPP_TEST(log_route, flat_file_sink_flat_name_rotation_quota_and_zip) {
  const auto root = UniqueDir("flatquota");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 230;
  options.compress_old = true;
  options.max_archives = 2;
  options.pattern = "{message}";
  options.flush_each = true;
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;

  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'x');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
  }
  (*created)->Flush();  // 等待后台压缩队列排空
  const FileSink::Stats stats = (*created)->stats();
  CHECK_EQ(stats.written, std::uint64_t{40});
  CHECK_EQ(stats.failed, std::uint64_t{0});
  CHECK_EQ(stats.compress_failed, std::uint64_t{0});
  CHECK_TRUE(stats.rotations > 0);
  CHECK_TRUE(stats.compressed > 0);

  const std::string date = CurrentDate();
  const std::string prefix = "a.b." + date + ".";
  std::size_t active_logs = 0;
  std::size_t zip_archives = 0;
  std::uint64_t active_bytes = 0;
  bool saw_zip = false;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.is_directory());
    const std::string name = entry.path().filename().string();
    if (!name.empty() && name[0] == '.') continue;
    CHECK_TRUE(name.rfind(prefix, 0) == 0);
    CHECK_TRUE(name.find(".tmp") == std::string::npos);
    const std::string ext = name.size() > 8 ? name.substr(name.size() - 8) : name;
    if (name.size() > 8 && name.substr(name.size() - 8) == ".log.zip") {
      ++zip_archives;
      saw_zip = true;
      CHECK_TRUE(entry.file_size() > 22);
      const std::string bytes = ReadFile(entry.path());
      CHECK_EQ(bytes.substr(0, 4), std::string("PK\x03\x04", 4));
      CHECK_EQ(bytes.substr(bytes.size() - 22, 4), std::string("PK\x05\x06", 4));
      CHECK_TRUE(bytes.find(name.substr(0, name.size() - 4)) != std::string::npos);
    } else if (name.size() > 4 && name.substr(name.size() - 4) == ".log") {
      ++active_logs;
      const auto sz = entry.file_size();
      active_bytes += sz;
      CHECK_TRUE(sz <= 100);
      CHECK_TRUE(sz > 0);
    } else {
      CHECK_TRUE(false);
      CHECK_TRUE(false);
    }
    (void)ext;
  }
  CHECK_TRUE(saw_zip);
  CHECK_TRUE(active_logs >= 1 && active_logs <= 3);
  CHECK_TRUE(active_bytes <= 230);
  CHECK_TRUE(zip_archives >= 1 && zip_archives <= 2);

  (*created)->Close();
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, flat_file_sink_deletes_old_logs_without_compression) {
  const auto root = UniqueDir("flatdel");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "mod";
  options.process = "worker";
  options.file_bytes = 100;
  options.quota_bytes = 200;
  options.compress_old = false;
  options.pattern = "{message}";
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'y');
  for (int i = 0; i < 30; ++i) {
    CHECK_EQ(logger.Info("x", payload + std::to_string(i)), 0);
  }
  (*created)->Flush();
  const FileSink::Stats stats = (*created)->stats();
  CHECK_EQ(stats.written, std::uint64_t{30});
  CHECK_EQ(stats.failed, std::uint64_t{0});
  CHECK_EQ(stats.compressed, std::uint64_t{0});
  CHECK_TRUE(stats.deleted > 0);

  std::uint64_t total = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.is_directory());
    const std::string name = entry.path().filename().string();
    if (!name.empty() && name[0] == '.') continue;
    CHECK_TRUE(name.find(".zip") == std::string::npos);
    CHECK_TRUE(name.find(".tmp") == std::string::npos);
    CHECK_TRUE(entry.file_size() <= 100);
    total += entry.file_size();
  }
  CHECK_TRUE(total <= 200);
  (*created)->Close();
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, flat_file_sink_100b_file_230b_quota_exact_generations) {
  // 40 条 40/41 字节的行：100B/文件 → 每文件 2 条，共 20 个序号；
  // 230B 活跃配额 → 只保留最后 2 个未压缩 .log（82+82=164 ≤ 230），前 18 个变成 .log.zip。
  const auto root = UniqueDir("flatexact");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 230;
  options.compress_old = true;
  options.max_archives = 0;  // 不限归档保留数
  options.pattern = "{message}";
  options.flush_each = true;
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;

  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'x');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
  }
  (*created)->Flush();  // 等待后台压缩队列排空
  const FileSink::Stats stats = (*created)->stats();
  CHECK_EQ(stats.written, std::uint64_t{40});
  CHECK_EQ(stats.failed, std::uint64_t{0});
  CHECK_EQ(stats.compress_failed, std::uint64_t{0});
  CHECK_EQ(stats.compressed, std::uint64_t{18});
  CHECK_EQ(stats.pending_compressions, std::uint64_t{0});
  CHECK_EQ(stats.quota_bytes, std::uint64_t{230});
  CHECK_EQ(stats.active_files, std::uint64_t{2});
  CHECK_EQ(stats.active_bytes, std::uint64_t{164});
  CHECK_EQ(stats.archived_files, std::uint64_t{18});
  CHECK_EQ(stats.deleted, std::uint64_t{0});
  (*created)->Close();

  const std::string date = CurrentDate();
  const std::string prefix = "a.b." + date + ".";
  std::size_t active_logs = 0;
  std::size_t zips = 0;
  std::uint64_t active_bytes = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    const std::string name = entry.path().filename().string();
    if (!name.empty() && name[0] == '.') continue;
    if (name == prefix + "19.log" || name == prefix + "20.log") {
      ++active_logs;
      active_bytes += entry.file_size();
      CHECK_EQ(entry.file_size(), std::uintmax_t{82});
    } else if (name.size() > 8 && name.substr(name.size() - 8) == ".log.zip") {
      ++zips;
    } else {
      CHECK_TRUE(false);
    }
  }
  CHECK_EQ(active_logs, std::size_t{2});
  CHECK_EQ(zips, std::size_t{18});
  CHECK_EQ(active_bytes, std::uint64_t{164});
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, flat_file_sink_enforces_lowered_quota_on_startup) {
  // 先以大配额写出 20 个未压缩 .log；再用 230 字节配额重启同一个目录，
  // Create 时应立即把旧文件回收成 .log.zip，只留下 .19.log/.20.log（82+82=164）。
  const auto root = UniqueDir("flatstartup");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 100000;  // 首次：不触发压缩
  options.compress_old = true;
  options.pattern = "{message}";
  const std::string payload(38, 'x');
  {
    auto first = FileSink::Create(options);
    CHECK_TRUE(first);
    if (!first) return;
    Logger logger(Level::kTrace, first->get());
    for (int i = 0; i < 40; ++i) {
      CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
    }
    (*first)->Flush();
    const FileSink::Stats first_stats = (*first)->stats();
    CHECK_EQ(first_stats.compressed, std::uint64_t{0});
    CHECK_EQ(first_stats.rotations, std::uint64_t{19});
    (*first)->Close();
  }
  options.quota_bytes = 230;
  auto reopened = FileSink::Create(options);
  CHECK_TRUE(reopened);
  if (reopened) {
    (*reopened)->Flush();  // 等待启动回收产生的后台压缩队列排空
    const FileSink::Stats stats = (*reopened)->stats();
    CHECK_EQ(stats.compressed, std::uint64_t{18});
    CHECK_EQ(stats.compress_failed, std::uint64_t{0});
    (*reopened)->Close();

    const std::string prefix = "a.b." + CurrentDate() + ".";
    std::size_t active_logs = 0;
    std::size_t zips = 0;
    std::uint64_t active_bytes = 0;
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
      const std::string name = entry.path().filename().string();
      if (!name.empty() && name[0] == '.') continue;
      if (name == prefix + "19.log" || name == prefix + "20.log") {
        ++active_logs;
        active_bytes += entry.file_size();
      } else if (name.size() > 8 && name.substr(name.size() - 8) == ".log.zip") {
        ++zips;
      } else {
        CHECK_TRUE(false);
      }
    }
    CHECK_EQ(active_logs, std::size_t{2});
    CHECK_EQ(zips, std::size_t{18});
    CHECK_EQ(active_bytes, std::uint64_t{164});
  }
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, flat_file_sink_accepts_dotted_process_name) {
  const auto root = UniqueDir("flatdot");
  CHECK_TRUE(SetProcessName("svc.worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = std::string(ProcessName());  // 含 '.' 的稳定进程名
  options.pattern = "{message}";
  options.flush_each = true;
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) {
    CHECK_TRUE(SetProcessName("main"));
    return;
  }
  Logger logger(Level::kTrace, created->get());
  CHECK_EQ(logger.Info("conn.a", "dot-line"), 0);
  (*created)->Close();
  const std::filesystem::path file = root / ("a.svc.worker." + CurrentDate() + ".1.log");
  CHECK_TRUE(std::filesystem::exists(file));
  CHECK_TRUE(ReadFile(file).find("dot-line") != std::string::npos);
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, flat_file_sink_resumes_existing_file_after_restart) {
  const auto root = UniqueDir("flatresume");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 64 * 1024;
  options.quota_bytes = 256 * 1024;
  options.pattern = "{message}";
  const std::string date = CurrentDate();
  const std::filesystem::path file = root / ("a.b." + date + ".1.log");
  {
    auto first = FileSink::Create(options);
    CHECK_TRUE(first);
    if (!first) return;
    Logger logger(Level::kTrace, first->get());
    CHECK_EQ(logger.Info("x", "first-line"), 0);
    (*first)->Close();
  }
  {
    auto second = FileSink::Create(options);
    CHECK_TRUE(second);
    if (!second) return;
    const FileSink::Stats before = (*second)->stats();
    CHECK_EQ(before.rotations, std::uint64_t{0});
    Logger logger(Level::kTrace, second->get());
    CHECK_EQ(logger.Info("x", "second-line"), 0);
    (*second)->Flush();
    (*second)->Close();
  }
  const std::string content = ReadFile(file);
  CHECK_TRUE(content.find("first-line") != std::string::npos);
  CHECK_TRUE(content.find("second-line") != std::string::npos);
  // 续写同一个文件，没有新建 .2.log。
  CHECK_FALSE(std::filesystem::exists(root / ("a.b." + date + ".2.log")));
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, flat_file_sink_gzip_archive_and_stats) {
  const auto root = UniqueDir("flatgzip");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 230;
  options.compress_old = true;
  options.archive_format = ArchiveFormat::kGzip;
  options.async_compress = false;  // 同步压缩路径
  options.max_archives = 0;
  options.pattern = "{message}";
  options.flush_each = true;
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'g');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
  }
  const FileSink::Stats stats = (*created)->stats();
  CHECK_EQ(stats.written, std::uint64_t{40});
  CHECK_EQ(stats.compressed, std::uint64_t{18});
  CHECK_EQ(stats.compress_failed, std::uint64_t{0});
  CHECK_EQ(stats.archived_files, std::uint64_t{18});
  CHECK_EQ(stats.active_files, std::uint64_t{2});
  CHECK_EQ(stats.active_bytes, std::uint64_t{164});
  CHECK_EQ(stats.quota_bytes, std::uint64_t{230});
  (*created)->Close();

  const std::string prefix = "a.b." + CurrentDate() + ".";
  std::size_t active_logs = 0;
  std::size_t gz_archives = 0;
  std::size_t zips = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    const std::string name = entry.path().filename().string();
    if (!name.empty() && name[0] == '.') continue;
    CHECK_TRUE(name.rfind(prefix, 0) == 0);
    CHECK_TRUE(name.find(".tmp") == std::string::npos);
    if (name.size() > 7 && name.substr(name.size() - 7) == ".log.gz") {
      ++gz_archives;
      const std::string bytes = ReadFile(entry.path());
      CHECK_TRUE(bytes.size() > 18);
      CHECK_EQ(static_cast<unsigned char>(bytes[0]), static_cast<unsigned char>(0x1f));
      CHECK_EQ(static_cast<unsigned char>(bytes[1]), static_cast<unsigned char>(0x8b));
    } else if (name.size() > 8 && name.substr(name.size() - 8) == ".log.zip") {
      ++zips;
    } else if (name.size() > 4 && name.substr(name.size() - 4) == ".log") {
      ++active_logs;
    } else {
      CHECK_TRUE(false);
    }
  }
  CHECK_EQ(active_logs, std::size_t{2});
  CHECK_EQ(gz_archives, std::size_t{18});
  CHECK_EQ(zips, std::size_t{0});
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, flat_file_sink_async_compression_drains_on_flush_and_close) {
  const auto root = UniqueDir("flatasync");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 230;
  options.compress_old = true;
  options.archive_format = ArchiveFormat::kGzip;
  options.async_compress = true;  // 默认异步压缩
  options.max_archives = 2;
  options.pattern = "{message}";
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'a');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
  }
  // 写路径只入队不阻塞；Flush 等待后台压缩队列排空并完成 max_archives 清理。
  (*created)->Flush();
  const FileSink::Stats stats = (*created)->stats();
  CHECK_EQ(stats.written, std::uint64_t{40});
  CHECK_EQ(stats.compress_failed, std::uint64_t{0});
  CHECK_EQ(stats.pending_compressions, std::uint64_t{0});
  CHECK_EQ(stats.active_files, std::uint64_t{2});
  CHECK_EQ(stats.active_bytes, std::uint64_t{164});
  CHECK_EQ(stats.archived_files, std::uint64_t{2});
  CHECK_EQ(stats.archives_removed, std::uint64_t{16});
  CHECK_TRUE(stats.compressed >= 18);
  (*created)->Close();
  std::size_t files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.is_directory());
    const std::string name = entry.path().filename().string();
    if (!name.empty() && name[0] == '.') continue;
    CHECK_TRUE(name.find(".tmp") == std::string::npos);
    ++files;
  }
  CHECK_EQ(files, std::size_t{4});  // 2 活跃 .log + 2 保留 .log.gz
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, batch_write_and_async_sink_batching) {
  const auto root = UniqueDir("batch");
  CHECK_TRUE(SetProcessName("worker"));

  // FileSink 平铺模式 WriteBatch：多条输出完整。
  {
    FileSink::Options options;
    options.directory = (root / "file").string();
    options.module = "batch";
    options.process = "worker";
    options.file_bytes = 256 * 1024;
    options.quota_bytes = 1024 * 1024;
    options.pattern = "{message}";
    options.io_buffer_bytes = 8192;
    auto file = FileSink::Create(options);
    CHECK_TRUE(file);
    if (!file) return;
    std::vector<std::string> msgs;
    std::vector<Record> records;
    msgs.reserve(100);
    records.reserve(100);
    for (int i = 0; i < 100; ++i) {
      msgs.push_back("file-batch-line-" + std::to_string(i));
      Record record{};
      record.level = Level::kInfo;
      record.tag = "conn.a";
      record.timestamp_ns = 1000 + static_cast<std::uint64_t>(i);
      record.message = msgs.back();
      records.push_back(record);
    }
    CHECK_EQ((*file)->WriteBatch(records), 0);
    (*file)->Flush();
    (*file)->Close();
    const std::string text = ReadLogFiles(root / "file", "batch.worker.");
    std::size_t newlines = 0;
    for (char c : text) newlines += c == '\n' ? 1 : 0;
    CHECK_EQ(newlines, std::size_t{100});
    CHECK_TRUE(text.find("file-batch-line-99") != std::string::npos);
    CHECK_TRUE(text.find("file-batch-line-0") != std::string::npos);
  }

  // 统一 FileSink 平铺模式 WriteBatch：仍然按条执行轮转/配额。
  {
    FileSink::Options options;
    options.directory = (root / "flatbatch").string();
    options.module = "a";
    options.process = "b";
    options.file_bytes = 512;
    options.quota_bytes = 2048;
    options.compress_old = true;
    options.archive_format = ArchiveFormat::kGzip;
    options.pattern = "{message}";
    options.flush_each = true;
    options.io_buffer_bytes = 8192;
    auto flat = FileSink::Create(options);
    CHECK_TRUE(flat);
    if (!flat) return;
    std::vector<std::string> msgs;
    std::vector<Record> records;
    msgs.reserve(50);
    records.reserve(50);
    for (int i = 0; i < 50; ++i) {
      msgs.push_back("flat-batch-line-" + std::to_string(i));
      Record record{};
      record.level = Level::kInfo;
      record.tag = "conn.a";
      record.timestamp_ns = 1000 + static_cast<std::uint64_t>(i);
      record.message = msgs.back();
      records.push_back(record);
    }
    CHECK_EQ((*flat)->WriteBatch(records), 0);
    (*flat)->Flush();
    const FileSink::Stats stats = (*flat)->stats();
    CHECK_EQ(stats.written, std::uint64_t{50});
    CHECK_EQ(stats.failed, std::uint64_t{0});
    CHECK_EQ(stats.pending_compressions, std::uint64_t{0});
    CHECK_TRUE(stats.active_files >= 1);
    CHECK_TRUE(stats.active_bytes <= 2048);
    (*flat)->Close();
  }

  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

namespace {
// 目录里是否残留压缩中间文件（`<归档名>.part.<pid>.<n>`）。
bool HasCompressionPartFile(const std::filesystem::path& root) {
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    const std::string name = entry.path().filename().string();
    if (name.find(".part.") != std::string::npos) return true;
  }
  return false;
}
}  // namespace

UVPP_TEST(log_route, async_compression_leaves_no_part_file_after_flush) {
  const auto root = UniqueDir("nopart");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "np";
  options.process = "worker";
  options.file_bytes = 100;
  options.quota_bytes = 300;
  options.compress_old = true;
  options.async_compress = true;
  options.archive_format = ArchiveFormat::kZip;
  options.max_archives = 0;
  options.pattern = "{message}";
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(40, 'p');
  bool clean = true;
  for (int round = 0; round < 20; ++round) {
    for (int i = 0; i < 20; ++i) {
      CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
    }
    (*created)->Flush();
    if (HasCompressionPartFile(root)) clean = false;
  }
  (*created)->Close();
  if (HasCompressionPartFile(root)) clean = false;
  CHECK_TRUE(clean);
  const FileSink::Stats stats = (*created)->stats();
  CHECK_TRUE(stats.compressed > 0);
  CHECK_EQ(stats.pending_compressions, std::uint64_t{0});
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, mmap_flat_layout_uses_flat_quota_and_archive) {
  const auto root = UniqueDir("mmapflat");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "mm";
  options.process = "worker";
  options.ring_bytes = 8192;
  options.file_bytes = 120;
  options.quota_bytes = 300;
  options.compress_old = true;
  options.archive_format = ArchiveFormat::kZip;
  options.max_archives = 0;
  options.flush_interval = std::chrono::milliseconds(0);
  options.sync_flush = true;
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  for (int i = 0; i < 24; ++i) {
    CHECK_EQ(logger.Info("conn.a", "flat-mmap-line-" + std::to_string(i)), 0);
  }
  (*created)->Flush();
  (*created)->Close();  // 排空平铺 sink 的后台压缩队列
  const FileSink::Stats fs = (*created)->stats();
  CHECK_EQ(fs.written, std::uint64_t{24});
  CHECK_EQ(fs.compress_failed, std::uint64_t{0});
  CHECK_EQ(fs.pending_compressions, std::uint64_t{0});
  CHECK_EQ(fs.quota_bytes, std::uint64_t{300});
  CHECK_TRUE(fs.rotations > 0);
  CHECK_TRUE(fs.compressed > 0);
  CHECK_EQ(fs.archived_files, fs.compressed);
  CHECK_TRUE(fs.active_bytes <= 300);
  CHECK_TRUE(fs.active_files >= 1);
  CHECK_EQ(fs.enqueued, std::uint64_t{24});
  CHECK_EQ(fs.flushed, std::uint64_t{24});
  CHECK_EQ(fs.io_errors, std::uint64_t{0});
  CHECK_EQ(fs.dropped, std::uint64_t{0});

  const std::string prefix = "mm.worker." + CurrentDate() + ".";
  std::size_t active_logs = 0;
  std::size_t zips = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.is_directory());
    const std::string name = entry.path().filename().string();
    if (name == ".mm.worker.mmap") continue;  // mmap 环形缓冲文件
    CHECK_TRUE(name.rfind(prefix, 0) == 0);
    CHECK_TRUE(name.find(".tmp") == std::string::npos);
    if (name.size() > 8 && name.substr(name.size() - 8) == ".log.zip") {
      ++zips;
    } else if (name.size() > 4 && name.substr(name.size() - 4) == ".log") {
      ++active_logs;
    } else {
      CHECK_TRUE(false);
    }
  }
  CHECK_TRUE(active_logs >= 1);
  CHECK_TRUE(zips >= 1);
  CHECK_TRUE(zips <= 24);
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, mmap_destination_template_and_filters) {
  const auto root = UniqueDir("mmapdest");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = (root / "{process}").string();
  options.module = "conn";
  options.tag_prefixes = {"conn."};
  options.level = Level::kWarn;
  options.ring_bytes = 4096;
  options.file_bytes = 64 * 1024;
  options.quota_bytes = 256 * 1024;
  options.flush_interval = std::chrono::milliseconds(0);
  options.sync_flush = true;
  auto created = OpenFileDestination(options);
  CHECK_TRUE(created);
  if (created) {
    Logger logger(Level::kTrace);
    logger.SetSink(*created);
    CHECK_EQ(logger.Info("conn.a", "info-filtered"), 0);
    CHECK_EQ(logger.Warn("conn.a", "warn-kept"), 0);
    CHECK_EQ(logger.Warn("msg.b", "other-module-filtered"), 0);
    auto* durable = dynamic_cast<FileSink*>(created->get());
    CHECK_TRUE(durable != nullptr);
    if (durable != nullptr) {
      durable->Flush();
      CHECK_EQ(durable->stats().dropped, std::uint64_t{0});
    }
    const std::string text = ReadLogFiles(root / "worker", "conn.");
    CHECK_TRUE(text.find("warn-kept") != std::string::npos);
    CHECK_TRUE(text.find("info-filtered") == std::string::npos);
    CHECK_TRUE(text.find("other-module-filtered") == std::string::npos);
  }
  CHECK_TRUE(SetProcessName("main"));
  RemoveDir(root);
}
// v5.91: 统一 FileSink（mmap WAL）无损持久化与崩溃恢复验收。
UVPP_TEST(log_route, file_sink_multithread_ring_full_never_drops_lines) {
  const auto root = UniqueDir("mtfull");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "mt";
  options.process = "worker";
  options.pattern = "{message}";
  options.ring_bytes = 4096;
  options.file_bytes = 64 * 1024;
  options.quota_bytes = 1024 * 1024;
  options.compress_old = false;
  options.flush_interval = std::chrono::milliseconds(0);
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(300, 'm');
  std::vector<std::thread> threads;
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 500; ++i) {
        CHECK_EQ(logger.Info("conn.mt", "t" + std::to_string(t) + "-" + std::to_string(i) + "-" + payload), 0);
      }
    });
  }
  for (auto& th : threads) th.join();
  (*created)->Flush();
  const FileSink::Stats st = (*created)->stats();
  CHECK_EQ(st.written, std::uint64_t{1000});
  CHECK_EQ(st.flushed, std::uint64_t{1000});
  CHECK_EQ(st.dropped, std::uint64_t{0});
  CHECK_EQ(st.failed, std::uint64_t{0});
  (*created)->Close();
  const std::string text = ReadLogFiles(root, "mt.worker.");
  std::size_t lines = 0;
  for (char c : text) lines += c == '\n' ? 1 : 0;
  CHECK_EQ(lines, std::size_t{1000});
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, durable_file_sink_flat_lossless_when_ring_full) {
  const auto root = UniqueDir("durableflat");
  CHECK_TRUE(SetProcessName("worker"));
  FileSink::Options options;
  options.directory = root.string();
  options.module = "mm";
  options.process = "worker";
  options.pattern = "{message}";
  options.ring_bytes = 1024;
  options.file_bytes = 64 * 1024;
  options.quota_bytes = 256 * 1024;
  options.compress_old = true;
  options.flush_interval = std::chrono::milliseconds(0);
  options.sync_flush = true;
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(280, 'x');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", "lossless-" + std::to_string(i) + "-" + payload), 0);
  }
  (*created)->Flush();
  const FileSink::Stats st = (*created)->stats();
  CHECK_EQ(st.written, std::uint64_t{40});
  CHECK_EQ(st.enqueued, std::uint64_t{40});
  CHECK_EQ(st.flushed, std::uint64_t{40});
  CHECK_EQ(st.dropped, std::uint64_t{0});
  CHECK_EQ(st.failed, std::uint64_t{0});
  CHECK_TRUE(st.active_files >= 1);
  CHECK_TRUE((*created)->mmap_path().find(".mmap") != std::string::npos);
  (*created)->Close();

  const std::string text = ReadLogFiles(root, "mm.worker.");
  CHECK_TRUE(text.find("lossless-0-") != std::string::npos);
  CHECK_TRUE(text.find("lossless-39-") != std::string::npos);
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

UVPP_TEST(log_route, durable_file_sink_crash_never_loses_any_line) {
#ifndef _WIN32
  const auto root = UniqueDir("durablecrash");
  std::error_code ec;
  std::filesystem::create_directories(root, ec);
  CHECK_TRUE(SetProcessName("worker"));
  const pid_t pid = ::fork();
  CHECK_TRUE(pid >= 0);
  if (pid == 0) {
    FileSink::Options options;
    options.directory = root.string();
    options.module = "crash";
    options.process = "worker";
    options.file_bytes = 64 * 1024;
    options.quota_bytes = 1024 * 1024;
    options.pattern = "{message}";
    options.ring_bytes = 4096;
    options.flush_interval = std::chrono::milliseconds(0);
    options.sync_flush = false;
    auto created = FileSink::Create(options);
    if (!created) ::_exit(2);
    auto sink = *created;
    for (int i = 0; i < 300; ++i) {
      Record r;
      r.level = Level::kInfo;
      r.tag = "crash";
      // `Record::message` 是 string_view：必须让字符串活到 Write 返回之后，
      // 直接赋一个 `a + b` 的临时串会变成悬垂视图（ASan 报 stack-use-after-scope）。
      const std::string line = "crash-line-" + std::to_string(i);
      r.message = line;
      if (sink->Write(r) != 0) ::_exit(3);
    }
    // 不 Flush、不 Close，直接退出模拟进程崩溃；环形 WAL 中必须有全部 300 行。
    ::_exit(0);
  }
  int status = 0;
  CHECK_TRUE(::waitpid(pid, &status, 0) == pid);
  CHECK_TRUE(WIFEXITED(status));
  CHECK_EQ(WEXITSTATUS(status), 0);

  FileSink::Options reopen;
  reopen.directory = root.string();
  reopen.module = "crash";
  reopen.process = "worker";
  reopen.file_bytes = 64 * 1024;
  reopen.quota_bytes = 1024 * 1024;
  reopen.pattern = "{message}";
  reopen.ring_bytes = 4096;
  reopen.flush_interval = std::chrono::milliseconds(0);
  auto recovered = FileSink::Create(reopen);
  CHECK_TRUE(recovered);
  if (!recovered) return;
  CHECK_TRUE((*recovered)->stats().recovered > 0);
  CHECK_EQ((*recovered)->stats().dropped, std::uint64_t{0});
  (*recovered)->Close();
  const std::string text = ReadLogFiles(root, "crash.worker.");
  for (int i = 0; i < 300; ++i) {
    CHECK_TRUE(text.find("crash-line-" + std::to_string(i) + "\n") != std::string::npos);
  }
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
#endif
}

UVPP_TEST(log_route, durable_file_sink_formats_pattern_json_and_filters) {
  const auto root = UniqueDir("durablefmt");
  FileSink::Options options;
  options.directory = root.string();
  options.module = "fmt";
  options.process = "main";
  options.pattern = "{process}|{module}|{message}";
  options.tag_prefixes = {"conn."};
  options.level = Level::kWarn;
  options.ring_bytes = 4096;
  options.flush_interval = std::chrono::milliseconds(0);
  options.sync_flush = true;
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  CHECK_EQ(logger.Info("conn.a", "filtered-level"), 0);
  CHECK_EQ(logger.Warn("msg.a", "filtered-tag"), 0);
  CHECK_EQ(logger.Warn("conn.a", "kept-pattern"), 0);
  (*created)->Flush();
  (*created)->Close();
  const std::string text = ReadLogFiles(root, "fmt.main.");
  CHECK_TRUE(text.find("main|conn.a|kept-pattern") != std::string::npos);
  CHECK_TRUE(text.find("filtered-level") == std::string::npos);
  CHECK_TRUE(text.find("filtered-tag") == std::string::npos);
  RemoveDir(root);
}

// 背压/失败契约（v7.23.0）：
// 1) `failed` 里"行太长写不进去"这一类单独记到 `overlong_records`，且不污染后续写入；
// 2) `pending_bytes` 是"受理了但还没进最终 .log"的水位：不清空就一直 > 0，Flush 后归 0。
UVPP_TEST(log_route, overlong_record_is_counted_separately_and_does_not_poison) {
  const auto root = UniqueDir("overlong");
  FileSink::Options options;
  options.directory = root.string();
  options.module = "ol";
  options.process = "main";
  options.file_bytes = 4096;
  options.quota_bytes = 0;
  options.flush_interval = std::chrono::milliseconds(0);
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string huge(8000, 'x');  // > max_record_bytes(4096)，也 > file_bytes
  CHECK_TRUE(logger.Info("conn.a", huge) != 0);
  const FileSink::Stats after_huge = (*created)->stats();
  CHECK_EQ(after_huge.written, std::uint64_t{0});
  CHECK_EQ(after_huge.failed, std::uint64_t{1});
  CHECK_EQ(after_huge.overlong_records, std::uint64_t{1});
  CHECK_EQ(after_huge.dropped, std::uint64_t{0});
  // 超长记录不毒化后续写入
  CHECK_EQ(logger.Info("conn.a", "after-huge"), 0);
  const FileSink::Stats after_ok = (*created)->stats();
  CHECK_EQ(after_ok.written, std::uint64_t{1});
  CHECK_EQ(after_ok.failed, std::uint64_t{1});
  CHECK_EQ(after_ok.overlong_records, std::uint64_t{1});
  (*created)->Flush();
  (*created)->Close();
  const std::string text = ReadLogFiles(root, "ol.main.");
  CHECK_TRUE(text.find("after-huge") != std::string::npos);
  RemoveDir(root);
}

UVPP_TEST(log_route, pending_bytes_tracks_unflushed_backlog) {
  const auto root = UniqueDir("pending");
  FileSink::Options options;
  options.directory = root.string();
  options.module = "pb";
  options.process = "main";
  options.file_bytes = 1 << 20;
  options.quota_bytes = 0;
  options.flush_interval = std::chrono::milliseconds(0);  // 只手动 Flush
  auto created = FileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(32, 'q');
  for (int i = 0; i < 16; ++i) CHECK_EQ(logger.Info("conn.a", payload), 0);
  const FileSink::Stats before = (*created)->stats();
  CHECK_EQ(before.written, std::uint64_t{16});
  CHECK_TRUE(before.pending_bytes > 0);              // 还在 WAL 窗口里
  CHECK_TRUE(before.pending_bytes <= 1u << 20);      // 水位不会超过一轮容量
  (*created)->Flush();
  const FileSink::Stats after = (*created)->stats();
  CHECK_EQ(after.pending_bytes, std::uint64_t{0});   // Flush 后全部进文件
  CHECK_EQ(after.written, before.written);
  CHECK_TRUE(after.flushes >= before.flushes + 1);
  (*created)->Close();
  const std::string text = ReadLogFiles(root, "pb.main.");
  CHECK_TRUE(text.find("qqqq") != std::string::npos);
  RemoveDir(root);
}

// 多进程同目录：两个进程用**同一个 module+process 名**写同一个平铺目录（真实部署里很常见：
// 同一服务的两个 worker 副本、或 fork 出来的子进程沿用父进程的进程名）。断言：
// 1) 一行业都不丢；2) 没有半行拼接/截断（每行都以自己的完整内容出现，且出现次数正好 1）；
// 3) 目录里不残留隐藏 WAL 文件。
UVPP_TEST(log_route, two_processes_same_module_never_lose_or_corrupt_lines) {
#ifndef _WIN32
  const auto root = UniqueDir("twoproc");
  std::error_code ec;
  std::filesystem::create_directories(root, ec);
  CHECK_TRUE(SetProcessName("worker"));
  constexpr int kPerProcess = 400;
  pid_t kids[2] = {0, 0};
  for (int k = 0; k < 2; ++k) {
    const pid_t pid = ::fork();
    CHECK_TRUE(pid >= 0);
    if (pid == 0) {
      FileSink::Options options;
      options.directory = root.string();
      options.module = "mp";
      options.process = "worker";
      options.file_bytes = 8 * 1024;
      options.quota_bytes = 0;  // 不压缩、不删文件：只验证"不丢 + 不串行"
      options.pattern = "{message}";
      options.ring_bytes = 4096;
      options.flush_interval = std::chrono::milliseconds(0);
      auto created = FileSink::Create(options);
      if (!created) ::_exit(2);
      auto sink = *created;
      for (int i = 0; i < kPerProcess; ++i) {
        Record r;
        r.level = Level::kInfo;
        r.tag = "mp";
        const std::string line = "k" + std::to_string(k) + "-line-" + std::to_string(i);
        r.message = line;
        if (sink->Write(r) != 0) ::_exit(3);
      }
      sink->Flush();
      sink->Close();
      ::_exit(0);
    }
    kids[k] = pid;
  }
  for (int k = 0; k < 2; ++k) {
    int status = 0;
    CHECK_TRUE(::waitpid(kids[k], &status, 0) == kids[k]);
    CHECK_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }
  // 拼一个前导换行当哨兵：分片文件的第一行本身没有前导 '\n'，直接搜 needle 会把它误判成丢行
  const std::string all = "\n" + ReadLogFiles(root, "mp.worker.");
  int missing = 0;
  int duplicated = 0;
  for (int k = 0; k < 2; ++k) {
    for (int i = 0; i < kPerProcess; ++i) {
      const std::string line = "k" + std::to_string(k) + "-line-" + std::to_string(i);
      // 用 "\n<line>\n" 包住匹配，避免 "line-1" 命中 "line-10"
      const std::string needle = "\n" + line + "\n";
      const std::size_t first = all.find(needle);
      if (first == std::string::npos) {
        ++missing;
        continue;
      }
      if (all.find(needle, first + 1) != std::string::npos) ++duplicated;
    }
  }
  CHECK_EQ(missing, 0);
  CHECK_EQ(duplicated, 0);
  // 目录里不应残留隐藏 WAL（`.mp.worker.mmap` 是设计上的目的地标记文件，不算残留）
  int stray = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind(".uvpp-wal.", 0) == 0) ++stray;
  }
  CHECK_EQ(stray, 0);
  // 每个进程必须拿到自己的分片：同一个 .log 被两个进程各写一半就等于丢行
  int shards = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind("mp.worker.", 0) == 0 && name.size() > 4 &&
        name.compare(name.size() - 4, 4, ".log") == 0) {
      ++shards;
    }
  }
  CHECK_TRUE(shards >= 2);
  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
#endif
}

// 配额执行必须放过"另一个活实例正在写的文件"：同 module×process 的第二个 sink 以紧配额启动时，
// 只看得到别人已经写下的 .log，如果它把这些文件压缩/删除，活着的那个实例会继续写进已 unlink 的
// inode（数据静默消失）或留下半截归档。这里断言第二个实例"宁可短暂超配额也不动别人的活文件"。
UVPP_TEST(log_route, quota_never_evicts_a_live_peers_files) {
  const auto root = UniqueDir("livepeer");
  FileSink::Options a;
  a.directory = root.string();
  a.module = "lp";
  a.process = "worker";
  a.file_bytes = 2048;
  a.quota_bytes = 0;
  a.pattern = "{message}";
  a.flush_interval = std::chrono::milliseconds(0);
  auto sink_a = FileSink::Create(a);
  CHECK_TRUE(sink_a);
  if (!sink_a) return;
  Logger logger(Level::kTrace, sink_a->get());
  for (int i = 0; i < 120; ++i) CHECK_EQ(logger.Info("lp.a", "peer-line-" + std::to_string(i)), 0);
  (*sink_a)->Flush();

  // 第二个实例：同一 module×process，配额压到 4 KiB（远小于已有数据），要求压缩旧文件
  FileSink::Options b = a;
  b.quota_bytes = 4096;
  b.compress_old = true;
  b.archive_format = ArchiveFormat::kZip;
  auto sink_b = FileSink::Create(b);
  CHECK_TRUE(sink_b);
  if (!sink_b) return;
  const FileSink::Stats sb = (*sink_b)->stats();
  CHECK_EQ(sb.compressed, std::uint64_t{0});   // 没动别人的活文件
  CHECK_EQ(sb.deleted, std::uint64_t{0});
  CHECK_TRUE(sb.archived_files == 0);

  // A 的 120 行必须一行不少
  const std::string all = "\n" + ReadLogFiles(root, "lp.worker.");
  int missing = 0;
  for (int i = 0; i < 120; ++i) {
    const std::string needle = "\npeer-line-" + std::to_string(i) + "\n";
    if (all.find(needle) == std::string::npos) ++missing;
  }
  CHECK_EQ(missing, 0);
  // A 还能继续写并且不丢
  for (int i = 120; i < 160; ++i) CHECK_EQ(logger.Info("lp.a", "peer-line-" + std::to_string(i)), 0);
  (*sink_a)->Flush();
  const std::string after = "\n" + ReadLogFiles(root, "lp.worker.");
  CHECK_TRUE(after.find("\npeer-line-159\n") != std::string::npos);
  (*sink_b)->Close();
  (*sink_a)->Close();
  RemoveDir(root);
}
