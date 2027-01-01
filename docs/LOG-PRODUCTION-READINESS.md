# 日志模块的生产就绪清单

这份文档回答三个问题：**性能是不是最优、bug 是不是清零、能不能大规模上线**。答案都要能落到
"跑什么命令、看哪个数字"上，不靠形容词。

## 一句话结论

| 问题 | 结论 | 缺口 |
|---|---|---|
| 性能最优？ | 单个格子上是最快，**但不是每格都领先 2 倍**：7.24.0 重测 `file_1t`，端到端对 spdlog 同步 4.8–5.4×、对 quill 只有 1.7–2.8×（`docs/LOG-BENCHMARK.md` 顶部那张表）；`flush_each` 3.9–5.2×、`console` 14–19×、`quota_gzip` 2.0–2.2× 仍是 v5.93.0 的数 | `flush_each`/`console`/`quota_gzip` 三格 7.x 未重跑；`mapped` 比 WAL 慢 3.7×；无 Windows 性能数据 |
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

## 4. 上线前建议按序做

1. 目标平台上跑一次 `uvpp_bench_log`（不要跨平台套用 Linux 的数字）。
2. 目标平台跑一次 4 小时浸泡（`--soak-seconds=14400`），把 `soak summary` 那行贴进验收记录。
3. 把 `Stats` 的 `pending_bytes` / `overlong_records` / `dropped` 接进监控，先观察再调配额。
4. 高写入量场景先用默认（WAL + 不开压缩）跑，确认磁盘带宽够用后再开 `compress_old`。
