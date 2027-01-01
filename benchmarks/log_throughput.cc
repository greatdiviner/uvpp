// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// log_throughput: the logger's four regression scenarios plus a gate that fails
// on drift instead of asking a human to eyeball a number.
//
//   uvpp_bench_log                 # measure, print the table, never fail
//   uvpp_bench_log --gate          # 5 rounds each, median vs budget, fail on >+5%
//   uvpp_bench_log --gate --record # write this host's medians as the new budget
//
// Why N rounds and not one run: this class of box scatters 20-70% between single
// runs of the same binary (turbo, co-tenants, page-cache state). Two estimators
// come out of the rounds: the median (printed, what a user feels) and the best
// round (the verdict, because it is the achievable floor). The gate judges the
// floor: a real regression moves it, while noise can only make it look better.
// Gating on the median was tried first and failed 1 in 3 runs at +5.7% on a
// scenario whose own spread inside one recording was already 6%.
//
// Why budgets are keyed by machine class: absolute milliseconds mean nothing
// across hosts (a 4-core laptop is 2.5x this box). A budget file holds one row
// per (class, scenario), so each host is judged against itself. An unknown class
// prints its numbers and passes - that is how a new host seeds its first row.

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_sinks.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#else
#include <sched.h>
#include <unistd.h>
#endif

namespace {

using uvpp::log::FileSink;
using uvpp::log::JsonFormatter;
using uvpp::log::Level;
using uvpp::log::Logger;
using uvpp::log::Record;
using uvpp::log::Sink;

// 32 ASCII bytes and the same message with the Chinese + latin mix that real
// production lines carry: the UTF-8 branch is the most expensive part of JSON
// escaping, so it gets its own scenario instead of hiding inside an average.
const char kAscii[] = "01234567890123456789012345678901";
const char kUtf8[] =
    "任务接入失败 正在重试 kcp handshake 超时 retry=3 中断 生产环境 节点 node-9 "
    "请求 req-7 会话 sid-main-42 上游 connect 失败 已回退至备用接入点 序号 12";

class NullSink final : public Sink {
 public:
  int Write(const Record&) noexcept override { return 0; }
};

// Formats and throws the bytes away. NullSink never reaches the formatter, so it
// cannot price rendering; this one prices exactly rendering.
class FmtOnlySink final : public Sink {
 public:
  explicit FmtOnlySink(std::shared_ptr<uvpp::log::Formatter> f) : f_(std::move(f)) {}
  int Write(const Record& r) noexcept override {
    std::size_t w = 0;
    return f_->Format(r, std::span<char>(buf_.data(), buf_.size()), &w);
  }

