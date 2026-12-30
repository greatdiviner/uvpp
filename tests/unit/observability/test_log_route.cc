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
      CHECK_EQ(queued_records[0].process_name, std::string("worker"));
    }
    (*queued)->Close();
  }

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
  CHECK_TRUE(SetProcessName("worker"));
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

    const std::filesystem::path file = root / "worker" / ("conn-" + CurrentYear() + ".log");
    CHECK_TRUE(std::filesystem::exists(file));
    const std::string content = ReadFile(file);
    CHECK_TRUE(content.find("worker|conn.link|hello-file") != std::string::npos);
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
  options.default_flat.file.flush_each = true;

  RouteSpec main_conn;
  main_conn.process = "main";
  main_conn.modules = {"conn."};
  main_conn.kind = RouteKind::kFlat;
  main_conn.flat.file.flush_each = true;

  RouteSpec conn;
  conn.modules = {"conn."};
  conn.kind = RouteKind::kFlat;
  conn.flat.file.pattern = "{process}|{module}|{message}";
  conn.flat.file.flush_each = true;

  RouteSpec msg;
  msg.modules = {"msg."};
  msg.kind = RouteKind::kFlat;
  msg.flat.file.json = true;
  msg.flat.file.flush_each = true;

  options.routes = {main_conn, conn, msg};
  options.async = true;
  auto setup = SetupProcessLogger(options);
  CHECK_TRUE(setup);
  if (!setup) return;
  auto handle = *setup;
  CHECK_TRUE(handle.valid());
  CHECK_EQ(std::string(ProcessName()), std::string("worker"));

  CHECK_EQ(UVPP_LOG_INFO("conn.link", "c-line"), 0);
  CHECK_EQ(UVPP_LOG_INFO("msg.push", "m-line"), 0);
  CHECK_EQ(UVPP_LOG_INFO("live.room", "l-line"), 0);

  handle.Flush();  // 通过句柄刷新所有 AsyncSink 与底层 FlatFileSink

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
    CHECK_EQ(static_cast<int>(dst.kind), static_cast<int>(RouteKind::kFlat));
    CHECK_TRUE(dst.has_flat);
    CHECK_FALSE(dst.has_mmap);
    CHECK_EQ(dst.flat.written, std::uint64_t{1});
    CHECK_EQ(dst.flat.failed, std::uint64_t{0});
    CHECK_EQ(dst.flat.quota_bytes, std::uint64_t{3u << 20});
    CHECK_TRUE(dst.flat.active_files >= 1);
    CHECK_TRUE(dst.flat.active_bytes > 0);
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

  // 所有日志直接平铺在根目录下，没有子目录。
  std::size_t regular_files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.is_directory());
    if (entry.is_regular_file()) ++regular_files;
  }
  CHECK_EQ(regular_files, std::size_t{3});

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

