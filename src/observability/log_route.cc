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
  int min_level = static_cast<int>(Level::kTrace);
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
  detail::FastRouterCtx fast_ctx;
  std::shared_ptr<Sink> fallback;
  std::atomic<const RouteSnapshot*> snapshot{nullptr};
  std::mutex mutate_mutex;
  // Every published snapshot stays alive here; Write only reads via the atomic pointer,
  // so rules can be added while other threads log without a lock on the write path.
  std::vector<std::unique_ptr<RouteSnapshot>> retired;
  std::atomic<int> fallback_min_level{static_cast<int>(Level::kTrace)};
  std::atomic<std::uint64_t> routed{0};
  std::atomic<std::uint64_t> fallback_hits{0};
  std::atomic<std::uint64_t> unmatched{0};
  std::atomic<std::uint64_t> failed{0};
};

RouterSink::RouterSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {
  if (impl_ != nullptr) {
    impl_->fast_ctx.impl = impl_.get();
    detail::RegisterFastSinkHook(this, &impl_->fast_ctx, detail::kFastRouter);
  }
}
RouterSink::~RouterSink() {
  detail::UnregisterFastSinkHook(this);
}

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
                                   std::move(rule.sink), static_cast<int>(rule.min_level)});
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

Result<void> RouterSink::SetRuleLevel(std::size_t rule_index, Level min_level) {
  if (impl_ == nullptr) return uvpp::Error(UV_EINVAL);
  std::lock_guard<std::mutex> lock(impl_->mutate_mutex);
  const RouteSnapshot* current = impl_->snapshot.load(std::memory_order_acquire);
  if (current == nullptr || rule_index >= current->rules.size()) {
    return uvpp::Error(UV_EINVAL);
  }
  auto next = std::make_unique<RouteSnapshot>();
  next->rules = current->rules;
  next->rules[rule_index].min_level = static_cast<int>(min_level);
  const RouteSnapshot* raw = next.get();
  impl_->retired.push_back(std::move(next));
  impl_->snapshot.store(raw, std::memory_order_release);
  return {};
}

