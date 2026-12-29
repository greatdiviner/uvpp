# PCDN 节点块缓存重做（内容寻址目录 + SQLite 元信息）落地计划

来源：《PCDN 节点块缓存：内容寻址目录 + SQLite 元信息 实现方案与任务书》v1.0（<https://feishu.doubao.com/docx/ZI25d0OhHof5njx5e11crovGnGd>，2026-12-26 抓取为 revision 123）。
定位：**重做已发布组件 `pcdn::block::Store`**（v3.42 起交付，现 `include/uvpp/pcdn/block.h` 205 行、`src/pcdn/block.cc` 976 行、`tests/unit/pcdn/test_block.cc` 418 行），不是新建模块。它是节点磁盘上块缓存的唯一实现，被 `deploy_task.h`、`pcdn_server.h`、`uvpp/pcdn.h` 与 3 个测试文件直接引用。
本文只记录：归属裁决、与仓库现状的差异、批次排期、不可协商项、风险与验收口径；目录/表结构、接口签名、用例编号以任务书为准，不在此复述。

---

## 1. 归属与边界（已裁决）

| 项 | 结论 |
| --- | --- |
| 位置 | `include/uvpp/pcdn/block.h`（改公共接口）+ `src/pcdn/block.cc`（重写）+ `tests/unit/pcdn/test_block.cc`（重写）；新增的内部实现若拆文件只放 `src/pcdn/`，不新增公共头 |
| 构建 | 新增 `option(UVPP_PCDN_NODE_CACHE ... OFF)` 控制节点块缓存组件；`UVPP_PCDN_NODE_CACHE=ON` 时必须同时 `-DUVPP_PLUGIN_STORE_SQLITE=ON`（否则 `block_meta` 退化为内存、重启丢摘要与使用时间）；ON 时 `pcdn` 自行 `find_package(SQLite3)` 并 `target_link_libraries(... PRIVATE SQLite::SQLite3)` + `target_compile_definitions(... UVPP_HAS_PCDN_SQLITE=1)`，找不到 SQLite3 直接 `FATAL_ERROR`，不静默降级 |
| 依赖 | 零新增第三方：SQLite3 复用既有 `UVPP_PLUGIN_STORE_SQLITE` 已引入的同一套依赖与链接目标（`CMakeLists.txt:516-518` 已有 `find_package(SQLite3 REQUIRED)` + `SQLite::SQLite3`，但挂在 `uvpp` 的 PRIVATE 依赖上，`pcdn` 层目前拿不到 `sqlite3.h`）；SHA-256 / XXH64 复用 `core/hash.h`；热度复用 `pcdn/heat.h`；块/片常量复用 `pcdn/resource/layout.h`；文件身份复用 `pcdn/resource/file_id.h` |
| 不放进 | `store::MetadataStore`（KV 不支持按 `last_used_ms` 排序、`List` 上限 4096、无法聚合，且 `sqlite3.h` 在 `pcdn` 层不可见）；`store::Sqlite` 插件；SQLCipher（表里只有哈希、时间戳、累计字节，没有可逆信息）；`pcdn::heat::Counter`（sketch 是估计值，不能求累计比值，也答不了「谁最冷」） |
| 版本 | 存储布局破坏性变更：旧 `blocks/<group16hex>/` + `meta` 不可迁移（`group` 是不透明 uint64，反推不出 `file_id_sha256` 与 `block_id`），启动时清空 `blocks/` 并记 `layout_reset`。`PLAN-PCDN` §9 的 P7（命名与 Redis key 回流）已先行发布 **v5.7.0**，本计划顺延到下一个次版本 **v5.8.0**；交付时 CHANGELOG 必须写明布局不兼容与清空重建行为 |

---

## 2. 与当前仓库的差异与裁决

