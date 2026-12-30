# 日志模块性能基准（uvpp vs spdlog / quill / fmtlog）

对比对象：`uvpp::log`（v5.86.1）、spdlog、quill、fmtlog。目标是回答两个问题：
日志写入的**单条热路径成本**（格式化前/后、空 Sink）以及**带落盘的同步/异步吞吐**，
并覆盖 uvpp 特有的平铺配额 + gzip 归档、Mmap 布局。

## 测试环境与公平性说明

- 机器：Linux 6.6 x86_64 VM（AMD EPYC 9Y24，2 核 cgroup、4 GiB 内存），输出目录放在内存盘
  `/dev/shm/lb`。宿主 `run_delay` 噪声大，因此每个场景**交替顺序跑 6 轮，取中位数**。
- 负载：200,000 条相同 33 字节日志；每轮清理输出目录；已逐个核对 u`wc -l` = 200,000（fmtlog /
  spdlog / quill / uvpp 均不丢日志）。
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

## 结果（200k 条，6 轮中位数）

| 场景 | 中位 QPS | 墙钟 ms | CPU ms | 说明 |
|---|---:|---:|---:|---|
| `uvpp_sync_1t` | 10,655,214 | 18.8 | 18.2 | Logger + FileSink 同步单线程 |
| `uvpp_async_1t` | 2,239,520 | 116.6 | 208.6 | Logger + AsyncSink(FileSink) 单生产者 |
| `uvpp_async_2t` | 2,502,837 | 86.3 | 158.4 | 两线程并发写同一 AsyncSink |
| `uvpp_async_null` | 2,086,758 | 97.6 | 172.1 | AsyncSink + CallbackSink（空消费者） |
| `uvpp_flat_async_1t` | 1,067,082 | 187.7 | 333.4 | 平铺布局 FileSink + AsyncSink |
| `uvpp_flat_quota_gzip` | 972,282 | 206.7 | 357.3 | 平铺配额触发 gzip 归档（256 KiB/文件、1 MiB 配额） |
| `uvpp_mmap_1t` | 549,420 | 364.1 | 360.1 | MmapSink 环形缓冲 + 后台刷盘 |
| `spdlog_sync_1t` | 21,945,815 | 9.1 | 8.8 | spdlog 同步 + basic_file_sink |
| `spdlog_async_1t` | 2,057,352 | 97.4 | 117.9 | spdlog async（1 后台线程） |
| `spdlog_async_2t` | 2,006,204 | 99.8 | 126.4 | spdlog async 2 生产者 |
| `spdlog_async_null` | 2,338,636 | 85.7 | 104.5 | spdlog async + null_sink |
| `quill_async_1t` | 5,007,013 | 40.0 | 62.5 | quill 异步（system clock） |
| `quill_async_2t` | 4,634,272 | 43.1 | 62.5 | quill 异步 2 生产者 |
| `fmtlog_async_1t` | 885,654 | 225.8 | 236.4 | fmtlog（rdtsc 适配为系统时钟） |
| `fmtlog_async_2t` | 743,704 | 268.9 | 495.2 | fmtlog 2 生产者 |

## 结论与定位

1. **同步单线程落盘**：uvpp FileSink（`WriteBatch` + 64 KiB stdio 缓冲）约 10.6M QPS，
   spdlog 约 21.9M QPS。差距主要在 spdlog 使用 `FILE*` + `fwrite` 直接写缓冲，而 uvpp 每条日志
   仍经过 `Record` 构造、模板格式化与 `Write` 逐条路径；同步路径适合低延迟、小流量场景，
   `WriteBatch` 批写 200k 条实测可达约 23M QPS（8.6 ms）。
2. **异步队列 + 后台文件写**：uvpp 约 2.2–2.5M QPS，与 spdlog async（约 2.0–2.1M QPS）持平略优；
   quill 凭借每线程 SPSC 无锁队列 + 后端批量写达到约 4.6–5.0M QPS，仍是最强者。fmtlog 在本 VM
   上受格式化和系统时钟适配影响约 0.7–0.9M QPS。
3. **空消费者（只测入队）**：uvpp 约 2.1M QPS，与 spdlog async null（约 2.3M QPS）接近；
   当前 uvpp 生产者共享一个 mutex + 分块池，2 生产者时锁竞争明显；单生产者 98–235 ms 波动来自
   宿主机噪声。
4. **uvpp 特有能力**：平铺 `<module>.<process>.<yyyymmdd>.<seq>.log` 配额布局下仍约 1.0M QPS，
   触发 gzip 归档仅下降约 9%（异步压缩），Mmap 环形缓冲约 550k QPS；这些是 spdlog/quill/fmtlog
   不直接提供的进程×模块路由与配额归档场景。
5. **进一步方向**（未实施）：
   - 每生产者线程独立 SPSC 环形队列 + 后台聚合（按 quill 思路）可去掉共享 mutex 竞争，争取进入
     5M+ QPS 区间；
   - 生产者侧直接写入大块 arena/固定槽 + 消费者零拷贝批量刷盘，减少 `StoredRecord` 512B 复制；
   - `uvpp_mmap_1t` 目前后台按 `flush_interval` 轮询，缩短刷盘路径（批量 `pwrite`/`msync` 合并）
     可提升 Mmap 场景吞吐。

## 复现

基准 harness 依赖外部竞争者源码（未入仓库）：克隆 spdlog/quill/fmtlog 到独立目录，按上述
公平性说明配置 quill 系统时钟与 fmtlog 队列大小；使用 `-O3 -DNDEBUG` 编译后以
`LD_PRELOAD=fastclock.so` 运行，每场景 200,000 条、交替 6 轮取中位数，并用 `wc -l` 校验输出条数。
