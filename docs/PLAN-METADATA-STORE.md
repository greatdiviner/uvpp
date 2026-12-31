# 元数据存储抽象与可选持久化插件规划

> 边界：**uvpp 不内置数据库**，核心只定义与存储引擎无关的元数据抽象接口；
> 持久化能力以**可选插件**提供：默认持久化实现使用 SQLite，敏感场景可选 SQLCipher；
> 另提供内存实现作为极简备选；所有存储实现均可通过编译开关裁剪。
>
> 状态：**已落地（v5.1.0）**。核心接口 `include/uvpp/core/store.h`（`uvpp::store::MetadataStore`
> 与 `OpenStore`），实现 `src/core/store.cc`、`src/core/store_memory.cc`、
> `src/core/store_sqlite.cc`（SQLite/SQLCipher 共享），测试 `tests/unit/core/test_store.cc`，
> CMake 选项 `UVPP_STORE` / `UVPP_PLUGIN_STORE_MEMORY` / `UVPP_PLUGIN_STORE_SQLITE` /
> `UVPP_PLUGIN_STORE_SQLCIPHER`。落地细节见文末 §实现记录。
>
> **v5.76.0 修订**：两个引擎改为随仓库 vendored 的官方 amalgamation
> （`third_party/sqlite3` 3.55.0 / `third_party/sqlcipher` 4.22.0），不再
> `find_package(SQLite3)`，也不再需要 `UVPP_SQLCIPHER_ROOT`；两者共用一套无异常
> C++ 封装 `uvpp::sql::Connection` / `uvpp::sql::Statement`（`src/core/detail/sql_backend.h`）。

---

## 1. 目标与边界

### 1.1 做什么

- 在 core 层定义 `store::MetadataStore` 抽象：命名空间 + 键 -> 不透明字节值的 CRUD、
  前缀枚举、批量原子写入、可选 TTL、健康检查；只依赖 `core`（错误码/`Result`/缓冲区类型）。
- 提供三种可编译开关控制的实现：
  1. **内存实现**（`MemoryStore`）：零第三方依赖，极简备选，用于测试、临时缓存或轻量构型；
  2. **SQLite 插件**（默认持久化实现）：持久化缓存元数据，支持 WAL、事务、模式版本迁移；
  3. **SQLCipher 插件**（敏感场景可选）：与 SQLite API 兼容的加密存储，密钥由业务注入。
- 业务（如 PCDN 分片缓存元数据、资源目录缓存、部署任务断点）只依赖抽象接口，
  不直接依赖 SQLite/SQLCipher 的头文件或类型。

### 1.2 不做什么

- **不内置数据库引擎**：默认构型不链接 SQLite/SQLCipher，不引入 sqlite3 源码头；
- **不提供 SQL/ORM 查询接口**：接口只暴露 KV/命名空间/前缀枚举/批量事务，不把表结构或 SQL
  泄漏给上层，换后端不需要改业务；
- **不存大块业务数据**：文件内容、分片块数据仍走 `block::Store`/文件系统；本接口只存**元数据**
  （索引、校验摘要、状态、租约、断点等），值有大小上限，超限返回 `UV_EMSGSIZE`；
- **不把密钥写进仓库/日志**：SQLCipher 密钥由调用方运行时提供，不在配置转储、日志或异常文本中
  输出；空密钥且后端为 SQLCipher 时拒绝打开；
- **不做跨进程同步/复制/集群一致性**：单机嵌入式存储；多节点同步由上层业务/信令层负责。

### 1.3 与现有组件的关系

- `config::SnapshotStore` 是运行时配置快照（内存、原子换指针），不是持久化元数据；
- `resource::Registry` 是运行时资源水位，不是持久化数据库；
- `block::Store` 的文件系统块存储保持现状；后续可把其元数据索引迁移为可选使用 `MetadataStore`，
  但文件布局与现有行为不变；
- `metrics::` 可统计存储调用次数、失败数、耗时、打开文件数，但存储核心不依赖 metrics。

---

## 2. 抽象接口设计（草案，v3.83 定稿）