| # | 项 | 现状（实测） | 任务书要求 | 裁决 |
| --- | --- | --- | --- | --- |
| 1 | 基线版本 | 仓库 v5.7.0（P7 已完成，新命名与新 key 已就位）；任务书按 v5.6.1 写 | 同 | 以仓库为准；不改任务书的数值规格，只按 v5.6.7 的真实文件与开关名落地 |
| 2 | 构建开关名 | 仓库真实开关是 `UVPP_PLUGIN_STORE_SQLITE`（`CMakeLists.txt:268`）与 `UVPP_PLUGIN_STORE_SQLCIPHER`，互斥断言在 501-506 行；不存在 `UVPP_STORE_BACKEND_SQLITE` | §15 写 `UVPP_STORE_BACKEND_SQLITE`，§17 写 `UVPP_PLUGIN_STORE_SQLITE` | **统一用真实开关 `UVPP_PLUGIN_STORE_SQLITE`**；`UVPP_STORE_BACKEND_SQLITE` 视为笔误，不创建该变量 |
| 3 | `UVPP_PCDN_NODE_CACHE` 默认 OFF 与调用方 | `block::Store` 目前无条件编译并被 `deploy_task.h`、`pcdn_server.h`、`uvpp/pcdn.h` 及 `test_deploy_task.cc`、`test_pcdn_server.cc` 引用 | 新增开关默认 OFF，「节点缓存组件本身」 | **按任务书**：`UVPP_PCDN_NODE_CACHE=OFF` 时不编译 `block::Store`，对引用它的 `deploy_task`/`pcdn_server`/`pcdn.h` 对应入口用 `#if UVPP_HAS_PCDN_NODE_CACHE` 条件化（或把依赖它的测试同步按开关登记）；默认构型全量测试必须仍能构建通过，节点缓存相关测试只在 ON+SQLITE 构型登记运行。不允许为了省事把开关做成默认 ON |
| 4 | 旧布局与调用方 | 旧 `block.h` 已有 `enum class State{kPartial,kSealed,kCorrupt}`、`Info{group,state,pieces,expected_pieces,bytes,digest}`、`Get/List/List(State)/Sealed`、`PutPiece(group,…)`、`Seal(group,expected_digest)`、`quarantine/`、`meta` 文件、`kVerifying` 内存态 | 两态文件（`.tmp`/已发布），删 `State`/`meta`/隔离区/`kVerifying`，`Info{bid,bytes,block_sha256}`，`Get(bid)/List()/Exists(bid)/PutPiece(BlockKey,…)/Seal(BlockKey,expected_block_sha256)` | 全部按任务书 §16 改，不保留兼容重载；`using Group = piece::Group` 保留为 `XXH64(bid)` 的内存别名，只给 `piece::Cache` 等纯内存组件用，磁盘/表/Redis 一律用 `bid` 字符串 |
| 5 | `BlockKey` 类型 | 旧 `block.h` 的键是 `piece::Group`（uint64） | 新 `BlockKey{std::array<char,64> file_id_sha256_hex; uint32_t block_id; ToBid(); Parse(bid)}` | 按任务书 §16；`Parse` 两态正则先剥 `.tmp` 再走同一解析器，禁用 `sscanf`/宽松解析；`bid` 大小写敏感（只接受小写 `[0-9a-f]`） |
| 6 | 摘要命名 | 旧代码叫 `digest`（`Info::digest`、`Seal(..., expected_digest)`）；`pcdn/resource/file_id.h` 叫 `FileDigest`；TLV 注释叫 `BlockHash` | 四个名字：`block_sha256`、`piece_xxh64`、`file_id_sha256`、`file_id_sha256_hex`；SQLite 列 `block_sha256`、`Info::block_sha256`、`Seal` 形参 `expected_block_sha256` 三处逐字相同 | 按任务书 §16：`FileDigest()`→`FileIdSha256()`、`Info::digest`→`Info::block_sha256`、`Seal` 参数→`expected_block_sha256`、`BlockKey::digest_hex`→`file_id_sha256_hex`；不动 `hash::Digest`/`hash::DigestSize`/`hash::Algorithms` 及 `piece`/`block` 槽位名。与 `PLAN-PCDN` §9 P7 的全局改名是同一件事，**以 P7 为唯一改名批次**，本模块在新代码里直接用新名，不再写旧名 |
| 7 | 片级校验 | 现有片校验只有 `hash::Xxh64Sum` 这类函数调用，没有留存的字段 | `piece_xxh64` 只在内存与传片消息里出现；不落盘、不加侧车文件、不加列，读时现算（8192 片约 10–25 ms） | 按任务书；`block_meta` 不建 `piece_xxh64` 数组列；节点缓存用 `Algorithms::Policy::BlockOnly()`，两级校验只在 P2P 传片时打开 |
| 8 | 失败计数 | 旧实现靠隔离区吸收「误判→回源重拉→再误判」 | 不落表，内存黑名单 `bid → {count, until}`；连续失败 ≥ `fail_threshold`(默认 3) → TTL `fail_ttl_sec`(默认 3600s) 内直接返 `Status 16`/`UV_ENOENT`，不触发回源；可选 `logs/verify.log` 一行诊断记录 | 按任务书 §8、§16；Store 只返 libuv 错误码（摘要不符 `UV_EIO` 并 `Stats.failures++`，未命中/黑名单 `UV_ENOENT`，`UV_EINVAL` 属调用方 bug），协议 `Status` 映射在调用方 |
| 9 | `block_meta` 写入节奏 | 任务书早期稿曾要求发布也攒批；rev123 已改为「建行与删行同步、计数每 30 秒批量」 | 发布：`Seal` 内部 `fsync → rename → 同步 INSERT 全五列`（`block_sha256` 用部署时期望值、`downloaded_bytes += block_length`、`last_used_ms=now`）；命中/重传：内存累加，30 s 定时器在 loop 线程仅做缓冲 swap，整批交 `uvpp::work` 在 Store 串行队列上做**增量 UPSERT**（`uploaded_bytes = block_meta.uploaded_bytes + excluded…`、`last_used_ms = MAX`、`block_sha256 = COALESCE`）；失败整批并回重试，连续失败 3 次置降级标志；析构/正常关闭同步做最后一次 flush | 按任务书 §7、§13。裁决：删行必须同步 `DELETE` 并从 pending 集合摘除该 `bid`，否则批次 flush 会把已淘汰行 UPSERT 回来 |
| 10 | 淘汰 | 旧实现按目录配额 + 状态机 | 纯 LRU 按 `last_used_ms`，两段式 `SELECT bid … ORDER BY last_used_ms ASC LIMIT ?` → 逐个 `unlink`（`ENOENT` 视为已删）→ `DELETE … WHERE bid=?` 同一事务；配额同时按 `max_blocks`(1024) 与 `max_bytes`(4 GiB)，用实际 `stat` 累计不信任表计数；**不用放大比打分**（新块 `uploaded=0` 会冷启动饥饿） | 按任务书 §12；不写 `DELETE … ORDER BY … LIMIT`（SQLite 需 `SQLITE_ENABLE_UPDATE_DELETE_LIMIT`，不保证）；`max_partial_blocks`(16) 在部署中块不参与淘汰，`.tmp` 只启动时清 |
| 11 | SQLite 访问 | 任务书 §15 提「只在 `UVPP_STORE_BACKEND_SQLITE` 打开时可见」 | `PRAGMA journal_mode=WAL`、`synchronous=NORMAL`、`busy_timeout=5000`；`sqlite3.h` 只出现在 `src/pcdn/` 内部且受 `UVPP_HAS_PCDN_SQLITE` 守卫 | 按真实开关 `UVPP_PLUGIN_STORE_SQLITE` 守卫；WAL 模式下同一 root 仍只允许一个进程打开（目录 rename 无跨进程锁）；表损坏/打开失败降级为「无热度」模式（服务不中断，报 `heat_db_unavailable`，淘汰退化为 FIFO） |
| 12 | 平台路径 | Windows `MAX_PATH=260` | `root` 不超过 120 字符（`root` + `blocks/<h>/<bid>` 约 92 字符）；Linux 无此限制但同样校验 | 超长 `Options.root` 在 `Open` 返回 `UV_EINVAL`；`version` 文件内容 `"1 1"`（格式版本 + `fanout_chars=1`），缺失自建，不匹配拒绝启动不自动迁移 |
| 13 | 单测规模 | 旧 `test_block.cc` 418 行，随设计大部分失效 | 58 条：标识 8 / 目录 6 / 发布 9 / 存储 10 / 校验 4 / 读写 7 / 淘汰 6 / 并发 5 / 迁移 3；崩溃点矩阵 7 行各有至少一条故障注入用例 | 全部重写；统计字段改为 `Stats{failures, misplaced, partial_discarded, evictions, evicted_bytes, erases, io_errors}`；`corruptions` 等旧字段删除 |

