# 日志性能门禁（`uvpp_bench_log --gate`）

这一页说明日志模块的性能回归是怎么被**自动挡住**的：门禁判什么、怎么判、判出问题怎么办，以及它**不**覆盖什么。

## 1. 为什么需要它

`uvpp::log` 的性能是靠一轮轮实测压出来的（见 `docs/LOG-BENCHMARK.md`）。此前每一轮都要人来跑、人来看表，
于是出现两类浪费：真正变慢的改动被"这次看起来还行"放过；而人眼看到的抖动被当成回归，白查一轮。

门禁要解决的就一件事：**把"没变慢"变成一条可执行的断言，而不是一次判断**。

## 2. 五个固定场景

| 场景 | 形态 | 量的是 |
|---|---|---|
| `fmt_json` | JsonFormatter 渲染 32 B ASCII，丢弃 | 纯渲染成本（无 IO） |
| `fmt_json_utf8` | 同上，message 含中文 + 拉丁混合 | UTF-8 转义分支（JSON 里最贵的一段） |
| `real_json` | `Logger` + `FileSink` 端到端，ASCII | 渲染 + 落盘全链 |
| `real_json_utf8` | 同上，含中文 | 同上，走 UTF-8 分支 |
| `real_text_utf8` | 默认文本模板 + `FileSink`，含中文 | 文本模板路径的端到端 |

统一参数：每条 200 000 条记录、`file_bytes = 256 KiB`、`quota_bytes = 0`、不压缩、不同步刷盘。
场景表在 `benchmarks/log_throughput.cc` 里，新增场景必须同时更新 `benchmarks/log_budgets.tsv`
（`scripts/ci/check_log_budgets.sh` 会挡住漏项）。

## 3. 判定口径：比值 + 最好一轮

绝对值在这类机器上没有意义：同一份二进制单轮之间散布 20–70%，一天之内整机成本能漂 2 倍以上。
所以门禁判的是两个东西的商：

```
score = 本轮最好耗时(ms) / 标定耗时(ms)
```

- **标定耗时**：`Calibrate()` 里一段与日志毫无关系的定长计算（变长十进制转写 + 64 字节填充 +
  依赖前值的折叠），取 8 轮最好值。它和被测场景共享同一台机器、同一时刻的频率与邻居争用，
  于是这些抖动在商里互相抵消。
- **最好一轮**：5 轮取最好（可达下界），而不是中位数。中位数会被单次抖动推着走——实测用它判
  `real_json`，三次里有一次误报 +5.7%，而那次记录自身一轮内的散布就有 6%。最好一轮只可能被抖动
  **改善**，所以真回归必然被它看见，假回归不会被它制造。
- 中位数与最差轮仍然打印，因为那是使用者真正感受到的；它们只用于人读，不参与判定。

## 4. 预算表

`benchmarks/log_budgets.tsv`，一行一个 (机器类型, 场景)：

```
# machine	log scenario	best ms	budget is +N% over best
x86_64-AMD-EPYC-9Y24-96-Core-Processor	fmt_json	2.538	5.0
```

第二列之后的名字是历史列名，**第三列现在存的是无量纲 score**（见上一节），不是毫秒。
机器类型 = `uname -m` + `/proc/cpuinfo` 的 `model name`（压成 `x86_64-AMD-EPYC-9Y24-96-Core-Processor`
这种短横线 slug）。可以用 `--class=NAME` 覆盖。

**容差是按行存的，因为"多少才算回归"取决于机器**：独占、频率锁定的机器 5% 就够；共享的
云主机上同一份二进制的最好一轮就能差 11%（实测 16.1–20.05 ms），这种机器必须给到 10%，
否则门禁本身就成了噪声报警器。这一个数字不要抄，按自己机器上重跑 5 次的散布定。

**只有表里点名的机器类型才会被判定。** 陌生机器会打印自己的数字并 `PASS`——这正是新主机录入
第一行预算的方式，而不是把别人的预算硬套上去。

## 5. 怎么用

```sh
sh scripts/log-perf-gate.sh                # 构建（需要时）+ 判定
sh scripts/log-perf-gate.sh --record       # 把本机这轮的数字录成基线
BUILD_DIR=/path/to/build sh scripts/log-perf-gate.sh
```

直接跑二进制时注意一点：`--budget` 指的文件不存在时，每个场景都会打印 `no baseline` 并 **PASS**——
这是刻意留给"新机器还没有预算"的行为，但它和"通过"看起来太像，所以脚本会先检查文件是否存在，
缺文件直接 `exit 2`，不给你一个假通过。

脚本在判定前会先说三件影响可信度的事：构建目录是否存在、`/proc/loadavg` 是否已经有别的活、
CPU governor 是不是 `performance`。它不会替你决定，但会把这些写在你要看的输出里。

直接调二进制也可以：

```sh
uvpp_bench_log                       # 只测量，打印表，永远返回 0
uvpp_bench_log --gate                # 5 轮，判预算，回归时返回 1
uvpp_bench_log --gate --rounds=7 --tolerance=3
uvpp_bench_log --record              # 写回预算表
uvpp_bench_log --scenario=real_json_utf8   # 只跑一个（可重复）
```

`B/rec` 那一列是每记录落盘字节数。纯渲染场景是 `0.0`（本来就不落盘）；落盘场景低于 8 B 会被判
`REGRESSED: nothing was written`——防的是"什么都没写却跑得很快"这种假通过。

## 6. 判出回归怎么办

1. **先重跑一次**，在安静的机器上。单次结果不是证据，这套门禁自己的设计就是为了不让人相信单次结果。
2. 仍然回归 → 看是哪一类：
   - 只有 `fmt_*` 慢：格式化内核变慢，与 IO 无关。
   - 只有 `real_*` 慢而 `fmt_*` 没动：落盘/轮转/WAL 一侧。
   - 五个一起慢：多半不是代码，而是标定也没跟上的机器变化（此时 `score` 应该基本不动，先确认
     `calib=` 那行的绝对值有没有异常）。
3. 确认是真实的、且是**有意接受**的代价 → `sh scripts/log-perf-gate.sh --record`，并在提交信息里
   写清哪一条慢了、为什么这个代价要收下。预算表不是不许改，而是**改它必须留下理由**。

## 7. CI 里的位置

`ci.yml` 的 `log-perf-gate` 作业：只构建 `uvpp_bench_log`，跑 `--gate --rounds=5 --tolerance=5`，
再加一条 `scripts/ci/check_log_budgets.sh` 的静态校验（行格式、五个场景齐全、同一机器类型不重复）。
GitHub runner 的 CPU 型号通常不在预算表里，所以那一步会把回归降级成 `::warning::` 而不是失败——
等 runner 类型的预算录进去之后，它的判定才真正生效。

## 8. 它不覆盖什么

诚实说清边界，比让它假装很全面有用：

- **多线程场景**（多线程同 sink / 每线程独立 sink）：需要可控核数，CI runner 上不稳定，仍靠人工跑。
- **`zero_copy`（mapped 单次拷贝落盘）与异步压缩**：这两条路径的结论已经写死在 `docs/LOG-BENCHMARK.md`
  里（mapped 比 WAL 慢 3.7 倍，保持非默认），不值得为它们再挂一个门禁。
- **跨平台**：预算按机器类型分档，macOS / Windows 的条目等有实测主机时再录；
  门禁在那边不会凭空通过也不会凭空失败（无基线 → 打印 + PASS）。
- **启动/关闭耗时、内存占用**：只看吞吐。这两项目前靠单测里的断言（例如 `pending_compressions == 0`）
  与人工观察。
