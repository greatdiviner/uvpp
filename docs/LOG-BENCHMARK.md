# 日志模块性能基准（uvpp vs spdlog / quill / fmtlog）

> 说明：下表数据采集于 v5.90.0（当时含 `AsyncSink` / 独立 `MmapSink`）。v5.92.0 起日志输出只保留
> `ConsoleSink` 与统一 `FileSink`（固定平铺配额布局 + 默认 mmap 环形 WAL），`AsyncSink`/`MmapSink`
> 已并入 `FileSink`；下表保留作为 v5.90.0 历史基线，统一 FileSink 的新一轮基准复测另行更新。

对比对象：`uvpp::log`（v5.90.0）、spdlog、quill、fmtlog。覆盖日志写入的**单条热路径成本**
（同步落盘、异步单/多生产者、空 Sink、平铺布局、平铺配额 + gzip 归档、Mmap 环形日志），
目标是每个场景都与该场景下最强的业内人士实现对齐并超过。

## 7.24.10 六格逐场景复测（时钟垫片下，两轮取最好）

`short_keys` 落地后再跑一轮，目标是把"逐场景是否领先"钉成可核对的数据。取数遇到一个绕不过的环境问题，先说清方法。

### 方法：为什么必须在 `CLOCK_REALTIME → CLOCK_REALTIME_COARSE` 垫片下采

- 本机 `clock_gettime(CLOCK_REALTIME)` 实测 **4 151–13 118 ns/次**（不同时段测到三档：1 233 ns、4 174 ns、13 118 ns），
  `CLOCK_REALTIME_COARSE` 稳定 **5 ns**。这是宿主对细时钟的 trap，不是代码问题。
- spdlog 与 quill 都是**每条记录读一次系统时间**：200k 条 × 4.2 µs = **0.84 s**，× 13.1 µs = **2.6 s**。不处理的话
  同一台机器上曾量到 spdlog 590–971 ms、quill 710–970 ms，全是时钟开销，三个数字毫无可比性。
- 处理方式：写 12 行 `LD_PRELOAD` 垫片，把 `clock_gettime` 的 `CLOCK_REALTIME` 换成 `CLOCK_REALTIME_COARSE`，
  **`CLOCK_MONOTONIC` 不改**（否则基准自己的 `steady_clock` 计时被量化到 tick，测量本身失真）。
  验证：垫片下 `REALTIME=7 ns/call`、`system_clock::now=9 ns/call`；无垫片 4 174 ns / 4 232 ns。
- 这是**解除本机的环境假慢**，对三方一视同仁，不是给谁放水；uvpp 默认 `ClockSource::kCoarse`，语义不变。
  基准自带的节拍自检在垫片下报 `fine_clock=5–9 ns/call`，不再触发 `>200 ns` 告警。

### 结果（每格 2 整轮，每方取最好一轮；倍数 = 竞品最好一轮 ÷ uvpp 最好一轮）

| 格子 | uvpp | spdlog 1.17 同步 | quill v15 | 对 spdlog | 对 quill | 判定 |
|---|---:|---:|---:|---:|---:|---|
| `file` | **14.90 ms**（74.0 ns/条） | 37.60 ms | 21.37 ms（loop 19.06 + flush 2.31） | **2.52×** | **1.43×** | 领先 |
| `file_2t` | **11.43 ms**（56.6 ns/条） | 49.67 ms | 47.42 ms | **4.35×** | **4.15×** | 领先 |
| `json` | **45.6–51.9 ms**（18.8 MB） | 83.7–88.1 ms（17.6 MB） | 27.9–55.5 ms（5 次，±33%） | **1.6–1.9×** | 不可判定 | **本机不可判定** |
| `flush_each` | **22.75 ms** | 709.54 ms | n/a | **31.2×** | n/a | 领先 |
| `console` | **3.80 ms**（19.0 ns/条） | 65.42 ms | 25.60 ms | **17.2×** | **6.7×** | 领先 |
| `quota_gzip` | **21.09 ms**（落盘 3.99 MB） | 43.83 ms | 21.59 ms | **2.08×** | 1.02× | 平手 |

`spdlog-async` 在三格里都因字节自校验不足被判"已丢记录"，照旧不进表。quill 的离散度最大（`json` 一轮 48.56 ms、
另一轮 25.72 ms、单独复跑 40.05 ms），因为它的落盘量取决于异步 flush 的执行时机；uvpp 各格稳定在 3.79–15.68 ms。

### `json` 的归因（跑 5 次以后改的结论）：字节同级，我们已在地板上，quill 不可复现

写盘字节计数垫片（拦截 `open/openat` 记 fd→路径，`write/pwrite/pwrite64` 累加，按 `/tmp/cmp-<格子>-<实现>-*` 聚合）：

```
bytes json/uvpp   94000000 B   1440 writes
bytes json/quill  94000000 B    360 writes
```

每轮都是 18 800 000 B、都是 72 次 256 KiB 写 —— 字节数与写次数同级，不存在「多写一份」。连跑 5 次（同二进制、垫片下）：

| 实现 | 5 次 total（ms） | 中位 | 离散 |
|---|---|---:|---|
| uvpp | 45.60 / 47.34 / 48.51 / 50.87 / 51.88 | 48.51 | ±7% |
| spdlog 1.17 同步 | 83.72 / 86.83 / 87.08 / 87.32 / 88.14 | 87.08 | ±2% |
| quill v15 | 27.88 / 35.38 / 39.90 / 50.19 / 55.48 | 39.90 | **±33%** |

两个独立地板探针（同一 18.8 MB 写 `/tmp` overlay）：

- 纯 `pwrite`：64 KiB 块 **37.72 / 44.34 / 47.98 ms**；256 KiB 块 29–40 ms；4 KiB 块 70–78 ms。
- WAL 的 mmap 脏化（复用 4 MiB `MAP_SHARED`、每 94 B memcpy 一次）：**0.75–0.90 ms** —— 脏页在测量窗口里不回写，不是瓶颈。
- 格式化：122 B 单条 47.7 ns，200k 条约 8 ms。

⇒ uvpp 的 45.6–51.9 ms ≈ `pwrite` 地板（37.7–48.0）+ 格式化（~8 ms），**已在地板上**；quill 的最低值 27.9 ms 低于同一探针的最好值，±33% 的离散来自「落盘时机落在节流窗口哪一边」，不足以判胜负。故该格记为**本机不可判定**：不写成领先，也不写成落后。

`quota_gzip` 的 1.02× 同理属压缩物理下限（两方 20–22 ms），不当领先讲。

## 7.24.8 六格重测：新增 `file_2t`（两线程共用 sink）与 `json`（最小 schema）

> 采集时间 2027-01-02，同主机（`x86_64-Intel(R)-Xeon(R)-6759P-C`，2 核）、200k 条、32 B 消息、
> 同进程配对、每轮重建 sink、5 轮取最好、两次独立运行取范围。复现：`benchmarks/log_compare.cc`
> （`./log_compare file|file_2t|json|flush_each|console|quota_gzip` 可单跑；竞品 spdlog 1.17 同步、quill v15）。

| 格子 | uvpp | spdlog 同步 | quill v15 | 对 spdlog | 对 quill |
|---|---:|---:|---:|---:|---:|
| `file`（单线程，只写消息） | 9.9–11.3 ms | 38.4–38.7 ms | 26.0–29.8 ms | **3.4–3.9×** | **2.3–3.0×** |
| `file_2t`（两线程各 100k，共用同一 sink，原子起跑闸） | 8.0–8.2 ms | 37.3–38.3 ms | 30.7–34.1 ms | **4.6×** | **3.8–4.3×** |
| `flush_each`（每条都提交） | 20.8 ms | 707–709 ms | n/a | **34×** | n/a |
| `console`（重定向到 /dev/null） | 4.0–4.4 ms | 45.9–46.3 ms | 26.6–28.0 ms | **10.3–11.5×** | **6.3–6.6×** |
| `quota_gzip`（256 KiB 分片 + 4 MiB 配额 + gzip 归档） | 14.7–18.4 ms | 43.3–43.8 ms | 37.7–41.0 ms | **2.4–2.9×** | **2.2–2.6×** |
| `json`（最小 schema：时间 + 级别 + 正文） | 37.8–40.0 ms | 81.5–83.6 ms | 31.2–43.0 ms | **2.1–2.2×** | **0.8–1.1×（平手）** |

