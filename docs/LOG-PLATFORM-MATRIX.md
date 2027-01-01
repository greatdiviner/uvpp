# 日志模块跨平台行为一致性矩阵

日志模块承诺的行为在 Linux / macOS / Windows / Android / iOS 上必须一致。实现上平台差异无法避免
（文件映射、落盘、目录遍历、控制台设施都各有一套），所以这里把它们逐条列出来：**同一件事在每个平台
上用什么机制做的、语义是否等价、在哪被验证**。任何新增平台分支必须先在这张表里登记，否则
`scripts/ci/check_log_platform_matrix.sh` 会让 CI 失败。

图例：**等价** = 对外可观测行为相同；**等价（残留不同）** = 结果相同但崩溃中断点会留下不同的痕迹；
**不同（不影响语义）** = 只影响延迟/吞吐，不影响写进去的内容。

| # | 行为轴 | Linux | macOS | Windows | Android | iOS | 结论 |
|---|---|---|---|---|---|---|---|
| 1 | WAL 窗口映射 | `mmap(MAP_SHARED)` | 同 Linux | `CreateFileMappingW` + `MapViewOfFile` | 同 Linux | 同 Linux | 等价 |
| 2 | WAL 文件删除 | `std::remove`（unlink） | 同左 | `std::remove`（DeleteFile） | 同 Linux | 同 Linux | 等价 |
| 3 | `sync_flush` 落盘（WAL 路径） | `fsync(fd)` | 同左 | `FlushFileBuffers(_get_osfhandle(fd))` | 同 Linux | 同 Linux | 等价（7.23.1 补齐） |
| 4 | `sync_flush` 落盘（mapped 分片） | `msync(MS_SYNC)` | 同左 | `FlushViewOfFile` + `FlushFileBuffers` | 同 Linux | 同 Linux | 等价（7.23.1 补齐） |
| 5 | 归档原子替换 | `rename()` 覆盖已存在 | 同左 | 先 `remove`，归档完成走 `MoveFileExA(MOVEFILE_REPLACE_EXISTING)` | 同 Linux | 同 Linux | 等价 |
| 6 | gzip 归档 | zlib 直写最终 `.gz` | 同左 | stdio + zlib 写 `.tmp` 再 rename | 同 Linux | 同 Linux | 等价（残留不同） |
| 7 | zip 归档 | 自包含写入（有 zlib 则 deflate，否则 store） | 同左 | 同左 | 同左 | 同左 | 等价 |
| 8 | 控制台输出 | stdio | `os_log` | stdio | `logcat` | `os_log` | 等价（设施按平台） |
| 9 | 目录扫描 / 启动恢复 | `opendir`/`readdir` + `stat` | 同左 | `std::filesystem::directory_iterator` + `is_regular_file` | 同 Linux | 同 Linux | 等价 |
| 10 | 压缩线程 CPU 亲和 | 绑到非调用者所在的核 | 不绑 | 不绑 | 同 Linux | 同 Linux | 不同（不影响语义） |
| 11 | 多进程共用目录（分片序号抢占） | `open(O_CREAT\|O_EXCL)` 重试 | 同左 | `_open(_O_CREAT\|_O_EXCL)` 重试 | 同 Linux | 同 Linux | 等价（7.24.0 新增） |
| 12 | 多进程共用目录（实例身份） | `getpid()` | 同左 | `GetCurrentProcessId()` | 同 Linux | 同 Linux | 等价（7.24.0 新增） |
| 13 | 文件修改时间（判断对端是否活跃） | `stat` + `st_mtim` | 同左 | `std::filesystem::last_write_time` | 同 Linux | 同 Linux | 等价（7.24.0 新增） |

## 逐条说明

**3 / 4 落盘**是最容易假等价的一条。Windows 上 `FlushViewOfFile` 只把脏页交给文件系统缓存，MS 文档
明确要求再调 `FlushFileBuffers` 才算真正写到设备。7.23.1 之前只调前者，于是 `sync_flush=true`
（文档承诺"覆盖掉电/OS 崩溃"）在 Windows 上并不成立。现在两处平台差异都收口在 `src/observability/log_sinks.cc`
的两个静态助手 `SyncFdToDisk()` / `SyncMapRegionToDisk()` 里，模块内不再有裸 `fsync` / `FlushViewOfFile`
调用点。

**6 gzip 残留不同**：POSIX 快路径为了省掉一次 rename 直接写最终 `.gz`，崩溃会留下一个截断的 `.gz`
（源 `.log` 完整、下次启动会被重新压缩）；Windows 走 `.tmp` 再 rename，崩溃留下 `.tmp`（`.part.`/`.tmp`
残留的清理规则见 `docs/LOG-BACKPRESSURE.md` 与 `log` 组用例）。两者的**可观测结果一致**：压缩成功才算
数，源文件只在成功后删除。

**11 / 12 / 13 多进程共用目录**是 7.24.0 补的：同一个 `module`+`process` 被两个进程同时写一个目录时，
原来会互相 `O_TRUNC`（分片序号是进程内计数器）、共用同名 WAL（槽位地址只在进程内唯一）、把对端的活跃
文件当已关闭文件续写并按配额删掉。现在分片序号用 `O_EXCL` 抢占（三个平台都是同一语义的独占创建），
WAL 名与"实例创建时刻"用进程号 + `system_clock` 区分，对端活跃性的判据是文件 `mtime` 与本实例
`create_ns` 的比较——三处平台差异都只落在"取 pid / 取 mtime"两件小事上。

**10 亲和**：只有 Linux 会把进程级压缩执行器绑到非调用者所在的核（避免与写日志线程抢同一核）。这是
延迟优化，不改变任何写出去的内容，所以不要求其它平台对齐。

## 验证位置

| 平台 | 谁在跑 | 覆盖到哪 |
|---|---|---|
| Linux (gcc Debug / clang Release / shared / static+shared-deps / ubuntu22.04 容器) | `.github/workflows/ci.yml` 的 `desktop` 与 `ubuntu2204` 作业 | `log`(90) / `log_route`(26) / `log_template`(17) 全组 |
| Windows x64 (MSVC Debug / Release) | 同上 `desktop` 作业 | 同上全组（这正是 3/4 号轴的回归口） |
| macOS arm64 | 同上 `desktop` 作业 | 同上全组 |
| Android / iOS | 交叉编译作业 | 只能验证"编得过 + 单测在设备上跑（Android 侧 `logcat` 通路）；`sync_flush` 的掉电语义无法在 CI 断言 |

**这个矩阵不证明的**：它不证明"掉电后一定不丢"——那要靠文件系统语义，CI 里只能断言我们调了正确的
系统调用，而不是断言磁盘真的写了。它也不覆盖 `ConsoleSink` 在 Android/iOS 上的实际输出格式，那部分
由各自平台的日志设施决定。

## 静态检查

`scripts/ci/check_log_platform_matrix.sh`：
1. 从 `src/observability/log_sinks.cc`、`src/observability/log_archive.h`、`include/uvpp/observability/log*.h`
   里提取所有平台宏（`_WIN32` / `__APPLE__` / `TARGET_OS_IPHONE` / `__ANDROID__` / `__linux__` / `__unix__`）；
2. 断言每个宏都在本文里出现过（新平台分支不登记就红）；
3. 断言表头 10 行轴都在、每行 7 列都不空（防止"加了行但漏了某平台列"）。
