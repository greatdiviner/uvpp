# QUIC 与统一 UDP socket：msquic 能不能塞进来，picoquic 怎么塞进来了

> 结论：**不能**。不是因为没找到参数，而是 msquic 的结构与"单 socket 统一收发"是反方向：
> 它按 CPU 建 socket、自己持有 fd、内核按 4 元组分流。要让它走我们这一个 socket，只能 fork
> 它自己的 platform datapath。下面的证据都在 msquic 源码里可直接核（版本：main，2026-12）。

## 一、msquic 没有"外部 socket"这个口子

| 事实 | 位置 |
|---|---|
| 公开 ABI `msquic.h` 里 `CxPlat`/`DataPath` 符号数为 **0**（只有 listener/connection/stream 与 `QUIC_PARAM_*`） | `src/inc/msquic.h`（`grep -c` 得 0） |
| 内部 datapath 入口 `CxPlatDataPathInitialize(ClientRecvContextLength, UdpCallbacks, TcpCallbacks, WorkerPool, InitConfig, &Datapath)`：建立 epoll/io_uring/kqueue/iocp 后端 | `src/inc/quic_datapath.h:496` |
| `CxPlatSocketCreateUdp(Datapath, Config, &Socket)`：`CXPLAT_UDP_CONFIG` 只有本地/远端地址、回调、CIBIR 字段，**没有 fd** | `src/inc/quic_datapath.h:680`、`:600..660` |
| 真正建 socket：`SocketCreateUdp` → `SocketContext->SocketFd = socket(...)` → `bind(...)` | `src/platform/datapath_epoll.c:1081`、`:461`、`:818` |
| 非 partitioned 时按 CPU 数建 **每 CPU 一个 socket** | `src/platform/datapath_epoll.c:1090-1091`（`NumPerProcessorSockets ? CxPlatProcCount() : 1`） |

"共享"只有两种，都不是我们要的那种：

- `CXPLAT_SOCKET_FLAG_SHARE`（`src/inc/quic_datapath.h:446`，"Forces sharing of the address and port"）——SO_REUSEPORT 语义，多个 socket 共用一个端口。
- `QUIC_PARAM_CONN_SHARE_UDP_BINDING`（`src/inc/msquic.h:1054`）——msquic 内部让一条 client 连接复用 listener 的 binding，仍是它自己的 fd。

方向恰恰相反：msquic 是"每 CPU 一个 socket + 内核按 4 元组分流 + 自己拥有 fd"，我们要的是
"一个 socket + 用户态按 2 字节前缀分流"。这不是参数差别，是结构差别。

## 二、真要做，改造点是什么

新增一个 datapath backend（参照 `datapath_epoll.c`，2628 行），需要实现：

1. **socket create/delete**：返回一个包装了 uvpp `UdpMainSocket` 的 `CXPLAT_SOCKET`（不建 fd）。
2. **send**：带 `CXPLAT_ROUTE` 的发送路径——pacing 与拥塞控制依赖 route 里的本地/远端地址与 MTU。
3. **recv upcall**：把 uvpp 收到的报文剥掉 2 字节前缀，构造 `CXPLAT_RECV_DATA`（含 `CXPLAT_ROUTE`、`PartitionIndex`、`DatapathType`）后上抛；这里同时是加/剥前缀唯一正确的位置。
4. **MTU 查询**：`CxPlatSocketGetLocalMtu` 必须返回 `path_mtu - 2`，否则内层按 1200 发出的 Initial 加壳成 1202，在 MTU=1200 的路径上直接被丢。
5. **partition/worker pool 耦合**：msquic 的收发与自己的 worker 线程/VT 强绑定，绕开它意味着放弃它的多线程调度，改由 uvpp 的 loop 驱动。

代价：一个中等规模的长期 fork，且每次 msquic 升级都要跟 `quic_datapath.h` 的接口漂移。上行加前缀、
下行剥前缀只是其中最小的一块。

## 三、推荐路线

1. **换"吃数据报吐数据报"的 QUIC 栈**：ngtcp2 / picoquic / quiche 都不持有 socket，天然适配
   `P2pQuicBackend::FeedDatagram` 与 `Attach().send`。picoquic 自带 TLS 且是 C，集成最省事；
   ngtcp2 成熟、CC 与加密后端可插拔，生产用得多。
2. **msquic 留在专用端口那条线**：它是那条线里成熟度与性能最好的选择，`UVPP_P2P_QUIC_DEDICATED_SOCKET`
   默认 OFF 的语义就是"不在默认路径静默拆双端口"。