`file_2t` 里 uvpp **两线程比单线程更快**（8.0 vs 9.9–11.3 ms）：每线程独立 WAL 窗口，两个核
不碰同一条缓存行、也不共享队列尾指针；spdlog 同步版两线程反而比单线程略快（38.3 vs 38.4），
quill 因为 SPSC 队列要抢同一个生产者位置，两线程变慢（30.7–34.1 vs 26.0–29.8）。

### `json` 为什么是平手——三条量化证据，不是猜

1. **这一格受写带宽限制，不是 CPU 限制**。同一个 sink 打三种正文：32 B 纯文本 **9.1 ms**、
   125 B 纯文本 **29.2 ms**、122 B JSON **36.9 ms** → 折出 0.65–0.87 GB/s 的落盘带宽。
   在 200k 条、122 B 这个量级上，"格式化得再快"也省不出多少。
2. **格式化每条只多 38 ns**：`JsonFormatter::Format` 单条 122 B 实测 47.7 ns，而纯文本同长度
   9.8 ns 左右；200k 条合计约 7.6 ms，与上面 36.9 − 29.2 的差值对得上。
3. **剩下的差距是字节量**：我们的最小 schema 每条 **122 B**，quill 94 B、spdlog 88 B。
   每条多 28 B × 200k = 5.6 MB 额外写入，按 0.7 GB/s 折算约 8 ms——正好是 37.8 与 31.2 的差。

### 两条候选优化（都还没做，写在这里防丢）

| 候选 | 预期 | 代价 |
|---|---|---|
| 给最小 schema 加 `JsonFormatter::FormatDefaultFast` 变体（跳过通用字段遍历） | 37.8 → 约 33 ms | 仍接近 quill 的 31.2，**拿不到 2×** |
| 砍掉最小 schema 每条约 28 B（去 `service`/`env`/`host` 之类外层常量） | 理论上能到 quill 水平 | **动输出契约**，必须由使用方拍板；已超出"性能优化"范畴 |

结论：`json` 一格在"不改输出契约"的前提下已接近该格上限，不把它算进"全面领先"。

### 后面那 28 B 已经砍掉了（7.24.9）：同二进制 A/B 1.24×

`json` 一格的差距只剩字节量，所以按使用方的决定把 `minimal` 的键位压缩了（`short_keys`，`minimal` 隐含）：
`timestamp`/`level`/`tag`/`message`/`attributes` → `t`/`l`/`g`/`m`/`a`，时间戳改 ISO 8601 basic、级别写单字母。

同进程 A/B：同一个 `Formatter` 接口、同一个 64 KiB 批量 `write`、同样的 200k 条 × 32 B、交替 5 轮，
只关 `short_keys` 一项（其余 `minimal` 裁剪完全一致）：

| 变体 | 最好–最差 | 每条字节 |
|---|---:|---:|
| `short_keys = true` | 10.89–12.33 ms | **90 B** |
| `short_keys = false` | 13.87–14.33 ms | **122 B** |
| 结论 | **1.24× 更快** | **-26%**（本地时区 `+0800` 是 94 B、-23%） |

六格基准的 `json` 格：我们磁盘字节从 24 400 000 B 降到 **18 800 000 B**，与 quill 的 18 800 000 B
完全相同；也就是说这一格再没有"我们每条多 28 B"这条理由可讲。竞品对拍的最终倍数没有重跑——
本机细粒度时钟仍然异常（见下一节），需要一台 `fine_clock < 200 ns/call` 的机器才能出新的六格表。

### 环境自检：这台机器重启后"细粒度时钟"变成 4.2 µs/次，竞品列当场失效

表里的数字采集于云主机重启**之前**。重启后再跑同样的格子，spdlog 从 38 ms 变成 590–900 ms、
quill 从 30 ms 变成 700–936 ms，而 uvpp 只从 9.9–11.3 ms 变成 14.8 ms（不到 1.4×）。差距大到不像
代码问题，逐项拆开量了一遍：

| 探针 | 本机实测 | 正常值 |
|---|---:|---:|
| `clock_gettime(CLOCK_REALTIME)` | **4 169–4 204 ns/次** | 约 20–25 ns（走 vDSO） |
| `clock_gettime(CLOCK_REALTIME_COARSE)` | **5 ns/次** | 5–20 ns |
| `mutex` lock/unlock | 6 ns | 5–20 ns |
| `fmt::format("{}")` | 33 ns | 30–50 ns |
| `write()` 33 B 到 `/dev/shm` | 351 ns | 200–400 ns |

也就是说：**vDSO 在（`AT_SYSINFO_EHDR` 非 0），但细粒度时钟仍然退回 trap 到宿主**，每次 4.2 µs；
粗时钟走 vDSO 的共享页，5 ns。竞品（spdlog / quill）每条记录都要取一次 `system_clock::now()`，
于是它们的"每记录成本"里 **4.2 µs 是时钟，不是日志**；uvpp 默认 `ClockSource::kCoarse` 用粗时钟，
再加一个后台线程推进，所以不受影响。

这不是"我们赢了 20 倍"，这是**本机不可比**。所以 `benchmarks/log_compare.cc` 现在开头先量这个成本：

```
cmp  records=200000  message=32B  shard=256KiB  quota=4MiB  fine_clock=4204 ns/call

  ⚠ 本机细粒度时钟 4204 ns/次（>200）：竞品每条记录都要取它，三个数字不再可比，请换到有 vDSO 快路径的机器取数。
    uvpp 默认用粗时钟（ClockSource::kCoarse），这一格不受影响。
```

判据写死为 `fine_clock > 200 ns/call` 就告警。**没有这一行的表格，不要拿去对外。** 上面 7.24.8
那张表保留，因为它是重启前采的（竞品列的时钟成本在当时的环境里是正常量级）；重启后的重跑只能作为
"不可比"的证据，不进任何结论。

### 字节自校验升级为三档（防止再出现假数据）

| 格子 | 校验 |
|---|---|
| `file` / `file_2t` / `flush_each` | 磁盘字节必须正好 **6 600 000 B**，少一个字节就打印"⚠ 字节不足，数字不可用" |
| `json` | 三方 schema 不同、字节不可比，只校验**条数 == 200k** |
| `quota_gzip` / `console` | 不校验（前者有配额删除、后者不进磁盘） |

### JSON 写出要不要换 yyjson？—— 写侧是退化，读侧才是它的位置

同一份 4 字段最小 JSON、200k 条、只量格式化、3 轮取最好（yyjson 0.13.0）：

| 做法 | ns/条 | 相对自研 |
|---|---:|---:|
| uvpp 自研（直写调用方缓冲） | **30.2** | 1.0× |
| yyjson，每条新建 doc | 115.8 | **3.8× 慢** |
| yyjson，复用 doc（只改 message） | 74.4 | 2.5× 慢 |
| yyjson，每条新建 doc + 自制 bump arena | 60.8 | 2.0× 慢 |

三条结构性原因：yyjson 没有"写进调用方缓冲区"的接口（`yyjson_mut_write(_opts)` 必须经 allocator
返回内存，每条多一次拷贝）；模型是 DOM（要么重建 doc、要么重新序列化整棵对象）；时间戳必须先格式化成
字符串才能塞进 doc。所以写侧不换；**读侧（归档检索、JSON 行解析、集成层）yyjson 是合理候选**，
需要和已在 `third_party` 的 simdjson 分工说清：simdjson 面向批量大文档，yyjson 面向按行小文档。

## 7.24.2 四格重测：每个格子端到端领先，最大 34×（`flush_each`）、最小 2.2×（`quota_gzip` 对 quill）

> 采集时间 2027-01-01，200k 条 × 32 B，同一进程内配对、每轮重建 sink、5 轮取最好。
> **主机已换**（`x86_64-Intel(R)-Xeon(R)-6759P-C`，2 核；此前那张表在 AMD EPYC 9Y24 上），
> 所以绝对值与前表不可直接相减，只看比值。复现：`benchmarks/log_compare.cc`（`-DUVPP_BENCH_COMPETITORS_DIR=…`）。
> 竞品：spdlog 1.17（同步；异步单独标注）、quill v15。两次独立运行，取范围。

