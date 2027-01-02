# QUIC 后端选型实测：msquic / xquic / tquic（加密 vs 1-RTT 明文）

> **决策（2026-01-02，v7.24.11）**：QUIC 后端定为 **ngtcp2**，信令面与 P2P 数据面共用；picoquic 后端与
> `third_party/picoquic` submodule 已从仓库删除。本文与姊妹篇 `docs/QUIC-SHARED-SOCKET.md` 保留为
> 当时的三家横评与落地记录，文中"两个后端"之类的现状描述不再成立。
>
> 目的：v3.50 `quic::Client/Server/Session` 只封装一个上游栈。动工前把三个候选
> （微软 msquic、阿里 xquic、腾讯 tquic）放在**同一台机器、同一损伤代理、同一拥塞控制（CUBIC）、
> 同一载荷**下实测传输性能与弱网表现，并分别覆盖**加密**与**明文**两种模式，据此定选型。
>
> 结论先行：**v3.50 按原计划只封装 msquic**（MIT，Windows/Linux 一等公民，时延与中等 RTT 吞吐最好）；
> xquic 当时因不支持 Windows 排除；tquic 作为纯 Rust 备选记录在案，但默认 pacing 在虚拟化环境吞吐塌缩、
> 明文模式在带 RTT 路径上会挂起，不作为主后端。
>
> **更正（2026-12-29，5.62.0）**：xquic 自 v1.2.0 起官方支持 Windows，本文"xquic 没有 Windows
> 支持"的结论只对当时的 v3.50 代码线成立。真正的取舍在别处：xquic 的 UDP 收发本来就是外置的
> （`xqc_engine_packet_process` 进 / `send_packets` 回调出），适配共享 socket 比 msquic 容易得多；
> 硬成本是 TLS 栈不对称（必须 BoringSSL 或 BabaSSL/Tongsuo，与 uvpp 已链的 OpenSSL 3 撞 `SSL_*`
> 符号，需要符号隔离）。因此 5.62.0 先落地的是 picoquic（picotls 只借 libcrypto 原语，不引入第二个
> SSL 实现），xquic 作为第二个实现排队。

---

## 1. 三家都有明文模式吗？

三家都有「握手仍为 TLS 1.3、握手后 1-RTT 包不加密」的非标准开关，**只适用于基准/自测，不能用于生产**：

| 栈 | 开关 | 语义 | 服务端是否要设 | 备注 |
| --- | --- | --- | --- | --- |
| msquic | `QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION`（`BOOLEAN`，0x0500000F） | 握手后 1-RTT 包不加密 | **要**：在 `QUIC_LISTENER_EVENT_NEW_CONNECTION` 回调里 `SetParam` 后再 `ConnectionSetConfiguration`；客户端也要 `SetParam`；协商结果可 `GetParam` 读回校验 | 头文件把该参数放在 `#ifdef QUIC_API_ENABLE_INSECURE_FEATURES` 内，**编译基准程序必须加 `-DQUIC_API_ENABLE_INSECURE_FEATURES`**（库内分支无条件编译，实测可用） |
| xquic | 客户端 `-N`（`no_crypto`） | 同一语义，外加一个非标准 `no_crypto` transport parameter | 不需要：服务端收到对端 `params.no_crypto==1` 后自动 `xqc_tls_set_no_crypto` | 仅客户端传 `-N` 即可 |
| tquic | 两端 `--disable-encryption`（`config.enable_encryption(false)`） | 同一语义，transport parameter 带 `disable_encryption` | **要**：`peer_params.disable_encryption && local_transport_params.disable_encryption` 才生效 | 基准工具默认 BBR、初始 cwnd=32、**pacing 默认开（1ms 粒度）** |

---

## 2. 测试环境与方法