```cpp
namespace uvpp::store {

enum class Backend : std::uint8_t { kAuto = 0, kMemory, kSqlite, kSqlCipher };

struct StoreOptions {
  Backend backend = Backend::kAuto;   ///< kAuto 选择编译进来的默认实现
  std::string path;                   ///< 文件路径（sqlite/sqlcipher 必填；memory 忽略）
  std::string encryption_key;         ///< SQLCipher 密钥；其余后端忽略；不落盘/不打印
  bool read_only = false;
  std::chrono::milliseconds busy_timeout{5000};
  std::uint64_t max_value_bytes = 1ull * 1024 * 1024;  ///< 单值上限
  std::uint64_t memory_limit_bytes = 0;                ///< memory 后端 0 = 不限
  bool create_if_missing = true;
};

struct Entry {
  std::string key;
  std::vector<std::byte> value;
  std::uint64_t version = 0;           ///< 单调版本，用于 CAS/增量同步
  std::int64_t expires_at_unix_ms = 0; ///< 0 = 永不过期
};

struct Mutation {
  enum class Op : std::uint8_t { kPut, kDelete, kCompareAndSwap };
  Op op = Op::kPut;
  std::string key;
  std::vector<std::byte> value;        ///< kPut/kCompareAndSwap
  std::uint64_t expected_version = 0;  ///< kCompareAndSwap
  std::int64_t expires_at_unix_ms = 0;
};

class MetadataStore {
 public:
  virtual ~MetadataStore() = default;
  MetadataStore(const MetadataStore&) = delete;
  MetadataStore& operator=(const MetadataStore&) = delete;

  virtual Backend backend() const noexcept = 0;
  virtual bool healthy() const noexcept = 0;

  /// 未命中返回 UV_ENOENT（不是空值）；值为不透明字节。
  virtual Result<Entry> Get(std::string_view ns, std::string_view key) = 0;
  /// 覆盖写，返回新 version。
  virtual Result<std::uint64_t> Put(std::string_view ns, std::string_view key,
                                    std::span<const std::byte> value,
                                    std::int64_t expires_at_unix_ms = 0) = 0;
  /// 返回是否实际删除了一条记录（未命中不报错）。
  virtual Result<bool> Delete(std::string_view ns, std::string_view key) = 0;
  /// 按 key 升序的前缀枚举；`limit == 0` 表示默认上限，由实现限制最大值。
  virtual Result<std::vector<Entry>> List(std::string_view ns, std::string_view prefix = {},
                                          std::size_t limit = 0) = 0;
  /// 同一 namespace 内原子批量提交；任一 CAS 冲突则整批不生效并返回 UV_EAGAIN/UV_ESTALE。
  virtual Result<void> Batch(std::string_view ns, const std::vector<Mutation>& mutations) = 0;
  /// 将内存/日志中的脏数据刷到持久介质；memory 后端为 no-op。
  virtual Result<void> Flush() = 0;
};

/// 工厂：按 Options::backend 或编译默认选择实现；请求未编译的后端返回 UV_ENOTSUP。
UVPP_API Result<std::shared_ptr<MetadataStore>> OpenStore(const StoreOptions& options);

}  // namespace uvpp::store
```

设计约定：

- **错误码/无异常**：全部返回 `Result<T>`，不使用 C++ 异常；错误码沿用 libuv/uvpp 约定，
  例如 `UV_ENOENT`、`UV_EINVAL`、`UV_EMSGSIZE`、`UV_EACCES`、`UV_EBUSY`、`UV_ENOTSUP`、
  `UV_ESTALE`（CAS 版本冲突）、`UV_ECORRUPT`（损坏文件）；
- **所有权**：`OpenStore` 返回 `shared_ptr<MetadataStore>`，析构落盘/释放；调用方可用
  `UVPP_DEFER(store->Flush())` 显式收尾，不返回裸指针；
- **线程模型**：接口本身线程安全（实现内部加锁/串行化）；SQLite 插件所有调用在同一把连接锁下
  执行，不允许在 loop 线程里做长事务；需要异步时业务用 `uvpp::Work`/专用线程包装，
  后续如需要可在 v3.86 提供薄异步适配器，不改变同步抽象；
- **值和大小**：`ns`/`key` 非空、长度上限由实现校验；`value` 超过 `max_value_bytes` 返回
  `UV_EMSGSIZE`；`expires_at_unix_ms > 0` 的记录过期后视为 `UV_ENOENT` 并在读/枚举时惰性清理；
- **版本**：每次 Put/Delete 令 key 的 version 递增；`CompareAndSwap` 用于多协程/多进程竞争，
  也可作为上层增量同步的版本依据。