 private:
  std::shared_ptr<uvpp::log::Formatter> f_;
  std::vector<char> buf_ = std::vector<char>(8192);
};

enum class Shape {
  kFormatOnly,  // JsonFormatter 渲染，丢弃
  kFileText,    // 默认文本模板 + FileSink（端到端落盘）
  kFileJson,    // JsonFormatter + FileSink（端到端落盘）
};

struct Scenario {
  const char* name;
  const char* message;
  Shape shape;
};

// Four cells: render vs end-to-end, ASCII vs UTF-8. Render-only is stable enough
// to catch a 2% formatter regression; end-to-end carries the WAL/rotation noise
// and is judged at the same 5% because its median is what matters.
const Scenario kScenarios[] = {
    {"fmt_json", kAscii, Shape::kFormatOnly},
    {"fmt_json_utf8", kUtf8, Shape::kFormatOnly},
    {"real_json", kAscii, Shape::kFileJson},
    {"real_json_utf8", kUtf8, Shape::kFileJson},
    {"real_text_utf8", kUtf8, Shape::kFileText},
};

constexpr int kRecords = 200000;
constexpr std::size_t kFileBytes = 256 * 1024;

double MsSince(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

// 标定：一段与日志毫无关系的定长计算，只用来量"这台机器此刻有多快"。
// 判分用 `场景耗时 / 标定耗时` 这个无量纲比值，所以频率、邻居、页缓存这些
// 同时作用于两者的抖动会互相抵消——这是同一窗口内才能成立的比较。
// 取 8 轮里的最好一轮（可达下界），抖动只会让它更好，不会让它更差。
double Calibrate() {
  // 每轮 ~10 ms：to_chars 出变长十进制 + 64 字节定长填充 + 依赖前值的折叠。
  // 用 volatile 落点锚住，否则编译器会把整段写成死代码（第一版就是这样，
  // 标定量出 0.08 ms，比一次系统调用还短，等于没标定）。
  constexpr int kIterations = 1000000;
  static volatile std::uint64_t g_sink = 0;
  double best = 0.0;
  for (int round = 0; round < 8; ++round) {
    char buf[160];
    std::uint64_t acc = 1469598103934665603ULL;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIterations; ++i) {
      char* p = std::to_chars(buf, buf + sizeof(buf), static_cast<unsigned>(i)).ptr;
      *p++ = 0;
      const char fill = static_cast<char>(((acc >> 33) ^ static_cast<std::uint64_t>(i)) & 0x3f);
      for (int k = 0; k < 64; ++k) p[k] = static_cast<char>('a' + ((fill + k) & 0x0f));
      acc = (acc ^ static_cast<std::uint64_t>(p - buf)) * 1099511628211ULL;
      acc = (acc ^ static_cast<unsigned char>(p[fill & 0x3f])) * 1099511628211ULL;
    }
    const double ms = MsSince(t0, std::chrono::steady_clock::now());
    g_sink = acc;
    if (best <= 0.0 || ms < best) best = ms;
  }
  return best;
}

// Best effort: pin this thread to one CPU so the OS cannot migrate the loop
// halfway through a round. Returns the CPU it landed on, or -1.
int PinThisThread() {
#if defined(_WIN32)
  const int cpu = 0;
  if (::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(1) << cpu) == 0) return -1;
  return cpu;
#elif defined(__APPLE__)
  // macOS has no hard pinning; the affinity hint only groups threads so the
  // scheduler keeps them on one cluster.
  thread_affinity_policy_data_t policy{1};
  if (::thread_policy_set(::pthread_mach_thread_np(::pthread_self()), THREAD_AFFINITY_POLICY,
                          reinterpret_cast<thread_policy_t>(&policy), 1) != KERN_SUCCESS) {
    return -1;
  }
  return 0;
#else
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(0, &set);
  if (::sched_setaffinity(0, sizeof(set), &set) != 0) return -1;
  return 0;
#endif
}

std::string MachineClass() {
#if defined(_WIN32)
  return "windows";
#else
  std::string arch = "unknown";
  {
    struct utsname_buf {
      char sysname[65];
      char nodename[65];
      char release[65];
      char version[65];
      char machine[65];
    } u {};
    std::FILE* f = ::popen("uname -m", "r");
    if (f != nullptr) {
      char buf[64] = {};
      if (std::fgets(buf, sizeof(buf), f) != nullptr) {
        arch.assign(buf);
        while (!arch.empty() && (arch.back() == '\n' || arch.back() == ' ')) arch.pop_back();
      }
      ::pclose(f);
    }
    (void)u;
  }
  std::string model;
  std::ifstream in("/proc/cpuinfo");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("model name", 0) != 0) continue;
    const auto colon = line.find(':');
    if (colon == std::string::npos) continue;
    model = line.substr(colon + 1);
    while (!model.empty() && (model.front() == ' ' || model.front() == '\t')) model.erase(0, 1);
    while (!model.empty() && (model.back() == ' ' || model.back() == '\t')) model.pop_back();
    break;
  }
  if (model.empty()) return arch.empty() ? "unknown" : arch;
  // Keep it one TSV field, and short enough to read in a terminal.
  std::string slug;
  for (char c : model) {
    if (slug.size() >= 48) break;
    if (c == ' ' || c == '\t') {
      if (!slug.empty() && slug.back() != '-') slug.push_back('-');
      continue;
    }
    slug.push_back(c);
  }
  while (!slug.empty() && slug.back() == '-') slug.pop_back();
  return arch + "-" + slug;
#endif
}

struct BudgetRow {
  std::string machine;
  std::string scenario;
  double median_ms = 0.0;
  double tolerance_pct = 0.0;
};

