# uvpp PostgreSQL 客户端（libpq 异步封装）落地计划

来源：《uvpp PostgreSQL 客户端（libpq 异步封装）实现方案与任务书》v1.0（<https://feishu.doubao.com/docx/EFVLd9puxopprVxBNiycn3tTnEb>，抓取时 revision 6；2026-12-26 复查为 revision 8，变更见 §8）。
定位：PCDN 权威目录（`pcdn::resource::PgCatalog`，P3 已交付）**真正连库**的那一层，也是后续运维/账本类持久化的统一入口；与《Redis 客户端》共享同一套骨架约定（`-DUVPP_*=ON` 可选插件、`Result` 错误码、独占连接 + 池、超时即废弃、`T` 编号任务粒度）。
本文只记录：归属裁决、与仓库现状的差异、批次排期、不可协商项、风险与验收口径；协议细节、接口签名、用例编号一律以任务书为准，不在此复述。

---

## 1. 归属与边界（已裁决）

| 项 | 结论 |
| --- | --- |
| 位置 | `include/uvpp/store/postgres/`（7 个头：`pg_result.h`、`pg_param.h`、`pg_error.h`、`pg_connection.h`、`pg_pool.h`、`pg_client.h`、`pg_timeout.h`）+ `src/store/postgres/`（5 个实现：`pg_connection.cc`、`pg_pool.cc`、`pg_client.cc`、`pg_result.cc`、`pg_error.cc`）+ `tests/unit/store/test_pg_*.cc`（6 个测试）+ `docs/sql/0001_pcdn_catalog.sql` |
| 构建 | `option(UVPP_POSTGRES ... OFF)`；ON 时 `find_package(PostgreSQL 14 REQUIRED)` + `target_link_libraries(uvpp PRIVATE PostgreSQL::PostgreSQL)` + `target_compile_definitions(uvpp PUBLIC UVPP_HAS_POSTGRES=1)`；**默认不编译** |
| 依赖 | libpq 是唯一新增外部依赖，且只在 ON 时存在；不引 `libpqxx`、不引第二个 TLS 栈（`sslmode` 由 libpq 内部 in-band 协商，**不得**再包 `TlsStream`） |
| 零符号 | `UVPP_POSTGRES=OFF` 时产物无 `uvpp::store::postgres` 符号、无 `PQ*` 未定义符号、链接线无 `-lpq`；**公共头不 include `libpq-fe.h`**（只在 `.cc` 里 include） |
| 骨架共用 | `include/uvpp/store/`、`include/uvpp/store.h`、`tests/unit/store/` 与 Redis 客户端（`PLAN-REDIS`）共用：先落地的批次建目录与空壳伞头，后落地的一方直接复用，不建第二套 |
| 适配层归属 | P3 的 `pcdn::resource::PgCatalog` 只依赖 `PgCommandPort`（单语句、文本参数、无事务、无 `CancelToken`，见 `catalog.h:240-290`）；把 `PgCommandPort` 接到 `store::postgres::Pool` 的适配器 `PgPoolPort` 放 **`pcdn/resource/`**（`include/uvpp/pcdn/resource/pg_port.h`，`#if defined(UVPP_HAS_POSTGRES)`），不放 `store` 层——`store` 不得反向依赖 `pcdn` |
| 层登记 | `check_layers.py` 的 `store` 模块与 `pcdn → store` 依赖已由 `PLAN-REDIS` R1（v5.6.5）登记；`include/uvpp/store.h` 空壳伞头已存在，PG1 直接复用，不并进 `uvpp/uvpp.h` |
| 不放进 | `core`（不是基础类型）、`core/store.h` 的 `MetadataStore`（KV 抽象是另一件事，两者并列）、`pcdn::`（libpq 不出现在 PCDN 领域模型里） |
| 本机前提（已复验） | Ubuntu 22.04 + `pg_config` PostgreSQL **14.25** + `/usr/include/postgresql/libpq-fe.h` + `/usr/lib/x86_64-linux-gnu/libpq.so`（`g++ -I/usr/include/postgresql … -lpq` 链接通过）；**没有 postgres 服务端** → 集成用例（`PGTEST_DSN` 门控）本地自动跳过，CI 需 `postgres:16` 服务容器 |

---

## 2. 与当前仓库的差异与裁决

| # | 项 | 现状 | 裁决 |
| --- | --- | --- | --- |
| 1 | 基线版本 | 任务书按 v5.6.1 写、称「P3 未开始」；实况 **v5.6.4**，P3–P5 已交付 | 以仓库为准。`catalog.h` 已有 `ResourceCatalog` / `MemoryCatalog` / `PgCatalog` / `PgCommandPort` / `PgResult` / `PgSchemaSql()` / `PgEncodeBytea` / `PgDecodeBytea` / `PgDecodeDigest`，`catalog.cc` 已按「文本参数 + `$1::bytea`」实现全部 15 个目录方法。**T8 不再新建 `postgres::Catalog`**，改为交付 `PgPoolPort` 适配器 + 契约测试；`PgCatalog` 的 SQL 与映射不动 |
| 2 | 事务形态 | 任务书 §17.1 要 `RecordVote` 的「投票 + 任务状态 + 副本」在一个事务里；P3 的 `PgCommandPort::Query` 是单语句、无事务、无 `CancelToken` | **不改 P3 端口**。`PgCatalog` 现有实现靠单语句 `INSERT … ON CONFLICT DO NOTHING`（`VoteInsert.inserted`）+ 幂等 UPSERT 保证语义；`PgPoolPort` 每条语句走池的 `Lease`。需要跨语句原子性的调用方直接用 `store::postgres::Transaction`，不经 `PgCatalog`。事务型目录列进 §6「不做」 |
| 3 | `PgSchemaSql()` 已存在 | 任务书 §17.4/§24 要 `docs/sql/0001_pcdn_catalog.sql` | **`PgSchemaSql()` 是唯一来源**：SQL 文件由它原样导出并加一条一致性测试（读文件与 `PgSchemaSql()` 逐字节比对），两处不许手改两份 |
| 4 | 返回类型不自洽 | 任务书 §9 `Execute` 声明 `Task<Result<ResultSet>>`，函数体却 `co_return ResultSet{std::move(sets)}`（多个 `PGresult`） | `Execute` 返回 `Task<Result<QueryResult>>`，`QueryResult{std::vector<ResultSet> sets}`，`sets.size()==1` 时给 `front()`；`ResultSet` = 一个 `PGresult`；`PGRES_COMMAND_OK` 也是一个 `ResultSet`（`is_command()==true`） |
| 5 | `PQcancel` 超时 | 任务书 §13.2 写「1000 ms（Work 里自带超时）」；仓库 `Work::Submit(loop, work_fn, after_fn, …)` 只有完成回调，没有超时也不可取消阻塞函数，且返回的 `shared_ptr<Work>` 不持有会在回调前销毁 | `Timeout` 工具起 1 s `Timer`；`PQfreeCancel` **只在 `after_fn` 里释放**（Work 完成必然回调；释放前先判活的 loop/池状态）；超时只记 `pg.cancel.timeout`，不双释放；实现里**必须持有 `Work` 的 `shared_ptr` 直到 `after_fn` 执行** |
| 6 | `Deadline` 不存在 | 与 `PLAN-REDIS` 差异 #1 同一条：`core/cancel.h:142` 的注释示例是过时示例，类型不存在 | 本模块自带 `pg_timeout.h`（`Timeout` 派生 `CancelSource` + RAII 持 `Timer`，形态对齐 `redis_timeout.h`），不新增 core 类型；过时注释由先落地的客户端批次修 |
| 7 | 归还路径不能「析构即 await」 | 任务书 §14-3/§23-11 要 `Lease` 析构时若 `PQtransactionStatus != PQTRANS_IDLE` 就 `ROLLBACK`，但析构不能 `co_await` | `Lease::~Lease` 只把连接标脏交回池的脏队列；**池在自身 loop 上 `Spawn` 异步复位协程**执行 `ROLLBACK`（或 `PQstatus != CONNECTION_OK` 直接 `PQfinish`）；`Release()` 是 `Task`，直接 await 同一段复位。池必须持有 `Loop*`；`Close()` 后脏连接直接关闭不发 IO |
| 8 | 依赖的 uvpp 签名 | 已核对：`Poll::FromFd(Loop*, int fd, int* error)` / `Poll::FromSocket(Loop*, uv_os_sock_t, int* error)` / `Start(unsigned, Callback)` / `SetEvents(unsigned)` ✓；`Work::Submit(Loop*, WorkFn, AfterFn = {}, …)` ✓；`observability/metric_sink.h` ✓；`clock.h` 提供的是**顶层** `uvpp::UnixSeconds()` / `UnixMillis()`（没有 `uvpp::clock::*` 命名空间） | 一律按真实签名写（`int* error` 在末位）；任务书 §4.2 的「`uvpp::clock`」按 `UnixSeconds()` 落 |
| 9 | 层检查的 `store` 模块 | `scripts/ci/check_layers.py` 的 `store` 模块与 `pcdn → store` 已由 R1（v5.6.5）补上，`include/uvpp/store.h` 空壳伞头已存在 | 直接复用，不再重复登记；PG1 只加 `UVPP_POSTGRES` option、`cmake/modules/store.cmake` 的 `UVPP_STORE_POSTGRES_SOURCES` 与 `include/uvpp/store/postgres/` |
| 10 | `find_package` 版本断言 | CMake 3.22 的 `FindPostgreSQL` 会对 `PostgreSQL_VERSION_STRING`（本机为 `14.25 (Ubuntu …)`）做版本比较，带后缀时行为不稳 | 优先 `find_package(PostgreSQL 14 REQUIRED)`；若在某平台被带后缀版本串绊住，则退化为 `find_package(PostgreSQL REQUIRED)` + 手动断言首段 ≥ 14 并 `FATAL_ERROR`；源码里再加 `#if !defined(PG_VERSION_NUM) || PG_VERSION_NUM < 140000 #error "libpq 14+"` |
| 11 | 平台矩阵 | 本机只能验证 Linux x86_64 + libpq 14.25；Windows x86_64 / macOS arm64 / Android aarch64 等无 libpq 验证环境 | 默认 OFF 保证其余平台构建不受影响；ON 构型在其它平台一律标「待环境」，不得写「已支持」 |
| 12 | `Query::Make` 的 `$n` 扫描 | 任务书 §11-6 只要求线性扫描并校验最大编号 == 参数数 | 扫描时跳过单引号字符串与 `--`、`/* */` 注释里的 `$`（否则文本常量里的 `$` 会误判）；`$n` 可复用；编号须覆盖 `1..max` 且 `max == params.size()`，否则 `UV_EINVAL`；`$$` 美元引号不支持（写进注释） |
| 13 | `Value` 适配 `PgResult` | `PgCatalog` 的 `PgResult` 行单元是文本 `optional<string>`，现有 `PgDecodeBytea` 同时接受 `\x` 文本与 32 字节原始字节 | `Value` 增加 `RawText()`（任何非 NULL 列的原样文本），`PgPoolPort` 直接透传文本，不再经解码再编码；`ResultSet::FromText(oids, rows, nulls)` 作为公开静态工厂（注释标明仅供测试），不做条件编译以免 ON/OFF 头不一致 |
| 14 | `PgPoolPort` 与多结果集 | 端口契约是「单语句」 | 适配器把首条 `ResultSet` 转成 `PgResult{rows, command_tag, affected_rows}`；`sets.size() > 1` → `UV_EPROTO`（多语句不走参数化端口）；`string_view().data()==nullptr` 的空参数映射为 `Param::Null()` |

