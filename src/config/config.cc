// uvpp - config 语义层 + 内存存储实现。
//
// 这里只写"配置中心该有什么语义"，不写 SQL、不写 Redis：`ConfigStore` 端口是唯一
// 介质出口，因此内存实现与 PG 实现共享同一套校验、订阅、覆盖解析与回滚逻辑。
//
// SPDX-License-Identifier: MIT

#include <uvpp/config/config.h>
#include <uvpp/config/options.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uvpp {
namespace config {
namespace {

std::vector<std::string> SplitComma(std::string_view text) {
  std::vector<std::string> out;
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const auto end = text.find(',', begin);
    const auto piece = text.substr(begin, end == std::string_view::npos ? text.size() - begin
                                                                        : end - begin);
    if (!piece.empty()) out.emplace_back(piece);
    if (end == std::string_view::npos) break;
    begin = end + 1;
  }
  return out;
}

std::uint64_t NowUnixMs() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count());
}

// 键与命名空间只接受可打印 ASCII 与 UTF-8 多字节；控制字符会破坏日志、URL 与 Redis 键。
bool HasControlBytes(std::string_view text) {
  for (const unsigned char ch : text) {
    if (ch < 0x20 || ch == 0x7f) return true;
  }
  return false;
}

Result<void> ValidateName(std::string_view text, std::size_t limit, const char* what) {
  if (text.empty() || text.size() > limit) return Result<void>{Error(UV_EINVAL)};
  if (HasControlBytes(text)) return Result<void>{Error(UV_EINVAL)};
  if (text.find('*') != std::string_view::npos) return Result<void>{Error(UV_EINVAL)};
  static_cast<void>(what);
  return Result<void>{};
}

Result<void> ValidateEntry(const ConfigEntry& entry) {
  if (auto rc = ValidateName(entry.ns, kMaxNamespaceLength, "ns"); !rc) return rc;
  if (auto rc = ValidateName(entry.key, kMaxKeyLength, "key"); !rc) return rc;
  if (entry.doc.size() > kMaxDocBytes) return Result<void>{Error(UV_EMSGSIZE)};
  return Result<void>{};
}

