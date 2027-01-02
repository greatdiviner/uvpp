# 日志模块的生产就绪清单

这份文档回答三个问题：**性能是不是最优、bug 是不是清零、能不能大规模上线**。答案都要能落到
"跑什么命令、看哪个数字"上，不靠形容词。

接口、选项默认值与运行时契约的权威说明在 [`src/observability/README.md`](../src/observability/README.md)；
本文只回答"证据够不够"。

## 一句话结论

| 问题 | 结论 | 缺口 |
|---|---|---|
| 性能最优？ | 六个格子里**五个端到端领先**（7.24.8 重测，同进程配对）：`file` 对 spdlog 3.4–3.9× / 对 quill 2.3–3.0×、`file_2t` 4.6× / 3.8–4.3×、`flush_each` 34×、`console` 10.3–11.5× / 6.3–6.6×、`quota_gzip` 2.4–2.9× / 2.2–2.6× | `json` 一格原本与 quill 打平（0.8–1.1×，对 spdlog 2.1–2.2×），7.24.9 砍掉 28 B/条后字节与 quill 完全相同（18 800 000 B）、同二进制 A/B 1.24×，但**竞品对拍待时钟正常的机器**。只有 Linux x86_64 的数字；Windows/macOS 由 CI 采数但尚无基线，Android 必须真机；`mapped` 比 WAL 慢 3.7× |
| bug 清零？ | 不能这么说。每个新测试维度都还在挖出真 bug（7.22.1 的 `.part` 残留、7.24.0 的多进程互相 `O_TRUNC`、7.24.8 的 ASan 首跑在测试代码里抓出 3 处生命周期缺陷） | 见下面第 2 节；四类门禁都能跑，但 fuzz/nightly/跨平台作业**从未在 CI 执行过** |
| 大规模可用？ | 机制齐了，验证链**补到"本机真跑过"这一层**：ASan+UBSan 在 `-O0` 下两组 0 报告、gcc 版 20 万输入 0 崩、`log_route` 非 ASan 二进制连跑 6/6 | 四小时浸泡上一轮在 5 275 s 被云主机重启中断（不是代码问题），正在重跑；没有真机跨平台、没有掉电实测 |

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
| ASan + UBSan | 本机：`-DUVPP_SANITIZE=address,undefined` + `CMAKE_BUILD_TYPE=` 空、`CMAKE_CXX_FLAGS_RELEASE=-O0` | 越界、UAF、未对齐、有符号溢出 | **本机已真跑**：两组 0 报告（见 2.5），CI 作业仍未执行过 |
| libFuzzer | `-DUVPP_BUILD_FUZZERS=ON` → `uvpp_fuzz_log_format` | 格式化器对畸形/非法 UTF-8 输入的鲁棒性 | 目标就位（CI 每次 60 s，nightly 15 min），**CI 从未跑过**；本机用 gcc 版等价壳跑 20 万输入 0 崩 |
| 浸泡 | `uvpp_bench_log --soak-seconds=14400 --soak-threads=4` | 长跑下的泄漏、临时文件残留、压缩饥饿、pending 漂移 | 上一轮跑到 5 275 s 随云主机重启中断（`/tmp` 被清空、进程消失），7.24.8 起重跑 |

浸泡的判定是硬条件，不是"看着没事"：`dropped==0`、`Close` 后 `pending_bytes==0`、
`compress_failed==0`、目录里无 `.part.`/`.tmp` 残留，任何一条不满足就 `exit 1`。

**入场冒烟**（本机 90 秒）：177 000 000 行、2.1 M 行/s、245 155 次轮转、0 丢弃、0 压缩失败、
RSS 7 MB 平稳、结束无残留。

### 2.5 本机 ASan / UBSan 首次真跑：0 报告，同时抓出 3 处测试侧生命周期缺陷

这些作业以前只是"接进了 CI"，从没真正跑过。本机把构建目录
`/home/user/build-asan` 建出来后才第一次看到结果：

- **构建方式是被内存逼出来的**：`RelWithDebInfo + address,undefined` 在编 `src/signaling/signaling.cc`
  时被 OOM killer 杀掉 `cc1plus`（本机 4 GB、无 swap）。改成 `-DCMAKE_BUILD_TYPE=` 空、
  `-DCMAKE_CXX_FLAGS_RELEASE=-O0`、`-DUVPP_SANITIZE=address,undefined`、`-j1`，约 1.5 h 编完
  （约 300 TU，峰值吃 3 GB）。
- **结果**：`log_route` **28/28**、`log_template` **17/17**，`ASAN_OPTIONS=detect_leaks=1` +
  `UBSAN_OPTIONS=print_stacktrace=1` 两份输出 **0 条 `ERROR:`**。
- **抓到的 3 处（2 类）全在测试代码里**，但都指向真实契约：
  1. `conn->records()[0].message` —— `MemorySink::records()` 返回**快照拷贝**的 `std::vector`，
     取到的是临时对象内部的 `std::string&`，语句结束即析构 → `heap-use-after-free`
     （`test_log_route.cc:260`；同类写法在 `test_log_template.cc` 6 处，统一改用 `LastRecord()` 辅助）。
  2. `r.message = "crash-line-" + std::to_string(i)` —— `Record::message` 是 `std::string_view`，
     绑到临时串上就是悬垂 → `stack-use-after-scope`（`log_sinks.cc:209` 收到的是栈上地址；
     `test_log_route.cc` 两处，改成先建 `const std::string line`）。
- 两条都已写进 `src/observability/README.md`（4.1 的注 + 第 7 节第 9 条），避免调用方重踩。
- **另一个模块的账**：`./uvpp_tests log` 是**子串匹配**，会连带跑 `resource_catalog`（"cata**log**"）；
  那组会起 signaling 客户端，LSan 报 **388 848 B / 990 allocations**，栈全落在 `uvpp::signaling`
  （`ClientImpl` 协程帧池），**不在日志模块**。按组名精确跑 `log_route` / `log_template` 就是 0 报告。
  这条泄漏另案处理。
- 补一个"穷人版 fuzz"：本机没装 clang，用 gcc 写了等价壳（`LLVMFuzzerTestOneInput` + 随机/畸形/种子重复）
  喂 20 万输入，`0 crashes`；`log_route` 非 ASan 二进制连跑 6 次 6/6 全绿（历史上那两条配额/归档
  用例约 1/3 偶发，本版不再复现）。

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