---

## 3. 批次划分（T0–T8 → PG1–PG6）

| 批次 | 覆盖任务 | 交付物 | 依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| ✅ **PG1** | T0 | 目录树、`UVPP_POSTGRES` option、`find_package` + 版本断言、`UVPP_HAS_POSTGRES`、空实现、`uvpp/store.h` 空壳伞头、`check_layers.py` 登记（`store` 模块 + `pcdn → store`）、测试登记、`cancel.h:142` 注释修订 | 无 | ON/OFF 双构型构建通过（本机 libpq 14.25 头/库可真实编过 ON 构型，**不连库**）；OFF 时 `nm` 无 `uvpp::store::postgres` 且无 `PQ` 未定义符号、链接线无 `-lpq`；层检查 0 new violation |
| ✅ **PG2** | T1 | `pg_connection.{h,cc}` 建连状态机（参数数组 + `PQconnectStartParams`/`PQconnectPoll` + `Poll` 挂载 + 五条 `SET` + `hostaddr` 规避 DNS 阻塞）、`pg_timeout.h` | PG1 | 建连不阻塞 loop（并发 `SleepFor` 时序用例）；`sslmode` 六值参数正确进参数数组；五条 `SET` 文本单测；真库断言（`current_setting`）随 PG4 集成、本地标待环境 |
| ✅ **PG3** | T2、T3、T4 | `Execute` 五步（send / `PQflush` 三态 / `PQconsumeInput` 读尽 / `PQisBusy` / `PQgetResult` 循环到 NULL）+ `DrainUntilReady` + 多结果集 `QueryResult`；`pg_result.{h,cc}`（OID 表、`RawText()`、越界计数、`FromText`）、`pg_param.h`（`Param`/`Query::Make`）、`pg_error.{h,cc}`（`SqlError`/`ErrorKind`/`Classify`）；单测 §19.1 / §19.2 / §19.3 全部（**不连库**） | PG2 | 19.1 的 12 组 + 19.2 的 8 组 + 19.3 的 3 组全绿；§9.1 十条逐条有注释/用例对照；ASan 干净 |
| ✅ **PG4** | T5、T7 | `Transaction`/`RetryTransaction`、`Lease` 归还路径与析构异步复位、`Timeout` + `PQcancel` 走 `Work` 线程池、阶段预算（connect / session / command / cancel）、事务与取消计数；假 PostgreSQL 后端 `fake_pg_server.h`（不连库也能把 `Execute` 真路径/超时/取消/事务跑起来） | PG3 | 事务三态计数；`PQTRANS_INERROR` 入口拦 `UV_EPIPE`；析构不执行 IO（评审锚点）；`PQcancel` 只在 Work 线程（评审锚点）；真库集成 19.4 的 1–12 由 `PGTEST_DSN` 门控，本地标待环境（见 §6.4） |
| ✅ **PG5** | T6 | `pg_pool.{h,cc}`（FIFO 等待、`acquire_timeout`、`CancelToken`、`SELECT 1` 校验一次重取、`53300` 1 s 冷却、`Lease`/`Release`、per-loop） | PG4 | 池状态机（等待/超时/取消/冷却/校验）用可注入假连接或门控真库覆盖（19.4 的 13–14 真库部分待环境）；归还路径必检 `PQtransactionStatus`；`Lease` 帧销毁归还用例 |
| ✅ **PG6** | T8 | `pg_client.{h,cc}` 门面、`pcdn/resource/pg_port.h` `PgPoolPort` 适配、`docs/sql/0001_pcdn_catalog.sql` 导出 + 一致性测试、`metrics::MetricSink` 指标、`PgCatalog` 契约测试、压测门控 | PG3–PG5 | `PgCatalog` 在假 `PgCommandPort` 与 `PgPoolPort`（真库门控）上跑同一套契约测试；假端口部分本地可跑；19.5 压测标待环境；层检查通过 |

**进度**：PG1 ✅（v5.9.4）；PG2 ✅（v5.10.0）；PG3 ✅（v5.11.0）；PG4 ✅（v5.12.0）；PG5 ✅（v5.13.0）；PG6 ✅（v5.14.0）。

合成工作量按任务书约 **16.5 人日**（仅作排期参考，不承诺工期）。

与主线的次序：P3 已交付的 `PgCatalog` 目前只能用测试假端口验证，真持久化卡在 PG6（以及 `PLAN-REDIS` 的 R6）。PG1–PG3 只依赖 core / libuv / libpq，可与 Redis 的 R1–R2 并行；**PG2 之后即可在 CI（带 `PGTEST_DSN`）跑集成**。信令与 PCDN 的其余批次不依赖本客户端。

---

## 4. 不可协商项（写死在实现里）

1. **三层错误不混**：传输/建连/超时走 `Result::error() < 0`；SQL 执行失败走 `SqlError{sqlstate, kind, message, detail, hint}`（是**值**）；行/列级问题走 `Value::Kind`（`kNull`/`kRaw`）。失败的错误码拼写以 `core/error.h` 为准（任务书 §12.1 那一格是连排文本，逐项拆分读）。
2. **五条会话参数建连后钉死**：`client_encoding='UTF8'`、`standard_conforming_strings=on`、`bytea_output='hex'`、`DateStyle='ISO, MDY'`、`TimeZone='UTC'`。业务 SQL 禁止 `SET`/`RESET`/`SET LOCAL`；归还**不做 `DISCARD ALL`**（会清掉五条 `SET`，`bytea` 回 `escape` 后解析静默失败），只做 `ROLLBACK`。
3. **超时即废弃**：先尽力 `PQcancel`（**只在 `Work` 线程池里调**，禁止在 loop 线程直调）再 `Poison()` + `Close()`，连接不归池；建连/会话初始化超时不 cancel（还没有 backend 可取消）。
4. **执行循环必须闭环**：`PQflush` 三态判尽（1 等可写再 flush、0 结束、-1 出错）；`PQconsumeInput` 读到 `PQisBusy` 为假；`PQgetResult` 循环到 NULL；错误路径也必须把剩余结果取干净，否则丢弃连接——二者必居其一，不得留下半截结果。
5. **建连期不阻塞**：先自行解析 IP 填 `hostaddr`，`host` 只用于 SNI/证书校验；`PQsetnonblocking(1)` 只在建连完成后调。
6. **结果按长度取**：用 `PQgetlength`/`PQgetisnull`，禁止 `strlen(PQgetvalue)`；`bytea` 只认 `\x` hex（大写可），奇数长度/非 hex/缺前缀 → `kRaw` + 计数，不崩；`int8` 溢出文本 → `kRaw` 不截断。
7. **客户端不自动重试**：`kRetryable`（`40001`/`40P01`/`55P03`）只标语义；`RetryTransaction` 必须由调用方显式调用，写操作重试必须整事务重来。
8. **事务绑 `Lease`**：`Transaction` 析构不做 IO；归还路径（`Release()` 或池异步复位）必检 `PQtransactionStatus`；`PQTRANS_INERROR` 下 `Execute` 直接 `UV_EPIPE`；不做 `SAVEPOINT`/嵌套事务。
9. **`UVPP_POSTGRES=OFF` 零符号零依赖**；公共头不 include `libpq-fe.h`；`sslmode=require` 及以上不包 `TlsStream`（libpq 内部已加密）。
10. **`PgCommandPort` 是 P3 最小端口，不因客户端改签名**；适配器在 `pcdn/resource/`，`store` 层不依赖 `pcdn`。
11. **`docs/sql/0001_pcdn_catalog.sql` 与 `PgSchemaSql()` 逐字节一致**，由测试守住。
12. **`PG_VERSION_NUM < 140000` 编译期 `#error`**；`PQcancelCreate` 分支（PG 17+）用 `#if PG_VERSION_NUM >= 170000` 包住但 v1 不启用。

---

## 5. 风险（含本仓库实证）

1. **GCC 11.4 协程缺陷会直接命中本模块写法**：`co_await conn->Execute(Query::Make(sql, params))`、`co_await lease.Execute(...)` 这类临时量最容易踩聚合体/返回值临时析构双析构（P3 期间十行复现，ASan double-free，见 `CHANGELOG` 5.6.2；与 `PLAN-REDIS` 风险 1 同条）。**准入检查项**：`Query`、`Param`、`ResultSet` 一律先落具名局部量，ASan 跑一遍再合。
2. **无 postgres 服务端**：本机只有 libpq 14.25 客户端（头/库已复验，`pg_config` 存在）；§19.4 / §19.5 全部需要真库。替换口径：解码/编码/分类/时间格式/池状态机用纯逻辑用例 + 环回假连接；建连参数组装用参数数组单测；真库项一律标「待环境」，不计入已验收。
3. **建连期 DNS 阻塞**：`PQconnectStart` 内部解析域名不受 `PQsetnonblocking` 控制——必须传 `hostaddr`。
4. **`PQgetResult` 不取干净**：下一条查询会读到上一条的残留结果，**静默错位**，最难归因；错误路径尤其容易漏。
5. **`PQcancel` 阻塞与 `Work` 生命周期**：在 loop 线程直调会卡死整个 loop；`Work::Submit` 返回的 `shared_ptr<Work>` 不持有会在回调前销毁（仓库旧坑同源）。
6. **`DISCARD ALL` 清 `SET`**：`bytea` 回 `escape` 后 `\x` 前缀解析失败，表现为「偶发解码错」。
7. **`PGresult` 忘 `PQclear`**：C 内存泄漏；ASan/LSan 与 `pg.query.total` 对账能抓到。
8. **平台矩阵**：Windows/macOS/Android 无 libpq 环境，ON 构型仅 Linux x86_64 + libpq 14.25 实测，其余标「待环境」。