UVPP_TEST(log_route, flat_file_sink_flat_name_rotation_quota_and_zip) {
  const auto root = UniqueDir("flatquota");
  CHECK_TRUE(SetProcessName("worker"));
  FlatFileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 230;
  options.compress_old = true;
  options.max_archives = 2;
  options.file.pattern = "{message}";
  options.file.flush_each = true;
  auto created = FlatFileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;

  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'x');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
  }
  (*created)->Flush();  // 等待后台压缩队列排空
  const FlatFileSink::Stats stats = (*created)->stats();
  CHECK_EQ(stats.written, std::uint64_t{40});
  CHECK_EQ(stats.failed, std::uint64_t{0});
  CHECK_EQ(stats.compress_failed, std::uint64_t{0});
  CHECK_TRUE(stats.rotated > 0);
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
  FlatFileSink::Options options;
  options.directory = root.string();
  options.module = "mod";
  options.process = "worker";
  options.file_bytes = 100;
  options.quota_bytes = 200;
  options.compress_old = false;
  options.file.pattern = "{message}";
  auto created = FlatFileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'y');
  for (int i = 0; i < 30; ++i) {
    CHECK_EQ(logger.Info("x", payload + std::to_string(i)), 0);
  }
  const FlatFileSink::Stats stats = (*created)->stats();
  CHECK_EQ(stats.written, std::uint64_t{30});
  CHECK_EQ(stats.failed, std::uint64_t{0});
  CHECK_EQ(stats.compressed, std::uint64_t{0});
  CHECK_TRUE(stats.deleted > 0);

  std::uint64_t total = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.is_directory());
    const std::string name = entry.path().filename().string();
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
  FlatFileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 230;
  options.compress_old = true;
  options.max_archives = 0;  // 不限归档保留数
  options.file.pattern = "{message}";
  options.file.flush_each = true;
  auto created = FlatFileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;

  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'x');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
  }
  (*created)->Flush();  // 等待后台压缩队列排空
  const FlatFileSink::Stats stats = (*created)->stats();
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
  FlatFileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 100000;  // 首次：不触发压缩
  options.compress_old = true;
  options.file.pattern = "{message}";
  const std::string payload(38, 'x');
  {
    auto first = FlatFileSink::Create(options);
    CHECK_TRUE(first);
    if (!first) return;
    Logger logger(Level::kTrace, first->get());
    for (int i = 0; i < 40; ++i) {
      CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
    }
    const FlatFileSink::Stats first_stats = (*first)->stats();
    CHECK_EQ(first_stats.compressed, std::uint64_t{0});
    CHECK_EQ(first_stats.rotated, std::uint64_t{19});
    (*first)->Close();
  }
  options.quota_bytes = 230;
  auto reopened = FlatFileSink::Create(options);
  CHECK_TRUE(reopened);
  if (reopened) {
    (*reopened)->Flush();  // 等待启动回收产生的后台压缩队列排空
    const FlatFileSink::Stats stats = (*reopened)->stats();
    CHECK_EQ(stats.compressed, std::uint64_t{18});
    CHECK_EQ(stats.compress_failed, std::uint64_t{0});
    (*reopened)->Close();

    const std::string prefix = "a.b." + CurrentDate() + ".";
    std::size_t active_logs = 0;
    std::size_t zips = 0;
    std::uint64_t active_bytes = 0;
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
      const std::string name = entry.path().filename().string();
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
  FlatFileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = std::string(ProcessName());  // 含 '.' 的稳定进程名
  options.file.pattern = "{message}";
  options.file.flush_each = true;
  auto created = FlatFileSink::Create(options);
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
  FlatFileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 64 * 1024;
  options.quota_bytes = 256 * 1024;
  options.file.pattern = "{message}";
  const std::string date = CurrentDate();
  const std::filesystem::path file = root / ("a.b." + date + ".1.log");
  {
    auto first = FlatFileSink::Create(options);
    CHECK_TRUE(first);
    if (!first) return;
    Logger logger(Level::kTrace, first->get());
    CHECK_EQ(logger.Info("x", "first-line"), 0);
    (*first)->Close();
  }
  {
    auto second = FlatFileSink::Create(options);
    CHECK_TRUE(second);
    if (!second) return;
    const FlatFileSink::Stats before = (*second)->stats();
    CHECK_EQ(before.rotated, std::uint64_t{0});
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
  FlatFileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 230;
  options.compress_old = true;
  options.archive_format = ArchiveFormat::kGzip;
  options.async_compress = false;  // 同步压缩路径
  options.max_archives = 0;
  options.file.pattern = "{message}";
  options.file.flush_each = true;
  auto created = FlatFileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'g');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
  }
  const FlatFileSink::Stats stats = (*created)->stats();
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
  FlatFileSink::Options options;
  options.directory = root.string();
  options.module = "a";
  options.process = "b";
  options.file_bytes = 100;
  options.quota_bytes = 230;
  options.compress_old = true;
  options.archive_format = ArchiveFormat::kGzip;
  options.async_compress = true;  // 默认异步压缩
  options.max_archives = 2;
  options.file.pattern = "{message}";
  auto created = FlatFileSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  const std::string payload(38, 'a');
  for (int i = 0; i < 40; ++i) {
    CHECK_EQ(logger.Info("conn.a", payload + std::to_string(i)), 0);
  }
  // 写路径只入队不阻塞；Flush 等待后台压缩队列排空并完成 max_archives 清理。
  (*created)->Flush();
  const FlatFileSink::Stats stats = (*created)->stats();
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

  // FileSink::WriteBatch：一次锁、一次 flush，多条输出完整。
  {
    FileSink::Options options;
    options.path = (root / "file" / "batch.log").string();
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
    const std::string text = ReadFile(root / "file" / "batch.log");
    std::size_t newlines = 0;
    for (char c : text) newlines += c == '\n' ? 1 : 0;
    CHECK_EQ(newlines, std::size_t{100});
    CHECK_TRUE(text.find("file-batch-line-99") != std::string::npos);
    CHECK_TRUE(text.find("file-batch-line-0") != std::string::npos);
  }

  // FlatFileSink::WriteBatch：仍然按条执行轮转/配额，批量 flush。
  {
    FlatFileSink::Options options;
    options.directory = (root / "flatbatch").string();
    options.module = "a";
    options.process = "b";
    options.file_bytes = 512;
    options.quota_bytes = 2048;
    options.compress_old = true;
    options.archive_format = ArchiveFormat::kGzip;
    options.file.pattern = "{message}";
    options.file.flush_each = true;
    options.file.io_buffer_bytes = 8192;
    auto flat = FlatFileSink::Create(options);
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
    const FlatFileSink::Stats stats = (*flat)->stats();
    CHECK_EQ(stats.written, std::uint64_t{50});
    CHECK_EQ(stats.failed, std::uint64_t{0});
    CHECK_EQ(stats.pending_compressions, std::uint64_t{0});
    CHECK_TRUE(stats.active_files >= 1);
    CHECK_TRUE(stats.active_bytes <= 2048);
    (*flat)->Close();
  }

  // AsyncSink 批量出队 + 批量写入内层 FlatFileSink。
  {
    FlatFileSink::Options options;
    options.directory = (root / "asyncbatch").string();
    options.module = "a";
    options.process = "b";
    options.file_bytes = 2048;
    options.quota_bytes = 8192;
    options.compress_old = true;
    options.archive_format = ArchiveFormat::kZip;
    options.file.pattern = "{message}";
    auto flat = FlatFileSink::Create(options);
    CHECK_TRUE(flat);
    if (!flat) return;
    AsyncSink::Options async_options;
    async_options.capacity = 1024;
    async_options.overflow = AsyncSink::Overflow::kBlock;
    auto async = AsyncSink::Create(*flat, async_options);
    CHECK_TRUE(async);
    if (!async) return;
    Logger logger(Level::kTrace);
    logger.SetSink(*async);
    for (int i = 0; i < 200; ++i) {
      CHECK_EQ(logger.Info("conn.a", "async-batch-line-" + std::to_string(i)), 0);
    }
    (*async)->Flush();
    const AsyncSink::AsyncStats async_stats = (*async)->stats();
    CHECK_EQ(async_stats.enqueued, std::uint64_t{200});
    CHECK_EQ(async_stats.written, std::uint64_t{200});
    CHECK_EQ(async_stats.dropped, std::uint64_t{0});
    CHECK_EQ(async_stats.failed, std::uint64_t{0});
    const FlatFileSink::Stats flat_stats = (*flat)->stats();
    CHECK_EQ(flat_stats.written, std::uint64_t{200});
    CHECK_EQ(flat_stats.failed, std::uint64_t{0});
    CHECK_EQ(flat_stats.pending_compressions, std::uint64_t{0});
    CHECK_TRUE(flat_stats.active_files >= 1);
    CHECK_TRUE(flat_stats.active_bytes <= 8192);
    (*async)->Close();  // 关闭 AsyncSink 后再关闭内层
    (*flat)->Close();
  }

  RemoveDir(root);
  CHECK_TRUE(SetProcessName("main"));
}

