# uvpp Redis 客户端（RESP2）落地计划

来源：《uvpp Redis 客户端（RESP2）实现方案与任务书》v1.0（<https://feishu.doubao.com/docx/CkcNdqU8wozA19xrhsacJMcQn9f>，抓取时 revision 5；2026-12-26 复查为 revision 17，变更见 §8）。
定位：PCDN 资源索引仓库（`PLAN-PCDN` P3）与信令服务层（`PLAN-SIGNALING` v2 的 `RoutingStore` / 账本 / 容量租约）**共同**的存储底座。
本文只记录：归属裁决、与仓库现状的差异、批次排期、不可协商项、风险与验收口径；协议细节、接口签名、用例编号一律以任务书为准，不在此复述。

---

## 1. 归属与边界（已裁决）

| 项 | 结论 |
| --- | --- |
| 位置 | `include/uvpp/store/redis/`（7 个头）+ `src/store/redis/`（4 个实现）+ `tests/unit/store/`（6 个测试） |
| 构建 | `option(UVPP_REDIS ... OFF)`，`target_compile_definitions(... UVPP_HAS_REDIS=1)`；**默认不编译** |
| 依赖 | 零新增第三方。TLS 复用既有 `UVPP_TLS`/`TlsStream`，`UVPP_REDIS=OFF` 时产物中不得出现任何 `uvpp::store::redis` 符号（`nm` 断言） |
| 不放进 | `core`（不是基础类型）、`pcdn::`（不是 PCDN 领域模型）、`core/store.h`（`MetadataStore` 的 Memory/SQLite 是另一件事） |

适配器归属（2026-12-26 与 `PLAN-POSTGRES` 对齐）：`RedisCommandPort` → `store::redis::Connection` 的适配器与 `PgCommandPort` → `store::postgres::Pool` 的适配器都放 `pcdn/resource/`，`store` 层不得反向依赖 `pcdn`（`check_layers.py` 把 `store` 登记为新模块并把 `pcdn → store` 列入依赖集；`include/uvpp/store.h` 为空壳伞头，与 `PLAN-POSTGRES` 共用）。

两份既有 PLAN 的冲突与本次裁决：

| 文档 | 原文 | 处理 |
| --- | --- | --- |
| `PLAN-PCDN` §7.1 | Redis 客户端是独立组件，不进 `pcdn::` | 采用；本次补上落点（`store/redis` + `PLAN-REDIS`） |
| `PLAN-SIGNALING` §12 | 库内不做 MySQL / Redis 客户端 | **已改**为「库内不做业务存储客户端；通用 Redis 客户端以可选插件形式提供，见 `PLAN-REDIS`」 |

自研而非封装 hiredis / redis-plus-plus / Boost.Redis：这些库自带 socket 与事件循环，封装后立刻失去 `Stream`、`TlsStream`、`CancelToken`、`Timer` 四样 uvpp 已有能力，剩下的恰好是最小的那块——协议解析。

---

## 2. 与当前仓库的差异与裁决

