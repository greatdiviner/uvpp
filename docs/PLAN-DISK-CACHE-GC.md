# 基于元数据的磁盘缓存清理规划

> 目标：在磁盘允许使用空间受限的场景（PCDN 分片缓存、资源块缓存、离线同步缓存）下，
> 基于 `MetadataStore` 中的缓存元数据做**可控、可恢复、低干扰**的空间回收：
> 按水位线清理冷数据、保护正在读写的分片，支持租户/目录配额与紧急清理。
>
> 边界：uvpp 不直接扫描并删除业务目录；只清理**登记在元数据中且位于受管根目录内**的缓存对象。
> 不修改未登记的用户文件，不跟随符号链接，不在业务 IO 线程做同步删除。
>
> 状态：规划中（未实施）。排期 **v3.92–v3.94**，依赖元数据存储（v3.83–v3.86）与
> 依赖抽象（v3.87–v3.91）；目录遵循 `docs/PLAN-PROJECT-LAYOUT.md`。

---

## 1. 目标场景与约束

- **允许使用空间受限**：缓存目录有配额（如最大 10 GB）或所在分区剩余空间不足
  （`min_free_bytes`）；两者同时生效时取更严格者。
- **不允许误删**：只清理受管根目录内、元数据状态为可回收的块/文件；正在被读取、
  正在下载/校验、被 pin 住或处于租约内的对象绝不删除。
- **低干扰**：清理是低优先级后台任务，按字节预算分片执行；避免一次性 unlink 大量文件
  打满 IO 或卡住事件循环。
- **崩溃可恢复**：先写元数据状态（`deleting`/墓碑），再删文件，最后删元数据；
  重启后可识别“删了一半”的对象并继续或修正。
- **跨平台**：Linux/macOS/Android 可直接 `unlink` 打开中的文件；Windows 使用
  “先改名到墓碑路径 + 关闭句柄后删除”策略，避免共享冲突。

---

## 2. 元数据模型（复用 `MetadataStore`）

命名空间 `cache.blocks`（或 `cache.objects`）：

| 字段 | 说明 |
| --- | --- |
| `object_id` | 资源/块/分片稳定标识（字符串 key） |
| `path` | 相对受管根目录的路径；禁止 `..`/绝对路径/符号链接 |
| `disk_bytes` | 实际占用字节数（含对齐开销） |
| `file_id` / `block_id` | 所属资源与块索引（PCDN 语义） |
| `tenant` | 租户/配额组 |
| `state` | `writing` / `sealed` / `pinned` / `deleting` / `tombstone` |
| `refcount` | 活跃读者数（租约计数） |
| `pinned_until_ms` | 可选业务 pin 过期时间（0 = 不 pin） |
| `last_access_ms` | 最近访问时间（读取/命中更新） |
| `heat` | 热度分（复用 `heat::Counter` 持久化快照） |
| `created_at_ms` / `size_hint` | 创建时间与预估大小 |

配套元数据：
- `cache.usage`：按 tenant/global 的 `used_bytes`、`reserved_bytes` 聚合（定期校准，
  以元数据扫描结果为准）；
- `cache.settings`：水位线、配额、保留空间、GC 运行参数（也可由配置注入）。

**状态机**：

```text
writing --seal--> sealed --pin/lease--> pinned --unpin/release--> sealed
sealed/pinned --CAS(refcount==0 && !pin)--> deleting --unlink--> tombstone --确认--> (删除元数据)
```

---

## 3. 清理策略与水位线

### 3.1 水位线（全部可按字节或比例配置）

| 参数 | 含义 | 默认建议 |
| --- | --- | --- |
| `quota_bytes` | 缓存目录允许最大占用 | 0 = 不设配额 |
| `min_free_bytes` | 所在分区最低剩余空间 | 0 = 不检查 |
| `high_watermark` | 达到后开始后台清理（如 85%） | 85% |
| `low_watermark` | 清理到该水位以下停止（如 70%） | 70% |
| `emergency_watermark` | 紧急阈值（如 95%）：暂停新缓存写入并加速清理 | 95% |
| `reserve_bytes` | 永不为缓存占用的预留空间 | 0 |
| `batch_bytes` | 单轮最多删除字节数（限速） | 64 MiB |
| `tick_interval` | 后台检查周期 | 5s |

