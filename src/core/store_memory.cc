// In-memory MetadataStore plugin (no third-party dependency).
//
// SPDX-License-Identifier: MIT

#include "detail/store_internal.h"

#include <uvpp/core/error.h>

#include <uv.h>

#include <map>
#include <mutex>
#include <set>
#include <utility>

#if defined(UVPP_HAS_STORE_MEMORY) && UVPP_HAS_STORE_MEMORY

namespace uvpp {
namespace store {
namespace {

using detail::EffectiveListLimit;
using detail::IsExpired;
using detail::NowUnixMs;
using detail::ValidateExpiry;
using detail::ValidateKey;
using detail::ValidateNamespace;
using detail::ValidateValue;

struct Record {
  Entry entry;
  std::uint64_t touch = 0;
};

struct State {
  std::map<std::string, std::map<std::string, Record>> namespaces;
  std::uint64_t touch = 0;
  std::size_t bytes = 0;
};

std::size_t EntryBytes(std::string_view ns, std::string_view key,
                       std::span<const std::byte> value) noexcept {
  return ns.size() + key.size() + value.size();
}

std::size_t RecordBytes(std::string_view ns, const Record& record) noexcept {
  return EntryBytes(ns, record.entry.key, record.entry.value);
}

Record* FindRecord(State& state, const std::string& ns, const std::string& key) {
  auto it = state.namespaces.find(ns);
  if (it == state.namespaces.end()) {
    return nullptr;
  }
  auto jt = it->second.find(key);
  return jt == it->second.end() ? nullptr : &jt->second;
}

void EraseRecord(State& state, const std::string& ns, const std::string& key) {
  auto it = state.namespaces.find(ns);
  if (it == state.namespaces.end()) {
    return;
  }
  auto jt = it->second.find(key);
  if (jt == it->second.end()) {
    return;
  }
  state.bytes -= RecordBytes(ns, jt->second);
  it->second.erase(jt);
  if (it->second.empty()) {
    state.namespaces.erase(it);
  }
}

void PurgeExpired(State& state, const std::string& ns, std::int64_t now_ms) {
  auto it = state.namespaces.find(ns);
  if (it == state.namespaces.end()) {
    return;
  }
  for (auto jt = it->second.begin(); jt != it->second.end();) {
    if (IsExpired(jt->second.entry.expires_at_unix_ms, now_ms)) {
      state.bytes -= RecordBytes(ns, jt->second);
      jt = it->second.erase(jt);
    } else {
      ++jt;
    }
  }
  if (it->second.empty()) {
    state.namespaces.erase(it);
  }
}

bool PurgeExpiredKey(State& state, const std::string& ns, const std::string& key,
                     std::int64_t now_ms) {
  Record* record = FindRecord(state, ns, key);
  if (record == nullptr) {
    return false;
  }
  if (!IsExpired(record->entry.expires_at_unix_ms, now_ms)) {
    return false;
  }
  EraseRecord(state, ns, key);
  return true;
}

struct EvictResult {
  bool ok = true;
  std::size_t evicted = 0;
};

// Evicts least-recently-updated records until the quota is met.  Keys in
// |protected_keys| belong to the current atomic operation and are never
// evicted; if they alone exceed the quota the operation must fail.
EvictResult EvictToLimit(State& state, std::size_t limit,
                         const std::set<std::pair<std::string, std::string>>* protected_keys) {
  EvictResult result;
  if (limit == 0) {
    return result;
  }
  while (state.bytes > limit) {
    bool found = false;
    std::string victim_ns;
    std::string victim_key;
    std::uint64_t victim_touch = 0;
    for (const auto& [ns, entries] : state.namespaces) {
      for (const auto& [key, record] : entries) {
        if (protected_keys != nullptr &&
            protected_keys->count(std::make_pair(ns, key)) != 0) {
          continue;
        }
        if (!found || record.touch < victim_touch) {
          found = true;
          victim_ns = ns;
          victim_key = key;
          victim_touch = record.touch;
        }
      }
    }
    if (!found) {
      result.ok = false;
      return result;
    }
    EraseRecord(state, victim_ns, victim_key);
    ++result.evicted;
  }
  return result;
}

class MemoryStore final : public MetadataStore {
 public:
  explicit MemoryStore(const StoreOptions& options)
      : read_only_(options.read_only),
        max_value_bytes_(options.max_value_bytes),
        memory_limit_bytes_(options.memory_limit_bytes) {}