---

## 3. 批次划分（T0–T9 → NB1–NB5）

| 批次 | 覆盖任务 | 交付物 | 依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| **NB1 ✅ v5.7.3** | T0、T1、T8 | `BlockKey` 与 `bid` 编解码（两个正则、`.tmp` 处理）；16 桶目录与 `version`；启动扫描重建内存索引、子目录名与 `bid[0]` 校验、旧布局清空 + `layout_reset`；`Options`/`Stats`/`Info` 新签名的骨架 | 无 | 标识 8 + 目录 6 + 迁移 3 = 17 条用例全绿；`Parse` 大小写/前导零/多点/长度边界拒绝；旧 `blocks/<group16hex>/` 被清空 |
| **NB2 ✅ v5.7.4** | T3、T4 | `meta.db` 单表 `block_meta`（五列 + `idx_last_used`）；WAL/`synchronous`/`busy_timeout`；发布同步 INSERT、30 s 批量增量 UPSERT、对账（表有盘无删行 / 盘有表无插行摘要 NULL / 两边都有留 `last_used_ms`）、flush 失败并回与降级；内存黑名单 + `verify.log` | NB1 | 存储 10 + 发布中黑名单/失败计数相关条目通过；增量 UPSERT 交错不丢；`Seal` 返回前该行已可查；表损坏降级 |
| **NB3 ✅ v5.7.5** | T2、T5 | `.tmp` 生命周期（乱序 `pwrite` → `fsync` → `rename` → `fsync(dir)`，注入计数验证恰好 2 次 fsync）；`max_partial_blocks` + `partial_fd_lru`；块级 SHA-256 校验、片级 XXH64 现算（不落盘）；`pread` range、尾块长度；`heat.Record(bid, now, weight=bytes)` 接线；命中路径 `open` 成功才算命中 | NB1、NB2 | 发布 9 + 校验 4 + 读写 7 条通过；未命中/黑名单返 `UV_ENOENT`、摘要不符 `UV_EIO` + `Stats.failures++`；目录里没有侧车文件 |
| **NB4 ✅ v5.7.6** | T6、T7 | 两段式淘汰（双配额、stat 累计、`Stats` 计数）；改写调用方 `deploy_task.h`、`pcdn_server.h`、`uvpp/pcdn.h` 与 `test_block.cc`、`test_deploy_task.cc`、`test_pcdn_server.cc`；`Group = XXH64(bid)` 内存别名给 `piece::Cache` | NB3 | 淘汰 6 + 并发 5 条通过；全仓 ON+SQLITE 构型全量测试 0 失败；默认 OFF 构型构建/测试通过（节点缓存测试未登记或跳过） |
| **NB5 ✅ v5.8.0** | T9 | 58 条用例补齐与崩溃点矩阵 7 行故障注入；`check_layers.py`（`pcdn` 不新增越界依赖）；`CHANGELOG.md` 5.8.0 条目（布局不兼容、清空重建）；CI 增加 `UVPP_PCDN_NODE_CACHE=ON + UVPP_PLUGIN_STORE_SQLITE=ON` 作业 | 全部 | 交付定义逐条满足：ON+SQLITE 构建通过、ctest 全绿；58 条落地且 7 个崩溃点各有注入用例；层检查通过；CHANGELOG 写明 `layout_reset` |