- 触发条件取最大值：`used_bytes > quota * high`，或 `free_bytes < min_free_bytes + reserve`，
  或达到 `emergency`；清理到 low 水位与 min_free 之间的安全区后停止（滞回避免抖动）。
- 计算 `used_bytes` 优先用文件系统实际统计（`DiskSpaceProbe`），与元数据聚合值偏差超过
  阈值时触发校准扫描；校准不删除任何文件。

### 3.2 候选过滤（硬条件，缺一不可）

1. `state == sealed` 且 `refcount == 0`；
2. 未 pin（`pinned_until_ms <= now` 或为 0）；
3. 不在写/校验/下载队列中（`inflight == 0`）；
4. `path` 位于规范化的受管根目录内，解析后不得逃逸根目录，不跟随符号链接；
5. 不属于保留集合（最近的必需块、用户标记保留、租户保留配额）。

### 3.3 淘汰评分（可插拔 `EvictionPolicy`）

```cpp
struct CacheCandidate {
  std::string object_id;
  std::string path;
  std::uint64_t disk_bytes = 0;
  std::int64_t last_access_ms = 0;
  double heat = 0.0;
  std::string tenant;
};

class EvictionPolicy {
 public:
  virtual ~EvictionPolicy() = default;
  /// 返回分数，越小越先淘汰。
  virtual double Score(const CacheCandidate& candidate, std::int64_t now_ms) const = 0;
};
```

内置策略：
- `LruPolicy`：按 `last_access_ms` 最旧优先（兜底、可预测）；
- `HeatLfuPolicy`（默认）：热度低 + 久未访问优先，按大小归一化（避免大冷块长期占坑）；
- 可扩展 `GdsfPolicy`（成本/收益/大小）或租户公平策略；策略只打分，不执行删除。

同分排序：`last_access_ms` 更旧优先 → `disk_bytes` 更大优先 → `object_id` 字典序（确定性测试）。

### 3.4 删除流程（单对象原子性）

1. 元数据 `CAS: sealed(refcount=0, !pin) -> deleting`；失败则跳过（有活跃读者/竞争）；
2. 平台删除：
   - POSIX：`unlink(path)`；若返回 `ENOENT` 视为已删除；
   - Windows：`MoveFileEx(path, tombstone_path)` 改名，再尝试删除；句柄未释放时留待下次；
3. 元数据更新为 `tombstone`（或直接删除条目并记 `freed_bytes`）；
4. 失败分类：瞬时错误（`EBUSY`/`EACCES` 共享冲突）保留 tombstone 重试；永久错误记录并告警，
   不无限重试；`ENOSPC` 等不阻塞元数据落盘；
5. 本轮累计删除达到 `batch_bytes` 后让出，下轮继续。

### 3.5 读取侧租约（避免竞态删除）

- 读取者通过 `DiskCacheLease` 先 `CAS: sealed -> 维护 refcount+1`（或独立 lease 记录），
  再打开文件；析构时 `defer` 释放 refcount。
- 清理器只对 `refcount == 0` 的对象做 `sealed -> deleting` CAS；打开文件与删除之间由 CAS
  串行化。POSIX 上即使 unlink 时仍有句柄，读端仍可安全读完；Windows 由墓碑改名避免共享冲突。
- Lease 超时（进程崩溃遗留 refcount）由后台租约回收扫描清理（`lease_expires_at_ms`），
  回收前保守等待至少一个 `lease_grace`。

### 3.6 崩溃恢复与孤儿清理

- 启动/定期扫描：`deleting` 且文件仍存在 → 重试删除；`tombstone` 且墓碑存在 → 重试删除；
  `writing` 超过 `stale_write_grace` 且无 inflight → 回滚删除半成品并释放元数据；
- 孤儿文件（受管根目录内、不在元数据中）：**不立即删除**；仅在确认位于专用 `objects/`
  子目录、超过 `orphan_grace` 且大小/命名符合缓存布局时移入隔离区或按策略删除，默认关闭；
- 所有扫描只读元数据/目录，不阻塞 IO 线程，分页执行（每次最多 N 个 key）。

---

## 4. 接口设计（草案）

