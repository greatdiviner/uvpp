# QUIC 与统一 UDP socket：msquic 能不能塞进来，picoquic 怎么塞进来了

> **现状（v7.24.11 起）**：QUIC 后端只有一个——ngtcp2，信令面与 P2P 数据面共用；picoquic 已连同其
> submodule 删除（决策见 `docs/PLAN-SIGNALING.md` 14.8）。本文中 picoquic 各节保留为落地与横评记录。
>
> 旧现状（5.71.0）：P2P 数据面只保留 picoquic 与 ngtcp2 两个后端，xquic 因 CPU 代价高出 3.6x 已从仓库
> 移除（第七、八节保留为当时的评估记录）。picotls / picoquic / ngtcp2 三个源码是 `third_party/` 下
> 的 git submodule，默认由 uvpp 的 CMake 树内构建；两者的 TLS 都统一到 OpenSSL 3（经 picotls），
> 不再有 BoringSSL。
>
> 更新（5.73.0）：msquic 也从仓库移除了，本文第一至六节保留为「为什么 msquic 塞不进来」的
> 评估记录，当前实现只有 picoquic 与 ngtcp2 两条路径。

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
   `QuicBackend::FeedDatagram` 与 `Attach().send`。picoquic 自带 TLS 且是 C，集成最省事；
   ngtcp2 成熟、CC 与加密后端可插拔，生产用得多。
2. **msquic 留在专用端口那条线**：它是那条线里成熟度与性能最好的选择，`UVPP_P2P_QUIC_DEDICATED_SOCKET`
   默认 OFF 的语义就是"不在默认路径静默拆双端口"。
3. **已经就位的缝**：`QuicBackendContext::max_datagram_bytes = 1200`（**内层**数据报上限，
   RFC 9000 §14.1 的 Initial 下限；外层 UDP 载荷是 `kP2pQuicMaxOuterDatagramBytes = 1202`）。
   任何后端只要遵守它，并且把 `Attach().send` 的输入当成"裸 QUIC 数据报"、把 `FeedDatagram`
   的输入当成"已剥壳的裸数据报"，就能直接挂到共享 socket 上，不需要知道前缀的存在。

## 四、另一个常被问到的点：能不能让 msquic 用同一个 NAT 映射

不行。NAT 映射的键是本地 `(ip, port)`；msquic 用自己的 socket 就一定是另一个本地端口，也就一定是
另一条映射。所谓"共用 NAT 映射"等价于"共用一个本地端口"，也就是本文讨论的这件事本身。

## 五、落地：`PicoquicBackend`（5.62.0）

推荐路线的第一条已经实现。`include/uvpp/p2p/picoquic_backend.h` 里的
`PicoquicBackend` 是 `QuicBackend` 的一个实现，**自己不持有 socket**：

