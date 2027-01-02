# uvppd 整链容量基线（L9 第十四/十五片，v7.20.0）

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

## 6. 房间扇出（L9 第十五片）

`uvppd --rooms` 才有的那条路径：进房（`room.join`）→ 同一房间一条连接发 `room.fanout` →
其余成员各收一帧 `kPushDeliver`。压测用 `uvppload --room-size S --announces N`：
每 S 条连接同处一间，房间第 0 号成员按 `--announce-interval-ms` 发 N 条。

**守恒关系**（每一格都核对过）：`delivered == announces × (S - 1)`。差一个都说明丢帧。

| 连接数 | 房间数×人数 | announce 数 / 间隔 | 服务端扇出帧 | 客户端收到 | fanout p50 / p95 / p99 | connect p95 | tls p50 | register p95 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 100 | 10×10 | 50 / 20 ms | 4500 | 4500 | 2.36 / 3.45 / 4.25 ms | 0.96 ms | 15.0 ms | 2.92 ms |
| 200 | 10×20 | 20 / 50 ms | 3800 | 3800 | 2.60 / 4.53 / 5.58 ms | 1.44 ms | 20.0 ms | 1.95 ms |
| 500 | 10×50 | 20 / 100 ms | 9800 | 9800 | 5.75 / 16.08 / 35.28 ms | 2.98 ms | 46.6 ms | 2.61 ms |
| 1000 | 10×100 | 10 / 200 ms | 9900 | 9900 | 19.34 / 26.09 / 29.05 ms | 6.89 ms | 99.1 ms | 3.35 ms |
| 1000 | 2×500 | 5 / 400 ms | 4990 | 4990 | 21.92 / 26.75 / 27.87 ms | 7.46 ms | 111.4 ms | 3.67 ms |

资源（1000 连接保持期取样）：RSS **140 MB**（≈140 KB/连接，比只有心跳时多 ~22 KB —— 房间
成员表 + 每连接一次 tenant 序号窗口）、FD **1014**（1/连接）、线程恒 **2**。

三条结论：

- **扇出本身不是瓶颈**：单帧扇出延迟（p50 2.4 ms @10 人房间）随房间人数线性涨到 ~20 ms，
  涨的是"一个 loop 线程里连续编码+入队 99~499 帧"的批量成本，不是锁或系统调用。
  1000 连接 × 10 房间时同一 tick 落 990 帧、p99 仍 < 30 ms。
- **零丢弃、零离线、零超容**：五组全部 `dropped=0 / offline=0 / rejected=0 / over_cap=0`。
  扇出帧带 `kPushFlagDroppable`，队列到高位会丢新帧并计数——这些数字说明 2 MiB 的
  单连接发送队列在 99~499 帧/次的突发下仍没被顶到。
- **`register` 不受扇出影响**：p95 仍 2~3.7 ms，和第十四片只有心跳时的 2.6 ms 同量级。

### 必须写清楚的两个"读法陷阱"

1. **租户档限流会先于扇出打满**：默认 `tenant` 档 200/s、突发 400。一次性铺 1000 条
   `room.join` 会被拒（实测 416 帧被 `guard_limited_tenant` 拦下、客户端 256 条进房失败）。
   上表是用 `uvppd --tenant-rate-limit 5000 --tenant-burst 20000` 跑的，**代表服务端能力**；
   想量"默认限流下的真实准入"就别改这两个开关。`uvppload` 对 `kRateLimited` 会按服务端
   给的 `retry_after_ms` 重发进房包（真客户端也是这么干的）。
2. **幂等键与序号窗口跨轮次残留**：`client_msg_id` 在服务端 30 s 内是去重窗口，`tenant_seq`
   序号窗口按 `tenant_id|peer_id` 记住"下一个期望序号"。同一个 daemon 连跑两轮压测，第二轮
   会整批吃"重放"（`uvppd_tenant_duplicate` 暴涨、`delivered=0`）。`uvppload` 每轮自己带
   `run_id`（启动毫秒）进 `client_msg_id` 与 `client_register_id`，所以换轮次不用重启 daemon；
   自己写客户端时别忘了这一点。

### 复跑