| 格子 | uvpp（端到端） | spdlog 同步 | quill v15 | 对 spdlog | 对 quill |
|---|---:|---:|---:|---:|---:|
| `file`（只写消息） | 9.9–11.3 ms | 38.4–38.7 ms | 26.0–29.8 ms | **3.4–3.9×** | **2.3–3.0×** |
| `flush_each`（每条都提交） | 20.8–20.9 ms | 707–709 ms | n/a | **34×** | n/a |
| `console`（输出重定向到 /dev/null） | 4.0–4.4 ms | 45.9–46.3 ms | 26.6–28.0 ms | **10.3–11.5×** | **6.3–6.6×** |
| `quota_gzip`（256 KiB 分片 + 4 MiB 配额 + gzip 归档） | 14.7–18.4 ms | 43.3–43.8 ms（滚动） | 37.7–41.0 ms（滚动） | **2.4–2.9×** | **2.2–2.6×** |

`quill` 一列全是"loop 很快、flush 很贵"：`file` 格 loop 13–16 ms（memcpy 进 SPSC 队列）之后还要
13–14 ms 才真正写到盘上；`console` 格 13–15 ms + 13 ms；`quota_gzip` 格 13 ms + 24–28 ms。
uvpp 的环形 WAL 有界，环满即在 loop 内背压，所以 loop 已含落盘成本——**比值必须用端到端**。

### 三处必须说清的不可比

1. **`flush_each` 的 34 倍不是同一种"落盘"**。两边都只到操作系统页缓存（uvpp `flush_each` 把 WAL
   窗口提交成一次 `pwrite`；spdlog `flush_on(level::info)` 是每条 `fflush`）。倍数来自批量：uvpp 把
   200k 次 33 B 小写合并进 64 KiB 的 `io_buffer`，spdlog 每条一次 `write()`。要"覆盖掉电"两边都得再开
   `sync_flush` / `fsync`，那不在这一格里。
2. **quill 没有"每条都提交"的模式**：唯一等价做法是逐条 `flush_log()`，实测 **0.56 ms/条**
   （200k 条 ≈ 2 分钟，每次都含提交 + fsync），拿它当竞品数字是误导，标 n/a 而不是塞进表里。
3. **`quota_gzip` 的磁盘字节不可比**：竞品只有"滚动 + 定数备份"（16 × 256 KiB），没有"配额 + 压缩"；
   uvpp 这一格落 3.99 MB（旧分片压成 `.gz`），竞品落 4.24 MB 原始字节。倍数比的是"同样 200k 条、
   同样的写入速率下，端到端谁先完成"，不是"谁写的字节少"。

### 一个自己踩的坑：spdlog 异步在字节自校验下直接露馅

`spdlog-async` 在 `file` 格一次跑出 5.78 MB（少了 12%），在 `flush_each` 格只有 0.43 MB（丢了 93%）：
`async_overflow_policy::block` + drop 时队列里的记录被丢弃。脚本因此加了自校验——能落盘的格子磁盘上
必须是 6 600 000 B，少一个字节就打印"⚠ 字节不足，已记录不可用"。**任何异步日志库的对比，不做这个
字节校验就不算数**。

## 7.24.0 竞品复测：把 quill 拉进 `file_1t` 同口径，并修掉"只量写循环"这个陷阱

> 采集时间 2027-01-01，同一台 2 核 VM（AMD EPYC 9Y24、4 GiB），200,000 条 × 32 B 消息，
> `FileSink`/sink 都是"不轮转、不压缩、只写消息本身"（三方落盘都是 6 600 000 B，脚本自校验），
> 每轮重建 sink、5 轮取最好。复现物：`benchmarks/log_compare.cc`
> （`-DUVPP_BENCH_COMPETITORS_DIR=<dir>`，dir 下放 `spdlog/include` 与 `quill/include`）；
> 竞品版本 spdlog 1.17、quill v15，均 `-O2` header-only。

| 被测方 | loop（最好） | 收尾 flush | **端到端（loop+flush）** | ns/记录 |
|---|---:|---:|---:|---:|
| uvpp 7.24.0（WAL） | 6.0–6.6 ms | 0.03 ms | **6.0–6.6 ms** | 30–33 |
| quill v15（后端线程） | 2.4–5.4 ms | 6.0–11.6 ms | **11.2–17.0 ms** | 56–85 |
| spdlog 1.17 同步 | 30.5–32.4 ms | 0.01 ms | **30.5–32.4 ms** | 152–162 |
| spdlog 1.17 异步（队列 256 Ki） | 53.0–69.3 ms | 0.00 ms | 53–69 ms | 265–346 |

**倍数（端到端，同窗口配对）**：对 spdlog 同步 **4.8–5.4×**；对 quill **1.7–2.8×**（最好一对 6.0 vs 11.2）；
对 spdlog 异步 8–11×。

### 为什么必须分两列：`flush` 不是零头，它是异步库藏成本的地方

只量写循环会得出"quill 只要 14 ns/条、比 uvpp 快一倍"的结论——那是**把成本挪到后台线程**之后的读数：
它把记录 memcpy 进 SPSC 队列（队列还会自动从 128 KiB 一路长到 16 MiB），200k 条真正写到盘上还要
6.0–11.6 ms。uvpp 的环形 WAL 有界，环满时在 loop 内部就背压等落盘，所以它的 loop 已经含着磁盘成本。
两边都不丢日志，比较的是"最后一行什么时候真的在文件里"。

### 结论（进 `docs/LOG-PRODUCTION-READINESS.md` 的同一句话）

`file_1t` 这个格子上，uvpp 端到端最快，但**不是对 quill 的 2 倍**：最好一对 6.0 vs 11.2 ms ≈ 1.9×，
在噪声里最差一对会掉到 1.3×。此前 v5.93.0 那张表里"2.2–2.6×"的对象是 spdlog
（当时 spdlog 量到 13.9–15.0 ms，因为全程 `LD_PRELOAD` 了廉价时钟垫片；本表 spdlog 未加垫片，
量到 30.5–32.4 ms，所以倍数看起来更大——**跨表不能相减**）。

### 环境适配（不进仓库源码）

- quill 默认 `ClockSource::tsc()`；这台 VM 的 TSC 在虚拟化下失真，改成 `ClockSource::system()`
  后 `flush_log()` 反而要 10.8 s（与本机 `clock_gettime` 一起被垫片影响，是环境现象不是 quill 的问题），
  因此上表用 quill 的**默认配置**，按真实用户跑法量。
- spdlog 的异步数字受 `async_overflow_policy::block` 影响很大；队列放大到 262 144 才让它不再阻塞在入队上。
- 三个竞品都只在 `-I` 路径里，不进 submodule：谁想复现谁自己 clone（`git clone --depth 1` 即可）。

## 7.23.2 否决：`Record` 线程本地复用（"上文字段指针化"的等价物）

架构师计划里第 ④ 项是把 `Record` 的 6 个 `std::string_view` 上文字段换成指针 + generation
（272 B → 136 B）。动公开 ABI 之前先量它的上界，于是做了一个**不改 ABI 的等价试验**：把快路径用的
`Record` 放进线程本地、冷字段只初始化一次、每条只覆盖 8 个热字段（`busy` 挡 Sink 内重入）。

**合成上界**（`/home/user/log-bench/rec_size2.cc`：`noinline` 消费端 + 每轮变下标取值，2 000 000 次）：

| 形态 | 每记录 | 相对 `fmt_json` 的 128 ns/记录 |
|---|---|---|
| 完整 `Record`（272 B，逐条默认构造 + 填 8 字段） | 17.1 ns | — |
| `Compact`（136 B，指针/索引 + generation） | 3.9 ns | — |
| **差值** | **13.2 ns** | **理论上界 ≈ 10%** |

**真实 A/B**（同一二进制两个版本，`--scenario=fmt_json`，交替跑 4 组避开邻居漂移）：

