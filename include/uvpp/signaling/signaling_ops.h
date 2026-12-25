// uvpp - signaling::OpsService（节点自述、`stats` 应答、Prometheus 导出）。
//
// 设计取舍见 docs/DESIGN.md §17.42。三条判断：
//
//   1. **运维数据走协议，不走旁路**。运维要看"这台节点现在什么状况"，不该靠登录机器
//      读日志：`stats` 请求回一份 `NodeSnapshot`，与 `query`/`negotiate` 同一条通道、
//      同一套鉴权。这样"客户端库看着健康、服务端其实在丢包"这种问题才查得出来。
//   2. **快照是纯数据，格式化是纯函数**。`PackSnapshot`/`ParseSnapshot`/`ToPrometheus`
//      都不碰 loop、不碰 Server：谁能组装就谁组装（`OpsService` 只是"默认组装器"），
//      运维面因此可以在测试里逐字节验证。
//   3. **计数来自存储，不来自本节点缓存**。`clients`/`routes` 是存储里的条数（Redis 用
//      `SCARD`/`DBSIZE`），由 `OpsOptions` 的探针注入。缓存一份本地计数在多节点部署里
//      必然对不上，而"对不上的监控"比没有监控更危险。

#ifndef UVPP_SIGNALING_OPS_H_
#define UVPP_SIGNALING_OPS_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/core/loop.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/signaling/signaling_router.h>
#include <vector>

namespace uvpp {

namespace signaling {

/// `stats` 体里的 tag（0x48 起，另复用 `tags::kNode` 0x18 表示节点名）。
namespace stats_tags {

inline constexpr std::uint32_t kVersion = 0x48;         // string
inline constexpr std::uint32_t kUptimeMs = 0x49;        // uint
inline constexpr std::uint32_t kTakenUnix = 0x4A;       // uint
inline constexpr std::uint32_t kSessions = 0x4B;        // uint（当前在线连接）
inline constexpr std::uint32_t kClients = 0x4C;         // uint（客户端台账条数）
inline constexpr std::uint32_t kRoutes = 0x4D;          // uint（路由表条数）
inline constexpr std::uint32_t kLoopCount = 0x4E;       // uint
inline constexpr std::uint32_t kLoopEvents = 0x4F;      // uint
inline constexpr std::uint32_t kLoopWaiting = 0x50;     // uint
inline constexpr std::uint32_t kLoopIdleNs = 0x51;      // uint

inline constexpr std::uint32_t kAccepted = 0x52;          // uint
inline constexpr std::uint32_t kHandshakes = 0x53;       // uint
inline constexpr std::uint32_t kFramesIn = 0x54;         // uint
inline constexpr std::uint32_t kFramesOut = 0x55;        // uint
inline constexpr std::uint32_t kBytesIn = 0x56;          // uint
inline constexpr std::uint32_t kBytesOut = 0x57;         // uint
inline constexpr std::uint32_t kRejected = 0x58;         // uint
inline constexpr std::uint32_t kDuplicates = 0x59;       // uint
inline constexpr std::uint32_t kMalformed = 0x5A;        // uint
inline constexpr std::uint32_t kDelivered = 0x5B;        // uint
inline constexpr std::uint32_t kNotOnline = 0x5C;        // uint
inline constexpr std::uint32_t kSessionsClosed = 0x5D;   // uint
inline constexpr std::uint32_t kOfflineQueued = 0x5E;    // uint
inline constexpr std::uint32_t kOfflineReplayed = 0x5F;  // uint
inline constexpr std::uint32_t kOfflineDropped = 0x60;   // uint
inline constexpr std::uint32_t kReachReports = 0x61;     // uint

}  // namespace stats_tags

/// 一台节点在某一瞬间的自述。
///
/// 刻意只有"可数的东西"：没有主机名、没有路径、没有环境变量——这些属于部署，不属于
/// 运行状态，混进来会让快照变成一份"服务器指纹"，而运维要的是容量与健康。
struct UVPP_API NodeSnapshot {
  std::string node;   ///< 节点名（与 `hello_ok.node` 一致）
  std::string version; ///< uvpp 版本（`UVPP_VERSION_STRING`）
  std::uint64_t uptime_ms = 0;
  std::int64_t taken_unix = 0;