---

## 6. 不做（与任务书 §2.2 一致，另加一条裁决）

`libpqxx`、`COPY`、游标、`LISTEN/NOTIFY`、数组参数（`= ANY($1::bytea[])`，改动态占位符）、`SAVEPOINT`/嵌套事务、读写分离/多端点路由、客户端自动重试、`DISCARD ALL`、`PQcancelCreate` 非阻塞取消、二进制结果格式、`numeric` 解码（走 `kRaw` 逃生通道）、DDL 迁移器；**事务型 `PgCatalog`**（跨语句事务由调用方用 `store::postgres::Transaction` 自行组合，不改 P3 端口）。

---

## 6.1 PG1 落地记录（v5.9.4）

| 项 | 落地情况 |
| --- | --- |
| 目录树 | `include/uvpp/store/postgres/` 七个头 + `src/store/postgres/` 六个实现（`pg_error` / `pg_param` / `pg_result` / `pg_connection` / `pg_pool` / `pg_client`） |
| option | `UVPP_POSTGRES`（默认 OFF）；ON 时 `find_package(PostgreSQL 14 REQUIRED)`、`PostgreSQL::PostgreSQL`、`UVPP_HAS_POSTGRES=1`；OFF 时 `UVPP_HAS_POSTGRES=0` |
| 版本断言 | `pg_error.cc` 内 `pg_config.h` 的 `PG_VERSION_NUM < 140000` → `#error`；拿不到 `PG_VERSION_NUM` 同样 `#error`（Ubuntu 的 `libpq-fe.h` 不转手该宏，靠 `__has_include(<pg_config.h>)` 显式带进来） |
| libpq 头边界 | `libpq-fe.h` 只出现在 `src/store/postgres/*.cc`；公共头用 `struct pg_conn;` / `struct pg_result;` 前置声明 + `using PgConn = ::pg_conn;`，与 libpq 的 `typedef` 同类型 |
| 源码清单 | `cmake/modules/store.cmake` 追加 `UVPP_STORE_POSTGRES_SOURCES`（6 个 .cc），与 `UVPP_STORE_REDIS_SOURCES` 共用一个模块文件 |
| 伞头 | `include/uvpp/store.h` 仍是"什么都不 include"的空壳，只在注释里登记 postgres 六个头的入口 |
| `cancel.h` | `:142` 的参考注释改成「`store::redis::Timeout` 与 `store::postgres::Timeout` 两种参考形状」 |
| 测试登记 | `if(UVPP_POSTGRES)` 内挂 `test_pg_error.cc` / `test_pg_result.cc` / `test_pg_param.cc`（12 条，全部不需要服务端） |
| 实测 | ON（node-cache + SQLite + TLS + HTTP + filter + libpq 14.25）**1201 项 0 失败**；OFF **1105 项 0 失败**；`nm build/libuvpp.a` 无 `uvpp::store::postgres`、无 `PQ*`，`build.ninja` 无 `-lpq`；`check_layers.py` 0 new violation；`check_include_guards.py` 210 头 |

**与任务书 §6 清单的两处偏差（已裁决）**：

1. 任务书把 `Param` / `Query` 归给 T3（PG3）。PG1 需要"骨架能编过、且不是假成功"，所以 `pg_param.cc` 在 PG1 就把**编码与 `$n` 校验**做实了（纯逻辑、不依赖 libpq、可单测）。PG3 只需接 `PQsendQueryParams` 的绑定路径，不重复写编码。
2. 任务书 §6 列了 `test_pg_connection.cc` / `test_pg_tx.cc` / `test_pg_pool.cc`。这三个文件的每条用例都要真连接或可注入的假连接，PG1 造出来只能是空壳，所以**随 PG2 / PG4 / PG5 各自批次建**，不在 PG1 空转。

**骨架期的显式约定**（写进代码注释，避免下批误改）：

- `Connection::Create` / `Connection::Execute` / `Pool::Create` / `Pool::Acquire` / `Transaction::Begin` / `Transaction::Execute` / `Commit` / `Rollback` / `Client::Create` / `Client::Execute` / `Client::Acquire` 一律 `UV_ENOTSUP`。
- `ClassifySqlState` 骨架期只保守返回 `kSql`：分类表（`23505`→`kConflict`、`40001`/`40P01`/`55P03`→`kRetryable` 等）在 PG3 落地。方向是"宁可少判可重试，不可把不可重试判成可重试"。
- `ResultSet::At` 的解码表在 PG3 落地；骨架期只给 `NULL` 与 `text`/`varchar`/`name` 直取，其余一律 `kRaw`（带 OID 的原始字节），绝不静默返回 0。
- `Value` 自带 `std::string`，是值而非 `PGresult` 视图；`Query::values()` 每次调用重建指针缓存（`Query` 可拷贝，SSO 移动后旧指针会悬垂）。

---

## 6.2 PG2 落地记录（v5.10.0）

| 项 | 落地情况 |
| --- | --- |
| `pg_connection.h` | 新增 `ConnectParamList{keys, values}`、`BuildConnectParams(const ConnectionOptions&)`、`SessionInitSql()`（五条 SET，末尾分号）、`Connection::last_error()`、`Connection::Create(..., CancelToken token = {}, std::string* error_text = nullptr)`；私有 `Task<Result<void>> Connect(CancelToken)`。公共头仍不 include `libpq-fe.h` |
| 参数数组 | `BuildConnectParams` 顺序固定 `host, hostaddr, port, dbname, user, password, sslmode, connect_timeout, application_name, options`；空串省略（libpq 里空串是"显式空值"）；`port == 0` 省略；`connect_timeout` 毫秒向上去整成秒（毫秒精度由 `Timeout` 负责） |
| `hostaddr` 规避 DNS | 参数数组里 `host` 与 `hostaddr` 并列透传：填了 `hostaddr`，libpq 的 `PQconnectStartParams` 就不做解析（`host` 仍留给 SNI / 证书校验）。**应用层 DNS 预解析 helper（`uv_getaddrinfo` → 填 `hostaddr`）不在 PG2**，调用方（PG5 池 / PG6 适配）负责填；只填 `host` 不填 `hostaddr` 仍会阻塞，属已知边界 |
| 建连状态机 | `Create`：`Timeout::Arm(loop, token, options.connect_timeout)` 一条预算盖住「TCP + TLS + 认证 + 五条 SET」→ `PQconnectStartParams(keys, values, 0)`（NULL → `UV_ENOMEM`；`PQstatus == CONNECTION_BAD` → 取 `PQerrorMessage` 归类后失败）→ `PQconnectPoll` 循环：`READING` / `WRITING` 挂 `Poll`、`ACTIVE` 直接再 poll、`OK` 进下一段、`FAILED` 取原文归类。`PQconnectStartParams` 第三个参数固定 0（不展开 `dbname` 为 conninfo） |
| `Poll` 复用 | 按 `PQsocket` 在整个建连期**只 `FromFd` 一次**，`FdAwaitable` 每次 `Start` / `Stop` 同一个句柄。原因：libpq 建连全程（含 TLS 握手）复用一个 fd，而 `uv_poll_init` 在旧句柄已 `uv_poll_stop` 尚未 close 时对新句柄会报 `UV_EEXIST`；且每次 `co_await` 后立刻 `Stop` + 卸载取消钩子，回调与钩子只捕获 `shared_ptr<PollSlot>`、不捕获 `this`，帧先销毁也不 UAF |
| 取消 / 超时语义 | 取消钩子把 `PollSlot` 置 `UV_ECANCELED` 并恢复协程，`await_resume` 用 `token.reason()` 还原成 `UV_ETIMEDOUT`（超时）或调用方的 reason；`await_resume` 里 `hook_.Reset()` + `poll_->Stop()`，下一轮 `Start` 时句柄是干净的 |
| 五条 SET | `PQsetnonblocking(raw, 1)` 后一次 `PQsendQuery(SessionInitSql())`，按 §9 的循环跑到 `PQgetResult == NULL`：`PQflush` 三态（1 等可写 / 0 继续 / -1 失败）→ `PQconsumeInput` 直到 `PQisBusy == 0` → `PQgetResult`，每条结果必须 `PGRES_COMMAND_OK`，否则记 `PQresultErrorMessage` 并失败。失败即弃（不 drain 剩余结果）：`Create` 不会交出 `Connection`，析构里 `PQfinish` |
| 错误归类 | `pg_error.h` 新增 `ConnectErrorFromMessage(string_view)`：建连阶段没有 `PGresult`、没有 SQLSTATE，只认 libpq 英文报文里的稳定子串——`Connection refused` → `UV_ECONNREFUSED`、`timeout` → `UV_ETIMEDOUT`、password / authentication / pg_hba / `role "` → `UV_EACCES`、DNS 类 → `UV_EAI_NONAME`、SSL 类 → `UV_EPROTO`，认不出统一 `UV_ECONNREFUSED`（原文留在 `last_error()`） |
| `error_text` | 失败时 `Create` 在 `Connection` 销毁前把 `last_error()` 拷给 out 参数；超时 / 取消是本地判定、libpq 还没写原文，按错误码给兜底文案（`postgres: connect timed out` / `postgres: connect canceled` / `postgres: connect failed: <uv_strerror>`），保证失败时非空 |
| 其它成员 | `Close()` → `PQfinish`（幂等）；`transaction_status()` → `PQtransactionStatus`；`Poison()` 保留；`Execute` 仍 `UV_ENOTSUP`（PG3 落地） |
| 测试 | `tests/unit/store/test_pg_connection.cc` 7 条（登记在 `if(UVPP_POSTGRES)` 块，不需要服务端）：`BuildConnectParams` 全字段 + 顺序、六种 `sslmode` 逐一进参数数组、空值省略（零参数）、五条 `SET` 文本 + 恰好 5 个分号、`ConnectErrorFromMessage` 五类映射、连刚释放的端口 → `UV_ECONNREFUSED` 且 `error_text` 非空、**建连不阻塞 loop**（环回假服务端只 accept 不回包，`connect_timeout=400ms` 的 `Create` 与 `SleepFor(80ms)` 并发：`SleepFor` 先完成、最终 `UV_ETIMEDOUT` 且 `error_text` 非空） |
| 测试写法 | 异步用例用**命名协程函数**（`ConnectOnce` / `SleepThenMark`）而不是 `[&]` 捕获的临时 lambda：临时闭包的 `this` 在协程帧里是悬空的（见 `DESIGN.md` 「协程帧陷阱」），初版即因此段错误。假服务端要把 accept 到的连接一直攥住——回调里 `shared_ptr` 一析构就是 RST，`uv_poll` 会报 `POLLERR`（`UV_EBADF`），建连就不是"卡在等握手"了 |