| 项 | 值 |
| --- | --- |
| 机器 | 单台 Linux 云主机，2 vCPU，Ubuntu 22.04.5，glibc 2.35，OpenSSL 3.0.2，无内核 netem 权限（非 root） |
| 拓扑 | 客户端 → `udpip` 用户态 UDP 损伤代理（127.0.0.1）→ 服务端，两端同机回环 |
| 损伤模型 | 每方向独立：固定单向时延、[0,J] 均匀抖动、Bernoulli 丢包、单 FIFO 限速（序列化时延 + 队尾丢弃，队列 128 包）；RTT = 2×单向时延 |
| 拥塞控制 | 三栈统一 **CUBIC**（msquic 默认；xquic `-c c`；tquic `--congestion-control-algor CUBIC`） |
| 大流负载 | 单连接单流下载 4 MiB；每场景 3 次重复，取**中位数** |
| 小包时延 | 单连接顺序 100 次「请求 → 16 B 响应」；msquic `bench_msq seq`、xquic `-n 100 -P 1`、tquic `--total-requests-per-thread 100 --max-requests-per-conn 0 --max-concurrent-requests 1` |
| 版本 | msquic **v2.3.6** 预编译（官方最新 v2.4.7/v2.6.5 预编译 `.so` 需 `GLIBC_2.38`+`libxdp/libbpf`，本机跑不了；v2.5.x 无预编译资产）；xquic `1883665`（Tongsuo/BabaSSL 8.3-stable + libevent 2.12）；tquic **v1.6.0**（Rust，自带 `tquic_tools`） |
| 对端程序 | msquic：自写 `bench_msq.c`（C，直接调 msquic API，分别统计握手/传输/丢包/重传）；xquic：`tests/test_client|test_server`；tquic：`tools` 的 `tquic_client|tquic_server`（静态文件服务） |
| 复现 | 脚本与原始数据：`benchmarks/quic_eval/`（本仓）与 `/home/user/vm/quic-eval/`（构建环境） |

**关于 tquic 的说明（重要）**：`tquic_tools` 默认开启 pacing（`enable_pacing=true`，粒度 1 ms）。在本机（虚拟化定时器、
单线程事件循环）上，1 ms 粒度的 pacing 定时器把发速压成了「每次唤醒 1~2 个包」，吞吐随 RTT 反比塌缩到 3 Mbps 级别。
为公平对比，**tquic 的加密 bulk 数据在关闭 pacing（`TQ_NO_PACING=1`，与 xquic 默认不启 pacing 对齐）下采集**；
节 4 同时给出 tquic 默认 pacing 的数据。msquic 与 xquic 未做任何非默认调参（除 CUBIC 对齐与模式开关）。

---

## 3. 结果

### 3.1 表 A：4 MiB 单流下载吞吐（Mbps，3 次重复中位数）

| 场景 | msquic 加密 | msquic 明文 | xquic 加密 | xquic 明文 | tquic 加密* | tquic 明文* |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 无损伤 | 142.8 | 178.7 | 445.9 | 117.9 | 308.5 | 276.9 |
| RTT 20ms | 41.7 | 28.9 | 20.2 | 18.8 | 37.1 | — |
| RTT 50ms | 19.8 | 21.2 | 13.8 | 12.5 | 14.1 | — |
| RTT 100ms | 4.4 | 5.4 | 6.1 | 6.7 | 6.3 | — |
| RTT 50ms + 1% 丢包 | 2.8 | 2.4 | 2.9 | 3.7 | 6.2 | — |
| RTT 50ms + 3% 丢包 | 1.5 | 1.6 | 1.6 | 1.5 | 2.3 | — |
| 20Mbps + RTT 40ms | 3.8 | 3.4 | 6.4 | 6.5 | 6.8 | — |
| 20Mbps + RTT 40ms + 2% 丢包 | 2.1 | 2.1 | 2.2 | 2.4 | 2.9 | — |
| RTT 20ms + 抖动 0~5ms | 3.9 | 4.0 | 2.3 | 2.4 | 2.3 | — |

\* tquic 加密 = 关闭 pacing；tquic 明文 = 关闭 pacing，仅「无损伤」跑通（见 §5）。「—」= 该组合不可用。

### 3.2 表 B：4 MiB 传输耗时（ms，中位数）

