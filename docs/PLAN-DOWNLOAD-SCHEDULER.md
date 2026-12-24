# 并行下载节点会话动态管理与请求分配规划

> 目标：在 `docs/PLAN-RESOURCE-QUERY.md` 的资源节点查询 / block 探测 / piece 下载之上，
> 提供**并行下载的节点会话池**与**请求分配器**：动态建立/复用/回收节点会话，
> 按节点健康度、容量与配额分配 block/piece 请求，支持失败切换、慢节点规避与并发窗口自适应。
>
> 边界：库只提供会话管理、分配策略接口与默认可插拔策略，不写死业务调度（如“永远直连优先”
> 或固定轮询）；节点选择/重试/取消由策略与上层组合，所有能力可编译关闭。
>
> 状态：规划中（未实施）。排期 **v3.99–v4.02**，依赖资源查询协议（v3.95–v3.98）、
> 统一连接管理（v3.67）与分片缓存（`piece`/`block`/`pcdn`）。

---

## 1. 目标与不变量

1. **会话按节点动态管理**：一个节点可有 0..N 条会话/流（取决于传输：HTTP/1.1 每连接串行、
   HTTP/2/QUIC 可多流复用、KCP/WS 可复用流），按需懒建立，空闲回收，坏会话立即剔除。
2. **会话状态可观测**：`Idle -> Connecting -> Ready -> Draining -> Closed`，失败进入
   `Backoff`（指数退避+抖动），连续坏节点联动 `circuit::Breaker` 熔断与半开探测。
3. **请求分配与传输解耦**：调度器只产生 `Assignment{piece/block, node, session_key, range}`
   或直接驱动 `ResourceQueryClient` 的传输适配器；节点评分与策略可插拔。
4. **并发受控**：每节点/每租户/全局并发上限，传输级并发上限（HTTP 连接池大小、QUIC 最大并发流、
   WS 在途请求）；遵守背压，队列有界，超限排队或快速失败（可配置）。
5. **无重复下载**：同一 `(file_id, block_id, piece_index)` 在途去重；多个调用者共享结果，
   取消时引用计数归零后才真正取消上游请求。
6. **动态自适应**：依据成功/超时/RTT/吞吐调整每节点并发窗口（AIMD），慢节点降权/熔断，
   恢复后逐步放量；不因单次抖动永久拉黑。
7. **可取消/可关闭**：所有等待队列、会话握手、在途请求挂同一 `CancelToken` 树；
   关闭调度器自动取消任务、关闭/回收会话，无泄漏。

---

## 2. 核心模型

```cpp
namespace uvpp::download {

using NodeKey = std::string;       ///< node_id + transport + endpoint 的稳定键
using SessionKey = std::string;    ///< node_key + 会话实例编号

enum class SessionState : std::uint8_t {
  kIdle, kConnecting, kReady, kDraining, kBackoff, kClosed,
};

struct NodeEndpoint {
  std::string node_id;
  discovery::NodeTransport transport = discovery::NodeTransport::kTcp;
  std::string endpoint;            ///< ip:port 或 URL
  std::uint32_t weight = 1;
  std::vector<std::uint32_t> blocks;  ///< 可提供的 block 索引（可为空=未知）
};

struct SessionOptions {
  std::size_t max_sessions_per_node = 4;      ///< HTTP/1.1 可多连接；多流传输可为 1
  std::size_t max_inflight_per_session = 8;  ///< HTTP/1.1 = 1；QUIC/WS/KCP = 流/请求上限
  std::size_t max_inflight_per_node = 16;
  std::chrono::milliseconds connect_timeout{3000};
  std::chrono::milliseconds idle_timeout{30'000};
  std::chrono::milliseconds request_timeout{15'000};
  std::chrono::milliseconds drain_timeout{5000};
  std::chrono::milliseconds backoff_initial{200};
  std::chrono::milliseconds backoff_max{5000};
  double backoff_multiplier = 2.0;
  double backoff_jitter = 0.2;
  bool allow_reuse = true;
};

struct NodeHealth {
  double success_ewma = 1.0;          ///< [0,1]
  double rtt_ms_ewma = 0.0;
  double throughput_bps_ewma = 0.0;
  std::uint32_t consecutive_failures = 0;
  std::uint32_t consecutive_slow = 0;
  std::size_t inflight = 0;
  std::chrono::milliseconds backoff{0};
  std::int64_t circuit_until_ms = 0;  ///< 熔断冷却截止（0=正常）
  int last_error = 0;
};

struct PieceTask {
  std::string file_id;
  std::uint32_t block_id = 0;
  std::vector<std::uint32_t> piece_indices;  ///< 连续/非连续均可
  std::uint32_t piece_size = 0;
  TrafficPriority priority = TrafficPriority::kNormal;
  std::string tenant;
  int max_attempts = 3;
};

struct Assignment {
  NodeKey node;
  SessionKey session;
  PieceTask task;                  ///< 可拆分后的子任务（HTTP 连续区间 / 单片）
  std::chrono::milliseconds timeout{0};
};
}
```