### 与传输层对接（v5.8.6）

`pcdn::MakeBlockSource(store, key, options)` 把一个已发布块接成 `transfer::PieceSource`（`SourceKind::kLocal`），补上了"节点缓存只被服务端用、传输层拿不到"的空档：

- 不支持"一个源服务任意块"：`piece::Key::group = XXH64(bid)` 不可逆，反向查 `bid` 没有可信来源。多块由调用方一源一块地注册，`PieceFetcher` 本就是多源模型。
- 错误码直接沿用 `Store::Read`，适配层不改写；范围读只做"字节 → 片序号"的换算与尾部裁剪。
- 仍未做：`pcdn::Origin`（HTTP Range 回源）仍是文档里的名字，没有实现；服务端 `Route::kOrigin` 还没有真实回源路径。

### 片摘要线格式收口（v5.8.4）

任务书 §7 要求 `piece_xxh64` 是 XXH64（8 字节）。此前 `PieceData::piece_xxh64` 用 `hash::Digest`（32 字节）承载，名字对、类型错。v5.8.4 改为 `std::optional<std::uint64_t>`，`0x0204` 的 value 写 8 字节大端 u64；解码按 8 字节读，非 8 字节（含旧 32 字节形态）按 `UV_EPROTO` 拒绝。不落盘、不加 `block_meta` 列的口径不变。