---

## 3. 实现与编译开关

### 3.1 插件与开关

| 插件 | 开关 | 默认 | 外部依赖 | 说明 |
| --- | --- | --- | --- | --- |
| 抽象接口 | `UVPP_STORE` | ON | 无 | 仅头文件 + 工厂注册，不链接任何数据库 |
| 内存实现 | `UVPP_PLUGIN_STORE_MEMORY` | ON | 无 | 极简替代；可独立测试；关闭后无内存实现符号 |
| SQLite 插件 | `UVPP_PLUGIN_STORE_SQLITE` | OFF | SQLite3 | 默认持久化实现；开启时提供 `Backend::kSqlite` |
| SQLCipher 插件 | `UVPP_PLUGIN_STORE_SQLCIPHER` | OFF | SQLCipher | 敏感场景；提供 `Backend::kSqlCipher`；与 SQLite 插件互斥 |

规则：

- 旧有构建默认（全部存储插件 OFF 时）核心零数据库依赖；`OpenStore` 请求未编译实现返回 `UV_ENOTSUP`；
- `UVPP_PLUGIN_STORE_SQLITE` 与 `UVPP_PLUGIN_STORE_SQLCIPHER` **不能同时开启**：两者都导出
  同名 `sqlite3_*` C 符号，同时链接会产生 ODR/符号冲突；configure 阶段直接报错并提示二选一；
  共享内部实现源文件，仅替换链接库与 `UVPP_STORE_BACKEND_SQLCIPHER=1` 宏；
- `Backend::kAuto` 选择顺序：SQLCipher（仅当该插件开启）> SQLite（仅当开启）> Memory（仅当开启）；
  全部 OFF 时 `OpenStore` 返回 `UV_ENOTSUP`；
- CMake 采用 `docs/PLAN-PROJECT-LAYOUT.md` 的插件清单 `uvpp_add_plugin(...)`，
  旧开关（若有）不涉及此处；第三方依赖只在对应插件 ON 时查找；
- 与动静态链接矩阵兼容：SQLite/SQLCipher 遵循 `UVPP_LINK_DEPS_SHARED`；若使用静态 sqlite 链接进
  共享 uvpp，走既有 `--exclude-libs,ALL`/隐藏可见性规则，不向消费者暴露 `sqlite3_*` 符号。

### 3.2 MemoryStore（极简实现）

- `std::unordered_map<std::string, Entry>` 按 namespace 分桶；一把 `std::mutex`；
- 支持 `Get/Put/Delete/List/Batch`（整批在锁内完成校验后提交；CAS 失败整批回滚）；
- `memory_limit_bytes > 0` 时按最久未更新（或 LRU）淘汰；超限且单值超上限直接拒；
- `Flush` no-op，`healthy()` 恒 true；
- 用途：单元测试、无盘环境、轻量构建；**不承诺跨进程/崩溃恢复**。

### 3.3 SQLite 插件（默认持久化）

- 使用系统/包管理器/自带的 SQLite3（`find_package(SQLite3)` 或显式 `UVPP_SQLITE_ROOT`，
  与现有 `Findlibuv.cmake` 同风格的可选根目录；不使用 FetchContent 默认下载）；
- 打开参数：`PRAGMA journal_mode=WAL`（只读模式跳过）、`PRAGMA synchronous=NORMAL`、
  `PRAGMA busy_timeout=<options.busy_timeout>`、`PRAGMA foreign_keys=ON`；
- 模式（v1）：

```sql
CREATE TABLE IF NOT EXISTS uvpp_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS uvpp_kv (
  ns TEXT NOT NULL,
  key TEXT NOT NULL,
  value BLOB NOT NULL,
  version INTEGER NOT NULL,
  expires_at_ms INTEGER NOT NULL DEFAULT 0,
  updated_at_ms INTEGER NOT NULL,
  PRIMARY KEY (ns, key)
);
CREATE INDEX IF NOT EXISTS uvpp_kv_expires ON uvpp_kv(ns, expires_at_ms);
```

