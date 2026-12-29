// uvpp - 日志路由实现：路径模板展开、RouterSink、目的地构造与一步安装入口。
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log_route.h>

#include <uv.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uvpp {
namespace log {
namespace {

bool IsValidProcessName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) return false;
  for (const char c : name) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '-' || c == '.';
    if (!ok) return false;
  }
  return true;
}

std::tm LocalNow() noexcept {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &now);
#else
  localtime_r(&now, &tm);
#endif
  return tm;
}

bool ModuleMatches(std::string_view tag, const std::vector<std::string>& prefixes) noexcept {
  if (prefixes.empty()) return true;
  for (const std::string& prefix : prefixes) {
    if (tag.size() >= prefix.size() && tag.substr(0, prefix.size()) == prefix) return true;
  }
  return false;
}

void FlushSink(Sink* sink) noexcept {
  if (sink == nullptr) return;
  if (auto* file = dynamic_cast<FileSink*>(sink)) file->Flush();
  else if (auto* console = dynamic_cast<ConsoleSink*>(sink)) console->Flush();
  else if (auto* async = dynamic_cast<AsyncSink*>(sink)) async->Flush();
  else if (auto* mmap = dynamic_cast<MmapSink*>(sink)) (void)mmap->Flush();
  else if (auto* multi = dynamic_cast<MultiSink*>(sink)) multi->Flush();
  else if (auto* router = dynamic_cast<RouterSink*>(sink)) router->Flush();
}

std::string DeriveFlatModule(const std::vector<std::string>& modules) {
  if (modules.empty()) return "default";
  std::string prefix = modules.front();
  while (!prefix.empty() &&
         (prefix.back() == '.' || prefix.back() == '/' || prefix.back() == ':' ||
          prefix.back() == ' ')) {
    prefix.pop_back();
  }
  std::string out;
  out.reserve(prefix.size());
  for (const char c : prefix) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '-';
    out.push_back(ok ? c : '_');
  }
  return out.empty() ? std::string("default") : out;
}

struct RouteEntry {
  std::string process;
  std::vector<std::string> modules;
  std::shared_ptr<Sink> sink;
};

struct RouteSnapshot {
  std::vector<RouteEntry> rules;
};

}  // namespace