| # | 项 | 现状 | 裁决 |
| --- | --- | --- | --- |
| 1 | `Deadline` 类型 | `core/cancel.h:142` 的注释示例写着 `Deadline deadline(loop, 500ms)`，**该类型在仓库里不存在**（只有 `core/cache.h` 内部同名函数） | 本模块自带 `redis_timeout.h`（派生 `CancelSource` + RAII 持有 `Timer`），不新增 core 类型；顺手修掉那条注释（R1 内） |
| 2 | 线格式 | `uvpp::util::codec` 提供 `u16_be`/`i64_le`/LEB128 varint/长度前缀分帧 | **不复用**。RESP 长度是十进制 ASCII，`$10` 是 10 字节不是 0x10；独立十进制解析（`to_chars`/手写，禁 locale） |
| 3 | 批量读 | 任务书 §16.3 要求「`MGET` 在多 slot 必 `CROSSSLOT`，批量读降级为 pipeline 的逐条 `GET`」 | 与已交付的 P3 实现一致（`RedisIndex::Run()` 就是按 slot 分组 + 逐 key `GET`）。**这是既有先例，新代码照此写**，评审项：PCDN 侧不出现 `MGET` |
| 4 | 执行抽象 | P3 已定义 `pcdn::resource::RedisCommandPort`（字节级：进整条 pipeline 字节、出原始应答字节）；任务书 §16.1 提出 `RedisExecutor`（`span<const redis::Command>`） | **两者共存、各管一层**：`RedisCommandPort` 保留为最窄端口（测试替身、运维脚本、P3 业务代码都挂它，避免 encode→decode 往返）；`RedisExecutor` 作为 `Connection`/`Lease` 上的薄适配在 R6 提供。P3 业务代码**不**直接依赖 `Connection` |
| 5 | 存储模块 | 已有 `store::MetadataStore`（Memory 默认 + 可选 SQLite） | Redis 不并入 `store.h`，独立子命名空间 `store::redis`；两者都是「可选插件」，处理方式一致 |
| 6 | 单测形态 | `MockStream` 支持 loop 传 null 即全同步 | 协议层单测**不起 loop**（对齐任务书 §19-3）；连接/池/订阅用 `LoopThread` |
| 7 | 定时器旧坑 | `CHANGELOG` 4.x 记录过 `RunAfter` 丢 handle 导致定时器被静默取消 | `Timeout` 必须 RAII 持有 `Timer` 并在协程返回前 `Stop()`；这条写进实现注释 |
| 8 | 本机 Redis | `/usr/bin` 下**无** `redis-server` / `redis-cli`（P3 期间已实测） | 协议层、连接层、pipeline、池、订阅全部用 `MockStream` + `MemoryRedis` + 注入端口验证；任务书 §18.8「真 Redis 集成 / QPS 基线」标为**待环境**，不得写成已通过 |

---

## 3. 批次划分（T0–T9 → R1–R6）

| 批次 | 覆盖任务 | 交付物 | 依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| **R1** ✅ v5.6.5 | T0 | 目录树、`UVPP_REDIS` option、`UVPP_HAS_REDIS`、空实现、测试登记、`cancel.h` 注释修订 | 无 | ON/OFF 双构型构建通过；OFF 时 `nm` 无 `store::redis` 符号；层检查 0 new violation |
| **R2** ✅ v5.6.5 | T1、T2、T3 | `redis_resp.h`（`Command` 编码 + `Reader` 状态机 + `Limits`）、`redis_error.h`（`Classify`）、单测 §18.1/§18.2/§18.3 | R1 | 逐字节比对；每条合法帧的**每个截断前缀**返回 0；五类上限各有拒绝用例；`MOVED`/`ASK` 解析出 slot 与端点；ASan 干净 |
| **R3** ✅ v5.6.6 | T4、T6 | `redis_connection.{h,cc}`、`redis_timeout.h`、握手（AUTH/SELECT/CLIENT SETNAME）、TLS 接线、单测 §18.4 | R2 | 独占 `UV_EBUSY`、`SetReadChunk(1)` 分片重组、四类失败一律 Poison + Close；不发 `HELLO`；`UVPP_TLS=OFF` 时建连返回 `UV_ENOTSUP` |
| **R4** ✅ v5.6.7 | T5 | `Pipeline`、`CommandOutcome`/`BatchResult`、`SlotCache`、单测 §18.5 | R3（只需接口签名，可与 R3 并行起草） | 按条重放、`ASKING` 与重放命令逐字节相邻、`CROSSSLOT` 不重试、`outcomes` 与输入严格同序；**不存在整批重发路径**（评审项） |
| **R5** ✅ v5.7.1 | T7、T8 | `redis_pool.{h,cc}`、`redis_subscriber.{h,cc}`、单测 §18.6/§18.7 | R4 + R3 | 上限/等待/超时/取消/丢弃/`Clear` 全覆盖；订阅态拒 `Execute`；`Reattach` 按内部订阅表重订阅 |
| **R6** ✅ v5.7.2 | T9 | `redis_client.h` 门面、`RedisExecutor` 适配、`MemoryRedis`、PCDN `KeyBuilder` 对接、`metrics::MetricSink` 指标、集成与压测 §18.8/§18.9，并**补做 P3 的真 Redis `SCAN` 验收项** | R5 | 按 rev17 §16.2：`KeyBuilder` 可见 ASCII（`file_index:v1:` + 64 位小写 `file_id_sha256_hex` + `.` + 无前导零 `block_id`；`file_meta:v1:` + `file_id_sha256_hex`）；合法 key 往返，大写 hex、前导零 `block_id`、多一个点号、含空格或换行全部拒绝；`ParseBlockKey` 解码回 32 字节 `file_id_sha256`；`SCAN` 10 万可见 ASCII key 全部可解析；value 与参数二进制安全（含 `0x00` 与 `\r\n`）仍须覆盖；层检查通过；真 Redis 项按 §2-8 标注环境条件 |