### NB5 收口记录（v5.8.0）

- 58 条用例齐（`node_block.*`），崩溃点矩阵 7 行各有 1 条故障注入用例：
  `crash_tmp_half_written_is_discarded`、`crash_tmp_with_hole_before_fsync_is_discarded`、
  `crash_complete_tmp_before_rename_is_discarded`、`crash_after_rename_without_dir_fsync_drops_row`、
  `crash_after_rename_before_insert_backfills_null_sha`、`crash_after_evict_unlink_before_row_delete_drops_row`、
  `crash_sqlite_corrupt_degrades_but_serves`。
- `CHANGELOG.md` 5.8.0 条目写明布局不兼容与 `layout_reset`；层检查与 include guard 检查通过。
- 任务书 §23 交付定义四条全部满足。

### NB5 落地记录（v5.7.7，部分）

- 已落地：黑名单 TTL 到期恢复（`Seal` 在 TTL 内拒绝发布，到期后恢复）与 flush 连续失败 3 次降级标志
  （环境变量 `UVPP_NODE_CACHE_FAIL_FLUSH` 用于测试注入）；新增 2 条用例，全套 43 条通过。
- 未达成：`deploy_task.h`/`pcdn_server.h` 调用方改写与 `test_pcdn_server.cc`/`test_deploy_task.cc` 恢复、
  30 秒事件循环定时 flush、fsync 次数 io 计数注入断言、片级 `piece_xxh64` 现算、CI 新作业、
  崩溃点矩阵剩余故障注入用例。

### NB4 落地记录（v5.7.6，部分）

- 已落地：`Open`/`Seal` 后触发纯 LRU 双配额淘汰（`last_used_ms` 最小者先删、`unlink` 后删行、`ENOENT` 仍删行）、
  `Stats.evictions/evicted_bytes`、`Erase` 删除文件+索引+表行并计 `erases`；新增 5 条用例，全套 41 条通过。
- 未达成：`deploy_task.h` / `pcdn_server.h` / `pcdn.h` 尚未按新 `Store` API 改写，`test_pcdn_server.cc`
  与 `test_deploy_task.cc` 未恢复登记；淘汰 `unlink` 与 `DELETE` 未放入同一 SQLite 事务；`Group = XXH64(bid)`
  别名未补函数；并发/fd 排队未做。

### NB3 落地记录（v5.7.5，部分）

- 已落地：`PutPiece` `.tmp` pwrite、fd LRU 上限、`Seal` 流式 SHA256 + 两次 fsync 调用 + 同步 INSERT、
  `Read` open 命中判定 + pread + heat 权重 + uploaded 累计；新增 9 条用例，全套 36 条通过。