**实测（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）**：ON 构型（node-cache + SQLite + TLS + HTTP + filter + libpq）**1208 项 0 失败**；默认 OFF 构型 **1105 项 0 失败**；`check_layers.py` 0 new violation（42 grandfathered）；`check_include_guards.py` 210 头；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。

**🟡 未做 / 待环境（显式列出）**：

- 真库路径（建连成功 → 五条 SET 的 `current_setting` 断言）本地无服务端，**待环境**（`PGTEST_DSN` / CI `postgres:16`），随 PG4 集成用例一起跑；PG2 只验证了失败/超时路径与纯逻辑。
- 应用层 DNS 预解析 helper（`uv_getaddrinfo`）未做；`hostaddr` 由调用方填。
- `Execute`、`DrainUntilReady`、`ResultSet` 解码表、`ClassifySqlState` 分类表仍是 PG3 的范围，`Execute` 仍 `UV_ENOTSUP`。
- 非 Linux 平台无 libpq，ON 构型只实测 Linux x86_64；OFF 构型不受影响。

---

## 6.3 PG3 落地记录（v5.11.0）

| 项 | 落地情况 |
| --- | --- |
| `Execute`（`pg_connection.cc`） | 真五步：前置（`state != kReady` → `UV_EPROTO`/已 poison 时 `UV_EPIPE`；`PQtransactionStatus == PQTRANS_INERROR` → `UV_EPIPE`，不 poison、须先 `ROLLBACK`；`PQstatus != CONNECTION_OK` → 作废）→ `PQsendQueryParams(raw, query.sql().data(), query.argc(), nullptr, query.values(), nullptr, nullptr, 0)`（返回 0：`PQerrorMessage` 进 `last_error`，`PQstatus != OK` → 作废 `UV_EPIPE`，否则 `UV_EBUSY`）→ `PQflush` 三态循环（`0` 出 / `1` 等 `Poll::kWritable` 再 flush / `<0` 作废）→ `PQconsumeInput` 直到 `PQisBusy == 0`（每轮消费后仍 busy 才等 `Poll::kReadable`）→ `PQgetResult` 循环到 `NULL`：`PGRES_TUPLES_OK` / `PGRES_COMMAND_OK` 收进 `QueryResult`（按服务端顺序），其它状态 `Classify(result)` 取 `SqlError` 后 `PQclear` 并**把剩余结果 `PQgetResult` 到 `NULL` 全部 `PQclear`**；`PGRES_COPY_IN/OUT/BOTH` 先 drain 再作废返回 `UV_ENOTSUP`（COPY 在 §6 不做） |
| `DrainUntilReady` | 不单独拆函数：即 `Execute` 的第 3+4 步内联循环，与任务书骨架逐行等价；拆出去只会多一层必须同时传 `Poll*` / `PGconn*` / `CancelToken` 的转发 |
| 取消 / 超时 | `Timeout::Arm(loop, token, options.command_timeout)` 一条预算盖住整条语句；`FdAwaitable` 沿用 PG2 的 `PollSlot` 形状（回调 / 取消钩子只捕获 `shared_ptr<PollSlot>`，不捕获 `this`），`UV_ECANCELED` 用 `token.reason()` 还原 `UV_ETIMEDOUT`。PG3 遇超时 / 取消**直接 `Poison()` + `Close()`** 返回原因码（在途语句无法安全接续）；`PQcancel` 走 `Work` 先 cancel 再关在 PG4（T7） |
| `Poll` 复用 | `Poll` 从 `Connect` 的局部变量搬进 `Impl::poll`：建连与每次 `Execute` 共用同一个 `uv_poll` 句柄（`uv_poll_init` 对尚未 close 的旧 fd 报 `UV_EEXIST`）；`Close()` 先 `poll->Stop()` + `reset()` 再 `PQfinish` |
| `last_sql_error()` | `Impl::last_sql_error`：SQLSTATE 失败时存 `Classify(result)` 的整份快照（`sqlstate`/`kind`/`message`/`detail`/`hint`），`Execute` 成功或传输级失败时清零。`SqlError` 不进 `Result<T>`（`Result` 的载荷只有 `int`），保持「错误码 + 最近一次结构化快照」的既有 out 参数惯例（与 `Create(..., std::string* error_text)` 同形） |
| `SqlErrorCode(ErrorKind)` | `pg_error.{h,cc}`：`kSql`/`kConstraint` → `UV_EINVAL`、`kSchema` → `UV_ENOENT`、`kConflict` → `UV_EEXIST`、`kRetryable` → `UV_EAGAIN`、`kCanceled` → `UV_ECANCELED`、`kAuth` → `UV_EACCES`、`kConfig` → `UV_ECONNREFUSED`、`kTransport` → `UV_EPIPE`、`kUnavailable` → `UV_EROFS` |
| `ClassifySqlState` 真表 | 空 → `kTransport`；`23505` → `kConflict`，其余 `23xxx` → `kConstraint`；`40001`/`40P01`/`55P03` → `kRetryable`；`57014` → `kCanceled`；`08xxx`/`57P01` → `kTransport`；`28xxx` → `kAuth`；`3D000`/`53300` → `kConfig`；`25006` → `kUnavailable`；`42P01`/`42703` → `kSchema`；其余（含 `42601`/`42883`/`XX000`）→ `kSql`。`Classify(res)`：`res == nullptr` → 空 SQLSTATE 的 `kSql`；`res` 非空但 SQLSTATE 字段 NULL / 空串 → `kTransport`（§19.3-3） |
| 解码表（`pg_result.cc`） | `At(row,col)` → `PQgetisnull` / `PQgetvalue` + **`PQgetlength`**（不用 `strlen`，`bytea` 内嵌 `0x00` 不截断）→ `DecodeCell(PQftype, bytes)`：`bool` 仅 `t`/`f`；`int2`/`int4`/`int8` `std::from_chars` 整串消费 + 范围校验（`+5`、`" 5"`、溢出 → `kRaw`）；`oid` 无符号 ≤ 2^32-1 存 `kInt`；`float4`/`float8` 显式认 `NaN`/`Infinity`/`-Infinity`；`bytea` 仅 `\x` + 偶数位 hex（大小写等价、空 `\x` → 空 `kBytes`）；`text`/`varchar`/`name`/`unknown`/`uuid`（原样 36 字符，不解析 16 字节）/`json`/`jsonb` → `kText`；`date` → UTC 午夜 `kTimestamp`（Hinnant `DaysFromCivil`，校验月/日/闰年）；`timestamp` 按 UTC、`timestamptz` 解析尾部 `±HH[:MM[:SS]]`、小数 1..6 位；`numeric` 与其它未登记 OID → `kRaw(type, raw)` + `RawFallbackCount()` |
| `RawText()` / `RawFallbackCount()` / `FromText` | 解码型（`kInt`/`kFloat`/`kBool`/`kTimestamp`/`kBytes`）另存原文于 `Value::raw_`，`RawText()` 对任意非 NULL 列返回原样文本（`kText`/`kRaw` 返回 `bytes_`），NULL 返回空；`RawFallbackCount()` 进程级原子计数；`ResultSet::FromText(oids, rows, nulls = {})` 纯文本构造器**仅供测试**，走同一 `DecodeCell`，`is_command()` 恒 false、`affected_rows()` 0、列名恒空、`At(row, name)` 计一次越界 |
| `pg_param` 修订 | `Param::Timestamp` 负数改**向下取整**拆秒（`micros < 0` 借位：`-1` µs → `1969-12-31 23:59:59.999999+00`，原实现给 `1970-01-01 00:00:00.-00001`）；`Query::Make` 补 **`$n` 连续性**（必须覆盖 `1..max` 且 `max == params.size()`：`SELECT $2` 配 2 个参数、`$1, $3`、`$99` 越界一律 `UV_EINVAL`，`$1` 复用合法）并跳过 `/* */` 块注释（支持嵌套） |

### §9.1 十条易错点对照