与主线的次序：R1/R2 只依赖 core，可与 PCDN 其他批次并行。**PCDN P4/P5 已交付（v5.6.3 / v5.6.4），但索引服务真正接 Redis 连接的那一步仍卡在 R3–R5**：P3 的 `RedisIndex` 只依赖最窄的 `pcdn::resource::RedisCommandPort`（进 pipeline 字节、出应答字节），`RedisCommandPort` 的 RESP2 客户端实现就是 R3–R5；在此之前索引服务只能用进程内假端口（`tests/unit/pcdn/fake_redis_port.h`）验证。信令 v2 的 `RoutingStore` 复用 R5 之后的 `Client`，不另写。

状态（2026-12-26）：**R1、R2 已交付（v5.6.5），R3 已交付（v5.6.6），R4 已交付（v5.6.7），R5 已交付（v5.7.1），R6 已交付（v5.7.2，离线部分；§18.8 真 Redis/QPS 待环境）**；任务书复查已更新到 **revision 17**（见 §8）。R1–R5 的协议、连接、Pipeline、连接池与订阅实现不依赖 key 文本格式，不受 rev17 影响；受影响的只有 R6 的 `KeyBuilder`/`ParseBlockKey`/`SCAN` 验收口径与风险条目的表述。

R1/R2 落地记录：`include/uvpp/store.h` 空壳伞头 + `cmake/modules/store.cmake` + `check_layers.py` 新增 `store` 模块（`pcdn → store` 入依赖集）+ `UVPP_REDIS` option + `UVPP_HAS_REDIS`；协议层 `redis_resp.h`/`redis_error.h` 为 header-only（R1 不需要任何 `.cc`，`UVPP_STORE_REDIS_SOURCES` 暂空，R3 起填）；R2 交付 `Command`/`Reply`/`Limits`/`Reader`/`Classify`，单测 23 项（§18.1 6 条 + §18.2 10 条 + §18.3 4 条 + 3 条裁决项）。裁决：`Command::Encode` 返回 `int`（`UV_EINVAL`）；`Classify` header-only；`HasPending()` 指「帧结束后未消费的字节」。**未达成（随 R3）**：Connection / Pool / Subscriber / Client 与 §18.4–§18.8 真 Redis 项。