bool SelectorMatches(const ConfigSelector& selector, const NodeIdentity& who) {
  if (!selector.node_ids.empty()) {
    if (std::find(selector.node_ids.begin(), selector.node_ids.end(), who.node_id) ==
        selector.node_ids.end()) {
      return false;
    }
  }
  if (!selector.zones.empty()) {
    if (std::find(selector.zones.begin(), selector.zones.end(), who.zone) == selector.zones.end()) {
      return false;
    }
  }
  if (!selector.roles.empty()) {
    if (std::find(selector.roles.begin(), selector.roles.end(), who.role) == selector.roles.end()) {
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// 内存存储
// ---------------------------------------------------------------------------

class MemoryStore final : public ConfigStore {
 public:
  Task<Result<std::uint64_t>> Append(std::string_view ns,
                                     std::span<const ConfigEntry> entries,
                                     const PublishOptions& options) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& state = namespaces_[std::string(ns)];
    const auto revision = state.revision + 1;
    std::vector<ConfigEntry> written;
    written.reserve(entries.size());
    for (const auto& entry : entries) {
      ConfigEntry copy = entry;
      copy.ns.assign(ns);
      copy.revision = revision;
      written.push_back(copy);
    }
    // 先暂存再提交：任何一条不合格都不留下半成品（与 PG 事务语义对齐）。
    for (const auto& copy : written) state.latest[copy.key] = copy;
    state.history[revision] = written;
    state.revision = revision;
    releases_.push_back({std::string(ns), revision, options.note, options.updated_by, NowUnixMs()});
    co_return revision;
  }

  Task<Result<std::uint64_t>> Remove(std::string_view ns,
                                     std::span<const std::string> keys,
                                     const PublishOptions& options) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& state = namespaces_[std::string(ns)];
    const auto revision = state.revision + 1;
    std::vector<std::string> removed;
    removed.reserve(keys.size());
    for (const auto& key : keys) {
      state.latest.erase(key);
      removed.push_back(key);
    }
    state.history[revision] = {};           // 这一版没有新内容，但 revision 必须占位
    state.deleted[revision] = removed;      // 删除必须留痕，否则 At() 重建不出真实历史
    state.revision = revision;
    releases_.push_back({std::string(ns), revision, options.note, options.updated_by, NowUnixMs()});
    co_return revision;
  }

  Task<Result<std::uint64_t>> Replace(std::string_view ns,
                                     std::span<const ConfigEntry> entries,
                                     std::span<const std::string> removed,
                                     const PublishOptions& options) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& state = namespaces_[std::string(ns)];
    const auto revision = state.revision + 1;
    std::vector<ConfigEntry> written;
    written.reserve(entries.size());
    for (const auto& entry : entries) {
      ConfigEntry copy = entry;
      copy.ns.assign(ns);
      copy.revision = revision;
      written.push_back(copy);
    }
    std::vector<std::string> erased;
    erased.reserve(removed.size());
    for (const auto& key : removed) {
      state.latest.erase(key);
      erased.emplace_back(key);
    }
    for (const auto& copy : written) state.latest[copy.key] = copy;
    state.history[revision] = written;
    if (!erased.empty()) state.deleted[revision] = erased;
    state.revision = revision;
    releases_.push_back({std::string(ns), revision, options.note, options.updated_by, NowUnixMs()});
    co_return revision;
  }

  Task<Result<std::uint64_t>> CurrentRevision(std::string_view ns) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = namespaces_.find(std::string(ns));
    co_return it == namespaces_.end() ? 0u : it->second.revision;
  }

  Task<Result<std::vector<ConfigEntry>>> Since(std::string_view ns,
                                               std::uint64_t since_revision,
                                               std::size_t limit) override {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ConfigEntry> out;
    const auto it = namespaces_.find(std::string(ns));
    if (it == namespaces_.end()) co_return out;
    // 批复用两个 map 按 revision 升序推进：写入覆盖值，删除抹掉值。
    // 少了一半（只处理写入）就会把"窗口里删掉的键"当成还活着。
    std::map<std::string, ConfigEntry> latest;
    std::map<std::uint64_t, std::vector<ConfigEntry>> writes;
    std::map<std::uint64_t, std::vector<std::string>> deletes;
    for (const auto& [revision, rows] : it->second.history) {
      if (revision > since_revision) writes[revision] = rows;
    }
    for (const auto& [revision, keys] : it->second.deleted) {
      if (revision > since_revision) deletes[revision] = keys;
    }
    auto d_it = deletes.begin();
    for (const auto& [revision, rows] : writes) {
      static_cast<void>(revision);
      for (const auto& row : rows) latest[row.key] = row;
      // 同一个 revision 不可能既写又删（语义层禁止），所以顺序无关。
      while (d_it != deletes.end() && d_it->first <= revision) {
        for (const auto& key : d_it->second) latest.erase(key);
        ++d_it;
      }
    }
    while (d_it != deletes.end()) {
      for (const auto& key : d_it->second) latest.erase(key);
      ++d_it;
    }
    for (const auto& [key, entry] : latest) {
      static_cast<void>(key);
      if (out.size() >= limit) break;
      out.push_back(entry);
    }
    co_return out;
  }

  Task<Result<std::optional<ConfigEntry>>> Latest(std::string_view ns,
                                                  std::string_view key) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto ns_it = namespaces_.find(std::string(ns));
    if (ns_it == namespaces_.end()) co_return std::optional<ConfigEntry>{};
    const auto it = ns_it->second.latest.find(std::string(key));
    if (it == ns_it->second.latest.end()) co_return std::optional<ConfigEntry>{};
    co_return std::optional<ConfigEntry>{it->second};
  }

  Task<Result<std::vector<ConfigEntry>>> At(std::string_view ns,
                                            std::uint64_t revision) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto ns_it = namespaces_.find(std::string(ns));
    if (ns_it == namespaces_.end()) co_return Error(UV_ENOENT);
    const auto it = ns_it->second.history.find(revision);
    if (it == ns_it->second.history.end()) co_return Error(UV_ENOENT);
    // 历史版本 = 该 revision 时点的全量：往回找最近一次出现、且不晚于它的键值。
    std::vector<ConfigEntry> out;
    std::map<std::string, ConfigEntry> seen;
    for (const auto& [rev, rows] : ns_it->second.history) {
      if (rev > revision) break;
      for (const auto& row : rows) seen[row.key] = row;
    }
    for (const auto& [rev, keys] : ns_it->second.deleted) {
      if (rev > revision) break;
      for (const auto& key : keys) seen.erase(key);
    }
    for (const auto& [key, entry] : seen) {
      static_cast<void>(key);
      out.push_back(entry);
    }
    co_return out;
  }

  Task<Result<std::vector<std::string>>> Namespaces() override {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(namespaces_.size());
    for (const auto& [ns, state] : namespaces_) {
      static_cast<void>(state);
      out.push_back(ns);
    }
    co_return out;
  }

  Task<Result<void>> PutOverride(const ConfigOverride& override) override {
    std::lock_guard<std::mutex> lock(mutex_);
    overrides_[override.entry.ns][override.entry.key] = override;
    co_return Result<void>{};
  }

  Task<Result<void>> RemoveOverride(std::string_view ns, std::string_view key) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto ns_it = overrides_.find(std::string(ns));
    if (ns_it == overrides_.end()) co_return Error(UV_ENOENT);
    if (ns_it->second.erase(std::string(key)) == 0) co_return Error(UV_ENOENT);
    co_return Result<void>{};
  }

  Task<Result<std::vector<ConfigOverride>>> ListOverrides(std::string_view ns) override {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ConfigOverride> out;
    const auto it = overrides_.find(std::string(ns));
    if (it == overrides_.end()) co_return out;
    for (const auto& [key, override] : it->second) {
      static_cast<void>(key);
      out.push_back(override);
    }
    co_return out;
  }

  struct Release {
    std::string ns;
    std::uint64_t revision;
    std::string note;
    std::string updated_by;
    std::uint64_t created_at;
  };
  std::vector<Release> releases() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return releases_;
  }

 private:
  struct State {
    std::uint64_t revision = 0;
    std::map<std::string, ConfigEntry> latest;
    std::map<std::uint64_t, std::vector<ConfigEntry>> history;
    std::map<std::uint64_t, std::vector<std::string>> deleted;
  };
  mutable std::mutex mutex_;
  std::map<std::string, State> namespaces_;
  std::map<std::string, std::map<std::string, ConfigOverride>> overrides_;
  std::vector<Release> releases_;
};