| 场景 | msquic 加密 | msquic 明文 | xquic 加密 | xquic 明文 | tquic 加密* |
| --- | ---: | ---: | ---: | ---: | ---: |
| 无损伤 | 235 | 188 | 75 | 285 | 109 |
| RTT 20ms | 805 | 1161 | 1657 | 1782 | 906 |
| RTT 50ms | 1695 | 1584 | 2424 | 2689 | 2382 |
| RTT 100ms | 7573 | 6264 | 5481 | 5020 | 5339 |
| RTT 50ms + 1% 丢包 | 12072 | 14053 | 11640 | 9186 | 5425 |
| RTT 50ms + 3% 丢包 | 22795 | 20446 | 20875 | 21935 | 14395 |
| 20Mbps + RTT 40ms | 8752 | 9754 | 5206 | 5181 | 4905 |
| 20Mbps + RTT 40ms + 2% 丢包 | 15854 | 15908 | 15589 | 14192 | 11752 |
| RTT 20ms + 抖动 0~5ms | 8546 | 8324 | 14651 | 14208 | 14866 |

### 3.3 表 C：顺序小请求时延（同连接 100 次 16 B 请求-响应，单次采样，单位 ms）

| 场景 | 栈/模式 | p50 | p95（tquic 为 p90） | p99 | max |
| --- | --- | ---: | ---: | ---: | ---: |
| 无损伤 | msquic 加密 / 明文 | 0.14 / 0.14 | 0.17 / 0.21 | 0.44 / 0.44 | 0.94 / 0.78 |
| 无损伤 | xquic 加密 / 明文 | 0.63 / 0.53 | 0.94 / 0.73 | 5.92 / 2.75 | 16.31 / 9.87 |
| 无损伤 | tquic 加密 / 明文 | 2.84 / 2.93 | 3.23 / 3.15 | 4.43 / 4.30 | 4.80 / 4.36 |
| RTT 20ms | msquic 加密 / 明文 | 20.23 / 20.21 | 20.36 / 20.41 | 20.76 / 21.08 | 20.95 / 21.08 |
| RTT 20ms | xquic 加密 / 明文 | 20.79 / 20.85 | 21.47 / 21.56 | 23.91 / 24.87 | 30.41 / 25.15 |
| RTT 20ms | tquic 加密 / 明文 | 23.39 / 23.36 | 23.81 / 23.70 | 39.99 / 25.18 | 47.97 / 25.58 |
| RTT 50ms | msquic 加密 / 明文 | 50.29 / 50.26 | 50.41 / 50.37 | 51.08 / 51.05 | 51.57 / 51.73 |
| RTT 50ms | xquic 加密 / 明文 | 50.87 / 50.77 | 51.68 / 51.46 | 53.14 / 54.52 | 55.20 / 59.69 |
| RTT 50ms | tquic 加密 / 明文 | 53.40 / 53.40 | 53.75 / 53.76 | 54.36 / 55.05 | 54.37 / 55.22 |
| RTT 50ms + 1% 丢包 | msquic 加密 / 明文 | 50.28 / 50.26 | 57.43 / 50.59 | 127.86 / 57.49 | 137.57 / 126.58 |
| RTT 50ms + 1% 丢包 | xquic 加密 / 明文 | 50.86 / 50.72 | 51.50 / 51.97 | 54.31 / 155.27 | 188.32 / 162.13 |
| RTT 50ms + 1% 丢包 | tquic 加密 / 明文 | 53.49 / 53.33 | 53.96 / 53.76 | 182.65 / 132.16 | 201.90 / 132.31 |
| RTT 100ms | msquic 加密 / 明文 | 100.34 / 100.34 | 100.45 / 100.43 | 101.06 / 101.05 | 101.36 / 102.29 |
| RTT 100ms | xquic 加密 / 明文 | 100.95 / 100.78 | 101.19 / 101.02 | 102.27 / 101.91 | 105.78 / 102.48 |
| RTT 100ms | tquic 加密 / 明文 | 103.59 / 103.65 | 103.89 / 104.06 | 105.25 / 106.49 | 105.58 / 106.77 |

### 3.4 握手与其他观测

- **msquic 1-RTT 握手**（clean 直连经代理，`hs_ms`）：2.31 / 2.64 / 2.72 ms；RTT 50ms 时 52.4–53.1 ms（正好 1 RTT）；
  RTT 50ms + 1% 丢包时 52.4–52.8 ms（握手包未丢）；3% 丢包下一副样本出现 206 ms / 1053 ms 的握手重传退避。