3. **已经就位的缝**：`P2pQuicBackendContext::max_datagram_bytes = 1200`（**内层**数据报上限，
   RFC 9000 §14.1 的 Initial 下限；外层 UDP 载荷是 `kP2pQuicMaxOuterDatagramBytes = 1202`）。
   任何后端只要遵守它，并且把 `Attach().send` 的输入当成"裸 QUIC 数据报"、把 `FeedDatagram`
   的输入当成"已剥壳的裸数据报"，就能直接挂到共享 socket 上，不需要知道前缀的存在。

## 四、另一个常被问到的点：能不能让 msquic 用同一个 NAT 映射

不行。NAT 映射的键是本地 `(ip, port)`；msquic 用自己的 socket 就一定是另一个本地端口，也就一定是
另一条映射。所谓"共用 NAT 映射"等价于"共用一个本地端口"，也就是本文讨论的这件事本身。

## 五、落地：`P2pPicoquicBackend`（5.62.0）

推荐路线的第一条已经实现。`include/uvpp/p2p/picoquic_backend.h` 里的
`P2pPicoquicBackend` 是 `P2pQuicBackend` 的一个实现，**自己不持有 socket**：

```cpp
auto be = P2pPicoquicBackend::Create(loop, P2pPicoquicOptions{
    .cert_file = "cert.pem", .key_file = "key.pem",      // 服务端；客户端留空
    .alpn = "uvpp", .local = Endpoint::AnyIpv4(0),
});
auto qt = P2pQuicDataTransport::Create(loop, udp_main, opts, *be);
```

- **入向**：`UdpMainSocket` 剥掉 2 字节前缀后调 `FeedDatagram(from, payload)`，后端把
  payload 拷进 `PICOQUIC_MAX_PACKET_SIZE` 的易变缓冲（picoquic 会原地解头部保护）再
  `picoquic_incoming_packet`。
- **出向**：`Pump()` 调 `picoquic_prepare_next_packet`，把数据报交给 `Attach().send`，由
  `UdpMainSocket::SendPrivate(kQuicPayload)` 加壳发送。
- **批量**：`send` 回调里对端可能立刻回调回本后端，`FeedDatagram` 此时不再递归泵送，而是放进
  有界队列（1024 条），由 `Pump()` 的批次循环先 `DrainInbound()` 再一次性刨发送——帧深恒定，
  顺带把"N 个收到的包"合成"一次发送突发"，正是共享 socket 想要的形状。
- **上限**：`max_datagram_bytes` 是内层 1200（`picoquic_set_mtu_max` + 关 PMTUD），外层
  1202。cap < 1200 时 `Attach()` 返回 `UV_EINVAL`，不 clamp。
- **定时**：给了 `Loop` 就按 `picoquic_get_next_wake_time` 起 `Timer`；给 `nullptr` 就纯靠
  调用方 `Pump()`（单测这么用）。
- **协程入口按值收参**：`Connect`/`Migrate` 是普通函数，立刻拷成值再交给内部协程——协程帧会把
  `const Endpoint&` 存下来，而调用方的临时对象活不到帧被 resume。

单测 `tests/unit/p2p/test_picoquic_backend.cc` 全程**没有 socket**：两个后端用回调互相喂数据报，
跑通 TLS 1.3 握手、双向流往返、cap fail closed、`Migrate()`/`Rollback()` 的 PATH_CHALLENGE。

构建：`-DUVPP_PICOQUIC=ON -DUVPP_PICOQUIC_ROOT=<prefix>`（或逐个指定 include/lib），默认 OFF。

## 六、第二个后端：`P2pNgtcp2Backend`（5.63.0）

picoquic 之后接的是 ngtcp2。选它的理由不是"更快"，而是**形状同样对**：
`ngtcp2_conn_read_pkt()` 吃一段收到的字节、`ngtcp2_conn_write_pkt()` / `writev_stream()`
产出要发的字节，全程不碰 socket，于是和 picoquic 后端共享同一套 `P2pQuicBackend`
接口与同一套"入向 `FeedDatagram`、出向 `Attach().send`"的接线：

```cpp
auto be = P2pNgtcp2Backend::Create(loop, P2pNgtcp2Options{
    .cert_file = "cert.pem", .key_file = "key.pem",   // 服务端；客户端留空
    .alpn = "uvpp", .cc_algo = "cubic",
});
```