std::vector<BudgetRow> LoadBudgets(const std::string& path) {
  std::vector<BudgetRow> rows;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    BudgetRow row;
    std::size_t p1 = line.find('\t');
    if (p1 == std::string::npos) continue;
    std::size_t p2 = line.find('\t', p1 + 1);
    if (p2 == std::string::npos) continue;
    std::size_t p3 = line.find('\t', p2 + 1);
    row.machine = line.substr(0, p1);
    row.scenario = line.substr(p1 + 1, p2 - p1 - 1);
    row.median_ms = std::atof(line.substr(p2 + 1, (p3 == std::string::npos ? line.size() : p3) - p2 - 1).c_str());
    if (p3 != std::string::npos) {
      std::size_t p4 = line.find('\t', p3 + 1);
      row.tolerance_pct = std::atof(
          line.substr(p3 + 1, (p4 == std::string::npos ? line.size() : p4) - p3 - 1).c_str());
    }
    if (row.tolerance_pct <= 0.0) row.tolerance_pct = 5.0;
    rows.push_back(std::move(row));
  }
  return rows;
}

bool WriteBudgets(const std::string& path, const std::string& machine,
                  const std::vector<BudgetRow>& measured) {
  std::vector<BudgetRow> rows = LoadBudgets(path);
  for (const BudgetRow& fresh : measured) {
    bool replaced = false;
    for (BudgetRow& row : rows) {
      if (row.machine != fresh.machine || row.scenario != fresh.scenario) continue;
      row.median_ms = fresh.median_ms;
      row.tolerance_pct = fresh.tolerance_pct;
      replaced = true;
      break;
    }
    if (!replaced) rows.push_back(fresh);
  }
  std::ofstream out(path);
  if (!out) return false;
  out << "# machine\tlog scenario\tbest ms\tbudget is +N% over best\n";
  out << "# machine is uname -m plus the cpuinfo model name; a row only ever\n";
  out << "# gates the class it names, so a new host starts by recording its own.\n";
  for (const BudgetRow& row : rows) {
    out << row.machine << '\t' << row.scenario << '\t';
    char num[32] = {};
    std::snprintf(num, sizeof(num), "%.3f", row.median_ms);
    out << num << '\t';
    std::snprintf(num, sizeof(num), "%.1f", row.tolerance_pct);
    out << num << '\n';
  }
  (void)machine;
  return true;
}

std::string TempDirFor(const char* scenario) {
#if defined(_WIN32)
  const char* base = std::getenv("TEMP");
  std::string root = base != nullptr ? base : ".";
#else
  std::string root = "/dev/shm";
  if (!std::filesystem::is_directory(root)) root = "/tmp";
#endif
  char pid[32] = {};
  std::snprintf(pid, sizeof(pid), "%ld", static_cast<long>(
#if defined(_WIN32)
                                              ::GetCurrentProcessId()
#else
                                              ::getpid()
#endif
                                              ));
  return root + "/uvpp-logbench-" + scenario + "-" + pid;
}

// One measured round. Returns milliseconds for the enqueue loop; Flush is
// excluded from the number (it is a different phase) but still timed so a
// regression in it shows in the report.
struct RoundResult {
  double loop_ms = 0.0;
  double flush_ms = 0.0;
  std::uint64_t bytes = 0;  // 落盘字节：为 0 说明这条场景什么都没写，门禁量的就是空转
};

RoundResult RunRound(const Scenario& scenario, std::shared_ptr<Sink>& fmt_sink_cache,
                     std::string* dir_out) {
  const std::string dir = TempDirFor(scenario.name);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  *dir_out = dir;

  RoundResult result;
  if (scenario.shape == Shape::kFormatOnly) {
    if (!fmt_sink_cache) {
      auto made = JsonFormatter::Create();
      if (!made) return result;
      fmt_sink_cache = std::make_shared<FmtOnlySink>(std::shared_ptr<uvpp::log::Formatter>(*made));
    }
    Logger logger(Level::kTrace, fmt_sink_cache.get());
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kRecords; ++i) (void)logger.Info("net.kcp", scenario.message);
    result.loop_ms = MsSince(t0, std::chrono::steady_clock::now());
    return result;
  }

  FileSink::Options options;
  options.directory = dir;
  options.module = "bench";
  options.process = "worker";
  options.file_bytes = kFileBytes;
  options.quota_bytes = 0;
  options.compress_old = false;
  options.async_compress = false;
  if (scenario.shape == Shape::kFileJson) options.json = true;
  auto created = FileSink::Create(options);
  if (!created) return result;
  auto sink = *created;
  Logger logger(Level::kTrace, sink.get());
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRecords; ++i) (void)logger.Info("net.kcp", scenario.message);
  const auto t1 = std::chrono::steady_clock::now();
  sink->Flush();
  const auto t2 = std::chrono::steady_clock::now();
  sink->Close();
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    std::error_code size_ec;
    if (entry.is_regular_file(size_ec)) result.bytes += entry.file_size(size_ec);
  }
  std::filesystem::remove_all(dir, ec);
  result.loop_ms = MsSince(t0, t1);
  result.flush_ms = MsSince(t1, t2);
  return result;
}