- 所有 SQL 使用预编译语句与绑定参数，绝不拼接 key/value；`ns`/`key` 为 TEXT、`value` 为 BLOB；
- `Batch` 用 `BEGIN IMMEDIATE ... COMMIT`，失败 `ROLLBACK`；只读打开拒绝写操作（`UV_EPERM`）；
- 文件权限默认 `0600`（POSIX；Windows 用默认 ACL），父目录不存在时由调用方创建或返回 `UV_ENOENT`；
- 损坏/非数据库文件：打开或首次查询返回 `UV_ECORRUPT`/`UV_ENOENT` 语义清晰，不崩溃、不自动删文件；
- 新增 `uvpp_meta.schema_version` 与迁移钩子；后续 schema 变更按版本顺序迁移，未知更高版本拒绝打开。

### 3.4 SQLCipher 插件（敏感场景）

- 与 SQLite 插件共享源码，仅链接 SQLCipher 库并调用 `PRAGMA key = ...`（通过绑定参数/受控设置，
  不在日志/错误文本中出现密钥）；
- 强制要求 `encryption_key` 非空；空密钥返回 `UV_EINVAL`，绝不静默退化为明文 SQLite；
- 首次创建数据库可自动设置密钥；打开已有数据库使用同一密钥；密钥错误时 SQLite 报 `SQLITE_NOTADB`
  映射为 `UV_EACCES`（不泄露“密钥错误/损坏”的细节差异给不可信调用方）；
- 可选轮换：`PRAGMA rekey` 的封装留到后续迭代，v3.85 只支持打开/读写/关闭；
- 敏感内存：密钥不出现在日志；临时 buffer 释放前做 best-effort 清零；
- CI/环境无 SQLCipher 时该插件按 `UV_ENOTSUP` 清晰报错，不让默认构型失败。

---

## 4. 与 PCDN/资源缓存的接入点

- 不立即替换现有 `block::Store` 的文件布局；v3.86 提供适配层：
  - `pcdn` 块的索引/校验摘要/状态（sealed/partial/lru 时间）可序列化为 `tlv::` 或自定义二进制
    value 写入 `MetadataStore` 的 `pcdn.blocks` namespace；
  - `resource::` 资源目录索引可写 `pcdn.resources`；
  - `deploy::TaskManager` 的任务断点/进度可写 `deploy.tasks`（按 task_id 作 key）；
- 业务可通过 `store::OpenStore` 获取接口并注入模块；模块不直接 include SQLite/SQLCipher；
- 迁移策略：先新增持久化路径（默认仍可用原文件系统/内存路径），通过配置启用 SQLite 元数据；
  旧数据可按 namespace 导入；保留全量禁用开关。

---

## 5. 开发排期（v3.83–v3.86）

### v3.83 — 抽象接口 + Memory 实现

- 新增 `include/uvpp/core/store.h`（抽象接口、Options、Backend、工厂声明）、
  `src/core/store.cc`（工厂注册/默认选择）；
- 新增 `src/plugins/store/memory/memory_store.cc`（`UVPP_PLUGIN_STORE_MEMORY`）；
- CMake：`UVPP_STORE`、`UVPP_PLUGIN_STORE_MEMORY` 开关与插件清单；默认 ON 零依赖；
- 测试：CRUD、未命中 `UV_ENOENT`、前缀枚举顺序与 limit、过期惰性清理、version 递增、
  Batch 原子回滚与 CAS 冲突、大小上限、并发读写、关闭内存插件后 `OpenStore` 返回 `UV_ENOTSUP`。
- **验收**：默认构型测试全绿、无 SQLite 链接；内存插件 ON/OFF 均可编译。

### v3.84 — SQLite 持久化插件

- 新增 `src/plugins/store/sqlite/sqlite_store.cc` + 插件清单；`UVPP_PLUGIN_STORE_SQLITE`（默认 OFF，
  开启后为默认持久化后端）；
- 实现打开/关闭、schema 创建与 schema_version、WAL/busy_timeout、CRUD、前缀查询、Batch 事务、
  CAS、过期、只读模式、错误码映射（含损坏文件）；
- 测试：跨重开持久化、WAL 并发读、事务失败回滚、CAS 冲突、只读拒绝写、损坏文件、路径不存在、
  schema 版本不兼容、超限值；CI 安装 sqlite3 后运行。
- **验收**：开启插件时测试全绿；链接检查确认 `sqlite3_*` 不进入 uvpp 导出符号；
  关闭插件时无 SQLite 依赖查找。

### v3.85 — SQLCipher 敏感场景插件

