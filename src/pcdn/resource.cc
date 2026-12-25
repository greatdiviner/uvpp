// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <uv.h>

namespace uvpp {
namespace resource {
namespace {

struct KindState {
  std::atomic<std::uint64_t> current{0};
  Limits limits{};
  bool warned = false;                      // 只在锁内读写
  std::unordered_map<std::string, std::uint64_t> tags;  // 只在锁内读写
};

}  // namespace

const char* Name(Kind kind) noexcept {
  switch (kind) {
    case Kind::kHandle:
      return "handle";
    case Kind::kFd:
      return "fd";
    case Kind::kCoroutine:
      return "coroutine";
    case Kind::kConnection:
      return "connection";
  }
  return "unknown";
}

struct Registry::Impl {
  Options options;
  std::array<KindState, kKindCount> kinds;
  mutable std::mutex mutex;
  std::function<void(Kind, std::uint64_t)> warn_handler;  // 只在锁内读写，锁外调用
  std::uint64_t refusals = 0;
  std::uint64_t warnings = 0;
  std::array<std::uint64_t, kKindCount> acquired{};
  std::array<std::uint64_t, kKindCount> released{};

  explicit Impl(Options opt) : options(std::move(opt)) {
    for (std::size_t i = 0; i < kKindCount; ++i) {
      kinds[i].limits = options.kinds[i];
    }
  }

  /// 调用方必须持锁。返回需要**在锁外**调用的告警（若有）。
  bool AfterChange(std::size_t i) {
    KindState& state = kinds[i];
    const std::uint64_t now = state.current.load(std::memory_order_relaxed);
    if (state.limits.warn == 0) {
      state.warned = false;
      return false;
    }
    if (!state.warned && now >= state.limits.warn) {
      state.warned = true;
      ++warnings;
      return true;
    }
    // 回落到一半以下才解除：否则在阈值附近来回抖动会刷屏。
    if (state.warned && now < state.limits.warn / 2) {
      state.warned = false;
    }
    return false;
  }

  void Notify(bool fire, Kind kind, std::uint64_t current) {
    if (!fire) {
      return;
    }
    std::function<void(Kind, std::uint64_t)> handler;
    {
      std::lock_guard<std::mutex> lock(mutex);
      handler = warn_handler;
    }
    if (handler) {
      handler(kind, current);
    }
  }

  void AddTag(std::size_t i, const std::string& tag, std::int64_t delta) {
    if (tag.empty()) {
      return;
    }
    auto& tags = kinds[i].tags;
    auto it = tags.find(tag);
    if (it == tags.end()) {
      if (delta <= 0) {
        return;
      }
      // 标签表满了：新标签并入空桶（不记归属，但计数照常）。
      if (options.max_tags != 0 && tags.size() >= options.max_tags) {
        return;
      }
      tags.emplace(tag, static_cast<std::uint64_t>(delta));
      return;
    }
    if (delta >= 0) {
      it->second += static_cast<std::uint64_t>(delta);
    } else {
      const std::uint64_t drop = static_cast<std::uint64_t>(-delta);
      it->second = it->second > drop ? it->second - drop : 0;
    }
    if (it->second == 0) {
      tags.erase(it);
    }
  }
};

Registry& Registry::Global() {
  static Registry instance;
  return instance;
}

Registry::Registry(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}

Registry::~Registry() = default;

const Options& Registry::options() const noexcept { return impl_->options; }

Result<Slot> Registry::Reserve(Kind kind, std::string_view tag) {
  const std::size_t i = Index(kind);
  std::uint64_t current = 0;
  bool fire = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    KindState& state = impl_->kinds[i];
    current = state.current.load(std::memory_order_relaxed);
    if (state.limits.hard != 0 && current >= state.limits.hard) {
      ++impl_->refusals;
      return Error(UV_EMFILE);
    }
    state.current.fetch_add(1, std::memory_order_relaxed);
    ++current;
    ++impl_->acquired[i];
    impl_->AddTag(i, std::string(tag), 1);
    fire = impl_->AfterChange(i);
  }
  impl_->Notify(fire, kind, current);
  return Slot(this, kind, std::string(tag));
}

void Registry::Acquire(Kind kind, std::string_view tag) {
  const std::size_t i = Index(kind);
  std::uint64_t current = 0;
  bool fire = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    KindState& state = impl_->kinds[i];
    current = state.current.fetch_add(1, std::memory_order_relaxed) + 1;
    ++impl_->acquired[i];
    impl_->AddTag(i, std::string(tag), 1);
    fire = impl_->AfterChange(i);
  }
  impl_->Notify(fire, kind, current);
}