| # | 落点（代码注释 / 用例） |
| --- | --- |
| 1 `PQflush` 只调一次 | `pg_connection.cc` Execute 第 2 步三态循环（注释标 §9.1-1）；真实循环路径需真库服务端，**用例待环境**（19.4） |
| 2 只 consume 一次就判 busy | Execute 第 3+4 步 `for(;;){ PQconsumeInput; if(!PQisBusy) break; await readable; }`（注释标 §9.1-2）；**用例待环境** |
| 3 `PQgetResult` 只取一次 | 第 5 步 `for(;;){ r = PQgetResult; if(!r) break; ... }`（注释标 §9.1-3/4）；**用例待环境** |
| 4 出错不取干净 | 错误分支 `while ((rest = PQgetResult(raw)) != nullptr) PQclear(rest);`，COPY 分支同样 drain（注释标 §9.1-3/4）；**用例待环境** |
| 5 忘记 `PQsetnonblocking` | 建连完成（`PGRES_POLLING_OK`）后、会话初始化前 `PQsetnonblocking(raw, 1)`（PG2，PG3 补 §9.1-5 注释）；`Execute` 不再重设 |
| 6 `PGRES_COMMAND_OK` 当失败 | `pg_connection.cc` 只有 `status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK` 才进错误分支（注释标 §9.1-6）；本地无可断言入口，**用例待环境** |
| 7 `strlen(PQgetvalue)` | `pg_result.cc` `At` 用 `PQgetlength` 构造 `string_view`（注释标 §9.1-7）；§19.1-4/5 用例锁定 `\x00010000` 不截断、畸形 hex 不崩 |
| 8 `conninfo` 拼 `password` | PG2 `BuildConnectParams` → `PQconnectStartParams` 的 key/value 参数数组，不拼串；`pg_connection.build_params_carries_every_option` 锁逐字段顺序 |
| 9 建连前设非阻塞 | 仅在建连完成（`PQconnectPoll == PGRES_POLLING_OK`）后 `PQsetnonblocking`（同一处注释标 §9.1-9） |
| 10 一条 `PQsendQueryParams` 放两条 SQL | `pg_connection.cc` 第 1 步注释标 §9.1-10（参数化模式不支持多语句，服务端 `42601` → `kSql`）；**用例待环境** |

**测试（不连库，共 34 条）**：`test_pg_result.cc` 4→15 条（§19.1 十二组：bool 仅 `t`/`f`、int 边界与溢出、oid、float 特殊值、bytea 合法/畸形 + 计数、timestamptz/timestamp/date、UTF-8 与内嵌 NUL、NULL、numeric→`kRaw`、越界精确计数）；`test_pg_param.cc` 5→13 条（§19.2 八组：32 字节全 `0x00` → 64 hex、含 `\`/`'`/`0x0A` 只影响 hex、int 边界、负时间戳、NULL 槽位 `nullptr`、`$n` 缺号/越界、`$1` 复用、块注释含嵌套）；`test_pg_error.cc` 3→6 条（§19.3：分类表 21 码逐条 + 前缀归类、未知码回落 `kSql`、`SqlErrorCode` 映射表）。旧断言按新表改写：`23505` → `kConflict`、`ClassifySqlState("")` → `kTransport`（`Classify(nullptr)` 保持 `kSql`）。

**实测（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）**：ON 构型 **1230 项 0 失败**；默认 OFF 构型 **1105 项 0 失败**；ASan + UBSan 独立小二进制（`test_main.cc` + `test_support.cc` + 三份 pg 单测 + `pg_{result,param,error}.cc`，`-fsanitize=address,undefined`，LSan 开）**34 项 0 失败、无报告**；`check_layers.py` 0 new violation（42 grandfathered）；`check_include_guards.py` 210 头；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。

**🟡 未做 / 待环境（显式列出）**：

- §19.4 真库集成（`Execute` 真路径、`SELECT 1`、`int8`/`bytea`/`timestamptz` 往返、`INSERT ... RETURNING` 与 `affected_rows`、`23505` 后连接仍可用、`PQTRANS_INERROR` 入口拦 `UV_EPIPE`、`pg_terminate_backend`、`pg_sleep` 取消、COPY 的 `UV_ENOTSUP`）全部 `PGTEST_DSN` 门控，本机无 postgres 服务端 → **待环境**。
- §9.1 的 #1/#2/#3/#4/#6/#10 真实路径要服务端才跑得到：本地只做到「代码注释逐条对照 + 逻辑侧单测」，不写成运行通过。
- `Execute` 的超时 / 取消目前直接作废连接：`PQcancel` 走 `Work` 先 cancel 再关在 PG4（T7）。
- PG4–PG6 未开工（事务 / `RetryTransaction` / `PQcancel` + 阶段预算 / 连接池 / 客户端门面 + `PgPoolPort` + `PgSchemaSql` 导出）。
- 非 Linux 平台无 libpq，ON 构型只实测 Linux x86_64；OFF 构型不受影响。

---

## 6.4 PG4 落地记录（v5.12.0）

| 项 | 落地情况 |
| --- | --- |
| 阶段预算（`pg_connection.cc` `Connect`） | `ConnectionOptions` 新增 `session_timeout{3000}`、`cancel_timeout{1000}`。`Connect` 先 `Timeout::Arm(loop, token, connect_timeout)` 走 TCP + TLS + 认证 → `PQsetnonblocking` 后 `Disarm` → 再起 `session_timeout` 盖五条会话 `SET`。`Create` 的 `error_text` 依次取 `last_error()`、`state==kSession && UV_ETIMEDOUT → "postgres: session init timed out"`、`FallbackConnectMessage`（建连超时仍 `"postgres: connect timed out"`） |
| `TxStatus` / 计数 | `TxStatus{kIdle,kActive,kInTx,kInError,kUnknown}` + `TxStatusName` + `Connection::transaction_state()`（映射 `PQTRANS_*`，`transaction_status()` 原始值保留）；`CancelSentCount()` / `CancelTimeoutCount()` 进程级原子计数（`pg.cancel.sent` / `pg.cancel.timeout`，PG6 接 MetricSink） |
| `RequestCancel()`（§13.1） | `PQgetCancel` → `Progress{done,timed_out}`（`shared_ptr`，只由 loop 线程读写）→ `cancel_timeout > 0` 时 `Timer::Start`（到点置 `timed_out` 并 `CancelTimeoutCount()+1`，只计时不打断）→ `Work::Submit(loop, [cancel]{ char errbuf[256]; PQcancel(cancel, errbuf, sizeof); PQfreeCancel(cancel); }, after)` 在 Work 线程发 CancelRequest、不等结果、不碰 `PGconn` 与 loop 对象；`after` 回调在 loop 线程 `Stop` 表。`Submit` 返回空（队列未收下）时 loop 线程 `PQfreeCancel` + 停表，不计数。成功提交 `CancelSentCount()+1` |
| `ExecuteImpl` / `ExecuteControl`（§13.2、§14-4） | `Execute` → `ExecuteImpl(query, token, false)`；私有 `ExecuteControl(sql, token)` 用 `Query::Make(sql, 空参数)` 再 `ExecuteImpl(..., true)`（控制语句无 `$n`）。入口 `!allow_in_error && PQtransStatus==INERROR → UV_EPIPE`（不 Poison）。传输入口 kWritable（flush 等）/ kReadable（consume 等）`status < 0` 统一走 `abort_statement`：预算已取消 → 先 `RequestCancel()` 再 `Poison()+Close()`，返回原因码；其它错误直接 `Poison()+Close()` |
| `Lease`（`pg_pool.{h,cc}`） | `Lease::Adopt(conn)` 无池租约（复位后直接 `Close()`）。`Lease::~Lease`：仍持连接 → loop 为空或 `IsClosed()` 则同步 `Poison()+Close()`，否则 `Spawn(loop, ResetAndReturn(conn, pool))` 游离协程异步归还（`shared_ptr` 按值进帧）；move 赋值覆盖旧租约也走同一路径。`co_await Release()` 显式等待并返回 `ROLLBACK` 错误码。`ResetAndReturn` 归还顺序（§15-3）：`state==kReady && transaction_state()!=kIdle` → `ExecuteControl("ROLLBACK")`（成功才计 `pg.tx.rollback`；不执行 `DISCARD ALL`）→ `healthy()` 且有池交 `Pool::Return`，否则 `Poison()+Close()`。PG4 的 `Pool::Return` 只 `Close()`（池不可创建，`pool_` 恒空），PG5 换成入空闲队列 |
| `Transaction`（`pg_pool.{h,cc}`） | `Begin(Lease, level)`：空租约 `UV_EINVAL`、`!healthy()` `UV_EPIPE`（都不发 SQL）、否则 `ExecuteControl("BEGIN ISOLATION LEVEL " + IsolationLevelName(level))`，成功后 `active_`/`needs_rollback_`/`lease_.in_transaction_` 置位并 `NoteTxBegin()`。`Execute` 非活动 `UV_EPROTO`，否则直通 `conn.Execute`（`INERROR` 由连接层拦成 `UV_EPIPE`）。`Commit`/`Rollback` 非活动 `UV_EPROTO`；无论成败清三个标志（`COMMIT` 之后归还路径不再发 `ROLLBACK`）；成功分别计 `pg.tx.commit` / `pg.tx.rollback`。`~Transaction` 只置 `needs_rollback_`、不做 IO（评审锚点：析构不 await、不发 SQL） |
| 计数（`pg_pool.cc`） | `TxBeginCount()` / `TxCommitCount()` / `TxRollbackCount()` / `TxRetryCount()` + `NoteTxRetry()`（原子，relaxed）；`pg.tx.rollback` 只计**执行成功**的 `ROLLBACK`（显式与归还路径的隐式各一次，同一事务不重复计） |
| `RetryTransaction`（`pg_pool.h` 内联） | `Fn fn` **按值**收进协程帧（惰性 `Task` 按引用收临时 lambda 会悬空）。`max_attempts < 1 → UV_EINVAL`；`Acquire` / `Begin` 失败不重试直接返回；`fn` 成功 → `Commit`（失败取 `Commit` 的错误，含 `COMMIT` 时的 `40001`）；`fn` 失败 → 先 `Rollback` 再取 `fn` 的错误；`last_error != SqlErrorCode(kRetryable)` 立即返回；`attempt < max_attempts` 时 `NoteTxRetry()`；`max_attempts` 是总尝试次数 |
| 测试：`fake_pg_server.h` | `tests/unit/store/fake_pg_server.h`，阻塞 socket + 自有线程（accept 线程 + 每连接线程；POSIX / Winsock 双 shim），只实现 libpq 客户端子集：SSLRequest 回 `N`、Startup 应答（AuthenticationOk + 10 条 ParameterStatus + `BackendKeyData(4242, 987654321)` + `ReadyForQuery('I')`）、CancelRequest（16 字节 / code `80877102`）记账 + `WaitCancelRequest`、Simple Query 按 `;` 拆条（会话初始化五条 `SET`）、Extended Query `P/B/D/E/S/C/H`、事务状态 `I/T/E` 跟踪（事务内 SQL 错 → `E`，`ROLLBACK` → `I`，错误后忽略到 `Sync`）、`Result::Silent()` 一个字节都不回但保持连接（超时/取消用）；可替换 `Handler(sql)`，记录全部 SQL（`CountQueries`）与 `DropClients()` |
| 测试：`test_pg_tx.cc`（13 条，登记到 `CMakeLists.txt` 的 `if(UVPP_POSTGRES)` 块） | ① `execute_returns_decoded_rows`：`Execute` 真五步走假服务端取两行两列（int4 7 / text alice、NULL、bob，列名/OID，`kReady`）② `sql_error_keeps_connection_usable`：`23505` → `SqlErrorCode(kConflict)=UV_EEXIST` + 快照 `sqlstate/message` + 连接仍 `kReady` 且下一条 `SELECT 1` 成功 ③ `command_timeout_sends_cancel_request_and_poisons`：150 ms 超时 → `UV_ETIMEDOUT` + `Poison` + 假服务端收到 CancelRequest `pid=4242 secret=987654321` + `CancelSentCount()+1` + `CancelTimeoutCount` 不变 ④ `session_timeout_is_a_separate_budget_from_connect`：`connect_timeout=5000ms`、`session_timeout=150ms`、SET 不回 → `UV_ETIMEDOUT` + `error_text=="postgres: session init timed out"` + 耗时 < 3 s ⑤–⑦ `Timeout::Arm` 三条：到点 `UV_ETIMEDOUT` + `expired()`；父取消 `UV_ECANCELED` 保留父原因且 `expired()==false`；零预算只镜像父 token ⑧ `transaction_begin_execute_commit_and_counters`：`BEGIN ISOLATION LEVEL serializable` 进 SQL、事务内 `SELECT 1`、`Commit` 后 `kIdle`/非活动/不再多发 `ROLLBACK`、三计数各 +1/+1/0、Adopt 归还后连接关闭 ⑨ `inerror_blocks_execute_until_rollback`：事务内 `23505` → 服务端 `'E'` → `transaction_state()==kInError` 且 `healthy()` 仍真；再 `Execute → UV_EPIPE`；`Rollback` → `kIdle`；随后 `SELECT 1` 恢复；服务端只见 1 次 `ROLLBACK` ⑩ `transaction_destructor_rolls_back_asynchronously`：`repeatable read` 事务不提交直接出作用域 → 归还路径游离协程补 `ROLLBACK` 一次、`TxRollbackCount()+1`、连接关闭 ⑪ `begin_rejects_empty_and_unhealthy_lease`：空租约 `UV_EINVAL`、Poison 后 `UV_EPIPE`、服务端 0 条 `BEGIN` ⑫ `pool_create_is_still_not_supported_in_pg4`：`Pool::Create → UV_ENOTSUP`（并编译期实例化 `RetryTransaction` 模板体）⑬ `real_database_commit_rollback_inerror_cancel`：`PGTEST_DSN` 门控（支持 libpq URL 与 key=value），覆盖 §19.4 的 7–10；未设 DSN 打印 `[  SKIP  ]` 并返回 |

