# uvpp 部署与弱网联调手册（v3.52）

本手册给出发包、系统调优、netem 弱网联调与验收口径。适用范围：Linux 服务器（systemd）、
容器与 Windows 服务；核心库零第三方依赖，TLS 需要 OpenSSL ≥ 3.0；QUIC 的 picoquic / ngtcp2、压缩库 zlib-ng、
OpenSSL 3.6、可选的 PostgreSQL libpq 与 Protobuf 21.12（`UVPP_PROTOBUF=ON` 时树内构建 libprotobuf-lite + protoc）都以 `third_party/` submodule 形式随仓库提供（`git clone --recursive` 或
`git submodule update --init --recursive` 即可，默认在树内一起构建）。树内 OpenSSL 需要 perl + make，树内 libpq
需要 make + flex + bison（PostgreSQL 对 Git 检出的要求）；缺这些工具或想用发行版库时，传对应的
`-DUVPP_<DEP>_PROVIDER=system`。

## 1. 构建与安装

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
cmake --install build --prefix /opt/uvpp
# 可选模块
# -DUVPP_TLS=ON  -DUVPP_HTTP=ON  -DUVPP_KCP=ON  -DUVPP_FS=ON  -DUVPP_FEC=ON
# -DUVPP_PICOQUIC=ON -DUVPP_NGTCP2=ON   # third_party submodule, built in tree
# -DUVPP_POSTGRES=ON                    # libpq from third_party/postgresql
# -DUVPP_ZLIB_PROVIDER=system           # 只有不想用树内 zlib-ng 时才需要
# -DUVPP_OPENSSL_PROVIDER=system        # 只有不想用树内 OpenSSL 时才需要
# -DUVPP_PROTOBUF=ON                    # protobuf-lite + protoc from third_party/protobuf
# -DUVPP_PROTOC_EXECUTABLE=/usr/bin/protoc  # 交叉编译时指定宿主机 protoc
# -DUVPP_PROTOBUF_PROVIDER=system        # 只有不想用树内 protobuf 时才需要
# -DUVPP_POSTGRES_PROVIDER=system       # 只有不想用树内 libpq 时才需要
# -DUVPP_POSTGRES_BISON=/opt/bison/bin/bison -DUVPP_POSTGRES_FLEX=/opt/flex/bin/flex  # bison/flex 不在 PATH 上时
```

外部 consumer：

```cmake
find_package(uvpp 3.52 REQUIRED CONFIG)
target_link_libraries(app PRIVATE uvpp::uvpp)
```

## 2. 运行环境基线

| 项 | 建议值 | 说明 |
| --- | --- | --- |
| 文件描述符 | `LimitNOFILE=65536` | 每条 TCP/QUIC 会话至少 1 个 fd；UDP 复用端口只需少量 |
| 锁内存 | `LimitMEMLOCK=infinity`（可选） | 大批量 `ByteBuffer` 池与 TLS 会话缓冲 |
| 网络缓冲 | `net.core.rmem_max=16777216`、`wmem_max=16777216` | 长肥管道 / 高 BDP 链路 |
| UDP 端口 | 每个 `p2p::Socket` 一个端口 | STUN/KCP/ICE 共用，部署时按业务分片 |
| CPU | 主 IO loop 一核；计算/拨测用独立 `LoopPool` | 拨测走 `throttle::Limiter::kBackground`，不抢前台 |

systemd 示例：

```ini
[Service]
ExecStart=/opt/app/bin/uvpp-service
LimitNOFILE=65536
Restart=on-failure
Environment=UVPP_LOG_LEVEL=info
```

不要在多个 loop 之间共享 `throttle::Limiter`、`LinkQuality` 或 `transport::Router`；它们是 loop 线程对象。
跨线程发送请用 `Loop::Post` / `UVPP_GO`。

## 3. 路由与降级

`transport::Router` 用同一套 `Stream` 接口拨 TCP / KCP / QUIC：

```cpp
uvpp::transport::Options options;
options.order = {uvpp::transport::Kind::kQuic, uvpp::transport::Kind::kTcp};
options.fallback = true;
options.connect_timeout = 2s;
options.on_state_change = [](auto from, auto to, const std::string& reason) { /* 上报 */ };
options.sink = sink;  // metrics::MetricSink：dial.attempts/success/failures、bytes_written、closed
auto router = *uvpp::transport::Router::Create(loop, options);
auto conn = co_await router->Dial(endpoint, token);
auto written = co_await conn->stream->Write(payload);  // 业务代码不感知传输
```

状态机：`idle → connecting → connected → closing → closed`；每失败一条路由产生
`connecting → degraded → connecting`；全部失败 `failed`。关闭 `fallback=false` 时首条失败
立即返回，不再尝试后续路由。路由选择与回退由 `Options::routes`/`order` 决定，结果里的
`trail` 记录每条路由的成败原因，便于排障。

## 4. 弱网联调（tc netem）

在测试机上用 `tc` 模拟弱网（需 root / `CAP_NET_ADMIN`；容器要加 `--cap-add=NET_ADMIN`）：

```bash
IF=eth0
sudo tc qdisc add dev $IF root netem delay 60ms 15ms loss 1% reorder 5%
# 验证
tc qdisc show dev $IF
# 测完清理
sudo tc qdisc del dev $IF root
```

建议矩阵：

| 场景 | netem | 观察指标 |
| --- | --- | --- |
| 局域网基线 | 无 | goodput、P95/P99、CPU、Jain |
| 移动弱网 | `delay 60ms 15ms loss 1% reorder 5%` | 重传、P95/P99、回退次数、goodput 保持率 |
| 抖动拥塞 | `delay 150ms 50ms loss 3%` | 状态机 degraded 次数、buffer 水位 |
| 黑洞/中断 | `loss 100%` 后恢复 | 超时/取消、状态 failed→重连、无泄漏 |

采样口径：`LinkQuality::Snapshot()` 提供 RTT 分位/goodput/jitter/loss；`BandwidthEstimator`
按 send/stall/ack 三段式给出 bits/s；`LinkQuality::SetOnSnapshot` 与
`BandwidthEstimator::SetOnSample` 可将样本直接推给调度器或 `MetricSink`。CPU 用
`/proc/<pid>/stat` 或 `getrusage(RUSAGE_SELF)` 的 user+sys 除以墙钟；Jain 公平指数为
`(Σx)^2 / (N·Σx²)`，x 为每个会话的 goodput。

## 5. 本机基线记录（2026-12-23，Linux x86_64 / 2 vCPU / GCC 11.4）

本机无 `CAP_NET_ADMIN`，netem 条目需在具备权限的测试机按上表执行；本机完成的功能与性能基线：

| 项 | 结果 |
| --- | --- |
| 默认构型单测 | 661 用例 / 78 组，0 failed |
| QUIC（picoquic + ngtcp2）构型单测 | 682 用例 / 79 组，0 failed |
| 示例 | 37 个全部 exit 0 |
| 外部 consumer | `find_package(uvpp 3.52)` 构建与运行通过 |
| Router 联调 | 同一 `Write/ReadUntil` 业务消息分别经 TCP、KCP 回显；闭口端口到监听路由自动回退，`stats.fallbacks==1` |

## 6. 常见故障

- **fd 打满**：`UV_EMFILE`；先查 `Router`/`Stream` 是否都 `Close()`，再提高 `LimitNOFILE`，兜底用
  `resource::Pool` 做上限拒绝。
- **loop 阻塞**：在日志里看回调间隔；把计算和拨测移到独立 `LoopPool`，拨测统一挂 `kBackground`。
- **弱网下 goodput 抖动**：优先看 `BandwidthEstimator` 的 `app_limited` 是否误标；stall 期间不应
  把空闲时间算成低带宽。再检查 `LinkQuality` 的显式丢包与推断丢包是否分列。
- **QUIC 建连失败**：确认 `UVPP_HAS_QUIC` 已开启、`quic_alpn` 两端一致、证书/CA 路径可读；
  优雅关闭需待 `WaitClosed`，避免端口占用。
