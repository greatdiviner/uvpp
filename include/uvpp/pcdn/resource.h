// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_RESOURCE_H_
#define UVPP_RESOURCE_H_

/// @file resource.h
/// @brief 资源水位：**到上限就拒绝新建**，而不是等 `EMFILE` 在 `accept()` 里爆炸。
///
/// 四类计数：句柄（`Handle` 基类构造/析构时自动加减）、文件描述符、协程帧、连接。
/// 每类有两条线：`warn`（越过时告警一次）与 `hard`（到线后 `Reserve` 返回 `UV_EMFILE`）。
///
/// 为什么要有归属（tag）：资源泄漏最难受的是"总数在涨，但不知道是谁"。每个名额可以带
/// 一个 tag（流 id / PeerID / 业务名），`Tagged(kind, tag)` 就能回答"这 300 个句柄是谁的"。
///
/// 线程模型：**线程安全**。句柄在各自的 loop 线程里构造析构，而 `pcdn::Server` 与
/// `p2p::Mux` 可能在不同的线程，所以计数用原子量、标签表用一把短临界区的锁。
/// 告警回调在锁外调用（回调里再调 `Registry` 不会自锁死）。
///
/// 与 `Handle` 的关系：`Handle` 的构造/析构**无条件**计入 `kHandle`（计数必须守恒，
/// 不能因为"超限了"就让一个真实存在的句柄不被记上）；拒绝新建发生在 `Reserve`——那是
/// 调用方（`pcdn::Server`、`p2p::Mux`、未来的 `tcp::` 连接池）主动问"还能不能再开一个"
/// 的地方。两条规则分工明确：**计数求准，准入求早**。
///
/// @code
/// #include <uvpp/pcdn/resource.h>
///
/// uvpp::resource::Options options;                // 默认全不限
/// options.kinds[uvpp::resource::Index(uvpp::resource::Kind::kConnection)] = {.warn = 800, .hard = 1000};
/// uvpp::resource::Registry registry(options);
/// registry.SetWarnHandler([](uvpp::resource::Kind kind, std::uint64_t current) { /* 打日志/告警 */ });
///
/// auto slot = registry.Reserve(uvpp::resource::Kind::kConnection, peer_id_str);
/// if (!slot) return slot.error();                 // UV_EMFILE：到上限了，拒绝这个新连接
/// // ... slot 析构时自动归还；或 registry.Release(kind, tag)
/// @endcode

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace resource {

/// 四类被计数的资源。顺序固定（数组下标即 `Index()`）。
enum class Kind : std::uint8_t {
  kHandle = 0,      ///< `Handle` 基类派生的 libuv 句柄
  kFd = 1,          ///< OS 文件描述符 / socket
  kCoroutine = 2,   ///< 协程帧（在飞的协程数）
  kConnection = 3,  ///< 逻辑连接 / 对端会话
};

inline constexpr std::size_t kKindCount = 4;

inline constexpr std::size_t Index(Kind kind) noexcept {
  return static_cast<std::size_t>(kind);
}

UVPP_API const char* Name(Kind kind) noexcept;

struct Limits {
  /// 预警线；0 = 不预警。越过时告警**一次**，回落到线下一半以下后解除，再越过再告警。
  std::uint64_t warn = 0;
  /// 硬上限；0 = 不限。`Reserve` 到达此线返回 `UV_EMFILE`。
  std::uint64_t hard = 0;
};

struct Options {
  std::array<Limits, kKindCount> kinds{};
  /// 标签表的上限（每类）；超出后新标签并入空标签。防"对端发一个随机 tag 就涨一条记录"。
  std::size_t max_tags = 4096;
};

/// 某一时刻的水位快照（`Get()` 的返回值；读它不需要持锁）。
struct Snapshot {
  std::array<std::uint64_t, kKindCount> current{};
  std::array<Limits, kKindCount> limits{};
  std::array<std::uint64_t, kKindCount> acquired{};  ///< 累计成功计数（Reserve/Acquire）
  std::array<std::uint64_t, kKindCount> released{};  ///< 累计回收计数（Release，含 Slot 析构）
  std::uint64_t refusals = 0;  ///< `Reserve` 被拒的次数（全部类别合计）
  std::uint64_t warnings = 0;  ///< 越线告警次数
};

/// 一个仍存活的归属标签（孤儿巡检用）。
struct TagCount {
  std::string tag;
  std::uint64_t count = 0;
};

/// 一次完整审计：水位快照 + 各类仍存活的标签。`tags` 里非零项就是当前
/// 还没归还的资源归属，排在前面的通常是泄漏或长连接热点。
struct Audit {
  Snapshot snapshot;
  std::array<std::vector<TagCount>, kKindCount> tags;
  std::array<std::uint64_t, kKindCount> untagged{};
};

class Registry;

/// 一个名额：析构时自动 `Release`。可移动（移动后源对象不再归还）。
class UVPP_API Slot {
 public:
  Slot() noexcept = default;
  Slot(Slot&& other) noexcept;
  Slot& operator=(Slot&& other) noexcept;
  Slot(const Slot&) = delete;
  Slot& operator=(const Slot&) = delete;
  ~Slot();

  /// 主动归还（幂等）；析构时也会调用。
  void Release() noexcept;
  bool held() const noexcept { return registry_ != nullptr; }
  Kind kind() const noexcept { return kind_; }

 private:
  friend class Registry;
  Slot(Registry* registry, Kind kind, std::string tag) noexcept;

  Registry* registry_ = nullptr;
  Kind kind_ = Kind::kHandle;
  std::string tag_;
};

/// 资源水位登记表。线程安全。
class UVPP_API Registry {
 public:
  /// 进程级默认实例（`Handle` 的自动计数进这里）。默认全不限。
  static Registry& Global();

  explicit Registry(Options options = {});
  ~Registry();

  Registry(const Registry&) = delete;
  Registry& operator=(const Registry&) = delete;

  /// 申请一个名额：到 `hard` 线返回 `UV_EMFILE`，否则计数 +1 并返回 `Slot`。
  Result<Slot> Reserve(Kind kind, std::string_view tag = {});

  /// 无条件计数 +1 / -1（给 `Handle` 基类用：真实存在的资源必须被记上）。
  void Acquire(Kind kind, std::string_view tag = {});
  void Release(Kind kind, std::string_view tag = {});

  /// 当前水位（各类）。
  std::uint64_t Current(Kind kind) const noexcept;
  std::uint64_t Tagged(Kind kind, std::string_view tag) const;
  Snapshot Get() const;
  /// 仍存活的归属标签，按 count 降序、同数按 tag 升序。
  std::vector<TagCount> LiveTags(Kind kind) const;
  /// 完整孤儿巡检：快照 + 各标签存活量 + 未归属余量。
  Audit Inspect() const;

  /// 越线时的回调（在锁外调用）。同一类在回落到 `warn` 一半以下之前不会再次触发。
  void SetWarnHandler(std::function<void(Kind, std::uint64_t)> handler);
  void ClearWarnHandler();

  const Options& options() const noexcept;
  /// 运行中调整某类的两条线（热更新用；不触发告警判定）。
  void SetLimits(Kind kind, Limits limits);

  /// 把内部状态重置为零计数（仅测试用；生产不要在还有句柄活着时调用）。
  void ResetForTest();

 private:
  friend class Slot;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace resource
}  // namespace uvpp

#endif  // UVPP_RESOURCE_H_