**评审锚点对照**：

- 「析构不执行 IO」：`~Transaction` 仅置 `needs_rollback_`；`~Lease` 不 `co_await`（真异步归还交给 `Spawn` 游离协程，loop 已停则同步 `Poison()+Close()`）。用例 ⑩ 锁定「析构后 ROLLBACK 才到达服务端」。
- 「`PQcancel` 只在 Work 线程」：`RequestCancel` 里 `PQcancel`/`PQfreeCancel` 只出现在 `Work::Submit` 的 `work` 函数（线程池）中；loop 线程只做 `PQgetCancel`、计时与 `Stop` 表。

**实测（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）**：ON 构型 **1243 项 0 失败**；默认 OFF 构型 **1105 项 0 失败**；`./build-pg/uvpp_tests pg_` 60 条 0 失败（47 基线 + 13 新增，其中真库 1 条 SKIP）；ASan + UBSan 独立小二进制（`test_main.cc` + `test_support.cc` + `test_pg_{error,result,param,connection,tx}.cc`，`-fsanitize=address,undefined`，LSan 开）**54 项 0 失败、无 ASan/UBSan 报告（`ASAN_OPTIONS=detect_leaks=0`：`FramePool` 的线程本地帧缓存是进程退出不归还的既有设计，`detect_leaks=1` 会把缓存块报成泄漏，PG2 既有 `ConnectOnce` 用例同样报，非本批新增）**；`check_layers.py` 0 new violation（42 grandfathered）；`check_include_guards.py` 211 头；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。

**🟡 未做 / 待环境（显式列出）**：

- §19.4 真库集成 1–12：1–6（PG2/PG3 范围）与 11（`pg_terminate_backend`）仍**待环境**；7–10 已落成 `PGTEST_DSN` 门控用例（普通表 `pg4_probe` 跨连接可见/回滚不可见/INERROR/`pg_sleep(10)` + 200 ms 超时），本机无 postgres 服务端 → **未经实跑**，不写成运行通过。
- `RetryTransaction` 的整段重试语义依赖 `Pool::Acquire`：PG4 的 `Pool::Create` 仍 `UV_ENOTSUP`，只做模板体编译期实例化（`&RetryBodyProbe`），运行路径随 PG5 的真池用例验收（含 `40001` 重试，§19.4-12）。
- `pg.cancel.timeout` 计数接线已就位（`cancel_timeout` 到点 `CancelTimeoutCount()+1`），但没有能让 `PQcancel` 真卡住的取消目标（假服务端立即收下 CancelRequest），该分支**未实测递增**。
- `Pool` 本体（FIFO 等待 / `acquire_timeout` / `SELECT 1` 校验重取 / `53300` 冷却 / `Return` 入空闲队列）、`pg_client.cc` 门面、`PgPoolPort`、`PgSchemaSql`、MetricSink 接线：**PG5–PG6**。
- 非 Linux 平台无 libpq，ON 构型只实测 Linux x86_64；OFF 构型不受影响。`fake_pg_server.h` 的 Winsock 分支只做了编译期 shim（与 `test_support.cc` 同一写法），未在 Windows 实跑。

---

## 6.5 PG5 落地记录（v5.13.0）

| 项 | 落地 |
| --- | --- |
| `Pool::Create` 校验 | `loop == nullptr` / `max_total == 0` / `max_idle > max_total` / `acquire_timeout` 或 `idle_timeout` 为负 → `UV_EINVAL`；合法时 `idle()==0 && total()==0`；`~Pool()` 调 `Close()` |
| `Acquire` 总预算 | `Timeout::Arm(loop, token, acquire_timeout)` 盖**整次 Acquire**（等待 + 建连 + 校验）；到期 `UV_ETIMEDOUT`，调用方 `token` 取消返回原因码（缺省 `UV_ECANCELED`）；入口短路：`closed → UV_EBUSY`、`now < cooldown_until → UV_EAGAIN` 且不发起建连 |
| `Acquire` 三步 | ① 弹队首空闲连接：`!healthy()` 或空闲超 `idle_timeout` → 关闭 + `--total` 继续；`validate_on_acquire` → `SELECT 1`，失败 `Poison()+Close()` + `--total`，预算已结束或已重试过一次 → 返回失败，否则 `retake` 重跑（**最多重取一次**）；② `total < max_total` → `++total` + `Connection::Create`，失败 `--total`（`53300` 置冷却），返回建连错误（经预算映射）；③ 否则入 FIFO `deque<shared_ptr<Waiter{Event}>>`，`co_await waiter->event.Wait(timeout.token())`，失败标取消 + 摘除并返回预算原因码，成功 `continue` 重跑 |
| `Return` / `WakeOne` | 归还路径（`Lease::ResetAndReturn` 在 `ROLLBACK` 与健康检查之后调用）：`!closed && healthy() && max_idle > 0 && idle.size() < max_idle` → 入空闲队列（记 `since`）+ `WakeOne()`；否则 `Close()` + `--total` + `WakeOne()`。`WakeOne()` 弹队首未取消 waiter 并 `Event::Set()` |
| `53300` 冷却 | 建连失败 `error_text` 命中 `"53300"` / `"too many clients"` / `"remaining connection slots are reserved"` → `cooldown_until = now + 1000ms`；首次失败返回原始建连错误码，冷却期内 `Acquire` 直接 `UV_EAGAIN` |
| `idle_timeout` 惰性淘汰 | 与 `store::redis::Pool` 同形，不挂表；过期表项在下次 `Acquire` 弹出时淘汰关闭，过期后到下次 `Acquire` 前 `idle()` 仍计入 |
| `Clear` / `Close` | `Clear()` 丢弃全部空闲连接、`total -= dropped`；`Close()` 再做一遍并把所有 waiter 标取消 + `Set()`（醒来见 `closed → UV_EBUSY`）；幂等；借出的连接归还时 `Close()` + `--total` |

**测试**（`tests/unit/store/test_pg_pool.cc`，13 条 `pg_pool.*`，全在 `fake_pg_server.h` 假服务端上跑、不连库）：

