# 日志模块的生产就绪清单

这份文档回答三个问题：**性能是不是最优、bug 是不是清零、能不能大规模上线**。答案都要能落到
"跑什么命令、看哪个数字"上，不靠形容词。

## 一句话结论

| 问题 | 结论 | 缺口 |
|---|---|---|
| 性能最优？ | 四个格子端到端全部领先（7.24.2 重测，同进程配对）：`file` 对 spdlog 3.4–3.9× / 对 quill 2.3–3.0×、`flush_each` 34×、`console` 10.3–11.5× / 6.3–6.6×、`quota_gzip` 2.4–2.9× / 2.2–2.6× | 只有 Linux x86_64 的数字；Windows/macOS 由 CI 采数但尚无基线，Android 必须真机；`mapped` 比 WAL 慢 3.7× |
| bug 清零？ | 不能这么说。每个新测试维度都还在挖出真 bug（7.22.1 的 `.part` 残留、7.24.0 的多进程互相 `O_TRUNC`） | 见下面第 2 节，四条门禁只补了三条 |
| 大规模可用？ | 机制齐了，**验证链不齐**：没有长时间的脏内存 / 浸泡 / fuzz 证据 | ASan 与 fuzz 作业本版才加，跨平台只有 Linux 实机跑过 |

## 1. 性能：怎么复现、怎么看

```sh
./build/uvpp_bench_log --gate --rounds=5 --budget=benchmarks/log_budgets.tsv
```

五个场景各自的判据是"最好一轮耗时 / 本机标定耗时"这个无量纲比值的涨幅，容差按行配在预算表里
（`fmt_*` 5%、`real_json*` 10%、`real_text_utf8` 20%）。低于测量噪声的差异一律不算数——本仓库
有过一次门禁首跑 `+40%`、复跑即回归到 `+1.5%` 的邻居争用记录（见 `docs/LOG-BENCHMARK.md`）。

竞品对比见 `docs/LOG-BENCHMARK.md`，落盘路径 `WAL` vs `mapped` 的取舍也在那。

## 2. 正确性：四条门禁与它们的覆盖范围

| 门禁 | 命令 | 能抓什么 | 现在状态 |
|---|---|---|---|
| 单元测试 | `./build/uvpp_tests log / log_route / log_template` | 契约（配额、轮转、恢复、压缩、多进程、背压读数） | 92 / 28 / 17 全绿 |
| ASan + UBSan | CI `log-sanitizers`；整套在 nightly | 越界、UAF、未对齐、有符号溢出 | 本版接入 |
| libFuzzer | `-DUVPP_BUILD_FUZZERS=ON` → `uvpp_fuzz_log_format` | 格式化器对畸形/非法 UTF-8 输入的鲁棒性 | 本版接入（CI 每次 60 s，nightly 15 min） |
| 浸泡 | `uvpp_bench_log --soak-seconds=14400 --soak-threads=4` | 长跑下的泄漏、临时文件残留、压缩饥饿、pending 漂移 | nightly 每晚 4 小时 |

浸泡的判定是硬条件，不是"看着没事"：`dropped==0`、`Close` 后 `pending_bytes==0`、
`compress_failed==0`、目录里无 `.part.`/`.tmp` 残留，任何一条不满足就 `exit 1`。

**入场冒烟**（本机 90 秒）：177 000 000 行、2.1 M 行/s、245 155 次轮转、0 丢弃、0 压缩失败、
RSS 7 MB 平稳、结束无残留。

## 3. 还没覆盖的部分（不要当成已覆盖）

- **跨平台运行时**：`docs/LOG-PLATFORM-MATRIX.md` 是行为契约 + 静态检查，Windows / Android / iOS
  没有在本仓库的 CI 里真机跑过；Windows 的性能数字一个都没有。
- **掉电**：`sync_flush=true` 才覆盖"设备掉电"，默认只覆盖进程崩溃；掉电本身没有实测手段。
- **`mapped` 模式**：语义正确但比 WAL 慢 3.7×（缺页开销），默认不用它。要"最终文件立刻可见"
  才选它，并接受吞吐损失。
- **压缩后的归档检索**：`.log.zip` 只保证可被标准工具解开，模块不提供读取接口。
- **多进程的配额总量**：按 sink 实例计，见 `docs/LOG-BACKPRESSURE.md` 第 5 节。

## 3.5 另外三个平台怎么拿数（现在只有 Linux 有）

| 平台 | 做法 | 现状 |
|---|---|---|
| Windows / macOS | `.github/workflows/log-perf-cross.yml`：`workflow_dispatch` 或每周日自动，在 `windows-latest` / `macos-latest` 上构建 `uvpp_bench_log` 并跑五个场景（`--rounds=5`，不判定），结果作为 artifact 带回来 | 作业已就位；**这些 runner 上没有本仓库的预算行，所以只采数、不判回归** |
| Android | 用 NDK 交叉编译后 `adb push` 到真机跑（模拟器数字没有意义）：`cmake -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DUVPP_BUILD_BENCHMARKS=ON`，然后 `adb shell /data/local/tmp/uvpp_bench_log --rounds=5 --class=android-arm64` | 本仓库没有真机流水线，**从未在 Android 上量过**；`ConsoleSink` 走 logcat 的格子也因此只有契约没有数字 |
| iOS | 同上，但要在 Xcode 工程里加一个命令行 target | 未做 |

`--rounds=N` 与 `--gate` 是两件事：前者管"重复多少轮取最好"，后者管"判不判回归"。跨平台取数用
`--rounds=5` 而不带 `--gate`，否则在没有人录制过基线的机器上会得到一行 `no baseline` 的假 PASS。

新机器第一次启用门禁的顺序（7.24.2 换机时就这么做的）：`--record --rounds=5` 录下该机器类的五行
→ 立刻 `--gate --rounds=5` 自检（应落在 ±5% 内、`spread` 接近 1.0）→ 把这五行提交进
`benchmarks/log_budgets.tsv`。**不先自检就提交，等于给未来埋一个假警报。**

## 4. 上线前建议按序做

1. 目标平台上跑一次 `uvpp_bench_log`（不要跨平台套用 Linux 的数字）。
2. 目标平台跑一次 4 小时浸泡（`--soak-seconds=14400`），把 `soak summary` 那行贴进验收记录。
3. 把 `Stats` 的 `pending_bytes` / `overlong_records` / `dropped` 接进监控，先观察再调配额。
4. 高写入量场景先用默认（WAL + 不开压缩）跑，确认磁盘带宽够用后再开 `compress_old`。