R3 落地记录（v5.6.6）：`redis_timeout.h`（RAII `Timeout`：派生 CancelSource + 一次性 Timer；`expired()` 仅认自家
Timer 的 `UV_ETIMEDOUT`）+ `redis_connection.{h,cc}`（`Create`/`Handshake`/`Execute`/`healthy`/`Poison`/`Close`/
`endpoint`/`loop`/`setname_failures` + `Dial` + `TlsOptions`/`DialOptions`）；`UVPP_STORE_REDIS_SOURCES` 首次填入
`redis_connection.cc`。裁决：① `Execute` 检查顺序 `poisoned_||busy_`→`UV_EBUSY`、未握手→`UV_EPROTO`、空命令→`UV_EINVAL`；
② 回复后 `HasPending()` 为真按协议错 `UV_EPROTO` + Poison + Close（防流错位）；③ `Handshake` 不设内部 Timer（归
调用方 connect 预算），AUTH 被拒 `kAuth`→`UV_EACCES` / 其它→`UV_EPROTO`、SELECT 被拒→`UV_EINVAL`、SETNAME 被拒
只计数；④ `Dial` 以 `Tcp::Create`+`ConnectTo` 拨号（不经 Router），可选包 `TlsStream` 并握手，不跑 Redis 握手；
`UVPP_TLS=OFF` + `tls.enabled` 在任何 socket 前 `UV_ENOTSUP`；`TlsOptions::context` 复用调用方的 `TlsContext`；
⑤ `Create` 拒绝无 loop 的 stream（`Timeout` 依赖 loop）；⑥ `Command` 删拷贝保移动（R2 补丁，防 `owned_` 悬垂视图）；
⑦ `DialOptions` 无默认实参（GCC 11 对嵌套聚合 NSDMI 默认实参报错）；⑧ 语料里 `co_await Dial(..., Options{}, ...)` 触发
GCC 11.4 聚合体临时量双析构，一律用具名局部量。单测 19 项（`redis_connection` 17 + `redis_timeout` 2），仅
`UVPP_REDIS=ON` 编译登记；ON+TLS 构型全量 1149 项 0 失败，OFF 构型 1130 项 0 失败，ON+`UVPP_TLS=OFF` 构型
`dial_tls_without_tls_build_returns_enotsup` 实测 `UV_ENOTSUP`；ASan/UBSan 模块 harness 19 项 0 失败（新 TU 与测试 TU
插桩，链接非插桩 Release `libuvpp.a`）。**未达成（随 R4–R6）**：`Pipeline`/重定向（R4）、`Pool`/`Lease`（R5）、
`Subscriber`（R5）、`Client`/`RedisExecutor`/`MemoryRedis`/指标/P3 真 Redis SCAN（R6）、§18.8 真 Redis 项（待环境）。

R4 落地记录（v5.6.7）：按任务书 §4 的 7 头文件清单不拆新头，`CommandOutcome`/`BatchResult`/`PipelineOptions`/
`SlotCache`/`ParseRedirectEndpoint`/`RedirectDialer`/`DirectDialer` 都放进 `redis_connection.h`；
`Connection::Options::pipeline` + `Pipeline(commands, token)` / `Pipeline(commands, PipelineOptions, token)` 两个重载；
`Exchange` 重构为 `ExchangeFrames(request, reply_count, timeout)` + `ReplayOn(target, command, with_asking, timeout)`。
裁决：① `PipelineOptions` 在任务书两项之外加 `slots`（`shared_ptr<SlotCache>`）与 `dialer`（`RedirectDialer*`；
空 = 不重放，`-MOVED/-ASK` 作为最终错误回复返回，不猜明文重拨）；② `ParseRedirectEndpoint` 只认 IP 字面量与
`:port` 简写，hostname 不做 DNS（判为不可重放，回复原样返回、不学 slot）；③ 切批按 `EncodedSize()` 累加，
`max_batch_bytes == 0` 不切，单条超限仍单独成批；④ 回复绑定按**到达顺序**（RESP2 无关联 id，不排序）；
⑤ 超出该批回复帧数的多余字节 → `UV_EPROTO` 整批失败 + Poison + Close；⑥ 仅 `-MOVED`/`-ASK` 重放该条：
`MOVED` 可解析即学 slot（即使不重放/额度耗尽），`ASK` 不写表；`ASKING` 与命令编码进同一次写（逐字节相邻）；
`-CROSSSLOT`/`-TRYAGAIN`/`-CLUSTERDOWN`/其它 `-ERR` 不重试；⑦ `max_redirects` 耗尽保留最后一次重定向错误
回复（`error == 0`、`reply.IsError()`）；重放阶段失败（拨号、ASKING 非 `+OK`→`UV_EPROTO`、目标传输错）只该条
`error != 0` 且 `reply` 清空为 `kNil`，目标连接 Poison+Close、本连接保持健康；整批期限到点/父取消 → 整批错误
+ 本连接 Poison+Close；⑧ `moved`/`ask`/`cross_slot` 统计本批观察到的对应错误回复条数；⑨ 同批同端点只 `Open()`
一次并顺序复用，`Pipeline` 结束释放本批打开的连接；目标 == 本连接 `endpoint()` 且健康时在本连接直接重放；
⑩ `DirectDialer` 每次 `Dial + Handshake` 新建（透传 `DialOptions`，TLS 集群由调用方填带 `TlsOptions` 的
`DialOptions`）。测试 `tests/unit/store/test_redis_pipeline.cc` 22 项（§18.5 七条全覆盖 + 链式 MOVED、同目标复用、
无 dialer、hostname 端点、拨号失败隔离、ASKING 被拒、切批、单条超限、守卫/空批/忙、默认重载、DirectDialer 真 TCP
环回、SlotCache、ParseRedirectEndpoint）；ON+TLS 构型全量 1171 项 0 失败；OFF 构型 1130 项 0 失败且 `nm` 无
`uvpp::store::redis`；ASan/UBSan 模块 harness 22 项 0 失败（新 TU + 测试 TU 插桩，链接非插桩 Release `libuvpp.a`）。
**未达成（随 R5–R6）**：`Pool`/`Lease`（R5）、`Subscriber`（R5）、`Client`/`RedisExecutor`/`MemoryRedis`/指标/P3 真
Redis SCAN（R6）、§18.8 真 Redis 项（待环境）、DirectDialer 的 TLS 重定向未另写用例（复用 R3 已验证的 Dial+TLS 路径）。