```bash
# 服务端：开房间，放宽租户档（对齐上表口径）
apps/uvppd --node-id bench --rooms --tenant-rate-limit 5000 --tenant-burst 20000 \
           --listen 127.0.0.1:17109 --admin-listen 127.0.0.1:18109 \
           --cert cert.pem --key key.pem --max-connections 4096

# 10 间房、每间 100 人、每间 10 次 announce
apps/uvppload --endpoint 127.0.0.1:17109 --connections 1000 --batch 64 \
              --seconds 12 --room-size 100 --announces 10 \
              --announce-interval-ms 200 --warmup-ms 300 --json

# 服务端口径
curl -s http://127.0.0.1:18109/metrics | grep -E '^uvppd_room'
```

## QUIC 准入（`uvpp_bench_quic_acceptance`，7.24.15 起）

`uvppd --quic-listen` 的容量口径。拓扑与进程同构：一条服务端 UDP socket + `QuicAccessListener`，
客户端**每连接一条 UDP socket**、各自一个 `Ngtcp2Backend`，全在环回口、单线程一个 `Loop`。

```bash
cmake -B build-quic -DUVPP_NGTCP2=ON -DUVPP_BUILD_BENCHMARKS=ON -DCMAKE_BUILD_TYPE=Release
ninja -C build-quic uvpp_bench_quic_acceptance
openssl req -x509 -newkey rsa:2048 -nodes -keyout /tmp/k.pem.key -out /tmp/k.pem \
  -days 2 -subj "/CN=localhost" -addext "subjectAltName=IP:127.0.0.1"
./build-quic/uvpp_bench_quic_acceptance --cert /tmp/k.pem --key /tmp/k.pem.key --clients 16 --rounds 3
```

报的列：`accepted/s`、`connect p50/p95`（`Connect()` → `ready()`，含真 TLS 1.3）、服务端
`created/ready/rejected_*`。**退出码恒 0**，它是报告不是门禁。

本机基线（2 vCPU / 4 GB / 环回口）：

| clients | connect p50 | accepted/s | 备注 |
|---:|---:|---:|---|
| 1 | 6.9–12.5 ms | 1 条/轮 | 冷启动首条 12 ms，之后 6.9 ms |
| 16 | 73 ms | 118 | 16 条同时完成（p50/p95 差 11 ms）→ 串行密码学，不是丢包 |

读这张表时的两个陷阱：

1. **并发一上来 p50 就抬 10 倍**，别当成 RTT 恶化：单线程 loop 上 16 个 X25519 + 签名验证是串行
   排队的，16 条几乎同时落地就是这个形状。要提升单核吞吐只能多 loop（`SO_REUSEPORT` 多 socket）。
2. **客户端数不是连接数上限**：`--cap` 要显式给；超过 cap 的新 Initial 会被拒并记进
   `rejected_over_cap`，这也是这张表里"到顶"和"有人在扫端口"能分开的原因。

## 两种传输同场景对照（`uvppload --transport`，7.24.16 起）

```bash
# 同一个 uvppd 同时开两条入口
./build-ngtcp2/apps/uvppd --listen 127.0.0.1:29001 --quic-listen 127.0.0.1:29002 \
    --admin-listen off --cert /tmp/k.pem --key /tmp/k.pem.key
# 同一套场景，只换 --transport
./build-ngtcp2/apps/uvppload --endpoint 127.0.0.1:29001 --connections 8 --seconds 2
./build-ngtcp2/apps/uvppload --endpoint 127.0.0.1:29002 --transport quic --connections 8 --seconds 2
```

读表前先看两列的口径差异——**它们不是同一个东西**：

| 列 | TLS/TCP | QUIC |
|---|---|---|
| `connect` | TCP 建连（含内核 SYN 队列） | UDP socket 创建并绑定（无 RTT，恒 ~0.1 ms） |
| `tls` | TCP 上的一次完整 1.3 握手 | `Connect()` → `ready()` 的整段 1.3 握手（QUIC 的真实建连成本） |
| `register` | Handshake + Register 两个来回 | 同上（同样的两个来回，只是走在 QUIC 流上） |

本机基线（环回、`uvppd` 同进程双入口、8 连接、`--batch 4`、`--seconds 2`）：

| 传输 | connect p50 | 握手 p50 | register p50 | 备注 |
|---|---:|---:|---:|---|
| TLS/TCP | 0.32 ms | 4.44 ms | 1.01 ms | |
| QUIC | 0.07 ms | 12.37 ms | 5.66 ms | 首轮含传输参数协商，且握手在用户态多一趟 ACK |