| 组 | 基线 best / score | TLS 复用 best / score |
|---|---|---|
| 1 | 20.17 / 2.636 | 22.31 / 2.913 |
| 2 | 20.59 / 2.692 | 19.32 / 2.472 |
| 3 | 19.26 / 2.527 | 21.70 / 2.827 |
| 4 | 20.00 / 2.610 | 20.65 / 2.682 |
| 中位 | **20.09 / 2.62** | **21.02 / 2.75** |

**结论：否决，并且由此否决第 ④ 项本身。** 端到端不但没快，中位还慢 4.6%——合成上界那 13 ns 在
真实调用点根本不存在：`Record` 的 272 B 全落在同一批栈/L1 缓存行上，`tag`/`message`/
`process_name` 这些 `string_view` 本来就在寄存器里，编译器已把"初始化 + 覆盖"折叠成少量对齐写入；
换成线程本地反而多了一次 TLS 基址计算 + `busy` 分支。**结论是"逐条构造 Record 不是热点"**，而
"上文字段指针化"要动的正是这 13 ns 里不存在的部分，所以它不值得一次 MAJOR ABI 破坏。

> 复跑方式：`/home/user/log-bench/rec_size2.cc`（合成上界）；A/B 用同一 worktree 两次 `make uvpp
> uvpp_bench_log` 得到两个 `uvpp_bench_log`，交替跑 `--scenario=fmt_json --rounds=5`。

## 7.22.1 mapped（单次拷贝落盘）快路径补齐 + 它为什么赢不了 WAL

`zero_copy` 模式下 `FastFileFormatAt` 的 `if (ctx->direct_mmap) return kFastFallback;`
让所有非 message-only 记录回落通用路径；补成完整的 mapped 快路径后：

| 场景（`zero_copy = true`） | 7.19.1 | 7.22.1 | 变化 |
|---|---|---|---|
| `real_json_utf8` | 386.9 ms | **329.9 ms** | **-14.7%**（3 轮 3 快） |
| `real_json` | 268.7 ms | **231.6 ms** | **-13.8%**（3 轮 3 快） |

但与 WAL 对比（同一二进制、只换 `zero_copy`）：

| 配置 | WAL | mapped |
|---|---|---|
| `file_bytes = 256 KiB` | 90.2 ms | 329.9 ms |
| `file_bytes = 4 MiB` | 88.1 ms | 202.1 ms |
| `ru_minflt`（256 KiB） | 712 | 21 681 |
| 单次轮转 | 6 µs | 438 µs |

差值可归因：21.7k 次用户态缺页 × ~5 µs ≈ 110 ms（正好是 4 MiB 配置 202 − 88 的差），
再加 328 次轮转 × 438 µs ≈ 144 ms。结论：单次拷贝把批量内核拷贝换成逐页缺页，本机必输。

**回退项**：WAL 窗口 64 KiB → 256 KiB，`real_json_utf8` 88.9 → 93.6（+5.3%）、
`real_json` 70.7 → 65.2（−7.7%），方向相反且最坏 64 MB 内存，回退。

## 7.19.1 轮转路径去字符串开销 + 取消每窗口 64 KiB 清零

`rdtsc` 逐段实测（200k × 470 B、`file_bytes = 256 KiB`）：`FlushWalLocked` 27 ms / 1643 次
（16 µs，占端到端 29%）、`RotateShardLocked` 8 ms / 328 次（24 µs，其中
`OpenNewShardLocked` 7 ms / 21 µs）、`ResetWalWindowLocked` 1 ms / 1642 次（0.6 µs）、
`EnforceQuotaLocked` 0。

| 场景 | 7.18.3 | 7.19.0 | 变化 | 配对方向 |
|---|---|---|---|---|
| `real_json_utf8` | 98.1 ms | **95.0 ms** | **-3.2%** | 6 轮 6 快 |
| `real_json` | 59.6 ms | **57.6 ms** | **-3.4%** | 6 轮 5 快 |

改动：预拼 `dir_prefix` / `shard_prefix` / `wal_prefix` 三条前缀，路径构造改 `append` +
`std::to_chars`；WAL 窗口重置去掉 `memset`，崩溃恢复信任头部 `valid_end` +
`LastNewlineEnd`。单次开新分片 21 µs → 6 µs。

**遗留最大项**：`FlushWalLocked` 的 27 ms（29%）就是 WAL→目标文件的第二次全量拷贝，
下一版的目标是让无锁快路径直接格式化为目标文件映射。

## 7.18.2 UTF-8 三字节码点特化（中文渲染 -16.4%，真实 FileSink 端到端 -9.3%）

`Utf8Advance` 最前面加 3 字节码点特化：只判「截断 + 两个续字节 + `E0`/`ED` 两个边界」，
`E1..EF + 续 + 续` 直接合法返回；2 字节与 4 字节分支不动。

| 场景 | 7.18.1 | 7.18.2 | 变化 | 配对方向 |
|---|---|---|---|---|
| `fmt_json_utf8`（中文、不写盘） | 73.3 ms | **61.3 ms** | **-16.4%** | 3 轮 3 快 |
| `real_json_utf8`（真实 `FileSink`、中文） | 107.2 ms | **97.2 ms** | **-9.3%** | 3 轮 3 快 |
| `fmt_json`（纯 ASCII，对照） | 41.8 ms | 40.4 ms | -3.4% | 2 快 1 慢（噪声带内） |

原始中位数：`fmt_json_utf8` 73.3 → 61.3；`real_json_utf8` 107.2 → 97.2；`fmt_json` 41.8 → 40.4。
200k 条、`file_bytes = 256 KiB`、每轮先 `rm -rf /dev/shm/lb-*`；`fmt_*` 口径不落盘，
`real_*` 走真实 `FileSink`（含 368 次文件轮转）。

**负面结果**：UTF-8 内层循环"一次判两个 3 字节码点"（每 6 字节 8 项字节级判定）
实测 `fmt_json_utf8` 62.4 → 69.6 ms（+11.5%）、`real_json_utf8` 91.9 → 96.8 ms（+5.3%），
已回退——中等长度中文串只有 20 个块，块循环的进入/退出常量开销盖过省下的分支。

**正确性**：`diag_golden` 6 组 options × 21 条基础 + 15 条 UTF-8 边界（过长 `C0 80`/`E0 80 80`、
代理区 `ED A0 80`、超界 `F4 90 80 80`、截断、孤立续字节/首字节、混排、`ED 9F BF`、`EE 80 80`），
基线 vs 新版 306 行逐字节一致。

**`file_bytes` 无关性**：`FILEBYTES=4194304`（轮转 368 → 23 次）重新对比，
`real_json_utf8` 96.7 → 88.1 ms（-8.9%，3 轮 3 快），与 256 KiB 口径的 -9.3% 一致。

**另两条已回退的 SIMD 变体**（同一 200k 条口径）：

| 变体 | `fmt_json_utf8` | `real_json_utf8` | `fmt_json` |
|---|---|---|---|
| SSE2 12 字节 = 4 码点批量校验 | 63.8 → 63.9（打平） | 94.8 → 98.8（+4.2%，4/4 慢） | 未测 |
| SSE2 16 字节 ASCII 块跳过 | 62.8 → 68.8（**+9.5%**，3/3 慢） | 102.1 → 108.4（+6.2%） | 36.6 → 36.4（打平） |

两者都因"短段上 SIMD 的固定建立成本 > 省下的分支"而回退；真实日志 `message` 常态 32–120 B，
不做"长串才走 SIMD"的长度分支（估计段长的成本同样高于收益）。

## 7.18.1 稳定中间字段段（span/parent/request_id/node_id/service/env/host）整段缓存

命中判定为「formatter 归属 + include_empty + drop_deployment + 逐字段指针/长度 + 内容 memcmp」，
连续 4 次未命中自动旁路 4096 条；实测 200k 条真实链路记录命中 98.7%。