R5 落地记录（v5.7.1）：`redis_connection.{h,cc}` 增加订阅态钩子（`EnterSubscriberMode`/`subscriber_mode`/
`SubscriberWrite`/`SubscriberRead`），`Execute`/`Pipeline` 在订阅态首行返回 `UV_EBUSY`；`SubscriberRead` 的
超时/取消（`UV_ETIMEDOUT`/`UV_ECANCELED`）不 Poison、保留 Reader 半帧，其余传输/协议错 Poison+Close；新增
`redis_pool.{h,cc}`（`PoolOptions`、move-only `Lease`、`Pool::Create` 4 参及带 `DialOptions` 的 5 参重载、
`Acquire`/`Return`/`Clear`/`Close`/`idle`/`total`；`Acquire` 一次 `acquire_timeout` 预算覆盖等待+拨号+握手+PING
校验，`validate_on_acquire` 失败最多重取一次）与 `redis_subscriber.{h,cc}`（`Message`、`Subscribe`/`Unsubscribe`/
`Ping`/`Next`/`Reattach`；`Reattach` 仅在新连接 Handshake+EnterSubscriberMode 且按内部 `std::set` 订阅表逐条
`SUBSCRIBE` 全部成功后切换）。裁决：① `Pool::Acquire` 先复用 idle，失效/超 idle 淘汰；`validate_on_acquire` 发
`PING` 仅认 `+PONG`，失败 Poison+Close+`--total`+WakeOne，异常重取一次仍失败直接返回该错误；② `Return` 对
closed/不健康/`max_idle==0`/idle 已满直接 Close 并 `--total`；③ `Close` 置 closed、丢 idle、唤醒所有等待者返
`UV_EBUSY`；④ `SubscriberRead` 超时/取消保留连接与半帧；⑤ `Pool::Create` 校验 loop/endpoint/`max_total>=1`/
`max_idle<=max_total`/负超时/db/command_timeout → `UV_EINVAL`。测试新增 `tests/unit/store/test_redis_pool.cc`
（9 项）与 `tests/unit/store/test_redis_subscriber.cc`（7 项），仅 `UVPP_REDIS=ON` 编译登记：上限等待与超时、
取消、租约回收与毒化销毁、PING 校验重取一次/放弃、idle 超时淘汰、`Clear`/`Close` 拒绝、选项校验；订阅确认与
消息载荷、订阅态拒 Execute/Pipeline、`Reattach` 重订阅、断线 EOF、退订/PING/编解码边界、超时保留半帧。
ON+TLS 构型全量 1187 项 0 失败；OFF 构型 1130 项 0 失败且 `nm` 无 `uvpp::store::redis`；`check_layers.py` OK。
**未达成（随 R6）**：`Client`/`RedisExecutor`/`MemoryRedis`/指标/P3 真 Redis SCAN、§18.8 真 Redis 项（待环境）。

