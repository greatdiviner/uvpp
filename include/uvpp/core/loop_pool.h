// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/core/loop.h>
#include <uvpp/core/loop_thread.h>

namespace uvpp {

/// 池内工作线程的角色标签：把 IO、计算后台、低优先级拨测/预取分到不同 loop 上，
/// 避免一段 CPU/阻塞任务把主 IO loop 拖住。角色只是标签与选路约定，不改变 loop 本身。
enum class LoopRole : std::uint8_t {
  kIo = 0,         ///< 网络 IO / 定时器 / 主路径
  kCompute = 1,    ///< CPU 计算、序列化、压缩
  kAuxiliary = 2,  ///< 低优先级：拨测、预取、后台清理
};

inline const char* Name(LoopRole role) noexcept {
  switch (role) {
    case LoopRole::kIo:
      return "io";
    case LoopRole::kCompute:
      return "compute";
    case LoopRole::kAuxiliary:
      return "auxiliary";
  }
  return "unknown";
}

/// N event loops, each on its own thread, addressed by index.
///
/// Why this exists: a single `uv_loop_t` is single threaded, so the only way to
/// use more than one core is more than one loop. Two shapes are common, and the
/// pool leaves the choice to you instead of picking for you:
///
///  * **share nothing** (the default, and the one to use with TCP): every worker
///    listens on its own socket bound with `UV_TCP_REUSEPORT`, so the kernel
///    distributes connections and no handle ever crosses a loop boundary. Each
///    loop owns its sockets, its sessions and its metrics - the honest scaling
///    unit. See `examples/pool_server.cc`.
///  * **offload** : one accepting loop, and blocking or CPU-heavy work posted to
///    the other workers with `Post()`. Nothing is shared either; only plain data
///    travels, which is why this is safe.
///
/// What it deliberately does not do: work stealing, a scheduler, or migrating a
/// connection between loops. A libuv handle belongs to the loop that created it,
/// so "move this connection to a free worker" is not a primitive that can exist
/// without re-creating sockets; a design that needs it wants an accept-then-pass
/// architecture, not a pool.
///
///     int rc = 0;
///     auto pool = uvpp::LoopPool::Create(uvpp::LoopPool::Options{.workers = 4}, &rc);
///     rc = pool->Start();
///     pool->Post([]{ /* runs on some worker */ });
///
/// Lifetime: the destructor stops and joins every worker, so dropping the last
/// reference is a clean shutdown. `At()`/`Next()` return null outside
/// `Start()`..`Join()`.
class UVPP_API LoopPool {
 public:
  struct Options {
    /// 0 asks for std::thread::hardware_concurrency(); a pool is never empty, so
    /// 0 with an unknowable CPU count still means 1.
    std::size_t workers = 0;
    /// Thread name prefix: workers get "prefix-0", "prefix-1", ... (truncated to
    /// 15 bytes by the OS, like any thread name).
    std::string name_prefix = "uvpp-worker";
    /// Options applied to every worker loop.
    Loop::Options loop;
    /// Shorthand for `loop.metrics_idle_time = true`; set it if you intend to
    /// report `Metrics()` - otherwise idle time stays 0.
    bool metrics_idle_time = false;
    /// 每个 worker 的角色标签。空 = 全部 `kIo`；非空时长度必须等于 `workers`
    /// （`workers == 0` 解析为硬件线程数之后比较），否则创建失败 `UV_EINVAL`。
    std::vector<LoopRole> roles;
    /// 可选 CPU 亲和（Linux：`uv_thread_setaffinity`）。每个 worker 一个 CPU 号，
    /// 空 = 默认绑定到 `worker index`；`-1` 表示该 worker 不绑定。
    /// **失败只告警不报错**：容器/cgroup 或平台不支持时 `Start()` 仍返回 0，
    /// 失败计入 `AffinityReport::failed` 与 `last_error`。
    bool cpu_affinity = false;
    std::vector<int> affinity_cpus;
  };

  struct AffinityReport {
    bool requested = false;
    std::size_t applied = 0;
    std::size_t failed = 0;
    int last_error = 0;
  };

  ~LoopPool();

  LoopPool(const LoopPool&) = delete;
  LoopPool& operator=(const LoopPool&) = delete;