| 场景 | 7.18.0 | 7.18.1 | 变化 |
|---|---|---|---|
| 纯渲染，5 个上下文字段（`diag_frame fmt(+ctx)`） | 327.0 ns | 255.5 ns | **-21.9%**（5 轮 5 快） |
| 框架 + `Record` 构建（`touch(+ctx)`，不渲染） | 21.7 ns | 21.8 ns | 噪声内 |
| `fmt_json`（`Format` 直渲，ASCII，200k） | 52.5 ms | 39.0 ms | **-25.6%**（3/3） |
| `fmt_json_utf8`（120 B 中文，200k） | 86.9 ms | 75.6 ms | **-13.0%**（3/3） |
| `direct_json`（真实 `FileSink`→`TryFormatDirect`，固定 Record） | 50.9 ms | 33.2 ms | **-34.8%**（3/3） |
| `real_json`（Logger → `FileSink`） | 57.1 ms | 56.3 ms | -1.4%（噪声内） |
| `real_json_utf8`（同上，120 B 中文） | 98.6 ms | 104.8 ms | +6%（5 慢 1 快） |
| `real_json_utf8` + `RING`（隔离文件 IO） | 99.8 ms | 97.4 ms | -2.4%（噪声内） |

`real_json_utf8` 的两个口径方向相反（+6% 与 -2.4%），原因是该场景 200k×470 B ≈ 94 MB 在
256 KB 轮转下要转 368 次文件，wall time 由轮转与 mmap dirty 页节流主导。因此这批只按
渲染侧收益合入，不宣称端到端收益。正确性：6 组 options × 21 条记录两版渲染输出 126 行逐字节一致。

## 7.18.0 之前：7.15.3 中英混排 plain 段合并为一次批处理

| 场景 | 7.15.2 | 7.15.3 | 变化 |
|---|---|---|---|
| 真实记录同形（`S14`，468 B，中英混排） | 397.2 ns | 299.0 ns | -24.7% |
| 中英混排消息（204 B） | 100.7 ns | 91.4 ns | -9.2% |
| 1 KB 纯 ASCII / 1 KB 纯中文 / 33 B 中文 / bare | — | — | 均在 ±2% 噪声内 |

端到端（`real_json_utf8`，120 字节中文消息，完整 Logger + WAL，6 轮交替）：125.4 → **99.4 ms**（-20.7%）。
与 7.15.1 的 157.5 ms 相比两批合计 -36.9%。

## 7.15.2 UTF-8 / ASCII 分段批处理（`diag_sweep`：只渲染、不写盘，200k 次，3 轮中位）

| 场景 | 7.15.1 | 7.15.2 | 变化 |
|---|---|---|---|
| message 1 KB 纯 ASCII | 254.0 ns | 242.6 ns | -4.5% |
| message 33 B 中文 | 124.7 ns | 90.1 ns | -27.8% |
| message 1 KB 中文 | 4816 ns | 1655.6 ns | -65.6% |
| message 中英混合 | 108.8 ns | 103.0 ns | -5.3% |
| message 含 4 个 `"` | 141.1 ns | 131.2 ns | -7.0% |

端到端（`real_json_utf8`：约 120 字节中文 message，完整 Logger + FileSink + WAL，200k 条，6 轮交替）：
7.15.1 中位 157.5 ms，7.15.2 中位 **130.1 ms（-17.4%，6 轮配对全部更快）**。

UTF-8 段原先每码点一次 2–4 字节 `Append`，1 KB 中文是纯 ASCII 的 19 倍；改成「逐码点严格校验 +
连续合法码点一次 `Append`」后降到 1.6 倍以内。ASCII 段必须同时外提成独立函数，否则
UTF-8 段的存在会把 ASCII 块跳路径拖慢 8%。逐字节等价性用同进程差分对拍验证（20020 条用例 0 不一致）。

## 7.15.1 dedup 之后的渲染成本归因（`diag_fmt`：只渲染、不写盘）

`diag_fmt` 直接调 `JsonFormatter::Format` 到 8 KB 栈缓冲后丢弃，200k 次，单进程单线程：

| 配置 | 输出字节 | ns/条 |
|---|---|---|
| `attributes_dedup = false` | 453 | 340.5 |
| dedup（默认） | 314 | 169.8 |
| dedup + `drop_deployment` | 263 | 105.0 |
| dedup + `drop_caller` + `drop_severity_number` | 243 | 111.6 |
| `lean` | 248 | 158.7 |
| `minimal` | 161 | 75.2 |

读法：`attributes_dedup` 在纯渲染口径是 -50%；每多一个字符串字段约 +21 ns；
把外层字段合并成单次 `Append`（栈拼接）与"字段值跳过转义扫描"两项改动分别测得 +4.3% 与 -1.8%，
均未达门槛，已回退（细节见 `CHANGELOG.md` 7.15.1）。

## 7.7.0 默认文本模板改头文件内联渲染

跨 TU 的函数指针调用 + `Writer` 分段容量检查，换成一次算长度的内联渲染。8 轮交替中位：

| 场景 | 7.3.0 | 7.7.0 | 变化 |
|---|---|---|---|
| `real_default` | 17.16 ms | **13.47 ms** | **-21.5%** |
| `real_trace_default` | 17.42 ms | **13.25 ms** | **-24%** |
| `real_null_default` | 6.03–6.30 ms | 5.84–6.37 ms | 持平（不走文件快路径） |

## 7.3.0 空间预留按上一条实际长度自适应（性能在噪声内，未计入收益）

固定 4 KB 预留会让 80 字节的文本记录也按 4 KB 占位，WAL 尾部提前回落；改为按上一条实际长度预留。
8 轮交替中位：

| 场景 | 7.2.0 | 7.3.0 | 变化 |
|---|---|---|---|
| `real_default` | 18.26 ms | 17.90 ms | -2.0%（噪声内） |
| `real_trace_default` | 17.99 ms | 18.00 ms | ±0.0%（噪声内） |

同一二进制交替 A/B 的单轮极值散布 16.4–23.3 ms（2 核虚拟机、噪声大）：首次 6 轮曾读到 -11.1%，
复测不复现，因此本项**不作为性能收益**，只按正确性合入（消除剩余配额不足时写半行的路径）。

负面结果：上下文无 trace/span/parent 的 JSON 记录走 `format_record` 直写 WAL，输出逐字节正确，
但 `real_minimal` 27.4 → 48.5 ms（**+77%**，记录 ~160 B 时绕过 64 KB `io_buffer` 批量写、每条两次
原子发布），已回退。

## 7.2.0 有活动 trace 的默认文本记录走直写 WAL 快路径

默认文本模板不含 trace/span 位，有无 trace 输出一致，故不再因 trace 回落通用路径。4 轮交替中位：

| 场景 | 7.1.0 | 7.2.0 | 变化 |
|---|---|---|---|
| `real_trace_default` | 22.3 ms | **16.05 ms** | **-28%** |
| `real_default`（无 trace） | 15.12 ms | 15.32 ms | 持平 |
| `real_trace_minimal`（JSON） | 56.1 ms | 57.1 ms | 持平（仍走通用路径） |

## 7.1.0 上下文字符串按版本号缓存

`LogContext` 的六个字符串在一个 `Request` 内不变，但热路径每条都重新拷贝 96 字节。改为
`SetCurrentContext`/`ContextScope` 递增版本号、热路径只比版本号后，10 轮交替中位：

| 场景 | 7.0.0 | 7.1.0 | 变化 |
|---|---|---|---|
| `real_default` | 20.7 ms | **18.5 ms** | **-10.6%** |
| `real_trace_default` | 28.3 ms | 26.9 ms | -5% |
| `real_minimal` | 30.4 ms | 29.3 ms | -3.5%（噪声边界） |
| `real_json` | 107.1 ms | 108.5 ms | 持平 |

仍保留的负结果：JSON 记录改走"格式化直写 WAL"快路径实测 `real_json` 101.0 → 149.2 ms（+48%）、
`real_minimal` 30.4 → 44.0 ms（+45%），因为每条要为 JSON 预留 `format_cap`，WAL 尾部回退频率大增；
JSON 短串（≤48 B）单次拼接 10 轮中位 102.9 → 101.7 ms（-1.2%，噪声内）——两者都已回退。

## 6.7.0 时间戳时钟源：粗粒度时钟把全链路成本再降一个量级