void Usage() {
  std::printf(
      "usage: uvpp_bench_log [options]\n"
      "  --gate              judge medians against the budget file, exit 1 on regression\n"
      "  --rounds=N          rounds per scenario in --gate mode (default 5)\n"
      "  --tolerance=PCT     budget slack when recording or overriding (default 5)\n"
      "  --budget=PATH       budget file (default $UVPP_LOG_BUDGETS or benchmarks/log_budgets.tsv)\n"
      "  --class=NAME        override the machine class key (default uname -m + cpu model)\n"
      "  --record            rewrite this class's rows with the medians just measured\n"
      "  --no-pin            do not pin this thread to one CPU\n"
      "  --scenario=NAME     run only one scenario (repeatable)\n");
}

}  // namespace

int main(int argc, char** argv) {
  bool gate = false;
  bool record = false;
  bool pin = true;
  int rounds = 5;
  double tolerance = 5.0;
  std::string budget_path;
  std::string machine_override;
  std::vector<std::string> only;

  for (int i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    if (std::strcmp(arg, "--gate") == 0) gate = true;
    else if (std::strcmp(arg, "--record") == 0) { record = true; gate = true; }
    else if (std::strcmp(arg, "--no-pin") == 0) pin = false;
    else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) { Usage(); return 0; }
    else if (std::strncmp(arg, "--rounds=", 9) == 0) rounds = std::atoi(arg + 9);
    else if (std::strncmp(arg, "--tolerance=", 12) == 0) tolerance = std::atof(arg + 12);
    else if (std::strncmp(arg, "--budget=", 9) == 0) budget_path = arg + 9;
    else if (std::strncmp(arg, "--class=", 8) == 0) machine_override = arg + 8;
    else if (std::strncmp(arg, "--scenario=", 11) == 0) only.emplace_back(arg + 11);
    else {
      std::fprintf(stderr, "unknown argument: %s\n", arg);
      Usage();
      return 2;
    }
  }
  if (rounds < 1) rounds = 1;

  if (budget_path.empty()) {
    const char* env = std::getenv("UVPP_LOG_BUDGETS");
    budget_path = env != nullptr ? env : "benchmarks/log_budgets.tsv";
  }

  const std::string machine = machine_override.empty() ? MachineClass() : machine_override;
  const int pinned = pin ? PinThisThread() : -1;

  std::printf("uvpp_bench_log  records=%d  file_bytes=%zu  rounds=%d\n", kRecords,
              static_cast<std::size_t>(kFileBytes), gate ? rounds : 1);
  const double cal_ms = Calibrate();
  std::printf("machine=%s  pin=%d  calib=%.2f ms  budgets=%s\n\n", machine.c_str(), pinned, cal_ms,
              budget_path.c_str());

  const std::vector<BudgetRow> budgets = LoadBudgets(budget_path);
  std::vector<BudgetRow> measured;
  std::shared_ptr<Sink> fmt_sink;
  bool failed = false;

  std::printf("%-16s %9s %9s %9s %8s %8s %7s  %s\n", "scenario", "median", "best", "worst",
              "score", "baseline", "B/rec", "verdict");
  for (const Scenario& scenario : kScenarios) {
    if (!only.empty()) {
      bool wanted = false;
      for (const std::string& name : only) {
        if (name == scenario.name) wanted = true;
      }
      if (!wanted) continue;
    }
    std::vector<double> loops;
    double flush_sum = 0.0;
    std::uint64_t bytes = 0;
    const int runs = gate ? rounds : 1;
    for (int r = 0; r < runs; ++r) {
      std::string dir;
      const RoundResult round = RunRound(scenario, fmt_sink, &dir);
      if (round.loop_ms <= 0.0) {
        std::fprintf(stderr, "scenario %s produced no timing (sink create failed?)\n", scenario.name);
        return 2;
      }
      loops.push_back(round.loop_ms);
      flush_sum += round.flush_ms;
      bytes = round.bytes;
      // A warm-up round would be better than a discard, but a discard is free:
      // the first round pays the page-cache and TLB bill for the rest.
      if (r == 0 && runs > 1) loops.clear();
    }
    if (loops.empty()) {
      std::string dir;
      const RoundResult round = RunRound(scenario, fmt_sink, &dir);
      loops.push_back(round.loop_ms);
      flush_sum += round.flush_ms;
    }
    std::sort(loops.begin(), loops.end());
    const double median = loops[loops.size() / 2];
    const double min = loops.front();
    const double max = loops.back();
    const double mean_flush = flush_sum / static_cast<double>(runs);

    double budget_ms = 0.0;
    double budget_tol = tolerance;
    for (const BudgetRow& row : budgets) {
      if (row.machine != machine || row.scenario != scenario.name) continue;
      budget_ms = row.median_ms;  // 存的是无量纲 score
      budget_tol = row.tolerance_pct;
      break;
    }
    const double score = min / (cal_ms > 0.0 ? cal_ms : 1.0);

    char verdict[128] = {};
    if (record) {
      std::snprintf(verdict, sizeof(verdict), "recording");
      BudgetRow row;
      row.machine = machine;
      row.scenario = scenario.name;
      row.median_ms = min / (cal_ms > 0.0 ? cal_ms : 1.0);  // 无量纲 score，见 Calibrate()
      row.tolerance_pct = tolerance;
      measured.push_back(std::move(row));
    } else if (!gate) {
      std::snprintf(verdict, sizeof(verdict), "-");
    } else if (budget_ms <= 0.0) {
      std::snprintf(verdict, sizeof(verdict), "no baseline");
    } else {
      const double limit = budget_ms * (1.0 + budget_tol / 100.0);
      const double delta_pct = (score - budget_ms) / budget_ms * 100.0;
      if (score > limit) {
        std::snprintf(verdict, sizeof(verdict), "REGRESSED %+.1f%% (limit +%.1f%%)", delta_pct,
                      budget_tol);
        failed = true;
      } else {
        std::snprintf(verdict, sizeof(verdict), "ok %+.1f%%", delta_pct);
      }
    }

    const double bytes_per_record = static_cast<double>(bytes) / static_cast<double>(kRecords);
    if (scenario.shape != Shape::kFormatOnly && bytes_per_record < 8.0) {
      std::printf("%-16s %9.2f %9.2f %9.2f %8.3f %8s %7.1f  %s\n", scenario.name, median, min, max,
                  score, "-", bytes_per_record, "REGRESSED: nothing was written");
      failed = true;
    } else if (budget_ms > 0.0) {
      std::printf("%-16s %9.2f %9.2f %9.2f %8.3f %8.3f %7.1f  %s\n", scenario.name, median, min, max,
                  score, budget_ms, bytes_per_record, verdict);
    } else {
      std::printf("%-16s %9.2f %9.2f %9.2f %8.3f %8s %7.1f  %s\n", scenario.name, median, min, max,
                  score, "-", bytes_per_record, verdict);
    }
    if (mean_flush > 0.0) {
      std::printf("%-16s %9.2f %9s %9s %8s %8s %7s  flush (excluded)\n", "", mean_flush, "", "",
                  "", "", "");
    }
  }

  if (record && !measured.empty()) {
    if (!WriteBudgets(budget_path, machine, measured)) {
      std::fprintf(stderr, "failed to write %s\n", budget_path.c_str());
      return 2;
    }
    std::printf("\nrecorded %zu rows for %s into %s\n", measured.size(), machine.c_str(),
                budget_path.c_str());
    return 0;
  }
  if (!gate) return 0;
  if (failed) {
    std::printf(
        "\nFAIL: at least one scenario is slower than its budget. Re-run before believing it\n"
        "(one noisy run is not evidence); if it still regresses, either fix it or re-record\n"
        "with --record and say in the commit why the new number is the accepted cost.\n");
    return 1;
  }
  std::printf("\nPASS\n");
  return 0;
}