- 未达成：fsync 次数断言（未做 io 计数注入）；`max_partial_blocks` 超限排队（仅 LRU 关闭 fd）；片级
  `piece_xxh64` 现算未接入读/Verify；尾块非整片长度不支持；NB2 遗留的 30 秒定时 flush、失败降级标志、
  TTL 到期恢复未补。

### NB2 落地记录（v5.7.4，部分）

- 已落地：`meta.db` 单表五列 + `idx_last_used`、WAL/synchronous/busy_timeout、启动对账三条、表损坏降级
  （`meta_degraded` + `heat_db_unavailable`）、`Touch`/`Flush` 增量 UPSERT（失败并回）、`Verify` SHA-256
  校验、失败计数与内存黑名单、`logs/verify.log`；10 条用例全绿。
- 未达成：① `Seal` 同步 INSERT 依赖 NB3 发布序列，当前未接线；② 30 秒批量 flush 未接事件循环，只由显式
  `Flush()` 与析构触发；③ flush 连续失败 3 次降级标志未实现/未注入测试；④ 黑名单 TTL 到期恢复未写用例；
  ⑤ `busy_timeout` 为连接级设置未用第二连接验证。以上不写成已完成。

### NB1 落地记录（v5.7.3）

- 已落地：`BlockKey`/`bid` 编解码、`Options`/`Info`/`Stats` 新签名、`version`（"1 1"）与 16 桶目录、
  启动扫描（`.tmp` 清理、`misplaced` 删除、非法文件名与 8192 非整数倍删除）、旧布局清空 + `logs/lifecycle.log`
  的 `layout_reset`；`Open/Get/Exists/List/size/bytes` 可用；17 条用例全绿（标识 8 / 目录 6 / 迁移 3）。
- 构建：`UVPP_PCDN_NODE_CACHE` 默认 OFF，ON 未带 SQLite 时 `FATAL_ERROR`；ON 链 `SQLite::SQLite3` 并定义
  `UVPP_HAS_PCDN_SQLITE=1`。
- 偏差与未达成：
  1. 任务书 §3 写总长 65–71，实际 64 hex + `.` + ≥1 位十进制最小为 66；实现按 66–71（`kBidMinLen=66`）。
  2. `deploy_task.h` / `pcdn_server.h` 仍绑定旧 `block::Store`，本批暂从 `uvpp/pcdn.h` 摘除，对应测试
     `test_pcdn_server.cc`、`test_deploy_task.cc` 与旧 `test_block.cc` 未登记，待 NB4 按新 API 改写后恢复。
     因此 ON 1120 / OFF 1101，较上批 ON 1201 / OFF 1130 减少的是这三个旧测试。
  3. `PutPiece/Seal/Verify/Read/Erase` 仍是骨架返回 `UV_ENOTSUP`；SQLite 表与元信息、黑名单、发布序列、
     校验、淘汰均在 NB2–NB4，未执行即未宣称。
  4. 子目录名非法（非单个 0–9a-f）时整棵删除，未计入 `misplaced`（`misplaced` 只统计合法 bid 放错桶）。

建议实现顺序（与任务书 §21 一致）：`NB1 → NB2 → NB3 → NB4 → NB5`（先立 `BlockKey`/目录和表，再写发布/读写，最后改调用方与补崩溃注入）。

---

## 4. 不可协商项（写死在实现里）