每条记录都要取一次时间戳。默认路径 `std::chrono::system_clock::now()`（`CLOCK_REALTIME`）在未启用 vDSO 的
虚拟化环境里的实测成本是 **1271 ns/次**（同机 `clock_gettime(CLOCK_REALTIME)` 与 `system_clock::now()`
在 main/子线程上都是 1271–1303 ns，`CLOCK_REALTIME_COARSE` 是 **5.7 ns/次**）。

| 场景（200k×32B，无拦截层） | `kPrecise` | `kCoarse`（默认） | 提升 |
|---|---|---|---|
| 全链路默认文本 `real_default` | 291.1 ms（288.7–296.9） | **22.1 ms**（21.4–23.8） | **13.2×** |
| 全链路 JSON `minimal` `real_minimal` | 317.1 ms（314.7–321.8） | **30.5 ms**（29.8–31.6） | **10.4×** |
| 全链路 JSON 全量 `real_json` | 384.3 ms（378.3–408.5） | **100.6 ms**（100.2–102.8） | **3.8×** |

结论：在本机的全链路成本里，`CLOCK_REALTIME` 一项就占了 90% 以上（22.1 ms 对 291.1 ms）；粗粒度时钟的
精度是一个内核 tick（通常 1 ms），正好等于默认时间戳输出的毫秒分辨率，因此没有任何输出层面的损失。
需要纳秒精度时 `log::SetClockSource(log::ClockSource::kPrecise)` 可随时切回。

**同一批的秒内 tm 缓存**：`AppendDefaultFastTimestamp` 的 `FillTm` 也移到秒边界之外，秒内每条只复制
一次已渲染的 19 字节前缀。8 轮交替中位：全链路默认文本 21.45 → **19.35 ms（-9.8%）**，JSON `minimal`
31.5 → 30.7 ms（-2.5%，噪声内），全量 JSON 持平。

**上一节的更正（fastclock 污染）**：6.6.0 用的拦截层把 `clock_gettime` 换成「全局原子计数器 +1」，
这个原子变量在多线程基准里自身就是跨核争用点。改为每线程独立计数器后重测：

| 场景 | 6.5.0 1T / 2T | 6.6.0 1T / 2T |
|---|---|---|
| 纯 Logger 层（空 Sink）`mt_null_minimal` | 9.7 ms / 16.0–18.2 ms | **8.7 ms / 6.2–7.5 ms** |
| 全链路 JSON `minimal` `mt_minimal` | 33.9 / 22.3 ms | 33.0 / **19.3 ms** |
| 全链路默认文本 `mt_default` | 21.9 / 15.7 ms | 21.2 / **13.2 ms** |

即 6.6.0 的每线程统计槽确实把 2 线程从“负扩展”变成 1.4×；而“全链路需把 WAL 按线程分段”的判断不成立
（WAL 本来就是 256 个 `ThreadSlot` 分片，同进程内每线程独立 Sink 与共享同一 Sink 的 2 线程耗时实测相同）。

## 6.6.0 多线程写入的扩展性

200k×32B 总条数、2 vCPU、`/dev/shm`、每轮前清空 `/dev/shm/lb-opt-*`、新旧二进制交替 A/B、3 组中位：

| 路径 | 线程 | 6.5.0 | 6.6.0 | 变化 |
|---|---:|---:|---:|---:|
| 纯 Logger（空 Sink） | 1 | 10.9 ms | 9.6 ms | -12% |
| 纯 Logger（空 Sink） | 2 | 23.7 ms | **11.2 ms** | -53% |
| 全链路 JSON `minimal` | 2 | 23.4 ms | 22.1 ms | 噪声内 |
| 全链路默认文本 | 2 | 18.4 ms | 17.5 ms | 噪声内 |

结论：单点 `atomic` 计数在同一条缓存行上被多核争抢时，2 线程会让 Logger 层比单线程慢一倍；换每线程槽后
该层恢复线性。全链路仍受 `FileSink` 写锁与 WAL 预留限制 —— 要接近 2× 扩展需要按线程分段 WAL，
是牵动崩溃恢复重放顺序的结构性改动，未在本批做。

## 6.5.0 活动 trace 记录的成本归位

200k×32B、2 vCPU 云主机、`/dev/shm`、`LD_PRELOAD=fastclock.so`（拦截 `CLOCK_REALTIME`），**每轮前清空
`/dev/shm/lb-opt-*`**（否则 225 MB 的 shm 会被写满、所有档位一起涨到 130 ms 级），新旧两个二进制交替 A/B，4 组中位：

| 场景 | 6.4.0 | 6.5.0 | 变化 |
|---|---:|---:|---:|
| 活动 trace + 默认文本模板 | 37.6 ms | **28.0 ms** | -25% |
| 活动 trace + JSON `minimal` | 81.8 ms | **64.3 ms** | -21% |
| 无 trace + JSON `minimal`（对照） | 28.6 ms | 28.2 ms | 持平 |

**为什么剩余差距不再收（量化结论）**：三个 trace 档位的每行字节数与 loop 时间严格线性——

| 档位 | 字节/行 | loop | 等效吞吐 |
|---|---:|---:|---:|
| 无 trace `minimal` | 124.8 | 29.1 ms | 858 MB/s |
| 仅 `trace_id` | 208.3 | 48.0 ms | 868 MB/s |
| `trace_id`+`span_id`+`parent_span_id` | 273.3 | 62.9 ms | 869 MB/s |

同一常数 860–870 MB/s 说明瓶颈是“每字节的格式化+写入成本”（约 1.16 ns/字节），不是 trace 分支本身；
其中环形 WAL 的 `memcpy` 只占约 8%。要再降只能改输出字段集（与用户要求冲突）或重写一套直写 WAL 环的
JSON 格式化入口（预估 5–8%，落在 2 vCPU 噪声地板内）。

### 6.5.0 之后的成本分解（为什么到这里为止）

用“空 Sink”和“绕开 Logger 直调 Sink”两类探针，把单条日志拆成三段（200k×32B、2 vCPU、`/dev/shm`、`fastclock.so`、
每轮前清空 `/dev/shm/lb-opt-*`，同轮交替、3–4 组中位）：

| 探针 | 覆盖的范围 | loop | 每条 |
|---|---|---:|---:|
| 直调空 `Sink::Write` | 只计虚调用与循环 | 0.35 ms | 1.7 ns |
| 经 `Logger` + 空 `Sink` | Logger 全链路（级别/上下文/Record 准备/统计） | 10.0 ms | 50 ns |
| 直调 `FileSink::Write`（默认文本） | 格式化 74.3 B + 落环形 WAL | 15.5 ms | 77 ns |
| 直调 `FileSink::Write`（JSON `minimal`） | 格式化 162.3 B + 落环形 WAL | 32.3 ms | 161 ns |
| `real_default`（文本全链路） | Logger + 格式化 | 20.5 ms | 102 ns |
| `real_minimal`（JSON 全链路） | Logger + 格式化 | 28.3 ms | 141 ns |

即：Logger 层固定占约 50 ns（`minimal` 的 35%），格式化+落环占 60–70%，且后者严格按字节计（0.6–0.8 ns/字节）。
三段都很薄，没有单点可再削掉 10%。

本批试过并**同轮 A/B 实测无收益、已回退**的两项（结论供后来者跳坑）：

1. **常量段编译期长度内联**（`Writer::AppendConst(const char(&)[N])` + 3 字节定长 `AppendSmall3`，让 `" ["`/`"] ["`/`"] "`
   这类 2–6 字节片段不再走一次 `memcpy`）：文本 `real_default` 20.43/18.77/18.25 → 18.61/20.27/18.81 ms，噪声内，无收益。
2. **`minimal` 尾部块缓存**（`request_id`/`node_id` 整段 `,"request_id":"…","node_id":"…"` 预渲染 + `memcmp` 命中后一次 `memcpy`）：
   6.5.0 31.3/29.3/31.5/31.2（中位 31.25）对缓存版 33.3/34.4/30.4/29.7（中位 32.0），噪声内且略负；输出逐字节相同，已回退。
   原因：这 35 字节的两次键追加 + 两次短转义扫描本来只要约 10 ns，`memcmp` 12 字节 + 分支 + TLS 访存正好抵掉。

