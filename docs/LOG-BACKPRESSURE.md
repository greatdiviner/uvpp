# 日志背压与失败分类

`uvpp::log` 的文件 sink 承诺"不丢日志"。这句话在这个文档里被拆成可验证的三个部分：**什么算受理**、
**慢下来时发生什么**、**什么时候会失败以及失败算在哪一列**。`FileSink::Stats` 的两个字段就是把它
读出来的窗口：`pending_bytes`（背压水位）和 `overlong_records`（可自救的那一类失败）。

## 1. 受理 = 已经进了 WAL 窗口

一次 `Logger::Info(...)` 返回 0，含义是这条记录已经写进本线程的 WAL 窗口（默认模式）或 mmap 分片
（`zero_copy` / `flush_each` / `sync_flush` 模式）。它还没有出现在最终 `.log` 文件里，但已经不在
调用者的内存里了——进程此后崩溃，重启时由 WAL 头里发布的 `(base, valid_end)` 恢复。

这条路径上没有队列、没有后台线程、没有"稍后处理"：写入是同步完成的。所以 `Logger::Log` 的耗时
就是 WAL 写入的耗时，不存在"调用返回很快但日志其实还在队列里"的假象。

## 2. 慢了会怎样：同步 flush + 轮转，不是丢弃

WAL 窗口是固定大小（`ring_bytes`，按线程分槽）。当窗口写满、或者一条记录放不进当前分片的剩余
空间时，写入线程自己去做：

1. `FlushWalLocked`：把窗口里未落盘的部分 `pwrite` 到当前 `.log`；
2. 必要时 `RotateShardLocked`：封口当前分片、按配额清理旧文件/归档、开新分片、重置窗口。

这两步都在调用线程上完成，代价是**延迟**，不是数据。代码里没有丢弃分支：`Stats::dropped` 的
注释写"无丢失设计，恒为 0"，指的是这个事实——它不是被实现成 0，而是没有让它变大的路径。测试
（`log_route` 组）在多处断言 `dropped == 0`，包括超长记录和配额压到极限的场景。

**推论的代价**：如果产生速度快于磁盘写入速度，日志线程会被拖慢，进而拖慢打日志的业务线程。
这是刻意的取舍：日志层一旦开始丢，事后就无法区分"这条没打出来"和"这件事没发生"。

## 3. `pending_bytes`：还剩多少没进文件

```
pending_bytes = Σ (每个活跃槽位的 pos - committed)
```

- `pos`：逻辑写入位置，写一条记录它就往前走；
- `committed`：已经确认落到最终 `.log` 的位置，只在三处发布——创建 WAL 时置 0、窗口重置时置
  `new_base`、`FlushWalLocked` 成功后置 `wal_flushed`。

所以它是"受理了但还在 WAL 窗口里、没进文件"的字节数。怎么读：

| 读数 | 含义 | 该做什么 |
|---|---|---|
| 稳定在 0 | 每条都被后续 flush 立刻带走了（`flush_each` 或写入稀疏） | — |
| 在 0 与 `ring_bytes` 之间来回 | 正常工作区，flush 周期性把水位拉回 0 | — |
| 长期贴着 `file_bytes` / `ring_bytes` 上限 | 产生速度 ≈ 写入速度，下一次写入会触发同步轮转 | 降级日志级别、调大 `file_bytes`、换更快磁盘 |
| 一直是 0 但你用的是 `zero_copy` | mapped 模式写入即可见，该字段定义上恒为 0 | 想看水位就关掉 `zero_copy` |

实现细节：`committed` 是 `std::atomic`，`stats()` 只读原子量，不碰 `wal_base`/`wal_flushed` 这些
只在 `io_lock` 下改的非原子字段，因此统计路径没有引入锁，也不会读到撕裂值。

## 4. `overlong_records`：唯一一类"调个参数就能好"的失败

`failed` 是所有非 0 返回的合计，混了三种性质完全不同的原因：IO 错误、映射错误、行太长。前两种
要修磁盘/权限，第三种只需要改配置——所以第三种单独计一列。

触发条件（两者之一）：

- 格式化后的整行放不进格式化缓冲：`max_record_bytes` 相关的 cap 不够（返回 `UV_ENOBUFS`）；
- 单行总长超过一个分片的容量 `file_bytes`（返回 `UV_EMSGSIZE`）——`file_bytes` 是小分片测试里最
  常见的一种，配错就是"每一条都失败"。

`overlong_records` 是 `failed` 的子集，`failed` 的数值语义不变。超长记录不会毒化后续写入：下一条
正常长度的记录照常 `written + 1`（有测试断言这一点）。

## 5. `quota_bytes` 的计量单位是 sink 实例，不是 module×process

`quota_bytes` 记在 sink 实例上：一个进程里的一个 `FileSink` 一份配额。同一个 module×process 被
**两个进程**写同一个目录时（同服务多副本、fork 出来的子进程沿用父进程的 process 名），磁盘上会出现
两套互相看不见的配额。

这种部署下模块保证的是"不互相破坏"，不是"总量受控"：

- 分片序号用 `O_CREAT|O_EXCL` 抢占（撞名就顺延），所以**一个 `.log` 永远只有一个写入者**；
- 隐藏 WAL 名带进程号，两个进程不会互相删除对方的未落盘帧；
- 启动时采纳的对端文件会记 `adopted + mtime`，只要它比本实例**新**，就既不续写也不压缩/删除——
  宁可短暂超配额，也不动对端的活文件（缩掉别人正在写的分片等于凭空丢日志）。

要跨进程控总量，两条路：让所有写入收敛到同一个 sink 实例（推荐，进程内多线程本来就该这样），或者
上层按预期进程数把 `quota_bytes` 均分给每个进程。7.24.0 之前这几种情况是**互相 `O_TRUNC` 掉对方
分片**，现在有 `log_route.two_processes_same_module_never_lose_or_corrupt_lines` 与
`log_route.quota_never_evicts_a_live_peers_files` 两条用例守着。

## 6. 这套契约不覆盖什么

- **不测磁盘延迟**：`pending_bytes` 只告诉你"还没进文件"，不告诉你 pwrite 花了多久。要看写入耗时
  用 `uvpp_bench_log`（见 `docs/LOG-PERF-GATE.md`）。
- **不给告警阈值**：什么水位算危险取决于你的磁盘和配额，模块只提供读数。
- **mapped 模式没有水位**：写入即可见，`pending_bytes` 恒为 0，这是定义不是缺陷。
- **不覆盖 `dropped` 之外的数据丢失**：`dropped` 之外还有一类是进程被 `SIGKILL` 打断在
  `pwrite` 中间——那由 WAL 恢复处理（`Stats::recovered` 可观测），不在本文档的"背压"范畴。

## 7. 回归测试

| 用例 | 断言 |
|---|---|
| `log_route.overlong_record_is_counted_separately_and_does_not_poison` | 8000 B 记录：`written 0` / `failed 1` / `overlong 1` / `dropped 0`；随后正常行 `written 1` 且 `overlong` 不变 |
| `log_route.pending_bytes_tracks_unflushed_backlog` | 16 条未 Flush：`pending_bytes > 0` 且 `<= ring_bytes`；`Flush()` 后 `pending_bytes == 0`、`written` 不变、`flushes` 递增 |