std::string ExpandPathTemplate(std::string_view pattern) {
  std::string out;
  out.reserve(pattern.size() + 16);
  std::tm tm{};
  bool have_time = false;
  std::size_t i = 0;
  while (i < pattern.size()) {
    if (pattern[i] != '{') {
      out.push_back(pattern[i++]);
      continue;
    }
    const std::size_t close = pattern.find('}', i + 1);
    if (close == std::string_view::npos) {
      out.append(pattern.substr(i));
      break;
    }
    const std::string_view token = pattern.substr(i + 1, close - i - 1);
    bool replaced = false;
    if (token == "process") {
      out.append(ProcessName());
      replaced = true;
    } else if (token == "pid") {
      out += std::to_string(static_cast<unsigned long long>(uv_os_getpid()));
      replaced = true;
    } else if (token == "date" || token.rfind("date:", 0) == 0) {
      if (!have_time) {
        tm = LocalNow();
        have_time = true;
      }
      const std::string fmt = token == "date" ? std::string("%Y%m%d") : std::string(token.substr(5));
      if (!fmt.empty()) {
        char buf[256] = {};
        const std::size_t n = std::strftime(buf, sizeof(buf), fmt.c_str(), &tm);
        if (n > 0) {
          out.append(buf, n);
          replaced = true;
        }
      }
    }
    if (replaced) {
      i = close + 1;
    } else {
      // 未知或不合法的 token 原样保留，继续从 '{' 后扫描。
      out.push_back(pattern[i++]);
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// RouterSink
// ---------------------------------------------------------------------------

struct RouterSink::Impl {
  std::shared_ptr<Sink> fallback;
  std::atomic<const RouteSnapshot*> snapshot{nullptr};
  std::mutex mutate_mutex;
  // Every published snapshot stays alive here; Write only reads via the atomic pointer,
  // so rules can be added while other threads log without a lock on the write path.
  std::vector<std::unique_ptr<RouteSnapshot>> retired;
  std::atomic<std::uint64_t> routed{0};
  std::atomic<std::uint64_t> fallback_hits{0};
  std::atomic<std::uint64_t> unmatched{0};
  std::atomic<std::uint64_t> failed{0};
};

RouterSink::RouterSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
RouterSink::~RouterSink() = default;

Result<std::shared_ptr<RouterSink>> RouterSink::Create() { return Create(Options{}); }

Result<std::shared_ptr<RouterSink>> RouterSink::Create(Options options) {
  auto impl = std::make_unique<Impl>();
  impl->fallback = std::move(options.fallback);
  return std::shared_ptr<RouterSink>(new RouterSink(std::move(impl)));
}

Result<void> RouterSink::AddRule(RouteRule rule) {
  if (impl_ == nullptr || rule.sink == nullptr) return uvpp::Error(UV_EINVAL);
  if (!rule.process.empty() && !IsValidProcessName(rule.process)) return uvpp::Error(UV_EINVAL);
  for (const std::string& prefix : rule.modules) {
    if (prefix.empty()) return uvpp::Error(UV_EINVAL);
  }
  std::lock_guard<std::mutex> lock(impl_->mutate_mutex);
  auto next = std::make_unique<RouteSnapshot>();
  const RouteSnapshot* current = impl_->snapshot.load(std::memory_order_acquire);
  if (current != nullptr) next->rules = current->rules;
  next->rules.push_back(RouteEntry{std::move(rule.process), std::move(rule.modules),
                                   std::move(rule.sink)});
  const RouteSnapshot* raw = next.get();
  impl_->retired.push_back(std::move(next));
  impl_->snapshot.store(raw, std::memory_order_release);
  return {};
}

std::size_t RouterSink::rule_count() const noexcept {
  if (impl_ == nullptr) return 0;
  const RouteSnapshot* snap = impl_->snapshot.load(std::memory_order_acquire);
  return snap == nullptr ? 0 : snap->rules.size();
}

int RouterSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  Impl& impl = *impl_;
  const std::string_view process = record.process_name;
  const std::string_view tag = record.tag == nullptr ? std::string_view{} : std::string_view(record.tag);
  const RouteSnapshot* snap = impl.snapshot.load(std::memory_order_acquire);
  if (snap != nullptr) {
    for (const RouteEntry& entry : snap->rules) {
      if (!entry.process.empty() && entry.process != process) continue;
      if (!ModuleMatches(tag, entry.modules)) continue;
      const int rc = entry.sink->Write(record);
      if (rc == 0) {
        impl.routed.fetch_add(1, std::memory_order_relaxed);
      } else {
        impl.failed.fetch_add(1, std::memory_order_relaxed);
      }
      return rc;
    }
  }
  if (impl.fallback != nullptr) {
    const int rc = impl.fallback->Write(record);
    if (rc == 0) {
      impl.fallback_hits.fetch_add(1, std::memory_order_relaxed);
    } else {
      impl.failed.fetch_add(1, std::memory_order_relaxed);
    }
    return rc;
  }
  impl.unmatched.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

void RouterSink::Flush() noexcept {
  if (impl_ == nullptr) return;
  std::vector<std::shared_ptr<Sink>> sinks;
  {
    std::lock_guard<std::mutex> lock(impl_->mutate_mutex);
    const RouteSnapshot* snap = impl_->snapshot.load(std::memory_order_acquire);
    if (snap != nullptr) {
      for (const RouteEntry& entry : snap->rules) sinks.push_back(entry.sink);
    }
  }
  if (impl_->fallback != nullptr) sinks.push_back(impl_->fallback);
  for (const auto& sink : sinks) FlushSink(sink.get());
}

RouterSink::Stats RouterSink::stats() const noexcept {
  Stats out;
  if (impl_ == nullptr) return out;
  out.routed = impl_->routed.load(std::memory_order_relaxed);
  out.fallback = impl_->fallback_hits.load(std::memory_order_relaxed);
  out.unmatched = impl_->unmatched.load(std::memory_order_relaxed);
  out.failed = impl_->failed.load(std::memory_order_relaxed);
  return out;
}

// ---------------------------------------------------------------------------
// 目的地构造
// ---------------------------------------------------------------------------

Result<std::shared_ptr<Sink>> OpenFileDestination(FileSink::Options options, bool async_,
                                                  AsyncSink::Options async_options) {
  if (options.path.empty()) return uvpp::Error(UV_EINVAL);
  options.path = ExpandPathTemplate(options.path);
  if (options.path.empty()) return uvpp::Error(UV_EINVAL);
  auto created = FileSink::Create(std::move(options));  // 父目录由 FileSink::Create 自动创建
  if (!created) return uvpp::Error(created.error());
  std::shared_ptr<Sink> sink = *created;
  if (!async_) return sink;
  auto queued = AsyncSink::Create(std::move(sink), async_options);
  if (!queued) return uvpp::Error(queued.error());
  return std::shared_ptr<Sink>(*queued);
}

Result<std::shared_ptr<Sink>> OpenFlatFileDestination(FlatFileOptions options, bool async_,
                                                      AsyncSink::Options async_options) {
  if (options.directory.empty()) return uvpp::Error(UV_EINVAL);
  options.directory = ExpandPathTemplate(options.directory);
  if (options.directory.empty()) return uvpp::Error(UV_EINVAL);
  auto created = FlatFileSink::Create(std::move(options));
  if (!created) return uvpp::Error(created.error());
  std::shared_ptr<Sink> sink = *created;
  if (!async_) return sink;
  auto queued = AsyncSink::Create(std::move(sink), async_options);
  if (!queued) return uvpp::Error(queued.error());
  return std::shared_ptr<Sink>(*queued);
}

Result<std::shared_ptr<Sink>> OpenMmapDestination(MmapSink::Options options, bool async_,
                                                  AsyncSink::Options async_options) {
  if (options.log_dir.empty() || options.name_prefix.empty()) return uvpp::Error(UV_EINVAL);
  options.log_dir = ExpandPathTemplate(options.log_dir);
  if (!options.cache_dir.empty()) options.cache_dir = ExpandPathTemplate(options.cache_dir);
  options.name_prefix = ExpandPathTemplate(options.name_prefix);
  if (options.log_dir.empty() || options.name_prefix.empty()) return uvpp::Error(UV_EINVAL);
  auto created = MmapSink::Create(options);
  if (!created) return uvpp::Error(created.error());
  std::shared_ptr<Sink> sink(std::move(*created));
  if (!async_) return sink;
  auto queued = AsyncSink::Create(std::move(sink), async_options);
  if (!queued) return uvpp::Error(queued.error());
  return std::shared_ptr<Sink>(*queued);
}

// ---------------------------------------------------------------------------
// SetupProcessLogger
// ---------------------------------------------------------------------------

Result<void> SetupProcessLogger(const ProcessLoggerOptions& options) {
  if (!options.process_name.empty()) {
    const Result<void> name_rc = SetProcessName(options.process_name);
    if (!name_rc) return uvpp::Error(name_rc.error());
  }
  const std::string_view current_process = ProcessName();
  RouterSink::Options router_options;
  if (!options.default_module.empty()) {
    FlatFileOptions fallback_options = options.default_flat;
    if (fallback_options.directory.empty()) fallback_options.directory = options.directory;
    if (fallback_options.module.empty()) fallback_options.module = options.default_module;
    if (fallback_options.process.empty()) fallback_options.process = std::string(current_process);
    auto fallback =
        OpenFlatFileDestination(std::move(fallback_options), options.async, options.async_options);
    if (!fallback) return uvpp::Error(fallback.error());
    router_options.fallback = *fallback;
  }
  auto created_router = RouterSink::Create(std::move(router_options));
  if (!created_router) return uvpp::Error(created_router.error());
  std::shared_ptr<RouterSink> router = *created_router;
  for (const RouteSpec& spec : options.routes) {
    // 一张规则表可以由多个进程共用：属于别的进程的规则在安装阶段就跳过，
    // 不会在本进程里预先打开文件句柄或抢占别的进程的 mmap 文件。
    if (!spec.process.empty() && spec.process != current_process) continue;
    std::shared_ptr<Sink> destination;
    if (spec.kind == RouteKind::kFlat) {
      FlatFileOptions flat = spec.flat;
      if (flat.directory.empty()) flat.directory = options.directory;
      if (flat.module.empty()) {
        flat.module = spec.module_name.empty() ? DeriveFlatModule(spec.modules) : spec.module_name;
      }
      if (flat.process.empty()) flat.process = std::string(current_process);
      auto created = OpenFlatFileDestination(std::move(flat), options.async, options.async_options);
      if (!created) return uvpp::Error(created.error());
      destination = *created;
    } else if (spec.kind == RouteKind::kFile) {
      auto created = OpenFileDestination(spec.file, options.async, options.async_options);
      if (!created) return uvpp::Error(created.error());
      destination = *created;
    } else {
      auto created = OpenMmapDestination(spec.mmap, options.async, options.async_options);
      if (!created) return uvpp::Error(created.error());
      destination = *created;
    }
    RouteRule rule;
    rule.process = spec.process;
    rule.modules = spec.modules;
    rule.sink = std::move(destination);
    auto added = router->AddRule(std::move(rule));
    if (!added) return uvpp::Error(added.error());
  }
  Default().SetLevel(options.min_level);
  Default().SetSink(std::shared_ptr<Sink>(router));
  return {};
}

}  // namespace log
}  // namespace uvpp