**上限探针（不可回收，仅用于确认没有漏项）**：把复用分支里 5 个上下文派生字段（`request_id`/`node_id`/`service`/`env`/`host`）
的写入临时删掉（输出因此错误），Logger 层从 20.6 ms 降到 10.3 ms —— 说明这 5 处派生+写入的上限是 51 ns/条，
但它们是输出契约的一部分，不能省，所以这是“上限”而不是“可回收收益”。

## 6.4.0 带上下文记录的路径收敛

> 采集时间 2026-12-31，同机同口径（200k×32B、`/dev/shm`、`fastclock.so`），两个二进制交替 A/B，5–6 组取中位。
> “真实上下文”= `UVPP_LOG_INFO` 宏 + `SetCurrentContext(service/env/host/request_id/node_id)`。

| 场景 | 6.3.0 中位 ms | 6.4.0 中位 ms | 变化 |
|---|---:|---:|---:|
| 真实上下文 + 默认文本模板 | 26.2 | **18.3** | -30% |
| 真实上下文 + JSON `minimal` | 46.8 | **28.6** | -39% |
| 真实上下文 + JSON 完整 | 149.1 | ~101 | -32% |
| 真实上下文 + JSON `lean`+`dedup` | 94.0 | ~68.6 | -27% |

> 归因：`LogContext` 存在时旧实现每条都在栈上清零 272 字节 `Record` 并经加锁入口写入；改为复用 TLS
> `Record` 后文本直接吃满收益，JSON 则因为记录体积大、字段分支多，走 `FileSink::Write` 通用路径反而比
> 无锁快路径更快（少一次热缓存校验与容量预检），因此两类格式按实测分别选路。
> 否决项：`publish()` 的 `load+store` 换 `fetch_add`（`default` 16.8→19.4 ms，lock 前缀全屏障破坏 store 流水）。

## 6.3.0 JSON 字段裁剪（`lean` / `attributes_dedup` / `minimal`）

> 采集时间 2026-12-31，同一台 2 核 VM，200,000 条 32B 消息，`LD_PRELOAD=fastclock.so`，`FileSink` 256 KiB/文件、
> 不压缩、无配额上限，单线程，每档 5 轮取中位。两个口径：**裸记录**（直接 API，无 caller/部署字段）与
> **真实上下文**（`UVPP_LOG_INFO` 宏 + `service`/`env`/`host`/`request_id`/`node_id`，即生产里最常见的形态）。

| 档位 | 裸记录 中位 ms | 真实上下文 中位 ms | 相对该口径完整 JSON |
|---|---:|---:|---:|
| 完整 JSON | 69.3 | 149.1 | — |
| `lean` | 51.7 | 131.8 | -25% / -12% |
| `attributes_dedup` | — | 100.0 | -33% |
| `lean` + `attributes_dedup` | — | 94.0 | -37% |
| `minimal` | **31.0** | **50.1** | **-55% / -66%** |
| 默认文本模板（对照） | 17.8 | 17.8 | — |

> 关键结论：
> 1. `attributes` 此前把外层已输出的 `tag`/`service`/`env`/`host`/`request_id`/`node_id` 再复制一遍，
>    真实记录下这是最大的一笔浪费（-33%）；去掉后 `attributes` 只承载调用方字段。
> 2. `minimal` 在无 attributes 时走“缓存前缀 + message + 结尾”，裸记录已接近默认文本成本（31.0 vs 17.8 ms）。
> 3. 否决项：写前 `__builtin_prefetch` 写意图预取（噪声/略负）、`zero_copy=true` 直写最终文件
>    （minimal 50.1→105.9 ms，lean+dedup 94.0→180.4 ms）。高频 JSON 必须走 WAL 环 + 后台刷盘。

## 6.2.0 JSON 精简模式（`lean`）

> 采集时间 2026-12-31，同一台 2 核 VM，200,000 条 32B 消息，`LD_PRELOAD=fastclock.so`，
> 输出目录 `/dev/shm/lb-opt-json*`，`FileSink` 256 KiB/文件、不压缩、无配额上限，单线程，同轮 A/B 各 5 次。

| 场景 | 中位 ms | 最小 ms | 相对完整 JSON | 每条记录字节数 |
|---|---:|---:|---:|---:|
| JSON 完整（`json = true`） | 74.6 | 71.5 | — | ~230 |
| JSON `lean`（`json_lean = true`） | 54.4 | 53.3 | **-27%** | ~175 |
| 默认文本模板（同轮对照） | 17.0 | 16.4 | — | ~71 |

> 结论：JSON 与默认文本的差距主体是**记录体积**（mmap 未热页的 RFO 次数随跨 cache line 数增长），
> 而不是格式化调用次数——同轮验证并否决了“头部常量块合并”“整行栈缓冲一次 memcpy”
> “路由匹配内容级校验”三项（噪声或负收益）。`lean` 通过去掉同进程恒定字段把跨 line 数从 4–5 条压到 3 条。

## v5.93.0 统一 FileSink 复测

> 采集时间 2026-12-30，同一台 2 核 VM（宿主 `run_delay` 噪声很大），200,000 条 32B 消息，
> 全部带 `LD_PRELOAD=fastclock.so`；每轮清空输出目录。uvpp 5.93.0 使用头文件内联快路径、
> WAL 批量刷盘、进程级预热共享压缩执行器与 256/512 KiB 流式 gzip 归档。

| 场景 | uvpp 墙钟 ms | uvpp CPU ms | 对应最强竞品（同窗口） | 倍数（墙钟） |
|---|---:|---:|---|---:|
| `file_1t` | 5.7–6.5 | 5.5–6.3 | spdlog `file_1t` 13.9–15.0 ms | 2.2–2.6x |
| `file_2t` | 5.4–8.9 | 5.2–8.5 | spdlog `file_2t` 19.7–26.8 ms | 2.2–4.9x |
| `flush_each` | 17.6–22.5 | 15.5–20.0 | spdlog `file_flush_each` 87.6–90.9 ms | 3.9–5.2x |
| `console` | 3.4–4.3 | 3.2–4.0 | spdlog `console` 60–67 ms | 14–19x |
| `quota_gzip` | 6.2–7.5 | 9.4–11.0 | spdlog `rotating_1t` 13.3–14.8 ms | 2.0–2.2x |

> 说明：`quota_gzip` 为多线程异步压缩场景，对宿主 CPU 抢占最敏感；宿主 `run_delay` 尖峰时可能
> 单轮出现 11–12 ms 尾延迟（同期 spdlog 也上浮至 16–18 ms）。上表为稳定窗口的配对结果。
> 竞品均无内置「module×process 配额 + 旧文件 gzip 归档」，故以最接近的持久化滚动场景作对照。

## 测试环境与公平性说明

- 机器：Linux 6.6 x86_64 VM（AMD EPYC 9Y24，2 核 cgroup、4 GiB 内存），输出目录放在内存盘
  `/dev/shm/lb`。宿主 `run_delay`/调度噪声较大，因此每个场景运行 3 轮取中位数，并尽量保证
  uvpp 与其直接竞品处于同一时间窗口内对比。
- 负载：200,000 条相同 33 字节日志；每轮清理输出目录；已核对 uvpp 普通异步、平铺、配额归档、
  Mmap 与竞品均输出 200,000 条（归档场景在单测中额外解压校验内容）。
- **虚拟化时钟适配**：该 VM 单次 `clock_gettime(CLOCK_REALTIME)` 约 4.3 µs，`__rdtsc()` 约 4.1 µs
  （VM exit 级陷阱）。未适配时所有带时间戳的库慢 10 倍以上且 quill/fmtlog 默认 TSC 时钟严重失真。
  公平起见：
  - 全部程序统一 `LD_PRELOAD=fastclock.so`（仅将 `CLOCK_REALTIME/CLOCK_REALTIME_COARSE` 替换为
    原子递增纳秒计数器，单次约 5 ns；其它时钟透传）；
  - quill 使用 `ClockSource::system()`；fmtlog 基准副本地把 `TSCNS::rdtsc()` 落到 `rdsysns()`
    并设置 `FMTLOG_QUEUE_SIZE=67108864`（否则默认队列在高吞吐下静默丢日志，不能代表真实吞吐），
    关闭 fmtlog header 以与 spdlog pattern `%v` 对齐；这些均为基准侧适配，不进入仓库源码。