### 2.1 会话池 `NodeSessionPool`

- 按 `NodeEndpoint` 维护：
  - `sessions`: 活跃/空闲/连接中的会话（每个会话绑定一条 `Stream`/HTTP 连接/WS/QUIC 连接）；
  - `inflight`: 在途请求计数与请求句柄（支持取消）；
  - `health`: 上述健康指标；
  - `circuit`: 复用 `circuit::Breaker`（键 `(node_id, transport)`）。
- 动态行为：
  1. **按需建连**：分配请求时若无 `Ready` 且有空闲槽/低于每节点上限，触发懒连接；
     多个请求等待同一握手时合并（single-flight），避免并发建连风暴。
  2. **复用**：`Ready` 会话按传输能力接受到途请求；HTTP/1.1 每连接 1 个在途，连接池
     通过 `max_sessions_per_node` 并行；QUIC/WS/KCP 单会话可多请求复用。
  3. **空闲回收**：超过 `idle_timeout` 且无在途请求 → 优雅关闭；释放连接名额；
     定时清理已关闭会话。
  4. **坏会话剔除**：请求失败（超时/重置/协议错误/校验失败）按类别决定：
     会话级错误直接 `Close` 并移除；请求级错误回收到队列换会话/换节点；
     连续失败达到阈值联动 `Breaker` 打开，节点进入冷却。
  5. **退避重连**：指数退避（`backoff_initial * multiplier^attempt`，带抖动、上限 `backoff_max`），
     冷却到期允许半开探测（1 次建连/请求），成功恢复，失败重新计时。
  6. **优雅排空**：`Drain(node)`/`Shutdown()` 停止接新请求，等在途完成或超时后强制关闭；
     取消根 token 使等待中的握手/请求立即失败。
- 线程模型：会话池状态机完全在 loop 线程；销毁/关闭外部连接可用线程安全 `Close()`。

### 2.2 请求分配器 `RequestAllocator`

输入：待下载 `PieceTask` 队列（来自 `pcdn::Scheduler` / 业务 / 资源查询后的计划），
候选节点集合（`ResourceQueryReply` + `block_probe` 结果）。
输出：`Assignment` 给会话池执行；执行结果回流更新 `NodeHealth`。

**分配流程**：

1. **候选过滤**（硬条件）：
   - 节点/传输已编译且可用，未熔断、非持久失败状态、配额未满；
   - 节点声明拥有该 block（若未知则先 `block_probe`，避免盲发 piece）；
   - 节点可用性与 `piece` 请求大小/范围合法（HTTP 范围在块内）；
   - 租户/全局并发与带宽配额未超；节点所在磁盘缓存未被 GC 标记删除（租约保护）；