#if defined(UVPP_HAS_LOG_MMAP) && UVPP_HAS_LOG_MMAP
UVPP_TEST(log_route, mmap_flat_layout_uses_flat_quota_and_archive) {
  const auto root = UniqueDir("mmapflat");
  CHECK_TRUE(SetProcessName("worker"));
  MmapSink::Options options;
  options.log_dir = root.string();
  options.name_prefix = "mm";
  options.module = "mm";
  options.process = "worker";
  options.ring_bytes = 8192;
  options.max_file_bytes = 120;
  options.quota_bytes = 300;
  options.compress_old = true;
  options.archive_format = ArchiveFormat::kZip;
  options.max_archives = 0;
  options.flat_layout = true;
  options.flush_interval = std::chrono::milliseconds(0);
  options.sync_flush = true;
  auto created = MmapSink::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  Logger logger(Level::kTrace, created->get());
  for (int i = 0; i < 24; ++i) {
    CHECK_EQ(logger.Info("conn.a", "flat-mmap-line-" + std::to_string(i)), 0);
  }
  CHECK_EQ((*created)->Flush(), 0);
  (*created)->Close();  // 排空平铺 sink 的后台压缩队列
  CHECK_TRUE((*created)->uses_flat_layout());
  const FlatFileSink::Stats fs = (*created)->flat_stats();
  CHECK_EQ(fs.written, std::uint64_t{24});
  CHECK_EQ(fs.compress_failed, std::uint64_t{0});
  CHECK_EQ(fs.pending_compressions, std::uint64_t{0});
  CHECK_EQ(fs.quota_bytes, std::uint64_t{300});
  CHECK_TRUE(fs.rotated > 0);
  CHECK_TRUE(fs.compressed > 0);
  CHECK_EQ(fs.archived_files, fs.compressed);
  CHECK_TRUE(fs.active_bytes <= 300);
  CHECK_TRUE(fs.active_files >= 1);
  const MmapSinkStats ms = (*created)->stats();
  CHECK_EQ(ms.frames_enqueued, std::uint64_t{24});
  CHECK_EQ(ms.frames_flushed, std::uint64_t{24});
  CHECK_EQ(ms.io_errors, std::uint64_t{0});
  CHECK_TRUE(ms.archive_rolls > 0);

  const std::string prefix = "mm.worker." + CurrentDate() + ".";
  std::size_t active_logs = 0;
  std::size_t zips = 0;
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    CHECK_FALSE(entry.is_directory());
    const std::string name = entry.path().filename().string();
    if (name == "mm.mmap") continue;  // mmap 环形缓冲文件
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
    const std::string text = ReadLogFiles(root / "worker", "conn_");
    CHECK_TRUE(text.find("warn-kept") != std::string::npos);
    CHECK_TRUE(text.find("info-filtered") == std::string::npos);
    CHECK_TRUE(text.find("other-module-filtered") == std::string::npos);
  }
  CHECK_TRUE(SetProcessName("main"));
  RemoveDir(root);
}
#endif