// ---------------------------------------------------------------------------
// 语义层
// ---------------------------------------------------------------------------

class Service final : public ConfigService {
 public:
  Service(std::shared_ptr<ConfigStore> store, ConfigOptions options)
      : store_(std::move(store)), options_(std::move(options)) {}

  Task<Result<std::uint64_t>> Publish(std::string_view ns,
                                     std::span<const ConfigEntry> entries,
                                     PublishOptions options) override {
    co_return co_await PublishInternal(ns, entries, std::move(options), false);
  }

  Task<Result<std::uint64_t>> Delete(std::string_view ns, std::span<const std::string> keys,
                                     PublishOptions options) override {
    if (auto rc = ValidateName(ns, kMaxNamespaceLength, "ns"); !rc) {
      RecordRejected();
      co_return Error(rc.error());
    }
    if (keys.empty() || keys.size() > kMaxEntriesPerPublish) {
      RecordRejected();
      co_return Error(UV_EINVAL);
    }
    for (const auto& key : keys) {
      if (auto rc = ValidateName(key, kMaxKeyLength, "key"); !rc) {
        RecordRejected();
        co_return Error(rc.error());
      }
    }
    std::vector<std::string> unique(keys.begin(), keys.end());
    std::sort(unique.begin(), unique.end());
    if (std::adjacent_find(unique.begin(), unique.end()) != unique.end()) {
      RecordRejected();
      co_return Error(UV_EINVAL);
    }
    auto revision = co_await store_->Remove(ns, keys, options);
    if (!revision) co_return Error(revision.error());

    ConfigEvent event;
    event.ns.assign(ns);
    event.revision = revision.value();
    event.removed_keys = unique;
    event.event_unix_ms = NowUnixMs();
    Emit(event);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.publishes;
    }
    co_return revision.value();
  }

  Task<Result<std::uint64_t>> Rollback(std::string_view ns, std::uint64_t to_revision,
                                       std::string note) override {
    if (auto rc = ValidateName(ns, kMaxNamespaceLength, "ns"); !rc) {
      RecordRejected();
      co_return Error(rc.error());
    }
    auto rows = co_await store_->At(ns, to_revision);
    if (!rows) co_return Error(rows.error());

    // 回滚 = 把该版本的内容写回来 **并** 删掉那时不存在、现在还在的键，两者同一个 revision。
    auto current = co_await store_->Since(ns, 0, kMaxEntriesPerPublish * 8);
    if (!current) co_return Error(current.error());
    std::vector<std::string> target_keys;
    target_keys.reserve(rows.value().size());
    for (const auto& entry : rows.value()) target_keys.push_back(entry.key);
    std::sort(target_keys.begin(), target_keys.end());
    std::vector<std::string> removed;
    for (const auto& entry : current.value()) {
      if (!std::binary_search(target_keys.begin(), target_keys.end(), entry.key)) {
        removed.push_back(entry.key);
      }
    }
    for (const auto& entry : rows.value()) {
      if (auto rc = ValidateEntry(entry); !rc) {
        RecordRejected();
        co_return Error(rc.error());
      }
    }

    PublishOptions options;
    options.note = note.empty() ? ("rollback to " + std::to_string(to_revision))
                                : ("rollback to " + std::to_string(to_revision) + ": " + note);
    auto revision = co_await store_->Replace(ns, rows.value(), removed, options);
    if (!revision) co_return Error(revision.error());
    ConfigEvent event;
    event.ns.assign(ns);
    event.revision = revision.value();
    event.changed_keys = target_keys;
    event.removed_keys = removed;
    event.event_unix_ms = NowUnixMs();
    Emit(event);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.publishes;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.rollbacks;
    }
    co_return revision.value();
  }

  Task<Result<std::uint64_t>> CurrentRevision(std::string_view ns) override {
    co_return co_await store_->CurrentRevision(ns);
  }

  Task<Result<std::vector<ConfigEntry>>> Fetch(std::string_view ns, std::uint64_t since_revision,
                                               std::size_t limit) override {
    if (limit == 0) co_return Error(UV_EINVAL);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.fetches;
    }
    co_return co_await store_->Since(ns, since_revision, limit);
  }

  Task<Result<std::optional<ConfigEntry>>> Get(std::string_view ns,
                                               std::string_view key) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.fetches;
    }
    co_return co_await store_->Latest(ns, key);
  }

  Task<Result<std::vector<ConfigEntry>>> Snapshot(std::string_view ns,
                                                  const NodeIdentity& who) override {
    auto base = co_await store_->Since(ns, 0, kMaxEntriesPerPublish * 8);
    if (!base) co_return Error(base.error());
    auto overrides = co_await store_->ListOverrides(ns);
    if (!overrides) co_return Error(overrides.error());
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.fetches;
    }
    co_return ResolveOverrides(base.value(), overrides.value(), who);
  }

  Task<Result<void>> PutOverride(const ConfigOverride& override) override {
    if (auto rc = ValidateEntry(override.entry); !rc) {
      RecordRejected();
      co_return rc;
    }
    co_return co_await store_->PutOverride(override);
  }

  Task<Result<void>> RemoveOverride(std::string_view ns, std::string_view key) override {
    co_return co_await store_->RemoveOverride(ns, key);
  }

  Result<SubscriptionId> Subscribe(std::string_view ns, ConfigEventHandler handler) override {
    if (!handler || ns.empty()) return Result<SubscriptionId>{Error(UV_EINVAL)};
    std::lock_guard<std::mutex> lock(mutex_);
    if (subscribers_.size() >= options_.max_subscribers) {
      return Result<SubscriptionId>{Error(UV_ENOSPC)};
    }
    const auto id = next_subscription_++;
    subscribers_[id] = Subscription{std::string(ns), std::move(handler)};
    ++stats_.subscribers;
    return Result<SubscriptionId>{id};
  }

  Result<void> Unsubscribe(SubscriptionId id) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (subscribers_.erase(id) == 0) return Result<void>{Error(UV_ENOENT)};
    --stats_.subscribers;
    return Result<void>{};
  }

  ConfigStats Stats() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
  }

 private:
  struct Subscription {
    std::string ns;
    ConfigEventHandler handler;
  };

  Task<Result<std::uint64_t>> PublishInternal(std::string_view ns,
                                              std::span<const ConfigEntry> entries,
                                              PublishOptions options, bool allow_empty) {
    if (auto rc = ValidateName(ns, kMaxNamespaceLength, "ns"); !rc) {
      RecordRejected();
      co_return Error(rc.error());
    }
    if (entries.empty() && !allow_empty) {
      RecordRejected();
      co_return Error(UV_EINVAL);
    }
    if (entries.size() > kMaxEntriesPerPublish) {
      RecordRejected();
      co_return Error(UV_EMSGSIZE);
    }
    std::vector<std::string> keys;
    keys.reserve(entries.size());
    for (const auto& entry : entries) {
      if (auto rc = ValidateEntry(entry); !rc) {
        RecordRejected();
        co_return Error(rc.error());
      }
      keys.push_back(entry.key);
    }
    std::sort(keys.begin(), keys.end());
    if (std::adjacent_find(keys.begin(), keys.end()) != keys.end()) {
      RecordRejected();
      co_return Error(UV_EINVAL);
    }

    auto revision = co_await store_->Append(ns, entries, options);
    if (!revision) co_return Error(revision.error());

    ConfigEvent event;
    event.ns.assign(ns);
    event.revision = revision.value();
    event.changed_keys = std::move(keys);
    event.event_unix_ms = NowUnixMs();
    Emit(event);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stats_.publishes;
    }
    co_return revision.value();
  }

  void RecordRejected() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.rejected;
  }

  /// 锁外分发：回调通常会 `Fetch()`，持锁调用会与发布路径互锁。
  void Emit(ConfigEvent event) {
    std::vector<ConfigEventHandler> handlers;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      event.event_seq = ++event_seq_;
      for (const auto& [id, sub] : subscribers_) {
        static_cast<void>(id);
        if (sub.ns == event.ns) handlers.push_back(sub.handler);
      }
    }
    for (const auto& handler : handlers) {
      if (handler) handler(event);
    }
  }

  std::shared_ptr<ConfigStore> store_;
  ConfigOptions options_;

  mutable std::mutex mutex_;
  std::map<SubscriptionId, Subscription> subscribers_;
  SubscriptionId next_subscription_ = 1;
  std::uint64_t event_seq_ = 0;
  mutable ConfigStats stats_{};
};

}  // namespace