```cpp
auto be = PicoquicBackend::Create(loop, PicoquicOptions{
    .cert_file = "cert.pem", .key_file = "key.pem",      // 服务端；客户端留空
    .alpn = "uvpp", .local = Endpoint::AnyIpv4(0),
});
auto qt = QuicDataTransport::Create(loop, udp_main, opts, *be);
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

构建：`-DUVPP_PICOQUIC=ON`，默认 OFF。源码来自 submodule `third_party/picoquic`（连同
`third_party/picotls`，`git submodule update --init --recursive` 后 CMake 树内自动构建）；
没有初始化 submodule 时回退到旧的外部前缀方式 `-DUVPP_PICOQUIC_ROOT=<prefix>`（或逐个指定 include/lib）。

## 六、第二个后端：`Ngtcp2Backend`（5.64.0）

picoquic 之后接的是 ngtcp2。选它的理由不是"更快"，而是**形状同样对**：
`ngtcp2_conn_read_pkt()` 吃一段收到的字节、`ngtcp2_conn_write_pkt()` / `writev_stream()`
产出要发的字节，全程不碰 socket，于是和 picoquic 后端共享同一套 `QuicBackend`
接口与同一套"入向 `FeedDatagram`、出向 `Attach().send`"的接线：

```cpp
auto be = Ngtcp2Backend::Create(loop, Ngtcp2Options{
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

构建：`-DUVPP_NGTCP2=ON`，默认 OFF。源码来自 submodule `third_party/ngtcp2`，树内构建（`lib/ngtcp2_*.c`
加 `crypto/picotls/picotls.c` + `crypto/shared.c`，`version.h`/`config.h` 由 uvpp 的 CMake 生成到构建树；
不直接 `add_subdirectory(ngtcp2)` 是因为 ngtcp2 与 picotls 的 CMake 都会创建名为 `check` 的自定义目标，
而同名目标不允许共存）。没有初始化 submodule 时回退到旧的外部前缀方式：`UVPP_NGTCP2_INCLUDE_DIR` /
`UVPP_NGTCP2_CRYPTO_INCLUDE_DIR` / `UVPP_NGTCP2_EXTRA_INCLUDE_DIRS` / `UVPP_NGTCP2_LIBRARY` /
`UVPP_NGTCP2_CRYPTO_LIBRARY`。

单测 `tests/unit/p2p/test_ngtcp2_backend.cc` 与 picoquic 那组同形：无 socket、两个后端互喂数据
报，跑握手 + ALPN + 双向流往返、cap < 1200 fail closed、`Migrate()`/`Rollback()` 后连接仍可用。
全量单测 1184 / 0 failed。

## 七、第三个后端：`P2pXquicBackend`（5.65.0，5.71.0 已移除）

xquic 的形状和 picoquic、ngtcp2 都不同：它有一个**engine**，连接表在 engine 里，应用把
"一个字节数组 + 一对地址 + 收包时刻"塞进 `xqc_engine_packet_process()`，出向由
`write_socket` 回调吐出来。整个 API 里没有任何 socket——正是 `UdpMainSocket` 想要的形状。

### 为什么最终没有用独立 .so

最初的想法是把 xquic + BoringSSL 关进 `libuvpp_quic_xquic.so`（`-fvisibility=hidden` +
`-Wl,-Bsymbolic`），理由是 uvpp 已经链了 OpenSSL 3.0.2 与 picotls，BoringSSL 的
`SSL_*`/`CRYPTO_*`/`EVP_*` 与它同名。实际动手时发现两点：

1. libuvpp 是**静态库**。后端类派生自 `QuicBackend`，若放进独立 .so，这个 .so 自己也要
   链一份 libuvpp——同一进程里两份静态库意味着两个 `QuicBackend` 类型（RTTI/vtable 身份
   不同）和两套全局状态，跨边界返回 `shared_ptr` 是未定义行为。
2. 改为"只从宿主可执行文件解析符号"（`-rdynamic` + 未定义符号）会要求每个使用方都开
   `ENABLE_EXPORTS`，把库的使用姿势绑死在插件模型上。

所以改成**编译期隔离**：BoringSSL 用 `-DBORINGSSL_PREFIX=UVPP_BSL` 重新编译，其
`include/openssl/prefix_symbols.h`（BoringSSL 已把它做成随源码签入的文件）会用
`#pragma redefine_extname` / 宏把每个公开符号改名成 `UVPP_BSL_*`；xquic 再以
`-DBORINGSSL_PREFIX=UVPP_BSL` 编译，于是它调用的是 `UVPP_BSL_SSL_CTX_new` 这一类名字。
两份 crypto 在同一个静态库里共存，互不插桩，也没有 dlopen。

验证方式：`nm -g --defined-only libcrypto.a | grep ' T UVPP_BSL_'` 有 2595 个符号，且
`grep ' T \(SSL_\|CRYPTO_\|EVP_\)'` 为空。

### 与另外两个后端的差异

- **角色在创建时固定**：xquic 的 engine 在 `xqc_engine_create()` 时就决定了
  `XQC_ENGINE_CLIENT` / `XQC_ENGINE_SERVER`，不像 ngtcp2 可以靠"有没有人调 `Connect()`"推断。
  因此 `P2pXquicOptions` 增加 `server` 字段，服务端必须给证书/私钥。
- **服务端默认连接参数必须显式设置**：不调 `xqc_server_set_conn_settings()` 时，每个被接受的
  连接的空闲定时器以 0 间隔起算，第一条 Initial 进来就被当空闲超时关掉。
- **`recv_time` 必须是墙钟微秒**：xquic 的 `xqc_monotonic_timestamp` 默认就是
  `gettimeofday()`（见 `src/common/xqc_time.c`），传 0 会让所有定时器算在 1970 年，连接立刻超时。
  `set_event_timer` 给的 `wake_after` 也是同一时钟上的相对微秒。
- **地址校验（token）默认关闭**：P2P 两端都在 NAT 后面，握手前多一个 Retry 往返得不偿失。
  `conn_retry_packet_condition_check` 返回 `XQC_FALSE`，xquic 就直接接受 Initial；同时必须给
  `conn_send_packet_before_accept` 一个写回调，否则它连重试包都发不出去（`send retry packet
  failed, conn_send_packet_before_accept is NULL`）。
- **流是推送式的**：数据到了走 `stream_read_notify`，后端在回调里把 `xqc_stream_recv()` 抽干，
  存进 `P2pXquicStream` 的入向缓冲再唤醒读者；写侧 `xqc_stream_send()` 会缓冲，返回
  `-XQC_EAGAIN` 表示窗口满，等 `stream_write_notify` 继续——所以后端的 `out` 队列只是"xquic 没
  收下的残余"，上限 4 MiB。
- **客户端发起连接用的是半内部 API**：`xqc_client_connect()` 声明在
  `src/transport/xqc_client.h`（xquic 自己的 HTTP/3 层也这么用），是唯一"把对端地址当参数传
  进去、而不是传 socket"的入口；因此 CMake 里要多给一个 `UVPP_XQUIC_SRC_DIR`。
- **迁移是反应式的，没有主动探测**：xquic 在新地址的报文到达时自己做 RFC 9000 §9 路径校验，
  但没有"现在去验证这条新路径"的原语。`Migrate()` 因此返回 `UV_ENOTSUP`（fail closed），
  `Rollback()` 是空操作，`stats().path_challenges_sent` 永远为 0——这是能力差异，不是缺陷。

构建：`-DUVPP_XQUIC=ON -DUVPP_XQUIC_INCLUDE_DIR=<xquic>/include
-DUVPP_XQUIC_SRC_DIR=<xquic>/src -DUVPP_XQUIC_LIBRARY=<build>/libxquic-static.a
-DUVPP_BORINGSSL_INCLUDE_DIR=<boringssl>/include -DUVPP_BORINGSSL_SSL_LIBRARY=<build>/libssl.a
-DUVPP_BORINGSSL_CRYPTO_LIBRARY=<build>/libcrypto.a`。xquic 本身要用
`-DSSL_TYPE=boringssl -DSSL_INC_PATH=... -DSSL_LIB_PATH="libssl.a;libcrypto.a"
-DCMAKE_C_FLAGS="-DBORINGSSL_PREFIX=UVPP_BSL"` 构建（它的 `xquic-static` 目标才是我们要的，
`xquic` 目标是带 version-script 的 .so，`xqc_client_connect` 不在导出表里）。默认 OFF。

### 初始化顺序上踩过的坑（都有单测兜住）

1. **`alp_ctx` 会被 xquic 释放**：`xqc_engine_register_alpn(..., ap_cbs, alp_ctx)` 的最后一个参数
   会被 `xqc_engine_free_alpn_list()` 在 `xqc_engine_destroy()` 里 `xqc_free()` 掉。传
   `&impl` 等于把自己的后端对象交给引擎去 free：销毁时连接关闭通知就作用在已释放内存上，
   析构直接段错误。本后端传 `nullptr`，所有回调都从**连接的** user_data 取上下文——那是 xquic
   从不释放的。
2. **`stream_create_notify` 的第二个参数是"流自己的" user_data**，对端开的流这里是 NULL，
   拿它当连接上下文就永远绑不上（现象：对端已经 `recv_bytes:4`，本侧 `stream()` 还是空）。
   正确做法是 `xqc_get_conn_user_data_by_stream(stream)`，在这个回调里再
   `xqc_stream_set_user_data(stream, impl)`，后续读写/关闭回调就有了上下文。
3. **BoringSSL 的 `include/` 不能进 uvpp 的 include 路径**：xquic 的公开头并不引用它，而它会遮蔽
   `src/transport/tls.cc` 需要的 OpenSSL 3 头（BoringSSL 没有 `SSL_CTX_set_ciphersuites`、
   `ASN1_TIME_to_tm`）。所以 `UVPP_BORINGSSL_INCLUDE_DIR` 只做校验，不加入 `target_include_directories`。
4. **服务端不接受 Retry** 时 `conn_send_packet_before_accept` 也必须给写回调，否则连重试包都发不出去
   （`send retry packet failed, conn_send_packet_before_accept is NULL`）。

排查时可用 `UVPP_XQUIC_LOG=error|warn|info|debug` 打开 xquic 自己的日志（打到 stderr，
默认关闭，不影响生产路径）。

单测 `tests/unit/p2p/test_xquic_backend.cc` 四个用例：无 socket 握手 + ALPN + 双向流往返、
cap < 1200 fail closed、`Migrate()` 明确拒绝且链路仍可用、2 MiB 单次入队的大块传输（见第八节）。
三个 QUIC 后端（picoquic + ngtcp2 + xquic）同时编进同一个 `uvpp_tests` 二进制后全量 1220 / 0 failed，
静态库里两份 crypto 不互相插桩。

## 八、三后端同机横评，以及它抓到的两个真 bug（5.67.0）

`benchmarks/quic_backends.cc`（可执行文件 `uvpp_bench_quic_backends`，`UVPP_BUILD_BENCHMARKS=ON` 且至少
开一个后端时才注册）把三个后端放进同一个进程、**不经内核**：两侧都只走 `Attach().send` 与
`FeedDatagram()`，出向报文先入队，每轮 `pump(client) → 投递 → pump(server) → 投递 → 抽干服务端流`。
抽干用 `Stream::Read()`：一次 resume 能完成就取走，没完成说明它挂起了，直接释放这一帧（取消等待），
下一轮再读——不能对挂起的帧手动 resume，后端自己的 `Wake()` 也会 resume 同一个句柄。没有进度的轮次
睡 100 µs，让协议栈基于墙钟的 ACK 延迟 / PTO 定时器有机会触发。

用法：`uvpp_bench_quic_backends [--mib 16] [--chunk 16] [--rounds 5]`（`UVPP_QBENCH_DEBUG=1` 打印每轮
进度，`UVPP_QBENCH_PROF=1` 打印各阶段耗时）。指标为 MiB/s、user/sys ms、cpu-ms/MiB、报文数与
`wire/pay`（线上字节 / 有效载荷字节）。轮次按 A B（当时含 xquic 为 A B C）交替而不是一个后端跑完再换下一个：这台
2 vCPU 机器的后台负载一分钟内会漂 2–3 倍，分块跑等于拿不同的机器作对比。实测（16 MiB、16 KiB
分块、2 核机器、5 个交替轮次取最好，xquic 为默认 `ack_frequency=8`）：

| 后端 | MiB/s | cpu-ms/MiB | 相对 CPU | datagrams | wire/pay |
|---|---|---|---|---|---|
| ngtcp2 | 125.8 | 7.7 | 1.00x | 16012 | 1.045 |
| picoquic | 62.6 | 13.4 | 1.74x | 14941 | 1.032 |
| xquic | 9.9 | 100.0 | 3.60x | 16044 | 1.036 |

绝对值随宿主机负载浮动（同样的代码在不同窗口里整体能差 2–3 倍），排序与相对 CPU 差距稳定。
`P2pXquicOptions::ack_frequency` 是这轮加的旋钮（默认 8，0 = xquic 原来的 2）：在空载窗口里
8 相对 2 把 ACK 报文砍掉约 25%、xquic 的 cpu-ms/MiB 从 34.5 降到 27.9；它换的是丢包信号变慢，
小报文交互场景可以设回 0。

这测的是**适配层 + 协议栈本体的 CPU 代价**（TLS 1.3 记录层、帧封装、ACK、流记账），不是网络基准，
不要当作对外性能结论引用。

它抓到并修掉的两个真 bug：

1. **ngtcp2 收流后从不交还流控额度**：`OnRecvStreamData()` 把字节交给流缓冲后没有
   `ngtcp2_conn_extend_max_stream_offset()` / `ngtcp2_conn_extend_max_offset()`，发送方在初始窗口
   （单流 256 KiB、连接 1 MiB）用完后永久停住——bench 里正好停在 262144 字节。修好后同测例搬到
   16 MiB。回归测试 `ngtcp2_backend.bulk_transfer_past_the_initial_flow_control_window`
   （不带修复时 `262144 != 1048576`）。
2. **xquic 一次入队超过一个流窗口时尾部滞留**：`QueueStreamData()` 的 `FlushOut()` 把窗口放不下的
   余量留在 `out`，原设计指望 `stream_write_notify` 回调续推；但该回调只调 `Pump()`，而 `Pump()` 不调
   `FlushOut()`，于是 16 MiB 单轮入队时停在 27147 字节再也不动。修法是在 `Pump()` 的
   `xqc_engine_main_logic()` 前后各补一次 `FlushOut()`。回归测试
   `xquic_backend.bulk_transfer_queued_in_one_call_drains_to_the_end`（2 MiB 单次入队）。

另外记一笔排查教训：bench 最初版本在读取协程挂起后仍反复手动 resume，等于和后端的 `Wake()` 抢着
resume 同一个帧，读出"同一 1 MiB 被重复返回 64 次"的假象——那是 bench 的错，`Stream::ReadInto` /
`ReadChunk` 本身没有问题。