crypto 走 **picotls**（与 picoquic 同一份构建），因为系统 OpenSSL 3.0.2 没有 QUIC 用的 TLS
接口，ngtcp2 的 ossl 后端在目标机器上不可用。

### 与 picoquic 后端不同、必须知道的地方

- **入向不需要拷贝**：`ngtcp2_conn_read_pkt()` 的 `pkt` 是 `const`，不像
  `picoquic_incoming_packet()` 会原地解头部保护，`FeedDatagram()` 直接把调用的 span 递进去。
- **发送要自己攒缓冲**：ngtcp2 没有 picoquic `add_to_stream` 那种"库内排队"的接口，
  `writev_stream()` 只是把"当前能发的"写出去。后端因此自己维护 `out`/`out_off`/`out_fin`，
  上限 4 MiB（超了 `UV_EAGAIN`），`out_off` 过 64 KiB 压缩一次；遇到
  `NGTCP2_ERR_STREAM_DATA_BLOCKED` 置 `stream_blocked` 并改为不带流数据地写一轮，把控制帧
  （ACK、MAX_DATA…）先送出去，收到 `acked_stream_data_offset` 再清标志重泵。
- **流要显式开**：客户端在握手确认后才调 `ngtcp2_conn_open_bidi_stream()`（更早会拿
  `NGTCP2_ERR_STREAM_ID_BLOCKED`，因为还不知道对端允许几条），服务端的流由对端开、走
  `stream_open` 回调绑定，`stream_opened` 在这一侧直接置真。
- **迁移按本地地址判定**：ngtcp2 的 precheck 认为"本地地址没变就不是真迁移"（真实 socket 上
  NAT 重绑定会同时换掉两端）。本后端不持有 socket，本地地址只是记账，所以在本地地址会撞上当前
  路径时合成一个不冲突的端口作为路径标识——**不会真去 bind 任何东西**，PATH_CHALLENGE 仍然从
  调用方的 socket 出去。
- **时间戳单位不同**：ngtcp2 用纳秒（`NGTCP2_SECONDS` 基于 ns），picoquic 用微秒；对外统一
  暴露微秒的 `NextWakeTimeUs()`。

### 初始化顺序上踩过的坑（都有单测兜住）

1. `handshake_properties.additional_extensions` 必须是**两个槽位**、第二槽 `type = UINT16_MAX`
   终止，ngtcp2 的 picotls 胶水会把 QUIC transport parameters 写进第 0 槽。
2. `ngtcp2_crypto_picotls_configure_client_context()` 不能省（否则 ClientHello 生成阶段就会
   失败）；`ngtcp2_crypto_picotls_configure_client_session()` 要在 `ptls_client_new()` 之后、
   首写之前调。
3. `ngtcp2_conn_client_new()` 断言客户端不得带 `original_dcid`，而
   `ngtcp2_conn_server_new()` 断言服务端必须带——服务端要填 `hd.dcid` 并置
   `original_dcid_present = 1`，客户端留 0。
4. `conn_new` 还断言 `get_path_challenge_data(2)` 存在，直接挂
   `ngtcp2_crypto_get_path_challenge_data_cb`。
5. **ALPN 由应用决定**：picotls 不会自己挑协议，`on_client_hello` 里必须在匹配成功后调
   `ptls_set_negotiated_protocol()`，否则 EncryptedExtensions 里不会带 ALPN，客户端拿到的是空。
   hook 结构体的 `super` 必须放在首位，才能从 `self` 反推回自己的 `Impl*`。

构建：`-DUVPP_NGTCP2=ON -DUVPP_NGTCP2_INCLUDE_DIR=<ngtcp2>/lib/includes
-DUVPP_NGTCP2_CRYPTO_INCLUDE_DIR=<ngtcp2>/crypto/includes
-DUVPP_NGTCP2_EXTRA_INCLUDE_DIRS=<build>/lib/includes`（`version.h` 是构建时生成的，源码树里
没有），再加 `UVPP_NGTCP2_LIBRARY` / `UVPP_NGTCP2_CRYPTO_LIBRARY`。默认 OFF。

单测 `tests/unit/p2p/test_ngtcp2_backend.cc` 与 picoquic 那组同形：无 socket、两个后端互喂数据
报，跑握手 + ALPN + 双向流往返、cap < 1200 fail closed、`Migrate()`/`Rollback()` 后连接仍可用。
全量单测 1184 / 0 failed。