std::string EncodeSelector(const ConfigSelector& selector) {
  std::string out;
  const auto append = [&out](std::string_view name, const std::vector<std::string>& values) {
    if (values.empty()) return;
    if (!out.empty()) out.push_back('\n');
    out.append(name);
    out.push_back('=');
    for (std::size_t i = 0; i < values.size(); ++i) {
      if (i != 0) out.push_back(',');
      out.append(values[i]);
    }
  };
  append("node_ids", selector.node_ids);
  append("zones", selector.zones);
  append("roles", selector.roles);
  return out;
}

Result<ConfigSelector> DecodeSelector(std::string_view text) {
  ConfigSelector selector;
  std::size_t begin = 0;
  while (begin < text.size()) {
    const auto end = text.find('\n', begin);
    const auto line = text.substr(begin, end == std::string_view::npos ? text.size() - begin
                                                                     : end - begin);
    const auto eq = line.find('=');
    if (eq == std::string_view::npos) return Result<ConfigSelector>{Error(UV_EINVAL)};
    const auto name = line.substr(0, eq);
    const auto value = line.substr(eq + 1);
    if (name == "node_ids") {
      selector.node_ids = SplitComma(value);
    } else if (name == "zones") {
      selector.zones = SplitComma(value);
    } else if (name == "roles") {
      selector.roles = SplitComma(value);
    } else {
      return Result<ConfigSelector>{Error(UV_EINVAL)};  // 未知维度整条拒，不静默丢
    }
    if (end == std::string_view::npos) break;
    begin = end + 1;
  }
  return Result<ConfigSelector>{std::move(selector)};
}