Result<void> RouterSink::SetFallbackLevel(Level min_level) {
  if (impl_ == nullptr) return uvpp::Error(UV_EINVAL);
  impl_->fallback_min_level.store(static_cast<int>(min_level), std::memory_order_relaxed);
  return {};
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
      if (static_cast<int>(record.level) < entry.min_level) return 0;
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
    if (static_cast<int>(record.level) <
        impl.fallback_min_level.load(std::memory_order_relaxed)) {
      return 0;
    }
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

bool RouterSink::Enabled(Level level, std::string_view tag) const noexcept {
  if (impl_ == nullptr) return false;
  const RouteSnapshot* snap = impl_->snapshot.load(std::memory_order_acquire);
  if (snap != nullptr) {
    const std::string_view process = ProcessName();
    for (const RouteEntry& entry : snap->rules) {
      if (!entry.process.empty() && entry.process != process) continue;
      if (!ModuleMatches(tag, entry.modules)) continue;
      if (static_cast<int>(level) < entry.min_level) return false;
      return entry.sink != nullptr && entry.sink->Enabled(level, tag);
    }
  }
  if (impl_->fallback != nullptr) {
    if (static_cast<int>(level) <
        impl_->fallback_min_level.load(std::memory_order_relaxed)) {
      return false;
    }
    return impl_->fallback->Enabled(level, tag);
  }
  return false;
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


namespace detail {

namespace {
struct RouterMatchCache {
  void* impl = nullptr;
  const void* snap = nullptr;
  const char* process = nullptr;
  std::size_t tag_size = 0;
  std::uint64_t tag_hash = 0;
  std::ptrdiff_t index = -2;
};
inline UVPP_LOG_TLS thread_local RouterMatchCache g_router_match;
inline UVPP_LOG_TLS thread_local FastFileHotCache g_fast_hot_router;

inline std::uint64_t HashTag(std::string_view tag) noexcept {
  std::uint64_t h = 1469598103934665603ULL;
  for (const char c : tag) {
    h ^= static_cast<unsigned char>(c);
    h *= 1099511628211ULL;
  }
  return h;
}
}  // namespace

// RouterSink 快路径：按当前只读快照做一次规则匹配，命中 File/Console 目标时直接走
// 对应 Sink 的快速写入，避免 LogSlow 构造 Record 与额外的虚函数分发。
// 目标不是快速 Sink（自定义 Sink、嵌套 Router）时返回 kFastFallback，由 Logger 回落通用路径。
int FastRouterWriteImpl(void* ctx, Level level, std::string_view tag,
                        std::string_view message, SourceLocation source,
                        bool source_enabled) noexcept {
  if (ctx == nullptr) return kFastFallback;
  RouterSink::Impl& impl = *static_cast<RouterSink::Impl*>(
      static_cast<FastRouterCtx*>(ctx)->impl);
  const RouteSnapshot* snap = impl.snapshot.load(std::memory_order_acquire);
  if (snap == nullptr) return kFastFallback;

  // File 目标直接走目标 FileSink 的无锁热路径（与 Logger 直连同一套格式化/写入），
  // 避免回到 FastWriteFileImpl 的 SpinMutex + WAL 头发布；Console 目标走其快路径。
  auto write_fast = [&](Sink* target, std::atomic<std::uint64_t>& counter,
                        int* rc_out) noexcept -> bool {
    const unsigned char kind = target->fast_kind_;
    int rc = kFastFallback;
    if (kind == kFastFile) {
      rc = FastFileFormatAt(&g_fast_hot_router, static_cast<const FastFileCtx*>(target->fast_ctx_),
                            nullptr, level, tag, message, {}, source, source_enabled);
    } else if (kind == kFastConsole) {
      rc = FastWriteConsoleImpl(target->fast_ctx_, level, tag, message);
    } else {
      return false;
    }
    if (rc == kFastFallback) return false;
    if (rc == 0) counter.fetch_add(1, std::memory_order_relaxed);
    else impl.failed.fetch_add(1, std::memory_order_relaxed);
    *rc_out = rc;
    return true;
  };

  // 规则匹配缓存：同一线程、同一快照、同一进程名与同一 tag 反复打日志时跳过规则遍历，
  // 只保留一次前缀兜底校验，保证 tag 缓冲被复用时也不会误路由。
  const std::string_view process = ProcessName();
  const std::uint64_t tag_hash = HashTag(tag);
  RouterMatchCache& cache = g_router_match;
  std::ptrdiff_t index = -2;  // -2 = 未命中任何规则, -1 = 兜底
  if (__builtin_expect(cache.impl == &impl && cache.snap == snap &&
                           cache.process == process.data() &&
                           cache.tag_size == tag.size() && cache.tag_hash == tag_hash &&
                           cache.index < static_cast<std::ptrdiff_t>(snap->rules.size()),
                       1)) {
    index = cache.index;
    if (index >= 0) {
      const RouteEntry& entry = snap->rules[static_cast<std::size_t>(index)];
      if (__builtin_expect(ModuleMatches(tag, entry.modules) &&
                               (entry.process.empty() || entry.process == process),
                           1)) {
        if (static_cast<int>(level) < entry.min_level) return 0;
        int rc = 0;
        if (!write_fast(entry.sink.get(), impl.routed, &rc)) return kFastFallback;
        return rc;
      }
      index = -2;
    } else if (index == -1) {
      if (impl.fallback == nullptr) index = -2;
    }
  } else {
    index = -2;
  }
  if (index == -2) {
    for (std::size_t i = 0; i < snap->rules.size(); ++i) {
      const RouteEntry& entry = snap->rules[i];
      if (!entry.process.empty() && entry.process != process) continue;
      if (!ModuleMatches(tag, entry.modules)) continue;
      cache.impl = &impl;
      cache.snap = snap;
      cache.process = process.data();
      cache.tag_size = tag.size();
      cache.tag_hash = tag_hash;
      cache.index = static_cast<std::ptrdiff_t>(i);
      if (static_cast<int>(level) < entry.min_level) return 0;
      int rc = 0;
      if (!write_fast(entry.sink.get(), impl.routed, &rc)) return kFastFallback;
      return rc;
    }
    cache.impl = &impl;
    cache.snap = snap;
    cache.process = process.data();
    cache.tag_size = tag.size();
    cache.tag_hash = tag_hash;
    cache.index = impl.fallback != nullptr ? -1 : -2;
    if (impl.fallback != nullptr) {
      if (static_cast<int>(level) <
          impl.fallback_min_level.load(std::memory_order_relaxed)) {
        return 0;
      }
      int rc = 0;
      if (!write_fast(impl.fallback.get(), impl.fallback_hits, &rc)) return kFastFallback;
      return rc;
    }
    impl.unmatched.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  // 命中兜底规则缓存。
  if (static_cast<int>(level) < impl.fallback_min_level.load(std::memory_order_relaxed)) {
    return 0;
  }
  int rc = 0;
  if (!write_fast(impl.fallback.get(), impl.fallback_hits, &rc)) return kFastFallback;
  return rc;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// 目的地构造：统一走 FileSink（mmap WAL 持久化，永不丢日志）
// ---------------------------------------------------------------------------

namespace {

void ExpandFileSinkTemplates(FileSink::Options* o) {
  if (!o->directory.empty()) o->directory = ExpandPathTemplate(o->directory);
  if (!o->cache_dir.empty()) o->cache_dir = ExpandPathTemplate(o->cache_dir);
  if (!o->module.empty()) o->module = ExpandPathTemplate(o->module);
  if (!o->process.empty()) o->process = ExpandPathTemplate(o->process);
}

std::string RouteLabel(const RouteSpec& spec) {
  if (!spec.module_name.empty()) return spec.module_name;
  if (!spec.modules.empty()) {
    const std::string derived = DeriveFlatModule(spec.modules);
    if (!derived.empty()) return derived;
  }
  return "*";
}

}  // namespace

Result<std::shared_ptr<Sink>> OpenFileDestination(FileSink::Options options) {
  if (options.directory.empty()) return uvpp::Error(UV_EINVAL);
  ExpandFileSinkTemplates(&options);
  if (options.module.empty()) options.module = "default";
  if (options.process.empty()) options.process = std::string(ProcessName());
  auto created = FileSink::Create(std::move(options));
  if (!created) return uvpp::Error(created.error());
  return std::shared_ptr<Sink>(*created);
}

// ---------------------------------------------------------------------------
// ProcessLoggerHandle
// ---------------------------------------------------------------------------

struct ProcessLoggerHandle::Impl {
  struct Entry {
    std::shared_ptr<FileSink> file;
    std::string process;
    std::string module;
    int rule_index = -1;  ///< -1 = fallback/default 目的地
  };
  std::shared_ptr<RouterSink> router;
  std::vector<Entry> entries;
};

ProcessLoggerHandle::ProcessLoggerHandle(std::shared_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

Result<void> ProcessLoggerHandle::SetModuleLevel(std::string_view module_name,
                                                  Level min_level) const {
  if (impl_ == nullptr || impl_->router == nullptr) return uvpp::Error(UV_EINVAL);
  for (const Impl::Entry& entry : impl_->entries) {
    if (entry.module != module_name) continue;
    if (entry.rule_index < 0) return impl_->router->SetFallbackLevel(min_level);
    return impl_->router->SetRuleLevel(static_cast<std::size_t>(entry.rule_index), min_level);
  }
  return uvpp::Error(UV_ENOENT);
}

void ProcessLoggerHandle::Flush() const noexcept {
  if (impl_ != nullptr && impl_->router != nullptr) impl_->router->Flush();
}

ProcessLoggerStats ProcessLoggerHandle::stats() const {
  ProcessLoggerStats out;
  if (impl_ == nullptr) return out;
  if (impl_->router != nullptr) out.router = impl_->router->stats();
  out.destinations.reserve(impl_->entries.size());
  for (const Impl::Entry& entry : impl_->entries) {
    ProcessLogDestinationStats dst;
    dst.process = entry.process;
    dst.module = entry.module;
    if (entry.file != nullptr) {
      dst.file = entry.file->stats();
    }
    out.destinations.push_back(std::move(dst));
  }
  return out;
}

// ---------------------------------------------------------------------------
// SetupProcessLogger
// ---------------------------------------------------------------------------

Result<ProcessLoggerHandle> SetupProcessLogger(const ProcessLoggerOptions& options) {
  if (!options.process_name.empty()) {
    const Result<void> name_rc = SetProcessName(options.process_name);
    if (!name_rc) return uvpp::Error(name_rc.error());
  }
  const std::string_view current_process = ProcessName();
  auto handle_impl = std::make_shared<ProcessLoggerHandle::Impl>();
  RouterSink::Options router_options;
  if (!options.default_module.empty()) {
    FileSink::Options file = options.default_file;
    if (file.directory.empty()) file.directory = options.directory;
    if (file.module.empty() || file.module == "default") file.module = options.default_module;
    if (file.process.empty()) file.process = std::string(current_process);
    ExpandFileSinkTemplates(&file);
    if (file.directory.empty()) return uvpp::Error(UV_EINVAL);
    auto fallback = FileSink::Create(std::move(file));
    if (!fallback) return uvpp::Error(fallback.error());
    std::shared_ptr<FileSink> fallback_typed = *fallback;
    router_options.fallback = fallback_typed;
    ProcessLoggerHandle::Impl::Entry entry;
    entry.file = fallback_typed;
    entry.process = std::string(current_process);
    entry.module = options.default_module;
    handle_impl->entries.push_back(std::move(entry));
  }
  auto created_router = RouterSink::Create(std::move(router_options));
  if (!created_router) return uvpp::Error(created_router.error());
  std::shared_ptr<RouterSink> router = *created_router;
  for (const RouteSpec& spec : options.routes) {
    if (!spec.process.empty() && spec.process != current_process) continue;
    ProcessLoggerHandle::Impl::Entry entry;
    entry.process = spec.process.empty() ? std::string(current_process) : spec.process;
    entry.module = RouteLabel(spec);
    FileSink::Options file = spec.file;
    if (file.directory.empty()) file.directory = options.directory;
    const std::string derived_module =
        spec.module_name.empty() ? DeriveFlatModule(spec.modules) : spec.module_name;
    if (file.module.empty() || (file.module == "default" && !derived_module.empty())) {
      file.module = derived_module;
    }
    if (file.process.empty()) file.process = std::string(current_process);
    entry.module = file.module;
    ExpandFileSinkTemplates(&file);
    auto created = OpenFileDestination(std::move(file));
    if (!created) return uvpp::Error(created.error());
    std::shared_ptr<FileSink> file_sink = std::dynamic_pointer_cast<FileSink>(*created);
    if (file_sink == nullptr) return uvpp::Error(UV_EINVAL);
    entry.file = file_sink;
    entry.rule_index = static_cast<int>(router->rule_count());
    handle_impl->entries.push_back(std::move(entry));
    RouteRule rule;
    rule.process = spec.process;
    rule.modules = spec.modules;
    rule.sink = std::move(file_sink);
    auto added = router->AddRule(std::move(rule));
    if (!added) return uvpp::Error(added.error());
  }
  handle_impl->router = router;
  Default().SetLevel(options.min_level);
  Default().SetSink(std::shared_ptr<Sink>(router));
  return ProcessLoggerHandle(handle_impl);
}

}  // namespace log
}  // namespace uvpp