| 用例 | 覆盖 |
| --- | --- |
| `create_validates_options` | 五类非法参数 `UV_EINVAL`；合法池 `idle==0/total==0` |
| `acquire_creates_then_reuses_idle` | 首次新建（`connections()==1`，不跑校验）→ `Release()` 入空闲 → 复用同连接只跑 1 次 `SELECT 1` → `~Lease` 游离协程归还 → `Close()` 清空 |
| `max_total_parks_waiters_in_fifo_order` | `max_total=1`：两个并发 `Acquire` 挂起，归还后队首先拿（`order==1`），另一个继续等；再归还后第二个拿（`order==2`）；`connections()==1` |
| `acquire_timeout_returns_etimedout` | `acquire_timeout=120ms` 到期 `UV_ETIMEDOUT`（实测耗时 ≥100ms），等待者已摘除，归还后 `idle()==1` |
| `acquire_token_cancel_returns_ecanceled` | 等待中 `CancelSource::Cancel(UV_ECANCELED)` → `UV_ECANCELED`；之后归还正常回池 |
| `close_wakes_waiters_with_ebusy` | `Close()` 唤醒等待者 `UV_EBUSY`；关闭后 `Acquire` `UV_EBUSY`；借出连接归还时关闭、`total==0` |
| `validate_failure_discards_and_retries_once` | 空闲连接校验 `08006`（kTransport）→ 丢弃后新建重取成功，`connections()==2`、`SELECT 1` 只 1 次 |
| `validate_retries_at_most_once` | 两条空闲连接校验都失败 → 第二次失败直接返回 `UV_EPIPE`，不再建新连接，`total==0` |
| `too_many_connections_puts_pool_into_cooldown` | `SetStartupError("53300", ...)`：首次返回原始建连错误（非 0）、`connections()==0`；紧接着 `UV_EAGAIN`（<300ms、不发起建连）；清错误 + 1.1s 后成功建连 |
| `idle_timeout_evicts_stale_connection_on_acquire` | `idle_timeout=80ms`：放置 150ms 后重取淘汰并新建（`connections()==2`、无 `SELECT 1`） |
| `max_idle_zero_closes_on_return` | `max_idle=0`：归还即关、`total==0`，再取新建（`connections()==2`） |
| `pooled_transaction_returns_connection_after_rollback_and_dtor` | ① 显式 `Rollback` → 归还只发 1 次 `ROLLBACK`、无 `COMMIT`；② 事务未收尾 → `~Transaction` → `~Lease` 游离协程补第 2 次 `ROLLBACK` 后回池；全程 `connections()==1` |
| `retry_transaction_retries_serialization_failure` | ① 第一次 `INSERT` `40001` → `ROLLBACK` → 重试成功 `COMMIT`；`BEGIN ... serializable` 2 次、`TxRetryCount()+1`；② 不可重试 `UV_EINVAL`：只 `ROLLBACK` 一次不重试（`BEGIN` 只多 1 次）；③ `max_attempts=0 → UV_EINVAL`，不发 SQL；每次结束后连接回池 |
| `pg_tx.pool_create_is_available_after_pg5`（`test_pg_tx.cc`） | 替换 PG4 占位用例：`Pool::Create` 对合法参数返回可用池（`idle()==0/total()==0`），`UV_ENOTSUP` 占位已移除 |

**实测**（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）：ON 构型 **1256 项 0 失败**（含 `pg_pool` 13 条；1 条 `PGTEST_DSN` 门控 SKIP）；默认 OFF 构型 **1105 项 0 失败**；`pg_pool` 13 条 0 失败；ASan + UBSan 独立小二进制（`test_pg_{error,result,param,connection,tx,pool}.cc`）**67 项 0 失败、无 ASan/UBSan 报告**（`ASAN_OPTIONS=detect_leaks=0`；`detect_leaks=1` 下 LSan 报的仍是既有 `FramePool` 线程本地帧缓存块，非本批新增）；`check_layers.py` OK（0 new violations / 42 grandfathered）；`check_include_guards.py` 211 头全 `#pragma once`；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。

**未完成 / 待环境**：

- §19.4 真库集成 13（池并发等待/超时）与 14（真库 `53300` 冷却）：本地无 postgres 服务端，**未写成 `PGTEST_DSN` 门控用例、待环境**（与 PG4 的 1–6、11 同列）；本批池状态机全部由假服务端覆盖。
- §19.5 性能（10k `SELECT 1`、10k 批量插入）：待环境，归 PG6。
- `pg.cancel.timeout` 计数分支仍无慢速取消目标（同 PG4）。
- `pg_client.cc` 门面、`PgPoolPort`、`PgSchemaSql` 导出、`MetricSink` 接线：**PG6**。

---

## 6.6 PG6 落地记录（v5.14.0）

| 项 | 落地 |
| --- | --- |
| `Client` 门面（`pg_client.{h,cc}`） | `Client::Create(loop, options)`：`loop == nullptr` → `UV_EINVAL`；`use_server_side_timeout` 在 `conn.options` 末尾追加 `-c statement_timeout=<command_timeout ms>`（已有 `statement_timeout` 不追加）；`pool.sink` 为空时继承 `ClientOptions::sink`；`Pool::Create` 失败原样返回；建好时把进程级计数基线记进 `Impl::reported`。`Execute(query, token)`：`pool->Acquire(token)` → `lease.conn().Execute(query, token)` → **Release 之前**快照 `last_sql_error().SqlState()` 与首结果集（`rows` / `affected_rows` / `is_command()`）→ `co_await lease.Release()`（主成功而 release 失败取 release 错误）→ 上报指标。另有 `Acquire(token)`（按值把 `pool` 的 `shared_ptr` 送进协程帧）、`pool()` / `loop()` / `options()` / `idle()` / `total()` / `Close()`（析构调 `Close()`） |
| 查询指标（`ClientOptions::sink`） | 每次 `Execute`：`pg.query.total`、`pg.query.latency_us`（histogram，unit `us`）；失败 `pg.query.errors`（标签 `sqlstate_class=<SQLSTATE 前两位>`，acquire / 传输 / 超时 / 取消等非 SQL 错误为 `local`）；成功时行结果集记 `pg.query.rows`（行数）、命令结果集记 `pg.query.affected`（受影响行数）；随后 `pg.pool.idle` / `pg.pool.total` gauge 与进程级计数增量（`pg.tx.begin/commit/rollback/retries`、`pg.cancel.sent/timeout`、`pg.result.oob_access`、`pg.decode.raw_fallback`，无标签）。进程级计数按 client 维度记「自上次上报以来」的增量并推进基线：通过 `Client::Acquire()` / `pool()` 跑的事务、越界读也会在下一次 `Execute` 报出；这些计数是进程全局的，同进程多 client 共用一个 sink 会重复计入（单 client 单 sink 精确），`pg.decode.raw_fallback` 暂无 `oid` 标签 |
| 池指标（`PoolOptions::sink`） | `pg.conn.created` / `pg.conn.closed`（含 stale 淘汰、校验失败丢弃、归还丢弃、`Clear/Close` 丢弃数）/ `pg.conn.failed`、`pg.conn.connect_us`（hist，us，包住建连全阶段）、`pg.session.init_failed`（`Connection::Create` 新增 `bool* session_init_failed` 出参：会话五条 SET 阶段失败 / 超时 → true）、`pg.pool.acquire_waits`（进入等待步骤）、`pg.pool.acquire_timeouts`（`Acquire` 以 `UV_ETIMEDOUT` 失败时一次）、`pg.pool.cooldown`（gauge 0/1：`53300` 置 1，冷却到期后下次 `Acquire` 或 `Close` 清 0） |
| `PgPoolPort`（`include/uvpp/pcdn/resource/pg_port.h` + `src/pcdn/resource/pg_port.cc`） | 整体在 `#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES` 内，`final : PgCommandPort`，`explicit PgPoolPort(store::postgres::Pool&)`；`Query(sql, params)`：文本参数透传、空参数 `std::string_view{}`（`data()==nullptr`）→ `Param::Null()`、`Query::Make` 失败在借连接之前 `UV_EINVAL`、`pool_.Acquire()` → `lease.conn().Execute(query)` → `MapResult` → `co_await lease.Release()`（主错误优先，主成功而 release 失败取 release 错误）。`MapResult`：`size() > 1 → UV_EPROTO`；空结果 → 空 `PgResult`；命令结果 `rows` 为空、`affected_rows = ResultSet::affected_rows()`；行结果逐格 `Value::RawText()`（NULL → `nullopt`）、`affected_rows` 固定 0；`command_tag` 留空。错误码原样透传（SQLSTATE → `SqlErrorCode`，连接类错误连接已被连接层 Poison → 归还路径丢弃）。`cmake/modules/pcdn.cmake` 新增 `UVPP_PCDN_POSTGRES_PORT_SOURCES`，`CMakeLists.txt` 的 `if(UVPP_POSTGRES)` 块接入（`pcdn → store` 允许；`store` 不依赖 `pcdn`） |
| 修复（PG5 遗留） | `Lease::ResetAndReturn` 对 `!healthy()` 的连接原本只 `Poison()+Close()`、**不通知池**，`Pool::total()` 名额永久泄漏（超时作废一条连接后池以为已满，后续 `Acquire` 只会等待/建不出新连接）；改为有池一律 `pool->Return(std::move(conn))`，由 `Pool::Return` 统一判定健康 / 已关闭 / `max_idle` 并 `Close() + --total + WakeOne()`。由 `pg_pool_port.transport_timeout_discards_connection_and_next_query_rebuilds` 暴露并锁定 |
| SQL 导出 | `docs/sql/0001_pcdn_catalog.sql`：从 `PgSchemaSql()` 的 `R"sql(...)sql"` 之间原样抽出（2311 字节，`\n` 开头、`lock_replica (file_id_sha256, block_id);\n` 结尾），P7 已对齐列名 `file_id_sha256` / `block_sha256`；`pg_schema.sql_file_matches_pg_schema_sql_bytes` 逐字节比对（`uvpp_tests` 新增 `UVPP_SOURCE_DIR` 编译宏） |

**测试**（13 条新增 + 1 条从 `test_pg_tx.cc` 抽出的公共 DSN 解析器；全部跑在 `tests/unit/store/fake_pg_server.h` 上、不连库；`PgPoolPort` / 契约测试放 `tests/unit/pcdn/` 以符合层规则 `pcdn → store`）：