2. **任务拆分**：
   - 二进制传输（TCP/KCP/QUIC/WS）：保持 `piece` 批量（不超过 `max_piece_batch`），
     同一 block 的连续/非连续索引按策略合并为单请求；
   - HTTP(S)：按连续 piece 区间拆成 `GRI Range` 子请求；非连续索引拆多个子请求，
     每个子任务独立分配（可落在不同节点/连接上）；
3. **去重**：按 `(file_id, block_id, piece_index)` 合并相同片的并发请求；
   已有在途的片不再分配，等待共享结果（引用计数取消）；
4. **节点评分**（可插拔 `NodeAllocationPolicy::Score`）：
   ```cpp
   struct NodeScoreInput {
     const NodeEndpoint& node;
     const NodeHealth& health;
     const PieceTask& task;
     std::chrono::milliseconds now;
     std::size_t inflight;
     std::size_t inflight_limit;
     bool has_block;
   };
   class NodeAllocationPolicy {
    public:
     virtual ~NodeAllocationPolicy() = default;
     /// 分数越高越优先；返回负数表示本次不可分配（软拒绝）。
     virtual double Score(const NodeScoreInput& input) const = 0;
   };
   ```
   默认 `BalancedPolicy`：`base=weight`；乘以健康度（`success_ewma`）、减去 RTT 与
   归一化在途压力，慢节点/高失败节点分数衰减；同分按更少在途、更高权重、稳定 node_id；
   可替换为 `LeastInflightPolicy`、`WeightedRoundRobinPolicy`、`PowerOfTwoChoicesPolicy`、
   或按租户公平的自定义策略；默认**不做**固定轮询或硬编码直连优先。
5. **选择**：取最高分节点，若其会话池当前无可用会话槽但队列允许等待则排队，
   否则尝试次高分节点（有界尝试次数，避免 O(N) 扫描超大列表）；节点列表按分数堆/部分选择。
6. **动态并发窗口（AIMD）**：
   - 每节点维护 `window`（1..max_inflight_per_node），初始 `min(2, max)`；
   - 成功且 RTT/吞吐正常：`window += 1/window`（加性增），达到上限封顶；
   - 超时/失败/慢请求（RTT > 慢阈值或吞吐低于阈值）：`window = max(1, window/2)`（乘性减），
     连续慢则降权/熔断；
   - 实际可分配在途数 = `min(window, max_inflight_per_node, remaining_quota)`；
   - 窗口变化记事件/指标，便于调参；可在选项关闭自适应（固定窗口）。
7. **执行与回执**：会话池执行 `Assignment`，结果（成功字节/耗时/RTT/错误/校验）回报
   `RequestAllocator::OnResult`，更新健康度、窗口、熔断器；
   失败按 `max_attempts` 重试：优先同节点换会话，节点级失败则冷却后换节点；
   校验失败（`UV_EBADMSG`）不重试同片同节点，标记该片失败并交给上层换源。
8. **慢节点与尾延迟**（可选，默认关闭）：对超过 p95 阈值的单片允许启动对冲请求
   （hedged request）到次优节点，先到先得、取消另一路；开启需防重复带宽浪费，默认 OFF。
9. **背压与优先级**：任务队列有界；高优先级（`TrafficPriority::kSignaling/kHigh`）先分配；
   低优先级在并发紧张时让路；队列满返回 `UV_EAGAIN` 或按选项等待（不无限占内存）。
10. **取消**：任务取消从队列移除；在途请求通过 `CancelToken` 取消并归还会话槽；
    被多个调用者共享的去重请求等最后一个引用取消才向节点发 cancel/关闭流。

### 2.3 与 HTTP(S)/WS(S)/二进制节点配合

- HTTP(S)：会话池管理 keep-alive 连接数（每节点 `max_sessions_per_node`），
  `max_inflight_per_session=1`（HTTP/1.1 无 pipelining）；若未来支持 HTTP/2 则按流上限复用；
  Range 子任务直接映射为 `ResourceQueryClient::FetchPiecesOverHttp`；