```cpp
namespace uvpp::cache {

struct SpaceInfo {
  std::uint64_t capacity_bytes = 0;
  std::uint64_t free_bytes = 0;
  std::uint64_t used_bytes = 0;
};

class DiskSpaceProbe {
 public:
  virtual ~DiskSpaceProbe() = default;
  virtual Result<SpaceInfo> Stat(const std::string& path) = 0;
};

struct CleanerOptions {
  std::string root;                 ///< 受管缓存根目录（规范化绝对路径）
  std::uint64_t quota_bytes = 0;
  std::uint64_t min_free_bytes = 0;
  std::uint64_t reserve_bytes = 0;
  double high_watermark = 0.85;
  double low_watermark = 0.70;
  double emergency_watermark = 0.95;
  std::uint64_t batch_bytes = 64ull * 1024 * 1024;
  std::chrono::milliseconds tick{5000};
  std::chrono::milliseconds lease_grace{30000};
  std::chrono::milliseconds orphan_grace{300000};
  std::shared_ptr<EvictionPolicy> policy;  ///< default HeatLfuPolicy
  std::shared_ptr<DiskSpaceProbe> probe;   ///< default filesystem probe
};

enum class CleanTrigger : std::uint8_t { kTimer, kHighWatermark, kEmergency, kManual };

struct CleanReport {
  CleanTrigger trigger = CleanTrigger::kTimer;
  std::uint64_t scanned = 0;
  std::uint64_t candidates = 0;
  std::uint64_t deleted = 0;
  std::uint64_t bytes_freed = 0;
  std::uint64_t skipped_busy = 0;
  std::uint64_t failed = 0;
  bool emergency = false;
};

class DiskCacheCleaner {
 public:
  static Result<std::shared_ptr<DiskCacheCleaner>> Create(
      Loop* loop, std::shared_ptr<store::MetadataStore> store, CleanerOptions options);
  /// 执行一轮受限清理（不阻塞 loop：IO 放到 Work/专用线程）。
  Task<Result<CleanReport>> RunOnce(CleanTrigger trigger = CleanTrigger::kManual,
                                    CancelToken token = {});
  void Start();   ///< 启动周期检查；低优先级定时器
  void Stop();    ///< 取消在途清理（defer 释放 lease/锁）
  bool emergency() const noexcept;  ///< 紧急水位状态，供写入路径拒绝新缓存
  std::uint64_t used_bytes() const noexcept;
};

/// 读取侧租约（RAII，析构释放元数据 refcount）。
class DiskCacheLease {
 public:
  static Result<DiskCacheLease> Acquire(std::shared_ptr<store::MetadataStore> store,
                                        std::string_view object_id);
  ~DiskCacheLease();
  DiskCacheLease(DiskCacheLease&&) noexcept;
  DiskCacheLease& operator=(DiskCacheLease&&) noexcept;
  const std::string& path() const noexcept;
};

}  // namespace uvpp::cache
```

- 依赖注入 `MetadataStore` / `EvictionPolicy` / `DiskSpaceProbe`，不绑定 SQLite 或 PCDN；
- 文件删除 IO 通过 `uvpp::Work` 或专用 worker 执行，loop 只做状态更新与定时调度；
- 与现有 `block::Store`（磁盘块）、`piece::Cache`（内存分片缓存）、`pcdn::Scheduler` 的关系：
  - `block::Store` 负责写入并登记元数据（`state=sealed`、`disk_bytes`、`last_access_ms`）；
  - 读取命中更新 `last_access_ms`/`heat`（批量延迟写回，避免每读一次写库）；
  - `DiskCacheCleaner` 只通过元数据接口与 `block::Store` 协调删除，不直接改块内容；
  - v3.94 提供 `block::Store` 的可选元数据登记/清理适配，不改变默认文件布局与关闭开关行为。

---

## 5. 开发排期（v3.92–v3.94）

### v3.92 — 缓存元数据 schema、租约与候选枚举

- 定义缓存对象元数据 value 编解码（TLV/固定字段 + 版本号），基于 `MetadataStore` 的
  namespace/key 前缀枚举；实现状态机 CAS（`sealed -> deleting`、refcount 增减）；
- 实现 `DiskCacheLease`（RAII + `defer` 释放）与租约超时回收扫描；
- 测试：CAS 竞争（并发租约与删除只能一方成功）、pin/租约阻止删除、状态机非法迁移拒绝、
  元数据编解码与版本兼容、分页枚举上限。
- **验收**：MemoryStore 与 SQLite 插件上同一套契约测试通过；无活跃租约时才能进入 deleting。

### v3.93 — 清理引擎、水位线、策略与跨平台删除