R6 落地记录（v5.7.2）：新增 `include/uvpp/store/redis/redis_client.h` + `src/store/redis/redis_client.cc`：`ClientOptions`
（conn/dial/pool/pipeline/sink）与 `Client`（`Create`、`Execute`、`Pipeline`/`Run`、`pool`/`slots`/`options`/
`endpoint`/`idle`/`total`/`Close`）；持有 `Pool` + 共享 `SlotCache` + 内部 `DirectDialer`，默认 `PipelineOptions`
挂接共享 slot 表与 dialer，`-MOVED` 可经内部 dialer 重放到目标端点并学习 slot。`PoolOptions::sink`（可选
`metrics::MetricSink`）接入连接计数：`redis.conn.created/closed/failed/discarded`、`redis.pool.acquire_waits/
acquire_timeouts`；`Client` 上报 `redis.cmd.total`（`op=`）、`redis.cmd.errors`（`kind=`，含 `Classify` 分类）、
`redis.cmd.latency_us`、`redis.pipeline.batches/commands`、`redis.redirect.moved/ask`、`redis.slot.cache_size`、
`redis.pool.idle/total`；sink 为空时全部空操作、热路径无额外分配；`bytes.in/out` 与 pubsub 指标未接线（不做假值）。
新增 `include/uvpp/pcdn/resource/redis_executor.h`：`RedisExecutor` 端口（`Run(span<const Command>, token)`）、
`ConnectionExecutor`、`PoolExecutor`（仅 `UVPP_HAS_REDIS=1`），以及字节级 `ExecutorCommandPort` 适配器（把
P3 `RedisCommandPort::RoundTrip` 的 RESP2 pipeline 解析为 `Command` 交给 `RedisExecutor`，再把 `Reply` 编回
RESP2）；`KeyBuilder` 结构体加入 `redis_index.h`（转发 `BlockKey`/`FileMetaKey`，可见 ASCII 规则与 rev17 一致）。
`Command::Arg(index)` 与 `Reply::Status/Error/Integer/Bulk/Nil/Array` 公开工厂供测试替身使用（线上解码仍只走
`Reader`）。测试新增：`tests/unit/store/test_redis_client.cc`（5 项：选项校验、执行/pipeline/指标/关停、`-MOVED`
经内部 dialer 重放与 slot 学习、`-ERR` 作为值并计 `kind=generic`、取消与关停拒绝）、
`tests/unit/pcdn/test_redis_executor.cc`（8 项：MemoryRedis 二进制安全与 TTL、命令/TTL、Hash/取消、SCAN 分页、
KeyBuilder 边界与拒绝、`RedisIndex` 经 `ExecutorCommandPort` 跑在 `MemoryRedis` 上且无 `MGET`、三种边界摘要
roundtrip、10 万可见 ASCII key SCAN 全部可被 `ParseBlockKey` 解析）、`tests/unit/store/test_redis_integration.cc`
（1 项：真 Redis 集成，需 `UVPP_TEST_REDIS_PORT`，本机无 redis-server 时跳过）。裁决：① `Client::Create` 默认
接管未提供的 `pipeline.slots`/`pipeline.dialer`；`ClientOptions::sink` 同步填入空的 `pool.sink`；② `Pipeline`
失败时对每条命令计 `redis.cmd.errors kind=transport`，结果逐条分类 `Reply::Error`；③ `ExecutorCommandPort`
对非 RESP2 输入返回 `UV_EPROTO`，底层 outcome `error!=0` 以该错误码整体返回；④ 真 Redis 项按 §2-8 标为待环境，
QPS 基线与 `redis-cli --pipe` 对比未执行（不得写成已通过）。ON+TLS 全量 1201 项 0 失败；OFF 构型 1130 项 0
失败且 `nm` 无 `uvpp::store::redis`；`check_layers.py` OK。
**未达成（待环境）**：§18.8 真 Redis 读写/AUTH/SCAN 10 万/QPS 基线/池 64 连接 P99；`redis.bytes.in/out`、
`redis.pubsub.messages` 指标接线；`DirectDialer` 的 TLS 重定向未另写用例（复用 R3 已验证的 Dial+TLS 路径）。

---

## 4. 不可协商项（写死在实现里）