1. **`bid = file_id_sha256_hex "." block_id`**：`[0-9a-f]{64}` 小写定长 + 唯一 `.` + 无前导零十进制（上限 524287，6 位），总长 65–71；大小写敏感；两个正则（已发布 / `.tmp`）先剥 `.tmp` 再走同一解析器；二进制转 hex 全系统只在生成 `bid` 的函数一处。
2. **磁盘两态**：`.tmp`（部署中，永不可服务，启动一律删）与已发布；没有 `meta` 文件、没有 `quarantine/`、没有 `kVerifying`、没有 `partial` 进度持久化；异常一律 `unlink`。`.tmp` 与最终文件必须同目录（跨目录 rename 非原子、跨设备 `EXDEV`）。
3. **发布必做两次 fsync**：`fsync(fd)` 后 `rename`，再 `fsync(dir)`；与「不做每片 fsync」不矛盾（一块一次，1/8192）。不 fsync 就 rename 会留下「名字合法、内容有洞」的块。
4. **`block_meta` 只有五列**：`bid` PK、`block_sha256` TEXT NULL 惰性回填、`last_used_ms`、`uploaded_bytes`、`downloaded_bytes`；不存 `file_id`/`file_length`/`block_length`/路径/`request_count`/`fail_count`；累计列一律**增量** UPSERT，禁止覆盖式；放大比 = `SUM(uploaded_bytes)/SUM(downloaded_bytes)`，只进指标不做淘汰打分。
5. **写入分层**：发布插行与淘汰删行同步；命中/重传计数内存累加，30 s 定时器做缓冲 swap 后交 `uvpp::work` 在 Store 串行队列上提交；SQLite 写只发生在这条串行队列；`Store` 非线程安全，单线程使用。
6. **读取铁律**：内存索引 + `open` 成功才算命中，不允许只信表返回可服务；`open` 失败视为未命中。
7. **失败计数只在内存**：连续失败 ≥3 进 1 h 黑名单，期间返 `UV_ENOENT` 不触发回源；重启清空。
8. **淘汰纯 LRU**：两段式 `SELECT … LIMIT` → `unlink` → `DELETE` 同一事务；`ENOENT` 仍删行；配额按实际 `stat`；`max_partial_blocks` 上限与 fd LRU 必须显式配置；同一 root 只允许一个进程。
9. **校验分层**：块级 `block_sha256`（SHA-256，32 字节，落 `block_meta` 与线上 TLV `0x0005`，发布前算一次、`Verify` 重算）；片级 `piece_xxh64`（XXH64，8 字节，不落盘不上线、读时现算）；禁止侧车文件、禁止在块数据文件里插头/片前加字节、禁止用 XXH64 截断顶替；不加 `piece_xxh64` 列。
10. **错误码分层**：Store 只返 libuv 错误码，不产生协议 `Status`；`UV_ENOENT`→上层映射 `Status 5`（未命中或黑名单）、`UV_EIO`→`Status 16`（摘要不符，`Stats.failures++`）、`UV_EINVAL` 属调用方 bug。
11. **构建开关**：`UVPP_PCDN_NODE_CACHE` 默认 OFF；ON 时必须同时 `UVPP_PLUGIN_STORE_SQLITE=ON`，缺 SQLite3 直接 `FATAL_ERROR`；`UVPP_PLUGIN_STORE_SQLCIPHER` 不用；不新增第三方依赖。
12. **旧缓存不迁移**：`group` 无法反推 `file_id_sha256`/`block_id`，version 缺失或 <1 时清空 `blocks/` 重建并记 `layout_reset`；旧布局的 `meta`/隔离区/状态枚举全部删除，不保留双读路径。

---

## 5. 风险