  /// Two overloads instead of a default argument: GCC 11 rejects a
  /// brace-initialised default for an aggregate holding another aggregate with
  /// default member initialisers (same reason as Loop::Create).
  static std::shared_ptr<LoopPool> Create(int* error = nullptr);
  static std::shared_ptr<LoopPool> Create(Options options, int* error = nullptr);

  /// Creates the loops and starts a thread per worker. Returns 0, or the first
  /// failure after tearing down the workers that did start (so a failed Start()
  /// leaves the pool in its pre-Start state, not half alive).
  int Start();

  /// Asks every worker to leave Run(). Thread-safe, idempotent.
  void Stop();

  /// Joins every worker thread. Called from a worker thread it only joins the
  /// others - joining yourself would dead-lock; the pool still shuts down, the
  /// caller's own thread just does it last (which is why Stop() + drop is the
  /// usual shape, not Stop() + Join() from inside a worker).
  void Join();

  /// True between a successful Start() and Join(): the workers exist and are not
  /// being torn down. It deliberately does not sample "is this loop inside
  /// uv_run() right now", which is a scheduling race, not a state.
  bool IsRunning() const noexcept;

  /// Number of workers. Fixed at creation, valid before Start().
  std::size_t size() const noexcept { return threads_.size(); }

  /// Worker |index|, or null when out of range / not started / already joined.
  Loop* At(std::size_t index) const noexcept;

  /// Round-robin worker selection. Thread-safe; every call advances the cursor,
  /// so N posts from one thread land on N different workers before repeating.
  Loop* Next() noexcept;

  /// 角色标签：第 |index| 个 worker 的角色；越界返回 `kIo`。
  LoopRole RoleOf(std::size_t index) const noexcept;
  /// 第一个持有该角色的 worker；没有该角色返回 nullptr。无状态、线程安全。
  Loop* ForRole(LoopRole role) const noexcept;
  /// 该角色的 worker 数量。
  std::size_t CountRole(LoopRole role) const noexcept;
  /// 亲和执行结果快照（`Start()` 后异步生效，可轮询等待 applied+failed 达到请求数）。
  AffinityReport Affinity() const noexcept;

  /// Index of the calling thread's worker, or size() when the caller is not a
  /// worker of this pool. The cheap way for a task to know where it runs (for
  /// sharded state, per-worker caches, or logging).
  std::size_t IndexOfCurrentThread() const noexcept;

  /// Posts to Next(). False when the chosen worker is gone or its queue is full.
  bool Post(Loop::Task task);
  /// Posts to a specific worker.
  bool RunInLoop(std::size_t index, Loop::Task task);
  /// Runs |task| on worker |index| and waits for it (inline when called from that
  /// worker, so it never dead-locks).
  bool RunInLoopSync(std::size_t index, Loop::Task task,
                     std::chrono::milliseconds timeout = std::chrono::seconds(5));

  /// Creates a handle on worker |index|: the pool analogue of
  /// LoopThread::MakeOnLoop.
  template <typename T, typename... Args>
  std::shared_ptr<T> MakeOn(std::size_t index, Args&&... args) {
    std::shared_ptr<T> result;
    const bool ok = RunInLoopSync(index, [&result, &args...]() { result = T::Create(args...); });
    return ok ? result : nullptr;
  }

  /// Per-worker counters, read **on** each worker so the numbers are coherent.
  /// Workers that are not running yield zeroed entries. |ok| (optional) is false
  /// when any read failed.
  std::vector<Loop::Metrics> Metrics(bool* ok = nullptr) const;

  /// Sum over the workers: total iterations, total events, total idle time. The
  /// useful header line for a dashboard ("4 workers, 12.3% idle").
  Loop::Metrics TotalMetrics(bool* ok = nullptr) const;

  /// Applies |fn| to every worker in index order. Called on the calling thread -
  /// the callback must be thread-safe and must not block on the workers.
  void ForEach(const std::function<void(std::size_t, Loop*)>& fn) const;

 private:
  LoopPool(Options options, int* error);

  std::vector<std::unique_ptr<LoopThread>> threads_;
  Options options_;
  std::vector<LoopRole> roles_;
  int init_error_ = 0;
  bool started_ = false;
  std::shared_ptr<std::atomic<std::size_t>> affinity_applied_;
  std::shared_ptr<std::atomic<std::size_t>> affinity_failed_;
  std::shared_ptr<std::atomic<int>> affinity_last_error_;
  std::atomic<std::size_t> cursor_{0};
};

}  // namespace uvpp