- 实现 `DiskSpaceProbe`（`uv_fs_statfs` / 平台适配）、`EvictionPolicy` 内置 LRU/HeatLfu、
  `DiskCacheCleaner::RunOnce` 与周期 `Start/Stop`、滞回水位、紧急阈值与 `batch_bytes` 限速；
- 跨平台删除：POSIX `unlink`；Windows 墓碑改名 + 重试；路径规范化/越界与符号链接拒绝；
- 测试：水位滞回（高触发低停止）、紧急模式、同分确定性排序、删除限速、busy 对象跳过、
  symlink/越界路径拒绝、模拟磁盘满/statfs 错误、取消清理时 lease/锁释放、Windows 分支编译。
- **验收**：模拟配额下仅删除 `sealed && refcount==0` 的受管对象；报告字节数与元数据一致；
  取消后无遗留 deleting 状态。

### v3.94 — 与块缓存/PCDN 接入、恢复与可观测性

- `block::Store` 可选登记元数据（sealed/disk_bytes/last_access/heat），读取更新访问时间；
  `pcdn::Scheduler` 在紧急水位下暂停接收新分片；提供开关回退到原纯文件系统行为；
- 启动恢复：deleting/tombstone 重试、过期 writing 回滚、孤儿文件隔离（默认关闭）；
- 指标：`cache.used_bytes`、`cache.free_bytes`、`cache.evicted_bytes`、`cache.evicted_objects`、
  `cache.skipped_busy`、`cache.gc_duration`、`cache.emergency`；按 tenant 低基数标签；
- 测试：真实文件系统临时目录上的清理/重开恢复/崩溃模拟（手工构造 deleting 与墓碑）、
  多租户配额与只读目录错误、取消/关闭顺序；CI 增加该模块独立 ON/OFF 构型。
- **验收**：配额受限目录自动回收到低水位；活跃读取不被破坏；关闭 `UVPP_DISK_CACHE_GC`
  后无新增符号/依赖且原 `block::Store` 测试全绿。

---

## 6. 编译开关与边界

| 开关 | 默认 | 说明 |
| --- | --- | --- |
| `UVPP_DISK_CACHE_GC` | OFF | 清理引擎与租约；依赖 `UVPP_STORE` + 任一存储插件，开启后编译 |
| `UVPP_PLUGIN_STORE_MEMORY` | ON | 测试/内存模式可配合清理器做无盘验证 |
| `UVPP_PLUGIN_STORE_SQLITE` / `SQLCIPHER` | OFF | 持久化元数据后端，按需开启 |

- 不内置文件系统配额管理/内核级 quota 操作；只管理 uvpp 受管目录内的缓存文件；
- 不删除未登记文件（孤儿清理默认关闭且需显式 `objects/` 布局确认）；
- 不做跨进程分布式协调；多进程共享缓存目录需上层加锁或划分独立子目录；
- 所有删除路径可编译关闭；关闭后 `block::Store`/PCDN 行为与当前版本一致。

---

## 7. 风险与回退

- **误删活跃分片**：严格 CAS + lease；POSIX 打开文件后 unlink 不影响读，Windows 用墓碑改名；
  测试覆盖“租约持有中触发紧急清理”。
- **元数据与磁盘不一致**：水位判断以 `DiskSpaceProbe` 实际值为准，偏差超阈值触发校准扫描；
  清理后按实际 unlink 成功字节统计，不虚报。
- **事件循环抖动**：所有 stat/unlink/大扫描放到 worker 或分页执行，loop 只做轻量状态机；
  `batch_bytes` 与 `tick` 限速。
- **崩溃残留**：先元数据后删除 + tombstone；启动恢复扫描处理 deleting/tombstone；不自动
  删除不确定的孤儿文件。
- **回退**：`UVPP_DISK_CACHE_GC=OFF` 即回到原纯文件系统缓存行为；不修改默认布局。

---

## 8. 给 Agent 的一句话计划

> 基于 `MetadataStore` 记录受管缓存对象的大小、访问时间、热度、租约与状态；
> 在配额/剩余空间水位触发下，只对 `sealed && refcount==0 && 未 pin` 的对象做 CAS 标记
> `deleting` 后跨平台安全删除，按可插拔评分策略和字节预算分批执行，支持崩溃恢复、
> 租约保护和紧急水位；引擎通过开关可关闭，不碰未登记文件。