1. **改名与 P7 交叉**：`FileDigest`/`file_digest`/`block_hash` 在 `pcdn/resource/` 有数百处，本模块也同时改 `Info::digest`/`Seal` 参数；必须与 `PLAN-PCDN` §9 的 P7 在同一次发布窗口完成，否则会出现「节点缓存用新名、资源面用旧名」的半新半旧状态，编译直接断或两套字段互认失败。执行时以 P7 的改名清单为准，不各改一套。
2. **`UVPP_PCDN_NODE_CACHE` 默认 OFF 可能悄悄弄崩默认构型**：`deploy_task.h`/`pcdn_server.h`/`uvpp/pcdn.h` 与三个测试文件无条件引用 `block::Store`；开关化时必须用 `#if UVPP_HAS_PCDN_NODE_CACHE` 同步守卫调用点与测试登记，并在 OFF 构型跑一次全量构建，不能只在 ON 构型验证。
3. **`Seal` 的 rename 与 INSERT 之间崩溃**：这是新设计里唯一的窗口（最多丢崩溃瞬间正在发布的一块），启动对账必须能插出 `block_sha256=NULL` 的行，首次读时重算 0.1–0.3 s；反过来表有盘无直接删行。若漏了这条，表现为「块在盘上但永远命中不了」。
4. **SQLite 是同步阻塞调用**：绝不能在 loop 线程直接写；30 s flush 的线程归属必须按任务书 §13 落到 `uvpp::work` + Store 串行队列。否则一次 `SQLITE_BUSY` 会卡住整个事件循环。
5. **`failed` 计数与黑名单重启清空**：只要出现「期望摘要本身算错」或「拿 XXH64 结果比 SHA256」，节点会进入每轮 64 MiB 的回源循环；黑名单是唯一的止损，必须在发布前跑「连续 3 次摘要不符后不再回源」的用例。
6. **Windows 路径长度**：`root` 超 120 字符在 Linux 测不出来，Windows 上会在 `open`/`rename` 随机失败；`Open` 必须校验长度并给出 `UV_EINVAL`，CI 至少一条长度边界用例。
7. **`build` 目录无 SQLite3 头可见性**：现状 `sqlite3.h` 只在 `src/core/store_sqlite.cc` 里 include，`pcdn` 层拿不到；NB1 就要把 `SQLite::SQLite3` 链接与 `UVPP_HAS_PCDN_SQLITE=1` 接到 `pcdn` 目标上，别等到 NB2 才发现编不过。
8. **表损坏降级为 FIFO**：SQLite 损坏时淘汰退化为无热度模式，功能不中断但命中率下降；必须打日志指标，否则线上只会表现为「缓存命中率莫名下跌」。

---

## 6. 不做（与任务书 §22 一致）

隔离区、`meta` 文件、`partial` 进度持久化、SQLCipher、`store::MetadataStore`、二进制 Redis key、hash tag、多进程共享 root、旧布局自动迁移、`piece_xxh64` 落盘/侧车文件/`block_meta` 列、按放大比做的淘汰打分、跨块全局热度淘汰。

---

## 7. 验收口径

| 项 | 口径 |
| --- | --- |
| 双构型 | 默认构型（`UVPP_PCDN_NODE_CACHE=OFF`）全量构建/测试通过；`UVPP_PCDN_NODE_CACHE=ON + UVPP_PLUGIN_STORE_SQLITE=ON` 构建通过且 ctest 全绿；缺 SQLite3 时 ON 配置阶段 `FATAL_ERROR` |
| 用例 | 58 条全部落地（9 组条数与任务书 §20 一致）；崩溃点矩阵 7 行各有名字对应的故障注入用例 |
| 故障注入 | 两次 fsync 用 io 计数断言为 2；`.tmp` 三条崩溃点、rename 后两条（含对账插行）、淘汰 unlink 后删行、SQLite 表损坏降级均覆盖 |
| 层检查 | `scripts/ci/check_layers.py` 0 new violation，`pcdn` 不新增越界依赖 |
| 文档 | `CHANGELOG.md` 5.8.0 条目写明存储布局不兼容、启动清空重建并记 `layout_reset`；`PLAN-PCDN` §9 的 P7 同步完成 Redis key 与命名对齐 |
| 评审项 | 目录与表中不出现任何片级哈希（无侧车文件、`piece_xxh64` 列未创建）；`block_meta` 五列齐全、`Seal` 返回前该行可查、手工删两行后 SQL 放大比与手算一致；无 `open` 失败仍返回可服务的路径 |

## 实现记录补充（v5.76.0）

`UVPP_PCDN_NODE_CACHE=ON` 不再要求 `UVPP_PLUGIN_STORE_SQLITE=ON`，只要
`UVPP_PLUGIN_STORE_SQLITE` 或 `UVPP_PLUGIN_STORE_SQLCIPHER` 两者之一开启即可（都没有则
`FATAL_ERROR`）。`MetaDb` 已改走 `uvpp::sql::Connection` / `uvpp::sql::Statement` 封装
（`src/core/detail/sql_backend.h`），引擎由构建期选定的 amalgamation 决定，`block.cc`
不再直接调用 `sqlite3_*`，也不再依赖 `find_package(SQLite3)`。