- 共享 SQLite 实现的加密分支（`UVPP_PLUGIN_STORE_SQLCIPHER`），与 SQLite 插件互斥并在 configure
  明确报错；`PRAGMA key` 绑定/受控设置，错误码映射；
- 测试：正确密钥打开/读写/重开；错误密钥返回 `UV_EACCES`；空密钥拒绝；明文 SQLite 文件被
  SQLCipher 打开时拒绝（不崩溃）；日志/错误文本不包含密钥（用可捕获 sink 断言）；
- CI：有 SQLCipher 时运行测试，无时跳过并记录；默认构型仍不依赖。
- **验收**：SQLCipher 开启构型测试通过；与 SQLite 同时开启被明确拒绝；关闭时无符号/无依赖。

### v3.86 — 元数据接入与全矩阵收口

- 为 `block::Store`/`resource::`/`deploy::TaskManager` 提供可选元数据持久化适配（不改默认文件布局）；
- 指标：`store.ops`/`store.bytes`/`store.errors`（可选，受 `UVPP_METRICS` 控制）；
- README/CHANGELOG/THIRD_PARTY_NOTICES（SQLite/SQLCipher 声明与许可）更新；
- CI 矩阵：存储插件全 OFF、仅 Memory、SQLite、SQLCipher、动静态四组合；
  package-consumer 验证无 SQLite 依赖时仍可安装使用。
- **验收**：全矩阵绿；关闭所有存储插件时二进制体积/依赖无回归；开启 SQLite 时默认持久化可用。

---

## 6. 验证清单

| 项目 | 检查内容 | 阻断 CI |
| --- | --- | --- |
| 抽象隔离 | `core/store.h` 不含 sqlite3/SQLCipher 头；业务模块不直接 include 数据库头 | 是 |
| 编译裁剪 | 4 种组合：全 OFF / 仅 Memory / Memory+SQLite / Memory+SQLCipher | 是 |
| 互斥检查 | SQLite 与 SQLCipher 同时 ON 必须 configure 失败并给出明确提示 | 是 |
| 行为一致 | 同一套接口契约测试在 Memory/SQLite/SQLCipher 上复用（后端参数化） | 是 |
| 持久化 | SQLite/SQLCipher 重开进程/连接后数据仍在；WAL/事务回滚正确 | 是 |
| 安全 | 错误密钥拒绝、空密钥拒绝、日志不泄密钥、文件权限 0600（POSIX） | 是 |
| 依赖隔离 | 关闭插件时无 sqlite 查找；共享库不导出 sqlite3_* 符号 | 是 |
| 兼容 | 默认构型零新依赖；`UVPP_LINK_DEPS_SHARED` 四组合与 package-consumer 通过 | 是 |

---

## 7. 风险与回退

- **风险 1：把 SQLite 带进默认构型** -> 插件默认 OFF；核心仅声明接口；CI 检查默认构建无 sqlite3
  链接与头文件依赖；需要持久化时业务显式开启。
- **风险 2：SQLite/SQLCipher 同符号冲突** -> configure 互斥校验；共享源码但不同插件目标；
  导出隐藏规则复用 `UVPP_LINK_DEPS_SHARED` 的隐藏符号方案。
- **风险 3：同步 SQLite 阻塞 loop** -> 文档与接口注释明确同步语义；提供给 `uvpp::Work` 包装的
  示例；长事务由业务放到专用线程。
- **风险 4：密钥泄漏** -> 密钥只在内存、不进日志/异常文本/配置快照；错误码只返回通用 `UV_EACCES`；
  支持安全擦除的缓冲尽量清零。
- **风险 5：迁移破坏已有块存储** -> v3.86 只提供可选适配，不替换默认文件布局；保留全量开关和
  回退路径。

---

## 8. 给 Agent 的一句话计划

> uvpp 不内置数据库：先在 core 定义 `store::MetadataStore` 纯抽象（KV/命名空间/前缀枚举/
> 原子批量/版本 CAS/TTL），默认提供零依赖内存实现，另提供可编译开关控制的 SQLite 持久化插件
> 与 SQLCipher 敏感场景插件（二者互斥、密钥不落日志），并让 PCDN/资源/任务模块通过抽象接口
> 可选接入，所有实现均可裁剪且默认构建不引入任何数据库依赖。


---

## 实现记录（v5.1.0）