void Registry::Release(Kind kind, std::string_view tag) {
  const std::size_t i = Index(kind);
  std::uint64_t current = 0;
  bool fire = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    KindState& state = impl_->kinds[i];
    const std::uint64_t before = state.current.load(std::memory_order_relaxed);
    if (before == 0) {
      return;  // 释放多于持有：忽略，绝不让计数下溢成 2^64
    }
    current = state.current.fetch_sub(1, std::memory_order_relaxed) - 1;
    ++impl_->released[i];
    impl_->AddTag(i, std::string(tag), -1);
    fire = impl_->AfterChange(i);
  }
  impl_->Notify(fire, kind, current);
}

std::uint64_t Registry::Current(Kind kind) const noexcept {
  return impl_->kinds[Index(kind)].current.load(std::memory_order_relaxed);
}

std::uint64_t Registry::Tagged(Kind kind, std::string_view tag) const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto& tags = impl_->kinds[Index(kind)].tags;
  const auto it = tags.find(std::string(tag));
  return it == tags.end() ? 0 : it->second;
}

Snapshot Registry::Get() const {
  Snapshot snapshot;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  for (std::size_t i = 0; i < kKindCount; ++i) {
    snapshot.current[i] = impl_->kinds[i].current.load(std::memory_order_relaxed);
    snapshot.limits[i] = impl_->kinds[i].limits;
  }
  for (std::size_t i = 0; i < kKindCount; ++i) {
    snapshot.acquired[i] = impl_->acquired[i];
    snapshot.released[i] = impl_->released[i];
  }
  snapshot.refusals = impl_->refusals;
  snapshot.warnings = impl_->warnings;
  return snapshot;
}

std::vector<TagCount> Registry::LiveTags(Kind kind) const {
  std::vector<TagCount> result;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto& tags = impl_->kinds[Index(kind)].tags;
    result.reserve(tags.size());
    for (const auto& entry : tags) {
      if (entry.second != 0) result.push_back(TagCount{entry.first, entry.second});
    }
  }
  std::sort(result.begin(), result.end(), [](const TagCount& a, const TagCount& b) {
    if (a.count != b.count) return a.count > b.count;
    return a.tag < b.tag;
  });
  return result;
}

Audit Registry::Inspect() const {
  Audit audit;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  for (std::size_t i = 0; i < kKindCount; ++i) {
    const KindState& state = impl_->kinds[i];
    audit.snapshot.current[i] = state.current.load(std::memory_order_relaxed);
    audit.snapshot.limits[i] = state.limits;
    audit.snapshot.acquired[i] = impl_->acquired[i];
    audit.snapshot.released[i] = impl_->released[i];
    std::uint64_t tagged = 0;
    for (const auto& entry : state.tags) {
      if (entry.second == 0) continue;
      audit.tags[i].push_back(TagCount{entry.first, entry.second});
      tagged += entry.second;
    }
    std::sort(audit.tags[i].begin(), audit.tags[i].end(),
              [](const TagCount& a, const TagCount& b) {
                if (a.count != b.count) return a.count > b.count;
                return a.tag < b.tag;
              });
    audit.untagged[i] = audit.snapshot.current[i] > tagged ? audit.snapshot.current[i] - tagged : 0;
  }
  audit.snapshot.refusals = impl_->refusals;
  audit.snapshot.warnings = impl_->warnings;
  return audit;
}

void Registry::SetWarnHandler(std::function<void(Kind, std::uint64_t)> handler) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->warn_handler = std::move(handler);
}

void Registry::ClearWarnHandler() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->warn_handler = nullptr;
}

void Registry::SetLimits(Kind kind, Limits limits) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->kinds[Index(kind)].limits = limits;
  impl_->options.kinds[Index(kind)] = limits;
}

void Registry::ResetForTest() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  for (auto& state : impl_->kinds) {
    state.current.store(0, std::memory_order_relaxed);
    state.warned = false;
    state.tags.clear();
  }
  impl_->refusals = 0;
  impl_->warnings = 0;
  impl_->acquired.fill(0);
  impl_->released.fill(0);
}

// ---------------------------------------------------------------------------
// Slot
// ---------------------------------------------------------------------------

Slot::Slot(Registry* registry, Kind kind, std::string tag) noexcept
    : registry_(registry), kind_(kind), tag_(std::move(tag)) {}

Slot::Slot(Slot&& other) noexcept
    : registry_(other.registry_), kind_(other.kind_), tag_(std::move(other.tag_)) {
  other.registry_ = nullptr;
}

Slot& Slot::operator=(Slot&& other) noexcept {
  if (this != &other) {
    Release();
    registry_ = other.registry_;
    kind_ = other.kind_;
    tag_ = std::move(other.tag_);
    other.registry_ = nullptr;
  }
  return *this;
}

Slot::~Slot() { Release(); }

void Slot::Release() noexcept {
  if (registry_ == nullptr) {
    return;
  }
  Registry* registry = registry_;
  registry_ = nullptr;
  registry->Release(kind_, tag_);
}

}  // namespace resource
}  // namespace uvpp