- WS(S)：单连接多路复用，`max_inflight_per_session` 为在途 `request_id` 数；取消发送 cancel 帧；
- QUIC：会话池按连接管理，请求为双向流；连接上限=1，并发=流上限；`RESET_STREAM` 取消；
- KCP/TCP：会话池按连接管理，多路复用按 `request_id`（需服务端支持乱序/多路响应），
  或按会话数并行（`max_sessions_per_node`）；关闭/重置时取消挂起流。

---

## 3. 接口草案

```cpp
struct SessionPoolOptions {
  SessionOptions session;
  circuit::Options circuit;
  std::size_t max_nodes = 256;
  std::size_t max_total_sessions = 512;
  bool enable_circuit_breaker = true;
  std::shared_ptr<metrics::MetricSink> sink;
};

class NodeSessionPool {
 public:
  static Result<std::shared_ptr<NodeSessionPool>> Create(
      Loop* loop, std::shared_ptr<discovery::ResourceQueryClient> client,
      SessionPoolOptions options = {});
  /// 注册/更新节点（可由 ResourceQueryReply 批量导入）。
  Result<void> UpsertNode(NodeEndpoint node);
  void RemoveNode(const std::string& node_id);
  /// 执行一次任务（内部选会话/建连/重试/取消）；也可由 RequestAllocator 驱动。
  Task<Result<discovery::PieceReply>> Execute(const Assignment& assignment, CancelToken token = {});
  /// 采集节点健康/会话数/在途（只读快照）。
  Result<NodeHealth> Health(const std::string& node_id) const;
  /// 排空指定节点（不接新请求，等在途或超时）或全部节点。
  Task<void> Drain(const std::string& node_id, std::chrono::milliseconds grace = 5s);
  Task<void> Shutdown();
  void Close() noexcept;
};
```

```cpp
struct AllocatorOptions {
  std::size_t max_queue = 4096;
  std::size_t max_attempts = 3;
  std::size_t max_piece_batch = 256;
  std::chrono::milliseconds slow_rtt_threshold{800};
  std::uint32_t initial_window = 2;
  bool adaptive_window = true;
  bool hedged_requests = false;
  std::shared_ptr<NodeAllocationPolicy> policy;  ///< 默认 BalancedPolicy
};

struct AllocatorStats {
  std::uint64_t submitted = 0;
  std::uint64_t assigned = 0;
  std::uint64_t succeeded = 0;
  std::uint64_t failed = 0;
  std::uint64_t retried = 0;
  std::uint64_t deduplicated = 0;
  std::uint64_t cancelled = 0;
  std::uint64_t queue_rejected = 0;
};

class RequestAllocator {
 public:
  static Result<std::shared_ptr<RequestAllocator>> Create(
      Loop* loop, std::shared_ptr<NodeSessionPool> pool, AllocatorOptions options = {});
  /// 提交下载任务（拆分后的子任务由 allocator 内部管理）；返回结果任务。
  Task<Result<discovery::PieceReply>> Submit(PieceTask task, CancelToken token = {});
  /// 由节点查询结果更新候选（也可动态 add/remove）。
  Result<void> SetNodes(std::vector<NodeEndpoint> nodes);
  AllocatorStats Stats() const;
  Task<void> Shutdown();
  void Close() noexcept;
};
```

- 生命周期：`NodeSessionPool` 与 `RequestAllocator` 均为 loop 线程对象，内部状态用 pimpl；
  对外无裸指针；`UVPP_DEFER` 用于释放队列项/会话槽；
- 调度器不直接持有业务下载结果，只负责会话/分配/重试/健康统计；上层
  `pcdn::Scheduler` 可把 `Submit` 当作候选源执行器，也可继续使用现有调度器。

---

## 4. 动态策略细节

### 4.1 节点健康与评分