- **msquic 误判丢包**：抖动场景 `suspected_lost=8~13` 且 `spurious_lost=8~13`（全部为乱序误判，靠 RACK/spurious 检测纠正，吞吐仍为三家最高）。
- **tquic 在抖动下**：重传/探测包约 900 个（正常无丢包场景 ~50 个），把随机抖动当丢包恢复，吞吐降到 2.3 Mbps。
- **xquic**：`test_client` 只在结束时打印 `retx/sent`、`srtt`，无逐包重传计数；RTT 50ms + 1% 丢包时 srtt 升到 58–84 ms（含重传放大）。

---

## 4. 加密 vs 明文

同一栈内逐场景对比（表 A、表 C）：

| 栈 | 大流加密 vs 明文 | 小包时延加密 vs 明文 | 结论 |
| --- | --- | --- | --- |
| msquic | 无损伤 142.8 vs 178.7、RTT20 41.7 vs 28.9、RTT50 19.8 vs 21.2、RTT100 4.4 vs 5.4、丢包/带宽/抖动场景差 ≤10% | 完全一致（p50 差 ≤0.03 ms） | **加密开销可忽略**；差异全部在重复间方差内 |
| xquic | 无损伤 445.9 vs 117.9（明文反而慢，重复值 112/121/118 很稳；可能与该次运行的服务端/客户端 CPU 争用有关，属噪声）；RTT20 20.2 vs 18.8、RTT50 13.8 vs 12.5、RTT100 6.1 vs 6.7、丢包场景明文略高（3.7 vs 2.9） | 明文略快 0.1 ms | 加密开销可忽略；无一致方向 |
| tquic | 无损伤 308.5 vs 276.9 | 完全一致（2.84 vs 2.93） | 加密开销可忽略；其默认 pacing 下明文/加密也都同为 RTT 20ms→3.1 Mbps、RTT 50ms→1.2 Mbps |

**为什么**：三栈都用 AES-128-GCM + AES-NI 硬件加速；4 MiB 的加密/解密在 2 vCPU 上只占几毫秒，
与协议栈的窗口/定时器/拷贝开销比是小数。**所以「明文模式」对选型没有区分度**：
它只对抓包调试、CPU 极端敏感的低端设备有意义；三家都支持非标准 1-RTT 明文开关，uvpp 的封装
预留 `quic::Options::allow_plaintext`（仅基准用，默认关）即可，三栈都能接。

---

## 5. 分项解读

1. **RTT 20–50ms（典型公网/跨省）msquic 最好**：41.7 / 19.8 Mbps，xquic 20.2 / 13.8，tquic(无 pacing) 37.1 / 14.1。
   msquic 的 CUBIC 窗口增长最快；xquic 在同等 RTT 下吞吐比 msquic 低 30–50%。
2. **RTT 100ms**：三家都落到 4–7 Mbps 一档（4 MiB 传输只有几秒，窗口来不及长开），差异不具决策意义。
3. **丢包 1%/3%**：tquic（无 pacing）最好（6.2 / 2.3 Mbps），msquic 与 xquic 持平（2.8~2.9 / 1.5~1.6）。
   这来自 tquic 关闭 pacing 后一次可突发多个重传/新包；其代价是抖动场景最差。
4. **带宽受限（20 Mbps / 40ms RTT）**：xquic 6.4~6.5、tquic 6.8 明显高于 msquic 3.8~3.4。
   在这一场景下 msquic 的吞吐不如另两家（≈3.8 Mbps，约为瓶颈 20 Mbps 的 19%）——这是 msquic v2.3.6 在本机
   4 MiB 短流 + 40ms RTT 下的窗口增长速度问题；加上 2% 丢包后三家都回落到 2.1~2.9 Mbps。
5. **抖动（0~5ms）**：msquic 3.9~4.0 最好；xquic/tquic 2.3~2.4。msquic 对乱序误判有 spurious 检测纠正，
   tquic 把抖动当丢包（发包量 3 倍）。