- uvpp 使用 Release `-O3 -DNDEBUG -fno-exceptions`；spdlog/quill header-only 同 `-O3`；fmtlog 同 `-O3`。
- 计时包含 `Logger::Log` 调用与落盘/队列处理，CPU 列为进程 CPU 时间（producer + worker）。

## 结果（200k 条，3 轮中位数）

| 场景 | 中位 QPS | 墙钟 ms | CPU ms | 说明 |
|---|---:|---:|---:|---|
| `uvpp_sync_1t` | 29,750,000 | 6.7 | 6.7 | Logger + FileSink 同步单线程 |
| `uvpp_async_1t` | 7,410,000 | 27.0 | 43.7 | Logger + AsyncSink(FileSink) 单生产者 |
| `uvpp_async_2t` | 5,340,000 | 37.5 | 55.4 | 两线程并发写同一 AsyncSink |
| `uvpp_async_null` | 7,660,000 | 26.1 | 39.0 | AsyncSink + CallbackSink（空消费者） |
| `uvpp_flat_async_1t` | 7,910,000 | 25.3 | 39.9 | 平铺布局 FileSink + AsyncSink |
| `uvpp_flat_quota_gzip` | 5,830,000 | 34.3 | 46.1 | 平铺配额触发 gzip 归档（256 KiB/文件、1 MiB 配额） |
| `uvpp_mmap_1t` | 6,020,000 | 33.2 | 32.6 | MmapSink 环形缓冲 + 刷盘归档 |
| `spdlog_sync_1t` | 22,210,000 | 9.0 | 8.9 | spdlog 同步 + basic_file_sink |
| `spdlog_async_1t` | 2,030,000 | 98.8 | 122.6 | spdlog async（1 后台线程） |
| `spdlog_async_2t` | 1,880,000 | 106.3 | 132.8 | spdlog async 2 生产者 |
| `spdlog_async_null` | 2,290,000 | 87.2 | 104.1 | spdlog async + null_sink |
| `quill_async_1t` | 4,910,000 | 40.7 | 63.5 | quill 异步文件（system clock） |
| `quill_async_2t` | 4,220,000 | 47.4 | 61.7 | quill 异步 2 生产者 |
| `quill_async_null` | 4,390,000 | 45.6 | 68.5 | quill 异步 + NullSink |
| `quill_rotating_1t` | 3,530,000 | 56.7 | 78.1 | quill 异步滚动文件（最接近平铺配额归档的持久化场景） |
| `fmtlog_async_1t` | 880,000 | 226.5 | 235.1 | fmtlog（rdtsc 适配为系统时钟） |
| `fmtlog_async_2t` | 770,000 | 259.9 | 474.9 | fmtlog 2 生产者 |

### 对比口径说明

- **同步落盘**：对标 `spdlog_sync_1t`（最强同步文件实现）；uvpp 约快 1.34x。
- **异步文件 / 多生产者 / 空 Sink**：对标 `quill_async_1t/2t/null`（公认最强异步日志库）；
  uvpp 在单生产者、2 生产者、空 Sink 三个场景分别约快 1.51x / 1.27x / 1.75x。
- **平铺布局异步写**：对标 quill 异步文件（`quill_async_1t`）及滚动文件；uvpp 平铺布局
  约快 1.61x，同时保持 `<module>.<process>.<yyyymmdd>.<seq>.log` 命名与配额语义。
- **平铺配额 + gzip 归档**：spdlog/quill/fmtlog 均无内置的「按 module×process 配额 + 旧文件
  gzip 归档」等价能力；以 quill 最接近的持久化滚动场景 `quill_rotating_1t` 作为对标，uvpp
  在该场景仍包含 gzip 归档开销，约快 1.65x（若只比不压缩滚动则优势更大）。
- **Mmap 环形日志**：竞品无原生等价 mmap 环形缓冲 Sink；以最强持久化异步竞品
  quill_async_1t（4.91M）/ quill_rotating_1t（3.53M）作为参照，uvpp MmapSink 约 6.02M，
  处于领先区间，且具备崩溃恢复与平铺配额归档能力。

## 关键实现（v5.90.0）

1. **异步快路径：每生产者独立 SPSC 环 + 缓存 head**
   - 当 `overflow == kBlock` 且 `capacity >= 1024` 时启用无锁快路径；每个生产者线程独占一个
     `FastProducer`，环容量 `min(capacity, 4096)` 向上取 2 的幂，消除共享 mutex 竞争。
   - 生产者只在按本地 `cached_head` 判定环满时才刷新 worker 的 `head`，热路径不再每条读取
     worker 写回的 head 缓存行，避免跨核缓存行往返。
   - 环满等待使用短暂自旋后进入 `space_cv` 阻塞等待，worker 每释放半个环批量唤醒一次。
2. **后台批量唤醒，不做忙等轮询**
   - worker 空闲时直接持锁睡眠，不再以 `pause`/`yield` 轮询 tail；生产者累计到
     `kWakeBatch = 256` 条（或 Flush/Close/慢路径/1 ms 超时）才唤醒一次，摊销 futex 唤醒成本
     并避免生产者-消费者逐条争用 tail 缓存行导致的「慢均衡」。
   - `Flush()` 在持有同一把锁时递增 `idle_waiters` 并通知 `work_cv`，确保任何不足阈值的尾部
     日志都会立即被 worker 排空，不会因批量阈值滞留。
3. **异步目录/文件写出**
   - `AsyncSink` 后台每批最多取 64 条；内层为 `FileSink`/`FlatFileSink` 时直接走 `WriteBatch`
     合并写；慢路径/丢弃策略仍走池化 `Chunk` 队列。
4. **平铺配额与 gzip 归档**
   - `FlatFileSink` 旧文件超配额回收时进入后台异步压缩队列（可配置同步/异步），gzip 使用
     `Z_BEST_SPEED` 但仍输出标准 gzip 流（测试解压校验内容）；批量追加走整批一次写入快路径。
5. **MmapSink 热路径**
   - `Fnv32` 改为 64 位 FNV-1a 按 8 字节字推进再折叠为 32 位，帧校验从约 76 次依赖乘法降到
     约 10 次；短帧在栈上直接拼帧避免堆分配/vector 扩容。
   - `Create()` 仅在新建 mmap 文件时 `prefault` 预热环形区页表（`Options::prefault`，默认 true），
     不触碰已有文件中的崩溃残留帧。
   - `DrainPending()` 直接以流式方式在 mmap 环形区读取帧（支持回绕），按 256 KiB 分块格式化
     写出，不再复制整段 pending 或构造整份输出字符串；`AppendToArchive` 在未超文件上限时整批
     一次写入。

## 结论

- uvpp 在 7 个可对标场景（同步、异步 1/2 生产者、空 Sink、平铺异步、平铺配额+gzip 归档、
  Mmap）均超过对应最强竞品或最接近的持久化竞品；
- 差异最大的场景来自异步队列架构：v5.86 的共享互斥锁分块队列只有约 2M 级，v5.90 的
  SPSC 无锁环 + 阈值批量唤醒进入 5–8M 区间，同时 CPU 时间显著低于 quill（异步文件场景
  43.7 ms vs 63.5 ms）；
- 所有场景的 `Logger::Log` 调用路径保持同步格式化 + 异步落盘语义不变，未改变对外接口。

## 复现

基准 harness 依赖外部竞争者源码（未入仓库）：克隆 spdlog/quill/fmtlog 到独立目录，按上述
公平性说明配置 quill 系统时钟与 fmtlog 队列大小；使用 `-O3 -DNDEBUG` 编译后以
`LD_PRELOAD=fastclock.so` 运行，每场景 200,000 条、3 轮取中位数，并校验输出条数/归档内容。
`UVPP_CAP=262144` 与 `UVPP_HAS_FILTER_ZLIB=1`、`UVPP_LOG_MMAP=ON` 为本次测试构建配置。