  Backend backend() const noexcept override { return Backend::kMemory; }
  bool healthy() const noexcept override { return true; }

  Result<Entry> Get(std::string_view ns, std::string_view key) override {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return Error(rc);
    }
    if (const int rc = ValidateKey(key); rc != 0) {
      return Error(rc);
    }
    const std::string ns_s(ns);
    const std::string key_s(key);
    std::lock_guard<std::mutex> lock(mutex_);
    PurgeExpired(state_, ns_s, NowUnixMs());
    const Record* record = FindRecord(state_, ns_s, key_s);
    if (record == nullptr) {
      return Error(UV_ENOENT);
    }
    return record->entry;
  }

  Result<std::uint64_t> Put(std::string_view ns, std::string_view key,
                            std::span<const std::byte> value,
                            std::int64_t expires_at_unix_ms = 0) override {
    if (const int rc = ValidateArgs(ns, key, value.size(), expires_at_unix_ms); rc != 0) {
      return Error(rc);
    }
    if (read_only_) {
      return Error(UV_EPERM);
    }
    const std::string ns_s(ns);
    const std::string key_s(key);
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t now = NowUnixMs();
    PurgeExpired(state_, ns_s, now);
    const std::size_t footprint = EntryBytes(ns_s, key_s, value);
    if (memory_limit_bytes_ > 0 && footprint > memory_limit_bytes_) {
      return Error(UV_EMSGSIZE);
    }
    Record* existing = FindRecord(state_, ns_s, key_s);
    const std::uint64_t next_version = existing == nullptr ? 1 : existing->entry.version + 1;
    if (existing != nullptr) {
      state_.bytes -= RecordBytes(ns_s, *existing);
    }
    Record record;
    record.entry.key = key_s;
    record.entry.value.assign(value.begin(), value.end());
    record.entry.version = next_version;
    record.entry.expires_at_unix_ms = NormalizeExpiry(expires_at_unix_ms);
    record.touch = ++state_.touch;
    state_.namespaces[ns_s][key_s] = std::move(record);
    state_.bytes += footprint;
    std::set<std::pair<std::string, std::string>> protected_keys;
    protected_keys.emplace(ns_s, key_s);
    const EvictResult evicted = EvictToLimit(state_, memory_limit_bytes_, &protected_keys);
    if (!evicted.ok) {
      return Error(UV_EMSGSIZE);
    }
    return next_version;
  }

  Result<bool> Delete(std::string_view ns, std::string_view key) override {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return Error(rc);
    }
    if (const int rc = ValidateKey(key); rc != 0) {
      return Error(rc);
    }
    if (read_only_) {
      return Error(UV_EPERM);
    }
    const std::string ns_s(ns);
    const std::string key_s(key);
    std::lock_guard<std::mutex> lock(mutex_);
    PurgeExpiredKey(state_, ns_s, key_s, NowUnixMs());
    if (FindRecord(state_, ns_s, key_s) == nullptr) {
      return false;
    }
    EraseRecord(state_, ns_s, key_s);
    return true;
  }

  Result<std::vector<Entry>> List(std::string_view ns, std::string_view prefix = {},
                                  std::size_t limit = 0) override {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return Error(rc);
    }
    if (prefix.size() > kMaxKeyBytes || prefix.find('\0') != std::string_view::npos) {
      return Error(UV_EINVAL);
    }
    const std::string ns_s(ns);
    const std::size_t cap = EffectiveListLimit(limit);
    std::lock_guard<std::mutex> lock(mutex_);
    PurgeExpired(state_, ns_s, NowUnixMs());
    std::vector<Entry> entries;
    auto it = state_.namespaces.find(ns_s);
    if (it == state_.namespaces.end()) {
      return entries;
    }
    for (const auto& [key, record] : it->second) {
      if (!prefix.empty() && key.compare(0, prefix.size(), prefix.data(), prefix.size()) != 0) {
        continue;
      }
      if (entries.size() >= cap) {
        break;
      }
      entries.push_back(record.entry);
    }
    return entries;
  }