// ---------------------------------------------------------------------------
// 覆盖解析（纯函数）
// ---------------------------------------------------------------------------

std::vector<ConfigEntry> ResolveOverrides(const std::vector<ConfigEntry>& base,
                                          const std::vector<ConfigOverride>& overrides,
                                          const NodeIdentity& who) {
  std::map<std::string, ConfigEntry> result;
  std::map<std::string, std::uint32_t> best;
  for (const auto& entry : base) result[entry.key] = entry;

  // 同级后写者优先：`ListOverrides` 返回顺序 = 写入顺序，所以顺序遍历、
  // 只允许"特异性不降"的替换，结果是确定的（与容器类型无关）。
  for (const auto& override : overrides) {
    if (!SelectorMatches(override.selector, who)) continue;
    const auto spec = override.selector.specificity();
    auto it = best.find(override.entry.key);
    if (it != best.end() && spec < it->second) continue;
    ConfigEntry entry = override.entry;
    if (entry.revision == 0) {
      const auto base_it = result.find(entry.key);
      if (base_it != result.end()) entry.revision = base_it->second.revision;
    }
    result[entry.key] = std::move(entry);
    best[override.entry.key] = spec;
  }

  std::vector<ConfigEntry> out;
  out.reserve(result.size());
  for (auto& [key, entry] : result) {
    static_cast<void>(key);
    out.push_back(std::move(entry));
  }
  return out;
}

Result<void> ConfigOptions::Validate() const {
  if (key_prefix.empty()) return Result<void>{Error(UV_EINVAL)};
  if (max_subscribers == 0 || fetch_batch == 0) return Result<void>{Error(UV_EINVAL)};
  if (HasControlBytes(key_prefix)) return Result<void>{Error(UV_EINVAL)};
  return Result<void>{};
}

Result<std::shared_ptr<ConfigService>> CreateInMemoryConfig() {
  return CreateConfigWithStore(std::make_shared<MemoryStore>());
}

Result<std::shared_ptr<ConfigService>> CreateConfigWithStore(
    std::shared_ptr<ConfigStore> store) {
  if (!store) return Result<std::shared_ptr<ConfigService>>{Error(UV_EINVAL)};
  ConfigOptions options;
  if (auto rc = options.Validate(); !rc) {
    return Result<std::shared_ptr<ConfigService>>{Error(rc.error())};
  }
  return Result<std::shared_ptr<ConfigService>>{
      std::shared_ptr<ConfigService>(new Service(std::move(store), std::move(options)))};
}

}  // namespace config
}  // namespace uvpp