房间扇出在 QUIC 上同样成立：`--room-size 4 --announces 3 --announce-interval-ms 200`（8 连接、
`--rooms`）→ 6 条 announce × 3 个接收者 = **18 帧送达**、`decode failed 0`、扇出延迟 p50 0.35 ms。

**不要**拿 TLS/TCP 的列名去套 QUIC 然后得出"QUIC 建连快 5 倍"：QUIC 那 0.07 ms 只是 bind。

## 竞速同场（`uvppload --race-endpoint`，v7.24.19）

一条 `RaceClient` 同时拨 TLS/TCP 与 QUIC 两个信令口，按 `race_ms = t1 + t2` 抢冠军。环回、
单进程 `uvppd`、2 vCPU：

| 并发 | 轮数 | 冠军 QUIC / TLS | race_ms p50 | race_ms p95 | quic race_ms p50/p95 | tls race_ms p50/p95 |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 384 | 151 / 233（QUIC 39.3%） | 5 ms | 7 ms | 5 / 7 ms | 6 / 7 ms |
| 4 | 575 | 573 / 2（QUIC 99.7%） | 6 ms | 10 ms | 6 / 10 ms | **17 / 22 ms** |

两条结论，都有明确因果：

1. **1 并发下两者基本同速**（5 vs 6 ms），胜负由毫秒抖动决定——此时竞速的收益接近 0，别拿
   这个场景去论证"QUIC 更快"。
2. **4 并发下 TLS/TCP 退化约 3 倍，QUIC 几乎不动**。原因是单 loop 线程上 TCP accept 与 OpenSSL
   握手都是串行的，并发一上来就排在同一条队列里；QUIC 的握手不在那条队列上。这才是竞速存在
   的意义——不是协议在空载下谁快，而是**负载下谁先退化**。

口径提醒：`race_ms` 只到毫秒，环回上 1~2 ms 的差别大半是计时粒度，不要在小数点上做文章。

## 竞速冠军上的房间扇出（`--race-hold`，v7.24.20）

4 连接、4 人房、3 条 announce、`uvppd --rooms --room-max-members 8`、环回、2 vCPU：

| 项 | 值 |
| --- | --- |
| 冠军 | QUIC 4 / TLS 0 |
| race_ms | p50 28 ms（t1 19 / t2 12） |
| 落败候选 race_ms | TLS p50 32 ms / p95 56 ms |
| 注册 / 进房 | 4 / 4，4 / 4 |
| announce | 3 条，ack 3 |
| 扇出送达 | 9 帧（3 × 3 接收者），decode failed 0 |
| 扇出延迟 | p50 0.66 ms / p95 0.70 ms |
| 服务端计数 | `quic: created 4 / ready 4 / accepted 4 / closed 4`、`rejected_* 0`、`room_joins 4` |

**计数口径**：`room_leaves` 恒为 0 而 `room_members` 也归 0——断开清理走的是连接关闭那条路，
不是显式退房。所以 `room_joins - room_leaves` 不是在线人数，`room_members` 才是。

## 排空期可观测性与退出（v7.24.21，`--shutdown-grace-ms 3000`）

环回、2 vCPU、单进程 `uvppd`（`--listen` + `--quic-listen` + `--admin-listen`），空载发一次
`SIGTERM`：

| 项 | 修前（v7.24.20） | 修后（v7.24.21） |
| --- | --- | --- |
| `/healthz`（排空期） | 0 字节，连接被对端关闭 | `503` + 254 B JSON（`status:"stopped"`、`serving:false`） |
| `/readyz`（排空期） | 0 字节 | `503` + 254 B |
| `/metrics`（排空期） | 0 字节 | `200` + 4873 B |
| 进程退出 | 存活 17 s 后需第二枪 SIGTERM，`EXIT=143` | `uvppd: draining` → `uvppd: bye` → `EXIT=0` |
| 排空期新连接 | 照常握手并注册成功 | `AcceptStream` 返回 `UV_ECANCELED`、流当场关闭、`uvppd_connections_rejected_draining` 递增 |

**口径**：空载时 `Drain` 的四条件立即满足，整个排空窗口约 1 ms——"排空期拒新连接"在真进程里
几乎打不中，所以它的语义由 `uvppd_daemon.drain_rejects_a_new_connection_and_counts_it` 固定；
这张表的其它四行都是真进程实测。`EXIT=143` 那一行要按"第二枪 SIGTERM 落在已摘掉处理器之后"
理解：128+15 的默认处置，不是 `Stop()` 返回的码。