  std::size_t sessions = 0;  ///< 当前在线连接
  std::size_t clients = 0;   ///< 客户端台账条数（探针给的）
  std::size_t routes = 0;    ///< 路由表条数（探针给的）

  Loop::Metrics loop;
  ServerStats server;

  /// 每条节点间链路的链路质量（v3.35）。**按 `node` + `peer` 两个标签**导出：
  /// v3.34 把这一项推迟，就是因为没有对端标识的聚合 rtt 既不能定位链路，也不能
  /// 决定该摘掉哪一条。空 = 单机部署（`ToPrometheus` 里就不出现这些行）。
  std::vector<LinkQuality> links;
};

UVPP_API Result<std::string> PackSnapshot(const NodeSnapshot& snapshot);
UVPP_API Result<NodeSnapshot> ParseSnapshot(std::string_view body);

/// Prometheus 文本格式（v0.0.4 的 `# HELP` / `# TYPE` / `name{labels} value`）。
///
/// 全函数、无状态：拿一份快照就能出文本，测试里逐行比对即可。`prefix` 允许业务把自己的
/// 命名空间套在前面（`prefix = "acme"` → `acme_sessions`）。
UVPP_API std::string ToPrometheus(const NodeSnapshot& snapshot, std::string_view prefix = "uvpp");

struct UVPP_API OpsOptions {
  /// 节点名。空 = 取 `ServerOptions::node`（`AttachServer` 之后才有值）。
  std::string node;
  /// 客户端台账条数。空 = 不导出（快照里保持 0，`Prometheus` 里就不出现这一行）。
  std::function<std::size_t()> clients;
  /// 路由表条数。空 = 不导出。
  std::function<std::size_t()> routes;
  /// 节点间链路质量。典型接法：`[router] { return router->links(); }`。空 = 不导出。
  std::function<std::vector<LinkQuality>()> links;
  /// 是否在 `ServiceChain` 里响应 `stats` 请求。`false` = 只用于进程内导出
  /// （典型用法：HTTP `/metrics` 端点直接调 `Snapshot()`）。
  bool expose_as_service = true;
};

struct UVPP_API OpsStats {
  /// 被拉取的次数（`stats` 请求 + 进程内 `Snapshot()`）。
  std::uint64_t scrapes = 0;
  /// 被拒绝的拉取：没挂 Server，或对方没握手。
  std::uint64_t rejected = 0;
};

/// 节点运维面：`stats` 请求的应答者 + 快照组装器。
///
/// 线程约束：`Snapshot()` 只能在 loop 线程调（它读 `Server::stats()`）；跨线程要拉快照，
/// 请用 `Loop::RunInLoop` 过去取。
class UVPP_API OpsService final : public Service,
                                  public std::enable_shared_from_this<OpsService> {
 public:
  static Result<std::shared_ptr<OpsService>> Create(OpsOptions options);

  /// 挂上服务端。析构不依赖它（`weak_ptr`），所以关停顺序随便。
  void AttachServer(std::shared_ptr<Server> server);

  /// 组装一份快照。`loop` 取自挂上的 Server；没挂 Server 时 `loop`/`server` 为 0。
  NodeSnapshot Snapshot() const;

  /// `Snapshot()` + `ToPrometheus()` 的语法糖（HTTP `/metrics` 用）。
  std::string Prometheus(std::string_view prefix = "uvpp") const;

  const OpsOptions& options() const noexcept { return options_; }
  OpsStats stats() const noexcept { return stats_; }

  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

 private:
  explicit OpsService(OpsOptions options);

  NodeSnapshot Build();

  OpsOptions options_;
  std::weak_ptr<Server> server_;
  std::chrono::steady_clock::time_point started_{};
  std::int64_t started_unix_ = 0;
  mutable OpsStats stats_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_SIGNALING_OPS_H_