1. **两层错误不混**：传输/协议失败走 `Result::error() < 0`；Redis 的 `-ERR` 一类是**值**（`Reply::Type::kError`）。调用方先看 `Result` 再看 `reply.IsError()`。
2. **超时、取消、协议错、EOF 一律 `Poison()` + `Close()`**：这四种状态下「缓冲里还有半条 reply」无法排除，绝不复用。唯一允许保留连接的是完整的 `kError` 帧。
3. **`MOVED`/`ASK` 按条重放**：`ASKING` 必须与重放命令紧邻（中间不得插任何命令），**禁止整批重发**（会把已成功的写命令再执行一次）。
4. **只实现 RESP2，不发 `HELLO`**：`HELLO 3` 会切到 RESP3 让 v1 解析失败，`HELLO 2` 在 Redis 5 上是未知命令。
5. **二进制安全**：长度一律按字节（`string_view::size()`），禁 `strlen`/`strchr`/`printf("%s")`；`$0` 与 `$-1` 严格区分；请求里不出现 nil。rev17 起 **key 是可见 ASCII**（所以 key 本身没有 `0x00`/`\r` 截断问题），但 **value、参数与 `SCAN` 游标/返回的 key 字节仍是任意字节**，按长度读取的协议能力一条不能少（见 §8）。
6. **上限先判后分配**：`max_bulk_bytes`/`max_array_items`/`max_line_bytes`/`max_depth`/`max_reply_bytes` 全部先判断再分配，禁止按声明长度直接 `resize`。
7. **一个 `Connection` 独占且 loop-affine**：同刻只允许一批命令在途，第二个调用 `UV_EBUSY`；并发由池提供。
8. **订阅复用同一 `Reader`**：RESP2 订阅帧是普通数组，不写第二套解析器；订阅态连接只允许 `SUBSCRIBE`/`UNSUBSCRIBE`/`PING`/`Next`。
9. **`UVPP_REDIS=OFF` 零符号零依赖**；`UVPP_TLS=OFF` 而配置 `tls.enabled=true` 时建连即 `UV_ENOTSUP`，**不得静默降级明文**。
10. **池不跨 loop、`healthy()` 同时校验「握手完成」与「stream 仍 open」**；只判 open 会在 TLS 未握手时放行。
11. **PCDN 侧不使用 `MGET`**、key 不加 hash tag（与 `PLAN-PCDN` §7.4-3、§7.4-9 同一条约束的两面）。
12. **`TRYAGAIN`/`CLUSTERDOWN` 不在客户端内重试**：客户端内无界重试会把抖动放大成风暴，重试策略归调用方。

---

## 5. 风险（含本仓库实证）

1. **GCC 11.4 协程缺陷会直接命中本模块的写法**：`co_await f(T{a, b})` 中聚合体临时量的析构被执行两遍（P3 期间用十行纯 `<coroutine>` 代码复现，GCC 12+/Clang 不复现，ASan 报 double-free，见 `CHANGELOG` 5.6.2）。本模块高频出现 `co_await conn->Execute(Command::Of({"GET", key}))` 这类写法，**实现时必须先验证 `Command::Of(...)` 的返回值临时是否安全**；不安全就一律落成具名局部量。这是 R2/R3 的准入检查项，不是可选项。
2. **真 Redis 缺席**：本环境无 `redis-server`/`redis-cli`，任务书 §18.8 的集成与 QPS 基线无法执行。替换口径：`MockStream`（连接层）+ `MemoryRedis`（语义层）+ 直接喂字节（协议层）；真机项一律标「待环境」，不计入已验收。
3. **`MGET` 在多 slot 必 `CROSSSLOT`**（§2-3）：症状是「换个集群就报错」，单机开发期完全看不到。
4. **超时后复用连接**：半条 reply 留在缓冲，后续必然错位，症状是「偶发 `UV_EPROTO`，重连就好」，最难归因。
5. **把 value 当 ASCII 处理**（rev17 修订）：key 已是可见 ASCII hex，不再有 `0x00`/`\r` 截断风险；但 value（TLV、32 字节 `file_id_sha256`）与参数仍是任意字节，任何 `std::string(const char*)` 或 `printf("%s")` 都会在第一个 `\0` 截断。`ParseBlockKey` 反过来要不信任输入：大写 hex、前导零 `block_id`、多一个点号、含空格或换行一律拒绝。
6. **slot 表与池的生命周期**：端点失效时要同时 `Invalidate` 槽位与 `Pool::Clear()`，只做一半会长期连错节点。
7. **Docker/CI 里没有 Redis 也会让「50 条用例」达标却漏掉真实协议差异**（例如 `SCAN` 游标是 bulk 字节、不能转 int）：§18.8 第 4 条必须在有 Redis 的环境补做。

