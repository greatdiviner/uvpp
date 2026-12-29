## 5.74.0 — 2026-12-29

### perf(p2p)：ngtcp2 `ack_thresh` 默认 16（批量传输 CPU 降 ~34%）；libuv 改为 `third_party/libuv` submodule

- ngtcp2 默认每收到 2 个 ack-eliciting 包就立即发 ACK，大流量下每两三个数据包就多出一个
  独立的 ACK 报文，每个都要走一遍 owner socket 的写+喂路径。同窗口 A/B（16 MiB、16 KiB 分块、
  5 轮交替）：报文 22 442 → 16 012、wire/pay 1.070 → 1.045、cpu-ms/MiB 11.2 → 7.7
  （吞吐 87.6 → 125.8 MiB/s），相对 picoquic 从 1.5x 提升到 ~1.7x。
  新增 `P2pNgtcp2Options::ack_thresh`（默认 16，0 = ngtcp2 默认 2）；代价是丢包下 ACK 信号变慢，
  小报文/弱网可设回 2。README 双语选型表与 `docs/QUIC-SHARED-SOCKET.md` 第八节同步刷新。
- **libuv 进 `third_party/libuv`**：新增 git submodule 固定到 v1.53.0，`UVPP_LIBUV_PROVIDER=auto`
  在 submodule 存在时直接在树内构建（沿用既有 vendored 分支），未初始化时仍回退 FetchContent；
  `THIRD_PARTY_NOTICES.md` 同步更新。

## 5.73.0 — 2026-12-29

### refactor(quic)：移除 msquic 传输（`uvpp::quic::Client/Server/Session`），QUIC 只保留 P2P 的 picoquic / ngtcp2

- 删除 `include/uvpp/transport/quic.h`、`src/transport/quic.cc`、`tests/unit/transport/test_quic.cc`、
  `examples/transport/quic_echo.cc`，以及 CMake 选项 `UVPP_QUIC` / `UVPP_MSQUIC_ROOT` /
  `UVPP_P2P_QUIC` / `UVPP_P2P_QUIC_DEDICATED_SOCKET`、`msquic::msquic` 导入目标与
  `UVPP_CONFIG_FIND_QUIC` 导出；`UVPP_HAS_P2P_QUIC` 恒为 0。
- `transport_router` 的 `Kind::kQuic` 路由返回 `UV_ENOTSUP`；`signaling_transport` 的 quic 适配器
  同样返回 `UV_ENOTSUP`（信令传输竞争只剩 TLS-TCP，浏览器走 `WssGateway`）；`capabilities` 不再
  上报 `cap::kQuic`。
- README 双语 QUIC 小节改写为"只在 P2P 数据面上"；`THIRD_PARTY_NOTICES.md` 去掉 msquic。
- 全量单测 1240 / 0 failed。

## 5.72.0 — 2026-12-29

### refactor(quic)：移除 xquic 后端；picotls/picoquic/ngtcp2 改为 git submodule 并树内构建；TLS 统一到 OpenSSL 3

- **移除 xquic 后端**（`P2pXquicBackend`、`UVPP_XQUIC*` / `UVPP_BORINGSSL_*` CMake 选项与配置、
  `tests/unit/p2p/test_xquic_backend.cc`、bench 中的 xquic 分支）：三后端横评里 xquic 的 CPU 代价
  是 ngtcp2 的 3.60x（9.9 MiB/s、100.0 ms、无主动路径迁移），保留它只会把 BoringSSL 带进构建。
  `P2pQuicBackend` 只保留 picoquic 与 ngtcp2 两个后端；README 双语选型小节与
  `docs/QUIC-SHARED-SOCKET.md` 同步更新（选型数据保留，xquic 一节标注为已移除）。
- **外部依赖 submodule 化**：新增 `third_party/picotls`（h2o/picotls @ e446233b）、
  `third_party/picoquic`（private-octopus/picoquic @ 88da9a44）、`third_party/ngtcp2`
  （ngtcp2/ngtcp2 @ 5fcdec94）。执行 `git submodule update --init --recursive` 后，uvpp 的 CMake
  默认在树内构建它们（picoquic 的 FetchContent 指向本地 picotls；ngtcp2 的 `lib/ngtcp2_*.c` 加
  `crypto/picotls/picotls.c` + `crypto/shared.c` 由 uvpp 自己的目标编译，`version.h`/`config.h`
  生成到构建树——不直接 `add_subdirectory(ngtcp2)`，因为它与 picotls 的 CMake 都会创建名为
  `check` 的自定义目标）。未初始化 submodule 时保留旧的 `UVPP_PICOQUIC_ROOT` / `UVPP_NGTCP2_ROOT`
  外部前缀回退路径。
- **TLS 统一**：两个 QUIC 后端与 uvpp 自身的 TLS/DTLS 共用同一份 OpenSSL 3——picotls 基于它编译，
  picoquic 直接用 picotls，ngtcp2 走 `libngtcp2_crypto_picotls`；BoringSSL 依赖随 xquic 一起消失。
- KCP 仍保留在 `third_party/kcp` 树内（含我们的补丁，不入 submodule）；protobuf 依然是库内自带的
  proto3 wire 编解码，不引入 libprotobuf。
- `THIRD_PARTY_NOTICES.md` 补 KCP 与三个 QUIC submodule 的条目。

## 5.71.0 — 2026-12-29

### 新增

- **热度汇聚服务：`pcdn::heat::Aggregator`（S4）**：节点上报「看了哪些 piece / 文件、几次、多少字节」
  的增量，服务端幂等去重 → 暂存 → 三窗口半衰滚动 → TopN 投影 → 5 分钟桶落 PG。
  - `include/uvpp/pcdn/resource/heat_aggregate.h` / `src/pcdn/resource/heat_aggregate.cc`（语义层）：
    `Report` / `Roll(now)` / `Top(limit)` / `Stats()`。只依赖 `HeatStaging`（去重、暂存、三窗口、
    分片元数据、TopN、5 分钟桶字节、分片锁）与 `HeatRollupStore`（`WriteBucket / TopAt / History`）
    两个端口；`MemoryHeatStaging` + `MemoryHeatRollup` 是进程内实现，`CreateInMemoryHeatAggregator()`
    一步拿到可跑的 `Aggregator`。
  - 键口径：`HeatKey::Piece(group, index)` / `HeatKey::File(sha256)`，规范文本
    `p:<16 位小写 hex>:<index>` / `f:<64 位小写 hex>`（`EncodeHeatKey` / `ParseHeatKey`，严格反解）；
    不新增第三种 kind。
  - 分数是整数定点（1 hit = `kScoreScale` = 1000 分）：`DecayScore(score, ticks) = score >> ticks`。
  - 三窗口是**质量守恒的阶梯半衰**：暂存排空后进 `z60`（不打折）；每 60 s `z60` 减半、
    流出的一半进 `z300`；每 300 s `z300` 减半、流出的一半进 `z3600`；每 3600 s `z3600` 减半。
    跳拍时一次右移 `ticks` 位补齐。分片默认 16（`ShardOf` = FNV-1a64 % count）。
  - `Report`：空 `node_id` / 某 delta `hits==0 && bytes==0` → `UV_EINVAL`；
    `deltas.size() > max_deltas_per_report`(4096) → `UV_EMSGSIZE`；重复 `(node, epoch, seq)` →
    `duplicate=true, accepted=0`；`Stage` 任一分片失败回滚去重键（`UnmarkReport`）后返回错误。
  - `Roll(now)`：逐分片 `TryLock`（拿不到计 `shards_locked_out` 跳过），顺序为 z3600 tick →
    z300 tick → z60 tick → 排空暂存 → TopN 投影（`top_project_interval_ms`=60 s，取 `z300` 快照
    排序截断到 `top_n_per_shard`=2000）→ 落库（`rollup_period_ms`=300 s，`bucket_ts = now - now %
    period`，`z300` TopN 的 score + 桶内 bytes 累计）→ 写回分片时钟。
  - `RollResult` 的 `shards_rolled / shards_locked_out / drained_deltas / ticks_60s / ticks_300s /
    ticks_3600s / top_projected / rollup_written / rollup_rows` 都是本次调用跨分片合计。
  - `include/uvpp/pcdn/resource/heat_redis_staging.h` / `.cc`（`UVPP_HAS_REDIS`）：
    `RedisHeatStaging::Create(executor, options)`，最窄端口 `HeatRedisExecutor`（`Execute` + `Pipeline`，
    同 `IndexRedisExecutor` 形状）+ `ClientHeatRedisExecutor`；键计划函数 `HeatDedupKey /
    HeatStageKey(prefix, shard, key) / HeatStageIndexKey / HeatWindowKey / HeatMetaKey / HeatTopKey /
    HeatBucketBytesKey / HeatLockKey`。键形 `<p>:dedup:{node}:{epoch}`（SET+SADD+PEXPIRE）、
    `<p>:in:{s}:{key}` + `<p>:ink:{s}`（HASH HINCRBY hits/bytes、TTL、SET 索引）、
    `<p>:z:{60s|300s|3600s}:{s}`、`<p>:meta:{s}`（t60/t300/t3600/top/rollup）、`<p>:top:{s}`、
    `<p>:bkt:{s}`、`<lp>:{s}`（`SET 1 NX PX`）。
  - `include/uvpp/pcdn/resource/heat_pg_rollup.h` / `.cc`（`UVPP_HAS_POSTGRES`）：`PgHeatRollup(pool)`；
    `WriteBucket` 一个桶一个事务逐行 `INSERT ... ON CONFLICT (bucket_ts, kind, key) DO UPDATE SET
    score, bytes, updated_at = now()`（空 rows 不发 SQL，出错回滚）；`TopAt(bucket_ts_ms, kind, limit)`
    按 `score DESC, key ASC`；`History(kind, key_text, from_ms, to_ms)` 闭区间按桶升序。
  - `docs/sql/0002_pcdn_services.sql`：`heat_rollup(bucket_ts, kind SMALLINT(1=piece,2=file), key,
    score, bytes, updated_at, pk(bucket_ts, kind, key))` + 索引 `(kind, bucket_ts DESC, score DESC)`；
    `heat_delta(node_id, epoch, seq, ts, payload JSONB)` 审计表（热路径不写；按天分区留后续）。
  - 伞头 `include/uvpp/pcdn.h` 接入三段（基础 / PostgreSQL / Redis）；`cmake/modules/pcdn.cmake`
    登记 `heat_aggregate.cc`、`heat_redis_staging.cc`、`heat_pg_rollup.cc`。

### 测试

- 新增 `tests/unit/pcdn/test_heat_aggregate.cc`（6 项，OFF 树）：键编解码/严格反解/分片/衰减纯函数、
  上报整请求校验 + 去重幂等 + 暂存失败回滚去重键后可重试、逐拍精确衰减（z60 100000→50000→…→3125、
  z300 →50000、z3600 46875；跳 5 拍 3125→97、z300 28028、z3600 71875）+ TopN 投影 + 落库桶对齐、
  TopN 容量截断 + 分片锁互斥/过期 + 空滚动、`MemoryHeatRollup` upsert/TopAt/History 边界、
  `Create*` 参数校验。
- 新增 `tests/unit/pcdn/test_heat_redis_staging.cc`（3 项，Redis 树，假 `HeatRedisExecutor` 覆盖
  SADD/SREM/PEXPIRE/HINCRBY/HGETALL/HSET/DEL/SMEMBERS/ZADD/ZINCRBY/ZREM/ZRANGE WITHSCORES/SET NX PX）：
  键形与 Stage/Drain、窗口/Top/桶字节/分片锁/元数据、`Aggregator` over `RedisHeatStaging` 端到端
  与内存实现逐拍同值。
- 新增 `tests/unit/pcdn/test_heat_pg_rollup.cc`（4 项，PG 树，假 PG 服务端）：`WriteBucket` 单事务
  + `ON CONFLICT` 子句、出错 `ROLLBACK`、空 rows 不发 SQL、`TopAt` / `History` SQL 形状与行解码。
- 三树全量：OFF 1247 / PG 1476 / Redis 1325 tests，0 failed。
- `python3 scripts/ci/check_layers.py`：0 new violations（42 grandfathered）；
  `python3 scripts/ci/check_include_guards.py`：259 header(s)，全 `#pragma once`。

## 5.70.0 — 2026-12-29

### perf(p2p)：xquic 增加 `ack_frequency` 选项（默认 8）；README 补 QUIC 选型测试

- `P2pXquicOptions::ack_frequency`：收到多少个 ack-eliciting 包后发 ACK。默认 8（0 表示沿用
  xquic 的 2）。空载窗口里 16 MiB 单向流：8 相对 2 报文数 21381 → 16038、cpu-ms/MiB 34.5 → 27.9；
  代价是丢包信号变慢，小报文交互可设回 0。
- `benchmarks/quic_backends.cc`：轮次改为跨后端交替（A B C A B C）取最好一轮，避免宿主机负载漂移
  把不同后端放到不同机器状态上比较。
- `README.md` / `README.zh-CN.md` 新增“QUIC 的两条 UDP 路径与选型测试”小节（逐句对应）：信令走
  msquic 的裸 UDP socket 无额外包头，P2P 数据面与 STUN/KCP 共用 socket、QUIC payload 前加 2 字节
  前缀（magic + 协议类型）；三后端横评结论 ngtcp2 > picoquic > xquic（相对 CPU 1.00x / 1.37x /
  3.60x）。`docs/QUIC-SHARED-SOCKET.md` 第八节同步刷新口径与数据。

## 5.69.0 — 2026-12-29

### 新增

- **浏览器端信令接入：`signaling::WssGateway`（S6b）**：原生客户端信令通道仍是 QUIC / TLS-TCP
  竞争（`SignalingEndpoint` / `SignalingTransportDialer` 不变）；浏览器只能开 WebSocket，
  所以服务端在同一条信令 `Server` 旁边开一个 WSS 入口，把 Upgrade 后的连接注入同一会话层。
  - `signaling_wss.h` / `signaling_wss.cc`：`WssGateway::Create(loop, WssOptions, target)`
    自带一个 `http::Server`（同 Loop，不新增线程），在 `path`（默认 `/ws`）上 `OnWebSocket`；
    `WssOptions{tls, path, subprotocol="uvpp-signal", allowed_origins, max_message_bytes, shutdown_grace}`，
    配了 `tls` 即 `wss://`，空为明文 `ws://`（内网 / 测试）。成功后 `transport::WsStreamAdapter`
    把 `ws::Connection` 包成 `Stream` 交给 `Server::ServeStream()`，一条信令帧 = 一条 binary WS 消息，
    `EncodeFrame` / `FrameReader` / `Envelope` / `allocate_client_id` / `hello` / ACK / 去重 / 离线队列
    全部复用，不另写协议。凭证仍在首条消息里，不进 URL query。
  - `WssGatewayStats{accepted, active, closed, upgrade_failed_origin, upgrade_failed_subprotocol,
    upgrade_failed_handshake}`；拒绝计数由新加的 `ws::Options::on_reject(reason)` 在 4xx 写出前打点。
  - `signaling::Server::ServeStream(std::shared_ptr<Stream>)`：接管已完成 TLS 的字节流跑完整会话
    （跳过 `ServerOptions::tls`），计入 `accepted`，参与 `Shutdown()` 的 `bye` 广播，宽限期到后被强关。
  - `SignalingTransportKind` 增 `kTlsWs = 3`：只是「浏览器会话」种类标记，不进原生客户端竞争。
  - 分层：`signaling` 模块依赖表增 `web`（`signaling_wss.cc` 直接用 `http::Server` / `ws`），
    `MODULES['signaling']` 增 `signaling_wss`；CMake 在 `UVPP_HTTP AND UVPP_TRANSPORT_ADAPTERS`
    时才编译 `UVPP_SIGNALING_WSS_SOURCES`。`UVPP_HTTP=OFF` 构型下头整体 `#if` 不声明。

- **WebSocket 子协议协商（RFC 6455 §4.1）**：`ws::Options::subprotocols`（服务端接受列表：
  按客户端 `Sec-WebSocket-Protocol` 提议顺序选第一个精确命中的并原样回在 101；一个都不命中
  在 101 之前回 400 `UV_EPROTO`）、`ws::Connection::subprotocol()`（协商结果）、
  `ws::HandshakeOptions::require_subprotocol`（浏览器语义：101 没回执即 `UV_EPROTO`，默认 false
  以兼容不实现子协议协商的服务端）；101 回了别的协议值一律 `UV_EPROTO`。

### 测试

- 新增 `tests/unit/signaling/test_signaling_wss.cc`（5 项，`UVPP_HTTP && UVPP_TRANSPORT_ADAPTERS`
  门控）：ws 上浏览器形状全流程（allocate → hello → 0x90 回显 → 重复 request_id 得 `kDuplicate`
  → close，gateway counters 归位）；子协议不符（别的值 / 空）两次都在 101 前被拒且计数；
  Origin 白名单拦外站放行本站；TLS(WSS) 全流程；`WssGateway::Create` 参数校验。
- OFF 树全量 1241 tests / 0 failed（含原有 `ws_client.per_dial_handshake_overrides_the_defaults`，
  其「服务端不实现子协议协商时 dial 仍成功」的语义由 `require_subprotocol=false` 保持）。

## 5.68.0 — 2026-12-29

### 新增

- **`uvpp::pcdn::resource::IndexService`（S3 控制面第三件）**：资源索引更新/查询服务。
  语义层 `IndexService` 与权威 `IndexStore`、投影 `IndexCache`、注册租约端口
  `NodeLeasePort` 分离；内存实现（`MemoryIndexStore` + `MemoryIndexCache`）与
  PG/Redis 实现共用同一套校验、打分、票据与统计逻辑。
  - `IndexService`：`Announce()`、`Withdraw()`、`Lookup()`、`SweepExpiredLeases()`、
    `Repair()`、`Stats()`。
  - 三条硬语义：**PG 权威、Redis 投影**（投影未命中回源并回填，TTL = min(剩余租约, 5 min)）；
    **一次 announce 一个事务**（`file_stat` + 全部 `block_replica` 行同事务，投影提交后写、
    失败只标 `projected=false` 不报错）；**租约到期是读时行为**（lookup 永远按
    `lease_expire > now` 过滤，清扫只清理投影）。
  - 校验不静默截断：空 node_id / 空 file 摘要 / `total_size=0` / 显式过期租约 → `UV_EINVAL`；
    单次 > `kMaxBlocksPerAnnounce`(512) 块 → `UV_EMSGSIZE`；`NodeLeasePort` 说不在租 →
    `UV_EPERM`；逐块拒因 `unsupported_hash_algo / zero_hash / block_id_out_of_range /
    duplicate_block` 回在 `AnnounceResult::rejected[]`，其余块照常接收。
  - 查询：负缓存 `miss:{file}`（TTL 1 s）命中直接 `negative_hit`；投影候选任一请求块拿不到
    在租节点就**整单回源**（不做半信半疑的拼接）；每块候选 ≤ `need*3`，返回 ≤ `need`；
    候选打分（RTT × 负载 × 地域 × 热度 × 优先级，全整数 0..1000 桶，跨平台一致）后按
    `score 降 → priority 降 → rtt 升（未知最后）→ load 升 → node_id 升` 排序；有签名器且
    有可调度块时由 `IssueTicket` 签票据。
  - 维护：`SweepExpiredLeases(node, now, batch)` 按节点清单过期投影成员（只动投影，
    权威侧过期由 `DeleteExpired` 负责）；`Repair(sample_size, now)` 抽样比对投影与权威、
    不一致整份重投影，`divergent*1000 > sampled*threshold_permille` 置 `threshold_exceeded`。
  - 打分/键计划全是纯函数：`BlockGroupHex()`（= `XXH64("<file_hex>.<block_id>")` 16 位
    hex，与 `block::GroupOf(bid)` 同算法同输入）、`LeaseMember()/ParseLeaseMember()`、
    `BlockSetKey/FileIndexKey/LeaseKey/MissKey`、`ScoreCandidate/RankCandidates`。
  - 工厂：`CreateIndexService(deps)`、`CreateInMemoryIndex(options)`。
- **Redis 投影 `RedisIndexCache`**（需 `UVPP_REDIS=ON`）：`RedisIndexExecutor` 端口
  （`Execute` / `Pipeline`）+ `ClientIndexRedisExecutor` 包 `store::redis::Client`。
  - 键（前缀 `IndexOptions::key_prefix`，默认 `uvpp:index`）：`<p>:b:{group}` SET（`SADD`/`SREM`/
    `SMEMBERS`）、`<p>:bf:{file_hex}` HASH（`HSET` + `PEXPIRE`）、`<p>:lease:{node}` ZSET
    （member `<file_hex>.<block>`，score 到期 ms；`ZADD`/`ZSCORE`/`ZRANGEBYSCORE`+`ZREM`）、
    `<p>:miss:{file_hex}` STRING（`SET ... PX`，`EXISTS` 判断）。
  - **不加 hash tag `{file}`**（`b:{group}` 被所有文件共用，加 tag 会撕碎副本集；批量走 pipeline）。
  - `Command::Arg()` 只存视图：拼出的键/成员全部先落局部 `std::string` 再构造命令（
    这一处悬垂视图是本批唯一真 bug，单测直接钉住键名）。
- **`PgIndexStore`**（需 `UVPP_POSTGRES=ON`）：复用 0001 的 `block_replica`（同主键）并
  在 0002 追加 `lease_expire / block_sha256 / hash_algo / block_length` 列与
  `file_stat`、`node_load` 两表；`UpsertFile` 单事务写 `file_stat` + 每副本一条
  `block_replica` upsert；`ON CONFLICT` **不覆写**目录侧的 `endpoint_ref` / `state`；
  `lease_expire IS NULL` 的老目录行按"不在租"（`COALESCE(...,0)`）读回；`LoadProfiles`
  用单条 `IN ($1..$n)` 查 `node_load`，缺失节点回默认画像并保持输入顺序。
- **`docs/sql/0002_pcdn_services.sql`**：追加 S3 的 ALTER 与 `file_stat` / `node_load` 表。

### 测试

- `tests/unit/pcdn/test_index_service.cc` 14 项：键计划与枚举文本（含 group 与
  `block::GroupOf` 逐字节对齐、严格反解）、打分与稳定排序、选项校验、announce 整请求
  与逐块拒绝（部分接收 + 覆盖幂等）、注册租约闸门、投影冷→回源→回填→命中→租约过期→
  负缓存→过期回源→`UV_ENOENT`、多节点打分/need 截断/查询块数上限、撤回（部分/全部）、
  票据签发与验签、清扫只动投影、repair 抽样与重投影、无投影层时每次回源。
- `tests/unit/pcdn/test_index_redis_cache.cc` 3 项（`UVPP_REDIS=ON` 构型）：假
  `IndexRedisExecutor` 执行真实键形，断言键名/TTL/成员格式、端到端
  announce→lookup→投影清空回填→repair、Redis 全挂时 announce 仍成功只标
  `projected=false`、`Create` 参数校验。
- `tests/unit/pcdn/test_index_pg_store.cc` 4 项（`UVPP_POSTGRES=ON` 构型，假 PG 服务端）：
  UpsertFile 单事务边界与冲突子句（不碰 `endpoint_ref`/`state`）、Replicas/FileStat
  行解码（hex→bytea、NULL 块哈希、NULL 租约、hash_algo 枚举、按块过滤 SQL）、
  DeleteReplicas/DeleteExpired 的 affected_rows 汇总、SampleFiles 与 LoadProfiles
  的 `IN` 列表与顺序对齐。
- 三棵树：OFF（`UVPP_POSTGRES=OFF`，含 `UVPP_REDIS=OFF`）、PG（`UVPP_POSTGRES=ON`）、
  Redis（`UVPP_REDIS=ON`）全量回归通过。

---
## 5.67.0 — 2026-12-29

### fix(p2p)：三后端同机横评，修 ngtcp2 流控不还额度与 xquic 大块入队尾部滞留

新增 `benchmarks/quic_backends.cc`（`uvpp_bench_quic_backends`，`UVPP_BUILD_BENCHMARKS=ON` 且至少
开一个 QUIC 后端时构建）：picoquic / ngtcp2 / xquic 三个后端同进程、无 socket、经
`Attach().send` → `FeedDatagram()` 互喂，测适配层 + 协议栈本体的 CPU 代价（16 MiB / 16 KiB 分块：
picoquic 21.5 MiB/s·43.0 cpu-ms/MiB，ngtcp2 34.6·28.5，xquic 7.2·138.3；`wire/pay` 1.03–1.07）。
它不是网络基准，数字只在同一台机器同一窗口内横比有意义；细则见 `docs/QUIC-SHARED-SOCKET.md` 第八节。

bench 抓到并修掉两个真 bug：

- **ngtcp2 从不交还流控额度**（`src/p2p/ngtcp2_backend.cc`）：`OnRecvStreamData()` 交付数据后没有调
  `ngtcp2_conn_extend_max_stream_offset()` / `ngtcp2_conn_extend_max_offset()`，发送方在初始窗口
  （单流 256 KiB、连接 1 MiB）用完后永久停住。新增回归测试
  `ngtcp2_backend.bulk_transfer_past_the_initial_flow_control_window`（无修复时读到 262144 字节即死）。
- **xquic 单次入队超过一个流窗口时尾部滞留**（`src/p2p/xquic_backend.cc`）：窗口满的余量留在
  `out` 里，`stream_write_notify` 只调 `Pump()` 而 `Pump()` 原先不调 `FlushOut()`，尾部永远推不出去。
  `Pump()` 在 `xqc_engine_main_logic()` 前后各补一次 `FlushOut()`。新增回归测试
  `xquic_backend.bulk_transfer_queued_in_one_call_drains_to_the_end`（2 MiB 单次入队）。

全量单测 1220 / 0 failed。

## 5.66.0 — 2026-12-29

### feat(p2p)：xquic 成为第三个接上统一 UDP socket 的 QUIC 后端

`P2pXquicBackend`（`include/uvpp/p2p/xquic_backend.h`、`src/p2p/xquic_backend.cc`）与 picoquic、
ngtcp2 同形：**不持有 socket**，入向 `FeedDatagram()`、出向 `Attach().send`，三个实现在同一套
`P2pQuicBackend` 抽象后面可直接换。xquic 的 engine 天然只吃"字节 + 一对地址 + 收包时刻"，
是三家里面最容易接到共享 socket 上的形状。

**隔离方案改成了编译期前缀，不是独立 .so。** libuvpp 是静态库，后端类派生自
`P2pQuicBackend`，把后端放进独立 .so 意味着同一进程两份 `P2pQuicBackend` 类型和两套全局状态，
跨边界返回 `shared_ptr` 属未定义行为。改成 BoringSSL 以 `-DBORINGSSL_PREFIX=UVPP_BSL` 重编
（公开符号全部变成 `UVPP_BSL_*`），xquic 也带同一宏编译：两份 crypto 在同一个静态库里共存，
无 dlopen、无第二份 libuvpp。已用 `nm` 核验（libcrypto.a 有 2595 个 `T UVPP_BSL_*`，
裸 `SSL_*`/`CRYPTO_*` 为空）。

实现层面必须做的取舍（细节见 `docs/QUIC-SHARED-SOCKET.md` 第七节）：

- **角色在创建时固定**：`xqc_engine_create()` 就决定了 client/server，因此
  `P2pXquicOptions` 增加 `server` 字段（服务端必须给证书/私钥）。服务端还必须显式
  `xqc_server_set_conn_settings()`，否则被接受的连接空闲定时器以 0 间隔起算，第一条 Initial 就被超时关掉。
- **`recv_time` 必须是墙钟微秒**：xquic 的 `xqc_monotonic_timestamp` 默认就是 `gettimeofday()`，
  传 0 会让所有定时器算在 1970 年。`set_event_timer` 的 `wake_after` 是同一时钟上的相对微秒，
  对外仍统一暴露微秒的 `NextWakeTimeUs()`。
- **不做 Retry**：P2P 两端都在 NAT 后面，握手前多一个往返不划算，
  `conn_retry_packet_condition_check` 返回 `XQC_FALSE`；同时必须给
  `conn_send_packet_before_accept` 写回调，否则重试包都发不出去。
- **流是推送式的**：数据到了在 `stream_read_notify` 里把 `xqc_stream_recv()` 抽干再唤醒读者；
  写侧 `xqc_stream_send()` 返回 `-XQC_EAGAIN` 表示窗口满，等 `stream_write_notify` 续泵。
- **迁移是反应式的**：xquic 在报文到达时自己做 RFC 9000 §9 路径校验，没有"主动验证新路径"
  的原语，`Migrate()` 因此返回 `UV_ENOTSUP`（fail closed），`stats().path_challenges_sent` 恒 0。
- 客户端发起连接用 `xqc_client_connect()`（声明在 `src/transport/xqc_client.h`，xquic 自己的
  HTTP/3 层也这么用），所以 CMake 多要一个 `UVPP_XQUIC_SRC_DIR`。

踩过的两个致命坑（每个都写了注释并有单测兜住）：`xqc_engine_register_alpn()` 的 `alp_ctx`
会被引擎在销毁时 `xqc_free()`，传 `&impl` 就是让引擎 free 掉后端对象，析构必崩，改成传
`nullptr` 并从连接 user_data 取上下文；`stream_create_notify` 的第二个参数是**流**的 user_data
（对端开的流为 NULL），必须用 `xqc_get_conn_user_data_by_stream()`。另外 BoringSSL 的 `include/`
不能进 uvpp 的 include 路径（会遮蔽 `src/transport/tls.cc` 要的 OpenSSL 3 头）。

新增 `UVPP_XQUIC`（默认 OFF）与 `UVPP_XQUIC_ROOT/INCLUDE_DIR/SRC_DIR/LIBRARY`、
`UVPP_BORINGSSL_INCLUDE_DIR/SSL_LIBRARY/CRYPTO_LIBRARY`；CMake 会 `nm` 探测
libxquic-static.a 里实际编入了哪些拥塞控制（xquic 的 BBR2/RENO/COPA/UNLIMITED 默认全部 OFF），
有就自动放开对应 `cc_algo` 名字。xquic 自己的日志可用 `UVPP_XQUIC_LOG=error|warn|info|debug`
打开（默认关闭）。测试主程序新增崩溃栈打印（无 gdb 的机器上也能定位）。

单测 `tests/unit/p2p/test_xquic_backend.cc` 三个用例：无 socket 握手 + ALPN + 双向流往返、
cap < 1200 fail closed、`Migrate()` 明确拒绝且链路仍可用。**三个 QUIC 后端同编进一个
`uvpp_tests` 二进制：1218 / 0 failed。**

## 5.65.0 — 2026-12-29

### 新增

- **`uvpp::config`（S2 控制面第二件）**：配置中心。语义层 `ConfigService` 与介质层
  `ConfigStore` 分离，内存实现与 PG 实现共用同一套校验、订阅、覆盖解析与回滚逻辑。
  - `ConfigService`：`Publish()`、`Delete()`、`Rollback()`、`CurrentRevision()`、
    `Fetch(since, limit)`、`Get()`、`Snapshot(ns, who)`、`PutOverride()/RemoveOverride()`、
    `Subscribe()/Unsubscribe()`、`Stats()`。
  - 四条硬语义：**PG 权威、Redis 投影**（读者只认 revision）；**一次发布原子**
    （多内容行 + 一条 release 行同事务，读者看不到半个版本）；**回滚是再发布**
    （把旧版本内容作为新 revision 重发，指针不回退，历史只增不改）；**删除也是追加**
    （`config_doc_tombstone`，否则回滚无法重建"那时删掉了这个键"）。
  - `ConfigEntry{ns,key,doc,revision,schema_ver}`，`doc` 是不透明文本（通常 JSON，
    配置中心不解析）；`ConfigSelector{node_ids,zones,roles}` 特异性 `4/2/1/0`，
    覆盖按特异性解析、同级后写者优先、多维度非空时 AND 匹配。
  - 订阅只投 `revision` + 变更/删除键名，**锁外分发**（回调里回查 `Get()` 是标准用法）；
    消费者自己回查，避免"事件里塞整份配置"造成的乱序覆盖。
  - 工厂：`CreateInMemoryConfig()`、`CreateConfigWithStore(store)`、
    `CreatePostgresConfig(pool)`（需 `UVPP_POSTGRES=ON`）。
- **Redis 投影层**：`RedisConfigCache` 装饰器 + `RedisCacheExecutor` 端口（GET / SET PX /
  DEL / PUBLISH），`MakeRedisCacheExecutor(client)` 接真 `store::redis::Client`（需
  `UVPP_REDIS=ON`），`AttachRedisCache(inner, executor)` 是叠加入口（无 executor 时原样返回，
  不套空壳）。
  - 键：`cfg:rev:{ns}`（不过期，作为投影判据）、`cfg:doc:{ns}:{key}`
    （值 `"<revision> <schema_ver>\n<doc>"`，TTL 10 min）、`cfg:chan:{ns}`
    （消息体 `rev <revision> <k1,k2|->`）。
  - **投影可以落后，不能撒谎**：命中后与 `cfg:rev` 比对，文档 revision 低于当前 revision
    视为未命中并回源；投影写失败只降级成"下一次回源"，发布本身仍然成功。
- **`PgConfigStore`（需 `UVPP_POSTGRES=ON`）**：`INSERT ... SELECT MAX(revision)+1 RETURNING`
  在 `(ns, revision)` 主键上形成行锁，并发发布不撞号；`Since/At` 用
  `DISTINCT ON (key) ... ORDER BY key, revision DESC` 在 doc/tombstone 并集上取最新版本；
  `At()` 先查 `config_release` 是否存在，未知 revision 返回 `UV_ENOENT`。
- **参数校验不静默截断**：空批次、重复键、控制字符、`*`(键名保留给模式匹配)、超长
  ns(64) / key(128) / doc(256 KiB) 分别报 `UV_EINVAL` / `UV_EMSGSIZE`；被拒原因计入
  `ConfigStats::rejected`。
- **`docs/sql/0002_pcdn_services.sql`**：`config_release`、`config_doc`、
  `config_doc_tombstone`、`config_override` 四表（S3–S5 的表后续追加到同一文件）。

### 测试

- `tests/unit/config/test_config.cc` 12 项：键计划与值编解码（含多行 JSON 往返、四种坏值）、
  选择器行式往返与未知维度整条拒、覆盖特异性解析（node > zone > role、AND 匹配、
  陌生人退回基线）、`ConfigOptions::Validate`、发布原子与 revision 单调、坏输入不产生半成品、
  删除占 revision + 回滚复活键且是新 revision、`Fetch(since, limit)`、订阅投递与退订
  （`UV_ENOENT` 可观测）、`Snapshot` 应用覆盖、Redis 投影命中/落后回源/删除立刻失效/
  回滚只刷 revision、投影全挂时发布与读仍可用、无 executor 时原样透传。
- 三棵树：`UVPP_POSTGRES=OFF`（OFF）、`UVPP_POSTGRES=ON`（PG + PG 权威单测）、
  `UVPP_REDIS=ON`（投影真实现的编译面）。

---


## 5.64.0 — 2026-12-29

### feat(p2p)：ngtcp2 成为第二个接上统一 UDP socket 的 QUIC 后端

`P2pNgtcp2Backend`（`include/uvpp/p2p/ngtcp2_backend.h`、`src/p2p/ngtcp2_backend.cc`）与
`P2pPicoquicBackend` 同形：**后端不持有 socket**，入向 `FeedDatagram()`、出向
`Attach().send`，两种实现在同一套 `P2pQuicBackend` 抽象后面可以直接换。crypto 走 picotls
（与 picoquic 同一份构建），因为系统 OpenSSL 3.0.2 没有 QUIC 用的 TLS 接口。

实现层面必须做的取舍（细节见 `docs/QUIC-SHARED-SOCKET.md` 第六节）：

- **发送侧自带队列**：ngtcp2 没有 picoquic `add_to_stream` 那样的库内排队，后端自己维护
  `out`/`out_off`/`out_fin`（上限 4 MiB，`out_off` 过 64 KiB 压缩），遇
  `NGTCP2_ERR_STREAM_DATA_BLOCKED` 时先写一轮不带流数据的报文把控制帧送出去，
  `acked_stream_data_offset` 回来再清标志重泵。
- **流显式开**：客户端在握手确认后 `ngtcp2_conn_open_bidi_stream()`（更早会
  `STREAM_ID_BLOCKED`），服务端的流由对端开、经 `stream_open` 回调绑定。
- **入向零拷贝**：`ngtcp2_conn_read_pkt()` 的包是 `const`，不像 picoquic 会原地解头部保护，
  `FeedDatagram()` 直接把调用方的 span 递进去。
- **迁移的本地地址**：ngtcp2 的 precheck 要求本地地址变化才算迁移；本后端不持有 socket，
  本地地址只是记账，因此在会撞上当前路径时合成一个不冲突的端口做路径标识（不 bind 任何东西，
  PATH_CHALLENGE 仍从调用方 socket 出去）。
- **时间戳单位**：ngtcp2 用纳秒，对外仍统一暴露微秒的 `NextWakeTimeUs()`。

初始化顺序上的坑（每条都有单测钉住）：`handshake_properties.additional_extensions` 必须给两个
槽位且第二槽 `UINT16_MAX` 终止；`configure_client_context` 不能省；`client_new` 断言客户端不得
带 `original_dcid`、`server_new` 断言必须带；`get_path_challenge_data` 必须挂上；ALPN 必须由
`on_client_hello` 里调 `ptls_set_negotiated_protocol()` 决定，picotls 不会自己挑。

构建：`-DUVPP_NGTCP2=ON` + `UVPP_NGTCP2_INCLUDE_DIR` / `UVPP_NGTCP2_CRYPTO_INCLUDE_DIR` /
`UVPP_NGTCP2_EXTRA_INCLUDE_DIRS`（构建树里生成的 `version.h`）/ `UVPP_NGTCP2_LIBRARY` /
`UVPP_NGTCP2_CRYPTO_LIBRARY`。默认 OFF，picoquic 与 ngtcp2 可同时开。

单测 `tests/unit/p2p/test_ngtcp2_backend.cc` 三个用例全程无 socket，与 picoquic 那组同形。
全量单测 1201 / 0 failed（含 registry 与 picoquic、ngtcp2 两条 QUIC 后端）。

## 5.63.0 — 2026-12-29

### 新增

- **`uvpp::registry`（S1 控制面第一件）**：节点注册发现。语义层 `Core` 与介质层
  `RegistryStore` 分离，内存实现与 Redis 实现共用同一套语义，避免两份逻辑漂移。
  - `Registry`：`Register()`（返 `lease_epoch`）、`Heartbeat()`、`UpdateStatus()`、
    `Deregister()`、`Get()/List()/ListByRole()`、`Subscribe()/Unsubscribe()`、
    `RunMaintenance()`、`Stats()`。
  - 三条硬语义：**注册即租约**（无永久注册）、**epoch 单调**（旧 epoch 任何写都
    `UV_EPERM`，用来钉死"被 kill 的旧进程复活覆盖新状态"）、**过期是读时行为**
    （`Get/List` 自己过滤，清扫只补事件与回收残留）。
  - `LeaseManager`：一键形态——`Create()` + `Run(token)` 循环心跳，单次失败不退出
    （否则一次 Redis 抖动会让整个集群自杀）；`BeginDraining()` 置 `kDraining`；
    `UV_EPERM` **不自动重注册**（同 `node_id` 双进程会互踢成活锁），只计数。
  - `RegistryNodeProvider`：`signaling::NodeProvider` 的注册中心实现，按角色过滤
    事件，并用本地 id→注册中心 id 映射，两个消费者互删订阅的问题由此消失。
  - `CreateInMemoryRegistry()`（单进程/测试）、`CreateRedisRegistry(client)`、
    `CreateRedisRegistryWithExecutor(executor)`（无 Redis 也能测 Redis 路径）。
- **行式记录编码**：`k=v` 逐行，未知字段整条拒。`ValidateNodeInfo` 在入口禁掉控制
  字符与 `=`/换行，编码简单的前提就是这条校验——不为十几个字段引入 JSON 依赖。
- **命令计划是纯函数**：`PlanPut()/PlanErase()` 产出 argv（HSET 全量 + EXPIRE
  （向上取整 + 1 s 余量）+ SADD nodes + 每角色 SADD `role:<name>`；注销 DEL +
  各 SREM），因此"命令形状"在无 Redis 环境也能断言。
- `RegistryOptions`：`key_prefix`、`events_channel`、`lease_ttl`（15 s）、
  `heartbeat_interval`（5 s）、`maintenance_interval`（3 s）、`max_list_nodes`、
  `max_subscribers`。

### 测试

- `tests/unit/registry/test_registry.cc` 20 项：编码/校验/命令计划、注册与按角色查询、
  重注册抬 epoch 并清旧角色、心跳 epoch 校验、注销清索引、读时过期、维护只发一次
  `kExpired`、**回调里自取消不死锁**（持锁分发会自锁→用例超时）、事件序列
  `registered→draining→deregistered`、`NodeProvider` 角色过滤、`LeaseManager`
  注册/排空/注销与心跳循环、假 Redis 的命令与回放往返。
- 三棵树验证：`UVPP_REDIS=OFF` 全量 1209 项、`UVPP_POSTGRES=ON` 全量 1430 项、
  `UVPP_REDIS=ON` 独立树（含 Redis 路径）全绿。
## 5.62.0 — 2026-12-29

### feat(p2p)：picoquic 成为第一个接上统一 UDP socket 的 QUIC 后端

`P2pPicoquicBackend`（`include/uvpp/p2p/picoquic_backend.h`、`src/p2p/picoquic_backend.cc`）
把 picoquic 挂在既有的 `P2pQuicBackend` 抽象后面：**后端自己不持有 socket**，入向走
`FeedDatagram()`、出向走 `Attach().send`，正好是共享 UDP socket 需要的形状。选 picoquic 而不是
msquic 的原因写在 `docs/QUIC-SHARED-SOCKET.md`：picoquic 的 `picoquic_incoming_packet` /
`picoquic_prepare_next_packet` 天生就是"数据报进、数据报出"，不需要 fork datapath。

构建：`-DUVPP_PICOQUIC=ON` + `-DUVPP_PICOQUIC_ROOT=<prefix>`（或逐个给
`UVPP_PICOQUIC_INCLUDE_DIR`/`UVPP_PICOTLS_*`/`UVPP_PICOQUIC_LIBRARY`）。默认 OFF，不引入新依赖。
picotls 侧的 libcrypto 在链接链上晚于 libpicoquic-core.a 出现一次（静态库左到右解析），CMake
段里已经处理。

同一轮里修掉的三个实现级坑（都有单测钉住）：

- **MTU 口径**：`max_datagram_bytes` 是内层 1200，不是 1198；`Attach()` 对 `< 1200` 的 cap
  直接 `UV_EINVAL` fail closed，不再静默 clamp（`kP2pQuicMaxOuterDatagramBytes = 1202`）。
- **入向递归**：`FeedDatagram` 在 `send` 回调里被对端回调回来时不再递归泵送，而是把数据报放进
  有界队列（1024 条），由 `Pump()` 的批次循环先 `DrainInbound()` 再一次性刨发送——帧深恒定，
  顺带把"N 个收到的包"变成"一次发送突发"。
- **协程参数悬垂**：`Connect`/`Migrate` 的虚函数签名是 `const Endpoint&`，协程帧会把这个引用
  存进帧里，而调用方的临时对象在语句结束就死了。现在这两个入口是普通函数，立刻按值拷一份再交给
  内部协程 `DoConnect`/`DoMigrate`（帧里只有值）。
- 服务端采纳连接句柄：accept 侧没有 `picoquic_create_client_cnx`，`Impl::cnx` 由事件回调第一次
  拿到 `picoquic_cnx_t*` 时填上，否则 `QueueStreamData()` 在服务端恒返回 `UV_ENOTCONN`。
  `peer_endpoint()` 改为优先返回"我们被告知要去的端点"，`Migrate()` 之后立刻反映新地址，而不是
  等 picoquic 校验完 path 再动。

单测 `tests/unit/p2p/test_picoquic_backend.cc` 三个用例全程**无 socket**：两个后端用回调互喂
数据报，跑完 TLS 1.3 握手（ALPN、`tls13_verified`、最大内层报文 ≤ 1200）、双向流数据
（`ping`/`pong!` 往返）、cap < 1200 的 fail closed、以及 `Migrate()`/`Rollback()` 的
`PATH_CHALLENGE` 探针。全量单测 1181 / 0 failed。

## 5.61.0 — 2026-12-29

### docs(p2p)：msquic 能否走统一 UDP socket 的结论与证据

新增 `docs/QUIC-SHARED-SOCKET.md`：结论是不能，除非 fork msquic 的 platform datapath。证据四条
（公开 ABI 里 0 个 datapath 符号、`CXPLAT_UDP_CONFIG` 没有 fd 字段、`datapath_epoll.c` 自己
`socket()/bind()`、非 partitioned 时按 CPU 数建 socket），加上改造点清单与推荐路线（ngtcp2 /
picoquic / quiche 这类不持有 socket 的栈接 `P2pQuicBackend`，msquic 留在专用端口那条线）。

## 5.60.0 — 2026-12-29

### feat(p2p)：数据面外层头从 20 字节压到 2 字节，KCP/QUIC 不再逐包解析公共头

单 socket 上 KCP 与 QUIC 的每个数据报，外层现在只有 `0xA5 | type | payload`。删掉的三样都是
冗余：`body_len`（UDP 数据报边界就是长度）、`session_id`（与 KCP 的 64 位 conv、QUIC 的 CID
重复）、`version`（数据面不需要在线上表达）。1200B 的 QUIC datagram 省 18 字节 = 1.5%，分发
从"memcmp 4 字节 + 解 20 字节头 + 逐类型长度校验"降成"比 1 字节 + 查表"，后端拿到的是已剥壳的
干净 datagram。

判别符取 `0xA5` 不是随手挑的：STUN 首字节上界 `0x3F`（消息类型高两位固定 `00`），QUIC 短头
`0x40..0x7F`（`0x40` 置、`0x80` 清），QUIC 长头 `0xC0..0xFF`（两位都置），而 RFC 9000 判
"`0x80` 置、`0x40` 清"为非法包——`0x80..0xBF` 这段空带是唯一能同时躲开三者（连同 `"UVNP"`
控制面 magic）的取值区间。单测里用三条 `static_assert` 把这个性质钉住了，改判别符会直接编译失败。

配套语义变化：

- `UdpMainSocket::SendPrivate` 遇到数据面类型走 `EncodeUvnpDataPacket`，`session_id`/`flags`
  在网络层不存在；`OnRecv` 先判 STUN cookie、再判数据前缀、最后才认 20 字节控制头。
- 最小可分类长度从 4B 降到 2B：三字节的 `0xA5 0x04 0x00` 就是合法的数据报，20B 门槛只属于
  控制头。
- KCP Hub 与 QUIC 适配器改按内层键归属：适配器不再按 `session_id` 过滤（外层已无此字段），
  一条来自别的连接的数据报由 QUIC 栈按 CID/TLS 密钥丢弃；按源地址过滤会打断迁移，因为
  `PATH_CHALLENGE` 的报文本来就来自新端点。
- `P2pQuicBackendContext::max_datagram_bytes = 1200`：这个值说的是**内层 QUIC 数据报上限**，
  不是路径 MTU。RFC 9000 §14.1 要求客户端第一个 Initial 至少补齐到 1200，任何合规栈都会正好发
  1200，所以后端允许的下限就是 1200；外层 UDP 载荷是 1202（`kP2pQuicMaxOuterDatagramBytes`），
  放进 IPv6 最小路径（1280 - 48 = 1232）仍有余量。早前写的 `1200 - 2 = 1198` 把"数据报上限"
  当成了"路径 MTU"再减一次前缀，结果对任何合规栈都不可满足（真按 1200 路径算，UDP 载荷只有
  1172，连裸 1200 的 Initial 都放不下），后端只能 fail closed。
- 控制面（Binder/Probe/Negotiate/信令）保持 20 字节公共头，它们真的需要 flags（提名/trickle/
  响应/`k_path` MAC）与 `session_id`——短头只给数据面，是按需加字段而非一套头走天下。

单测新增 `p2p_wire.data_prefix_is_two_bytes_and_fails_closed`（逐字节往返、全 256 个类型值
的 fail-closed、判别符空带三条静态断言、空 body、单报上限）与
`p2p_udp.data_prefix_dispatch_is_exact_and_three_bytes_is_the_minimum`（三字节最小报文 + 1000
条随机报文按独立 oracle 核对分发，控制面 sink 全程零命中）。单测 1178 / 0 failed。

## 5.59.0 — 2026-12-29

### fix(web)：`HandleConnection` 登记会话，attached server 的排空/计数/上限才成立

5.58.0 的交接形态漏了一件事：会话表由 `uvpp::Serve` 登记，而 attached server 没有监听器、直接
走 `HandleConnection`，于是 `sessions_` 永远是空的——`connection_count()` 报 0、`max_connections`
不生效、`Shutdown()` 排空 0 条就把 loop 停了（实测 8 条活连接时 `[drain] 0 live`）。

现在 `HandleConnection` 自己 `Add`/`Remove` 并在退出时关闭（`stopping` 时拒绝新连接），`Serve()`
那条路改走内部的 `ServeConnection`（不登记），不会重复计入。同一次实测变成 4 个 worker 各
`[drain] 2 live, 0 forced`、46 ms 退 0——顺带把轮转分发在会话层面钉住了（8 条连接恰好 2/2/2/2）。

单测 1176 / 0 failed。

## 5.58.0 — 2026-12-29

### feat(web)：accept + 轮转交接——治 `SO_REUSEPORT` 治不了的少连接偏斜

4 元组哈希在连接建立时定终身，所以"少而长"的连接会把活压在少数 worker 上（实测 4 worker 上
2 条 keep-alive 是 0/0/2/0，三核全闲）。本轮把可移植的那条修法做进库与示例：

- **`TcpStream::Adopt(Loop*, int fd)`**：在另一个 loop 上接管已连接描述符（`uv_tcp_open` 后
  强制 `TCP_NODELAY`，与 accept 路径一致）。接管前先 `getsockopt` 校验 `SOCK_STREAM` 且地址族
  为 INET/INET6——`uv_tcp_open` 什么都收，普通文件或 AF_UNIX 会被接下去、到 poll 才出问题；
  失败时描述符不归任何人，调用方关闭。
- **`http::Server::Attach(Loop*, ServerOptions)`**：没有监听器的 server（路由、TLS 包装、会话表、
  `Shutdown` 都在），`Serve()` 在它上面只等取消令牌。
- **`Server::HandleConnection`** 从私有改为公开：把一个已 accept 的流交给该 server。
- **`examples/web/distributed_http_server.cc`**：一个监听 socket + 一个 accept loop + N 个只服务
  的 loop，`dup` → `close` → `Post` → `Adopt` 轮转交接；握手先关监听再逐 worker 排空。

实测 4 serving loop：4 条 keep-alive → 1/1/1/1，8 条 → 2/2/2/2；与 reuseport 形态同窗口交替
（16 连接 × 6000 请求 × 3 轮）102.4k / 102.6k / 100.9k 对 99.8k / 101.9k / 97.0k qps，稳态无差别
——交接成本是每连接几微秒。`docs/SCALING.md` 补了"已实现"一节与选型结论：连接多而短用
`reuse_port`，连接少而长用 accept + 轮转交接。

单测 1176 / 0 failed（新增 2 项：跨 loop 交接后由 attach 的 server 正确应答 200；非 socket 描述符
被 `Adopt` 拒绝且不被接管）。

## 5.57.0 — 2026-12-29

### feat(examples)：`SIGUSR1` 打印每 worker 活跃连接 + 偏斜实测写进 `docs/SCALING.md`

把"少连接时哈希会把活全压到一个 worker"从猜测变成数字。两个池化示例都在 `SIGUSR1` 上按 worker
打印活跃连接数（HTTP 走 `connection_count()`，WS 数自己的会话表，两端都只在该 worker 自己的
loop 上读），4 worker 实测：

- 4 条 keep-alive：HTTP 1/1/1/1；WS 8 条时 2/2/2/2 —— 够用；
- 8 条 keep-alive：HTTP 5/1/2/0 —— 已有一核闲置，最忙一核扛 63%；
- 2 条：HTTP 0/0/2/0、WS 0/2/0/0 —— 4 核里 3 个全闲，吞吐上限就是一个核。

原因是结构性的：4 元组哈希在连接建立时定终身，HTTP/1.1 keep-alive 又把一条连接复用到几十万次
请求。`docs/SCALING.md` 记了实测表与两条修法（`SO_ATTACH_REUSEPORT_EBPF` 需 `CAP_BPF`，只覆盖
Linux；"一个 loop accept + `dup`/`uv_tcp_open` 轮转交接"无需权限、Windows 与 AF_UNIX 也能用，
但需要尚不存在的 `TcpStream::Adopt(Loop*, int)` 与"只服务不监听"的 `http::Server`），并说明短期
运维手段是让连接数远大于 worker 数。

`/health` 现在回 `ok worker=<index>`，`curl` 连几次就能看出内核把连接分给了谁。

## 5.56.0 — 2026-12-28

### 新增

- **`p2p::Socket::LocalIpv6()`**（`uvpp/p2p/p2p.h`）：本机可用的 IPv6 源地址（端口 0）。
  v5.53.0 让针孔租约能产出直连候选，但要求调用方自己给出本机 IPv6——真实客户端并不知道
  "这台机器该用哪个地址"，自己遍历网卡是错的（要的是**路由表选中的出口地址**）。取值顺序：
  1. `P2pOptions::bind` 是具体 IPv6（不是 `::`）→ 原样返回（显式绑定的就是它，回环也照旧，
     库不替调用方否决）；
  2. 否则借路由表：建临时 UDP socket 对 IPv6 目标 `connect()` 后读 `getsockname()`，
     **一个包都不发**；
  3. 结果必须是 `kGlobalUnicast` 或 `kUniqueLocal`，链路本地 / 回环 / IPv4-mapped / 文档前缀
     一律 `UV_EADDRNOTAVAIL`（这些地址开针孔没有意义，候选也会被 `BuildPinholeCandidate` 拒掉）。
     没有 IPv6 出口时返回 libuv 负错误码（`UV_ENETUNREACH` / `UV_EADDRNOTAVAIL` …）。
- **`p2p::Socket::MapPinholeAuto(options, token)`**：一键 IPv6 针孔——`ipv6_pinhole = true` +
  本 socket 端口，本机 IPv6 由 `LocalIpv6()` 自动取（`options.upnp_ipv6_internal_client` 已填则
  不覆盖），然后走 `MapPortAuto()`。调用方不再需要自己找地址、自己拼 `port_mapping_request`。
- **`port_mapper_options::ipv6_probe_target`**：探测目标可换（默认 `2001:4860:4860::8888:53`），
  给成非 IPv6 端点 → `UV_EAFNOSUPPORT`；给空则用 `LocalIpv6()` 的默认目标。

### 测试

- `port_mapping_v556` 4 项：显式绑定 `[::1]:0` 原样返回；未绑定时探测"要么给可用地址、要么给
  说得清的负错误码"（本机只有 `fe80::/64`，实测走 `UV_ENETUNREACH`）；`MapPinholeAuto` 先查
  取消令牌（`UV_ECANCELED`）；探测目标给成 IPv4 → `UV_EAFNOSUPPORT` 且不留候选。
## 5.55.0 — 2026-12-28

### fix(kcp)：`reuse_port` 真正映射到 `UV_UDP_REUSEPORT`

`KcpListener::Listen` 过去把 `SocketOptions::reuse_port` 折成 `UV_UDP_REUSEADDR`，全仓
`UV_UDP_REUSEPORT` 只出现在一行注释里。后果是静默的：Linux 上 `SO_REUSEADDR` 就允许第二个 UDP
socket 绑同一端口，于是多 worker 时"绑定成功、健康检查通过"，但内核把该端口的所有报文只交给一个
socket，其余 worker 一条都收不到。现在 `reuse_port` 会同时给出 `UV_UDP_REUSEPORT`，内核按 4 元组
把连接哈希到 worker，KCP 会话在其生命周期内保持同一 4 元组，因而保持同一 worker。

新测试 `kcp_stream.two_listeners_share_one_port_and_both_get_sessions` 钉住这件事：16 个客户端、
两个同端口 listener，断言两边都拿到会话且总数等于 16。把修复 stash 掉重跑，该用例在
`on_first > 0` 上失败——第二个 listener 会话数为 0，正是修复前的线上表现。

`docs/SCALING.md` 新增"哪些 server 有这个形态"：TCP/HTTP/WS 走 `ListenOptions::reuse_port`；
UDP 由调用方传 `UV_UDP_REUSEPORT`；KCP 现在经 `SocketOptions::reuse_port` 生效（`signaling` 的
KCP 通道因此真正可用）；QUIC 不是这个机制（msquic 自持监听与 worker 线程，一进程一个 listener）；
AF_UNIX 的 `PipeListener` 没有 `SO_REUSEPORT`，只能靠句柄交接或每 worker 一条路径。

单测 1170 / 0 failed。

## 5.54.0 — 2026-12-28

### feat(examples)：池化示例优雅排空 + `docs/SCALING.md` + 四形态矩阵脚本

回答"http(s)/ws(s) 的三种水平扩展形态支持吗、还有优化空间吗"，顺便把能立刻修的修了：

- **两个池化示例都能优雅停机了**。`pooled_http_server.cc` 在 `SIGINT`/`SIGTERM` 上给每个 worker
  投递 `Server::Shutdown(grace)`、等它返回后再 `loop->Stop()`（`--grace-ms`，默认 5 秒），实测
  16 条 keep-alive 连接 62 ms 退 0、一条不吭声的连接 443 ms（grace 400 + 43）退 0 并报
  `1 live, 1 forced`。`pooled_ws_server.cc` 原来只有 `sleep(1s)` 死循环、只能被 kill，现在停
  accept、给每个活会话发 close `1001`（`going away`）、等满 grace、再关剩下的，实测 16 个会话
  `7 + 9 going away, 0 forced`，331 ms 退 0。
- **`scripts/scale-matrix.sh`**：同一端口依次起 1×1 / 1×N / N×1 / N×N（N=2），四格各 32,000 请求
  全部 `errors=0`——多进程形态确认可用（`SO_REUSEPORT` 跨进程由内核哈希），但 2 核机上 QPS 列
  不可读，脚本自己会说明。
- **`docs/SCALING.md`**：形态表、"哪些是每 worker 而非每服务"（`max_connections` 是每 worker 语义、
  指标用 `LoopPool::TotalMetrics()`、`ServerOptions::tls` 该传同一个上下文以让票据与缓存跨 worker
  生效）、Windows 无 `SO_REUSEPORT` 的两条替代路，以及按值得做排序的五个缺口（服务级连接预算、
  Windows 主从、`SO_ATTACH_REUSEPORT_EBPF` 治偏斜、跨进程汇总、热重载），并说明为什么不打算做
  工作窃取。

## 5.53.0 — 2026-12-28

### 新增

- **`p2p::BuildPinholeCandidate()` / `UpsertPinholeCandidate()`**（`uvpp/p2p/nat_discovery.h`）：
  IPv6 防火墙针孔（IGDv2 `AddPinhole`）租约的直连候选。针孔只放行"本机 IPv6 + 内部端口"，
  网关不返回外部端点，`mapping_lease::external_endpoint` 为空，过去 `BuildMappingCandidate()`
  对它必然 `UV_EINVAL`——打通了针孔却一个候选都注不出去。候选端点 =
  `{local_ipv6, lease.mapping.internal_port}`，`reachability = kDirectPublic`、
  `transport_mask = KCP|QUIC`（`kTcp` 映射再加 TCP）。地址只认 `kGlobalUnicast` 与
  `kUniqueLocal`：回环、`fe80::/10`、组播、IPv4-mapped、`2001:db8::/32`（分类是 `kOther`）、
  Teredo/6to4/NAT64、IPv4、空端点一律 `UV_EADDRNOTAVAIL`，不产出"看起来公网其实不可达"的候选。
  租约非 `kActive` / 非针孔 / `internal_port == 0` / `id == 0` → `UV_EINVAL`。
  `UpsertPinholeCandidate()` 与 `UpsertMappingCandidate()` 共用同一套去重/覆盖规则。

### 变更

- **`p2p::Socket::MapPortAuto()` 针孔路径收口**：`request.ipv6_pinhole == true` 时，
  `request.internal_client` 与 `options.upnp_ipv6_internal_client` 都为空（或给成 IPv4 字面量）
  会在网关发现/发包之前直接 `UV_EINVAL`；针孔请求不再为填 `upnp_internal_client` 白跑一次
  `LocalIpv4Toward()`；`Map()` 成功与 `on_mapping_updated`（续期）都按 `lease.pinhole` 分流到
  `BuildPinholeCandidate()`，针孔租约现在也会填上 `Socket::port_mapping_candidate()`。
## 5.52.0 — 2026-12-28

### docs(bench)：压缩格按区间记录，并把“压缩库”这半个原因写清楚

同一天晚间的第二窗口把八格重跑了一遍（`sh scripts/bench-regression.sh all`）：HTTP 152.5% /
129.9% / 128.4% / 115.1%（CPU 0.62 / 0.81 / 0.77 / 0.85x），WS 101.4% / 191% / 102.7% / 180%
（1.10 / 0.52 / 1.12 / 0.55x）。结论没变，但压缩同样节俭的两格比下午窗口低，本轮把这件事查清
并写进文档，而不是换一个更好看的数字：

- **不是代码回归**：把仓库退到 `34afcb7`（本轮任何 web 改动之前）按同样 flag 重编，WS+deflate
  格 8.81 / 8.96 / 8.83 µs，与当前二进制的 9.24 / 8.90 / 8.93 在同一窗口交替测得一致。变化
  在我们每消息 6.19 → 8.4 µs `user`（WSS 7.12 → 9.4）上，`sys` 不动，uWebSockets 稳定在
  16–17 µs。这台机器没有 perf、`rdtsc` 又贵到约 1 µs/次，拆不动；README 因此把压缩格按
  **1.8–2.4x** 区间写。
- **压缩库是实打实的一半原因**：同一 WS+deflate 格，zlib-ng 版每消息 **8.97 µs**，不带
  `UVPP_ZLIB_PREFIX`（发行版 zlib 1.2.11）**14.7 µs**，而 uWebSockets 链的是后者。已在
  README 双语同步写明，避免把库的优势当纯算法优势。
- README 中英文各加一节「第二窗口」，逐句对应；`docs/BENCH-E2E.md` 追加同名的窗口漂移小节，
  含上面两组实测。

## 5.51.0 — 2026-12-28

### docs(perf)：两个明文格（WS / WSS）的待办清单，附 4 核机的抓取脚本

WS 明文、WSS 明文的差距都在 `user`（+0.16 / +0.66 µs 每消息，`sys` 我们更低），这台 2 vCPU
机器上没有 `perf`，`rdtsc` 单次又贵到约 1 µs——`UVPP_WS_PROF=1` 会把 WS 回声格从 446k 打到
7.5k qps，即仪表成本约是信号的 60 倍，所以本机的任何 prof 数据都不可用。新增：

- `docs/PERF-NEXT.md`：按“perf 特征信号 → 候选改法 → 风险”排列的四条假设。第一条是写侧批量
  缓冲的 4 KiB 拷贝，并明确写了**不要**再用逐消息 `uv_try_write`（实测 5 倍负收益），正确的
  方向是“所有权批量”：iovec 直接指向读缓冲，靠延长该缓冲生命期到写完成来省掉拷贝，读突发
  时新分配一个缓冲（本机 0.12 次分配/消息）。第三、四条是 WSS 的 BIO 往返与每记录两次
  syscall，含已排除项清单（fd BIO、共享 BIO 对、read_ahead、两段 BIO、预算容量的 sink）。
- `scripts/perf-capture.sh`：在 4 核 + `perf` 的机器上抓两个格，一次只测一个服务端，
  uvpp 与 uWebSockets 在同一窗口内交替，输出 folded 栈与 `perf stat` 计数；没有 `perf` 时
  直接说明原因并以 2 退出。
- TLS 明文块 16 / 32 / 64 KiB 三档实测（schedstat，3 对/档）：**6.507 / 6.403 / 6.72 µs 每消息**，
  两两互在噪声内，故保持 16 KiB（每连接常驻缓冲不被放大），结论写进 `docs/PERF-NEXT.md`。

## 5.50.0 — 2026-12-28

### perf(web)：WS 逐消息零拷贝写实测 5 倍负收益，回退并记入“已排除”

4 KiB echo 每条消息都要把 header + payload `memcpy` 进批量缓冲（约 0.13 µs），看起来是
uWebSockets 领先 0.15 µs/消息的那笔账。于是加了 `Stream::TryWriteParts`（`uv_try_write`
一次两段，短写把尾巴拷进批量缓冲、仍报成功），WS 快路径先试零拷贝、拿不到再回落批量。

实测否掉了它：同一回归脚本、相邻窗口，WS 明文 **445.7k qps / 1.78 µs** → **103.4k / 3.31 µs**；
同窗口 uWebSockets 439.6k → 257.1k（宿主漂移 1.7x），归一后逐消息发送仍差约 **2.5 倍**。
原因是这台机器上一次 syscall 比拷贝 4 KiB 贵，批量合并（0.15 次 `write`/消息）才是关键，
逐消息发送把 16 深流水线的合并全丢了。

所有改动已回退（`TryWriteParts` 不留），结论写进 `docs/BENCH-E2E.md` 的“What has already
been ruled out”表，避免下次再试。同日各格复测（同窗口比值才有效）：HTTP 152.5%、HTTP+gzip
129.9%、HTTPS 128.4%、HTTPS+gzip 115.1%、WS 101.4%、WS+deflate 191%、WSS 102.7%、
WSS+deflate 180%，短连接格 0.96x CPU。

## 5.49.0 — 2026-12-28

### bench：短连接格（一连接一请求）进回归脚本，客户端可切参考实现

`scripts/pair-http.py` 多认一个 `UVPP_CLIENT_REF=1`：换成
`benchmarks/http/connclose.c`（connect / write / 读到 EOF / close，40 行）当客户端，
按需 `cc -O2` 现编到 `/tmp/uvpp-bench-short/connclose`，并在 `gz`/`tls` 打开时直接拒绝
（它只会明文 HTTP）。`scripts/bench-regression.sh http|all` 因此在四格 keep-alive 之后多打
一行「one request per connection」，沿用同一套文档根与 200/长度自检。

- 为什么必须能切：仓库自带客户端的 `--close` 会让同一服务端看起来慢 2 倍（46.3 对 21.4
  µs/连接），而它给出的 syscall、字节、套接字状态与参考客户端一致——详见 `docs/BENCH-E2E.md`
  的 `One request per connection` 与新加的成对效应说明。这一格只按 `cpu_ratio` 判定。
- 最新一次全跑（`sh scripts/bench-regression.sh http`，5 对/格 + 3 对短连接格）：
  HTTP 152.5%（CPU 0.62x）、HTTP+gzip 129.9%（0.81x）、HTTPS 128.4%（0.77x）、
  HTTPS+gzip 115.1%（0.85x）、短连接 **20.00 对 20.89 µs/连接（0.96x，qps 100.7%）**。

## 5.48.0 — 2026-12-28

### docs(bench)：短连接格“多出来的 25 µs”查清了是尺子，不是服务端

同一台 uvpp 服务端，仓库自带 bench 客户端 `--close` 测得服务端 **46.31 µs/连接**，
40 行参考客户端 `benchmarks/http/connclose.c` 只有 **21.35**；而 nginx 在同样两种客户端下是
20.96 / 22.33，不翻倍。本轮把四组对照做完并写进 `docs/BENCH-E2E.md`：

- **收尾方式不是触发点**：读到头 / 读到 EOF / `SO_LINGER 0` 直接 RST / `shutdown(SHUT_WR)`
  半关，服务端分别是 21.78 / 22.11 / 21.61 / 22.83 µs/连接。
- **不是 syscall 更多**：LD_PRELOAD 计数（含字节数）在两个客户端下几乎完全相同——accept4、
  read、write、setsockopt、epoll_ctl 各 1.00/连接，服务端写出 1138.84 B/连接，读入 54 vs 73 B。
  客户端自报的 `bytes/request=73773` 是它的分配统计（对着 nginx 也报 74,098），不是 I/O 字节。
- **不是并发本身**：参考客户端在 8 / 16 / 32 / 64 连接下分别是 21.9 / 21.5 / 21.1 / 22.0
  µs/连接，每连接成本与并发度无关。
- **不是“客户端关得晚”**：让 bench 客户端读到 FIN 再关（生命周期与参考客户端一致）后，服务端
  仍是 45.5 µs/连接；同一时刻 `ss -tan` 下两种客户端的 `TIME-WAIT` 数量也完全相同（2,031 个）。
- **剩下的是成对效应**：uvpp 客户端在 1 / 4 / 16 连接下让服务端付出 25.5 / 36.1 / 46.3 µs/连接
  （随并发放大），但 syscall、字节数、套接字状态三项都与参考客户端一致，只有“这个客户端 +
  这个服务端”这一对会翻倍，nginx 不翻。

结论：短连接格继续用参考客户端判定（CPU 0.96x，服务端路径与并发度无关），这一对效应记为
**未解释**（要在有 `perf` 的机器上才拆得开），不当作服务端回归。`docs/BENCH-E2E.md` 已记
完整四组对照。

## 5.47.0 — 2026-12-28

### p2p：PCP FILTER “整组换过滤”——`BuildPcpFilterReplacement` + `PortMapper::ReplacePcpFilters`（PLAN-PORT-MAPPING §29）

5.45.0 把 FILTER 接进 `PortMapper` 后，“把活动映射的过滤换成另一组”还得调用方自己发一条
新 MAP，并且必须自己记得先放一条 `prefix_length == 0` 的清空项——RFC 6887 §13.3 的 FILTER
是**并集叠加**，只发新过滤只会往上加，不会删旧的。本版把这一步收成公开 API。

- `BuildPcpFilterReplacement(filters)`（`include/uvpp/p2p/port_mapper.h`）：返回
  `{清空项(prefix_length=0, remote_port=0, 空 host)} + filters 原样`；`filters` 为空 = 只有
  清空项，语义是“清掉全部过滤、回到不过滤的映射”。
- `PortMapper::ReplacePcpFilters(std::vector<port_mapping_filter> filters, token)`：
  在**当前活动 PCP 租约**上整组替换过滤，返回新租约。发出的是一条同内部端口、同外部端口、
  同租期请求值的 PCP MAP（`pcp_filters = BuildPcpFilterReplacement(filters)`），所以网关侧
  的映射是“更新”而不是新建；走 `Map()` 复用事件/熔断/自动续期，且带过滤后协议顺序只剩
  PCP、不会回退。拒绝都发生在任何发现/发包之前：无活动租约 → `UV_ENOENT`；活动租约不是
  PCP（NAT-PMP/UPnP/针孔）→ `UV_ENOTSUP`；`allow_pcp_filter == false` → `UV_EACCES`；
  过滤文本/前缀非法 → `UV_EINVAL`。成功后 `Renew()` 沿用新过滤。
- `p2p::Socket::ReplacePcpFilters(filters, token)`：透传到上面；还没 `MapPortAuto` 过 →
  `UV_ENOENT`。
- **测试**（新增 `tests/unit/p2p/test_port_mapping_v547.cc`，4 项）：
  `replacement_builder_prepends_clear`（空列表只剩清空项、两条过滤 → 3 条且首条为清空项）、
  `replace_gate_and_validation`（空闲 ENOENT、闸门关闭 EACCES、坏前缀/坏地址 EINVAL、
  NAT-PMP 租约 ENOTSUP，全部 0 次新 map 调用、失败后旧租约仍 Active）、
  `replace_rewrites_filters_and_renew_release`（假 backend 记录 6 次调用：初始 Map 单条过滤；
  Replace 清空+新两条且沿用外部端口 40000 与租期；Renew 沿用新过滤；`Replace({})` 只剩清空项；
  再 Renew 仍是清空项；Release 的删除 MAP 无过滤）、
  `socket_replace_before_map_is_enoent`（`p2p::Socket` 未建过映射时 `UV_ENOENT`）。
- **本版边界**：仍是假 backend 上的验证；真实网关对 FILTER 替换语义（是“替换”还是“合并”、
  多 FILTER 的并集上限）仍 BLOCKED；“只加一条 / 只删一条”的差量 API 没做——本版只有整组替换。
- **测试去抖**：`tests/unit/p2p/test_port_mapper_v524.cc` 的 `auto_renew_preserves_port_and_emits_lost`
  在 `lost_count > 0` 时立刻断言 `state() == kFailed`，但 `EmitLost` 在回退 `Map()` 之前调用，
  回退未完成时状态是 `kDiscovering`，整机高负载下偶发失败；改为 `WaitFor(lost_count > 0 &&
  state() == kFailed)`，产品代码未动。

## 5.46.0 — 2026-12-28

### perf(web)+fix(bench)：压缩响应不再深拷贝 `Response`；HTTP 四格换用带自检的配对脚本

压缩一条响应时，`Respond` 会把整个 `Response`（headers 向量 + 每个字段两条字符串）复制一份，
只为往里塞 `Content-Encoding` 与 `Vary`——同文件里 `WriteRequest` 早就不这么做了，`ResponseExtras`
/ `ResponseHeadPlan` 的存在本身就是为了让 `Server:` / `Keep-Alive:` 不必改 head。

- `ResponseExtras` / `ResponseHeadPlan` 增 `content_encoding` / `vary`，序列化器在 `Keep-Alive`
  之后追加这两行；`MaybeCompress` 改为返回 `std::optional<ContentCodec>`（不再改 head）；
  `Respond` 去掉 `Response compressed_head`，只带一个 `ResponseExtras`。HEAD 分支仍拷贝（罕见），
  但补写这两行，否则「HEAD 的头必须描述实际会发出去的编码体」这条测试会失败。
- A/B（同一二进制族、交替 4 对，HTTP gzip 1 KiB、16 连接 × 20 000 请求）：每请求 CPU
  12.12 → 11.78 µs（−0.35 µs / −2.9%，`user` 8.39 → 7.95），QPS 71.1k → 73.0k，4 对方向一致。
- `scripts/pair-http.py` 入库：HTTP 单格配对脚本（服务端 cpu0、客户端 cpu1、同窗口交替、
  每线程 `schedstat` + `/proc/<pid>/stat` 拆 user/sys），路径全部走环境变量，并自带文档根目录
  初始化。
- **修一个会让整轮数据作废的坑**：`/dev/shm` 被清空后 nginx 对每个请求回 404，而客户端照样把
  404 计成完成的请求——QPS 看起来很合理，gzip 两格却变成「我们的压缩响应」对「nginx 的未压缩
  错误页」（正是那轮得出「我们的 deflate 更贵 1.12 µs」的原因）。脚本现在每一对之前先请求一次
  `/`，解码后长度不等于 bench body 就拒绝整格；文档根目录也由脚本按 body 重建。
- HTTP 四格重测（5 对/格，MAD 574–1,733 QPS）：**HTTP 158%**（5.99 对 9.93 µs，0.60x）、
  **HTTP+gzip 131%**（11.77 对 14.84，0.79x）、**HTTPS 129%**（9.45 对 12.59，0.75x）、
  **HTTPS+gzip 121%**（14.90 对 18.36，0.81x）；`user` 四格全部低于 nginx（2.62/3.16、
  8.00/8.28、5.59/5.88、10.66/11.25），领先主要来自 `sys`（3.3–4.3 对 6.6–7.1）。
- README 双语、`docs/BENCH-E2E.md` 同步这四格与「怎么读」两段。
- 顺手清掉压缩路径上剩下的三处固定开销：`NegotiateEncoding` 增了一个写入调用方缓冲的重载（
  `std::span<ContentCodec>`，8 条 `Entry` 放栈上，插入排序代替 `stable_sort`），`MaybeCompress`
  改用三元素栈数组，不再为每个响应分配两个 `vector`；`Deflate` 的输出缓冲从 `std::string` 换成
  `DeflateSlot` 里的复用裸缓冲，`std::string::resize(bound)` 原本会在 zlib 覆盖前先把约 1 KiB
  的 bound 全部填零。1 KiB 体上这部分合计 −0.08 µs/请求（4 对均值，方向 2/4，已低于本机分辨
  率）；8 KiB 体上 −0.16 µs（3/4 对方向一致，QPS +0.9%）。留着它的理由是它只减少工作、不新增
  路径，单测 1160 项全过（含 gzip 往返），1 B/1 KiB/64 KiB/300 KiB 逐个 curl 解压验证一致。
- 新增一格此前没量过的场景：**一条连接只跑一个请求**（curl 无会话、健康检查、serverless
  都是这个形状，而八格全是 keep-alive，从不碰 accept 与拆除）。用 `benchmarks/http/connclose.c`
  （入库的 40 行参考客户端：connect/write/读到 EOF/close）交替压：uvpp **21.51 µs/连接** 对
  nginx 22.31（**CPU 0.96x**，QPS 97%——这格在本机是客户端定速，两边都卡在 20k，QPS 不作判定）。
- 该格暴露的第一处开销：`Server::HandleConnection` 每连接都做一次 `getpeername` + 格式化 +
  一次字符串分配，只为 `AccessRecord.peer`，而没有任何 sink 时没人读它。改成只有开了
  access log / 请求日志才解析：中位 22.32 → 21.27 µs/连接，5 对里 4 对方向一致，`user`
  8.75 → 7.50 µs。
- 顺带记一笔方法论：同样这一格用仓库自带的 uvpp 客户端（`--close`）测，会把**服务端** CPU
  报成 40.6 µs/连接（对 nginx 19.7，看起来是 2x 差距），换成参考客户端后同一个服务端只有
  21.5 —— 多出来的 19 µs 是客户端的关闭模式，不是服务端。所以本格以参考客户端为准，uvpp
  客户端的 `--close` 路径在弄清之前不用于服务端 CPU 对比。
- `scripts/bench-regression.sh` 不再依赖某台机器上恰好存在的手工编译产物：WS 客户端按
  `benchmarks/ws/wsc.c` 现编到 `/tmp/uvpp-bench-ws/`（源文件更新即重建，export `WS_CLIENT`
  则不碰），`PIPE` 默认从 1 改成 16（1 测往返延迟、16 测吞吐，同一服务端差 2 倍以上），HTTP
  四格改走 `scripts/pair-http.py`，直接打印带 MAD 的同窗口比值。

## 5.45.0 — 2026-12-28

### p2p：`PortMapper` 接通 PCP `FILTER`（`port_mapping_request::pcp_filters`，PLAN-PORT-MAPPING §27）

上一版（5.42.0）只做到 `nat` 层的线格式与 `Pcp::MapFiltered`；这一版把 FILTER 接到
`PortMapper` 和 `p2p::Socket::MapPortAuto` 的主路径上，调用方不用再自己拿 `Pcp` 发请求。

- **文本形态的过滤条件**（`include/uvpp/p2p/port_mapper.h`）：
  `struct port_mapping_filter { std::string remote_host; std::uint8_t prefix_length = 128;
  std::uint16_t remote_port = 0; }`；`port_mapping_request` 增
  `std::vector<port_mapping_filter> pcp_filters`（只 PCP 能表达，NAT-PMP/UPnP 忽略——
  实际是"带了就不走它们"，见下）；`port_mapper_options` 增 `bool allow_pcp_filter = false`。
  前缀长度仍是线上语义（IPv4 写 `96 + 位数`），`remote_host` 支持 IPv4、裸 IPv6、带方括号
  IPv6；通配地址（`0.0.0.0` / `::`）与空 host 都拒绝，只有 `prefix_length == 0` 的清空项可以留空。
- **闸门在手、且在发现之前**：`pcp_filters` 非空时 `allow_pcp_filter == false` → `UV_EACCES`；
  文本/前缀非法、清空项带端口、`ipv6_pinhole == true` → `UV_EINVAL`；`enable_pcp == false`
  → `UV_ENOTSUP`。四种情况都**不发现、不发包、不调 backend.map**。
- **协议顺序**：带 `pcp_filters` 的请求 `ProtocolOrder()` 只返回 `{kPcp}`，绝不回退
  NAT-PMP / UPnP——"过滤没生效的映射"比"没有映射"更危险。不带 filters 的请求行为不变。
- **转发与生命周期**：`MapWithProtocol()` 把 `pcp_filters` 转成 `PcpFilter` 放进
  `MappingRequest::filters`（`Pcp::Map()` 见到非空 filters 走 `MapFiltered` 的同一道
  `allow_filter` 闸门）；`Renew()` 用 `active_request_` 自动沿用同一组过滤；`Release()` 的
  删除 MAP（lifetime 0）不带 FILTER（RFC 禁止）。
- **编码载具**：`PcpEncodeMap(request, nonce, client)` 改用 `request.filters`（非空时校验
  每条合法且 `lifetime_seconds != 0`，否则返回空串；空 filters 仍是 60 字节普通 MAP）；
  `PcpEncodeMapFiltered()` 仍用显式参数、不看 `request.filters`。`p2p::Socket::Impl::PcpMapPort`
  增按值 `std::vector<nat::PcpFilter> filters` 参数（在 `lifetime != 0` 时才赋给请求）。
- **测试**（新增 `tests/unit/p2p/test_port_mapping_v545.cc`，4 项）：
  `pcp_encode_map_carries_request_filters`（84 字节带两条 FILTER、回读、lifetime 0 空串、
  IPv4 写 24 空串、清空项带端口空串）、
  `port_mapper_filter_gate_and_validation`（默认 EACCES；坏前缀/坏地址/空 host/通配/清空项带端口/
  pinhole 全 EINVAL；PCP 关闭 + NAT-PMP 开启 → ENOTSUP 且 0 次发现 0 次 map；对照：不带
  filters 照常回退 NAT-PMP）、
  `port_mapper_forwards_filters_renew_release`（假 backend 记录三次调用的 `MappingRequest`：
  Map 三条过滤已转成 `PcpFilter`、Renew 沿用同三条、Release 的删除 MAP 无 filters）、
  `pcp_map_with_request_filters_uses_same_gate`（`Pcp::Map(request{filters})` 默认 EACCES，
  开 `allow_filter` 后回环假网关收到 84 字节带 FILTER 的 MAP）。
- **本版边界**：仍是回环假网关 + 假 backend 上的验证；真实网关 / CPE 对 FILTER 的支持与
  EXCESSIVE_REMOTE_PEERS 行为 BLOCKED；"换过滤 = 先 `prefix 0` 再新 filter" 仍需调用方自己拼
  两条（`pcp_filters = {清空项, 新项}` 即可，不另设便捷封装）。

## 5.44.0 — 2026-12-28

### feat(bench,web)：HTTP 侧也能多 worker 了——`--workers N` + `pooled_http_server`

WS 侧早就有一条 `LoopPool` + `SO_REUSEPORT` 的池化路径（`pooled_ws_server.cc`、多 worker 数据
在 `docs/BENCH-E2E.md`），HTTP 侧没有：压测服务只有单 loop，nginx 的多 worker 因此无从对照。

- `benchmarks/io_path.cc` 新增 `--workers N`（默认 1）。`--mode server` 与 `--mode ws-echo` 在
  `N > 1` 时不再走单 loop，而是每个 worker 一个 loop、一个监听器绑在同一端点上，全部 worker
  bind 成功后才开始 serve；`StartServer` / `StartWsServer` 因此多了一个 `reuse_port` 参数。
- 新增 `examples/web/pooled_http_server.cc`：`pooled_ws_server.cc` 的 HTTP 孪生，一个 worker
  一个 `http::Server`、一个路由表、一份计数，`--workers N` 与 `--port` 参数同形状。
- 实测（2 vCPU，16 连接，1 KiB body，不绑核，同窗口交替，3 轮 × 96k 请求的中位）：HTTP 1 worker
  uvpp 60.8k QPS / 每请求 6.91 µs 对 nginx 47.1k / 10.03 µs（129% QPS，0.69x CPU）；2 worker
  uvpp 62.6k / 7.49 µs 对 nginx 49.3k / 12.09 µs（127% QPS，0.62x CPU）。第二个 worker 让 uvpp
  每请求 CPU 涨 8%、nginx 涨 21%；斜率仍不可在本机判定（客户端占掉两个核中的一个）。
- `docs/BENCH-E2E.md` 增补「HTTP on the same shape」小节与验收口径；README 双语在「不止一个核」
  一条里同步示例与 2 worker 数字。

## 5.43.0 — 2026-12-28

### perf(bench)：WS 压测客户端批量化——先修尺子，再重测四格与多 worker

WS/WSS 四格的复核先后两次给出互相矛盾的比值（103% / 292% / 147% / 303%），根因不在服务端而在
`benchmarks/ws/wsc.c`：每帧一次 `write()`、每次回包重新读一遍，客户端每消息约 4.5 µs CPU，
把吞吐卡在 250–270k QPS——量到的是客户端的天花板，不是服务端的容量。

- **客户端**：明文路径把整条 pipeline 用一次 `writev()` 发出（iovec 重复指向同一个预建掩码帧，
  零拷贝），回包走带缓冲的帧解析器（`FrameReader` / `reader_frame` / `reader_fill`），TLS 路径
  仍逐帧 `SSL_write`。客户端每消息 CPU 降到 1.1–2.2 µs（压缩格需链 zlib-ng，系统 zlib 的
  inflate 慢约 4 倍）。
- **四格重测**（5 对交替，16 连接 × 16 深 pipeline，4 KiB，`PIPE=16`）：WS 明文 448,401 对
  uWebSockets 436,646 = **105%**（CPU 1.05x）；WS deflate 136,176 对 55,545 = **243%**（0.39x）；
  WSS 明文 119,298 对 115,264 = **109%**（1.10x）；WSS deflate 118,219 对 52,016 = **226%**（0.43x）。
  两格明文是持平而不是领先（user +0.15 / +1.31 µs，sys 仍低于竞品）；此前 147% 的 WSS 明文是
  旧客户端被压平后的假象。
- **多 worker（LoopPool + SO_REUSEPORT）**：这台 2 vCPU 机器上 WS 回声 4 KiB、32 连接 × 32 深
  pipeline，uvpp 1 worker 446k → 2 worker 509k QPS（+14%），每消息 CPU 持平 1.80 → 1.98 µs，
  两个 worker 的 CPU 分配 53/47；uWebSockets 419k → 469k。2 核上限 ≈ 645k（每消息 1.98 服务端
  + 1.13 客户端 µs），509k 达 79%；真正的斜率判定仍需 ≥4 核。
- README 双语、`docs/BENCH-E2E.md`（新增「The WS client was the ceiling」小节、改写多 worker
  实测小节与基线表 WS 行）、`benchmarks/ws/README.md` 同步更新。

## 5.42.0 — 2026-12-28

### p2p：PCP `FILTER` 选项线格式（RFC 6887 §13.3）+ 受控 `Pcp::MapFiltered`（PLAN-PORT-MAPPING §25）

`pcp_peer_policy::allow_filter` 从"预留字段"变成真的闸门：打开后才允许 MAP 请求携带
FILTER 选项，默认仍是一个包都不发。

- **线上的样子**：一条 FILTER 24 字节——`code=3 | reserved | length=20`，随后
  `reserved | prefix_len | port(2)` 与 128 位远端地址（IPv4 按 RFC 用 `::ffff:0:0/96`
  映射格式编码）。MAP 请求可带多条，按序叠加（并集）；`prefix_length == 0` 的一条表示
  "清空已有过滤器"，所以换过滤 = `{prefix 0, 新 filter}` 两条。
- **前缀长度的口径**：按线上语义写——IPv6 0..128；IPv4 要写 `96 + 前缀位数`（96..128，
  单主机 128、/24 子网 120），写成 24 会被 `PcpFilterValid()` 拒掉。
- **公开 API**（`include/uvpp/p2p/nat.h`）：`PcpFilter{remote, prefix_length, remote_port}`、
  `PcpFilterValid()`、`PcpEncodeFilter()`（24 字节，无效返回空串）、
  `PcpEncodeMapFiltered(request, nonce, client, filters)`（60 + 24*N 字节）、
  `PcpDecodeMapFilters(payload)`（从 MAP 请求/应答按序抽 FILTER、跳过其它选项；截断 /
  长度非 4 的倍数 / FILTER 长度不是 20 → nullopt）。
- **受控入口**：`Pcp::MapFiltered(request, filters, token)`——`allow_filter == false` 时
  `UV_EACCES` 且不发包；`filters` 为空、任一条非法、`lifetime_seconds == 0`（RFC：带 FILTER
  的删除请求回 MALFORMED_OPTION）或 `internal_port == 0` 都 `UV_EINVAL`。`filters` 按值收，
  协程帧自己持有，调用方临时量不会悬空。
- **测试**（新增 `tests/unit/p2p/test_nat_pcp_filter.cc`，3 项）：`filter_codec_layout_and_rules`
  （24 字节布局、IPv6 与 IPv4-mapped 两种地址、"清空 + 新过滤"两条、各项校验与拒绝）、
  `filter_option_parsing_robustness`（跳过未知选项、截断/错长/越界/非 MAP 全 nullopt、
  回显 FILTER 的 84 字节 MAP 应答仍被 `PcpDecodeMap` 接受）、
  `pcp_map_filtered_policy_and_gateway`（回环假网关：默认拒绝 0 包、4 种 EINVAL 0 包、
  合法请求线上就是 84 字节带 FILTER、结果码 13 EXCESSIVE_REMOTE_PEERS → `UV_ENOSPC`）。
- **本版边界**：FILTER 只在回环假网关上验证（真实网关/CPE 对 FILTER 的支持与
  EXCESSIVE_REMOTE_PEERS 行为 BLOCKED）；`PortMapper` / `p2p::Socket` 仍没有把 FILTER
  接到端口映射请求里（调用方要自己拿 `Pcp::MapFiltered`）。
- **顺带修复**（`CHANGELOG.md`）：上游 `786e5b7` 合入时留下的冲突残渣——两行冲突结束标记、
  一个空壳 `## 5.37.0` 标题、重复的 `## 5.38.0` 段——清掉，顺序恢复为
  5.42.0 → 5.41.0 → 5.40.0 → 5.39.0 → 5.38.0 → 5.36.0 …。

## 5.41.0 — 2026-12-28

### perf(ws)：解掩码改为 AVX2/SSE2 宽向量（带运行时派发与长度阈值）

WS 明文是八格里最后一块"QPS 只是略胜、服务器 user 更高"的格子。此前四轮把写侧零拷贝、
每消息 malloc、多余 syscall、awaiter 体积都证伪了，问题是一直没有分桶数据，只能靠配对差值猜。

- **先量后改**：用仓库里已有的 `UVPP_WS_PROF`（rdtsc 分桶，只计不跨 `co_await` 的区间）跑
  4 KiB 回声 32 万条，每消息 user 0.61 µs 里 **`peek`（帧头解析 + 解除掩码）占 0.474 µs**，
  `write`（头组装 + 批次追加）只占 0.173 µs。也就是说差距不在写侧——之前几轮的方向是偏的。
- **单独验证上限**：同一台机器上 4 KiB 原地 XOR，8 字节循环 167.9 ns、SSE2 74.2 ns、AVX2 70.9 ns。
  换实现本身就能省 ~95 ns/消息。
- **实现**：`UnmaskInPlace` 增加 `UnmaskAvx2`（32 字节/轮，掩码 splat 成 256 位）与
  `UnmaskSse2`（16 字节/轮），`__builtin_cpu_supports("avx2")` 解析一次后缓存；`key_offset == 0`
  且长度 ≥ 64 走宽路径，其余（分片续帧的错位掩码、短帧）保持原 8 字节标量循环。非 x86 平台
  编译结果与之前完全一致。
- **结果**（同一套 harness，改前/改后）：`peek` 0.474→**0.329** µs，`sum` 0.646→**0.477** µs；
  配对 `pairbench.sh ws 0 0`：干净窗口 102.9%（user Δ +0.470，MAD 0.010）→ **105.6%**
  （user Δ **+0.310**，MAD 0.060），另一个窗口 107.6%（Δ +0.190，但该窗口 loadavg 1.3、
  绝对值整体掉到 155k，只取比值）。
- **正确性**：新增 `ws.masked_payloads_of_every_size_class_are_unmasked_exactly`，覆盖
  1/7/8/15/16/17/31/32/33/63/64/65/126/127/128/129/1000/4095/4096/4097/65535 共 21 个长度
  （63/64/65 卡宽路径阈值、127/128/129 卡长度编码、大尺寸覆盖 8/16/32 的余数），用二进制帧
  避开 UTF-8 校验掩盖问题；全量 1153 tests / 0 failed。

## 5.40.0 — 2026-12-28

### docs(readme)：按现有模块集合重写介绍；补 2026-12-28 的 WS/WSS 复核数据

- **一句话描述**：`CMakeLists.txt` 的 `DESCRIPTION` 从 "RAII / smart-pointer C++ wrapper around libuv"
  改成 "Coroutine-first C++23 network stack on libuv: transports, HTTP/WebSocket, P2P/ICE, RPC, PCDN,
  observability"——旧描述与 README 的定位自相矛盾。
- **模块集合**：README 与 `README.zh-CN.md` 逐句对应地补上十二个模块与唯一依赖边界
  （`core` / `transport` / `web` / `p2p` / `rpc` / `signaling` / `pcdn` / `store` / `resilience` /
  `observability` / `integrations` / `platform`），并把 `rpc`、`resilience`、`observability`、
  `integrations` 首次写进对外介绍。
- **能力**：覆盖 IPv6 SSDP 发现与 IGDv2 防火墙针孔（`AddPinhole` / 续期 / 释放）、
  `LoopPool` + `UV_TCP_REUSEPORT` 的多核路径与 `pooled_ws_server` 示例、服务层零件（限流/熔断/FEC/质量探测）
  与同 loop 的指标/追踪/S3/Consul/ES/remote-write。
- **竞品对比**：新增「2026-12-28 复核」小节，只放当窗口能判定的 WebSocket 四格——WS 明文 103%
  （CPU 1.06x）、WS deflate **292%**（0.32x）、WSS 明文 **147%**（0.78x）、WSS deflate **303%**（0.33x）；
  并明确记录 HTTP 四格当天因宿主噪声无法判定（`pairbench.sh` 全部返回「噪声过大」，qps MAD 折合最高 66 µs），
  未采用。基准表保留原窗口并单独标注，避免跨窗口比较。

## 5.39.0 — 2026-12-28




### p2p：`PortMapper` 接通 IPv6 防火墙针孔（`port_mapping_request::ipv6_pinhole`），`UniqueID` 纳入续期/释放（PLAN-PORT-MAPPING §23）

上一版 `PortMapper` 只会"跳过"防火墙专属设备，针孔要调用方自己拿 `UpnpIgd` 驱动。本版把针孔收进统一状态机：
一次 `Map()` 得到一份可续期、可释放、可熔断回退的租约。

- **请求两态**（`include/uvpp/p2p/port_mapper.h`）：`port_mapping_request` 增 `ipv6_pinhole`（true = 针孔）、
  `remote_host`、`remote_port`（0 = 通配）、`internal_client`（内网 IPv6，空时取
  `port_mapper_options::upnp_ipv6_internal_client`）。针孔**没有外部端口可协商**，`suggested_external_port`
  被忽略，网关也不返回外部地址，`mapping_lease::external_endpoint` 保持为空——对端要拨的是本机自己的
  全球 IPv6 地址 + `internal_port`。
- **租约带针孔身份**：`Mapping::pinhole_unique_id`（`AddPinhole` 的 `NewUniqueID`）、`mapping_lease::pinhole`
  与 `pinhole_unique_id`，随租约快照进入 `mapping_event` / `mapping_lost_event`。
- **协议顺序**：`ipv6_pinhole` 时 `PortMapper` 只走 UPnP（`WANIPv6FirewallControl`）；PCP 的 IPv6
  针孔/`FILTER` 仍由主 socket（`p2p::Socket`）负责，不经过 PortMapper。设备选择改用
  `FindPinholeDevice()`：要求 `supports_ipv6_pinhole` + `ipv6_firewall_control_url` 非空，命名空间取
  `ipv6_firewall_service_type`（不是 IPv4 MAP 的 `control_url`/`service_type`）。
- **Map 流程**：先 `GetFirewallStatus`——`FirewallEnabled=0` → `UV_EACCES`、`InboundPinholeAllowed=0` →
  `UV_EPERM`（与 `AddPinhole` 的 702/703 同义，省掉一次必败的 AddPinhole）；固件没实现
  `GetFirewallStatus`（非取消错误）不当拦路虎，继续 `AddPinhole`，让网关自己的 701–708 走既有
  `MapUpnpError` 映射。成功则 `internal_port = external_port = 请求端口`，租期按请求值记（应答只带
  `NewUniqueID`）。
- **续期**：`Renew()` 对针孔租约走 `UpdatePinhole(unique_id, lease)`。**704 `NoSuchEntry`（`UV_ENOENT`）不熔断**
  ——那是"这一条针孔被网关清掉了"，不是映射器坏了；UPnP 是针孔唯一的协议，一熔断回退的 `Map()` 永远
  走不到 `AddPinhole`。所以走 `EmitLost → kFallback → Map()` 重新 `AddPinhole` 拿新 `UniqueID`；其他错误
  （超时/拒绝）仍照常熔断。
- **释放**：`Release()` → `DeletePinhole(unique_id)`。
- **测试**（新增 `tests/unit/p2p/test_port_mapping_v536.cc`，5 项）：针孔 Map 的请求序列与命名空间断言
  （假网关对非 `/ctl/Firewall` 路径或非防火墙 namespace 一律回 401，走错命名空间会被直接打出来）；
  入参/状态门（空 `internal_client` 不发包、选项兜底、`UV_EACCES`/`UV_EPERM` 不浪费 AddPinhole、
  `GetFirewallStatus` 不可用不拦路、AddPinhole 708 → `UV_EINVAL`）；`Map → Renew(UpdatePinhole) →
  Release(DeletePinhole)` 全生命周期与 `NewUniqueID/NewLeaseTime` 线格式；续期 704 回退重新 AddPinhole
  拿新 ID 且不再续期/释放成功；设备选择（无防火墙服务的设备 → 针孔 `UV_ENOTSUP` 且不向 IPv4 控制面
  发包；`ipv6_pinhole=false` 永不碰 `/ctl/Firewall`；`enable_upnp=false` → `UV_ENOTSUP`）。
- **文档/版本**：`docs/PLAN-PORT-MAPPING.md`（§23 落地、§24 实测、排期表 v5.36.0 行）、`docs/DESIGN.md`、
  `docs/API-REFERENCE.md`、`include/uvpp/version.h`（5.39.0）。
- **顺带修复**（`include/uvpp/core/detail/sha256_scalar.h` / `sha256_accel.h`）：两个 crypto-off 哈希头用 `#ifndef` 宏守卫，
  而 `scripts/ci/check_include_guards.py` 要求项目头一律 `#pragma once`，CI 因此报违规；改为 `#pragma once`（纯守卫替换，无行为变化）。
- **本版边界**：针孔只在回环假 SOAP 网关上验证；真实运营商 IPv6 网关（DHCPv6-PD 后的 pinhole 行为、
  按来源地址/端口限制的 708、针孔表容量 701）仍待平台验证。PCP `FILTER` 线格式仍未做。

## 5.38.0 — 2026-12-28

### test(sha256)：补 NIST 向量回归，记录 ARM 加速路径的验证状态

新增 `tests/unit/core/test_sha256.cc`（4 项，全量 1147 tests）：

1. `known_vectors_match`：空串、`"abc"`、100 万个 `a` 三个 NIST/FIPS 向量；
2. `padding_and_block_boundaries_match`：55/56/57、63/64/65、119/120 等补齐与分块边界，
   流式不规则切片必须与一次性逐字节一致；
3. `streaming_reuse_after_finish_matches_fresh`：`Finish()` 之后可复用；
4. `accel_self_test_passes_where_platform_claims_support`：宣称支持 SHA-NI / ARM SHA2 的机器
   必须让加速路径通过自检并接管压缩函数。**这条在 ARM CI 上就是加速路径的验收**。

**ARM 路径的验证状态（诚实记录）**：本机用 zig 0.17.1（PyPI wheel）交叉编译
`CompressArmSha2` 成功（`-target aarch64-linux-musl`，产出合法 aarch64 静态 ELF）；
去掉 `target("+crypto")` 后编译立即失败，可确认代码确实生成 SHA2 指令而不是回落标量。
但**运行期仍未验证**：本机无 aarch64 工具链可运行、apt/镜像源不可达（无 qemu），
唯一可用的 PyPI 仿真器 unicorn 的 AArch64 SHA2 仿真不符合规范——同一套仿真装置里
ARM 标量 4 轮与参考实现逐字节一致，而 `vsha256hq/h2q` 的 4 轮结果对不上任何合法语义解释
（2.0.1 与 2.1.4 结果相同，1.0.3 直接缺该指令）。因此 ARM 路径依赖运行期自检兜底：
自检不过即回落标量，"没提速"而不是"摘要错"。验收需在 ARM 真机或 qemu-user 上跑单测。

## 5.36.0 — 2026-12-28

### perf(hash)：crypto-off 下按平台加速 SHA-256（x86 SHA-NI 已实测，ARM SHA2 待验证）

新增 `include/uvpp/core/detail/sha256_accel.h`：标量 / x86 SHA-NI / ARMv8 SHA2 三层，
运行时探测 + **运行自检**后才接管压缩函数。

- **x86 SHA-NI**（`sha256rnds2` + `sha256msg1/msg2`，已在本机 AMD EPYC 9Y24 实测）：
  `__builtin_cpu_supports("sha") && ("sse4.1")` 探测，`#pragma GCC target` 隔离编译。
  1 MiB **220 → 1476 MiB/s**，64 MiB **224 → 1467 MiB/s**（OpenSSL 同机为 1574 / 1655，
  即达到其 89–94%）。
- **ARMv8 SHA2**（`vsha256hq/h2q/su0q/su1q`，`target("+crypto")`）：代码已就位，
  但**本机无 aarch64 工具链与 qemu，未做过编译与运行验证**，故此路径的正确性依赖运行时自检：
  首次使用前用三条已知向量与标量比对，任何不一致就永久回落到标量。
- **自检**：`SelfTest()` 覆盖 1/2/4 个压缩块，逐字节比对；`InstallAccel()` 一次性安装。

crypto-off 构建的 PCDN 场景（未链接 libssl/libcrypto）：

| 场景 | 5.34（标量） | 5.35（SHA-NI） | 提升 |
|---|---|---|---|
| `sha(file_id)` 100 B | 486.3 ns | **122.1 ns** | 4.0× |
| `sha(file_id)` 200 B | 954.3 ns | **209.9 ns** | 4.5× |
| `sha(blockdata)` 64 MiB | 232.1 ms / 276 MiB/s | **46.3 ms / 1382 MiB/s** | 5.0× |

此时 crypto-off 与 crypto-on 的差距只剩约 8%（1382 vs 1534 MiB/s），而加密开启的构建
依然走 OpenSSL，未受影响（crypto-on 复测：`file_id` 100 B 114 ns、64 MiB 1534 MiB/s）。

正确性：x86 加速路径对 OpenSSL 逐字节比对 21 个长度（含 0、55/56/57、63/64/65、119/120、
4096、65536、262144、300000），一次性与随机切片流式各一遍，**0 失配**。
单测：**1138 tests, 0 failed**。


## 5.35.0 — 2026-12-28

### p2p：IPv6 SSDP 发现 + IGDv2 IPv6 防火墙针孔，`gateway_discovery_options` 收成平凡可拷贝（PLAN-PORT-MAPPING §21）

- **IPv6 SSDP 发现**（`include/uvpp/p2p/nat_upnp.h` / `src/p2p/nat_gateway.cc`）：
  - 新增 `kSsdpMulticastIpv6 = "ff02::c"` 与 `kUpnpIpv6FirewallSearchTarget = "urn:schemas-upnp-org:service:WANIPv6FirewallControl:1"`；`SsdpBuildMSearch(search_target, mx_seconds, host_header)` 增加第三参数，空串仍输出 v5.22 的 IPv4 `HOST: 239.255.255.250:1900`（线格式逐字节不变），IPv6 侧传 `[ff02::c]:1900`（IPv6 字面量必须带方括号）。
  - 新增 `IsWanIpv6FirewallServiceType()`（大小写不敏感匹配前缀，`:1`/`:2` 都认）与 `SelectWanIpv6FirewallService()`（跳过无 `controlURL` 的服务；设备没有该服务时返回 `nullptr`）。
  - `ProbeUpnpIpv6()`：bind `AnyIpv6(0)` + `UV_UDP_IPV6ONLY`，组播加入尽力而为，`M-SEARCH` 用防火墙 ST；应答要求 `LOCATION` 与应答方同主机（`SameHostText()`，两端都先 `Endpoint::ParseIpv6(...,0,&e)` 再比较）且解析为 `AF_INET6`，随后拉 description 填 `supports_ipv6_pinhole` / `ipv6_firewall_service_type` / `ipv6_firewall_control_url`。
  - `gateway_discovery_options` 增 `enable_upnp_ipv6`（默认 `true`）、`ssdp_target_ipv6`（默认 `[ff02::c]:1900`）、`ssdp_bind_ipv6`、`ssdp_ipv6_interface`；IPv4/IPv6 两路独立开关。`gateway_device` 增 `supports_ipv6_pinhole` / `ipv6_firewall_service_type` / `ipv6_firewall_control_url`。
  - `PortMapper::FindDevice()` 跳过"防火墙专属"设备（`supports_ipv6_pinhole && ipv6_firewall_service_type == service_type`），避免 IPv4 `AddPortMapping` 打到防火墙命名空间只换回 401。
- **IGDv2 IPv6 防火墙针孔**（`nat_upnp.h` / `src/p2p/nat_upnp.cc`）：`upnp_pinhole_request` / `upnp_firewall_status`；线格式 `UpnpBuildAddPinholeArgs`（六个参数按 IGDv2 §5.A.2.1 的位置顺序）、`UpnpBuildUpdatePinholeArgs`、`UpnpBuildDeletePinholeArgs`、`UpnpBuildGetPinholePacketsArgs`、`UpnpBuildCheckPinholeWorkingArgs`；解析 `ParseUpnpFirewallStatus`（`NewFirewallEnabled`/`NewInboundPinholeAllowed`，兼容省略 `New` 前缀的固件，两个字段都缺 → `UV_EPROTO`）、`ParseUpnpAddPinholeResponse`（`NewUniqueID`）、`ParseUpnpPinholePackets`、`ParseUpnpPinholeWorking`；`UpnpIgd` 增 `GetFirewallStatus` / `AddPinhole` / `UpdatePinhole` / `DeletePinhole` / `GetPinholePackets` / `CheckPinholeWorking`（复用 `PostSoap` 的大小限制、拒 DOCTYPE/ENTITY、超时与取消；空 `internal_client` 直接 `UV_EINVAL`）。错误码 `701→UV_ENOSPC`（针孔表满）、`702→UV_EACCES`（防火墙关着）、`703→UV_EPERM`（策略禁止）、`704→UV_ENOENT`（针孔已被清掉）、`705–708→UV_EINVAL`。
- **`gateway_discovery_options` 收成平凡可拷贝**：唯一的 `std::string ssdp_ipv6_interface` 换成 `char ssdp_ipv6_interface[32]`。原因是 GCC 11.4 在"协程按值参数为非平凡可拷贝类型 + 实参是 prvalue"时会在收尾释放一个错位指针（`free(): invalid pointer` → `SIGABRT`，ASan 定位到协程帧内部），本版的结构体增长把它暴露出来；改成 POD 后参数拷贝退化为 `memcpy`，`nat_gateway` 原有的 prvalue 用例恢复全绿。**约定**：会作为协程按值参数的 options 结构保持平凡可拷贝。
- **测试**（新增 `tests/unit/p2p/test_port_mapping_v527.cc`，5 项）：IPv6 M-SEARCH `HOST` 头与默认线格式不变；防火墙服务识别/选择（含无 `controlURL`、仅 IGDv1）；针孔线格式与四个应答解析（含漏 `New` 前缀、字段全缺）；假 SOAP 网关上的 GetFirewallStatus→AddPinhole→Update→GetPinholePackets→CheckPinholeWorking→Delete 全链路（含请求序列与 `SOAPACTION` 命名空间断言、空 `internal_client` 拦在发包前）；701/702/703/704/705/708 错误码映射与发现选项默认值。
- **文档/版本**：`docs/PLAN-PORT-MAPPING.md`（§21 落地记录含缺陷复盘、§22 实测、排期表 v5.34.0 行）、`docs/DESIGN.md`、`docs/API-REFERENCE.md`、`include/uvpp/version.h`（5.34.0）。
- **实测（Linux x86_64，版本串 `5.34.0`）**：`port_mapping_v527` 5 tests、`port_mapper` 12 tests、`nat_gateway` 5 tests 均 0 failed；ON 全量 1378 tests, 0 failed；OFF 全量 1157 tests, 0 failed。
- **顺带修复**（`tests/unit/signaling/test_signaling_query.cc`）：`offers_rank_and_tickets_verify` 在 `UVPP_HAS_CRYPTO`
  分支里用到 `HmacTicketSigner`，但对应的 `using uvpp::signaling::HmacTicketSigner;` 在上一轮加 `#if` 守卫时被
  误删，导致 **只有 `UVPP_FILTER_CRYPTO=ON` 的构建**编译失败（`'HmacTicketSigner' has not been declared`）。
  补回该 `using`，OFF 构建不受影响。
- **本版边界**：`PortMapper` 仍未按 IPv6 请求自动走 pinhole（pinhole 目前只能由调用方直接用 `UpnpIgd` 驱动）；PCP `FILTER` 选项线格式仍未做；IPv6 SSDP/针孔只在回环假 SSDP + 假 SOAP 上验证，真实运营商 IPv6 网关与 OpenWrt/FRITZ!Box 差异待平台验证。

## 5.34.0 — 2026-12-28

### feat(hash)：crypto-off 构建内置标量 SHA-256——40 个红用例清零

以前 `UVPP_FILTER_CRYPTO=OFF` 时 `kSha256` 直接 `UV_ENOTSUP`，于是 `BuildFileId()` 无法生成
`file_id`，`resource_file_id` 全挂，连带 `resource_catalog`/`block_deploy`/`block_downloader`/
`data_plane`/`pcdn_security`/`pcdn_observability`/`signaling` 共 **40 个用例失败**。而这些字段是
**内容标识符，不是加密**，缺哈希等于内容寻址整体失效。

- 新增 `include/uvpp/core/detail/sha256_scalar.h`：FIPS 180-4 标量实现（`Sha256Scalar` 流式 +
  `Sha256ScalarOneshot`），约 200 行、零依赖、零分配。
- `hash.cc`：`#else` 分支（无 libcrypto）用标量实现 `Sha256Hasher`；`Digest(kSha256, …)` 在该分支
  一律走标量一次性路径。`uvpp/core/detail/sha256_scalar.h` 与 `<openssl/*>` 全部放进条件编译，
  crypto-off 构建不再需要 OpenSSL 头文件。
- `CryptoAvailable()`/`Create(kSha256)` 在 crypto-off 下返回"可用"，不再是 `UV_ENOTSUP`。
- 两个真正依赖加密的用例（`signaling.encrypted_frames_and_rekey_round_trip`、
  `signaling.cipher_key_mismatch_rejects_connection`）在该构建下 `return` 跳过，而不是失败。

**实测（crypto-off 构建，未链接 libssl/libcrypto，`ldd` 无 ssl 依赖）**：

| 场景 | 改前 | 改后 |
|---|---|---|
| `sha(file_id)` 100 B | `UV_ENOTSUP` | 486.3 ns |
| `sha(file_id)` 200 B | `UV_ENOTSUP` | 954.3 ns |
| `sha(blockdata)` 64 MiB | `UV_ENOTSUP` | 232.1 ms / 276 MiB/s |

crypto-on 构建数字不变（`file_id` 100 B 114 ns、200 B 208 ns、64 MiB 1534 MiB/s）。

**单测**：`./uvpp_tests` → **1138 tests, 0 failed**（此前 1138 / 40 failed）。

正确性：内置实现对 OpenSSL 逐字节比对，含 0、55/56/57、63/64/65、119/120、4096、65535/65536、199999
等长度；流式随机切片与一次性一致；`Final` 后可复用。全部 0 失配。

注意：标量实现只保证*可用*，大块吞吐约为 OpenSSL 的 1/5.5。到 10 Gbps 级块校验仍需 crypto-on；
若要 crypto-off 也跑满带宽，需要按平台加 SHA 扩展（见后续计划）。
## 5.33.0 — 2026-12-28

### perf(hash)：一次性 SHA-256 按长度择实现——`file_id` 快 2–3×，64 MiB 块不回退

`Digest(kSha256, data)` 在 `<= 64 KiB` 时走低层 `SHA256_Init/Update/Final`（内联状态、零分配），
更大仍走 EVP（SHA-NI）。交叉点用同机单核、warm buffer、3 轮取最小的交替实测确定：

| 长度 | 低层 | EVP | 低层/EVP |
|---|---|---|---|
| 64 B | 98.6 ns | 323.2 ns | 0.31 |
| 256 B | 208.6 ns | 434.3 ns | 0.48 |
| 1 KiB | 640.0 ns | 854.2 ns | 0.75 |
| 4 KiB | 2386 ns | 2633 ns | 0.91 |
| 16 KiB | 9369 ns | 9669 ns | 0.97 |
| 64 KiB | 37.3 µs | 37.5 µs | 0.99 |
| 1 MiB | 598.4 µs | 600.4 µs | 1.00 |

阈值取 64 KiB：低于它低层从不落后且小尺寸领先明显，高于它两者持平、而 64 MiB 上低层会丢掉
SHA-NI 的吞吐（1037 vs 1571 MiB/s，见 5.32.0），故大块一律 EVP。

两个真实 PCDN 场景（`build-crypto`，单核，`/tmp/sc`）：

| 场景 | 5.30（EVP） | 5.33（择路） | 变化 |
|---|---|---|---|
| `sha(file_id)` 100 B | 343.4 ns | **117.0 ns** | 快 2.9× |
| `sha(file_id)` 200 B | 406.7 ns | **189.8 ns** | 快 2.1× |
| `sha(blockdata)` 64 MiB | 1571 MiB/s（40.7 ms） | **1527 MiB/s（41.9 ms）** | 持平（≈3%，噪声内） |

正确性：19 个长度（含 0、55/56/63/64/65 填充边界、65535/65536/65537 阈值边界、1 MiB±1）对 OpenSSL **0 失配**。
流式 `Hasher`（`Create(kSha256)`）不受影响，始终 EVP。

## 5.32.0 — 2026-12-28

### revert(hash)：SHA-256 回到 EVP——5.31.0 在 64 MiB 场景是回归

**5.31.0 的判断被更大尺寸的实测推翻。** 按真实使用尺寸重测（同一台机器、单核）：

| 场景 | 5.30 及以前（EVP） | 5.31.0（低层 `SHA256_Init/Update/Final`） | 结论 |
|---|---|---|---|
| `sha(file_id)` 100 B | 343.4 ns | **276.2 ns** | 快 20% |
| `sha(file_id)` 200 B | 406.7 ns | **322.8 ns** | 快 21% |
| `sha(blockdata)` 64 MiB | **1571 MiB/s（40.7 ms）** | 1037 MiB/s（61.7 ms） | **慢 34%，回退** |

原因：1 MiB 的测法（64 次迭代、复用 ctx）让 EVP 落在 748 MiB/s，而 OpenSSL 的 SHA-NI 路径只在
**大缓冲、流式**时才真正跑满——64 MiB 上 EVP 达 1571 MiB/s，低层 `SHA256_*` 只有 1037 MiB/s。
也就是说"低层更快"只在能进缓存的小尺寸成立，在 64 MiB 这个真实块尺寸上是纯回归。

- **处理**：`src/core/hash.cc` 恢复为 EVP 实现（等价于 5.31.0 之前），撤掉基于错误测量的结论。
- **标量实现不入库**：实验中的 `detail/sha256_scalar.h`（300 个长度对 OpenSSL 校验 0 错、流式与一次性一致）
  实测 64 MiB 仅 224 MiB/s、32 B 316 ns，比 EVP 无优势，故不进仓库；`UVPP_FILTER_CRYPTO=OFF` 下
  `kSha256` 仍返回 `UV_ENOTSUP`（与 5.30 及以前相同）。
- **下一步（未做）**：在一次性 `kSha256` 路径上按长度择优——≤ 4 KiB 走低层（省 60–80 ns），
  > 4 KiB 走 EVP（SHA-NI）；流式 Hasher 一律 EVP。

## 5.31.0 — 2026-12-28

### hash：SHA-256 改用 OpenSSL 低层 API，1 MiB 吞吐 2.1 倍

- **改动**（`src/core/hash.cc`）：`Sha256Hasher` 从 `EVP_MD_CTX` 换成低层 `SHA256_CTX` +
  `SHA256_Init/Update/Final`。上下文变成内联结构体，**不再每次构造都 `EVP_MD_CTX_new()`**（少一次分配），
  更重要的是绕开了 OpenSSL 3.0 的 provider 每调用分发。
- **实测（本机，OpenSSL 3.0.2，单核）**：
  - 1 MiB：`hash::Digest(kSha256)` **1590–1635 MiB/s**，改前 EVP 路径 748 MiB/s → **2.1–2.2 倍**；
  - 对照参考：同一台机器上 EVP 每调用约 398 ns（16 B），低层 one-shot `SHA256()` 在 1 MiB 上 1462 MiB/s，
    说明差距来自 provider 分发而非算法。
- **影响**：`block_sha256` 的块校验（块长 1 MiB）直接受益；`file_id_sha256` 的派生不受损。
- **本版边界**：改动位于 `#if defined(UVPP_HAS_CRYPTO)` 内，`UVPP_FILTER_CRYPTO=OFF` 时
  `kSha256` 仍返回 `UV_ENOTSUP`；短输入（16–64 B）每次仍未降到 100 ns 以下，
  要解决需内置一份标量/SHA-NI 实现（下一版评估）。
## 5.30.0 — 2026-12-28

### 示例：`pooled_ws_server`——每 worker 一个 loop、一个监听器、一个端口

- **新增 `examples/web/pooled_ws_server.cc`**（`uvpp_example_pooled_ws_server`，随 `UVPP_HTTP` 构建）：
  `LoopPool::Options{.workers = N}` 起 N 个 loop，每个 loop 上 `TcpListener::Listen(loop, endpoint,
  {.reuse_port = true})` 绑**同一端口**，`Accept()` 循环把连接交给本 loop 的回声协程；
  回声走借用读 + 快速写（`ReadMessageView` / `WriteMessageFast`），无分配、无协程帧。
  参数 `--port` / `--workers`（默认 2），任一 worker 绑定失败即整体退出并打印原因。
- **本版实测（Linux x86_64，`nproc=2`，客户端绑 cpu1）**：`--workers 1` 79,541 qps，
  `--workers 2` 134,636 qps，均 `errors=0`；两个 worker 各自的 `accepting on` 都打印到，
  说明同一端口上两个监听器共存、内核在分发。
  **2 核不足以判扩展效率**（2 worker 时服务端与客户端抢核），需要 4 核以上；判据见 `docs/BENCH-E2E.md`。
- **与本库其它示例的关系**：`websocket_echo` 是单 loop 的教学版；本示例是它的多核版，
  除 `LoopPool` + `reuse_port` 外没有第三处差异，便于对照。

## 5.29.0 — 2026-12-28

### web：`ServerOptions::reuse_port`，让 `http::Server` 能按 worker 水平扩展

- **改动**（`include/uvpp/core/stream.h` / `src/transport/stream_adapters.cc` / `include/uvpp/web/http_server.h` / `src/web/http_server.cc`）：
  `ListenOptions` 新增 `reuse_port`，`TcpListener::Listen` 据此以 `Bind(local, UV_TCP_REUSEPORT)` 绑定；
  `ServerOptions` 透出同名开关，`Server::Listen` 把它传进监听器。
  **此前 `http::Server` / `ws` 无法在多个 loop 上共享同一端口**——`ServerOptions` 没有入口，
  内部又是无标志的 `TcpListener::Listen(local)`，第二个 worker 绑定直接 `EADDRINUSE`。
  于是多核只能靠“多端口 + 前面挂 L4”，与 `LoopPool` 已经提供的 share-nothing 形态对不上。
- **用法**：`LoopPool::Create({.workers = N})`，每个 worker 上各建一个 `Server`，`options.reuse_port = true`，
  绑同一 `Endpoint`；内核按 4-tuple 哈希分发，没有用户态调度器，连接不跨 loop。
- **平台**：POSIX（libuv 1.49+）。Windows 无 `SO_REUSEPORT`，`Listen` 返回 `UV_ENOTSUP`，需回退单 loop。
  Linux 上注意 `Bind` 与 `Listen` 两处都要检查：不带标志的 socket 仍可 bind，只有 `listen()` 会拒绝加入组。
- **本版边界**：只通了开关，没有新增多 worker 示例、也没有量扩展斜率；`accept` 分布依赖内核哈希，
  连接数少时可能偏斜，需按 worker 看 `Loop::Metrics()`。

## 5.28.0 — 2026-12-28

### 基准：八场景端到端回归脚本与测量方法文档

- **新增 `scripts/bench-regression.sh`**：一条命令跑完 HTTP/HTTPS/WS/WSS × 压缩/不压缩 八格，
  HTTP 走 nginx 对照（复用 `fm.sh`），WS/WSS 直接对 uWebSockets 交替各测一次，
  输出 `qps` 与**服务端每请求 `user+sys`**（`/proc/<pid>/stat` 除以请求数，`CLK_TCK` 归一）。
  任一格 `errors != 0` 直接判该格无效。支持 `http` / `ws` / `all` 三个子命令，路径全部可用环境变量覆盖。
- **新增 `docs/BENCH-E2E.md`**：场景矩阵、工作量、复现命令、基线比值表（QPS 比与 CPU 比），
  以及三条会让结果失效的陷阱——本机 `rdtsc`/`clock_gettime`/`uv_hrtime` 每次约 4 µs 的计时陷阱、
  nginx `root` 落在 overlayfs 会让 `open`/`sendfile` 每请求多 1 ms（79k qps 塌到 1.4k）、
  同一二进制在同一台机器上一天内绝对成本漂移超过 2 倍（因此只能判同窗口交替测出的比值）。
- **文档同时记录了对 WS/WSS 明文剩余 0.16–0.19 µs 的四条证伪结论**（发送侧拷贝、每消息 malloc、
  多余 syscall、awaiter 体积），以及"继续拆需要采样 profiler + 可锁频主机"的边界，
  避免后来者重复这四次尝试。
- **本版边界**：脚本只判"同一窗口内的比值"，跨窗口的绝对值不可比；HTTP 四格依赖宿主上已有的
  `fm.sh` 与 tmpfs docroot，脚本会先校验 `root` 是否在 `/dev/shm` 下，不满足直接退出。

## 5.27.0 — 2026-12-28

### transport：`TlsStream::ReadBorrowed()` 借用解密缓冲，去掉每条记录一次明文追加

- **改动**（`include/uvpp/transport/tls.h` / `src/transport/tls.cc`）：`TlsStream` 覆写 `Stream::ReadBorrowed()`，直接把 `plain_buf` 里刚解密的字节以 `std::string_view` 借出。此前走基类默认实现：`SSL_read` 先解密进 `plain_buf`，再 `append` 到 `borrow_scratch_` —— 4 KiB 帧就是每条消息一次多余拷贝，而 WS 层拿到这段字节只会解析完即丢弃。
- **排空并入同一视图**：一次 `SSL_read` 只出一条记录，pipelined 对端 8 条消息在一个 TCP 段里时会退化成 8 次 await 往返。新实现在返回前把读 BIO 里已到的密文继续解密进 `plain_buf` 的连续尾段，最终给出一段覆盖全部记录的视图；缓冲按 16 KiB 起步、倍增、上限 `kMaxPlainDrain = 64 KiB`，BIO 空即停，不引入任何等待。
- **契约**：视图位于 `plain_buf`，有效期到该流的下一次读为止，与明文 TCP 的 `ReadBorrowed()` 一致；`Consolidate()` 仍会在下一次读之前把残余拷回 WS 层自己的 buffer。
- **正确性**：`ws-echo --tls` 640,000 条 4 KiB 回声 `errors=0`；`uvpp_tests` 1138 tests / 40 failed（失败集与改动前完全相同，全部在 PCDN 一族），TLS 一组全通过。
- **实测（本机，WSS 明文 4 KiB，5 对交替，`pairbench.sh ws 1 0 5`）**：`qps 116,896 vs uWS 102,717（108.5%）`、`user Δ +1.050 µs（MAD 0.050）`、`CPU 合计 Δ +0.110 µs（MAD 0.250）`，裁决「噪声过大」。user/user 差值与本改动前那一窗口的 `+0.97 µs` 相比没有可判定的位移：省掉的那次 4 KiB 拷贝按内存带宽折算应约 0.1–0.2 µs，正落在本机当日漂移量级之内，因此**本条记为「结构上少一次拷贝、实测无可判定增益」**，不作为性能理由保留，需在频率可锁的机器上复核后再决定去留。

## 5.26.0 — 2026-12-28

### p2p：PCP THIRD_PARTY、主 socket 的 PCP IPv6 pinhole，以及映射结果并入 NAT 重测计数（PLAN-PORT-MAPPING §19）

- **PCP THIRD_PARTY（opcode 3，受控）**（`include/uvpp/p2p/nat.h` / `src/p2p/nat.cc`）：
  - 新增 `PcpThirdPartyRequest` / `PcpThirdPartyReply` 与公开线格式 `PcpEncodeThirdParty` / `PcpDecodeThirdParty`（80 字节，复用 PEER 的 24 字节公共头布局，末段地址改为第三方内部地址）。
  - `pcp_peer_policy` 新增 `allow_third_party`（默认 `false`）与 `third_party_allowlist`；`Pcp::ThirdParty()` 在未启用或地址/端口未精确命中白名单时直接返回 `UV_EACCES`，不发包。
  - `p2p::Socket` 主 socket 的收包分流把网关 PCP 应答的 opcode 识别范围扩到 `0..3`，THIRD_PARTY 应答不会落到 KCP/未知分支。
- **主 socket PCP IPv6（pinhole）**（`src/p2p/p2p.cc`）：`PcpMapPort` 不再对 `AF_INET6` 网关返回 `UV_ENOTSUP`；新增 `LocalAddressToward()`（用一次性 connected UDP socket 让内核选源地址，IPv4 走原 `LocalIpv4Toward`），PCP 请求/应答的 client 地址按实际族编码与校验，`net::Mapping::external_address` 可为 IPv6。
- **映射结果并入 `NatProfileCache` 失败计数**（`port_mapper.h` / `port_mapper.cc` / `nat_discovery.h`）：`port_mapper_options::on_connect_result` 在映射添加/续期成功时回调 `(true, now_ns)`，映射最终失败与租约丢失（`EmitLost`）时回调 `(false, now_ns)`；`NatProfileCache::connect_result_sink()` 直接把 `RecordConnectResult` 绑成该回调，端口映射失败与 P2P 连接失败共用同一套连续失败窗口，不再各记一份账。为避免 `nat_discovery.h`（已包含 `port_mapper.h`）成环，`port_mapper.h` 只暴露 `std::function`，不引入该头。
- **测试**（新增 `tests/unit/p2p/test_port_mapping_v526.cc`，5 项）：THIRD_PARTY 线格式往返与坏 nonce/坏 opcode/截断/请求误认拒绝；THIRD_PARTY 策略门（默认 `EACCES`、空白名单 `EACCES`、白名单命中后确实发包、仅端口不同仍 `EACCES`）；映射失败/丢失把失败计入 `NatProfileCache`（`consecutive_failures` 上升、成功后归零）；成功路径回调 `true`；IPv6 回环假 PCP 网关上的 `Map` 往返（外部地址为 `2001:db8::7`、端口 42000）。
- **文档/版本**：`docs/PLAN-PORT-MAPPING.md`（§19 落地记录、§20 实测、排期表新增 v5.26.0 行）、`docs/DESIGN.md`、`docs/API-REFERENCE.md`、`include/uvpp/version.h`（5.26.0）。
- **实测（Linux x86_64，版本串 `5.26.0`）**：`port_mapping_v526` 5 tests, 0 failed；`port_mapper` 12 tests, 0 failed；ON 全量 1373 tests, 0 failed；OFF 全量 1152 tests, 0 failed。
- **本版边界**：THIRD_PARTY 的 `FILTER` 选项仍未上线格式（仅策略开关）；IPv6 SSDP 发现未做；IPv6 PCP 只在 `nat::Pcp` 与主 socket 的 MAP 路径实跑过回环假网关，真实运营商 IPv6 网关仍待平台验证；`NatProfileCache` 的失败只计数，何时重测仍由宿主调用 `NeedsReprobe()` 决定。

## 5.25.0 — 2026-12-28

### WebSocket 读路径：整帧直接借用，省掉每消息一次拷贝

`Connection` 的解析器原先只认自己那块 `std::string buffer`：`libuv` 交付的每个 chunk 先 `append` 进去，
再从 `buffer` 里解析。4 KiB 消息上这就是每消息一次 4 KiB `memcpy`（实测 ~0.28 µs user）。

现在 `Fill()` 在缓冲为空时走 `Stream::ReadBorrowed()`：读到的 chunk 若**已经含一整帧**（帧头 + payload
全在本次读到的字节里），就直接把它当视图交给解析器，一字节不拷；否则退回原来的 `buffer` 路径（半帧必须
有一个能继续增长的源）。视图的生命周期由 `Consolidate()` 守住：任何要往 `buffer` 追加的动作、以及下一次
读取之前，都会先把剩余字节拷回 `buffer` 再让视图失效。

配套的两处关键修正：

- **`borrow` 必须是 slot 级模式，而不是 awaiter 级。** `ReadSlot` 的读回调注册一次就被所有 waiter 复用，
  所以借用 awaiter 看到 `listening == true` 时不会重新注册——原来写的「让借用 awaiter 自己注册一个回调」
  永远等不到数据，明文 WebSocket 全部连接空转（`user 3.12 / sys 0.00 / qps 0`）。现在三处回调都先看
  `slot->borrow`，挂着借用 waiter 时把字节存成视图，不碰 sink。
- **`is_client` 侧的行为不变**，掩码仍按原样就地解除再还原（`Src()` 指向的两块内存都可写）。

### 实测（4 KiB 文本帧，16 连接 × 8 pipeline，同窗口交替取中位）

| 场景 | 改前 | 改后 | uWebSockets |
|---|---|---|---|
| WS 明文 user | 0.95 µs | **0.66 µs** | 0.47 µs |
| WS 明文 qps | 171,591 | **161,877** | 137,253 |
| WS deflate user | 4.56 µs | **4.28 µs** | 20.0 µs |
| WSS 明文 user | 4.12 µs | 4.03 µs | 3.28 µs |
| WSS deflate qps | 120,634 | **124,447** | 41,306 |

明文 WS 的 user 差从 +0.47 µs 收到 **+0.19 µs**（差距的六成被消掉），qps 领先 18%；64 B 场景无回归
（0.29–0.30 µs 不变），deflate 两个场景同步小幅改善。

WSS 明文基本不动（4.12 → 4.03）：TLS 侧 `ReadBorrowed` 出来的明文仍要先落一块自有缓冲，这一层的拷贝
还在，只是帧层那次没了——两边加起来被 TLS 记录层的成本盖住。

README 的四格表同步刷新为 118% / 315% / 98% / 301%。

### p2p：PortMapper 结构化诊断事件 `on_mapping_event` 与 `port_mapping_probe` 诊断示例（PLAN-PORT-MAPPING v5.25.0）

- **结构化诊断事件**（`include/uvpp/p2p/port_mapper.h` / `src/p2p/port_mapper.cc`）：
  - 新增 `mapping_event_kind`：`kGatewayDiscovered`、`kGatewayProbeFailed`、`kMappingAttempt`、`kMappingAdded`、`kMappingFailed`、`kMappingConflict`、`kMappingRenewed`、`kMappingRenewFailed`、`kMappingLost`、`kMappingRemoved`、`kMappingRemovedFailed`、`kFallback`、`kCircuitOpen`；新增 `MappingEventName()` 返回稳定事件名 `nat.gateway.discovered`、`nat.gateway.probe_failed`、`nat.mapping.attempt/added/conflict/renewed/renew_failed/lost/removed/removed_failed/fallback/circuit_open` 等。
  - 新增 `mapping_event`：`kind`、`mapper`、`transport`、`gateway`、`internal_port`、`external_port`、`lifetime_seconds`、`lease` 快照、`error`、`uptime_ms`、`duration_ms`、`network_generation`。
  - `port_mapper_options::on_mapping_event` 可选回调（loop 线程同步），p2p 层不依赖 log 模块，调用方可桥接日志/指标；`InvalidateOnNetworkChange()` 递增 `network_generation` 并写入后续事件（含网络变化触发的 `MappingLost`）。
  - 覆盖：发现成功逐可用网关、启用协议缺失 `UV_ENOENT`/发现失败错误码的探测失败；映射尝试/失败/添加/冲突（下一候选端口）；续期成功/失败、丢失、熔断打开、回退；删除成功/失败。
- **独立诊断示例**（新增 `examples/p2p/port_mapping_probe.cc`，注册 `uvpp_example_port_mapping_probe`）：`--discover`（默认）、`--map udp[:port]|tcp[:port]`、`--gateway host[:port]`、`--upnp-client ipv4`、`--lifetime N`、`--timeout ms`；打印发现设备、结构化事件、丢失事件与统计，执行 Map → Renew → Release。独立示例使用临时协议 socket 仅用于诊断，生产 P2P 仍使用 `p2p::Socket::MapPortAuto` 主数据 socket。
- **测试**（新增 `tests/unit/p2p/test_port_mapper_v525.cc`，2 项）：事件生命周期/字段/网络代数；冲突重试、续期失败回退、删除失败、缺失协议探测失败与总发现失败事件。
- **文档/版本**：`docs/PLAN-PORT-MAPPING.md`（§17/§18 与平台矩阵 BLOCKED 记录）、`docs/DESIGN.md`、`docs/API-REFERENCE.md`；`include/uvpp/version.h` 升至 `5.25.0`。
- **实测（Linux x86_64，版本串 `5.25.0`）**：`port_mapper_v525` 2 tests, 0 failed；`port_mapper` 12 tests, 0 failed；ON 全量（`build-pg`）**1368 tests, 0 failed**；OFF 全量（`build`）**1147 tests, 0 failed**；层检查/header guard 通过；示例通过同编译参数 `-fsyntax-only`。Windows x86_64 / Linux aarch64 / Android aarch64 / macOS arm64 / iOS arm64 与 ASan/UBSan **待平台验证**。
- **平台矩阵**：OpenWrt+miniupnpd、家用路由器/FRITZ!Box PCP、纯 NAT-PMP 网关、Android/iOS 本地网络权限、Wi-Fi/蜂窝切换、移动端性能/功耗在本云主机 **BLOCKED**（无物理路由器/移动真机）；替代证据为回环假 PCP/NAT-PMP/UPnP 网关与故障注入单测，详见 `docs/PLAN-PORT-MAPPING.md` §18。
- **本版边界**：`NatProfileCache::RecordConnectResult()` 未自动联动；IPv6 SSDP 发现与主 socket PCP IPv6 映射未实现；`THIRD_PARTY`/`FILTER` 仍默认拒绝/仅策略开关。

## 5.24.0 — 2026-12-28

### feat(stream)：`Stream::ReadBorrowed()`，一个 chunk 以视图交出，零拷贝

- **新增公共接口** `Task<Result<std::string_view>> Stream::ReadBorrowed(CancelToken)`：返回一个 chunk 的**视图**，有效期到该流下一次读取为止（下一次调用或下一块数据到达）。旧的 `ReadInto()` / `ReadChunk()` 契约完全不变，`ReadBorrowed()` 的默认实现走 scratch 缓冲 + `ReadInto`，因此任何传输（含用户自写的 `ReadStart` 适配器）都支持，调用方不需要判断能力。
- **`TcpStream` 覆写为真正零拷贝**：直接借 libuv 的读缓冲（`detail::ReadSlot::borrowed`），不 append、不分配。新增 `StreamBorrowAwaiter` / `ReadViewFrom`，读取注册在两次调用之间保持（不 stop/start），所以每块只多一次协程恢复，不多一次 `epoll_ctl`。
- **`TlsStream::PumpCiphertext` 改用借用读**：密文由记录层直接在 libuv 缓冲里消费，省掉原先「append 进 `cipher_buf`」的那一次拷贝。新增 `PinCiphertext()`，在每次 `SSL_read` / `SSL_do_handshake` 之后把记录层尚未消费的残余拷回自有缓冲再重新挂接，因此视图失效永远发生在挂起之前。
- **实测（4 KiB WSS 明文，五轮交替中位）**：qps 102.3k → **106.9k**，sys 3.28 → 2.12–2.97，user 4.00 → 4.12（差异在噪声内）。**结论：这一跳省下的约 0.2 µs 与 slot 记账开销基本抵消**，收益主要体现在 sys 和 qps 中位。
- 回归：40 KB 负载（跨 16 KiB 记录）、WSS deflate、WS 明文全部 `errors=0`；单测 1021 项 / 35 失败，与基线逐条一致。

### p2p：PCP IPv6 pinhole / ANNOUNCE / 受控 PEER / 结果码 / 抖动，PortMapper 自动续期与丢失回调，映射候选注入与端口保持（PLAN-PORT-MAPPING v5.24.0）

- **PCP 扩展**（`include/uvpp/p2p/nat.h` / `src/p2p/nat.cc`）：
  - `Pcp::Create` 接受 IPv6 网关；`MAP` 请求/响应支持 IPv4-mapped 与原生 IPv6 客户端地址（IPv6 pinhole 外部地址解析，零地址返回非法）；IPv4 客户端仍拒绝 IPv6 建议地址。
  - `Pcp::Announce(lifetime, token)` / `PcpEncodeAnnounce` / `PcpDecodeAnnounce`：24 B ANNOUNCE，不创建映射，校验 R/opcode/回显客户端地址。
  - `PcpPeerRequest`、`Pcp::Peer(request, token)`、`PcpEncodePeer/PcpDecodePeer`：80 B PEER；受 `pcp_peer_policy{allow_peer, peer_allowlist, allow_filter}` 约束：默认 `allow_peer=false`，仅当远端地址（含端口，端口 0 按请求端口匹配）精确命中白名单才发包，否则返回 `UV_EACCES`；`THIRD_PARTY` 未暴露请求接口（默认拒绝），`FILTER` 仅保留策略开关。
  - 结构化结果码：`pcp_result_code` 枚举、`PcpResultCode(size_t)`、`PcpResultName(pcp_result_code)`；`PcpMapReply/PcpAnnounceReply/PcpPeerReply` 增加 `code` 字段；原 `PcpResultError` 映射保留。
  - PCP 重传每次等待加入 `0..window/8` 随机抖动；NAT-PMP 保持严格退避。
  - 主 socket 应答分发识别 opcode 0/1/2 的 PCP R=1 应答（来自网关、version=2、≥24 B）。
- **`nat::PortMapper` 自动续期与事件**（`include/uvpp/p2p/port_mapper.h` / `src/p2p/port_mapper.cc`）：
  - `port_mapper_options` 新增 `auto_renew`（默认 true）、`min_renewal_ns=30s`、`max_renewal_ns=1800s`（`Create` 规范化顺序与 1 s 下限）、`preserve_internal_port`（默认 true）、`on_mapping_updated(lease)`、`on_mapping_lost(mapping_lost_event)`；`mapping_lost_event{protocol, reason, expired, lease}`；`port_mapper_stats` 新增 `auto_renew_ticks/lost_events`。
  - 续期计算按 `options.min/max` 夹取（短租期回退为不超过租期）；`Map/Renew` 成功后一次性 `Timer` 按 `renewal_at_ns` 排定时器并回调 `on_mapping_updated`；到期自动 `Renew()`；租约已过期时发 `UV_ETIMEDOUT/expired=true` 丢失事件并置失败；续期失败先发丢失事件（非 `UV_ECANCELED`），再熔断旧协议并回退 `Map()`。
  - `Release()`、`InvalidateOnNetworkChange()`、析构均停止并释放定时器；网络变化对活动/续期租约发 `UV_ENETUNREACH` 丢失事件后回到 idle/清熔断。
  - `preserve_internal_port=true` 且请求 `suggested_external_port==0` 时优先请求 `internal_port`（PCP/NAT-PMP/UPnP 一致），冲突继续按既有 718/递增端口重试。
- **映射候选注入与端口保持**（`include/uvpp/p2p/nat_discovery.h` / `src/p2p/nat_discovery.cc`）：
  - 新增 `mapping_candidate_meta{mapping_protocol protocol; uint64_t expires_at_ns; bool fixed_external_port;}`、`kDirectMappingCandidatePriority=50`。
  - `BuildMappingCandidate(lease, id, priority=50)`：仅 `mapping_state::kActive`、外部地址有效且端口非 0、候选 id 非 0 时生成 `P2pReachability::kDirectPublic`/`direct_public=true` 候选（UDP 映射同时支持 KCP/QUIC，TCP 映射额外带 TCP）；`UpsertMappingCandidate` 按同 id 或同 `(family, port)` 去重并保留优先级更高（数值更小）的候选，同步 meta；`RemoveMappingCandidate` 按 id 移除。
- **`p2p::Socket` 接入**（`include/uvpp/p2p/p2p.h` / `src/p2p/p2p.cc`）：
  - 新增 `Socket::port_mapping_candidate()`（`#if UVPP_HAS_P2P_NEGOTIATION` 返回 `std::optional<P2pCandidate>`）与 `SetPortMappingLostCallback()`。
  - `MapPortAuto` 包装调用方回调：成功后自动保存 `BuildMappingCandidate(lease, 1)`；续期/重新映射成功更新；`on_mapping_lost` 先撤回候选再调用内部回调与用户回调（保留用户原 `on_mapping_updated/on_mapping_lost`）；`ReleasePortMapping` 成功后清除候选；映射失败不清空旧候选。
  - `port_mapper` 测试期望按 `preserve_internal_port` 更新（网关建议端口 0 时使用内部端口 51820）。
- **测试**（新增 `tests/unit/p2p/test_port_mapper_v524.cc`，4 项）：IPv6 MAP 编解码与结果码名称；ANNOUNCE/PEER 编解码 + 假 UDP 网关实际交换 + PEER 默认/白名单拒绝；PortMapper 自动续期保持内部端口并触发 `on_mapping_lost`；候选生成/优先级去重/撤回。`test_nat.cc` 的 IPv6 网关拒绝用例改为期待 `Pcp::Create` 成功；`test_port_mapper.cc` 增加候选断言与端口保持期望。
- **构建/版本/文档**：`CMakeLists.txt` 加入 `test_port_mapper_v524.cc`；`include/uvpp/version.h` 升至 `5.24.0`；更新 `docs/PLAN-PORT-MAPPING.md`（§15/§16）、`docs/DESIGN.md`、`docs/API-REFERENCE.md`。
- **实测（Linux x86_64，版本串 `5.24.0`）**：`port_mapper_v524` 4 tests, 0 failed；`port_mapper` 10 tests, 0 failed；ON 全量（`build-pg`）**1366 tests, 0 failed**；OFF 全量（`build`）**1145 tests, 0 failed**；`check_layers.py` OK（0 new/42 grandfathered）；`check_include_guards.py` 233 headers 全部 `#pragma once`。Windows x86_64 / Linux aarch64 / Android aarch64 / macOS arm64 / iOS arm64 本机不可实跑，**待对应平台 CI/真机验证**；ASan/UBSan **待平台验证**。
- **本版边界**：`THIRD_PARTY` 未提供线格式请求（默认拒绝），`FILTER` 仅策略开关；`PEER` 白名单精确匹配地址+端口；`Socket` 主 socket 的 PCP 映射仍仅 IPv4 网关（PCP IPv6 pinhole 在 `nat::Pcp` 客户端层提供）；主端口变化不会自动重新映射；未做结构化日志事件、`examples/p2p/port_mapping_probe.cc`、`NatProfileCache::RecordConnectResult()` 自动联动；真实网关矩阵与多平台/ASan 待后续验证。

## 5.23.1 — 2026-12-28

### perf(tls)：读侧自定义 BIO，密文以视图交给 OpenSSL

- **读 BIO 由 `BIO_s_mem` 换成自定义 BIO**（`src/transport/tls.cc`）：`PumpCiphertext` 把 `cipher_buf` 直接登记为视图，OpenSSL 的读回调从该缓冲取数，省掉原先「`cipher_buf` append 后再 `BIO_write` 拷进内存 BIO」的那一次 4 KiB 拷贝。120,000 条消息实测：`read` 31556 → 30992，`sys` 2.67 → 1.79 µs/消息，`user` 基本不变（1.42 → 1.48，在噪声内）。
- **写侧仍保留内存 BIO**，这是实测后刻意不模仿 uSockets 的地方：内存 BIO 会把一批记录合并成一次 `write()`（0.264 次/消息）；若按 uSockets 的做法在 BIO 写回调里直接 `send`，则变成每条消息一次 `write()`（1.0 次/消息），64 B 场景吞吐 -19%（138k → 113k）。本机一次 syscall 约 6.5 µs，跨记录合并远比零拷贝值钱。
- **不加 `SSL_CTX_set_read_ahead(ctx, 1)`**：uSockets 能用是因为它的 BIO 背后是 512 KiB 的 loop 级接收缓冲，一条记录总是完整的；我们的 BIO 只喂「本次 `recv` 拿到的字节」，部分记录会多走一遍记录层，64 B 回声 `user` 从 1.28 涨到 2.0 µs/消息。已回退，注释留在 `TlsContext` 构造处。
- `direct_fd_io`（opt-in、已知负收益）仍走内存读 BIO，行为不变。
- 回归：40 KB 负载（跨 16 KiB 记录）、WSS deflate、WS 明文全部 `errors=0`；单测 1021 项 / 35 失败，失败项全在 PCDN（`resource_file_id` 13、`block_downloader` 8、`data_plane` 6、`resource_catalog` 5、`block_deploy` 3），与基线一致。

## 5.23.0 — 2026-12-28

### p2p：UPnP IGD SOAP 客户端与 `nat::PortMapper` 状态机/续期/回退/熔断、主 socket MAP（PLAN-PORT-MAPPING v5.23.0）

- **内部 HTTP 助手**（新增 `src/p2p/nat_http.h` / `src/p2p/nat_http.cc`）：基于 `Tcp`/`TcpStream` 的极简 HTTP/1.1 请求（支持 `Content-Length` 或读到关闭；拒绝 chunked 返回 `UV_ENOTSUP`、超限 body 返回 `UV_EMSGSIZE`；非 2xx 以 `http_reply` 返回）；`nat_gateway.cc` 改为复用，仍不依赖 `web` 分层。
- **UPnP IGD SOAP 客户端**（扩展 `include/uvpp/p2p/nat_upnp.h` / `src/p2p/nat_upnp.cc`）：
  - `UpnpSoapActionValue`、`UpnpBuildSoapEnvelope`、`UpnpBuildAddPortMappingArgs`、`UpnpBuildDeletePortMappingArgs`、`UpnpBuildGetSpecificPortMappingArgs`、`UpnpBuildGetGenericPortMappingArgs`（XML 转义）。
  - `ParseUpnpSoapFault`、`ParseUpnpExternalIpResponse`、`ParseUpnpMappingEntryResponse`（容忍任意 namespace 前缀，取 local name；缺少 `NewInternalPort` 返回 `UV_EPROTO`）。
  - `UpnpIgd::Create(loop, options)` + `GetExternalIPAddress` / `AddPortMapping` / `DeletePortMapping` / `GetSpecificPortMappingEntry` / `GetGenericPortMappingEntry`；POST 设置 `Content-Type: text/xml; charset="utf-8"` 与 `SOAPACTION: "<service>#<action>"`；`Create` 用 `Url::Parse/Resolve` 校验 controlURL 同主机同端口；响应拒绝 `DOCTYPE`/`ENTITY`；非 200 且无 SOAP fault 返回 `UV_EPROTO`；deadline 超时映射为 `UV_ETIMEDOUT`，父 token 取消仍为 `UV_ECANCELED`。
  - UPnP 错误码映射 `MapUpnpError`：718/728/729/733 → `UV_EADDRINUSE`；725 → `UV_ENOTSUP`；714 → `UV_ENOENT`；401 → `UV_ENOSYS`；402/726/732 → `UV_EINVAL`；501/未知 → `UV_EIO`。
- **`nat::PortMapper`**（新增 `include/uvpp/p2p/port_mapper.h` / `src/p2p/port_mapper.cc`）：`port_mapping_request`、`mapping_state`、`mapping_lease`（含 `permanent_lease`）、`port_mapper_stats`、`port_mapper_options`、`port_mapper_backend`；`Create/Map/Renew/Release/InvalidateOnNetworkChange`。
  - 协议顺序 `preferred > PCP > NAT-PMP > UPnP`，仅使用可用能力；发现走注入 backend 或 `DiscoverGatewaysCached`；UPnP 使用 `UpnpIgd`；NAT-PMP/PCP 通过注入 backend 走主 socket。
  - 冲突处理：UPnP 718 自动换下一外部端口（49152–65535，`max_port_conflicts` 默认 8）；UPnP 725 同端口降级 `NewLeaseDuration=0` 并标记永久租期（`expires_at_ns=renewal_at_ns=0`）；NAT-PMP/PCP 遇 `UV_EADDRINUSE/UV_ENOSPC/UV_EADDRNOTAVAIL` 同样换端口重试。
  - 每协议熔断 `{until_ns, error}`：`UV_ENOTSUP/UV_ENOSYS/UV_EACCES` 30 min、`UV_ETIMEDOUT` 30 s、其余 60 s；熔断时跳过该协议并保留其错误码；`InvalidateOnNetworkChange()` 清缓存/熔断/活动租约状态。
  - 续期：`Renew()` 按原协议/端口/租期重发，失败则熔断旧协议并 `Map()` 重新选择；`renewal_at_ns = granted_at + clamp(granted/2, 30 s, 1800 s)`（极短租期不超过租期本身）。
  - `Release()`：PCP/NAT-PMP 发 lifetime=0 MAP、UPnP 发 `DeletePortMapping`；删除失败计入 `delete_failures` 并返回错误。
- **PCP 线格式公开**（`include/uvpp/p2p/nat.h` / `src/p2p/nat.cc`）：公开 `PcpMapReply`、`PcpEncodeMap`、`PcpDecodeMap`、`PcpResultError`；原内部实现更名，`nat::Pcp` 行为不变。
- **主 socket 接入**（`include/uvpp/p2p/p2p.h` / `src/p2p/p2p.cc`）：
  - 分发层识别来自网关、version=2、`R=1`、opcode=MAP 的 PCP 应答并计入 `stats.nat` 入 inbox。
  - `Impl::PcpMapPort` 在主 UDP socket 上完成 PCP MAP（nonce 12 B 随机、请求 60 B、退避重传上限 2 s、校验网关/nonce/客户端 IP/内部端口）；客户端 IPv4 由临时 UDP `Connect(gateway)` 读路由源地址或显式绑定获得。
  - `Socket::MapPortAuto(request, options, token)`：内部创建 `PortMapper` 并绑定主 socket 上的 NAT-PMP（`MapPort`/`ExternalAddress`）与 PCP 后端，自动填 `internal_port=port()`、`gateway_override=P2pOptions.gateway`、`upnp_internal_client`；请求端口与主端口不一致返回 `UV_EINVAL`。`Socket::ReleasePortMapping(token)` 委托 `PortMapper::Release()`。
- **构建/umbrella/版本**：`cmake/modules/p2p.cmake` 加入 `nat_http.cc`、`port_mapper.cc`；`CMakeLists.txt` 加入 `test_port_mapper.cc`；`include/uvpp/p2p.h` 暴露 `port_mapper.h`；`include/uvpp/version.h` 升至 `5.23.0`。
- **测试**：新增 `tests/unit/p2p/test_port_mapper.cc` 6 项全绿：SOAP 编解码与 fault 错误码映射；`UpnpIgd` 5 个 action 与 718/401/畸形/静默超时；回退/熔断跳过/续期/续期失败回退/网络失效清熔断/Release lifetime=0；UPnP 718 换端口、725 永久租期与 Delete；UPnP 501 熔断与超时；`Socket::MapPortAuto` 的 PCP/NAT-PMP 主 socket 源端口一致与删除计数。
- **文档**：`docs/PLAN-PORT-MAPPING.md`（状态/勾选/§13/§14）、`docs/DESIGN.md`、`docs/API-REFERENCE.md`、`docs/LAYOUT-MAP.md`。
- **实测（Linux x86_64，版本串 `5.23.0`）**：`port_mapper` 6 tests, 0 failed；`nat`/`nat_gateway` 回归通过；ON 全量（`build-pg`）**1362 tests, 0 failed**；OFF 全量（`build`）**1141 tests, 0 failed**；`check_layers.py` OK（0 new/42 grandfathered）；`check_include_guards.py` 233 headers 全部 `#pragma once`。Windows x86_64 / Linux aarch64 / Android aarch64 / macOS arm64 / iOS arm64 本机不可实跑，**待对应平台 CI/真机验证**。
- **本版边界**：未做后台定时自动续期与 `on_mapping_lost` 回调（`Renew()` 由调用方按 `renewal_at_ns` 驱动）；未做映射外部端点→P2P 候选注入/端口保持策略/`NatProfileCache` 联动；未实现 PCP IPv6 pinhole、独立 `ANNOUNCE` API、`PEER`/`THIRD_PARTY`/`FILTER` 与结果码结构化字段；主 socket 未实现 PCP `ANNOUNCE` 分发；真实网关矩阵（OpenWrt/miniupnpd、FRITZ!Box、Android/iOS 权限）待后续验证。

## 5.22.2 — 2026-12-28

### docs(readme)：对比表换成同窗口三轮中位数（4 KiB 四格）

旧表是 v5.13.2 时代的数据（WS 88% / WS-deflate 70% / WSS 60% / WSS-deflate 65%），已经与实现现状脱节。这一版用同一窗口内、uvpp 与 uWebSockets 交替各跑三轮、取中位数重测 4 KiB 四格：

| 场景 | uvpp | uWebSockets | 比值 |
| --- | --- | --- | --- |
| WS 明文 4 KiB | 172,268 | 171,131 | 101% |
| WS deflate 4 KiB | 77,185 | 43,513 | 177% |
| WSS 明文 4 KiB | 90,854 | 112,676 | 81% |
| WSS deflate 4 KiB | 68,843 | 41,801 | 165% |

结论也一并改写：明文基本打平、压缩 1.6–1.8 倍领先、**WSS 明文仍是唯一落后的一格（TLS 记录层）**。中英文两版逐句对应更新。

## 5.22.1 — 2026-12-28

### docs(perf)：记录两项被实测否决的 WS 热路径微优化，并给 06933a5 的 `version.h` 补一句说明

这一版没有代码行为变化，只有一条要留给以后的经验：

- **两项微优化同窗口 A/B 后回退**（字节数：640k 消息、64 B、PIPE=8、服务端 cpu0 / 客户端 cpu1）。只有用 `ProfOn()` 内联化 + 在 `TryTakeBorrowed`/`TryWriteFast` 里缓存开关，再给 `Stream` 加一个 `TryAppendTwo` 绕过 `std::span` 的两段追加。结果服务端 user 0.27–0.30 → 0.56–0.59、sys 2.09–2.17 → 3.80–3.94，**每消息 CPU 翻倍**，qps 反而从 165–170k 升到 193–196k（像是变成了"每条消息写一次"）。原因没有定位，所以两处都退回原样，不把无法解释的变化当成收益。
- **`06933a5`（5.19.3 那一版）推上去时 `include/uvpp/version.h` 里带了一段冲突标记**，那个提交本身编译不过；`5.22.0` 已经把它修掉了，这里只做记录，提醒以后 rebase 结束前必须核验 `version.h` 与 `CHANGELOG.md` 没有残留的冲突标记行。

## 5.22.0 — 2026-12-28

### p2p：端口映射设备发现框架（NAT-PMP/PCP/SSDP-UPnP）、UPnP description 解析与发现缓存（PLAN-PORT-MAPPING v5.22.0）

- **UPnP 发现编解码**（新增 `include/uvpp/p2p/nat_upnp.h` / `src/p2p/nat_upnp.cc`）：
  - `SsdpBuildMSearch(search_target, mx_seconds)`：标准 `M-SEARCH * HTTP/1.1`、`HOST: 239.255.255.250:1900`、`MAN: "ssdp:discover"`、`MX: 1..5`，默认 `ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1`。
  - `ParseSsdpResponse(payload)`：大小写不敏感解析状态行/头，返回 `ssdp_response{status_code,location,st,usn,cache_control,valid}`；`valid` 要求 200 且 `LOCATION` 非空；畸形输入返回 `UV_EPROTO`。
  - `ParseUpnpDescription(xml, limits)`：手写无依赖 XML 解析（支持 XML 声明、注释、自闭合标签、`&amp;/&lt;/&gt;/&quot;/&apos;` 反转义），**拒绝 `DOCTYPE`/`ENTITY`/其它 `<!` 声明**；默认限制 64 KiB、256 元素、32 层嵌套、单文本 4 KiB；不平衡标签返回 `UV_EPROTO`。
  - `SelectWanConnectionService()` 按 `WANIPConnection:2 > WANIPConnection:1 > WANPPPConnection:1` 选服务；`ResolveUpnpControlUrl()` 只接受 `http` 且解析后 host 必须与 `LOCATION` 同主机（跨主机/HTTPS 拒绝）。
- **网关设备发现**（新增 `include/uvpp/p2p/nat_gateway.h` / `src/p2p/nat_gateway.cc`）：
  - 公共类型 `mapping_protocol{kUnknown,kNatPmp,kPcp,kUpnpIgd}`、`MappingProtocolName()`、`gateway_device`（priority 越小越优先、网关、控制端点/URL、模型名、协议能力、`usable`、`discovered_at_ns`）、`gateway_discovery_options`（`timeout_ms`/`gateway_override`/`ssdp_target`/`ssdp_bind`/`fetch_upnp_description`/`max_gateways` 等）。
  - `DiscoverGateways(loop, options, token)`：`TaskGroup` 并发执行 NAT-PMP `Address Query`（独立临时 UDP socket，不占用主 socket、不发 MAP 不产生映射；priority 10）、PCP `ANNOUNCE`（24 B 请求，校验 version/R/opcode/result/非零 client IP 回显；priority 20）、SSDP `M-SEARCH`（独立临时 UDP socket；校验 `LOCATION` host 与响应源 host 一致；用 `Tcp`/`TcpStream` 极简 HTTP/1.1 GET 拉 description，不引入 `web`；支持 `Content-Length` 或关闭连接，拒绝 `Transfer-Encoding: chunked` 与 >64 KiB body；priority 100）。总预算下每探测另设 400 ms 预算；结果按可用性/priority 排序。
  - `GatewayDiscoveryCache`：30 min 正向缓存、每协议 5 min 负缓存、`InvalidateOnNetworkChange()` 清正/负缓存并递增 `network_generation()`；`DiscoverGatewaysCached()` 命中缓存不探测、跳过负缓存协议、探测后回写正/负结果（错误/取消不写缓存）。
- **构建/umbrella**：`cmake/modules/p2p.cmake` 加入两个新源文件；`include/uvpp/p2p.h` 暴露 `nat_gateway.h`/`nat_upnp.h`；`version.h` 升至 `5.22.0`。
- **测试**：新增 `tests/unit/p2p/test_nat_gateway.cc` 5 项：
  - `upnp_codecs_xml_limits_and_service_selection`（M-SEARCH、SSDP 正常/非 200/缺 LOCATION/畸形、XML 实体与服务优先级、HTTP/HTTPS/跨主机 controlURL 拒绝、DOCTYPE/交叉标签/深度/节点数/大小限制）；
  - `discover_nat_pmp_and_pcp_concurrently`（假网关同时回 NAT-PMP/PCP，断言顺序/priority/能力/发现时间与各 1 次请求）；
  - `discover_ssdp_upnp_fetches_description_and_validates_location`（假 SSDP + 假 HTTP description 服务器，断言模型/服务/controlURL/控制端口、GET 请求与跨主机 LOCATION 在 HTTP 前被拒绝）；
  - `discovery_validates_arguments_and_handles_no_probes`；
  - `cache_ttl_negative_and_network_invalidation`（TTL/负缓存/网络失效 generation、真实假网关缓存命中不重发 → 失效后再探测）。
- **文档**：`docs/PLAN-PORT-MAPPING.md` 更新状态/排期勾选并新增 §11 落地记录与限制；`docs/DESIGN.md`、`docs/API-REFERENCE.md`、`docs/LAYOUT-MAP.md` 更新。
- **实测（Linux x86_64，版本串 `5.22.0`）**：`nat_gateway` 5 tests, 0 failed；ON 全量（`build-pg`）**1356 tests, 0 failed**；OFF 全量（`build`）**1135 tests, 0 failed**；`check_layers.py` OK（0 new/42 grandfathered）；`check_include_guards.py` 231 headers 全部 `#pragma once`；`strings build-pg/libuvpp.a | grep -c '^5\.22\.0$'` = 2；`nm -C` 命中 `GatewayDiscoveryCache/DiscoverGateways/ParseUpnpDescription/SsdpBuildMSearch/SelectWanConnectionService/ResolveUpnpControlUrl` 35 个符号。Windows x86_64 / macOS arm64 / iOS arm64 / Android aarch64 本机不可实机编译运行，**待对应平台 CI/真机验证**。
- **本版边界**：未实现 SCPD 查询/租期上下限、UPnP SOAP 映射、`PortMapper` 续期/回退/熔断、PCP IPv6/PEER、候选注入（按计划 v5.23–v5.25）；SSDP 暂只做 IPv4；`LOCATION` 用主机名且与响应源 host 字符串不一致时会被拒绝；HTTP 不支持 chunked。

## 5.21.1 — 2026-12-28

### perf(ws)：挂起前先把批缓冲写出去；心跳时间戳不再读真时钟（附带三条被推翻的假设）

这一版的主体是**否证**而不是提速：为了追 64 B 明文那 0.13–0.30 us/消息，做了三组同窗口交替 A/B，三个假设全部被推翻。留下的两个改动本身不靠压测取胜，而是去掉一处"等着的时候还攥着字节"的隐患和一处会踩环境的时间读取。

- **`Stream::FlushBatchNow()`（新接口）**：把 `TryAppendParts()` 攒下的字节**当场**交给内核，成功则顺手拆掉延迟 flush（TCP 是 `uv_check`，TLS 是零延迟定时器）。`Impl::Fill()` 在 `co_await ReadInto` 之前调用它——这就是 uWS 在 `on_data` 里 `cork()/uncork()` 的等价物，语义上也更对：**谁在等回声，就不会先发下一条**，字节不该在等的时候还留在用户态。TLS 侧还额外省掉一次 `uv_timer_start`（本机每次读时钟 4.2 us，见下）。
- **心跳时间戳改用 `uv_now()`**：`Impl::Fill()` 里 `heartbeat->last_rx_ns.store(uv_hrtime())` 原来是**每个读事件**一次真时钟读取。idle timeout 只要毫秒精度，`uv_now()` 是读 loop 里的缓存值（本机实测 4 ns vs `uv_hrtime()` 4.27 us）。
- **`UVPP_EVENT_PROF`（新，默认关）**：测"从读回调 resume 协程到它再次挂起"这段同步运行成本——它天然不跨挂起点，是本轮唯一在方法学上站得住的尺子。**前提是 vDSO 可用**；本机 `clock_gettime` 每次都走 syscall（实测 4163 ns），所以这台机器上量不出东西，代码留着给正常机器用。

### 三条被推翻的假设（同窗口交替，`user` us/消息，16 连接，PIPE=8，64 B）

1. **"写合并落点不同"**（把 flush 从 `uv_check` 挪到挂起前）：明文 before 0.50/0.73/0.53 对 after 0.56/0.67/0.53；TLS before 1.63/1.75/1.77 对 after 1.75/1.63/1.67。**零收益**，uWS 同窗口 0.41/0.30/0.28。所以 `uv_check` 那一轮 phase 不是差距所在——改动仍然留下，因为语义和 TLS 定时器收益独立成立。
2. **"每消息 awaitable 税"**：临时加了一对同步 API（`TryReadMessage`/`TryWriteMessage` + `WaitReadable`）让回声循环只在没数据时挂起一次，pragma 上比原来少构造两个 awaitable、少两次协程入口。实测 normal 0.53/0.59/0.60 对 pump 0.74/0.66/0.53，**没有收益甚至 sys 更高**（2.4–2.6 对 2.0）。实验代码已回退，不为未证明的东西留 API 面。
3. **"帧层慢在分配/UTF-8"**：v5.19.2 已把 15 万条消息的分配从 60359 降到 1140 而 user 不动；UTF-8 消融只值 0.03–0.06。

### 留下的坐标：帧层是唯一还有余量的地方

同一窗口里，**裸 TCP 回声**（同一 libuv 循环、同一协程 `Read`/`Write`、没有帧层）在同样的 8 条/读事件下是 **user 0.109–0.141 us/消息**、qps 1.00–1.02M。把每事件固定成本（≈0.71 us）按 6.5 条/事件折算，我们的"传输+循环"只值 ~0.16 us/消息——**比 uWS 整栈（同窗口 0.28）还便宜**。也就是说差距全部落在 uvpp 的 WebSocket 帧层：约 0.35 us/消息，而上面三条都不解释它。

正确性：`wsprobe2` 复核 deflate 4 KB `wire=32B roundtrip_ok=True`、明文 1 KB `roundtrip_ok=True`；明文/TLS 压测 `errors=0`（ws 196k qps、tls 168k qps）；单测 `build-notls` **1046 tests, 38 failed**（与基线逐条一致，全 PCDN）。

## 5.21.0 — 2026-12-28

### p2p：NAT 探测结果缓存/网络失效/连续失败重测、结构化上报与候选策略对接（PLAN-IP-NAT-DISCOVERY 续）

- **补齐时钟口径**：`Socket::DiscoverNatProfile` 的预算计时与 `probed_at_ns` 改用 `clock::uptime_ns()`（读取失败返回负错误码，不再落到 `MonotonicNanos()` 兼容包装）；`nat_profile` 增加 `family`（`AF_INET`/`AF_INET6`）、`rtt_ms`、`probed_at_ns` 字段，`p2p.cc` 探测结束统一填写。
- **结果缓存与触发**（`include/uvpp/p2p/nat_discovery.h` / 新增 `src/p2p/nat_discovery.cc`）：
  - `NatProfileCache` 线程安全按地址族缓存 `nat_profile`，默认 TTL 600 s（与 STUN `CACHE-TIMEOUT` 对齐），所有时间使用 `clock::uptime_ns()`；提供 `Store/Lookup/NeedsReprobe/ReprobeReason`，原因含 `NO_CACHE`/`EXPIRED`/`NETWORK_CHANGED`/`CONSECUTIVE_FAILURES`。
  - `InvalidateOnNetworkChange(now_ns)` 立即清空两族缓存并递增 `network_generation()`；`RecordConnectResult(success, now_ns)` 维护 60 s 窗口内连续失败计数，成功或完成一次探测即清零，达到 3 次触发重测；窗口过期自动失效。
  - `Socket::DiscoverNatProfileCached(server, options, cache, token)`：同族缓存新鲜时直接返回，否则探测后写入；取消/错误不写缓存。
- **结构化上报**：`BuildNatReport(profile, local, dual_stack)` 输出 §10.2 调度字段（family/label/mapping/filtering/mapped_equals_local/rtt_ms/v6_class/dual_stack/nat64_env/probe_mode/failure/generated_at_ns/metered 等）。
- **候选策略对接**：`EvaluateNatLinkStrategy(v4, v6, local)` 按 §10.1 矩阵给出 IPv4/IPv6 可用性、直连/打洞、偏好 IPv6、中继兜底与优先级（`nat66` 降权、link-local/ULA/UDP blocked 不用、对称 NAT 优先 IPv6/失败回退中继）；`ApplyNatPolicyToCandidates(strategy, candidates)`（P2P 协商开启时）过滤不可用地址族候选并把策略折叠进 `P2pCandidate::priority`，保留族内相对顺序。
- **新开发计划**：新增 [`docs/PLAN-PORT-MAPPING.md`](PLAN-PORT-MAPPING.md)（规划中，v5.22.0–v5.25.0）——端口映射设备发现（NAT-PMP/PCP/UPnP IGD v1/v2）、补齐 UPnP IGD SOAP 与 PCP IPv6/ANNOUNCE/PEER 等映射能力、主 socket 统一映射/续期/回退、映射候选注入与端口保持增强 P2P 打洞成功率。
- **测试**：`tests/unit/p2p/test_nat_discovery.cc` +3：`cache_ttl_network_invalidation_and_failure_trigger`、`report_fields_and_link_strategy_matrix`、`cached_socket_probe_reuses_profile_and_invalidates`（真实四槽位 Responder 断言主 socket 探测次数 2 → 缓存 0 → 网络失效后再 2）。
- **验证（Linux x86_64，版本串 `5.21.0`）**：`nat_discovery` 10 tests, 0 failed；ON 全量（`build-pg`）**1351 tests, 0 failed**；OFF 全量（`build`）**1130 tests, 0 failed**；层检查、include guard 检查通过。Windows/macOS/iOS/Android 仍属待平台 CI/真机验证范围。

## 5.20.0 — 2026-12-28

### core：跨平台双时钟抽象与 `continuous` 定时器冻结补偿（PLAN-CLOCK）

- **双时钟 API**（`include/uvpp/core/clock.h`）：新增 `enum class clock_type { uptime, continuous }` 与 `uvpp::clock::{Nanos, Capabilities, uptime_ns, continuous_ns, now_ns, Capabilities, SetSourceForTest}`。`uptime` 在系统休眠时暂停（协议栈默认：KCP/QUIC 重传、心跳、RTT、ICE/P2P 探测、限速、优雅关闭）；`continuous` 在休眠期间继续递增（会话有效期、离线/部署任务、缓存 TTL）。两者都不是墙钟；日志/自然时间对齐继续用 `UnixMillis()`/`FormatRfc3339()`。`MonotonicNanos()` 保留并委托 `clock::uptime_ns()`（读取失败返回 0）。
- **平台适配**（`src/core/clock.cc`，公共头不引入平台头、`core` 层零新增依赖）：
  - Linux / Android：`CLOCK_MONOTONIC` / `CLOCK_BOOTTIME`；无 `CLOCK_BOOTTIME` 或读取失败时降级到 `CLOCK_MONOTONIC` 并置 `continuous_degraded`，`clock_gettime` 失败转负 libuv 错误码（不返回 0/垃圾值）。
  - Darwin：`mach_absolute_time` / `mach_continuous_time` + `mach_timebase_info`（`__int128` 或分步换算；低 deployment target 编译期降级 `mach_absolute_time` 并标 degraded）。
  - Windows：`QueryPerformanceCounter` / 运行时探测 `QueryUnbiasedInterruptTimePrecise`（不可用降级 `GetTickCount64`，标 degraded）。
  - `Capabilities()` 进程内幂等、线程安全；降级/不可用时向 stderr 打印一次告警（`core` 不依赖 observability 日志，调用方也可按 `Capabilities()` 结构化记录）；`SetSourceForTest` 仅用于注入读源与失败。
- **Timer / Loop 时钟源**：
  - `Timer::Options { clock_type clock = uptime; bool self_closing = false; }`、`Timer::Create(loop, options, error)`、`Start(delay, cb, clock_type)` / `Start(delay, repeat, cb, clock_type)`、`clock()`；旧签名/默认 `uptime` 行为不变。
  - `Loop::RunAfter/RunEvery(delay, cb, clock_type, int* error = nullptr)` 重载、`MakeTimer(clock_type, int*)`（原第三参是 `int* error`，带时钟源版本采用重载不破坏现有调用）。
  - `uptime` 路径继续直接复用 `uv_timer_t`；`continuous` 路径为每个 loop 维护按 `(deadline_ns, sequence)` 排序的注册表，Timer 自身 `uv_timer_t` 仅作唤醒器。loop 内建一个 **unref 内部 `uv_prepare_t`**（不计入 `OpenHandleCount`、不阻止空闲 loop 退出），在每次 libuv 迭代开始调用 `detail::PollContinuousTimers(loop)`：按一次连续时钟快照批量触发到期回调，一次性定时器按 deadline 顺序逐个触发，重复定时器合并错过周期推进到下一个未来周期（不风暴）；回调内 Stop 的定时器同批不再触发，新建/重启的定时器以每 loop 迭代序号推迟到下一轮；`Stop/Close/loop 析构` 从注册表移除。不承诺后台唤醒/冻结期间执行，恢复后的补偿发生在下一次 loop 迭代开始。
  - 协议/业务口径：`src/p2p/ip_capability.cc` 探测时间戳改用 `clock::uptime_ns()`；`MonotonicNanos()` 保留为兼容包装。
- **测试**：`tests/unit/core/test_clock.cc` +4（双时钟单调/差值、Linux 后端名与 `Capabilities()` 幂等、失败注入返回 `UV_EIO` 且 `MonotonicNanos()==0`、注入源驱动）；`tests/unit/core/test_timer.cc` +5（真实时钟 continuous、Options/Start/Again/Stop/due_in/repeat/clock、30 分钟冻结批量补偿顺序/coalesce/Stop/回调内新建下一轮、失败注入与工厂重载、RunAfter/RunEvery）。
- **文档**：`docs/PLAN-CLOCK.md` 标已实现（v5.20.0，原目标 v5.4.0）并补 §12 落地记录；README / README.zh-CN / `docs/DESIGN.md` / `docs/LAYOUT-MAP.md` / `docs/API-REFERENCE.md` / `docs/SUPPORTED_PLATFORMS.md` 增双时钟选择表、最小示例与平台降级矩阵；`docs/PLAN-IP-NAT-DISCOVERY.md` 更新计时替换说明。
- **实测（本机 Linux x86_64 / g++ 11.4 / 2 核，版本串 `5.20.0`）**：`clock` 12 tests, 0 failed；`timer` 13 tests, 0 failed；ON 全量（`build-pg/`）**1348 tests, 0 failed**；OFF 全量（`build/`）**1127 tests, 0 failed**；ASan+UBSan（clock/timer 测试 + `src/core/{clock,timer,loop}.cc`）**21 tests, 0 failed**，无报告；`check_layers.py` OK（0 new / 42 grandfathered）；`check_include_guards.py` 228 头全部 `#pragma once`；`nm -C build-pg/libuvpp.a | grep -c 'uvpp::clock::'` = 9，版本串 `5.20.0`。rebase 到并发提交 `e9eb73a`（v5.19.2）后按最终代码树复测：ON 1348 / OFF 1127 / ASan+UBSan 21 全部 0 failed，层检查与 include guard 检查通过。Windows x86_64 / macOS arm64 / iOS arm64 / Android aarch64 本机不可实机编译运行，平台分支按代码路径与编译期保护实现，**待对应平台 CI/真机验证**。
## 5.19.2 — 2026-12-28

### perf(ws)：帧被读批次截断时不再掉进通用慢路径，并补上常驻的 WS 分段计数器

v5.19.1 把压缩回声的快路径打通后，`64 B 明文` 这一格仍然稳在 0.41–0.55 us/消息（uWS 0.11–0.20）。为了把"快路径到底覆盖了多少条消息"变成可看数，加了源码内建的 WS profiler（`src/web/ws_prof.h`，运行时由 `UVPP_WS_PROF` 门控，默认零开销），第一次 profile 就暴露了一个结构性事实：

- **一次读只装约 2.4 个 64 B 帧，每个读批次的最后一帧几乎总被截断**。截断帧走的是 `ReadMessage → ReadFrameHeader → 拼装分片 → DecodeMessage` 通用路径（三条协程链 + 每条消息一次 `std::string`），于是**只有约 61% 的消息吃到快路径**：`prof messages 90482 / 实收 150016`、`fills/msg 0.66`、`bytes/fill 176`、`allocs 61024`。

改法：把"补齐再试"做成慢路径的第一选择，而不是直接掉到拥有式读取。

- **`PeekFrameHead()`**：只解析帧头（FIN/opcode/RSV/长度），回答"这一帧能不能走快路径"，`PeekWholeFrame()` 改为它的复用者。
- **`AwaitingMorePayload()`**：判断缓冲是否还差字节；**缓冲不足 2 字节（连帧头都不完整）也返回 true**——第一版漏掉这一条，覆盖率仍停在 61%，补上才到满覆盖。
- **`ReadMessageViewSlow()` 改成 `for (;;)`**：`TryTakeBorrowed()` 成功即返回视图；`AwaitingMorePayload()` 为假就退出循环交给原有慢路径；否则 `Fill()` 再试。分片、控制帧、非法 RSV、坏 UTF-8、超限消息仍走 `ReadMessage` 拥有路径，语义不变。
- **profiler 只测不跨挂起点的同步段**（peek/unmask、deflate、inflate、帧头构造+批缓冲追加、读事件次数与字节数），`ProfDump()` 打印每消息 us 与 allocs。跨挂起点计时在本机已经踩过两次坑（`ReadInto` 桶把等待时间算成 98.4%、回声循环分点测出墙钟 18 倍），所以不做。
- **实测（本机 2 核 x86_64，16 连接，PIPE=8，64 B 明文，`WS_ECHO_MSGS` 自停）**：

| 指标 | 改动前 | 改动后 |
|---|---|---|
| profile 覆盖的消息数 | 90482 / 150016（61%） | 150376（≈100%） |
| allocs / 15 万条消息 | 60359–61024 | **1140** |
| qps（同负载自停模式） | 72.5k | **91.9k** |
| prof 分项 peek + write | 0.087 us/消息 | 0.087–0.106 us/消息 |

- **诚实结论**：分配数降了 50 倍、快路径覆盖率打到 ~100%，但**正式压测里 `64 B 明文` 的 user 仍是 0.41–0.55 us/消息，没有实质改善**。prof 覆盖的两段只占 0.087，剩下 ~0.3 us 落在读事件、libuv 回调、协程挂起恢复与回声循环本体上。两条消融支持这个判断：`PIPE=1` 时 uvpp 0.62–0.69 / uWS 0.14–0.17，`PIPE=32` 时 uvpp 0.50–0.53 / uWS 0.16–0.17——**加大读批量并不缩小差距**，所以不是"每读事件固定成本除以消息数"；分配数从 6 万降到 1 千也不动 user，所以也不是堆分配。
- 正确性：`wsprobe2.py` 手写握手复核 deflate 64 B / 1 KB / 4 KB 均 `negotiated=True reply_rsv1=True roundtrip_ok=True`（wire 13/19/32 B），明文 64 B / 4 KB `roundtrip_ok=True`；单测 `build-notls`：**1046 tests, 38 failed**，与基线逐条一致（全 PCDN）。

## 5.19.1 — 2026-12-28

### perf(ws)：压缩回声不再走三条协程、不再为每条消息 malloc 一次解压缓冲

WS/WSS 压缩格在 64 B 上落后 uWS 0.7–0.9 us/消息，但同一尺寸下 zlib 工作量两边几乎相等，说明差在我们自己的路径上：压缩消息只要不是明文整帧，就落到 `ReadMessage → ReadFrameHeader → 拼装分片 → DecodeMessage` 的通用慢路径，每一跳一个协程帧、一次 `std::string` 分配；写侧 `TryWriteFast` 见到 `deflate` 直接放弃，改走 `WriteMessageImpl` 再抢写锁、编码、`WriteFrame`。

- **解压视图**：`DeflateCodec` 新增 `DecompressView()`，把解压结果写进 codec 自己的 `plain_` 复用缓冲并返回视图（`Decompress()` 改为对视图的一次拷贝，公共读路径语义不变）。`Impl::DecodeMessageView()` 供内部使用。
- **整帧窥视带 RSV**：`PeekWholeFrame()` 报告 RSV 位而不直接拒绝（RSV2/RSV3 与分片仍拒），`PeekFastFrame()` 变成 `rsv == 0` 的包装。
- **读侧同步快路径**：`TryTakeBorrowed()` 现在也处理"压缩且整帧在缓冲内"的消息——就地解掩码、解压进 codec 缓冲、校验 UTF-8、交出一个视图。失败或解不出时把掩码 XOR 回去（XOR 自逆），原样交给慢路径报错，语义与之前一致。
- **写侧同步快路径**：`TryWriteFast()` 不再因为 `deflate` 就直接放弃，而是在**同一个同步跨度内**编码并追加：`write_mutex.TryLock()` 成功就编码进批缓冲（RSV1 位按实际是否压缩置位），`TryAppendParts()` 失败或锁被占则解锁回退到协程路径。编码只发生在无挂起的同步段内，不触碰"计时/状态跨挂起点"那类问题。
- **实测（本机 2 核 / x86_64 / 64 B 与 4 KB，`--ws-deflate --ws-takeover` 对 uWS `DEDICATED_COMPRESSOR`，同窗口交替，user us/消息）**：

| 场景 | v5.18.1 | v5.19.1 | uWS |
|---|---|---|---|
| WS deflate 64 B | 1.72–1.80 | **1.47–1.58** | 0.97–1.08 |
| WSS deflate 64 B | 2.48–2.55 | **2.20–2.22** | 1.59–1.75 |
| WS deflate 1 KB | 2.75 | **2.50–2.62** | 4.66–4.75 |
| WSS deflate 1 KB | 3.50–3.72 | **3.16–3.28** | 5.25–5.28 |
| WS deflate 4 KB | 4.75–4.94 | **4.31–4.56** | 19.7–20.0 |
| WSS deflate 4 KB | 5.56–5.75 | **4.94–5.06** | 20.0–20.6 |

  吞吐：4 KB deflate 127–149k qps 对 uWS 41.6–42.7k；1 KB deflate 151–183k 对 119–127k。全部 `errors=0`，4 KB 用独立探针核对 `wire=32B roundtrip_ok=True`。
- **与 v5.19.0 的 `deflateReset` 回退无冲突**：上面所有数字都在 `--ws-takeover`（跨消息保留窗口、`Prepare(fresh=false)`）下取得，逐消息 `Reset()` 根本不在热路径上；本次改动不碰 `Reset()`，`deflateReset` 保持 v5.19.0 的正确版本。
- 单测（`build-notls`，TLS=OFF 默认构型）：**1046 tests, 38 failed**，与改动前基线逐条一致（全部为 PCDN 用例）。

## 5.19.0 — 2026-12-27

### integrations：X6 收口（`MetricSink` 指标、TLS=OFF 用例、CI 作业、§18 验收证据）

- **四个客户端接入 `MetricSink`**：`S3Options` / `EsOptions` / `ConsulOptions` / `PromWriteOptions` 各增 `std::shared_ptr<metrics::MetricSink> sink`（默认空 = 不发射）；`src/integrations/client_util.h` 新增内部 `detail::ClientMetrics`，所有 `MetricSink` 调用都在 `sink_ == nullptr` 分支之后才构造标签字符串 / 取时钟，**未配置时热路径零额外分配**。
  - `integrations.http.requests`（counter，`service=s3|es|consul|prom`）、`integrations.http.latency_us`（histogram，unit `us`，端到端）、`integrations.http.errors`（counter，`service=<svc>,status=<n>`，仅非 2xx；Consul 缺失 key 的 404 也按 HTTP 层计入 errors，业务层仍是 `exists=false`）。
  - `integrations.sigv4.signed`（S3 每次 `SignRequest` 成功后计数）；`integrations.s3.bytes_out`（PutObject 请求体字节）/ `integrations.s3.bytes_in`（GetObject 响应体字节）。
  - `integrations.pb.bytes`（WriteRequest 未压缩编码字节）、`integrations.snappy.ratio`（压缩后/原始，histogram）、`integrations.prom.series_sent` / `integrations.prom.samples_sent`。
  - 按任务书/裁决未做：`integrations.sigv4.clock_skew_s`（PLAN §2 #10）、`integrations.json_scan.misses`（§16 注明「低基数才加」，`json_scan` 的 path 多来自调用方常量以外的动态键，v1 不建高基数 label）。
- **TLS=OFF 用例**：新增 `tests/unit/integrations/test_integrations_tls_off.cc`，仅在 `NOT UVPP_TLS` 时编入 `uvpp_tests`；断言 S3/ES/Consul/Prom 四客户端对 `https://` 端点 `Create()` 返回 `UV_ENOTSUP`，`http://` 端点正常创建（不静默降级明文）。
- **指标单测**：`tests/unit/integrations/test_integrations_metrics.cc`（3 条，环回 `web::Server` + 记录型 `MetricSink`）：S3 3 次交换 → `requests=3`/`sigv4.signed=3`、`latency_us{service=s3}`、404 → `errors{service=s3,status=404}`、`bytes_out=10`/`bytes_in=10`；Prom 一次写入 → `pb.bytes>0`、`snappy.ratio>1`、`series_sent=1`、`samples_sent=2`、`requests{service=prom}`；ES Search + Consul 缺失 key → `requests=2`（两份 service 标签）、`errors{service=consul,status=404}=1`。
- **真服务门控用例**：`test_s3_client.cc` 新增 `minio_roundtrip_gated`（`S3TEST_ENDPOINT` / `S3TEST_BUCKET` 门控，未设即打印 SKIP；覆盖含中文/空格/`+`/`~` 的 key 的 Put→Head→Get→Delete→Head 往返）。
- **CI**：`.github/workflows/ci.yml` 新增 `integrations` job（`integrations-on-minio`）：`-DUVPP_INTEGRATIONS=ON -DUVPP_TLS=OFF -DUVPP_FILTER_CRYPTO=ON -DUVPP_FILTER_ZLIB=ON`（TLS OFF 以编入 `test_integrations_tls_off`；crypto/zlib 供 SigV4 与 snappy）、`ctest`，随后 `docker run minio/minio server /data` + `minio/mc` 建桶，以 `S3TEST_ENDPOINT=http://127.0.0.1:9000` 跑门控 S3 用例。本机未执行 GitHub Actions，**待远端 CI 实跑**；本机无 MinIO，门控用例打印 SKIP，**待环境**。
- **修复 v5.18.1 的 `deflateResetKeep` 回归**（rebase 到 `1d8d81c` 后全量单测暴露 `compress.head_describes_the_encoded_body_it_does_not_send` 49 != 80）：`deflateResetKeep` 保留上一条消息的窗口/哈希历史，独立 gzip 响应与 `no_context_takeover` 的 WebSocket 消息都可能引用对端未见的字节导致解压失败，且压缩长度随上一条消息漂移。`src/web/compress.cc` 与 `src/web/websocket.cc` 的 `Reset()` 改回完整 `deflateReset`（zlib 实测：同一输入连续压缩，ResetKeep 第二条 inflate 失败；WS 第 3 条 inflate 失败）。`UVPP_TLS=OFF` 构型所需的 `DeflateCodec` 空实现 `Reset()/Prepare()` 由 v5.18.1 提供。
- **实测（本机 Linux x86_64 / g++ 11.4 / 2 核，版本串 `5.19.0`）**：
  - `./build-pg/uvpp_tests integrations_`：**57 tests, 0 failed**（原 53 + metrics 3 + 门控 1 条 SKIP 计过）。
  - ON 全量（`build-pg/`）：**1339 tests, 0 failed**（原 1335 + 4）。
  - OFF 全量（`build/`）：**1118 tests, 0 failed**；`nm build/libuvpp.a | grep -c 'uvpp::integrations'` = 0；`build/build.ninja` 中 `src/integrations` = 0。
  - ASan+UBSan（metrics + s3 + prom 测试源 + 8 集成源 + `libuvpp.a`）：**19 tests, 0 failed**，无报告。
  - TLS=OFF 构型（`build-notls/`：`-DUVPP_INTEGRATIONS=ON -DUVPP_TLS=OFF -DUVPP_FILTER_CRYPTO=ON -DUVPP_FILTER_ZLIB=ON`，`UVPP_HAS_TLS` 宏 0 处）：独立链接 `libuvpp.a` 运行 `test_integrations_tls_off`：**1 tests, 0 failed**。
  - `check_layers.py`：OK（0 new / 42 grandfathered）；`check_include_guards.py`：228 头全部 `#pragma once`；零第三方/无第二条 socket 路径 grep 均为 0；ON `nm -C build-pg/libuvpp.a | grep -c 'uvpp::integrations::'` = 274；`strings … | grep -c '^5.19.0$'` = 2。
  - rebase 到远端 v5.18.1（`1d8d81c`，deflateResetKeep/WS buffer 复用）并修复其 `deflateResetKeep` 回归后重跑：ON **1339 tests, 0 failed**、OFF **1118 tests, 0 failed**、ASan+UBSan **19 tests, 0 failed**、TLS=OFF **1 tests, 0 failed**。
  - 真 MinIO / ES / Consul / Prometheus：本机无服务端，**待环境**。
## 5.18.1 — 2026-12-27

### perf(codec)：`deflateReset` 每消息 2.99 us 换成 `deflateResetKeep` 的 1.17 us

8 格矩阵里压缩那两格（WS/WSS + permessage-deflate）落后竞品 3.5x/2.5x。拆开以后发现**不是我们代码的问题，是 zlib-ng 的 `deflateReset` 每消息释放并重新分配窗口**：

- 微基准（64 B、level 6、sync flush）：zlib-ng `deflateReset` + deflate **2.99 us**，`deflateResetKeep` + deflate **1.17 us**，纯 `deflateReset` 单独 **1.30 us**；同负载系统 zlib 1.2.11 是 **1.19 us**。也就是说换到 zlib-ng 之后这条路径比对手的 zlib 贵 2.5x，少掉的这 1.8 us 正好是矩阵里那 3.5x 差距的主体。
- `deflateResetKeep` 不削弱 `no_context_takeover`：它把 `strstart` 归零，编码器找到的每个匹配都来自 `strstart` 之前 `MAX_DIST` 以内的 `head[]` 条目，**任何距离都指不到本条消息之前**，对端每消息重置自己的窗口照样解出同样的字节。
- 按消息长度自适应窗口（`WindowBitsFor`）试过并**否掉**：64 B 用 512 字节窗口与 32 KiB 窗口实测无差别（3.13 vs 3.11 us），因为成本在分配不在 memset。保留的只有 `Prepare()` 的参数匹配（同参数=重置，不同参数=重初始化）。
- WS 编解码缓冲改为成员复用：`Compress` 写进 `out_` 并返回 `std::string_view`（写路径拷进传输层批缓冲就完事，之前每条消息一个 `std::string`）；`Decompress` 的 `00 00 FF FF` 尾巴直接 `append` 进复用的 `in_`。压缩写因此**挪进写锁**，避免第二条协程在挂起期间覆盖同一缓冲。

| 场景（64 B, 16 conn, pipe 8, 64 万消息） | 改前 user | 改后 user | 竞品 |
|---|---|---|---|
| WS + deflate | 3.69–3.97 us | **1.75–1.89 us** | uWS 1.03–1.11 |
| WSS + deflate | 4.28–4.56 us | **2.64–2.67 us** | uWS 1.70–1.72 |

### perf(http)：gzip 每响应一次 `deflateInit2` 的分配一并消失

`compress.cc` 的 `Deflate` 本来就是线程局部槽 + `deflateReset`，成本同样来自 zlib-ng 的释放/重分配。换成 `deflateResetKeep` 后，每个响应不再重新分配 256 KiB 窗口，`deflateBound` 也不再每次重算。

| 场景（64 B 响应体, 19.2 万请求） | 改前 user | 改后 user | nginx |
|---|---|---|---|
| HTTP + gzip | 5.42–6.09 us | **4.38–4.43 us** | 4.17–4.38 |
| HTTPS + gzip | 8.49–9.43 us | **6.25–7.14 us** | 5.99–6.82 |

吞吐同时上去：HTTP+gzip 113–116k qps 对 nginx 77–80k；HTTPS+gzip 53–84k 对 48–61k。同窗口总 CPU（user+sys）比 nginx 低约 30%，sys 每请求少 3–6 us。

### perf(ws)：回声不再重复校验 UTF-8

`ReadMessageView` 交出的 `BorrowedMessage` 现在带 `utf8_validated`，新增 `WriteMessageFast(const BorrowedMessage&)` 重载把它直接喂回，**文本帧的第二次 UTF-8 扫描消失**。实测 0.03–0.06 us/消息（64 B，`WS_NO_UTF8` 消融对照）——量级不大，但确实是白花的。

公开接口新增一个重载和两个字段（`BorrowedMessage::utf8_validated`、`WriteOp::trust_utf8`）；`WriteMessage` 签名不变，内部走 `WriteMessageImpl(..., utf8_known_valid)`。

### 一份被否掉的测量方法（记下来免得再踩）

给回声循环加 rdtsc 分点（`WS_PROF=1`）**不可行**：16 条连接并发时，每条协程在 `co_await` 上的挂起时间会把别的连接的等待算进来，测出来是墙钟的 **18 倍**（read 258 us/消息 对 实际 14 us/消息）。同一条教训第三次出现：**计时不能跨协程挂起点**。探针已从仓库撤掉。

单测 `1046 tests, 38 failed`（全部 PCDN，与基线一致）。

## 5.18.0 — 2026-12-27

### integrations：X5 Prometheus remote-write（`docs/PLAN-INTEGRATIONS.md` §14 / §17.6）

- `include/uvpp/integrations/prom_remote_write.h` + `src/integrations/prom_remote_write.cc`（T8）：
  - `PromWriteOptions{url, username, password, bearer_token, max_batch_bytes=32MiB}`。在任务书 `username/password` 之上增 `bearer_token`（§14.3「认证 Basic 或 Bearer（配置决定）」），二者同时配置 → `UV_EINVAL`，不静默择一。
  - `PromSample{value, timestamp_ms}`、`PromSeries{labels, samples}`（任务书未给 struct 名，按 `PromWriter::Sample/Series` 别名同时可用）；`ValidatePromSeries(span) -> int` 与 `EncodeWriteRequest(span) -> std::string` 公开，测试与调用方可复用同一编码器（编码无失败路径，返回 `std::string`）。
  - 手写唯一需要的 proto：`WriteRequest.timeseries=1` / `TimeSeries.labels=1,samples=2` / `Label.name=1,value=2` / `Sample.value=1(double),timestamp=2(int64)`；全走 X2 的 `pb::Writer`，负 timestamp 按 uint64 符号扩展为 10 字节 varint。
  - `PromWriter::Create`：空 url、url 路径仅为 `/`、Basic/Bearer 同时给 → `UV_EINVAL`；`UVPP_TLS=OFF` 构建下 `https://` → `UV_ENOTSUP`。
  - `Write(span<const Series>, CancelToken) -> Task<Result<VoidReply>>`：先 `ValidatePromSeries`（缺 `__name__`、label 名重复/为空、label 值为空、sample `timestamp_ms==0` 各自 `UV_EINVAL`），再编码；**未压缩 WriteRequest 字节数 > `max_batch_bytes` → `UV_EMSGSIZE`**，两者都在发请求前返回。压缩走 `snappy::Encode`；请求头固定 `Content-Encoding: snappy`、`Content-Type: application/x-protobuf`、`X-Prometheus-Remote-Write-Version: 0.1.0`；Basic 用 `Base64Encode`，Bearer 直写。2xx → `reply.ok()`；非 2xx（含 429 限流、400 label/payload 错）→ `Reply::error{status, message=body 前 512 字节}`，不自动重试（退避策略归调用方）。
  - `http::Client::Do` 直发，不经 `Post()` 辅助（后者会覆盖 Content-Type 为带参数的默认值）。
- 测试 `tests/unit/integrations/test_prom_remote_write.cc`（7 条，环回 `web::Server` 假服务器）：
  - `write_sends_remote_write_headers_and_roundtrips_series`：断言三个头精确值 + POST `/api/v1/write`；测试内独立 snappy 长度 varint 读取 + `snappy::Decode` + 独立 protobuf 读取器（**不复用 `pb::Writer` 解码**）还原 2 条 series：labels 顺序与值、2 个 double 样本（12.5 / 1500.25）与毫秒时间戳、负时间戳 `-1` 的十字节形态。
  - `validation_rejects_before_the_wire`：4 类非法输入 `ValidatePromSeries` 均 `UV_EINVAL`，且 `Write` 后假服务器请求计数为 0。
  - `oversized_batch_is_rejected_without_a_request`：`max_batch_bytes=8` → `UV_EMSGSIZE` 且零请求。
  - `auth_is_basic_or_bearer_and_never_both`：`Bearer tok-123` 精确头 + Basic/Bearer 同给 `Create` 拒绝。
  - `basic_auth_header_is_exact`：`prom:secret` → `Basic cHJvbTpzZWNyZXQ=`。
  - `status_429_and_400_are_reply_errors_with_body_message`：429 → `Reply::error.status=429, message="out of order samples"`；400 → 400 / `"invalid label name"`。
  - `create_validates_url_and_auth_combo`：空 url / 根路径 / 双认证 / 合法 url。
- 构建：`cmake/modules/integrations.cmake` 追加 `src/integrations/prom_remote_write.cc`（第 8 源）；`CMakeLists.txt` 在 `UVPP_INTEGRATIONS` 下追加测试源；伞头 `include/uvpp/integrations.h` 在 `UVPP_HAS_DNS` 下聚合 `prom_remote_write.h`。
- 实测证据：见 `docs/PLAN-INTEGRATIONS.md` §8（组内 53 条、ON 全量 1335 条、OFF 1118 条、ASan+UBSan 7 条、层检查）。
- 未开始 / 待环境：X6（四客户端 `MetricSink` 指标、CI 作业、`UVPP_TLS=OFF` 下 https 端点用例、§18 验收 12 条逐条证据）；真 Prometheus 门控用例本机无服务端，**待环境**。
## 5.17.2 — 2026-12-27

### fix(tls)：`SSL_write` 部分写被丢弃，把 ≥16 KiB 在途的 WSS 直接打断

5.17.1 记录的「WSS 在途 ≥16 KiB 挂死」已定位并修好，**根因在 `FlushPlainBuffered`：它忽略了 `SSL_write` 的返回值，然后 `plan.clear()`。**

- TLS record 的明文字段上限是 **2^14 = 16 384 字节**；我们又开着 `SSL_MODE_ENABLE_PARTIAL_WRITE`，所以对一块超过 16 384 字节的 cork 缓冲调用 `SSL_write` 时它只加密前 16 384 字节并**返回已写长度**。旧代码 `if (n <= 0)` 之外不看 `n`，直接 `plan.clear()` —— 那条批次里超出 16 384 字节的尾部**从未加密也从未发出**，对端收到的是一个被截断的帧，于是：小负载一切正常，一旦在途字节到 16 KiB 就或挂死或报错。
- 这与 `kPlaintextChunk` 完全无关（之前把它当可疑点是被 16 KiB 这个数字带偏了）；真正的分界是 **cork 缓冲是否越过了单条 record 的容量**，所以它随 pipeline 深度、连接数、消息大小组合而漂移：`pipe=1` 挂点在 16 384，`pipe=8` 挂点在 2 048×8。含压缩时 4 KB 明文压缩后只剩几十字节，在途远低于阈值，所以压缩路径「看起来是对的」。
- 修复：`FlushPlainBuffered` 现在按返回值推进游标，循环到整块明文都进了 record，写不完的部分留在缓冲里交给刷写定时器；`SSL_write` 返回 ≤0 时保留剩余、返回 false，不再丢数据。
  ```cpp
  std::size_t done = 0;
  while (done < plan.size()) {
    const int n = SSL_write(impl_->ssl, plan.data() + done, (int)(plan.size() - done));
    if (n <= 0) { ERR_clear_error(); plan.erase(0, done); return false; }
    done += (std::size_t)n;
  }
  plan.clear();
  ```
- 同一类错误在 `WriteSome` 里**不存在**（它本来就 `offset += n` 并循环），已核对，无第二处。

修复后 WSS 回显矩阵全过（同窗口，`errors=0`）：1 连接 4 KB / `pipe=8`；4 连接 2 KB、4 KB、8 KB、16 KB、32 KB / `pipe=8`；压缩 + TLS 4 KB 与 16 KB；16 连接 64 B `done=640000`。单测 `1046 tests, 38 failed`（全部 PCDN，与基线一致）。

**更正**：5.17.1 条目里「未修（既有缺陷）」那段针对挂死的描述，根因与结论以本条为准；`uv_check` 不唤醒 poll、以及读路径在写里挂起这两处改动本身是成立的健壮性修复（真实缺陷），但它们不是这个挂死的原因。

## 5.17.1 — 2026-12-27

### transport：TLS 不再为每条 record 清错误队列；读协程不再在写里挂起

`UVPP_TLS_PROF=1`（默认关，热路径只剩一个可预测分支）给 TLS 胶水加了周期级分点计时，回声路径实测（64 B 负载，100 032 条消息）：

| 时间桶 | 每消息 | 占 SSL 相关时间 |
|---|---|---|
| `SSL_read` | 0.486 µs | 46% |
| `SSL_write` | 0.124 µs | 12% |
| `ERR_clear_error` | 0.036 µs | 3.6% |
| `dst.append` | 0.020 µs | 2% |
| `BIO_write` + `pending` + `out_plain.append` | 0.031 µs | 3% |

对照：热循环里同一条 88 B record 解密只要 0.068 µs，加密 528 B record 只要 0.093 µs（内存 BIO、零 syscall）。也就是说 **WSS 的 user 时间约 85% 不在 OpenSSL 里**，而是冷状态与胶水；能删的是胶水。

- `src/transport/tls.cc`：`ReadInto` 每次 `SSL_read` 前的 `ERR_clear_error()` 删除。每条失败路径本来就会清队列，所以进入下一次调用时它必然为空——这 0.036 µs/消息是纯支出。同窗口三对 A/B：带它 1.83 / 1.77 / 1.94 µs，去掉 1.77 / 1.69 / 1.70 µs，三对方向一致。
- 延迟刷从 `uv_check` 换成 **0 ms 一次性 `uv_timer`**。`uv_check` **不会唤醒 poll**：一条 record 在空转的循环里被 cork 进 `out_plain` 后，可能一直等到别的流量碰巧让循环转一圈才出去；而流水线客户端在收到回显前不再发送，两端就此互等。定时器会唤醒 poll；若 socket 满（`FlushPendingNow` 返回 false）则以 1 ms 重试，避免满 socket 变成自旋。
- 新增 `FlushBeforeWait()`：协程去 socket 上等待之前，先把 cork 住的字节尽力刷出去——等回显的对端不会先发数据。
- `ReadChunk` / `ReadInto` 的 `WANT_READ` 分支不再 `co_await FlushPending`。`TryWrite` 只写出一部分时 `FlushPending` 会 `co_await inner_->Write(...)` 等可写，**读者不该因为有待发数据就停止读**；改为先尽力刷（`FlushBeforeWait`），剩下的交给定时器重试。

**未修（既有缺陷，非本次引入，已记录）**：WSS 回显在「流水线客户端的在途字节 ≥ 16 KiB」时仍会挂死——明文 WS 同尺寸正常，uWS 同尺寸正常；16 KiB 这个边界正是 `kPlaintextChunk`，可疑。矩阵：`pipe=1` 时 2 048 / 8 192 通过、16 384 挂死；`pipe=8` 时 2 048 / 4 096 挂死、8 192 / 16 384 客户端报 4 个错误。含压缩时 4 KB 通过（压缩后体积只剩几十字节，在途远低于阈值）。**此前「WSS 4 KiB errors=0」的结论是在非流水线下得到的，pipeline=8 不成立。**

## 5.17.0 — 2026-12-27

### integrations：X4 三个服务客户端（S3 / Elasticsearch / Consul）

- `include/uvpp/integrations/http_error.h`（新）：
  - `HttpError{status, code, message}` + `Reply<T>{value, error}`。**错误三层落地**：`Result` 只表示「没拿到 HTTP 响应」（连接失败/超时/取消/截断），非 2xx 是**值**；`status==0` 表示 2xx。`Reply<T>::ok()` 是唯一判据，`T` 在失败时默认构造。`Void`/`VoidReply` 供无返回值的 PUT/DELETE 用。
  - 相对任务书的签名调整：任务书写作 `Task<Result<std::string>>` 等，但 `Result` 只承载 `int`，无法同时表达「2xx 的值」与「4xx 的状态」，故一律包一层 `Reply<T>`。已在 `docs/PLAN-INTEGRATIONS.md` §8 记录。
- `include/uvpp/integrations/s3_client.h` + `src/integrations/s3_client.cc`（T5）：
  - `S3Options{endpoint, region, bucket, prefix, cred, path_style, max_body_bytes}`、`Create`、`PutObject / GetObject(range) / HeadObject / DeleteObject`、`ObjectUrl(key)`（公开，供 presign/CDN 规则与测试检查 URL 布局）。
  - URL 构造：`path_style` 拼 `endpoint/bucket/<key>`，否则 `bucket.endpoint/<key>`；key **按段** `PercentEncode` 再用 `/` 拼回（`a/b c.txt` → `/bucket/a/b%20c.txt`，不整体编码成 `%2F`）。`prefix` 去尾 `/`、key 去头 `/` 后拼接。
  - 签名：每次请求走 `sigv4::Sign(service="s3", normalize_path=false)`，`x-amz-content-sha256` 由签名器注入；`ToHeaderList` 丢掉 `host`/`content-length`（由 `web::Client` 自己写），避免重复 `Host`。
  - 语义裁决：`PutObject` 超 `max_body_bytes` → `UV_EMSGSIZE` 且**不发请求**（不静默转分片）；`HeadObject` 404 → `ObjectInfo{exists=false}` 成功返回；`GetObject` 404 → `Reply.error{404, NoSuchKey}`；`DeleteObject` 404 视为成功（后置条件成立）；ETag 去两侧引号但保留 `-N` 后缀。
  - 截断判定：仅 `!decoded` 时比较 `Content-Length` 与 `body.size()`，不一致 → `UV_EPROTO`（中间设备截断属传输失败，不是 HTTP 答案）；`GetObject` 响应体超 `max_body_bytes` → `UV_EMSGSIZE`。
  - 错误体：`<Code>`/`<Message>` 由 20 行标签提取器取（`src/integrations/client_util.h::XmlTag`，带属性也能取），取不到时把前 512 字节放进 `message`；不引入 XML 依赖。
  - `Create` 校验：空 endpoint/bucket/凭据、endpoint 带路径前缀 → `UV_EINVAL`；`hash::Available(kSha256)==false` 或 `https://` 端点在 `UVPP_TLS=OFF` 构建下 → `UV_ENOTSUP`。
- `include/uvpp/integrations/es_client.h` + `src/integrations/es_client.cc`（T6）：
  - `EsOptions{base_url, default_index, username, password, api_key}`；认证二选一（同时给 → `UV_EINVAL`）：Basic 由 `Base64Encode` 拼，ApiKey 走 `Authorization: ApiKey <key>`。**不做 SigV4 变体**（AWS OpenSearch 的代码路径复用 `sigv4::Sign(service="es")`，v1 不建半成品分支）。
  - `Index(index, id, body)`：id 非空 `PUT /{index}/_doc/{id}`，空 `POST /{index}/_doc`（ES 生成）；返回响应里的 `_id`（取不到时回退调用方给的 id）。
  - `Bulk(ndjson)`：只补末尾 `
` 与 `Content-Type: application/x-ndjson`，动作行由调用方拼；`items` 用 `json_scan::CountArray` 计数，逐项按 `index/create/update/delete` 四个 action 找 `error.reason`，`failed` 计数、`first_error` 取第一条原因，`taken = items - failed`。
  - `Search(index, body)`：请求体原样透传；`hits.total` 先试 `.hits.total.value`（ES 7+ 对象）再试裸数字（ES 6），两条分支都有用例；返回 `raw` 原始响应体。
- `include/uvpp/integrations/consul_client.h` + `src/integrations/consul_client.cc`（T7）：
  - `ConsulOptions{base_url, token, datacenter}`；token 走 `X-Consul-Token`，datacenter 并入 query（与 `raw`/`passing` 用 `&` 连接）。
  - KV 读用 `?raw`：拿到的是值的原始字节，**不做 base64 解码、不解析 JSON 数组**；404 → `KvValue{exists=false}` 且 `ok()`，其他非 2xx → `HttpError`。
  - `KvPut`/`KvDelete` 按字节比较裸文本 `true`/`false`（Consul 不用 JSON）；`KvDelete` 404 视为成功。
  - `HealthService(name, passing_only)`：`/v1/health/service/{name}[?passing]`；地址取 `Service.Address`，空则回退 `Node.Address`，两者都空则跳过并计入 `skipped`；顶层数组按下标用 `json_scan` 逐个取（上限 4096 条，防畸形响应死循环）。
- 构建：`cmake/modules/integrations.cmake` 追加 3 个源（X1 建立的单一清单）；`CMakeLists.txt` 的 `uvpp_tests` 在 `UVPP_INTEGRATIONS` 下追加 3 个测试源；伞头 `include/uvpp/integrations.h` 增 `http_error.h`，并在 `#if defined(UVPP_HAS_DNS)` 下聚合三个客户端（客户端依赖 `web::Client`）。
- 测试（`tests/unit/integrations/`，18 条）：
  - 新建 `client_fixture.h`：`LoopThread` 封装（**必须 `Start()`**，否则 `loop()` 为 null）、`StartHttp/StopHttp`、`SeenRequest`（method/target/body/query/全部 header 的小写快照 + 请求计数）。三个客户端全部用真实环回 `web::Server` 假服务器打，不 mock `web::Client`。
  - `test_s3_client.cc` 8 条：签名头（`Credential=AKIDEXAMPLE/…/s3/aws4_request`、`SignedHeaders=content-type;host;x-amz-content-sha256;x-amz-date`、`x-amz-date` 16 字节、`x-amz-content-sha256` 64 字节）、按段编码（target 为 `/bucket/a/b%20c.txt`）、超 `max_body_bytes` 零请求、Range 线上区间 `bytes=10-19` 与 `206→partial`、GET 404 的 `Code/Message`、HEAD 42 字节 + ETag 去引号 + 404 不算错误、DELETE 成功 + 403 `AccessDenied`、path/virtual-host 两种 URL 布局 + `prefix` 拼接、`Create` 缺项校验。
  - `test_es_client.cc` 6 条：有 id 走 PUT 且返回 `_id`、Basic 头精确为 `Basic ZWxhc3RpYzpjaGFuZ2VtZQ==`、无 id 走 POST 并读回生成的 `auto-1`、bulk 补末尾换行（服务端收到的 body 末字节为 `
`）+ `taken=1/failed=2/first_error`、`hits.total` 双形态（9 与 7）、400 的 `error.type`/`error.reason`、同时给 Basic 与 ApiKey → `UV_EINVAL`。
  - `test_consul_client.cc` 4 条：`?raw` 原字节 + `query == "raw&dc=dc1"` + `X-Consul-Token`、404 → `exists=false` 且 `ok()`、PUT/DELETE 的 `true` 解析与 DELETE 404 视为成功、health 三实例中一个走 `Node.Address` 回退、一个空地址被跳过（`instances=2, skipped=1`）且 `query=="passing"`。
- 实测：见 `docs/PLAN-INTEGRATIONS.md` §8（双构型全量单测、Off 零符号、层检查 227 头 `#pragma once`）。
- 未开始 / 待环境：X5（Prometheus remote-write）、X6（客户端 `MetricSink` 指标、CI 作业、`UVPP_TLS=OFF` 下 https 端点 `Create()` 返回 `UV_ENOTSUP` 的用例、§18 验收逐条证据）；真 MinIO / ES / Consul 门控用例仍待环境（本机无服务端）。

## 5.16.0 — 2026-12-27

### integrations：X1 脚手架 + X2 pb / snappy / json_scan + X3 SigV4（`docs/PLAN-INTEGRATIONS.md`）

- 构建与归属（X1 / T0）：
  - 新增 `option(UVPP_INTEGRATIONS ... OFF)`，默认不编译；`UVPP_INTEGRATIONS=ON` 追加 `cmake/modules/integrations.cmake` 的 `UVPP_INTEGRATIONS_SOURCES` 并 `target_compile_definitions(uvpp PUBLIC UVPP_HAS_INTEGRATIONS=1)`（OFF 显式 `=0`）；`UVPP_INTEGRATIONS=ON` 且 `UVPP_HTTP=OFF` 在 configure 阶段 `FATAL_ERROR`。
  - 新建 `include/uvpp/integrations/`、`src/integrations/`、`tests/unit/integrations/` 与模块伞头 `include/uvpp/integrations.h`（只聚合本模块，**不**并入 `uvpp/uvpp.h`）；`scripts/ci/check_layers.py` 登记第 11 个模块 `integrations`（允许依赖 `core/platform/transport/web/observability`），0 new violation。
  - 本批落地 4 个算法源（`pb/snappy/json_scan/sigv4`）；S3/ES/Consul/Prometheus 客户端及其测试在 X4/X5 追加到同一 `integrations.cmake` 清单，不建空壳文件。
- `include/uvpp/integrations/pb.h` + `src/integrations/pb.cc`（T1）：
  - `pb::Writer`：`Varint / Int32 / Sint32 / Sint64 / Bool / Double / Float / Fixed64 / String / Bytes / Message(Writer) / Message(callback) / PackedVarint / PackedDouble / bytes / Clear`；负数 `Int32` 符号扩展为 10 字节 varint，zigzag 只用于 `Sint*`；`double/float/fixed64` 显式小端；字段号越界或落在 19000–19999 时忽略写入；空 packed repeated 不写标签。
  - 自由函数 `AppendVarint / VarintSize`；`Message(callback)` 用临时 `Writer` 两遍求长度，不回填 `std::string`。
- `include/uvpp/integrations/snappy.h` + `src/integrations/snappy.cc`（T2）：
  - literal-only 块编码：`varint(原长)` + 每片 ≤60 字节的 1 字节 tag `(len-1)<<2`；空输入 `\x00`。按 PLAN §2 #9 裁决 `Encode(std::string_view) -> std::string`（不失败，覆盖任务书的 `Result` 签名）。
  - 仅测试用 `Decode(compressed, expected_size)`：支持 literal 与三种 copy tag，逐字节前进支持重叠 copy；截断/越界偏移/前导长度不符/尾随垃圾一律 `UV_EINVAL`。
- `include/uvpp/integrations/json_scan.h` + `src/integrations/json_scan.cc`（T3）：
  - `Find(json, path)`：点分路径 + 数组下标、重复键取第一个匹配、字符串返回引号内原始字节；先整篇校验 JSON 合法性再定位，非法 JSON 返回 `nullopt`。
  - `CountArray(json, path)`：数组元素计数（含空数组）。
  - 零分配返回 `string_view`；完整区分字符串内外，`\` 跳过下一字符，字符串内 `{}[]:,` 不破坏结构；深度上限 64（65 层返回 `nullopt`）。
  - `Unescape(quoted)`：`\" \\ \/ \b \f \n \r \t \uXXXX`；仅 BMP 转 UTF-8，代理对（高/低代理）原样保留为 `\uXXXX` 转义不合并；非法转义 `UV_EINVAL`。
- `include/uvpp/integrations/sigv4.h` + `src/integrations/sigv4.cc`（T4，不依赖 X2）：
  - `Credentials / SignOptions / SignedRequest`；`Sign / Presign / CanonicalRequest / StringToSign / SigningKey / HmacSha256 / FormatAmzDate / FormatDate`。
  - HMAC-SHA256 用既有 `hash::Digest(kSha256)` 组合，中间量全程二进制；`hash::Available(kSha256)==false` 时 `Sign/Presign/CanonicalRequest/StringToSign/SigningKey/HmacSha256` 返回 `UV_ENOTSUP`。
  - CanonicalURI 按段 `PercentEncode` 再用 `/` 拼回（`+`→`%2B`、`~` 保留）；`normalize_path=false` 保留 `//`、`.`、`..`，`true` 时消解并合并空段；CanonicalQuery 先解 `%XX`（不把 `+` 当空格）再编码一次、按编码后 key/value 排序；CanonicalHeaders 签 `host` + 全部现存 `x-amz-*` + `content-type/content-md5` + `SignOptions::extra_signed_headers` 显式指定项（小写、去首尾空白、折叠内部空白、多值逗号连接）。
  - `Sign` 写入 `Authorization / x-amz-date`，有 `session_token` 时写 `x-amz-security-token` 并参与签名；`service=="s3"` 时注入并签名 `x-amz-content-sha256`（非 S3 服务不注入，便于复用 AWS 通用测试向量）。`kAuto` 在 https 用 `UNSIGNED-PAYLOAD`、http 用真实 SHA256；http + `kUnsigned` 返回 `UV_EINVAL`；`kPrecomputed` 校验 64 位 hex。
  - `Presign` 把 `X-Amz-Algorithm/Credential/Date/Expires/SignedHeaders`（及可选 `Security-Token`）按 SigV4 排序编码后放查询串，payload 固定 `UNSIGNED-PAYLOAD`，`expires` 限定 1..604800 秒，返回不含 fragment 的完整 URL。
  - 时间格式化用整型 civil-from-days（不用 `strftime`），支持闰年/世纪/1970 纪元/负时间戳。
- 测试（`tests/unit/integrations/`，`UVPP_INTEGRATIONS=ON` 时登记到 `uvpp_tests`）：
  - `test_pb.cc` 6 条：varint 边界、负 `Int32` 10 字节 / `Sint*` zigzag、String/Bytes/Message 长度自洽、packed 与裸拼接一致且空 repeated 不写标签、double/float 小端、`WriteRequest` golden 十六进制逐字节（注释给出 `protoc --encode` 复现命令与 proto 片段）。
  - `test_snappy.cc` 5 条：空输入 `\x00`、60/61 字节切片布局、1/60/61/100KB 随机 round-trip、截断/长度不符/尾随垃圾 `UV_EINVAL`、重叠 copy 与越界 offset 拒绝。
  - `test_json_scan.cc` 6 条：对象/数字形态 `hits.total`、`0.Address`/`2.Port`/数组计数、字符串内伪键与转义不误命中、深度 64 可定位 / 65 返回 `nullopt`、非法 JSON 不崩、`\u4e2d` → UTF-8 三字节 / 控制字符 / 代理对原样保留。
  - `test_sigv4.cc` 11 条：RFC 4231 HMAC 向量、AWS 官方 4 条向量（`get-vanilla / get-vanilla-query-order-key-case / post-vanilla / get-header-value-trim`）CanonicalRequest 与 Authorization 逐字节一致、S3 路径两模式、`+`/空格/中文/`~` 编码、UNSIGNED-PAYLOAD 仅 https 与 `kPrecomputed` 校验、session token 参与签名、Presign 签名可被 `CanonicalRequest` 复算且与 header 签名不同、闰年/世纪/纪元/负数时间格式化。
- 实测：见 `docs/PLAN-INTEGRATIONS.md` §8（ON/OFF 双构型全量单测、ASan+UBSan 28 条、层检查、OFF 零符号与零额外链接、`UVPP_HTTP=OFF && UVPP_INTEGRATIONS=ON` configure 拦截）。
- 未开始 / 待环境：X4（S3/ES/Consul 客户端，环回假服务器 + 真服务门控）、X5（Prometheus remote-write）、X6（客户端指标 / CI 作业 / 真 MinIO 等环境门控）；本批未接任何真实外部服务。
## 5.15.5 — 2026-12-27

### 去掉 `SSL_MODE_RELEASE_BUFFERS`

上下文和 `SSL` 两处都设了这个模式。它的语义是"一条 record 读干之后就把读缓冲还给
堆"，于是**下一条 record 要重新 malloc 一个几 KiB 到 17 KiB 的缓冲**。我们的 WSS 回显
读方向每条 record 只装一条消息（70 字节明文），固定开销按条付，这个重新分配没有任何
摊薄余地。uWS 不设这个模式。

同窗口 A/B（150 016 条消息，四对交替）：

| | user |
| --- | --- |
| 开着 | 1.04 / 1.21 |
| 关掉 | **1.00 / 0.99** |

约 0.04–0.22 µs，四对里方向一致。

### 否掉的猜想：把 `BIO_s_mem` 换成 uWS 那种自定义 BIO（勿再试）

uWS 用 `BIO_meth_new` 造自定义 BIO，写回调直接 `send(MSG_MORE)`、读回调直接从已收到的
缓冲 memcpy。按这个思路实现了完整一版：自定义 `BUF_METHOD`、`CipherState` 双字符串 +
游标、写路径从 `BUF_MEM` 改成游标消费、读路径让 `ReadInto` 直接落进 BIO 服务的缓冲、
`BIO_ctrl_pending` 全部换成游标长度。

（实现中踩到一个必须记下的坑：自定义 BIO 的 `read` 回调在没数据时必须
`BIO_set_flags(BIO_FLAGS_SHOULD_RETRY | BIO_FLAGS_READ)` 再返回 -1，否则 OpenSSL 把 -1
当硬错误，握手直接断连。）

同窗口 A/B 结果：user 0.96 / 1.01（自定义）对 0.96 / 1.07（memory BIO），**没有差别**。
所以 `BUF_MEM` 那一层中转不是成本所在，已回滚，不留在代码里。

### 仍然没有解释的部分

WSS user 我们约 1.00，uWS 约 0.50。两边 `SSL_read` 调用密度（1.13 对 1.14 次/消息）、
`SSL_write` 密度（0.13 对 0.14）、密文与明文字节数、TLS 版本与套件
（TLS_AES_256_GCM_SHA384）、AES-NI 汇编符号全部一致；LTO 无收益、自定义 BIO 无收益、
`RELEASE_BUFFERS` 只值 0.1 µs。剩余约 0.4 µs 在这台机器上无法再归因（没有 perf、
没有硬件计数器）。

## 5.15.4 — 2026-12-27

### 修正 bench 的测量偏差：热路径上的一个全局原子

`--mode ws-echo` 每回声一条消息都做一次 `g_ws_messages.fetch_add(1)`，即一条
`lock xadd`。这一条锁指令被算进 bench 打印的 user 时间里，而用来对照的 `uws_echo`
是纯回声、没有计数器——两边量的不是同一件事。

改成每连接一个局部计数器 `++local_seen`，只在真的设了 `WS_ECHO_MSGS` 自停目标时，
每 64 条才折算一次全局原子：

| | user（同一台机器、同一份源码） |
| --- | --- |
| 修前（每消息一条 `lock xadd`） | 0.39–0.41 µs |
| 修后 | **0.19–0.23 µs** |

**0.19 µs 的差距来自测量工具本身，不是库。** 之前几轮报的明文 user 数字整体偏高，
按这一版口径重读：uvpp 0.20 对 uWS 0.05–0.06。

同时加 `WS_NO_UTF8=1` 消融开关，用来量出文本帧 UTF-8 校验的真实占比：**0.03–0.04 µs**
（读一次 + 写一次，共 128 字节，两边都做）。

### 两条否掉的猜想（勿再试）

- **LTO**：`-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON` 全量重编，user 0.23 对 0.22/0.19，
  无变化。跨 TU 调用不是瓶颈，别再往内联方向找。
- **`send()` 替 `uv_try_write` 的 `write()`**：单独写测试，480 字节单次成本
  `write` 838/859 ns、`send(MSG_NOSIGNAL)` 826/807 ns，差异在噪声内；`writev` 两段
  997 ns 反而更慢。syscall 种类不是差距来源。

## 5.15.3 — 2026-12-27

### 对外协程、对内不建帧：`ReadMessageView` / `WriteMessageFast` 改为 awaitable

方向是「对外接口协程化，内部为了性能用回调」。落地方式不是维护两套执行模型，而是
C++20 的 `await_ready` 快路径：

`ReadMessageView()` 现在返回 `ReadViewOp`（awaitable），`WriteMessageFast()` 返回
`WriteOp`。数据已就绪时 `await_ready()` 直接返回 true，**调用者的协程既不分配帧、
也不挂起**——整次读写在调用者自己的帧里完成。只有真正需要等待的那次（缓冲里没有
完整帧）才 `await_suspend`，用 symmetric transfer 进慢路径协程。

调用点的写法完全不变：`co_await conn->ReadMessageView()`。

同窗口对照（bench 自打的 `getrusage`，16 连接 × 64 B 回显）：

| 路径 | user | sys | 分配/消息 |
| --- | --- | --- | --- |
| `ReadMessage`（owned，协程） | 0.63 | 0.90 | 1.007 |
| `ReadMessageView` + `WriteMessageFast` | **0.35–0.44** | 0.87 | **0.143** |

每消息省掉两个协程帧（读一次、写一次），user 侧 0.2–0.28 µs。`ReadMessage` /
`WriteMessage` 保持原样，awaitable 版本是新增的，两条路径并存。

安全边界：客户端角色要生成 mask key，走慢路径；压缩（payload 达 `deflate_min_bytes`）
走慢路径；控制帧、分片、跨读的帧同样回退。UTF-8 校验失败时把 payload 再 XOR 一次
还原成线上字节（异或自反），交给慢路径按原语义发 1007 close 帧。

## 5.15.2 — 2026-12-27

### 借用式读接口 `ReadMessageView`

新增 `Connection::ReadMessageView()`，返回 `BorrowedMessage`（`string_view` 指向连接
的读缓冲）。单帧、未压缩、且整帧已在缓冲里的情况就地 unmask 并直接交出视图，
**echo 路径的每消息分配从 1.005 次降到 0.15 次**。压缩、分片、跨读三次情况自动回退到
owned 路径（视图指向连接自己的暂存串），语义与 `ReadMessage` 一致。

这是 uWebSockets 交给回调的那种形状：它的 `consume` 就是在共享缓冲上切消息，零分配
零拷贝。`ReadMessage` 保持原样不动，两个接口并存——需要简单就继续用 owned 版。

生命周期是明确的：`payload` 只在下一次读（`ReadMessage` / `ReadMessageView` 或任何
消费输入的动作）之前有效。要让它活得更久，调用方自己 copy。

bench 默认走新接口（`WS_ECHO_OWNED=1` 可切回 owned 版，同一个二进制内对比）。

实测（窗口污染严重，只报同窗口比值）：明文 315–324k vs uWS 377k（84–86 %），
WSS 250k vs uWS 262k+（95 %）。4 KiB 与 permessage-deflate 场景 `errors=0`。

## 5.15.1 — 2026-12-27

### 每消息第二次分配消失；帧头改成栈数组

`ReadPayload` 改为追加语义，直接读进 `message.payload`。原来的形状是先读进一个局部
`std::string`、再 `message.payload += payload`——单帧消息因此多付一次 malloc 和一次
整串拷贝。bench 自带分配归因的口径：**每消息分配从 2.000 次降到 1.005 次**，剩下的
一次就是 `message.payload` 自己的 64 字节分配（超过 SSO 的 15 字节）。

`WriteFrame` 的帧头从 `std::string`（`reserve(14)` 加三次 `push_back`）改为栈上
`char header[14]`，热路径上每消息省一个构造函数和一个析构函数。

分片消息的语义不变：多帧仍累积进同一个 `message.payload`，只是不再经过中转串。

## 5.15.0

### pcdn::resource：P6 安全加固 / 指标与脱敏日志 / 灰度回滚 / 鲁棒性 fuzz（`docs/PLAN-PCDN.md` P6）

- `include/uvpp/pcdn/resource/security.h` + `src/pcdn/resource/security.cc`（T8）：
  - `NonceCache`（`NonceCacheOptions{max_entries, max_nonce_bytes}`）：ticket nonce 防重放台账，`Check(nonce, now_unix, expires_at)` 返回 `kFresh / kReplay / kExpired / kInvalid`；容量满时淘汰 `expires_at` 最早条目，`Forget / Prune / Size / Clear`。
  - `RateLimiter`（`RateLimitOptions{burst, per_second, max_keys}`）：每 key 令牌桶，LRU 淘汰 key，非法配置 fail-closed（恒拒绝），`cost <= 0` 恒放行。
  - `AdmitTicket(ticket, signer, now_unix, check, nonces, limiter, rate_key)`：顺序 限流 → `VerifyTicket`（验签/过期/权限）→ nonce 去重；返回 `TicketAdmission{allowed, status, reject, grant}`，`reject` 区分 `kRateLimited / kInvalid / kExpired / kReplayed / kPermissionDenied`，映射到 §3.5 状态码（17 / 9 / 10 / 11）；伪造票据在验签阶段失败不污染 nonce 台账。新增 `DecodeTicket(ticket)`（`query.h/.cc`）只解析容器不验签，仅用于拒绝原因分类。
  - 删除命令签名：`SignDeleteCommand(request, signer)` 对清空 `auth_context` 后的 `EncodeDeleteBlockCommandRequest` 规范字节签名；`VerifyDeleteCommand(request, signer)` 返回 `Result<bool>`（空 `auth_context` 返回 false）；任一字段被篡改/换密钥即失败。`DeleteResultName(DeleteResult)` 稳定文本名。
  - 幂等执行：`DeleteCommandLedger{Find, Record, Size, Capacity, Clear}` 按 `command_id` 记指纹（规范请求字节 SHA-256 hex）+ 上次响应；`ExecuteDeleteCommand(request, local, auth_ok, now_unix, ledger, side_effect)`：同 ID 同内容回放响应且**不再调用** `side_effect`；同 ID 不同内容 → `UV_EEXIST`；仅 `kQuarantined / kDeleted` 调用 `side_effect`，副作用失败报 `kInternalError` 且不写台账（同 ID 可重试）；`DeleteSucceeded` 为真的结果（含 `kNotFound / kAlreadyCorrect`）写台账；`kAuthError / kHashMismatch / kExpired` 不写台账；空 `command_id` → `UV_EINVAL`。
- `include/uvpp/pcdn/resource/observability.h` + `src/pcdn/resource/observability.cc`（T9 / T8）：
  - `metric_names::*` 常量与任务书 §13 指标名逐字一致（索引服务 / 节点 / 客户端三组共 45 个）；`PcdnMetrics` 门面经 `metrics::MetricSink` 上报（`ResourceQuery(result, version, cache)` 打 `result=/version=/redis=` 标签、`TicketVerifyFailed(reason)`、`DeleteCommand(result)` 同时累计 `quarantine_total` / `delete_total`、`NodeListResponse(blocks, p95_us)`、各字节/延迟单位标注 bytes / us / bytes/s）。
  - 脱敏日志：`RequestLogFields{request_id, file_id_sha256_hex, block_id, piece_id, node_id, detail}` 白名单类型（不含原始 file_id / URL / ticket）；`FormatRequestLog` 单行 `key=value` 且压平换行/空格防注入；`RedactSecret` 非空统一 `<redacted>`。
- `include/uvpp/pcdn/resource/rollout.h` + `src/pcdn/resource/rollout.cc`（T11）：`GrayOptions{canary_per_10000, node_canary_per_10000}`、`HashBucket10000` / `DigestBucket10000`（FNV-1a 确定性分桶）、`SelectResourceTrack` / `SelectNodeTrack`（0 = 全稳定即回滚、10000 = 全灰度、中间按桶号 < 阈值）、`GrayCircuitBreaker`（`window_ms` 滑窗、样本 ≥ `min_samples` 且错误率 > `max_error_rate` 锁存熔断，`Reset()` 复位）。
- `docs/RUNBOOK-PCDN.md`：信任边界（v1 无发布方签名 Manifest / 全密文 / mTLS 部署要求 / Redis・PG 内网隔离）、告警分类口径（Redis 故障 / 源站错误 / 节点损坏 / 投票争议 / ticket 滥用）、索引重建与预热、单 block 修复、节点下线、管理接口与审计字段、灰度放量与回滚步骤、安全容错自检清单。
- 测试（`tests/unit/pcdn/`，追加到 `CMakeLists.txt` `uvpp_tests`）：
  - `test_security.cc` 5 条：`nonce_cache_accepts_first_and_rejects_replay`、`rate_limiter_token_bucket_and_lru_eviction`、`admit_ticket_uses_fresh_nonce_and_maps_rejects`（放行 → 重放拒绝 → 篡改签名不污染台账 → 过期 → 权限不符 → 限流）、`delete_command_signature_rejects_field_tampering`（逐字段篡改 / 换密钥 / 重签）、`execute_delete_command_is_idempotent_and_rejects_id_reuse`（隔离/删除、重放不重复副作用、同 ID 异内容 `UV_EEXIST`、空 ID、副作用失败可重试、鉴权失败/hash 不符不写台账、`kAlreadyCorrect`）。
  - `test_observability.cc` 3 条：`metrics_emit_all_section13_names_and_labels`（全部 45 个指标名、标签、单位、空 sink 安全）、`request_log_never_contains_raw_file_id_url_or_ticket`（脱敏与换行注入压平）、`redis_key_and_value_scan_has_no_raw_file_id_or_url`（Redis key/value 扫描无原始 file_id / URL / `.bin` / scheme，key 全可见 ASCII）。
  - `test_rollout.cc` 3 条：确定性分桶与单调比例、节点分批与 0% 回滚、熔断窗口/阈值/锁存。
  - `test_resource_fuzz.cc` 2 条：envelope 变异 fuzz 1500 轮、各域编解码 / ticket / Redis value 变异 + 纯随机字节 fuzz（600 轮），不崩溃只返回错误。
- 实测：见 `docs/PLAN-PCDN.md` §10（双构型全量单测 + ASan/UBSan 子集 + `check_layers.py` / `check_include_guards.py`）。
- 未完成 / 待环境：真服务进程（`services/resource-index/`、`services/pcdn-node/` 按任务书 §14.3 在 core 外）、mTLS 证书签发与真实双向认证联调、真 Redis / PG 故障注入与索引重建实跑、多节点端到端、libFuzzer 独立二进制与 TSan / 慢网 RSS 实测、Prometheus 抓取与告警规则落地（本批只交付库内判定原语、指标埋点、runbook 与文档）。
## 5.14.5 — 2026-12-27

### TLS：一批消息一条 record

`TryAppendParts` 不再每帧调一次 `SSL_write`，而是把明文攒进 `out_plain`，由
flush 一次性加密。每次 `SSL_write` 都要开一条新 record（+29 字节记录头与标签）
并完整走一遍 AEAD setup；按帧加密等于把这份固定开销付了 8 次。

用 `LD_PRELOAD` 拦 `SSL_write` 量出来的事实：uWebSockets 在 640 000 条消息里只调了
**89 437 次** `SSL_write`（每条 record 装 7.16 条消息），而按帧加密是 640 000 次。
这就是剩下那一微秒的来源。

顺序由 `WriteSome` 入口的 flush 保证：`TryAppendParts` 缓冲的明文永远先于
`WriteV` 的 merge 缓冲出去。`Shutdown` / `Close` / `Drain` / `WriteQueueSize` 均已计入
未加密的明文。

同窗口实测：

| 场景 | 5.14.4 | 5.14.5 | 变化 |
|---|---|---|---|
| WSS qps | 204–219k | **242–249k** | +13–20 % |
| WSS µs/消息 | 2.85（user 1.88 / sys 0.95） | **2.23**（user 1.20 / sys 1.03） | −22 % |
| WSS 每次 write 字节 | 668 | **518**（少 7 个 record 头） | −22 % |

WSS 的 user 侧从 5.14.2 的 3.11 降到 1.20 µs（−61 %）。

## 5.14.4 — 2026-12-27

### 读路径：帧头零协程解析；清错改为按需

1. `Impl::TryReadFrameHeader`：一次 transport read 通常带来整批帧（8 条流水线），
   帧头直接在 `buffer` 上同步解析，不再进入 `ReadExact` 协程链——原来是每条消息
   2–4 个协程帧（2 字节、可选的扩展长度、可选的 mask key 各一次）。缓冲不完整或
   遇到协议错误时回退到原来的 `ReadFrameHeader`。
2. `ERR_clear_error()` 从「每次 `SSL_read` / `SSL_write` 之前」改为「只在真正失败
   之后」，与 uWebSockets 的做法一致。错误队列因此恒为空，`SSL_get_error` 仍能
   正确归因，而成功路径一次清错都不付。

同窗口实测：

| 场景 | 5.14.3 | 5.14.4 | 变化 |
|---|---|---|---|
| WS 明文 qps | 319k | **497k**（三次 305–497k） | +55 % |
| WS 明文 µs/消息 | 1.56（user 0.58 / sys 0.98） | **0.95**（user 0.48 / sys 0.47） | −39 % |
| WSS qps | 227k | 204–219k | — |
| WSS µs/消息 | 3.23（user 2.34 / sys 0.89） | **2.85**（user 1.88 / sys 0.95） | −12 % |

同窗口 uWebSockets：明文 **608k / 0.44 µs**，WSS 262k / 1.55 µs。此后明文 82 %、
WSS 83 %。

### 关于标尺的重要更正

uWebSockets 的 354k 与 608k 是同一份代码在两个不同背景负载窗口的读数——354k 是它
自己把 CPU 打满的结果，不是客户端硬上限。因此此前所有跨窗口的百分比都不能直接
比较；uvpp 的 sys 已与 uWS 持平甚至更低（WSS 0.95 vs 1.05 µs），剩余差距全部在
user 侧（明文 0.48 vs 0.08，WSS 1.88 vs 0.50）。

## 5.14.3 — 2026-12-27

### 写路径：同步批量追加（TryAppendParts）

WebSocket 每帧写出原先要走 `WriteV` 协程：构造 `LockAwaiter`、拷贝 `CancelToken`、
拼 `parts` 跨度、两次 `out_buf_.append` —— 每个 echo 帧 2–3 个协程帧，外加一个
`std::string header` 对象。

`Stream` 新增 `int TryAppendParts(std::span<const std::string_view>)`：非阻塞地把
若干小段同步追加进传输层批缓冲，返回接受字节数；`UV_EAGAIN` / `UV_ENOSYS` 表示
调用方必须回退到 `WriteV`。

- `TcpStream`：`out_buf_` 未达 `kEagerFlushBytes` 就直接 append 并 `ScheduleFlush()`。
- `TlsStream`：先把两段合成一个 TLS record（两次 `SSL_write` 会各加 29 字节记录头
  与标签，并多一次加密），`SSL_write` 之前清错误队列（`SSL_get_error` 依赖队列干净）。
- `WriteFrame` 先走同步路径，成功即 `co_return`，整帧零协程帧。
- 四处 `write_mutex.Lock(token)` 改为 `TryLock()` 快路径，只在竞争时构造 `LockAwaiter`。

同窗口实测（16 连接 × 40 000 消息；`/proc/<pid>/io` + `task/*/stat`）：

| 场景 | 5.14.2 | 5.14.3 | 变化 |
|---|---|---|---|
| WS 明文 qps | 270–281k | **319k** | +14–18 % |
| WS 明文 µs/消息 | 1.94（user 1.02 / sys 0.90） | **1.56**（user 0.58 / sys 0.98） | −20 % |
| WSS qps | 158k | **227k** | **+44 %** |
| WSS µs/消息 | 4.27（user 3.11 / sys 1.16） | **3.23**（user 2.34 / sys 0.89） | −24 % |
| write/消息 | 0.130 | 0.128 | — |

同窗口 uWebSockets：明文 354k / 0.81 µs，WSS 270k / 1.62 µs。即明文 **90 %**、
WSS **84 %**（5.14.2 为 79 % / 58 %）。缺口仍集中在 user 侧（明文 0.58 vs 0.11、
WSS 2.34 vs 0.73），对应读路径每消息 5–7 个协程帧与 `Message::payload` 的每次分配。

## 5.14.2

`perf(stream): hold small writes and batch them into one writev, plaintext too (v5.14.2)`

Plaintext TCP had no batching at all: every echoed WebSocket message was one
`write(2)` of 66 bytes, and `/proc/<pid>/io` confirmed exactly 1.000 write calls
per message. `TlsStream` has held its records back since 5.13.4; `TcpStream` now
does the same through `out_buf_`, flushed by a `uv_check_t` hook at the end of the
loop iteration, by `Drain`/`Shutdown`/`Close`, and at 64 KiB, with
`WriteShared`/`SendFile`/`TryWrite` flushing first so ordering never changes.

Measured on the ping-pong WebSocket echo (16 connections, 64-byte payload,
pipeline 8, same window, `/proc/<pid>/stat` for server CPU):

| | before | after | uWebSockets |
| --- | --- | --- | --- |
| qps | 165k | **270-281k** | 354k |
| user | 1.42 | 1.02 | 0.11 |
| sys | 2.52 | **0.90** | 0.70 |
| total | 3.94 us | **1.94 us** | 0.81 us |
| write(2)/message | 1.000 | **0.130** | - |

So the plaintext gap went from 47% to 79%, and the system time is now within
0.2 us of uWebSockets. Flushing from a `Prepare` hook instead of `Check`, and
flushing eagerly before a read, both measured worse (273k and 218k): the loop
turn is the cheapest place to pay.

`direct_fd_io` measured worse than the memory BIO under this batching and is not
recommended: 135k vs 158k qps on WSS. OpenSSL reads a TLS record in two calls
(5-byte header, then body), so a descriptor-direct socket BIO costs 2.1 recv
calls per message and 43 bytes each, while the memory BIO gets the whole
pipelined batch in a single 722-byte read. The option stays, the docs now say
why it loses.

Unit tests: 1033 tests, 35 failed - the same 35 PCDN failures as before. One
existing assertion (`stream.writev_sends_segments_as_one_pooled_write`) assumed
the segments reached a pooled buffer; they now reach the batch buffer, so it
checks "not one allocation per write" instead of "exactly one".

## 5.14.1

### 可选的描述符直读路径（`TlsOptions::direct_fd_io`）：WSS 明文 81% → 83%

上一版把 WSS 明文拉到 81% 后，判断「剩余差距是 mem BIO 的两次 4 KiB 拷贝，只能靠 fd 直连消除」。这次先验证了可行性，再实现，**结论和预期不一样**。

**可行性实测**（之前只是凭经验断言 libuv 不允许）：

```
uv_tcp 存在但从未 read  → uv_poll_init 成功 (0)
uv_read_start 之后      → -17 (UV_EEXIST)
uv_read_stop 之后       → 成功 (0)
```

只要 TLS 从不触发 inner 的读，描述符就没被 `uv_read_start` 占住，`uv_poll` 可以接管。于是加了一条 opt-in 路径：

- 读侧换成 `BIO_new_socket(fd, BIO_NOCLOSE)`，`SSL_read` 直接 `recv()` 到 OpenSSL 记录缓冲，省掉 libuv 缓冲 → `cipher_buf` → mem BIO 的两次拷贝。
- 写侧**仍是 mem BIO**，cork 的攒批完全保留；flush 用 `write(2)` 直写描述符，因为 `uv_try_write` 会在同一个描述符上 arm `EPOLLOUT`，与 `uv_poll` 冲突。
- 等待用 `uv_poll` + 一个可协程恢复的 `FdWaitAwaiter`。`Close` 的同步尽力 flush 也有 fd 分支。
- POSIX only，默认关；`Poll::FromFd` 失败（描述符已被占用）时静默回落到 mem BIO，功能不受影响。

**收益比预期小得多。** 服务端成本 10.85 → **10.32 µs/消息**（user 6.07→6.85，sys 4.78→**3.48**），吞吐 87.3k → **94.6k**，比值 81% → **83%**。省下的 0.53 µs 基本就是那两次拷贝，比我估的 1 µs 少一半。

### 顺带修正了一个错了三轮的判断

之前每轮都用「uWebSockets 大概 8.7 µs/消息」作为目标（从 112k 吞吐反推）。这次直接测它的服务端 CPU：

| 场景 | uWebSockets 服务端 | uvpp 服务端 |
| --- | --- | --- |
| WS 明文 | **3.50 µs/消息**（0.39 核 @149k） | 5.45 µs（0.90 核 @164k） |
| WSS | **6.33 µs/消息**（0.71 核 @112k） | 10.32 µs（0.91 核 @94.6k） |

三个被推翻的前提：

1. **uWS 的 WSS 并没有打满单核**，只用了 0.71 核——它是被客户端或自身循环限制在 112k，不是 CPU 到顶。所以「8.7 µs」这个目标值本身是错的，真实值是 6.33。
2. **我们的明文 CPU 比 uWS 高 1.95 µs**（5.45 对 3.50），但吞吐反而更高（164k 对 149k）。说明 uWS 明文另有瓶颈（大概率是它每轮循环的处理粒度），CPU 效率高不等于吞吐高。
3. **TLS 增量才是差距所在**：uWS 2.83 µs（6.33−3.50），我们 4.87 µs（10.32−5.45）。差 2.04 µs 不在 IO 拷贝上——fd 直连已经把拷贝拿掉了，只换回 0.53 µs。

所以 WSS 明文这 17% 的差距，主要在 TLS 记录的固定处理开销与协程层，而不是「少一层 memcpy」。要追平得把服务端做到 8.8 µs 以下，目前 10.32。

### 验证

`direct_fd_io` 路径下：HTTPS keepalive 连续 30 次全 200；1 MiB 响应 ×3 次 md5 一致；WSS 明文 94.6k 无错误。默认路径（`direct_fd_io = false`）行为完全不变。

## 5.14.0

### store::postgres：Client 门面 / MetricSink 指标 / PgPoolPort / SQL 导出 / 契约测试（PG6，`docs/PLAN-POSTGRES.md`）

- `include/uvpp/store/postgres/pg_client.h` + `src/store/postgres/pg_client.cc`：`Client` 门面落地（替换旧 `UV_ENOTSUP` 占位）：
  - `Client::Create(loop, ClientOptions)`：`loop == nullptr` → `UV_EINVAL`；`use_server_side_timeout` 时在 `conn.options` 末尾追加 `-c statement_timeout=<command_timeout 毫秒>`（已有 `statement_timeout` 不追加）；`pool.sink` 为空时继承 `ClientOptions::sink`；`Pool::Create` 失败原样返回；建好后快照进程级计数基线。
  - `Client::Execute(query, token)`：`pool->Acquire(token)` → `lease.conn().Execute(query, token)` → **Release 之前**快照 `last_sql_error().SqlState()` 与首结果集行数 / 影响行数 → `co_await lease.Release()`（主成功而 release 失败取 release 错误）→ 上报指标：`pg.query.total`、`pg.query.latency_us`（hist，us）、失败 `pg.query.errors`（标签 `sqlstate_class=<SQLSTATE 前两位>`，非 SQL 错误 `local`）、成功行结果集 `pg.query.rows` / 命令结果集 `pg.query.affected`，以及 `pg.pool.idle` / `pg.pool.total` gauge 与进程级计数自上次上报以来的增量（`pg.tx.begin/commit/rollback/retries`、`pg.cancel.sent/timeout`、`pg.result.oob_access`、`pg.decode.raw_fallback`，无标签；`pg.decode.raw_fallback` 暂无 `oid` 维度）。另有 `Acquire(token)` / `pool()` / `loop()` / `options()` / `idle()` / `total()` / `Close()`（析构调 Close）。
- `pg_pool.{h,cc}` 池指标：`PoolOptions::sink`（`std::shared_ptr<metrics::MetricSink>`）；`Acquire` / `Return` / `Clear` / `Close` 上报 `pg.conn.created/closed/failed`、`pg.conn.connect_us`（hist，us）、`pg.session.init_failed`、`pg.pool.acquire_waits`、`pg.pool.acquire_timeouts`、`pg.pool.cooldown`（gauge 0/1；`53300` 冷却置 1，恢复或关闭清 0）。`Connection::Create` 新增 `bool* session_init_failed` 出参（会话五条 SET 阶段失败 / 超时 → true），供池区分 `pg.session.init_failed`。
- **修复（PG5 遗留缺陷）**：`Lease::ResetAndReturn` 对不健康连接只做 `Poison()+Close()` 而没通知池，`Pool::total()` 名额永久泄漏（一名连接超时作废后池以为已满，不再建连）；改为有池一律交还 `Pool::Return`（不健康 / 池已关 / 满由池内统一 `Close()` + `--total` + `WakeOne()`）。由 `pg_pool_port.transport_timeout_discards_connection_and_next_query_rebuilds` 暴露并锁定。
- `include/uvpp/pcdn/resource/pg_port.h` + `src/pcdn/resource/pg_port.cc`：`PgPoolPort final : PgCommandPort`（`explicit PgPoolPort(store::postgres::Pool&)`，整体在 `#if UVPP_HAS_POSTGRES` 内）：文本参数透传、空参数 `string_view{}`（`data()==nullptr`）→ `Param::Null()`、`Query::Make` 失败在借连接之前 `UV_EINVAL`、只接受单结果集（`size()>1 → UV_EPROTO`）、行单元 `Value::RawText()`（NULL → `nullopt`）、命令结果 `rows` 为空且 `affected_rows = ResultSet::affected_rows()`（行结果 `affected_rows` 固定 0）、`command_tag` 留空、错误原样透传、主成功而 release 失败取 release 错误；`cmake/modules/pcdn.cmake` 新增 `UVPP_PCDN_POSTGRES_PORT_SOURCES`，`CMakeLists.txt` 的 `if(UVPP_POSTGRES)` 块接入。
- `docs/sql/0001_pcdn_catalog.sql`：从 `PgSchemaSql()` 原样导出（2311 字节，与函数逐字节相等；列名已是 P7 对齐后的 `file_id_sha256` / `block_sha256`）。
- 测试（追加到 `CMakeLists.txt` 的 `if(UVPP_POSTGRES)`，全部跑在 `tests/unit/store/fake_pg_server.h` 假服务端上、不连库；`uvpp_tests` 新增 `UVPP_SOURCE_DIR` 编译宏供 SQL 文件定位）：
  - `tests/unit/store/test_pg_client.cc` 5 条：`create_validates_and_executes_with_metrics`（Create 校验 `UV_EINVAL`、sink 继承、`SELECT 1` 结果、`pg.conn.created/connect_us` / `pg.query.total/latency_us/rows` 与池 gauge、第二次复用连接、Close 计 closed）、`server_side_timeout_option_is_appended_once`、`sql_error_emits_sqlstate_class_and_keeps_connection`（`42P01 → UV_ENOENT`、`sqlstate_class=42`、连接回池复用）、`cooldown_gauge_and_failed_acquire_metrics`（`53300` → failed / cooldown=1，冷却期 `UV_EAGAIN` 且记 `sqlstate_class=local`，恢复后 created=1 / cooldown=0）、`process_counter_deltas_are_reported`（事务 begin/commit 与越界读增量在下一次 Execute 上报）；另有 `PGTEST_DSN` 门控 `pg_bench.real_database_single_connection_select_and_inserts`（1000 次 `SELECT 1` + 事务内 500 次参数化 INSERT 后回滚并打印耗时；本机 SKIP）。
  - `tests/unit/pcdn/test_pg_port.cc` 4 条：`maps_rows_nulls_and_command_results`（行 / NULL / 命令 `affected_rows` / 空参数 NULL / 单连接复用）、`sql_error_maps_and_connection_returns_to_pool`、`query_make_rejects_bad_placeholders_before_acquire`（不建连、不占池）、`transport_timeout_discards_connection_and_next_query_rebuilds`（`Silent` + `command_timeout=150ms` → `UV_ETIMEDOUT`、连接丢弃 `total==0`、下一条重建 `connections()==2`）。
  - `tests/unit/pcdn/test_pg_catalog_contract.cc`：一套 `RunCatalogContract` 覆盖 `ResourceCatalog` 全部 15 个方法（资源接入幂等 / 改长度 `UV_EINVAL`、分页升序、状态更新与未知 `UV_ENOENT`、block 权威写入 / 已确认 hash 冻结 `UV_EEXIST` / 分页、部署任务、投票唯一且重复不覆盖、副本 upsert + 可选字段 NULL 语义 / 排序 / 删除 `UV_ENOENT`）；假端口路径用有状态 `InMemoryPgPort`（按 catalog 的固定 SQL 子集模拟），真库路径 `PGTEST_DSN` 门控（`Client` + `PgPoolPort` + `PgCatalog`，逐条执行 `PgSchemaSql()` 建表、唯一 tag 隔离，本机 SKIP）；`pg_schema.sql_file_matches_pg_schema_sql_bytes` 逐字节比对导出文件与 `PgSchemaSql()`。
  - `tests/unit/store/pg_test_dsn.h`：从 `test_pg_tx.cc` 抽出 `uvpp_test::ParseDsnForTest`（`test_pg_tx.cc` 改为 include）。
- 实测（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）：ON 构型 **1269 项 0 失败**（1256 + 13 新增，其中 2 条 `PGTEST_DSN` SKIP：真库 bench 与真库契约）；默认 OFF 构型 **1105 项 0 失败**；`pg_` 过滤 **86 条 0 失败**（2 SKIP）；ASan + UBSan 独立小二进制（`test_pg_{error,result,param,connection,tx,pool,client}.cc` + `test_pg_port.cc` + `test_pg_catalog_contract.cc`，链接加 `-lcrypto -lssl -lz`）**80 项 0 失败、无 ASan/UBSan 报告**（`ASAN_OPTIONS=detect_leaks=0`；`detect_leaks=1` 下 LSan 仍只报既有 `FramePool` 线程本地帧缓存块，非本批新增；ASan 抓到过契约测试里临时 `[&]` lambda 协程的 stack-use-after-scope，已改为具名协程函数）；`check_layers.py` OK（0 new / 42 grandfathered；测试按目录归属模块，`PgPoolPort` 与契约测试放 `tests/unit/pcdn/`）；`check_include_guards.py` **213 头全 `#pragma once`**；OFF `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。
- 未完成 / 待环境（显式列出）：`PGTEST_DSN` 门控的真库契约与 §19.5 bench（10k `SELECT 1` 同 pgbench 30% 内、批量插入）以及 §19.4 真库集成 1–6、11、13、14 本地无 postgres 服务端 **未实跑**；`pg.cancel.timeout` 仍无慢速取消目标未实测；`pg.decode.raw_fallback` 无 `oid` 标签（只报无标签总数）；`PgPoolPort` 多结果集 `UV_EPROTO` 分支假服务端造不出，仅代码路径；`MetricSink` 的进程级计数按 client 维度增量上报，同进程多 client 共用一个 sink 时会重复计入（单 client 单 sink 精确）。
## 5.13.4

### TLS 延迟 flush（cork）：WSS 明文 62–73% → 77–81%，WSS+deflate 165% → 229%

pipeline 场景下客户端一个 TCP 段发 8 条消息，服务端加密后每条记录立刻 `TryWrite`，等于 **8 条消息 8 次 `write()` 系统调用**。而明文路径本来就能让内核合并。这一版的 flush 不再是"写完立刻发"，而是推迟到真正需要的三个点：

1. **读路径要在 socket 上阻塞之前**——`ReadInto`/`ReadChunk` 的 `WANT_READ` 分支原本就有 `FlushPending`，现在它是攒批的出口：8 条 echo 的密文在这里一次发出。
2. **本轮事件循环结束**——新增 `Check` 钩子（`uv_check_t`）。写完之后如果应用不再读（比如写后 `co_await` 一个定时器），数据不会卡在 BIO 里等下一次写。
3. **`Close()` / `Shutdown()` / `Drain()`**——`Close` 走同步尽力版 `FlushPendingNow()`（不能挂起），`Shutdown` 和 `Drain` 走完整的异步 flush。

`kEagerFlushBytes = 64 KiB`：pending 超过这个值立即 flush，延迟攒批不会变成无界缓冲。`WriteQueueSize()` 现在把 cork 在 BIO 里的字节算进去，否则水位检查会报告空队列。

**修了一个语义缺口**：`Drain(low)` 原本只排空 inner 队列，cork 的记录还没进去，会在仍有数据未发时返回。现在先 `FlushPending` 再 drain。

同窗口交替先手实测（16 连接、4 KiB、pipeline 8）：

| 场景 | 改动前 | 改动后 | 竞品 | 比值 |
| --- | --- | --- | --- | --- |
| WSS 明文 | 62–73%（68–86k） | **77% / 81%**（86.7k / 87.3k 中位） | 115.3k / 107.6k | 从 62–73% 提升 |
| WSS + deflate | 165% | **229% / 219%** | 41.1k | 从 165% 提升 |

服务端成本（`getrusage`，16 连接 4 KiB）：

| | user | sys | 合计/消息 |
| --- | --- | --- | --- |
| 改动前 | 5.87 µs | 7.87 µs | 13.74 µs |
| 改动后 | 6.07 µs | **4.78 µs** | **10.85 µs** |

`/proc/<pid>/io` 印证了来源：**write 从 1.000 次/消息降到 0.150 次/消息**（8 条合 1 次），read 保持 0.150。sys 降的 3.09 µs 就是省掉的 write 与事件循环往返。

**正确性验证**：HTTPS keepalive 连续 40 次请求全部 200 且 body md5 一致；1 MiB 响应 ×5 与 4 MiB 响应无截断；HTTPS 对 nginx 无回归（max 126% / 中位 113%）。

**剩余差距**：WSS 明文 81% 对 100%，服务端 10.85 µs 对 uWebSockets 约 8.7 µs。差的约 2 µs 是架构层——libuv 读缓冲 → `cipher_buf` → mem BIO → OpenSSL 记录缓冲，比 `SSL_set_fd` 直连多两次 4 KiB 拷贝。libuv 不允许同一 fd 同时挂在 `uv_tcp_t` 与 `uv_poll_t` 上，要绕过就得 `dup` fd 并重写 `TcpStream` 的关闭/EOF 语义，属于下一轮。

## 5.13.3

### 零拷贝读接口 `Stream::ReadInto`；TLS 读写缓冲复用与 BIO 直写；zlib-ng 可选构建；测量方法学修正

**读路径。** 新增 `Stream::ReadInto(std::string&, CancelToken)`：libuv 的读缓冲直接 `append` 进调用方缓冲，省掉每个 chunk 一次 `std::string` 分配加一次拷贝。`TcpStream` 与 `TlsStream` 各自覆盖，默认实现仍是 `Read` + append 以保持兼容。`websocket.cc` 的 `Fill()` 改用它，并把「回收已消费前缀」提到读之前。

实现上 `detail::ReadSlot` 多了 `std::string* sink` 字段，`StreamReadIntoAwaiter` 在构造函数里记下 `dst->size()` 作为返回值基准——这一处踩过坑：最初在 `await_resume()` 取 `dst_->size()`，但 sink 模式下数据在挂起期间已写进 `dst`，返回值恒为 0，导致 TLS 握手死循环。

**TLS。** `ReadChunk` 不再每次分配 `std::string chunk(16 KiB)`，改用 `Impl::plain_buf`（只分配清零一次）；`PumpCiphertext` 走 `inner_->ReadInto(cipher_buf)`，一次 `BIO_write` 交接。写路径 `FlushPending` 改用 `BIO_get_mem_data` 拿到 mem BIO 内部指针直接 `TryWrite`，整条记录发出后 `BIO_reset`，短写或 `EAGAIN` 才回落到 `BIO_read` + 扣除已发字节。

`ReadInto` 额外做了一次「排空已到达的密文」：`SSL_read` 一次只返回一条记录，pipeline 8 的对端在一个 TCP 段里发 8 条消息时，明文 TCP 一次 `ReadInto` 就能交回 32 KiB，而 TLS 侧原本要 8 次 await 往返。现在已到达的密文在返回前全部解出，不引入额外延迟（只消费已到的密文，BIO 空即停）。

**deflate 参数。** `deflateInit2` 的 `memLevel` 8 → 5（哈希表 128 KiB → 16 KiB），`Compress` 输出初值从 `max(64, input/2+64)` 改为「输入 < 512 仍用老公式，否则 256」。

**zlib-ng 可选。** 新增 `UVPP_ZLIB_PREFIX` 构建变量：设定后直接按 `<prefix>/include/zlib.h` + `<prefix>/lib/libz.a` 建 `ZLIB::ZLIB` imported target。必须这样做是因为 CMake 自带 `FindZLIB` 优先于安装的 config 包，而 `CMAKE_FIND_PACKAGE_PREFER_CONFIG=ON` 又会连带破坏 libuv 的 target 解析。默认构建仍用系统 zlib。

**测量。** `benchmarks/io_path.cc` 的 `ws-echo` 新增 `WS_ECHO_MSGS=N` 自停与 `getrusage` 打印 `cpu/message`，用来把吞吐数字拆成服务端成本。同窗口实测（16 连接、4 KiB、pipeline 8）：明文 5.45 µs/消息，TLS 13.74 µs/消息。

修正了压测顺序偏差：固定「每轮先 uvpp 后竞品」时，谁先跑谁吃亏（背景负载周期约 10 s），配对数据可以完全反相关（R1 uvpp 158k / 竞品 103k，R2 uvpp 84k / 竞品 167k）。改成奇数轮 uvpp 先、偶数轮竞品先之后数字立刻自洽。

八个格子同窗口交替先手，取每格最大值与中位：

| 场景 | uvpp | 竞品 | 比值（max / 中位） |
| --- | --- | --- | --- |
| HTTP | 133,425 | 108,224 | 123% / 123% |
| HTTPS | — | — | 110% / 110% |
| HTTP + gzip | — | — | 113% / 113% |
| HTTPS + gzip | — | — | 108% / 108% |
| WS 明文 4 KiB | 164,649 | 167,170 | 98.5% / 112% |
| WS + deflate | 90,103 | 44,187 | 204% / 191% |
| WSS 明文 | 86,132 | 117,297 | 73% / 62% |
| WSS + deflate | 68,994 | 41,927 | 165% / 165% |

压缩场景领先主要来自 zlib-ng（`inflate` 8.4 µs → 0.9 µs，`deflate` 9.2 µs → 4.0 µs），系统 zlib 下两边压缩成本近似相等。

**WSS 明文仍未追上，如实记录。** 服务端 TLS 比明文多 8.3 µs CPU/消息。系统调用次数不是原因：`/proc/<pid>/io` 实测两者 read 0.126 次/消息（pipeline 8 摊薄）、write 1.00 次/消息，完全一致。差在架构上多一层 mem BIO 与 libuv 读缓冲的往返拷贝（user 侧 4 µs 可解释），剩余 4.3 µs 的 sys 归因需要 `strace`/`perf`，本环境两者都不可用。要真正追平 uWebSockets 需要把 fd 直接交给 OpenSSL，那会破坏 libuv 的读缓冲集成，属于架构级改动。

**已被数据否决（勿重试）：** `deflateReset` 是 WS 压缩主因（实测 711 ns，改 memLevel 端到端仅 +4%）；连续压缩窗口快于每消息重置（zlib-ng 下 31–35k vs 37–90k）；服务端 CPU 是明文 WS 吞吐瓶颈（4.72 µs/条时只跑到 78k，约 37% CPU，瓶颈在客户端或 RTT）。

## 5.13.2

### 修正 README 与基准文档里被文件系统污染的 nginx 对照值

上一版 README 写的是「uvpp 115,833 QPS、nginx 66,167、175%」。那个 nginx 数字来自 overlay 根文件系统（默认不开 `open_file_cache`，每请求 `stat`+`open`+`read`+`close` 约 760 µs），把引擎本身淹没了。同窗口重测：uvpp 133,425 / nginx 108,224（站点放 tmpfs）= **123%**。

- README（中英两版逐句对应）表格由 4 行扩到 9 行，补齐 HTTPS、HTTPS+gzip、WS+deflate、WSS、WSS+deflate；正文把「175% 是上限」改为「123%」，并新增一段说明 nginx 文档根必须放 tmpfs 这个前提。
- `docs/BENCH-IO-PATH.md` 顶部新增「对照组的服务端文件放在哪，比实现差异大一个数量级」一节，同时记下 uWebSockets echo 示例的 `compress=false` 陷阱与 `server_no_context_takeover` 不遵守的事实。

## 5.13.1

### WS 压缩：每条消息 169 µs → 10.8 µs；TLS 写路径与四协议压缩基准

`permessage-deflate` 在 `no_context_takeover`（浏览器行为，默认）下要求每条消息用干净的压缩窗口。原实现走 `deflateEnd` + `deflateInit2`，等于每条消息重新分配并清零 256 KiB 窗口状态。本机微测（4 KiB 消息、`Z_SYNC_FLUSH`、10 万次）：

| 形状 | 每条 |
| --- | --- |
| `deflateInit2` + `deflate` + `deflateEnd` | 169,242 ns |
| `deflateReset` + `deflate` | **10,820 ns** |
| 连续窗口 | 12,880 ns |
| `inflate`（21 B → 4 KiB） | 2,593 ns |

新增 `DeflateCodec::Reset()`：已初始化的 `z_stream` 用 `deflateReset`/`inflateReset` 归位，只有首次使用才 `Start()`。同窗口实测：WS 明文 + deflate 33.6k → **39.3k QPS**，WSS + deflate 30.8k → **33.9k**。

解压输出缓冲改为以「本连接见过的最大消息」为起点分配，省掉 256→512→1024→2048→4096 的四次 realloc。试过「连接级复用缓冲 + 末尾返回拷贝」，实测更慢（32.0k），已回退——返回时那次 4 KiB 拷贝吃掉了省下的 realloc。

TLS 写路径：合并缓冲与 flush 缓冲改为 `Impl` 成员复用；新增 `Stream::TryWrite`（`uv_try_write` 直通）与 `TcpStream::TryWrite`，`FlushPending` 先试同步写。这三项收益在噪声内（WSS raw 72.3k → 73.4k），如实记录。核实了 `TlsStream::WriteV` 并不是两段各一次 `SSL_write`，而是合并成一条记录（抓帧：4 KiB 消息回帧 21 字节、RSV1 置位）。

四个协议 × 是否压缩，同窗口交替三轮中位：

| 场景 | uvpp | 竞品 | 比值 |
| --- | --- | --- | --- |
| HTTP/1.1 raw 1 KiB | 133,425 | nginx 108,224 | 123% |
| HTTPS raw | 71,163 | nginx 64,842 | 110% |
| HTTP/1.1 + gzip | 78,207 | nginx 69,331 | 113% |
| HTTPS + gzip | 57,097 | nginx 53,060 | 108% |
| WS 明文 raw 4 KiB | 141,519 | uWS 160,962 | 88% |
| WS + permessage-deflate | 38,522 | uWS 54,877 | 70% |
| WSS raw | 72,343 | uWS 119,674 | 60% |
| WSS + permessage-deflate | 33,907 | uWS 52,007 | 65% |

顺带纠正一个错结论：此前「nginx 1 KiB 只有 66k、uvpp 是它的 175%」不成立。nginx 默认不开 `open_file_cache`，站点放在项目卷（overlay）上每请求 `stat`+`open`+`read`+`close` 要 ~760 µs，把引擎本身完全淹没；站点挪到 tmpfs 后同一 nginx 是 119k。现在 uvpp 相对 nginx 是 123%，不是 175%。

工具：`benchmarks/ws/wsc.c` 支持 permessage-deflate（含连续窗口解压）与 `-DWSC_TLS`；新增 `benchmarks/http/hc.c`（最小阻塞 HTTP/1.1 keep-alive 客户端）；`benchmarks/io_path.cc` 支持 `--tls`、`--https`、`--ws-deflate`、`--ws-takeover`。

单测：`1033 tests, 35 failed`，与改动前一致（失败全在 PCDN 资源面）。
## 5.13.0

### store::postgres：连接池本体（PG5，`docs/PLAN-POSTGRES.md`）

- `include/uvpp/store/postgres/pg_pool.h` 补齐 `Pool` 类文档（`Create` 校验项、`Acquire` 三步顺序、`acquire_timeout` 总预算语义、`53300` 冷却、`idle_timeout` 惰性淘汰），新增私有 `WakeOne()`；`src/store/postgres/pg_pool.cc` 落地 `Pool` 本体（替换 PG4 的 `UV_ENOTSUP` 占位）：
  - `Pool::Create(loop, ConnectionOptions, PoolOptions)`：`loop` 为空 / `max_total == 0` / `max_idle > max_total` / `acquire_timeout` 或 `idle_timeout` 为负 → `UV_EINVAL`；`~Pool()` 调 `Close()`。
  - `Pool::Acquire(CancelToken)`：先 `Timeout::Arm(loop, token, acquire_timeout)` 起**整次 Acquire 的总预算**（等待 + 建连 + 校验共用；到期 `UV_ETIMEDOUT`，调用方 `token` 取消返回其原因码、缺省 `UV_ECANCELED`）。入口短路：池已关闭 `UV_EBUSY`、冷却期内 `UV_EAGAIN`（都不发起建连）。循环：① 复用队首空闲连接——`!healthy()` 或空闲超过 `idle_timeout` 则关闭并 `--total` 继续；`validate_on_acquire` 时发 `SELECT 1`，失败 `Poison()+Close()`、`--total`，若预算已结束或已重试过一次就返回该失败，否则标记 `retake` 重跑（**最多重取一次**）；② `total < max_total` 时 `++total` 在预算内 `Connection::Create`，失败 `--total`，`error_text` 命中 `53300` / `too many clients` / `remaining connection slots are reserved` 时置 1 s 冷却，返回原始建连错误码（预算到期/取消则映射回预算原因码）；③ 否则入 FIFO 等待队列（`deque<shared_ptr<Waiter{Event}>>`），`co_await waiter->event.Wait(timeout.token())`，等失败 → 标记取消、从队列摘除并返回预算原因码，等成功 `continue` 从 ① 重跑。
  - `Pool::Return(conn)`（由 `Lease::ResetAndReturn` 在 `ROLLBACK` 与健康检查之后调用）：池未关、`healthy()`、`max_idle > 0` 且 `idle.size() < max_idle` → 入空闲队列（记 `since`）并 `WakeOne()`；否则 `conn->Close()`、`--total`、`WakeOne()`。
  - `Pool::WakeOne()`：弹队首未取消的 waiter 并 `Event::Set()`。`Clear()` 丢弃全部空闲连接并 `total -= n`；`Close()` 再丢弃空闲连接、把所有 waiter 标取消并 `Set()`（它们醒来看到 `closed` 得 `UV_EBUSY`），幂等；借出的连接归还时关闭并 `--total`。`idle()`/`total()` 只在池的 loop 线程读写。PG 侧 `PoolOptions` 仍无 `MetricSink`（PG6 接指标）。
- 测试：`tests/unit/store/fake_pg_server.h` 新增 `SetStartupError(sqlstate, message)`（Startup 阶段回 `FATAL` 错误并断开，空 state 取消）与 `connections()`（协议 3.0 通过的累计连接数）。新增 `tests/unit/store/test_pg_pool.cc` 13 条（`pg_pool.*`，全部跑在假服务端上、不连库）：`create_validates_options`、`acquire_creates_then_reuses_idle`（首次新建不校验 → 归还 → 复用同连接只跑 1 次 `SELECT 1` → `~Lease` 游离协程归还 → `Close()`）、`max_total_parks_waiters_in_fifo_order`（`max_total=1`、两个等待者按 FIFO 依次拿到）、`acquire_timeout_returns_etimedout`、`acquire_token_cancel_returns_ecanceled`、`close_wakes_waiters_with_ebusy`（等待者 `UV_EBUSY`、关闭后 `Acquire` `UV_EBUSY`、归还时连接关闭且 `total` 归零）、`validate_failure_discards_and_retries_once`（`08006` → 丢弃旧连接 → 新建成功，`connections()==2`）、`validate_retries_at_most_once`（两条空闲连接都坏 → 只重取一次、返回 `UV_EPIPE`，不再建第三条）、`too_many_connections_puts_pool_into_cooldown`（首次返回原始建连错误，冷却期内 `UV_EAGAIN` 且不发起建连，1 s 后恢复）、`idle_timeout_evicts_stale_connection_on_acquire`、`max_idle_zero_closes_on_return`、`pooled_transaction_returns_connection_after_rollback_and_dtor`（显式 `Rollback` 后归还不再补发；事务不收尾 → `~Transaction` → `~Lease` 补一次 `ROLLBACK` 后回池，全程同一条连接）、`retry_transaction_retries_serialization_failure`（`40001` → `ROLLBACK` → 重试成功 `COMMIT`、`TxRetryCount()+1`；不可重试错误只回滚一次不重试；`max_attempts=0 → UV_EINVAL` 不碰池）。`test_pg_tx.cc` 里 PG4 的占位用例 `pg_tx.pool_create_is_still_not_supported_in_pg4` 改为 `pg_tx.pool_create_is_available_after_pg5`（`Pool::Create` 合法参数返回可用池）。
- 实测（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）：ON 构型 **1256 项 0 失败**（含 `pg_pool` 13 条；1 条 `PGTEST_DSN` 门控 SKIP）；默认 OFF 构型 **1105 项 0 失败**；`pg_` 过滤 **73 条 0 失败**（1 条 `PGTEST_DSN` SKIP）；ASan + UBSan 独立小二进制（`test_pg_{error,result,param,connection,tx,pool}.cc`）**67 项 0 失败、无 ASan/UBSan 报告**；`check_layers.py` OK（0 new violations / 42 grandfathered）；`check_include_guards.py` 211 头全 `#pragma once`；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。
- 未完成 / 待环境：§19.4 真库集成 13（池：4 并发 `Acquire` / 2 等待 / 归还依次通过 / 等待超时）与 14（真库 `53300` 冷却）本地无 postgres 服务端，**未写成 `PGTEST_DSN` 门控用例、待环境**（与 PG4 的 1–6、11 同列）；§19.5 性能（10k `SELECT 1`、10k 批量插入）待环境且归 PG6；`pg.cancel.timeout` 分支仍无慢速取消目标（同 PG4）；`pg_client.cc` 门面、`PgPoolPort`、`PgSchemaSql` 导出、MetricSink 接线在 PG6。

## 5.12.0

### store::postgres：事务 / 租约归还 / PQcancel / 阶段预算（PG4，`docs/PLAN-POSTGRES.md`）

- `pg_connection.{h,cc}`：
  - 阶段预算拆成两段（任务书 §13.2）：`connect_timeout`（默认 5000 ms，盖建连 TCP + TLS + 认证）在 `PQsetnonblocking` 之后 `Disarm`；随后起 `session_timeout`（默认 3000 ms）盖五条会话 `SET`。会话初始化超时的 `error_text` 为 `postgres: session init timed out`（与建连超时的 `postgres: connect timed out` 区分）。
  - `TxStatus`（`kIdle`/`kActive`/`kInTx`/`kInError`/`kUnknown`）+ `TxStatusName` + `Connection::transaction_state()`：`PQtransactionStatus` 的语义镜像；`transaction_status()` 原样保留。
  - `RequestCancel()`：`PQgetCancel`（在 `PQfinish` 之前把 host/port/pid/secret 拷进 `PGcancel`）→ `Work::Submit(loop, [cancel]{ PQcancel(...); PQfreeCancel(cancel); }, after)` 在 `Work` 线程池发 CancelRequest（不等结果、不碰 loop 对象）；`cancel_timeout`（默认 1000 ms）只计时不打断，到点 `CancelTimeoutCount()` +1（`pg.cancel.timeout`）；成功提交记 `CancelSentCount()`（`pg.cancel.sent`）。队列未收下时在 loop 线程 `PQfreeCancel` 并停表。
  - `Execute` 拆为 `ExecuteImpl(query, token, allow_in_error)` + 私有 `ExecuteControl(sql, token)`：控制语句（`BEGIN`/`COMMIT`/`ROLLBACK`）走 `Query::Make(sql, 空参数)` 再进同一执行循环，放行 `PQTRANS_INERROR`；业务 `Execute` 仍拦 `INERROR → UV_EPIPE`（不 Poison，连接还活着）。传输入口 kWritable / kReadable 的 `status < 0` 统一走 `abort_statement`：预算已取消 → 先 `RequestCancel()` 再 `Poison()+Close()`，返回原因码。
- `pg_pool.{h,cc}`（PG4 只落事务与租约骨架；池本体的 `Create`/`Acquire` 仍 `UV_ENOTSUP`，PG5 落地）：
  - `Lease::Adopt(shared_ptr<Connection>)`：把独立连接包成租约（无池可归还时，复位后直接 `Close()`）。`Lease::~Lease` 若仍持有连接：把「`ROLLBACK` → 交还池 / 关闭」交给游离协程 `Spawn(conn->loop(), ResetAndReturn(...))` 异步完成（loop 已停则同步 `Poison()+Close()`）；move 赋值覆盖旧租约时同样走归还路径，不丢连接。`co_await lease.Release()` 显式等待并拿到 `ROLLBACK` 的错误码。
  - `Lease::ResetAndReturn` 固定归还顺序（§15-3）：`state()==kReady && transaction_state()!=kIdle` → `ExecuteControl("ROLLBACK")`（成功才计 `pg.tx.rollback`，不执行 `DISCARD ALL`）→ 健康且有池交 `Pool::Return`，否则 `Poison()+Close()`。
  - `Transaction::Begin(Lease, IsolationLevel)`：空租约 `UV_EINVAL`、不健康 `UV_EPIPE`、否则 `ExecuteControl("BEGIN ISOLATION LEVEL <read committed|repeatable read|serializable>")`。`Execute` / `Commit` / `Rollback` 在非活动事务上 `UV_EPROTO`；`Commit`/`Rollback` 无论成败都清活动标志（`COMMIT` 之后归还路径不再多发一次 `ROLLBACK`）。`~Transaction` 只置标记不做 IO（评审锚点）。
  - 进程级计数：`TxBeginCount()` / `TxCommitCount()` / `TxRollbackCount()` / `TxRetryCount()` + `NoteTxRetry()`（PG6 接 `MetricSink`）。
  - `RetryTransaction(Pool&, IsolationLevel, int max_attempts, Fn fn)` 在头文件内联定义、`fn` **按值**收进协程帧：`Acquire`/`Begin` 失败不重试；`fn` 返回成功即 `Commit`（`Commit` 自身 `kRetryable` 也重来）；`fn` 失败先 `Rollback`；非 `kRetryable` 直接返回；`max_attempts` 是总尝试次数，每次额外尝试 `NoteTxRetry()`。
- 测试：新增 `tests/unit/store/fake_pg_server.h`（阻塞 socket 假 PostgreSQL 后端，自有线程，POSIX + Winsock 兼容：SSLRequest 回 `N`、Startup 应答含 `BackendKeyData(4242, 987654321)`、CancelRequest 记账并唤醒等待者、Simple Query 按 `;` 拆条、Extended Query P/B/D/E/S/C/H、事务状态 `I/T/E` 跟踪、可静默不回包做超时）。新增 `tests/unit/store/test_pg_tx.cc` 13 条：`Execute` 真路径取行（int4/text 解码、列名/OID、NULL、`kReady`）、`23505 → kConflict`（`UV_EEXIST`）+ 快照 + 连接仍可用、语句超时 → `UV_ETIMEDOUT` + `Poison` + 假服务端收到 `CancelRequest(4242, 987654321)` + `CancelSentCount()+1`、`session_timeout` 150 ms（`connect_timeout` 5000 ms 不触发）返回 `postgres: session init timed out`、`Timeout::Arm` 到点 `UV_ETIMEDOUT` / 父取消保留父原因且 `expired()==false` / 零预算只镜像父 token、事务 `Begin`（隔离级别进 SQL）+ 执行 + `Commit` + 计数 + 归还后不再发 `ROLLBACK`、`PQTRANS_INERROR` 下 `Execute → UV_EPIPE` 且 `Rollback` 后恢复、事务析构 → 归还路径异步补 `ROLLBACK`、空租约 `UV_EINVAL` / 已 Poison 租约 `UV_EPIPE` 且不发 SQL、`Pool::Create` 仍 `UV_ENOTSUP`；`PGTEST_DSN` 门控的真库用例（§19.4 的 7–10：提交后另一连接可见、回滚不可见、INERROR、`pg_sleep` 取消）本机未设 DSN 打印 SKIP。
- 实测（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）：ON 构型 **1243 项 0 失败**；默认 OFF 构型 **1105 项 0 失败**；`pg_` 过滤 60 条 0 失败；ASan + UBSan 独立小二进制（`test_pg_{error,result,param,connection,tx}.cc`）**54 项 0 失败、无 ASan/UBSan 报告**（`ASAN_OPTIONS=detect_leaks=0`；`detect_leaks=1` 下 LSan 报的都是 `FramePool` 线程本地帧缓存块——进程退出不归还的既有设计，PG2 的 `ConnectOnce` 用例同样被报，非本批新增）；`check_layers.py` 0 new violation（42 grandfathered）；`check_include_guards.py` 211 头；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。
- 未完成 / 待环境（显式列出）：§19.4 真库集成 1–12 中 1–6（PG2/PG3 范围）与 11（`pg_terminate_backend`）仍**待环境**；7–10 已写成 `PGTEST_DSN` 门控用例但本机无 postgres 服务端未经实跑；`RetryTransaction` 的整段重试语义依赖 `Pool::Acquire`，PG4 只做编译期模板实例化，运行路径随 PG5 验收；`pg.cancel.timeout` 分支（`PQcancel` 真超过 `cancel_timeout`）无慢速取消目标可构造，计数接线已就位但未实测递增；`PgPoolPort` / `PgSchemaSql` / `pg_client.cc` 门面 / 指标接线在 PG5–PG6。

## 5.11.2

### 响应压缩：复用 zlib 流，5.0k → 61.5k QPS

之前每个压缩响应都是一次 `deflateInit2` + `deflateEnd`。本机微测（1 KiB body、level 6）：**init+deflate+end 27,273 ns/次，`deflateReset` + deflate 5,015 ns/次**，也就是每次为「准备压缩器」付 22 µs，而它只省下约 1 KiB 的线速。

对着 nginx 一测就露了：同样 1 KiB 静态文件、`gzip on`、`gzip_min_length 1`、level 6，交替三轮 uvpp **5,015 / 5,088 / 5,032 QPS**，nginx **50,903 / 51,497 / 50,832** —— 只有 nginx 的 10%。nginx 每个 worker 留一份 `z_stream` 就是这么来的。

改成 `thread_local` 单槽：同一 `level` / `window_bits` 走 `deflateReset`，变了才重新 init；输出串也跨调用复用（稳态不再分配）。thread_local 够用，因为压缩是同步的、一个 loop 一个线程，不会有两次调用共享一个槽。

同一窗口复测：uvpp **61,578 / 61,230 / 61,674 QPS**，nginx **51,573 / 52,156 / 52,154** —— **12.3 倍**，且已是 nginx 的 **119%**。gzip 响应仍解得出原始 1024 字节（`curl` + `gzip.decompress` 校验）。

### bench：`--gzip`、`--routes`

`--gzip` 让服务端打开压缩、客户端声明 `Accept-Encoding: gzip`（压缩在 uvpp 里默认关，benchmark 不能默默测另一套策略）。`--routes N` 在目标 `/` 之前注册 N 条死路由，把目标压到路由表末尾。

### 路由：量过了，不动

`Service::Resolve` 是线性扫描，64 条路由时目标排最后，每请求 64 次字符串比较。实测 `--routes 0` 与 `--routes 63` 在噪声内（96k vs 98k QPS，三轮），对 nginx 的 64 个精确 `location` 也仍是 1.4 倍以上。改为哈希索引会动「注册序优先」的语义，收益却低于测量噪声，所以**不做**。

## 5.11.1

### WebSocket：大消息路径去掉三次拷贝和一次 O(n²)

大帧一直是 uvpp 的弱项，之前没量过。用同一个手写压测客户端（`ws-bench/wsc.c`，每连接一个阻塞 socket、预建掩码帧重发）对同一台机器交替压，4 KiB 文本帧只有 uWebSockets 的 **33%**，64 KiB 更低。裸 TCP echo 在同样 4 KiB 下能到 uWebSockets 的水平，所以瓶颈全部在这一层，不在事件循环。

三处，按收益排序：

1. **`buffer.erase(0, n)` 换成读偏移。** 帧头只有 2 字节，每读一次头就把缓冲区里剩下的全部前移——一条 64 KiB 消息要搬 ~n² 字节。现在 `read_pos` 前进，只在「已消费且超过 64 KiB」时回收一次前缀。
2. **payload 一次落地。** 原来每片都 `std::string piece(buffer.data(), take)` 再 `out->append(piece)`：一次 malloc、两次拷贝。现在 `reserve(size)` 后直接 `append` 进目标串，掩码在那个位置上原地解。
3. **掩码按 8 字节一次。** 原来逐字节 `^ key[i % 4]`，现在相位对齐后用 64 位掩码 SWAR，尾部才走字节。

### UTF-8 校验的 ASCII 快路径

`Utf8Stream::Feed`（边收边验）与 `ValidUtf8`（发送前验）都是每字节一个分支，4 KiB 全 ASCII 文本就是 4096 次。两条都加 8 字节快速路径：一次 `& 0x8080808080808080` 判完八个字节，命中高位才回落到状态机。

### 发送路径不再为「不压缩」付一次分配

`WriteMessage` 无条件调 `EncodeMessage`，而它在没有 permessage-deflate（或 payload 小于阈值）时返回 `std::string(payload)` —— 每帧一次 malloc 加整串拷贝，只为交给传输层再拷一遍。现在只有真正压缩时才构造串，否则直接发调用方的 `string_view`。

**测法**：新旧二进制同窗口交替，每场景三轮以上取中位（这台机器上 nginx/caddy 常驻占核，跨时间数字不可比）。4 KiB：46.5k → 108k QPS；64 KiB：4.9k → 30k QPS。同一窗口里 uWebSockets 为 126–161k / 24–46k，uvpp 从 33% 追到约 70–77%，64 KiB 基本追平。单测 1021 项 / 35 失败，与基线一致（失败全在 PCDN 资源面）。


## 5.11.0

### store::postgres：执行循环 + 解码表 + 参数修订 + SQLSTATE 分类表（PG3，`docs/PLAN-POSTGRES.md`）

- `Connection::Execute` 从 `UV_ENOTSUP` 占位变成真五步（任务书 §9）：前置（非 `kReady` → `UV_EPROTO`/`UV_EPIPE`；`PQTRANS_INERROR` → `UV_EPIPE`，连接不作废、须先 `ROLLBACK`；`PQstatus != CONNECTION_OK` → 作废）→ `PQsendQueryParams(raw, sql, argc, nullptr, values, nullptr, nullptr, 0)`（失败按 `PQstatus` 分流 `UV_EPIPE` / `UV_EBUSY`，原文进 `last_error()`）→ `PQflush` 三态循环（`1` 等可写再 flush / `0` 出 / `<0` 作废）→ `PQconsumeInput` 读到 `PQisBusy == 0`（这就是 `DrainUntilReady`，不单独拆函数）→ `PQgetResult` 循环到 `NULL`：`PGRES_TUPLES_OK` / `PGRES_COMMAND_OK` 收进多结果集 `QueryResult`（按服务端顺序），其它状态用 `Classify(result)` 取 `SqlError` 后 `PQclear`，并把剩余结果 `PQgetResult` 到 `NULL` 全部 `PQclear`；`PGRES_COPY_IN/OUT/BOTH` 先 drain 再作废返回 `UV_ENOTSUP`（`COPY` 不在 v1 范围）。
- 失败语义：传输级失败与超时 / 取消一律 `Poison()` + `Close()`（在途语句无法安全接续）；SQLSTATE 错误只在 `PQstatus` 已非 OK（如 `08xxx`）时作废，普通 SQL 错误后连接仍可用。`Timeout::Arm(loop, token, options.command_timeout)` 一条预算盖住整条语句；`PQcancel` 走 `Work` 的路径在 PG4 接上（先 cancel 再关）。
- `Poll` 搬进 `Impl::poll`：建连与每次 `Execute` 复用同一个 `uv_poll` 句柄（`uv_poll_init` 对尚未 close 的旧 fd 会报 `UV_EEXIST`）；`Close()` 先 `Stop()` + `reset()` 再 `PQfinish`。
- `Connection::last_sql_error()`：最近一次 SQL 失败的 `SqlError` 快照（`sqlstate` / `kind` / `message` / `detail` / `hint`），成功与传输级失败时清零；错误码仍由 `Result<T>::error()` 承载（`SqlErrorCode(kind)`）。
- `pg_error.{h,cc}`：`ClassifySqlState` 真分类表（§12.2）——空串 → `kTransport`；`23505` → `kConflict`，其它 `23xxx` → `kConstraint`；`40001`/`40P01`/`55P03` → `kRetryable`；`57014` → `kCanceled`；`08xxx`/`57P01` → `kTransport`；`28xxx` → `kAuth`；`3D000`/`53300` → `kConfig`；`25006` → `kUnavailable`；`42P01`/`42703` → `kSchema`；其余（含 `42601`/`42883`/`XX000`）→ `kSql`。`Classify(res)`：`res == nullptr` 保持空 SQLSTATE 的 `kSql`，`res` 非空但 SQLSTATE 为 NULL/空串 → `kTransport`。新增 `SqlErrorCode(ErrorKind)`：`kSql`/`kConstraint` → `UV_EINVAL`、`kSchema` → `UV_ENOENT`、`kConflict` → `UV_EEXIST`、`kRetryable` → `UV_EAGAIN`、`kCanceled` → `UV_ECANCELED`、`kAuth` → `UV_EACCES`、`kConfig` → `UV_ECONNREFUSED`、`kTransport` → `UV_EPIPE`、`kUnavailable` → `UV_EROFS`。
- `pg_result.{h,cc}`：`At(row, col)` 改为 `PQgetisnull` / `PQgetvalue` + **`PQgetlength`**（不用 `strlen`，`bytea` 内嵌 `0x00` 不截断）→ OID 解码表：`bool` 仅 `t`/`f`；`int2`/`int4`/`int8` `from_chars` 整串消费 + 范围校验；`oid` 无符号 ≤ 2^32-1 存 `kInt`；`float4`/`float8` 显式认 `NaN`/`Infinity`/`-Infinity`；`bytea` 仅 `\x` + 偶数位 hex（大小写等价、空 `\x` → 空 `kBytes`）；`text`/`varchar`/`name`/`unknown`/`uuid`（原样 36 字符）/`json`/`jsonb` → `kText`；`date` → UTC 午夜 `kTimestamp`（Hinnant `DaysFromCivil`，校验月/日/闰年）；`timestamp` 按 UTC、`timestamptz` 解析尾部 `±HH[:MM[:SS]]`、小数 1..6 位；`numeric` 与其余未登记 OID 走 `kRaw(type, raw)` + `RawFallbackCount()`。解码型（`kInt`/`kFloat`/`kBool`/`kTimestamp`/`kBytes`）另存原文到 `Value::raw_`，`Value::RawText()` 对任意非 NULL 列返回原样文本（`kText`/`kRaw` 即 `bytes_`）；新增 `RawFallbackCount()` 进程级计数（与 `OobAccessCount()` 并列）。新增 `ResultSet::FromText(oids, rows, nulls = {})` 纯文本构造器（**仅供测试**，走同一 `DecodeCell`）。
- `pg_param.cc` 两处修订：`Param::Timestamp` 负数改向下取整拆秒（`-1` µs → `1969-12-31 23:59:59.999999+00`，原实现给 `1970-01-01 00:00:00.-00001`）；`Query::Make` 补 `$n` 连续性校验（必须覆盖 `1..max` 且 `max == params.size()`：`SELECT $2` 配 2 个参数、`$1, $3`、`$99` 越界一律 `UV_EINVAL`，`$1` 复用合法）并跳过 `/* */` 块注释（支持嵌套）。
- 测试：`pg_result` 4→15 条（§19.1 十二组逐组对应用例：bool、int 边界与溢出、oid、float 特殊值、bytea 合法/畸形 + 计数、timestamptz/timestamp/date、UTF-8 与内嵌 NUL、NULL、numeric→kRaw、越界计数精确递增）；`pg_param` 5→13 条（全 0x00 32 字节 → 64 hex、特殊字符只影响 hex、int 边界、负时间戳、NULL 槽位为 `nullptr`、`$n` 缺号/越界、复用、块注释）；`pg_error` 3→6 条（分类表 21 码 + 前缀归类、未知码回落 `kSql`、`SqlErrorCode` 映射表）。
- 实测（本机 Linux x86_64 / g++ 11.4 / libpq 14.25，无 postgres 服务端）：ON 构型 **1230 项 0 失败**；默认 OFF 构型 **1105 项 0 失败**；ASan + UBSan（`-fsanitize=address,undefined`，LSan 开）独立小二进制跑三个 pg 单测 **34 项 0 失败、无报告**；`check_layers.py` 0 new violation（42 grandfathered）；`check_include_guards.py` 210 头；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`。
- 未完成 / 待环境（显式列出）：§19.4 真库集成（`Execute` 真路径、`SELECT 1`、`int8`/`bytea`/`timestamptz` 往返、`INSERT ... RETURNING` 与 `affected_rows`、`23505` 后连接仍可用、`PQTRANS_INERROR`、`pg_terminate_backend`、`pg_sleep` 取消）本机无 postgres 服务端，**待环境**（`PGTEST_DSN` / CI `postgres:16`）；§9.1 的 #1/#2/#3/#4/#6/#10 只能做到「代码注释逐条对照」+ 逻辑侧单测，真实循环路径待环境；`Execute` 超时/取消目前直接作废连接（`PQcancel` 在 PG4）；PG4–PG6 未开工；ON 构型只实测 Linux x86_64。
## 5.10.1

### 读槽改成有界队列：每请求不再有两次 `epoll_ctl`

读槽原来每完成一次 `co_await` 就 `ReadStop`，下一次 `ReadFrom` 再 `ReadStart` —— **每请求两次 `epoll_ctl`**（DEL + ADD），各约 400–600 ns。nginx 用 edge-triggered 一直 armed，每请求零次。

改成读在两次 `ReadFrom` 之间保持注册，`ReadSlot` 从「一块」变成**有界多块队列**（深度 4）。对着 nginx 的中位比值从约 150% 到约 160%（两组五/七轮：161%、197%，uvpp 侧方差仍大，只认中位）。

**上一版为什么失败，以及这版怎么不同。** 第一版是单块槽 + 「已有一块未取就停读」，`high_watermark` 与 `drain` 两个写队列测试死锁。根因不是「规则冲突」这么抽象，是**丢块**：

`data` 指向 libuv 的读缓冲区，下一次分配会复用它。所以回调一旦「拒收」，那块字节就永久消失——而 `OnRead` 已经从内核读走了，TCP 不会再送一遍。慢读者每两块丢一块，于是 `got` 永远够不到总数。

这版的原则是**绝不拒收**：回调永远把块压进队列，**压完之后**才判断背压（`queued() >= depth` → `uv_read_stop`）。停读是「暂不继续拉」，不是「把已经拉到的扔掉」。内核接收缓冲区随之填满，TCP 收缩通告窗口——这才是背压。

配套三处必须同步，否则是悬垂或重放：

- **`abandoned()` 不能当闸门。** 它在持续 armed 下把「无人等且无数据」这个**正常空闲**判成「无人认领」。改判 `aborted` 与队列状态。
- **取消路径清干净。** `Cancel()` 会顺手置 `completed`，所以所有出口都清 `aborted`/`status`/队列，否则同一条连接的下一次读会消费残留块并重报 ECANCELED（`cancelled_read_..._slot_rearms` 正是这个）。
- **回调只能停裸 `uv_stream_t*`。** 关闭时 `StreamFailReadWaiters -> callback` 可能在 frame 死后触发，碰 `Stream` 包装是 UAF；`uv_stream` 在 `StreamReadStop` 和 `StreamFailReadWaiters` 里都要清空。

**RSS 不受影响**：`chunks` 存的是实际到达的字节（一块一个 `std::string`），libuv 的 `OnAlloc` 仍然只在有数据时才分配，空闲连接依旧零读缓冲。

测试 1021 项 / 35 失败，与基线一致（`stream.*` 全绿）。

## 5.10.0

### store::postgres：非阻塞建连状态机（PG2，`docs/PLAN-POSTGRES.md`）

- `Connection::Create` 从骨架变成真实实现：`Timeout::Arm` 一条预算盖住「TCP + TLS + 认证 + 五条 SET」全程；`PQconnectStartParams`（key/value 参数数组，不走 conninfo 字符串）→ `PQconnectPoll` 循环，`READING` / `WRITING` 挂 `Poll`、`ACTIVE` 直接再 poll → `PQsetnonblocking(1)` → 一次 `PQsendQuery` 下发五条会话 `SET`，`PQflush` 三态 → `PQconsumeInput` 读到 `PQisBusy == 0` → `PQgetResult` 循环到 `NULL`，每条必须 `PGRES_COMMAND_OK`，否则失败（失败即弃：`Create` 不交出 `Connection`，析构里 `PQfinish`，无需 drain）。
- `BuildConnectParams` / `SessionInitSql`：参数顺序固定 `host, hostaddr, port, dbname, user, password, sslmode, connect_timeout, application_name, options`；空串（libpq 里是"显式空值"）与 `port == 0` 省略；`connect_timeout` 毫秒向上去整成秒（毫秒精度由 `Timeout` 负责）。`hostaddr` 与 `host` 并列透传：填了 `hostaddr` 就跳过 libpq 内部的同步 DNS 解析，`host` 仍留给 TLS SNI / 证书校验。
- `Poll` 复用：按 `PQsocket` 在整个建连期只 `FromFd` 一次，每次 `co_await` 只对同一句柄 `Start` / `Stop`（`uv_poll_init` 对尚未 close 的旧句柄会报 `UV_EEXIST`）；回调与取消钩子只捕获 `shared_ptr<PollSlot>`、不捕获 `this`，`await_resume` 里卸载钩子 + `Stop`，`UV_ECANCELED` 用 `token.reason()` 还原成 `UV_ETIMEDOUT`。
- `ConnectErrorFromMessage`（`pg_error.h`）：建连阶段没有 `PGresult`、没有 SQLSTATE，只从 libpq 的英文报文认几条稳定子串——`Connection refused` → `UV_ECONNREFUSED`、`timeout` → `UV_ETIMEDOUT`、password / authentication / pg_hba / `role "` → `UV_EACCES`、DNS 类 → `UV_EAI_NONAME`、SSL 类 → `UV_EPROTO`，认不出统一 `UV_ECONNREFUSED`（原文留在 `last_error()`）。
- 失败路径的原文：`Create(..., std::string* error_text)` 在 `Connection` 销毁前把 `last_error()` 拷给 out 参数；超时 / 取消是本地判定、libpq 还没写原文，给按错误码生成的兜底文案（`postgres: connect timed out` 等），失败时一定非空。`Connection::Execute` 仍返回 `UV_ENOTSUP`（PG3）。
- 测试：`tests/unit/store/test_pg_connection.cc` 7 条（不需要服务端）：参数数组全字段与顺序、六种 `sslmode` 逐一进数组、空值省略、五条 `SET` 文本 + 恰好 5 个分号、`ConnectErrorFromMessage` 五类映射、连刚释放的端口 → `UV_ECONNREFUSED`、「建连不阻塞 loop」（环回假服务端只 accept 不回包，`connect_timeout=400ms` 的 `Create` 与 `SleepFor(80ms)` 并发：`SleepFor` 先完成、最终 `UV_ETIMEDOUT`）。异步用例用命名协程函数而不是 `[&]` 捕获的临时 lambda（临时闭包在协程帧里只剩悬空的 `this`，见 `DESIGN.md`「协程帧陷阱」）。
- 实测：ON 构型（node-cache + SQLite + TLS + HTTP + filter + libpq 14.25）**1208 项 0 失败**；默认 OFF 构型 **1105 项 0 失败**；`check_layers.py` 0 new violation（42 grandfathered）；`check_include_guards.py` 210 头；OFF 产物 `nm build/libuvpp.a` 无 `uvpp::store::postgres` / `PQconnect*`，`build.ninja` 无 `-lpq`
- 未完成 / 待环境（显式列出）：真库路径（建连成功 → 五条 `SET` 的 `current_setting` 断言）本机无 postgres 服务端，**待环境**（`PGTEST_DSN` / CI `postgres:16`），随 PG4 集成跑；应用层 DNS 预解析 helper（`uv_getaddrinfo` → 填 `hostaddr`）不在本批，`hostaddr` 由调用方填；PG3–PG6 未开工；ON 构型只实测 Linux x86_64。

## 5.9.4

### store::postgres：PostgreSQL 客户端骨架（PG1，`docs/PLAN-POSTGRES.md`）

- 新增公开头 `include/uvpp/store/postgres/`：`pg_error.h`（`ErrorKind` 十项 + `ErrorKindName` + `SqlError` + `Classify`）、`pg_result.h`（`Value` / `ResultSet` / `QueryResult` + 常用 OID 常量）、`pg_param.h`（`Param` / `Query`）、`pg_connection.h`（`ConnectionOptions` / `ConnState` / `Connection`）、`pg_pool.h`（`PoolOptions` / `Lease` / `Transaction` / `Pool`）、`pg_client.h`（`ClientOptions` / `Client`）、`pg_timeout.h`（`Timeout`，header-only）。
- **公共头不 include `libpq-fe.h`**：用 `struct pg_conn;` / `struct pg_result;` 前置声明加 `using PgConn = ::pg_conn;` 别名，与 libpq 的 `typedef` 是同一个类型，所以 `UVPP_POSTGRES=OFF` 的消费者不会被拖进 libpq 头。
- 新增编译期 `UVPP_POSTGRES` option（默认 OFF）：ON 时 `find_package(PostgreSQL 14 REQUIRED)` + `target_link_libraries(uvpp PRIVATE PostgreSQL::PostgreSQL)` + `UVPP_HAS_POSTGRES=1`；`src/store/postgres/pg_error.cc` 里以 `pg_config.h` 的 `PG_VERSION_NUM < 140000` 直接 `#error`（Ubuntu 的 `libpq-fe.h` 自己不带这个宏，拿不到版本号同样编译失败，不猜）。
- `cmake/modules/store.cmake` 追加 `UVPP_STORE_POSTGRES_SOURCES`（6 个 .cc），与 Redis 共用同一个模块清单；`include/uvpp/store.h` 伞头补登记 postgres 六个头的入口。
- 已落地的是**真实可用**的部分，不是"空壳全部返回成功"：`ErrorKindName`、`SqlError::SqlState`、`Classify`（字段读取）、`Param` 的 `Text`/`Int`/`Bool`/`Bytes`（`\x` hex）/`Timestamp`（UTC 微秒）/`Json` 编码、`Query::Make` 的 `$n` 校验（跳过单双引号与 `--` 注释）、`Value` 值语义、`ResultSet` 在 nullptr 形态下的安全访问与 `pg.result.oob_access` 计数。建连状态机、执行循环、解码表、池、事务留到 PG2–PG5，**骨架入口一律返回 `UV_ENOTSUP`**，不会给出"看起来成功"的空结果。
- `Query::values()` / `lengths()` 每次调用重建指针缓存：`Query` 是可拷贝值类型，构造期算好的指针在移动后（SSO 字符串）会指向旧对象。
- `Value` 自带 `std::string` 存储而非指向 `PGresult` 的视图：`ResultSet` 析构即 `PQclear`，"取出来放进 vector 再说"这种写法用视图语义会直接悬垂。
- `core/cancel.h` 的 `Timeout` 参考注释改为「`store::redis::Timeout` 与 `store::postgres::Timeout` 两种参考形状」。
- 测试：`tests/unit/store/test_pg_error.cc`、`test_pg_result.cc`、`test_pg_param.cc` 共 12 条（都不需要服务端）；`connection`/`tx`/`pool` 三个测试文件随 PG2/PG4/PG5 建，属对任务书 §6 清单的偏差，已在 PLAN 里标注。
- 实测：ON 构型（`UVPP_POSTGRES=ON` + node-cache + SQLite + TLS + HTTP + filter，libpq 14.25）**1201 项 0 失败**；默认 OFF 构型 **1105 项 0 失败**（rebase 到远端 5.9.2 后重编重跑；远端随后又用 5.9.3 覆盖本批版本号，本批顺延为 5.9.4，仅做冲突消解与版本顺延，未再重跑），`nm` 无 `uvpp::store::postgres`、无未定义 `PQ*`、`build.ninja` 无 `-lpq`；`check_layers.py` 0 new violation，`check_include_guards.py` 210 头通过。
- 未完成（显式列出）：PG2–PG6 全部未开工；`docs/sql/0001_pcdn_catalog.sql` 未建；本机**无 postgres 服务端**，真库用例（任务书 §19.4/§19.5）只能标「待环境」，需要 `PGTEST_DSN` 或 CI 的 `postgres:16` 容器；非 Linux 平台没有 libpq，ON 构型只实测了 Linux x86_64。

## 5.9.3

### 请求路径上三处白付的成本

HTTP 吞吐对 nginx 从 110.6% 提到 **150%**（同窗口交替五轮取中位，99,182→ 103,049 QPS 对 nginx 68,549）。

**1. 每请求两次取时，而没人读结果。** `AccessScope` 在构造时调一次 `steady_clock::now()`，`Finish()` 里再调一次算 `duration`。但 `duration` 只有两个消费者：`log_requests` 打的日志行，和 `access_log` 回调——`CountAccess` 只看状态码分类、错误标记和 body 字节数，从不看时长。两个开关默认都是关的，于是每个部署都在为一个没人读的字段付两次 `clock_gettime`。这台机器上 `CLOCK_MONOTONIC` 单次 1,240 ns（没有 vDSO 快路径），两次就是每请求 2.5 µs，占 8.8 µs 预算的 28%。现在 `Server::TimingWanted()` 在两者都关时返回 false，`AccessScope` 拿到的是空 `time_point`，`Finish()` 跳过取时并把 `duration` 留成 0。装日志的部署照旧拿到时长。

**2. 每请求重建一个 `Deadline`。** keep-alive 循环里每轮 `make_unique<Deadline>(loop, idle_timeout)`：一次 `CancelSource` 分配、一次 `uv_timer_init`、一次 `uv_timer_start`、一次 `uv_close`，全部在下一个请求前丢掉，而那个超时实际上几乎从不触发。改成连接级建一次、每轮 `Deadline::Reset(timeout)` 复用 source 和 timer。为此给 `CancelState`/`CancelSource`/`Deadline` 各加了一个 `Reset`：清 `cancelled`、`reason`、`text`（`cancelled` 最后以 release 发布，读到未取消的人不会看到上一轮的残留原因）。**这个 Reset 的前提是上一轮操作已完全结束、没人还持有旧 token**——keep-alive 顺序处理满足，所以注释里把这个契约写明了。

**3. 每请求一个 `std::string line` 装请求行。** 请求行 "GET /path HTTP/1.1" 超过 15 字节的 SSO 上限，所以是每请求一次 malloc + free，只为了放一百来个字节，而解析完立刻变成两个 `string_view`。改用连接级 `Impl::line_buf`，和 header 块共用行缓冲的做法一致。

**逐项的量：** 110.6% → 144.9%（取时）→ 154.9%（Deadline）→ 150.3%（行缓冲，落在噪声内）。行缓冲那项单独看不显著，但它是零风险的正向改动，留下。

测试 1021 项 / 35 失败（仍全在 PCDN 资源面）。

## 5.9.2

### 修正 `sendfile` 阈值：20 KiB，并且改成可配置

5.9.1 里写的"交叉点在 16 KB 与 32 KB 之间"是错的，错在**测量把自己的阈值套进去了**：`--mode server-file` 在 16 KB 及以下走的是内存路径（`RespondFile` 内部判断），所以 16384 那一点两列都是内存，16896 那一点才真正 `sendfile`——那个"陡变"是阈值造的，不是性能曲线。

- 新增 `ServerOptions::sendfile_min_bytes`（默认 20 KiB），`RespondFile` 读它而不是用编译期常量；比较改为严格小于，让阈值那一点本身走 `sendfile`。bench 加 `--min-sendfile`，`--min-sendfile 0` 可强制全走 `sendfile`，用来测真实曲线。
- **绕开阈值重测**（同窗口交替、三轮、文件预热）：

  | 响应大小 | 内存 body | `sendfile` | 比值 |
  | --- | --- | --- | --- |
  | 4 KB | 42,065 | 39,287 | 93% |
  | 8 KB | 39,528 | 38,989 | 99% |
  | 16 KB | 39,143 | 39,897 | 96%（内存侧三轮 36.5k–50.8k，±20%） |
  | **20 KB** | 35,673 | 39,291 | **110%**（两侧都只有 ±1%） |
  | 24 KB | 31,801 | 38,675 | **122%** |
  | 32 KB | 27,181 | 37,506 | **138%** |

  16 KiB 以下落进噪声：内存路径自己的 QPS 在 16 KiB 上就有 20% 的波动，`sendfile` 在里面从 93% 到 103% 乱走。20 KiB 是第一个两侧都稳（±1%）且 `sendfile` 明确领先的点，所以阈值定在 20 KiB。
- **取路已验证**：`LD_PRELOAD` 挂 `sendfile` 计数，16,384 字节的请求打了 0 次 `sendfile`（走内存），20,480 字节打了 52,000 次（走 `sendfile`）。
- **256 KB 以上的数字此前也是错的**：一次测量里 `sendfile` 掉到内存路径的 21%，复测发现是 page cache 冷（`--mode server` 的 body 常驻内存，`--mode server-file` 每次要从文件读，两个模式先后跑时页面刚被挤出）。预热后 256 KB 是 737 对 753、1 MB 是 147 对 146，两者持平——但 700 级 QPS 说明 bench 的 HTTP client 在这个尺寸上自己就是瓶颈，测不出服务端差异。
- 测试 1021 项 / 35 失败（仍全在 PCDN 资源面）。

## 5.9.1

### 静态资源：`RespondFile` 按响应大小选路，sendfile 只在大 body 上启用

- 新增 `Stream::SendFile`（虚函数）：基类用 `pread` + `Write` 兜底（TLS、管道、没有零拷贝路径的平台），`TcpStream` 覆写成内核 `sendfile(2)`。同时新增 `Stream::NativeFd()`，让调用方拿得到底层 fd——`TCP_CORK`、`SO_ZEROCOPY` 这类选项只能从 fd 上设。
- 新增 `Connection::WriteResponseFile` 与 `RequestContext::RespondFile`：头走 `Respond` 同一套 `PlanResponseHead` / `SerializeResponseHeadInto`，body 走 `Stream::SendFile`。`length` 必须与头里声明的 `Content-Length` 一致，不一致直接 `UV_EINVAL`，不改写调用方的头。
- **16 KB 以下读进内存合并发。** 实测交叉点在 16 KB 与 32 KB 之间：HTTP 1 KB 响应 sendfile 只有内存路径的 80%（head 与 body 成了两次 syscall），8 KB 82%、16 KB 87%，32 KB 才反超到 103%、64 KB 107%。所以阈值 `kSendFileMinBytes = 16 KB`，以下 `pread` 进缓冲后走一次 `writev`。
- bench 新增 `--mode server-file`（HTTP 返回文件）与 `--send-mode vectored|sendmsg|zerocopy`。
- **`MSG_ZEROCOPY` 实测无收益，未集成。** 同形状 64 KB / 256 KB / 1 MB：vectored 11.1 / 22.7 / 17.0 GB/s，sendmsg 11.6 / 21.9 / 20.0，zerocopy 9.7 / 19.7 / 11.5。ZC 的服务端 util 确实从 56–61% 降到 24–37%（拷贝不再由内核做），但吞吐反降 10–20%——完成通知（error queue drain）加页 pinning 超过了省下的那次拷贝。`sendmsg` 与 `vectored` 在噪声内持平，说明 libuv 的 `uv_try_write` 包装可以忽略。
- **HTTP 层 256 KB 以上的对比目前不可信**：bench 的 HTTP client 在大响应上自己成了瓶颈（`cpu/request` 775 µs、每请求 113 次缺页），此时测的是客户端。`curl` 验证过 1 MB 响应字节精确、keep-alive 复用正常，服务端侧无问题。
- 测试 1021 项 / 35 失败（仍全在 PCDN 资源面）。

## 5.9.0

### HTTP 每请求成本再降 10.7%，吞吐到 nginx 的 110.6%

三处改动，动的都是"每请求固定要做、但默认配置下没人读"的活。

- **访问记录不再无条件拷字符串。** `AccessScope` 过去给每条请求构造 `AccessRecord` 并复制 `peer` / `method` / `target`，随后 `EmitAccess` 在默认配置（`log_requests = false`、未装 `access_log` 回调）下把这三份拷贝直接丢掉。改成持 `string_view`，只有真的装了日志 sink 才拷。`EmitAccess` 拆成 `CountAccess`（纯计数器，永远跑）与 `LogAccess`（需要字符串），新增 `AccessLogWanted()` 判定。
- **Host 校验不再建 vector。** `GetAll("Host")` 每条请求分配一个 `vector<std::string>` 并复制值，只为回答"是不是恰好一个、格式对不对"。新增 `Headers::Count(name)`（只比较、不分配），调用点改成 `Count` + `Get`。
- **请求目标不再切出字符串。** `SplitTarget` 的 `TargetParts` 从 `std::string` 改成 `std::string_view`（指向调用方已持有的 `request.target`），`RequestContext::path_` / `query_` 同步改成 view。`EndBody` 的 kLength 分支（长度校验 + 状态复位，没有挂起点）内联进 `WriteResponse`，省一帧。

实测（同机同 client、conns=32、1 KB 响应、三轮交替取中位）：uvpp **82,977 QPS / 8,792 ns** 每请求，nginx **75,008 / 9,417 ns**。吞吐 **110.6%**，每请求 CPU **低 6.6%**。相对 v5.8.6 的 9,792 ns 累计 **−10.2%**。

测试 1021 项 / 35 失败（仍全在 PCDN 资源面）。另用 `nc` 验证：两个 `Host` → 400、HTTP/1.1 无 `Host` → 400、HTTP/1.0 无 `Host` 正常放行、`/../../etc/passwd` → 400。

## 5.8.9

### HTTP 读路径：请求行与头行内联，每请求 CPU 9.79 → 9.20 µs，吞吐反超 nginx

- `ReadHeaderBlock` 过去对每个 header 都新建一个 `std::string line`，并且每行都要经过一次 `ReadLine` 协程。一个 1 KB 请求带 4–6 个字段，就是 6–7 个协程帧加同样多的字符串分配。改成整个头块共用一块行缓冲，并新增非挂起的 `TryTakeLine`——缓冲里有完整行就直接切，没有才 `co_await Fill`。
- 请求行同样内联。同时把"连接在还没开始一行时关闭是正常 keep-alive 结束（`UV_EOF`），在半个行里有数据时关闭是头截断（`UV_EPROTO`）"显式写进循环，语义与原实现一致。
- `Headers::Reserve`：`entries_` 按 `max_headers`（上限 8）一次预留，替掉原来 1-2-4-8 的重分配阶梯。
- 实测（同机同 client、conns=32、1 KB 响应、四轮交替取中位）：uvpp **79,845 QPS / 9,199 ns** 每请求，nginx **75,180 / 9,410 ns**。吞吐是 nginx 的 **106.2%**，每请求 CPU 低 **2.2%**——两项都反超。nginx 的 9,410 不与 5.8.6 一节里的 9,266 直接比较，跨时间数字不可比。
- 测试：1021 项 / 35 失败（失败仍全在 PCDN 资源面）；另用 `nc` 验证 keep-alive 复用两连发、请求行前空行容忍、半截请求不返回响应。

## 5.8.8

### 传输：`TcpStream::SendFile` 走原生 `sendfile(2)` 做 socket 零拷贝

- 新增 `TcpStream::SendFile(in_fd, offset, length, token)`：Linux 上直接走
  `sendfile(2)` 把文件内容送进 socket，跳过用户态缓冲。EAGAIN 时用可写等待
  重试，EINTR 重试，`moved == 0` 视为文件提前结束；非 Linux 返回
  `UV_ENOSYS`。明确说明「不要用 `Fs::SendFile` 做 socket 输出」——它走
  libuv 线程池，跨线程往返会吃掉全部零拷贝收益。
- bench 新增 `--mode echo-file`（sendfile 回文件）、`--mode echo-buffer`
  （writev 回固定用户缓冲，作为同形状基线）与 `--request-size`（把请求和
  响应的尺寸分开，模拟"小请求、大响应"的静态文件形状）。
- 实测同形状对比：1 KB 两者持平；64 KB sendfile 快 17% QPS / 高 32% 带宽；
  256 KB 快 31% QPS / 高 63% 带宽；1 MB 快 25% QPS / 高 49% 带宽，且服务端
  CPU 占用从 51–55% 降到 29–48%。

## 5.8.7

### PCDN：节点块缓存接进传输层（`pcdn::MakeBlockSource`）

- 新增 `include/uvpp/pcdn/cache_source.h` + `src/pcdn/cache_source.cc`（随 `UVPP_PCDN_NODE_CACHE=ON` 编译），把 `block::Store` 的一个已发布块暴露成 `transfer::PieceSource`，`PieceFetcher` 现在可以把本地块缓存当成一个源来并行取片。
- 一个源绑一个块：`piece::Key::group` 是 `XXH64(bid)` 的内存别名、不可逆，所以不猜映射；`group` 不匹配即 `UV_ENOENT`，多块场景按块各建一个源。
- `FetchPiece` 直读 `Store::Read`，错误码照搬（块尾之后 `UV_ENOENT`、超片号上限 `UV_EINVAL`）；`FetchRange` 只接受 `RangeUnit::kBytes`（其它单位 `UV_ENOTSUP`），末端自动裁到块尾（完全越界 `UV_ERANGE`），跨片按 `kPieceSize` 拼接。
- 不额外挂校验钩子：块级 SHA-256 在 `Seal` 时已定权威，`Read` 路径现算 `piece_xxh64` 只进热度；片级诊断走 `Store::Verify`。
- 测试：`tests/unit/pcdn/test_cache_source.cc` 4 条（单读取数、外来 group/越界/未发布块建源失败、跨片字节范围与尾部裁剪、`PieceFetcher` 经本源取 2 片）。
- 新增 `TcpStream::SendFile(in_fd, offset, length, token)`：Linux 上直接走
  `sendfile(2)` 把文件内容送进 socket，跳过用户态缓冲。EAGAIN 时用可写等待
  重试，EINTR 重试，`moved == 0` 视为文件提前结束；非 Linux 返回
  `UV_ENOSYS`。明确说明「不要用 `Fs::SendFile` 做 socket 输出」——它走
  libuv 线程池，跨线程往返会吃掉全部零拷贝收益。
- bench 新增 `--mode echo-file`（sendfile 回文件）、`--mode echo-buffer`
  （writev 回固定用户缓冲，作为同形状基线）与 `--request-size`（把请求和
  响应的尺寸分开，模拟"小请求、大响应"的静态文件形状）。
- 实测同形状对比：1 KB 两者持平；64 KB sendfile 快 17% QPS / 高 32% 带宽；
  256 KB 快 31% QPS / 高 63% 带宽；1 MB 快 25% QPS / 高 49% 带宽，且服务端
  CPU 占用从 51–55% 降到 29–48%。
## 5.8.6

### HTTP：响应头序列化零拷贝，每请求 CPU 10.77 → 9.79 µs（对 nginx 从 91% 到 97%）

- `Response` 在写一条响应时被深拷贝三次：`RequestContext::Respond` 的 `Response out = head`、`Connection::WriteResponse` 的 `Response head = response`、`Connection::PrepareResponseHead` 的 `Response head = response`。每次拷贝都重新分配一个 header 容器，并按字段数每个字段再分配两个字符串。1 KB 静态响应的 bench 上，这条链是服务端每请求 **10,772 ns** 用户态 CPU、而同机 nginx 只要 **9,298 ns** 的主要原因。
- 改成**完全不拷贝**：新增 `ResponseHeadPlan`（承载要追加的行：`Content-Length` / `Transfer-Encoding: chunked` / `Connection` / `Server` / `Keep-Alive`）与 `SerializeResponseHeadInto`（直接从调用方的 head 序列化，写进 per-connection 复用的 `Impl::head_buf`）；`PlanResponseHead` 只读地算出 plan 并设置写模式。三处拷贝全部删除。
- `RequestContext::Respond` 的 `Server` / `Keep-Alive` 改走新的 `ResponseExtras` 重载 `WriteResponse(response, body, extras, token)`，不再为了插两行而拷一整份头；`ApplyKeepAlivePolicy` 的取值部分抽成 `KeepAliveValue()`（纯计算，不碰头）。HEAD 分支保留原有的可变换路径。
- `ReadLine` 改用 `assign` 复用行缓冲，不再每行构造一个临时 `std::string`。
- 实测（同机同 client、conns=32、1 KB 响应、四轮交替取中位）：uvpp **74,963 QPS / 9,792 ns 每请求 / util 73%**，nginx **77,171 QPS / 9,266 ns / util 72%** —— 从改造前的 **91.1%**（67,418 vs 73,994）提到 **97.1%**，每请求 CPU 差距从 +16.3% 收窄到 +5.7%。
- 单连接（纯延迟）uvpp 已经超过 nginx：**25,193 QPS / p50 36.7 µs / p99 67.1 µs**，nginx **20,058 / 39.1 µs / 107.1 µs**。
- 剩余约 5.7% 集中在协程抽象本身（每请求 8–10 个协程帧的创建与恢复），不在 syscall（两边都是 1 read + 1 writev），也不在大块内存分配。
- 测试：1021 项 / 35 失败，失败仍全在 PCDN 资源面；HTTP/Web 单项全绿。

## 5.8.5

### PCDN：`piece_xxh64` 回到 8 字节 XXH64（线格式变更，破坏面：`0x0204`）

- `PieceData::piece_xxh64` 由 `std::optional<Digest>`（32 字节）改为 `std::optional<std::uint64_t>`，`0x0204` 的 value 改写成 8 字节大端 u64；解码按 8 字节读，32 字节旧形态按结构错误拒绝（`UV_EPROTO`）。
- 这与任务书 §7「片级 `piece_xxh64` 是 XXH64、8 字节」一致；此前用 `Digest` 装 XXH64 属于类型与语义不符。
- 测试：`data_plane` 增 1 条（8 字节往返 + 线格式长度断言 + 未填时不上线），23 条通过；全量 ON 1185 / OFF 1105 全绿。

## 5.8.4

### HTTP：`WriteRequest` 不再深拷贝 `Request`

- 原来的 `Connection::WriteRequest` 第一行是 `Request head = request`，紧接着 `head.headers.Set("Content-Length", ...)`。每次调用都重新分配一个 header 容器、拷贝每个 name/value 字符串，然后为插入长度再扩容一次。bench 的 `--mode client` 在 keep-alive 上实测 **14.16 次分配/请求**。
- 改成把长度作为 `std::optional<std::uint64_t>` 直接交给序列化器（`WriteRequestHeadWithLength`），`SerializeRequestHead` 在头部区域末尾追加这一行。公开的 `WriteRequestHead(request, token)` 行为不变，内部转发到新重载。
- 实测：分配 **14.16 → 12.06**/请求，HTTP keep-alive 吞吐 65.3k → 68.4k QPS（+5%），每请求 CPU 10.24 → 10.04 µs。
- 剩下的 12 次分配主要在解析侧（每次 `ReadResponse` 重建 header 容器），要根治需要给 header 容器加内联容量；按当前占比（约 3.6% CPU）不值得动核心结构。
- 测试：1020 项 / 35 失败，与基线逐项一致（失败均在 PCDN 资源面）。

## 5.8.3

### PCDN：清除旧别名 `piece_hash`，统一为 `piece_xxh64`

- 任务书 §16 命名统一：`PieceData::piece_hash` 改名为 `piece_xxh64`（`0x0204` 的线格式与类型不变），`src/pcdn/resource/data_plane.cc` 编解码与块校验内部变量同步改名；测试中旧名同步替换。
- `grep -rnE "piece_hash|FileDigest|file_digest|block_hash|BlockHash" include src tests` 归零。

## 5.8.2

### 基准：同 client 对比裸 epoll，修正 5.7.22 的 1.85×

- **5.7.22 记的 "1.85×" 是虚高的**：那一轮 uvpp 侧用自己的 client、epoll 侧用 `ref64` 的 client，而 uvpp 的 client 更快，优势被算到了服务端头上。同时那句"uvpp 要解析 HTTP"也是错的——`benchmarks/io_path.cc` 的 `EchoSession` 是 `Read()`/`Write()` 直通，本来就是裸 TCP echo。
- **用同一个 client 二进制重测**（`benchmarks/reference/ref_echo2.c` 的 client 分别打两个 server，协议都是裸 64 B echo，32 连接 × 2000 请求 × pipeline=8，六轮交替）：

  | | 六轮 | 中位 QPS |
  |---|---|---|
  | 手写 epoll | 342,981 / 341,932 / 344,988 / 344,700 / 350,510 / 348,012 | **344,844** |
  | uvpp | 411,807 / 409,821 / 415,302 / 412,384 / 406,814 / 427,439 | **412,096** |

  **1.20×**，两边都很稳（epoll ±1.2%、uvpp ±2.5%）。这才是可引用的数字。
- 附带发现：这个 client 自身 `cpu/request` 已到 **1.52 µs**（user 0.05 + sys 1.46），是限制两侧上限的共同瓶颈；uvpp 换用自己的 client（同样是裸 echo，`ReadExactly`/`Write`）在同样形状下能到 **524k**，说明客户端实现差异本身就是十几万 QPS 的量级。

## 5.8.1

### PCDN：修复 `Store::Read` 读失败时 `io_errors` 未自增

- `Read` 的 `pread` 负返回值分支写成了 `self->impl_->stats.io_errors;`（无效果语句），改为 `++`，读失败会正确计入 `Stats::io_errors`。
- 文档：`PLAN-NODE-BLOCK-CACHE.md` 的 NB2/NB3/NB4 状态从 🟡 更正为 ✅（对应能力已在 v5.7.4–v5.7.6 落地并复验）。

## 5.8.0

### PCDN 节点块缓存 v1 收口：布局不兼容、清空重建（破坏面：磁盘布局）

- **磁盘布局不兼容，无自动迁移**：目录改为 `<root>/blocks/<bid[0]>/<bid>`（16 桶、`bid = hex(sha256(file_id)) "." block_id`），`version` 文件写 `"1 1"`。启动时若 `version` 缺失或为 `0 *`，清空 `blocks/` 与 `quarantine/` 并在 `logs/lifecycle.log` 写 `layout_reset`——旧 `group` 无法反推 `file_id_sha256`，选择直接重拉而不是维护双布局。
- **删除旧形态**：`block::State`/`kVerifying`/`quarantine/`/每块 `meta` 文件/`partial` 进度持久化全部移除；元信息只有 `meta.db` 一张 `block_meta` 表（`bid, block_sha256, last_used_ms, uploaded_bytes, downloaded_bytes` + `idx_last_used`）。
- **崩溃点矩阵 7 行全落地**（任务书 §19 逐行点名）：`.tmp` 半写、`fsync` 前有洞、`fsync` 后未 `rename`、`rename` 后未 `fsync(dir)`、`rename` 后未 `INSERT`、淘汰 `unlink` 后未删行、SQLite 损坏降级——每行一条故障注入用例。
- **用例数 58 条**（`node_block.*`），覆盖标识/目录/迁移/存储/发布/读写/校验/淘汰/调用方对接/崩溃点；`check_layers.py` 通过（`pcdn` 无新增越界依赖）。
- 构建：`UVPP_PCDN_NODE_CACHE` 默认 OFF；ON 必须 `UVPP_PLUGIN_STORE_SQLITE=ON`，缺 SQLite3 直接 `FATAL_ERROR`；CI 增 `pcdn-node-cache-sqlite` 作业。
- 本版仅节点块缓存相关改动，无其它模块破坏面。
## 5.7.22

### 修正：`ResumeCoroutine` 的取时漏了门控，p1 吞吐 +53.8%（破坏面：metrics 关闭时不再记录任务时长）

- **`detail::ResumeCoroutine` 里的两次 `steady_clock::now()` 原本是无条件的**，不受 `Loop::Options::timing_metrics` 控制。这台主机上一次取时 **1240 ns**（无可用 vDSO 快速路径的 `CLOCK_MONOTONIC`），每次 resume 白付 **2.48 µs**，而 64 B echo 的整次往返也只有 9.5 µs。
- 现在与其它计时点同门控：`timing_metrics` 关闭（`kAuto` 在本机自动关闭）时直接 resume，不读时钟。
- **效果（同窗口交替 6 轮、客户端固定新版以消除客户端瓶颈、服务端换二进制）：**

  | 版本 | p1 中位 QPS | 相对原始 |
  |---|---|---|
  | v5.7.12 原始 | 106,294 | — |
  | v5.7.19（帧池） | 109,471 | +3.0% |
  | **v5.7.21** | **163,446** | **+53.8%** |

  方差同样收窄（160.1k–165.3k，±1.6%）。pipeline=8 下 392k → **524k**；pipeline=8 / 4 KiB 包 348k → **524k**。
- **`CLOCK_MONOTONIC` 实测次数从 2.00 次/请求降到 0.001 次/请求**（64000 请求共 68 次，全部来自启动探测）。
- **同窗口与手写 epoll 参考实现的直接对比**（32 连接 × 2000 请求 × p8，六轮交替）：

  | | 中位 QPS |
  |---|---|
  | `benchmarks/reference/ref_echo2.c`（裸 TCP echo） | 280,549 |
  | uvpp（走完整 HTTP 请求/响应解析） | **517,745** |

  即 **1.85×**。**⚠ 此数字已由 5.7.23 修正为 1.20×**：本轮两侧用了不同的 client，uvpp 的 client 更快，优势被记到了服务端头上；且"uvpp 要解析 HTTP"的说法不成立（`EchoSession` 是 `Read`/`Write` 直通，本来就是裸 echo）。以 5.7.23 的结论为准。
- **修正 v5.7.12 的错误结论**：该版把每请求 2 次 `clock_gettime` 归因于 libuv `uv_run` 的 `uv__update_time`。实测（`LD_PRELOAD` 按 clockid 分桶 + 回栈）证明**那 2 次在 uvpp 的 `ResumeCoroutine` 里**；libuv 的 `uv__update_time` 走的是 `CLOCK_MONOTONIC_COARSE`（本机粒度 1 ms、**5 ns/次**），每迭代仅 2 次、合计约 10 ns，从来不是瓶颈。
- 行为变化：`timing_metrics` 关闭时 `RecordTaskDuration` 不再有数据（长任务告警需要显式开启 `kOn`）。这是 metrics 语义应有的样子，但此前因为漏门控而"总是有数据"。
- 测试：全量 1020 项 / 35 失败，与基线逐项一致（失败均在 PCDN 资源面）。

## 5.7.21

### CI：分配预算门禁从 12 收紧到 4

- `.github/workflows/ci.yml` 的 `io-path-alloc-budget` 作业跑的是 `--conns 8 --requests 500`（单请求往返），帧池化后实测 **2.01 次/请求**，原阈值 12 已失去防回归作用。收紧到 **4**，保留约一倍余量以吸收不同机器的差异。
- 动机：v5.7.18/19 把每请求分配从 10.01 降到 2.01，若不收紧门禁，任何把它们退回去的改动都能通过 CI。

## 5.7.20

### PCDN：`piece_xxh64` 真正参与校验（作为诊断层比对）

- `Store::Verify(key, expected_piece_xxh64 = {})`：块级 SHA-256 通过后，按片现算 XXH64 与调用方期望值逐片比对。
- 片哈希不是权威——不符只写 `logs/verify.log` 的 `piece_xxh64_mismatch:<i>`（期望/实测 hex + 长度）与 `Stats::piece_mismatches`，不删文件、不进黑名单；片数不符返回 `UV_EINVAL`，任一片不符返回 `UV_EIO`。仍不落盘、不加列、不生成侧车。
- 测试：`test_block.cc` 增 1 条（51 条），覆盖正确/错片/错片数三种路径；ON+SQLite+TLS 全量 **1177 项 0 失败**。

## 5.7.19

### 取消钩子列表走池：每请求分配降到 2.01（破坏面：无）

- `CancelState::hooks` 的分配器换成 `detail::FrameAllocator`，`RunHooks` 里用于摘取待执行钩子的临时列表同步换掉（两者必须同类型才能 `swap`）。单操作请求下 `hooks` 从空增长到 1 元素的那次扩容，是取消路径上最后一次 malloc；改后命中帧池。
- **`alloc/request`（64 B echo、32 连接 × 2000 请求）pipeline=1 3.01 → 2.01，pipeline=8 1.30 → 1.21。** 累计自 v5.7.12 的 10.01 起已降 **80%**（p1）、**39%**（p8）。
- 剩余两次（p1）：`Result<std::string>` 内的 `string::_M_mutate`（公开契约要求返回 `std::string`，不动）、`Stream::ReadExactly` 的 GCC `.actor` 帧（128 B 档，池容量与释放路径均已验证覆盖，但仍持续 miss，根因未定位；已用 `size == 0` 断言排除"无 size 释放"这一路径）。
- 本轮未测到可信的 QPS 差异：采样窗口整机吞吐跌到 150–190k 且噪声大于版本间差异（三版中位 161.0k / 162.1k / 161.7k），不足以区分。分配次数是确定值，与机器状态无关，故以它作为本轮的验收指标。
- 测试：全量 1020 项 / 35 失败，与改动前基线逐项一致（失败均在 PCDN 资源面）。



## 5.7.18

### 每请求分配：协程帧池 + 取消状态池化（破坏面：无）

- **新增 `include/uvpp/core/detail/frame_pool.h`**：`detail::FramePool` 是按 size 分档的 per-thread 空闲表（16 B 粒度、64 档、每档上限 128 块，超出回落 `::operator new`，防止一次性峰值把内存钉住）。`TaskPromiseBase` 加 `operator new/delete`，所有协程帧走它；GCC 11 没有 HALO，帧无法被消除，只能池化。
- **取消状态改走同一张池**：`CancelState::Add` 里 `make_shared<CancelHook>`、`MakeToken` 与 `CancelSource` 里 `make_shared<CancelState>` 全部换成 `allocate_shared` + `FrameAllocator`，对象与控制块一次落地、命中池时零 malloc。
- **结果**：`alloc/request`（`UVPP_BENCH_PROF=1`，32 连接 × 2000 请求 × 64 B）pipeline=1 **10.01 → 3.01**、pipeline=8 **1.98 → 1.30**。剩余三处：`vector<shared_ptr<CancelHook>>` 首次扩容、`Result<std::string>` 内的 `string::_M_mutate`（公开契约，不动）、`ReadExactly` 的 actor 帧（池 miss）。
- **QPS 与抖动**（同窗口三版交替、server 换二进制、client 固定旧版、6 轮取中位）：低负载窗口 242.6k → 257.0k（**+5.9%**），且振幅从 ±12% 收窄到 **±3.6%**；整机跑到 410k 的窗口里收益只剩 +1.6%，因为那时瓶颈已经是 syscall 而不是分配。**跨时间不可比：本机 2 vCPU 绝对 QPS 在不同时段能差 1.7 倍，只有同窗口 A/B 可信。**
- **bench**：`echo-server` 分支注册 SIGINT/SIGTERM 优雅停止，`UVPP_BENCH_PROF=1` 时打印调用点归因与服务端 `allocs=`。

## 5.7.17

### PCDN：部署中块数准入（`max_partial_blocks` 背压）

- `Store::PutPiece` 对新的部署中块做准入：`partial_bytes` 已满 `max_partial_blocks` 时返回 `UV_EAGAIN`，不再在半写块之间换出 fd；`Stats` 新增 `partial_rejected`。
- 已在部署中的同一 bid 继续写不受影响；`Seal` 成功即腾出名额。
- 测试：`test_block.cc` 增 1 条（50 条）；ON+SQLite+TLS 全量 **1176 项 0 失败**。

## 5.7.16

### PCDN：淘汰路径 `unlink` 与 SQLite 删行合并为单事务

- `MetaDb` 增加 `BeginTxn/CommitTxn/RollbackTxn`；`EvictIfNeeded` 每个淘汰对象先 `BEGIN IMMEDIATE` 删行，再 `unlink`，成功才 `COMMIT`，unlink 非 `UV_ENOENT` 失败则回滚删行并停止。
- 测试：ON+SQLite+TLS 全量 1175 项 0 失败；默认 OFF 构型全量 1104 项 0 失败。

## 5.7.15

### PCDN：补 `block::GroupOf(bid)` 内存别名函数，双构型复核

- `block.h` 新增 `GroupOf(std::string_view bid) = XXH64(bid)`，仅用于 `piece::Cache` 等纯内存组件；磁盘 / SQLite / Redis 仍用 bid 字符串。
- `test_block.cc` 增 1 条（49 条）；ON+SQLite+TLS 全量 1175 项 0 失败；默认 OFF 构型构建与全量测试通过（1104 项 0 失败）。

## 5.7.14

### PCDN：`pcdn::Server` 迁移到新 `block::Store`，调用方迁移完成

- `Request` 增加 `file_id_sha256_hex`；`Ticket.group` 仍为块号，`Lease` 内部持有 `BlockKey`。
- `Lease::Read` 改为 `Store::Get(bid)` + `Store::Read(key, index)`；`.tmp` 部署中块对新 Store 不可见，按 `not_found` 返回（`not_ready` 计数保留但不再触发）。
- 修复 `pcdn::resource` 命名冲突：`Slot/Registry/Kind` 显式写 `::uvpp::resource::`。
- `pcdn.h` 恢复导出 `pcdn_server.h`/`pcdn_scheduler.h`；`test_pcdn_server.cc` 恢复登记并适配 8192 字节片与摘要键，9 条通过。
- 测试：ON+SQLite+TLS 全量 **1174 项 0 失败**；层检查与 include guard 检查通过。NB1–NB5 调用方迁移完成。

## 5.7.12

### 基准：`--pipeline` 与"天花板"结论的修正（破坏面：无）

- **`benchmarks/io_path.cc` 新增 `--pipeline N`**：一个连接上先发 N 个请求，再读 N 个响应。一次一往返测的是延迟形状，真实服务端更常见的是"一个连接上压着多个请求"的吞吐形状；不给这个开关，测出来的都是前者。
- **修正上一版"手写 epoll 187k / uvpp 80k / 差 2.3×"的结论**：那个 187k 是 1 KiB 负载、只测一种形状的一次性实现，和 64 B echo 不同框。参考实现重写成 `benchmarks/reference/ref_echo2.c`（约 200 行 C，协议与 bench 一致，客户端同样支持 pipelining）后，同机分核、32 连接 × 2000 请求：pipeline=1 时 uvpp **104k** 对 147k（落后 1.4×）；pipeline=8 / 32 时 uvpp **401k / 529k** 对 280k / 297k（反超 1.4–1.8×）。结论从"库比裸 epoll 慢一倍"改成"差距的大小由负载形状决定"。
- **找出 pipeline=1 下那 2.6 µs 的来处**：`LD_PRELOAD` 计数显示每请求恰好 **2.02 次** `clock_gettime(CLOCK_MONOTONIC)`（32/128/256 连接都是这个数），来自 libuv `uv_run` 每次迭代里的两处 `uv__update_time`（`src/unix/core.c`，poll 后一次、迭代末尾一次）；这台 VM 无直通 TSC，单价 **1307 ns**，于是每请求 2.6 µs，占总 CPU 34%。用一个只返回递增计数的假时钟做上界实验（不可用于生产），客户端 QPS **76k → 284k**、user CPU 3.61 → 1.85 µs。pipeline=8 时取时被摊薄到 **0.27 次/请求**，这就是吞吐形状下 uvpp 的 user CPU 掉到 0.92 µs 的原因。
- **uvpp 侧已无可省的取时**：`Op::Arm`/`Op::Complete` 按 `timing_metrics` 门控（默认 `kAuto`，慢时钟主机自动关）。libuv 的那两次在库里，盖不掉；要盖掉只能换事件后端，那不在本库范围内。

## 5.7.13

### PCDN：`deploy::TaskManager` 迁移到新 `block::Store`

- `TaskSpec` 增加 `file_id_sha256_hex`（留空时 `Submit` 由 `file_id` 现算 SHA-256）。
- 断点跳过改为按 `bid = hex "." block_id` 调用 `Store::Get`，存在即视为已发布。
- `pcdn.h` 恢复导出 `deploy_task.h`；恢复登记 `tests/unit/pcdn/test_deploy_task.cc`（夹具改为 8192 字节片 + 摘要校验发布）。
- 测试：ON+SQLite+TLS 全量 1163 项 0 失败。仍未完成：`pcdn_server.h` / `test_pcdn_server.cc` 迁移。


## 5.7.11

### CI：新增 `pcdn-node-cache-sqlite` 作业

- `.github/workflows/ci.yml` 增加 `node-block-cache` 作业：Ubuntu 安装 ninja / libuv1-dev / libsqlite3-dev，
  以 `-DUVPP_PCDN_NODE_CACHE=ON -DUVPP_PLUGIN_STORE_SQLITE=ON` 配置、构建并运行 `ctest`。
- 本轮未改动库代码；层检查与 include guard 检查通过。仍未完成：`deploy_task.h` / `pcdn_server.h` / `pcdn.h`
  调用方改写与对应测试恢复。

## 5.7.10

### PCDN 节点块缓存 NB5 增补：片级 XXH64 现算、崩溃点注入用例

- 片级 `piece_xxh64` 在 `Read` 与 `Verify` 中按 8192 字节片现算 `hash::Xxh64Sum`，不落盘、不建列、不生成侧车文件。
- 新增 3 条故障注入用例：片级现算无侧车/无片哈希列、启动清理 `.tmp` 并计 `partial_discarded`、最终名位置被目录占用时
  `Seal` 的 rename 失败保留 `.tmp` 并报错。
- 测试：`test_block.cc` 增至 48 条全绿；ON+SQLite+TLS 全量 1152 项 0 失败；层检查与 include guard 检查通过。
  仍未完成：`deploy_task.h` / `pcdn_server.h` / `pcdn.h` 调用方改写与对应测试恢复、CI 新作业。

## 5.7.9

### PCDN 节点块缓存 NB5 增补：fsync 计数、按时间阈值自动 flush

- `Stats::fsyncs` 记录 `Seal` 发布路径实际成功的 fsync 次数（文件 + 目录），新用例断言为 2。
- `Touch` / `Read` 在 `flush_interval_ms` 到点后自动触发一次批量 flush（无事件循环场景的轮询式等价）；
  新用例断言超过阈值后 `last_used_ms` 已落库。
- 测试：`test_block.cc` 增至 45 条全绿；ON+SQLite+TLS 全量 1149 项 0 失败（含 rebase 后的远端传输改动）；
  层检查与 include guard 检查通过。OFF 构型本轮未重跑。
- 仍未完成：`deploy_task.h` / `pcdn_server.h` / `pcdn.h` 调用方改写与对应测试恢复、片级 `piece_xxh64` 现算接入、
  崩溃点矩阵剩余故障注入用例、CI 新作业。

## 5.7.8

### PCDN 节点块缓存 NB5（部分）：黑名单 TTL 到期恢复与 flush 连续失败降级

- **黑名单 TTL**：`Seal` 在 TTL 内对黑名单 bid 返回 `UV_ENOENT`（不重新发布）；TTL 到期后可重新发布，
  `Get` 恢复命中；新增 1 条用例覆盖到期恢复。
- **flush 失败降级**：批量 UPSERT 失败整批并回 pending；连续失败 3 次置 `Stats::meta_degraded=true` 并停止
  flush；成功一次清零计数。新增测试注入开关 `UVPP_NODE_CACHE_FAIL_FLUSH`（仅测试用）验证重试与降级。
- **测试**：`test_block.cc` 增至 43 条，全部通过；ON+SQLite+TLS 1146 项 0 失败；层检查与 include guard 通过。
- **仍未完成**：`deploy_task.h` / `pcdn_server.h` / `pcdn.h` 调用方改写与对应测试恢复、30 秒事件循环定时 flush、
  fsync 计数注入断言、片级 `piece_xxh64` 现算接入、崩溃点矩阵剩余注入用例。

## 5.7.7

### 每流一个读槽：读取一个 chunk 不再分配（破坏面：无）

- **一次 `co_await stream->ReadFrom()` 原本留下三次分配**：`make_shared<IoSlot<std::string>>`（槽 + 控制块两次）以及那个把 `shared_ptr` 塞进 `std::function` 的回调——捕获 `shared_ptr` 不是平凡可复制，`std::function` 因此把目标搬到堆上，第三次。
- **槽改由流自己持有**：`detail::ReadSlot : Op`（`data` / `status` / `aborted`，加 `Rearm` / `Fail(rc)` / `Cancel()`）成为 `StreamState` 的成员，`Tcp::ReadSlotPtr()` / `Pipe::ReadSlotPtr()` 把它交出来。回调只捕获**裸指针**（8 字节、平凡可复制，落在 `std::function` 内联缓冲里），`data.assign()` 复用上一条 chunk 留下的 capacity。
- **生命周期沿用既有假设**：槽挂在 `StreamState` 上——那正是 `OnRead` 每次回调都要解引用的对象，所以不比现状更弱。awaiter 析构时 `Abandon()`（回调在途就静默丢弃），取消时 `Cancel()` 让协程读到 `UV_ECANCELED`，`ReadStart` 被拒时 `Fail(rc)` 让 awaiter 不挂起直接观察错误码。一次流只有一个在途读（`ReadFrom()` 的既有契约），`uv_read_stop` 返回后 libuv 不再回调，因此槽可以被下一条读复用而不会 ABA。
- **第三方 transport 不受影响**：`StreamReadAwaiter::await_suspend` 用 `if constexpr (requires(Stream* s) { s->ReadSlotPtr(); })` 判别，没有 `ReadSlotPtr()` 的实现（mock、用户自定义 transport）继续走原来的 `shared_ptr` 路径，`CallbackTransport` 概念一字未改。
- **数字**（同机分核，32 连接 × 2000 请求，三遍中位数）：每请求分配 echo **14.01 → 10.01**、HTTP **42.01 → 38.01**；echo 带延迟测量 **80k → 84.5k QPS**、p50 **375 → 362 µs**，不读客户端时钟 **91k → 108.7k QPS**、user CPU **5.10 → 3.9 µs**。HTTP **56.6k → 60.0k**（p50 513 → 483 µs）——HTTP 的大头不在读路径上，是本刀碰不到的解析与请求级分配。
- **顺带修掉基准工具自己的一处读数**：`--no-latency` 下 `EchoDrive` 仍然每请求读一次 `steady_clock`（`end` 无条件取时），此前所有 `--no-latency` 数字都被这约 1.2 µs 拖低；现在该分支整体跳过。

### 度量不再拖慢热路径：`Loop::Options::timing_metrics`（破坏面：指标值，不改行为）

- **每个被 await 的操作原本读两次 `steady_clock`**（`Op::Arm` 记 `parked_at`、`Op::Complete` 算等待时长）。在没有直通 TSC 的虚拟机上 `clock_gettime(CLOCK_MONOTONIC)` 单价 **1213 ns**，一次 1 KiB echo 请求因此付掉 5–7 µs 用户态时间——比这台机器上一次往返的内核成本还高，`ITIMER_PROF` 剖面里 **53.85% 的样本落在 `clock_gettime`**。
- **新增 `Loop::Options::timing_metrics`**（`kAuto` / `kOn` / `kOff`，默认 `kAuto`）与 `Loop::TimingMetricsEnabled()`。`kAuto` 在 `Loop::Create` 时探一次时钟单价（65 次读），**超过 100 ns 自动关掉**等待/任务时长度量；普通 Linux 主机上 `clock_gettime` 是 20–25 ns，默认行为不变。
- **受影响面**：只在开关关闭时——`Metrics::wait_p50_ns`/`wait_p95_ns`/`wait_p99_ns`/`max_wait_ns`/`max_task_duration_ns`/`long_task_warnings` 恒为 0；协程调度、取消、错误码一概不变。要指标就 `timing_metrics = kOn`。
- **数字**（同机分核，32 连接 × 2000 请求，中位数）：echo 64 B 往返 **66.3k → 80k QPS（+21%）**、p50 **462 → 375 µs**、客户端 CPU/请求 **13.7 → 10.2 µs**；HTTP 1 KiB keep-alive **47.0k → 56.6k QPS（+20%）**、p50 **624 → 513 µs**。天花板对照（同机手写 epoll 参考实现）是 187k QPS / 3.7 µs CPU，见 `docs/BENCH-IO-PATH.md`。

### 协程注册表的登记不再分配（破坏面：无）

- `std::unordered_map<void*, CoroutineEntry>` 换成开地址表（2 的幂 `std::vector`，槽内直接放 `{frame, entry}`，墓碑删除，0.7 装载因子翻倍）。注册/注销**零分配**，只有扩容分配。一次 echo 请求原本在注册表上留 5 个堆节点，HTTP 请求路径 21 个。
- 语义不变：`insert_or_assign` 的返回值、拆除时"先父后子、跳过外部持有的帧"的顺序、`LiveCoroutines()` 的计数都没动。
- **数字**：每请求分配 echo **19.01 → 14.01**、HTTP **63.01 → 42.01**；QPS 未变——这一条单独不换性能，只换分配与拆表时间。CI 门禁 `io-path-alloc-budget` 随之从 20 收紧到 **15**。

### 传输写路径：`uv_try_write` 快路径（破坏面：无）

- **新增 `Tcp::TryWriteV(std::span<const std::string_view>)`** 与 `detail::StreamTryWriteV`：一次 `uv_try_write` 把最多 16 个 iovec 直接交给内核，**不建 `uv_write_t` 请求对象、不向池子里租缓冲、不拷贝字节**。`uv_try_write` 不保留指针，所以缓冲只要活到调用返回——这正是协程局部变量能保证的。
- **`TcpStream::WriteV` 先走这条快路径**：整段被内核接收就直接 `co_return`；只被接收一部分时把已写的前缀切掉（按段与段内偏移计算），剩下的走原来的"合并进池化缓冲 + 一次 `uv_write`"路径，**不会重复发送**；`UV_EAGAIN`/`UV_ENOSPC` 静默落到慢路径，其它负码原样返回。
- **数字**（本机 2 核 loopback，客户端与服务端 `taskset` 分核，32 连接 × 2000 请求，中位数）：echo 64 B 往返 **47.6k → 65.7k QPS（+38%）**，每请求堆分配 **24.01 → 19.01**；HTTP 1 KiB keep-alive **36.3k → 47.2k QPS（+30%）**，分配 **68.01 → 63.01**。方法与限制见 `docs/BENCH-IO-PATH.md`。
- **新增 `benchmarks/io_path.cc`**（目标 `uvpp_bench_io_path`，跟随 `UVPP_BUILD_BENCHMARKS`，默认不构建）：`--mode server|client|echo-server|echo-client`，报告 QPS、p50/p99、每请求分配次数与**分配尺寸直方图**；`--assert-alloc-per-request` 是给 CI 的确定性门禁——同一二进制、同一负载下分配次数是常量，不受机器噪声影响，所以它能进 CI 而 QPS 不能。

### 头文件守卫统一为 `#pragma once`（破坏面：无）

- **38 个头**从 `#ifndef X` / `#define X` / `#endif` 宏守卫改为一行 `#pragma once`。其中 29 个在 5.6.1 基线上就存在，另 9 个是 v5.7.0 / v5.7.1 新增的（`pcdn/resource/catalog.h`、`data_plane.h`、`deploy.h`、`downloader.h`、`query.h`、`redis_index.h`、`store/redis/redis_error.h`、`redis_resp.h`、`tests/unit/pcdn/fake_redis_port.h`），随本次 rebase 一并收口：`core/`（cache、util/codec、detail/endian、detail/codec 五个）、`pcdn/`（block、piece、heat、deploy_task、pcdn_scheduler、pcdn_server、resource/*）、`signaling/` 六个、`p2p/p2p_mux.h`、`p2p/turn.h`、`resilience/circuit_breaker.h`、`src/signaling/detail/signaling_internal.h`。
  `third_party/kcp/ikcp.h` 保持原样：vendored 代码要和上游逐字节可比。
  分裂的成因是历史批次而非设计——宏守卫集中在 C 兼容族（`primitive_c.h`、`endian.h`、codec detail）和更早成批写下的整目录（`signaling/`、`pcdn/` 老文件）；`pcdn/transfer/` 这批新的本来就写 `#pragma once`。全树无重复守卫宏，无文件同时用两种。
- **修掉一个真实缺陷**：`<uvpp/transport/quic.h>`（251 行）原先**没有任何守卫**，只靠 `#if defined(UVPP_HAS_QUIC)` 包住，同一 TU 包含两次会重复定义 `quic::Client` / `quic::Server` / `quic::Session`。今天没有 TU 触发（三个只包含一次的头都是单点包含），属潜在故障。
- **顺带退休十一种手写宏名**：`UVPP_TURN_H`、`UVPP_SIGNALING_CATALOG_H`、`UVPP_SIGNALING_QUERY_H`（缺尾下划线）、`UVPP_BLOCK_H_`、`UVPP_PIECE_H_`、`UVPP_HEAT_H_`、`UVPP_RESOURCE_H_`、`UVPP_DEPLOY_TASK_H_`、`UVPP_CIRCUIT_BREAKER_H_`、`UVPP_DETAIL_ENDIAN_H_`、`UVPP_SRC_SIGNALING_INTERNAL_H_`（丢路径段，靠人工维持唯一）。这些会随文件搬迁失真，而本版本正在按模块搬目录。
- **新增** `scripts/ci/check_include_guards.py`，接入 CI 作业 `include-guards-pragma-once`：项目头必须恰好一个 `#pragma once`，且位于第一个 `#include` 之前；宏守卫、重复 pragma、`_UPPER` / 含 `__` 的保留拼法、守卫未闭合、同宏重名都失败；`third_party/` 整个目录排除。`check_layers.py` 仍未接进 CI（单独议题）。
- **验证**：改动后每个头「单次包含」与「两次包含」的预处理输出逐字节相同（38/38，含 v5.7.x 新增的 9 个）；用改动前的 `quic.h` 跑同一测试，两次包含相差 91 行，说明该测试确实能抓到缺守卫。能在本机单独编译的头另有双包含 `-fsyntax-only` 检查通过，其余依赖 `uv.h`（本机未装 libuv 开发包），只做到预处理与结构层面。

## 5.7.6

### PCDN 节点块缓存 NB4（部分）：纯 LRU 双配额淘汰与 `Erase`

- **淘汰**：`Open` 对账后与每次 `Seal` 完成后按 `max_blocks` / `max_bytes` 双配额执行纯 LRU 淘汰：
  按 `last_used_ms` 选最久未用块 → `unlink`（`ENOENT` 视为已删）→ 删除内存索引与 `block_meta` 行；
  `Stats.evictions` / `evicted_bytes` 计数；未写 `DELETE ... ORDER BY ... LIMIT`。
- **`Erase(BlockKey)`**：删除已发布文件、索引、摘要与 `block_meta` 行，`Stats.erases++`。
- **测试**：`test_block.cc` 增至 41 条（新增块配额、字节配额、盘已缺文件仍删行、victim 顺序、Erase）。
- **验证**：ON+SQLite+TLS 1144 项 0 失败；层检查与 include guard 检查通过。
- **未达成（NB4 剩余）**：`deploy_task.h`、`pcdn_server.h`、`uvpp/pcdn.h` 尚未按新 `Store` API 改写；
  `test_pcdn_server.cc`、`test_deploy_task.cc` 仍未登记；淘汰的两段式未包进同一 SQLite 事务；
  并发/fd 排队、TTL 到期、30 秒定时 flush 等遗留项仍未补。

## 5.7.5

### PCDN 节点块缓存 NB3（部分）：`.tmp` 发布序列 / 同步元信息 / range 读取与计数接线

- **发布**：`PutPiece(BlockKey, index, data)` 用 `.tmp` 文件 `pwrite` 逐片写入，fd 由 `max_partial_blocks`
  上限的 LRU 管理；`Seal` 流式 SHA-256 → 摘要不符删 `.tmp` 并计失败/黑名单 → `fsync(fd)` → `rename` →
  `fsync(dir)` → 同步 INSERT 五列（`block_sha256` 计算值、`downloaded_bytes = length`、`last_used_ms=now`）。
- **读取**：`Read` 仅索引命中且 `open` 成功才算命中；`open` 失败摘索引返 `UV_ENOENT`；`pread` 按片读取；
  记录 `heat.Counter::Record(bid, now_ns, bytes)`，累加 `uploaded_bytes` 与脏 `last_used_ms`。
- **测试**：`test_block.cc` 增至 36 条（NB3 新增 9 条：roundtrip、坏摘要删除、期望摘要发布、`.tmp` 两态、
  同步插行、range/越界、open 失败、uploaded 累计 flush、无侧车/无片哈希列）。
- **验证**：ON+SQLite+TLS 1139 项 0 失败；层检查与 include guard 检查通过（OFF 构型本批无代码变动，沿用 1101 通过）。
- **未达成**：fsync 次数 2 未做 io 计数注入断言；`max_partial_blocks` 超限没有排队语义（仅关闭 LRU fd、
  下次重开）；片级 `piece_xxh64` 现算未接入读/Verify；尾块非 8192 整数倍按规格拒绝，未支持不完整片尾块；
  30 秒定时 flush、flush 失败降级标志、TTL 到期恢复仍未补。

## 5.7.4

### PCDN 节点块缓存 NB2（部分）：SQLite `block_meta` / 启动对账 / 增量 UPSERT / 摘要校验与黑名单

- **`meta.db` 单表**：`block_meta(bid PK, block_sha256, last_used_ms, uploaded_bytes, downloaded_bytes)` +
  `idx_last_used`；`journal_mode=WAL`、`synchronous=NORMAL`、连接级 `busy_timeout`；表损坏/打不开时降级为
  无热度模式（`Stats::meta_degraded`，`logs/lifecycle.log` 记 `heat_db_unavailable`）。
- **启动对账**：表有盘无删行；盘有表无插入 NULL 摘要行；两边都有保留 `last_used_ms` 与摘要并装入 `Info`。
- **批量 flush**：`Touch` 置脏 `last_used_ms`，`Flush()` 与析构同步提交增量 UPSERT（累计列相加、
  `last_used_ms` 取 MAX、`block_sha256` COALESCE）；失败整批并回 pending。
- **校验与黑名单**：`Verify(BlockKey)` 流式 SHA-256；不符删文件 + 删行 + `failures++` + 写 `logs/verify.log`
  （`sha256_mismatch`），连续失败达 `fail_threshold` 进入内存黑名单并在 `fail_ttl_sec` 内返回 `UV_ENOENT`；
  扫描补行的 NULL 摘要首次 `Verify` 重算回填。
- **测试**：`test_block.cc` 增至 27 条（NB1 17 + NB2 10）。
- **验证**：ON+SQLite+TLS 1130 项 0 失败；OFF 1101 项 0 失败；层检查与 include guard 检查通过。
- **未达成（留给 NB3/NB4）**：`Seal` 发布同步 INSERT 未接线（`PutPiece/Seal/Read/Erase` 仍返回 `UV_ENOTSUP`）；
  30 秒定时器未接事件循环（当前由显式 `Flush()`/析构触发）；flush 失败重试 3 次降级标志与 TTL 到期恢复未做
  故障注入用例；`busy_timeout` 是连接级设置，未用外部连接复测。

## 5.7.3

### PCDN 节点块缓存 NB1：`BlockKey` / 16 桶目录 / version / 启动扫描与旧布局清理

- **破坏性布局重做第一步**：`<uvpp/pcdn/block.h>` 改为内容寻址接口：`BlockKey{file_id_sha256_hex[64], block_id}`
  与 `ToBid()` / `Parse()`（已发布与 `.tmp` 两态、小写 hex、无前导零、唯一 `.`、`block_id <= 524287`、长度 66–71）；
  删除 `State` / `quarantine` / `meta` 旧 API。
- **可选开关**：新增 `UVPP_PCDN_NODE_CACHE`（默认 OFF）。ON 时要求 `UVPP_PLUGIN_STORE_SQLITE=ON`，否则配置阶段
  `FATAL_ERROR`；接入 `SQLite::SQLite3` 与 `UVPP_HAS_PCDN_SQLITE=1`。OFF 构型不编译 `block::Store`。
- **目录与启动**：`version`（`"1 1"`，缺失或 `<1` 清空 `blocks/` 与 `quarantine/` 并写 `logs/lifecycle.log`
  的 `layout_reset`，版本/fanout 不匹配拒绝启动）；16 个一级桶 `blocks/0..f`；启动扫描删除 `.tmp`
  （`partial_discarded`）、删除子目录名与 `bid[0]` 不符的文件（`misplaced`）、非法名与尺寸非 8192 倍数的文件；
  重建内存索引，提供 `Get/Exists/List/size/bytes`。
- **未完成（NB2–NB4）**：`PutPiece/Seal/Verify/Read/Erase` 当前返回 `UV_ENOTSUP`；SQLite `block_meta` 尚未接线。
  `deploy_task.h` / `pcdn_server.h` 暂时不进入 `uvpp/pcdn.h`，其三个旧测试（`test_block.cc` 旧版、
  `test_pcdn_server.cc`、`test_deploy_task.cc`）暂未登记，待 NB4 按新 API 改写后恢复。
- **测试**：`tests/unit/pcdn/test_block.cc` 重写为 17 条（标识 8 / 目录 6 / 迁移 3）。
- **验证**：ON+SQLite+TLS 全量 1120 项 0 失败；OFF 全量 1101 项 0 失败且无 `uvpp::block::` 符号；
  `check_layers.py` 与 `check_include_guards.py` 通过。

## 5.7.2

### Redis 客户端 R6：`Client` 门面 / `RedisExecutor` / `MemoryRedis` / 指标接线（v5.7.2）

- **新增 `Client`（`<uvpp/store/redis/redis_client.h>`）**：`ClientOptions`（连接/拨号/池/pipeline/可选
  `metrics::MetricSink`）与 `Client::Create`、`Execute`、`Pipeline`/`Run`、`pool`/`slots`/`options`/`endpoint`/
  `idle`/`total`/`Close`。持有 `Pool` + 共享 `SlotCache` + 内部 `DirectDialer`；默认 pipeline 选项自动挂接
  slot 表与 dialer，`-MOVED` 经内部 dialer 重放到目标端点并学习 slot。
- **指标接线**：`PoolOptions::sink` 上报 `redis.conn.created/closed/failed/discarded`、
  `redis.pool.acquire_waits/acquire_timeouts`；`Client` 上报 `redis.cmd.total`（`op=`）、`redis.cmd.errors`
  （`kind=`）、`redis.cmd.latency_us`、`redis.pipeline.batches/commands`、`redis.redirect.moved/ask`、
  `redis.slot.cache_size`、`redis.pool.idle/total`；sink 为空时热路径无额外分配。
- **新增 `pcdn::resource::RedisExecutor`（`<uvpp/pcdn/resource/redis_executor.h>`）**：`Run(span<const Command>,
  token)` 端口、`ConnectionExecutor`、`PoolExecutor`（`UVPP_HAS_REDIS` 时可用）、`ExecutorCommandPort`（把
  P3 `RedisCommandPort` 的字节级 pipeline 适配到 `RedisExecutor`）；`KeyBuilder` 转发 `BlockKey`/`FileMetaKey`。
- **测试**：`tests/unit/store/test_redis_client.cc`（5 项）、`tests/unit/pcdn/test_redis_executor.cc`（8 项，含 `MemoryRedis`、
  `RedisIndex` 经 `ExecutorCommandPort` 运行、边界摘要 roundtrip、10 万可见 ASCII key SCAN 全解析）、
  `test_redis_integration.cc`（1 项，真 Redis 需 `UVPP_TEST_REDIS_PORT`，本环境跳过）。
- **验证**：ON+TLS 全量 1201 项 0 失败；OFF 全量 1130 项 0 失败且无 `store::redis` 符号；`check_layers.py` 通过。
  §18.8 真 Redis/QPS 基线与部分未接线指标列为待环境/未达成（详见 `docs/PLAN-REDIS.md`）。

## 5.7.1

### Redis 客户端 R5：连接池与订阅（v5.7.1）

- **连接池（`<uvpp/store/redis/redis_pool.h>`）**：新增 `PoolOptions`（`max_idle`/`max_total`/`acquire_timeout`/
  `idle_timeout`/`validate_on_acquire`）、move-only `Lease`（`Release`/`conn`/`operator->`/`operator*`/`operator bool`）、
  `Pool`（`Create` 4 参及带 `Connection::DialOptions` 的 5 参重载、`Acquire`/`Clear`/`Close`/`idle`/`total`）。`Acquire`
  以一次 `acquire_timeout` 预算覆盖排队、拨号、握手与 `PING` 校验；优先复用 idle 并按 `idle_timeout` 淘汰过期连接；
  `validate_on_acquire` 仅认 `+PONG`，失败 Poison+Close 后最多重取一次，仍失败返回该错误。租约归还时对 closed/
  不健康/`max_idle==0`/idle 已满直接销毁；`Close` 丢弃 idle 并唤醒等待者返 `UV_EBUSY`；等待者可取消返
  `UV_ECANCELED`、超时返 `UV_ETIMEDOUT`。
- **订阅（`<uvpp/store/redis/redis_subscriber.h>`）**：新增 `Message{Kind, channel, payload, count}` 与
  `Subscriber`（`Create`/`Subscribe`/`Unsubscribe`/`Ping`/`Next`/`Reattach`/`is_subscribed`/`channel_count`/
  `connection`）。订阅复用同一 RESP2 `Reader`，`Next` 解码 `subscribe`/`unsubscribe`/`message`/`pong`，未知首项或
  形状不对返 `UV_EPROTO`；`Reattach` 先在新连接完成握手与订阅态切换并按内部订阅表逐条重订阅，全部成功后才切换。
- **`Connection` 订阅态钩子**：新增 `EnterSubscriberMode`/`subscriber_mode`/`SubscriberWrite`/`SubscriberRead`；
  订阅态下 `Execute`/`Pipeline` 返回 `UV_EBUSY`；`SubscriberRead` 超时/取消不 Poison 且保留半帧，其它传输/协议错
  Poison+Close。
- **测试**：新增 `tests/unit/store/test_redis_pool.cc`（9 项）与 `tests/unit/store/test_redis_subscriber.cc`（7 项），
  仅 `UVPP_REDIS=ON` 编译登记。ON+TLS 全量 1187 项 0 失败；OFF 构型 1130 项 0 失败且无 `store::redis` 符号；
  `check_layers.py` 通过。

## 5.7.0

### PCDN P7：规格回流对齐（命名 + Redis 热索引 key 可见 ASCII）（v5.7.0）

**破坏性变更（源码 + Redis key 文本）**：v1 尚未上线，没有旧的持久化数据或线上节点需要兼容；已写入的旧索引 key 不再被读取，请清空后重建。

- **命名回流（rev60，wire 字节零变化）**：全部代码、注释、SQL 与单测按新名对齐——`FileDigest()` → `FileIdSha256()`（`<uvpp/pcdn/resource/file_id.h>`）；结构体字段 `file_digest` → `file_id_sha256`、`block_hash` → `block_sha256`（`catalog.h`、`deploy.h`、`data_plane.h`、`query.h`、`redis_index.h` 及对应 `.cc`）；`PgSchemaSql()` 的列与外键改为 `file_id_sha256 BYTEA` / `block_sha256 BYTEA`；TLV `0x0002`/`0x0005` 的 tag 号、长度与 value 编码不变，仅字段标签文字改为 `FileIdSha256`/`BlockSha256`；`SmallFileDigest`/`kBlockHash`/`ExpectedBlockHash` 等内部与测试标识同步改名。`file_id_sha256` / `block_sha256` 仍是 32 字节原始二进制。
- **Redis 热索引 key 改为可见 ASCII（rev17/rev60 §4.1/§4.2）**：`kBlockKeyPrefix = "file_index:v1:"`、`kFileMetaKeyPrefix = "file_meta:v1:"`（去掉 `uvpp:` 前缀与二进制摘要）；`BlockKey()` 拼 `file_index:v1:<64 位小写 hex>.<无前导零十进制 block_id>`，`FileMetaKey()` 拼 `file_meta:v1:<64 位小写 hex>`；摘要只在拼 key 时经 `FormatDigestHex()` 转 hex，TLV value 里仍是 32 字节原始值。
- **`ParseBlockKey()` / `ParseFileMetaKey()` 重写为严格可见 ASCII 解析**：只接受 `[0-9a-f]` 64 位小写 hex、唯一 `.`、无前导零十进制且不超 `uint32`；大写 hex、hex 长度不对、非 hex 字符、多点号、冒号分隔、空格/换行、尾随字符、旧前缀一律 `UV_EINVAL`；解析结果不变：块解析结果仍为 `BlockKeyParts{file_id_sha256, block_id}`。
- **测试**：`tests/unit/pcdn/test_redis_index.cc` 的 key 用例重写为可见 ASCII 口径（合法 key 字面量往返、含 `0x00`/`:`/`\r`/`{`/`}` 的摘要转 hex 后无损往返、各类非法 key 拒绝）；新增 `value_stays_binary_safe_under_visible_ascii_keys` 守住「key 可见 ASCII、value 仍二进制安全」；`cluster_slot_honours_hash_tag` 保留（`ClusterSlot()` 仍逐字节复刻服务端规则），原「二进制摘要含花括号」用例随 key 格式取消。全部 401 处标识符替换后的现有资源面测试未改断言语义，继续全绿。

## 5.6.7

### Redis 客户端 R4：`Pipeline` / 重定向重放 / `SlotCache`（v5.6.7）

- **新增（都在 `<uvpp/store/redis/redis_connection.h>`，按任务书 §4 的 7 头文件清单不另拆文件）**：
  `CommandOutcome`、`BatchResult`、`PipelineOptions`、`SlotCache`、`ParseRedirectEndpoint`、
  `RedirectDialer`（抽象）、`DirectDialer`（默认实现）；`Connection::Options::pipeline` 提供
  `Pipeline` 的默认旋钮，并新增 `Pipeline(commands, token)` 与 `Pipeline(commands, PipelineOptions, token)`
  两个重载。
- **`Connection` 内部**：`Exchange` 重构为 `ExchangeFrames(request, reply_count, timeout)`（一次写、按到达
  顺序收 N 条完整帧、多出字节 → `UV_EPROTO`），单回复的 `Exchange` 成为其薄包装；新增 `ReplayOn(target,
  command, with_asking, timeout)`。
- **Pipeline 语义（任务书 §10）**：
  - 切批：按 `EncodedSize()` 累加，超过 `max_batch_bytes` 切下一批（`0` = 不切）；**单条命令超限仍单独成批**
    （命令不拆）。每批一次 `WriteV`；第 N 个到达的回复帧绑定第 N 条命令（RESP2 无关联 id，客户端不排序）。
  - 仅 `-MOVED` / `-ASK` 触发重放，**只重放那一条**；不存在整批重发路径。
  - `-MOVED`：端点可解析就 `SlotCache::Set(slot, target)`（即使这次不重放/额度已耗尽），再在额度内重放到
    目标端点；`-ASK`：不写 slot 表，重放前发 `ASKING`，`ASKING` 与命令编码进**同一次写**（逐字节相邻）。
  - `-CROSSSLOT` / `-TRYAGAIN` / `-CLUSTERDOWN` / 其它 `-ERR`：不重试，作为该条最终回复；`cross_slot` 计数。
  - `max_redirects` 耗尽：该条以最后一次重定向错误回复告终（`error == 0`、`reply.IsError()`），其它条不受影响。
  - 重放阶段失败（拨号失败、ASKING 非 `+OK`、目标连接传输错）：仅该条 `error != 0` 且 `reply` 清空为 `kNil`；
    ASKING 被拒或重放传输错的目标连接被 `Poison() + Close()`，本连接保持健康。整批期限到点 / 父 token 取消：
    整批 `Result` 错误并 `Poison() + Close()` 本连接。
  - 初始写出阶段传输错 / 协议错 / 期限到点 / 取消：整批 `Result` 错误、**不返回半成品 `outcomes`**、本连接
    `Poison() + Close()`。`BatchResult::moved/ask` 统计本批**观察到的**对应错误回复条数（重放后再次收到也计）。
  - 同批内多个条目指向同一端点：只调一次 `RedirectDialer::Open()`，在该连接上顺序重放；`Pipeline` 结束释放
    它在本批打开的连接（引用计数归零即 `Close()`，由 R5 的池 dialer 接管复用）。
  - 守卫：`poisoned_ || busy_` → `UV_EBUSY`，未握手 → `UV_EPROTO`，任一命令 `argc == 0` → `UV_EINVAL`（以上均
    不写字节）；空命令列表返回空 `BatchResult`。调用期间本连接 `busy_` 置位，第二个调用者立即 `UV_EBUSY`。
- **接线口 / 裁决**：
  - `PipelineOptions` 在任务书两项之外增加 `slots`（`shared_ptr<SlotCache>`，空 = 不学习）与 `dialer`
    （`RedirectDialer*`，空 = 不重放、`-MOVED/-ASK` 作为最终回复返回，绝不猜明文重拨）。
  - `ParseRedirectEndpoint`：接受 IPv4 / `[IPv6]` 字面量与 `":port"` 简写（沿用 source 地址换端口）；hostname
    不做 DNS、无方括号 IPv6、端口 0/越界/前导零一律判失败按「不可重放的重定向」处理。`SlotCache` 槽位域
    0..16383，容量内先到先得，已存在的槽位永远可更新。
  - 目标端点 == 本连接 `endpoint()` 且连接健康时，直接在本连接上重放（不再拨号）。
  - `RedirectDialer::Open()` 契约：返回已连接、已握手、健康、空闲且同 loop 的连接；`DirectDialer` 用
    `Connection::Dial + Handshake` 每次新建（透传 `DialOptions`，TLS 集群由调用方提供带 `TlsConfig` 的
    `DialOptions`）。
- **测试**：新增 `tests/unit/store/test_redis_pipeline.cc`（**22 项**，仅 `UVPP_REDIS=ON` 编译登记）：§18.5 全 7 条
  （3 条一次写；到达顺序绑定；单条 MOVED 只重放该条 + `redirects == 1` + 学 slot；ASKING 与重放命令逐字节
  相邻且同一次写、不写 slot 表；`max_redirects` 耗尽只该条失败；`CROSSSLOT` 不重试且 `cross_slot == 1`；
  `FailNextRead` 中途失败整体返回错误且无半成品 outcomes），另加：链式 MOVED 用满额度、同目标复用连接、
  无 dialer 保留回复并学 slot、hostname 端点不重放、拨号失败隔离到该条、ASKING 被拒毒化重放连接、
  `max_batch_bytes` 切批、单条超限仍发送、守卫与空批、Pipeline 独占（在途第二个调用 `UV_EBUSY`）、默认重载
  走 `Options::pipeline`、`DirectDialer` 经真实 TCP 环回重放、`SlotCache` 往返/容量、`ParseRedirectEndpoint`
  正反例。测试用 `WriteSpy`（`Stream` 装饰器）记录每次 `WriteV` 的字节数，使「一次写」「切批」「ASKING
  相邻」可直接断言。
- **实测**：
  - ON+TLS 构型（`build-redis/`，REDIS=ON、TLS=ON、CRYPTO/ZLIB=ON）：全量单测 **1171 项 0 失败**（`redis_pipeline.*` 22 项全过）；
  - ASan+UBSan 模块 harness（新 TU `redis_connection.cc` + 测试 TU 插桩，链接非插桩 Release `libuvpp.a`）：
    22 项 0 失败、无 sanitizer 报告（模块级 harness，不是全库 ASan 构建）；
  - OFF 构型（`build/`）重新构建后全量单测 **1130 项 0 失败**，`nm -C build/libuvpp.a` 无 `uvpp::store::redis` 符号；
  - `scripts/ci/check_layers.py`：OK（0 new violations, 42 grandfathered）。
  - **未达成（随 R5–R6）**：`Pool`/`Lease`（R5）、`Subscriber`（R5）、`Client` 门面/`RedisExecutor`/`MemoryRedis`/
    指标/P3 真 Redis SCAN（R6）、§18.8 真 Redis 集成与 QPS 基线（本机无 redis-server，待环境）；DirectDialer 的
    TLS 重定向未另写用例（R3 已验证同一 `Dial`+`TlsStream` 路径）。

## 5.6.6

### Redis 客户端 R3：`Connection` + `Timeout` + `Dial`/TLS 接线（v5.6.6）

- **新增 `<uvpp/store/redis/redis_timeout.h>`（header-only）**：`Timeout` —— RAII 截止时间。
  `Arm(loop, parent, budget)` 派生 `CancelSource`（父取消照常传播）并在 `budget > 0` 时起一次性 `Timer`
  以 `UV_ETIMEDOUT` 取消；`budget <= 0` 只传播父取消。`Timer` 由对象持有，析构 / `Disarm()` 即 `Stop()`
  （4.x `RunAfter` 丢句柄的坑不再重演）；`expired()` 只在本对象的 Timer 赢下 `CancelState` 的 first-cause
  CAS 时为真，父 token 取消不会被误报成超时。`loop == nullptr` → `UV_EINVAL`。
- **新增 `<uvpp/store/redis/redis_connection.h>` + `src/store/redis/redis_connection.cc`**（编入 `uvpp`，
  只有 `UVPP_REDIS=ON` 时进入 `UVPP_STORE_REDIS_SOURCES`）：
  - `Connection::Create(stream, Options)`：要求 stream 已连接且带 Loop（超时机制依赖 loop，MockStream 的
    null-loop 同步模式被 `UV_EINVAL` 拒绝）；`db < 0`、`command_timeout < 0` 同样 `UV_EINVAL`。
  - `Handshake(token)`：`AUTH [user] password` → `SELECT db` → `CLIENT SETNAME name`，逐条等待回复；
    **不发 `HELLO`**；无内部 Timer（握手耗时归调用方的 connect 预算，token 是唯一边界）；重复调用幂等成功；
    在途时 `UV_EBUSY`。`AUTH` 被拒：`kAuth`（WRONGPASS/NOAUTH/NOPERM）→ `UV_EACCES`，其它 error reply → `UV_EPROTO`；
    `SELECT` 被拒 → `UV_EINVAL`（配置错，不静默忽略）；`CLIENT SETNAME` 被拒 → 只累加
    `setname_failures()` 并继续。任何失败都 `Poison() + Close()`。
  - `Execute(cmd, token)`：检查顺序 `poisoned_ || busy_` → `UV_EBUSY`，未握手 → `UV_EPROTO`，`argc == 0` →
    `UV_EINVAL`；一次写出，循环 `Reader::Next`/`stream->Read` 直到恰一条回复帧；`-ERR` 作为值返回（连接保持健康）；
    超时 / 取消 / 协议错 / `UV_EOF` / `ECONNRESET` 一律 `Poison() + Close()`；`UV_ECANCELED` 仅当 `Timeout::expired()`
    时映射为 `UV_ETIMEDOUT`。回复帧之后 `Reader::HasPending()` 为真（服务端多发字节，流已错位）→ `UV_EPROTO` +
    `Poison() + Close()`，绝不忽略尾字节。
  - `Dial(loop, endpoint, Options, DialOptions, token)`：`Tcp::Create` + `ConnectTo` + `TcpStream::Create`，
    可选 `TlsStream::Create` + `Handshake` 后再 `Create()`；**不跑 Redis 握手**（由调用方紧接 `Handshake()`）。
    `TlsConfig{enabled, server_name, context}`：`context` 由调用方（Client/Pool）建一次复用，为空时用默认
    client 选项（`verify_peer = true`）建一次；`server_name` 不猜，由调用方按主机名填。`UVPP_TLS=OFF` 且
    `enabled == true` → 在任何 socket 建立之前返回 `UV_ENOTSUP`，**不降级明文**。`connect_timeout` 覆盖 TCP 连接
    + TLS 握手。`DialOptions` 无默认实参（GCC 11 拒绝类完整前用带 NSDMI 的嵌套聚合做默认实参）。
  - `healthy()` = 握手完成 ∧ 未 Poison ∧ stream 仍 open；`endpoint()`/`loop()`/`Poison()`/`Close()` 按任务书 §9.2。
- **R2 补丁**：`Command` 删除拷贝构造/拷贝赋值（隐式拷贝会让 `argv_` 留下指向源对象 `owned_` 的悬垂视图），
  保留默认移动（`std::deque` 移动保持元素地址）；补 `static_assert` 锁定。
- **测试**：新增 `tests/unit/store/test_redis_connection.cc`（**19 项**：`redis_connection` 17 + `redis_timeout` 2），
  仅 `UVPP_REDIS=ON` 时登记（R2 协议层用例仍 header-only、OFF 构型照跑）。覆盖 §18.4 全 7 条（`+OK` → `kStatus`；
  `SetReadChunk(1)` 分片重组；`FailNextRead(UV_ECONNRESET)` → healthy false + 后续 `UV_EBUSY`；无密码无 AUTH /
  `AUTH pass` / `AUTH user pass` / `SELECT 3` / `CLIENT SETNAME` 逐字节比对且无 `HELLO`；`-WRONGPASS` →
  `UV_EACCES` + 关闭 + 后续 `UV_EBUSY`；并发第二个 `Execute` → `UV_EBUSY` 且第一个仍正常完成；`command_timeout=10ms`
  → `UV_ETIMEDOUT` + 关闭），以及 SELECT 被拒 `UV_EINVAL`、SETNAME 非致命、未握手 `UV_EPROTO`、父取消
  `UV_ECANCELED`（不误报超时）、尾随字节 `UV_EPROTO`、`Timeout` 到期 / Disarm、`Create` 入参校验、环回 TCP
  `Dial` 全链路、环回 TLS `Dial` 全链路（`UVPP_TLS=ON`）/ `UV_ENOTSUP`（`UVPP_TLS=OFF`）。
- **实测**：
  - OFF 构型（`build/`，REDIS=OFF、TLS=ON）：全量单测 **1130 项 0 失败**；
  - ON+TLS 构型（`build-redis/`，REDIS=ON、TLS=ON、CRYPTO/ZLIB=ON）：全量单测 **1149 项 0 失败**（`redis_` 过滤 74 项全过，
    含环回 TLS 握手 + `Execute`）；
  - ON+`UVPP_TLS=OFF` 构型（同 `build-redis/` 首次配置）：`redis_connection`/`redis_timeout` 19 项通过，
    其中 `dial_tls_without_tls_build_returns_enotsup` 实测 `UV_ENOTSUP`（同构型 1 项 pcdn `resource_catalog` 用例因该构型
    未开 `UVPP_FILTER_CRYPTO` 失败，与 R3 无关）；
  - ASan+UBSan：新 TU（`redis_connection.cc`）与测试 TU 用 `-fsanitize=address,undefined` 编译，链接 Release 非插桩
    `libuvpp.a`，19 项 **0 失败、无 sanitizer 报告**（库其余部分未插桩，这是模块级 harness，不是全库 ASan 构建）；
  - `scripts/ci/check_layers.py`：OK（0 new violations, 42 grandfathered）。
  - **踩坑（已规避）**：GCC 11.4 对「聚合体临时量按值传给协程」双析构——`co_await Connection::Dial(loop, ep, Options{}, ...)`
    在环回用例里直接 `free(): invalid pointer`；改为具名局部量后通过（同 5.6.2 记录的缺陷）。
  - **未达成（随 R4–R6）**：`Pipeline`/`CommandOutcome`/`BatchResult`/`SlotCache`/MOVED·ASK 重放（R4）；
    `Pool`/`Lease`（R5）；`Subscriber`（R5）；`Client` 门面/`RedisExecutor`/`MemoryRedis`/指标/P3 真 Redis SCAN（R6）；
    真 Redis 集成与 QPS 基线（§18.8，本机无 redis-server，待环境）。

## 5.6.5

### Redis 客户端 R1+R2：`store` 模块骨架与 RESP2 协议层（v5.6.5）

- **新增模块 `store`**（可选存储客户端插件的落点，`PLAN-REDIS` / `PLAN-POSTGRES` 共用）：
  `include/uvpp/store.h` 是**空壳伞头**（不 include 任何插件头，保证 `UVPP_REDIS=OFF` 时无 umbrella 引用）；
  `cmake/modules/store.cmake` 登记源码清单；`scripts/ci/check_layers.py` 新增 `store` 模块
  （`core`/`platform`/`transport`/`observability` 允许依赖）并把 `pcdn → store` 列入依赖集（0 new violations）。
- **构建开关** `option(UVPP_REDIS ... OFF)`：ON 时编 `UVPP_STORE_REDIS_SOURCES` 并 `UVPP_HAS_REDIS=1`，
  OFF 时 `UVPP_HAS_REDIS=0`、不编译任何文件、产物无 `uvpp::store::redis` 符号。协议层是 header-only
  （`redis_resp.h` / `redis_error.h`），所以 `UVPP_REDIS=OFF` 的构型里单测也能直接编译链接。
- **新增公有头** `<uvpp/store/redis/redis_resp.h>`：`Command`（argv → RESP2 请求；`Of` 把命令名自动转大写，
  其余参数零拷贝；`ArgInt` 的十进制文本存 `std::deque<std::string>` 以保证追加时已有视图不失效）；
  编码精确长度 `EncodedSize()` 与实际 `Encode()` 逐字节一致；`argc == 0` 返回 `UV_EINVAL` 且不写字节。
  `Reply`（`kStatus/kError/kInteger/kBulk/kNil/kArray/kNilArray`；`$0` 与 `$-1`、`*0` 与 `*-1` 严格区分）。
  `Reader`（增量状态机，无 Loop / 无 socket）：`Feed` + `Next` 返回 1/0/负错误码；**先判长度再分配**
  （`$536870912\r\n` + 1 字节只等待、不预分配）；五类上限（`max_bulk_bytes`/`max_array_items`/
  `max_line_bytes`/`max_depth`/`max_reply_bytes`）全部先判后拒绝，错误粘性；显式栈避免递归爆栈；
  消费游标超过 64 KiB 且过半才搬移缓冲；`Reset()` 丢弃半帧与粘性错误。
- **新增公有头** `<uvpp/store/redis/redis_error.h>`：`RedisError{kind, slot, endpoint, text}` + `Classify()`
  （header-only，纯前缀匹配）；`MOVED`/`ASK` 解析出 `slot`（0..16383 规范十进制）与 `host:port` 端点，
  半解析一律退回 `kGeneric` 不连来路不明的端点；覆盖 `WRONGTYPE/NOAUTH/WRONGPASS/NOPERM/NOSCRIPT/BUSY/
  LOADING/OOM/READONLY/TRYAGAIN/CLUSTERDOWN/CROSSSLOT/ERR unknown command`。
- **裁决（PLAN-REDIS §2）**：`Command::Encode` 返回 `int`（`argc == 0` 需报 `UV_EINVAL`，任务书签名写 `void`
  无法表达）；`Classify` 与 `Reader` 一样 header-only；`Reader::HasPending()` 语义是「帧结束后未消费的字节」，
  半帧被消费进状态机后它为假（单测按此断言）。
- **顺带修订**：`core/cancel.h` 的过时示例 `Deadline deadline(loop, 500ms)`（该类型不存在）改为
  `CancelSource` 示例。
- **测试**：`tests/unit/store/test_redis_command.cc` **8 项** + `tests/unit/store/test_redis_resp.cc` **15 项**
  （共 23 项），覆盖 §18.1 全 6 条、§18.2 全 10 条（含逐截断前缀、逐字节喂入、位翻转、六类畸形长度、
  五类上限、两条回复一包、512 MiB 声明不分配）、§18.3 全 4 条（含畸形 `MOVED`/`ASK` 回退 `kGeneric`）。
  全量单测 **1130 项 0 失败**；`-fsanitize=address,undefined` 模块 harness 输出 `r2 asan ok`；
  `UVPP_REDIS=OFF/ON` 双构型库构建通过（ON 构型只构建 `uvpp` 库目标，单测在 OFF 构型跑全量；本机无
  redis-server），两构型产物 `nm` 均无 `uvpp::store::redis` 符号（R1/R2 为 header-only，库内本就不实例化）；
  OFF 构型全目标带 `UVPP_HAS_REDIS=0`、ON 构型带 `UVPP_HAS_REDIS=1`；
  `scripts/ci/check_layers.py` 通过（0 new violations, 42 grandfathered）。
  **未达成（随 R3）**：Connection / Pool / Subscriber / Client 与真 Redis 集成项（§18.4–§18.8 全部）。

## 5.6.4

### PCDN 资源面 P5（T6+T7）：节点数据面与客户端下载器内核（v5.6.4）

- **新增公有头** `<uvpp/pcdn/resource/data_plane.h>`：§8/§9/§10 全量编解码与判定。
  `BlockRequest(0x0040)` 6 个 Tag / `BlockResponse(0x0041)` 10 个 Tag；`PieceRequest(0x0050)` 6 个 Tag /
  `PieceResponse(0x0051)` 7 个 Tag + 嵌套 `PieceData`（`0x0201`–`0x0204`）；`DeleteBlockCommandRequest/Response(0x0060/0x0061)`。
  `PieceIdList` 与 `BlockIdList` 同为 `u32 count + u32[]` 大端，但上限 128（默认批 64）而不是 1024，各守各的上限。
  `PieceResponse` 体上限 1 MiB + 64 KiB 余量，超过 `UV_EMSGSIZE`；`PieceLength` 必须等于 `PieceData` 实测长度，
  否则整条 `UV_EPROTO`。
- **节点侧判定**（`DecideBlockRequest`）：顺序写死为 ticket → 资源存在 → 资源身份 → `block_id` 合法 → 本地块存在 →
  块 hash → 块完整。**节点自己算 `SHA256(file_id)`，从不信任客户端给的摘要**——`file_id` 差一个字符就是
  `kResourceIdentityMismatch`（§8.1 第 10 条：直接拒绝并断开）。`AcceptStatus == 0` 才是接受。
  `CheckBlockResponse` 把客户端 7 条检查（文件摘要/块号/块 hash/BlockSize/PieceSize/片数/RequestId）全部钉死。
- **piece 批次校验**（`ValidatePieceRequest`）：`piece_id` 是全局编号，`piece_id / 8192 == block_id`、
  在文件范围内、在块范围内（末尾短块 `index < block_piece_count`）；**同批重复 piece_id 直接拒绝**
  （客户端 bug，放过等于替它把同一份 8 KiB 再吐一遍）；批次里只要有一个非法 piece 就整批拒绝，不返部分结果。
- **删除/隔离命令**（`DecideDelete`）：`auth` → 过期 → 本地有无 → `SourceUrl` 复核 → 本地 hash 比对。
  本地已等于 `ExpectedBlockHash` → `kAlreadyCorrect`（**绝不删**）；只等于 `TargetBadHash` 才
  `kQuarantined`（默认隔离）或 `kDeleted`（`force_delete=1`）；两者都不等 → `kHashMismatch` 停下报异常；
  找不到 → `kNotFound`（幂等：重复执行不会动后来部署的正确数据）。`DeleteSucceeded()` 是 0/1/2/3→true、
  4/5/6/7→false 的**唯一**映射处，`ValidateDeleteResponse` 据此抓出自相矛盾的响应。
- **新增公有头** `<uvpp/pcdn/resource/downloader.h>`：`BlockReassembler`（固定 `block_length` 缓冲区 + piece 位图）。
  按 `piece_id` 直接写到 `index * 8192`，乱序到达零排序；`piece_id / 8192 != block_id` 或 `index >= piece_count`
  当场 `UV_EINVAL`（越界写入防线）；末尾片长度按余数（完整片 8192，尾片可短），长度不符 `UV_EPROTO`；
  重复写入同一 piece 幂等并计 `duplicate_count`；`MissingPieces(max)` 升序、可直接喂 `PieceRequest::piece_ids`；
  `Verify()` 缺片 `UV_EAGAIN`、hash 不符 `UV_EPROTO`（必须 `Reset()` 重下，`Reset` 不清 `duplicate_count`）。
- **节点健康**（`NodeHealthTracker`）：硬错误（hash 不符/ticket 失败/资源身份不符）一次即熔断，
  软错误（超时/限流/临时不可用）连续 `soft_failure_threshold`（默认 3）次才熔断；退避
  `base * 2^(n-1)` 封顶 30 s，带**确定性** ±20% 抖动（由 `node_id` + 尝试次数派生：同节点同次失败同值，可断言，
  不同节点互相错开）；EMA RTT（默认窗口 4，一次 1 s 抖动不会让排名翻转）；`Score()` 全整数：
  EMA RTT（无样本用 `unknown_rtt_penalty_us`） + 连续失败 × 50 ms + 熔断额外 1 天。
- **测试**：`tests/unit/pcdn/test_data_plane.cc` **22 项** + `tests/unit/pcdn/test_block_downloader.cc` **16 项**（共 38 项）。
  覆盖 §17.6 数据面 16 条中可在无网络层验证的全部条目（错误 file_id/block/hash/过期 ticket 拒绝、不存在与越界 piece 拒绝、
  全局 piece ID 解析、乱序重组、重复不破坏数据、缺失补请、越界写入被阻止、长度错误拒绝、同内容不同 block 不被错误接受）、
  §17.5 第 11–13 条（删除只匹配目标错误 hash、本地已正确不得删、两者都不匹配停止操作）与删除命令两条专项，
  以及端到端「乱序 + 丢包 + 重复三轮收敛后 block hash 与整文件 SHA-256 一致」。全量单测 **1107 项 0 失败**；
  本模块以 `-fsanitize=address,undefined` 单独编译运行（3000 次四类控制消息往返 + 逐条模糊/截断、300 份 PieceResponse 模糊、
  2000 次节点判定、1000 次删除判定、40 轮重组器乱序/重复/越界、3000 次健康表操作）无报告；
  `scripts/ci/check_layers.py` 通过（0 new violations, 42 grandfathered）。
- **本批未做（随 P6 落地，不声称已验收）**：绑定 loop 与 QUIC/加密 KCP 的数据面服务端与连接池、
  piece 读取的背压/限速/连接管理（需要真实套接字与限流器接线）、断点 bitmap 持久化与原子落盘（`fsync`/rename）、
  整文件最终校验的落盘集成、§17.6 第 14–16 条需要真实对端连接的三条（换节点重试、断开连接）、
  以及 §17.7 的 TSan / 慢网 RSS 实测。本批交付的是它们全部的字节格式与判定内核。

## 5.6.3

### PCDN 资源面 P4（T4+T5）：查询判定与部署表决（v5.6.3）

- **新增公有头** `<uvpp/pcdn/resource/query.h>`：§7 的 `ResourceNodeList` 全量编解码
  （`BlockIdList` 紧凑打包 `u32 count + u32[]` 大端、`NodeList` 9 个 Tag、`BlockLocation` 6 个 Tag、
  请求 10 个 Tag、响应 14 个 Tag）。未知 Tag 跳过、关键 Tag 重复即 `UV_EPROTO`、
  `MaxBlocks` 显式给 0 或超 1024 一律拒绝（不静默改成默认值）。
- **分页游标是 `block_id` 单调游标而不是偏移量**：`EncodeCursor/DecodeCursor` 固定 4 字节大端，
  `PlanPage` 先排序去重再 `upper_bound(cursor)`。偏移游标在「翻页期间有块插入/删除」时必然重复或遗漏，
  `block_id` 在文件内唯一且有序，天然稳定；单测用「第一页后新出现 100..109」验证后续页既不重复也不漏。
- **节点选择**（`SelectBlockNodes`）：只收 `ReplicaState::kReady` 副本、同一 `node_id` 去重、
  排序全整数比较 `priority↓ → rtt↑ → load↑ → weight↓ → node_id↑`（最后的 `node_id` 是稳定终判，
  保证两次查询同序）。`rtt` 不在索引里（`BlockEntry` 没有该字段），由调用方通过 `span<const RttHint>` 注入实测样本；
  没有样本的节点用 `kUnknownRtt = UINT32_MAX` 参与排序，**排在有样本的后面**——把「没测过」当「最快」
  会让每个新节点上线都先抢一遍流量。只有 `confirmed`（以及可选开启的 `degraded`）可调度，
  `disputed`/`pending_verification`/`disabled`/`deleted` 返回 `schedulable=false`。
- **未命中处置**（`DecideMiss`）把 T4 的「Redis 未命中查 PG 或触发部署」写成三段顺序判定：
  `index_hit → 目录有块(重建索引) → 资源已确认(派部署) → 404`。顺序反了会出现「索引抖一下就给全网派一遍部署任务」。
- **ticket**（`TicketGrant` + `IssueTicket`/`VerifyTicket`/`TicketCovers`）：声明里**不放 `file_id`**，
  只有 `file_digest`、block 范围（连续区间与显式白名单互斥）、客户端、节点白名单、权限位、`issued_at`/`expires_at`、nonce、issuer；
  容器是 `TLV(payload) + TLV(signature)`。签名走注入的 `TicketSignerPort`（适配 `signaling::TicketSigner` 只需两行 lambda），
  本模块不内置密钥、不绑定 HMAC 具体格式。校验区分 `UV_EACCES`（拒绝这次请求：签名/过期/资源/范围/客户端/节点/权限）
  与 `UV_EPROTO`（结构坏：排障方向不同）；`expires_at <= now` 即失效，未来签发的票也拒。
- **新增公有头** `<uvpp/pcdn/resource/deploy.h>`：§6.2/§6.3 编解码 + 判定。
  `DeployType` 只接受 0/1，2/255 **返回 `UV_EINVAL` 且不降级**；0 必须有 `SourceUrl`、1 必须有 `SourceNodeList`
  （>64 个源节点 `UV_E2BIG`）；`BlockSize`/`PieceSize` 与 v1 常量不符即拒绝（算出来的 hash 对不上会白烧三台机器的带宽）；
  `block_id >= BlockLayout::Count()` 拒绝；`ValidateDeployRequest` 回 `DeployPlan{offset,length}`。
  响应侧 `Succeeded ∈ {0,1}`、成功↔错误码 0、失败↔错误码非 0、`ActualBlockLength` 必须等于计划长度，
  否则一律 `UV_EPROTO`（把截断的块交给表决等于给它一票）。
- **多数表决**（`TallyVotes`）严格按 §6.4：同一 `node_id` 只算第一票（重传/刷票无效）、空 `node_id` 与全 0 hash 丢弃、
  至少 `min_nodes`（默认且最小 3）个独立节点、胜出需 `> 半数`（5 票里 2:2:1 不算多数）。
  与已确认 hash 冲突时返回 `TallyOutcome::kConflict` 并**不覆盖**——这是「多数节点一起错」的唯一闸门。
- **流式校验**（`BlockStreamVerifier`）：边收边算 SHA-256，只有 32 字节状态；超长在 `Update` 当场 `UV_EFBIG`
  （会吐 10 GB 的源站不该先吃掉节点内存），长度不符在 `Finish` 报 `UV_EPROTO`。
- **HTTP 元信息判定**（`JudgeRangeResponse`）：206 要求 `Content-Range` 的起点等于计划 offset、长度既不短也不长、
  `total` 不小于目标区间末；200 先卡「体长 < 目标区间下界 = 截断」（这一步必须排在「不支持 Range」之前），
  再区分 `kFullBody`（忽略 Range，调用方自截）/`kUnsupported`（`Accept-Ranges: none`）；非 2xx 一律失败；
  重定向超过上限 `UV_ELOOP`。`NeedsContentDecoding` 认 `gzip`/`br`/`deflate`/`zstd`，未知编码 `UV_ENOTSUP`
  （把压缩数据当明文算 hash 会得到一个永远对不上的块）。
- **测试**：`tests/unit/pcdn/test_resource_query.cc` **29 项** + `tests/unit/pcdn/test_block_deploy.cc` **22 项**（共 51 项）。
  覆盖 §17.5 部署/表决 1–9 条、命令字段专项 6 条中的 5 条（`DeployType` 缺失/非法、`Succeeded`×`DeployErrorCode`、
  成功但长度不符、未知错误码），以及分页稳定、节点排序、ticket 篡改/过期/越权/范围/权限、
  Range 忽略与截断识别、流式 hash 跨边界一致。全量单测 **1070 项 0 失败**；
  本模块以 `-fsanitize=address,undefined` 单独编译运行（4000 次请求往返 + 每次 4 字节模糊 + 随机截断、
  500 份响应、5000 块分页、2000 次节点选择、500 张 ticket 签发/篡改、200 次部署往返、2000 次表决、
  1 MiB 流式校验）无报告；`scripts/ci/check_layers.py` 通过（0 new violations, 42 grandfathered）。
- **本批未做（随 P5 落地，不声称已验收）**：绑定 loop 的 HTTP/HTTPS 下载器（`http::Client` 流式读）、
  部署任务的调度/重试/超时、确认后「先写 PG 再写 Redis」的落库顺序、以及查询服务的异步接线
  （Redis→PG 回落执行、客户端认证、限流、请求日志）。这些都需要 loop 与真实存储，
  和节点数据面同一批交付；本批交付的是它们全部的判定内核与线上格式。

## 5.6.2

### PCDN 资源面 P3（T2+T3）：Redis 索引仓库 + 权威资源目录（v5.6.2）

- **新增公有头** `<uvpp/pcdn/resource/redis_index.h>`：§4 的全部 Redis 侧格式与语义。
  `kBlockKeyPrefix = "uvpp:file-index:v1:"`（19 字节）+ 32 字节原始 digest + `:` + `block_id` 十进制；
  `kFileMetaKeyPrefix = "uvpp:file-meta:v1:"` + 32 字节 digest。值统一 `Tag u16_be | Length u32_be` TLV：
  file meta 10 个 Tag（`0x0001`–`0x000B`）、block 14 个 Tag（`0x0001`–`0x000E`）、replica 12 个 Tag（`0x0101`–`0x010C`），
  未知 Tag 跳过、关键字段重复或缺失一律 `UV_EPROTO`。
  **cluster slot 复刻服务端 hash tag 规则**（CRC16-XMODEM + 首个 `{}` 非空片段）：digest 是二进制，
  可能天然含 `{`/`}`,不实现这条会让极少数文件无限 `MOVED`；参考值 `foo=12182`/`bar=5061`/`hello=866` 钉住实现。
- **错误二分是本模块的核心约定**：值损坏（版本不符、TLV 截断、key/value 不一致）→ 当 miss + `stats().corrupt++`；
  Redis 不可达 → 返回错误，**绝不降级成 miss**（一次抖动被读成「全库无 block」会触发全量重部署）。
  `MOVED`/`ASK` 经出参回传（`RedisIndex::kRedirect = UV_EHOSTUNREACH`），`LOADING`/`BUSY`/`TRYAGAIN`/`CLUSTERDOWN`/`MASTERDOWN` → `UV_EAGAIN`，其余 → `UV_EIO`；
  `ASK` 重放时把 `ASKING` 拼进同一条 pipeline（Redis 要求同连接且在该命令之前）。
- **客户端不在 core**（`PLAN-PCDN` §7.4-9）：本模块只定义 `RedisCommandPort`
  （`Task<Result<std::string>> RoundTrip(std::string_view pipeline)`，进整条 pipeline 字节、出原始应答字节），
  于是全部编解码可在没有 redis-server 的环境里验证；RESP2 客户端本体按 `docs/PLAN-REDIS.md` 单独排期。
- **批量读用逐 key `GET` 而非 `MGET`**：PCDN key 不加 hash tag，`MGET` 跨 slot 必然 `CROSSSLOT`；pipeline 已经拿到 RTT 收益。
  `Run()` 按 slot 稳定分组（`cluster_mode`）、组内按 `max_commands_per_round_trip`（默认 512）分批、按原下标回填应答。
- **TTL 策略**：`confirmed` 用 `stable_ttl`（默认 7 天），中间态/异常态用 `transient_ttl`（默认 10 分钟），
  卡住的条目自己过期，不依赖全库扫描任务。
- **新增公有头** `<uvpp/pcdn/resource/catalog.h>`：§5 五张表的行模型（`CatalogEntry`、`BlockAuthority`、`DeployTaskRow`、
  `VoteRow`、`ReplicaRow`）、`ResourceCatalog`（17 个纯虚协程方法）、`MemoryCatalog`、`PgCommandPort` + `PgCatalog`、
  `PgSchemaSql()`、`PgEncodeBytea`/`PgDecodeBytea`/`PgDecodeDigest`、`RebuildRedisIndex`。
  SQL 侧把并发正确性压在服务端：`ON CONFLICT (file_digest) ... WHERE resource_catalog.total_size = EXCLUDED.total_size`
  拒绝同 `file_id` 变长度；block authority upsert 带
  `WHERE block_index_authority.status <> 2 OR block_index_authority.block_hash = EXCLUDED.block_hash`
  （已确认 hash 在 SQL 层冻死，零行返回 `UV_EEXIST`）；投票 `ON CONFLICT (task_id,node_id) DO NOTHING RETURNING id`（重复投票不覆盖）。
- **测试**：`tests/unit/pcdn/test_redis_index.cc` **31 项** + `tests/unit/pcdn/test_resource_catalog.cc` **13 项**（共 44 项）。
  覆盖：键空间与 slot 参考值、TLV 往返与未知 Tag、截断/超长/版本不符、RESP 应答增量解析与二进制安全、
  TTL 策略、损坏当 miss、按 slot 分组与分批对齐、`MOVED`/`ASK`（含 `ASKING` 前置）、传输失败不当 miss、可重试错误分类、
  删除语义、catalog 幂等接入与长度变更拒绝、分页顺序、五张表的 upsert 冲突、重建流程（含跳过 `block_length` 与布局不符的权威块）。
  全量单测 **1019 项 0 失败**；本模块以 `-fsanitize=address,undefined` 单独编译运行（2 万键往返、4 万 TLV 模糊输入、
  2 千合法往返 + 逐段截断、4 万 RESP 应答、2 万 pipeline 编码、4 万 PG bytea、200 资源重建）无报告；
  `scripts/ci/check_layers.py` 通过（0 new violations）。
- **已知编译器缺陷（GCC 11.4，与本库无关）**：`co_await f(T{a,b})` 里聚合体临时量的析构会被执行两遍
  （十行纯 `<coroutine>` 代码即可复现，GCC 12+/Clang 不复现），ASan 报 double-free。
  库内协程调用一律传具名局部量或平凡可析构的临时（如 `FetchOptions{}`）；测试里统一经 `RegisterNamed()` 落成具名量，
  该约束已写进 `tests/unit/pcdn/test_resource_catalog.cc` 的注释。
- **计划**：`docs/PLAN-PCDN.md` §7.3 标 P3 完成；Redis 客户端（P3 的唯一外部阻塞项）另立 `docs/PLAN-REDIS.md`。

## 5.6.1

### PCDN 资源面 P2（T1）：`file_id` 归一化 + 块/片布局（v5.6.1）

- **新增公有头** `<uvpp/pcdn/resource/file_id.h>`：`file_id_rule_v1` —— `file_id = host + path`，
  `file_digest = SHA256(file_id 的 UTF-8 原始字节)`（32 字节原始二进制，复用 `core/hash.h` 的 `kSha256`）。
  **scheme 不参与身份**（同 host+path 的 http/https 共用同一 digest 与同一套索引，`FileIdentity::scheme`/`host` 只用于下载决策与审计）。
  归一化按文档 12 步实现：scheme 大小写不敏感且丢弃、host 转小写、path 原样（不 decode/re-encode、不合并斜杠、不动末尾斜杠）、
  去 query/fragment、默认端口删除、**非默认端口与 userinfo 直接 `UV_EINVAL`**（不静默）、支持 `[IPv6]:port` 形式。
- **新增公有头** `<uvpp/pcdn/resource/layout.h>`：`kBlockSize = 67108864`、`kPieceSize = 8192`、
  `kPiecesPerBlock = 8192` 单点定义 + `static_assert` 交叉校验；`BlockLayout::{Count,At,PieceCount}`、
  `PieceLayout::{Count,At,BlockOf,IndexInBlock}`。所有 offset 先提升到 `uint64` 再乘法；
  `block_count`/`piece_count` 越过 `UINT32_MAX` 返回 `UV_EOVERFLOW`（**拒绝建索引，不静默截断**）；
  `total_size == 0`、`block_id`/`piece_id` 越界返回 `UV_EINVAL`。`piece_id` 是**文件范围全局编号**，
  块内序号只由 `IndexInBlock` 推导，业务代码不写乘除。
- **测试**：新增 `tests/unit/pcdn/test_resource_layout.cc` **32 项**，按任务书 §17.1/§17.2/§17.3 逐条覆盖：
  URL 15 条（含 rev28 改写的第 14 条「http 与 https 生成相同 digest」、第 15 条「digest 必须等于对 file_id 单独求哈希」）、
  block 布局 8 条（含正好 64 MiB 不长出空块、最后一块不满、块 id 连续覆盖全文件、2^32 块拒绝）、
  piece 布局 9 条（全局 ID 映射、高位 ID 的 64 位偏移、整块 8192 片、末片短长度、块内片首尾相接无空洞、越界与 2^32 片拒绝、批量独立换算）。
  全量单测 **975 项 0 失败**；本模块以 `-fsanitize=address,undefined` 单独编译运行（2 万条随机 URL + 布局边界扫描）无报告；
  `scripts/ci/check_layers.py` 通过（0 new violations）。
- **计划**：`docs/PLAN-PCDN.md` §7.3 标 P2 完成。

## 5.6.0

### PCDN 资源面 P1（T0）：统一信封 + TLV 定长字段编解码（v5.6.0）

- **新增公有头** `<uvpp/pcdn/resource/resource_protocol.h>`：PCDN v1 资源面信封
  `Magic u16(0x5550) | Version u8 | Flags u8 | MessageType u16 | RequestId u64 | Status u16 | PayloadLength u32 | Payload`
  （20 字节定长头）。`MessageType` 覆盖 §3.4 的 12 个取值（含 `0x0030/0x0031` 保留位），`Status` 覆盖 §3.5 的 0～18。
  `DecodeEnvelope` 零拷贝返回 payload 视图；长度必须与剩余字节严格相等（少一字节 = 截断，多一字节 = 错位，都 `UV_EPROTO`）。
  未知 `MessageType` **不报错**（前向兼容），由上层回 `kUnsupported`；版本不符 `UV_ENOTSUP`，同时提供
  `PeekHeader`（对版本宽容、对 magic/flags/长度严格），让服务端能回一条同版本的 `kUnsupported` 而不是静默断连。
- **新增公有头** `<uvpp/pcdn/resource/resource_codec.h>`：`Tag u16_be | Length u32_be | Value` 定长 TLV。
  `TlvWriter`（内部缓冲或复用外部缓冲，sticky error）覆盖 `u8/u16/u32/u64/string/bytes/digest(32B)/record(嵌套)`；
  `TlvReader` 逐字段零分配迭代，`Length` 先验后读（越界 `UV_EPROTO`、单字段超限 `UV_EMSGSIZE`、字段过多 `UV_E2BIG`），
  `RequireFirst(tag)` 为关键字段提供重复检测（第二次即 `UV_EPROTO`）。
- **为什么另起一套 TLV**：资源面要求定长 `Tag u16 / Length u32` 大端（抓包与跨语言实现照文档逐字节对照），
  与 `uvpp::tlv`（tag/len 皆为 varint）和 `uvnp_v2`（proto3 wire，无消息级 `RequestId`/`Status`）都不同；
  三套格式**分域并存，互不复用**，理由写在头文件顶部。编解码内核没有重造：定长读写全部走 `uvpp::util::codec`。
- **测试**：新增 `tests/unit/pcdn/test_resource_protocol.cc` **21 项**（信封逐字节布局、全字段往返、短头/坏 magic/flags/声明长度不匹配/超大 payload、
  版本不符但仍可 `PeekHeader`、未知类型、TLV 全类型往返、未知 Tag 跳过、截断头与截断值、字段超限、字段过多、重复关键 Tag、
  嵌套 record、digest 长度、空串与空 bytes、**合法消息的每一个截断前缀都失败**、**payload 逐字节翻转不越界**）。
  全量单测 **943 项 0 失败**；本模块以 `-fsanitize=address,undefined` 单独编译运行（含截断/翻转/超大长度用例）无报告；
  `scripts/ci/check_layers.py` 通过（0 new violations）。
- **计划**：`docs/PLAN-PCDN.md` §7.3 标 P1 完成；新增 §8 记录任务书内容更新（revision 28）的 7 项变更与影响裁决 ——
  其中 `file_id` 去掉 scheme（同 host+path 的 http/https 合并为同一索引，正确性前提转移到接入层）、
  `DeployBlockRequest` 的 `DeployType`/`SourceNodeList`（P2P 部署，必须本地重算 hash 不采信源节点）、
  `Succeeded` + 细分码双字段口径、删除响应 Tag 后移。已完成的 P1 不受影响。

## 5.5.5

### R / IOP 组 P1 补齐：真实缺陷修复 + 性能与内存治理（v5.5.5）

- **Range 与真实客户端**：`ServeContent()` 之前只要请求带非 `identity` 的 `Accept-Encoding` 就丢弃 `Range`，而所有主流客户端（requests/curl/浏览器/CDN）默认都发 `Accept-Encoding: gzip` —— 结果是真实客户端的每个 Range 请求都退化成 200 全量。现在只有服务端**确实可能改变表示**时才丢 Range：新增 `RequestContext::response_compression_enabled()`，未开压缩时 Range 照常 206（`range_survives_accept_encoding_when_compression_is_off` 锁定）。
- **监听与连接吞吐**：`ListenOptions::backlog` 默认 128 → 1024（`TcpListener::Listen` 的 `int backlog` 同步），修复连接突发时内核 SYN 队列溢出、1 s 重传把接入速率压在 ~200 连接/秒的问题（实测 216/s → 1391/s → 1823/s）；`ListenOptions::tcp_no_delay`（默认 true）+ `Tcp::SetAcceptNoDelay()`，接受的连接一律 `TCP_NODELAY`，消除「响应头/响应体两次写 + Nagle + 对端延迟 ACK」的 40 ms 惩罚。
- **每连接内存**：`StreamReadStart()` 不再预分配 16 KiB 读缓冲，改为首次有数据时由 `OnAlloc` 按需分配。空闲连接（keep-alive、挂起的 WebSocket、10 万空连接场景）不再持有读缓冲：实测每连接 RSS 24.9 KiB → 8.8 KiB，10 万连接外推 862 MiB（门禁 2 GiB）。
- **响应写出**：`Connection::WriteResponse()` 在长度已知且 body 非空时改用一次 `WriteV(head, body)`（新增 `PrepareResponseHead()` 只做组帧不写 socket），响应包从 2 个降为 1 个；同机 2 核 1 KiB Range 响应 keep-alive 从 5.3k 请求/秒提升到 14.5k～15.4k 请求/秒。
- **ETag 成本显式化**：`ContentOptions::etag` 留空时每次请求对整段 body 做一次 FNV（1 MiB 对象 ≈ 1.3 ms/请求）。文档写明热路径应预计算或使用 inode/mtime 形式，审计服务端改为启动时算一次；`ServeContent` 语义未变。
- **计划**：`docs/PLAN-PCDN.md` 新增 §7，把《PCDN v1 资源索引缓存与数据面协议及实现任务书》落成 P1–P6 批次（T0–T11 映射），并裁决与现状的 8 处差异（块身份上移 `BlockKey`、全局 `piece_id`、布局常量单点、`file_digest` 替代 `file_id` 入索引、ticket claim 扩展、资源面 TLV 信封与 uvnp v2 proto wire 分域、`core/hash.h` 复用、`codec` 复用）；纯文档，无代码变更。
- **最终验收交付（阶段 4）**：新增 `docs/HTTP-WS-TLS-AUDIT-FINAL.md`（13 节最终报告：范围/环境/统计/P0 结论/四面可声明范围/明密文差异/Autobahn/互操作/性能/缺陷清单/遗留项/L0-L1 判断/对外口径）与 `docs/audits/http-ws/2026-12-25/matrix.md`（319 行逐条证据）；补齐 `H-38/H-39/H-40` 三项补测（absolute-form 200、`OPTIONS *` 404、CONNECT 405）；结论为 **L1 有条件通过（仅 Linux x86_64）**。
- **审计与验证**：新增 `scripts/audit/http_ws/audit_r_group.py`（`audit_r_p1()` + `audit_iop_p1()`），覆盖 R-03～R-18 与 IOP-02/03/04/07/09/11/13/14，全部挂进 `run_audit.py::main()`；审计服务端新增 `--access-log`（JSON Lines）、`--log-requests`、`/stats`（`ServerStats`），审计客户端新增 `--proxy-user/--proxy-pass`（CONNECT 407 后 Basic 重试）。单测新增 3 条（访问日志与状态计数全覆盖、代理 Basic 认证重试、Range 与 Accept-Encoding），共 **922 项 0 失败**。

## 5.5.4

### TLS/HTTPS 组 P1 补齐：证书轮换、证书链、超时/会话与 HTTPS 治理（v5.5.4）

- **TLS 配置与证书**：`TlsOptions` 新增 `handshake_timeout`（默认 10s，独立于业务读写超时）、`session_timeout_seconds`（默认 7200）；`TlsContext::SetSessionTimeout()`；`UseCertificatePem()` 同时安装证书与私钥并支持完整中间链加载，`AddCertificatePem()` 支持 SNI 精确/通配符多证书；热轮换先校验新证书/私钥，再替换证书、私钥并清理旧 extra chain（修复轮换返回 `-71` 与重复加载失败）。
- **TLS 协议策略**：默认禁用 TLS 1.0/1.1 与压缩，启用 `SSL_OP_NO_RENEGOTIATION`；默认 TLS 1.2 套件收窄为 AEAD（ECDHE GCM/CHACHA20），显式 `cipher_list`/`ciphersuites` 可覆盖；配置会话缓存与 ticket/session 生命周期；握手取消优先返回 `UV_ECANCELED`，内部握手超时返回 `UV_ETIMEDOUT`。
- **连接与 HTTP/HTTPS**：`TlsStream::Create(..., server_name)` 支持每流 SNI 与主机名校验覆盖，修复复用自定义 `TlsContext` 时无 SNI/不校验主机名；服务端结束 TLS 连接前发送 close_notify；`RequestContext::WriteResponseHead`；`CONNECT` 显式 405；`http::Client` 支持 HTTP 代理 CONNECT 与 `ClientTimings`（dns/tcp/tls/ttfb/total）。
- **核心修复**：`StreamReadStart` 在 `uv_read_start` 失败时清理 `read_callback`，修复 TLS 错误请求（如明文发往 TLS 端口）触发服务端 heap-use-after-free；`StreamReadAwaiter` 失败路径放弃等待槽；GCC 11 `co_return co_await` 临时 Task 提前析构规避。
- **审计与验证**：`run_audit.py` 新增 `audit_ts_p1()` 覆盖 T-01～T-20（T-07/T-09 已在前轮）与 S-06～S-20（S-14 已在前轮）共 32 项全部 PASS；审计服务端新增 `--tls-cert2/--tls-key2/--tls-sni/--tls-client-ca/--tls-handshake-timeout-ms/--tls-session-timeout`、`/stream-range`、`/reload-cert`；审计客户端新增 `--ca-file/--tls-cert/--tls-key/--tls-handshake-timeout-ms/--proxy/--timings`。单测新增 2 条（活上下文热轮换与会话超时配置、每流 SNI 覆盖），共 **919 项 0 失败**。

## 5.5.3

### WebSocket 组 P1 补齐：心跳/分片/Origin/连接治理与重定向（v5.5.3）

- **WS Options 扩展**：`send_fragment_bytes`（压缩后按阈值自动分片，RSV1 仅首帧）、`heartbeat_interval` / `heartbeat_timeout` / `on_heartbeat_timeout`（空闲发 Ping、超时回调并 close 1001 后关流）、`allowed_origins`（非空时 Origin 缺失或不在列表 → 握手 403 / `UV_EPERM`）、`max_messages`（超限 close 1008 / `UV_EPERM`）、`max_lifetime`（超时 close 1001 / `UV_ETIMEDOUT`）。
- **WS 协议与并发**：`WriteMessage` 整条消息经 `write_mutex` 串行化（Ping/Pong/Close 控制帧可插入分片之间，W-33）；传输 EOF/错误且未收到 close 帧时 `close_code()` 报告 1006（W-19）；空帧/零掩码帧正常处理（W-29/W-31）；分片消息重装与自动分片往返（W-23）；Pong 在分片中途到达与载荷回显（W-10/W-12）；保留 RSV/opcode 一律 1002（W-17/W-18）；W-27 升级后不再解析 HTTP。
- **WS 重定向**：`HandshakeOptions::follow_redirects=false`、`max_redirects=5`；3xx 默认返回 `UV_EPROTO`，开启后按 `Location` 重拨，非 ws/wss scheme 拒绝，超过上限返回 `UV_ELOOP`（W-36）。内部新增 `src/web/ws_internal.h` 提供 `DialWithInfo`。
- **HTTP 服务端治理**：`ServerOptions::max_new_connections_per_second`（0 关，固定 1s 窗口，超限立即关闭，W-37）；WS 升级分支丢弃握手 body（W-26）。
- **核心修复**：`CancelState::Cancel` 跨线程投递改为捕获 `shared_ptr<CancelState>`，修复 `CancelSource` 在回调执行前析构导致的 double-free（心跳测试暴露）。
- **审计与验证**：`audit_ws_p1()` 新增 26 项（W-10/11/12/17/18/19/20/21/22/23/26/27/28/29/31/32/33/34/35/36/37/38/39/40/41/42）全部 PASS；审计服务端/客户端新增对应参数与 `/ws-multi`；单测新增 5 条（1006、自动分片、Origin 403、max_messages 1008、心跳超时），共 **917 项 0 失败**。

## 5.5.2

### HTTP 组 P1 补齐：连接/超时/头处理与重定向安全（v5.5.2）

- **服务端配置**：`ServerOptions::body_timeout`（默认 30s，独立于 `idle_timeout`，超时回 408 并关闭）、`max_requests_per_connection`（达到上限时最后一响应带 `Connection: close`）、`advertise_keep_alive`（可复用响应下发 `Keep-Alive: timeout=<秒>[, max=<总数>]`）；不支持 `Expect` 令牌时回 417；目标路径单次 percent 解码后拒绝 `..` 段与畸形 `%`/`%00`（400）。
- **消息层**：起始行超过头部预算映射为 `UV_ENAMETOOLONG` → 414（头部超限仍是 431）；chunk size 超过 `Limits::max_chunk_bytes` 返回 `UV_EMSGSIZE` → 413；新增 `http::PercentDecode()`（严格单次解码）、`Headers::GetJoined()`（list 字段逗号合并，Set-Cookie 保持多值）、`http::IsHopByHopHeader()`（RFC 9110 hop-by-hop 清单 + Connection 列名）。
- **HTTP-date**：`ParseHttpDate()` 支持 IMF-fixdate / RFC 850 / asctime 三种历史格式，生成仍只输出 IMF-fixdate。
- **客户端重定向**：`ClientOptions::allow_insecure_redirects`（默认 false：https→http 跳转返回 `UV_EPERM`，需显式允许）；重定向链访问已见 URL 立即返回 `UV_ELOOP`。
- **审计与验证**：`run_audit.py` 新增 `audit_http_p1()` 覆盖 H-24/30/34/44/45/47/49/55/56/58～61/63/64/66/67/68/70 与 X-08/09 共 21 项，全部 PASS；审计服务端支持 `--max-connections/--max-body/--max-chunk/--max-head/--max-requests/--body-timeout-ms/--no-keepalive-header` 与 `/dupe`、`/compressible`、`/go` 路由；审计客户端新增 `--libchecks`、`--allow-insecure-redirects`。单测新增 5 条，共 **912 项 0 失败**。

## 5.5.1

### P0 全覆盖复审：连接复用守卫、WS UTF-8 增量校验与外部互操作实测（v5.5.1）

- **H-20 复用前读干净**：`Connection::keep_alive()` 同时要求 `!body_pending`（响应体未读完时报告不可复用）；`DrainBody` 超限或出错时先 poison（置 `keep_alive=false` 并标记 drain 失败），即使后续读出的字节偶然对齐也不会把失步连接放回池子。
- **WebSocket 文本帧 UTF-8 增量 fail-fast**：`ReadPayload` 改为按到达的字节块增量解锁并喂入 `Utf8Stream` 状态机（RFC 3629，含 E0/ED/F0/F4 第二字节约束），一旦已判定非法立即以 1007 关闭，不再等整帧或整条消息结束；跨分片被切开的合法多字节序列仍被接受；压缩消息解压后整体校验。Autobahn `6.4.1`–`6.4.4` 由 NON-STRICT 转为 OK。
- **审计驱动补齐 P0 最后 6 项**：H-20（客户端 `--partial-reuse` 驱动，未读完 `/large` body 时二次读头报错且 `keep_alive=0`）、S-05（Python `MemoryBIO` 服务端发 `close_notify` 后保持 TCP，uvpp 客户端读完 length-until-close 响应；含不发 alert 的负向对照 S-05ctl）、R-01（`SO_RCVBUF=4096`、1KB/s 慢读 100MB，RSS 增长 < 1MiB）、IOP-01（nginx 1.26.2 实机：静态服务端 + `proxy_pass` 反向代理共 8 项检查）、IOP-06（headless Chromium 146 驱动 HTTP GET/POST/404、HTTPS、WS、WSS）、IOP-08（Autobahn|Testsuite fuzzingclient `1.*`–`7.*` 共 246 例：243 OK、3 INFORMATIONAL（7.1.6/7.13.1/7.13.2 为套件强制非判定项）、0 NON-STRICT / 0 FAILED）；新增 `scripts/audit/http_ws/prepare_autobahn.py`，无 Docker 也能从 Docker Hub 拉取官方 testsuite rootfs。
- **审计结果**：`docs/audits/http-ws/2026-12-25/report.md` 与 `results.json` 第三轮重跑——任务书 54 个 P0 条目全部覆盖且 PASS（结果表 66 行 P0 全 PASS）、P1 16/16 PASS、INFO 133 行 PASS；全量单测 **907 项 0 失败**（新增 HTTP 2 项、WS 2 项）；`check_layers.py` 通过。

## 5.5.0

### HTTP/1.1 合规 P0 整改、Range/条件请求与 HTTPS/WSS 复审（v5.5.0）

- **请求走私与头校验**：请求/响应解析拒绝 `Content-Length` 与 `Transfer-Encoding` 共存，`Transfer-Encoding` 仅接受单个 `chunked`；拒绝 `Transfer-Encoding :` 冒号前空白、前导空白 chunk size、非法 trailer；新增 `http::IsValidHeaders()`，响应头序列化前统一校验，杜绝 CR/LF 头注入。
- **连接语义**：`http::Server` 层校验 Host（HTTP/1.1 恰好一个非空无逗号；HTTP/1.0 至多一个），失败 400 + close；4xx/5xx 与错误响应强制 `Connection: close`；HTTP/1.0 默认短连接与 `Connection: keep-alive` 语义修正；连接收尾 `Drain(0)` 后关闭，错误关闭前排空入站避免 TCP RST 丢弃 HTTPS 响应（修复 HTTPS 431 尾部截断）。
- **消息语义**：1xx/204/304/HEAD 无 body；`Connection::trailers()` 与 `RequestContext::trailers()` 暴露 chunked trailer；`http::Client` 正确跳过 1xx（103→200）；IPv6 字面量 URL 拨号修复；WebSocket 缺 Upgrade/Connection 时返回 400。
- **Response Range/缓存（`http::ServeContent()`，`include/uvpp/web/http_content.h`）**：新增 `MakeETag()`、`FormatHttpDate()`、`ParseHttpDate()`；支持 `ETag`/`If-None-Match` 304、`Last-Modified`/`If-Modified-Since` 304、`If-Range`、单段与多段 `Range` 206（`multipart/byteranges`）、越界 416 + `Content-Range: bytes */len`；压缩协商存在时忽略 Range 返回 200；非 GET/HEAD 返回 405。
- **审计与验证**：`scripts/audit/http_ws/run_audit.py` 增加 H-51 半关闭、W-05 真实 `ws::Client` 掩码抓包、HTTPS/WSS 全量重放（TLS1.3 + 强制 TLS1.2）、S-03/S-14/T-07/T-09 门禁与 H-57 HTTPS 压缩冲突；第二次复审 P0 已执行 **60/60 PASS**、P1 16/16 PASS、TLS INFO 132 行全 PASS（连续三次稳定），S-03/S-14/T-07/T-09 均 PASS；新增 `tests/unit/web/test_http_content.cc`，全量 **903 项 0 失败**；`scripts/ci/check_layers.py` 通过。

## 5.4.0

### IPv4/IPv6 能力探测、NAT 两轴画像与四套接字 STUN Responder（v5.4.0）

- **能力与标签（`p2p/ip_capability.h` / `src/p2p/ip_capability.cc`）**：新增 `ipv6_address_class`
  分类（unspecified/loopback/link_local/ula/nat64/ipv4_mapped/multicast/global/other，文档前缀
  `2001:db8::/32` 与 6to4/Teredo 不误判为公网单播）、`nat_label`
  （unknown/open_internet/full_cone/restricted_cone/port_restricted_cone/symmetric/nat66/udp_blocked）、
  `failure_attribution` 归因码、`DeriveNatLabel` 两轴纯函数、`ProbeLocalIpCapability` 本地四级能力
  探测（socket 创建 / 接口枚举 / UDP 路由可达性，不发送任何包）与 `IsLocalInterfaceAddress`。
- **STUN 扩展**：`stun.h` 补齐 `Binding Indication`、`SOURCE-ADDRESS`/`CHANGED-ADDRESS`/`PADDING`/
  `CACHE-TIMEOUT` 属性常量与 `cache_timeout()`/`SetCacheTimeout()`；`Server`/`ResponderSpec` 增加
  可选 `primary_alternate_port`（A:P2）与 `complete_quad()`；`Responder` 扩展为 4 槽位矩阵
  （A:P1/A2:P1/A2:P2/A:P2），支持 `CHANGE-REQUEST` 的 change-IP/change-port 独立与组合、按接收
  socket 推导 `OTHER-ADDRESS`、`CACHE-TIMEOUT` 下发、同源同事务 5 秒去重回放、每源 IP 令牌桶
  （默认 50 pps / burst 100）与全局限流（默认 20000 pps）；旧三坐标构造保持兼容。
- **主 socket NAT 画像**：`p2p::Socket::DiscoverNatProfile(server, options, token)` 复用当前主 UDP
  端口执行 P0 主探针、mapped==local 早停（只补过滤探针）、RFC 5780 映射 X1/X2/X3、过滤 P3
  change-IP+port 失败后回落 change-port（四套接字）区分 restricted/port-restricted、单探针 400 ms
  与总预算 1500 ms 控制、每探针最多 1 次重试、`RESPONSE-ORIGIN` 与实际源一致性校验、取消传播；
  UDP 完全不通返回 `udp_blocked` 画像值而非错误。选项 `NatProbeOptions` 支持 `early_stop_open`
  与模式 B `alternative_nodes`（仅测映射，filtering 保持 unknown）。
- **边界与后续**：当前计时仍使用 `MonotonicNanos()`（`PLAN-CLOCK` 落地后替换为 `clock::uptime_ns()`）；
  缓存 TTL/网络变更失效、P2P 候选/调度上报对接、独立 STUN 服务端示例、Linux netns 与跨平台真机
  验证仍在 `docs/PLAN-IP-NAT-DISCOVERY.md` 后续项中。
- **测试与构建**：新增 `tests/unit/p2p/test_nat_discovery.cc`（7 项，覆盖 IPv6 分类/两轴标签/
  本地能力、四套接字矩阵与 cache-timeout/去重、主 socket 早停与固定端口、UDP blocked 与预算、
  模式 B、RESPONSE-ORIGIN 不一致归因、服务端每源限流）；全量 **900 项 0 失败**；
  `scripts/ci/check_layers.py` 通过；版本升至 `5.4.0`。

## 5.3.0

### 可定制日志模板、主流字段与多目的地（v5.3.0）

- **字段模型扩展**：`log::Record` 尾部追加 `process_id`/`coroutine_id`、`source`（文件/行号/函数）、
  `logger/service/env/host`、`trace_id`/`span_id`/`parent_span_id`、`request_id`/`node_id`、
  `error_code` 与结构化 `fields`；新增 `SourceLocation`/`ValueKind`/`FieldValue`/`OwnedFieldValue`/
  `SeverityNumber`/`LevelShortName`、`LogContext`/`CurrentContext`/`ContextScope`/`ScopedField`，
  以及 `UVPP_LOG_*`/`UVPP_LOG_AT`/`UVPP_SOURCE_LOCATION` 宏；`Logger::LogAt/LogWithFields...`
  自动注入 trace/span/request 等上下文，保留旧 `Log/Info/Warn...` 与 `SetSink` 行为。
- **trace/span**：`trace::SpanId`（64 位 16 hex、`ToHex/Parse/Generate`）、`SpanContext`、
  `CurrentSpanContext()`、`SpanScope`（自动恢复且同步 `trace::Current()`）、W3C
  `ParseTraceparent`/`FormatTraceparent`（拒绝全零与非法版本/字符）。
- **模板与格式器**：新增 `include/uvpp/observability/log_format.h`：
  `TextFormatter`（预编译命名占位符模板，支持 `{{`/`}}`、对齐/宽度/大小写/截断/默认值/颜色/KV/json
  参数、时间 `rfc3339ms/us/ns`/unix/strftime 风格与 `{error:name}` 错误名）、
  `JsonFormatter`（单行 NDJSON、UTF-8 校验与非法字节替换、敏感字段名脱敏为 `***`、
  `otel_fields` 输出 `severity_text/severity_number/body/caller/attributes`）、
  `Preset`（`kDefault/kConsole/kConsoleDetail/kGlog/kLog4j/kJson/kOtelJson`）与
  `PatternForPreset/IsJsonPreset`、`LoggerConfig`/`Logger::Configure`。
- **多目的地 Sink**：新增 `include/uvpp/observability/log_sinks.h`：`ByteSink`、`ConsoleSink`
  （stdout/stderr/TTY 自动颜色/流重定向/级别与 tag 前缀过滤）、`FileSink`（追加、按大小滚动
  `.1..N`、保留数量、flush）、`AsyncSink`（后台线程 + 有界队列，`kDropOldest/kDropNewest/kBlock`、
  `Flush/Close/stats` 幂等）、`MultiSink`（扇出与错误隔离）、`CallbackSink`、
  `AndroidLogSink`/`AppleLogSink`/`DebugOutputSink`/`SyslogSink`（不支持的平台返回 `UV_ENOTSUP`）。
- **极简配置入口**：`Setup(Preset, Level)`、`SetPattern(...)`、`AddConsole(...)`、
  `AddFile(...)`、`AddCallback(...)`、`ResetDefault()`，一行即可启用主流模板并叠加密目的地；
  默认全局 logger 与既有 `MemorySink`/`MmapSink`/`MarsXlog` 行为不变。
- **安全与边界**：模板/配置非法在构建阶段返回 `UV_EINVAL`；JSON 输出超上限返回 `UV_ENOBUFS`
  而不输出截断坏结构；文本超长按 UTF-8 边界/上限软截断；日志格式与目的地失败只记账不改业务错误码。
- **测试与构建**：新增 `tests/unit/observability/test_log_template.cc`（15 项，覆盖模板编译/对齐/
  截断/JSON 转义/OTel 字段/脱敏/KV/上下文与 trace-span/traceparent/Console/File 滚动/Async
  Flush 与溢出策略/Multi+Callback/Configure/极简 API/平台 Sink 错误码）；全量测试 893 项 0 失败；
  `scripts/ci/check_layers.py` OK；版本升至 `5.3.0`。
- **后续可选项**（未纳入 v5.3.0）：`FileSink` gzip 压缩归档、配置热更新、协程调度器自动传播日志上下文、
  跨平台性能基准与更细的无分配格式器优化；保留 `docs/PLAN-LOG-TEMPLATE.md` 记录。

## 5.2.0

### 统一二进制编解码工具 `uvpp::util::codec`（v5.2.0）

- **公共入口**：新增 `include/uvpp/core/util/codec.h`（已收录进 `<uvpp/core.h>` / `<uvpp/uvpp.h>`；
  公共头不包含 `<uv.h>`，错误码映射在 `src/core/util/codec.cc` 中完成，因此独立包含编译不依赖 libuv 头路径）。
  内部按 `primitive` / `writer` / `reader` / `container` 四层组织于
  `include/uvpp/core/detail/codec/{primitive,primitive_c,writer,reader,container}.h`。
- **原子与字节序**：统一采用“类型/容器名在前，`_be`/`_le` 后缀”命名：多字节标量为
  `u16_be`/`i32_le`/`f64_be` 等（`u16/i16/u32/i32/u64/i64/f32/f64` 各自提供 `_be`/`_le`），
  容器为 `vector_be`/`map_le`/`unordered_map_be` 等；单字节 `u8`/`i8`、`bytes`/`raw_bytes`/`string`
  不区分大小端、不附加 `_be/_le` 后缀；primitive 层对应 `load_u32_be`/`store_u16_le` 等。
  浮点按 IEEE-754 位模式经 `std::bit_cast` 转换；`primitive_c.h` 提供 C 兼容的 load/store 实现，旧
  `include/uvpp/core/detail/endian.h` 收敛为薄包装，vendored `third_party/kcp/ikcp.c` 无需改 C 代码即可共享同一实现。
- **LEB128 varint**：`VarintSize/EncodeVarint/DecodeVarint/AppendVarint`；严格模式默认拒绝
  非规范超长编码（`0x80 0x00` → `UV_EPROTO`）、截断（`UV_EINVAL`）、溢出（`UV_EPROTO`）；
  旧 `uvpp::codec::AppendVarint/VarintSize/DecodeVarint` 改为薄转发并保留历史宽松行为与
  `UV_EINVAL` 错误码。
- **writer/reader**：`writer(std::span<std::uint8_t>)` / `writer::measuring()` / `measure(fn)`；
  sticky error（`ok()/error()/status()`）、目标不足 `UV_ENOBUFS`、字符串/整包超限 `UV_EMSGSIZE`、
  容器数量或嵌套超限 `UV_E2BIG`；失败字段/容器回滚游标并保持粘滞错误。`reader` 每个原语读
  失败不推进游标，字符串/字节块返回输入上的零拷贝视图；支持 `string/bytes/varint/raw_bytes`
  与 `Rewind`；总输入/字符串/容器/嵌套深度硬上限由 `CodecLimits` 控制。
- **容器**：`vector/set/map/unordered_set/unordered_map` 的 `_be`/`_le` 版本统一为
  `varint 元素数 + 逐元素编码`，`map` 按 key/value 依次编码；有序容器同数据编码稳定，无序容器
  只保证往返一致。
- **首批业务迁移**：`src/core/tlv.cc`、`src/core/codec.cc` 的 varint 与 TLV 字节读写委托
  `util::codec`；`src/transport/kcp.cc`、`kcp_v2.cc`、`kcp_migration.cc`、`kcp_stream.cc`、
  `src/p2p/p2p_kcp.cc` 的字节序读写统一改为 codec primitive，线格式逐字节不变。
- **测试与构建**：新增 `tests/unit/core/test_util_codec.cc`（15 项：大小端/非对齐、varint 边界与
  非法编码、混合字段往返、粘滞/回滚、截断、限制、容器往返/嵌套/稳定性、零拷贝视图、reader 总上限等）；
  `src/core/util/codec.cc` 加入 `core` 模块源清单；`include/uvpp/core.h` 重新生成；
  `scripts/ci/check_layers.py` 通过；版本升至 `5.2.0`。

## 5.1.0

### 模块 umbrella header 与 MetadataStore（v5.1.0）

- **模块 umbrella header**：根目录新增十个模块伞头 `include/uvpp/<module>.h`
  （`core.h`、`platform.h`、`transport.h`、`web.h`、`p2p.h`、`signaling.h`、`pcdn.h`、
  `resilience.h`、`observability.h`、`rpc.h`），每个文件聚合该模块全部公共头；业务代码可只
  include 一个模块伞头（如 `#include <uvpp/core.h>`）或更细的 `<uvpp/<module>/<name>.h>`。
  `uvpp/uvpp.h` 改为包含十个模块伞头与 `version.h`，覆盖全部公共头。`scripts/ci/check_layers.py`
  放行根目录模块伞头并继续校验跨模块依赖方向；旧平铺头仍不保留转发。
- **元数据存储抽象 `store::MetadataStore`**（`include/uvpp/core/store.h`）：核心只定义
  后端无关的 KV/命名空间接口（`Get/Put/Delete/List/Batch/Flush`、TTL、单调版本与 CAS、
  只读、值大小上限）和 `OpenStore()` 工厂；不引入数据库头文件，默认构建零数据库依赖。
  三组编译选项：`UVPP_STORE`（总开关，默认 ON）、`UVPP_PLUGIN_STORE_MEMORY`（默认 ON）、
  `UVPP_PLUGIN_STORE_SQLITE`（默认 OFF，默认持久化实现）、`UVPP_PLUGIN_STORE_SQLCIPHER`
  （默认 OFF，与 SQLite 互斥，支持 `UVPP_SQLCIPHER_ROOT`；密钥只经 `StoreOptions` 运行时
  注入，不写日志/元数据）。Memory 实现零依赖；SQLite/SQLCipher 插件共享同一实现，支持
  WAL、事务批量原子提交、CAS、只读与损坏/错误密钥错误映射；未编译或请求不存在的后端
  返回 `UV_ENOTSUP`。新增 `tests/unit/core/test_store.cc` 覆盖 Memory 契约、配额并发、
  SQLite 持久化/只读/损坏与可选 SQLCipher（本机无 SQLCipher 库未实编该分支）。
- **构建修复**：恢复 build-tree 导出别名 `uvpp::uvpp`；`cmake/uvpp-config.cmake.in` 增加
  存储插件依赖占位；版本升至 `5.1.0`。

## 5.0.0

### 破坏性变更：公共头与实现按模块目录重构（v5.0.0）

- **无旧路径兼容**：按用户确认，旧平铺 `include/uvpp/<name>.h` 直接移动到
  `include/uvpp/<module>/<name>.h`，不生成任何转发头；`uvpp/uvpp.h` 与 `uvpp/version.h`
  保留在根目录。仓库内所有 `#include <uvpp/...>`（库、测试、示例、benchmark）与
  `tests/package-consumer` 已同步改为模块路径。旧->新对照见 `docs/LAYOUT-MAP.md`。
- **十个模块**：`core`、`platform`、`transport`、`web`、`p2p`、`signaling`、`pcdn`、
  `resilience`、`observability`、`rpc`；139 个模块头（含 8 个 detail 头）迁入对应目录，`src/` 同步按模块组织
  （`src/<module>/`，内部实现头放 `src/<module>/detail/`；`src/transfer/` 并入
  `src/pcdn/transfer/`），原有 `include/uvpp/transport/` 14 个头保持在目标模块中。
- **测试与示例归位**：测试迁入 `tests/unit/<module>/`、跨模块用例入 `tests/integration/`、
  夹具入 `tests/support/`（CMake 给 `uvpp_tests` 增加 `tests/support` include 路径）；
  54 个示例迁入 `examples/<module>/`；`scripts/build-all.ps1` 移至
  `scripts/build/build-all.ps1`。
- **构建与版本**：库源码清单拆分到 `cmake/modules/<module>.cmake`（十个模块分别维护基础
  源列表与可选特性源列表，`CMakeLists.txt` 聚合为单一 `uvpp` 目标，条件编译分支全部引用
  模块变量）；`CMakeLists.txt` 的库源、测试源、示例路径全部更新为模块目录；新增
  `scripts/ci/check_layers.py` 校验头文件存在、根路径清零与模块依赖方向（记录 42 条
  既有跨层依赖为基线，新增违规即失败）。`tests/package-consumer` 改为
  `find_package(uvpp 5.0 REQUIRED)`；`include/uvpp/version.h` 升至 `5.0.0`（版本字符串继续
  由数字宏自动字符串化）。
- **文档**：新增 `docs/LAYOUT-MAP.md`，更新 `README.md` 安装/目录结构与示例/测试路径链接、
  `docs/DESIGN.md` §17.93、`docs/PLAN-PROJECT-LAYOUT.md`（标记已落地）与 `docs/GO-COOKBOOK.md`
  示例路径。公共符号、`uvpp::` 命名空间、CMake 选项语义与协议线格式不变；本版本为
  源码 include 路径的 BREAKING 变更。

## 4.19.1

### UVPP_VERSION_STRING 由数字宏自动字符串化（v4.19.1）

- `include/uvpp/version.h` 新增内部两级字符串化辅助宏（`UVPP_DETAIL_STRINGIFY`
  / `UVPP_DETAIL_STRINGIFY_IMPL`），把 `UVPP_VERSION_STRING` 改为由
  `UVPP_VERSION_MAJOR/MINOR/PATCH` 拼接生成（`"4" "." "19" "." "1"` 编译期合并为
  `"4.19.1"`）；版本号升级只需改三个数字宏，不再有第四个字符串字面量需要同步。
- 顶层 `CMakeLists.txt` 删除对 `UVPP_VERSION_STRING` 字面量的正则解析与一致性比对，
  仅解析三个数字宏派生 `PROJECT_VERSION`/`PACKAGE_VERSION`；字符串与数字的一致性由
  宏展开本身保证。既有 `tests/test_version.cc` 中 `UVPP_VERSION_STRING` 与数字宏拼接
  结果比对继续覆盖该行为。
- 验证：C11 与 C++23 独立编译程序均断言 `UVPP_VERSION_STRING == "4.19.1"` 且
  `UVPP_VERSION_NUMBER == 41901` 并运行通过；干净目录配置生成
  `PACKAGE_VERSION "4.19.1"`；全量 `build/uvpp_tests` **860 tests, 0 failed**；安装与
  `find_package(uvpp 4.0)` consumer 回归通过（`headers report uvpp 4.19.1, package
  expected 4.19.1` / `OK (libuv 1.53.0)`）。
- 跨平台编译验证：Windows x86_64（Zig）、Linux aarch64（Zig）、macOS arm64（Zig）、
  Android aarch64（NDK）均通过 `src/core/version.cc` 与 `tests/unit/core/test_version.cc` 交叉编译；iOS
  arm64 本机无 Xcode SDK 未实编。
- 同步更新 `README.md`、`docs/DESIGN.md` §17.92、`docs/PLAN-VERSION-HEADER.md` §8；
  版本升至 `4.19.1`。API/ABI 与协议线格式不变。

## 4.19.0

### version.h 成为唯一版本来源：project() 前解析并派生 PROJECT_VERSION（v4.19）

- **单一来源反转**：顶层 `CMakeLists.txt` 在 `project()` 之前读取并解析
  `include/uvpp/version.h` 的 `UVPP_VERSION_MAJOR/MINOR/PATCH/STRING`，以解析出的
  `major.minor.patch` 传入 `project(uvpp VERSION ...)`；`PROJECT_VERSION`、包配置版本
  （`uvpp-config-version.cmake`）、SONAME/安装路径等全部由该头派生，CMake 中不再出现
  硬编码版本号，bump 版本只需修改 `include/uvpp/version.h` 一处。
- **配置期自洽校验**：在 `project()` 前检查四个宏存在且 `UVPP_VERSION_STRING` 与
  `MAJOR.MINOR.PATCH` 拼接结果完全一致，缺失或冲突直接 `FATAL_ERROR`；移除 v4.18 的
  “CMake 为准 + 头文件镜像比对”检查块。
- **测试与验证**：干净目录配置生成 `PACKAGE_VERSION "4.19.0"`；临时只改 `version.h`
  的 patch/string 为 `4.19.7` 后无需改 CMake 即生成 `PACKAGE_VERSION "4.19.7"`（证明头
  驱动版本）；临时只改 `UVPP_VERSION_STRING` 为 `4.19.9` 时配置按预期 `FATAL_ERROR`
  提示内部不一致（随后恢复）。全量 `build/uvpp_tests` **860 tests, 0 failed**；安装到
  `/tmp/uvpp-v419-install` 后 `include/uvpp/version.h` 与源码逐字节一致，`find_package(uvpp 4.0)`
  consumer 输出 `headers report uvpp 4.19.0, package expected 4.19.0` / `OK (libuv 1.53.0)`；
  跨平台编译验证：Windows x86_64（Zig）、Linux aarch64（Zig）、macOS arm64（Zig）、
  Android aarch64（NDK）均通过 `src/core/version.cc` 与 `tests/unit/core/test_version.cc` 交叉编译，C 侧
  `gcc -std=c11` 独立包含 `<uvpp/version.h>` 通过；iOS arm64 本机无 Xcode SDK 未实编。
- 同步更新 `README.md`、`docs/DESIGN.md` §17.91、`docs/PLAN-VERSION-HEADER.md` §7；
  版本升至 `4.19.0`。协议线格式、公开宏/API 与 ABI 不变。

## 4.18.0

### 公共版本号头文件：源码树 include/uvpp/version.h、VersionString 与一致性守卫（v4.18）

- 新增纳入版本控制的公开头 `include/uvpp/version.h`，保留
  `UVPP_VERSION_MAJOR/MINOR/PATCH/STRING/NUMBER` 宏，新增
  `UVPP_VERSION_AT_LEAST(major, minor, patch)` 编译期判断；C 侧只使用纯宏，C++ 侧只在
  `#ifdef __cplusplus` 下包含 `uvpp/export.h` 并声明 `uvpp::VersionString()` /
  `uvpp::LibuvVersionString()`，不引入 libuv 头或其它依赖。
- `src/version.cc` 实现 `VersionString()` 返回 `UVPP_VERSION_STRING`；libuv 最低版本
  `static_assert` 与 `LibuvVersionString()` 保持不变。
- CMake：删除 `cmake/version.h.in`、`configure_file`、`generated` 构建包含路径与单独
  安装生成头的规则，`install(DIRECTORY include/uvpp)` 统一安装源码头；新增配置期一致性
  校验，读取头文件 major/minor/patch/string 并与 `project(VERSION ...)` 逐项比对，不一致
  直接 `FATAL_ERROR` 并指明两处修改位置。
- 测试：新增 `tests/test_version.cc` 2 项（仅包含 `<uvpp/version.h>` 验证宏自洽与
  `UVPP_VERSION_AT_LEAST` 边界；运行时查询与头宏一致、libuv 版本非空）；
  `tests/package-consumer` 增加 `uvpp::VersionString()` 与头宏一致检查。CMake 版本升至
  `4.18.0`。
- 同步修正 `tests/package-consumer/CMakeLists.txt` 的 `find_package(uvpp)` 请求从 `3.29` 到 `4.0`（v4 包使用 `SameMajorVersion` 兼容策略，旧请求会拒绝 4.x）。
- 验证：`build/uvpp_tests` 全量 **860 tests, 0 failed（106 组）**；安装到临时前缀后 `include/uvpp/version.h` 与源码逐字节一致且不再安装旧生成头，`find_package(uvpp 4.0)` consumer 编译运行通过（报告 uvpp 4.18.0 / libuv 1.53.0）；人工把版本头 patch 改为 9 时 CMake 配置按预期失败并提示两处版本不一致；Windows x86_64（Zig）、Linux aarch64（Zig）、macOS arm64（Zig）、Android aarch64（NDK）均通过 `src/core/version.cc` 与 `tests/unit/core/test_version.cc` 交叉编译，C 侧 `gcc -std=c11` 独立包含 `<uvpp/version.h>` 通过；Linux x86_64 本机全量构建与测试通过；iOS arm64 本机无 Xcode SDK 未实编。
  README、`docs/DESIGN.md` §17.90、`docs/PLAN-VERSION-HEADER.md` 同步为已落地。

## 4.17.0

### KCP 只保留 64 位 conv：唯一 29B 内核与全链路 uint64（v4.17）

- **破坏性收敛**：按用户决定「kcp 只保留 64 位 conv 实现和接口」，删除 32 位 conv 与 v1
  24B 头路径，不提供双栈/灰度/回退开关。`KcpOptions::conv`、`KcpConn::conv()`、
  `KcpStream::conv()`、`KcpListener` 会话键、`p2p::Socket` 会话表、`P2pKcpOptions::conv` 与
  `P2pCommit::conv`、`TransportRouterOptions::kcp_conv` 全部为 `uint64_t`。
- **唯一内核**：`third_party/kcp/ikcp.{h,c}` 直接实现 29 字节小端统一头
  （`conv64|ctrl|cmd|frg|wnd|ts|sn|una|len`，ctrl bit5..4 为 keyphase，保留位非 0 返回 `-4`）
  与 `IUINT64 conv`；`mtu` 为完整明文帧上限，MSS=`mtu-29`，密文调用预留 16B tag。编解码经
  `uvpp/detail/endian.h` 显式小端辅助函数，无未对齐访问。删除 `ikcp_v2.*` 副本与
  `KcpV2Conn` 独立类，`KcpConn` 即唯一 64 位数据面。
- **`KcpConn` / `KcpStream` / `KcpListener`**：`KcpConn::Create` 校验 conv/参数并做内核错误映射
  （`-1/-3/-4 -> UV_EPROTO`、`-2 -> UV_EINVAL`）；输出回调把内核 flush 批次按 `29+len` 拆成
  单帧数据报。`KcpStream::Dial` 用 `RandomUInt64` 生成非零 conv64（CSPRNG 失败 fail closed）；
  FIN 改为 12B（conv64+`"uvpp"`，小于最小合法帧 29B）；`KcpListener` 读前 8 字节 conv64 分用；
  修复 `Adopt` 把 conv64 截断为 32 位导致真实 UDP 超时的问题。
- **迁移与认证**：`KcpAuthProvider` 抽到 `include/uvpp/kcp_auth.h`，供 v2 与 `p2p_crypto`
  共用；`KcpMigrationState` 保留 AEAD 密文认证迁移与显式 PlainTag，但外层头升级为 conv64：
  明文 tag 头 12B=`conv64+tag32`，密文信封 16B=`conv64+"UVKE"+ver+flags+rsvd`，AAD 追加
  LE64 conv，`ParseKcpHeader` 从偏移 17 读 `sn`，最小数据报 29B。
- **P2P KCP / FEC / 协商**：`P2pKcpHub` 按 8 字节 conv64 分发；`UFEC` 分片头升级为 28B
  （conv64+`"UFEC"`+ver/flags/rsvd+group/shard/shards/sealed_len），FEC AAD 绑定 LE64 conv；
  `P2pCommit::conv` / `TransportRouterOptions::kcp_conv` / Protobuf commit conv 均为 64 位，
  二进制 envelope 使用 `AppendU64/U64`，varint 不再禁止 `>0xFFFFFFFF`；删除
  `P2pKcpOptions::registry`。`KcpV2Demux` 新增 `FrameInputCallback`（优先于字节回调）。
- **删除旧接口/文件**：`include/uvpp/kcp_conv.h`、`src/kcp_conv.cc`、
  `include/uvpp/kcp_v2_conn.h`、`src/kcp_v2_conn.cc`、`third_party/kcp/ikcp_v2.{h,c}`、
  `tests/test_kcp_conv.cc`、`tests/test_kcp_dial.cc`、`examples/kcp_conv_migration.cc`；
  移除 `KcpConvNegotiator`、`KcpSessionRegistry`、`KcpConvOptions`、`DialNegotiated`、
  `AttachConvNegotiator`/`AttachKcpConvNegotiator`/`AttachConvRegistry`、
  `ConfigureKcpMigration`；协商统一走 `KcpV2Negotiator`/`KcpV2ConvSpace`。
- **测试**：新增 `tests/test_kcp_v2_conn.cc` 5 项（29B 单帧 + 64 位 conv、真实 UDP 回环保持
  conv64、丢包重传、AEAD demux 篡改不触内核、认证源迁移保持 conv）；KCP 相关匹配项共
  **60 tests, 0 failed**；`build/uvpp_tests` 全量 **858 tests, 0 failed（105 组）**。
- **平台构建**：Linux x86_64（GCC 11.4）全量库 + 全部 examples + `uvpp_tests` 构建与 858 项全绿；Windows x86_64（Zig 0.15.2 `x86_64-windows-gnu`）、Linux aarch64（Zig `aarch64-linux-gnu`）、macOS arm64（Zig `aarch64-macos`）、Android aarch64（NDK `aarch64-linux-android30`）通过 `ikcp.c` 与 `kcp.cc`/`kcp_stream.cc`/`kcp_migration.cc`/`kcp_v2.cc`/`p2p_kcp.cc`/`p2p_negotiate.cc`/`p2p_wire.cc` 交叉编译（最小 KCP 构型 `UVPP_HAS_CRYPTO=0`/`UVPP_HAS_TLS=0`）；iOS arm64 本机无 Xcode SDK 未实编（既有 CI `ios-aarch64` 矩阵覆盖）。CMake 版本升至 `4.17.0`，更新 `UVPP_KCP_CONV_MIGRATION`
  选项描述；`UVPP_KCP_CONV_MIGRATION=OFF` 可裁剪 v2/迁移及依赖它的 P2P KCP 集成，剩余 KCP
  传输仍为 conv64，无 32 位回退分支。README、`docs/DESIGN.md` §17.89、
  `docs/DESIGN_KCP_V2.md` §7–8、`docs/PLAN-CONV64.md` 与旧迁移计划标注同步为唯一 64 位实现。

## 4.16.0

### KCP v2（CONV64 v1.0）协议核心：64 位 conv / 29B 统一头 / 协商与认证迁移（v4.16）

- 新增 `include/uvpp/kcp_v2.h`、`src/kcp_v2.cc`（`UVPP_HAS_KCP_CONV_MIGRATION` 开启时编译，
  默认 ON），按 `docs/PLAN-CONV64.md` v1.0 实现 v2 协议核心，与 v1 通过独立 socket/端口
  灰度共存（不读包头猜版本，不混跑）：
  - **29 字节统一数据头**：`conv64(8) | ctrl(1, bit5..4 keyphase) | cmd | frg | wnd | ts |
    sn | una | len`，小端；明文 = 29B 头 + 载荷；密文 = 29B 头 + AEAD 载荷 + 16B tag，
    `len` 不含 tag；AAD 固定为 `29B 线头 || 规范 src endpoint || dst endpoint`；保留 ctrl 位
    非 0 按 malformed 拒绝；删除 4 字节 session tag。
  - **conv64 分配器**：`KcpV2HalfAllocator` / `KcpV2ConvSpace`，每节点 high/low 两套
    32 位半位分配器，`seed` 来自 `RandomBytes`（libuv `uv_random`）一次，分配自增并查全局
    活跃集合，命中碰撞继续自增并计 `dup_on_alloc`，`used >= 2^32` 触发 reseed，CSPRNG 失败
    fail closed（不降级 time/rand/PID）；支持测试注入种子/容量边界；release 幂等。
  - **控制帧与协商**：`UVK2` 固定头控制帧，PING 0xC1 / PONG 0xC2 / CONFIRM 0xC3 /
    PATH_CHALLENGE 0xC4 / PATH_RESPONSE 0xC5；`KcpV2Negotiator` 实现 `(conv_hi,nonce)`
    10s 幂等映射、单源 PING 5s 限速、全局 4096 有界队列、半开 10s 超时释放 low 半位、
    失败静默丢弃不回复；`MarkEstablished` 移交已建立会话。
  - **路径验证与认证优先 demux**：`KcpV2PathValidator` 实现每会话 ≤4 候选、每路径 5s
    至多一次挑战/1s 超时/3 次重试/30s 老化、未验证路径发送 ≤3×已收字节防放大；
    `KcpV2Demux` 严格按“长度 → 控制/数据分类 → conv 查表 → 密文 AEAD 验证 → 路径观察 →
    输入回调”顺序处理，认证失败不触碰路径/序列/RTT/KCP 状态；明文默认拒绝新地址迁移，仅
    `plain_auto_migrate` 显式开启后接受；支持 PATH_CHALLENGE 回显 PATH_RESPONSE 与按源
    认证失败计数；聚合共享分配器/协商器指标到 `KcpV2Stats`。
- 测试：新增 `tests/test_kcp_v2.cc` 12 项（头布局/保留位、明文/密文帧/AAD/tag/密钥相、
  控制帧畸形、分配器 fail closed/自增/碰撞/reseed 边界/8 线程 120 万活跃无重复、high/low
  独立集合、PING 幂等与限速/队列上限/半开超时、路径验证限速/超时/伪造/放大/淘汰/老化、
  demux 认证先于状态/路径切换/新路径挑战、明文迁移策略、未知 conv/控制帧分类）。
  CMake 版本升至 `4.16.0`。默认构型全量 `build/uvpp_tests` **865 tests, 0 failed**；
  ASan/UBSan 下的 `kcp_v2` 12 项通过；Windows x86_64 / Linux aarch64 / Android aarch64 /
  macOS arm64 的 `src/kcp_v2.cc` 与 `tests/test_kcp_v2.cc` 交叉编译通过（iOS 需 Xcode SDK/CI）。
  新增 `docs/DESIGN_KCP_V2.md`（帧图/时序/状态/计数器/边界），`docs/PLAN-CONV64.md` 与
  README 标记 v4.16 首波范围：v2 协议核心落库，vendored ikcp 29B 内核替换与 KcpStream/
  KcpListener/P2P v2 端口接线留待后续波次。

## 4.15.0

### Go 协程基础设施波次 G3：调度公平性约定 / 观测指标 / Cookbook（v4.15）

- 调度公平性：继续采用非抢占协作式调度，`SchedYield()`（`runtime.Gosched` 语义）显式让出后会在
  已经排队的任务之后恢复（新增 FIFO 公平性用例）；`Loop::Options::long_task_warn_threshold`（默认 0 关闭）
  开启长任务告警：所有运行时恢复入口统一走 `detail::ResumeCoroutine()` 测量单个 resume/task 切片，
  `Loop::Drain/DrainAll` 对每个投递任务同样计时；切片超过阈值累加 `Metrics::long_task_warnings`，
  `Metrics::max_task_duration_ns` 记录历史最长切片。明确与 Go 的差异：uvpp 不引入抢占线程，长 CPU
  计算必须显式 `co_await SchedYield()` 或投递到阻塞池。
- 观测：`Loop::Metrics` 新增 `tasks_spawned`/`tasks_completed`（Spawn/Go/GoOn 根任务）、`parks`
  （Op + Channel/WaitGroup/Event/Mutex/RWMutex/Semaphore/Ticker 等 Go 原语 + Select 的协作等待唤醒次数）、
  `cancels`（该 loop 上 `CancelState` 取消事件数）、`wait_p50_ns`/`wait_p95_ns`/`wait_p99_ns`
  （64 桶 2x log2 直方图上界）、`max_wait_ns`、`long_task_warnings` 与 `max_task_duration_ns`。
  `detail::Op` 新增 `Arm()`/`Complete()` 统一记录挂起时间（覆盖流/Sleep/Yield 等全部 Op 路径）；
  `CoroWaiter`/`SelectState` 记录 Go 原语等待；`CancelState::Cancel` 成功后向目标 loop 计取消。
  `LoopPool::TotalMetrics` 汇总累计计数与最大切片/等待；分位仍按 worker 调用 `Metrics()` 读取。
- 惯用法层：新增 `docs/GO-COOKBOOK.md` 与 5 个可编译可运行单文件示例：
  `examples/go_context.cc`、`examples/go_channel.cc`、`examples/go_select.cc`、
  `examples/go_errgroup.cc`、`examples/go_ticker.cc`，并纳入 CMake `_uvpp_examples`。
- 测试：新增 `tests/test_go_g3.cc` 4 项（SchedYield FIFO 公平；长任务告警、任务/park/取消计数与
  等待分位；Context timeout + SelectCancel、Ticker Stop EOF、Channel 关闭广播与 ErrGroup 兄弟取消；
  带挂起 Channel/Select 的 loop 拆除无泄漏）；CMake 版本升至 `4.15.0`。默认构型完整运行
  `build/uvpp_tests` **853 tests, 0 failed**；`docs/PLAN-GO-COROUTINE-PARITY.md` 波次 G3 标记完成，
  `docs/DESIGN.md` 新增 §17.87，README 更新观测与 Cookbook 入口。Windows x86_64 / Linux aarch64 /
  Android aarch64 / macOS arm64 的 v4.15 测试对象交叉编译通过（iOS arm64 需 Xcode SDK/CI）。

## 4.14.0

### Go 协程基础设施波次 G2：RWMutex / 定时器 / 组合器 / GoOn / ErrGroup 增强（v4.14）

- 同步原语：`include/uvpp/go.h` 新增 `RWMutex`（读共享、写独占、FIFO 等待队列，新读者排在等待写者之后防写饥饿；
  `TryRLock()/TryLock()/RLock()/RUnlock()/Lock()/Unlock()`，`readers()/writer_locked()/waiters()` 观测；
  `Lock/RLock` 接受 `CancelToken`，取消从等待队列移除且不占锁）。`Once` 与广播仍由既有 `AsyncOnce`、`Event` 承担。
- 定时器：`Ticker` 新增 `Reset(period)` 与 `period()`，`Stop()` 停表并关闭 channel（缓冲 tick 先交付，之后 `Tick()`
  返回 `UV_EOF`）；新增 `After(delay, token)`（协程可取消一次性等待）与 `AfterFunc(loop, delay, fn)` /
  `AfterFuncTimer`（`Stop()/active()/fired()`，句柄析构取消未触发回调，回调触发时自释放 state 打破环）。
  `Ticker::Reset/Stop` 与 `AfterFuncTimer::Stop` 在 loop 线程调用，`active()/fired()` 可跨线程读。
- 流组合器：`Stream::Read()` 改为非虚包装（先消费 `ReadExactly/ReadAtMost/ReadUntil` 留在 `pending_` 的字节，再调用受保护纯虚 `ReadChunk()`；所有传输实现改名为 `ReadChunk`），保证分帧/限长读取后的剩余字节可被普通 `Read()` 继续读取；新增 `Stream::ReadAtMost(max_bytes, token)`（超出的字节留在 `pending_`，`max_bytes==0` 立即返回空串）；
  新增 `include/uvpp/combinators.h`（由 `uvpp.h` 引入）：`Copy(src, dst, token) -> Result<CopyResult{bytes}>`、
  `CopyN(src, dst, n, token)`（不足 n 返回 `UV_EOF`，多余字节不消费）、`Singleflight<T>`（同 key 并发共享一次调用，
  完成前从表中移除再广播）、`FanIn(loop, inputs, out, token)`、`FanOut(input, outputs, token)`、
  `Pipeline<In,Out>(input, output, fn, token)`（映射函数返回 `Out` 或 `Result<Out>`）。限速拷贝未单独建 API，
  可用 `Semaphore`/`CancelToken`/上层调度控制节奏。
- 跨线程入口：`include/uvpp/task.h` 新增 `GoOn(Loop*, fn)`：把同步可调用对象投递到目标 loop 线程执行并返回
  `JoinHandle`（可 `Join`/`Cancel`），避免调用方手写 `Post` + 结果回传。
- `ErrGroup` 增强：新增 `ErrGroupOptions{limit, aggregate_errors}`、`ErrGroup(loop, options)`、`SetLimit(limit)`、
  `limit()`、`errors()`；`ErrGroupGate` 异步计数门按 FIFO 发槽，限流任务排队期间被组取消时不记为失败；
  首错取消兄弟的语义不变，`aggregate_errors=true` 时记录每个非取消失败（组结果仍是首个错误）。组内失败 /
  取消观察与旧 `ErrGroup(loop)` 兼容。
- 测试：新增 `tests/test_go_g2.cc` 6 项（RWMutex FIFO 公平/防写饥饿/取消出队；After 定时与 Deadline 超时、
  AfterFunc Stop/fired、Ticker Reset/Stop；Copy/CopyN 与 ReadAtMost 剩余字节；Singleflight/FanIn/FanOut/Pipeline；
  GoOn 线程归属与 Join；ErrGroup limit 并发上限与聚合错误）；CMake 版本升至 `4.14.0` 并注册测试。默认构型
  `build/uvpp_tests` **849 tests, 0 failed**；`docs/PLAN-GO-COROUTINE-PARITY.md` 波次 G2 标记完成（限速拷贝除外），
  `docs/DESIGN.md` 新增 §17.86，README 更新 Go 对照表。

## 4.13.0

### Go 协程基础设施波次 G1：Select / Context / Channel Range·Len·Cap（v4.13）

- 新增 `include/uvpp/select.h`：Go 风格 `Select(cases...)` 多路等待，支持
  `SelectRecv<T>` / `SelectSend<T>` / `SelectSleep` / `SelectCancel` / `SelectHandle` /
  `SelectDefault`，返回 `Result<std::size_t>`（命中 case 索引）。所有非 default case 以随机顺序
  尝试，最多只执行一次 channel 操作；未命中 case 清理注册与计时器，被取消时不留残留接收者，
  后续值仍留在 channel 缓冲中。另提供显式 token 重载 `Select(token, cases...)`，超时按 token
  原因返回 `UV_ETIMEDOUT`/`UV_ECANCELED`。
- 新增 `include/uvpp/context.h`：值类型 `Context`，在 `CancelToken` 派生链上提供
  `Background()` / `WithCancel(loop)` / `WithTimeout(loop, ms)` / `WithDeadline(...)` /
  `WithValue(key, value)` / `Value<T>(key)`，以及 `cancelled()` / `Done()` / `cause()` /
  `reason()` / `IsTimeout()` / `IsCanceled()`。值链不可变，类型以函数局部静态地址标识（不依赖
  RTTI、`std::any`），`WithTimeout` 用现有 libuv `Timer` 驱动 `UV_ETIMEDOUT`。
- `Channel<T>`（`include/uvpp/go.h`）新增 `Len()`/`Cap()`、`Range(fn, token)` 以及选择器内部用的
  `SelectRecvOp`/`SelectSendOp`；`Range` 读到关闭（`UV_EOF`）视为正常结束，回调支持 `void`、
  `Result<...>`、`Task<...>` 三种形态；默认在 loop 线程调用。
- 启动辅助（`include/uvpp/task.h`）：新增 `Go(loop, task)`（fire-and-forget，等价
  `UVPP_GO`）、`Detach(JoinHandle)` 与 `Join(JoinHandle)`（与 `co_await handle` 同义），
  明确 Go 启动的三种写法；`Spawn` 仍返回可 join/可取消的 `JoinHandle`。
- 测试：新增 `tests/test_go_parity.cc` 9 项（`Channel` `Range/Len/Cap` 同步与异步、`Select`
  接收原子性与失败分支保留值、发送/睡眠竞速、default 与关闭 channel、外层 token 取消与显式
  deadline、`SelectHandle`、随机公平、Context 值链/父子取消/超时/原因与 `Go`/`Detach`/`Join`）；
  CMake 版本升至 `4.13.0` 并注册新测试。默认 OFF 构型 `build/uvpp_tests` **843 tests, 0 failed**；
  Windows x86_64 / Linux aarch64 / Android aarch64 / macOS arm64 的 v4.13 测试对象（含伞头）
  交叉编译通过；iOS arm64 需 Xcode SDK/CI。`docs/PLAN-GO-COROUTINE-PARITY.md` 波次 G1 标记完成，
  G2/G3 保留后续计划；`docs/DESIGN.md` 新增 §17.85，README 更新 Go 对照表与 select 章节。

## 4.12.0

### 可选 DTLS 1.2 数据报安全会话（UVPP_DTLS，v4.12）

- 新增 `include/uvpp/dtls.h` + `src/dtls.cc`：基于已有可选 OpenSSL 3 实现的 socket-free DTLS 1.2
  会话 `DtlsContext` / `DtlsSession`，不新增第三方依赖。默认 OFF，需同时开启 `UVPP_TLS=ON` 与
  `UVPP_DTLS=ON`（只开 DTLS 时 configure 直接 `FATAL_ERROR`）；关闭时公共头仅保留前置声明，默认
  构型无新增编译与链接负担。`UVPP_HAS_DTLS` 为 PUBLIC 编译宏，`kDtlsEnabled` 供业务 `if constexpr`
  裁剪。会话层只做数据报加解密与握手重传，不持有 socket，可挂在 `UdpMainSocket` / 私有 UDP
  数据面之上，与 DTLS-SRTP 式外置路由解耦。
- 自定义 OpenSSL datagram BIO：内存入站/出站队列，`BioRead` 每次交付一个完整 datagram，
  `BioWrite` 入队并同步 `pending_output()`；`BIO_CTRL_DGRAM_QUERY_MTU` / `SET_MTU` /
  `GET_FALLBACK_MTU` / `FLUSH` 支持 MTU 预算；未实现的 peer/connected 控制返回 0，不伪报成功。
- 握手：`Handshake(CancelToken)` 协程驱动 `SSL_do_handshake`，用 `DTLSv1_get_timeout` 挂 libuv
  `Timer`，到期回调 `DTLSv1_handle_timeout` 触发 OpenSSL 重传并唤醒；`FeedDatagram` 投递入站
  数据报并唤醒；`handshake_timeout_ms` 封顶，失败映射 `UV_ETIMEDOUT` / `UV_EACCES` / `UV_EPROTO`。
  未完成握手前 `ReadDatagram` / `WriteDatagram` 一律 `UV_EPROTO`（fail closed）。
- 认证：PSK（`DtlsPsk{identity,key}`，客户端/服务端回调，默认 `PSK-AES128-GCM-SHA256:
  PSK-AES256-GCM-SHA384`）与证书模式（PEM 证书链、私钥、多信任根、系统信任库；客户端
  `verify_peer` 必须提供 `server_name`，同时做 SNI 与 `X509_VERIFY_PARAM_set1_host` 主机名校验；
  服务端 `require_client_certificate` 强制客户端证书）；支持 ALPN 按服务端偏好选择。
- 数据面：`ReadDatagram` 返回单个应用数据报，`WriteDatagram` 预留 64B DTLS record overhead，
  超 MTU 预算前置返回 `UV_EMSGSIZE`；`FeedDatagram` 拒绝空包、>16384B 与入站队列满
  （`UV_EMSGSIZE` / `UV_ENOBUFS`），关闭后 `UV_EOF`；`Close()` best-effort 发 close_notify 并
  幂等；篡改/重放由 DTLS 记录层 AEAD + 序列号拒绝，不向应用交付重复数据。
- 统计：`DtlsStats` 记录 datagrams in/out、app in/out、retransmits、decrypt_errors、
  dropped_oversize、dropped_queue_full、timer_events、close_notifies、handshake。
- 边界：参数校验 `max_datagram_bytes` 256..16384、`handshake_timeout_ms` 1..600000、
  `max_inbound_queue` 1..1024、PSK identity/key 同空或同非空且 key ≤256、PSK 与证书配置冲突拒绝；
  不做 DTLS 1.3、0-RTT、连接迁移（仍由 KCP/QUIC 路径各自负责）、不做 socket 绑定与 NLA 回调。
- 测试：`tests/test_dtls.cc` 5 项覆盖参数校验与边界、PSK 握手/双向数据报 echo/ALPN/close_notify、
  证书校验与主机名失配、篡改/重放/超长/队列上限与超 MTU 写拒绝、握手超时与握手前读写 fail closed；
  仅在 `UVPP_TLS AND UVPP_DTLS` 时注册。
- 验证：默认 OFF 构型 834/834 全绿；`UVPP_TLS=ON -DUVPP_DTLS=ON` 全库构建通过、5 项 DTLS
  测试全绿（手工链接默认库 + 测试目标）；`UVPP_DTLS=ON` 且 `UVPP_TLS=OFF` 配置被明确拒绝；
  v4.12 新对象与测试对象在 Windows x86_64、Linux aarch64、Android aarch64、macOS arm64 交叉编译
  通过（iOS 需 Xcode SDK/CI）。

## 4.11.0

### 多 UDP socket 可选扩展（UVPP_P2P_MULTI_SOCKET，v4.11）

- 新增 `include/uvpp/p2p_socket_group.h` + `src/p2p_socket_group.cc`：`P2pSocketGroup` 在单个 `Loop`
  上管理一个 `kControl` 主 socket（STUN/TURN、binder/probe/negotiate、信令）与零个或多个
  `kData` / `kAux` 独立 socket，用于高隔离、多网卡队列场景；默认仍走单 `UdpMainSocket`，新能力
  由 `UVPP_P2P_MULTI_SOCKET`（默认 OFF）显式开启，关闭时公共头不暴露该类且零新增编译开销。
- 生命周期与路由：`Create`（空配置自动创建 `control`）、`AddSocket`/`RemoveSocket`（运行时增删
  data/aux，控制 socket 不可移除）、`Find`/`SocketFor`/`Control`、`SetSink`/`SetStunSink`/
  `SetSignalingSink`、`SendRaw`/`SendPrivate`/`SendPacket` 按名字路由，`stats()` 聚合全部 socket
  计数并返回逐 socket 快照；`Close()` 幂等关闭全部 socket。
- 边界 fail closed：显式配置必须恰好一个 `kControl`；重名 `UV_EEXIST`、追加控制 socket 或非法
  配置 `UV_EINVAL`、超过 `max_sockets`（默认 8，硬上限 64）`UV_ENOSPC`、组内重复本地端点
  （同地址+端口）`UV_EADDRINUSE`、移除控制 socket `UV_EBUSY`、未知名字 `UV_ENOENT`、关闭后修改
  `UV_EBUSY`。端口选择回调只在 socket 通过冲突校验后触发。
- 数据面复用：可将 `SocketFor(kData)` 直接交给 `P2pKcpHub::Create` 或 QUIC 后端，控制面与数据面
  拥有独立端口与统计；事件观测沿用每个 socket 自己的 `P2pEventCallback`，group 级
  `observer` 仅作为未设置时的兜底。
- 新增 `tests/test_p2p_v411.cc` 4 项（默认/显式配置校验、增删与端点冲突/回调、sink 隔离与统计、
  编译期标识），仅在 `UVPP_P2P_MULTI_SOCKET=ON` 且 `UVPP_P2P_UDP=ON` 时注册；CMake 选项新增
  `UVPP_P2P_MULTI_SOCKET` 与 `UVPP_HAS_P2P_MULTI_SOCKET`，版本升至 `4.11.0`。
- 验证：默认 OFF 构型 834/834 全绿；默认特性全开 + `UVPP_P2P_MULTI_SOCKET=ON` 全库构建通过、
  `test_p2p_v411` 4/4 通过；v4.11 新对象/测试对象在 Windows x86_64、Linux aarch64、Android aarch64、
  macOS arm64 交叉编译通过（iOS 需 Xcode SDK）。

## 4.10.0

### 信令 Protobuf 通道收口、集成示例、统一可观测性与全矩阵收口（v4.10）

- 信令流式通道：`include/uvpp/p2p_signaling_wire.h` / `src/p2p_signaling_wire.cc` 新增
  `P2pSignalingChannel`（`Create/Send/SendError/SendKeepalive/Receive/RunKeepalive/SetKeepalive/SetObserver/Close`）。
  每包仍是 20B UVNP v2 公共头 + `SignalingEnvelope` Protobuf，**整包** ≤4096B，超长逻辑消息自动分片、
  对端按 `(session_id,message_id)` 有界重组；`Mutex` 串行化并发写，`Receive` 严格校验 magic/version/类型/
  flags/session/body_len（头字段按线上小端读取），遇到 `kKeepalive` Ping 自动回 Pong 并跳过、Pong 喂
  `SignalingKeepalive::OnPong`；`SendError` 发 `kError` 回执。单逻辑消息上限 1MiB（字段不再卡 2048B），
  `src/p2p_wire.cc` 的信令包 body 上限收紧为 `4096-20=4076B`，与整包 4KB 契约一致。
- 错误回执/保活载荷：`P2pSignalingErrorPayload` 固定 12B 头（`"UVSE"` + version + reason u16 BE +
  error_code i32 BE + reserved=0）+ ≤512B detail；`P2pSignalingKeepalivePayload` 固定 16B（`"UVKA"` +
  version + kind Ping/Pong + seq u16 BE + nonce u64 BE）。magic/version/保留位/长度/kind 全部 fail closed。
- 统一 P2P 可观测性：新增 `include/uvpp/p2p_metrics.h`（`P2pObservedEventType` 19 类事件、
  `P2pUdpDropReason`、`P2pObservedEvent`、`P2pEventCallback`、`EmitP2pEvent`）与
  `include/uvpp/p2p_scenario_metrics.h` + `src/p2p_scenario_metrics.cc`（`MakeP2pScenarioMetricsCallback`
  按固定 `ConnectionTag` 折叠，无 IP/peer_id 高基数标签）。`P2pNegotiationMachine`、`P2pModeCoordinator`、
  `P2pKcpDataTransport`/`P2pQuicDataTransport`、`UdpMainSocket`、`PathProbe`、`P2pSignalingChannel` 均接受
  可选 `observer`：覆盖 STUN 结果、binder 收发、打洞结果、Probe/PMTU/超时、协商阶段与选型模式、
  模式切换请求/接受/拒绝/回滚、迁移结果、socket 端口轮换与 UDP 丢弃原因。
- `transport::ScenarioMetrics` 扩展 `ScenarioTagSnapshot`：`stun_*`、`binder_tx/rx`、`punch_*`、
  `path_probe_*`、`negotiate_selected_modes[5]`、`mode_switch_*`、`migrate_*`、`socket_port_rotated`、
  `last_rotated_port`、`udp_drops[9]`、`negotiation_phases[9]` 及 `AverageStunMs/AveragePunchMs/
  AveragePathProbeRttMs`；新增 `RecordP2p*` 直接记录 API，并在 `OnCounter/OnHistogram` 中映射
  `p2p.*` 固定名称；模式回滚只计入 rollback（不再同时计入 rejected）。
- 示例与部署场景：新增 `examples/p2p_negotiate.cc`（信令 QUIC/TCP 竞速胜者缓存 + 通道分片/错误回执/保活 →
  本地 STUN 绑定 → 单 UDP 主 socket Binder/Probe + PathSet → 能力交集/确定性选型/协商状态机 transcript →
  三模式滞回与协调切换 → `ScenarioMetrics` 汇总），`deploy_scenarios` 增加打洞/协商观测路径与输出。
- 测试与构建：新增 `tests/test_p2p_v410.cc` 5 项（错误/保活载荷 fail-closed、通道分片+Ping/Pong+错误回执、
  `ScenarioMetrics` 桥接字段、2000 次畸形报文 fuzz 预算、2000 次协商/取消/超时/端口轮换泄漏预算）；
  CMake 版本升至 `4.10.0` 并注册 `src/p2p_scenario_metrics.cc` 与 `p2p_negotiate` 示例；
  `uvpp.h` 聚合新公开头。修复信令通道头字段大端误读、错误回执预留字节导致 detail 截首字节、以及字段
  2048B 上限与分片消息预算冲突。
- 平台支持对齐 [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md)：主线支持
  Windows x86_64（Win10 20H2+/Win11）、Linux x86_64 / aarch64（Kernel ≥ 5.4）、Android aarch64
  （Android 11 / API 30）、macOS arm64（11+）、iOS arm64（14+）；新增
  `cmake/toolchains/linux-aarch64.cmake`、`--preset linux-aarch64` 与 CI `linux-aarch64` 交叉任务；
  Android 工具链默认 `android-30` 并修复 `try_compile` 丢失 `ANDROID_NDK` 的配置问题；CMake 增加
  平台基线校验（iOS/macOS/Android 低于基线直接报错，Linux 内核/Windows 版本低于基线显式告警）。

## 4.9.0

### P2P 数据面统一抽象、三模式自适应切换与 QUIC 单 socket 适配器（v4.09）

- 新增 `include/uvpp/p2p_transport.h` + `src/p2p_transport.cc`（`UVPP_P2P_NEGOTIATION`）：
  `P2pDataTransport` 统一数据面接口（`mode/security/peer_endpoint/stream/WriteQueueSize/stats/SetLinkMetrics/Migrate/Abort`）；
  `P2pKcpDataTransport` 包装 `P2pKcpHub::Open/Wrap`，严格映射 AEAD→KCP 密文、FEC→KCP 密文+FEC、
  显式 PlainTag 仅允许 `payload_auth=false` 且开启 `kcp_plain_auto_migrate`；错误安全模式返回
  `UV_EACCES`、参数矛盾/明文自动迁移未开启返回 `UV_EINVAL`；迁移统计聚合 `migration_stats`/`fec_stats`。
- QUIC 数据面采用**回调式后端** `P2pQuicBackend`（`Attach/Connect/FeedDatagram/Migrate/Rollback/stats/link_metrics/Close`）：
  `P2pQuicDataTransport::Create(loop, UdpMainSocket, options, backend)` 在共享主 UDP socket 上安装
  `TYPE_QUIC_PAYLOAD` sink，收包先校验 20B UVNP 头/版本/类型/session_id 再剥离 body 喂给后端；
  后端发送回调自动封装为 v2 `TYPE_QUIC_PAYLOAD` 经 `SendPrivate` 发出，默认所有 QUIC/KCP/STUN 共用同一
  NAT 映射。仅允许 `kTransportNative`（TLS 1.3）与 `kAead`，明文/PlainTag 一律 `UV_EACCES`；
  自动生成/校验 8B CID、8B SCID、16B stateless reset token；`Connect()` 要求后端 `tls13_verified`
  否则 `UV_EPROTO` 并 detach；`Migrate()` 失败调用后端 `Rollback()` 并计入 rollbacks，保留旧路径；
  `UVPP_P2P_QUIC_DEDICATED_SOCKET` 选项默认 OFF（msquic 无外部 socket 注入，专用端口只能显式 opt-in，
  默认不静默双端口）。
- 链路质量与自适应状态机：`P2pLinkMetrics` / `ClassifyP2pLinkQuality` 四档（优质 loss<3% 且 jitter<30ms、
  中等 3%≤loss<8% 或 30≤jitter<80ms、弱网 loss≥8% 或 jitter≥80ms、恶劣 loss≥20%）；默认 QUIC 密文起步
  （初始 loss≥20% 且交集支持 FEC 可直接起步 KCP+FEC）；QUIC 弱网切 KCP 密文、恶劣切 KCP+FEC（无 FEC
  则 KCP）；KCP 只在持续 10s 优质后回 QUIC；KCP+FEC 需 loss 连续 10s <12% 先退到 KCP，再重新满足
  10s 优质才回 QUIC；任意切换最小驻留 5s；目标不在 `common_modes` 交集内绝不静默选择，记录
  `kCapabilitySkipped`。`P2pAdaptiveModeController` 为纯函数式状态机（调用方提供单调毫秒时间）。
- `mode_switch` 协调：`P2pModeSwitchMessage` 固定 22B 二进制载荷（magic `UVMS`/version/kind/target/
  accepted/reason/error_code/epoch，未知版本、非法 kind/target/flags、零 epoch、长度不符全部 fail closed），
  通过信令通道 `P2pSignalingKind::kModeSwitch(8)` / `kModeSwitchAck(9)` 的 payload 承载（`SignalingMessage`
  proto 字段号不变，kind 范围扩至 1..9，`docs/PROTOBUF.md` 与 `docs/uvnp_v2.proto` 已同步）。
  `P2pModeCoordinator` 仅 offerer 可发起，校验能力交集/最小驻留/单 pending，answerer 验证 epoch
  防重放、幂等接受重复请求、忙/过期/不支持返回带错误码的拒绝 ACK；offerer 收到拒绝 ACK 清空 pending
  返回错误，`ConfirmActive()` 提交或 `Rollback()` 恢复上一模式并计数。
- 打洞前可选公网 TCP/TLS 快速路径：`TryP2pDirectTcp` 要求显式 `prefer_direct_public_tcp=true`、
  候选 `kDirectPublic`、能力交集含 `kP2pModeBitTcpDirect` 且安全模式为 `kTransportNative`/`kAead`；
  默认 `kDisabled`、不满足条件 `kNotEligible`、拨号/TLS 任何失败返回 `kFailed` + 错误码，调用方
  进入正常 UVNP 打洞流程（TCP 不是打洞后的回落模式）；提供可注入 `P2pTcpDialFn`、真实
  `DialP2pTlsTcp(dialer, tls, peer)` 辅助与 `P2pTcpDirectTransport` 包装（`kTcpDirect`，不支持迁移）。
- CMake 版本升至 `4.9.0`，新增 `UVPP_P2P_QUIC_DEDICATED_SOCKET`（默认 OFF）与
  `UVPP_HAS_P2P_QUIC_DEDICATED_SOCKET`；新增 `tests/test_p2p_transport.cc` 9 项测试，覆盖阈值/滞回/
  能力交集、载荷 fail-closed、协调器 ACK/确认/回滚/拒绝、KCP 适配器、QUIC 单 socket 收发与迁移回滚、
  单 UDP socket 同时分派 QUIC/KCP、TCP 直连回退路径与 FEC 切换回滚。

## 4.8.0

### 密钥调度、Protobuf 信令分片与 KCP 数据面统一接入（v4.08）

- 新增 `include/uvpp/p2p_crypto.h` + `src/p2p_crypto.cc`（`UVPP_P2P_CRYPTO`，默认 ON，需要
  `UVPP_TLS` 或 `UVPP_FILTER_CRYPTO` 提供 OpenSSL Crypto）：`GenerateP2pX25519KeyPair` /
  `DeriveP2pX25519SharedSecret`（EVP X25519，拒绝错误长度与全零低阶点）、SHA-256 / HMAC-SHA256 /
  HKDF-SHA256、`EncodeUvnpTranscriptV2`（Offer/Answer/Candidate/Select/Commit 规范 transcript）、
  `DeriveP2pKeySchedule`（`transcript_hash/confirm_key/confirm_tag/path_key/cookie_key/
  migrate_key/initiator_to_responder/responder_to_initiator`，支持可选 PSK 与 session_id 绑定）、
  `VerifyP2pConfirmTag` 常量时间校验、`MakeP2pPathProbeAuth`（`k_path` HMAC 截断 16B）；新增
  `P2pAeadAuthProvider : KcpAuthProvider`：`Create(k_migrate)` 后 `DeriveKey(session_token)` 走
  HKDF-SHA256，空 token 拒绝；`Seal` 输出 `nonce(12)||ciphertext||tag(16)`，`Open` 校验 AAD
  与 tag，篡改/截断 fail closed 返回 `UV_EACCES`。
- 新增 `include/uvpp/p2p_signaling_wire.h` + `src/p2p_signaling_wire.cc`（`UVPP_P2P_PROTOBUF_WIRE`）：
  `P2pSignalingKind` 覆盖 identity/token/candidate/schedule/resource_index/error/keepalive 七类；
  `Encode/DecodeP2pSignalingMessage` 使用内置 proto3 wire（`SignalingMessage`，字段号冻结在
  `docs/uvnp_v2.proto`），`extra_tlvs` 走规范 TLV blob 且 critical 未知字段 fail closed；
  `EncodeP2pSignalingFragment` / `FragmentP2pSignalingMessage` 通过 `SignalingEnvelope{message_id,
  fragment_index, fragment_count, chunk}` 自动分片，保证每个 UVNP v2 信令整包 ≤4096B；
  `P2pSignalingReassembler` 按 `(session_id,message_id)` 有界重组（默认单消息 ≤1MiB、最多 256 片、
  最多 64 个 pending，按序投递、乱序允许、重复片元拒绝、端点字段与 critical 字段 fail closed）。
- 新增 `include/uvpp/p2p_kcp.h` + `src/p2p_kcp.cc`（`UVPP_P2P_KCP`，默认 ON，依赖
  `UVPP_P2P_UDP`/`UVPP_KCP`/`UVPP_KCP_CONV_MIGRATION`）：`P2pKcpHub::Create(loop, UdpMainSocket)`
  安装 `TYPE_KCP_PAYLOAD` sink，收包先校验 20B UVNP 头再取 body 按 conv 分派；`Open` 用 UVNP
  commit 的 conv/peer_id/session_tag/token 建流（conv=0 随机分配、重复 conv `UV_EADDRINUSE`），
  可选 `P2pKcpOptions::registry` 通过 `KcpSessionRegistry::ActivateNegotiated` 原子激活并校验
  high/low 组件不冲突，流析构时释放；底层复用 `KcpStream::AdoptDatagramTransport` 外部数据报
  发送回调，经主 socket 统一 `EncodeUvnpPacket(kKcpPayload)` 发出；接入 `ConfigureMigration`，
  支持 KCP AEAD 密文、明文 Tag（需显式开启）与旧 raw 报文兼容，连接迁移沿用认证信封 + 序列号
  窗口 + 限流。
- KCP 内置可选 FEC（`UVPP_KCP_FEC` 默认 ON，运行时由 `P2pKcpFecOptions.enabled` opt-in）：因
  vendored ikcp 无原生 FEC 接口，在 KCP 密文数据面层内置 XOR-FEC（`UFEC` 24B 头 + 每分片独立
  AES-256-GCM 认证，AAD 绑定 conv/group/shard 参数；数据分片 `u16 len||payload||padding`，
  校验分片 `shard_size||XOR`），仅支持 `parity_shards=1`、`data_shards` 2..8、`max_shard_bytes`
  64..1400；解码器先认证再进入 FEC 状态，支持乱序与丢 1 分片恢复，已投递 group 去重、最多 64
  pending、跨端点分片不合并；Hub 发送侧按 data_shards 或 10ms flush 定时成组，组内仅 1 个数据报
  时直接发 raw KCP body；FEC 需要迁移密文认证 provider + 非空 token，否则 `UV_EACCES`；编译关闭
  时 `Open`/`EncodeP2pKcpFecGroup` 返回 `UV_ENOTSUP`。分层上 FEC 只属于 KCP，不作为 UDP 全局
  过滤器，也不默认叠加到 QUIC。
- 扩展 `KcpStream`：新增 `KcpDatagramSendFn` 与 `KcpStream::AdoptDatagramTransport(loop, local,
  peer, options, conv, send)`，可把 KCP 会话挂到外部数据报通道（不发 `connect`/UDP socket），
  `SendDatagram` 优先走回调，FIN/linger/关闭路径同步适配；`KcpSessionRegistry::ActivateNegotiated`
  支持 UVNP 等带外协商 conv 的激活与组件冲突检测。
- CMake 版本升至 `4.8.0`：新增 `UVPP_P2P_CRYPTO`、`UVPP_P2P_KCP` 选项及 `UVPP_HAS_P2P_CRYPTO`/
  `UVPP_HAS_P2P_KCP` 宏；`UVPP_KCP_FEC` 编译默认改为 ON、无需单独插件，宏 `UVPP_HAS_KCP_FEC`
  按实际可用性为 1/0；`uvpp.h` 伞头接入三个新头；测试注册 `test_p2p_crypto.cc`（2 项）、
  `test_p2p_signaling_wire.cc`（3 项）、`test_p2p_kcp.cc`（5 项），FEC 关闭与无 OpenSSL 构型
  下自动裁剪/验证拒绝路径。
- 文档：更新 `README.md`、`docs/DESIGN.md` §17.80、`docs/PLAN-P2P-UNIFIED-NEGOTIATION.md`
  （v4.08 标记落地，下一步 v4.09）、`docs/PROTOBUF.md` §6 与 `docs/uvnp_v2.proto`
  （`SignalingEnvelope`/`SignalingMessage` 冻结字段）。
- 验证：默认构型 820 tests / 0 failed；插件全开构型 835 tests / 0 failed；
  `UVPP_P2P_NEGOTIATION=OFF` 765 tests / 0 failed；`UVPP_KCP_FEC=OFF` 820 tests / 0 failed；
  无 TLS/OpenSSL 构型 739 tests / 0 failed；新增/修改源码与测试共 21 个对象在 Windows x64
  （Zig）、macOS arm64（Zig）、Android arm64（NDK）目标对象编译通过。

## 4.7.0

### 单 UDP 主套接字、UVNP v2 线格式与 PathSet/PMTU 探测（v4.07）

- 新增 `include/uvpp/p2p_wire.h` + `src/p2p_wire.cc`（`UVPP_P2P_NEGOTIATION`；v2 编码受
  `UVPP_P2P_PROTOBUF_WIRE` 控制，默认 ON）：20B `"UVNP"` 公共头 `ParseUvnpHeader` 按 `version`
  分派 v1 TLV 与 v2；v2 `UvnpMsgType` 定义 Binder/Probe/P2P Negotiate/KCP/QUIC 与信令区间
  `0x20..0x3F`，flags 7 位已知掩码；Binder 固定 24B body（整包 24..64B）；Probe 固定 40B
  body + 可变 padding + 可选 16B `k_path` MAC（整包 ≤1200B，payload 上限 1124B 超限 `UV_E2BIG`）；
  内置最小 proto3 wire（`ProtoWriter`/`ProtoReader`，varint/fixed32/64/length-delimited/未知
  字段跳过，拒绝 group 与字段 0，所有长度/嵌套/varint 硬上限）编码 `NegotiateEnvelope`
  oneof（Offer/Answer/CandidateSignal/Select/Commit/Abort，整包 ≤1200B），不引入 libprotobuf；
  新增双版本入口 `EncodeUvnpNegotiationPacket`/`DecodeUvnpNegotiationPacket`/
  `PeekUvnpNegotiationType`，v4.06 的 `EncodeP2p*`/`DecodeP2pMessage` 保持 v1 语义；Negotiate
  与信令必须带 `kUvnpFlagProtobuf`，Binder/Probe 禁止该标志；Answer flags 写字段 10、TLV blob
  写字段 11（其余 flags=11/TLV=12/Offer TLV=13 version=14），Capability 追加字段 8/9
  transport/security 保证无损往返；critical TLV 编解码两端 `UV_ENOTSUP`。
- 新增 `include/uvpp/p2p_udp.h` + `src/p2p_udp.cc`（`UVPP_P2P_UDP`，默认 ON）：
  `UdpMainSocket::Create` 单 UDP socket 绑定首选端口（`bind_address` 可配 `0.0.0.0`/`::`、
  不 `connect`、`recvfrom/sendto`），首选端口 `EADDRINUSE` 时按 `fallback_port_start/count`
  轮换（端口范围 1024..65535 回绕）并通过 `on_port_selected` 上报最终端口；发送侧
  `SendRaw` 原样发 STUN/TURN、`SendPrivate/SendPacket` 加 20B UVNP 头；收包严格顺序：状态计数 →
  `<4B` 丢弃 → 全局令牌桶 → 每源令牌桶（FNV 端点哈希，`max_tracked_sources` 淘汰最旧）→
  STUN magic `0x2112A442` 原样交 `StunSink` → `<20B`/非 UVNP magic 计数 → 头解析 → v2 按
  Binder 24..64/body24、Probe ≤1200/body≥40、Negotiate ≤1200+protobuf、信令 body≤4096+protobuf
  校验并分发到对应 sink（v1 协商交 `SignalingSink`）；`UdpMainSocketStats` 覆盖 datagrams/
  stun/binder/probe/negotiate/kcp/quic/signaling/too_short/unknown_magic/unknown_type/malformed/
  unsupported/rate_limited/per_source_limited/dropped_no_sink/recv_errors/send_failures/
  port_rotations；无 sink 计 `dropped_no_sink`。
- 新增 `include/uvpp/p2p_path.h` + `src/p2p_path.cc`：`MakeP2pPathId=(local<<16)|remote`、
  `PathProbeAuth{sign,verify}` 注入 `k_path` MAC（Create 时缺任一回调 fail closed `UV_EINVAL`）；
  `PathProbe::Create/Probe/ProbePair/ProbePmtu/SendBinder/OnBinder/OnProbe` 协程化探测：每 pair
  `retry_interval=200ms × max_attempts=3`，整体 `check_timeout=3s` 并发（`max_pairs=64`）后
  `WhenAll`；waiter 按 txid/challenge 匹配 Pong，Pong 回显请求 payload（`Pong ≤ Ping + 64B`
  防放大），错误/缺失 MAC 包直接丢弃；PMTU steps `{1200,1024,512}` 为整包总字节数、固定开销
  76B，丢包逐级回落；`PathSet` Ranking：非中继优先 → direct_public 优先 → RTT 低 → 丢包低
  （`loss_rate=(attempts - (reachable?1:0))/attempts`，即失败尝试占比）→ priority 高 → path_id 小，失败 pair 按
  `pair_cooldown=30s` 冷却并从 `Best/Ranked` 排除；`RecordProbe` 对仅含指标的局部结果保留
  `UpsertCandidate` 注册的 relay/direct/priority 元数据，完整 CandidatePair 结果才覆盖。
- CMake 版本升至 `4.7.0`，新增 `UVPP_P2P_UDP`、`UVPP_P2P_PROTOBUF_WIRE` 选项与
  `UVPP_HAS_P2P_UDP`/`UVPP_HAS_P2P_PROTOBUF_WIRE` 宏，`uvpp.h` 伞头接入三个新头，测试注册
  `test_p2p_wire.cc`（5 项）/`test_p2p_udp.cc`（3 项）/`test_p2p_path.cc`（4 项）。
- 文档：新增 `docs/PROTOBUF.md` + `docs/uvnp_v2.proto` 冻结线格式契约；更新 `README.md`、
  `docs/DESIGN.md` §17.79、`docs/PLAN-P2P-UNIFIED-NEGOTIATION.md`（v4.07 标记落地，下一步 v4.08）。
- 验证：默认构型 810 tests / 0 failed；插件全开构型 820 tests / 0 failed；
  `UVPP_P2P_NEGOTIATION=OFF` 裁剪构型 780 tests / 0 failed；`UVPP_P2P_UDP=OFF`（仅保留 wire）
  与 `UVPP_P2P_PROTOBUF_WIRE=OFF`（仅保留 UDP/Path + v1 解码）两种独立开关组合的源文件/测试
  对象编译通过；测试注册随 `UVPP_P2P_PROTOBUF_WIRE`/`UVPP_P2P_UDP` 条件裁剪；新增源码与测试在
  Windows x64（Zig）、macOS arm64（Zig）、Android arm64（NDK）目标对象编译通过。

## 4.6.0

### 统一 P2P 协商消息层、能力交集、确定性选型与信令竞速（v4.06）

- 新增 `include/uvpp/p2p_negotiate.h` + `src/p2p_negotiate.cc`（`UVPP_P2P_NEGOTIATION`，默认 ON）：
  UVNP 固定 20 字节信封（`"UVNP"` + version + type + flags + session_id + body_len）与 TLV 扩展、
  Offer/Answer/Candidate/Select/Commit/Abort 编解码与规范 transcript；未知版本/flags/critical TLV
  返回 `UV_ENOTSUP`，截断/越界/类型错 `UV_EINVAL`，超限 `UV_E2BIG`，未知可选 TLV 透传；
  能力交集（固定 8 项，不信任对端自报 modes）、整数权重评分与 tie-break 确定性选型
  （T0 公网 TCP/TLS 直连 → QUIC → KCP → KCP+FEC；明文模式返回 `UV_EACCES`）、协商状态机
  （重复/乱序/nonce 校验、deadline 超时、Cancel/Abort、transcript 哈希）。
- 新增 `include/uvpp/signaling_transport.h` + `src/signaling_transport.cc`：信令通道
  QUIC 密文 / TCP/TLS 密文并发 Happy Eyeballs 竞速（粘性缓存类型错峰 `happy_eyeballs_delay`），
  先完成安全握手者留用、败者立即取消并关闭 stream；安全失败（`UV_EPROTO`/`UV_EACCES`）立即
  终止不换传输绕过；全部失败按指数退避 + jitter 重试（`max_race_rounds` 可限）；胜出类型按
  `(server_id, endpoint, server_name, alpn)` TTL 缓存 10min 作为下次粘性首选；`SignalingKeepalive`
  计量 QUIC idle/TCP 应用层 ping/pong 与超时；默认适配器受 `UVPP_P2P_QUIC` / `UVPP_P2P_TCP`
  编译开关控制，关闭返回 `UV_ENOTSUP`，强制 `allow_plaintext=false`。
- 内部竞速候选改为命名自由协程 `RunCandidate(...)`、测试入口改为命名自由协程函数，避免
  带捕获临时 lambda 协程挂起后闭包销毁导致捕获指针悬空；更新 CMake 开关
  （`UVPP_P2P_NEGOTIATION`/`UVPP_P2P_QUIC`/`UVPP_P2P_TCP`/`UVPP_KCP_FEC`/`UVPP_P2P_RELAY`）、
  `include/uvpp/uvpp.h` 伞头与测试注册。
- 新增测试：`tests/test_p2p_negotiate.cc` 9 个用例（编解码/规范排序、未知字段/版本、越界与上限、
  能力交集/伪造 modes、初始模式优先级/TCP/FEC、确定性选型/tie-break、Validate 拒绝伪造明文、
  状态机 happy path/重复/transcript、乱序/nonce/abort/timeout/cancel）；
  `tests/test_signaling_transport.cc` 9 个用例（缓存 TTL/key 隔离/参数校验、QUIC 竞速胜出与
  败者取消/缓存粘性、TLS 胜出缓存、安全失败不回落、退避重试成功、全失败/轮次限制/取消、
  caller cancel+close、keepalive 计量/超时/取消、默认适配器编译开关）。
- 更新 `docs/PLAN-P2P-UNIFIED-NEGOTIATION.md`：加入最新「PCDN-P2P 单 UDP 主套接字 + 统一公共头 +
  Protobuf 载荷（内置最小 wire，无 libprotobuf）+ STUN/TURN 原生透传 + 严格收包顺序/前置限流 +
  回调分层 + Binder 24–64B / Probe ≤1200B / P2P negotiate ≤1200B / 信令 ≤4KB + 端口轮换上报 +
  FEC 仅 KCP 内置」完整方案，并重排 v4.07–v4.10 交付项、API/开关与风险表；v1 TLV 保留兼容，
  v2 Protobuf 经 version/flags 分派。
- 验证：默认构型 798 tests / 0 failed；插件全开构型 808 tests / 0 failed；`UVPP_P2P_NEGOTIATION=OFF`
  裁剪构型（其余开关同默认）780 tests / 0 failed；新增源码与测试在 Windows x64（Zig）/macOS arm64（Zig）/Android arm64（NDK）
  目标对象编译通过。

## 4.5.0

### KCP 自动协商建连入口、示例与收口（v4.05）

- `KcpStream` 新增协程入口 `DialNegotiated(loop, remote, KcpNegotiatedDialOptions, token)`：
  在同一个 UDP socket 上自动完成 UVKC Ping/Pong（200ms 重试、由 `handshake_timeout` 总限时，
  `CancelToken`/`Deadline` 可取消），使用协商得到的 conv/tag 建立会话，并在返回前安装
  `KcpAuthProvider` 密文认证或显式 `payload_auth=false` 的明文 Tag 策略；缺 provider、空
  token、认证失败、拒绝/冲突一律 fail closed，不回退明文。新增 `KcpNegotiatedDialOptions`
  （peer_id、session_token、negotiator、config、migration、provider、socket_options、
  retry_interval、max_attempts）。
- `KcpConvNegotiator` 新增 `CancelInitiator(a)`：拨号超时/取消/发送失败时清除 pending 并释放
  registry 分量，避免悬空握手；`KcpStream::AttachConvRegistry` 把会话生命周期与 conv 绑定，
  会话关闭或 loop 拆除时幂等 `ReleaseConv`，不再泄漏 active conv。
- `p2p::Socket` 新增协程入口 `DialKcpNegotiated(peer, KcpNegotiatedDialOptions, token)`：
  复用单端口已挂载的 `KcpConvNegotiator`，Pong 在 `Dispatch` 内按 `a` 分发到等待协程；
  支持复用 `ConfigureKcpMigration` 的 provider/配置，协商成功后自动装配被动/主动会话的迁移
  状态与 conv 清理；被动接纳失败路径补齐 `Abort()` 与 registry 绑定。
- 新增 `examples/kcp_conv_migration.cc`：演示信令 token → 协商建连 → 密文回显 → 明文 Tag
  显式开启路径与迁移/拒绝统计。
- 新增 `tests/test_kcp_dial.cc` 4 个用例：`KcpStream::DialNegotiated` 密文端到端（身份/conv/
  tag/回显/关闭后 registry 归零）、无 provider 的显式 PlainTag 路径、缺 provider/预取消/
  无服务端超时/认证 token 拒绝（pending 归零）、`p2p::Socket::DialKcpNegotiated` 单端口
  协商端到端与 conv 释放。
- 更新统一 P2P 规划：信令通道改为 QUIC 密文/TCP 密文并发 Happy Eyeballs 竞速（胜者留用、
  败者取消、成功类型缓存、指数退避、原生/应用层保活，不加入 WSS/KCP 回落）；P2P 打洞后
  默认 QUIC 密文，支持 `QUIC 密文 / KCP 密文 / KCP 密文+FEC` 三模式与丢包/抖动+10s 滞回的
  自适应切换，并明确 FEC 使用 KCP 内置可选功能。
- 验证：默认构型 780 tests / 0 failed；插件全开构型 790 tests / 0 failed；
  `UVPP_KCP_CONV_MIGRATION=OFF` 构型构建通过且不编译迁移源文件；`kcp_dial.cc` 跨平台对象
  编译通过（Windows x64/macOS arm64/Android arm64）。
- 文档：更新 `README.md`、`docs/DESIGN.md`（§17.77）、`docs/PLAN-KCP-CONV-MIGRATION.md`
  （v4.05 标记落地）、`docs/PLAN-P2P-UNIFIED-NEGOTIATION.md`（竞速/三模式/FEC 内置更正）。

## 4.4.0

### KCP 密文认证迁移与明文 Tag 可选迁移（v4.04）

- 新增 `include/uvpp/kcp_migration.h` + `src/kcp_migration.cc`（`UVPP_KCP && UVPP_KCP_CONV_MIGRATION`，
  默认 ON，PUBLIC 宏 `UVPP_HAS_KCP_CONV_MIGRATION=1`）：`KcpMigrationState` 统一处理会话内出站编码与入站
  解码/认证/迁移；密文信封为 `conv(4) + "UVKE"(4) + version(1) + flags(1) + reserved(2)` 后接
  `KcpAuthProvider::Seal` 生成的密文，AAD 绑定版本、flags、conv 与可选 `peer_id`，密文载荷不携带
  `session_tag`；无 provider/key 或 `session_token` 为空时 fail closed，不退回明文。
- 新增 `KcpAuthProvider` 抽象（`DeriveKey`/`Seal`/`Open`）：密钥派生与会话级 AEAD/HMAC 由业务注入，
  uvpp 核心不引入 TLS/OpenSSL 依赖；认证、版本/flags/长度/conv 校验任一失败都丢弃并计数。
- 新增明文 Tag 可选迁移路径：`KcpMigrationOptions::kcp_plain_auto_migrate` 默认 `false`（公网必须关闭）；
  开启后线路格式为 `conv(4) + session_tag(4) + ikcp datagram`，外层 conv 保持 `KcpListener`/`p2p::Socket`
  既有分用逻辑不变；Tag 不匹配计 `migrate_invalid_tag`，明文开关关闭时来自新地址的 raw 包计
  `migrate_refused_plain` 并丢弃，主地址 raw 包保留兼容。
- 迁移规则：先用 `KcpSequenceWindow`（窗口 64..65536 clamp，支持 uint32 序列号回绕）校验新地址包必须为
  `kFresh`，再按 `migrate_min_interval`（默认 2000ms，时钟倒退也拒绝）限流，通过后更新 `primary_remote`
  与 `migrate_last_time`，后续发送、重传与 ACK 全部改走新地址；主地址重传的重复序号只 `Observe` 不拒绝；
  重放、窗口外、过频迁移分别计数且不改变主地址。
- `KcpSessionRegistry` 的会话记录新增 `session_token`（`Activate` 第 4 参数默认空），`KcpStream` 新增
  `ConfigureMigration`/`primary_remote`/`peer_id`/`session_tag`/`migration_stats`；`KcpListener` 与
  `p2p::Socket` 分别新增 `ConfigureMigration`/`ConfigureKcpMigration`，要求先挂载协商器，新会话从
  registry 取 peer_id/token/tag 自动装配，装配失败不接纳会话。
- `transport::ScenarioMetrics` 新增 `kcp_migrate_secure`/`kcp_migrate_tag`/`kcp_migrate_refused_plain`/
  `kcp_migrate_invalid_tag` 快照字段与按 tag/transport 记录方法，并注册 `uvpp.kcp.migrate_*` 导出指标。
- 新增 `tests/test_kcp_migration.cc` 9 个用例：序列窗口（含回绕）、密文信封往返/AAD 绑定/篡改/fail closed、
  密文迁移的认证/重放/限流/窗口边界、明文 Tag（含 Tag 0 合法与关闭拒绝）、流与监听器配置与身份填充、
  真实 UDP 源端口变化后密文/明文迁移把 ACK 与发送重定向到新地址、明文关闭保持主地址、按 tag 的指标记账。
- 原生依赖无新增；新增能力可被 `-DUVPP_KCP_CONV_MIGRATION=OFF` 完整裁剪（宏为 0，不编译
  `src/kcp_conv.cc` 与 `src/kcp_migration.cc`）。
- 验证：默认构型 776 tests / 0 failed；插件全开构型 786 tests / 0 failed；`UVPP_KCP_CONV_MIGRATION=OFF`
  构型构建通过且不编译迁移源文件；`kcp_migration.cc` 在 Windows x64（Zig）、macOS arm64（Zig）、
  Android arm64（NDK）目标对象编译通过。
- 文档：更新 `README.md`、`docs/DESIGN.md`（§17.76）、`docs/PLAN-KCP-CONV-MIGRATION.md`（v4.04 标记落地）；
  新增 `docs/PLAN-P2P-UNIFIED-NEGOTIATION.md`（统一 P2P 打洞建连与 QUIC/KCP 明文密文协商选型计划）。

## 4.3.0

### KCP conv 协商、会话 Tag 与节点分配表（v4.03）

- 新增 `include/uvpp/kcp_conv.h` + `src/kcp_conv.cc`（`UVPP_KCP && UVPP_KCP_CONV_MIGRATION`，默认 ON，
  PUBLIC 宏 `UVPP_HAS_KCP_CONV_MIGRATION=1`）：`KcpSessionRegistry` 维护 active/pending conv、活跃高/低 16 位集合、
  `next_a`/`next_b` 游标与 65536 上限（耗尽返回 `UV_EADDRINUSE`），提供 `AllocateInitiator`/`ReleaseInitiator`/
  `ConfirmInitiator`/`OfferResponder`/`Activate`/`ReleaseConv`/`ReleaseAll`/`SweepExpired` 与统计快照；
  `ConfirmInitiator`/`OfferResponder` 对既有活跃 conv 按 `peer_id` 分流为 `kReconnectSamePeer`/`kConflictPeer`/`kPending`。
- 新增 UVKC Ping/Pong 控制报文：`KcpControlMessage`（type/accept/a/b/4 字节 `session_tag`/8 字节 challenge/
  `peer_id`/`session_token`/`signature`）、`IsKcpControl`、`EncodeKcpControl`/`DecodeKcpControl`；
  固定 24 字节头 + 三个 LE16 长度前缀字段，单字段 ≤4096、整包 ≤16384，坏版本/标志/类型/截断/尾随一律 `UV_EPROTO`。
- 新增 `KcpControlAuthenticator` 抽象（`Sign`/`Verify`，为空表示旧无签名路径）与 `KcpConvNegotiator::Create(registry, options)`：
  `BeginInitiator` 分配 `a`、CSPRNG 生成 tag/challenge、编码并可选签名 Ping；`HandleControl` 处理 Ping（分配/复用 `b`、
  `Activate`、回 PONG ACCEPT/拒绝）与 Pong（校验 challenge/a/tag/peer_id、`ConfirmInitiator`+`Activate` 或拒绝释放）；
  `SweepExpired` 回收超时 pending。
- `KcpListener` 新增 `AttachConvNegotiator`/`conv_registry()`，`p2p::Socket` 新增 `AttachKcpConvNegotiator`：
  收包时优先识别并分派控制报文并回发应答；协商模式只接纳 registry 中 active 的 conv，会话过期/关闭时释放 conv；
  未挂载 negotiator 时旧 raw KCP 行为保持不变。
- 新增 `tests/test_kcp_conv.cc` 8 个用例：控制报文往返与畸形拒绝、分配/复用、65536 耗尽、Ping/Pong 绑定 tag 并激活、
  拒绝与超时清理、认证失败不泄漏、8 线程并发分配无重复、listener attach 校验。
- 原生依赖无新增；新增能力可被 `-DUVPP_KCP_CONV_MIGRATION=OFF` 完整裁剪（宏为 0，不编译 `src/kcp_conv.cc`）。
- 验证：默认构型 767 tests / 0 failed；插件全开构型 777 tests / 0 failed（结果见全量日志）；
  `UVPP_KCP_CONV_MIGRATION=OFF` 构型库与测试构建通过；v4.03 新源文件跨平台对象编译通过（见 README 验证条）。
- 文档：更新 `README.md`、`docs/DESIGN.md`（§17.75）、`docs/PLAN-KCP-CONV-MIGRATION.md`（v4.03 标记落地）。

## 3.74.0

### 跨场景观测、文档与加固收口

- 指标框架补齐低基数标签维度：`MetricMeta`/`MetricSample` 新增 `labels`，`Registry` 新增
  `AddLabeledCounter/AddLabeledGauge/AddLabeledHistogram`，唯一键为 `(name, labels)`；`Reporter`
  的 counter/histogram 差量账目按 `(name, labels)` 独立计算，同名不同 tag 不再互相串味。
- 新增 `include/uvpp/transport/metrics.h` + `src/transport/metrics.cc`（`UVPP_TRANSPORT_METRICS`
  默认 ON，PUBLIC 宏 `UVPP_HAS_TRANSPORT_METRICS`）：`transport::ScenarioMetrics` 同时作为
  `MetricSink` 与原子分桶读模型，按固定 4 个 `ConnectionTag`（unknown/client/p2p_peer/
  server_to_server）输出连接尝试/打开/活跃/关闭/失败/超时、收发字节与包数、RTT 均值与直方图、
  重传率（retransmits / tx_packets）、打洞请求/成功/失败/检查耗时/成功率/relay 降级、
  pending 请求；快照同时保留 transport kind 细分。构造时可传 `metrics::Registry`，把同一批
  指标注册为 `tag=...` 标签指标供 `Reporter` 导出；`PendingScope` RAII 管理在途请求计数。
- `ConnectionManager` 的 `transport.connections.active` delta gauge 与连接事件、`Router` 的
  dial/bytes 事件可直接把 `ScenarioMetrics` 当作 `options.sink`；`ice::AgentOptions::metric_sink`
  在发射 CoreMetrics 的同时输出 `tag=p2p_peer,transport=p2p` 的带标签打洞事件；`rpc::Options`
  的 `metrics/tag/transport` 让 Client 在途调用与 Server 活动请求接入 `PendingScope`/pending gauge。
- 新增 `tests/unit/transport/observability_test.cc`（4 个默认用例 + RPC 开启时 1 个用例）：
  标签注册/独立差量、ScenarioMetrics 直接 API 与 Registry 导出、Router/Manager/ICE 事件消费与
  非负 active、ConnectionManager + MockStream 真实接线、RPC pending 请求全生命周期。
- 新增 `examples/deploy_scenarios.cc`：同一进程内 client↔server、p2p_peer、server↔server 三场景
  共用 Node/ConnectionManager 与 ScenarioMetrics，退出前按 tag 打印 active/opened/closed/failed、
  RTT、重传率、打洞成功率、pending 与 sink mapped/unmapped 统计。
- 修复：`src/coro_io.cc` 的 FS awaiter/文件辅助实现补上 `UVPP_HAS_FS` 条件编译守护，关闭 FS 时不再引用未声明的类型。
- 验证：默认构型 759 tests / 0 failed（98 组）、四个 P2 插件全开构型 769 tests / 0 failed（99 组）；
  shared/shared、shared/static、static/shared、static/static 四种链接矩阵构建通过；插件全关且
  `UVPP_TRANSPORT_METRICS=OFF` 构型构建通过；无 OpenSSL/zlib/msquic 构型与 `UVPP_QUIC=ON`（msquic）
  构型库构建通过；v3.74 改动源文件在 Windows x64（Zig）、Android arm64（NDK）、macOS arm64（Zig）
  目标下对象编译通过；`examples/deploy_scenarios.cc` 运行 exit 0。
- 文档：更新 `README.md`、`docs/DESIGN.md`、`docs/PLAN-UNIFIED-TRANSPORT.md`、
  `THIRD_PARTY_NOTICES.md`（无新增第三方依赖）。

## 3.73.0

### P2 插件化外围能力（Discovery / Tap / Channel / RPC，默认全部关闭）

- 新增 `include/uvpp/discovery.h` + `src/discovery.cc`（`UVPP_DISCOVERY`，PUBLIC 宏 `UVPP_HAS_DISCOVERY`）：
  `transport::DiscoveryNode` / `DiscoverySnapshot` / `DiscoveryOptions` / `DiscoveryStats`；`NodeProvider` 抽象与
  `StaticNodeProvider` / `CallbackNodeProvider` / 可选 `DnsNodeProvider`（复用 Resolver+DnsCache）；`Discovery::Refresh`
  校验节点数量、空列表、空 id/address、重复 id，失败保留旧快照并计数，未变化不升 version，变化发布不可变快照并
  通知 observer，取消在预取消与 provider 取消两条路径均正确返回取消码。
- 新增 `include/uvpp/tap.h` + `src/tap.cc`（`UVPP_TAP`，`UVPP_HAS_TAP`）：`tap::Tap` 作为 `Stream` 装饰器包装任意
  统一流，默认纯透传；按 `sample_every` 确定性采样、按总捕获字节预算截断并标 `truncated`、可按 `ConnectionTag`
  过滤，Sink 回调收到 `Direction`/序号/时间戳/连接上下文；读写结果、取消与关闭语义原样透传。
- 新增 `include/uvpp/signal_channel.h` + `src/signal_channel.cc`（`UVPP_SIGNAL_CHANNEL`，`UVPP_HAS_SIGNAL_CHANNEL`）：
  统一 `channel::Channel` 抽象（可靠流/数据报/复用）与统计；`StreamChannel` 在任意 `Stream` 上做 4 字节大端长度
  前缀分帧（支持 reliable/multiplexed，超限 `UV_EMSGSIZE`，畸形/超限计入 `protocol_errors`）；`DatagramChannel`
  封装 `Udp` 收发，内部有界队列吸收入站突发并丢弃计数，超长 `UV_EMSGSIZE`，关闭后发送 `UV_EPIPE`/接收 `UV_EOF`。
- 新增 `include/uvpp/rpc.h` + `src/rpc.cc`（`UVPP_RPC`，`UVPP_HAS_RPC`）：`rpc::` 最小 RPC 原语，24 字节大端帧头
  （magic `UVR1`、类型、id、method_len、payload_len），请求/响应/通知/取消四类帧与编解码校验；`Client::Call`
  协程化请求-响应，支持 `timeout` 与外部 `CancelToken`，超时/取消会立即结束本地等待并尽力发送取消帧；后台
  reader 在 EOF/错误时唤醒全部挂起请求；`Server::On`/`OnNotify` 注册协程处理器，并发请求上限保护、重复 id
  与坏帧计数、取消帧转发到对应请求的派生取消源，处理器不感知传输层；RPC 可直接运行在 TCP 或 P2P `Mux` 流上。
- 四个插件独立编译开关均默认 OFF；关闭时对应源码与 PUBLIC 宏不启用，聚合头 `include/uvpp/uvpp.h` 与
  `include/uvpp/transport.h` 条件包含，轻量构型不增加目标文件与外部依赖。
- 测试：新增 `tests/unit/transport/plugins_test.cc`（9 个用例：Discovery 刷新/版本/校验/observer/取消与 DNS provider，
  Tap 透传/采样/预算/过滤/错误，Channel 流分帧与复用、UDP 数据报收发/丢弃/关闭，RPC 帧编解码与畸形拒绝、
  TCP 一元/通知/并发/未知方法、TCP 超时与显式取消传播到慢处理器、P2P mux 流回显与取消传播）；插件全开构型
  全量 **764 tests, 0 failed**（98 组）；默认构型（插件全 OFF）**755 tests, 0 failed**（97 组）。
- 规划：新增 `docs/PLAN-GO-COROUTINE-PARITY.md`（协程基础设施对标 Go）与 `docs/PLAN-API-CONVERGENCE.md`
  （对外接口完全协程化、风格统一、命名对齐），并登记到 `docs/PLAN-UNIFIED-TRANSPORT.md` 后续专项索引。

## 3.72.0

### P1 通用分片传输与完整性钩子（Range / PieceSource / PieceFetcher）

- 新增 `include/uvpp/transfer/range.h` + `src/transfer/range.cc`：
  - `transfer::Range`（`offset`/`length` + `RangeUnit`：`kBytes`/`kPieces`/`kBlocks`），工厂 `Bytes()`/`Pieces()`/`Blocks()`；
    `Valid()`（无加法溢出）、`Empty()`、`End()`、`Contains()`、`Intersects()`、`Intersect()`（单位不一致/非法 `UV_EINVAL`）、
    `Clamp(total)`、`Split(max_length)`（非法/零步长 `UV_EINVAL`）、`Slice(relative, length)`（越界 `UV_ERANGE`）。
  - HTTP Range 互操作：`ToHttpHeaderValue()`（仅字节单位输出 `bytes=start-end`）、`ParseHttpHeader(header, total_size)`
    支持 `start-end`/`start-`/`-suffix` 并按总长裁剪；多段 `UV_ENOTSUP`、语法错误 `UV_EINVAL`、不可满足 `UV_ERANGE`。
- 新增 `include/uvpp/transfer/piece_source.h` + `src/transfer/piece_source.cc`：
  - `PieceSource`：统一封装本地/对端/源站/镜像/服务器源（`SourceKind`），提供分片拉取与范围拉取两类回调
    （`PieceFetchFn`/`RangeFetchFn`）、完整性校验钩子（`PieceVerifyFn`/`RangeVerifyFn`）与按源统计
    （请求数/成功数/失败数/校验失败数）；未支持的能力返回 `UV_ENOTSUP`，取消返回取消原因或 `UV_ECANCELED`。
  - `PieceFetcher`：协程化并行分片/范围拉取调度器。按在途请求最少选源（轮询打破平局），单目标失败或校验失败后
    排除当前源并在 `max_attempts` 内换源重试；连续校验失败达到 `corruption_isolation_threshold` 自动隔离坏源，
    `Isolate()`/`Reinstate()` 支持人工干预，成功或普通拉取失败清零连续校验失败计数；所有等待后按源 id 重新定位，
    运行中 `AddSource`/`RemoveSource` 不会造成悬垂引用。`FetchPieces(group, first, count, token)` 结果按序号升序，
    `FetchRanges(ranges, token)` 结果与输入同序并保持并行上限；空请求直接成功，无支持源 `UV_ENOTSUP`，
    全部源被隔离/排除 `UV_EAGAIN`，非法参数 `UV_EINVAL`。
- 新增编译开关 `UVPP_TRANSFER_RANGE`（默认 ON，PUBLIC 宏 `UVPP_HAS_TRANSFER_RANGE`）：关闭后 `src/transfer/*` 与
  相关测试/示例不编译，`uvpp/transfer.h` 为空壳；聚合头 `include/uvpp/transfer.h` 已接入 `include/uvpp/uvpp.h`。
- 新增示例 `examples/transfer_sync.cc`：两个镜像源（坏镜像翻转每个范围首字节、好镜像正常）同步 2 MiB 文件，
  以 64 KiB `Range` 并行拉取并用 `hash::Xxh64Sum` 做范围级校验；坏镜像两次校验失败后被自动隔离并改由好镜像补齐
  （`synced 2097152 bytes in 32 ranges (retries=2, verification_failures=2, bad_mirror_isolated=yes)`，exit 0）。
- 测试：新增 `tests/unit/transfer_test.cc`（7 个用例：Range 单位/切分/交并/HTTP、PieceSource 回调与校验钩子、
  并行重试与自动隔离、失败重试耗尽与不支持、预取消与在途取消、范围拆分校验重试与并行度、与 `pcdn::Scheduler`
  分片键对齐回归），全量 **755 tests, 0 failed**（97 组）；关闭 `UVPP_TRANSPORT_POLICY`/`MULTIPATH`/`NEGOTIATE`/
  `ADAPTERS`/`TRANSFER_RANGE` 的独立构型 **726 tests, 0 failed**；Windows x86_64（zig c++ 目标）与 Android arm64
  （NDK r27c）新源文件对象编译通过。

## 3.71.0

### 统一传输底座 P1：接入控制、QoS/带宽预算与 TLS/mTLS 安全策略

- 新增 `include/uvpp/transport/access_policy.h` + `src/transport/access_policy.cc`：
  - `transport::Cidr`：IPv4/IPv6 CIDR 与裸地址解析（`/prefix` 范围校验），`Matches()` 支持 IPv4-mapped IPv6（`::ffff:a.b.c.d`）匹配 IPv4 网段；非法输入 `UV_EINVAL`。
  - `transport::AccessPolicy`：IP/CIDR 白名单 + 黑名单（deny 优先；白名单非空时未命中拒；可配默认拒绝）、
    按 `ConnectionTag` 的连接配额与总连接数配额、每 IP 与全局限速（令牌桶）；错误码区分 ACL 拒绝
    `UV_EACCES`、配额拒绝 `UV_EMFILE`、限流 `UV_EAGAIN`；`AccessLease` 为 move-only RAII 租约，析构/`Reset()`
    归还名额，拒绝时向全局桶回退已扣令牌；peer 跟踪表有界并按最久未使用淘汰。
  - 预设策略：`Default()`、`StrictClient()`、`ServerToServer()`、`AllowlistOnly()`，服务器间宽松、客户端严格。
  - `transport::NodeOptions::access_policy`：`Node::Listen()` 在 Adopt 前执行 `Acquire()`，被拒连接直接关闭且不进入
    用户处理器，准入租约在用户处理器返回/连接结束时自动释放（`UVPP_DEFER`）。
- 新增 `include/uvpp/transport/qos_policy.h` + `src/transport/qos_policy.cc`：
  - `transport::QosPolicy`：把 `TrafficPriority` 映射为 `throttle::Priority`（信令/高 → high，普通/低 → normal，
    后台 → background）并给出 `WeightedQueue` 权重/队列选项；`SignalingFirst()` 预设 16:2:1；
    `Push()` 便捷封装按优先级或 `ConnectionContext` 入队。
  - `transport::BudgetPolicy`：按 `ConnectionTag` 的带宽令牌桶（不限/限速、突发默认 `max(rate*0.1, 1)` 字节），
    `TryConsume()` 不足报 `UV_EAGAIN`，`NanosUntil()` 返回等待时间（超突发返回 `UINT64_MAX`），`Refund()` 退回取消发送，
    统计按 tag 记录消耗/拒绝/退回。
- 新增 `include/uvpp/transport/security_profile.h` + `src/transport/security_profile.cc`：
  - `transport::SecurityMode`（TLS client/server、mTLS client/server）与 `SecurityProfileOptions` 预设
    `TlsClient()`/`TlsServer()`/`MutualTlsClient()`/`MutualTlsServer()`，封装 CA/系统信任库、SNI、ALPN、cipher 列表。
  - `transport::SecurityProfile`：`Create()` 校验必填证书/CA 并构建 `TlsContext`；mTLS server 开启
    `require_client_certificate`；`RotateCertificate()` 原子换入新上下文且失败保留旧上下文；
    `CheckExpiry()` 输出证书到期时间、剩余天数与预警状态（支持注入时间）；TLS 未编译时返回 `UV_ENOTSUP`。
- 新增编译开关 `UVPP_TRANSPORT_POLICY`（默认 ON，PUBLIC 宏 `UVPP_HAS_TRANSPORT_POLICY`；关闭后三个策略模块
  源码与头文件完全裁剪，`NodeOptions` 不暴露 `access_policy`）；`transport.h` 条件包含新头。
  DTLS 仍作为后续可选实验插件规划项，未纳入本版本默认构型。
- 测试：新增 `tests/unit/transport/policy_test.cc`（9 个用例，覆盖 CIDR/ACL/配额与租约/限流与回退/Node 监听准入/
  QoS 权重与防饿死/带宽预算/SecurityProfile 校验、轮换、到期/mTLS 握手成功与拒绝），全量 **748 tests, 0 failed**；
  关闭 `UVPP_TRANSPORT_POLICY`/`MULTIPATH`/`NEGOTIATE`/`ADAPTERS` 的独立构型编译并运行 726 用例通过；
  Windows x86_64（zig c++ 目标，且无 TLS 宏）与 Android arm64（NDK r27c）三个新源文件对象编译通过。

## 3.70.0

### 统一传输底座 P1：多路径评估（PathSet/PathStream）与迁移 hint（MigrationCoordinator）

- 新增 `include/uvpp/transport/path_set.h` + `src/transport/path_set.cc`：
  - `transport::PathSet`：并行探测候选路径（RTT/丢包/带宽/成本），按权重打分选择主路径与有序备路径；
    支持健康/劣化/失败状态、连续失败阈值、`auto_switch=false` 保留可用旧主路径、运行时 `Report()` 遥测驱动切换、
    `on_switch` 事件与 `SwitchReason`；默认探测复用单路由 `transport::Router` 拨号计时，可注入自定义并行探测钩子。
  - `transport::PathStream`：统一 `Stream` 适配层；`SwitchTo()` 取消旧流挂起操作并关闭旧流，挂起的
    Read/WriteV/WriteShared/Drain/Shutdown/WaitClosed 自动在新流重试，已交付字节不重放，切换无重复数据。
- 新增 `include/uvpp/transport/migration.h` + `src/transport/migration.cc`：
  - `NetworkKind` / `MigrationHint` / `MigrationMode` / `MigrationOptions` / `MigrationOutcome` / `MigrationStats`；
  - `transport::MigrationCoordinator`：支持保持旧连接或立即迁移；迁移顺序为 QUIC 迁移钩子（msquic 支持范围内由
    QUIC 层绑定）→ `ice::Agent::Restart()` → 重连并通过 `PathStream` 换入；超时 `UV_ETIMEDOUT` 或全部失败时
    保留旧流并返回 `fallback_to_old=true`。
- 新增编译开关 `UVPP_TRANSPORT_MULTIPATH`（默认 ON，PUBLIC 宏 `UVPP_HAS_TRANSPORT_MULTIPATH`，关闭后
  头文件与源码完全裁剪）；`transport.h` 条件包含新头。
- 测试：新增 `tests/unit/transport/path_set_test.cc`（7 个用例），全量 **739 tests, 0 failed**；
  关闭 `UVPP_TRANSPORT_MULTIPATH`/`NEGOTIATE`/`ADAPTERS` 的独立构型编译并运行 726 用例通过；
  ASan 下 7 个新用例通过；Android arm64（NDK）库构建、Windows x86_64 目标对象编译通过。

## 3.69.0

### 统一传输底座 P1：ICE Trickle 与选路策略 `SelectionPolicy`

- `include/uvpp/ice.h`：
  - 新增 `PathQuality`（known/rtt_ms/loss_rate）与 `SelectionPolicy`：`prefer_direct`、`allow_relay`、
    `relay_fallback`、`cost_weight`（host 0 / srflx 1 / prflx 2 / relay 10）、`rtt_weight`、`loss_weight`，
    可选 `quality` 查询、`priority` / `foundation` 自定义钩子；`Default()` 保持 RFC 8445 type-preference 行为。
  - 新增 `IsRelayPair()`、`PairScore()`（越低越优先）、`CandidatePair` 与 `Agent::candidate_pairs()`
    导出当前候选对计划（已按策略过滤排序）。
  - Trickle：`AgentOptions::trickle`、`on_local_candidate`、`on_local_candidates_complete`；
    `Agent::SignalEndOfLocalCandidates()`、`SignalEndOfRemoteCandidates()`、`remote_candidates_complete()`。
- `src/ice.cc`：
  - `AddRemoteCandidate()`/`SetRemoteCandidates()` 与 peer-reflexive 学习都会通知等待中的 `Connect()`；
    Trickle Controlling `Connect()` 在远端候选尚未到达或已尝试完现有对时等待增量事件，新候选到达后重建候选对继续检查；
    检查事务进行中新到的候选不会丢失，当前对结束后立即纳入下一轮。`Close()`/`Restart()` 正确唤醒/重置状态。
  - `BuildPairs()` 按 `SelectionPolicy` 过滤（`allow_relay=false` 排除 relay 对）与排序：直连优先、
    中继兜底（`relay_fallback`）、同组按 `PairScore` 升序，再按 pair priority / foundation / 地址确定性 tie-break，
    候选到达顺序打乱不影响选择结果；本地与远端候选的 priority/foundation 支持策略钩子覆盖。
  - 错误码：无可检查候选且对端结束 `UV_ENOENT`；候选全部失败且对端结束 `UV_ETIMEDOUT`；
    存在可用中继但被 `allow_relay=false` 禁用且无直连成功 `UV_EHOSTUNREACH`；取消 `UV_ECANCELED`。
- 测试：新增 `tests/unit/transport/ice_trickle_policy_test.cc`（8 个用例），全量 **732 tests, 0 failed**。

## 3.68.0

### 统一传输底座 P0（第三步）：统一流适配 + 能力协商

- 新增 `include/uvpp/transport/capabilities.h` + `src/transport/capabilities.cc`：
  - `transport::cap` 位常量：transports（tcp/kcp/quic/udp/pipe/ws/p2p/http）、encryption（plain/tls/mtls/dtls）、
    fec、compression、congestion（cubic/bbr/low-latency）、multipath（parallel/migration）、roles（client/server/p2p）。
  - `Capabilities`（`version`、各 uint32 位图、`unknown_fields`）基于 `tlv` 编码/解码（tag 1..8）；未知 TLV tag
    原样保留并在重编码时写回；缺失/0/非法 `version` 返回 `UV_EPROTO`。
  - `LocalCapabilities()` 根据实际编译模块（FEC/KCP/QUIC/HTTP/TLS/ZLIB）组装；`LegacyCapabilities()` 为旧对端基线。
  - `Negotiate(local, peer)` 取交集，输出 `NegotiationResult{local, peer, agreed, legacy_peer, compatible}`；
    `Negotiate(local, false)` 按旧对端降级（TCP/plain）；`ExchangeCapabilities(Stream&, local, token)` 以 4 字节大端
    长度 + TLV body 在任意统一 `Stream` 上交换。
  - `CapabilityPolicy::Default()` 为 `client` / `server_to_server` / `p2p_peer` 提供不同默认角色与传输位图，
    `For(tag)` / `NegotiateFor(tag, peer)` 按连接标签套用。
- 新增 `include/uvpp/transport/stream_adapter.h` + `src/transport/stream_adapter.cc`：
  - `WsStreamAdapter`：把 `ws::Connection` 适配为字节 `Stream`（每次写入一个 binary 消息；读取返回一个
    text/binary 消息负载并跳过控制帧；对端关闭帧映射为 `UV_EOF`；`Shutdown` 发送 close；关闭后写入 `UV_EPIPE`）；
    仅在 `UVPP_HTTP` 开启时编译。`Drain` 委托底层流，`WaitClosed` 响应连接关闭状态与取消。
  - `P2pStreamAdapter`：把 `p2p::Mux` 的单条 stream id 适配为字节 `Stream`；调用方提供 `SendFn` 并喂入
    `OnDatagram()`，`Pump()` 冲洗 `NextOutbound()`；窗口满/暂无数据时以 1ms 协作等待并响应 `CancelToken`；
    远端 FIN 且无缓冲数据时 `Read` 返回 `UV_EOF`，`Shutdown` 半关，`Close` 立即 `Reset`。
- 构建开关：`UVPP_TRANSPORT_NEGOTIATE` 与 `UVPP_TRANSPORT_ADAPTERS`（均默认 ON，PUBLIC 宏
  `UVPP_HAS_TRANSPORT_NEGOTIATE` / `UVPP_HAS_TRANSPORT_ADAPTERS`）；`transport.h` 条件导出；两个开关关闭的
  独立构型已编译验证。
- 测试：新增 `tests/unit/transport/capabilities_test.cc`（编解码往返、未知字段透传、非法版本、交集协商与旧对端降级、
  按 tag 默认策略、`MockStream` 上能力交换与畸形包拒绝）与 `tests/unit/transport/stream_adapter_test.cc`
  （P2P mux 统一流读写/半关 EOF/关闭/取消；WebSocket 统一流多段写入合并/读取/关闭帧 EOF/关闭后写拒绝）；
  全量 **724 tests, 0 failed**（ASan 单独验证两个新用例通过）。

## 3.67.0

### 统一传输底座 P0（第二步）：多角色 `Node` + 统一 `ConnectionManager`

- 新增 `include/uvpp/transport/manager.h`（`uvpp/transport_manager.h` 转发）：
  - `ConnectionManager` 统一管理拨号/接入/P2P 的 `Stream`，分配连接 id，自动补全
    `ConnectionContext` 的本端/远端地址与创建时间；返回 `ConnectionHandle`（managed stream +
    context + 根取消树派生 `CancelToken`）。
  - 托管流包装器记录读写活动与字节数，支持空闲超时/策略淘汰、后台定时清扫、显式关闭、
    `Shutdown()` 关闭全部连接并取消根令牌；`max_connections` 拒绝超额接入（`UV_EMFILE`）。
  - `ReconnectPolicy` 指数退避 + 确定性抖动（可注入 `unit_random`）；`ConnectionPolicy` 可挂接
    `OnConnected`/`OnDisconnected`/`ShouldEvict`/`ReconnectDelay`。
  - 复用 `circuit::Breaker` 提供 `AcquirePeer`/`RecordPeer`（按 peer+transport 熔断/半开探测）。
  - 低基数指标：`transport.connections.active`、`transport.connection.opened/closed`
    （标签来自 `ConnectionContext::Labels()`），并维护 `ManagerStats`（opened/closed/evicted/
    pruned/rejected/bytes/按 tag 活跃数）。
- 新增 `include/uvpp/transport/node.h`（`uvpp/transport_node.h` 转发）：
  - `Node` 同进程同时 `Listen`（TCP `StreamServer`，接入流自动注册为 `kAccepted`）、
    `Dial`/`DialWithRetry`（复用 `Router`，接入熔断、重试退避并由管理器托管）、
    `AcceptP2pCandidate`（把 ICE/KCP 建立的流以 `role=kP2p`/`tag=kP2pPeer` 纳入统一管理）、
    `Adopt` 自定义注册；`Shutdown` 优雅停监听并回收连接，`Close` 硬关闭。
- 构建开关：`UVPP_TRANSPORT_MANAGER`（默认 ON，零新增依赖；OFF 时 `Node`/`ConnectionManager`
  不编译，`uvpp.h` 条件导出，公开宏 `UVPP_HAS_TRANSPORT_MANAGER`）。
- 测试：新增 `tests/unit/transport/manager_test.cc`（5 个用例：重连退避边界与抖动、托管流
  活动/空闲淘汰/根取消/容量拒绝、熔断门控与冷却恢复、Node 监听+拨号+P2P 同进程并发与优雅停、
  关闭端口拨号触发熔断 `UV_EAGAIN`）；全量 **718 tests, 0 failed**。
- 规划补充：新增 `docs/PLAN-DEPENDENCY-ABSTRACTION.md`（第三方依赖抽象接口/适配器，v3.87–v3.91）、
  `docs/PLAN-DISK-CACHE-GC.md`（基于元数据的磁盘缓存清理与水位线，v3.92–v3.94）、
  `docs/PLAN-RESOURCE-QUERY.md`（资源节点查询 + block/piece 下载协议 + 并行节点会话调度/
  劣质淘汰/动态补充，v3.95–v3.100）、`docs/PLAN-DOWNLOAD-SCHEDULER.md`（并行节点会话池与请求分配，v3.99–v4.02），README 规划索引同步更新；`docs/PLAN-UNIFIED-TRANSPORT.md`
  标记 v3.67 已完成。

## 3.66.0

### 统一传输底座 P0（第一步）：`Address` 与 `ConnectionContext`

- 新增 `include/uvpp/transport/kind.h`：统一 `transport::Kind`（tcp/kcp/quic/udp/pipe/ws/p2p）
  与 `KindName`；`transport_router.h` 复用同一枚举，不破坏既有值。
- 新增 `include/uvpp/transport/address.h`：`Address` 值类型统一表达 IPv4/IPv6、域名、STUN 反射、
  TURN 中继与 ICE 候选；支持 `FromEndpoint`/`FromDomain`/`FromReflexive`/`FromRelay`/
  `FromCandidate`、`ToEndpoint()`（域名返回 `UV_EAI_NONAME`，避免隐式阻塞 DNS）、`ToString()`、
  `ParseAddress`（非法主机/端口返回 `UV_EINVAL`）。
- 新增 `include/uvpp/transport/context.h`：`ConnectionContext`（角色/业务标签/优先级/传输/租户/
  本端远端地址/连接 id/创建时间）与低基数 `Labels()`（租户仅在显式请求时附带并做标签清洗）；
  `ConnectionRole`/`ConnectionTag`/`TrafficPriority` 与名称/解析辅助。
- `transport::Router`：`Options` 新增 `tag`/`priority`/`tenant`；`DialResult` 新增 `context` 并在
  建连成功后填充本地/远端地址、角色与标签；`RouterStream` 指标标签附带 `tag=`；既有指标名与
  错误语义不变。
- 目录布局：新头文件直接落在目标分层 `include/uvpp/transport/`，同时提供
  `uvpp/transport_address.h`、`uvpp/transport_context.h`、`uvpp/transport.h` 兼容/伞头入口。
- 测试：新增 `tests/unit/transport/context_test.cc`（3 个用例：地址解析/转换、反射/中继/候选、
  上下文标签与枚举），并扩展 `router.tcp_dial_reports_state_metrics_and_writes` 断言
  `DialResult::context`；全量 **712 tests, 0 failed**。
- 规划：新增 `docs/PLAN-METADATA-STORE.md`（元数据存储抽象 + 可选 Memory/SQLite/SQLCipher 插件，
  v3.83–v3.86 排期），并更新 `docs/PLAN-UNIFIED-TRANSPORT.md` 进展标记。

## 3.66.0

### 统一传输底座第一阶段：统一地址与连接上下文

- **`transport/address.h`**：新增统一 `transport::Address`（`kIp`/`kDomain`/`kReflexive`/`kRelay`/`kCandidate`），
  覆盖 IPv4/IPv6、域名、STUN 反射、TURN 中继与 ICE 候选；提供 `FromEndpoint`、`FromDomain`、
  `FromReflexive`、`FromRelay`、`FromCandidate`、`ParseAddress`、`ToString`；`ToEndpoint()` 对域名返回
  `UV_EAI_NONAME`（需先经 `Resolver` 解析），对无效地址返回 `UV_EINVAL`。
- **`transport/context.h`**：新增 `ConnectionContext`（role/tag/priority/transport/local/remote/tenant/
  connection_id/created_at）与 `ConnectionTag`（`client`/`p2p_peer`/`server_to_server`）、`TrafficPriority`；
  `Labels()` 输出低基数标签 `tag=...,transport=...,priority=...`，租户默认不进入标签，显式开启时做值净化。
- **`transport/kind.h`**：抽出共享 `transport::Kind`，在原有 `tcp`/`kcp`/`quic` 基础上补充
  `udp`/`pipe`/`ws`/`p2p` 供上下文与指标描述连接类型。
- **Router 接入**：`transport::Options` 增加 `tag`/`priority`/`tenant`；`DialResult` 增加 `context`，
  成功拨号时填充 role=Dialed、传输类型、远端/本端地址与业务标签；Router 指标标签追加 `tag=`。
- **兼容转发头**：新增 `uvpp/transport.h`、`uvpp/transport_address.h`、`uvpp/transport_context.h`，
  后续目录重构按同一策略保留旧路径。公共头采用目标分层目录 `include/uvpp/transport/` 与
  `src/transport/`（`docs/PLAN-PROJECT-LAYOUT.md` 的早期落位）。
- **测试**：新增 `transport_context.address_from_endpoint_and_parse`、
  `transport_context.address_reflexive_relay_and_candidate`、`transport_context.context_labels_and_names`，
  并扩展 `router.tcp_dial_reports_state_metrics_and_writes` 断言上下文；默认构型 712 tests 全绿。

## 3.65.0

### 动静态链接矩阵：uvpp 与第三方依赖相互独立

- 新增 `UVPP_DEPS_SHARED`（默认 `OFF`）：与 `UVPP_BUILD_SHARED` 正交，支持
  `uvpp static/shared × 第三方 static/shared` 四种组合；`UVPP_LIBUV_PROVIDER=auto/fetch/vendored`
  通过 `LIBUV_BUILD_SHARED` / `BUILD_SHARED_LIBS` 选择 `uv` 或 `uv_a`，且不污染调用方的
  `BUILD_SHARED_LIBS` 缓存值。
- 共享 uvpp + 静态 libuv：libuv 以 `-fvisibility=hidden`、`UV_EXTERN=` 编译，ELF 追加
  `-Wl,--exclude-libs,ALL`，将静态依赖符号隐藏在内嵌副本内；消费者仍可通过 `libuv::libuv`
  直接使用 libuv API，且不会与 `libuvpp.so` 内嵌副本发生符号/ODR 冲突。
- OpenSSL / zlib 遵循 `UVPP_DEPS_SHARED`：优先查找对应形态，找不到自动回落并在 configure 输出实际形态；
  Apple 共享 uvpp + 静态依赖时自动回落为共享 OpenSSL/zlib（Mach-O 无 `--exclude-libs`）。
- 同步修复 macOS/iOS 上 `uv_thread_t` 为 `pthread_t *` 导致 `src/log.cc` 无法转换线程 ID 的编译错误，
  以及 libc++ 下 `MockStream` 隐式析构不完整的问题（Android/macOS Zig 交叉验证暴露）。
- 验证：Linux x86_64 四种组合全部构建通过；`shared-static` 的 `libuvpp.so` 无 `libuv` 的
  `DT_NEEDED` 且不导出 `uv_*` 符号，`shared-shared` 正确依赖 `libuv.so.1`；zlib 四组合配置
  分别解析到 static/shared；macOS arm64 Zig 基础静态库构建通过；`shared-static` 安装包经
  `tests/package-consumer` 链接与运行通过。
- 规划文档：新增 `docs/PLAN-UNIFIED-TRANSPORT.md`（统一传输底座三类场景 P0/P1/P2 差距与
  v3.66–v3.77 排期）与 `docs/PLAN-PROJECT-LAYOUT.md`（core/transport/platform/plugins 目录
  重构与 v3.78–v3.82 排期）。

## 3.64.0

### 核心组件真实指标接入与 `metrics::BridgeSink`

- **`metrics::BridgeSink`**（`metrics.h`/`metrics.cc`）：实现既有 `metrics::MetricSink`，把事件源
  （如 `transport::Router`）映射到 `Registry::core()` 的预注册原子句柄；热路径无锁、无 map 查找、
  无堆分配，线程安全。新增 `uvpp.connections.attempts` 核心计数器；映射连接尝试/成功/关闭/失败/超时、
  收发字节/包数、RTT/jitter/队列深度、缓存命中/未命中/淘汰/驻留字节、打洞请求/成功/失败/耗时/relay
  降级；`transport.closed` 同时关闭计数与活跃连接非负递减（`Gauge::DecNonNegative`）；未识别指标累计
  `BridgeSink::stats().unmapped`，不阻塞生产者；`Registry* == nullptr` 时全部计入 `unmapped`。
- **Router**：`RouterStream::Read` 成功读取时补发 `transport.bytes_read` 事件，使接收字节数能与发送
  字节数一起进入 `BridgeSink`；`Options::sink` 可挂 `std::make_shared<metrics::BridgeSink>(&registry)`。
- **分片缓存**：`piece::CacheOptions::metrics` 可传 `&registry.core()`，`Put`/`Find`/`EvictUntilWithinBudget`/
  `Erase`/`EraseGroup`/`Clear` 直接更新预注册缓存句柄（命中、未命中、淘汰、驻留字节），无额外分配；
  编译关闭 `UVPP_HAS_METRICS=0` 时相关代码完全消失。
- **ICE**：`ice::AgentOptions::metrics` 可传 `&registry.core()`，连接性检查发送计入 STUN 请求数，
  候选对最终成功/失败计入 pairs 指标，检查耗时计入 `hole_punch_check_ms`，选中的中继通路计入
  `hole_punch_relay_fallbacks`；不改变既有 `ice::Stats` 语义与返回值。
- **测试**：`metrics.bridge_sink_maps_core_events_and_counts_unmapped`、
  `piece.cache_updates_core_metrics_on_hit_miss_eviction_and_erase`、
  `ice.checks_update_core_metrics` 新增；`router.tcp_dial_reports_state_metrics_and_writes`
  通过 `TeeSink` 同时验证真实 TCP 连接事件进入 `Registry`（attempts/created/closed/active/tx/rx）。
  默认构型 709 用例 / 86 组；QUIC 构型 730 / 87 组。

## 3.63.0

### 自研 mmap 环形缓冲日志插件 `log::MmapSink`（`log_mmap.h`，零 Mars 依赖）

- **可选编译插件**：`MmapSink` 实现 `log::Sink`，保留 `log::Logger`/`log::Sink` 抽象与业务调用点；
  `-DUVPP_LOG_MMAP=ON` 开启（默认 OFF），开关只作用于插件翻译单元；关闭时 `MmapSink::available()`
  为 false、`Create/Write/Flush` 返回 `UV_ENOTSUP`，核心零新增依赖、无 Mars/mmaps 平台符号。
- **mmap 环形缓冲**：固定 4 KiB 文件头（magic `UVLR`/version/ring_size/write_pos/flushed_pos）+
  `ring_bytes` 环形数据区，POSIX 用 `mmap/msync`、Windows 用 `CreateFileMappingW/MapViewOfFile/
  FlushViewOfFile`；写入路径把帧（magic `UVRF` + payload 长度 + FNV-1a 校验 + 级别/时间戳/线程/tag/消息）
  写入环形缓冲并返回，不做磁盘 IO，跨环形末尾自动拆分；后台线程按 `flush_interval` 或 `Flush()` 把未刷帧
  解析为 `[时间][LEVEL][tid=..][tag] message` 文本行追加归档并推进持久化 checkpoint。
- **滚动、保留与恢复**：归档命名 `<prefix>_<YYYYMMDD>_<seq>.log`，支持按单行写入前检查 `max_file_bytes`
  滚动、跨日滚动、`max_keep_files`/`max_keep_days` 清理（保留当前文件）；进程异常退出后下次 `Create()`
  扫描 mmap 中已写未刷帧恢复到归档并累计 `recovered_frames`。
- **降级兜底与统计**：环形缓冲满丢帧返回 `UV_ENOBUFS`、IO 错误返回负错误码；均可选用 `Options::fallback`
  兜底 Sink，只计数（`frames_dropped_full/frames_dropped_io/fallback_writes/io_errors`）不阻塞业务、
  不改变业务错误码；`stats()` 暴露 enqueued/flushed/dropped/rolls/recovered/archive_bytes。
- **测试与示例**：新增 `mmap_log.normal_write_flush_and_archive_text`、
  `mmap_log.size_rolling_and_retention_cleanup`、
  `mmap_log.ring_full_drops_with_count_and_fallback_then_recovers_space`、
  `mmap_log.background_flusher_drains_periodically`、
  `mmap_log.crash_without_close_recovers_pending_frames_to_archive`（Linux fork 强杀恢复）、
  `mmap_log.build_switch_controls_availability` 共 6 条；`examples/mmap_logging.cc`（仅开关 ON 构建）。
  默认 OFF 构型 706 / 86 组（ON 构型 711 / 86 组），QUIC OFF 构型 727 / 87 组。

## 3.62.0

### 轻量无依赖指标框架 `metrics::`（`metrics.h`，不引入 OpenTelemetry）

- **预注册句柄**：`Registry` 构造时自动注册四类核心指标（连接 created/active/closed/failed/timeouts，
  传输 tx/rx bytes+packets、RTT/jitter 直方图、retransmits/packet_loss/queue_depth，缓存
  hits/misses/evictions/resident_bytes，打洞 STUN 请求、候选对成功/失败、检查耗时直方图、relay 降级），
  业务可用 `AddCounter/AddGauge/AddHistogram` 扩展；重名、空名或非法直方图 bounds 返回 nullptr。
  `Counter::Inc/Add`、`Gauge::Set/Add/Inc/Dec` 均为预注册句柄上的无锁原子操作；`Histogram::Observe`
  用固定桶数组 + 原子计数与 CAS 浮点求和，热路径无 map 查找、无全局锁、无堆分配。
- **Reporter**：后台线程按 `interval` 批量构造 `ReportBatch`（可设 `delta=true` 上报自上次以来的
  差量，counter 回绕按当前值处理；gauge 恒为当前值；支持 `ReportNow` 同步补报与 `Stop` 回收线程）；
  采样由业务 `SamplePolicy` 决定，内置 `sampling::All/None/Probability/MaxKeys`，库不强制采样，
  不内置网络发送/重试，也不引入 OTel/Prometheus 依赖。
- **编译开关与零开销**：`UVPP_METRICS` 默认 ON；OFF 时对外公开 `UVPP_HAS_METRICS=0`，
  `Counter/Gauge/Histogram` 的热路径方法全部退化为内联空操作，不改变业务错误码。
- **测试与示例**：新增 `metrics.core_four_domains_aggregate_events_and_snapshot`、
  `metrics.deltas_and_cumulative_snapshots_are_exact`、`metrics.periodic_reporter_batches_and_stop_are_clean`、
  `metrics.sampling_policy_is_controlled_by_business`、
  `metrics.concurrent_hot_path_operations_are_exact_and_lock_free` 共 5 条；`examples/metrics_report.cc`；
  基准 `benchmarks/metrics_overhead.cc`。默认构型 705 / 85 组，QUIC 构型 726 / 86 组。

## 3.61.0

### 统一日志抽象 `log::Logger` / `log::Sink` 与可选 Mars xlog 适配（`log.h`）

- **日志抽象**：`log::Level{kTrace,kDebug,kInfo,kWarn,kError,kFatal}`、`Record{level,timestamp_ns,thread_id,tag,message}`；
  抽象 `Sink::Write(const Record&) noexcept`。`Logger` 以原子级别与原子指针持有 Sink，`SetSink/SetLevel`
  线程安全，`written/filtered/no_sink/failed` 计数；`Log/Trace/Debug/Info/Warn/Error/Fatal` 写失败只计数、
  不抛异常、不改变业务错误码。`Default()` 返回进程默认 Logger，`log::Info/Warn/...` 便捷函数路由到它；
  内置 `MemorySink` 便于测试与示例，外部业务可注入任意自定义 `log::Sink` 替换后端而调用点不变。
- **Mars xlog 可选组件**：`log::MarsXlog` 实现 `log::Sink`（PIMPL，`Create(Options)` 返回 `Result`），
  选项含目录/前缀、异步/同步、压缩级别、单文件大小、存活期、控制台开关；通过 Mars 的
  `NewXloggerInstance/XloggerWrite/Flush/ReleaseXloggerInstance`、`XLogConfig`、`XLoggerInfo`
  复用其 mmap 环形缓冲、压缩与崩溃保日志能力。仅 `-DUVPP_LOG_MARS_XLOG=ON`（默认 OFF）时编译适配分支并
  按 `UVPP_MARS_XLOG_ROOT`/`UVPP_MARS_XLOG_LIBRARY` 查找头与 `xlog/marsxlog` 库；关闭时 `MarsXlog::available()`
  为 false、`Create` 返回 `UV_ENOTSUP`、`Write` 返回 `UV_ENOTSUP`，核心零新增依赖、二进制无 Mars 符号。
- **测试与示例**：新增 `log.levels_filter_and_stats`、
  `log.custom_sink_replaces_backend_without_changing_call_sites`、
  `log.default_logger_free_functions_route_to_sink`、
  `log.mars_xlog_component_is_optional_and_off_by_default` 共 4 条；`examples/logging.cc`。
  默认构型 700 / 84 组，QUIC 构型 721 / 85 组。
- 顺带修复 `-O0` 构型暴露的问题：`src/path_mtu.cc` 中 Windows/BSD 分支的 `on` 在 Linux 构型下未使用的编译警告；
  `tests/test_http_server.cc` 中临时 lambda 协程闭包提前析构、`tests/test_signaling.cc` 中协程按 `const std::string&`
  引用临时字符串、`tests/test_datagram.cc` 异步发送尚未全部到达就断言计数这三处测试生命周期/同步问题。

## 3.60.0

### 跨节点 trace-id、loop 阻塞看门狗与测试专用故障注入（`trace.h` / `stall.h`）

- **`trace::TraceId`**：128 位链路追踪 ID（32 位小写 hex），`Generate()` 用系统随机源生成、
  失败退化为单调时钟 + 进程内计数；`Parse` 严格校验长度与十六进制字符并返回错误码。`Inject`/
  `Extract` 通过固定头 `x-uvpp-trace-id` 跨节点透传，`WriteField`/`ReadField` 用 TLV tag `0x7F`
  写入/读取，缺失或非法值按无 trace 处理；线程局部 `Current/SetCurrent` + RAII `Scope` 维护当前
  上下文，`trace::Recorder` 线程安全保存事件并按 trace 过滤，支持 A→B→C 三段日志同一 ID 关联。
- **`stall::Watchdog`**：每 loop 定时器推进心跳时间戳，后台线程按 `poll_interval/2` 检查间隔；
  超过 `stall_threshold` 即记录 `stalls/max_gap_ns/last_gap_ns` 并仅首次回调 `AlertCallback`，
  恢复后重新武装；`Stop` 投递到 loop 线程停止定时器并回收心跳线程。`Loop::Metrics` 新增
  `live_coroutines`，由 `Loop::LiveCoroutines()` 提供无栈协程帧存活计数，阻塞报警时一并带出。
- **仅测试的 chaos 注入**：`tests/chaos.h` 提供确定性（seed 可复现）drop/duplicate/corrupt/delay
  规则与账目 `Outcome`，只编译进测试二进制，不影响库产物。
- **测试与示例**：新增 `trace.id_generation_parse_and_carrier_round_trip`、
  `trace.three_nodes_log_same_trace_id_across_headers_and_tlv`、
  `stall.watchdog_alerts_when_loop_thread_is_blocked`、
  `stall.loop_metrics_reports_live_coroutine_frames`、
  `chaos.deterministic_faults_are_reproducible_and_bounded` 共 5 条；`examples/trace_watchdog.cc`。
  默认构型 696 / 83 组，QUIC 构型 717 / 84 组。

## 3.59.0

### http::Pool 有界连接池与 net::PathMtu 路径 MTU 探测（`http_pool.h` / `path_mtu.h`）

- **`http::Pool`**：薄封装 `http::Client`，按 origin 分桶维护同时在途请求上限
  （`max_per_origin` / `max_total`），满额时通过 `Semaphore` FIFO 排队而不是无限建连；提供
  `Get/Head/Post/Put/Del/Do`、`Prewarm(url, count)`（预热含 TLS 握手的空闲连接）、`CloseIdle()`、
  `IdleConnections()`；`stats()` 暴露 requests/completed/failed/reused/queued_waits/prewarm_dials/
  prewarm_failed/in_flight/idle_connections/new_connections，`Origins()` 暴露各 origin 的
  in_flight/limit/idle/completed/reused。底层 `http::Client` 新增 `Prewarm`、
  `IdleConnections(origin)` 与 `ConnectionsCreated()`。
- **`net::PathMtu`**：DF 探测控制器，起始 MTU 探测失败立即按 `step` 阶梯下调 `current_mtu()`
  并置 `blackhole_detected`，成功后确认 `confirmed_mtu` 并收敛；探测仅在业务空闲
  `idle_gate_nanos` 且距上次探测 `probe_interval_nanos` 时由 `NextProbe` 放行，否则返回 nullopt
  并累计 `idle_deferred`。`SetDontFragment(Udp&, bool)` 设置 DF（Linux IP_MTU_DISCOVER /
  BSD IP_DONTFRAG / Windows IP_DONTFRAGMENT，不支持返回 `UV_ENOTSUP`）；`PathMtu::Apply(KcpStream&)`
  调用新增的 `KcpStream::SetMtu/Mtu` 动态收敛 KCP 报文大小。
- **测试与示例**：新增 `http_server.pool_limits_queues_prewarms_and_reuses`、
  `path_mtu.stepped_fallback_1500_to_1420_and_idle_gate`、`path_mtu.floor_min_mtu_converges_after_failure`、
  `path_mtu.apply_to_kcp_stream_and_set_dont_fragment` 共 4 条；`examples/http_pool.cc`。
  默认构型 691 / 79 组，QUIC 构型 712 / 80 组。

## 3.58.0

### 片级加权发送队列与 pacing、未知报文限速 + CookieGuard、LoopPool 角色与可选亲和（`throttle.h` / `p2p.h` / `loop_pool.h`）

- **`throttle::WeightedQueue`**：WFQ 虚拟完成时间片级调度（权重默认 kHigh:kNormal:kBackground =
  4:1:1），`Push` 入队零拷贝 `BufferChain` 并以 `max_queued_bytes` 硬上限拒绝 `UV_ENOBUFS`；
  `TryPop`/`NanosUntilNext` 可选发送 pacing（令牌桶按整片字节放行，额度不足返回 false 且队列不变，
  `pacing_waits` 计数）；`TakeStats` 暴露各档出队片数/字节、入队片数、队列上限拒绝与 pacing 等待。
- **未知报文限速与 CookieGuard**：`p2p::Socket` 对未知/被拒报文使用独立令牌桶
  （`unknown_rate_per_second`/`unknown_burst`，默认 2000/s 突发 500），永不触碰 STUN/KCP 会话流量；
  新增 `unknown_rate_limited` 统计（同时保留 `unknown` 计数不破坏分派守恒）。`p2p::CookieGuard`
  提供无状态 16 字节 cookie（随机密钥 + 对端地址 + 时间窗口 SHA-256 截断），时间窗口轮换只接受当前
  及前 `previous_windows` 个窗口，`RequiresProbe` 按大响应阈值与 3 倍放大系数判断是否先探测。
- **LoopPool 角色与亲和**：`LoopRole{kIo,kCompute,kAuxiliary}` 与 `Options::roles`（空 = 全 kIo，
  长度不符创建失败 `UV_EINVAL`），`RoleOf`/`ForRole`/`CountRole`；`Options::cpu_affinity` 与
  `affinity_cpus`（空默认按 worker 下标，-1 不绑定），worker 启动后在自身线程调用
  `uv_thread_setaffinity`，失败只累计 `AffinityReport{failed,last_error}` 告警，`Start()` 仍返回 0。
- **测试与示例**：新增 `throttle.weighted_queue_ratio_and_no_starvation`、
  `throttle.weighted_queue_rejects_over_cap_and_paces`、
  `loop_pool.role_labels_and_affinity_failure_is_warning_only`、
  `p2p.unknown_flood_is_rate_limited_without_touching_legal_traffic`、
  `p2p.cookie_guard_amplification_threshold_rotation` 共 5 条；`examples/weighted_queue.cc`。
  默认构型 687 / 79 组，QUIC 构型 708 / 80 组。

## 3.57.0

### BufferChain 零拷贝链式缓冲、内存池水位与 PCDN 接收窗口背压（`buffer.h` / `p2p_mux.h`）

- **`BufferChain`**：对引用计数 `ByteBuffer` 的零拷贝分段视图，保存每段 `(buffer, offset, length)`，
  `Append`/切片追加共享所有权；`BuildIoVec()` 产出 libuv `uv_buf_t` 散列/聚合布局，`Views()` 产出
  `WriteV` 连续视图，`Consume()` 游标推进不拷贝，`CopyTo()`/`Flatten()` 按需物化；`Stream::WriteChain()`
  逐段 `WriteShared()` 保持零拷贝，与逐段写字节等价。
- **池水位统计**：`ByteBufferPool::Stats` 新增 `in_use_buffers/in_use_bytes/peak_in_use_bytes/cached_bytes/
  watermark_events/watermark_bytes`；`SetWatermark(high, low)`、`OverWatermark()`、`InUseBytes()`、
  `InUseBuffers()`；活跃缓冲越过 high 升水位并记事件、回落到 low 才解除，`Trim()` 同步清空缓存字节账。
- **PCDN 多流窗口背压**：`p2p::Mux` 新增 `PauseReceive(stream)` / `ResumeReceive(stream)` /
  `ReceivePaused` / `PendingWindow`；暂停期间 `Read()` 消耗的数据记入待宣布额度但不发 `kWindow`，
  对端发送额度耗尽时 `Write()` 返回 0 停止发片（上游降速）；恢复时一次聚合补发 `kWindow`。
  统计新增 `window_updates_sent` / `window_updates_received`。
- **测试与示例**：新增 `buffer.chain_views_slices_iovec_and_consume`、
  `buffer.pool_watermark_tracks_live_bytes_and_clears_on_low`、`stream.write_chain_matches_segment_writes_byte_for_byte`、
  `p2p_mux.receive_pause_withholds_window_updates_until_resumed` 共 4 条；`examples/buffer_chain.cc`。
  默认构型 682 / 79 组，QUIC 构型 703 / 80 组。

## 3.56.0

### TLS 证书生命周期与信令密钥轮转（`tls.h` / `signaling.h`）

- **证书生命周期**：`TlsOptions` 新增 `expiry_warning_days`、`cipher_list`（TLS 1.2 及以下）与
  `ciphersuites`（TLS 1.3）；`TlsContext::NotAfterUnix()` 解析默认叶子证书到期时间，
  `ExpiresWithin(days, now)` / `ExpiringSoon(now)` 提供可注入时钟的过期预警；非法或弱套件配置在
  `Create()` / `SetCipherSuites()` 返回 `UV_EPROTO` 并拒绝构造（不再静默放行）。
- **SNI 多证书**：`TlsContext::AddCertificatePem(server_name, cert, key)` 登记精确主机名或 `*.` 通配证书，
  握手时由证书回调按客户端 SNI 选择，未命中回退默认证书；证书与私钥配对在登记时校验。
- **TLS context 轮换**：服务端接受新连接时读取新的 `TlsContext`，已建立连接仍持有旧 context 继续正常收发；
  过期预警可基于 `NotAfterUnix()` 驱动指标/告警。
- **应用层帧加密 + `kRekey`**：`ServerOptions/ClientOptions::cipher_key`（32 字节）启用 AES-256-GCM
  帧加密，方向密钥由 HMAC-SHA256 派生，nonce 为每方向计数器，AAD 绑定帧头；启用加密时明文帧或未启用
  时密文帧一律 `UV_EPROTO`。新增 `MessageType::kRekey`、`Rekey{key_id,key,ack}`、`flags::kEncrypted`、
  `Server::Rekey()` 与 `Session/Client::key_id()`。服务端轮转时保留上一把 key 仅用于解密过渡期在途帧，
  收到客户端新 key ack 后立即丢弃，防止降级；加解密计数器仅在认证成功后递增。
- **测试与示例**：新增 4 条 TLS 用例（NotAfter/过期预警、SNI 精确/通配、套件白名单、轮换老连接不断）与
  2 条 signaling 用例（加密帧与连续两次 rekey、密钥不匹配拒绝连接）；`examples/tls_rotation.cc`。
  默认构型 678 / 79 组，QUIC 构型 699 / 80 组。

## 3.55.0

### 配置快照与能力协商（`config.h` / `signaling.h`）

- **`config::Snapshot`**：不可变配置快照，携带 `version`、`gray` 与字符串 `values`；TLV 规范编码 +
  末尾 8 字节小端 FNV-1a 校验和，`Parse()` 对校验和失败/截断/畸形一律返回 `UV_EPROTO`。
- **`config::SnapshotStore`**：`Apply()` 校验通过且版本严格递增才原子替换当前快照，失败保持上一版并
  计入 `Rejected()`；`Rollback()` 回到历史上一版（无历史 `UV_ENOENT`）；`Current()` 可在读侧并发调用。
- **灰度表达式**：`MatchGray()` / `Snapshot::Matches()` 支持 tag 存在性、`key=value`、`!`、`&&`、`||`
  与括号，`*`/空串恒真，语法错误按不匹配处理。
- **`signaling` caps 扩展**：新增 `tags::kCapsTlv` 嵌套 TLV 子字段（`caps_tags::kFec/kPush/kQuic/kMetrics`）；
  保留 legacy `kCaps` 位图使老端忽略未知 tag 并自动降级；未知 caps 子字段按 `Caps::extra` 原字节透传。
- **协商与可观测**：服务端 `Greet` 计算 `hello.caps ∩ server.options.caps`，`hello_ok.caps` 下发协商
  结果，并通过 `Session::capabilities()` 暴露给业务。
- **测试与示例**：新增 `tests/test_config.cc` 4 条 + `signaling.capabilities_negotiated_and_exposed` 1 条；
  `examples/config_rollout.cc` 演示热更新、灰度与回滚。默认构型 672 / 79 组，QUIC 构型 693 / 80 组。

## 3.53.0

### 取消原因传播、资源回收计数与协程帧自动审计（`cancel.h` / `resource.h`）

- **`CancelCause`**：`CancelSource::Cancel(reason=0, text=nullptr)`、`CancelToken::reason()/cause()`；
  默认原因 `UV_ECANCELED`，首次取消原因获胜；`Derived()` 子源继承父源的完整原因；无 loop 的取消源
  也同步传播 hooks。`Deadline` 标记 `UV_ETIMEDOUT/"deadline"`，`ErrGroup` 传播首个成员错误码。
- **资源审计**：`resource::Snapshot` 新增 `acquired`/`released` 累计计数；`LiveTags(kind)` 与
  `Inspect()` 返回存活 tag 及数量、未归属余量，用于孤儿/泄漏巡检。
- **自动源头**：`Loop` 的协程帧登记/注销/销毁清场路径自动 `Acquire/Release(kCoroutine)`；
  `Registry::Global().Current(kCoroutine)` 可直接观测在飞协程。
- **测试**：新增 `tests/test_cancel_resource.cc` 6 条；默认构型 667 用例 / 79 组，QUIC 构型 688 /
  80 组。

## 3.52.0

### `transport_router.h` / `metric_sink.h` / `connection_state.h` / `bandwidth_estimator.h`

- **`transport::Router`**：统一 `Stream` 拨号入口，支持 TCP/KCP/QUIC 路由、`order` 与显式
  `routes`、每路由重试、`fallback` 开关、`trail` 诊断与 `stats`（attempts/successes/failures/
  fallbacks）。QUIC 仅在 `UVPP_HAS_QUIC` 下接入，关闭时回退；`fallback=false` 首败即停。
- **连接状态与钩子**：`ConnectionState` / `ConnectionStateTracker` / `OnStateChange`，`RouterStream`
  在 EOF、Shutdown、Close、WaitClosed 时推进 `Closing→Closed`；状态变化回调在 loop 线程触发。
- **指标接口**：`metrics::MetricSink`（counter/gauge/histogram/event）+ `NullMetricSink`；
  Router 上报 `transport.dial.attempts/success/failures`、`transport.bytes_written`、`transport.closed`。
- **带宽估算与链路回调**：`BandwidthEstimator` send/stall/ack 三段式估算（bits/s，max-filter 窗口、
  样本过期、app-limited 标记、`SetOnSample`）；`LinkQuality::SetOnSnapshot` 推送快照。
- **部署与联调**：`docs/DEPLOYMENT.md` 覆盖构建安装、systemd/ulimit/sysctl、路由降级、`tc netem`
  弱网矩阵、goodput/P95/P99/CPU/Jain 口径与故障排查；本机权限不足处已如实标注。
- **测试与示例**：`tests/test_transport_router.cc` 7 条用例，`examples/router_fallback.cc`；
  默认构型 661 用例 / 78 组，QUIC 构型 682 用例 / 79 组，37 个示例 exit 0，外部 consumer 通过。

## 3.51.0

### `uvpp/probe.h`：`probe::Prober` 拨测诊断（TCP/UDP/DNS/TLS/HTTP + 可选 ICMP 能力探测）

- **统一模型**：`probe::Options`（timeout / attempts / payload_bytes / service / verify_peer / ca_pem /
  共享 `throttle::Limiter`）、`probe::Report`（耗时、RTT min/avg/max、sent/received/lost、bytes、
  http_status、`capability_unavailable`、detail）与 `probe::Kind`；`Prober::Create(loop, options)` 校验参数。
- **五类探针**：`Tcp` 实测 TCP 建连耗时；`Udp` 按次数发包统计丢包与 RTT；`Dns` 走 `Resolver + Lookup`
  返回地址数；`Tls` 做 TCP+TLS 握手（CA/SNI/ALPN）；`Http` 返回状态码与 body 字节数，4xx/5xx 置
  `ok=false`。所有探针在发车前从 `throttle::Limiter` 的 `Priority::kBackground` 档取预算，额度不足
  时按 `NanosUntil` 退避并响应取消，不抢占前台流量。
- **ICMP/Tracert 能力探测**：默认关闭；`DetectCapabilities()` 报告 raw socket 权限/编译开关原因，
  `Icmp`/`Tracert` 在不可用时返回 `UV_ENOTSUP` 且 `capability_unavailable=true`。
- **测试与示例**：`tests/test_probe.cc` 7 条 `probe.*` 用例（TCP+background 配额、UDP 三包 RTT、
  DNS localhost、TLS 受信 CA、HTTP 200/404、ICMP 能力不可用），`examples/probe_diag.cc`；
  默认构型 654 用例 / 77 组，QUIC 构型 675 用例 / 78 组，36 个示例 exit 0。

## 3.50.0

### `uvpp/quic.h`：`quic::Client/Server/Session`（封装 msquic，`UVPP_QUIC` 默认关）

QUIC 不是 `Stream` 的装饰器（多路复用、连接迁移、0-RTT 都是连接级语义），所以按独立模块交付：
`-DUVPP_QUIC=ON` 打开，`UVPP_HAS_QUIC` 为 `PUBLIC` 宏，默认关时核心仍零第三方依赖。
`-DUVPP_MSQUIC_ROOT=<prefix>` 指向 `msquic.h` 与 `libmsquic`；安装导出里带上 `msquic::msquic`
IMPORTED 目标，consumer 的 `find_package(uvpp 3.50)` 照常可用。

- **形状对齐 `tcp::`**：`Server::Listen(loop, endpoint, handler, options)` + `Serve()` +
  `Shutdown()` 返回 `StopReport`；`Client::Create(loop, options)` + `Dial` / `DialEndpoint` 返回
  `quic::Session`，`Session` 实现 `Stream`（`Read/WriteV/WriteShared/Drain/Shutdown/Close`），
  协议代码只拿 `Stream&` 即可原样跑在 QUIC 上。证书/私钥走文件（msquic 只从文件加载），ALPN 两端匹配，
  `verify_peer` 可用 CA 文件校验（测试内嵌 EC P-256 自签证书写 `/tmp`）。
- **发送缓冲契约**：msquic `StreamSend` 不拷贝字节，描述符与数据必须活到 `SEND_COMPLETE`。
  `Outgoing{QUIC_BUFFER, shared_ptr<const void> keep}` 堆分配进 `send_keeps` 保活，
  `WriteV` 合并进 `shared_ptr<std::string>`，`WriteShared` 直接交出 `ByteBuffer` 所有权；
  `OnSendComplete` / `OnShutdownComplete` 同步回收（否则 ASan 报 `global-buffer-overflow`）。
- **LoopGate 生命周期闸门**：msquic 回调在自有工作线程上、且 `Loop` 销毁后仍可能到来。每个 loop 一个
  `LoopGate`（`detail::LoopChild`），`Hop(gate, fn)` 经 `Loop::Post` 回 loop 线程；loop 先死则回调走
  纯 teardown 内联路径、不再触碰已释放的 loop。**死 gate 绝不复用**：`Loop*` 地址会被新 loop
  复用，而旧连接 teardown 仍钉着旧 gate，若不检查 `Alive()` 新 loop 的所有回调都会被吞（dial 永久挂起）。
- **Close 语义**：`Shutdown()` 是 FIN（等 `SEND_SHUTDOWN_COMPLETE` 返回）；`Close()` 若对端已 FIN
  （通用 `Stream` handler “读完就 Close”）则用 `GRACEFUL` 发 FIN 让对端读到干净 EOF，否则 `ABORT`
  发 `RESET_STREAM`。客户端会话即使 stream 已 `SHUTDOWN_COMPLETE`（`local_closed=true`）也必须
  `ConnectionShutdown` 连接，否则服务端连接要等 idle timeout 才回收。
- **细节修正**：`Read` 错误优先级（`peer_aborted` 的 `UV_ECONNRESET` 不被后续 `SHUTDOWN_COMPLETE`
  盖成 `UV_EOF`）；握手超时的派生 token `UV_ECANCELED` 映射为 `UV_ETIMEDOUT`（调用方自己的 token
  才是 `UV_ECANCELED`）；`plaintext()` 回读 `QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION` 的真实协商结果
  （msquic 仅两端都开才明文，单侧保持加密）；`connection_count()` 用 `connections` 而非 `sessions`。
- **测试与示例**：`tests/test_quic.cc` 21 条 `quic.*` 用例（回显/空流/`WriteV`+`WriteShared`/4 MiB
  下载与背压/主机名拨号/ALPN 不匹配/静默端口握手超时/取消/明文双端协商/CA 校验证书/优雅与强制停/
  并发读 `UV_EBUSY`/对端 RESET `UV_ECONNRESET`/连接上限/跨线程关闭/关停后写/对端 FIN 后 Close 干净 EOF/
  参数校验），`examples/quic_echo.cc`；QUIC 构型全量 **668 用例 / 77 组**（非 QUIC 构型 647），
  ASan 下 `quic.*` 21/21 通过、全 35 个示例 exit 0。

### `docs/QUIC-EVAL.md`：msquic / xquic / tquic 三栈加密与明文实测，3.50 维持封装 msquic

- 同一台 2 vCPU 主机、同一个用户态 UDP 损伤代理（时延/抖动/丢包/限速），统一 CUBIC，
  4 MiB 下载 ×3 次中位数 + 100 次 16 B 顺序请求；覆盖加密与 1-RTT 明文；原始数据与脚本在
  `benchmarks/quic_eval/`。结论：性能同一档，xquic 无 Windows 支持淘汰，tquic 的默认 pacing 与
  明文路径各有问题，v3.50 按原计划只封装 msquic；`quic::Options::allow_plaintext` 仅作基准开关。
- `docs/PLAN-PCDN.md`（§1.2、§2.8、§4 3.50 行）与 `docs/DESIGN.md` §17.58/§17.59 同步选型与实现结论。

## 3.49.0

### `uvpp/ice.h`：中继数据面接线、ICE-Lite、`Restart()`、每对失败预算

3.48 只交出了 relay 候选——登记得到、却打不出去（检查从 host socket 发出，服务器一看源端口
不对就丢）。v3.49 让中继真正成为一条可连通的数据面，同时补上长会话必需的 Lite、重协商与
探测限速。

- **检查必须从分配自己的五元组出去**：`DoTransaction` 多了一个 `local` 候选参数，
  `local.type == kRelay` 时改走 `RelayAllocator::SendViaRelay(peer, wire, token)`
  （内部先 `CreatePermission` 再 `Send indication`；`turn::Allocator` 缓存已授权的对端，
  同一对端只申请一次权限），否则才是 `socket->SendTo`。`Stats::relay_checks` 单独计数。
- **数据面同样按选中对走**：`Agent::Send` 在 `selected_pair.local.type == kRelay` 时
  调 `RelayAllocator::TrySendViaRelay(peer, data)`（同步、返回 int），计 `relay_data_sent`。
  入站方向由 `RelayReader` 协程循环 `ReceiveViaRelay` 拿回 `ice::Packet`，复用 `OnDatagram`
  同一条分派（计数 `relay_data_received`）。
- **分配器没有数据面就明说**：`RelayAllocator` 的三个新虚函数都有默认实现（`UV_ENOTSUP`）。
  `BuildPairs` 只在 `relay == nullptr` 或数据面被标成不可用（发送遇 `UV_ENOTSUP`）时才跳过
  relay 对并计 `relay_pairs_skipped`；能发就照常建对、照常检查，`relay_pairs_skipped == 0`。
- **ICE-Lite（`Role::kLite`）**：只应答、不发检查、不提名，也不做角色冲突——受控方收到
  `USE-CANDIDATE` 就认选中。`HandleRequest` 的提名分支从 `role == kControlled` 放宽为
  `kControlled || kLite`。Lite 侧 `checks_sent == 0`、`requests_answered > 0`。
- **`Restart()`**：同一 `Agent` 换一轮凭证（新 ufrag/password）、丢光已选对与失败计数、
  **保留对端候选**、本地候选只留 relay 后重收集（拿不到 relay 分配就收集 host）。
  没有对端凭证时返 `UV_EINVAL`（连对方是谁都不知道，重协商没有意义）。
- **每对失败预算 + 全局检查速率**：`AgentOptions::max_pair_failures`（默认 2）——
  同一对连续失败到这个数就从候选里剔除，`max_checks_per_second`（默认 50）把
  相邻检查的间隔下限卡在 `max(ta, 1000/rate)`。NAT 上大量"死对"不会把检查风暴
  拖成 O(N²) 的 UDP 洪流。

### `uvpp/turn.h`：数据面接口 + 控制面/数据面统一分派

- `Client::SendNow(peer, payload)` 是同步核心：有通道走 ChannelData、没通道发 Send
  indication，返回 0 表示已交给内核；`Send()` 退化成"校验取消 + 调 `SendNow`"。
  `Allocator::SendViaRelay` 就是"先 `IsPermitted`、没有就 `CreatePermission`，再 `SendNow`"，
  `TrySendViaRelay` 在权限还没批下来时如实返回 `UV_ENOTSUP`（不偷偷阻塞）。
- **控制面与数据面不再互相抢包**：TURN 响应、ChannelData、Data indication 走同一个五元组。
  现在 `Client` 里有一个按需启动的"泵"（有请求或 `Receive` 在等时才读 socket）——
  `Dispatch` 按报文形状分派：事务响应 → 登记的事务，通道数据/数据指示 → 数据收件箱。
  所以一边挂着 `Receive` 一边发 `CreatePermission` 不会把对方的响应吃掉，这也是
  `RelayReader` 能长期挂在 `ReceiveViaRelay` 上的前提。
- 等待者计数归零时**不立刻停泵**：停泵动作推到本 tick 末尾（`Loop::Post`），连续 `Receive`
  复用同一个泵；最后一个引用放掉后泵自己随 `Impl` 的 `shared_ptr` 消失，不留孤儿协程。
- `stun::Client::EnsureSocket(family)`：给"自己要上 socket 收发"的调用方用（`turn::Client`
  的请求重发就是这样做的）。

### 两处踩过的坑（写进代码注释）

- `Udp::TrySend` **成功时返回字节数（正数）**，失败才是负错误码。判 `!= 0` 会把每一次
  成功发送都当成错误——假中继链路上的用例就是这么超时 20 秒的；所有数据面都判 `< 0`。
- 投递响应会就地唤醒等它的协程，那个协程返回时会把事务从 `waiting` 里摘掉。分派时必须先
  把 `shared_ptr<Channel>` 取出来再 `TrySend`，否则等于在对象自己的成员函数里把它析构掉
  （ASan 报 heap-use-after-free，不报的时候就是段错误）。

### 验证

- 新增 `tests/test_ice_relay.cc` 5 条：两 Agent 经中继链路端到端双向收发（`chosen.local.type==kRelay`、
  `relay_checks>0`、`checks_sent==relay_checks`、`relay_pairs_skipped==0`、`relay_data_sent==1`、
  `relay_data_received==1`）；只实现 `AllocateRelay` 的分配器 → `relay_ready()` 变 false、
  `Connect` 返 `UV_ENOENT`、`relay_pairs_skipped==1`；ICE-Lite 侧只应答不检查；`Restart()`
  换凭证、保留远程候选、重收集本地且无远程凭证返 `UV_EINVAL`；死对预算（首次 `UV_ETIMEDOUT`，
  二次仍超时但 `checks_sent` 不再增长）。
- `tests/test_turn.cc` 第 6 条改写：`turn::Allocator` 喂 `GatherRelay` → `Connect` 超时但
  服务器上 `permission_requests == 1`、`indications >= 1`、`relay_checks == indications`、
  `relay_pairs_skipped == 0`、`relay_ready()`。
- 断言基线：**647 用例 / 76 组**（默认构型 583），ASan 647/0/0，34 示例全绿，consumer 打印
  `uvpp 3.49.0, protocol 1`。

## 3.48.0

### `uvpp/turn.h`：TURN 客户端（RFC 5766 控制面 + 通道数据面）

此前 `ice::` 只认 host 与 srflx：对称型 NAT 后面的两端永远握不上手，因为双方看到的外部端口
都是"只对某个服务器有效"的。v3.48 补上中继这条路——但也只补客户端，服务端不做。

- **挑战不是错误，是流程**：第一次 Allocate 故意不带凭证（此时还不知道 realm/nonce），
  收到 401 后从 `ERROR-CODE`/`REALM`/`NONCE` 里学到参数，**用同一个事务号重发一次**并签名。
  换事务号会让服务器把第二次当成新请求，nonce 的有效性判定也跟着变——这是很多客户端的第一个坑。
- **签名只签一次**：`Sign()` 先把 USERNAME/REALM/NONCE/MESSAGE-INTEGRITY 统统摘掉再按序追加，
  否则重发时属性会叠成两份，HMAC 覆盖范围里就多了不该有的字节。
- **方法号只占低 4 位**：`TypeOf`/`MethodOf` 用 `0x000F` 掩码，类位 C0/C1 落在 bit4 与 bit8。
  用 `0x0FFF` 会在 indication（如 `0x0013`）上把类位当方法位读出来（读成 19 而不是 Allocate）。
- **ChannelData 的头不是 STUN**：4 字节（通道号 2 + 长度 2），通道号落在 `0x4000–0x7FFF`，
  与 STUN 的类型字段天然不重叠，所以 `Receive()` 先按这个前缀分流，再退回 `Message::Decode`。
  通道绑定后每条数据省掉 36 字节的 STUN 头，这是通道存在的唯一理由。
- **通道与对端是双向一对一**：`BindChannel` 会同时清掉"同对端的旧通道"和"同通道号的旧对端"，
  否则一个过期映射会把别人的数据投到错的 peer 上。
- **`Send` 有两条路**：有通道走 ChannelData（无应答，只保证交给内核），没有通道才发 Send
  indication。二者都不确认送达——TURN 的数据面本来就没有确认，可靠性是上层的事。
- **`Receive` 会跳过迟到的控制响应**：并发请求时服务器的应答可能晚于数据到达，
  那些包不是数据，不能当数据交给调用方。
- **`Deallocate` 就是 `Refresh(lifetime=0)`**，撤销之后 `allocation()` 变成空；
  `RenewalInterval()` 返回寿命的一半，这才是应该续约的时刻（等到 0 再续必然掉线）。
- **中继地址只有服务器说了算**：`XOR-RELAYED-ADDRESS` 是服务器分配的，客户端不做任何推测；
  `XOR-MAPPED-ADDRESS` 顺带拿回来当 srflx 用。
- **错误码要翻译**：486(Allocation Quota Reached)/508(Insufficient Capacity) → `UV_ENOSPC`，
  5xx → `UV_EIO`，其余 4xx → `UV_EACCES`。把 486 报成 "permission denied" 会让人查错方向。

### `uvpp/ice.h`：`RelayAllocator` 与中继候选

- `ice::RelayAllocator` 是一个只有一个纯虚函数的接口，`GatherRelay()` 拿它取一个候选；
  `turn::Allocator` 就是它的一个实现（复用已有分配，不重复申请——同一五元组申请第二条会被 437 拒）。
- **本版只为 relay 候选登记、不为它建 pair**：relay 候选必须从"中继分配自己的那个 socket"
  上打，而 `Agent` 现在还只有一个 socket。硬着头皮建对只会让每一对都白等一轮超时，
  所以 `BuildPairs` 明确跳过并计入 `Stats::relay_pairs_skipped`——静默少一半 pair 比报错更难看。
- 完整的 relay 数据面接线（用分配的 socket 收发、permission 生命周期）留到 3.49。

6 条用例覆盖：方法号/类位全组合往返（`0x0016` 这类 indication 不串味）、ChannelData 分帧
（正常/空载荷/不足 4 字节/通道号越界/长度越界）、完整一轮（401→Allocate→Permission→
ChannelBind→ChannelData 收发→Refresh→Deallocate，并断言对端地址不是服务器地址）、
口令错误必须 `UV_EACCES` 且 `last_error_code==401`、无通道时退化为 Send indication、
`turn::Allocator` 喂给 `ice::Agent::GatherRelay` 后候选字段齐全且 `relay_pairs_skipped==1`。

## 3.47.0

### `uvpp/stun.h`：MESSAGE-INTEGRITY、FINGERPRINT 重算、主备重传

STUN 之前是"能编能解但不可信"：任何人都能伪造一个 `XOR-MAPPED-ADDRESS` 骗过客户端，
服务器也没法确认应答不是中间人编的。v3.47 把 RFC 5389 §15 的完整性补上，并把
"一个目标重发 N 次"升级成"一串目标按主备顺序打死再换"。

- **两种算法都实现**：`0x0008`(HMAC-SHA1) 与 `0x001C`(HMAC-SHA256，RFC 8489 不做截断)。
  `IntegrityAlgorithm` 是显式参数而不是"自动猜"——猜错就等于没验。
- **先定长、再算摘要**：`Encode()` 是 const 且不知道密钥，而 HMAC 的输入要求头部 `length`
  **已经算上 MESSAGE-INTEGRITY 自己**。所以 `SetMessageIntegrity` 的顺序是：摘掉旧的 MI 与
  FINGERPRINT → 组装属性区 → 算出含 MI 的 `length` → 拼 20 字节头 + 属性区做 HMAC → 追加 MI
  → 若原来有 FINGERPRINT 则按新长度**重算并放回最后**。这个顺序是唯一能"一次成功"的。
- **FINGERPRINT 必须留在最后一个**：中继与防火墙会把"指纹不在尾部"的报文当畸形丢掉。
  重算用的 CRC-32 是库内自带的查表实现（`src/stun.cc` 匿名命名空间），与 RFC 5769 的
  样例逐字节对齐。
- **校验按"到 MI 结尾"重算 length**：报文里的 `length` 可能把 FINGERPRINT 与别的尾随属性
  也算进去了，而 HMAC 的覆盖范围只到 MI 结束。`VerifyIntegrity` 拿**原始字节**（`Decode` 之后
  那个数字已经不存在了），把属性区扫一遍找 MI（两种都在时优先 SHA-256），再用调整后的长度
  重算 HMAC。
- **摘要比较是常量时间**：逐字节 early-return 会把"前几个字节对了"泄漏给对端。
- **长期凭证就是 MD5(username:realm:password)**，输出 16 字节二进制（不是 hex）——
  `LongTermSecret()` 返回它，直接喂给 `IntegrityKey::secret`。RFC 5769 §2.4 的中日文用户名
  样例（含 SASLprep 之后的口令）验得过，说明 MD5 的输入拼对了。
- **主备重传不是轮询**：`FailoverOptions` 让**同一个服务器**先被打死（`attempts_per_server` 次、
  RTO 每次 ×`backoff`、夹在 `max_rto`），再换列表里的下一个；返回第一个成功的
  `FailoverReply{reply, server, server_index, attempt, rto}`。反过来（每次换一个服务器）会让每个
  服务器都只收到一个包，而丢包恰恰是最常见的失败——那不是重传，是轮询。
- **换服务器时 RTO 归零**：备服务器不该继承主服务器已经翻倍到 3 秒的等待，它有自己的第一次。
- **取消与超时分开**：`UV_ECANCELED` 立刻向上抛，不参与"换下一个"——用户取消不是网络故障。
- **无 OpenSSL 构型一律 `UV_ENOTSUP`**：与 `hash.h` 的 XXH3 先例一致，不"算一个错的值"出来。
  加密走 `EVP_Digest` 自己拼 HMAC（ipad/opad 各 64 字节），不用已废弃的 `HMAC()`/`MD5()`，
  否则 clean 重编就不是 0 警告。

10 条用例覆盖：RFC 5769 §2.1 逐字节向量验签、篡改覆盖字节/摘要/密码均 `UV_EACCES`、
§2.4 长期凭证（UTF-8 用户名 + MD5 派生）、SHA-1/SHA-256 编解往返、重复签名不叠加、
FINGERPRINT 重算且留在尾部（用逐位 CRC 独立校验）、畸形/缺属性/空密钥错误码、
主备切换、同服务器指数退避（第一次装死第二次答话）、全死报超时、参数校验、无 TLS 构型不可用。


## 3.46.0

### `uvpp/circuit_breaker.h`：`circuit::Breaker`——把"等超时"换成"立刻失败"

`deploy::TaskManager` 落地之后，同一个源会被多个任务并发压——这时一个坏 peer 的代价不再是
"一个请求失败"，而是"所有人都在等它的超时"。熔断的唯一目的就是把这个代价从"3 秒"降回"0 秒"。

- **键是 `(peer, transport)`，不是 peer**：同一台机器的 TCP 被中间设备重置、KCP 却走得通，
  按 peer 熔断会顺手关掉一条好链路。TCP 与 KCP 的健康度必须各记各的账。
- **三条触发规则，`Reason` 说明是哪一条**：连续失败（`consecutive_failures`，最快）、
  超时率（`timeout_ratio`，单独一条线——"连不上"与"很慢"要分开治）、
  失败率（`failure_ratio`，必须等够 `min_samples`，否则新 peer 一次失败就是 100%）。
- **窗口用样本数，不用时间窗**：`window` 个最近样本。这样"窗口内失败率"与调用频率解耦，
  低频链路不会因为"最近 30 秒只有 2 个请求"被判死刑，单测也不必跟时钟打交道。
- **冷却不延长**：熔断后 `open_nanos` 内一律拒（`Reason::kCooling`），**后续失败不延长冷却**。
  否则一个持续坏掉的 peer 会被自己的重试永久钉死，反而比偶发错误更难恢复。
- **半开是受控试错，不是逐渐放量**：冷却到期后只放 `half_open_probes` 个并发探测
  （名额满即 `kProbing`）；累计 `half_open_successes` 次成功才恢复并**清空窗口**，
  任何一次探测失败立刻重熔（`Reason::kProbeFailed`）并重新计时。
- **迟到回执只记账**：熔断瞬间还在飞的请求会陆续回报失败，这些只计 `late_feedback`，
  既不延长冷却也不改半开计数——否则"熔断那一刻的在途量"会变成第二个持续加压的输入。
- **人工阻断与熔断互不覆盖**：`SetManual` 只加一道"先拒"的闸（`Reason::kManual`），
  不动熔断状态也不被 `Record` 改写；解除后按原熔断状态继续。`signaling` 的 peer policy
  与它是同一层意思，谁也不能清掉谁。
- **键表有界**：`max_keys` 满时淘汰 `last_used` 最小的键（记 `evicted_keys`），
  被随机 peer 撑爆内存这件事不应该发生在一个基础设施库里。
- 时间全部入参、无锁、无定时器；`OpenKeys()` 给上层"把坏连接关掉"的清单，
  `Forget()` 在关完之后清账。

14 条用例覆盖：健康计数、连续失败熔断与冷却、冷却到期只放一个探测、探测成功恢复并清窗、
探测失败重熔、失败率等 `min_samples`、超时率独立成线、窗口滑动、人工阻断独立、
未知键 `UV_ENOENT`、按 transport 分键、空键与坏配置、键表淘汰、`OpenKeys`/`Forget`。

## 3.45.0

### `uvpp/deploy_task.h`：`deploy::TaskManager`——任务编排只做判决，不做 IO

下载任务的调度容易写成一团：定时器、socket、回调、重试、上报搅在同一个类里，出问题只能靠日志猜。
v3.45 把它拆成**纯决策层**：`TaskManager` 不持有 loop、不碰 socket、**时间由调用方传入**
（`Now`、`NextReport(now)`、`OnReport(seq, ok, now)`），所以单测里的"退避 200 ms"就是一个数字，
不依赖任何等待。

- **提交即校验**：空 `file_id`、`block_count == 0`、`first_group + block_count` 越过 32 位块号上界，
  一律 `UV_EINVAL`；被拒的提交**不消耗 id**，所以 id 序列只反映真正被接受的请求。
- **断点跳过在 `Submit` 里做**：有 `block::Store` 时扫一次块号区间，已经 `kSealed` 的块直接计入
  `blocks_skipped`，不进待取队列；**全跳过则立即 `kSuccess`**，且不占 `max_running` 名额——
  续传一个"其实已经下完"的任务不该挤掉正在跑的任务。
- **优先级只在待跑队列里比较**：`priority` 大者先跑，同 `priority` 按 id 小者先（先来先服务），
  `max_running` 满了 `StartNext()` 返空而不排队等待。取块则相反，永远是**小号块优先**——
  顺序读的盘面比"哪个块先失败"更重要。
- **准入失败不降级**：`Registry::Reserve(kConnection, file_id)` 被拒时记 `denied_resource` 并**返回空**，
  而不是跳过它去跑低优先级的任务。跳过会让"高优先级任务饿死"这件事在统计里彻底看不见。
- **重试按块记账**：`max_block_attempts` 用尽即 `kFailed` 并把最后一次的 `reason` 留在状态里；
  没到上限的失败块放回待取集合（保留 `attempts`），下一次还取它。
- **取消是幂等的单向门**：`pending`/`running` → `kCancelled`，重复 `Cancel` 返回成功但不再计数，
  终态任务再 `Cancel` 是 `UV_EINVAL`；取消会清在途、把名字从启动队列里摘掉、归还 `Registry` 名额。
- **上报与任务状态解耦**：任务进终态只是"该报了"，真正发出去要靠 `NextReport(now)`。
  没有待发时先 `CoalesceDirty()` 把脏任务合成 `queued_reports_`，每次取**id 最小的一条**并分配新 `seq`；
  `OnReport(seq, ...)` 的 `seq` 对不上就是 `UV_EINVAL`——**旧回执不能把新一次上报清掉**。
  失败则 `attempts++` 并按 `base → 2× → … → max` 退避（夹在上限），`now < next_due_nanos_` 时返空。
- 17 项 `TaskManagerStats`：提交/启动/成功/失败/取消、块级 done/skipped/retried/rejected、
  准入拒绝、上报 created/sent/acked/failed。

## 3.44.0

### `uvpp/resource.h`：资源水位与准入——先记准，再拦早

`resource::Registry` 管四类资源：`kHandle` / `kFd` / `kCoroutine` / `kConnection`。类目与
`docs/PLAN-HARDENING.md` 的四类一致，不为 `pcdn::Server` 在途请求另开第五类。

- **计数求准、准入求早**：`Handle` 基类在构造末尾 `Acquire(kHandle)`、析构末尾 `Release(kHandle)`
  （`src/handle.cc` 一行对一行），所以"库里到底活着多少个句柄"永远是真的；构造前不拦，
  因为句柄构造失败在这里没有可回退的半成品，拦在建资源之前由调用方 `Reserve` 做。
- **`Reserve(kind, tag) -> Result<Slot>`** 是准入：到 `hard` 上限返回 `UV_EMFILE` 并记
  `refusals`；`Slot` 只能 move，析构即 `Release`，不会双重归还、也不会下溢。
- **告警不刷屏**：越过 `warn` 只回调一次，回落到 `warn/2` 以下才重新武装。回调在锁外执行。
- **归属表有界**：`max_tags`（默认 4096）用完时新 tag 只计总数、不记归属，计数不受影响；
  tag 计数归零即从表里删掉。

### `uvpp/pcdn_server.h`：`pcdn::Server`——只从已封块出货

`Server` 是 header-only 的判决层，IO 与网络留给上层：

- **票据三查 + 一次性台账**：`TicketValidator` 只负责验出 `Ticket`（可接
  `signaling::TicketSigner` 的验签结果）；服务器自己查 peer 绑定、`bind_group` 时的 group 绑定、
  过期（`denied_expired`），再把有 id 的票据记进有界台账防重放（`replays`）。空 id 票据
  不做一次性检查（让验证器决定生命周期）。
- **配额在 `Begin` 扣、在 `Lease` 析构/`Release` 还**：`max_inflight_per_peer` 与
  `max_inflight_total` 两道闸，先便宜的内存判断，再动 `Registry::Reserve(kCoroutine, peer)`。
- **只服务 `kSealed`**：半截块是 `UV_EAGAIN`（`not_ready`），不存在的块是 `UV_ENOENT`
  （`not_found`）——与 `block::Store` 的语义逐条对齐；`max_piece_bytes` 挡住异常大块
  （`UV_EFBIG`）。
- **三路独立限速**：`Limits` 内部是三个互不相干的 `throttle::Limiter`（`kUpload`/`kDownload`/
  `kOrigin`），整片放行——先问 `NanosUntil`，额度够才 `TryTake`，不够就 `throttled` +
  `UV_EAGAIN`，不会"读了一半卡住"。`Route` 与 `throttle::Priority` 是两个维度，不合并。
- `ServerOptions`/`ServerStats` 带 `Server` 前缀：`pcdn::Options`/`pcdn::Stats` 已被
  v3.43 的 `Scheduler` 占用，同名会让两个头文件不能同时被伞头包含。

### `uvpp/p2p_mux.h`：`p2p::Mux`——一条 ICE 通路跑多条流

12 字节大端头（type/flags/reserved/stream/length），一报一帧，五类帧：`kOpen`/`kData`/
`kFin`/`kReset`/`kWindow`。**不做 IO**：`OnDatagram()` 吃收到报文，`NextOutbound()` 吐要发的。

- **奇偶 id 靠 `Role` 分开**：`Role::kClient` 开奇数（1,3,5…）、`Role::kServer` 开偶数
  （2,4,6…），对端只能开另一半；这样两条通路同时 `Open` 也不会撞号。角色在建立通路时
  约定（谁发起连接谁是 client），不需要额外握手。
- **信用制窗口**：`Write` 最多写对方宣布的额度，写满返回 0（不是错误）；`Read` 攒够
  半个窗口才回一个 `kWindow`；对方数据超过本端窗口只 `Reset` 那一条流并记
  `window_violations`，同通路别的流继续跑。`kWindow` 增量夹到 `2×window`，防止恶意补爆。
- **`Close` 是半关**：只关写方向（`kFin` 的 payload 必须为空），对方还能回写；双方都关且
  缓冲读尽才回收并记 `streams_closed`。`Reset` 立刻丢弃收发缓冲并通知对方。
- **未知流的非 Open 帧回 `kReset(UV_ENOENT)`**：报文在路上时对端可能已经关了这条流，
  静默忽略会让对方一直占着窗口。
- **畸形报文**（短包、长度不符、flags/reserved 非 0、stream 0、奇偶错的 `kOpen`、空 payload
  的 `kFin` 带字节……）整条丢弃返回 `UV_EPROTO` 并 `malformed++`，不建流、不改状态。

### 用例（23 条新增）

| 断言 | 用例 |
| --- | --- |
| `Reserve` 到硬上限拒 `UV_EMFILE`，`Slot` 析构/`Release` 归还，别的类不受影响 | `resource.reserve_refuses_at_the_hard_limit_and_slot_releases` |
| `Slot` move 后不双释放 | `resource.slot_move_does_not_double_release` |
| 越线只告警一次，回落到 `warn/2` 以下才重新武装 | `resource.warn_fires_once_and_rearms_only_below_half` |
| tag 归属记账、归零即清、`max_tags` 有界但总数照常 | `resource.tags_are_attributed_and_bounded` |
| 释放多于持有不下溢 | `resource.release_without_acquire_never_underflows` |
| 2000 个 `Timer` 创建销毁后 `kHandle` 计数回到基线 | `resource.handle_count_is_conserved_across_create_and_destroy` |
| 有效票据服务已封片，内容一致、台账 +1 | `pcdn_server.serves_a_sealed_piece_with_a_valid_ticket` |
| 缺票/坏票/错 peer/错 group/过期分类计数 | `pcdn_server.ticket_rejections_are_classified` |
| 同一张票第二次兑现即 `replays` | `pcdn_server.a_ticket_is_redeemable_once` |
| 半截块 `UV_EAGAIN`（`not_ready`），缺块 `UV_ENOENT`（`not_found`） | `pcdn_server.partial_blocks_are_not_ready_not_missing` |
| 对端配额互不影响，释放后可再用 | `pcdn_server.per_peer_quota_is_independent_across_peers` |
| 全局在途上限，拒了不留半条记录 | `pcdn_server.global_inflight_cap_counts_every_peer` |
| `Registry` 协程桶满返 `UV_EMFILE`，`Lease` 析构归还 | `pcdn_server.registry_refuses_when_the_coroutine_bucket_is_full` |
| 三路限速互不挤占；整组创建失败不留半套 | `pcdn_server.three_routes_are_independent_budgets` |
| 上行桶空时 `throttled`/`UV_EAGAIN` 且不计 `served`，时间到了再放行 | `pcdn_server.upload_limiter_defers_when_the_bucket_is_empty` |
| 打开→写→Accept→读，数据一致 | `p2p_mux.open_write_accept_read_roundtrip` |
| 窗口写满返回 0，读走后 `kWindow` 补额度 | `p2p_mux.window_credits_gate_the_sender_and_refill_on_read` |
| 超窗只 Reset 那一条流，别的流照常 | `p2p_mux.a_window_violation_resets_only_that_stream` |
| `Reset` 一条流不影响另一条，对方收到 resets 事件 | `p2p_mux.reset_closes_one_stream_without_touching_the_other` |
| 半关后还能写回；双方都关且读尽才回收 | `p2p_mux.close_is_a_half_close_and_stream_is_reaped_when_done` |
| 未知流的数据帧回 `kReset(UV_ENOENT)` | `p2p_mux.data_for_an_unknown_stream_is_answered_with_reset` |
| 六种畸形报文一律 `UV_EPROTO` 且不建流 | `p2p_mux.malformed_datagrams_are_rejected_without_touching_state` |
| 流数上限：本端 `Open` 拒 `UV_EMFILE`，对端开超被 `kReset` | `p2p_mux.max_streams_caps_open_and_refuses_peer_opens` |

结果：600 用例 / 71 组全绿；ASan+UBSan+LeakSan 600/0/0；默认构型 546 全绿；34 个示例全部
exit 0；安装后外部 consumer（`find_package(uvpp 3.44)`）报 `uvpp 3.44.0, protocol 1`。

## 3.43.0

### `uvpp/pcdn_scheduler.h`：取片调度——一片一个 owner，慢源不拖住整体

`pcdn::Scheduler` 只做决定、不做 IO（与 `piece::Reader` 同一个理由：这些断言只有把决策从
网络里拆出来才能在单测里逐条验证）。IO 在 3.44 的 `pcdn::Server` 与回源侧，它们把结果交回
`OnResult(token, ok, now)`。时间由调用方传入（纳秒，通常 `uvpp::MonotonicNanos()`）：
"两秒后超时"在用例里就是"传一个更大的数字"，不需要 sleep。

```cpp
uvpp::pcdn::Scheduler scheduler(uvpp::pcdn::Options{});
scheduler.AddSource({.id = peer_id, .kind = uvpp::pcdn::SourceKind::kPeer, .base_score = 1.0});
scheduler.AddSource({.id = 0,       .kind = uvpp::pcdn::SourceKind::kOrigin, .base_score = 0.8});
scheduler.Demand({group, index}, now);
while (auto dispatch = scheduler.Next(now)) {
  // 取 dispatch->keys（连续分片，或 HTTP Range 一段），取完：
  scheduler.OnResult(dispatch->token, /*ok=*/true, now);
}
scheduler.Tick(now);   // 收回超时的批次
```

五条规则与对应断言：

| 规则 | 做法 | 用例 |
| --- | --- | --- |
| 一片一个 owner | 在途/在队列的重复需求只记账（`deduped_inflight`/`deduped_queued`），不再派发 | `duplicate_demand_while_inflight_is_deduped` |
| 批次必须连续 | 一次派发最多 `range_batch` 片**紧邻**分片；遇缺口或"后一片选了别的源"即停 | `batches_only_contiguous_pieces` |
| 失败换源 | 重排并**排除刚失败的源**（排除表随片携带） | `failed_source_is_excluded_on_retry` |
| P2P 全失败回源 | 对端全被排除或尝试次数用尽 → 该片 `origin_only`，只回源 | `all_peers_failing_falls_back_to_origin` |
| 慢源不拖整体 | 每源 `max_inflight`（慢源给 1）+ 全局 `max_inflight` + `Tick` 超时收回并降权 | `per_source_inflight_cap_spreads_load`、`slow_source_times_out_and_the_key_moves` |

分数 = `base × (rate × w + (1−w)) / (1 + load_weight × 在途数)`，其中 `rate` 只按成败统计
（没有历史时按 1.0 处理，新源不该因为"还没成功过"被判死）。三个细节：

- **超时按失败计，且代价不小于失败**：占着槽位的时间也是成本，降权之后同分时自然换源。
- **迟到的结果幂等忽略**：超时收回后旧 token 再来 `ok=true`，不会把已重排的片"完成"掉。
- **注销一个源会把它手上的在途片全部重新排队**（否则那些片永远等不到结果）。

另两条边界：`origin_fallback=false` 时"宁可失败也不回源"（内网纯 P2P 部署，
`origin_fallback_can_be_disabled`）；`DemandRange` 与预读窗口一样在 `2^32-1` 处停住，不回绕。

新增 10 条用例（`pcdn_scheduler` 组）。

验证：577 用例 / 68 组 / 0 失败（连跑两次）；ASan+UBSan+LeakSan 577/0/0；34 个示例全 exit 0；
静态安装 + `find_package(uvpp 3.43)` 外部 consumer 通过（`uvpp 3.43.0, protocol 1`）；
默认构型 523 用例 0 失败（首跑有一次既有的 `datagram.inflight_cap_drops_instead_of_queueing`
抖动——UDP 环回丢包，与本次改动无关，复跑与分组各 3 次全绿）；两构型 0 警告。
设计说明见 `docs/DESIGN.md` §17.51。

## 3.42.0

### `uvpp/block.h`：块存储——"半截的块不可见"

PCDN 存储侧只有一条硬规则：对外可服务的集合里，只允许出现**校验过的完整块**。
v3.42 把这条规则拆成四次落地：

| 场合 | 做法 |
| --- | --- |
| 正在下 | `kPartial`：`Read` 返回 `UV_EAGAIN`，不进候选集 |
| 片到齐、校验中 | 内存态 `kVerifying`（**不落盘**）：崩溃后回落 `kPartial`，重封会重新校验 |
| 校验通过 | `kSealed` + 摘要入 meta，此后只读 |
| 摘要不符 / 缺片 | `kCorrupt`：整块目录挪进 `quarantine/`，出索引，`corruptions` +1 |

```cpp
#include <uvpp/block.h>

uvpp::block::Options options;
options.root = "/var/lib/mycdn";
options.max_bytes = 40ull << 30;
auto store = uvpp::block::Store::Open(options);   // 打开即自愈

(*store)->PutPiece(group, index, piece_bytes, /*expected=*/total_pieces);
auto digest = (*store)->Seal(group, expected_block_digest);   // 校验并封块
auto data = (*store)->Read(group, index);                     // 只读 kSealed
```

磁盘布局是"一块一目录"：`blocks/<group:16hex>/meta` + 每片一个 `p%08u` 文件；
删块 = 删目录，这就是 `piece::Cache::EraseGroup` 的持久化版。

四处关于"崩溃之后"的决定：

1. **meta 是唯一真相，且最后写、带尾校验。** 片先落地、meta 后落地；meta 尾部是整段的
   XXH64，半截 meta 与"压根没有 meta"同等对待——那种目录整个进隔离区（`orphans`）。
   另有一条踩出来的规则：**第一片写入前就要写一份 meta**。最初只在"期望片数变化"时写，
   结果重启后所有在途块都没有 meta、全部被当孤儿隔离——`reopen_recovers_a_partial_block`
   直接把这件事钉住了（`resumed` 从 0 变成 1）。
2. **片写入 = 写 `p*.tmp` 再 rename。** rename 是原子替换，任何时刻磁盘上的 `p%08u`
   要么旧、要么新，不会是半个。**不做 fsync**：8 KB 粒度 fsync 会把吞吐钉在磁盘 IOPS 上，
   而最坏结果只是"少一片、重拉一次"；meta 例外（一块一次，值得）。
3. **重启扫描重建，不信任内存。** 目录里有什么片就以什么为准；`kSealed` 但片数与期望不符
   的块直接判损坏进隔离——"标记已封"不等于"内容还在"。启动时**不重算摘要**（那会把启动时间
   绑在数据量上），要校验就显式 `Verify(group)`；位翻转由 `verify_catches_a_bit_flip` 证明。
4. **淘汰只挑最久没用的已封块，且绝不淘汰本次刚写的那一块。** 只剩半截块时才动半截块：
   它最没价值，但淘汰等于白下载。配额在写入/封块后即时收口（`EvictToFit`）。

另外两点：`Seal` 在片不齐/序号有洞时返回 `UV_ENOENT` 而**不**判损坏——那不是损坏，是没下完，
块仍是 `kPartial`，可以继续补；已封块再 `PutPiece` 返回 `UV_EEXIST`（封块是单向门，
否则索引与磁盘会分叉）。整个 `Store` 是同步的：它跑在 `uvpp::work` 线程或低优先级组里，
异步外壳（排队、并发上限）归 3.43 的 `pcdn::Scheduler`——理由与 `piece::Reader` 不做 IO 相同。

新增 9 条用例（`block` 组）：写入→封块→读回、半截块不可见（`UV_EAGAIN` + 片不齐封块失败后
仍可续写）、错摘要进隔离、重开恢复半截块并补完、孤儿目录隔离、已封块丢片重开即判损坏、
配额 LRU 淘汰、显式删除、`Verify` 抓位翻转。

验证：567 用例 / 67 组 / 0 失败（连跑两次）；ASan+UBSan+LeakSan 567/0/0；34 个示例全 exit 0；
静态安装 + `find_package(uvpp 3.42)` 外部 consumer 通过（`uvpp 3.42.0, protocol 1`）；
默认构型 513 用例 0 失败；两构型 0 警告。设计说明见 `docs/DESIGN.md` §17.50。

## 3.41.0

### `uvpp/piece.h`：分片缓存与预读——"这一片在不在手上，接下来要不要顺手多拿几片"

PCDN 节点每秒只做两个决策，它们看着像一件事（都要碰缓存、都要发请求），
混在一个类里就没法验证——尤其"随机访问**不**触发预读"这句话，得真发一次请求才知道。
v3.41 因此拆成两个组件，边界写死在头文件里：

| 组件 | 管什么 | 不管什么 |
| --- | --- | --- |
| `piece::Cache` | 有界存储（条数 + 字节双预算）、按块级联删除、命中/淘汰记账 | 不发起 IO、不判断"值不值得预读" |
| `piece::Reader` | 顺序检测、预读窗口、在途去重、`max_inflight` 让路、随机模式退让 | **不做 IO**：只产出 `Plan`，取回的片由调用方 `OnFetched` 交回 |

```cpp
#include <uvpp/piece.h>

uvpp::piece::CacheOptions cache_options;   // 4096 片 / 64 MiB / 单片上限 8 MiB
uvpp::piece::Cache cache(cache_options);
uvpp::piece::Reader reader(cache);         // 预读 4 片 / 在途 4 条 / 连续 2 次错序进随机模式

auto plan = reader.Begin(block, index);
if (plan.data != nullptr) { /* 命中 */ }
for (const auto& key : plan.fetch) {        // 第一项恒为本次需求，其余为预读
  // co_await 取 key.group / key.index 这一片
  reader.OnFetched(key.group, key.index, bytes);   // 成功
  // reader.OnFailed(key.group, key.index);        // 失败：摘在途，不推进游标
}
```

四处不是可选项的决定：

1. **不套 `cache::Slru`。** 分片缓存多了三件 `cache::` 刻意不做的事——按**字节**预算淘汰、
   按 `Group` **级联**删除、淘汰时**回调记账**。这是"块存储索引"的语义，不是"有界容器"的语义。
   `cache::` 仍是资源目录、DNS、票据的正解。
2. **键用 `(Group, Index)`，不用分片内容哈希。** 同一份内容可能出现在多个块里，
   按内容键删一个块会把别的块里同内容的片一起删掉——"跑得通、偶尔少一片、事后查不出来"。
3. **单片超上限是拒收，不是清场。** 一个 9 MiB 片进来就把 64 MiB 缓存按 LRU 洗一遍，
   是为一颗本来就要失败的请求付全局代价。两个预算都为 0 视为"缓存关闭"，一律拒收并记在
   `rejected_too_large` 上——不精确，但是可观测的配置错误信号。
4. **`plan.fetch` 必须逐条回执。** 只回执需求片、把预读片丢掉，它们会永远留在在途表里，
   `max_inflight` 迟早占满、预读彻底停摆。这条风险在用例里真发生过一次：
   `piece.reader_failure_keeps_the_sequential_cursor` 第一版只对需求片调 `OnFailed`，
   断言 `inflight() == 0` 失败——不是实现错，是用例自己没履行契约；改成遍历 `plan.fetch`
   后通过，这段注释留在用例里记录调用方的义务。

另外两处细节：**失败不推进游标**（重试同一片仍算顺序访问，一次超时不会打乱预读窗口），
**序号不回绕**（窗口在 `2^32-1` 处停住，否则会把块头当块尾预热）。

新增 9 条用例（`piece` 组）：LRU 提升与条数淘汰、字节账目闭合、超上限拒收且缓存不动、
级联删除不误伤别块同内容片、顺序访问满窗预读、随机访问零预读、在途满时预读让路与需求去重、
失败不推进游标、末片不回绕。

验证：558 用例 / 66 组 / 0 失败（连跑两次）；ASan+UBSan+LeakSan 558/0/0；34 个示例全 exit 0；
静态安装 + `find_package(uvpp 3.41)` 外部 consumer 通过（输出 `uvpp 3.41.0, protocol 1`）；
默认构型 504 用例 0 失败；两构型 0 警告。设计说明见 `docs/DESIGN.md` §17.49。

## 3.40.0

### `uvpp/heat.h`：`heat::Counter`——"谁在被要、要多热、现在还算不算热"

PCDN 的热度要同时回答三个问题：谁最热（预热什么）、某个 key 有多热（走 P2P 还是回源）、
现在还热吗（上周的热点还要不要占预算）。一个 `unordered_map<Key, uint64_t>` 三个都答不好：
无界、不衰减、下不发。v3.40 用两个经典结构各答一半：

| 结构 | 回答 | 代价 |
| --- | --- | --- |
| count-min 草图（4 行 × width，32 位计数） | 任意 key 的热度**上界** | 固定 `4 × width × 8` 字节，与 key 数量无关 |
| Space-Saving 候选集（`candidates` 条） | TopK 与**误差界** | 固定条数，可整体快照下发 |

```cpp
#include <uvpp/heat.h>

uvpp::heat::Options options;                  // 256 候选 / 1024 宽 / 60s 半衰
uvpp::heat::Counter<std::string> heat(options);
heat.Record(key, uvpp::MonotonicNanos());     // 可带权重：一次请求代表 N 个分片
auto hot = heat.Estimate(key);                // 上界估计
for (const auto& e : heat.TopK(8)) { Use(e.key, e.count, e.error); }
std::string snapshot; heat.Snapshot(snapshot); // 一条消息就能下发给对端
```

四个不是可选项的决定：

1. **衰减是惰性的（epoch 差），不是定时遍历。** 每格带写入时的 epoch，读的时候才右移，
   于是 `Advance()` 是 O(1)；跨窗口只重建一次大小为 `candidates` 的堆，与窗口数无关。
   "每秒扫一遍全表做衰减"在边缘节点上是不可接受的（4 MiB 表 × 每秒 = 白烧一个核）。
2. **估计只给上界，误差单独记账。** `Estimate()` 是 count-min 的 `min`，只会高估；
   `TopK()` 的每项带 `error`，`count - error` 才是真值下界（Space-Saving 的经典保证）。
   这对调度很关键：高估导致"多预热一次"，低估导致"该预热的没预热"。
3. **快照只带候选集，不带草图。** 草图是本地近似（MB 级），下游真正需要的是"谁最热"。
   接收方容量更小时按热度截断而不是撑大——下发方与接收方的 `candidates` 可以不同。
   快照显式写死小端字节序 + 版本字节 + 尾随零字节检查，`Restore` 遇到坏内容返 `UV_EPROTO`，
   而不是读成"一批 0 热度"。
4. **窗口为 0 = 不衰减，`Clear()` 连历史一起清。** 前者给"热度不随时间变化"的场景留口子；
   后者是"清空之后的历史不该影响将来"——留着 epoch 或草图会让新 key 一直进不来。

### 记录一个测试宏的坑

用例第一版写成 `CHECK_EQ(heat.TopK(1)[0].key, std::string("old"))` 并直接段错误。
原因不是库：`TopK()` 返回临时 vector，`operator[]` 是**函数调用**，`const auto&` 绑到它的元素上
不做 lifetime extension，临时在表达式结束就销毁了——崩溃点落在 `CHECK_EQ` 展开后的比较行，
看着像库的 bug。已改为先把返回值绑到具名变量（`tests/test_heat.cc` 里留了注释）。

## 3.39.0

### `uvpp/cache.h`：新增 `WTinyLfu` 与 `Arc` 两个可选策略，以及"哪个策略真的更好"的实测答案

v3.37 的 `Lru`/`Fifo`/`Lfu`/`Slru` 解决的是"有界 + 可解释"，但它们都是**单段**结构：
`Lru` 一次全量扫描就全丢，`Slru` 靠"进来先进 probation、被再次访问才升 protected"来挡扫描，
效果不错但仍然是"一次机会"。v3.39 补上两个工业界更常用的结构，并给出**同一份 trace 上的实测对比**——
因为"W-TinyLFU 比 SLRU 强"这句话在没有数字的情况下只是传闻。

| 新增 | 结构 | 它回答的问题 |
| --- | --- | --- |
| `cache::WTinyLfu` | 1% window + 主段（probation 20% / protected 80%）+ 4 行 × 1 字节 count-min 频率草图 | 扫描流过境时，能不能**只让真正被访问过的 key** 进主段 |
| `cache::Arc` | T1/T2 双段 + B1/B2 影子列表 + 自适应目标 `p` | 不预设"热点稳定"还是"热点漂移"，让影子命中自己调 `p` |

```cpp
#include <uvpp/cache.h>

uvpp::cache::Options options;
options.capacity = 8192;
options.window_share = 0.01;     // 只对 WTinyLfu 生效
options.protected_share = 0.8;   // SLRU / WTinyLfu 共用

uvpp::cache::WTinyLfu<Key, Blob> cache(options);
if (auto* hit = cache.Find(key)) { return *hit; }   // Find/Get 会喂频率（未命中也喂）
cache.Put(key, blob);
// 诊断：window_size() / probation_size() / protected_size() / sketch_width()
// Arc：t1_size() / t2_size() / b1_size() / b2_size() / target()
```

五个不是可选项的决定：

1. **频率只在 `Find`/`Get` 里累积，`Put` 不算，而且未命中也算。** 这两条各管一件事：
   写入不算，扫描流（每个 key 只写一次）频率恒为 0，永远赢不了常驻受害者；
   未命中也算，被淘汰出去的热点下次回源时还在涨分，不至于被永久驱逐。开发过程中这两条都踩过——
   写入也计数时 `cache.wtinylfu_resists_a_full_scan` 直接失败（同分靠掷硬币，扫描稳定污染主段）；
   未命中不计数时 `benchmarks/cache_trace` 的 zipf 命中率从 56% 掉到 51%（热点一旦出门就再也进不来）。
2. **准入是严格大于，没有"相等就掷硬币"。** 相等放行等于按 1/4 概率给扫描流开门；
   而被拒的 key 并不吃亏——它下次被访问时频率自然 +1，涨过受害者就进来了。
3. **草图宽度下限 64（4 × 64 = 256 字节）。** 容量很小的实例（单测里的 8、16）若照 capacity 取宽度，
   4 行几十个计数器会被几百个 key 一起打到饱和，"按频率准入"退化成"按碰撞准入"。
4. **`Arc` 里 T1 命中不升级到 T2。** 经典 ARC 的 T2 入口只有"影子命中"一条路；
   若 T1 命中就升 T2，"顺序扫一遍"就能把全表顶进 T2，抗扫描性质立刻消失。
   两个影子列表都裁剪到 `capacity`，否则一次扫描会把 B1 撑到与访问量同阶。
5. **默认策略仍然是 `Slru`。** 见下面的实测：W-TinyLFU 在稳定热点上略胜（57.16% vs 56.72%），
   但在"周期性全量扫描"（11.33% vs 12.30%）与"热点漂移"（67.58% vs 68.17%）上略负。
   "不劣于 SLRU 才改默认"这条验收线没过，于是默认不动——新策略是可选件，不是替换件。

### `benchmarks/cache_trace.cc`：四个 trace × 六个策略的命中率表

新目标 `uvpp_bench_cache_trace`（`-DUVPP_BUILD_BENCHMARKS=ON`，默认关、不进 ctest）。
trace 全部确定性生成（splitmix64 + 逆变换 Zipf），容量 1024、2 万 key、40 万次访问，
`Find` 未命中才 `Put`：

| trace | lru | fifo | lfu | slru | wtlfu | arc | 结论 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `zipf`（热点稳定） | 48.05% | 43.71% | 56.44% | 56.72% | **57.16%** | 55.85% | 带频率的都赢 LRU 8 个点；wtlfu 最高但只领先 slru 0.4 |
| `zipf+scan`（每 4096 次一次全量扫描） | 8.88% | 8.30% | 13.58% | 12.30% | 11.33% | 10.38% | 扫描把 LRU/FIFO 打掉 4/5；lfu 靠不衰减的历史最强 |
| `shift`（热点分三段漂移） | 65.79% | 62.42% | 22.97% | **68.17%** | 67.58% | 66.06% | 不衰减的 LFU 崩到 23%——旧热点永远占着位置 |
| `uniform`（无热点） | 5.12% | 5.11% | 5.16% | 5.09% | 5.09% | 5.12% | 上限就是 cap/keys ≈ 5.1%，六个实现全贴在理论上限 |

四条可直接用的判断：**有热点就用带频率的**（LRU 差 8 个点）；**有周期性扫描别用 LRU**（差 4/5 的命中）；
**热点会漂移别用不衰减的 LFU**（差 45 个点）；**没有热点时策略无关**（都等于 cap/keys，缓存救不了）。
`Arc` 在三种有结构的 trace 上都不进前二：影子列表要"再出现一次"才能学到东西，
而这里的热点要么一直在（wtlfu 的频率就够）、要么再也不来（arc 的 `p` 追不上）。

## 3.38.0

### `uvpp/hash.h`：XXH64 与上游逐字节一致的两级校验底座

PCDN 那条链路上，摘要要回答两个不同的问题，而它们**不该用同一个算法、也不该混成一个数字**：

| 问题 | 粒度 | 算法 | 失败之后 |
| --- | --- | --- | --- |
| 这一片 8 KB 在传输里被改坏了吗？ | piece | `XXH64`（内置，8 字节） | 只重传这一片 |
| 这个 64 MB 块的内容可信吗？ | block | `SHA-256`（OpenSSL，32 字节） | 整块重拉并隔离来源 |

```cpp
#include <uvpp/hash.h>

// 一次性
auto sum = uvpp::hash::Xxh64Sum(bytes);              // Result<uint64_t>
auto mac = uvpp::hash::Digest(uvpp::hash::Algorithm::kSha256, bytes);

// 流式（block 放不进内存时唯一可用的形态）
auto hasher = uvpp::hash::Create(uvpp::hash::Algorithm::kSha256);
UVPP_TRY_VOID((*hasher)->Update(first));
UVPP_TRY_VOID((*hasher)->Update(second));
auto digest = (*hasher)->Finish();                   // 8 / 32 字节二进制

// 两级策略：三选一，没有"两个都关但以为还在校验"的第四种
uvpp::verify::Policy policy = uvpp::verify::Policy::Dual();
uvpp::verify::Algorithms algorithms;                 // XXH64 + SHA-256
auto ok = algorithms.Validate();                     // 配置期就拒绝弱算法/不可用算法
```

四个不是可选项的决定：

1. **内置 XXH64，XXH3 如实报 `UV_ENOTSUP`**。XXH3 依赖上游 xxhash 的 192 字节官方 secret 与 SIMD 路径；
   手写一份"看起来像 XXH3"的实现，结果是两端摘要差一个字节、而错误只在小概率长度上出现——
   这比"没有 XXH3"糟糕得多。`Available(kXxh3)` 恒为 false，`Create` 返 `UV_ENOTSUP`，
   配置校验在这一步就失败，而不是跑到线上才发现两端不一致。已实测 17 组长度（0/1/3/4/7/8/9/15/31/32/33/63/64/100/255/1000/8192）
   × 2 个 seed（0 / 12345）与上游 `libxxhash.so.0` 的输出**逐位相等**，含 `XXH64("") = 0xef46db3751d8e999` 这个锚点。
2. **摘要以二进制 `std::string` 交付，十六进制只在 `FinishHex()` 里**。wire 上放 hex 会让长度翻倍，
   而长度翻倍意味着每片多一次分配、多 8 字节带宽——8 KB 粒度上这是纯浪费。字节序固定小端（`memcmp` 即可比较），
   所以 `XXH64("")` 的十六进制显示是 `99e9d85137db46ef`，与上游 `XXH64_canonicalFromHash` 相反，这是刻意的。
3. **`Hasher` 是对象且 `Finish()` 后自动 `Reset()`**。8 KB 粒度的校验每秒几万次，不能每次都构造/销毁
   摘要上下文（SHA-256 的 `EVP_MD_CTX` 尤其贵）。单线程受限，与 `cache` / `TokenBucket` 同一约定。
4. **block 级必须 ≥ 32 字节**（`verify::Algorithms::Validate()` 拒 `XXH64` 当 block 算法）。非密码学哈希的碰撞可以
   人为构造，把它抬成"内容可信"的基线不是优化，是漏洞。piece 级反过来必须正好 8 字节：那是"每 8 KB 算一次"的成本模型。

`verify::Mode` 用三值枚举而不是两个 `bool`：`{false, false}` 和 `None()` 无法区分，而"以为还在校验、其实什么都没校验"
是最危险的配置错误。`Stats` 把 `piece_failures` 与 `block_failures` 分开计数，因为处置不同（重传 vs 整块隔离）。

# 变更记录

按版本倒序。只记录对使用者有影响的变化；内部重构不单列。

### 兼容性：默认构型（`UVPP_TLS=OFF`、无 OpenSSL/zlib）现在能编译

三个可选依赖默认都是 OFF，而这条路径一直编译不过：`http_server.h` / `http_client.h` /
`ws_client.h` / `signaling.h` 无条件使用 `std::shared_ptr<TlsContext>`，而 `TlsContext`
声明在 `tls.h` 的 `#if defined(UVPP_HAS_TLS)` 里面。修法不是把每个字段都套 `#ifdef`
（那样使用者的结构体定义会随构型变化，ABI 变得更脆），而是把

```cpp
class TlsContext;
class TlsStream;
```

两个**前置声明**提到 `tls.h` 的宏外面：字段永远声明得出来，但类型不完整，
**赋值照样编译不过**——"TLS 没编进来"是编译期事实，不是运行期开关。
`ws_client.h` 另外补上它一直缺的 `#include <uvpp/tls.h>`（此前靠 `http_client.h` 顺带引入）。

随之收口的一处测试登记：`test_signaling{,_query,_negotiate}.cc` 依赖 `HmacTicketSigner`
（HMAC-SHA256 = OpenSSL），在没有 crypto 的构型里这个类型根本不存在——于是这三组用例
在该构型下不编译（`CMakeLists.txt` 里 `if(UVPP_TLS OR UVPP_FILTER_CRYPTO)`），
而不是用一个 stub 签名器测出"通过"。

## 3.37.0

### `uvpp/cache.h`：四个有界缓存 + 统一 TTL 与统计

"能存"从来不是问题，问题是有界、可解释、可观测。这一版给出四个策略，接口完全一致，
选择只看**"什么该活下来"**：

| 策略 | 活下来的是 | 什么时候选它 |
| --- | --- | --- |
| `cache::Lru` | 最近被访问过的 | 默认。热点会持续被访问，访问间隔能反映价值 |
| `cache::Fifo` | 最早进来的 | 访问顺序与价值无关（一次性扫表、纯回放），或需要可离线复现的淘汰序列 |
| `cache::Lfu` | 访问次数最多的 | 热点集合稳定（节点画像、静态资源）；`Decay()` 让过去的热度掉价 |
| `cache::Slru` | 先证明过自己、再被反复访问的 | 有周期性全量扫描（备份/巡检/审计），需要抵抗扫描污染 |

四个类的构造与调用方式完全一样，换策略只换类型名：

```cpp
#include <uvpp/cache.h>

uvpp::cache::Options options;
options.capacity = 4096;             // 0 = 不按容量淘汰，只有 TTL / Erase 能让条目消失
options.ttl_nanos = 30'000'000'000;  // 30s；0 = 不过期
uvpp::cache::Slru<std::string, Blob> cache(options);   // 换成 Lru / Fifo / Lfu 即可

if (auto* hit = cache.Find(key, uvpp::MonotonicNanos())) return *hit;   // 命中即提权
cache.Put(key, std::move(blob), uvpp::MonotonicNanos());
cache.PutWithTtl(ticket, value, 90'000'000'000, now);   // 逐条覆盖 TTL

auto stats = cache.stats();          // hits/misses/inserts/updates/evictions/expirations/...
cache.SweepExpired(now, 64);         // 有界清扫：每轮最多看 64 条，长跑不卡 loop
```

三个不是可选项的设计决定：

1. **值类型、单线程受限**（与 `TokenBucket` / `throttle::Limiter` 同一约定）。不做内置锁：
   一把全局互斥量的缓存会在高并发下退化成串行点；分片（每线程一份 + 按 key 哈希选片）
   本来就是使用者的选择，库不该替他决定，也不该假装自己更懂。
2. **时间一律外部注入**（`now_nanos`）。于是淘汰与过期是纯函数，能完全单测；
   `ttl_nanos = 0` 表示永不过期，而"过期时刻"在 `Put` 时算死、**不做滑动续期**——
   续期会让"永不过期"悄悄发生，那是最难查的一类缓存 bug。
3. **`evictions` 与 `expirations` 分开记**。前者说明"容量不够"，后者说明"TTL 太短"，
   两者的处置完全相反；混成一个数字，监控就只能告诉你"缓存有问题"。

`cache::Lru` 与 `cache::Fifo` 用 `std::list` + `unordered_map<K, iterator>`：命中 O(1) 且
**不失效指针**，所以 `Find` 返回 `Value*`，可以命中后原地改值而不必再 `Put` 一次
（后者会被记成 `updates` 并重排到队首，把"改值"变成"再用一次"）。

`cache::Lfu` 是 O(1) 的（不是每次淘汰都遍历）：`std::map<频次, 桶内 LRU 链表>`，
最低频次里最旧的那个就是 `levels_.begin()->second.back()`。频次有饱和上限（`1 << 40`），
并提供 `Decay()` 把每档减半——LFU 的固有缺陷是"老热点长期压制真热点"，这是唯一的解药。

`cache::Slru` 的 protected 段上限 = `capacity * protected_share`（默认 0.8），
protected 溢出时把队尾**降级**回 probation 而不是直接淘汰：刚被证明过的条目值得再给一次机会。
代价与新条目必须在 probation 里被第二次访问才升段，所以"每条只读一次"的负载在它上面
命中率会略低——这正是选择它的理由，它为"扫描 + 稳定热点"的混合负载准备。

## 3.36.0

### 流水线顺序：从"文档里写清楚"变成"构造期就拒绝"

3.21 起 `filter::Stack` 一直有一个只能靠注释约束的规矩：先序列化、再压缩、再加密、最后帧。
写反了不会崩、也不会报错，只会**悄悄变差**——`MakeCipher(MakeCompressor(...))` 压的是
密文（压不动、白烧 CPU），`MakeCompressor(MakeEncodeFilter(...))` 压的是已经拍平成字节的
对象（压缩率崩掉），两层面板叠两层面板（`max_expansion` 上限相乘，"谁超了"变成猜谜）。

这一版给每种过滤器一个显式的层号，并在**工厂里**检查：

```cpp
namespace filter {
enum class Stage : int {
  kFraming = 0,   // 离线路最近：长度前缀 / 行分隔（不是 MessageFilter 的 codec 都算这层）
  kCipher = 1,    // AEAD
  kCompress = 2,  // deflate / zlib / gzip
  kSerde = 3,     // 对象 -> 字节
  kOpaque = 100,  // 自定义 / 纯字节转写：不参与排序，放哪儿都行
};

Stage OuterStage(const Codec* codec) noexcept;      // 一个 codec 的最外层是哪一层
bool IsOrderValid(Stage outer, Stage inner) noexcept;
}
```

规则只有一句：**装饰器是"外层"，外层必须比内层更靠近应用**（数字更大），除了三种明确放行的情形：

| 组合 | 结果 | 理由 |
| --- | --- | --- |
| `kOpaque` 任一侧 | 放行 | 不参与排序：用户自定义过滤器、base64/hex 都是字节转写 |
| `kFraming` 套 `kFraming` | 放行 | 分隔符 / 长度前缀 / base64 描述的都是"一条消息怎么摆放"，没有谁更安全 |
| 其余 | `outer > inner` 严格递增 | 压密文、压完再序列化、同层叠加都是"能跑但更差"的错误 |

四个工厂在构造前检查，不合法就 `*error = UV_EINVAL` 并返回 `nullptr`：`MakeCompressor`
（`kCompress`）、`MakeCipher`（`kCipher`）、`MakeBase64`（`kOpaque`）、`MakeEncodeFilter`
（`kSerde`）。**检查在构造期，不是运行期**：错的嵌套是一条死链，越早死越便宜。

`Base64Filter` 特意标成 `kOpaque` 而不是 `kFraming`：文本链路里 `base64(encrypt(...))`
（把密文塞进行协议、日志、配置文件）是标准做法，若按"帧层必须在最外面"去排队，
唯一被拒的恰好是这个真实用法。字节转写不改信息、不改威胁模型，就不该有顺序。

自定义过滤器不受影响：`MessageFilter` 的 `stage()` 默认返回 `kOpaque`，`stage_` 由
**派生类构造函数**传给基类（基类构造期虚调用拿不到派生类的值），老代码不改一行就能编译、
继续按原样工作。

### 限速与优先级：`uvpp/throttle.h`

`TokenBucket` 是单桶，回答不了"这一组流共用一个预算、但高优要能抢占"这个问题。新模块给出
两层：`throttle::Limiter`（预算与策略）和 `throttle::RateLimitedStream`（把它接到流上）。

```cpp
#include <uvpp/throttle.h>

throttle::Options options;
options.rate_per_second = 8.0 * 1024 * 1024;   // 一个组的总预算
options.burst = 1.0 * 1024 * 1024;             // 突发额度；0 = 自动（100ms 额度，下限 64 KiB）
options.share = {0.70, 0.25, 0.05};            // 高 / 普通 / 后台 的份额
options.background_borrows = false;            // 默认禁止后台向上借
auto limiter = throttle::Limiter::Create(options);

// 单条流：写之前等额度，先付后写
auto stream = throttle::RateLimitedStream::Create(inner, limiter);
stream->SetPriority(throttle::Priority::kHigh);
co_await stream->Write(payload);               // 额度不够就在这里挂起，且可取消

// 组视角：两条流共用一个 limiter 就共用一个预算
auto stats = limiter->stats();                 // served[3] / waits / waited_ns / borrows / refunds
```

三条设计选择，都不是可调项：

1. **共享预算必须是同一个对象**，而不是"每条流各限 1 MB/s"。后者在 100 条流时是 100 MB/s，
   组上限形同虚设；`RateLimitedStream` 只持有 `shared_ptr<Limiter>`，谁挂上去都吃同一份额度。
2. **借用是单向的**：高优可以吃低优的空闲额度（低优闲着也是浪费），低优不能借高优的——
   否则"高优"就只是个名字。`background_borrows = true` 是显式放弃这条性质，只有纯后台链路该开。
3. **先付后写、取消退额度**：额度在真正调用 `inner_->Write*` 之前扣，`WriteV` 按总字节一次扣；
   等待被取消时 `Refund` 把额度还回去。否则一次取消会变成一次看不见的限速，
   而 `stats().served` 会记上从未发出去的字节——监控里凭空多出流量是最难查的一类账。

时间一律外部注入（`now_nanos`），所以 `TryTake` / `NanosUntil` / `Refund` 都是纯函数，
可以完全单测；等待粒度 1 ms（`SleepFor` 的下限，再细也只是抖）。

`TokenBucket` 顺手加了 `Deposit(tokens, now)`：退额度要能"还回去但不超过 burst"，
`Configure` 是重置语义，做不到这件事。

## 3.35.0

### 集群起步：`Router` / `LocalRouter` / `ClusterRouter`（跨节点投递 + `neg_id` 归属）

3.28 的 `Server` 是一个**单点**：`Deliver` 找不到会话就进离线队列，它不知道"这个人在另一个节点上"。
这一版把"投递"抽成接口，并给出两套实现：单机（`LocalRouter`）和集群（`ClusterRouter`）。

```cpp
#include <uvpp/signaling_router.h>

// 单机：路由器就是本节点的 Server
auto local = signaling::LocalRouter::Create(server);

// 集群：台账（共享 Redis / DB）权威，本节点投不出去就问台账
signaling::ClusterOptions options;
options.node = "node-a";          // 必须与 ServerOptions::node 一致
options.routing = routing_store;  // 与 Server 用同一份台账
auto router = signaling::ClusterRouter::Create(options, server);

// 节点之间：一条普通的 signaling 连接即可承载转发（不需要新协议）
router->AttachPeer(*signaling::ClientPeerLink::Create(peer_client, "node-b"));

auto placed = co_await router->Route(target, frame);   // 收件人是客户端
auto placed = co_await router->RouteToNode("node-b", frame);  // 收件人是节点
```

**两种收件人必须分开，这是这一版唯一的设计选择。** `Route(client, frame)` 是"给人"：
任何持有台账的节点都能算出该往哪送，所以 `ClusterRouter` 自己就能决定（本节点直投、
否则包一层 `forward` 走对端链路）。`RouteToNode(node, frame)` 是"给节点"：它存在的
唯一理由是**协商应答**——挂起项（pending）只在发起方节点上，而应答要配上那条已发出的
请求还得靠发起方的 `request_id`；只有归属节点知道这个 id。所以应答必须点名回到
`neg_id` 里那个节点，由它自己把 `request_id` 认回来。

### `neg_id` 编码归属节点

格式从 16 位十六进制变成 `"<owner>/<16hex>"`：

- **wire 仍是 `string`**，老节点收到带 `/` 的值只是原样回带、不解释，所以**零线格式变更**；
- 老格式（无 `/`）→ `NegIdOwner()` 返回空 → 退化成"本节点处理"，与 3.34 行为一致；
- `Server::Create` 现在校验节点名：长度 ≤ 64、不含 `/`、不含 ≤ `0x20` 或 `0x7f` 字节，
  否则 `UV_EINVAL`。名字进归属前缀，含分隔符会让"谁认领这条应答"变成猜谜。

```cpp
signaling::MakeNegId("node-a", "00ff");   // "node-a/00ff"
signaling::NegIdOwner("node-a/00ff");     // "node-a"
signaling::NegIdOwnedBy(id, "node-a");    // 精确前缀，node-ab 不等于 node-a
```

### 服务级转发：`NegotiationService` 与 `PolicyService` 改走 `Router`

两者都新增 `AttachRouter(std::shared_ptr<Router>)`：设了就走 `Route`，没设就退回
`Server::Deliver`（单机部署一行都不用改）。`NegotiationService` 另外实现
`NodeFrameHandler`，因此它既是"业务线"也是"节点级帧的收件人"：

```cpp
negotiate->AttachServer(server);
negotiate->AttachRouter(router);
router->AddNodeHandler(negotiate);   // 应答回到本节点时由它认领
```

链的顺序即优先级，`forward` 必须排在业务线之前（否则转发帧会被当成"本节点不支持 forward"）：

```cpp
auto chain = signaling::ServiceChain::Create({});
auto server = signaling::Server::Create(loop, options, deps);  // deps.service = chain
auto router = signaling::ClusterRouter::Create(cluster_options, *server);
(*chain)->Add(router);        // 先：forward
(*chain)->Add(negotiate);     // 后：业务
```

### 转发的边界（写进契约，不是实现细节）

- **受信边界**：节点之间是受信的（与共享台账同一个信任域）。`forward` 不解密、不验签、
  不重写内层头；跨不可信网络请在链路上套 TLS（`signaling::Transport::kTls`）。
- **只有一跳**：台账权威，X 在哪个节点就直投那个节点，不做多跳，因此也没有环检测。
- **转发本身不可靠**：外层 `forward` 的 `flags=0`，可靠性在内层帧自己的标志位里；
  丢失由发起方的 `request_timeout` 兜底（语义是"这次协商没成"，不是"链路坏了"）。
- `RouteToNode` 到不存在的节点 → `UV_ENOENT`（这个部署里没有它），与 `kNotOnline`
  （这个人暂时不在线）严格区分。

### `LinkQuality` 按 `node` + `peer` 两个标签导出

3.34 把这一项推迟，是因为没有对端标识的聚合 RTT 既不能定位链路，也不能决定该摘哪一条。
现在每条链路一份：

```cpp
struct LinkQuality {
  std::string node, peer;
  std::uint32_t rtt_us, jitter_us, loss_ppm;
  std::uint64_t frames, failures;
};
```

`NodeSnapshot::links` 随快照编解码（`kLink` 嵌套 TLV），`ToPrometheus` 每条样本重写
`{node="…",peer="…"}` 标签，新增 5 个族：`uvpp_link_rtt_seconds`、
`uvpp_link_jitter_seconds`、`uvpp_link_loss_ratio`、`uvpp_link_frames_total`、
`uvpp_link_failures_total`。单机部署（`links` 为空）不输出这些族，3.34 的 26 条样本一条不多。

### 一处必须记住的生命周期约定：路由器弱引用 `Server`

典型装配是 `Server → ServiceChain → LocalRouter → Server`。`LocalRouter` 内部若存
`std::shared_ptr<Server>`，这条链就是一个环：`Server` 连同它的会话表、离线队列、统计
永远不会析构（LeakSan 会直接抓到，42 KB / 289 次分配）。所以现在存的是
`std::weak_ptr<Server>`：

- `node()` 在构造期拷出节点名（`string_view` 不能指向一个会消失的 `Server`）；
- `Server` 先于路由器销毁时，`Route` 返回 `kNotOnline`（对调用方与"这个人不在线"同形：
  投不出去），`RouteToNode` 返回 `UV_EINVAL`（这是装配错误，不是网络状态）。

另外 `RouteToNode` 转发内层帧时，`DecodeFrame` 的 `UV_EAGAIN`（帧没长全）现在映射成
`UV_EPROTO`：外层帧是完整的，里面的字节集不会再多，"还没收全"在这里只能是坏帧。

### 新增用例（6 条，`tests/test_signaling_router.cc`）

`neg_id` 归属编码与老格式退化、`forward` 帧往返（含内层不是整帧 / 帧后挂垃圾两条坏路径）、
`LocalRouter` 的三种投递结果（`kSent` / `kQueued` / `kNotOnline` + 未知节点 `UV_ENOENT`）、
跨节点投递到对端节点上的客户端（含链路质量与 Prometheus 标签）、跨节点协商端到端
（应答回到发起方挂起项、`forwarded`/`node_frames` 四处记账非零）、节点名含分隔符被拒。

全量 **507 用例 / 0 失败（60 组）**，ASan + UBSan + LeakSan 全量 0 报告。

## 3.34.0

### `signaling::ServiceReply`：业务线的结论从两态变三态（**这会改你的 `Handle` 签名**）

**先说修掉的 bug。** 3.33 及以前 `Service::Handle` 只返回 `optional<Message>`：
`nullopt` 同时表示"这条不是我的"和"我收下了、答复稍后到"。协商正是后者——转发成功之后
`co_return nullopt`，于是核心按"没人处理"给那条请求补了一个 `error{kUnsupported}`。
两个后果叠在一起：

1. 发起方 `Request(kNegotiate)` 会先配对到那个假失败（`kUnsupported`），而真正的答复后到、
   被当成一条普通推送丢进收件箱——**协商成功却报失败**；
2. 那个补发的 `error` 没带 `kResponse`，所以从 3.28 起"节点没装这个服务"一律表现为
   **等满 `request_timeout`（默认 10s）才超时**，"调用错误"被伪装成"网络故障"。

三态把这两件事一起解决：

```cpp
struct ServiceReply {
  std::optional<Message> message;  // 有值 = 现在就回这条
  bool deferred = false;           // true = 已接手，答复稍后由业务自己送

  static ServiceReply Ignored();   // 不是我的：ServiceChain 继续问下一条
  static ServiceReply Of(Message); // 这就是答复
  static ServiceReply Deferred();  // 我收下了，稍后用 Session::Reply/DeliverReply 回
};
```

```cpp
class MyService : public signaling::Service {
  Task<Result<signaling::ServiceReply>> Handle(
      std::shared_ptr<signaling::Session> session,
      const signaling::Envelope& request) override;
};
```

核心侧行为：`Deferred()` → **一条都不发**（答复归业务）；`Ignored()` → 立刻回
`error{kUnsupported}` 并置 `kResponse`（调用方当场拿到结论）；错误 → 同上并计入 `malformed`。
`ServiceChain` 只在 `Ignored()` 时继续往下问，`Of`/`Deferred` 都是终局（同一条请求不会被两条
业务线各答一次）。

**迁移**：自定义 `Service` 把 `co_return std::optional<Message>{}` 换成
`co_return signaling::ServiceReply::Ignored()`，把 `co_return std::optional<Message>{msg}` 换成
`signaling::ServiceReply::Of(msg)`。库内 5 条业务线（catalog / query / negotiate / policy / ops）
已全部迁移，`NegotiationService` 的转发成功路径改回 `Deferred()`。

### `signaling::OpsService`：节点自述、`stats` 应答、Prometheus 导出

运维要看"这台节点现在什么状况"，不该靠登录机器翻日志。`kStats` 类型从 3.28 起就占着号，
这一版把它接上：

```cpp
signaling::OpsOptions options;
options.node    = "edge-sh-3";                  // 空 = 取 ServerOptions::node
options.clients = [store] { return store->size(); };   // 计数来自存储，不来自本节点缓存
options.routes  = [routing] { return routing->size(); };
auto ops = *signaling::OpsService::Create(options);
ops->AttachServer(server);
auto chain = *signaling::ServiceChain::Create({catalog, query, ops});

// 进程内（HTTP `/metrics` 端点）：
auto text = ops->Prometheus();                  // 或 ToPrometheus(ops->Snapshot())
```

- `NodeSnapshot{node, version, uptime_ms, taken_unix, sessions, clients, routes, loop, server}`：
  只装可数的东西（没有主机名、路径、环境变量——那是部署，不是运行状态）。
- `PackSnapshot` / `ParseSnapshot`：线格式是 TLV，未知 tag 透传；**畸形 varint 直接失败**，
  不会被折叠成 0（计数器"归零"在监控上等于"这机器刚重启过"，比报错更危险）。
- `ToPrometheus(snapshot, prefix = "uvpp")`：纯函数，`# HELP`/`# TYPE` + 26 条样本，
  标签值里的 `"` / `\` / 换行按规范转义（否则一个带引号的节点名能把整个抓取点搞挂）。
- `OpsOptions::expose_as_service = false`：只在进程内导出，协议面回 `kUnsupported`。
- 线程约束：`Snapshot()` 读 `Server::stats()`/`Loop::Metrics`，只能在 loop 线程调。

### 会话迁移的端到端用例

`Server::Migrate` 自 3.28 就有，一直只有"跨节点迁移时的 `policy`+`bye` 与 seq 重对齐"那一条
偏协议的断言。这一版补上客户端视角：迁移后 `Client::migration_target()` 拿到新地址**且**连接
已断（先 `policy{reconnect_to}` 再 `bye{kMigrate}` 的顺序就是这么用的）。

### `examples/signaling_soak.cc`：N 条空闲连接 + 心跳风暴 + 收尾自检

```bash
./uvpp_example_signaling_soak --connections 1000 --seconds 30 --storm
```

默认 1000 条连接、5s 心跳；`--storm` 把心跳压到 20ms（"节点被大量小包打满"的最短复现路径）。
压测中途用**一条真实客户端走线上 `stats` 请求**取快照并打印 Prometheus 文本，收尾时校验
`accepted == sessions_closed + live`——账不平就退出码 1，这是最容易在压测里被忽视、
上线后变成 fd 泄漏的一类 bug。

实测（Linux x86_64 / 2 核 / GCC 11.4）：`--connections 200 --seconds 3 --storm` 下
200 条连接、约 10k 帧/秒、`malformed=0`、账平。

### 测试与文档

- 新增 `tests/test_signaling_ops.cc`（7 条）：快照往返与 26 个计数器逐一比对、未知 tag 透传、
  畸形 varint 必须失败、`stats` 请求换回完整快照、探针计数随时间变化、`Prometheus` 文本逐行
  合法（名字/标签引号成对/数值可解析）与前缀覆盖、关掉服务后协议面 `kUnsupported` 而进程内
  导出照旧、会话迁移两条消息都到；外加一条**三态回归用例**：`Deferred()` 拿到的是业务自己的
  答复且收件箱里没有假失败，`Ignored()` 在 1 秒内失败（而不是等满 10 秒）。
- 全量 **501 用例 / 0 失败（59 组）**；ASan + UBSan + LeakSan 全量 501/0、0 报告；
  34 个示例全部 exit 0（新增的 soak 两种模式各跑一遍）。

## 3.33.0

### `signaling::NegotiationService` / `PolicyService`：协商要有人管，策略要有人发

查询告诉你"该连谁"，协商负责"能不能连上"。这一版补齐 P2P 打洞的**中间人**和**规则来源**：
服务端在两个客户端之间转发协商、替慢的那一端守超时、失败时给出兜底地址；策略（放行 / 配额 /
紧急阻断 / 兜底中继）既有结构化文档，也有主动推送。

```cpp
// 服务端：一条 ServiceChain 把四件套挂上去
signaling::NegotiationService::Deps off;
off.routing  = routing;    // 在线检查
off.tickets  = signer;     // 3.32 签的票在这里验
off.registry = registry;   // 一次性台账（重放 = kP2pDenied）
off.policy   = policies;   // 3.33 新增：ACL / 配额 / 阻断
off.origin   = origin_of;  // 可选：`file_id` → 回源地址（kOrigin 兜底）
auto negotiate = *signaling::NegotiationService::Create(off, options);
negotiate->AttachServer(server);

auto policy = *signaling::PolicyService::Create(policies);
policy->AttachServer(server);
auto chain = *signaling::ServiceChain::Create({catalog, query, negotiate, policy});

// 客户端：发起 + 回答 + 撤回
auto answer = co_await negotiation->Negotiate(request);   // 挂起到对端回答/超时/撤回
co_await negotiation->Respond(answer);                    // 对端那条：不产生"再被回答"
co_await negotiation->Cancel(session_id, neg_id);          // 撤回，两边都收到 kCancelled
```

**预校验的顺序是设计，不是实现细节**：限速 → 策略（`allow_p2p`/配额/阻断）→ 票据（验签 +
逐字段比对 + 一次性兑现）→ 在线 → 配额（全局 / 单客户端）。票据一次性，先扣配额再验票会让
"配额满"烧掉一张票，所以票据排在配额之前。

**转发出去的那条消息必须被改写**：`neg_id` 由服务端注入、`peer` 改成发起方、**票据清空**
（票据是发起方与服务端之间的事，转发等于给对端一张可重放串）。

**结论可能十秒后才到**，所以新增两个代答 API：`Session::Reply(request_id, msg, flags)` 与
`Server::DeliverReply(client, request_id, msg, flags)`（信封带 `kResponse` + `request_id`）。
没有它们，调用方的 `Request()` 只能看到超时，真正的原因（对端拒绝 / 打洞失败）丢在半路上。

**超时是一条正常路径**：`ExpireLater` 是一条自由协程（`SleepFor` + `ExpirePending`），与正常
回答共用同一段代答代码；迟到的回答只计 `stale_answers`，不再回错误——回答是单向消息，回错误
只会给对端制造一个它无法处理的收件箱事件。

**撤回的两种方向都要有结论**：发起方撤回 → 给对端一条 `negotiate_cancel`，同时用
`DeliverReply` 结束自己那条还挂着的 `Negotiate()`；对端撤回 → 直接 `DeliverReply` 结束发起方
那条请求。少了任何一半，同一个客户端对同一次尝试就会看到两个互相矛盾的结果。

**`PolicyService` 只管"告诉"，不关连接**：阻断的语义是"P2P 行为被停"，掐掉信令连接会让他连
心跳、订阅、策略更新都收不到。强制拒绝发生在 `NegotiationService`（共享同一个 `PolicyStore`）。

**`MemoryPolicyStore` 存协议字节，不存结构体**：① 结构体里有 `std::string`/`std::vector`，
而入口是协程——把它的 SSO 小字符串搬进容器等于把"指向协程帧的指针"带出去；② 协议字节是唯一
真相，未知 tag 原样保留，增删字段不丢数据。顺带把 `PolicyStore::Set` 的第二个参数从值改成
`const PolicyDocument&`：**别把非平凡对象按值穿过协程边界**（见 DESIGN §17.41 的踩坑记录）。

新增测试 6 条（协商正常路径 / 三种预校验拒绝 / 超时 + 兜底 / 双向撤回 / 策略拉取与紧急阻断 /
三种消息线格式与兜底形状校验）。全量 **494 用例 / 0 失败（57 组）**，ASan + UBSan + LeakSan 0 报告。

## 3.32.0

### `signaling::QueryService`：把"谁能给我这个块"答成一份可下单的报价单

查询不是查找——**查找返回的是"有"，查询返回的是"现在该连谁"**。所以一条 `offers` 里除了 `ClientId` 还带
预估 RTT、打分、是否内网、在线状态、负载标签，以及**一张只能用一次的票据**；业务拿票据去
`NegotiationService`（3.33）换打洞许可，服务端凭票据台账确认"这一次连接是查询过的"。

```cpp
signaling::QueryService::Deps deps;
deps.store    = catalog;      // 3.29
deps.ranker   = ranker;       // 可换；留空 = DefaultRanker
deps.tickets  = signer;       // TicketSigner；留空 = 报价不带票（协商层会拒）
deps.routing  = routing;      // 在线状态从这里取
deps.rtt_to   = rtt_lookup;   // 留空 = 一律按 unknown_rtt_us
auto service  = *signaling::QueryService::Create(deps);
service->AttachServer(server);   // weak_ptr：服务端先死不会留下悬挂回调
service->AttachCatalog(catalog); // 析构自动摘观察者

signaling::Query query;
query.file_id  = "f8a1c0...";
query.block_id = 42;
query.preference = signaling::query_preference::kPreferLan | signaling::query_preference::kPreferLowRtt;
query.max_offers = 8;
auto query_client = *signaling::QueryClient::Create(client);
auto offers = co_await query_client->Query(query);   // → Offers{status, total, offers[]}
```

四个结果码各自回答一个不同的问题，混用会让业务无从决策：

| 码 | 含义 | 业务该做什么 |
| --- | --- | --- |
| `kOk` | 有可用候选 | 按顺序连（首位最优） |
| `kResourceNotFound` | 这个 `file_id` 从没被任何节点发布过 | 回源 / 判 404；**不要重试** |
| `kNoReplica` | 文件存在，但此刻没有可连的副本 | 等推送（订阅）或稍后重试 |
| `kSyncing` | 有副本但全在 `kBusy` | 仍给列表，让业务自己决定等不等 |

### 打分是**纯函数**，不是服务内策略

`Ranker::Score(RankInput) -> 0..1e6` 不碰时钟、不碰 I/O、不看全局状态——同一份输入永远同一个分。这不是
洁癖：分数要能上报表、能离线回放、能被单测逐项钉住，否则"为什么这条排第一"永远只有线上日志能回答。

`DefaultRanker` 的构成（`kMaxScore = 1'000'000`，基线 300k）：内网 400k / 否则 150k；同运营商 250k / 否则
60k；RTT 项在 300ms 清零、每毫秒罚 1k；计费 −250k / 否则 −50k；忙 −80k×2。`quality` 的低位是库定义的
参考约定（`quality_bits::kLan/kMetered/kBusy`、高字节存运营商号），业务想换语义就换 `Ranker`。

**`kPreferLowRtt` 改的是曲线形状，不是给 RTT 项乘个系数再封顶。** 早先的写法（`min(300k, 项×2)`）会让
5ms 和 20ms 两条都撞到 300k，偏好等于没开——封顶把快的那一端压平了。现在偏好档是"450ms 清零、每毫秒
罚 1.5k"，斜率与量程一起放大，差距才会真的被拉开。这条是用例
`query.preferences_reorder_the_candidates` 逼出来的：它断言的不是"5ms 的远端反超 20ms 的同机房"（那在
成本模型上是错的，同机房 150k 的加分不该被 15ms 翻掉），而是"两条都不在内网时，快慢差距必须被拉大"。

### 票据：`Consume` 是 `SETNX`，不是 `GET`+`DEL`

```cpp
auto signer = *signaling::HmacTicketSigner::Create(current_key, previous_key);
signaling::TicketClaims claims;   // p2p_session_id / issuer / peer / file_id / block_id / expires_unix
auto ticket = *signer->Sign(claims, now_unix);   // 签出来是一段自解释的字符串

// 兑现点在协商层（3.33），台账是独立的服务：单机用内存实现，集群用 Redis。
auto registry = signaling::MemoryTicketRegistry{};
auto first  = co_await registry.Consume(ticket, now_unix);   // true
auto second = co_await registry.Consume(ticket, now_unix);   // false
```

一次性语义必须落在**一个原子动作**上：先查再删的窗口里，两个并发的协商请求会同时拿到 `true`，票据就成了
摆设。`MemoryTicketRegistry` 用 `insert-if-absent` 实现，`Sweep(now, max_age_s)` 只回收内存，**不**让旧票
重新可用——"用过就是用过"不能被 GC 撤销。多条 `Query` 之间共享 `p2p_session_id`（同一轮查询签出的票
属于同一次 P2P 尝试），空则 `RandomHex` 现生成。

### 订阅：`CatalogService` 现在会告诉别人"什么变了"

推送的前提是能观察到变化，而原来的 `EraseOwner`/`EraseExpired` 只返回**条数**——租期到期和节点退出（最常见
的两种下线）根本发不出事件。所以这是一处**有意的破坏性改动**：

```cpp
Task<Result<std::vector<ReplicaRecord>>> EraseOwner(owner, now);
Task<Result<std::vector<ReplicaRecord>>> EraseExpired(now);
```

`CatalogObserver::OnReplicaChanged(ReplicaEvent)` 在 loop 线程同步回调，`change ∈ {kAdd,kMod,kDel}`、`expired`
标出"不是节点自己删的"。三处接线各有讲究：

- **`OnSnapshot` 走差分**：重连时的全量同步若逐条 `kAdd`，订阅者会收到"全部下线 + 全部上线"的双倍噪声。
  现在重合且状态相同不发，状态变了发 `kMod`，新出现发 `kAdd`，消失发 `kDel`。
- **`OnStatus` 每条发 `kMod`**：在线/负载变化是订阅者最关心的实时信号。
- **回调里摘自己**：`Notify` 先拷贝观察者列表再遍历，允许在回调里 `RemoveObserver`。

推送本身用 `UVPP_GO` 起协程（`PostNotify`），**绝不阻塞目录写**：一次慢客户端的 `Deliver` 不该让整个目录
同步变慢。投递失败或不在线计入 `notify_dropped`，`seq` 按 `(订阅者, 块)` 递增，客户端用 `NotifyFilter` 丢旧帧。

```cpp
// 简单形状（单块）：
auto ok = co_await query_client->Subscribe("f8a1c0...", 42, 600);  // ok->active / ok->lease_s

// 批量形状（重连后恢复 N 条订阅，一个往返）：
signaling::Subscribe batch;
batch.lease_s = 600;
batch.ops.push_back({"f8a1c0...", 42, signaling::SubscribeAction::kAdd});
batch.ops.push_back({"f8a1c0...", 43, signaling::SubscribeAction::kRemove});
auto ack = co_await client->Request(...);   // 服务端回 subscribe_ok 或 error(kQuotaExceeded)
```

推送到达时用 `NotifyFilter` 去重：`Accept(notify)` 返回 `false` 就当作没收到。

订阅有租期（默认 300s，上限 3600s）与条数上限（默认 256），过期靠 `SweepSubscriptions(now)` 惰性清理——
订阅是**租约**不是注册：客户端崩了，服务端不能永远替它保留兴趣。

### `ServiceChain`：一个槽位是部署形状，不该决定代码形状

`ServerDependencies::service` 只有一个指针，于是"目录服务 + 查询服务 + 协商服务"要么互相继承，要么由一个
上帝类转发。`ServiceChain` 把 N 个服务串成一条：**顺序即优先级**，返回 `false` 表示"不是我处理的"继续往下，
返回错误立即上抛。这样每个服务都能独立测试、独立部署、独立替换。

### 顺带修掉的一个解析面变化

`kNotify` 从"业务自便的扩展类型"变成了建模类型（`Notify{events[], seq}`），于是老测试里拿 `kNotify` 当
通用载荷载体的写法失效了——`tests/test_signaling.cc` 的离线补发用例改用协议约定的扩展段 `0x90`。这提醒
一件事：**协议里留出的扩展区间要真的用扩展区间**（0x80+），别临时借用自己将来要建模的类型号。

### 验证

Linux x86_64 / GCC 11.4：全量 **488 用例 0 失败**（56 组），其中 `query.*` 6 条覆盖"偏好重排与未知 RTT 不当 0
延迟""票据只能花一次""报价打分 + 票据验签 + 四个结果码 + 热度计数""订阅推送 `kAdded/kCorrupt` 与去重"
"租期到期后不再推送"。

## 3.31.0

### 信令走 KCP + 可达性上报：把"别人怎么连到我"变成一条协议

节点最需要告诉服务端的一句话不是"我在线"，而是"别人该往哪儿发"。三种情形互斥，按"能不能直连"排优先级：

| 情形 | 上报 | 谁给出这个地址 |
| --- | --- | --- |
| 本机有公网地址 | `kDirect`：公网 IP + **TCP** 监听端口 | 客户端（它自己知道） |
| 没有公网地址 | `kNatted`：NAT 行为 + 本地 IP + **KCP** 端口 | 客户端测 NAT 行为，**服务端**补出口地址 |
| 有端口映射 | `kMapped`：映射出的公网 IP:port（优先级最高） | 客户端（NAT-PMP/PCP/UPnP 换来的） |

```cpp
signaling::ClientOptions options;
options.transport = signaling::Transport::kKcp;
options.shared_socket = p2p_socket;   // 和 STUN/NAT-PMP 是同一个 UDP 端口
auto client = *signaling::Client::Create(loop, options);
co_await client->Connect();
auto report = co_await p2p_socket->Probe(stun_server);   // 行为 + srflx + 映射
signaling::Reachability reach;
reach.kind    = report.mapped ? ReachabilityKind::kMapped : ReachabilityKind::kNatted;
reach.local   = p2p_socket->local_endpoint();
reach.address = report.mapped_endpoint;                  // kMapped 才有
reach.behavior = report.behavior;
auto ack = co_await client->ReportReachability(reach);
// ack->observed = 服务端在这条连接上看到的我的出口 IP:port —— 没有 STUN 也能知道
```

三个刻意的选择：

- **服务端记录"它看见的"，不信"客户端说的"。** `Reachability::observed` 由服务端填，来自这条连接的源地址；
  `Session::peer_endpoint()` 就是它。NAT 的真实映射只有对端看得见，客户端自述只能当线索。
- **形状不对就当场拒绝（`kBadRequest`），不静默存一条用不了的记录。** 一条指向不存在端口的可达性记录，
  比没有记录更糟：它会让别人去连一个永远打不通的地址。拒绝用 `kResponse` 打标，`Request()` 立刻拿到错误，
  而不是挂 5 秒等超时。
- **信令与数据面必须同端口。** `shared_socket` 不是优化项：不同端口的 STUN/NAT-PMP 结论对数据面无效，
  所以节点只要有 `p2p::Socket` 就必须把它交进来（`KcpStream` 直接跑在那个 socket 上）。

### `Transport`：会话层与底下是 TCP 还是 KCP 无关

`ClientOptions::transport` / `ServerOptions::transport` 只是"拨号/accept 从哪来"的开关：`seq/ack/去重/续传/
离线队列` 全部复用，因为两者都满足 `Stream` 契约。服务端一侧是 `StreamServer::ListenKcp`（一个 socket、按
conv 分流），客户端一侧是 `p2p::Socket::DialKcp`（单端口）或 `KcpStream::Dial`（自建端口）。

为什么信令值得走 KCP：控制面要的是"小包 + 弱网 + 低延迟"，TCP 在丢包链路上会被重传串行化，几十字节的心跳/
候选受害最大；反之**长肥管道**绝不要走 KCP。

### 修掉一个会"升级即断链"的解析缺陷

`ParseMessage` 以前对所有类型都先按 TLV 校验体。于是业务扩展类型（0x80+）带一个非 TLV 的体时，客户端会把
一条**正常的**扩展消息判成线格式损坏，直接断开连接——`Unknown`（"本版本不解释、原样带过"）形同虚设。
现在只有建模过的类型才解释体，其余原样带走（`tests/test_signaling_reachability.cc` 里有一条用例钉住它）。

### 验证

Linux x86_64 / GCC 11.4：全量 **483 用例 0 失败**（55 组），其中 `signaling.reachability.*` 5 条覆盖
"KCP 信令跑在与 NAT 检测同一个 socket 上（服务端看到的端口 == 客户端数据端口）""自建端口的 KCP 信令"
"`kDirect` 缺地址被拒且不留记录""重复上报后者覆盖前者""非 TLV 的扩展体不断链"。

## 3.30.0

### `p2p::Socket`：一个 UDP 端口，一个 `RecvStart`，三班房客

P2P 节点有个物理约束：**NAT 的映射是按本地端口算的**。所以"用 STUN 问我在外面长什么样""用 NAT-PMP 开一个
映射""用 KCP 跟信令服务器说话"这三件事必须发生在**同一个 socket** 上——另起端口的 STUN 结果对数据面毫无
意义，而 NAT-PMP 若从别的端口发出，网关映射的是一个没人在听的端口（严格实现还会按源端口校验并拒绝）。

libuv 不允许：一个 `uv_udp_t` 只能有一个 `RecvStart`，第二个调用者拿到 `UV_EALREADY`。于是这个类拥有唯一的
socket 和唯一的接收回调，按载荷形状分派：STUN 看 magic cookie、NAT-PMP 看"来自网关 + 版本 0"、KCP 看前
4 字节的 conv；都不认就计数丢弃（`stats().unknown`——静默丢弃会让端口扫描在生产里隐身）。

```cpp
auto socket = *p2p::Socket::Create(loop);          // 一个端口，端口号回读
auto report = co_await socket->Probe(stun_server);  // 我是什么 NAT + 我的公网地址 + 有没有映射
auto mapped = co_await socket->MapPort(nat::Protocol::kUdp);   // 同一个端口开映射
auto session = co_await socket->DialKcp(peer);      // 同一个端口跑 KCP
// 三件事看到的都是 socket->local_endpoint() 这一个端口
```

几个刻意的选择：

- **`NatReport::directly_reachable()` 只看映射，不看 STUN。** srflx 只对产生它的那个目的地有效（凡是不是
  endpoint-independent 的 NAT 都这样），拿它当"别人能连进来"的依据，在真实网络上会稳定地错；只有端口映射
  才是"外部可以主动连进来"的事实。
- **KCP 会话的所有权在调用方。** 分发器只存 `weak_ptr`：应用放下最后一个句柄，端口上的槽位就退掉。一个
  自己持有会话的 mux 会把应用忘掉的流全部泄漏；代价是"应用先撒手、对端还在发"的报文会被计入
  `kcp_rejected`（这也正是无会话端口该有的行为）。
- **未知 conv 只在 `SetKcpServer()` 之后才被建成会话。** 纯客户端的端口不该被任何人的报文创建状态。
- **`AcceptKcp` 在没有开 server 模式时立刻 `UV_EINVAL`**，而不是挂起一个永远等不到东西的协程。
- **`nat::` 的 NAT-PMP 线格式公开了**（`PmpEncodeMap` / `IsPmpReply` / `DecodePmpMapReply` /
  `DecodePmpAddressReply` / `PmpEncodeAddressQuery` / `PmpReplyOpcode`）：一份编解码两个调用方——`nat::Pmp`
  （自己带 socket）和 `p2p::Socket`（必须用数据端口发）。`DecodePmpMapReply` 会核对回显的内部端口，
  不是我们的应答就当协议错误，而不是当成自己的映射。

用例把这些**共享**本身锁住：一个带 2x2 备用地址的 `stun::Responder` 面前，`DiscoverNat` 必须得到
"endpoint independent"（如果实现给每个探测开一个 socket，每个探测的端口都不同，结论会变成 address-and-port
dependent——这个用例就是为抓这个 bug 写的）；NAT-PMP 的假网关必须收到**本 socket 的端口**；KCP 的
dial/accept 与读写全部走这一个端口。

新增：`include/uvpp/p2p.h`（`P2pOptions` / `P2pStats` / `NatReport` / `Socket`）、`src/p2p.cc`、
`tests/test_p2p.cc`（7 个用例）、`nat.h` 里 6 个公开线格式函数。

## 3.29.0

### `signaling::CatalogService`：目录怎么同步，才不会丢块也不会重发

`signaling::` 解决了"这一条是不是刚才那条"，但 PCDN 的目录（谁有哪一块）不是一条条消息，而是一份**会长会缩的状态**：
节点上线要报块、下线要撤块、崩了要让它的块自然过期、断线重连要接着说而不是从头说。三个消息就是这个形状的全部
（`catalog_delta` / `catalog_snapshot` / `catalog_status`），服务端的状态机与客户端的本地镜像都在库里，副本表在外面。

```cpp
// 服务端：一个业务 handler，挂在 signaling::Server 上
CatalogOptions options;
options.epoch = 1;                    // 块大小一变就换纪元，老客户端会被要求全量
options.block_bytes = 8u << 20;
auto service = *signaling::CatalogService::Create(std::make_shared<signaling::MemoryCatalogStore>(), options);
deps.service = service;               // ServerOptions::on_session_closed = DropOwner 即可下线即清

// 客户端：本地镜像 + 待发队列，改完 Flush，位点自动推进
auto index = *signaling::CatalogClient::Create(client);
index->Set({.file_id = "/movie/a.mp4", .block_id = 0, .hash = h, .size = 8u << 20, .lease_s = 600});
auto reply = co_await index->FlushAll();   // 位点滑出窗口时自动改发全量
index->Touch("/movie/a.mp4", 0, 600, signaling::ReplicaState::kBusy);  // 续租走 catalog_status，不占位点
```

- **`file_id` 是规范化后的 URL 字符串，`block_id` 是块索引（不是字节偏移）**。前者省掉一张外部映射表，后者让
  "我有哪些块"天然是一张位图（8 MiB 一块 → 2^32 块 = 32 PiB 单文件上限），换块大小只换纪元不重编号。
- **位点 + 重放窗口 + `kResyncRequired`**：`base_seq` 是"我这批变更基于服务端已确认到哪一条"。正好接上就应用；
  已经应用过就吞掉；滑出窗口就回 `kResyncRequired` 让客户端改发全量——三种情况由一个整数字段判定，不需要协商。
- **去重的身份是 `(seq, 批次指纹)`，不是 `seq`**。只用 seq 会把"断线重发同一条批次"和"另一个实例从位点 0 重新
  开始、恰好也用 seq 1"混成一种，后者会被误判成"已经同步过"然后静默丢块。指纹取整条 body 的 CRC32。
- **整批全应用或全拒**：先静态校验（`max_ops`/`max_entries`/`max_file_id_bytes`/`block_bytes`/纪元），任何一条
  不合法就整批拒绝，一条都不落库——半批写入会让目录进入一个谁也没声明过的状态。
- **租期用服务端单调时钟算**（`expires_ms`，可注入假时钟），过期是**读时行为**（`Lookup` 自己过滤），
  `EraseExpired`/`Sweep` 只回收内存：清扫一停就把死副本派给客户端是不可接受的。
- **续租/改状态走 `catalog_status`，不推位点**。占位点的续租会在一次位点错位时让一串续租全回 `kResyncRequired`，
  把"轻量续租"变成"动辄全量重传"；`catalog_status` 幂等、重发无副作用。
- **按 ClientId 限流**（`TokenBucket`，默认 32/s、突发 64，snapshot/status 按条目数计费）：一个进程本地扫一遍
  目录就能把服务端打满，这条防线必须在协议层而不是业务层。
- **`ServerOptions::on_session_closed`**（`ClosedSession{client, session, user, ready}`）：会话收尾后同步回调，
  `DropOwner` 挂在这里就做到了"客户端崩了，它的块跟着消失"，不用等最长一小时的租期。
- 实测：主构型 **471 用例全绿**（53 组）、无 zlib **452 全绿**、ASan + UBSan + LeakSan **464 全绿 0 报告**，
  新增 13 条用例覆盖三消息往返、位点推进、重发去重、滑窗重全量、租期到期、续租改状态、整批拒绝、纪元不符、
  限流、会话关闭清理、按块删除。

## 3.28.0

### `signaling::`：一条"不丢、不重、断线能续"的控制通道

`stun::`/`ice::` 解决了"路在哪"，但两端还得先能**说话**：谁是谁、我上一条收到第几条、这条指令是不是刚才那条的重发。
这件事的形状也是固定的（帧、序号、确认、去重、重连补发、迁移、优雅关停），所以它进库；身份怎么签发、
资源目录里有什么、P2P 允不允许，都是业务，所以它们只是接口。

```cpp
// 服务端
signaling::ServerOptions options;
options.bind = Endpoint::AnyIpv4(9000);
options.node = "node-a";
signaling::ServerDependencies deps;            // clients/routing/auth/ids/service，缺省装内存版
auto server = signaling::Server::Create(loop, options, deps);
UVPP_GO(loop, (*server)->Serve());             // 监听 + 每条连接一个 Session

// 客户端
auto client = signaling::Client::Create(loop, signaling::ClientOptions{.server = ..., .token = ...});
auto ok = co_await (*client)->Connect();       // allocate（可选）→ hello → hello_ok → 心跳
co_await (*client)->SendFrame(...);            // 或 Send(Message)、Request(Message, timeout)
auto pushed = co_await (*client)->Receive();   // 服务端推下来的消息
```

- **线格式**：`varint(总长) + 20 字节头 + TLV body`。头是
  `ver|type|flags|reserved`、`seq`、`ack`、`request_id`、`body_len`，全部大端。`body_len` 必须与 varint 总长
  自洽（`varint == 20 + body_len`），这是刻意的**长度前缀自校验**：一个字节的偏差就是 `UV_EPROTO`，而不是
  在 TLV 层错位后读出"看起来合理"的垃圾。`max_message_bytes` 默认 64 KiB，超限**在收全之前**就报 `UV_EMSGSIZE`。
- **`seq`/`ack` 不是重传**。底下是 TCP，重传是它的事；这里的三件事是 ①重连续传的基线 ②去重锚点
  ③目录增量的位点。服务端方向的 seq 是 **per-`ClientId` 一条流，不是 per-connection**——否则重连后
  `last_server_seq` 永远对不上，队列会被整条重发或整条丢掉。`hello`/`hello_ok` 都带 `node`：节点变了就
  把 `last_server_seq` 归零，服务端也照此从队列头补（`SeqAfter` 按环形空间比较，u32 回绕不会算错）。
- **一份队列两种解释**：`ClientSlot.pending` 在线时是"已分配 seq、未 ack"，离线时就是"待补发"。
  ack 到达即出队；超 `offline_queue` 丢最旧的**非 control** 条目并计 `offline_dropped`（不静默）；
  补发时丢弃超 `offline_ttl` 的条目。`after` 会被夹到 `min(last_server_seq, next_seq-1)`，
  客户端编造"我收到第 1000 条"压不掉整个队列。
- **去重靠 `request_id`**：线性窗口（默认 256）跨重连存活，命中回 `error{kDuplicate}` 且**不执行副作用**。
  只对非应答、非心跳/ack/resume/bye 的消息生效。
- **出帧单写者**：所有出帧走一个 `Channel<Outgoing>` + `RunWriter` 协程，保证"seq 顺序 == 线序"且不会半帧
  交错；队列满（对端不读）直接关连接——等它只会拖垮整个节点。
- **关停是"让连接体面地走"**：`Shutdown()` 先给每个会话发 `bye{kShutdown}`，再逐个等它把 bye 刷上线并自己
  关连接（`WaitClosed`），宽限期剩下的才交给 `StreamServer` 强制关闭；`Close()` 才是立刻掐断。
  会话侧的读循环退出后，写循环有一个「宽限期排空」窗口，对端彻底不读也不会把会话永久钉住。
- **迁移**：`Migrate(client, "host:port")` 先发 `policy{reconnect_to}`（可靠的 control）再发
  `bye{kMigrate, detail=target}`；客户端 `migration_target()` 拿到跳板，用同一个 `ClientId` 连新节点，
  新节点看到 `hello.node` 变了就重新对齐 seq。
- **业务错误不是传输错误**：`Status`（1001 客户端未知、1002 票据被拒、4001 重复、4003 未握手、4004 需要
  重新对齐…）走 `error` 消息且**连接不断**；`ByeReason`（正常/关停/迁移/被踢/协议错/空闲超时）才是"这条
  连接结束的原因"，两者分开，各有 `ToString`。
- **五个接口就是全部扩展点**：`ClientStore`（身份）、`RoutingStore`（谁在哪个节点，TTL 自带过期）、
  `AuthVerifier`（没有默认实现——缺了它就是 `UV_ENOTSUP`，绝不放行匿名）、`IdGenerator`（雪花：41 位毫秒 +
  10 位节点 + 12 位序列，时钟回拨沿用上一毫秒、序列用满就等到时钟追上，绝不倒退）、`TicketSigner`
  （`HmacTicketSigner`：`base64url(payload).base64url(HMAC-SHA256)`，`kid` 支持换钥，`CRYPTO_memcmp` 比对）。
  内存实现在头里，单机与测试开箱可用。

不在这一版：目录/查询/协商三条业务线（3.29–3.31）、集群运维面、TLS 之外的鉴权框架、多租户计费。
细节与取舍见 DESIGN §17.36。

### 顺带修掉一个真 bug：本地 `Close()` 不会唤醒停着的 `Read()`

写这一版时发现 `Session` 关不掉：读循环永远停在 `reader.Read()` 里，`sessions_closed` 一直是 0。根因在
libuv 的语义——`uv_close()` 会让正在读的流**静默停止读取**，但**不会**回调读回调（写、shutdown、connect
的请求会被以 `UV_ECANCELED` 回调，读不会）。于是"我自己关掉这条连接"之后，停在那次读上的协程就再没有
任何事件能唤醒它，只能等 loop 整个停掉。

修法是把它变成和 `Drain()` 一样的事件：新增 `detail::StreamFailReadWaiters(core)`，在
`TcpCore::OnClosed()`/`PipeCore::OnClosed()` 里以 `UV_EOF` 唤醒停着的读；`StreamReadStop()` 顺手把
`read_callback` 清空（一次 `Read()` 只收一个块，收完就不该再有人被回调）。README 里"`Close()` 会让挂起的
`Read` 以 `UV_EOF` 返回"这句承诺，从此对真 `TcpStream` 也成立——新增用例
`stream.read_fails_when_the_stream_closes_underneath_it` 把它钉住。

### 其它

- 修掉一处真 UAF（ASan 报 `heap-use-after-free`，栈顶 `SessionImpl::Finish`）：成员协程 `Run()` 的帧里只
  保存 `this`，一旦上层 handler 先走掉，读/写循环收尾就会踩到已释放的 impl。现在 `Run()` 的帧自己持一个
  `shared_ptr<SessionImpl>`，`SessionFactory::Run` 按值收 `Session`。
- `RunWriter` 改收 `shared_ptr<Channel<Outgoing>>` 而不是裸指针（重连时换队列不再可能悬空），并支持
  `CancelToken`：关停排空有上限。
- 写循环的回调不再持 `shared_from_this()`：`Run()` 的帧里已经有 `self` 覆盖整条写循环，写循环再从
  `std::function` 参数里多持一个强引用，会让 impl 的引用计数在收尾时多减一次（ASan 里表现为 `~Session`
  上的 `heap-use-after-free`）。**协程帧里用到的对象由帧持有，不要让传出去的回调替它续命。**
- 监听句柄不再强引用 `ServerImpl`（ASan 泄漏报告里每个 `signaling::Server` 都漏掉整份 impl）：`StreamServer`
  是 impl 的成员，监听回调又存在 `StreamServer` 里，两个强引用刚好成环。改成接入时 `weak_ptr::lock()`，
  锁不到就说明服务端已在收尾，直接关掉新连接。
- 单元测试 442 → 458（新增 `tests/test_signaling.cc` 15 条 + `stream` 组 1 条回归用例）。三个构型全绿：
  主构型 458、无 zlib 439、ASan+UBSan 451（**含泄漏检查**，`detect_leaks=1`）。

## 3.27.0

### `ice::`：从"有一堆候选"到"有一条已验证的路"

`stun::` 能告诉你 NAT 把你映射成什么，`nat::` 能让网关开个洞，但它们都不回答最后那个问题：**这么多地址，
哪一对真的能通，通了之后数据从哪走。** 这件事的形状是固定的（检查、节奏、重传、角色、提名、存活），
所以它进库；凭据和候选怎么交换是业务决定，所以它不进库。

```cpp
auto agent = ice::Agent::Create(loop);              // 拥有一个 UDP socket
(*agent)->GatherHostCandidates();                    // 每个接口地址一个候选，端口 = socket 端口
co_await (*agent)->GatherReflexive({stun_server});   // 同一个 socket 上问 STUN，拿 srflx

// 通过信令交换：local_ufrag()/local_password()/local_candidates() ↔ 对端
(*agent)->SetRemoteCredentials(peer_ufrag, peer_pwd);
(*agent)->SetRemoteCandidates(peer_candidates);

auto pair = co_await (*agent)->Connect();            // 按 pair priority 逐对检查
(*agent)->Send("hello");                             // 只发给选中对端
auto packet = co_await (*agent)->Receive();          // 只收选中对端
```

- **一个 `Agent` = 一个 UDP socket**：STUN 与数据共用端口（这就是"候选"的定义），所以解复用、完整性校验、
  数据通路是同一个对象。非 STUN 报文只有在 `connected && 源地址 == 选中对端` 时才入队，其余计 `data_dropped`。
- **候选算术是自由函数**：`CandidatePriority` / `TypePreference` / `Foundation` / `PairPriority` 不需要 socket
  就能测；type preference 的顺序（host > prflx > srflx > relay）决定"直连优先于映射"，写反了只是变慢，
  而 `PairPriority` 的 `g`/`d` 写反会让两端排序不一致、偶发连不上。
- **MESSAGE-INTEGRITY 与 FINGERPRINT** 都覆盖"编码后报文的前缀"且长度字段要按含自己修补，所以它们在
  `Encode()` 之后追加（`EncodeProtected`），校验侧先扫属性表拿字节偏移再各自验（`VerifyProtected`，
  先 FP 后 MI）。SHA-1/HMAC-SHA1 抽到 `src/sha1_internal.h`，与 WebSocket 握手共用。
- **零长度属性**：`USE-CANDIDATE` 按规范就是空值，而 `stun::Message::Set()` 把空值当"删除"。新增
  `Message::SetRawAttribute(type, value)`：具名 setter 保留"空即删除"，raw 版原样追加（含空值）。
- **通配才采全集**：socket 绑在单个地址上时只生成那一个 host 候选（其它地址发不出去，只会白花 Ta 和 RTO）；
  `include_loopback` 默认关，因为回环候选 priority 最高，会赢掉真实路径。
- **角色、提名、prflx、存活**：双方都 controlling 时按 64 位 tiebreaker 收敛（`role_conflicts`）；控制侧对
  第一个成功的 pair 发 `USE-CANDIDATE`，受控侧收到后才选定（`Connect()` 在受控侧就是"等提名"）；受控侧从
  入站检查源地址学习 prflx 候选；连上后每 5s 做一次 consent 检查，连续 3 次无答复即 `Disconnect()`——
  `connected()` 变 false、挂着的 `Receive()` 拿 `UV_EOF`，下次 `Connect()` 会重建数据队列。

不在这一版：信令（`signaling::`）、TURN（`kRelay` 只留位置）、trickle/ICE restart、SDP、双栈单 agent。
细节与取舍见 DESIGN §17.35。

### 其它

- `stun::Message::SetRawAttribute()` 新增（上游可写任意属性，包括零长度）；`stun::Message::Set()` 语义不变。
- `src/sha1_internal.h`：`detail::Sha1` 从 `websocket.cc` 抽出，新增 `detail::HmacSha1`。
- 单元测试 427 → 442（新增 `tests/test_ice.cc` 15 条，含双 agent 真实对连、错误密码、取消、角色冲突、
  prflx 学习、consent 断开、数据前置丢弃）。

## 3.26.0

### 为什么加一层 TLV

`signaling::` 的消息体是"编号字段的集合"（`docs/PLAN-SIGNALING.md` §3），而它有一条硬需求：**新版本加的字段，
老版本不认识的解析器必须能原样放过**（需求 §10.5）。固定结构体的解码器做不到——它按偏移读，多一个字段
就错位；protobuf 做到了，但代价是一个代码生成环节和一套运行时。TLV 用两条 varint 买到同一个性质，
而且 20 个字段的消息只多花 20 字节左右的长度头。

它和 `stun::Message` 的属性透传是同一个契约（DESIGN §17.32），只是这里的属性是数字 tag。

### `tlv::Reader` / `tlv::Writer` / `tlv::Map`

```cpp
std::string body;
tlv::Writer writer(&body);
writer.WriteUint(0x01, seq);
writer.WriteString(0x02, peer_name);
writer.WriteBytes(0x03, token_bytes);

auto map = tlv::Map::Parse(body);
auto seq  = (*map).GetUint(0x01);       // Result<uint64_t>
auto name = (*map).GetBytes(0x02);      // Result<string_view>，指向 body 内部
auto dflt = (*map).GetUint(0x09, 3);    // 缺省值重载
```

- **零分配解码**：`Field::value` / `Field::raw` 是 `std::string_view`，指向传进来的 buffer；`Map` 只存视图。
- **透传只有一条路**：`Field::raw`（tag+len+value 的原始字节）→ `Writer::WriteRaw`，或
  `tlv::CopyUnknown(map, {懂的 tag}, &writer)` 一把拷所有不认识的字段。`WriteRaw` 会把字节先按"恰好一个
  合法字段"校验一遍，透传不是注入畸形数据的后门。
- **严格的地方都是有原因的**：非规范 varint（`0x80 0x00`）→ `UV_EPROTO`（否则同一个 tag 有两种写法，
  重复检测和"再编码逐字节相同"都不再成立）；tag 0 → `UV_EPROTO`（清零缓冲应当报错，而不是"字段 0 空值"）；
  截断 → `UV_EPROTO`；重复 tag 默认 `UV_EPROTO`，`allow_repeated=true` 放行地址列表这类真需求。
- **三个上限**：`Limits::max_field_bytes`（1 MiB，超了 `UV_EMSGSIZE`——长度字节根本不是长度，流已失步）、
  `max_fields`（1024，超了 `UV_E2BIG`，它同时界定重复检测的二次代价）、`max_bytes`（4 MiB，`Writer` 总额）。
- **写端失败粘滞**：需要多少字节先算清楚再 `append`，所以单次失败**不落半条字段**，输出串永远停在字段边界；
  失败之后所有写入都是 no-op（`ok()` 保持 false），避免"半条消息被当成整条发出去"。

### 明确不做

没有 schema、没有必填标记、没有默认值表（"哪些 tag 必填"只对某个消息类型成立，属于 `signaling::Message`）；
没有压缩/加密/校验（`filter::` 的活）；没有定宽整数访问器（定宽是消息层的约定，`GetUint` 遇到非 varint
直接 `UV_EPROTO`，不猜）。

新增 17 个用例（`tests/test_tlv.cc`）：全量 **427 用例 / 51 组**。

## 3.25.0

### 为什么加 NAT-PMP / PCP

`stun::`（3.24）回答"我在 NAT 后面长什么样"，但它只能**观察**：CGNAT 后面、酒店 Wi-Fi 后面，永远只能
打洞。NAT-PMP / PCP 是同一枚硬币的另一面——**问自己的网关开一个洞**。成功时的结果比打洞好得多：
一条入向可达的固定端口映射，对端不需要配合，也能续期。它和 `kcp::`/`fec::` 是同一层的能力：求一条
能走的路。

范围只有 `MAP`：没有 UPnP/IGD（SSDP + SOAP 是另一套栈，成功率的现实值低，定位是加速项，见 §18 新行），
没有 PCP `PEER`/`ANNOUNCE`/`THIRD_PARTY`/`FILTER`，没有 IPv6 pinhole。

### `FindDefaultGatewayIpv4()`

三个平台、三种"默认路由"：Linux/Android 读 `/proc/net/route`，macOS/iOS 走 `PF_ROUTE` sysctl 表，
Windows 用 `GetBestRoute2`。没有 IPv4 默认路由时返回 `UV_ENOENT`（这是一个合法状态，不是错误）。
`interface_name` 在 Windows 上为空——翻译 LUID 需要第二次调用，而它为一条**能用**的路由失败时并不代表
路由不能用；这个字段只是信息性的，库里没有判定依赖它。

这是一次快照，不是订阅：换网之后重新 `Create` 一个 mapper 就够（`Create` 会重读路由表）。

### `nat::Pmp` / `nat::Pcp`

```cpp
auto mapper = nat::Pmp::Create(loop);                       // 网关地址可选
auto mapped = co_await (*mapper)->ExternalAddress();        // 公网地址（NAT-PMP 才有）
auto mapping = co_await (*mapper)->Map({.internal_port = 51820});

auto pcp = nat::Pcp::Create(loop);
auto assigned = co_await (*pcp)->Map({.protocol = nat::Protocol::kTcp,
                                     .internal_port = 8080,
                                     .lifetime_seconds = 600});
```

- **`Pcp` 没有 `ExternalAddress()`**：PCP 没有"我的地址是什么"这个 opcode，`MAP` 的应答本身就带着分配
  到的外部地址。补一个只会失败的方法等于给使用者挖坑。
- **`Pmp::Map` 的 `external_address` 是空的**：NAT-PMP 的映射应答真的不带地址。文档写清楚，比编一个
  值出来诚实；要地址就再问一次 `ExternalAddress()`。
- **`lifetime_seconds = 0` 就是删除**（两个 RFC 都这么定义），`Unmap()` 是它的便利封装。
- **续期是调用方的事**：RFC 让你在授权时长的一半续期，而"这条映射还重不重要"只有调用方知道。
- **IPv6 网关直接 `UV_ENOTSUP`**：本库还没有 IPv6 路由发现，发出去的 client address 必然对不上，
  30 秒超时是最差的答案。

### 报文：两套编解码，一份校验契约

| | NAT-PMP | PCP |
| --- | --- | --- |
| 请求 | 12 字节（`ver op rsv internal suggested lifetime`） | 60 字节（24 头 + nonce 12 + proto 1 + rsv 3 + internal 2 + external 2 + suggested IP 16） |
| 结果码 | 头 offset 2（16 位） | 头 **byte 3**（8 位） |
| 绑定 | opcode + 源地址 | 96 位 nonce + 回显的 client IP |

错误码映射到 libuv：`1/4/5/9` → `UV_ENOTSUP`、`2` → `UV_EACCES`、`7` → `UV_ENETUNREACH`、
`4/8/10` → `UV_ENOSPC`（libuv 没有 `UV_EDQUOT`/`UV_EUSERS`）、`11/12` → `UV_EADDRNOTAVAIL`、
其余 `UV_EPROTO`。

**"不是我的应答"不等于"协议错误"**：回显了别的 internal port 的 NAT-PMP 成功应答、nonce 对不上的 PCP
应答，都当成"没收到"继续等（校验在 accept 谓词里，不消耗一次重传）；只有确定是给我的应答才轮到
`UV_EPROTO`（长度不够、字段自相矛盾）。这和 STUN 按 transaction id 关联是同一个契约：关联靠请求自带的
标识，不靠源地址。

### 重传与取消

RFC 的初始 250ms、逐次翻倍、9 次照抄，但**窗口封顶 30 秒**——否则 `attempts` 再大就变成"睡一小时"。
`initial_timeout`/`attempts` 可调（测试要 5ms，示例要 200ms，真实网关要默认值）。
`UV_ETIMEDOUT`（网关不说话）、`UV_ECANCELED`（调用方取消）、`UV_EACCES`（网关拒绝）是三种不同的
处理方式：重试、放弃、换路径。

每个 mapper 一个 `Session`：一条 `Connect` 到网关的 `Udp`（内核过滤其他来源，`Local()` 直接给出 PCP
需要的源地址）+ 一个 `Channel<Inbox>`。所以两个协程并发调用 `Map`/`ExternalAddress` 共用一把 socket，
靠 opcode / nonce 区分。

### `gateway_port` 只在地址不带端口时生效

一个很实际的坑：网关自己也可能在端口转发后面（云的 NAT 网关、容器里的 miniupnpd）。最初的实现无条件
用 `gateway_port` 覆盖 `gateway` 里显式写的端口，结果"我明明指定了 `192.168.1.1:50605`，包却打到
`:5351`"，一个应答都收不到。现在：**显式端口优先，`gateway_port` 只是"没写端口时"的默认值**，
`set_options` 同理。

### 用例与验证

- 新增 11 个用例（`nat.*`）：NAT-PMP 地址查询、映射与删除的字段、拒绝码映射、回显别的端口时**超时**
  而不是报协议错、重传后超时、取消；PCP 映射读到分配的地址、nonce 不匹配时忽略、结果码映射、
  IPv6 网关的明确拒绝；默认网关查询在三种平台上给出自洽结果。
- 用例全部是**进程内假网关**（loopback `Udp` + 手写应答），不需要真路由器、不需要外网，也不 flake。
- 主构型 **410 用例 0 失败**，无 zlib **392**，ASan+UBSan **404**，0 警告。
- 示例 **33 个全部 exit 0**（新增 `nat_map`：打印网关与 NAT-PMP 地址查询结果，`--map udp|tcp:PORT`
  时用 PCP 建一条 60 秒映射并立刻撤掉；网关不支持时报说明并 exit 0）。

## 3.24.0

### 为什么加 STUN

NAT 后面的进程有两件事只能问外面：自己的公网地址，以及别人从第三地发来的包会不会被丢掉。这两件事决定
"打洞值不值得试"。它们是普通 UDP 上的一次问答，不需要任何额外权限——和 §18 拒绝 `ping`/`tracert`
的理由（原始套接字要管理员权限）正好相反，所以它属于这个库。

范围严格限定在 binding 请求/应答：没有 TURN 分配、没有 MESSAGE-INTEGRITY、没有 SDP/DTLS、
没有 STUN over TCP（见 DESIGN §18 新增两行）。

### `stun::Message`

RFC 5389 报文：20 字节头（类型、长度、`0x2112A442`、96 位 transaction id）+ 4 字节对齐的 TLV 属性。

- 只解析认识的属性，其余**原样透传**：`Decode`/`Encode` 不是白名单（STUN 的扩展属性是注册制的，
  一个只认自己那几个的解码器会在遇到 ICE 的属性时把消息弄坏）。
- XOR 两套：IPv4 地址 XOR cookie；IPv6 地址再 XOR 12 字节 transaction id；端口一律 XOR `0x2112`。
- 拒绝清单：短于 20 字节、cookie 不对、声明长度越界、属性长度越界，全部 `UV_EINVAL`。
- `xor_mapped_address()` 缺失时返回 `UV_EPROTO`，不是空 `Endpoint`——没有映射地址的应答不能用。

### `stun::Client`

- `Bind(server)`：公网地址。`XOR-MAPPED-ADDRESS` 优先，没有就退到 `MAPPED-ADDRESS`（RFC 3489 服务器）。
- `Discover(server)`：RFC 5780 的映射 + 过滤分类，三到五次探测（每个探测自带超时与重试）。
- `Exchange(to, message)`：低层入口，返回 `Reply{from, message}`——**来源也返回**，因为过滤探测要看的正是来源。
- 回包按 **transaction id** 关联，不按源地址：过滤探测的整个要点就是"应答从另一个地址回来"。
- 每个地址族一个 socket（绑 `0.0.0.0:0` / `[::]:0`），所有探测共用同一个端口——那才叫一个映射。
  `local_endpoint()` 因此是 `0.0.0.0:P`：绑在通配地址上的 socket 只有发包时才知道源地址。
- 每探测独立超时 + 重试（`ClientOptions{timeout, attempts}`），全程协程、可取消。

### `stun::Responder`：为什么库里带服务端

RFC 5780 要 **两个 IP、两个端口**（`A:P1`、`A2:P1`、`A2:P2`），公网 STUN 只给单地址单端口，做不了分类。
`Responder` 就是那台服务：`CHANGE-REQUEST` 决定应答从哪把 socket 发出，回 `RESPONSE-ORIGIN`、
`OTHER-ADDRESS`、`XOR-MAPPED-ADDRESS`（外加 `MAPPED-ADDRESS` 给老客户端），认 `RESPONSE-PORT`。
没有 per-client 状态，所以 `Listen` 之后直接开始收，没有 `Serve()` 可驱动。

`change-port` 单独出现时不处理：经典 2x2 里没有 `A:P2` 这个坐标，答不出来的属性不假装能答。

### 分类：纯函数，且不猜

`ClassifyMapping(MappingProbe)` / `ClassifyFiltering(FilteringProbe)` 是导出函数——分类逻辑不需要 NAT 就能测。
`MappingProbe` 里空 `Endpoint` 表示"没测到"，因此不完整的坐标集给出 `kUnknown` 而不是一个猜的答案。

RFC 5780 的三行表严格照抄，只有一处补充：`X1=X2` 但 `X2≠X3`（只跟端口相关）不在它的表里，归到最严那一档。

### 顺手修掉的一个真 bug

`StreamServer::Shutdown` 原先只在 `Serve` 协程恢复后才清 `serving_`：`co_await Shutdown(1s)` 已返回
graceful，`serving()` 还能读成 `true`，答案取决于两个协程谁先被调度。3.24 的测试负载把它暴露出来
（`stream_server.serves_echo_and_tracks_sessions` 偶发失败，5 次单独跑又能过）。现在 `Shutdown` 在
`co_return` 之前清标志：**一次操作完成后，它的状态查询只有一个答案**。

### 用例与验证

- 新增 8 个用例（`stun.*`）：报文往返（含奇数长度属性的填充、四种地址属性、ERROR-CODE、v4/v6 XOR）、
  畸形报文四种拒绝 + 未知属性透传、分类器全组合、`Bind` 经真 `Responder`（平网映射 = 本地端口）、
  `Discover` 在双 IP 双端口上得到"端点无关/端点无关"、`Responder` 没有 alternate 时不假装处理
  `CHANGE-REQUEST`、`Exchange` 的超时与 transaction 过滤（回显改写成 0x0101 才被接受、错 tid 被忽略）、
  取消返回 `UV_ECANCELED`。
- 主构型 **399 用例 0 失败**（连续跑 3 次），无 zlib **381**，ASan+UBSan **393**，0 警告。
- 示例 **32 个全部 exit 0**（新增 `stun_probe`：进程内起双 IP 双端口 responder，再探测它）。

## 3.23.0

命名对齐：把六个传输并排看之后剩下的五处不一致一次收掉。**无破坏性变化**——能只加不改的都只加了新接口，必须改的保留旧名转发；行为与默认值一律不变。

### 为什么会有这一版

3.22.0 立起三层之后，把 `tcp / pipe / kcp / udp / http(s) / ws(s)` 的类名与接口名放到一张表里看，剩下的问题只有两类：**同一件事有两个名字**，和**同一件事在某一层没有答案**。

### 1. 地址访问器补到每一层

- `Listener` 新增 `local_endpoint()` / `local_name()`（有默认实现，返回空）：手里只有一个 `Listener` 的人（`Adopt` 进来的、自己写 accept 循环的）不必再 `dynamic_cast` 到 `TcpListener` 才能报出监听端口。
- `Stream` 新增 `local_endpoint()` / `peer_endpoint()`：协议层只在 `Stream&` 上工作，但记日志、做 ACL、按四元组分流都要地址。`TcpStream`/`KcpStream` 覆盖，`TlsStream`/`StreamFilter` 转给内层——TLS 之上的代码看到的是同一对地址。
- `StreamServer` / `http::Server` / `KcpListener` 的 `local_endpoint()` 从 `const Endpoint&` 改为返回值：`Endpoint` 是 136 字节的值类型，而指向句柄内部缓冲的引用在句柄关闭后就是悬垂引用。源码兼容（`auto`/`const auto&`/直接取 `.port()` 都不受影响）。
- `Stream` 新增 `local_name()` / `peer_name()`，`LocalName()`/`PeerName()` 保留（转发）。
- **必须改的一处**：`KcpStream::peer_endpoint()` 从 `const Endpoint&` 改成 `Endpoint peer_endpoint() const override`。同名的基类/派生类访问器返回类型不同会触发**名字隐藏**——通过 `Stream*` 调用会静默拿到基类的空实现。

### 2. `XxxPolicy` → `XxxOptions`：一个角色一个词

`StreamServerPolicy` / `StreamClientPolicy` / `DatagramServerPolicy` / `DatagramClientPolicy` 改名为 `...Options`，旧名保留为 `using`；访问器 `policy()`/`SetPolicy()` 保留为一行的转发，规范形式是 `options()`/`SetOptions()`。库里其他每一种旋钮集合本来就叫 `XxxOptions`（`KcpOptions`/`SocketOptions`/`ListenOptions`/`ClientOptions`/`ServerOptions`/`TlsOptions`）。

`fec::Policy` 不改：它描述"冗余怎么算"的算法策略并会在运行期按链路质量重算，不是构造旋钮。

`DatagramServer` 顺便补上 `options()` / `SetOptions()`（原先只有构造时那份，没有读口）。

### 3. `StreamClient` 覆盖全部连接型传输

新增 `DialPipe(name, token)` 与 `DialKcp(endpoint, kcp, socket, token)`，与 `Dial`/`DialEndpoint` 同名同尾：

| 方法 | 目标 | 重试 |
| --- | --- | --- |
| `Dial(host, port)` | TCP（解析 + 竞速） | 按 `attempts`/`backoff` |
| `DialEndpoint(endpoint)` | TCP（已解析） | 按 `attempts`/`backoff` |
| `DialPipe(name)` | pipe | 按 `attempts`/`backoff`，每次尝试新建句柄（失败的 `uv_pipe_connect` 不能复用） |
| `DialKcp(endpoint)` | KCP | 一次。KCP 的 connect 是本地动作，没有握手可失败，"重试"没有意义 |

`DialKcp` 返回 `Task` 但同步完成：统一的是调用形状（`co_await client->DialXxx(...)`），不是执行方式。保真层原样保留（`KcpStream::Dial`、`co_await ConnectPipe(pipe, name)`、`TcpStream::Create`、`Tcp::Connect`）。
`DialPipe` 返回 `PipeDial{stream, name, attempts}`——pipe 有名字没有地址，塞一个永远空的 `Endpoint` 只会让返回值说谎。

### 4. 一个计数，一个名字

`connection_count()` 成为规范名（`KcpListener`、`StreamServer`、`http::Server`）；`SessionCount()` / `ConnectionCount()` 保留为转发。`SessionSet::size()` 不动，它是容器的 `size()`。

### 5. 大小写：只给新接口定规矩

新接口一律 snake_case；`IsOpen()`/`ReadStart()`/`WriteQueueSize()` 等 `uv_*` 直译名不动。为统一大小写去改 9 个头文件、11 个源文件、11 个测试文件，换来的只是审美一致，代价是这一版的 diff 全是噪音、看不出哪些是真语义变化。统一留给 4.0（同时删掉上面所有 3.x 别名），那时它是一次单独的机械重命名提交。

### 6. 六个传输 = 六个命名空间：`tcp::` / `udp::` / `pipe::` / `kcp::` / `http::` / `ws::`

新增 `uvpp/transports.h`（`uvpp.h` 已包含），给每个传输一份 `Client` / `Server` / `Session`：

| 命名空间 | `Client` | `Server` | `Session` | 备注 |
| --- | --- | --- | --- | --- |
| `tcp::` | 新（包 `StreamClient`，只有 `Dial`/`DialEndpoint`） | 新（包 `StreamServer`） | `TcpStream` | `Listener` = `TcpListener` |
| `pipe::` | 新（`Dial(name)`） | 新（`Listen(loop, name, ...)`） | `PipeStream` | `Server::local_name()` 而不是 `local_endpoint()` |
| `kcp::` | 新（`Dial(endpoint, kcp, socket)`） | 新（`Listen(..., kcp, socket, options)`） | `KcpStream` | `Listener` = `KcpListener` |
| `udp::` | `DatagramClient` | `DatagramServer` | **无** | 报文没有会话 |
| `http::` | 已有 | 已有 | 新（= `Connection`） | |
| `ws::` | 已有 | 新（= `http::Server`） | 新（= `ws::Connection`） | 升级发生在 `http::Server` 里 |

**门面，不是第二套实现**：`tcp::Client` 只是持有 `StreamClient` 的 8 行转发，`engine()` 在每处都开着。所以"两种写法"里的第二种是引擎（跨传输、`Adopt`、`DialResult::from_cache`），不是另一条代码路径。

- 门面的 `Dial` 统一返回 `Session`（`Result<shared_ptr<...::Session>>`），不再暴露 `DialResult`：门面回答"连上的是什么"，引擎回答"过程花了多少"（`engine()->dial_count()`）。
- `udp` 故意没有 `Session`：一次交换的全部状态是 `from` + `payload`，两者都在 `Handler` 签名里；空壳 `Session` 只会让人问"它代表什么"。
- `udp::Client`/`udp::Server` 是别名（那两个类本来就是 UDP 专属），`http::Session`/`ws::Session`/`ws::Server` 也是别名——零成本。
- 门面的静态断言钉在 `tests/test_transports.cc` 里（`is_same`），别名不许悄悄变成子类或拷贝。

- `udp::Server::ContextHandler`：新增 `(self, from, payload)` 签名 + 对应的 `Listen` 重载。原来的 `(from, payload)` 保留（只统计/只记日志的 handler 不需要 server），但"收到什么回什么"不再需要把 server 存进全局变量——`self.socket()->SendTo(...)` 就在参数里。至此三种服务端的 handler 一致：能回的东西都在参数里（`Stream` / `Connection&` / `self + from`）。
`fec::Policy`、`KcpConfig` 这类历史别名不受影响。

### 用例与验证

- 369 → **391** 个用例（主构型，46 组 → 48 组）。新增 `transports.*`（4 个：`tcp::`/`pipe::`/`kcp::`/`udp::` 各一条端到端，外加 13 条 `is_same` 静态断言）、`stream_client.the_stream_reports_the_same_endpoints_as_the_server`（server / listener / stream 三层地址一致、`connection_count()` 与旧名一致）、`stream_client.dial_pipe_uses_the_same_entry_point`、`stream_client.dial_kcp_uses_the_same_entry_point`。
- 无 zlib 构型 373 用例、ASan/UBSan 构型 385 用例，均 0 失败；30 个示例全部 exit 0。

## 3.22.0

三层化：`XxxClient` / `XxxServer` / `XxxService`。**无破坏性变化**（`http::Server` 的路由成员全部保留为转发）。新增 `uvpp/stream_server.h`、`uvpp/stream_client.h`、`uvpp/http_service.h`、`uvpp/datagram.h`，`ws_client.h` 补 `ws::Client`。

### 为什么要有这一层

3.21.0 把入口点的**参数**统一了，但"谁拥有会话、谁拥有策略、业务逻辑放哪"还是散的：`service.h` 是四个自由函数，`http::Server` 把路由表和监听器混在一个类里。用户给出的模型把责任切成三段，这一版按它落地：

- **`XxxClient`**：拥有 1..N 个 `XxxStream`（竞速、连接池、重连重试），入口 `Dial`。
- **`XxxServer`**：拥有 listener + 会话集合 + 上限 + 优雅停，入口 `Listen` / `Serve` / `Shutdown`。
- **`XxxService`**：业务逻辑（路由、请求响应、协议编解码），不碰 socket 生命周期。

### 新增：`uvpp::StreamServer`（连接型传输的服务端层）

`StreamServerPolicy{listen, max_connections = 1024, shutdown_grace = 5s}`；`Listen(loop, local, Handler, policy)`、`ListenPipe(loop, name, Handler, policy)`、`ListenKcp(loop, local, Handler, KcpOptions, SocketOptions, policy)`、`Adopt(listener, Handler, policy, local)`、`Serve(token)`、`Shutdown(grace, token)` / `Shutdown(token)`、`Close()`，以及 `loop()/listener()/local_endpoint()/policy()/SetPolicy()/sessions()/ConnectionCount()/serving()`。`Handler` 是 `std::function<Task<void>(std::shared_ptr<Stream>)>`，协议形状的东西留在上层。

同一条对象覆盖 TCP / pipe / KCP：传输不同，层号不变。

### 新增：`uvpp::StreamClient`（连接型传输的客户端层）

`StreamClientPolicy{DialOptions dial, int attempts = 1, ms backoff = 200}`；`Create(loop, policy)`、`Dial(host, port, token)`、`DialEndpoint(Endpoint, token)`、`dial_count()`。重试用 `SleepFor(backoff)`，`Retryable()` 排除 `UV_ECANCELED/EINVAL/ENOTSUP/EPROTONOSUPPORT` —— 重试一个参数错误只是把同一个错误再犯一次。

`Dial` 返回 `DialResult`（`stream` + `remote` + `from_cache` + `attempts`），而不是裸 stream：重试次数是调用方判断链路健康要用的信息。

### 新增：`uvpp::DatagramServer` / `uvpp::DatagramClient`（报文型）

UDP 没有连接也没有会话，硬塞进 `StreamServer` 只会得到一个说谎的抽象，所以单列一对，`Server`/`Client` 后缀的含义与别处一致，前缀说明"报文，不是字节流"。

- `DatagramServer::Listen(loop, local, Handler, DatagramServerPolicy{max_inflight = 64})`，`Handler` 是 `(from, payload) -> Task<void>`。`Serve()` 只允许一个（第二个 `UV_EALREADY`，停止后 `UV_EOF`），事件是**电平触发**的：停止之后再 `Serve` 立刻返回而不是永久挂起。
- 超过 `max_inflight` 直接丢并计数：在已经过载的 handler 前面排队，只会给注定过期的活儿再加一段延迟。`datagrams()/dropped()/inflight()` 是观测口。
- `DatagramClient::Create(loop, DatagramClientPolicy{reply_queue = 64, timeout = 1s})`，`Request(to, payload, timeout, token)` 发出后按**发送方地址**匹配第一个应答，超时 `UV_ETIMEDOUT`、取消 `UV_ECANCELED`；`SendTo` 是 fire-and-forget，`local_endpoint()` 在首次发送后才有值。

### 新增：`http::Service`（HTTP 的路由/业务层）

路由表从 `http::Server` 抽出来：`Service` 持 `On*`/`OnWebSocket`/`Resolve(method, path)`/`ResolveUpgrade(path)`/`AllowHeader(path)`/`route_count()`/`upgrade_count()`，`Match{handler, upgrade, allow, path_known, method_not_allowed()}`。`http::Server` 现在持 `std::shared_ptr<Service>`，`On*` 全部转发，新增 `UseService(shared_ptr<Service>)` / `service()` / `shared_service()` —— 路由可以在多个 server 之间共享（同一份 API 挂 HTTP 和 HTTPS 两个端口，不用注册两遍）。

`Resolve` 内部已经折叠了 `HEAD → GET` 回退与 404/405 判定，`Server` 只剩"拿 match、调 handler、写响应"。

### 新增：`ws::Client`

`ClientOptions{handshake, connection, tls_context}` + `Create(loop[, options])` + `Dial(url[, handshake], token)`，内部就是 `ws::DialUrl`，把"每次拨号都重复一遍的默认值"收成成员。**没有 `ws::Server`**：`ws://` 是 HTTP/1.1 连接换了协议，服务端在 `http::Server` 里是一次升级（`http::Service::OnWebSocket`），单独造一个 `ws::Server` 就得重写或藏起 HTTP 那一半。逐次 `Dial` 的 handshake 按字段合并（空的字段回落到默认值）。

### 用例

新增 `tests/test_stream_server.cc`（4）、`tests/test_stream_client.cc`（3）、`tests/test_datagram.cc`（4）、`tests/test_ws_client.cc`（3）。用例 369 → **383**。

## 3.21.0

入口点契约：一个库只该有一种"拿到 client / server"的形状。**一处破坏性变化**（`http::Client::Create` 的返回类型），其余全部向后兼容。

### 入口点契约（`docs/DESIGN.md` §17.28）

把所有层的入口点并排写出来，接缝立刻显形：六个入口三种报错方式（`int* error` / `Result` / 裸指针）、两种 loop 来源（显式参数 / `Loop::Current()`）。契约把它们收成一条：

- **动词**：客户端 `Dial`，服务端 `Listen`，accept `co_await listener->Accept(token)`。`Connect`/`Bind` 只属于 libuv 保真层（`Tcp`/`Udp`/`Pipe`）。
- **参数顺序**：`(loop, 目标, 自己的 Options, 通用 ListenOptions, CancelToken)`；loop 永远显式。
- **报错**：入口点返回 `Result<T>`；`int* error` 只留在"给 libuv 句柄套壳"的工厂上（`Tcp::Create`、`TlsStream::Create`）。
- **命名**：旋钮结构体一律 `XxxOptions`。

### 破坏性：`http::Client::Create` 改成 `Result`

```cpp
// 之前
int error = 0;
std::shared_ptr<Client> client = Client::Create(loop, options, &error);
// 现在
Result<std::shared_ptr<Client>> created = Client::Create(loop, options);
if (!created) return created.error();
std::shared_ptr<Client> client = std::move(*created);
```

客户端入口不该是全库唯一用出参报错的地方。`ws::DialUrl` 内部同步改掉。

### 新增：`ListenOptions` 与显式 loop 的 `Listen`

`struct ListenOptions { int backlog = 128; }` 装"每个监听 socket 都有"的东西（backlog 同时是 accept 队列上限）。`TcpListener::Listen(loop, local, ListenOptions)`、`PipeListener::Listen(loop, name, ListenOptions)`、`KcpListener::Listen(loop, local, KcpOptions, SocketOptions, ListenOptions)` 现在尾巴一致。旧的 `(local, backlog)` 与 `(name, backlog)` 保留并转发到新形式（仍走 `Loop::Current()`，为空的语义不变）；`nullptr` 显式传入是 `UV_EINVAL`，不再去猜。

### `KcpConfig` → `KcpOptions`

与其他旋钮结构体对齐；`using KcpConfig = KcpOptions;` 保留，老代码原样编译（`tests/test_api_surface.cc` 里用 `static_assert` 钉住"是别名，不是第二套类型"）。

### 类型后缀规则（只写进文档，不改名）

`Stream` = 一条已建立的连接（无策略）；`Listener` = 传输层 acceptor（只 accept，不持会话）；`Client`/`Server` = 协议层端点（有池/路由/优雅停）；`Connection` = 一次协议会话。所以**不**把 `TcpStream` 改成 `TcpClient`、也**不**把 `TcpListener` 改成 `TcpServer`：那会许诺它们并不具备的策略层。规则与四个反例写进 `docs/DESIGN.md` §17.28，选型表写进 README。

### 用例

新增 `tests/test_api_surface.cc`（4 例）：`nullptr` loop 是 `UV_EINVAL`（TCP/pipe/client 三条）、显式 loop 的 `Listen` 真的绑上并回读端口、`Client::Create` 的 `Result` 形态、旋钮结构体命名与 `ListenOptions` 默认值。用例 365 → **369**。

## 3.20.0

HTTP/1.1 与 WebSocket 的高层封装，加上一层**应用层内容编码**。**无破坏性变化**。新增 `uvpp/url.h`、`uvpp/http_client.h`、`uvpp/http_server.h`、`uvpp/ws_client.h`、`uvpp/compress.h`；`http.h`/`websocket.h` 补了 HTTP 客户端与服务端所需的少量成员（`ClientResponse` 加了 `content_encoding`/`decoded`，`Options` 加了 `deflate`）。

### 新增：`uvpp/url.h`

`Url::Parse()` 按 RFC 3986 拆五段，`Resolve()` 处理 `Location:` 的全部形状（绝对、`//host`、`/abs`、`rel`、`../`、`?q`），`Origin()` 是连接池的键，`Target()` 是请求行上的 origin-form。不做 percent 解码（由应用决定），不做 IDNA（非 ASCII 主机名直接拒绝，而不是静默改写）。

### 新增：`http::Client`

连接池（`max_idle_per_origin` / `idle_timeout`）、重定向（301/302/303/307/308，303 与 301/302 上的 POST 退化成 GET，307/308 重放方法与体）、每请求总截止时间、`Accept-Encoding` 与透明解码、TLS（`https` 自动握手并校验主机名）、以及"池里的连接可能已经死了"的重放规则：一个字节都没发出去（或方法幂等）时在新连接上重试一次。入口：`Get`/`Head`/`Post`/`Put`/`Del`/`Do`/`Open`。

### 新增：`http::Server`

accept 循环（`max_connections` 上限）、每连接一个 keep-alive 协程（空闲截止时间）、路由表（`On*` + 末尾 `*` 前缀匹配，先注册先赢）、正确的错误响应（405 带 `Allow`、413/431 来自 `Limits`）、`HEAD` 落到 `GET` 路由并抑制体、`Expect: 100-continue` 自动应答、`Shutdown(grace)` 优雅停（报告 `forced`）、以及 WebSocket 升级交棒（`OnWebSocket`）。

### 新增：`ws::DialUrl` 与 `permessage-deflate`

`DialUrl(loop, "ws://…")` / `wss://` 一次调用完成 TCP/TLS + 握手。`Options::deflate`（`enabled`/`level`/`min_bytes`/`no_context_takeover`）打开 RFC 7692：客户端 offer、服务端在 101 里接受，默认双向 `no_context_takeover`（与浏览器一致）；RSV1 只在"已协商 + 数据消息首帧"合法，其余 1002；解压后仍受 `max_message_bytes` 约束；压不动的消息自动退回不压缩帧。

### 新增：`uvpp/compress.h`

`ContentCodec`（identity/gzip/deflate）、`AdvertisedEncodings`、`NegotiateEncoding`（q 值、`*` 通配、`identity` 作下限）、`Compress`/`Decompress`/`DecompressDeflateLenient`、`IsCompressedMediaType`、`CompressionOptions`。服务端只在 `min_bytes` 以上、非已压缩类型、handler 没自己设 `Content-Encoding`、非 204/304 时压缩，并补 `Vary: Accept-Encoding` 与压缩后的 `Content-Length`；客户端解码有 `max_decoded_bytes` 上限（默认 16 MiB）。zlib 仍是可选依赖（`UVPP_FILTER_ZLIB`），没有它时相关 API 返回 `UV_ENOTSUP`，HTTP/WS 其余部分不受影响。

### GCC 11 的协程坑：这次是聚合临时量

崩溃现场是 HTTP/WS 用例在 GCC 11.4 上偶发 double-free，ASan 指在调用方帧。最后用跨 TU 的最小复现（一个含 `std::string` + `vector` 的聚合体，15 种调用形态）钉死了机制：**`co_await` 完整表达式里创建的、聚合初始化出来的非平凡临时量，会被 GCC 11 在错误位置/错误次数析构**；具名局部变量、工厂返回值、`shared_ptr` 参数都安全。

修法不是绕过，而是改形状（含"默认实参也算调用点"，见下条"修掉的问题"第 7 条）：`ws::Accept`/`Dial`/`DialUrl` 改成 Op 对象模式（公开函数是普通函数，owning 输入进堆上的 `AcceptOp`/`DialOp`/`DialUrlOp`，协程只收 `shared_ptr<Op>`）；库内与测试里不再把 `{}` 写在 `co_await` 表达式内。规则写进 `docs/DESIGN.md` §17.27 与 `include/uvpp/coro_io.h`，后来所有新代码都按它写。

### 修掉的问题

1. **`websocket_and_wss_upgrade_over_the_same_server` 这个用例本身不成立**：库不做 TLS 嗅探（也不该做），TLS 端口只服务 TLS，明文 ws 到 TLS 端口必然 `EPROTO`。改成起两个监听器（明文 + TLS）共用同一份帧层代码，各自跑一遍回显。
2. **`Content-Length` 与压缩顺序**：先编码再算长度，`HEAD` 与 `GET` 的长度必须一致（用例 `head_describes_the_encoded_body_it_does_not_send` 钉住）。
3. **`HEAD` 响应的空体不能被解码**：`payload.empty()` 时跳过解码，`content_encoding` 仍然如实上报。
4. **`application/wasm` 不是压缩格式**：从"已压缩 media type"名单里移出（gzip 它仍有收益）。
5. **小窗口协商要么满足要么拒绝**：`server_max_window_bits` 非 15 时直接不接受扩展，而不是假装接受。
6. **解压炸弹**：HTTP 侧 `max_decoded_bytes`、WS 侧解压后再查 `max_message_bytes`，两条用例分别验证。
7. **`ws::DialUrl` 不再给 `handshake` 默认实参**：`const HandshakeOptions& handshake = {}` 会在**调用点**物化出一个聚合临时量，正好落进上面那条 GCC 11 的坑（示例 `co_await ws::DialUrl(loop, url)` 实测 `free(): invalid pointer`）。拆成 `DialUrl(loop, url)`（内部自建默认值）与"显式传 `handshake` + 可选 TLS/选项/取消"两个重载，最简单的那次调用不再在用户帧里造临时量；行为不变，只是没有静默的地雷。

### 用例与示例

`tests/test_url.cc`（URL 解析/解析相对引用）、`tests/test_http_server.cc`（路由、keep-alive 复用、重定向、HEAD、405/404、TLS、WS/WSS、优雅停）、`tests/test_compress.cc`（协商矩阵、gzip/deflate 往返、炸弹与截断、服务端协商与客户端解码、HEAD 一致性）、`tests/test_ws_deflate.cc`（帧层双向、RSV1 未协商即 1002、握手协商、对端没要求就退化成明文、解压上限）。用例数 335 → **365**；示例 28 → **29**（`examples/http_client.cc`）。

## 3.19.0

KCP：一个 socket-free 的 ARQ，加上一层把它变成 `Stream` 的胶合。**无破坏性变化**；vendor 了 `skywind3000/kcp`（MIT）并打了一个补丁。新组件默认开启，`-DUVPP_KCP=OFF` 可以完全关掉（不编 `ikcp.c`、不定义 `UVPP_HAS_KCP`、不进安装导出）。

### 新增：`uvpp/kcp.h` —— `KcpConn`

`Send`/`Recv`/`PeekSize`/`Input`/`Update`/`Check`/`Waitsnd`/`Stats`/`ApplyMode`/`SetStreamMode`，加上 `KcpConfig`（`Preset(KcpMode)` 给出 kcptun 的 normal/fast/fast2/fast3 四档）、`KcpStats`（23 个字段，含 `retransmits`/`waitsnd`/`rto_ms`/`dead`）。`KcpConn` 不持有 socket：构造时只给一个 `OutputFn`，所有出站数据报从这里离开。这让它可以跑在虚拟链路上（用例里是"虚拟时钟 + 丢包 + 重排"），也可以挂在 UDP 之外的数据报通道上。

### 新增：`uvpp/kcp_stream.h` —— `KcpStream` / `KcpListener`

`KcpListener::Listen(loop, local, config)` 一个 `Udp` + 一个 `Timer`，按数据报里的 conv 分用会话；`KcpStream::Dial(loop, remote, config)` 同步返回（不是 `Task`，因为 bind/connect 都是即时的），`Adopt()` 接管 listener 的会话。两者都实现 `Stream`/`Listener`，所以 `ReadFrom`/`WriteTo`/`Drain`/`Shutdown`/`Serve`/`GracefulStop` 一行不改就能用。`Stream` 基类顺带补了 `ReadFrom(Stream*)`/`WriteTo(Stream*, ...)` 重载：`Accept()` 返回的是 `shared_ptr<Stream>`，没有这两个重载，多态代码拿不到 `co_await` 的写法（模板版需要具体类型的 `ReadStart`/`Write`，用概念 `CallbackTransport` 把两者隔开了）。

### 新增：`uvpp/detail/endian.h` 与 `third_party/kcp/`

`uvpp_load_le16/32/64`、`uvpp_store_le16/32/64`、`uvpp_load_be16/32`、`uvpp_store_be16/32`（C 兼容的 `static inline`，`memcpy` 实现，无对齐/别名 UB）。vendored ikcp 打 patch 0001：四个 wire codec 函数改用它们，线上格式不变、与 stock ikcp / kcptun 互通，但把 KCP 头的布局收敛到全库唯一一处。出处、日期、hash 与补丁说明见 `third_party/kcp/README.md`。

### 十一个被用例和探针抓出来的 bug

1. **FIN 和 ACK 撞命令码**。第一版 FIN 是 24 字节、`cmd=0x52`，而 ikcp 的 `IKCP_CMD_ACK` 正好是 82=0x52：只有 ACK 的数据报恰好 24 字节，于是所有 ACK 都被当成 FIN，200KB 回环在第一个 ACK 就 EOF。改成 8 字节（conv + `"uvpp"`）：任何合法 ikcp 数据报都 ≥ 24 字节，永不误判。
2. **FIN 只发一次**。loopback 高负载下 UDP 会丢，单个 FIN 丢了对面就挂到 `dead_link`。改成每 200ms 重发、最多 20 次。
3. **`SendFin` 被 `fin_received` 挡住**。对端先半关闭时 `fin_received` 已经是 true，我们自己的 FIN 永远不发，对端的 `Read` 永远等不到 EOF——两个方向是独立的，这个门必须去掉。这是 200KB echo 用例最后卡住的原因。
4. **`Stats().retransmits` 被当成瞬时值**。遍历 snd_buf 累加 `xmit-1`，段被 ACK 后离开 snd_buf、计数归零，用例断言"发生过重传"必然失败。改成在 `Update()` 前后各采样一次、只累加正增量。
5. **未 bind 的 `uv_udp_t` 上 `SetOptions` 返回 -9**（libuv 惰性建 fd，`UV_EBADF`）。`Listen` 改为先 bind 再设选项，并把 `reuse_address/reuse_port` 转成 `Bind()` 的 flags。
6. **已 connect 的 UDP 上调 `SendTo` 返回 `UV_EISCONN`**。加 `connected` 标志，出站走 `Send()`。
7. **`ikcp_send` 的单次上限**是 `IKCP_WND_RCV = 128` 段（`ikcp.c` 里的 `const`，不在头文件），一次 `Send(200KB)` 被拒。`KcpConn::Send` 夹到 127 段/次，其余靠返回值背压。
8. **listener 的会话被 conv 撞掉**。`Dial` 沿用 `KcpConfig::conv`，多个客户端拿到同一个 conv，服务端 demux 到一个会话上。`Dial` 改为总是随机 conv。
9. **park 的等待者会第二次消失**。`WriteV`/`Drain`/`Read` 用 vector-of-ParkNode 记等待者，第二次挂起后节点从列表里凭空消失（打印确证 `readers=0`、`rx=128360` 无人取、coroutine 永不 resume）。`Read` 改成单读者槽（`Stream` 只有一个读者，槽位比列表诚实，唤醒就是一次 compare-and-reset）；`WriteV`/`Drain` 改成按 tick 轮询——KCP 只在 tick 上推进，等一个 tick 是零成本，而 `WaitClosed`/`Accept` 仍用列表（它们真的可以多人等）。

10. **`KcpStream::loop()` 恒为 null**。构造函数先把 `socket` move 进 `impl_`，再用 `socket->loop()` 取 loop——此时形参已经是空指针，于是每个 dial 出来的流的 `loop()` 都返回 null。后果是 `UVPP_GO(stream->loop(), ...)` 把任务**静默丢弃**（`Spawn(nullptr, ...)` 只释放帧、不运行），而这正是头文件注释里推荐的用法。修法是 move 之前先取 loop；那个新加的"`loop()` 必须等于 dial 用的 loop"断言就是抓它的用例。
11. **`Close()` 丢掉发送队列**。这是最后抓到、也最危险的一个：`Close()` 发完 FIN 立刻关 socket，而 `Write()` 只保证"交给 ARQ"，不保证"已送达"——所以 `写 200KB → Close()` 在 loopback 上只到 107016 字节，剩下的被 FIN 截断，且没有任何错误返回（`Shutdown()` 才是排空的那个，但没人会想到必须先用它）。现在 `Close()` 是**优雅关闭**：队列非空则进入 lingering 状态——停止读（读者拿 `UV_EOF`）、拒绝写（`UV_EPIPE`）、保留 tick 继续推进 ARQ，等 `Waitsnd() == 0` 再发 FIN，FIN 重发 3 次后拆 socket；整个过程由 `SetLingerTimeout`（默认 5s）封顶，对端消失（`dead_link`）或超时立即收尾。队列为空的关闭（绝大多数用例和空闲会话）行为不变，仍然是立即拆。配套加了 `Abort()`（硬关，丢弃队列，listener 关闭与超时路径用）、`IsClosing()`，listener 的 `Reap()`/`SessionCount()` 不再把 lingering 会话当成已死会话丢掉（否则它们拿不到 ACK）。lingering 期间会话自持一份 `shared_ptr`，所以 `~Loop` 也要能收掉它：`Loop` 原有的 `detail::LoopChild` 关机链（DNS resolver 用的那个）现在有 `detail::AttachLoopChild`/`DetachLoopChild` 两个适配器，lingering 会话挂在它上面，在协程销毁与句柄关闭之前干净收尾——ASan 的 leak 检查就是在 echo 用例上发现这一步缺失的。

### 示例与测试

新增 `examples/kcp_echo.cc`：listener 用 fast2 档位 echo，客户端依次发 15B / 4KB / 96KB 并读回，打印 `rtt/retransmits/waitsnd`，然后 `Shutdown()` 等到对端 FIN 变 EOF。新增 `tests/test_kcp.cc`（12 例：虚拟链路上的投递、重排、丢包恢复、`dead_link`、背压、stream/message 两种模式、`ApplyMode` 热切换）与 `tests/test_kcp_stream.cc`（6 例：真 loopback UDP 上的 echo、半关闭变 EOF、每 peer 一个会话、parked read 可取消、第二个并发 `Read` 拿 `UV_EBUSY` 且 `loop()` 是 dial 用的那个、`写满 200KB 直接 Close()` 不截断）。用例数 317 → **335**，示例 27 → 28。

## 3.18.0

四块"零依赖、纯计算、可完全单测"的基础设施：时钟、编码与校验和、链路质量观测、令牌桶限速。**无破坏性变化**，只在 `uvpp/` 里新增四个头文件与一个示例。

### 新增：`uvpp/clock.h`

`MonotonicNanos/Seconds`（`uv_hrtime`，与 libuv 定时器同源）、`UnixMillis/UnixSeconds`、`Stopwatch`（`ElapsedNanos/Micros/Millis/Seconds`、`Restart`）、`NanosFromMillis/Micros/Seconds`、`FormatRfc3339`/`ParseRfc3339`。RFC 3339 用 Howard Hinnant 的 civil-from-days 纯整数算术，不走 `strftime`/locale/`gmtime_r`：跨平台行为一致，也不受 locale 把数字换成别的东西的影响。解析只接受 `Z`（`+08:00` 明确 `UV_EINVAL`），小数位任意长度但截断到毫秒。

### 新增：`uvpp/util.h`

hex、base64（url-safe / padding 开关 / 双字母表兼容解码）、percent-encoding、`Crc32`（IEEE，zlib 同款）、`Crc64`（XZ 同款）、`HexDump`（对齐 `hexdump -C`）。两个 CRC 都支持把上一次结果当 `seed` 串联分段。`util` 里**没有** MD5/SHA/BLAKE3：那是密码学，会把这个头文件从零依赖变成"依赖一个 crypto 库"，需要 AEAD 时 `filter::MakeCipher` 已经在。

### 新增：`uvpp/quality.h`

`LinkQuality`：固定 256 样本环算 RTT 的 min/mean/p50/p95/p99/max（nearest-rank，微秒级，可挂在指标定时器上）、RFC 3550 jitter、三口径丢包（显式 / 序号缺口 / 重排）、最近 1 秒的滑动 goodput、重传与 FEC 恢复计数。纯计算：不碰 loop、不发包、不启线程。

### 新增：`uvpp/rate_limit.h`

`TokenBucket`：`TryTake(n, now)` / `Available(now)` / `NanosUntil(n, now)` / `Configure(rate, burst, now)`，时间全部显式入参，所以决策是纯函数、可完全单测。`NanosUntil` 对"永远得不到"（请求量超过 burst、或 rate 为 0）返回 `UINT64_MAX`；时间倒退不铸币；`Configure` 收紧容量时会把已有令牌夹到新容量。

### 一个被自己的用例抓出来的环形窗口错误

`LinkQuality` 的 goodput 环第一版把"下一个写入槽"当成了"最老的槽"：写入永远落在同一个槽里，滑窗推进时反而把刚写满的那个槽清掉，实测 60 Hz 模拟下速率每 7 个 tick 归零一次。正确做法是——写入槽是**当前**区间，推进时要清的是**前方 steps 个即将复用的槽**，当前槽那不足一桶的流量必须留着。改完后 1100 B × 60 tick/s 的模拟给出 54.8 KiB/s（应得约 63 kB/s 的最后 1 秒窗口），单测也从错误的 8 000 bps 期望改成正确的 80 000 bps（1000 B / 100 ms = 10 000 B/s）。

另外两个同源的小坑：`window_start_ == 0` 当"还没开始"的哨兵是错的（0 是合法时间戳，测试全程用显式时间），改成独立的 `window_started_` 标志；`TokenBucket::NanosUntil` 的无条件 `+1.0` 取整把精确的 100 ms 变成 100 ms + 1 ns，改成先减亚飞秒 epsilon 再 `ceil`。

### 示例与测试

新增 `examples/link_quality.cc`：60 Hz 模拟链路 2 秒，一路喂 `LinkQuality` 与 `TokenBucket`，打印 RTT 分位、jitter、三个丢包口径、goodput、FEC 计数、桶剩余，末尾再演示 base64/CRC/时间戳。新增 `tests/test_clock.cc`（6 例）、`tests/test_util.cc`（9 例）、`tests/test_quality.cc`（9 例）、`tests/test_rate_limit.cc`（7 例），全部用已知答案：CRC32("123456789") = `0xCBF43926`、CRC64 = `0x995DC9BBDF1939FA`、RFC 4648 七组 base64 向量、`2026-12-22T05:00:00.123Z` = `1797915600123`。用例数 286 → **317**。

## 3.17.0

TSan 全绿：全量插桩下 **0 条报告**，CI 门也从"按帧过滤"收紧成"报告数必须为 0"。改动全在 `tests/`，库的 API 一行没动。

### 为什么值得做

上一版把库层的两处跨线程握手改成了原子标志，但把剩下 34 条报告**归到了测试侧噪声**里。这版把噪声清干净，理由是"门只有两种状态才有意义"：要么 0，要么红。允许 34 条的过滤器会让人习惯忽略日志，真正的第 35 条就淹在里面了。

### 怎么清的

- **载荷换成 `Cell` / `Text` / `Guarded`**。`tests/test_fs.cc`（`fd`、`written`、`read_bytes`、`final_size`、`FileStat`、`DirEntry` 列表）、`tests/test_udp.cc`（`received`、`datagrams`、`last_size`、对端端口）、`tests/test_pipe.cc` 与 `tests/test_tcp.cc`（`received`）、`tests/test_stream.cc`（`PressureReport`、`left`、`queued_before`）。容器类载荷用新加的 `uvpp_test::Guarded<T>`（mutex + `with(fn)`），标量用 `Cell<T>`。
- **"在测试线程读 loop 所属状态"的一律搬上 loop 线程**：`timer->IsActive()` / `IsRepeating()`、`signal->IsActive()`、`fs->Pending()`、`channel->ParkedReceivers()`、`file` 句柄本身，都用 `RunInLoopSync` 或 `MakeOnLoop` 回传。
- **线程池填充的缓冲区在 loop 线程上比较**：`test_fs` 的 `in` / `target[i]` / `first` / `second` 由 uv 的线程池写入，主线程比较就是竞争，改到一个 `RunInLoopSync` 里做。

### 一个真被这次清出来的语义错误：发布顺序

把 `read_status` / `read_bytes` 拆成两个原子之后，`test_fs` 在 TSan 构型下开始偶发失败（`read_bytes == 0` 但 `read_status == 0`）。原因不是竞态而是**顺序**：回调先写 `read_status` 再写 `read_bytes`，而主线程只等 `read_status`——它可能看到"完成"却看不到数据。规则是 **flag 最后写**：payload 存完再存那个被 `WaitFor` 轮询的格子。`test_udp` 的 `last_size`/`datagrams` 同病同修。这条规则现在写在 DESIGN §17.22 里，因为它是所有"poll 一个格子、读另一个格子"的测试的通用陷阱。

### 结果

`-DUVPP_SANITIZE=thread`、全量插桩、286 个用例：**0 条报告、0 失败**。CI 的 `linux-x64-gcc-tsan` job 现在只要出现任何一条报告就红。

## 3.16.0

跨线程握手的原子化 + 一条只盯库层的 TSan CI 门。**无破坏性变化**（`RunInLoopSync`/`CloseAndWait` 的实现改了，语义不变）。

### 修：两处跨线程握手改成 atomic + 无锁通知

`Loop::RunInLoopSync` 与 `Handle::CloseAndWait` 原来是"回调线程加锁写 `bool done`、等待线程加锁等"的对称写法。现在只有**等待线程**碰 mutex，回调线程改成 `done.store(release)` + `notify_all()`，等待线程的谓词 `done.load(acquire)`。理由有两条：

- 载荷就是一个 bool，双向加锁只买到一次跨线程锁交接（TSan 会把这种"同一把锁被两个线程轮流持有"的模式报成 `double lock` / `data race` 对，噪声压住了真信号）。
- 语义没变：`notify` 丢不掉唤醒——等待方在进 `wait` 之前先重查谓词。

`uvpp_test::Cell<T>`（回调写、主线程轮询读的计数器，74 处改成 acquire/release）与 `uvpp_test::Text`（同类字符串）也在这版里，测试体一行没动。

### 新增：TSan CI 门（只对库层报错）

`.github/workflows/ci.yml` 多一个 `linux-x64-gcc-tsan` job：`-DUVPP_SANITIZE=thread` 构建后跑全量用例，**只有当某条报告的竞争访问点（`#0` 帧）落在 `src/` 或 `include/uvpp/` 时失败**（vendored libuv 与 sanitizer 运行时自身的帧不算）。实测基线：库层 **0** 条，测试驱动层 **34** 条（`tests/` 的"回调写局部量、主线程轮询读"以及"在测试线程读 loop 所属句柄状态"，后者本来就是头文件明确禁止的用法，见 DESIGN §17.22）。

### 修：三处"报告栈顶落在 uvpp 帧上"的测试侧问题

TSan 顺带把三个真实的 footgun 照出来了：

- `Channel::ParkedReceivers()` / `ParkedSenders()` 计数时会剪掉死节点，也就是**会改容器**，而它原来只被标成"diagnostics for tests"，测试就在主线程直接调。现在注释写明"loop-thread call"，测试改到 `RunInLoopSync` 里查。
- UDP 两例与 TCP 多客户端一例里，回调写入的 `Endpoint` / `std::string` / `std::size_t` / `std::set<std::string>` 载荷被主线程读。改成"回调只取标量进 `Cell`"，容器用新加的 `uvpp_test::Guarded<T>`（带锁 payload）。

改完 34 条报告里没有一条的访问点在库层。

### 文档

DESIGN §17.22 记了这一版的方法论：为什么握手不用双向锁、为什么 TSan 的混合插桩会产出互相矛盾的报告（曾在"只插库"的构型下看到同一个 `SyncState` 同时被主线程与 loop 线程析构的两条报告——那是不完全插桩的假象，已回退）。

## 3.15.0

OS CSPRNG（`uv_random`）。**无破坏性变化**（新增 `uvpp/random.h`）。

### 新增：`uvpp/random.h`

- `RandomBytes(void* buffer, size_t size)`：阻塞形式（`uv_random` 的 `cb == NULL` 分支），无 loop、无句柄、任意线程；空指针非零长度 `UV_EINVAL`，超过 2 GiB `UV_E2BIG`。
- `RandomUInt64(uint64_t*)`、`RandomHex(std::string*, size_t bytes)`：后者产出 2×bytes 个小写 hex 字符，内部按 1 KiB 分块，**失败时把出参清空**，不留半截 id。
- `Task<Result<void>> RandomFill(Loop*, void* buffer, size_t size)`：`uv_random` 的线程池形式；`uv_random` 的 `flags` 在这个 libuv 版本里必须是 0，同步形式也不需要 `UV_RANDOM_WAIT`（`uv_random` 会直接 `return UV_EINVAL`）。

### 一个生命周期细节（DESIGN §17.21.3）

请求状态用 `shared_ptr` 引用计数，请求本身由完成回调 `delete`：等到一半被取消（协程帧销毁）时，worker 线程仍在跑且一定会回调，光靠"协程帧里的局部量"会 UAF。回调只碰 `req->data` 与 `shared_ptr<RandomState>`，因此帧先死、请求后死都是安全的。

### 示例与测试

- `tests/test_random.cc`（7 个用例）：两次 64 字节抽取不同且都不是全零、零长度 no-op 不动原缓冲、`RandomUInt64` 的 8 次抽取互异、hex 的长度/字符集/两次不同/5 KiB 分块路径/`nullptr` 报错、协程 `RandomFill` 填满 loop、两路并发同时完成、协程形式的 `loop == nullptr` 与 `buffer == nullptr`。合计 **286 个用例**。

## 3.14.0

子进程（`uv_spawn`）。**无破坏性变化**（新增 `uvpp/process.h`；`Handle` 多一个 `raw_handle()`）。

### 新增：`uvpp/process.h`

- `Process::Spawn(loop, ProcessOptions, int* error = nullptr)`：`ProcessOptions{file, args（不含 argv[0]）, env（非空 = 替换，空 = 继承）, cwd, stdin_mode/stdout_mode/stderr_mode, detached, uid, gid}`；失败返回 null + `UV_ENOENT`/`UV_EACCES`/`UV_E2BIG`。
- `StdioMode{kInherit, kIgnore, kCreatePipe}`：`kCreatePipe` 时 `StdinPipe()/StdoutPipe()/StderrPipe()` 给出三个**普通 `Pipe`**，读写、`ReadUntil`、`Shutdown`、`Close` 全部复用现有流设施。
- `ExitStatus{code, signal}` + `Exited()/Signaled()/Ok()/ToString()`；`OnExit(cb)` 在 loop 线程回调，`HasExited()`/`status()` 任意线程可读，`Kill(signum = SIGTERM)`。
- `Task<Result<ExitStatus>> Process::Wait()`：协程里 `auto status = co_await child->Wait();`，`Wait()` 自己保活 wrapper，子进程比所有外部引用活得久也不会 UAF。
- `Handle::raw_handle()`：`uv_handle_t*` 逃生口（把 `uv_pipe_t` 交给 `uv_spawn` 就是靠它）。

### 两个真实缺陷（写进 DESIGN §17.20）

- **`UV_*_PIPE` 标明的是子进程那一端**：子进程读 stdin 是 `UV_READABLE_PIPE`、写 stdout 是 `UV_WRITABLE_PIPE`，父进程拿到相反能力。第一版按直觉反过来写，测试表现为"子进程输出永远读不到 EOF"——因为父进程拿到的是写端。
- **`uv_spawn` 失败时句柄已经在 loop 的 handle 队列里**：libuv 的 exec 失败路径（`#if 0` 掉的那段 `goto error`）直接返回错误码，`uv_process_t` 留在队列里，不 `uv_close` 就会让 `uv_loop_close()` 永远 `UV_EBUSY`（表现为"测试报 loop 有残留句柄"）。失败路径必须先 `AttachNode` 再 `AbortInit()`；未 spawn 的 `uv_process_t.queue` 是自环，`uv__process_close` 的 `queue_remove` 因此是安全的空操作（libuv `uv_spawn` 里那句 `uv__queue_init(&process->queue)`）。

### 示例与测试

- `examples/process_info.cc`：跑一条命令读它的 stdout，再拉起一个 `sleep 60` 的子进程 200ms 后 `Kill()`，打印 `exit 0` / `signal 15`。示例数 **26**。
- `tests/test_process.cc`（9 个用例）：退出码、stdout 读到 `UV_EOF`、`OnExit` 回调、`co_await Wait()`、`cwd` + 替换环境、`Kill()` 真杀掉（`sleep 30`）、不存在的程序是 `UV_ENOENT` 且 loop 能干净关闭、stdin 管道喂给 `cat`、`type() == kProcess` 且 `raw_handle()` 非空。合计 **279 个用例**。

## 3.13.0

主机事实 + 一个 sanitizer 开关。**无破坏性变化**（新增 `uvpp/os.h`）。

### 新增：`uvpp/os.h`

纯查询，无句柄、无 loop、任意线程：`Hostname`、`Homedir`、`Tmpdir`、`ExePath`、`Cwd`、`Chdir`、`GetEnv`/`SetEnv`/`UnsetEnv`/`Environment`、`GetUname`（`Uname{sysname, release, version, machine}`）、`AvailableParallelism`、`CpuInfo`（`Cpu{model, speed_mhz, times{user,nice,sys,idle,irq}}`）、`Uptime`、`LoadAvg`、`ResidentSetMemory`、`Pid`、`Ppid`。

三条语义：

- **字符串出参只在成功时写**：失败不会留下半填的值；libuv 的 `(buffer, size)` 家族统一走一个 `UV_ENOBUFS` 重试循环（起点 256 字节），长度按 NUL 终止符取，不信任平台间不一致的计数。
- **`GetEnv` 未设置返回 `UV_ENOENT`**，与"设成空串"区分开。
- **`AvailableParallelism()` 是容量决策的正确来源**：`uv_available_parallelism`（≥1.44）尊重 cgroup 配额与亲和性；`UVPP_LIBUV_MIN_VERSION` 仍是 1.41，所以老 libuv 回落到 `uv_cpu_info` 的逻辑核数。

### 新增：`UVPP_SANITIZE`

`-DUVPP_SANITIZE=address,undefined`（MSVC 只接受 `address`，其他取值直接 `FATAL_ERROR`）在创建任何 target 之前 `add_compile_options`/`add_link_options`，因此库、测试、示例、vendored libuv **全部插桩**——只插一半的构型恰好会漏掉它要抓的 bug。配 `-fno-omit-frame-pointer -g`。这一步把之前手工拼的 sanitizer 命令固化成一条。

### 示例与测试

- `examples/os_info.cc`：打印主机名、内核、pid、路径、可用核数、CPU 型号与 idle、uptime/loadavg/rss、环境变量数。示例数 **25**。
- `tests/test_os.cc`（9 个用例，含 `Chdir` 往返后必须复原进程目录、环境变量"未设置 vs 空值"、`AvailableParallelism <= CpuInfo().size()`、空指针一律 `UV_EINVAL`）。合计 **270 个用例**。
- 顺带修掉两处命名冲突：`uv_exepath`（不是 `uv_os_exepath`）；`Uname` 结构与同名函数不能共存于一个命名空间，函数定名 `GetUname`。

## 3.12.0

组播与接口枚举：补齐 UDP 的另一半，并给"该用哪块网卡"一个可编程答案。**无破坏性变化**（`Udp` 多三个方法；新增 `uvpp/interface.h`）。

### 新增：`uvpp/interface.h`

- `InterfaceAddress{name, internal, mac[6], address, netmask}`：每个**地址**一条，双栈接口出现两次（同名同 MAC，家族不同）。`family()`、`IsIpv6()`、`MacString()`（`"aa:bb:cc:dd:ee:ff"` 或 `"-"`）、`Contains(peer)`（地址 + 掩码做前缀匹配）。
- `InterfaceList`：`Refresh()` 重读 `uv_interface_addresses`（失败时保留旧快照，不被一次瞬时错误清空）、`FindFirst(family, include_internal)`（没有可路由地址时回落到环回，而不是返回 `nullptr`）、`FindByName(name, family)`、`FindFor(peer)`（非 internal 优先、同族、子网命中）、`NameFor(peer)` 直接产出组播/绑定要用的接口名。
- 快照语义：接口表变化没有回调，VPN 上下线、Wi-Fi 漫游后必须重新 `Refresh()`。这是一次显式读 OS 表，`uv_free_interface_addresses` 的内存不会逃出 `Refresh()`。

### 新增：`Udp` 组播

- `JoinMulticastGroup(group, interface_address = {})` / `LeaveMulticastGroup(...)`：`uv_udp_set_membership` 的两侧。`group` 走 `Endpoint`（端口被忽略，成员关系是按地址的），内部用 `uv_ip4_name`/`uv_ip6_name` 取裸地址，所以 `[ff02::1]:0` 这种写法不会把方括号传给内核。空接口地址 = 让内核挑（单网卡正确、多网卡不可靠）。
- `SetMulticastInterface(interface_address)`：出方向的 `IP_MULTICAST_IF`，与入组的接口是两件事。
- 约定写进头注释：**先 `Bind()` 再入组**（成员关系挂在绑定的 socket 上）；同机自收自发必须 `SetMulticastLoop(true)`。

### 示例与测试

- `examples/udp_multicast.cc`：打印本机接口表 + 在 `127.0.0.1` 上做一次本地域组播往返（`239.255.0.1`，不出主机，无需组播路由）。示例数 **24**。
- `tests/test_interface.cc`（9 个用例）：快照必有环回、掩码与地址同族、MAC 格式、`FindByName` 命中环回、`FindFor` 对环回走回退、空/非法地址没有接口、`FindFirst` 的回落、组播入组退组、非组播地址与未知网卡被拒、空 group 报 `UV_EINVAL`、`SetMulticastInterface` 接受地址与空串、同机组播真实往返。合计 **261 个用例**。
- 修掉 3.11.0 测试里一处对**临时 `optional`** 解引用（`*report.Status(...)` 传进断言辅助函数时临时量已销毁，ASan 报 `stack-use-after-scope`）：改为先取具名局部量。库本身无此问题，但这条坑写进了用例注释。

### 文档

- README 新增"组播与接口枚举"一节（三条实战约定：先 bind 再入组、loop/interface 是出方向、接口名会随改名失效）；能力表补 `InterfaceList` 行，`Udp` 行补组播方法。DESIGN 新增 §17.18。

## 3.11.0

跨平台 socket 选项工具。**无破坏性变化**（新增 `uvpp/socket_options.h`；`Tcp`/`Udp` 各多一个 `SetOptions()`）。

### 新增：`uvpp/socket_options.h`

- `SocketOptions`：全 `std::optional` 的声明式输入，只改赋过值的字段。覆盖 `reuse_address`、`exclusive_address_use`(Win)、`reuse_port`、`ipv6_only`、`no_delay`、`keep_alive` + `keep_alive_idle/interval/count`、`linger`、`send_buffer`/`recv_buffer`、`recv_low_water`/`send_low_water`、`broadcast`、`no_sig_pipe`(Apple)、`user_timeout_ms`(Linux/Android)、`type_of_service`（v4 走 `IP_TOS`、v6 走 `IPV6_TCLASS`，按 socket 的 family 自动选）、`fast_open`、`fast_open_connect`、`max_segment`、`not_sent_low_water`。
- `ApplySocketOptions(fd, options, report)`：fd 级批量应用。**平台表达不了的那一项记 `UV_ENOTSUP` 并继续应用其余项**，返回值为第一个非零状态；`SocketOptionsReport` 逐项记录 `{option, status}`，提供 `Status/unsupported/applied/unsupported_count/failed/Summary()`。
- `GetSocketOption(fd, option, int*)` 与 `GetLinger(fd, Linger*)`：读回校验。缓冲区读回的是内核放大后的值（Linux/Windows 都会翻倍），不是请求值。
- `Tcp::SetOptions()` / `Udp::SetOptions()`：句柄便利版。需要 socket 已存在（`Bind()`/`Connect()` 之后），否则返回 `UV_EBADF`——绑定期选项（`reuse_*`/`ipv6_only`）归 `Bind(ep, flags)`。
- 平台实现要点：keep-alive 三旋钮三套映射（Linux/Android 走 `TCP_KEEPIDLE/TCP_KEEPINTVL/TCP_KEEPCNT`；Apple 的 idle 叫 `TCP_KEEPALIVE`；Windows 10 1709+ 同名，更早只能 `WSAIoctl(SIO_KEEPALIVE_VALS)`，且该 ioctl 同时设置 idle 与 interval，所以只在两者都给时才用，否则逐项报 `UV_ENOTSUP`）。`SO_SNDLOWAT` 在 macOS 被拒、Windows 没有；`SO_RCVLOWAT` 只在 POSIX；`SO_NOSIGPIPE` 只在 Apple（Linux 上 libuv 本来就用 `MSG_NOSIGNAL`，因此标为"已是行为"而不是失败）。

### 测试与文档

- 新增 `tests/test_socket_options.cc`（11 个用例）：空批次是 no-op、写入与读回（no_delay/keep_alive/buffers）、内核放大的缓冲仍不小于请求值、linger 往返、keep-alive 三旋钮、`reuse_port` 的平台诚实行为、不支持项不中断批量、`Summary()` 指名被拒项、非法 fd、`SetOptions` 在 `Bind()` 前返回 `UV_EBADF`、UDP 广播与缓冲、TOS 的权限依赖。合计 **252 个用例**。
- README 新增"Socket 选项"一节；DESIGN 新增 §17.17（为什么不复用 libuv 的几个封装、批量语义、编译期能力表、绑定期 vs 任意时刻、监听 socket 的继承）。

## 3.10.0

多 loop：池化、内核分发与可观测性。**无破坏性变化**（新增 `uvpp/loop_pool.h` 与两个可选参数；`Tcp::Bind` 多了一个带 flags 的重载，旧签名保留）。

### 新增：`uvpp/loop_pool.h`

- `LoopPool`：N 个 `LoopThread` 的宿主。`Options{workers=0(=hardware_concurrency), name_prefix, loop, metrics_idle_time}`，`Create()` 只分配、`Start()` 才起线程；`Start()` 失败会把先起来的 worker 停掉，不留半活状态。
- 寻址：`size()` / `At(i)` / `Next()`（原子轮转，线程安全）/ `IndexOfCurrentThread()`（任务判断自己落在哪个 worker，`size()` 表示"不是本池 worker"）。
- 派发：`Post()`（落到 `Next()`）、`RunInLoop(i, ...)`、`RunInLoopSync(i, ...)`、`template MakeOn<T>(i, args...)`（在指定 worker 上建句柄）。
- 观测：`Metrics(bool* ok)` 返回每个 worker 的 `Loop::Metrics`，**在各自 worker 线程上读取**；`TotalMetrics()` 求和；`ForEach(fn)` 遍历。
- 生命周期：`Stop()`/`Join()` 幂等，析构即停止并 join；`IsRunning()` 的语义是"worker 已启动且未 Join"，不是"此刻都在 `uv_run()` 里"（后者是调度状态，启动后立刻查询必然时真时假）。
- 不做：工作窃取、连接迁移、最小负载路由。`uv_tcp_t` 属于创建它的 loop，迁移等于重造 socket；池只分配，不假装调度。

### 新增：`Loop::GetMetrics` 与 `Loop::Options::metrics_idle_time`

- `Loop::Metrics{loop_count, events, events_waiting, idle_time_ns}`，来自 `uv_metrics_info`（libuv 1.45+，更老的版本返回 `UV_ENOTSUP`）。
- `idle_time_ns` 需要 `Options::metrics_idle_time = true`（`uv_loop_configure(UV_METRICS_IDLE_TIME)`）：每次迭代多一次取时，所以默认关闭；没开时该字段恒为 0，不是"没空闲过"。
- 读法：`loop_count` 涨而 `events` 不涨 = 空转；`events_waiting` 涨而 `events` 停滞 = 单个回调把 loop 拖住；`idle_time_ns` 占比高 = 在等 I/O。跨线程读会与 libuv 的计数更新竞争，跑着的时候请在 loop 线程读。

### 新增：`Tcp::Bind(const Endpoint&, unsigned flags)`

- `UV_TCP_IPV6ONLY` / `UV_TCP_REUSEPORT`（libuv 1.49+，POSIX）。配合 `LoopPool` 就是"每 worker 一个监听、内核按 4 元组哈希分发、句柄不跨 loop"，无需用户态 accept 队列。
- 平台差异落在返回值里：Windows 没有 `SO_REUSEPORT`，libuv 直接拒绝该 flag；Linux 上"不带 flag 的 socket 想加入该组"的报错点可能在 `bind` 也可能在 `listen`（本机实测是 `listen`，`UV_EADDRINUSE`）。所以判断标准是"两者之一说不"，据此退回单 loop 接收。
- `uv_tcp_bind` 本身对 `IPV6ONLY` 的语义不变；旧的一参数 `Bind()` 行为完全不变。

### 测试与文档

- 新增 `tests/test_loop_pool.cc`（7 个用例）：线程归属与 `IndexOfCurrentThread`、`Next()` 轮转顺序、`Post` 在两个 worker 上均分、`Metrics` 的迭代数与空闲时间、未开 `metrics_idle_time` 时 idle 恒为 0、同端口两个 `REUSEPORT` 监听而第三个无 flag 的 socket 被拒、两个 worker 同端口各自 `Serve` 且 8 个客户端全部回显。合计 **241 个用例**。
- 新增 `examples/pool_server.cc`（第 23 个示例）：两个 worker 各绑同端口、内核分发、打印每个 worker 的 accepted/iterations/events/idle，然后优雅停。
- README 增加"多 loop 与 SO_REUSEPORT"一节；DESIGN 增加 §17.16（池化拓扑、为什么用内核分发、`uv_metrics_info` 的正确读法、`IsRunning()` 的语义陷阱）并更新 §18 表。

## 3.9.0

HTTP/1.1 与 WebSocket：报文边界与连接复用。**无破坏性变化**（新增 `uvpp/http.h`、`uvpp/websocket.h`，零依赖，默认 ON）。

### 新增：`uvpp/http.h`（`-DUVPP_HTTP=ON`，默认开）

- `http::Connection`：`Stream` 之上的一层，服务端与客户端共用同一个对象。`ReadRequest()` / `ReadResponse(body_expected)` / `WriteRequestHead` / `WriteResponseHead` / `ReadBodyChunk` / `ReadBody` / `WriteBody` / `EndBody` / `WriteRequest` / `WriteResponse`（整条消息的便捷版）/ `WriteContinue()`（100-continue 交给应用决定）。
- 报文头：`CRLF` 行、obs-fold 拒绝、字段名必须是 token、字段值不含 CR/LF/控制字符；`Limits{max_head_bytes=32KiB, max_headers=100, max_body_bytes=64MiB, max_chunk_bytes=8MiB}` 三个维度各自成限。
- 报文体：按 RFC 9112 §6.3 的优先级判定——`Transfer-Encoding: chunked` 优先于 `Content-Length`（后者被忽略）、请求无分帧头即无体、响应无分帧头即 close-delimited。chunk 扩展跳过、trailer 吃掉、长度截断 = `UV_EPROTO`。
- 写侧：响应头"允许有体"但既无 `Content-Length` 也无 `Transfer-Encoding` 时自动补 `Transfer-Encoding: chunked`（HTTP/1.1）或退化为 close-delimited + `Connection: close`（HTTP/1.0）；整条消息的便捷写自动补 `Content-Length`；多写 `UV_EINVAL`、少写 `UV_EPROTO`；头注入（值里有 CR/LF）`UV_EINVAL`。
- 复用：`keep_alive()` 由"版本 + `Connection` 字段 + 本侧是否 close-delimited + 是否发生过排空"合成；`ReadRequest`/`ReadResponse` 在体没读完时先排空（上限 64 KiB）并**粘性作废**该连接。
- 交接：`TakeBuffered()` 把已读过报文头的字节交给下一个协议（WebSocket 用）。
- `Headers` 保留顺序与重复字段，查找大小写不敏感；`Trim` / `IEquals` / `ContainsToken` / `MethodText` / `MethodFromString` / `StatusText` 一并导出。

### 新增：`uvpp/websocket.h`（`-DUVPP_HTTP=ON`）

- `ws::Connection`：帧编解码 + 分片重组 + 掩码方向 + 控制帧 + 关闭握手。`ReadMessage()` 只返回数据消息与 `Close`（ping 自动 pong、pong 吸收），`WriteMessage(opcode, payload)` / `Ping` / `Pong` / `WriteClose(code, reason)`，`closed()` / `close_code()` / `close_reason()`。
- 握手：`ws::Accept(http::Connection&, const http::Request&, Options)`（校验 `GET` / `Upgrade` / `Connection` / 版本 13 / key 是 16 字节 base64，失败写 400 并返回 `UV_EPROTO`，成功写 101 并交接已读字节）与 `ws::Dial(stream, HandshakeOptions{host,target,headers,subprotocol}, Options)`（随机 key、校验 `Sec-WebSocket-Accept`）。`AcceptKey()` / `ValidateClientKey()` 导出。
- 帧校验：RSV 置位、未知 opcode、非最小编码（126<126、127≤0xFFFF、最高位 1）、掩码方向错误、控制帧分片或 >125 字节一律 `UV_EPROTO`，并回一个**只带状态码**的 close（1002/1007/1009），不把实现字符串冻进线格式。
- 文本消息做严格 UTF-8 校验（分片在重组后校验），失败 1007；超 `max_message_bytes` 在读载荷前就以 `UV_EMSGSIZE` + 1009 拒绝。
- 自带 SHA-1 与 base64（约 70 行），所以 WebSocket 不引入 crypto 依赖；`Options{max_message_bytes=8MiB, auto_pong=true, validate_utf8=true}`。

### 模块与构建

- `-DUVPP_HTTP=ON`（默认）控制两个模块，`UVPP_HAS_HTTP` 为 `PUBLIC` 定义，关掉时两个头文件与测试/示例一起退出构建。
- `http::Connection::Create` 对 `Limits` 的下限校验放在 64 字节（能装下一行起始行），不是策略。
- 修复安装包缺陷：静态构型下 `ZLIB::ZLIB` 会随 interface 导出，但 `uvpp-config.cmake` 没有 `find_dependency(ZLIB)`，导致"带 zlib 的静态 uvpp"无法被 `find_package` 消费（configure 阶段报 `ZLIB::ZLIB` 目标缺失）。现在按构型生成：静态加 `find_dependency(ZLIB)`，共享保持私有、不向消费者索取 zlib 开发文件。

### 测试与示例

- 新增 `tests/test_http.cc`（22 个用例）与 `tests/test_websocket.cc`（18 个用例），总计 **234 个用例**：头解析与复用判定、预算与字段数上限、四种畸形头、定长体、chunked 重组与扩展/trailer、chunked 压过 `Content-Length`、close-delimited 读到 EOF、响应头序列化、流式自动 chunked、1.0 退化为 close、`Content-Length` 多写/少写、自动补长度、头注入、未读体排空后作废、`TakeBuffered` 交接、204 无体后连接仍可复用、HEAD 响应不读体、真 socket 一次连接两个请求；RFC 样例 Accept 键、key 校验、101/400 两条握手路径、掩码帧解出、分片与控制帧交织、ping 自动 pong、未掩码帧回 1002、分片控制帧、非法 UTF-8 回 1007、超长回 1009、关闭回显、非法关闭码、客户端掩码帧被服务端按字节解出、关闭后写 `UV_EPIPE`、内存线完整握手、错误 Accept 键、真 socket 握手与 4 KiB 回显。
- 新示例 `examples/http_server.cc`（三个路由 + 流式 chunked + 一条连接四次往返）与 `examples/websocket_echo.cc`（握手、文本/4 KiB 二进制回显、ping 留在层内、关闭握手），示例总数 22。

## 3.8.0

前向纠错：块码 + 擦除解码 + 自适应参数。**无破坏性变化**（新增 `uvpp/fec.h`，零依赖，默认 ON）。

### 新增：`uvpp/fec.h`（`-DUVPP_FEC=ON`，默认开）

- `fec::Sender`：字节流进、数据报出。`Add(payload)` 追加字节并返回"现在该发的符号"（块填满时一次给出 `k + r` 个），`Flush()` 提前收尾半块（尾部补零，`payload_length` 保证补的零不进字节流），`SetConfig()` 从下一块生效，`stats()` 给账目。
- `fec::Receiver`：数据报进、**连续**字节出。`Put(symbol)` 每次返回"流的下一段"（可能为空），`SkipTo(block)` 是应用自己的抖动预算（库不发明超时），`Expect(block)` 钉住流的起点（乱序链路上必须显式声明），`next_block()` / `stats()`。
- 码字：`fec::Scheme::{kXor, kReedSolomon}`。RS 用系统 Cauchy 构造（`C[i][j] = 1/(x_i ^ y_j)`，任意 `k` 行非奇异），**擦除解码**——每个符号带 `(block, index)`，所以缺哪个下标是已知量，解码退化成求逆 `k × k` 矩阵，不需要 Berlekamp-Massey / Forney。`kXor` 是 `r = 1` 的退化特例，一个 XOR 救一个丢包。
- 线格式：16 字节自描述头（magic/version/scheme/k/r/index/block/symbol_size/payload_length），每个符号自带 k/r/scheme/symbol_size，所以参数中途可改、接收端自动跟随；非法符号 `UV_EPROTO`，超大 `UV_EMSGSIZE`。
- 内存有界：`max_buffered_blocks` 同时约束"未解出的块"和"解出但前面有洞的块"，超限时放弃最老的洞并在下一个 `Output` 里报 `lost_blocks` / `lost_symbols`。
- 自适应：`LossEstimator`（按块计数的 EWMA）、`BlockLossProbability(k, r, p)`（二项尾，导出供测试）、`Policy`（目标残损率 / 迟滞 / 开销上限）、`Recommend` / `RecommendedConfig`（对 `(k, r)` 穷举，取满足目标的最小开销；当前参数带迟滞折扣参与竞争，不抖）。**纯函数，闭环由应用驱动**——库看不见网络，也不猜。

### 测试与示例

- 新增 `tests/test_fec.cc`（19 个用例，总计 **194 个用例**）：配置与符号校验、`k=4,r=2` 的全部 21 种单/双擦除、XOR 只救一个、`k=2/10/32/64` 的实块、任意分片切分、半块 `Flush` 的尾部、重复符号、丢块即报洞、内存上限跳洞、参数中途变更、`Expect` 钉住起点、发送/接收账目、二项尾概率、策略随丢包单调、迟滞不抖、开销预算、EWMA 估计（含整块全丢与非法计数）。
- 新示例 `examples/fec_lossy_link.cc`：四条相位（0% / 3% / 20% / 回到 0%）的丢包+重复+乱序链路，`r` 跟着实测丢包率调整，逐段校验字节内容；顺带演示"洞要由应用按 `SkipTo` 放弃"。

## 3.7.0

过滤器层：可插拔的变换链。**无破坏性变化**（新增 `uvpp/filter.h`，两个可选模块默认 OFF）。

### 新增：`uvpp/filter.h`

- **两层基类**：`filter::StreamFilter : Stream`（字节级，`Encode`/`Decode`/`Finish`，其余 `Stream` 接口全转发）与 `filter::MessageFilter : Codec`（消息级，`Encode`/`Decode`/`max_wire_size`）。分开是硬要求：AEAD 的 nonce 只有消息级能对齐，记录分帧/混淆只有字节级能做。
- **压缩**：`filter::Compressor{kNone,kDeflate,kGzip,kZlib}` + `MakeCompressor(codec, impl, level=6, max_expansion=64MiB, &error)`。逐消息压缩（`Z_FINISH` 一次收尾），因此没有 flush 策略、没有队头延迟，`max_expansion` 在 inflate 里边解边查（压缩炸弹被拒为 `UV_EPROTO`，不是先分配再判断）。
- **AEAD**：`filter::Cipher{kNone,kAes256Gcm,kChaCha20Poly1305}` + `AeadOptions{key[32], nonce_prefix[4], aad}` + `MakeCipher(codec, impl, options, &error)`。线格式 `ciphertext || tag(16)`，nonce 不上线路（`nonce_prefix(4) || 序号(8)` 双方各自计数）；解封失败即中毒，之后每次调用立即 `UV_EPROTO`，不会挂到超时。
- **base64**：`MakeBase64(codec, &error)`。故意不是 `Stack` 的字段——它编码的是载荷，帧头仍是二进制；要端到端文本必须配文本分帧（`MakeBase64(LineCodec::Create(stream))`）。
- **序列化挂载点**：`EncodeFilterFns{encode, decode}` + `MakeEncodeFilter(codec, fns, &error)`。protobuf / JSON / TLV 都以一对 `std::function<Result<std::string>(std::string_view)>` 接进来，库不背序列化依赖。
- **字节级**：`filter::Counts{bytes_in,bytes_out,reads,writes}` + `MakeByteCounter(stream, counts, &error)`。
- **一条链的配置**：`filter::Stack{compressor, compress_level, max_expansion, cipher, aead}` + `Build(codec, stack, &error)`；空栈原样返回。
- 装饰器顺序 = 线序的相反，`Build` 固定产出 `Compressor(Cipher(frame))`（先压缩、后加密），**没有** `order` 字段：压缩密文零收益，加密"压缩过的明文"是 CRIME/BREACH 的攻击面。

### 模块与构建

- `-DUVPP_FILTER_ZLIB=ON`（zlib）、`-DUVPP_FILTER_CRYPTO=ON`（OpenSSL Crypto），均默认 OFF；`UVPP_HAS_ZLIB` / `UVPP_HAS_CRYPTO` 为 `PUBLIC` 定义。未编译进来时工厂返回 `UV_ENOTSUP`（单文件内 `#if` 实现 / `#else` 桩，永远参与链接），业务代码可用宏在编译期选配置。

### 测试与示例

- 新增 `tests/test_filter.cc`（14 个用例，总计 **175 个用例**）：字节计数、base64 往返与坏输入、protobuf 式 varint 序列化挂载、deflate 跨消息往返与解压上限、AEAD 往返与篡改检测、中毒后不再挂起、全链只压缩明文（2018 明文 → 90 线上字节）、空栈原样返回、全链在内存线与真 TCP 上的回显。
- 新示例 `examples/filter_pipeline.cc`：同一条链先在内存线（`MockStream`）上跑，再在真 TCP 上跑；模块全关时自动退化成空栈并照常跑通。
- 顺手修掉既有用例的一处竞态：`tests/test_coro.cc` 的 `cancel_stops_a_parked_coroutine_and_runs_its_defer` 原来先等 defer 再读 join 结果（defer 在帧析构时执行、早于 join 完成），改为等取消码再验 defer。

## 3.6.0

消息层：`Codec`（分帧）与 `MockStream`（不碰内核的传输）。**无破坏性变化**（只新增）。

### 新增：`uvpp/codec.h`

- `LengthPrefixedCodec`：`FramePrefix::{kU8,kU16,kU32,kVarint,kNone}` + `big_endian` + `max_message`（默认 u32 大端、16 MiB）。`ReadMessage()` / `WriteMessage(std::string)` / `WriteMessageV(span<const BufferSlice>)` 均为协程，超长报文在读前缀时就返回 `UV_EMSGSIZE`。
- `LineCodec`：`LineCodecOptions{delimiter, max_message, keep_delimiter}`，用 `ReadUntil` 分帧，可按需剥除分隔符。
- `codec::AppendVarint` / `VarintSize` / `DecodeVarint`：LEB128，> 10 字节或截断返回 `UV_EINVAL`。
- 抽象基类 `Codec{stream(), max_message_size(), ReadMessage, WriteMessage, WriteMessageV}`：自定义协议实现这几个就能被上层代码接受。
- 一条消息要么完整、要么是错误码（内部走 `ReadExactly`）；写是一条原子消息（header + payload 合并成一次 `WriteV`）。
- `Codec`/`MockStream` 都建在纯 `Stream` 之上，所以明文 TCP、命名管道、`TlsStream` 上用法完全一致。

### 新增：`uvpp/mock_stream.h`

- `MockStream : Stream`，`Create(Loop* = nullptr)`（`nullptr` = 全同步，便于纯逻辑测试）与 `CreatePair(Loop*)` → `Pair{client, server}` 双向内存线。
- 测试旋钮：`Feed()`、`written()` / `TakeWritten()` / `ClearWritten()`、`ReadableSize()`、`SetReadChunk()`（强制部分读）、`FailNextRead()` / `FailNextWrite()`（一次性错误，即使有缓冲也会触发——真实读可以带着在飞数据失败）、`SetWriteChunk()`。
- 语义与真流一致：`Shutdown()` 是"对端读到 `UV_EOF`"，`Close()` 让挂起的读以 `UV_EOF` 返回，写后关闭返回 `UV_EBADF`，半关闭后写返回 `UV_EPIPE`。

### 测试与示例

- 新增 `tests/test_codec.cc`（13 个用例，总计 **162 个用例**）：`MockStream` 的分块投递/双向线/半关闭即 EOF/一次性错误注入/关闭打断挂起读、varint 往返与截断拒绝、长度前缀的三种前缀与两种字节序、超长报文被拒、无前缀读到对端关闭、行分帧剥分隔符与长度上限、codec 在真 TCP 上跨分片重组、codec 可以坐在任意 `Stream` 上。
- 新示例 `examples/codec_framing.cc`：varint 长度前缀协议在内存线和真 TCP 上各跑一遍（同一份 handler、同一个 codec）。

## 3.5.0

TLS：`Stream` 的装饰器，不是第二个传输。**无破坏性变化**（新增一个可选模块，默认不编译）。

### 新增：`uvpp/tls.h`（`-DUVPP_TLS=ON`，需要 OpenSSL ≥ 3.0）

- `TlsContext::Create(TlsOptions, int* error)`：一个 `shared_ptr` 服务所有连接（`SSL_CTX` 每连接新建会重解析系统信任库）。`UseCertificatePem(cert, key)` / `AddTrustedCertificatePem(ca)` / `UseDefaultTrustStore()` / `SetAlpnProtocols()` 全部返回 `int`，证书解析失败是错误码而不是日志。
- `TlsOptions{role, verify_peer, server_name, alpn_protocols, require_client_certificate}`：`server_name` 同时用于 SNI 与证书主机名校验；`verify_peer` 默认 `true`。
- `TlsStream::Create(inner, context, int* error)`：内层是**任意** `Stream`（TCP、命名管道、甚至另一个 `TlsStream`）。`Handshake(token)` 是协程，等对端时让出 loop；`AlpnProtocol()` / `handshake_done()` / `inner()`。实现 `Stream` 全部接口，所以 `ReadExactly` / `ReadUntil` / `WriteV` / `WriteShared` / 水位 / `Serve` 原样可用。
- 实现走 memory BIO，**不注册 `uv_poll`**：就绪源就是内层的 `Read()`，因此与 fd 无关（理由与完整取舍见 `docs/DESIGN.md` §17.10）。
- 错误映射：`SSL_ERROR_ZERO_RETURN → UV_EOF`、`SSL_ERROR_SSL → UV_EPROTO`、`SSL_ERROR_SYSCALL → UV_ECONNRESET`；握手前后的 `Read/Write` 返回 `UV_EPROTO`，不会放行明文。

### 构建

- `UVPP_TLS`（默认 `OFF`）：开启后 `find_package(OpenSSL 3.0 COMPONENTS SSL Crypto)`；公开头不包含任何 OpenSSL 头（pimpl），静态库通过 `$<LINK_ONLY:...>` 传递链接需求，`uvpp-config.cmake` 自动 `find_dependency(OpenSSL)`。
- `UVPP_HAS_TLS` 编译宏，与 `UVPP_HAS_FS`/`UVPP_HAS_DNS` 一致。

### 测试与示例

- 新增 `tests/test_tls.cc`（8 个用例，总计 **149 个用例**）：握手 + 回显、ALPN 按服务端偏好协商、受信证书 + 主机名通过、不受信证书被拒、主机名不匹配被拒、1 MiB 双向传输（`WriteV` 四段 + `ReadExactly`）、`WriteShared` 走池化缓冲且越界 slice 被拒、`Deadline` 打断挂起的握手（返回 `UV_ECANCELED`）。
- 新示例 `examples/tls_echo.cc`：内嵌自签证书，演示"同一个 `EchoLines` 跑在 `TlsStream` 上"、ALPN 协商、不受信证书被拒、以及把该证书当作信任根后通过主机名校验。

## 3.4.0

拨号：DNS 缓存 + Happy Eyeballs v2 竞速。**无破坏性变化**（只新增）。

### 新增：`uvpp/dns.h`

- `DnsCache`：`(host, service, family)` → 地址表的 TTL 表。`Lookup` / `Store` / `StoreNegative` / `Invalidate(host)` / `Clear` / `Trim` / `Snapshot`（hit/miss/negative_hit/expired/evicted/stores）/ `SetOptions`；正向默认 TTL 60s，负向 5s，容量上限 256，"先淘汰最早过期的"。`Default()` 是进程级共享实例。只存值、不持有 `Resolver`，因此可以跨 loop 共享、比 loop 活得久。
- `IsNameError(code)`：`UV_EAI_NONAME/NODATA/FAIL` 这一族才是"这个名字不存在"，值得记负缓存；`UV_EAI_AGAIN` 这类瞬时错误不缓存。
- `ResolveWithCache(resolver, cache, host, options, token)`：命中直接返回（`from_cache=true`），未命中一次 `Resolve` 后写回；名称错误写负缓存。协程内使用。

### 新增：`uvpp/dialer.h`

- `ConnectAny(candidates, options, token)`：RFC 8305 形状的竞速——第 i 个候选延后 `i * DialOptions::happy_eyeballs_delay` 出发，第一个成功者胜出并取消其余；落败的 attempt 当场关掉自己的 socket；全部失败返回最后一个完成者的错误（`UV_ECANCELED` 不参与聚合）。
- `Dialer`：`Dial(host, port, token)` 是 Go `net.Dialer` 的形状——数值地址短路（不碰解析器、不碰缓存）、域名走 `DnsCache`、按族交错排序后进竞速；`DialEndpoint()` 直连已解析地址；`options()` / `SetOptions()` / `cache()` / `SetCache()`。一个 Dialer 可重复 dial，每个 loop 只建一个 `Resolver`。
- `DialOptions`：`connect_timeout`（每 attempt 一份预算，默认 10s）、`happy_eyeballs_delay`（默认 250ms，0 = 全部立即出发）、`ipv4` / `ipv6` 开关、`bypass_cache`。
- `DialResult{stream, remote, from_cache, attempts}`。
- `EndpointsFromAddresses(addresses, default_port, wanted_family)`：解析结果 → 端点列表，补端口、按族过滤。

### 新增的能力（为了让上面两件事成立，本身也通用）

- `Deadline(loop, timeout, parent_token)`：子取消，`context.WithTimeout(parent)` 的形状。父取消时子跟着取消，定时到点子自己取消。
- `ConnectTo(tcp, endpoint, token)`：显式 token 重载，用于"一次操作要同时服从两份取消"。
- `Lookup(resolver, host, ResolveOptions)`：带 family 过滤 / `numeric_host` / 超时的解析；`ResolveAwaiter` 因此持有完整 `ResolveOptions`。

### 测试与示例

- 新增 `tests/test_dialer.cc`（8 个用例 / 19 组，总计 **141 个用例**）：缓存命中/过期/淘汰/负缓存与失效、`EndpointsFromAddresses` 的端口填充与族过滤、数值地址短路（`attempts==1` 且缓存 miss 不增长）、域名→缓存复用（第二次 `from_cache=true`）、全候选失败的错误聚合、竞速用活的候选胜出（`attempts==2` 且远早于超时）、预取消 token 的快速失败。
- 新示例 `examples/dialer_happy_eyeballs.cc`：IPv4-only 监听 + `localhost` 双栈解析，打印真正胜出的地址与第二次 dial 的缓存命中。

## 3.3.0

服务外壳：把"自己写 accept 循环 + 自己记账 + 关停时通知谁"收成一个函数和一个报告。**无破坏性变化**。

### 新增：`uvpp/service.h`

- `Serve(listener, sessions, handler, token)`：accept → 登记 → 派发三合一。handler 返回即 `Remove` + `Close`；`sessions.Add` 失败（已经开始停止）时新连接直接关闭、不派发；accept 的任何失败都结束循环（`UV_EOF` = 监听器被关，其余是错误，重试只会空转）。
- `SessionSet`：连接登记表（`Add` / `Remove` / `size` / `empty` / `StopAccepting` / `stopping` / `ShutdownAll` / `CloseAll` / `WaitEmpty(token)` / `Snapshot` / `WaitAllClosed`）。条目在 handler 返回时才移除，因此"集合为空"= **所有 handler 都返回了**，而不是"所有 fd 都关了"。
- `GracefulStop(listener, sessions, grace, token) -> Result<StopReport>`：`http.Server.Shutdown` 的形状——`StopAccepting` → 关监听器 → `ShutdownAll`（每条连接半关闭，对端看到**正常 EOF**，不是 `ECONNRESET`）→ `Deadline` + `WaitEmpty` 等 handler 收尾 → 超时 `CloseAll` 并 `co_await` fd 真正回收 → 返回 `StopReport{sessions, forced, graceful()}`。
- `ShutdownAll` 用 `Spawn` 广播而不是串行 `co_await`：否则关停耗时等于 N 个连接的 RTT 之和。
- `WaitEmpty` 的等待者用**成员函数内的局部类**实现：既拿到 `waiters_` 的访问权，又不用把它公开；取消钩子只把槽位标记成 `UV_ECANCELED` 并唤醒，不在钩子里恢复协程。

### 语义说明（写进文档，避免误读）

- 强制关停之后，一个"只挂起、不读 socket"的 handler 仍占着自己的槽位直到它返回：C++ 没有安全手段销毁挂起的协程帧，假装清空会让 `WaitEmpty` 撒谎。真正的收尾由 `~Loop` 保证（按树序销毁残余帧）。
- `StopReport::forced` 就是给这种情形的信号，而不是把问题藏起来。

### 测试与示例

- 新增 `tests/test_service.cc`（5 个用例 / 18 组，总计 **133 个用例**）：会话登记的挂起与唤醒、取消返回 `UV_ECANCELED`、停止后 `Add` 被拒、`Serve` 派发并在 handler 返回后自动释放、优雅关停让 3 个客户端都看到 EOF、宽限期到点强制关停并报告 `forced=1`。
- 新示例 `examples/service_shutdown.cc`。

## 3.2.0

写路径。核心是"一个协议帧一次写"和"对端读得慢时队列有上界"。**一处破坏性变化**：`Stream::Write` 从纯虚变成非虚（见下）。

### 破坏性变化

| 变化 | 迁移 |
| --- | --- |
| `Stream::Write` 不再是纯虚函数（改为单段 → `WriteV` 的封装）；子类必须实现 `WriteV` | 自己写的 `Stream` 子类：把 `Write` 改名为 `WriteV`（`std::span<const std::string_view>`），`Write` 会继承基类实现 |
| `find_package(uvpp 3.1)` → `3.2` | 更新版本约束 |

### 新增：`ByteBuffer` / `ByteBufferPool`（`uvpp/buffer.h`）

- `ByteBuffer`：连续字节容器。`Reserve`（精确扩容）/ `Resize`（增长部分零填充）/ `Append(string_view)`（1.5x 增长）/ `Consume(n)`（前移剩余）/ `Clear` / `Data` / `Size` / `Capacity` / `Empty` / `View()` / `Bytes()` / `MutableBytes()`。
- `ByteBufferPool`：5 档 size class（1/4/16/64/256 KiB），每档默认上限 32 个；`Acquire(min_bytes)` 返回 `shared_ptr<ByteBuffer>`，deleter 持 `weak_ptr`（池先死则直接 delete，`buffer` 可以比池活得久）；`Stats{acquired, reused, released, dropped}` / `Snapshot()` / `Trim()`；`Default()` 是进程级共享池。超过 256 KiB 不池化，按精确容量分配。
- 注意与既有的 `uvpp::Buffer`（`fs.h` 里的 POD `{char* data; size_t size;}`）区分：新类型叫 `ByteBuffer`，不是改名。

### 新增：写路径

- `Stream::WriteV(std::span<const std::string_view>, token)`：N 段合并进一个池化 buffer，**只发一次** `uv_write`（语义是向量写，实现是合并：请求只持有一个所有权，取消/关停路径只有一个所有权要管）。
- `Stream::WriteShared(std::shared_ptr<const ByteBuffer>, slice, token)`：零拷贝借用，请求持 `owner`；`slice` 必须落在 `owner` 内，否则 `UV_EINVAL`。
- `Stream::WriteQueueSize()`：`uv_stream_get_write_queue_size`。
- `Stream::SetWriteHighWatermark(n)` / `WriteHighWatermark()`：默认 1 MiB，`0` 关闭。写前查队列，超水位先 `Drain(n/4)`（降到 1/4 才恢复，避免每次写都刚好越过水位再停）。
- `Stream::Drain(low, token)`：等待队列降到 `low` 以内。事件驱动（写完成回调唤醒等待者），不是轮询；已在阈值内立即返回；等待中被取消或**流被关停**都返回 `UV_ECANCELED`——`uv_close` 会丢弃队列、队列大小同样归零，那不能算"发完了"。
- `Tcp` / `Pipe` 增加同名的低层版本：`WriteV` / `WriteShared` / `SetWritePool`（回调式，不经过协程）。
- 新示例 `examples/stream_backpressure.cc`：4 个并发生产者 × 1 MiB → 一个慢读者，观测到的队列峰值压在水位以下。

### 修复

- **协程帧拆除顺序（此前版本就有的真 UAF）**：`~Loop` 的 `DestroyCoroutines()` 按 `refs == 1` 销毁帧，而"被父帧 `co_await` 的嵌套子帧"也满足这个条件，于是子帧先被销毁、父帧的 `Task` 析构再减一次已释放的引用计数（ASan: `heap-use-after-free` in `FrameOpsFor::Release`），且被销毁的帧还留在注册表里留下悬垂 key。现在注册表为每个帧额外记录 `continuation`（谁在 await 它），拆除时反复挑"没有活着的父帧"的那个销毁——树从根往叶子剥，每一步都先 `UnregisterFrame`。
- `Drain` 在"流正在关闭"时不再误报成功（见上）。

### 测试

- 新增 `tests/test_buffer.cc`（4 个用例）与 `tests/test_stream.cc` 的 6 个写路径用例，共 **128 个用例 / 17 组**。新增用例里有 3 个是"队列真的堆起来了"的确定性场景：用 fire-and-forget 提交 32 MiB 到不读的对端（loopback 会吞掉 256 KiB 这类小量，用大 backlog 才不会被内核缓冲掩盖）。

## 3.1.0

传输抽象与分帧。纯新增，无破坏性变化（`3.0.0` 的 `Tcp` / `Pipe` / awaiter 全部保持原样）。

### 新增：`Stream` / `Listener`（`uvpp/stream.h`）

- `Stream`：`Read(token)`（一块，`UV_EOF` 表示对端结束）、`Write(data, token)`（整块写完或报错）、`Shutdown(token)`（半关闭）、`WaitClosed(token)`（让出 loop 等 `uv_close` 回调，不冻结 loop）、`Close()`、`loop()`、`IsOpen()`、`LocalName()`/`PeerName()`。
- `Listener`：`Accept(token)` 返回 `Result<std::shared_ptr<Stream>>`，关闭后以 `UV_EOF` 结束 accept 循环。
- 适配器：`TcpStream` / `TcpListener`（`TcpListener::Listen(Endpoint, backlog)` 一步 bind+listen）、`PipeStream` / `PipeListener`。`PipeListener` 的队列是一个 `Channel`（容量 = backlog，满了直接关新连接），关闭监听器即关闭 channel，挂起的 `Accept()` 以 `UV_EOF` 收尾。
- 分帧助手（写在 `Stream` 上，只实现一次）：`ReadExactly(n)`、`ReadUntil(delim, limit)`；多读的字节留在流里，`limit` 超限返回 `UV_EMSGSIZE`，EOF 前的半条消息作为成功返回。
- `WriteTo(handle, data, token)` / `ReadFrom(handle, token)` 增加显式 token 重载（此前只能靠帧注入）。
- 新示例 `examples/stream_echo.cc`：同一份协议代码跑 TCP 与 Unix domain socket 两条路径。
- 新用例 `tests/test_stream.cc`：`MemoryStream`（无内核）验证分帧；TCP 与管道各一条 echo 用例（含关闭监听器后 accept 以 `UV_EOF` 退出）。

## 3.0.0

协程层从"能跑"变成"能用"。所有变化都在 `include/uvpp/` 的公共头里，**回调层 API 有 5 处破坏性修正**（见下），其余为纯新增。已实测：Linux x86_64 / GCC 11.4 全量 114 个用例通过，ASan + UBSan + LeakSan 无报告。

### 破坏性变化

| 变化 | 迁移 |
| --- | --- |
| `Loop::Create(Options = {})` 拆成 `Create(int* error = nullptr)` + `Create(Options, int* error = nullptr)` | 调用点不变；显式传 `Options` 的写法不变 |
| `LoopThread(std::string = {}, Loop::Options = {})` 拆成 `LoopThread(std::string)` + `LoopThread(std::string, Loop::Options)` | 调用点不变 |
| `Tcp::Listen(int backlog, AcceptCallback)` 与新增的队列模式 `Listen(int backlog)` 并存；`Listen()` 不再必须给回调 | 需要 `co_await Accept()` 时改用 `Listen(backlog)` |
| 项目版本号 `3.0.0`，`find_package(uvpp 3.0)` | 依赖方更新 `find_package` 的版本约束 |
| `CMakeLists.txt` 的 C++ 标准固定为 C++23（协程必需） | 不需要 `std::expected`，GCC 11 可用 |

### 新增：错误处理

- `uvpp::Result<T>` / `Result<void>` —— 与 `std::expected` 同形的错误值类型，仅用 `std::optional` 实现（GCC 11 的 libstdc++ 没有 `<expected>`）。
- `uvpp::Error(int)`、`uvpp::IsError(r, code)`。
- 宏 `UVPP_TRY(name, expr)` / `UVPP_TRY_VOID(expr)` —— 失败时 `co_return Error(...)`，只能用在返回 `Task<Result<...>>` 的协程里。

### 新增：取消

- `CancelToken` / `CancelSource` —— 与 Go `context.WithCancel` 同语义，可跨线程 `Cancel()`（在 loop 线程上执行 hook）。
- `Deadline(Loop*, milliseconds)` —— `Token()` / `expired()`，超时的 `co_await` 返回 `UV_ECANCELED`。
- 所有可中断 awaiter（`Read/Write/Accept/Connect/Lookup/SleepFor/Channel::Send/Recv/WaitGroup::Wait/Event::Wait/Mutex::Lock`）都接受可选 `CancelToken`；不传时使用**协程自己的** token，因此 `JoinHandle::Cancel()` 无需传参即可生效。

### 新增：join 与结构化并发

- `JoinHandle` —— 类型擦除的协程句柄，`valid/done/cancelled/Cancel/Token/SetOnDone/co_await`。
- `Spawn(Loop*, Task<T>) -> JoinHandle`、`TaskGroup`、`WhenAll(vector<JoinHandle>)`、`WhenAny(vector<JoinHandle>)`。
- `JoinHandle` 可放进容器（`TaskGroup`/`WhenAll`/`WhenAny` 都依赖它），不需要模板参数。

### 新增：Go 风格同步原语（`uvpp/go.h`）

- `Channel<T>`：有缓冲 / 无缓冲、`Send/Recv/TrySend/TryRecv/Close`、`Close` 后缓冲读空再返回 `UV_EOF`、`Send` 返回 `UV_EPIPE`、`ParkedSenders/ParkedReceivers` 诊断。
- `Send(v, token)` / `Recv(token)`：一次收发可以被单独的 `CancelToken`（`Deadline`）限时；**被取消的 `Send` 返回 `UV_ECANCELED`，不会假装成功**，被取消的等待也从 channel 的队列里撤销，之后的收发照常工作。
- `WaitGroup`：`Add/Done/Count/Wait` + `operator co_await`。
- `Event`：`Set/Reset/IsSet/Wait` + `operator co_await`，`Set()` 等价 Go 的 `close(done)`（幂等广播）。
- `Mutex`：FIFO 公平，`Unlock()` 直接移交所有权，`TryLock` 不阻塞。

### 新增：向 Go 语义收口的最后一批原语

- `ErrGroup`（`task.h`）：Go 的 `errgroup.Group`。`Go(fn)` 里的 `fn` 可以是无参的，也可以接一个 `CancelToken`（推荐后者：成员不会忘记观察取消）。第一个失败决定组错误并取消其余成员；**组自己发出的取消（兄弟失败连带、或外部 `g.Cancel()`）不算失败**，`co_await group` 返回首个真实错误。组只等全部成员收尾后才返回，成员帧不由组内联销毁。
- `CancelSource::Derived(parent, loop)`：`context.WithCancel(parent)`。子在父上注册一个 hook，父取消即子取消，子取消不影响父，可多级；hook 对子持弱引用，`~CancelState` 主动摘链，父/子不会成环。缺省 loop 取父的 loop（否则 `Cancel()` 不会跑 hook）。
- `AsyncOnce`（`go.h`）：`sync.Once` 的协程版。并发调用者拿同一结论；真实失败粘住不重试，**被取消的初始化不记账**，下一个调用者可重试；状态与 `AsyncOnce` 对象共享，初始化还在飞时对象可以先走。
- `Semaphore`（`go.h`）：计数信号量，FIFO，`Acquire/token/TryAcquire/Release/count/waiters`；许可不是"所有权"，`Release()` 不必由持有者调用。
- `Ticker`（`go.h`，内部 `uv_timer`）：`time.Ticker`，容量 1 的 channel 语义——读得慢就把 tick 合并掉（`dropped()` 计数），`Stop()` 后缓冲先读完再 `UV_EOF`。

### 修复：loop 拆除时按 owner 计数自底向上销毁协程帧

`DestroyCoroutines()` 现在按帧的 owner 计数（`refs == 1` 即只有帧自己）分批销毁、循环到不动点为止，剩下的再兜底销毁。之前是"注册表里拿到谁就 `destroy()` 谁"：嵌套协程（父帧的 `Task` 持着子帧）里，先销毁子帧会让父帧析构时对已释放的 `refs` 做减法（ASan：`heap-use-after-free ... FrameOpsFor::Release`），先销毁父帧又会留下没人销毁的子帧。注册表现在额外存一个 `unsigned (*)(void*)` 的计数 thunk（`Loop::RegisterCoroutine(frame, refcount)`），`Loop::LiveCoroutines()` 语义不变。

### 新增：信号的协程化（`NextSignal`）

- `co_await NextSignal(sig[, token])` —— Go 的 `signal.Notify(ch, ...)` + `<-ch`，返回 `Result<int>`（信号号）。
- 投递给最老的等待者，没人等时回落到原有回调；`Signal::Park/Unpark/PendingWaiters` 是它的挂接点。
- 取消返回 `UV_ECANCELED`；`Signal` 被 `Close()` 时所有等待者以 `UV_EOF` 失败（不会永久挂起）。
- 新增示例 `examples/coro_signal.cc`：`NextSignal` + `Deadline` + `JoinHandle::Cancel()` 的优雅关停。
- 注意：还开着的 `Signal` watcher 会让 `Loop::RunUntilIdle()` 不返回，关停路径要 `Close()` 它（示例里有这行）。

### 新增：协程化的 I/O

- `ConnectTo` / `ConnectPipe` / `WriteTo` / `ReadFrom` / `Lookup` / `ReverseLookup` / `Accept` / `SleepFor` / `SchedYield`。
- `Tcp::Listen(backlog)` + `TryAccept` / `Accept(slot)` / `DropAccept` / `PendingAccepts`：accept 变成可 `co_await` 的队列，服务端关闭时挂起的 `Accept()` 以 `UV_EOF` 失败，不会永久挂起。
- 文件系统：`OpenFile` / `ReadSome` / `WriteSome` / `StatPath` / `ListDir` / `ReadFile` / `WriteFile` / `EnsureDir`，以及 `co_await` 形式的 `Mkdir` / `Unlink` / `Rmdir` / `Rename` / `CopyFile` / `Access`（全部返回 `Result<void>`）。
- `RunBlocking(Loop*, Task<T>)`：在非 loop 线程上同步等待一个协程，等价 `task.Wait()`。**不能在 loop 线程调用**。

### 新增：`Loop::RunUntilIdle()`

"跑完就回来"的语义：没有排队任务、没有 armed 句柄、没有挂起协程（或 `Stop()`）时返回。`Run()` 仍是 worker 线程语义（只有 `Stop()` 能退出）。两者的差别与实现见 `docs/DESIGN.md` §17。

### 修复

1. **GCC 11 编译失败**：`Loop::Create(Options = {})`、`LoopThread(std::string = {}, Loop::Options = {})` 使用了"带默认成员初始化的嵌套聚合"作默认实参，GCC 11 拒绝。改为双重重载。
2. **Linux/Android 链接失败**：`detail::CreateResolverBackend` 只有 Windows / Apple 的定义。补了"其他平台返回 nullptr、走线程池"的分支。
3. **`RunAfter` / `RunEvery` 丢弃返回值即静默失效**：临时 `shared_ptr<Timer>` 析构触发 `Close()`，把刚启动的定时器取消掉。仓库自带的 `examples/basic_timer.cc`、`examples/signal_watch.cc` 正是这种写法。现在工厂内部让 handle 自持，丢弃返回值也能正常触发。
4. **`Run()` 在 `uv_stop()` 后重入 `uv_run` 永不返回**：`uv_run` 返回非零表示"被 stop 中断"，此时必须跳出循环。
5. **解析结果按传输类型重复**：glibc 的 `getaddrinfo` 在 `ai_socktype == 0` 时按 stream/dgram/raw 各回一条。现在按 `(family, ip, port)` 去重，未指定传输时把 `socktype/protocol` 归零。
6. **`~Loop` 用 `uv_walk` 枚举句柄并强转 `node->data`**：loop 被第三方共享（别人的 `uv_timer_init`、`uv_async_init`）时 `data` 是任意值，析构会 SEGV。改为 loop 自己的句柄注册表（`AddHandle/RemoveHandle/TakeHandles`），不再触碰别人的 `data`。
7. **`WriteFile` 缺 `fs::kWriteOnly`**：默认 `flags = 0` 时 libuv 以只读 + truncate 打开，每次写入都返回 `UV_EINVAL`。默认参数改为 `fs::kWriteOnly`，内部再补 `kCreate | kTruncate`。
8. **`FsStatusAwaiter` 的 `std::function` 参数在 GCC 11 上导致双重释放**：ASan 报 `attempting free on address which was not malloc()-ed`，`shared_ptr<Fs>` 的 `use_count` 在 `co_await` 语句结束时少 1。删掉 `std::function` 形式的 awaiter，改成类型化的操作枚举 + 参数成员；库内协程统一把 awaiter 绑到具名局部变量。见 `docs/DESIGN.md` §16.12。
9. **`examples/work_pool.cc` 在 ASan/UBSan 下崩溃**：示例提交完工作就 `Stop()`，于是 pool 的完成回调在 loop 拆除期间才被 drain；此时 `LoopThread::loop()` 已经按文档返回 null，回调里的 `loop()->IsLoopThread()` 是空指针解引用。示例改为"最后一次完成由回调自己 `Stop()`，main 只 `Join()`"，并用 `Loop::Current()` 取当前 loop。
10. **`Task` / 协程帧在 loop 关停时泄漏**：改为显式引用计数（`refs` + `self_owned`），最后一个所有者销毁帧；`~Loop` 显式 `DestroyCoroutines()`（`destroy()` 而不是 `resume()`），并在句柄关闭之前执行，让 `defer` 里的 `Close()/Post()` 仍然有效。

### 测试

- 15 组、107 个用例，新增协程取消 / join / `Result` / Go 原语 / `NextSignal` / accept 循环 / fs 协程 / `RunUntilIdle` / 外部句柄随 loop 关闭 / 2000 句柄批量创建销毁等用例。
- 新增 ASan + UBSan + LeakSan 全量验证（`-DUVPP_BUILD_TESTS=ON`，见 README）。

## 2.3.0 及更早

见 git 历史。