- 成功率 EWMA：`a=0.2`（或按样本数自适应），超时/连接失败/校验失败分别加权；
- RTT/吞吐 EWMA 按请求完成更新；连续失败/连续慢触发冷却：
  `backoff = min(backoff_max, initial * multiplier^failures)` 抖动 ±`jitter`；
- 熔断使用现有 `circuit::Breaker`（键 `(node_id, transport)`），半开只放一个探测请求，
  成功恢复、失败立即重新冷却；手动禁用节点与熔断状态互不覆盖；
- 默认评分：
  `score = weight * (0.5 + 0.5*success_ewma) / (1 + rtt_ms/p95_base)
           * (1 - min(0.9, inflight/window*0.8)) * block_affinity`
  仅在 `health.inflight < window` 且未熔断且不在退避期时返回有效分；
  参数可配置，测试固定输入断言排序；慢节点（`last_error=UV_ETIMEDOUT`）额外降权。

### 4.2 自适应并发窗口（AIMD）

| 事件 | 动作 |
| --- | --- |
| 请求成功，RTT ≤ 阈值且校验通过 | `window = min(max, window + 1/window)`；连续成功 2 次后再加，避免抖动 |
| 超时/连接错误/协议错误 | `window = max(1, window / 2)`；节点级连续失败触发熔断 |
| 成功但 RTT > 慢阈值 | 记 `consecutive_slow++`，连续 3 次减半窗口并降权，成功恢复递减 |
| 半开探测成功 | 恢复 `success_ewma` 前值，窗口从 1 开始加性增 |
| 节点移除/排空 | 取消在途（或等 grace），窗口/健康状态清理 |

- 测试可通过注入 `now_ms`/结果序列验证窗口增长与回退，无需真实等待；
- 指标：`download.node.window`、`download.node.inflight`、`download.node.score`、
  `download.session.count{state=...}`、`download.request.retries`、`download.request.slow`。

### 4.3 多任务/多租户公平与优先级

- 每租户维护独立队列配额/权重（可配置，默认无租户差异）；高优先级队列优先；
- 同一节点不预留给单租户超过 `max_inflight_per_node` 的配额；资源紧张时按租户轮转；
- 大文件不独占全部并发：按 `PieceTask` 粒度分配，配合 `max_piece_batch` 切片；
- 请求队列满：高优先级可抢占低优先级未开始任务（低优先级回队），否则返回 `UV_EAGAIN`。

---

## 5. 开发排期（v3.99–v4.02）

### v3.99 — 会话池基础（懒建连、复用、空闲回收、坏会话剔除）

- 实现 `NodeSessionPool`：节点注册/Upsert、会话状态机、single-flight 建连、
  按传输的会话复用（HTTP keep-alive 连接池 / WS / QUIC / TCP/KCP 适配）、空闲回收；
- 对接 `ResourceQueryClient` 的传输适配器（或会话工厂接口，可注入 mock 传输做单测）；
- 测试：同节点并发请求复用/建连上限、空闲回收、连接失败自动移除、退避重连、
  排空/Shutdown 取消在途、无泄漏；mock 传输时钟注入；
- **验收**：会话数不超过每节点/全局上限；坏会话一次失败后不再被分配。

### v4.00 — 请求分配器（过滤、拆分、评分、去重、重试）

- 实现 `NodeAllocationPolicy` 抽象 + `BalancedPolicy`/`LeastInflightPolicy`/
  `WeightedRoundRobinPolicy` 及 `RequestAllocator`：候选过滤、block 亲和、
  HTTP 连续 Range 拆分、piece 批量拆分、在途去重、队列与优先级；
- 测试：评分确定性（固定健康输入）、按 block 亲和选节点、无 block 节点不发 piece、
  去重合并与引用计数取消、重试换会话/节点、队列满 `UV_EAGAIN`、取消归还槽位；
- **验收**：同一套分配契约测试对 mock 策略/传输通过；无重复 piece 请求泄漏。