- **接口与错误码**：`include/uvpp/core/store.h` 保持后端无关，不包含 sqlite3 头；实际错误码为
  `UV_ENOENT`（未命中/过期）、`UV_EINVAL`（参数/选项非法）、`UV_EMSGSIZE`（值或配额超限）、
  `UV_EAGAIN`（CAS 冲突/批量回滚）、`UV_EPERM`（只读写）、`UV_EPROTO`（SQLite 损坏/格式不可识别）、
  `UV_EACCES`（SQLCipher 认证失败）、`UV_ENOTSUP`（后端未编译）。
- **后端选择**：`Backend::kAuto` 按 SQLCipher > SQLite > Memory 的顺序选择已编译插件；
  SQLite 与 SQLCipher 插件互斥（同时 ON 在 configure 阶段 `FATAL_ERROR`）。
  `UVPP_STORE=OFF` 会强制所有插件 OFF，全部 `OpenStore()` 返回 `UV_ENOTSUP`。
- **Memory 实现**：`std::map` + 互斥锁、TTL 惰性清理、单调版本、Batch 整状态快照回滚、
  `memory_limit_bytes` 按最近更新淘汰、`read_only` 写返回 `UV_EPERM`。
- **SQLite/SQLCipher 实现**：共享 `src/core/store_sqlite.cc`，`src/core/detail/store_internal.h`
  提供校验/时间辅助；打开时设置 WAL、`synchronous`、`busy_timeout`，schema 为
  `uvpp_meta(schema_version=1)` 与 `uvpp_kv(ns,key,value,version,expires_at)`；批量写入
  `BEGIN IMMEDIATE` 事务，冲突整批 `ROLLBACK`；前缀查询走范围扫描 + 重试；文件权限 0600。
  SQLCipher 分支仅增加 `PRAGMA key`（转义并清理临时 SQL 串）与认证错误映射，密钥不落日志。
- **测试**：`tests/unit/core/test_store.cc` 覆盖 Memory 契约/配额/并发/只读/后端可用性；
  `UVPP_HAS_PLUGIN_STORE_SQLITE` 构型额外覆盖持久化重开、只读、`kAuto`、缺失/损坏文件与空 schema；
  `UVPP_HAS_PLUGIN_STORE_SQLCIPHER` 分支覆盖密钥往返与错误密钥（本机无 SQLCipher 库，未实编）。

## 实现记录补充（v5.76.0：vendored amalgamation + 统一 C++ 封装）

- 上游 `sqlite/sqlite` 与 `sqlcipher/sqlcipher` 都没有可 `add_subdirectory` 的 CMake 构建，
  也不在仓库里提交 amalgamation，因此不走 submodule，改为把官方单文件 amalgamation 随仓库
  vendored（各自的 `README.md` 记录 tag、commit、生成命令与 SHA-256）。
- CMake：`UVPP_PLUGIN_STORE_SQLITE` 编译 `third_party/sqlite3/sqlite3.c`；
  `UVPP_PLUGIN_STORE_SQLCIPHER` 编译 `third_party/sqlcipher/sqlite3.c`，并定义
  `SQLITE_HAS_CODEC=1`、`SQLITE_TEMP_STORE=2`、`SQLITE_EXTRA_INIT=sqlcipher_extra_init`、
  `SQLITE_EXTRA_SHUTDOWN=sqlcipher_extra_shutdown`，链接 `OpenSSL::Crypto`。二者仍互斥。
- 统一封装 `uvpp::sql`（`src/core/detail/sql_backend.h`、`src/core/sql_backend.cc`）：
  RAII、move-only、`-fno-exceptions` 可编译；`Connection` 提供
  `Open/Close/BusyTimeout/Exec/Changes/WalCheckpoint`，`Statement` 提供
  `Prepare/Bind*/Step/Column*/Reset/ClearBindings`；`MapError` / `IsFatal` 负责返回码到
  uv 错误码的映射（SQLCipher 构建才把 `SQLITE_NOTADB` 映射为 `UV_EACCES`）。
  `store_sqlite.cc` 与 `pcdn/block.cc` 均不再直接调用 `sqlite3_*`。
- 验证：SQLite 树 `./uvpp_tests store`、PCDN 块缓存用例通过；SQLCipher 树用探针实测
  加密写入 / 正确密钥重开读取成功、错误密钥返回 `UV_EACCES`（-13）。