  Result<void> Batch(std::string_view ns, const std::vector<Mutation>& mutations) override {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return Error(rc);
    }
    for (const Mutation& mutation : mutations) {
      if (const int rc = ValidateMutation(mutation); rc != 0) {
        return Error(rc);
      }
    }
    if (read_only_ && !mutations.empty()) {
      return Error(UV_EPERM);
    }
    if (mutations.empty()) {
      return Result<void>{};
    }
    const std::string ns_s(ns);
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t now = NowUnixMs();
    State next = state_;
    PurgeExpired(next, ns_s, now);
    std::set<std::pair<std::string, std::string>> protected_keys;
    for (const Mutation& mutation : mutations) {
      const std::pair<std::string, std::string> id(ns_s, mutation.key);
      if (mutation.op == Mutation::Op::kDelete) {
        protected_keys.erase(id);
        PurgeExpiredKey(next, ns_s, mutation.key, now);
        EraseRecord(next, ns_s, mutation.key);
        continue;
      }
      PurgeExpiredKey(next, ns_s, mutation.key, now);
      Record* current = FindRecord(next, ns_s, mutation.key);
      std::uint64_t next_version = 0;
      if (mutation.op == Mutation::Op::kPut) {
        next_version = current == nullptr ? 1 : current->entry.version + 1;
      } else {
        const std::uint64_t current_version = current == nullptr ? 0 : current->entry.version;
        if (mutation.expected_version != current_version) {
          return Error(UV_EAGAIN);
        }
        next_version = current_version + 1;
      }
      const std::size_t footprint = EntryBytes(ns_s, mutation.key, mutation.value);
      if (memory_limit_bytes_ > 0 && footprint > memory_limit_bytes_) {
        return Error(UV_EMSGSIZE);
      }
      if (current != nullptr) {
        next.bytes -= RecordBytes(ns_s, *current);
      }
      Record record;
      record.entry.key = mutation.key;
      record.entry.value = mutation.value;
      record.entry.version = next_version;
      record.entry.expires_at_unix_ms = NormalizeExpiry(mutation.expires_at_unix_ms);
      record.touch = ++next.touch;
      next.namespaces[ns_s][mutation.key] = std::move(record);
      next.bytes += footprint;
      protected_keys.insert(id);
    }
    const EvictResult evicted = EvictToLimit(next, memory_limit_bytes_, &protected_keys);
    if (!evicted.ok) {
      return Error(UV_EMSGSIZE);
    }
    state_ = std::move(next);
    return Result<void>{};
  }

  Result<void> Flush() override { return Result<void>{}; }

 private:
  int ValidateArgs(std::string_view ns, std::string_view key, std::size_t value_size,
                   std::int64_t expires_at_unix_ms) const noexcept {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return rc;
    }
    if (const int rc = ValidateKey(key); rc != 0) {
      return rc;
    }
    StoreOptions options;
    options.max_value_bytes = max_value_bytes_;
    if (const int rc = ValidateValue(value_size, options); rc != 0) {
      return rc;
    }
    return ValidateExpiry(expires_at_unix_ms);
  }

  int ValidateMutation(const Mutation& mutation) const noexcept {
    if (const int rc = ValidateKey(mutation.key); rc != 0) {
      return rc;
    }
    if (const int rc = ValidateExpiry(mutation.expires_at_unix_ms); rc != 0) {
      return rc;
    }
    if (mutation.op == Mutation::Op::kPut || mutation.op == Mutation::Op::kCompareAndSwap) {
      StoreOptions options;
      options.max_value_bytes = max_value_bytes_;
      return ValidateValue(mutation.value.size(), options);
    }
    if (mutation.op == Mutation::Op::kDelete) {
      return 0;
    }
    return UV_EINVAL;
  }

  static std::int64_t NormalizeExpiry(std::int64_t value) noexcept {
    return value > 0 ? value : 0;
  }

  bool read_only_ = false;
  std::uint64_t max_value_bytes_ = 0;
  std::uint64_t memory_limit_bytes_ = 0;
  std::mutex mutex_;
  State state_;
};

}  // namespace

namespace detail {

Result<std::shared_ptr<MetadataStore>> OpenMemoryStore(const StoreOptions& options) {
  return std::shared_ptr<MetadataStore>(std::make_shared<MemoryStore>(options));
}

}  // namespace detail
}  // namespace store
}  // namespace uvpp

#endif  // UVPP_HAS_STORE_MEMORY