### v4.01 — 动态并发窗口（AIMD）、慢节点规避与熔断联动

- 实现 AIMD 窗口、慢节点阈值与降权、`circuit::Breaker` 联动、半开探测恢复、
  可选 hedged requests（默认 OFF）；租户公平/优先级抢占；
- 测试：成功增长/超时减半/连续慢降权/冷却后半开恢复；慢节点不再被优先分配；
  对冲开关关闭时无额外请求、开启时先完成后取消另一路；窗口指标快照；
- **验收**：模拟节点劣化时流量在若干请求内迁移；节点恢复后逐步回量；无请求悬挂。

### v4.02 — 与 PCDN/资源查询集成、示例、全矩阵与文档

- `pcdn::Scheduler` 可选接入 `RequestAllocator` 作为候选源执行器（默认保持原行为，开关控制）；
  `ResourceQueryReply -> UpsertNode` 适配与 `block_probe` 前置；
  与磁盘缓存租约协同（被 GC 标记删除的块不分配）；
- 示例：多节点（TCP + HTTP Range + WS）并行下载一个多块文件，演示会话池复用/失败切换/取消；
- 指标与日志：会话/窗口/重试/慢节点/去重/取消指标按 `transport`、`tag` 低基数分桶；
- CI：`UVPP_DOWNLOAD_SCHEDULER` ON/OFF、HTTP/KCP/QUIC 开关组合、动静态矩阵；
- **验收**：全矩阵绿；关闭调度器模块后无新增符号/依赖，原 `pcdn` 行为不变。

---

## 6. 编译开关与依赖

| 开关 | 默认 | 说明 |
| --- | --- | --- |
| `UVPP_DOWNLOAD_SCHEDULER` | ON | 会话池 + 请求分配器；零新增第三方依赖 |
| `UVPP_RESOURCE_QUERY` | ON | 依赖其客户端/传输适配接口；关闭时调度器仅支持注入会话工厂 |
| `UVPP_HTTP` / `UVPP_TLS` / `UVPP_KCP` / `UVPP_QUIC` | 现有默认 | 对应传输适配能力随原开关 |
| `UVPP_METRICS` | ON | 指标输出；OFF 时仅保留内部统计 |

- 默认不启用对冲请求与租户差异策略；
- 所有策略通过 `std::shared_ptr<...Policy>` 注入，未设置时用内置默认策略；
- 公共头不暴露第三方库类型。

---

## 7. 风险与回退

- **会话泄漏/槽位不归**：所有请求用 `UVPP_DEFER` 归还槽位、减少 inflight；取消路径强制测试；
  定时 sweep 与 Shutdown 双保险；
- **HTTP/1.1 并发误判**：每连接 1 在途，并发靠多连接；测试覆盖连接复用与上限；
- **评分抖动/热点**：EWMA + 最小冷却时间；权重和健康度平滑；测试断言无持续单点；
- **大量节点导致分配 O(N)**：节点数有上限、维护候选索引（按 block 映射节点），
  每次只对候选集评分；文档注明规模边界；
- **重试放大**：`max_attempts` + 退避 + 熔断 + 去重；校验失败不重试同节点；
- **回退**：`UVPP_DOWNLOAD_SCHEDULER=OFF` 不编译模块，现有 `pcdn::Scheduler` 与客户端逻辑不变。

---

## 8. 给 Agent 的一句话计划

> 在资源查询/分片协议之上实现按节点动态管理的会话池（懒建连、复用、空闲回收、坏会话剔除、
> 退避与熔断、优雅排空）和可插拔请求分配器（block 亲和过滤、HTTP 连续 Range/piece 批量拆分、
> 在途去重、优先级/租户公平、AIMD 并发窗口、慢节点降权与失败换源），默认策略可替换且全部
> 可编译关闭，并通过 mock 传输与真实多节点示例验证取消/失败/恢复路径。