| 用例 | 覆盖 |
| --- | --- |
| `pg_client.create_validates_and_executes_with_metrics` | `loop==nullptr` / 池参数非法（`max_total=0`）`UV_EINVAL`；sink 继承进 `options().pool.sink`；`SELECT 1` 得 `1`；计数 `pg.conn.created=1`、`pg.conn.failed=0`、hist `pg.conn.connect_us` / `pg.query.latency_us`、`pg.query.total=1`、`pg.query.rows=1`、`pg.query.affected=0`、gauge `pg.pool.idle=1/total=1`；第二次复用同一条连接（`connections()==1`、validate 发 `SELECT 1`）；`Close()` 后 `idle/total==0`、`pg.conn.closed=1` |
| `pg_client.server_side_timeout_option_is_appended_once` | `conn.options="-c work_mem=4MB"` + `command_timeout=2500ms` → `"-c work_mem=4MB -c statement_timeout=2500"`；已有 `statement_timeout=5000` 保持不动；默认关闭不追加 |
| `pg_client.sql_error_emits_sqlstate_class_and_keeps_connection` | `42P01` → `UV_ENOENT`；`pg.query.errors` 标签 `sqlstate_class=42` 为 1、`pg.query.rows` 只计成功那次；连接回池复用（`connections()==1`） |
| `pg_client.cooldown_gauge_and_failed_acquire_metrics` | `SetStartupError("53300", ...)`：首次失败 `pg.conn.failed=1`、`hist connect_us=1`、gauge `pg.pool.cooldown=1`、`pg.query.errors` 标签 `sqlstate_class=local`；冷却期 `UV_EAGAIN` 且不发起建连（`connections()==0`）、`pg.query.total/errors` 照常计；清错误 + 1.1 s 后成功 `pg.conn.created=1`、cooldown 回到 0 |
| `pg_client.process_counter_deltas_are_reported` | 在 `Client::Acquire()` 上跑事务 `Begin+Commit` → 下一次 `Execute` 上报 `pg.tx.begin=1` / `pg.tx.commit=1` / `pg.tx.rollback=0`；该次结果上故意越界读一次 → 再下一次 `Execute` 上报 `pg.result.oob_access=1`，事务计数不再重复 |
| `pg_pool_port.maps_rows_nulls_and_command_results` | `SELECT 1,'abc',NULL` → `rows=[["1","abc",nullopt]]`、`affected_rows=0`；`INSERT` → `rows` 空、`affected_rows=1`；`DELETE 0` → `affected_rows=0`；参数 `string_view{}` → SQL NULL（回读 `nullopt`）；全程 `connections()==1`、`idle==1/total==1` |
| `pg_pool_port.sql_error_maps_and_connection_returns_to_pool` | `42P01 → UV_ENOENT`、连接健康回池（`idle==1/total==1`）、下一条语句复用同一条连接 |
| `pg_pool_port.query_make_rejects_bad_placeholders_before_acquire` | `SELECT $2::int` 无参 → `UV_EINVAL`，`connections()==0`、`idle==0/total==0` |
| `pg_pool_port.transport_timeout_discards_connection_and_next_query_rebuilds` | `Silent()` + `command_timeout=150ms` → `UV_ETIMEDOUT`；连接被丢弃（`idle==0` **且 `total==0`**，锁定 PG5 名额泄漏修复）；下一条 `SELECT 1` 重建成功（`connections()==2`、`idle==1`） |
| `pg_catalog_contract.fake_pg_command_port_runs_full_contract` | 有状态 `InMemoryPgPort`（按 catalog 的固定 SQL 子集模拟 15 类语句）+ `PgCatalog` 跑 `RunCatalogContract`：资源接入（created `t`/`f`、URL 刷新、改长度 `UV_EINVAL`）、`FindResource` 命中/未知 `nullopt`、`UpdateResourceStatus` 生效/未知 `UV_ENOENT`、`ListResources` 按 digest 升序分页、block 权威（未确认 `confirmed_at` 为缺省或 0、确认时间戳回读 `1700000123`、已确认改 hash `UV_EEXIST`、同 hash 幂等、`ListBlockAuthority` 按 block_id 分页、未知 `nullopt`）、部署任务 upsert / 回读 / 状态更新 / 未知 `UV_ENOENT` / 未知 `nullopt`、投票 `(task_id,node_id)` 唯一（重复 `inserted=false` 且不覆盖原 hash、`ListVotes` 按序）、副本 upsert（全字段 → 清空可选字段并保留 `load=0`）、按 node_id 升序、`DeleteReplica` 生效 / 未知 `UV_ENOENT`、未知 block 空列表 |
| `pg_catalog_contract.real_database_pg_pool_port_runs_same_contract` | `PGTEST_DSN` 门控：`ParseDsnForTest` + `Client`（`max_total=2`、`validate_on_acquire=false`）+ `PgPoolPort` + `PgCatalog` 跑**同一套** `RunCatalogContract`；建表用 `ApplySchema` 把 `PgSchemaSql()` 按 `;` 拆成单条逐条执行（扩展协议不支持多语句）；每次运行用唯一 tag（URL / task_id 带 tag）隔离。本机未设 DSN → 打印 SKIP |
| `pg_schema.sql_file_matches_pg_schema_sql_bytes` | `docs/sql/0001_pcdn_catalog.sql` 与 `PgSchemaSql()` 大小相等且逐字节相等 |
| `pg_bench.real_database_single_connection_select_and_inserts` | `PGTEST_DSN` 门控的 19.5 压测入口：`CREATE TEMP TABLE uvpp_bench` → 单连接 1000 次 `SELECT 1` 计时 → 事务内 500 次参数化 `INSERT`（`$1::int`）计时后 `ROLLBACK`，打印耗时（不做与 pgbench 的比值断言；本机 SKIP） |

`tests/unit/store/pg_test_dsn.h`：把 `ParseDsnForTest` 从 `test_pg_tx.cc` 抽出（`namespace uvpp_test`，支持 libpq URL 与 key=value），`test_pg_tx.cc` 改为 include + `using`。

**实测**（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）：ON 构型 **1269 项 0 失败**（1256 + 13 新增，其中 2 条 `PGTEST_DSN` SKIP）；默认 OFF 构型 **1105 项 0 失败**；`pg_` 过滤 **86 条 0 失败**（2 SKIP）；ASan + UBSan 独立小二进制（`test_pg_{error,result,param,connection,tx,pool,client}.cc` + `test_pg_port.cc` + `test_pg_catalog_contract.cc`，链接加 `-lcrypto -lssl -lz`）**80 项 0 失败、无 ASan/UBSan 报告**（`ASAN_OPTIONS=detect_leaks=0`；`detect_leaks=1` 下 LSan 仍只报既有 `FramePool` 线程本地帧缓存块，非本批新增；ASan 抓到过契约测试里临时 `[&]` lambda 协程的 stack-use-after-scope，已改为具名协程函数）；`check_layers.py` OK（0 new violations / 42 grandfathered）；`check_include_guards.py` **213 头全 `#pragma once`**；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。

**未完成 / 待环境（显式列出）**：

- `PGTEST_DSN` 门控的真库契约与 19.5 bench 已写成用例但本机无 postgres 服务端 → **未实跑**；§19.4 真库集成 1–6、11、13、14 仍**待环境**（与 PG4/PG5 同列）。
- 19.5 性能达标判定（10k `SELECT 1` 同 pgbench 30% 内、批量插入 vs 多值 `INSERT`）：本机无服务端，**未测**，仅提供门控入口。
- `pg.cancel.timeout` 计数分支仍无慢速取消目标（同 PG4/PG5），**未实测递增**。
- `pg.decode.raw_fallback` 只报无标签总数，`oid` 维度未做（进程级计数无该维度）。
- `PgPoolPort` 多结果集 `UV_EPROTO` 分支：假服务端的扩展协议每条 Parse 只回一个结果集，本地造不出，仅代码路径审阅。
- `MetricSink` 的进程级计数增量是进程全局的：同进程多 client 共用一个 sink 会重复计入（单 client 单 sink 精确）。
- P-CDN 侧沿用 `PgCatalog` 的事务型语义仍不在范围（§6 不做清单）。

---

## 7. 验收口径

| 项 | 口径 |
| --- | --- |
| 双构型 | `UVPP_POSTGRES=OFF/ON` 均从零构建通过（ON 在本机 libpq 14.25 上真实编过）；OFF 时 `nm` 无 `uvpp::store::postgres`、链接线无 `-lpq` |
| 异步 | 建连期间 loop 不被阻塞（并发 `SleepFor` 时序用例）；`PQcancel` 只在 `Work` 线程（评审项） |
| 会话参数 | 五条 `SET` 的 SQL 文本单测 + 真库 `current_setting` 断言（真库项标待环境） |
| 纯逻辑 | §19.1–§19.3 全部单测本地通过；ASan + UBSan 干净；`check_layers.py` 0 new violation（含新增 `store` 模块） |
| 真库 | §19.4 的 1–15、§19.5 的 1–2：**有 `PGTEST_DSN` 环境才算通过**；本环境标「待环境」，报告写清门控变量与替代验证方式 |
| 缺陷逃生 | `numeric`/`money` 走 `kRaw` 且有计数；`int8` 溢出走 `kRaw`；越界 `At()` 返回 Null 且 `pg.result.oob_access` 递增 |
| 契约 | `PgCatalog` 在假端口与 `PgPoolPort` 上跑同一套契约测试；`docs/sql/0001_pcdn_catalog.sql` 与 `PgSchemaSql()` 逐字节一致 |
| 评审项 | 无 `strlen(PQgetvalue)`；无 `DISCARD ALL`；无 loop 线程内 `PQcancel`；无重试循环；`Lease` 归还必检 `PQtransactionStatus`；libpq 头只出现在 `src/store/postgres/` 与 `pcdn/resource/pg_port.cc` |

---

## 8. 任务书内容更新（2026-12-26，revision 6 → 8）

线上版本已到 revision 8（源 docx `EFVLd9puxopprVxBNiycn3tTnEb`）。实质变更只有命名回流，无接口、无流程、无验收项改动：

| # | 变更 | 影响章节 |
| --- | --- | --- |
| 1 | `file_digest BYTEA` → `file_id_sha256 BYTEA`（§1.3 需求表、§17.2 语句形态、§17.3 明确不用的写法）；§1.2 分工表同步改称 | §1.2、§1.3、§17.2、§17.3 |

影响与落点：

- 客户端协议与实现（PG1–PG6）不受影响：`Connection`/`Pool`/`Value` 只处理文本参数与结果，参数名与列名由调用方 SQL 决定。
- 数据库列名随之改为 `file_id_sha256` / `block_sha256`（与 PCDN v1 rev60 §5 的 `CREATE TABLE` 一致）；仓库已交付的 `PgSchemaSql()` 与 `pcdn/resource/catalog.h` 仍用 `file_digest` / `block_hash`，由 `PLAN-PCDN` §9 的 **P7（命名与 Redis key 回流对齐）** 统一改掉。PG6 导出 `docs/sql/0001_pcdn_catalog.sql` 必须在 P7 之后或同步进行，不得把旧列名固化进交付文件。
- 任务书头部基线仍写 v5.6.1、「P3 未开始」，与本仓库实况（v5.6.7，P3–P5 已交付）的差异已在 §2-#1 裁决，按原裁决执行，不因 rev8 改变。