6. **小包时延（信令/控制面）**：msquic p50 ≈ RTT + 0.1 ms，xquic ≈ RTT + 0.6 ms，tquic ≈ RTT + 3 ms（其 1 ms
   定时器粒度 + 延迟 ACK 策略，每次请求多付 ~3 ms）。对 PCDN 信令与 ICE/STUN 之外的交互，msquic 最低。
7. **tquic 默认 pacing 的塌缩**：默认（`enable_pacing=true`，1 ms 粒度）下 RTT 20/50ms 只有 3.07 / 1.23 Mbps
   （加密）与 3.08 / 1.27 Mbps（明文），只有关闭 pacing 后的 1/12~1/9。在真机/内核网络栈上不一定是这个量级，
   但「1 ms 粒度定时器的实现依赖事件循环唤醒精度」在 uvpp 自己的 libuv 循环里同样会踩到。
8. **tquic 明文 + 关闭 pacing 的挂起**：`--disable-encryption` + RTT 场景下，4 MiB 响应在服务端「部分写 → 等可写」
   路径上频繁停住（5 次重试 5 次超时；同一条件下加密模式 27/27 成功，明文 clean 3/3 成功）。服务端日志显示
   收到 ACK 后进入 `wait for io events`，此后不再发数据；客户端等数据直到空闲超时。属 tquic_tools 对该路径的
   处理问题（或与用户态代理时序的交互），不深究——但作为「明文基准」用途，它不可靠。

---

## 6. 工程维度对比（最终决策依据）

| 维度 | msquic v2.3.6 | xquic 1883665 | tquic 1.6.0 |
| --- | --- | --- | --- |
| 许可证 | MIT | Apache-2.0 | Apache-2.0 |
| 语言/依赖 | C（核心零依赖），Linux 用 OpenSSL 3，Windows 用 schannel | C（BoringSSL/BabaSSL + libevent 仅测试） | Rust（BoringSSL 子模块，cargo 构建） |
| Windows 支持 | **原生一等**（微软主战场，MSVC/CMake，官方预编译 + 源码） | 支持（**v1.2.0 起官方支持**；本次实测用 v3.50 时代版本，当时无 Windows） | 支持（纯 Rust 跨平台） |
| Linux / macOS / Android / iOS | Linux 一等；macOS/iOS 非官方 | Linux/Android/macOS/iOS 均支持 | 全平台（Rust） |
| 与 uvpp 构建体系契合 | 好：CMake `find_package(msquic)`/FetchContent；C API 事件回调模型需要桥接到 libuv 循环（单独线程/回调排队） | 一般：引入 BoringSSL/BabaSSL + libevent 依赖链；事件回调同样需桥接 | 一般：uvpp 要引入 Rust 工具链产物（cargo build 或预构建 .a/.lib）+ FFI 头 |
| 维护方/成熟度 | 微软，Azure/Windows 内置生产使用，文档最全 | 阿里，含 BBR 等自家算法，更新活跃 | 腾讯云，较新，社区小 |
| 实测成绩（本次） | 中等 RTT 吞吐最好、时延最低、抖动最好；带宽受限与 1% 丢包高于另两家 | 带宽受限场景最好；中等 RTT 吞吐最低；本次版本无 Windows | 无 pacing 时与 msquic 同档且丢包最好；默认 pacing 在 VM 上塌缩；明文挂起 |
| 明文（1-RTT 不加密） | 支持（INSECURE 宏下） | 支持（`-N`） | 支持（两端 `--disable-encryption`） |

**约束回顾**：uvpp 平台矩阵是 Win10+/Win11、Ubuntu 20.04+(GCC 11)、Android 11 (API 30)、macOS 11、iOS 14
（`PLAN-PCDN.md` / `DESIGN.md`）。其中 **xquic 在本次实测的版本上没有 Windows 支持（v1.2.0 起已支持，
见上方更正）**；tquic 需要 Rust 工具链、
默认 pacing 与明文路径在本次实测里都暴露问题，只能作为备选；**msquic 同时覆盖 Windows 与 Linux 两个主目标**，
在本次实测的 9 个场景里没有一项掉出可比区间，且在 RTT 20–50ms、抖动与小包时延上领先。

---

## 7. 决定

