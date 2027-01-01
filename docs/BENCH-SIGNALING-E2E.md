# uvppd 整链容量基线（L9 第十四片，v7.19.4）

本文件记录"对着真跑起来的 `uvppd` 开连接"的实测数字：建连、TLS 握手、Handshake+Register
三段耗时，以及服务端的 FD / 内存 / 线程占用。所有数字都由 `apps/uvppload` 产出，命令见文末。

## 1. 测量对象

| 项 | 值 |
| --- | --- |
| 机器 | 2 vCPU / ~4 GB，Linux，本机回环（无跨网段、无丢包、无 netem） |
| 服务端 | `apps/uvppd` 7.19.x，`--listen 127.0.0.1:…`（TLS/TCP）+ `--admin-listen`，单 loop |
| 客户端 | `apps/uvppload`（同一台机器，同一个 loop，批次并发建连） |
| 证书 | 自签 RSA-2048，客户端 `verify_peer=false`（压测不验链） |
| 存储 | 无 Redis（内存版 `MemoryAccessSessionStore`），所以本文数字**不含** `sig:*` 往返 |
| 心跳 | 1 s 间隔，25 s / 20 s 保持期 |

三个阶段的定义：

- `connect_ms`：`connect(2)` 到 socket 可写（内核 SYN + accept 队列）；
- `tls_ms`：TLS 1.3 完整握手（无会话复用、无 0-RTT）；
- `register_ms`：Handshake 请求往返 + Register 请求往返——**任务书 §18.2 的 `race_ms` 量的就是这一段**
  （竞速只按 `RTT1+RTT2` 排名）。

## 2. 实测结果

| 连接数 | 注册成功 | 失败 | connect p50/p95 | tls p50/p95 | register p50/p95 | 心跳 |
| --- | --- | --- | --- | --- | --- | --- |
| 20 | 20 | 0 | 0.39 / 2.58 ms | 5.85 / 10.32 ms | 1.46 / 2.32 ms | 48 |
| 200 | 200 | 0 | 1.25 / 3.45 ms | 27.73 / 43.72 ms | 1.44 / 2.62 ms | 3 800 |
| 500 | 500 | 0 | 2.32 / 3.80 ms | 55.58 / 86.06 ms | 1.47 / 2.61 ms | 9 501 |
| 500（复跑） | 500 | 0 | 2.32 / 3.80 ms | 57.11 / 95.45 ms | 1.41 / 3.35 ms | 9 502 |
| 1000 | 1000 | 0 | 2.93 / 4.70 ms | 69.56 / 105.06 ms | 1.42 / 2.62 ms | 19 000 |

服务端计数与客户端计数对得上（`uvppd_register_total` = 连接数、`uvppd_heartbeat_total` = 客户端
发出的心跳数），这条守恒关系是"没丢包、没提前断开"的旁证。

资源占用（`--seconds 20`、500 连接、保持期中间取样）：

| 指标 | 空载 | 500 连接 |
| --- | --- | --- |
| RSS | 5.6 MB | 63 MB（≈ 118 KB/连接） |
| FD | 14 | 514（≈ 1 fd/连接） |
| 线程 | 2 | 2 |

## 3. 怎么读这些数字

- **`register_ms` 与连接数几乎无关**（1.4 ms → p95 2.6 ms），说明准入路径没有随连接数劣化：
  Handshake/Register 都是常数级工作（一次鉴权 + 一条会话表写入）。这是 L9 非功能验收里
  "CPU 不随连接数线性恶化"最直接的一条证据。
- **`tls_ms` 随并发线性变差**（5.85 ms → 69.6 ms p50）：代价是 RSA-2048 握手本身的 CPU 开销，
  2 核上 500 条并发握手就是 500 次私钥运算。这不是 `uvppd` 的缺陷，但**是生产上要解决的**：
  上 ECDSA P-256 证书或 TLS 会话复用（`session_timeout_seconds` 已可配）能把这段打下去。
- **内存 ≈ 118 KB/连接**：主要是 TLS 的 16 KiB 明文缓冲 + 写队列 + 会话对象。要压到更低就得
  让空闲连接释放读缓冲，属于后续优化项，本片不做。
- **FD = 1/连接**，没有额外的定时器 fd 或日志 fd 泄漏。

## 4. 这张表**没有**覆盖什么

诚实地列出来，免得被当成"整链压测已完成"：

1. 无 Redis：`sig:session` / `sig:conn` / `sig:kick` 的往返（这才是生产上真正的主路径）没测；
2. 无 WSS：浏览器端那条路（`--wss-listen`）没压；
3. 无房间扇出：§18.2 的"200 人/房高频扇出"需要另一端的上行消息，`uvppload` 只做心跳；
4. 无异常注入：kill -9、Redis 主从切换、滚动升级期新连接成功率 ≥ 99.9% 都还没做；
5. 无跨机：全部在回环上，`race_ms` 里没有真实 RTT。

对应地，`docs/PLAN-SIGNALING.md` §14 L9 剩余批次仍是：房间扇出压测、故障注入矩阵、
`docs/RUNBOOK-PCDN.md`。

## 5. 复跑

```bash
# 1) 证书
sh deploy/compose/gen-certs.sh          # 或任意自签 RSA-2048 证书

# 2) 服务端（去掉 --redis-url 就是内存版；加上则走 sig:* 全路径）
apps/uvppd --node-id bench --listen 127.0.0.1:17107 \
           --admin-listen 127.0.0.1:18107 --cert cert.pem --key key.pem

# 3) 压测客户端
apps/uvppload --endpoint 127.0.0.1:17107 --connections 1000 --batch 50 --seconds 20 --json

# 4) 中途取资源占用
PID=$(pgrep -x uvppd | head -1)
awk '/VmRSS/{print $2" KB"}' /proc/$PID/status
ls /proc/$PID/fd | wc -l
awk '/Threads/{print $2}' /proc/$PID/status
```

`--batch` 控制"同时在建"的连接数：一次性铺满 1000 条会把压力全丢进内核 SYN 队列，
量到的是丢弃率而不是服务端能力。上表的 `--batch` 是 5 / 20 / 40 / 50。