---

## 6. 不做（与任务书 §2.2 一致）

RESP3（`>` push / `|` attribute / `%` map / `~` set / `,` double / `#` bool / `_` null）、`CLUSTER SLOTS`/`CLUSTER SHARDS` 拓扑管理、`MULTI/EXEC`、`EVAL`、阻塞命令（`BLPOP`/`BRPOP`/`WAIT`）、`CLIENT TRACKING` 客户端缓存、哨兵/主从发现、后台 ping 保活线程、客户端内自动重连循环与无界重试。

---

## 7. 验收口径

| 项 | 口径 |
| --- | --- |
| 双构型 | `UVPP_REDIS=OFF/ON` 均从零构建通过；OFF 时 `nm` 无 `uvpp::store::redis` 符号 |
| 单测 | 新增 ≥ 50 条，覆盖 §18.1–§18.7；协议层单测不创建 `Loop` |
| 卫生 | ASan + UBSan 跑 §18.2/§18.4/§18.5；`scripts/ci/check_layers.py` 0 new violation |
| 真 Redis | §18.8 全部条目：**有环境才算通过**；本环境只能给「端口注入 + 假实现」的替代验证，报告里必须写清替代方式 |
| 代码评审项 | 无整批重发路径；PCDN 代码不出现 `MGET`；`ASKING` 紧邻重放命令；`Timeout` RAII |

---

## 8. 任务书内容更新（2026-12-26，revision 5 → 17）

任务书线上版本已到 revision 17（源 docx `CkcNdqU8wozA19xrhsacJMcQn9f`），本文写作时基于 revision 5。语义 diff 后只有两类实质变更，其余为 markdown 排版/编号噪声：

| # | 变更 | 影响章节 | 落点 |
| --- | --- | --- | --- |
| 1 | 命名回流：`file_digest` → `file_id_sha256`（32 字节原始值）；值仍是任意字节 | §3.1 依赖概念、§6 解码器、§22 风险 6、§16.2 | 仅文字与测试注释；R1–R4 代码里的 `Digest`/`file_digest` 形参名不涉及线格式。与 `PLAN-PCDN` §9 的全局改名一起由 P7 处理 |
| 2 | §16.2 KeyBuilder 从「二进制安全」改为「可见 ASCII」：`file_index:v1:` + `file_id_sha256_hex` + `.` + 无前导零 `block_id` 十进制；`file_meta:v1:` + `file_id_sha256_hex`；去掉 `uvpp:` 前缀 | §16.2、§18.8、§22-6、T9 验收 | **仅 R6**：`KeyBuilder`/`ParseBlockKey` 按新公式实现；`ParseBlockKey(std::string_view, file_id_sha256*, uint32_t*)` 把 hex 解回 32 字节；单测改为合法 key 往返 + 大写 hex/前导零/多点/空格换行拒绝；`SCAN` 验收改为 10 万可见 ASCII key 全部可解析 |

对已交付批次与不可协商项的处置：

- R1–R4 不改代码：RESP 解析、连接握手、Pipeline 重定向都按长度处理字节，不关心 key 内容；现有 1171 项单测（ON+TLS）与 1130 项（OFF）继续有效。
- 不可协商项 #5 与风险 #5 已按 rev17 改成「key 可见 ASCII、value/参数仍二进制安全」；协议层能力（二进制 bulk、按长度读取、`0x00`/`\r\n`）不因 key 变 ASCII 而删减。
- R6 的交付判据同步改为上述新口径；P3 的 `RedisIndex` 旧二进制 key 与常量 `uvpp:file-index:v1:` / `uvpp:file-meta:v1:` 在 `PLAN-PCDN` 新增的 P7 批次里改成新 key 与命名，不在本模块内顺手改（`RedisIndex` 属于 `pcdn/resource`）。