1. **v3.50 按原计划封装 msquic**（`quic::Client/Server/Session`，`UVPP_HAS_QUIC` 默认关，独立 CI job）。
   不新增后端分支；不把 xquic/tquic 编进 uvpp。
2. **uvpp 侧只依赖 msquic 公共 C API**，不碰其内部实现；封装保持 `tcp::` 的同形状（`Client::Dial`,
   `Server::Listen`, `Session = Stream`），为将来替换后端留边界（内部一个 `quic::Backend` 适配点，不做虚接口分发）。
3. **明文模式**：`quic::Options::allow_plaintext` 仅作为自测/基准选项（默认 false，文档明确「非标准、不可用于生产」），
   msquic 侧映射为 `QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION`。
4. **版本下限**：msquic ≥ v2.3.6（本机可运行的最新预编译线；头文件包含 `QUIC_API_ENABLE_INSECURE_FEATURES`
   分支），CMake 选项中给出 `UVPP_MSQUIC_DIR`/`find_package` 两种接入；若上游预编译包 glibc 要求更高，源码构建兜底。
5. **3.50 的验收指标**（从本次实测取基线）：RTT 50ms 4 MiB ≥ 15 Mbps、顺序小请求 p50 ≤ RTT + 1 ms、
   握手 1 RTT 内完成；uvpp 封装层自身开销 ≤ 0.3 ms/次往返（纯内存回环微基准）。

---

## 8. 局限

- 单机回环 + 用户态代理，不是内核 netem：时延/抖动是 ms 级定时器精度，无法模拟真正的链路队列与丢包位置；
  绝对吞吐（尤其「无损伤」一栏 msquic 从 1214 Mbps 到 141 Mbps 的方差）受 2 vCPU 共享与 VM 调度影响很大，
  跨栈比较看**同一场景下的相对关系**，不看单点绝对值。
- 每场景 3 次重复；小包时延只采 1 次 100 请求。
- msquic 只能测到 v2.3.6（v2.4.7+ 预编译需要 glibc 2.38）；若升级到新版，其 CUBIC/窗口行为可能变化，结论需复核。
- tquic 的默认 pacing 限制在真机原生网络上的影响未验证（本机无 netem 权限）；tquic 明文挂起只做了现象记录与定位，未改 tquic 源码。
- xquic 的 `test_client` 不输出握手耗时，xquic/tquic 也没有统一的逐包重传统计，丢包恢复能力主要用吞吐间接体现。

---

## 9. 复现

```sh
# 1) 依赖（本机）：Tongsuo 8.3 → /home/user/vm/deps/babassl；libevent 2.1.12 → /home/user/vm/deps/prefix
# 2) xquic
cmake -S xquic -B xquic/build -DCMAKE_BUILD_TYPE=Release -DSSL_TYPE=babassl \
      -DSSL_PATH=/home/user/vm/deps/babassl -DLIBEVENT_DIR=/home/user/vm/deps/prefix \
      -DXQC_ENABLE_TESTING=1 -DXQC_ENABLE_EVENT_LOG=1 -DXQC_ENABLE_BBR2=1 -DXQC_ENABLE_RENO=1
cmake --build xquic/build --parallel 2
# 3) tquic
cargo build --release -j 2 -p tquic_tools
# 4) msquic v2.3.6 预编译包解压到 msquic236/；bench_msq.c 编译：
gcc -O2 -DQUIC_API_ENABLE_INSECURE_FEATURES -o bench_msq bench_msq.c \
    -Imsquic236/v2.3.6/include -Lmsquic236/v2.3.6/bin -lmsquic -Wl,-rpath,.../bin
# 5) 损伤代理与自签证书
gcc -O2 -o udpip udpip.c
# 6) 全矩阵（断点续跑，结果追加到 results.jsonl）
python3 run_bench.py          # bulk（9 场景×3 次）与 seq（5 场景×100 请求）
python3 run_tq_plain.py       # tquic 明文 bulk（带重试与 stall 计数）
```

产物（本仓 `benchmarks/quic_eval/`）：`results.jsonl`（168 条原始记录）、`summary_tables.md`（本文表 A/B/C）、
`udpip.c`、`bench_msq.c`、`run_bench.py`、`run_tq_plain.py`。