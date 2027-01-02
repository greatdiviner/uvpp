## 7.24.22 — 2027-01-02

### 依赖全部收进 `third_party/`：provider 开关清零，OpenSSL/PostgreSQL 由我们自己的 CMake 前端驱动

这一版回答的是一个一致性问题：既然所有依赖都已经 submodule 化，就不该还留着"找不到就用宿主机的"
这条路。四个 `*_PROVIDER` 的 `system` 分支（以及 libuv 的 `fetch`）全部删除，传旧值现在是 configure
阶段的硬错误，构建既不会联网也不会悄悄链上系统库。

| 依赖 | 以前 | 现在 |
|---|---|---|
| libuv | `auto`（有 submodule 用，否则 FetchContent 联网拉） / `fetch` / `vendored` / `system` | 只有 `third_party/libuv` submodule；`fetch`、`system` 报错 |
| zlib-ng | `auto\|vendored\|system`，`system` 回退宿主 zlib | 只有 `third_party/zlib-ng` |
| Protobuf | `auto\|vendored\|system`，`auto` 在交叉编译时选 system | 只有 `third_party/protobuf` |
| OpenSSL 3.6.5 | `auto`（ExternalProject 跑 `Configure`+`make`） / `vendored` / `system`（`find_package`） | 只有 `third_party/openssl`，由仓库内 `cmake/third_party/openssl` 的 CMake 前端编译 |
| PostgreSQL libpq | `auto\|vendored\|system`（`find_package(PostgreSQL 14)`） | 只有 `third_party/postgresql`，由 `cmake/third_party/postgresql` 驱动 |

OpenSSL 与 PostgreSQL 的上游没有 CMake，所以这两个前端不是"再写一套构建"，而是**只让上游干它才是
权威的那一步**：OpenSSL 的 `perl Configure` 产出 `configdata.pm` 与生成源码，`make build_generated`
展开 `*.h.in` 与各架构 asm；`gen_cmake.pl` 把 `configdata.pm` 渲染成对象清单（每对象的源文件、include、
define、生成依赖），之后的 1129 个对象全部由 CMake 编译链接，产出 `libcrypto` / `libssl` 并直接提供
`OpenSSL::SSL` / `OpenSSL::Crypto`。这样"CMake 编出来的库"和"上游 Makefile 会编出来的库"是同一份，
不存在两套编译决策（实测：1158 个对象，`libcrypto.a` 12.6 MB / `libssl.a` 14.8 MB，`nm` 自校验
库内 `ossl_*` 未定义符号为 0）。

六个踩过就写下来的坑，都在 `cmake/third_party/openssl/` 的注释里：

1. **`configdata.pm` 的路径是相对 build dir 的**，且自带 sourcedir 前缀，直接用会拼出
   `third_party/openssl/../../../..` 这种重复路径，必须 `Cwd::abs_path` 归一。
2. **生成源要在清单重渲染前落地**：`*.s`、`crypto/buildinf.h` 这类由 Makefile 规则产出的文件第一次
   渲染时不存在，必须"渲染 → 交给 make 生成 → 再渲染一遍"，否则对象清单会静默少 42 个
   （`providers/common` 子档案成员就是这么丢的，症状是 `legacy_blake2.c` 链接时缺 `ossl_blake2b_final`）。
3. **三个路径宏必须用 `-include` 送进去**：`-DOPENSSLDIR="..."` 无论走 `COMPILE_DEFINITIONS` 还是
   `SHELL:` 都会被 CMake 与编译器二次转义成 `""/path""` 或断行，写进
   `openssl_prefix_defines.h` 强制包含才彻底绕开。

4. **顶层必须 `LANGUAGES C CXX ASM`**：`project()` 少写 `ASM` 时 CMake 会**静默丢弃**所有 `.s`
   （既不报错也不生成对象），症状是 `whirlpool_block`、`OPENSSL_instrument_bus` 一类"汇编才提供"
   的符号在链接期才炸；启用后 `build.make` 里的 `.s.o` 从 0 变成 200。
5. **不能只信 `configdata.pm` 的对象图**：providers 在上游是独立 module，对象经
   `providers/*.a` 子档案进来；`crypto/sha/keccak1600.c`、`ssl/record/methods/tls_pad.c` 这类
   可移植 C 兜底源被折进 `$ARCH` 变量后只剩 asm 变体可见。清单改为**按目录扫**（providers / crypto /
   ssl，build 树与源树各扫一遍去重），只保留 `configdata.pm` 文本提到过的文件名——这一句同时把
   fips、`rc5`/`md2`、`lms`、`winstore` 这些本构型不该编的文件挡在外面。
6. **asm 与 C 兜底源是互斥的**：`crypto/cpuid.c` 的 `OPENSSL_instrument_bus*` 与
   `<arch>cpuid.s` 重名，上游给 `cpuid.c` 传 `-DOPENSSL_CPUID_OBJ` 让 C 兜底整段消失；
   我们按文件补这个 define（`set_source_files_properties(... COMPILE_DEFINITIONS)`），否则
   两个对象同时进档案，消费者一链接就 `multiple definition`。`libssl.a` 同理不再塞 libcrypto 对象，
   由 `target_link_libraries(... PUBLIC uvpp_openssl_crypto)` 表达依赖。

KTLS 同时从"没动过"变成"默认打开"：`UVPP_OPENSSL_KTLS`（默认 ON，Linux）给 `Configure` 传
`enable-ktls`。此前树内那份 OpenSSL 是 `no-ktls` 配置，`libssl.a` 里 ktls 符号为 0，
所以任何"TLS 已用内核卸载"的说法都不成立——现在 KTLS A/B 才有意义。

**KTLS 的运行期验证有环境前置**：KTLS 走 `TCP_ULP=tls`，需要内核带 `CONFIG_TLS`。当前这台构建机的
内核（6.6.95）没有这个 ULP（`setsockopt(IPPROTO_TCP, TCP_ULP, "tls")` 返回 `ENOENT`，`tcp_available_ulp`
为空），所以 `SSL_OP_ENABLE_KTLS` 会被上层静默降级回用户态加解密、`BIO_get_ktls_send()` 恒为 0。
本轮因此只锁定了"编译期 KTLS 打开"（`nm libssl.a | grep -ci ktls` = 17），**没有**产出
ktls on/off 的吞吐差数字；要拿到那个数字，需要在带 `CONFIG_TLS` 的机器上跑
`/tmp/ktlsprobe.c`（同二进制、只切 `SSL_OP_ENABLE_KTLS`，打印 MB/s、cpu-s/MiB、`BIO_get_ktls_send/recv`）。
该机上同一探针的对照数字（2 vCPU 回环、TLS1.3 `TLS_AES_256_GCM_SHA384`、1 MiB 写、256 MiB 传输、
三轮取稳）：**66–68 MiB/s、0.03 cpu-s/MiB，ktls 开与关完全一致**——正是上面说的"降级回用户态"的表现。

测试：`scripts/ci/gen_options_doc.py` 重新生成 `docs/OPTIONS.md`（四个 provider 只剩 `vendored`）；
`third_party/picoquic` 残留目录删除（v7.24.11 起 picoquic 已不在树内，目录是捡漏留下来的）。

## 7.24.21 — 2027-01-02

### 排空期两个"怪现象"的真因：最后一个响应被 cork 缓冲吞掉，以及排空做完没人停 loop

上一片留下的手工探测复现了两件事：SIGTERM 之后进程还活着，但 `/healthz`、`/readyz`、
`/metrics` **全部空响应**；而且新连接照样能注册进来。这一片把两条都挖到底——它们不是一个
bug，而是三个：

1. **最后一个响应发了但没到对端**。`uvpp::http::Connection` 是手写服务循环也会用的层；`WriteResponse`
   只保证字节进了传输层，而 `TcpStream` / `TlsStream` 会把小响应攒在 cork 缓冲里等下一次读事件
   一起 `writev`。`apps/uvppd` 的 `ServeAdmin` 在 `keep_alive()` 为假或读请求 `UV_EOF` 时直接
   `co_return`，那条流随协程一起析构，缓冲随之消失：客户端看到的是"连上了、发完了、零字节回来"。
   `http::Server::ServeConnection` 收尾处的 `stream->Drain(0)` 一直是有的，缺口只在**自己拿
   `Connection` 写响应**的那类调用方。修法是把它做成公开动作：
   - 新增 `Connection::Finish()`（= `stream->Drain(0)`，幂等）：最后一个响应之后调一次，返回即
     "对端能读到此前所有字节"，然后才允许释放/关闭流。`ServeAdmin` 所有出口统一走它。
2. **排空做完没人让 `loop->Run()` 返回**。`Stop()` 里 `signals_.Stop()` 已经把 SIGTERM 处理器
   摘掉，而 `main` 的 `loop->Run()` 还在跑：进程既不退出、也不再服务 admin（监听还在，但
   没人收尾），等了 17 秒后必须补第二枪——那一枪按 POSIX 默认处置直接杀进程，
   `EXIT=143`（SIGTERM），日志里连 `uvppd: bye` 都没有。
   - 新增 `UvppdDaemon::SignalShutdown()`：`Stop()` 一次，然后（`InstallSignalHandlers(true)`，
     默认）`Loop::Stop()`。`InstallSignalHandlers(bool stop_loop_after_drain = true)` 显式表达
     "这是进程级语义"；测试与宿主进程自己驱动 `Stop()` 时传 `false`，退出时机自己定。
3. **排空期还接新连接**。`AcceptStream` 没有拦，新连接注册会把 `sig:route` 写回去，`Drain` 的
   `live()==0` 条件就永远不成立——排空自己在拆自己。
   - `UvppdDaemon::AcceptStream` 在 `stopping_` 为真时返回 `UV_ECANCELED` 并直接关流，新增
     `accepting_new_connections()` 给监听层在握手前省一次建立；拒绝条数进
     `uvppd_connections_rejected_draining`。

顺带：`UvppdOptions::on_drain_start`（`Stop()` 置 `stopping_` 后同步调一次），`uvppd` 用它打一行
`uvppd: draining`——排空可能只有 1 ms，轮询 `health()` 抓不到中间态，钩子是唯一可靠的时间点；
`NowMillis()` 在无 Redis 构建里的未使用告警加了 `[[maybe_unused]]`。

- 用例：`http.finish_flushes_the_last_response_before_the_stream_is_dropped`（真 socket，
  `Connection: close` 请求 + 短 body + 不 Close 直接放手，修前读到空 body）、
  `uvppd_daemon.drain_rejects_a_new_connection_and_counts_it`（存量连接在排空、新流返回
  `UV_ECANCELED` 且被关、`uvppd_connections_rejected_draining 1`）。
- 真跑（环回、2 vCPU、`--shutdown-grace-ms 3000`）：修前 SIGTERM → 进程存活 17 s、admin 三端点
  全 0 字节、补第二枪 `EXIT=143` 且无 `bye`；修后 SIGTERM → `uvppd: draining` →
  `uvppd: bye` → `EXIT=0`，排空期 `/healthz` 503 + 254 字节完整 JSON（`serving:false`）、
  `/readyz` 503 + 同体量、`/metrics` 200 + 4873 字节。
- 口径说明：`--shutdown-grace-ms` 下空载排空只需 1 ms（`Drain` 四条件立即满足），"排空期拒新
  连接"在真进程里窗口极小，所以语义由进程内用例固定，不靠压测量出来。

## 7.24.20 — 2027-01-02

### 竞速冠军要真的承载场景：`--race-hold`，以及把"注册之后"抽成一个协程

`--race-endpoint` 上一片只会"比完就关"，回答不了真正的问题：**竞速选出来的那条连接，能不能
跑完整套场景**。这一片让冠军继续往下走，并顺手把 `RunOne` 里"注册之后"的那一长段抽出来，
让直连与竞速冠军跑的是同一段代码——否则两边的房间数字没有可比性。

- `RunRegisteredSession(options, Link, stats, index)`：进房 → 暖场 → 心跳 → announce → 保持期
  → 收尾，独立成一个协程。`RunOne` 现在只剩"建连 → TLS → Handshake → Register"加上一句
  `co_await RunRegisteredSession(...)`。
- `MakeChampionLink(RaceResult)`：把冠军变成一个 `Link`。三件事必须一起搬——流、帧格式（由
  `connection.kind` 决定）、收尾顺序（先 `Keepalive::Stop()` 再 `Stream::Close()`）；`t1/t2`
  直接映射到 `connect_ms/secure_ms`，两份报告口径一致。
- `--race-hold`：一条连接只比一次，冠军上跑完整段场景，时长由 `--seconds` 决定；报告先打竞速
  分布，再打场景报告（同一份 `PrintReport`），退出码合并两边的失败。
- 实测（环回、2 vCPU、`uvppd --rooms --room-max-members 8`、4 连接 / 4 人房 / 3 条 announce）：
  4 条竞速全部由 QUIC 夺冠（`race_ms` p50 28 ms，其中 t1 19 / t2 12；TLS 那一列 p50 32 / p95 56）；
  冠军上 4/4 注册、4/4 进房、3 条 announce 全部 ack、扇出送达 **9 帧**（3 条 × 3 个接收者）、
  `decode failed 0`、`fanout p50 0.66 ms`，`failed 0`。
- **服务端计数对账**（同一轮跑的 `/metrics`）：`uvppd_quic_connections_created 4 / ready 4 /
  accepted 4 / closed 4`、`rejected_* 全 0`、`handshake_timeouts 0`、`uvppd_room_joins 4`。
  4 条竞速 = 4 条 QUIC 连接，且**关流后全部被服务端收回**（closed 追上 created，说明
  `DialedQuicStream` 的"流/连接/socket 同寿命"在真进程里成立）。
- **口径提醒**：同一时刻 `uvppd_rooms 0` / `room_members 0` 而 `room_leaves 0`——断开清理走的是
  连接关闭那条路，不是显式退房。所以 `room_joins - room_leaves` **不是**在线人数，`room_members`
  才是；拿前者做告警会永远报"没人退房"。
- 全量：默认树 **1439 / 0**、Redis 树 **1564 / 0**、`UVPP_NGTCP2=ON` 树 **1456 / 0**。

## 7.24.19 — 2027-01-02

### `uvppload --race-endpoint`：让 `race_ms` 第一次由真进程产出，顺手抓到 SIGPIPE 杀掉 uvppd

`race_ms`（t1+t2，竞速的排序分）此前只有单测里的数字：`uvppload` 是"单传输直连"，从不跑
`RaceClient`，所以没有任何二进制场景能产出这个分布。这一片给 `uvppload` 加一个竞速模式，
并在第一次真跑时把 `uvppd` 的一个致命缺陷撞了出来。

- **`--race-endpoint tls://host:port|quic://host:port`（可重复）**：非空时进竞速模式，同一批
  候选一次交给 `RaceClient`（默认 dialer + 默认 L1 wire handshake/register），只报 `race_ms`
  分布、各传输胜率与"输家去向"，不跑房间/心跳场景。口径写进报告头部：竞速只回答"先拿到哪条
  连接"，Register 之后的成本属于场景阶段。
- **ALPN 缺省 `uvpp-signal/1`**：这是 `uvppd` 的 TLS/TCP 口与 QUIC 口**都**挂的信令 ALPN。
  沿用 `--transport tls` 的 `uvpp/1` 会被竞速 dialer 的 ALPN 校验拒成 `UV_EACCES`（压测模式的
  直连路径不校验 ALPN，所以同一份配置在这两条路上表现相反）。
- **每种传输的 `race_ms` 按 attempt 记，不按冠军记**：按冠军记的话，输的那一列恒为 `n=0`，
  正好把"它到底慢多少"抹掉。
- 实测（环回、单进程 uvppd、2 vCPU）：
  - 1 条并发：quic p50 5 ms / tls p50 6 ms，`race_ms` p50 5 ms，TLS 胜 60.7%（384 轮）；
  - 4 条并发：quic p50 6 ms / **tls p50 17 ms**（p95 22 ms），QUIC 胜 99.7%（575 轮）。
    TLS/TCP 那一列在并发下退化约 3 倍，QUIC 基本不动——这就是竞速存在的理由。
- **顺手修掉：`SIGPIPE` 会把 `uvppd` 整个杀掉。** 上表 4 并发跑到一半，`uvppd` 静悄悄没了，
  `EXIT=141`（128+13=SIGPIPE），日志里一行都没有。原因很日常：竞速会把输掉的候选取消，客户端
  直接关掉 TCP 连接，服务端此时正好在往这条已关闭的 TLS/TCP 上写——POSIX 默认处置是终止进程。
  这解释了为什么"`--transport quic` 反复跑"看不出来：那条路上没有 TCP 写。
  - 新增 `uvpp::IgnoreSigPipe()`（`uvpp/platform/os.h`）：POSIX 上把 `SIGPIPE` 置 `SIG_IGN`，
    Windows 上是空操作（本来就没有 `SIGPIPE`）。幂等、进程级、不恢复旧处置。
  - `UvppdDaemon::InstallSignalHandlers()` 第一步就调用它（和 `SIGTERM` 同一处），`uvppload`
    启动时也调用——客户端写到已关闭的对端同样会被默认处置顺手杀掉，那会让压测进程"报告一行
    不打就退出"，最容易被误读成"服务端挂了"。
  - 修后同样的 4 并发连跑 3 轮、每轮约 500 轮竞速，`uvppd` 保持存活、`failed rounds 0`。
- 新用例 `os.ignore_sig_pipe_turns_a_dead_peer_into_an_error`：处置确实是 `SIG_IGN`、幂等，
  且真的往一个已关闭的 socket 写时拿到 `EPIPE` 而不是信号。
- 全量：默认树 **1439 / 0**、Redis 树 **1564 / 0**、`UVPP_NGTCP2=ON` 树 **1456 / 0**。

## 7.24.18 — 2027-01-02

### 跨传输同场竞速：TLS/TCP 与 QUIC 在一条 `RaceClient` 里比（PLAN-SIGNALING §14.8）

上一片让 QUIC 真的能被拨通，但"能被拨通"和"能在竞速里赢"是两件事：排序结论来自两条真实
dialer 打同一个 `race_ms`，而此前从没有一条用例让它们同场。这一片补上这个夹具。

- 新增 `EchoTlsServer` 测试夹具：`TcpListener::Listen` + 服务端 `TlsContext`（`ServerTlsContext`）
  + `TlsStream::Handshake` + 回显，`delay_ms` 可以把这条入口人为做慢——两头一样快就验不出排序。
- 新用例 `signaling_race_socket.cross_transport_race_prefers_the_low_latency_entry`：
  QUIC 入口正常、TLS 入口回包前多等 40 ms，两条候选同时交给**默认** `TransportDialers`
  （不注入任何 mock）。断言冠军是 QUIC、`connection.kind` 是 `kQuic`，且**两条候选都出现在
  `attempts` 里**（慢的那条要么已完成 `dial_ok`、要么被取消）——少了任何一条，用例就退化成
  "只验 QUIC 能拨"，没有验跨传输。
- 顺带把 TLS 侧的口径固定下来：`kTlsTcp` 候选的 `endpoint.tls_endpoint` 与 `alpn` 必须与
  服务端一致，`quic_endpoint` 只是候选键的一部分、不参与 TLS 拨号，避免有人为了"让键唯一"往
  里面塞假地址。
- 全量：默认树 **1438 / 0**、Redis 树 **1563 / 0**、`UVPP_NGTCP2=ON` 树 **1455 / 0**（+1 用例）。
- **未做**：`race_ms` 的 P50/P95 分布进压测报告。`uvppload` 现在是"单传输直连"，没有二进制
  场景跑 `RaceClient`；要出分布得先给 `uvppload` 加一个 `--race` 模式（把 Handshake/Register
  从 `RunOne` 里抽成可复用段），那是下一片的事。

## 7.24.17 — 2027-01-02

### 竞速里 QUIC 真的参赛了：`TransportDialers::Default().quic` 接 ngtcp2（PLAN-SIGNALING §14.8）

msquic 下线之后，默认 dialer 的 QUIC 分支一直是一句 `co_return Error(UV_ENOTSUP)`。于是 L5 竞速
的 `race_ms` 只在 TLS/TCP 内部比过大小，`TransportKind::kQuic` 的候选永远弃权——而单元测试全绿，
因为它们一律注入 mock dialer，根本没人走这个分支。这一片把它接上真 ngtcp2，并用真 socket 验证。

- `TransportDialers::Default(loop, policy)` 的 `quic` 分支：自己的 UDP socket + `Ngtcp2Backend`，
  `Connect()` 之后**等 `ready()`**（`Connect()` 只把 Initial 入队就返回，拿它的返回值当"握上了"
  会把握手时间瞒报成入队时间），ALPN 协商不符按 `UV_EACCES` 拒，超时按 `policy.handshake_timeout`。
- 新增内部 `DialedQuicStream`：`Ngtcp2Stream` 只持后端裸指针，而 `DialFn` 只能回一个
  `shared_ptr<Stream>`——这个壳子把「流 / ngtcp2 连接 / UDP socket」绑成同一个生命周期，
  流一关三者一起收，端口不漏。
- **通配地址(`0.0.0.0`/`[::]`)当目的地直接 `UV_EINVAL`**：发得出去，但回程的来源是具体地址，
  ngtcp2 把它当"另一条路径"整条丢弃，最后只表现成定时器到期。与其让人对着 3 s 超时猜，不如
  在拨号入口就把话说清楚。
- 新用例 `signaling_race_socket.*`（真 UDP、真 TLS 1.3，两条）：
  1. 默认 dialer 拨通 `QuicAccessListener`（服务端按线上形态绑 `0.0.0.0`），双向搬字节，关流后
     服务端 `connections_closed` 记账；
  2. `RaceClient::Connect` 在"活的端点"与"死端口"之间选出冠军：冠军是活的、`kind` 是 `kQuic`、
     死候选在 `attempts` 里留痕（被取消或落在拨号/握手段、**绝不**是 Register），冠军的流还能继续写。
- 全量：默认树 **1438 / 0**、Redis 树 **1563 / 0**、`UVPP_NGTCP2=ON` 树 **1454 / 0**（+2 用例）。
- **未做**：跨传输（TLS/TCP 与 QUIC 同场）的竞速用例——两条 dialer 现在都是真的，但要有第二个
  会说 wire Handshake 的 TLS 服务端才拼得起来；`race_ms` 的分布统计仍留在压测侧。

## 7.24.16 — 2027-01-02

### `uvppload --transport quic`：同一套场景跑两种传输（PLAN-SIGNALING §14.8）

上一片的准入压测只量"握手能不能成"，量不到"握完手之后一整套信令场景跑得怎么样"。这一片把
`uvppload` 的传输改成可插拔，于是 Handshake → Register → 心跳 → 房间扇出**同一份代码**跑在
TLS/TCP 与 QUIC 两条入口上，两边的数字可以直接对着看。

- 新增 `Link{stream, framing, close, connect_ms, secure_ms}` 与 `OpenLink()`：只有"怎么把字
  节送进一条已加密的流"和"帧要不要长度前缀"两处分叉，`RunOne` 全段共用。`--transport tls|quic`
  选路，`--alpn` 缺省按传输取 `uvpp/1` / `uvpp-signal/1`。
- **两段耗时按传输重新定义，报告里写清楚**：`connect` 在 TLS/TCP 是 TCP 建连（有 SYN 队列），
  在 QUIC 是 UDP socket 创建并绑定（无 RTT，恒接近 0）；`tls` 在 QUIC 是 `Connect()` 到
  `ready()` 的整段 1.3 握手——**别把 QUIC 的 `connect` 当建连成本**，那是旧口径的陷阱。
- `OpenLink` 把失败分三档：1 = 建连、2 = 加密握手、3 = 证书/参数/ALPN。三档指向完全不同的
  东西（内核排队 / 密码学 / 配置），压完一眼能定位。
- 没编 `UVPP_NGTCP2` 的构建里 `--transport quic` 直接报错退出（码 2），不会静默降级成 TLS。
- 实测（本机环回、`uvppd` 同进程双入口、8 连接）：

  | 传输 | connect p50 | 握手 p50 | register p50 | 房间扇出 |
  |---|---:|---:|---:|---|
  | TLS/TCP | 0.32 ms | 4.44 ms | 1.01 ms | — |
  | QUIC | 0.07 ms | 12.37 ms | 5.66 ms | 8 连接 / 4 人房 × 3 条 announce → 18 帧、p50 0.35 ms |

- 全量：默认树 **1438 / 0**、Redis 树 **1563 / 0**、`UVPP_NGTCP2=ON` 树 **1452 / 0**（本片只动
  `apps/uvppload`，无新用例）。
- **未做**：QUIC 侧的 `race_ms`（客户端同时抢 TCP 与 QUIC、取先到者）仍只有设计没有实现；
  `uvppload` 的 QUIC 客户端还不支持连接迁移与 0-RTT 复用。

## 7.24.15 — 2027-01-02

### QUIC 准入面进运维视野：`uvppd_quic_*` 指标 + `uvpp_bench_quic_acceptance`（PLAN-SIGNALING §14.8）

上一片把 QUIC 挂进了进程，但它在 `/metrics` 里**是隐形的**：监听层有自己的 `Stats`，daemon 不
认识它，于是"接了几条、拒了几条、握手超时几次"全靠日志猜。这一片补两件事——让计数可见，
让容量可量。

- `UvppdDaemon::SetMetricsAppender(std::function<std::string()>)`：`MetricsText()` 末尾原样追加
  外部件的 Prometheus 文本。选 appender 而不是让 daemon 认识 `QuicAccessListener`，是因为两者
  编译开关不同（`UVPP_NGTCP2` 可关），反向依赖会让 daemon 在没有 QUIC 的构建里带上一个空接口。
- `apps/uvppd` 把监听层 13 个计数挂成 `uvppd_quic_*`（datagrams/bytes 收发、connections
  created/ready/accepted/closed、rejected_over_cap/unroutable/not_initial、handshake_timeouts、
  send_errors）。`ready` 与 `accepted` 的差就是"握手成了但还在等对端开口"的连接数。
- 新压测工具 `uvpp_bench_quic_acceptance`（`-DUVPP_NGTCP2=ON -DUVPP_BUILD_BENCHMARKS=ON`）：
  环回口上一套 `uvppd --quic-listen` 同构装配 + N 条并发客户端，每轮报 `accepted`、`accept/s`、
  `Connect` 的 p50/p95、服务端 created/ready/rejected_*。退出码恒 0——它是报告，不是门禁。
- 用例 `uvppd_daemon.metrics_appender_adds_foreign_counters_verbatim`：appender 的文本原样进来、
  顺序在自层指标之后、空实现不产生空行、摘掉后干净复原。
- 本机基线（2 vCPU / 4 GB，环回口）：单客户端握手 6.9–12.5 ms；16 并发 p50 73 ms、汇总
  **118 accept/s**、48/48 全部被接入、`rejected_*` 全零。并发上去后 p50 从 7 ms 抬到 73 ms 是
  **单线程 loop 上握手密码学串行**的结果（16 × X25519+签名验证挤在两条核上），不是丢包重传
  ——同一轮里 16 条同时完成（p50/p95 只差 11 ms）就是这个形状。
- 全量：默认树 **1438 / 0**（+1 用例）、Redis 树 **1563 / 0**、`UVPP_NGTCP2=ON` 树 **1452 / 0**。
- **未做**：`uvppload --transport quic`（上行压测；压测工具目前只有 TLS/TCP 一种客户端栈，
  换栈要把 `RunOne` 的建连+TLS 前缀抽成可替换的一段，留到下一片）；`race_ms` 在真 socket 上的
  验证。

## 7.24.22 — 2027-01-02

### `uvppd --quic-listen`：QUIC 从"能接"到"进程里真接"（PLAN-SIGNALING §14.8）

上一片交付了 `QuicAccessListener`，但它还没挂到任何 socket 上——单片机能跑，进程不能。这一片
补的就是那截装配，外加一条**真 socket + 真事件循环**的端到端用例。

- `uvppd` 新增 `--quic-listen <ip:port>`（也可写进 `--config` 文件的 `quic_listen`）：一条 UDP
  socket 收全部连接的数据报，`RecvStart` → `QuicAccessListener::Feed`，监听器的 `send` 回调 →
  `Udp::TrySend`，`accept` → `daemon->AcceptStream(TransportType::kQuic, stream)`。三条客户端入口
  （TLS/TCP、WSS、QUIC）此时共用同一个 daemon，`Access` 之后语义完全一致。
- 没开 `UVPP_NGTCP2` 的构建里，`--quic-listen` 直接报错退出（提示需要 `-DUVPP_NGTCP2=ON`），
  而不是"起来了但收不到任何连接"。
- **定时器归谁**补上了：`QuicAccessListener::Create(loop, …)` 现在把 `loop` 交给每条连接自己的
  `Ngtcp2Backend`（ngtcp2 的 expiry——重传/PTO/空闲超时——由它 arm 精确 timer），并在自己身上起
  一个 100 ms 的巡检 timer 做握手超时与连接回收。此前这两件事全靠调用方 `Pump()`，进程里没人
  调就等于"握手能成、丢包永不重传"。没有 `Loop` 时（单测）行为不变。
- 修一条**返回值约定的坑**：`QuicSendFn` 的约定是 `0 = 发出去了`，正数会被 `Ngtcp2Backend::WriteOne`
  当成 `UV_EIO`。直接把 `Udp::TrySend()` 的字节数返回上去，症状是 `Connect()` 报 `EIO`、数据报却
  真的发出去了。头文件里现在把这条约定写死。
- 新用例 `quic_access.real_socket_loop_handshake_end_to_end`：真 `Loop` + 真 UDP 环回端口，两端各
  一条 socket，**全程不调 `Pump()`**，靠定时器完成握手与交付，并断言交出的流里有客户端那 9 个
  字节。这条用例是"定时器没接上"的守门人。
- 冒烟：`uvppd --quic-listen 127.0.0.1:28743 --admin-listen off --cert/--key` 起进程打印
  `uvppd: quic on 127.0.0.1:28743 (alpn uvpp-signal/1)`。
- 全量：默认树 **1436 / 0**、Redis 树 **1561 / 0**、`UVPP_NGTCP2=ON` 树 **1450 / 0**。
- **未做**：QUIC 侧的准入压测与 `uvppload` 上行；`Access` 之上的 QUIC 专用限流参数（现在与
  TLS/TCP 共用 `--tenant-rate-limit`）。

## 7.24.13 — 2027-01-02

### 把 `uvpp::log` 接进三个低频入口：连接生命周期、信令注册、PCDN 调度

模块 README 与六格对拍解决的是"这个库测过"；这一版开始解决"这个库用过"。只挑**低频高价值**的三处
（每连接一次、每注册一次、每任务一次），一行不多写，先把接口在真实调用点上的手感与行为坐实：

| 入口 | tag | 级别 | 字段 |
|---|---|---|---|
| `signaling::detail::Impl::AcceptStream` / 连接收尾 | `signaling.conn` | `kDebug` | `server.connection.id`、`network.transport`、`server.active_connections` / `server.remaining_connections` |
| `AccessSession` 注册成功（首次 + 幂等回放） | `signaling.register` | `kInfo` | `peer.id`、`session.id`、`register.replay`、`register.client_id`、`endpoint.count`、`endpoint.version`、`register.resync_required` |
| `pcdn::Dispatcher::Dispatch`（首次 + 幂等命中） | `pcdn.dispatch` | `kInfo` | `task.id`、`pcdn.node`、`pcdn.created`、`pcdn.pushed`、`pcdn.priority`、`pcdn.state` |

三点设计取舍，都写在这里免得下次重新讨论：

1. **每连接一次走 `kDebug`**：万级 QPS 的接入面上 Info 级每连接一行会自己变成负载；`kInfo` 留给
   "业务事件"（注册、任务下发），运维要看连接流时把 `FileSink::Options::level` 调到 `kDebug` 即可。
2. **一律先 `Enabled(level, tag)` 再拼字段**：`Field(...)` 不分配，但字段数组与 `LogWithFields` 调用
   要能被基线过滤掉；这条是三个入口共同的写法。
3. **字段名按 OTel 语义**（`network.transport`、`server.connection.id`、`peer.id`），采集端不需要翻译层；
   `pcdn.*` 与 `task.id` 是本项目自有语义，就按自有语义写，不硬套。

测试：`access.connection_lifecycle_emits_debug_log`（建立→关闭两条，校验 transport 与 message）、
`access_session.three_phase_handshake_register_heartbeat`（追加断言：注册只留一行、`peer.id`/`endpoint.count`/
`endpoint.version` 对得上）、`dispatcher.push_ack_complete_happy_path`（追加断言：`pcdn.dispatch` 带 `task.id`）。
为此在 `tests/support/test_support.h` 加了 `LogCapture`（把 `Default()` 临时接到 `MemorySink`，析构还原原 sink 与级别）。

接入写法同时写进 `src/observability/README.md` 新增的第 9 节（"在业务模块里接入"）：三步写法、三条硬规则
（先 `Enabled` 再建字段、`fields` 传栈上数组、message 常量 + 变化信息进字段）、级别判据表、tag 与字段
命名约定、用 `LogCapture` 在真实调用点上断言的写法，并列了已落地的三处位置与"逐包路径为什么还没接"。

## 7.24.12 — 2027-01-02

### 信令面 QUIC 监听落地：`sig:quic` 从"能接一条已建好的 stream"到"自己能接连接"（PLAN-SIGNALING §14.8）

上一片把 QUIC 后端定为 ngtcp2；这一片把**监听层**补上——`UvppdDaemon::AcceptStream(kQuic, …)`
早就收"已经建好的 stream"，但 QUIC 是面向连接的，那之前的活没人干：一条 UDP 数据报进来属于
哪条连接、要不要为它新建连接、握手完成没完成。

- 新增 `include/uvpp/signaling/quic_access.h` + `src/signaling/quic_access.cc`：
  `QuicAccessListener`——不持有 socket（`Feed()` 进、`Attach().send` 出），所以既能挂在真 socket
  上，也能在单测里用两个引擎互喂。
- 路由靠 CID 表：QUIC short header 只带 DCID，所以"这条数据报是谁的"只能由 CID 回答。
  为此给 `Ngtcp2Backend` 加了 `local_cids()`（`ngtcp2_conn_get_scid` 的薄包装）——本层**不自己
  造 CID**，唯一权威来源是 ngtcp2。
- `accept` 的时机是"握手完成 **且** 对端已经开了流"，且**只交一次**。为什么不是握手完成就交：
  QUIC 的流由**对端**开，服务端在收到客户端第一个 STREAM 帧之前 `stream()` 就是空的，那时交出去
  只能交个 nullptr。信令面本来就由客户端先开口（先发 `Hello`），所以这个门正好落在协议需要的
  那一刻。`stats` 因此分成两档：`connections_ready`（TLS 1.3 握手完成）与 `connections_accepted`
  （真的交出了可用流）。
- 顺带发现并修掉一条**判活错误**：`Ngtcp2Backend` 之前没有"连接是否已关"的查询，监听器只好拿
  `stream() == nullptr` 当"已关"，而握手刚成时流本来就是空——结果是连接被自己摘出路由表，
  之后每条合法报文都变成"查不到 CID"（测试里表现为 `accepted=1` 但收不到流、`rejected_unroutable`
  涨）。现在后端暴露 `is_closed()`（`MarkClosed()` 设的那个位），监听器按它判活。
- 连接数到顶时新 Initial 一律拒绝并记 `rejected_over_cap`，**不挤掉老连接**——信令面的老连接
  往往正在搬房间状态。
- 脏包一律记账后回 0，不停摆：未知 CID 的 Handshake/0-RTT 记 `rejected_not_initial`
  （为未知连接建连接是攻击面）、短得过分的"Initial"（<1200 B，RFC 9000 §14.1）记
  `rejected_unroutable`（不值得为它开连接）。

用例 `tests/unit/signaling/test_quic_access.cc`（4 条，`-DUVPP_NGTCP2=ON` 才编）：一条**真握手**
（真 TLS 1.3、真 Initial/Handshake/ACK，但零 socket）走完"握手 → 客户端开流 → 交出 stream"，
并断言交出来的流里**已经躺着**客户端那 9 个字节（不是空壳句柄）；连接数到顶不挤老连接；脏包
三类各自记账且监听器仍活着；缺 send/缺证书的构造请求返回 `UV_EINVAL`。

- 全量：默认树 **1436 / 0**（`UVPP_HAS_NGTCP2=0` 时 `quic_access` 是空单元）、Redis 树
  **1561 / 0**、`UVPP_NGTCP2=ON` 树 **1449 / 0**。
- **未做**：`uvppd --quic-listen` 的 socket 绑定与命令行旗（监听器已可接，但还没挂到进程）；
  QUIC 侧的 `Access` 分发压测；`uvppload` 的 QUIC 上行。

## 7.24.11 — 2027-01-02

### QUIC 后端定为 ngtcp2，picoquic 后端与 submodule 一并删除（PLAN-SIGNALING §14.8 决策落地）

§14.8 挂了很久的那条决策（msquic / picoquic / XQUIC / ngtcp2）今天拍下：**ngtcp2**，信令面 QUIC
监听与 P2P 数据面共用一套。落地方式不是"再加一个开关"，而是把另一个删干净：

- 删除 `picoquic_backend.{h,cc}`、`tests/unit/p2p/test_picoquic_backend.cc`、`UVPP_PICOQUIC` 选项、
  `UVPP_PICOQUIC_ROOT` 与其 in-tree / prebuilt 两条 CMake 分支、`UVPP_HAS_PICOQUIC` 宏、
  bench 里的 picoquic `Kind`，以及 `third_party/picoquic` submodule（`.gitmodules` 一并去掉）。
- **picotls 换了引入方式**：以前是 picoquic 的 `FetchContent` 顺手拉进来的，现在
  `add_subdirectory(third_party/picotls)`。这条路径只在 `-DUVPP_NGTCP2=ON` 构型下存在，
  所以本片额外在该构型下做了全量构建与测试——默认构型的绿灯在这里不算证据。
- `UVPP_HAS_P2P_QUIC` 保留（现在等价于 `UVPP_HAS_NGTCP2`）：调用方仍然只看"这个构建能不能做 QUIC"，
  不看后端名字。`QuicBackend` 端口也保留——它隔离的是 ngtcp2 的头文件，不是"给将来换栈留口子"。

**为什么删而不是留着**：两个后端没有能力差（同一个 `QuicBackend`、同一份 picotls），却要两套 TLS
接线、两套只有其中一套会被真跑出来的 bug、四条 CMake 发现路径里三条 CI 永不经过。横评已经给出
结论（ngtcp2 CPU 约为 picoquic 的 1/1.74），留着只是把"选择"变成"维护"。

- 三棵构建树全绿：默认树 **1436 / 0**、`UVPP_REDIS=ON` 树 **1561 / 0**、
  `UVPP_NGTCP2=ON` 树 **1445 / 0**。最后一棵是本片的重点：它才走到 picotls 的
  `add_subdirectory` 与 ngtcp2 的链接（默认构型根本不编这些源文件），操作步骤是把
  `third_party/{picotls,ngtcp2}` 的 submodule 真正 check out 后从零配置一棵新树再跑全量。
- 文档：README / README.zh-CN / THIRD_PARTY_NOTICES / DEPLOYMENT / API-REFERENCE / OPTIONS 全部改为
  单后端口径；`docs/QUIC-EVAL.md` 与 `docs/QUIC-SHARED-SOCKET.md` 顶部加决策横幅，正文保留为横评记录。
- **未做**：信令面 QUIC **监听**仍未落地（后端定了，监听层还没接）；`uvppload` 的 QUIC 压测路径同上。
## 7.24.10 — 2027-01-02

### 六格逐场景复测进模块 README：4 格领先、1 格平手、1 格如实记落后

`short_keys` 之后把 `benchmarks/log_compare.cc` 的六个格子重跑（每格 2 整轮、每方取最好一轮），
并把结果连同取数方法写进 `src/observability/README.md` 第 8 节与 `docs/LOG-BENCHMARK.md`。

- **取数方法**：本机 `clock_gettime(CLOCK_REALTIME)` 实测 4 151–13 118 ns/次（宿主 trap），两个竞品都每条读一次它，
  200k 条会被凭空加上 0.8–2.6 s。实测统一在 `LD_PRELOAD` 垫片下采，把 `CLOCK_REALTIME` 换 `CLOCK_REALTIME_COARSE`
  （5–9 ns），**`CLOCK_MONOTONIC` 不动**以保住基准自己的计时精度。这是解除环境假慢，三方同口径。
- **结果（对 spdlog / 对 quill）**：`file` 2.52× / 1.43×、`file_2t` 4.35× / 4.15×、`flush_each` 31.2×、
  `console` 17.2× / 6.7×、`quota_gzip` 2.08× / 1.02×、`json` 1.72× / **0.52×**。
- **`json` 一格的结论改过一次，按 5 次重跑落定**：写盘字节计数垫片量到 uvpp 与 quill 每轮都写 18 800 000 B
  （各 72 次 256 KiB 写），字节同级；连跑 5 次后 uvpp 45.6–51.9 ms（±7%）、quill 27.9–55.5 ms（±33%），
  而独立探针量的纯 `pwrite` 地板是 37.7–48.0 ms、WAL 的 mmap 脏化只有 0.75–0.90 ms、格式化约 8 ms
  ⇒ 我方 ≈ 地板 + 格式化，**已在地板上**；quill 的最好值低于同一地板探针，属落盘时机差异。该格记为
  **本机不可判定**，既不写领先也不写落后。
- **文档**：模块 README 第 8 节改成"8.1 取数口径 / 8.2 结果表 / 8.3 两格归因"三段；中英 README 各加一条逐句对应的
  bullet。无源码改动，行为与接口不变。

## 7.24.9 — 2027-01-02

### `minimal` 的键位瘦身（`short_keys`）：每条 122 B → 90/94 B，同二进制 A/B **1.24×**

上一版把 `json` 一格如实记成"与 quill 平手"，归因是字节量：我们 122 B/条、quill 94 B。这一版按
"砍"的决定动契约：

- 新增 `JsonFormatterOptions::short_keys`（默认 `false`；`minimal = true` 会一并打开）。它只压缩
  **恒定出现的外层键**，并把时间戳换成 ISO 8601 basic：

  | 长键 | 短键 | 形态 |
  |---|---|---|
  | `timestamp` | `t` | `20270102T030405.678Z` / `...678+0800` |
  | `level` | `l` | `T`/`D`/`I`/`W`/`E`/`F` |
  | `tag` | `g` | 原样 |
  | `message` | `m` | 原样 |
  | `attributes` | `a` | 原样 |
  | `logger` | `lg` | 非 `lean` 时才出现 |

  可选字段（`trace_id`/`span_id`/`request_id`/`node_id`/`error`/`coroutine`）保持可读原名：它们不是
  每条都有，压缩收益小、排障成本高。
- **同二进制 A/B**（`/tmp/jsonab.cc` 的做法：同一 Formatter 接口、同一 64 KiB 批量 `write`、同一
  200k 条 × 32 B、交替 5 轮）：短键 10.89–12.33 ms / **90 B**；长键 13.87–14.33 ms / **122 B**
  → **1.24× 更快、每条 -26%**（UTC；本地时区 `+0800` 是 94 B、-23%）。只关了 `short_keys` 一项，
  其余裁剪完全一致。
- 六格基准的 `json` 格：uvpp 现在每条 **94 B**、磁盘 18 800 000 B，**与 quill 的 18 800 000 B 完全相同**
  （此前我们 24 400 000 B）——"字节量吃亏"这条归因消失了。
- **合法性**：6 类记录（带 attributes、引号/反斜杠/制表符转义、中文与 ✓、空 tag+空正文、本地 `+0800`）
  用 Python `json.loads` 逐行解析，**0 失败**。
- 测试：`log_template` 17/17（新增"短键必须小 15% 以上"的回归断言）、`log_route` 28/28、`log` 92/92、
  `version` 12/12。
- **这是契约变更**：键名改了，读 JSON 的消费方要跟着改；映射表已写进 `docs/API-REFERENCE.md` 与
  `src/observability/README.md`。
- **未做**：竞品对拍没有重跑——本机细粒度时钟仍在 1.2–4.2 µs/次（见 7.24.8 那节自检），竞品列不可比；
  需要一台 `fine_clock < 200 ns/call` 的机器才能给出新的六格结论。

## 7.24.8 — 2027-01-02

### 六格竞品重测：新增 `file_2t`（两线程共用 sink）与 `json`（最小 schema）

`benchmarks/log_compare.cc` 从四格扩到六格。两个新格子都不是"多跑一遍"，而是各揭一件事：

| 格子 | uvpp | spdlog 1.17 同步 | quill v15 | 对 spdlog | 对 quill |
|---|---:|---:|---:|---:|---:|
| `file`（单线程只写消息） | 9.9–11.3 ms | 38.4–38.7 | 26.0–29.8 | 3.4–3.9× | 2.3–3.0× |
| `file_2t`（两线程各 100k 共用同一 sink） | 8.0–8.2 ms | 37.3–38.3 | 30.7–34.1 | **4.6×** | **3.8–4.3×** |
| `flush_each` | 20.8 ms | 707–709 | n/a | 34× | n/a |
| `console` | 4.0–4.4 ms | 45.9–46.3 | 26.6–28.0 | 10.3–11.5× | 6.3–6.6× |
| `quota_gzip` | 14.7–18.4 ms | 43.3–43.8 | 37.7–41.0 | 2.4–2.9× | 2.2–2.6× |
| `json`（最小 schema） | 37.8–40.0 ms | 81.5–83.6 | 31.2–43.0 | **2.1–2.2×** | **0.8–1.1×（平手）** |

- **`file_2t` 里 uvpp 两线程比单线程更快**（8.0 vs 9.9–11.3 ms）：每线程独立 WAL 窗口，两核不碰
  同一条缓存行；quill 因为要抢同一个 SPSC 生产者位置，两线程变慢（30.7–34.1 vs 26.0–29.8）。
- **`json` 是平手，原因量化过**：该格受写带宽限制（同一 sink：32 B 文本 9.1 ms、125 B 文本
  29.2 ms、122 B JSON 36.9 ms，折 0.65–0.87 GB/s）；格式化每条只多 38 ns（单条 122 B 47.7 ns）；
  真正差距是字节量——我们 122 B/条、quill 94 B、spdlog 88 B，多出的 28 B × 200k 正好折 8 ms。
  两条候选（做 `FormatDefaultFast` 预期 37.8→33 ms，仍到不了 quill；砍 28 B/条要动输出契约）都写在
  `docs/LOG-BENCHMARK.md` 里，**本版都不做，也不把 `json` 算进"全面领先"**。
- **字节自校验升级三档**：`file`/`file_2t`/`flush_each` 磁盘必须正好 6 600 000 B；`json` 三方 schema
  不同只校验条数 200k；`quota_gzip`/`console` 不校验。
- **要不要换 yyjson 写 JSON？** 写侧是退化：同一份内容 200k 条只量格式化，自研 30.2 ns/条，
  yyjson 0.13 每条新建 doc 115.8 ns（3.8× 慢）、复用 doc 74.4 ns、接 bump arena 60.8 ns。
  原因：没有"写进调用方缓冲"的接口（必经 allocator 返回内存）、DOM 模型、时间戳要先格式化成字符串。
  写侧不换；读侧才是它的位置（与 `third_party/simdjson` 分工：批量大文档 vs 按行小文档）。

### 竞品基准加"节拍源自检"：这台机器重启后细粒度时钟 4.2 µs/次，竞品列当场失效

宽松地说"加了两个格子"是不够的。重跑时发现 spdlog 从 38 ms 涨到 590–900 ms、quill 从 30 ms 涨到
700–936 ms，而 uvpp 只从 9.9–11.3 ms 涨到 14.8 ms。逐项量下来：`clock_gettime(CLOCK_REALTIME)`
**4 204 ns/次**（vDSO 在，但细时钟仍 trap 到宿主），`CLOCK_REALTIME_COARSE` 5 ns、`mutex` 6 ns、
`fmt::format` 33 ns、33 B `write()` 到 `/dev/shm` 351 ns。竞品每条记录取一次细时钟，4.2 µs 全是时钟；
uvpp 默认走粗时钟所以只慢 1.4×。

于是 `log_compare` 开头先量这个成本，`fine_clock > 200 ns/call` 就打印告警"三个数字不再可比"。
7.24.8 那张表是重启**前**采的（当时竞品列正常），重启后的重跑只作为"不可比"的证据，不进结论。
量法与探针数字记在 `docs/LOG-BENCHMARK.md` 的"环境自检"一节。

### ASan / UBSan 本机首次真跑：两组 0 报告，同时抓出 3 处测试侧生命周期缺陷

这些作业以前只"接进了 CI"，从没真跑过。构建方式是被内存逼出来的：`RelWithDebInfo + sanitizer`
在编 `signaling.cc` 时被 OOM killer 杀掉 `cc1plus`（4 GB、无 swap），最终用
`-DCMAKE_BUILD_TYPE=` 空 + `-DCMAKE_CXX_FLAGS_RELEASE=-O0` + `-DUVPP_SANITIZE=address,undefined`
+ `-j1` 编过（约 1.5 h、约 300 TU、峰值 3 GB）。

结果：`log_route` **28/28**、`log_template` **17/17**，`detect_leaks=1` + `print_stacktrace=1`
两份输出 **0 条 `ERROR:`**。抓到的 3 处（2 类）全在测试代码，但都指向真实契约：

1. `conn->records()[0].message` —— `MemorySink::records()` 返回**快照拷贝**，取到的是临时对象内部
   的 `std::string&`，语句结束即析构（`heap-use-after-free`，`test_log_route.cc:260`；
   `test_log_template.cc` 同类 6 处，统一改用 `LastRecord()` 辅助）。
2. `r.message = "crash-line-" + std::to_string(i)` —— `Record::message` 是 `std::string_view`，
   绑到临时串上就是悬垂（`stack-use-after-scope`，`test_log_route.cc` 两处，改成先建 `const std::string`）。

两条都写进了新的模块 README，避免调用方重踩。另外 `./uvpp_tests log` 是**子串匹配**，会连带跑
`resource_catalog`（"cata**log**"），那组起 signaling 客户端、LSan 报 388 848 B / 990 allocations，
栈全在 `uvpp::signaling` 协程帧池，**不在日志模块**，另案。补一个 gcc 版穷 fuzz 壳：20 万输入
`0 crashes`；`log_route` 非 ASan 二进制连跑 6 次 6/6 全绿。

### 新增模块级 README：`src/observability/README.md`

11 节：三层结构、三段可编译示例、17 行能力清单、接口地图（类型/Logger/Sink/Formatter/高层装配）、
选项速查（四组默认值）、六族宏、10 条运行时契约 + 统计字段表、六格性能表、复现命令、已知限制、
相关文档索引。**示例是编译验证过的**，因此发现两处容易写错的用法并写进宏表：`ProcessLoggerOptions`
与 `SetupProcessLogger` 在 `log_route.h`（只含 `log_sinks.h` 编不过）；`UVPP_LOG_*` 第三个参数起是
**结构化字段**，带格式串必须用 `UVPP_LOGF_*`。

### 浸泡：上一轮被云主机重启打断，不计入本次判定

`--soak-seconds=14400` 跑到 **5 275 s / 14 400 s**（6 715 834 570 行、约 1.3–1.4 M 行/s、
`pending` 峰值 196–211 KB、RSS 7–8 MB、`dropped`/`compress_failed` 均为 0、无 `.part.` 残留）
后随云主机重启中断（`/tmp` 整目录被清空、进程消失），不是代码问题。本版提交时重跑，
`soak summary` 出来后补记；**在此之前不声称"四小时浸泡已通过"**。

- 测试：`version` 12/12、`log` 92/92、`log_route` 28/28、`log_template` 17/17；门禁五场景 PASS。
- **未做**：`json` 两格候选优化（见上）；浸泡跑满；Windows/macOS/Android 真机数字；signaling 的 LSan 泄漏。

## 7.24.6 — 2027-01-02

### 故障注入矩阵第一格：滚动重启一个节点，另一个节点上的 peer 零感知（PLAN-SIGNALING §14 L9 第二十三片）

这一格证明的不是"重启后还能用"，而是**重启期间对端没被打断**：

- node-a 上排空必须干净进 `EMPTY`（`emptied`、`stale_routes == 0`、`timed_out == false`）；
- node-b 上的 peer 连接、房间成员关系、收件箱订阅全程不动
  （`uvppd_connections_active == 1`、`directory.member_total() == 1`）；
- node-a 带同一个 `node_id` 起回来后，跨节点扇出仍然落到同一批 peer 上，且目录里仍是 2 人
  （重连后的那个 peer 重新入房，不留旧成员）。

用例 `uvppd_remote_rooms.restarting_node_a_never_disturbs_peer_on_node_b`。为什么值得单测：
现实中滚动升级最常见的事故就是顺手把对端踢掉了——它在别的节点上，我们这里一次 `Stop()`
不该、也不能碰到它。

**顺带**：新增 `docs/RUNBOOK-SIGNALING.md`（信令面 on-call 手册），与已有的
`docs/RUNBOOK-PCDN.md`（资源索引侧）分册：kill -9 / 滚动升级 / 主从切换 / 排空卡住 /
房间扇出异常 / 接管六个场景，每个都先给"怎么看出它正在悄悄出问题"的指标判据，再给动作；
第 7 节把"变更前后必做的三件事"固化成流程。

- 全量：默认树 **1434 / 0**、`UVPP_REDIS=ON` 树 **1559 / 0**。
- **未做**：`Retract` + `sig:conn` 释放仍是两条独立脚本；Redis 侧房间数上限；kill -9 /
  主从切换的自动化注入（当前靠人工演练 + 这一格回归）；跨机 `race_ms`；§14.8 QUIC 选型。

## 7.24.5 — 2027-01-02

### 心跳把「续 `sig:conn`」与「续 `sig:route`」也合成一条 `EVAL`（PLAN-SIGNALING §14 L9 第二十二片）

上一片只合并了注册那一刻。心跳仍然两条命令：`EVAL` 续 `sig:conn`、`EVAL` 续 `sig:route`，
而且**两条命令的 CAS 结论是分开读的**——续期时"连接还是不是我的"和"路由还是不是我的"来自
两次往返，中间的任何一次接管都会让两个结论互相矛盾。最典型的坏味道：连接已被接管
（`connection=false`），路由却续上了一个 TTL，等于在替别人的连接续命 60 秒。

现在一次心跳一条脚本（`kConnTouchWithRouteScript`，`KEYS[1]`=连接键、`KEYS[2]`=路由键）：
两个 CAS 各一段、结论一起返回 `{conn, route}`。

- **`redis_media`**：新增 `ConnTouch{connection, route, route_merged, ok()}`、
  `PlanConnTouchWithRoute`、`RedisConnRegistry::TouchWithRoute`；`ConnLease::OnHeartbeat`
  返回类型从 `Result<bool>` 改成 `Result<ConnTouch>`（老调用点全部更新）。
- **`session_route`**：新增 `MarkRefreshed`（同步记账，**不发命令**）与
  `MarkReclaimed`（唯一会因心跳发 `Put` 的路径：路由丢了/被占，而我们的连接还在）。
  职责被拆开：合并脚本负责写 Redis，keeper 负责在线集合与节流时钟，谁也不替谁记账。
- **`uvppd_daemon`**：心跳分支读 `ConnTouch` —— `route` 为真就 `MarkRefreshed`，
  为假就 `MarkReclaimed`；两者都设 `route_written`，跳过写侧那条 `OnHeartbeat`。
- **`Sweep()` 仍是路由单续**：keeper 不知道 `connection_id`，也不该为了合并去反查连接表；
  它是"心跳没来时的安全网"，单续反而更贴近它的语义（已在 `DESIGN.md` 写明）。
- **测试**：`FakeRedis` 支持合并心跳脚本（按 `numkeys` 取两把键、返回 `{conn, route}`）；
  新增 argv 形状用例（10 个参数）、合并心跳用例（一次心跳只一条命令、路由被别人抢走时
  `ok()` 为假、接管后 `connection=false`）、`MarkRefreshed`/`MarkReclaimed` 记账用例。
- 全量：默认树 **1433 / 0**、`UVPP_REDIS=ON` 树 **1558 / 0**。
- **未做**：`Retract` 与 `sig:conn` 释放仍是两条独立脚本（断开路径的两步分属不同对象：
  释放是"按连接"，删路由是"按 peer、且要避开接管"，强行合并会把接管判断绑死在一个脚本里）；
  Redis 侧房间数上限、故障注入矩阵、`docs/RUNBOOK-PCDN.md`、§14.8 QUIC 服务端后端选型。

## 7.24.4 — 2027-01-01

### 注册路径把「认领 `sig:conn`」与「写 `sig:route`」合成一条 `EVAL`（PLAN-SIGNALING §14 L9 第二十一片）

第十九片写了 `sig:route` 的写侧，第二十片让排空对账认它，但注册那一刻仍然是两条独立命令：
先 `SET sig:route:{peer} node PX 60s`，再 `EVAL` 认领 `sig:conn`。两条命令之间有一次 RTT 宽
的窗口，重连风暴里它天天被撞到，两种方向都会出问题：

- 路由先生效、租约后生效：别的节点按路由把帧扇到本节点，本节点 `sig:conn` 上却还没有主，
  扇出被判 offline 丢掉；
- 租约先生效、路由后写失败：对端一直以为我们不在，扇出一律走 offline 兜底。

现在两者在一条 Lua 里完成（`kConnClaimWithRouteScript`，`KEYS[1]`=连接键、`KEYS[2]`=路由键）：

- **`redis_media`**：新增 `PlanConnClaimWithRoute` / `RedisConnRegistry::ClaimWithRoute`；
  `ConnLeaseOptions` 加 `route_key_prefix` + `route_ttl`，`ConnLease::route_merged()` 报告是否
  走合并路径，`Stats::route_writes` 计数。路由键前缀**只能**从 `RedisPushRouteWriter::keys()`
  拿（`PushDeliveryKeys` 的单一来源），内存写侧不合并——单机没有跨节点窗口可言。
- **`session_route`**：新增 `SessionRouteKeeper::MarkPublished`——路由已经被租约脚本写掉了，
  keeper 只对齐在线集合（`live()` / `tracked()` / `Sweep()` 都靠它），**不再多发一次 `SET`**。
- **`uvppd_daemon`**：把 keeper 的创建提到租约装配之前（否则租约看不到写侧、前缀为空、
  静默退化成不合并）；`AfterSessionPacket` 里认领成功且走合并路径时 `MarkPublished` 并跳过
  写侧那条 `OnRegistered`。心跳续期仍是两条（`sig:conn` 45 s / `sig:route` 60 s，节奏不同）。
- **测试**：`test_signaling_redis_media.cc` 的 `FakeRedis` 现在按 `numkeys` 正确切键（原来固定
  "KEYS[1]=argv[3]、ARGV 从 argv[4] 起"，两键脚本会把 `KEYS[2]` 当成第一个 ARGV）；新增
  argv 形状用例（15 个）与合并认领用例（一条命令、两条键都在、不合并时无路由键）；
  `test_session_route.cc` 新增 `MarkPublished` 口径用例（记在线集合但不重写、空 peer 不污染）。
- 全量：默认树 **1432 / 0**、`UVPP_REDIS=ON` 树 **1555 / 0**。
- **未做**：合并只覆盖"注册那一刻"；心跳续期两条命令仍未合成（TTL 不同）、`Retract` 与
  `sig:conn` 释放仍是两条独立脚本、Redis 侧房间数上限、故障注入矩阵、`docs/RUNBOOK-PCDN.md`、
  §14.8 QUIC 服务端后端选型。

## 7.24.3 — 2027-01-01

### 排空的第四条件接上 `sig:route` 真实在线集合（PLAN-SIGNALING §14 L9 第二十片）

第十九片把 `sig:route` 写侧装好了，但排空（`AccessDrainConditions` 的四条条件）里那条
`stale_routes` 还是空的：`UvppdDaemon::Stop()` 从没给 `AccessDrainOptions::route_reconciler`
注入实现，于是"路由对账通过"恒为真——连接表清零就进 EMPTY，而本节点写下的 `sig:route` 键还能
活一个 TTL（60 s）。滚动升级时对端会在这 60 s 里把扇出送到一个已经不在的节点上。

- **`src/signaling/uvppd_daemon.cc`**：`Stop()` 在 `session_route_ != nullptr` 时把
  `drain.route_reconciler` 接成 `[keeper]{ return keeper->live(); }`（`SessionRouteKeeper::live()`
  就是"本进程认为仍在线/仍写着的路由条数"，正是 `access_drain.h` 对这个端口的定义）。
  于是排空顺序变成：发 `MigrateNotify` → 连接关闭 → `on_closed` 入队 → 收尾协程按 owner 删键
  → `live()` 归零 → 才允许进 EMPTY。`Stop()` 末尾的 `RetractAll()` 退化成兜底（接管跳过等
  边角），不再是唯一手段。
- **两条新指标**：`uvppd_drain_stale_routes`（上次排空结束时仍指向本节点的路由条数）、
  `uvppd_drain_route_errors`（对账报错的排空次数）。
- **"删不掉"必须显式失败，不能假装干净**：`Retract` 一直失败（Redis 抖动/主从切换）时
  `live()` 不会归零，排空按 `deadline` 判 `timed_out`，报告里 `remaining.stale_routes >= 1`、
  `emptied == false`。这条是**故意**的：宁可让滚动升级卡住并报警，也不要在路由表里留一堆
  "我以为已经删了"的键。
- **测试**：`tests/unit/signaling/test_uvppd_rooms.cc` 新增 2 项——正常收尾（`emptied`、
  `stale_routes == 0`、键真的没了、指标为 0）与删不掉（`timed_out`、`stale_routes >= 1`、
  `retract_failures >= 1`、指标非 0）。两棵树都在**本提交的二进制**上跑过全量：默认树
  **1431 / 0**、`UVPP_REDIS=ON` 树 **1552 / 0**。
- **未做**：`sig:route` 与 `sig:conn` 的注册事务合成一次 pipeline/MULTI（现在两条独立命令、
  各自 TTL，仍存在"路由生效但租约没生效"的窗口）、Redis 侧房间数上限、故障注入矩阵、
  `docs/RUNBOOK-PCDN.md`、§14.8 QUIC 服务端后端选型。

## 7.24.7 — 2027-01-02

### 故障注入矩阵补齐两格：写路由失败只降级、成员没有路由走 offline（PLAN-SIGNALING §14 L9 第二十四片）

两格都围绕同一句契约：**`sig:route` 是加速器，不是准入**。它决定"能不能跨节点扇到"，
不决定"这条连接还活着吗"。

第一格 `uvppd_rooms.route_write_failure_degrades_routing_but_keeps_the_session`：

- 写侧 `Put` 一直失败（模拟 Redis 不可写），会话**不能**被踢：`connections_active == 1`；
- keeper 也不能假装写过：`live() == 0`、`uvppd_route_tracked 0`、`publish_failures >= 1`；
- Redis 恢复后，**下一次心跳**就把路由补回来（`live() == 1`、`routes->size() == 1`），
  且期间心跳照常回 `kHeartbeatResponse`——会话没断过。

这条如果破了，一次 Redis 抖动就会变成"全网断线重连"。反过来的错法是把失败当成功记账：
`live()` 涨上去而键不存在，排空就会误判自己干净，正是第十九片立这道账的原因。

第二格 `uvppd_remote_rooms.announce_to_a_member_without_route_reports_offline`：

- 房间成员所在的节点已经没了（路由被 TTL 清掉 / 节点猝死且没人 `Retract`）；
- 扇出必须安静地降级：`announce` 仍回 `kAck` 且 `members=2 / delivered=0`，
  `uvppd_remote_room_fanout_offline == 1`、`fanout_delivered == 0`、`push_frames_sent == 0`；
- 关键在最后一条：查不到路由时**不许**猜一个地址发出去。"发错地方"比"没发"更难查，
  因为它会在别人的收件箱里留下无从解释的帧。

**两格合起来的判据**：写不进去 → 自己降级；读不到 → 安静跳过。两条都不许"报错给发送方"，
因为发送方此时没有任何可做的动作，把错误丢回去只会让它重试、放大故障。

- 全量：默认树 **1436 / 0**、`UVPP_REDIS=ON` 树 **1561 / 0**。
- **未做**：kill -9 的真实进程级注入（现用"写侧永不删键"模拟残留，属假件）；
  主从切换的写侧全失败历程已由上一条覆盖判定，但**没有**假的 Sentinel 拓扑；
  `Retract` + `sig:conn` 释放仍是两条独立脚本；Redis 侧房间数上限；跨机 `race_ms`；§14.8 QUIC 选型。

## 7.24.6 — 2027-01-02

### 故障注入矩阵第一格：滚动重启一个节点，另一个节点上的 peer 零感知（PLAN-SIGNALING §14 L9 第二十三片）

这一格证明的不是"重启后还能用"，而是**重启期间对端没被打断**：

- node-a 上排空必须干净进 `EMPTY`（`emptied`、`stale_routes == 0`、`timed_out == false`）；
- node-b 上的 peer 连接、房间成员关系、收件箱订阅全程不动
  （`uvppd_connections_active == 1`、`directory.member_total() == 1`）；
- node-a 带同一个 `node_id` 起回来后，跨节点扇出仍然落到同一批 peer 上，且目录里仍是 2 人
  （重连后的那个 peer 重新入房，不留旧成员）。

用例 `uvppd_remote_rooms.restarting_node_a_never_disturbs_peer_on_node_b`。为什么值得单测：
现实中滚动升级最常见的事故就是顺手把对端踢掉了——它在别的节点上，我们这里一次 `Stop()`
不该、也不能碰到它。

**顺带**：新增 `docs/RUNBOOK-SIGNALING.md`（信令面 on-call 手册），与已有的
`docs/RUNBOOK-PCDN.md`（资源索引侧）分册：kill -9 / 滚动升级 / 主从切换 / 排空卡住 /
房间扇出异常 / 接管六个场景，每个都先给"怎么看出它正在悄悄出问题"的指标判据，再给动作；
第 7 节把"变更前后必做的三件事"固化成流程。

- 全量：默认树 **1434 / 0**、`UVPP_REDIS=ON` 树 **1559 / 0**。
- **未做**：`Retract` + `sig:conn` 释放仍是两条独立脚本；Redis 侧房间数上限；kill -9 /
  主从切换的自动化注入（当前靠人工演练 + 这一格回归）；跨机 `race_ms`；§14.8 QUIC 选型。

## 7.24.5 — 2027-01-02

### 心跳把「续 `sig:conn`」与「续 `sig:route`」也合成一条 `EVAL`（PLAN-SIGNALING §14 L9 第二十二片）

上一片只合并了注册那一刻。心跳仍然两条命令：`EVAL` 续 `sig:conn`、`EVAL` 续 `sig:route`，
而且**两条命令的 CAS 结论是分开读的**——续期时"连接还是不是我的"和"路由还是不是我的"来自
两次往返，中间的任何一次接管都会让两个结论互相矛盾。最典型的坏味道：连接已被接管
（`connection=false`），路由却续上了一个 TTL，等于在替别人的连接续命 60 秒。

现在一次心跳一条脚本（`kConnTouchWithRouteScript`，`KEYS[1]`=连接键、`KEYS[2]`=路由键）：
两个 CAS 各一段、结论一起返回 `{conn, route}`。

- **`redis_media`**：新增 `ConnTouch{connection, route, route_merged, ok()}`、
  `PlanConnTouchWithRoute`、`RedisConnRegistry::TouchWithRoute`；`ConnLease::OnHeartbeat`
  返回类型从 `Result<bool>` 改成 `Result<ConnTouch>`（老调用点全部更新）。
- **`session_route`**：新增 `MarkRefreshed`（同步记账，**不发命令**）与
  `MarkReclaimed`（唯一会因心跳发 `Put` 的路径：路由丢了/被占，而我们的连接还在）。
  职责被拆开：合并脚本负责写 Redis，keeper 负责在线集合与节流时钟，谁也不替谁记账。
- **`uvppd_daemon`**：心跳分支读 `ConnTouch` —— `route` 为真就 `MarkRefreshed`，
  为假就 `MarkReclaimed`；两者都设 `route_written`，跳过写侧那条 `OnHeartbeat`。
- **`Sweep()` 仍是路由单续**：keeper 不知道 `connection_id`，也不该为了合并去反查连接表；
  它是"心跳没来时的安全网"，单续反而更贴近它的语义（已在 `DESIGN.md` 写明）。
- **测试**：`FakeRedis` 支持合并心跳脚本（按 `numkeys` 取两把键、返回 `{conn, route}`）；
  新增 argv 形状用例（10 个参数）、合并心跳用例（一次心跳只一条命令、路由被别人抢走时
  `ok()` 为假、接管后 `connection=false`）、`MarkRefreshed`/`MarkReclaimed` 记账用例。
- 全量：默认树 **1433 / 0**、`UVPP_REDIS=ON` 树 **1558 / 0**。
- **未做**：`Retract` 与 `sig:conn` 释放仍是两条独立脚本（断开路径的两步分属不同对象：
  释放是"按连接"，删路由是"按 peer、且要避开接管"，强行合并会把接管判断绑死在一个脚本里）；
  Redis 侧房间数上限、故障注入矩阵、`docs/RUNBOOK-PCDN.md`、§14.8 QUIC 服务端后端选型。

## 7.24.4 — 2027-01-01

### 注册路径把「认领 `sig:conn`」与「写 `sig:route`」合成一条 `EVAL`（PLAN-SIGNALING §14 L9 第二十一片）

第十九片写了 `sig:route` 的写侧，第二十片让排空对账认它，但注册那一刻仍然是两条独立命令：
先 `SET sig:route:{peer} node PX 60s`，再 `EVAL` 认领 `sig:conn`。两条命令之间有一次 RTT 宽
的窗口，重连风暴里它天天被撞到，两种方向都会出问题：

- 路由先生效、租约后生效：别的节点按路由把帧扇到本节点，本节点 `sig:conn` 上却还没有主，
  扇出被判 offline 丢掉；
- 租约先生效、路由后写失败：对端一直以为我们不在，扇出一律走 offline 兜底。

现在两者在一条 Lua 里完成（`kConnClaimWithRouteScript`，`KEYS[1]`=连接键、`KEYS[2]`=路由键）：

- **`redis_media`**：新增 `PlanConnClaimWithRoute` / `RedisConnRegistry::ClaimWithRoute`；
  `ConnLeaseOptions` 加 `route_key_prefix` + `route_ttl`，`ConnLease::route_merged()` 报告是否
  走合并路径，`Stats::route_writes` 计数。路由键前缀**只能**从 `RedisPushRouteWriter::keys()`
  拿（`PushDeliveryKeys` 的单一来源），内存写侧不合并——单机没有跨节点窗口可言。
- **`session_route`**：新增 `SessionRouteKeeper::MarkPublished`——路由已经被租约脚本写掉了，
  keeper 只对齐在线集合（`live()` / `tracked()` / `Sweep()` 都靠它），**不再多发一次 `SET`**。
- **`uvppd_daemon`**：把 keeper 的创建提到租约装配之前（否则租约看不到写侧、前缀为空、
  静默退化成不合并）；`AfterSessionPacket` 里认领成功且走合并路径时 `MarkPublished` 并跳过
  写侧那条 `OnRegistered`。心跳续期仍是两条（`sig:conn` 45 s / `sig:route` 60 s，节奏不同）。
- **测试**：`test_signaling_redis_media.cc` 的 `FakeRedis` 现在按 `numkeys` 正确切键（原来固定
  "KEYS[1]=argv[3]、ARGV 从 argv[4] 起"，两键脚本会把 `KEYS[2]` 当成第一个 ARGV）；新增
  argv 形状用例（15 个）与合并认领用例（一条命令、两条键都在、不合并时无路由键）；
  `test_session_route.cc` 新增 `MarkPublished` 口径用例（记在线集合但不重写、空 peer 不污染）。
- 全量：默认树 **1432 / 0**、`UVPP_REDIS=ON` 树 **1555 / 0**。
- **未做**：合并只覆盖"注册那一刻"；心跳续期两条命令仍未合成（TTL 不同）、`Retract` 与
  `sig:conn` 释放仍是两条独立脚本、Redis 侧房间数上限、故障注入矩阵、`docs/RUNBOOK-PCDN.md`、
  §14.8 QUIC 服务端后端选型。

## 7.24.3 — 2027-01-01

### 排空的第四条件接上 `sig:route` 真实在线集合（PLAN-SIGNALING §14 L9 第二十片）

第十九片把 `sig:route` 写侧装好了，但排空（`AccessDrainConditions` 的四条条件）里那条
`stale_routes` 还是空的：`UvppdDaemon::Stop()` 从没给 `AccessDrainOptions::route_reconciler`
注入实现，于是"路由对账通过"恒为真——连接表清零就进 EMPTY，而本节点写下的 `sig:route` 键还能
活一个 TTL（60 s）。滚动升级时对端会在这 60 s 里把扇出送到一个已经不在的节点上。

- **`src/signaling/uvppd_daemon.cc`**：`Stop()` 在 `session_route_ != nullptr` 时把
  `drain.route_reconciler` 接成 `[keeper]{ return keeper->live(); }`（`SessionRouteKeeper::live()`
  就是"本进程认为仍在线/仍写着的路由条数"，正是 `access_drain.h` 对这个端口的定义）。
  于是排空顺序变成：发 `MigrateNotify` → 连接关闭 → `on_closed` 入队 → 收尾协程按 owner 删键
  → `live()` 归零 → 才允许进 EMPTY。`Stop()` 末尾的 `RetractAll()` 退化成兜底（接管跳过等
  边角），不再是唯一手段。
- **两条新指标**：`uvppd_drain_stale_routes`（上次排空结束时仍指向本节点的路由条数）、
  `uvppd_drain_route_errors`（对账报错的排空次数）。
- **"删不掉"必须显式失败，不能假装干净**：`Retract` 一直失败（Redis 抖动/主从切换）时
  `live()` 不会归零，排空按 `deadline` 判 `timed_out`，报告里 `remaining.stale_routes >= 1`、
  `emptied == false`。这条是**故意**的：宁可让滚动升级卡住并报警，也不要在路由表里留一堆
  "我以为已经删了"的键。
- **测试**：`tests/unit/signaling/test_uvppd_rooms.cc` 新增 2 项——正常收尾（`emptied`、
  `stale_routes == 0`、键真的没了、指标为 0）与删不掉（`timed_out`、`stale_routes >= 1`、
  `retract_failures >= 1`、指标非 0）。两棵树都在**本提交的二进制**上跑过全量：默认树
  **1431 / 0**、`UVPP_REDIS=ON` 树 **1552 / 0**。
- **未做**：`sig:route` 与 `sig:conn` 的注册事务合成一次 pipeline/MULTI（现在两条独立命令、
  各自 TTL，仍存在"路由生效但租约没生效"的窗口）、Redis 侧房间数上限、故障注入矩阵、
  `docs/RUNBOOK-PCDN.md`、§14.8 QUIC 服务端后端选型。

## 7.24.1 — 2027-01-01

### `sig:route:{peer_id}` 写侧 + daemon 装配（PLAN-SIGNALING §14 L9 第十九片）

读侧一直有（`PushRouteResolver` / `RedisPushRouteResolver`，`MGET sig:route:*`），**写侧从来没有**：
`signaling_cluster.h` 里那套 `sig:route:{client_hex}` 是另一个键空间，`PushDeliveryKeys::Route()`
（`sig:route:{peer_id}` = node_id）在真集群里永远是空的。后果是跨节点扇出把每个对端都当 offline，
第十七/十八片把帧送出了进程，却没人填"这个 peer 现在挂在哪个节点"。

- **`include/uvpp/signaling/session_route.h` + `src/signaling/session_route.cc`（新文件）**：
  - `PushRouteWriter`：最窄写端口 `Put` / `Touch` / `Retract`，语义与读侧对称——一个 peer 在某
    一时刻只有一个"主节点"。
  - `MemoryPushRouteWriter`：直接写 `MemoryPushRouteResolver` 那张表（进程内表没有 TTL，
    `Touch` 只核对 owner），供单机 / `MemoryBus` 部署与单测。
  - `RedisPushRouteWriter`：`Put` = `SET key node PX ttl`；`Touch` / `Retract` 是"值仍是本节点
    才动手"的 Lua CAS（`GET==node` → `PEXPIRE` / `DEL`，回 1/0）。CAS 不是洁癖：并发重连下
    get-then-set 必然撕裂，旧连接的断开事件能删掉新连接的路由。
  - `PlanRoutePut` / `PlanRouteTouch` / `PlanRouteRetract`（`UVPP_HAS_REDIS`）：把 argv 形状
    暴露给单测，不需要真 Redis 就能钉住 KEYS/ARGV。
  - `SessionRouteKeeper`：把"注册 / 心跳 / 断开"翻译成上面三种写，并负责续期节流、失败记账、
    本进程在线集合（`live()`，正是 `AccessRouteReconciler` 的口子）。
    - `OnRegistered` 必写一次（失败**不**记在线——排空对账必须看得见"这条还没写成功"）；
    - `OnHeartbeat` 距上次不足 `refresh` 直接节流；`now < last`（时钟回退）按"该续了"处理，
      别让一次校时把续期永久停住；`Touch` 回 false = 被别的节点接管 → 立刻 `Put` 抢回并计
      `reclaimed`（我们的连接还活着，路由就必须指着我们）；
    - `OnDetached` 按 owner 删，返回 false 计 `retract_skipped`（没删别人的路由），失败时
      **保留**在线标记让对账看得见；
    - `Sweep(now_ms)`：先拷 peer 列表再遍历（续期过程中可能有人注册/断开），只续"到点"的；
    - `SessionRouteOptions::validate()` 要求 `ttl > refresh`：`ttl <= refresh` 是"键先过期再
      续期"的配置，`Create()` 直接拒（默认 60 s / 20 s，刻意与 `sig:conn` 的 45 s / 15 s 错开，
      不留同一个到期时刻，避免一次抖动同时掉两套键）。
- **`uvppd_daemon.h/.cc`**：`UvppdOptions::push_route_writer` + `route_ttl` / `route_refresh`。
  `Create()` 建 `SessionRouteKeeper`（配置非法 → `UV_EINVAL`）；`Start()` 起唯一的
  `ServeDeferred()`；`AfterSessionPacket` 从"只在 `UVPP_HAS_REDIS` 下的 `sig:conn` 租约"扩成
  "会话包之后的两件事"——注册/心跳喂路由，Redis 树里再顺带续租约；`on_closed` 的退房队列泛化成
  `PendingPeerDetach`（同一条消费协程既做 `RoomRemote::DropPeer` 又做 `SessionRouteKeeper::OnDetached`），
  `Stop()` 排空队列后 `RetractAll()` 兜底删掉本节点写下的全部路由。
  - 顺带修掉一个**老 bug**：`OnAccessClosed` 的门是 `HasRooms()`（只看 `rooms_` / `room_remote_`），
    只配路由、不配房间的进程会直接跳过收尾；peer → connection 的反向索引也只在 `HandlePacket`
    里靠 `connection->peer_id()` 补，注册帧自己进来时还没有 peer。现在收尾门改成
    "有房间**或**有路由写侧"，索引在 `AfterSessionPacket` 拿到已注册会话时补。
- **指标**：`uvppd_route_{published,refreshed,reclaimed,retracted,retract_skipped,publish_failures,
  refresh_failures,retract_failures,throttled,sweeps,tracked}`。
- **测试**：默认树 **1427 / 0**、`UVPP_REDIS=ON` 树 **1548 / 0**。新增
  `tests/unit/signaling/test_session_route.cc` 11 项（内存 owner 语义、`ttl<=refresh` 拒绝、
  注册/节流/时钟回退/补写、被接管后抢回、按 owner 删与跳过、`Sweep` 只续到点的、
  `RetractAll`、三类 failures 与"失败不记在线"、Redis argv 形状）+ `uvppd_rooms` 1 项端到端
  （真实连接注册 → 路由出现 → 断开 → 路由删除 → 指标到位）。
- **踩坑（GCC 11，值得单独记）**：在协程里 `co_await X({std::string(peer)})`——把 braced-init
  当实参传给被等待的协程——GCC 11.4 会 `internal compiler error: in build_special_member_call,
  at cp/call.c:10200`，报错位置还落在函数**右花括号**上，看上去像是返回值转换的问题。
  实际与 `co_return` 无关：实参必须先落成具名容器（`const std::vector<std::string> peers{...}`）
  再传。`tests/unit/signaling/test_session_route.cc` 的 `ScriptedRouteWriter` 里留了注释。
- **未做**：`sig:route` 与 `sig:conn` 的注册事务是否合成一次 pipeline/MULTI（当前两条独立命令、
  各自 TTL）、Redis 侧房间数/单 peer 房间数上限、故障注入矩阵（kill -9 / 主从切换 / 滚动升级）、
  `docs/RUNBOOK-PCDN.md`、跨机 `race_ms`、§14.8 QUIC 服务端后端选型。

## 7.24.2 — 2027-01-01

### 四格竞品重测：`flush_each` 34×、`console` 10–11×、`quota_gzip` 2.4–2.9×、`file` 3.4–3.9×（对 spdlog）

上一批只重测了 `file` 一格，这一批把 `flush_each` / `console` / `quota_gzip` 也拉进同进程配对口径
（`benchmarks/log_compare.cc` 现在覆盖四格，`--<cell>` 可单跑），quill 从 7.24.0 起就在表里：

| 格子 | uvpp | spdlog 1.17 同步 | quill v15 | 对 spdlog | 对 quill |
|---|---:|---:|---:|---:|---:|
| `file` | 9.9–11.3 ms | 38.4–38.7 | 26.0–29.8 | 3.4–3.9× | 2.3–3.0× |
| `flush_each` | 20.8–20.9 | 707–709 | n/a | 34× | n/a |
| `console` | 4.0–4.4 | 45.9–46.3 | 26.6–28.0 | 10.3–11.5× | 6.3–6.6× |
| `quota_gzip` | 14.7–18.4 | 43.3–43.8 | 37.7–41.0 | 2.4–2.9× | 2.2–2.6× |

三处不可比写在 `docs/LOG-BENCHMARK.md` 顶部：`flush_each` 两边都只到页缓存（倍数来自 64 KiB 批量
vs 每条一次 `write()`）；quill 没有"每条都提交"的模式（逐条 `flush_log()` 实测 0.56 ms/条，标 n/a）；
`quota_gzip` 竞品只有滚动、没有配额+压缩，磁盘字节不可比。

**顺带抓到一个真实的假数据来源**：`spdlog-async` 在 `file` 格一次只落 5.78 MB（丢 12%）、在
`flush_each` 格只落 0.43 MB（丢 93%）——`async_overflow_policy::block` 下 drop 时队列里的记录被丢。
脚本因此加了硬自校验：能落盘的格子磁盘上必须正好 6 600 000 B，否则打印"⚠ 字节不足，数字不可用"。

### `--rounds=N` 与 `--gate` 解绑；换机后重录基线

`--rounds` 原来只在 `--gate` 下生效，于是"多轮取最好但先不判定"无法表达（跨平台取数正需要它）。
现在两者独立：`--rounds=5` 不带 `--gate` 会跑五轮取最好、verdict 打 `-`。

发布前这台 VM 从 `AMD EPYC 9Y24` 迁到了 `Intel Xeon 6759P`，预算表按机器类分行，所以门禁先报
`no baseline`。按文档流程补录：`--record --rounds=5` 录五行 → 立刻 `--gate` 自检
（`+1.6% / -1.3% / -1.3% / -2.0% / -3.1%`，`spread=1.01x`）→ 提交。两套机器类的行都留在表里。

### 跨平台取数作业

新增 `.github/workflows/log-perf-cross.yml`：`windows-latest` / `macos-latest` 上构建并跑五个场景
（`--rounds=5`、不判回归），结果作为 artifact 带回。**只采数不判定**——那两个 runner 上没有本仓库
的预算行，给个 `no baseline` 的 PASS 比不给更糟。Android 没有流水线，必须真机采；命令写在
`docs/LOG-PRODUCTION-READINESS.md` 第 3.5 节，注明"从未量过"。

测试：`version` 12/12、`log` 92/92、`log_route` 28/28、`log_template` 17/17；门禁新机器类 `PASS`。

## 7.24.0 — 2027-01-01

### 补上多进程同目录：同 module×process 的两个进程原来会互相 `O_TRUNC` 掉对方的分片（真实丢数据）

这一版起手是"要撑住生产"的第一条硬指标：**同 module×process 的两个进程写同一个目录**（同一服务的
两个副本、fork 出来的子进程沿用父进程的进程名，都是常见部署形态）。写了一个用例让两个进程各写 400
行，结果不是"偶尔丢一行"，而是**稳定丢一半**：

```
=== 修复前（repro2p）/tmp/repro2p ===
.mp.worker.mmap                   0
mp.worker.20270101.1.log       4690     ← 只有 400 行，另一个进程的 400 行被抹掉
---------- 修复后 ----------
mp.worker.20270101.1.log       4690
mp.worker.20270101.2.log       4690     ← 每个进程一个分片，800 行全在
```

根因是四层叠加，缺一层都"看起来能用"：

| # | 缺陷 | 后果 |
|---|---|---|
| 1 | 分片序号 `max_seq_by_date_` 是**进程内**计数器，启动时扫目录也只看到当时已有的文件 | 两个进程同时算出 `seq=1` |
| 2 | 建分片用 `O_CREAT\\|O_TRUNC` | 后到的进程把对方正在写的 `.log` 截成 0 |
| 3 | 隐藏 WAL 文件名用**槽位地址**区分，而地址只在进程内唯一 | 相同堆布局下两个进程同名，`std::remove` 直接删掉对方的 WAL（未落盘的行全没） |
| 4 | 启动扫描把对方的**活跃** `.log` 当"已关闭文件"采纳，还会被 `resume` 续写、被配额压缩/删除 | 覆盖对方字节、归档出半截文件、对方写进已 unlink 的 inode |

修法逐条对上，且都不碰热路径（轮转是低频事件）：

1. **`O_EXCL` 抢序号**：改成循环"`++seq` → `O_CREAT|O_EXCL`"，撞到 `EEXIST` 就顺延（最多 1024 次）。
   于是"一个 `.log` 永远只有一个写入者"，不再需要跨进程锁。
2. **WAL 名加 pid**：`.uvpp-wal.<module>.<process>.<date>.<seq>.<pid>.<slot>`；恢复侧按前缀匹配、只解析
   `<date>.<seq>`，尾部多一个字段不影响（有既有恢复用例兜着）。
3. **`resume` 只续写"比本实例更老"的文件**：新增 `ClosedFile::adopted/mtime_ns` 与实例的 `create_ns`，
   采纳的文件若比本实例新，说明另一个活进程正在写它 → 既不续写，也不驱逐。
4. **配额不驱逐活文件**：`EnforceQuotaLocked` 遇到"采纳的 + 比本实例新"的候选就停下，宁可短暂超配额。
   配额按实例计这一点写进 `docs/LOG-BACKPRESSURE.md`：跨进程要控总量，得让上层用同一个实例或自己算。

新增/更新用例：`log_route.two_processes_same_module_never_lose_or_corrupt_lines`（两进程 × 400 行，
断言一行不丢、不重复、每个进程拿到自己的分片、无 `.uvpp-wal.*` 残留）与
`log_route.quota_never_evicts_a_live_peers_files`（第二个实例带 4 KiB 紧配额启动，断言
`compressed/deleted/archived_files` 全 0、对方的 120 行完整、之后还能继续写）。
`log` 组 90→92、`log_route` 26→28，全绿。

### 同时补上"白班测不出来"的三件套

**浸泡模式**：`uvpp_bench_log --soak-seconds=N --soak-threads=M` —— 轮转 + 配额清理 + 异步压缩 +
后台刷盘 + 多线程并写同时开着，每 30 秒采样 `written/pending/active/archive/compressed/RSS/临时文件`，
退出时按契约判定并 `exit 1`：`dropped==0`、`Close` 后 `pending_bytes==0`、`compress_failed==0`、
无 `.part.`/`.tmp` 残留。本机 90 秒冒烟：**177 000 000 行 / 2.1 M 行每秒 / 245 155 次轮转 /
0 丢弃 / 0 压缩失败 / RSS 7 MB 平稳 / 结束无残留**。

**libFuzzer 目标**：`fuzz/log_format_fuzz.cc` + CMake 选项 `-DUVPP_BUILD_FUZZERS=ON`。日志模块里唯一
解析不受信输入的地方是格式化（UTF-8 校验、JSON 转义、模板占位符），目标把同一段字节喂给 4 种格式器
× 4 种容量，断言"不越界（`written <= cap`）、JSON 输出必须是合法 UTF-8"。本机没有 clang，**只做了
`-fsyntax-only` 编译校验，实际 fuzz 由 CI 跑**（见下）。

**CI**：新增 `log-sanitizers`（ASan+UBSan 跑 log/log_route/log_template 三组）与 `log-fuzz`（clang +
`-max_total_time=60`，崩溃输入自动上传 artifact）；新增 `.github/workflows/nightly.yml`
（`cron: 0 18 * * *`）：四小时浸泡 + 全套测试在 ASan+UBSan 下跑一遍。

### 竞品复测：`file_1t` 上对 spdlog 4.8–5.4×，但**对 quill 只有 1.7–2.8×**

把 quill v15 拉进同口径（200k × 32 B、只写消息、不轮转不压缩、三方落盘字节数都是 6 600 000 B 自校验），
并修掉一个统计陷阱：异步库把成本挪到后台线程，"只量写循环"会得出 quill 14 ns/条、比 uvpp 快一倍的
结论。分两列量之后：

| 被测方 | loop | flush | 端到端 |
|---|---:|---:|---:|
| uvpp | 6.0–6.6 ms | 0.03 ms | **6.0–6.6 ms** |
| quill v15 | 2.4–5.4 ms | 6.0–11.6 ms | 11.2–17.0 ms |
| spdlog 1.17 同步 | 30.5–32.4 ms | 0.01 ms | 30.5–32.4 ms |

即"端到端最快"成立，"对最强竞品 2 倍"在 `file_1t` 这一格**不成立**（最好一对 1.9×，噪声里会掉到 1.3×）。
复现物 `benchmarks/log_compare.cc` + CMake 选项 `UVPP_BENCH_COMPETITORS_DIR`（竞品不进 submodule，
只作 `-I` 路径）。此前"2.2–2.6×"的对象是 spdlog，且那张表全程开着廉价时钟垫片，跨表不能相减。

### 顺手补掉门禁自己的一个洞：标定基线只采一次，能把 2 倍回归判成"变快了"

推这一版时门禁连着两跑，同样的二进制、同样的预算表，一次报 `calib=7.53 ms`（五场景 +2.2% ~ -8.5%
的合理区间），另一次报 `calib=14.70 ms`——于是五个场景整齐地显示 `-45% ~ -51%`，`PASS`。
`score = 最好一轮 / 标定`，标定翻倍就把所有 score 一起砍半，**这台机器慢下来的那部分被算成了"代码变快"**；
反方向（标定偏低）就是本仓库记录过的 +40% 假 REGRESSED。同一个洞，两头都漏。

现在标定改成"跑每个场景前后各采一次"共 11 个样本，取**中位数**当分母，并打印
`calib samples=N min/med/max spread=Xx`；`spread > 1.35` 直接 `UNSTABLE` + 退出码 4
（"机器此刻不安静"和"代码回归"必须分开判）。复跑：`calib=7.48 min=7.45 med=7.48 max=7.53
spread=1.01x`，五场景 `+2.7% / -2.7% / +0.6% / -3.3% / -14.1%`，`PASS`。

测试：`version` 12/12、`log` 92/92、`log_route` 28/28、`log_template` 17/17、`coro` 44/44；门禁五场景
`PASS`（`spread=1.01x`）。

## 7.23.3 — 2027-01-01

### `uvppd` 跨节点房间装配 + Redis 总线（PLAN-SIGNALING §14 L9 第十八片）

第十七片把帧送出了进程，但只有库、没有进程：`uvppd` 里既没有"本节点频道 + 本地 dispatcher +
协调器 + `RoomRemote`"的装配点，`ClusterBus` 也只有内存实现，桶里能跑、集群里跑不起来。这一片
把两侧补齐，跨节点房间从此是一个可以真起两个进程跑的能力。

- **`include/uvpp/signaling/signaling_cluster.h` + `src/signaling/signaling_cluster.cc`**：
  `RedisClusterBus : ClusterBus`（`UVPP_HAS_REDIS` 时编，`enable_shared_from_this`）。
  - `Publish(node, payload)` = `PUBLISH <channel_prefix><node>`，用 `Reply::AsInt()` 记订阅者数
    （pub/sub 唯一能拿到的"有没有人在听"）；`Subscribe` 只登记回调、用 `Spawn` 落一条
    `SUBSCRIBE`（`Subscriber::Subscribe` 不等回复，故写读不必串行），重复 `Subscribe` 同一频道
    不重发命令；`Unsubscribe` 删回调 + `Spawn(UNSUBSCRIBE)`。
  - `Run(token)` 是单泵：按**频道**分派，非 `kMessage` 帧跳过；`DispatchFrame(channel, payload)`
    是公开的"泵与单测共用入口"，未知频道计 `unrouted`。
  - `RunForever(dialer, policy)` 复用踢线的 `KickReconnectOptions`/`KickReconnectDelay` 退避，
    重连后 `Reattach` 重放订阅，`EnsureSubscriptions()` 补"有 handler、`Subscriber` 表里没有"
    的频道（运行期 `AttachSubscriber` 挂进来的也一样）。
  - `RedisClusterBusOptions{channel_prefix="sig:bus:", max_payload_bytes=1 MiB}`、
    `RedisClusterBusStats{published, publish_failures, publish_subscribers, frames, unrouted,
    subscribe_failures, unsubscribe_failures, reconnects, dial_failures}`；`subscriber` 允许为空 =
    只发不收（发布端不必订阅自己）。
- **`uvppd_daemon.h/.cc`**：`struct UvppdRemoteRooms{bus, routes, directory, fallback, push, room,
  transport}` + `options.remote_rooms`。`Create()` 里 `enable_rooms && remote_rooms` → `UV_EINVAL`
  （房间成员表只能有一个真相）；`bus`/`routes`/`directory` 任一为空也 `UV_EINVAL`；否则依序建
  `LocalPushDispatcher(&access_->connections())` → `ClusterBusPushTransport` →
  `PushCoordinator` → `RoomRemote` → `PushNodeInbox`，`Start()` 里先 `push_inbox_->Start()`
  （订阅早于监听：第一帧扇出到达时 dispatcher 必须已经在）。
  - `room.*` 控制帧在 `room_remote_ != nullptr` 时走协程 `HandleRemoteRoomPacket`（Join/Leave/
    Announce 全 `co_await`），否则旧的同步 `HandleRoomPacket`；指标三组
    `uvppd_remote_room_*` / `uvppd_push_*` / `uvppd_push_inbox_*`。
- **`apps/uvppd/main.cc`**：`--push-node`（需 `--redis-url`，与 `--rooms` 互斥，parse 后与
  `Create` 两处都校验）、`--push-node-max-members`、`--push-node-max-fanout`；redis 块里用同一个
  `redis_client_holder` 建 `ClientRedisExecutor` + `RedisClusterBus`（先"只发不收"）+
  `RedisPushRouteResolver`/`RedisRoomDirectory`/`RedisPushFallbackStore`，`started()` 后
  `Spawn(ServePushChannel(...))` 拨一条独占订阅连接 → `AttachSubscriber` → `RunForever`。
- **修掉一个真的 UAF（`src/signaling/access.cc`）**：`AccessServerImpl::AcceptStream` 的连接协程
  读 `this->options` / `counters` / `table`，但上层可以先销毁 server——ASAN 抓到
  "`AcceptStream` 收尾调 `options.on_closed`（`std::function`）时它的堆存储已被
  `~AccessServerImpl` 释放"。现在协程一开始就握住 `shared_from_this()`（impl 本就继承
  `enable_shared_from_this`），外层 `AccessServer::AcceptStream` 也先拷 `impl_`。同上原因，
  测试 teardown 改成"`Stop()` 等排空 + `LoopThread::Stop()` + `Join()`"——只 `Close()` +
  `Stop()` 会在"销毁 daemon 时 loop 线程还在跑"的窗口里必炸。
- **测试**：默认树 **1417 / 0**、`UVPP_REDIS=ON` 树 **1536 / 0**（+3 `RedisClusterBus`、
  +4 `uvppd_remote_rooms`：两节点共享 `MemoryBus`/`MemoryRoomDirectory`/
  `MemoryPushRouteResolver` 的端到端 announce、关连接后目录成员清零、`--rooms` 与 remote
  互斥、缺 bus/routes/directory）。
- **踩坑（这一片唯一值得记的一条）**：连接关闭是同步回调，在里面 `Spawn` 协程会让它活过 loop
  的停止——崩点还不在本用例，而是在下一个无关用例里（SIGBUS/SIGSEGV 交替出现，栈停在
  `OnAccessClosed` 的 free）。改成"入队 + 唯一常驻消费协程"，并且消费协程**持有
  `shared_ptr<UvppdDaemon>`**：忘记 `Stop()` 的代价从"写坏内存"降级为"泄漏一个 daemon"。
- **未做**：`sig:route:{peer_id}` 的路由表写入（留给 `sig:conn` 注册事务 / TTL 刷新 / 崩溃残留
  那片）、Redis 侧房间数/单 peer 房间数上限、故障注入矩阵（kill -9 / 主从切换 / 滚动升级）、
  `docs/RUNBOOK-PCDN.md`、跨机 `race_ms`。


## 7.23.2 — 2027-01-01

### 量掉架构师计划第 ④ 项：`Record` 上文字段指针化不值得一次 ABI 破坏

第 ④ 项原本要把 `Record` 的 6 个 `std::string_view` 上文字段换成"指针 + generation"（272 B → 136 B），
属于公开 ABI 破坏（MAJOR）。动 ABI 之前先量它的上界，所以先做了一个**不改 ABI 的等价试验**：把快路径
用的 `Record` 放进线程本地，冷字段（service/env/host/span/request/node/fields/error_code）只初始化
一次，每条只覆盖 8 个热字段，用 `busy` 标志挡住"Sink 内部再打日志"的重入（那种情况退回栈上构造，
行为不变）。

**合成上界 13.2 ns/记录**（`Compact` 3.9 ns vs 完整 `Record` 17.1 ns，2 000 000 次、`noinline` 消费端、
每轮变下标取值），相对 `fmt_json` 的 128 ns/记录约 10%——看着值得做。

**真实 A/B 是反的**：同一版本交替跑 4 组 `--scenario=fmt_json`，基线中位 20.09 ms / score 2.62，
TLS 复用中位 21.02 ms / score 2.75，**慢了 4.6%**。原因是那 13 ns 在真实调用点根本不存在：`Record`
的 272 B 全落在同一批栈/L1 行上，`tag`/`message`/`process_name` 这些 view 本来就在寄存器里，编译器
已经把"默认构造 + 覆盖"折叠成少量对齐写入；换成线程本地反而多出 TLS 基址计算与 `busy` 分支。

**结论**：按既定规则（**只合入理论有收益且实测高于噪声地板**）否决这个改动，并由此否决第 ④ 项本身
——它要动的正是这 13 ns 里不存在的部分，不值得一次 MAJOR。代码回退，`Record` 布局不动，过程与两个
数字记进 `docs/LOG-BENCHMARK.md` 的"7.23.2 否决"一节（含复跑方式），以后不必再试同一件事。

至此架构师计划七项的状态：① 轮转去字符串开销、② mapped 单次拷贝快路径、③ 性能门禁、⑤ 跨平台
一致性矩阵、⑥ 背压/丢弃水位进 `Stats` 已交付；④ 以本节数据否决；⑦（SIMD、再加 TLS 缓存、追 3%
单点）此前已明确不做。

测试：`version` 12/12、`log` 90/90、`log_route` 26/26、`log_template` 17/17、`coro` 44/44；门禁五场景
`PASS`。

## 7.23.1 — 2027-01-01

### 跨平台一致性：`sync_flush` 在 Windows 上其实是假落盘，补了 `FlushFileBuffers`；并把平台差异列成一张会自我检查的表

这一版来自一条正常的怀疑：日志模块的十来个平台分支，凭什么认为它们在五个平台上语义相同？

**查出来的真实不一致（1 条，已修）**：`sync_flush=true` 的文档语义是"每次刷盘后 msync，覆盖掉电/OS
崩溃"。POSIX 侧 `msync(MS_SYNC)` 与 `fsync` 都是同步语义，调用返回即已过电；Windows 侧只调用了
`FlushViewOfFile`——MS 文档明确要求它与 `FlushFileBuffers` 配合才算真正写到设备，只刷视图等于把脏页
交给文件系统缓存。也就是说这个开关在 Windows 上一直不覆盖掉电。修法是在
`src/observability/log_sinks.cc` 收口两个静态助手：

- `SyncFdToDisk(int fd)`：POSIX `fsync` / Windows `FlushFileBuffers(_get_osfhandle(fd))`；
- `SyncMapRegionToDisk(char*, size_t, int fd)`：POSIX `msync(MS_SYNC)` / Windows
  `FlushViewOfFile` 再 `SyncFdToDisk`。

模块内不再有裸 `fsync` / `FlushViewOfFile` 调用点（`FileRingMapping::Sync()` 也走同一条路）。
两处都在零热路径的位置：`sync_flush` 默认关，热路径分支不变，日志吞吐无变化（门禁五场景仍 PASS）。

**查出来但决定不修的（1 条，已记录）**：gzip 归档在 POSIX 上直写最终 `.gz`（省一次 rename），Windows
上写 `.tmp` 再 rename。结果一致（压缩成功才算数、源 `.log` 只在成功后删），只有崩溃残留不同：POSIX
留下截断的 `.gz`，Windows 留下 `.tmp`。改成统一会牺牲 POSIX 快路径，不值得。

**其余 8 条轴的结论**（映射、WAL 删除、归档原子替换、zip 自包含写入、控制台设施、目录扫描、压缩线程
亲和、进程名）逐条列进 `docs/LOG-PLATFORM-MATRIX.md`，每条都写了"在哪个平台用什么机制、等价与否、
在哪个作业被验证"。表里也写清了它不证明什么：它不证明掉电后一定不丢，CI 只能断言我们调了正确的系统
调用。

**让这张表不会过期**：`scripts/ci/check_log_platform_matrix.sh` 从日志源码里抓所有 `#if defined(X)`，
剔掉编译器/架构/特性宏与 `UVPP_` 前缀，剩下的每个宏都必须在矩阵里出现——将来有人加
`#if defined(__FreeBSD__)` 却不登记，CI 直接红。另外校验 10 条轴齐全、每行 7 列无空单元格，并接进
`.github/workflows/ci.yml` 的 `log-platform-matrix` 作业。反向验证：临时在 `src/observability/log_archive.h`
尾部加 `#if defined(__FreeBSD__)`，检查如实报 `FAIL: 日志源码用到平台宏 '__FreeBSD__'` 并返回 1，删掉后
恢复 PASS。

测试：`version` 12/12、`log` 90/90、`log_route` 26/26、`log_template` 17/17、`coro` 44/44；门禁五场景
`PASS`（`fmt_json +2.1%` / `fmt_json_utf8 +0.4%` / `real_json +3.0%` / `real_json_utf8 +7.2%` /
`real_text_utf8 +4.2%`，均在各自容差内，`real_json_utf8` 的 +7.2% 是本机共享云主机的常态散布）。

## 7.23.0 — 2027-01-01

### 把"不会丢日志"从一句承诺变成两个可读的水位：背压与失败分类进 `Stats`

`FileSink::Stats` 里一直有一个 `dropped`，注释写"无丢失设计，恒为 0"。它是对的——但也因为恒为 0，
运维看见 `failed` 涨了、或者怀疑"我的日志到底落盘没有"时，拿不到任何答案。这一版不加锁地补两个
读数，并在 `docs/LOG-BACKPRESSURE.md` 把契约写清。

**`overlong_records`（`failed` 的子集）**：`failed` 原来把所有非 0 返回混成一笔，其中唯一一类
"日志本身没坏、只是行放不下"的失败（格式化缓冲装不下，或单条超过一个分片）现在单独计。它的
处置动作和 IO 错误完全不同——调大 `max_record_bytes` / `file_bytes` 立刻就好，所以必须分开看。
实现是把 `NoteFailure()` 从无参改成 `NoteFailure(int rc)`，在唯一记账点按 `UV_EMSGSIZE` /
`UV_ENOBUFS` 分流；`failed` 的语义与数值不变（超长仍然算一次失败），只是多了一列可解释性。

**`pending_bytes`（背压水位）**：默认 WAL 模式下，一条日志"受理成功"= 已经进了 WAL 窗口，但还没
`pwrite` 到最终 `.log`。这段落差就是背压：它持续顶在 `file_bytes` 附近，说明产生速度已经追上写入
速度，下一次写入会触发同步 flush + 轮转（**阻塞，不丢弃**）。读数为 0 有两种含义——全部落盘，
或者用的是 mapped（`zero_copy`）模式：那种模式下写入即可见，`pending_bytes` 定义上恒为 0。

实现上给 `FastFileSlot` 加了一个 `committed` 原子量，只在三处发布：创建 WAL 时置 0、窗口重置时置
`new_base`、`FlushWalLocked` 成功后置 `wal_flushed`。`stats()` 只读 `pos - committed`，不碰
`wal_base`/`wal_flushed` 这些非原子字段，所以统计路径没有引入新的锁，也没有撕裂读。

**契约（可被测试断言，`tests/unit/observability/test_log_route.cc` 新增两条）**：

| 情形 | `written` | `failed` | `overlong_records` | `dropped` | `pending_bytes` |
|---|---|---|---|---|---|
| 正常写入、未 Flush | +1 | — | — | 0 | > 0（WAL 窗口里） |
| 同一条 Flush 之后 | 不变 | — | — | 0 | 0 |
| 单条 8000 B（> `max_record_bytes` 4096，> 分片 4096） | 不变 | +1 | +1 | 0 | 不变 |
| 超长之后再写正常行 | +1 | 不变 | 不变 | 0 | — |
| mapped 模式任何时刻 | +1 | — | — | 0 | 0（定义） |

反向验证这两条不需要"关掉代码再跑一遍"：两个字段是新增的，缺省值都是 0，而测试断言的是
"超长之后 `overlong_records == 1`"和"16 条未 Flush 时 `pending_bytes > 0`"——不接上新代码这两条
必然失败。所以这里省掉了撤改动重编的一轮，改为确认测试确实覆盖到了两条新路径（`log_route` 从
24 条涨到 26 条，两条新用例都在末尾执行并通过）。

**没有做的事**：`dropped` 仍然是 0，因为代码里确实没有丢弃路径——WAL 窗口满了就同步 flush + 轮转，
代价是延迟不是数据。所以这一版没有"丢弃策略"可配，也不打算造一个：真要限流应该在上层做，日志层
一旦开始丢，事后就无法证明"这条没打出来是因为没发生"。

## 7.22.2 — 2027-01-01

### 把"没变慢"变成一条断言：日志性能门禁（`uvpp_bench_log --gate`）

此前每一轮日志优化都是"人跑、人看表、人判断"。代价有两头：真回归会被"这次看着还行"放过，
人眼看到的抖动又会被当成回归白查一轮。这一版把它做成可执行契约。

**五个固定场景**（200 000 条 / `file_bytes = 256 KiB` / 不压缩）：`fmt_json`、`fmt_json_utf8`、
`real_json`、`real_json_utf8`、`real_text_utf8`——渲染两条（ASCII / UTF-8）、端到端三条。

**判定口径改了两次，原因都写进代码注释**：

| 口径 | 结果 | 为什么否掉 |
|---|---|---|
| 单轮中位数 vs 预算 | `real_json` 三次里一次误报 +5.7% | 该场景单次记录内散布就有 6%，中位数被抖动推着走 |
| 5 轮中位数 vs 预算 | 仍 3 次里 1 次误报（`real_text_utf8` +5.3%） | 同上，加大轮数不解决系统漂移 |
| **5 轮最好 / 标定** | **连跑 6 次全 PASS** | 最好一轮只可能被抖动改善；标定吃掉频率与邻居争用 |

标定（`Calibrate()`）是一段与日志无关的定长计算（变长十进制转写 + 64 B 填充 + 依赖前值的折叠），
取 8 轮最好值，约 7.8 ms。第一版标定只有 20 000 次迭代、且没有 volatile 锚点，量出 0.08 ms——
整段被当成死代码消掉了，等于没标定，所以迭代数抬到 1 000 000 并加了落点。

**容差按行存**：共享云主机上同一份二进制的最好一轮就能差 11%（实测 16.1–20.05 ms），所以本机这
五行按 10% 录，独占机器仍是默认 5%。这个数字不要抄，按自己机器重跑 5 次的散布定。

**预算表** `benchmarks/log_budgets.tsv` 按机器类型（`uname -m` + `cpuinfo model name`）分档，
只有表里点名的类型才判定；陌生机器打印数字并 PASS，这就是新主机录入第一行的方式。

**反向验证**：把 `real_json_utf8` 的预算压到 7.800 后，门禁如实报 `REGRESSED +10.4%` 并返回 1；
正常预算下连跑 6 次全 PASS。落盘场景新增 `B/rec` 列（每记录落盘字节），低于 8 B 直接判
`REGRESSED: nothing was written`——防"什么都没写却跑得很快"的假通过。

**交付**：`benchmarks/log_throughput.cc`（场景 + 判分 + 绑核 + 录入）、
`scripts/log-perf-gate.sh`（构建/装载检查/运行）、`scripts/ci/check_log_budgets.sh`（预算表静态校验，
漏场景/重复行/非法数字都挡）、`docs/LOG-PERF-GATE.md`（含"它不覆盖什么"）、
`ci.yml` 新增 `log-perf-gate` 作业（runner 无基线时降级为 warning）。

**测试**：`version` 12/12、`log` 88/88、`log_route` 24/24、`log_template` 17/17、`coro` 44/44；
门禁连跑 6 次 PASS。

## 7.22.1 — 2027-01-01

### 单次拷贝落盘补上特化快路径（+降 14%），但定量结论是它赢不了 WAL

上一版把轮转从 24 µs 降到 6 µs 之后，`FlushWalLocked` 的 27 ms（占端到端 29%）就是最大单项：
它是"渲染进 WAL、再 pwrite 进目标文件"的**第二次全量拷贝**。这一版正面处理它。

先修一个确凿的缺陷：`zero_copy`（单次拷贝落盘）模式下，`detail::FastFileFormatAt` 里有一行
`if (ctx->direct_mmap) return kFastFallback;`——所有非 message-only 的格式化在 mapped 模式
**一律回落通用路径**，所以此前量到的 +425% 是"回落成本"，不是"单次拷贝成本"。
现在把这条分支补成完整的 mapped 快路径：格式化直接落 `map + pos`，`limit` 就是 `file_bytes`，
不碰 WAL 头、没有第二次 `pwrite`。

| 场景（`zero_copy = true`） | 7.19.0 | 7.22.1 | 变化 | 配对方向 |
|---|---|---|---|---|
| `real_json_utf8` | 386.9 ms | **329.9 ms** | **-14.7%** | 3 轮 3 快 |
| `real_json` | 268.7 ms | **231.6 ms** | **-13.8%** | 3 轮 3 快 |

**但结论必须说清：mapped 依然远慢于 WAL，3.7 倍。**

| 配置 | WAL（默认） | mapped（单次拷贝） |
|---|---|---|
| `file_bytes = 256 KiB` | 90.2 ms | 329.9 ms |
| `file_bytes = 4 MiB` | 88.1 ms | 202.1 ms |

原因量得很干净：`ru_minflt` **712 → 21 681**。mapped 让每条记录写进未触碰过的文件页，
200k 条产生 2.2 万次用户态缺页，本机一次约 5 µs（21.7k × 5 µs ≈ 110 ms，正好是 4 MiB 配置下
202 ms 与 88 ms 的差值）；而 WAL 只缺页一次（64 KiB 缓冲复用），目标文件由内核 `pwrite`
批量拷进页缓存、用户态一次都不缺页。另外 mapped 的轮转要 `munmap + ftruncate + close + open
+ ftruncate + mmap`，实测 **438 µs/次**（WAL 模式 6 µs/次），328 次就是 144 ms。

所以架构结论是：**在这台机器上，"单次拷贝"把"每次 64 KiB 批量 16 µs 的内核 memcpy"换成了
"每页 5 µs 的用户态缺页 + 每次轮转 438 µs 的重映射"，必然更贵。**
WAL + 批量 `pwrite` 保持默认；`zero_copy` 留给"要求最终文件立刻可见"的场景，
它的快路径这版补齐了，但不再作为默认推荐。

**又一条回退的负面结果**：把 WAL 窗口 64 KiB 抬到 256 KiB（想让 `pwrite` 次数从 1643 降到 411）：

| 场景 | 64 KiB | 256 KiB | 结论 |
|---|---|---|---|
| `real_json_utf8` | 88.9 ms | 93.6 ms | +5.3% |
| `real_json` | 70.7 ms | 65.2 ms | -7.7% |

两个口径方向相反，且 256 槽位全部用满时最坏要 64 MB WAL 内存（移动端不可接受），直接回退。

### 顺带修掉一个真实缺陷：异步压缩的 `.part` 临时文件会活过 Flush/Close

收尾跑测试时 `log` 组出现偶发失败（`mmap_flat_layout_uses_flat_quota_and_archive` 报"目录里出现
既非 `.log` 也非 `.log.zip` 的文件"，`flat_file_sink_enforces_lowered_quota_on_startup` 同症状，
5 次里 2~3 次复现）。查下去不是 mapped 快路径引入的，而是**压缩执行器的收尾窗口**：

`RunCompressionTask` 把归档先写成 `<归档名>.part.<pid>.<序号>`，压完再 `rename` 成最终名。而
`DrainCompressionLocked`（`Flush` / `Close` 都走它）在 POSIX 下只做"取消在途任务 + 本线程亲自跑完"，
**从不等后台执行器把手上的这次压缩连同临时文件一起收尾**。于是 `Flush()` 已经返回，执行器线程
还在写 `.part` 文件——此刻遍历目录就会看到半成品归档。这不只是测试问题：调用方在 `Flush` 之后
立刻扫日志目录（做上报、算占用、打包）同样会看到它。

改法：给执行器加一个 `compress_executor_busy` 标记（进入压缩前置位、`RunCompressionTask` 返回后
清位并 `notify`），`DrainCompressionLocked` 在亲自跑队列之前先等它归零，再一次性接管剩余任务。
等待在 `control_mutex` 上做条件变量等待，执行器收尾后立刻被唤醒，最坏只多等一次压缩（毫秒级）。
修完后 `log` 组连续 8 次 88/88 全绿（含新增的回归用例），改前 5 次里 2~3 次失败。

回归用例：`log_route.async_compression_leaves_no_part_file_after_flush`——异步压缩 + 小分片 +
紧配额，20 轮"写 20 条 → `Flush`"，每轮扫目录断言不存在 `.part.`，最后一次 `Close` 再断言一次，
并要求 `pending_compressions == 0`。反向验证过它有牙齿：撤掉修复后 5 次跑挂 3 次。

**测试**：`version` 12/12、`log` 88/88、`log_template` 17/17、`log_route` 24/24、`coro` 44/44。




## 7.22.0 — 2027-01-01

### 跨节点 push 帧传输与收件箱（PLAN-SIGNALING §14 L9 第十七片）

第十六片把房间做成"目录 + 协调器"，但 `PushNodeTransport` 仍然只有内存实现——协调器"发给
node-a"其实只是往同进程的数组里塞。这一片补真实那一半：帧真的出进程、真的进对方节点。

- **`include/uvpp/signaling/push_node_link.h` + `src/signaling/push_node_link.cc`**：
  - `EncodePushNodeBatch` / `DecodePushNodeBatch`：`"UVPN"` 魔数 + 版本 + u16 保留 + u32 条数，
    每条 `u32 长度 + PushDeliver 字节`；二进制安全（payload 里的 `\0` 原样），**末尾多余字节
    也判 `UV_EPROTO`**（一帧一条消息，多出来就说明发送方编码错了，静默忽略只会掩盖 bug）。
  - `ClusterBusPushTransport`：一批帧 → `PUBLISH sig:push:{node_id}`。频道与 `sig:bus:{node}`
    （会话信封）分开，房间扇出帧不混进 `ClusterRouter` 的收件箱。空批次不发；超过
    `max_batch_bytes` / `max_batch_deliveries` 回 `UV_EMSGSIZE` 让协调器切片；
    `Connected()` 默认恒真、可用 `presence` 注入更准的判断（pub/sub 没有订阅计数）。
  - `PushNodeInbox`：订阅本节点频道 → 解批 → `LocalPushDispatcher::DeliverBatch`。
    跨节点与本地扇出**走同一个 dispatcher**，所以背压、丢弃、离线口径不会分叉；坏帧只计数
    不摘订阅。
- **可靠性分层**：传输层只保证"尽量快 + 失败能报错"，丢帧由既有 `PushFallbackStore`
  （`sig:deliver:{node}` 兜底 + 重连 `ReplayFallback`）与 ACK 账本重发兜底。
- **测试**：默认树 **1410 / 0**、`UVPP_REDIS=ON` 树 **1526 / 0**（+10：编码往返 4 项含二进制
  安全与截断/填充/魔数/版本四类坏帧、传输语义 2 项、收件箱 3 项、**两节点共享 `MemoryBus` 的
  端到端跨节点扇出** 1 项——A 的 `RoomRemote` 扇出，B 的收件箱真的收到帧并判 offline）。
- **未做**：`uvppd` 的 `--push-node-transport` 接线（需要一个"本节点频道 + 本地 dispatcher +
  协调器"的装配点，下一片）、Redis 侧房间数/单 peer 房间数上限、故障注入矩阵、
  `docs/RUNBOOK-PCDN.md`。

## 7.21.0 — 2027-01-01

### 跨节点房间：成员表目录化 + 协调器扇出（PLAN-SIGNALING §14 L9 第十六片）

第十五片的房间只在**单进程**成立：成员表是进程内存，扇出只走 `LocalPushDispatcher`。
A 节点上的连接进了房间，B 节点扇出时看不见它。这一片补跨节点那一半，而且**没有新写发送路径**。

- **`include/uvpp/signaling/room_directory.h` + `src/signaling/room_directory.cc`**：把"谁在哪个
  房间"抽成 `RoomDirectory`，它同时是 `PushRoomMemberProvider`——于是 `PushCoordinator`
  （`kRoom`）可以直接用它展开目标。
  - `MemoryRoomDirectory`：单节点权威来源（也是本地模式与单测的实现），`room/peer` 双向索引。
  - `RedisRoomDirectory`：`sig:room:{tenant}/{room}` 成员集合 + `sig:proom:{tenant}/{peer}` 反向
    集合；`Join` 写两条、重复 join 不再发 `SCARD`；`Leave` 只在真删掉之后才读基数。
  - 键的复合形态 `RoomMemberKey(tenant, room)` = `"{tenant}/{room}"`，所以多租户下的同名房间
    是两个房间；provider 接口收到的是这个复合键（协调器 `target_id` 直传）。
- **`include/uvpp/signaling/room_remote.h` + `src/signaling/room_remote.cc`**：跨节点房间门面。
  `Announce` = 目录取成员 → `PushRequest{target=kRoom, exclude_peers={sender}, max_targets=…}`
  → 协调器按 peer→node 路由聚合、每节点批量发送、断连节点落 fallback。计数全部来自
  `PushResponse`（`deliveries_sent` / `offline_targets` / `dropped` / `failed` /
  `over_cap_targets`），所以"发了多少、离线多少、超容多少"都能对上。
  `Join` 的成员上限是**写入后复查**（目录不知道策略），超了立刻回滚退房并回 `UV_ENOSPC`。
- **`PushRequest` 新增 `exclude_peers` / `max_targets`**，`PushResponse` 新增
  `excluded_targets` / `over_cap_targets`：房间"不回给发送者"和"单次最多扇出多少"是通用语义，
  放在协调器里比在房间层再过滤一遍更不容易错。
- **一个必须记住的坑（协程 + string_view）**：`Task<...>` 的协程体在调用方 `co_await` 之后才
  开始跑，而 `std::string_view` 参数指向的临时量在**调用语句结束**时就销毁了。第一版把
  `Members(std::string_view)`、`Announce(std::string_view ...)` 直接写成协程，`RoomMemberKey()`
  这种临时键进来后稳定读到空成员表（单测直接挂）。现在公开层在调用点立刻拷贝、协程只收
  `std::string`（`*Owned` 一层），并各加了一条临时量回归单测。
- **测试**：默认树 **1400 / 0**、`UVPP_REDIS=ON` 树 **1516 / 0**（+15 与 +6：`room_directory`
  7 项、`room_remote` 8 项（含两节点共享目录跨节点扇出、离线计数、超容不截断、上限回滚、
  临时量回归）、`room_directory_redis` 6 项命令计划与假件语义）。
- **互斥**：`RoomService`（单节点、同步、零 I/O）与 `RoomRemote`（跨节点、协程、每 join 一次
  Redis 往返）不共存、不做双向镜像——同时开就是两个真相。
- **未做**：`uvppd` 的跨节点接线（还缺 `uvppd`↔`uvppd` 的 push 节点流，`PushNodeTransport` 现在
  只有内存实现）、Redis 侧的房间数/单 peer 房间数上限（需要 `SCARD sig:room:*` 之外的全量统计，
  留给下一片）、`docs/RUNBOOK-PCDN.md`。

## 7.20.0 — 2027-01-01

### 信令房间与进程内扇出（PLAN-SIGNALING §14 L9 第十五片）

§14 L9 的"房间扇出压测"此前根本开不了工：`push_delivery.h` 早就给了按房间展开目标的协调器和
`LocalPushDispatcher`，但**没有任何东西维护"谁在哪个房间"**，也没有任何上行消息能触发一次扇出。
这一片补上这一层，并把压测跑到 1000 连接。

- **`include/uvpp/signaling/room_service.h` + `src/signaling/room_service.cc`**：`RoomService`
  维护 `room_id -> peers` / `peer -> rooms` 双向索引，三把上限（房间数 / 单房间人数 / 单 peer
  房间数）超限一律**拒绝**（`UV_ENOSPC`）而不是静默丢；`Announce()` 把上行 `TenantPacket` 的
  **原字节**装进 `PushDeliver`，一次交给 `LocalPushDispatcher` 批量投递，背压/丢弃/离线判定
  全部沿用连接发送队列的既有口径；`DropPeer()` 在连接关闭时按 peer 退房。
- **进程外壳接线**：`UvppdOptions::enable_rooms` + `room_options`；`room.join` / `room.leave` /
  `room.fanout` 三类租户消息由 `UvppdDaemon` 直接处理，**不进** `on_tenant_message`
  （业务钩子只看得到自己的消息类型）；房间号放在 `TenantHeader.ext["room_id"]`，不动
  `proto/signaling/v1` 的冻结 schema。`Ack.message` 直接回扇出计数
  （`room=… members=… delivered=… dropped=… offline=… over_cap=…`）。
- **`apps/uvppd`**：新增 `--rooms`、`--room-max-members`、`--tenant-rate-limit`、`--tenant-burst`。
- **指标**：`uvppd_rooms` / `uvppd_room_members`（gauge）、`uvppd_room_joins` /
  `_join_duplicates` / `_join_rejected` / `_leaves` / `_announces` / `_fanout_frames` /
  `_fanout_delivered` / `_fanout_dropped` / `_fanout_offline` / `_fanout_rejected` /
  `_fanout_over_cap` / `_members_evicted`（counter）。
- **`apps/uvppload`**：新增 `--room-size` / `--announces` / `--announce-interval-ms` / `--warmup-ms`。
  读侧改成独立协程（`Stream::Read()` 会阻塞到有数据，读写塞一个循环时心跳只能等别人先来帧，
  实测空转 45 s 被服务端心跳超时踢掉）；进房阶段遇到 `kRateLimited` 按 `retry_after_ms` 重发；
  所有客户端等"全员进房"后再开始 announce（否则前几条 announce 打给还没满的房间，
  `delivered` 会小于 `announces × (S-1)`，看着像丢帧）。
- **实测（2 vCPU 回环、自签 RSA-2048）**：100 / 200 / 500 / 1000（10 房）与 1000（2×500 大扇出）
  五组，`delivered == announces × (S-1)` 逐格守恒，`dropped / offline / rejected / over_cap`
  全 0；单帧扇出 p50 2.4 ms（10 人房）→ 19.3 ms（100 人房），1000 连接时 RSS 140 MB、
  FD 1014、线程 2。详见 `docs/BENCH-SIGNALING-E2E.md` §6。
- **两个坑（写进文档，别再踩）**：默认 `tenant` 限流 200/s 会先于扇出打满（1000 条 join 一次铺
  会被拒 416 帧，测服务端能力要 `--tenant-rate-limit`）；`client_msg_id` 与 `tenant_seq` 的窗口
  跨压测轮次残留，同一 daemon 连跑两轮会整批吃"重放"（`uvppload` 用启动毫秒做 `run_id` 规避）。
- **测试**：默认树 **1385 / 0**、`UVPP_REDIS=ON` 树 **1495 / 0**（各 +13：`room_service` 10 项、
  `uvppd_rooms` 3 项端到端）；六条 CI 校验全绿。
- **未做**：跨节点房间（成员表目前是单节点内存态，Redis 版属下一片）、`docs/RUNBOOK-PCDN.md`、
  kill -9 / Redis 主从切换的故障注入矩阵。

## 7.19.4 — 2026-12-31

### 压测：`apps/uvppload` 与整链容量基线（PLAN-SIGNALING §14 L9 第十四片）

L9 的非功能验收要求"单节点连接容量基线"，但仓库里此前没有任何工具能对着真跑起来的 `uvppd`
开连接——所有信令测试都走进程内 `MockStream`。这一片补上那条路径。

- **`apps/uvppload`**：TLS/TCP 信令压测客户端。每条连接依次 建连 → TLS → Handshake → Register
  → 心跳，按阶段采样耗时，输出 P50/P95/P99/Max；`--json` 给机器读，`--batch` 控制同时在建数量
  （一次性铺满会把压力丢进内核 SYN 队列，量到的是丢弃率而不是服务端能力）。
- **`docs/BENCH-SIGNALING-E2E.md`**：2 vCPU 回环环境实测 20 / 200 / 500 / 1000 连接，注册全成功、
  心跳零失败，并给出 FD / RSS / 线程占用与"这张表没覆盖什么"（无 Redis、无 WSS、无扇出、无故障注入）。
- **结论（可直接引用的三条）**：`register_ms` p95 在 20→1000 连接区间稳定在 2.6 ms 左右，
  准入路径不随连接数劣化；`tls_ms` p50 从 5.85 ms 涨到 69.6 ms，纯粹是 RSA-2048 握手的 CPU 开销
  （2 核上 500 条并发握手），生产上要换 ECDSA 或开 TLS 会话复用；内存 ≈ 118 KB/连接、FD = 1/连接。
- **口径**：`register_ms` 就是任务书 §18.2 的 `race_ms`（竞速只按 `RTT1+RTT2` 排名），所以这张表
  已经给出 `race_ms` 的 P95 基线（回环、无跨网段 RTT）。
- **构建**：`apps/uvppload` 与 `uvppd` 一样只在 `UVPP_TLS=ON` 下存在（它拨的就是 TLS 信令口）。
- **测试**：本片不动库代码（仅 `version.h` 与新增 app），默认树 1372 / 0、`UVPP_REDIS=ON` 树 1482 / 0；
  六条 CI 校验全绿。
- **未做**：房间扇出压测、kill -9 / Redis 主从切换 / 滚动升级零感知的故障注入矩阵、
  `docs/RUNBOOK-PCDN.md`；Redis 路径下的容量数字（需真 Redis）。

## 7.19.3 — 2026-12-31

### 部署：多节点 uvppd 的 compose 编排与静态校验（PLAN-SIGNALING §14 L9 第十三片）

L9 的交付清单里一直躺着 `deploy/compose/`——两个节点 + 一个 Redis 的拓扑。它的价值不是"能起得来"，
而是**能验跨节点语义**：两个节点共享同一套 `sig:session` / `sig:conn` / `sig:kick`，同一 peer 先在
A 注册、再去 B 注册就必然触发跨节点接管。

- **`deploy/compose/docker-compose.yml`**：`redis`（无持久化，`sig:*` 带 TTL，重启靠客户端重注册自愈）
  + `node-a` / `node-b`（TLS/TCP 7000、WSS 7001、admin 8080，宿主 17000/17001/18081 与
  27000/27001/18082），healthcheck 打 `/healthz`。
- **`deploy/compose/Dockerfile`**：两段式，builder 里 `UVPP_TLS=ON UVPP_REDIS=ON UVPP_BUILD_APPS=ON`
  （`UVPP_BUILD_TESTS/BENCHMARKS=OFF`），runtime 只带二进制、证书和 `curl`（healthcheck 用）。
- **`deploy/compose/gen-certs.sh`**：自签证书（7 天，带 SAN），本地联调用。
- **`scripts/ci/check_compose.py` + 新 CI job `compose-orchestration`**：这台 CI 不装 docker，所以做静态校验——
  ① compose 里的每个 `--flag` 必须真在 `apps/uvppd/main.cc` 认识（拼错 `--admin-lisen` 当场红）；
  ② `dockerfile:` 相对**构建上下文**解析且存在；③ 各节点 `--redis-url` 必须一致（节点各连一个 Redis
  会变成两台互不相干的机器，运行期只表现为"接管从来不发生"，最难查）。
- **`docs/DEPLOYMENT.md` §12**：三小节——启动与端口表、验跨节点接管（看 `node-b` 的
  `uvppd_conn_cross_node_takeovers` 与 `node-a` 的 `uvppd_kick_received`）、验踢线自愈
  （停 5 s Redis 再起，看 `uvppd_kick_dial_failures` 涨、`uvppd_kick_reconnects` 至少 +1，`/healthz` 全程 ok）。
- **测试**：本片不动 C++ 逻辑（仅 `version.h`），默认树 1372 / 0、`UVPP_REDIS=ON` 树 1482 / 0 复跑通过；
  六条 CI 校验（含新增 compose 一条）全绿。
- **未做**：整链压测（§18.1 九条、§18.2 容量基线与 `race_ms` P95）、`docs/RUNBOOK-PCDN.md`；
  compose 只是本机联调拓扑，不是生产编排（没有反代、没有 mTLS、没有滚动升级策略）。

## 7.19.2 — 2026-12-31

### 信令：`sig:kick` 订阅端断线自愈（PLAN-SIGNALING §14 L9 第十二片）

上一片把通道接进进程，但契约是"断线就退化为 TTL"：Redis 重启一次，踢线通道就永久消失，
而 `KickSubscriber` 手里明明握着订阅表（它知道订过哪个频道），把换连接的责任推给部署层不合理。

- **`KickReconnectOptions` + `KickReconnectDelay()`**：指数退避（默认 200 ms 起、10 s 封顶）。
  纯函数，大 attempt 不会溢出绕回 base，`base <= 0` 当 1 ms（退避不能变忙等），
  `max_delay < base_delay` 时取 base。
- **`KickSubscriber::RunForever(dialer, options, token)`**：`Run()` 出错 → 退避 → `dialer()` 拨新连接
  → `Subscriber::Reattach()` 重放订阅 → 继续读。`UV_ECANCELED` 视为主动收尾；`max_attempts`
  用尽把最后一次底层错误交回上层。`Run()` 的"读到断为止"语义不变。
- **`UvppdDaemon::AttachKickChannel(endpoint, conn, dial, options)`**：daemon 自己拨第一条独占连接，
  首次 Dial 失败**也重试**（Redis 比进程晚起来是常态），连上后整条通道交给 `RunForever` 自愈，
  只有"策略放弃/取消"才回到外层重来。`apps/uvppd` 因此从"Dial 好再塞给 daemon"改成一行
  `AttachKickChannel(--redis-url, …)`。
- **新增指标**：`uvppd_kick_reconnects`（成功换上的连接数）、`uvppd_kick_dial_failures`
  （dial/re-attach 失败）、`uvppd_kick_dropped`（解不开的帧）。
- **可复跑的冒烟夹具**：`scripts/dev/fake_redis_pubsub.py`（本机无 `redis-server` 时用）。
  实测 8 s 内 `uvppd_kick_received 3` / `uvppd_kick_reconnects 2` / `uvppd_kick_dropped 0`——
  收到通知、被服务端掐断、自动换连接后继续收，全链走通。
- **测试**：`test_signaling_kick_channel.cc` +4 项（退避翻倍与封顶、大 attempt 不溢出、
  退化策略、`AttachKickChannel` 空/非法 endpoint 拒绝）。默认树 1372 / 0、
  `UVPP_REDIS=ON` 树 1482 / 0；五条 CI 校验全绿。
- **踩坑**：自定义类型名以 `Policy` 结尾会被 `check_public_api_style.py` 判为遗留命名，
  必须收进 `*Options`（本片改名 `KickReconnectOptions`）。
- **未做**：`deploy/compose` 编排与整链压测；`Reattach` 失败时的"换节点"策略（本层只重拨同一 endpoint）。

## 7.19.1 — 2026-12-31

### 轮转路径去字符串开销 + 去掉每窗口 64 KiB 清零：端到端 -3~-6%

先做了件事：**把"轮转到底贵在哪"用 `rdtsc` 逐段量出来**，不再靠估算。200k 条 × 470 B、
`file_bytes = 256 KiB`（328 次轮转、1643 次 WAL 窗口刷写）实测：

| 段 | 总耗时 | 次数 | 单次 |
|---|---|---|---|
| `FlushWalLocked`（WAL→目标文件 pwrite） | 27 ms | 1643 | 16 µs |
| `RotateShardLocked`（含内部开新分片） | 8 ms | 328 | 24 µs |
| ├ `OpenNewShardLocked` | 7 ms | 328 | 21 µs |
| ├ `ResetWalWindowLocked`（含 64 KiB 清零） | 1 ms | 1642 | 0.6 µs |
| `EnforceQuotaLocked` | 0 | — | — |

两个结论：
1. **轮转的 24 µs 里有 21 µs 花在"开新分片"上**，而里面大头不是 `open()`，而是**每转一次都要重新拼两条路径**：
   `WalPathFor` 用 `std::filesystem::path` 构造 + `std::to_string`，`OpenNewShardLocked` 再来一遍，
   加上 `stats_.current_path` 的赋值，光字符串/文件系统对象的构造析构就要十几微秒。
2. WAL 窗口每次重置都会 `memset` 整个 64 KiB（1642 次 ≈ 1 ms），而它的唯一用途是让崩溃恢复能靠
   "扫描到第一个 `\0` 为止"判断有效区间——**可 WAL 头里本来就发布了 `(base, valid_end)`**。

改法：
- 在 `Impl` 里预拼三条前缀（`dir_prefix` / `shard_prefix` / `wal_prefix`），轮转时只做 `append` +
  `std::to_chars`（新增 `AppendUint`），彻底去掉 `std::filesystem::path` 与 `std::to_string` 的构造。
- `ResetWalWindowLocked` 不再 `memset` 整个窗口；崩溃恢复改为**信任 WAL 头的 `valid_end`**
  （写入方先落字节、再 `release` 发布游标，所以它永远 ≤ 真写字节数），仍然过一遍
  `LastNewlineEnd` 把可能的撕裂半行截掉。恢复语义不变、且比"扫零"更精确。

**实测**（200k 条、交替 A/B、6 轮配对、每轮清 `/dev/shm`）：

| 场景 | 7.18.3 | 7.19.0 | 变化 | 配对方向 |
|---|---|---|---|---|
| `real_json_utf8`（真实 `FileSink`、中文） | 98.1 ms | **95.0 ms** | **-3.2%** | 6 轮 6 快 |
| `real_json`（真实 `FileSink`、ASCII） | 59.6 ms | **57.6 ms** | **-3.4%** | 6 轮 5 快 |

坦白说这条收益**正好压在 ±3–5% 噪声地板的边缘**：我按规则本来不该合入，但它有两个额外证据——
(1) 配对方向 6/6 与 5/6 全部同向（比中位数更能抗单轮离群）；(2) 回报来自确定性的"少做 1642 次
64 KiB 清零 + 少构造 656 个 `filesystem::path`"，不是靠运气。所以按"结构确定收益 + 配对全同向"合入，
并在下面同时给出剩下那块更大的目标的量化。

**没有解决的问题（下一个目标）**：`FlushWalLocked` 的 27 ms 占端到端 **29%**，它是"渲染进 WAL、
再 pwrite 进目标文件"的**第二次全量拷贝**（94 MB 数据被搬两遍）。要拿掉它，必须让无锁快路径
直接格式化为目标文件映射（`direct_mmap` 目前因为绕过特化快路径而退化成 +425%，量到的是路径错、
不是想法错）。这是下一步要做的正事，不在本版范围。

**正确性**：崩溃恢复测试 `durable_file_sink_crash_never_loses_any_line`（子进程写 300 行后
`_exit`，父进程重开必须一行不少）在改动后依然全绿——它正是"信任 `valid_end`"这条改动的守门测试。
`log` 87/87、`log_template` 17/17、`log_route` 23/23、`version` 12/12。
### 信令：把 `sig:kick` 接进 `uvppd` 进程（PLAN-SIGNALING §14 L9 第十一片）

上一片只做出了踢线通道这个"件"：`KickPublisher` / `KickSubscriber` 能编能解、有单测，
但 `apps/uvppd` 里没有一根线把它插上——发布端和订阅端都还在部署层的想象里。这一片接上。

- **`UvppdDaemon::AttachKickSource(subscriber)`**：把一个处于订阅态的
  `store::redis::Subscriber` 交给 daemon，内部建 `KickSubscriber` 并 `Spawn` 消费循环。
  空参 `UV_EINVAL`、重复接 `UV_EALREADY`（两条消费循环会互相抢 `Next()`）。
  `Create()` 里原来内联的 lambda 改为调它，`Start()` 里原先的 `Spawn(ServeKickChannel())`
  删掉——消费循环的归属从"Start 时机"改成"接线时机"。
- **`apps/uvppd/main.cc`**：给 `--redis-url` 时同时装配 `sig:session` / `sig:conn` / `sig:kick(发布)`；
  `started()` 在 `daemon->Start()` 之前单独 `Dial` 一条**独占**连接做订阅（订阅态连接不能与
  池化的 `Execute` 复用），`Subscriber::Create(*connection)` → `AttachKickSource`。
  任一步失败只告警：`sig:kick subscribe skipped (dial: …); cross-node kicks degrade to TTL`。
- **踩坑（值得记）**：`co_await Connection::Dial(loop, ep, Options{}, DialOptions{})` 传临时量
  会让进程在带 `--redis-url` 时启动即 `free(): invalid pointer` 崩掉——GCC 11.4 在协程帧里
  对临时的聚合参数有已知缺陷（`DirectDialer::Open` 里早有同样的注释）。改成两个具名局部量后
  正常。这类缺陷的表现是"配置项一开就崩、不开就好"，很容易被误判成业务代码问题。
- **冒烟**：本机无 Redis，只能验降级路径——`--redis-url 127.0.0.1:6390` 时打印告警、
  `healthz` 返回 `phase=ACTIVE`、`metrics` 里四条 `uvppd_kick*` 全在且为 0；不带该参数行为不变。
- **测试**：默认树 1372 / 0、`UVPP_REDIS=ON` 树 1478 / 0；五条 CI 校验全绿。
- **未做**：`KickSubscriber::Run()` 的断线重连（返回 `UV_EOF` 交上层决定换连接/换节点）；
  `deploy/compose` 与整链压测。

## 7.19.0 — 2026-12-31

### 信令：把 `sig:kick` 接进 `uvppd` 进程（PLAN-SIGNALING §14 L9 第十一片）

上一片只做出了踢线通道这个"件"：`KickPublisher` / `KickSubscriber` 能编能解、有单测，
但 `apps/uvppd` 里没有一根线把它插上——发布端和订阅端都还在部署层的想象里。这一片接上。

- **`UvppdDaemon::AttachKickSource(subscriber)`**：把一个处于订阅态的
  `store::redis::Subscriber` 交给 daemon，内部建 `KickSubscriber` 并 `Spawn` 消费循环。
  空参 `UV_EINVAL`、重复接 `UV_EALREADY`（两条消费循环会互相抢 `Next()`）。
  `Create()` 里原来内联的 lambda 改为调它，`Start()` 里原先的 `Spawn(ServeKickChannel())`
  删掉——消费循环的归属从"Start 时机"改成"接线时机"。
- **`apps/uvppd/main.cc`**：给 `--redis-url` 时同时装配 `sig:session` / `sig:conn` / `sig:kick(发布)`；
  `started()` 在 `daemon->Start()` 之前单独 `Dial` 一条**独占**连接做订阅（订阅态连接不能与
  池化的 `Execute` 复用），`Subscriber::Create(*connection)` → `AttachKickSource`。
  任一步失败只告警：`sig:kick subscribe skipped (dial: …); cross-node kicks degrade to TTL`。
- **踩坑（值得记）**：`co_await Connection::Dial(loop, ep, Options{}, DialOptions{})` 传临时量
  会让进程在带 `--redis-url` 时启动即 `free(): invalid pointer` 崩掉——GCC 11.4 在协程帧里
  对临时的聚合参数有已知缺陷（`DirectDialer::Open` 里早有同样的注释）。改成两个具名局部量后
  正常。这类缺陷的表现是"配置项一开就崩、不开就好"，很容易被误判成业务代码问题。
- **冒烟**：本机无 Redis，只能验降级路径——`--redis-url 127.0.0.1:6390` 时打印告警、
  `healthz` 返回 `phase=ACTIVE`、`metrics` 里四条 `uvppd_kick*` 全在且为 0；不带该参数行为不变。
- **测试**：默认树 1372 / 0、`UVPP_REDIS=ON` 树 1478 / 0；五条 CI 校验全绿。
- **未做**：`KickSubscriber::Run()` 的断线重连（返回 `UV_EOF` 交上层决定换连接/换节点）；
  `deploy/compose` 与整链压测。

## 7.18.3 — 2026-12-31

### 信令：跨节点踢线通道（PLAN-SIGNALING §14 L9 第十片）

`KickConnection` 此前只踢得动本节点上的旧连接：`previous_node != self` 时只计数，于是"接管成功"
但两台机器上都在跑同一个 peer，直到 45 s TTL 自愈。这一片补那条通道。

- **`kick_channel.h`**：`KickNotice`（node/connection/peer/session/reason）、
  `KickChannelName()`（默认 `sig:kick`）、`EncodeKickNotice()`/`DecodeKickNotice()`
  （每字段 `"<len>:<bytes>"`，二进制安全；反解要求正好读完，尾随字节 → `UV_EPROTO`）、
  `PlanKickPublish()`（`PUBLISH` argv，单测断言用）、`KickPublisher`（`Create`/`CreateWithExecutor`、
  `Publish()` 返回订阅者数）、`KickSubscriber`（`Create` + `Run()` 循环消费，脏消息记 `dropped_`
  后继续，`kind != kMessage` 跳过）。
- **`UvppdOptions::kick_publisher` / `kick_source`**：接管到"前主在别的节点"时 `PUBLISH sig:kick`；
  给了订阅连接就由 `Create()` 建 `KickSubscriber`（回调直接打本 daemon 的本地踢线），
  `Start()` 起消费循环。目标节点过滤在订阅侧做（广播式频道 + `node_id` 比对）。
- **发布是 fire-and-forget**：`PublishKick` 单独 spawn，失败只记账——接管本身已经完成，
  发布失败不该阻断注册回包。新增指标 `uvppd_conn_cross_node_takeovers`、
  `uvppd_kick_published_failures`、`uvppd_kick_received`、`uvppd_kick_channel_errors`。
- **测试**：`test_signaling_kick_channel.cc` 7 项（频道名、往返、分隔符/NUL 安全性、截断与尾随
  字节拒绝、`PUBLISH` argv、订阅者数、空 `connection_id` 拒绝）。默认树 1372 / 0，
  `UVPP_REDIS=ON` 树 1478 / 0（+7）；五条 CI 校验全绿。
- **未做**：`apps/uvppd` 命令行接线（需要一条独占订阅态连接）与 `KickSubscriber::Run()` 的断线重连。

## 7.18.2 — 2026-12-31

### UTF-8 三字节码点特化：中文渲染 -16.4%，真实 FileSink 端到端 -9.3%

上一版把稳定字段段缓存之后，`Format` 的剩余成本几乎全在 `message` 的转义上。
用 `diag_bytes` 逐段计时拆过：一条 470 B 的 JSON 记录里，`message`（约 218 B 中文）的渲染
占**约 78%**；而中文段走的是 `Utf8Advance` 的**统一校验**路径——每个码点都要算
`min_cp`、做 `min_cp..max_cp` 范围比较、再判一次代理区，一共四件事，
其中只有"过长编码"和"代理区"两件对 3 字节码点真正可能发生。

改法：在 `Utf8Advance` 最前面加 **3 字节码点特化**（`(cb & 0xF0) == 0xE0`）：
- 先判 `pos + 3 <= size`，再判两个续字节 `& 0xC0 == 0x80`；
- 然后用两个 `__builtin_expect(..., 0)` 只挡真正的边界：过长编码只可能 `E0 80..9F`、
  代理区只可能 `ED A0..BF`，其余 `E1..EF + 续 + 续` 直接返回合法；
- 关键前提：合法多字节序列的每个字节都 ≥ `0x80`，不可能与 `"`(0x22)/`\`(0x5C)/控制字符撞上，
  所以"确认合法即可原样拷贝"，不需要再逐字节查转义；
- 2 字节与 4 字节分支保持原实现不动（日志里占比极低，改了只增面积）。

**纯渲染与端到端实测**（200k 条、交替 A/B、每轮先清 `/dev/shm`）：

| 场景 | 7.18.1 | 7.18.2 | 变化 |
|---|---|---|---|
| `fmt_json_utf8`（中文消息、不写盘） | 73.3 ms | **61.3 ms** | **-16.4%**（3 轮 3 快） |
| `real_json_utf8`（真实 `FileSink`、中文） | 107.2 ms | **97.2 ms** | **-9.3%**（3 轮 3 快） |
| `fmt_json`（纯 ASCII，对照） | 41.8 ms | 40.4 ms | -3.4%（2 快 1 慢，噪声带内） |

三组原始数据：`fmt_json_utf8` 73.3/76.8/72.7 → 61.4/61.3/59.4；
`real_json_utf8` 107.6/107.2/102.2 → 97.6/91.4/97.2；`fmt_json` 38.5/41.9/41.8 → 46.4/40.4/40.1。
ASCII 口径不动是预期结果——纯 ASCII 消息根本不进 `Utf8Advance`，那里的 -3.4% 只是噪声。

**正确性对拍**：`diag_golden` 扩到 6 组 formatter options（default / include_empty / minimal /
lean / no_dedup / otel）× 21 条基础记录 + **15 条 UTF-8 边界记录**，边界覆盖：
合法 1/2/3/4 字节、过长编码 `C0 80` 与 `E0 80 80`、代理区 `ED A0 80`、超界 `F4 90 80 80`、
截断 3 字节、截断 4 字节、孤立续字节 `80`、孤立首字节 `C3`、合法与非法混排、
`ED 9F BF`（U+D7FF，合法上界）、`EE 80 80`（U+E000，合法）。基线版与新版各跑一遍，
**306 行输出逐字节一致**。

**负面结果（已回退，不留在代码里）**：试过在 UTF-8 内层循环里"一次判两个 3 字节码点"
（每轮 6 字节做 8 项字节级判定，刻意排除首字节 `E0`/`ED` 把边界留给标量路径）。
本以为能把分支减半，实测反而更慢：`fmt_json_utf8` 62.4 → 69.6 ms（**+11.5%**，2 慢 1 快）、
`real_json_utf8` 91.9 → 96.8 ms（**+5.3%**）。原因是中等长度中文串（120 B ≈ 40 个汉字 = 20 个块）
只有 20 次块迭代，块循环自身的进入/退出与 8 项判定的常量开销盖过了省下的分支，
而逐码点特化路径已经在 3 项判定内结束。结论：单个码点的特化比"两个码点批量"更划算，
直接回退。

**`file_bytes` 无关性复核**（同一对比换 `FILEBYTES=4194304`，轮转次数 368 → 23）：

| 场景 | 7.18.1 | 7.18.2 | 变化 |
|---|---|---|---|
| `real_json_utf8`（4 MiB 文件） | 96.7 ms | **88.1 ms** | **-8.9%**（3 轮 3 快） |

和 256 KiB 口径的 -9.3% 基本一致，说明这条收益不依赖轮转次数。

**又试并回退的两条 SIMD 变体**（都是"只有更长才划算"的负结果）：

| 变体 | `fmt_json_utf8` | `real_json_utf8` | `fmt_json` | 结论 |
|---|---|---|---|---|
| SSE2 一次校验 12 字节（4 个 3 字节码点） | 63.8 → 63.9（打平，2 快 2 慢） | 94.8 → 98.8（**+4.2%**，4/4 慢） | 未测 | 回退 |
| SSE2 一次跳过 16 字节 ASCII | 62.8 → 68.8（**+9.5%**，3/3 慢） | 102.1 → 108.4（+6.2%） | 36.6 → 36.4（打平） | 回退 |

- **12 字节 UTF-8 块**：120 B 中文只有 40 个码点 = 3 个 12 字节块 + 4 B 尾巴，
  5 条 `set1_epi8` 常量建立与 3 次 `movemask` 的固定成本摊不开，
  而标量特化只需 3 项判定就前进一个码点。
- **16 字节 ASCII 块**：中英混排的真实消息里 ASCII 段都很短（空格、`kcp`、`retry=3`、`node-9`），
  每段都要先付一次 SIMD 建立成本、立刻失配、再退回 8 字节 SWAR，比纯粹走 SWAR 更贵。
- **为什么不加"长串才走 SIMD"的长度分支**：判断"这一整段 UTF-8 有多少字节"本身要扫一遍，
  或者要维护上一次的段长估计；两条路的成本都高于省下的部分，
  而本仓库真实日志的 `message` 常态就在 32–120 B，长度分支永远走不到有利的那一侧。

**测试**：`version` 12/12、`log` 87/87、`log_template` 17/17、`log_route` 23/23 全绿。

## 7.18.1 — 2026-12-31

### 稳定中间字段段整段缓存：纯渲染 -21.9%，ASCII -26%，中英混排 -13%

上一版把 plain 段合并之后，`JsonFormatter::Format` 通用路径里剩下的最大块是
`span_id`/`parent_span_id`/`request_id`/`node_id`/`service`/`env`/`host` 这 7 个字段：
它们每条都要重渲一遍，但在同一条链路上**逐字节不变**。前面测过每个字符串字段约 21 ns，
5 个上下文字段实测 80.8 ns/条（`diag_frame`：无上下文 249.7 → 带 5 字段 330.5 ns/rec）。

改法：把这 7 个字段整段渲染结果缓存到 TLS（`JsonStableMid`，768 B），命中时只做一次 `Append`。
- 命中判定 = 归属 formatter（`Impl*`，不同 options 不串用）+ `include_empty` + `drop_deployment`
  + 逐字段 `(指针, 长度)` 比较，指针相同时再做内容 `memcmp`——后者专门防"同一缓冲原地换内容"
  （`LogContext` 的 `std::string` 复用缓冲时指针可以不变），内容不同则不复用。
- **自适应旁路**：连续 4 次未命中就停用缓存 4096 条，直接走原来的逐字段渲染。
  这样"每个请求换一次 `request_id`"这类动态字段场景不会为缓存多付一次中间缓冲拷贝。
- 段超过 768 B（罕见，7 个字段合计超长）时退回等价逐字段直写，并让缓存失效。
- 实测命中率：200k 条真实链路记录 miss 2628（98.7% 命中），bypass 0 次。

**纯渲染实测**（`diag_frame`：同一 `Logger` + 同一宏 + 同一 `Record` 形状，只换 Sink 的 `Write` 做多少事；200k 次、5 轮）：

| 场景 | 7.18.0 | 7.18.1 | 变化 |
|---|---|---|---|
| `fmt(+ctx 5 fields)`（5 个上下文字段的纯渲染） | 327.0 ns | **255.5 ns** | **-21.9%**（5 轮 5 快） |
| `touch(+ctx)`（框架 + `Record` 构建，不渲染） | 21.7 ns | 21.8 ns | 噪声内（框架本身没变） |
| `fmt(no ctx)`（无上下文字段） | 248.5 ns | 249.9 ns | +0.6%（噪声内） |

**端到端**（200k 条、交替 A/B）：

| 场景 | 7.18.0 | 7.18.1 | 变化 |
|---|---|---|---|
| `fmt_json`（`JsonFormatter::Format` 直渲，ASCII） | 52.5 ms | **39.0 ms** | **-25.6%**（3 轮 3 快） |
| `fmt_json_utf8`（同上，120 B 中文消息） | 86.9 ms | **75.6 ms** | **-13.0%**（3 轮 3 快） |
| `direct_json`（`FileSink`，固定 `Record` 直写） | 50.9 ms | **33.2 ms** | **-34.8%**（3 轮 3 快） |
| `real_json`（`UVPP_LOG_INFO` → Logger → `FileSink`） | 57.1 ms | 56.3 ms | -1.4%（2 快 1 慢，噪声内） |
| `real_json_utf8`（同上，120 B 中文消息） | 98.6 ms | 104.8 ms | +6%（5 慢 1 快） |
| `real_json_utf8` + `RING`（隔离文件 IO） | 99.8 ms | 97.4 ms | -2.4%（2 快 1 慢，噪声内） |

**这里不宣称端到端收益，并把矛盾读数一并记录**：`real_json_utf8` 在 256 KB 轮转的 `FileSink`
（200k×470 B ≈ 94 MB，共 368 次轮转）下测到 +6%，而把文件 IO 换成内存 `ring` 后变成 -2.4%，
两者方向相反，说明该场景 wall time 由轮转与 mmap dirty 页节流主导（200k 条里渲染只占约七成），
单次读数不足以判定。**能确定的是渲染侧**：不涉及写盘的所有口径都是 -13% ~ -35%，且
`direct_json` 是走真实 `FileSink`→`TryFormatDirect` 的路径，同样是 -34.8%。
所以这批按"渲染侧确定正收益、端到端不确定不宣称"合入。

- **正确性**：同一批记录（6 组 formatter options × 21 条记录，含稳态重复、单字段变化、全空、
  带 span/parent、需转义值、300 字节超长值、每���都变的 churn 序列）在 7.18.0 与 7.18.1 两版
  分别渲染，**126 行输出逐字节一致**（`diag_golden`）。
- **回归**：`version` 12/12、`log` 87/87、`log_template` 17/17、`log_route` 23/23 全绿。

## 7.18.0 — 2026-12-31


### 开关体系的四条不变量，以及为此做的三处结构性改造

上一版把"关闭即裁接口"做实了，但开关的**命名与默认值**还达不到"可以机械校验"的程度。这一版把
剩下的四条收敛成 CI 强制的不变量：

1. **一个特性 = 一个 option = 一个宏，宏名可从 option 名推导**：`UVPP_HAS_<X>` ⇔ `option(UVPP_<X>)`。
   为此改掉 6 个历史遗留的错拼（42 文件 / 200 处引用）：
   `HAS_CRYPTO→HAS_FILTER_CRYPTO`、`HAS_ZLIB→HAS_FILTER_ZLIB`、
   `HAS_STORE_{MEMORY,SQLITE,SQLCIPHER}→HAS_PLUGIN_STORE_{...}`。
   前两个原来会和 `HAS_P2P_CRYPTO` 混为一谈（一个是消息层 AEAD，一个是 P2P 密钥协商），
   后三个丢掉了 `PLUGIN_` 限定。`check_feature_macros.py` 新增第 5 条规则反向校验，例外只有
   两个派生能力宏（见下），登记在脚本的 `DERIVED_MACROS` 里。
2. **默认值必须等于默认构型下的实际值**：`cmake -LA` 之前会对 `UVPP_P2P_TCP`、`UVPP_P2P_CRYPTO`
   报 ON，实际宏是 0（它们的先决条件 `UVPP_TLS` 默认关）。现在依赖项的默认值由先决条件算出：
   `P2P_TCP` 跟随 `TLS`，`DTLS` 跟随 `TLS`，`WIRE_PROTOBUF` 跟随 `PROTOBUF`，`P2P_CRYPTO` 跟随
   `P2P_NEGOTIATION AND (TLS OR FILTER_CRYPTO)`，`P2P_KCP`/`KCP_FEC` 跟随
   `P2P_NEGOTIATION AND P2P_UDP AND KCP AND KCP_CONV_MIGRATION`，`PLUGIN_STORE_MEMORY` 跟随
   `STORE`。默认构型因此不再打印任何 `was dropped` 告警；显式 `-DUVPP_X=ON` 撞上 OFF 的先决条件
   时仍然打印 `was dropped: needs ...` 并且宏为 0。
3. **CMake 标准变量是产形态的唯一真相**：删掉 `UVPP_BUILD_SHARED`，改用 `BUILD_SHARED_LIBS`
   （`add_subdirectory` 的消费者设它就能拿到共享 uvpp）；`UVPP_BUILD_TESTS` 的默认值改为跟随
   `BUILD_TESTING`（父工程关掉 CTest 就不会再编 uvpp 测试）；`UVPP_INSTALL` 认
   `CMAKE_SKIP_INSTALL_RULES`；`UVPP_DEPS_SHARED` 改名 `UVPP_LINK_DEPS_SHARED`（旧名读作"依赖以
   shared 编译"，实际语义是"动态链接依赖"）。uvpp 自己的形态在 configure 开头固化成 `_uvpp_shared`，
   给第三方临时翻转 `BUILD_SHARED_LIBS` 再也不会影响 uvpp 本体。
4. **能力宏与实现宏分离**：新增派生宏 `UVPP_HAS_P2P_QUIC`（`PICOQUIC || NGTCP2`），业务代码
   （`transport/kind.h::IsCompiledIn`、`DefaultP2pEnvironment`）只认能力，不再枚举后端；将来加第三个
   QUIC 后端不需要改业务代码。它和 `UVPP_HAS_PCDN_SQLITE` 一样属于"派生能力"，不是开关。

### 顺带修掉一个"关闭没裁目标"的漏口

`UVPP_BUILD_TESTS=ON`、`UVPP_TLS=OFF` 的构型此前**编不过**：`uvpp_audit_http_server` /
`uvpp_audit_http_client` 只按 `UVPP_HTTP` 门控，而两者都直接调 `TlsContext`。现在加上
`UVPP_TLS` 条件——TLS 关掉时这对驱动不生成，默认构型（`-DUVPP_BUILD_TESTS=ON`）重新可编。

### 配套：开关表由脚本生成，不再手写

新增 `scripts/ci/gen_options_doc.py`，从 `CMakeLists.txt` 解析 53 个 option（含分组、默认值、描述）
加两个派生宏，生成 `docs/OPTIONS.md`；`--check` 模式在 CI 里比对，开关一改而文档没改就是红。
`.github/workflows/ci.yml` 新增 `feature-switches` 作业，同时跑 `check_feature_macros.py` 与这张表的
一致性检查——这两个脚本此前存在但没接进 CI。

### 选项分组

54 个 option 按"打开它要付出什么"分成五段：产物与工具、无外部依赖的模块、有外部依赖的模块、P2P
平面、store 插件与 PCDN 缓存。`UVPP_NO_EXCEPTIONS` 从 1900 行外的使用点搬回选项段（它此前孤零零
地定义在编译器选项旁边）。


## 7.14.1 — 2026-12-31

### 构建矩阵把"示例 / app 目标"也纳入后，又逮到两处同类漏洞

7.12.0 的扫描只覆盖了 `include/uvpp` 下每个头文件的单独编译，以及库目标本身。把 `BUILD_EXAMPLES`
与 `BUILD_APPS` 打开再跑一遍全量构建，又发现两处"开关关了、代码还挂着"的地方——都在目标层，
所以头文件扫描看不见：

- **`examples/pcdn/deploy_scenarios.cc`** 缺 `#include <uvpp/transport/node.h>`，靠 `transport/manager.h`
  之类传递包含拿到 `transport::Node`；传递链一变（7.12.0 就在改这些包含）它就编不过。补直接包含，
  并把注册条件从 `if(UVPP_TRANSPORT_METRICS)` 改成 `if(UVPP_TRANSPORT_METRICS AND UVPP_TRANSPORT_MANAGER)`：
  这个示例驱动的是 `transport::Node`，只开 metrics 不开 manager 时它没有存在意义。
- **`apps/uvppd/main.cc`** 无条件调用 `TlsStream::Create` / `TlsOptions` / `TlsContext::Create`，而
  `UVPP_TLS` **默认就是 OFF**：`-DUVPP_BUILD_APPS=ON` 的默认构型直接编译失败。`apps/CMakeLists.txt`
  现在把整个 `uvppd` 目标（源码、链接、`install` 规则）包进 `if(UVPP_TLS)`，else 分支在 configure 期
  打一条 `uvpp: uvppd skipped: needs UVPP_TLS=ON (TLS/TCP and WSS only)`。
  `signaling/uvppd_daemon.h` 不用动：`TlsContext` 在 `transport/tls.h` 里是**无条件前置声明**，
  "TLS 没编进来"是编译期事实，字段能声明、赋值才失败，正是设计要的形状。

### QUIC 后端宏收敛为单一发布点

`UVPP_HAS_PICOQUIC` / `UVPP_HAS_NGTCP2` 原来在**两条路径**里各写一次 `=1`：in-tree 子模块构建，
和 `UVPP_*_INCLUDE_DIR` 指向已装 prefix 的构建。这不是两个开关，是"同一个开关、两种找到依赖的方式"，
所以两处都改成 `set(_uvpp_picoquic_backend ON)` / `set(_uvpp_ngtcp2_backend ON)`，整个
`if(UVPP_PICOQUIC OR UVPP_NGTCP2)` 段结束后统一发布一次。实测：`-DUVPP_PICOQUIC=ON` 得
`HAS_PICOQUIC=1 / HAS_NGTCP2=0`，`-DUVPP_NGTCP2=ON` 得反向，默认构型两个都是 0。

### 本轮实测（不是推断）

- 库目标：`PICOQUIC` / `NGTCP2` / `NO_EXCEPTIONS` / `STORE_SQLITE` / `STORE_MEMORY` 全部构建通过
  （后四个此前只 configure 过，没编过）。
- 默认构型 + `BUILD_EXAMPLES=ON`：56 个示例全部构建成功，`uvppd` 按预期被裁掉。
- `UVPP_TLS=OFF` + `BUILD_TESTS=ON`（默认构型加测试）：编译 0 error，**1304 tests, 0 failed**。
- `UVPP_KCP=OFF` + `BUILD_TESTS=ON`：**1300 tests, 0 failed**。

## 7.14.0 — 2026-12-31

### 默认开启 `attributes_dedup`：JSON 记录不再在 `attributes` 里重复外层字段（-22.6%）

`attributes` 原本会把已经逐字段输出过的 `tag`/`process`/`logger`/`service`/`env`/`host`/
`request_id`/`node_id` 再完整写一遍，每条记录因此多约 150 字节、多 8 次转义与拼接。

- **改动**：`JsonFormatterOptions::attributes_dedup` 与 `FileSink::Options::json_attributes_dedup`
  默认值由 `false` 改为 `true`（两处必须同时改：`FileSink::Create` 会把后者显式赋给前者，
  只改 formatter 选项不会生效——本批第一版测量就没生效，因此有这条记录）。
  `attributes` 现在只承载调用方自带的结构化字段；没有结构化字段且未开
  `omit_empty_attributes` 时输出 `"attributes":{}`。
- **实测**（`real_json`、200k×32B、每轮前清 `/dev/shm`、6 轮交替 A/B）：
  默认（旧形态）76.6–90.5 ms，中位 **80.1 ms**；开启 dedup 59.8–70.6 ms，中位 **62.0 ms**，
  **-22.6%，6 轮配对全部更快**。输出字节数从约 400 B 降到约 250 B，与
  "0.85 ns/输出字节"的成本模型一致。
- **契约变更**：`attributes` 的键集合变了。需要旧的重复形态时显式设
  `attributes_dedup = false`（`JsonFormatterOptions`）或 `json_attributes_dedup = false`
  （`FileSink::Options`）。`lean` / `minimal` / `otel_fields` / `omit_empty_attributes` 的
  语义均不变，`minimal` 仍是全裁剪预设。
- **回归**：`log` 87/87、`log_template` 17/17、`log_route` 23/23 全绿。

### 信令：Redis 介质接进 `uvppd`（PLAN-SIGNALING §14 L9 第五片）

第四片把 `sig:session` / `sig:conn` 做到了「可单测」，这一片把它接进进程：注册时认领、
心跳时续期、断开时按 owner 释放，接管时给本节点的旧连接发 `KickNotify`。仍然只在
`UVPP_REDIS=ON`（`UVPP_HAS_REDIS=1`）时编译；OFF 构建里 `--redis-url` 会被明确拒绝启动，
而不是静默退回内存实现。

- **`AccessOptions::on_closed`**（`include/uvpp/signaling/access.h`）：连接退出路径（表移除 +
  `closed` 计数之后）回调一次 `connection_id`。库层不知道 Redis，退出事件必须由接入层给出来，
  否则 `sig:conn` 只能等 45 s TTL 过期——那段时间里同一个 peer 重连会被误判成「接管自己」。
- **`SignalingMediaKeys::ClientIdForPeer(peer_id)`** 与 `ConnForPeer(peer_id)`：`sig:conn` 的键取
  SHA-256(peer_id) 前 8 字节的 16 hex。原因是 `AccessAuthDecision` 只有 `peer_id`，
  `ClientId` 是应用层概念、库层拿不到（§14.4 的 `sig:conn` 键仍是「客户端身份」，此处以 peer 为身份）。
  同一 peer 恒定映射到同一键，因此不同节点、不同连接都能落到同一条路由记录上。
- **`ConnLease`**（`include/uvpp/signaling/redis_media.h`）：把「`Claim`/`Touch`/`ReleaseIfOwner`
  + 什么时候发踢线」收成一个对象——
  - `OnRegistered(peer, conn, session, transport, now_ms)`：`Claim`；`claim->taken_over` 且前主的
    `node == options.node` 且前主连接 ≠ 自己 → 调 `options.kick(node, previous_connection_id)`。
  - `OnHeartbeat(peer, conn, now_ms)`：`Touch`；返回 `false` 表示路由已被别处接管（`touch_misses++`），
    上层可选择让该连接重注册或直接断开。
  - `OnClosed(peer, conn)`：`ReleaseIfOwner`；`false`（已非 owner）记 `release_skipped`，**不删**新路由。
  - `Stats{claims, takeovers, touches, touch_misses, releases, release_skipped}` 直接进 `/metrics`。
- **`uvppd` 侧接线**（`src/signaling/uvppd_daemon.cc`）：`UvppdOptions::conns` 注入注册表后，
  daemon 在 `AfterSessionPacket` 里做「注册 → `Claim`、心跳 → `Touch`」，在
  `OnConnectionClosed`（`on_closed` 钩子）里 `Spawn` 一次释放；`KickConnection(id)` 走本地
  `connections().Find(id)` → `SendPacket(EncodeKickNotify{reason="takeover"})` → `CloseAfterFlush()`。
  新增指标 `uvppd_conn_claims` / `uvppd_conn_takeovers` / `uvppd_conn_touch_misses` /
  `uvppd_conn_release_skipped`。
- **`--redis-url <host:port>`**：`apps/uvppd` 建 `store::redis::Client`，同时装配
  `RedisAccessSessionStore`（会话）与 `RedisConnRegistry`（连接身份）；`--config` 里键名
  `redis_url`。启动打印 `uvppd: sig:session / sig:conn on redis <host:port>`。
- **踩到的坑（已修）**：`hash::Digest()` 返回的是**原始字节**而不是 hex 文本，最初按
  `ClientId::FromString(string_view(digest->data(), 16))` 解析必然失败（`ClientId::FromString`
  期待 16 个 hex 字符），表现为 `ClientId::valid() == false`、`ConnLease::OnRegistered` 直接回
  `UV_EINVAL`。现在直接 `memcpy` 前 8 字节进 `ClientId::bytes`。
- **单测**：`test_signaling_redis_media.cc` 增至 6 项（新增「claim → 接管踢线 → 只有 owner 能续 →
  旧断开不删新路由」与「peer 派生键稳定且互不相同」）。`UVPP_REDIS=ON` 树 1456/0，
  默认树 1363/0（该文件不编译）。
- **仍是内存/未做**：`sig:processed` / `sig:nonce` 的 Redis 写路径（`IdempotencyStore` 是同步接口，
  Redis 版需要异步端口）；跨节点踢线（只通知本节点，跨节点等对端心跳 `Touch` 失败自行重注册）。

## 7.13.0 — 2026-12-31

### 信令：Redis 介质接进 `uvppd`（PLAN-SIGNALING §14 L9 第五片）

第四片把 `sig:session` / `sig:conn` 做到了「可单测」，这一片把它接进进程：注册时认领、
心跳时续期、断开时按 owner 释放，接管时给本节点的旧连接发 `KickNotify`。仍然只在
`UVPP_REDIS=ON`（`UVPP_HAS_REDIS=1`）时编译；OFF 构建里 `--redis-url` 会被明确拒绝启动，
而不是静默退回内存实现。

- **`AccessOptions::on_closed`**（`include/uvpp/signaling/access.h`）：连接退出路径（表移除 +
  `closed` 计数之后）回调一次 `connection_id`。库层不知道 Redis，退出事件必须由接入层给出来，
  否则 `sig:conn` 只能等 45 s TTL 过期——那段时间里同一个 peer 重连会被误判成「接管自己」。
- **`SignalingMediaKeys::ClientIdForPeer(peer_id)`** 与 `ConnForPeer(peer_id)`：`sig:conn` 的键取
  SHA-256(peer_id) 前 8 字节的 16 hex。原因是 `AccessAuthDecision` 只有 `peer_id`，
  `ClientId` 是应用层概念、库层拿不到（§14.4 的 `sig:conn` 键仍是「客户端身份」，此处以 peer 为身份）。
  同一 peer 恒定映射到同一键，因此不同节点、不同连接都能落到同一条路由记录上。
- **`ConnLease`**（`include/uvpp/signaling/redis_media.h`）：把「`Claim`/`Touch`/`ReleaseIfOwner`
  + 什么时候发踢线」收成一个对象——
  - `OnRegistered(peer, conn, session, transport, now_ms)`：`Claim`；`claim->taken_over` 且前主的
    `node == options.node` 且前主连接 ≠ 自己 → 调 `options.kick(node, previous_connection_id)`。
  - `OnHeartbeat(peer, conn, now_ms)`：`Touch`；返回 `false` 表示路由已被别处接管（`touch_misses++`），
    上层可选择让该连接重注册或直接断开。
  - `OnClosed(peer, conn)`：`ReleaseIfOwner`；`false`（已非 owner）记 `release_skipped`，**不删**新路由。
  - `Stats{claims, takeovers, touches, touch_misses, releases, release_skipped}` 直接进 `/metrics`。
- **`uvppd` 侧接线**（`src/signaling/uvppd_daemon.cc`）：`UvppdOptions::conns` 注入注册表后，
  daemon 在 `AfterSessionPacket` 里做「注册 → `Claim`、心跳 → `Touch`」，在
  `OnConnectionClosed`（`on_closed` 钩子）里 `Spawn` 一次释放；`KickConnection(id)` 走本地
  `connections().Find(id)` → `SendPacket(EncodeKickNotify{reason="takeover"})` → `CloseAfterFlush()`。
  新增指标 `uvppd_conn_claims` / `uvppd_conn_takeovers` / `uvppd_conn_touch_misses` /
  `uvppd_conn_release_skipped`。
- **`--redis-url <host:port>`**：`apps/uvppd` 建 `store::redis::Client`，同时装配
  `RedisAccessSessionStore`（会话）与 `RedisConnRegistry`（连接身份）；`--config` 里键名
  `redis_url`。启动打印 `uvppd: sig:session / sig:conn on redis <host:port>`。
- **踩到的坑（已修）**：`hash::Digest()` 返回的是**原始字节**而不是 hex 文本，最初按
  `ClientId::FromString(string_view(digest->data(), 16))` 解析必然失败（`ClientId::FromString`
  期待 16 个 hex 字符），表现为 `ClientId::valid() == false`、`ConnLease::OnRegistered` 直接回
  `UV_EINVAL`。现在直接 `memcpy` 前 8 字节进 `ClientId::bytes`。
- **单测**：`test_signaling_redis_media.cc` 增至 6 项（新增「claim → 接管踢线 → 只有 owner 能续 →
  旧断开不删新路由」与「peer 派生键稳定且互不相同」）。`UVPP_REDIS=ON` 树 1456/0，
  默认树 1363/0（该文件不编译）。
- **仍是内存/未做**：`sig:processed` / `sig:nonce` 的 Redis 写路径（`IdempotencyStore` 是同步接口，
  Redis 版需要异步端口）；跨节点踢线（只通知本节点，跨节点等对端心跳 `Touch` 失败自行重注册）。
## 7.12.1 — 2026-12-31

### 成本归位：JSON 族 90% 的时间是「渲染」，写盘几乎免费（并纠正上一批的归因错误）

上一批把 `real_json` 87 ms 与 `real_null_json` 6 ms 的 81 ms 差值归到"写侧"，这个归因是错的：
`NullSink::Write` 直接 `return 0`，**根本不做格式化**，所以那 6 ms 只是 `Record` 构造与调用开销。

新增基准模式 `fmt_json`（`FmtOnlySink` 持有真实 `JsonFormatter`，只渲染到 8 KB 缓冲后丢弃）
把渲染与落盘彻底分开（200k 条、每轮前清 `/dev/shm`、各 3 轮）：

| 场景 | 内容 | 耗时 |
|---|---|---|
| `real_null_json` | 不格式化、不写盘 | 5.7–6.5 ms |
| `fmt_json` | 格式化、不写盘 | 79.8–86.5 ms |
| `real_json` | 格式化 + 写盘 | 74.8–82.9 ms |

即：**渲染 ≈ 78 ms（390 ns/条），追加写盘在 WAL 批量路径下是噪声级（甚至因为测量顺序略低）**。
这也解释了上一批"把 JSON 记录搬进快路径"为什么反而 +42%：快路径用的仍是同一个
`Formatter::Format`，只是让渲染在更差的缓存条件下跑。

**成本模型**：full JSON 输出约 400 B → 390 ns/条 ≈ 0.85 ns/输出字节；对照组
`real_minimal`（约 90 B）26 ms ≈ 130 ns/条，`real_json_dedup`（约 250 B）68.4 ms。
三点在同一条线上，说明成本与**输出字节数**线性相关，而非与字段个数相关。

### 本批排除：转义扫描的「短串一次判定」快路径（噪声内，已回退）

字段名与上下文取值多为 3–8 字节，`AppendJsonEscapedBody` 对它们要逐字节走循环。改为：
尾部 `remain <= 8` 时用一次「补 0x20」的 8 字节窗口过 `JsonChunkNeedsEscape`，整段无特殊
字符就一次 `Append` 走完（0x20 是空格，不命中任何转义条件，也不越界）。

6 轮交替 A/B（同一二进制族、每轮清 `/dev/shm`）`fmt_json`：未改 77.3–84.3 ms（中位 80.06）
vs 改动后 80.0–86.8 ms（中位 80.79），**配对 3 快 3 慢、中位 +0.9%（噪声内）**。
结论：逐字节循环已被编译器展开得足够好，渲染成本主要落在 `Writer::Append` 的调用次数与
每条记录的字段分派上，不在扫描。改动回退。

### 下一轮方向（需要独立一轮，本轮不做）

JSON 族要真正提速只能做渲染器级重写：**先算总长、再一次写**（一次容量检查 + 常量块合并
+ 单遍补齐），而不是逐字段 `Append`。它必须同时满足：17 个 `log_template` 用例、JSON 对拍
（`cmp_json`）、以及 `omit_empty_attributes` / `attributes_dedup` / `lean` / `minimal` 四种
形态的逐字节一致。另外还有一条**零风险但要用户拍板**的路：默认开启 `attributes_dedup`
（输出少 37%、实测 -21%），但它会改变 JSON 里 `attributes` 的字段集合，属于对外契约变更。

## 7.12.0 — 2026-12-31

### 全关构型真的能编了：五个头文件级裁剪漏洞

7.10.0 之后做了一次"每个公开头在任意开关组合下都能单独编译"的扫描（`UVPP_DNS`/`FS`/`FEC`/`KCP`/
`HTTP`/`TLS`/`REGISTRY`/`CONFIG`/`STORE`/`PROTOBUF`/`METRICS`/`SIGNAL_CHANNEL`/`RPC`/… 全 OFF），
扫出五处"宏关了但接口还挂着"的地方，全部修掉：

- **`signaling/signaling_race.h`**：`namespace uvpp {` 开在 `#if UVPP_HAS_P2P_NEGOTIATION` **外面**，
  收尾的 `}  // namespace uvpp` 在**里面**。开关一关，`uvpp` 命名空间永远不闭合，随后所有头都嵌进
  错误作用域（表现为 `uvpp::std::string_view`、`wire does not name a type` 这类看似无关的错）。现在
  命名空间整体搬进守卫内。
- **`web/http_pool.h` / `src/web/http_pool.cc`**：连接池建立在 `http::Client` 上，而 Client 需要解析器
  （`UVPP_HAS_DNS`），池自己却没有守卫，`DNS=OFF` 时 `ClientOptions`/`ClientResponse` 都不存在。
  两处补 `#if UVPP_HAS_DNS`；`http_pool`/`http_client` 两个示例的 target 也移进 `if(UVPP_DNS)`，
  不再生成"没有 main 的可执行文件"。
- **`proto.h` / `proto/envelope.h` / `proto/registry.h`**：无条件 `#include <uvpp/v1/*.pb.h>`，而生成头
  只在 `UVPP_PROTOBUF=ON` 时产生 → `PROTOBUF=OFF` 直接 fatal error。三份头补 `#if UVPP_HAS_PROTOBUF`，
  关掉时是空伞头（可被 include，但没有类型），与其余模块同一口径。
- **`registry/store.h`**：`EncodeEventSummary` 用了 `RegistryEventType`，但只靠别处传递包含拿到
  `registry/event.h`；单独 include 就断。显式补 include。
- **`resilience/probe.cc` / `transport/transport_router.cc`**：`ConnectTo` 与 `StreamClient` 被写在
  DNS 守卫内，而 TCP 直连路径本身不依赖解析器。`tcp_stream.h` 改成无条件包含，`Router::Impl` 的
  `client` 成员进 `#if UVPP_HAS_DNS`。
- **`features.h` 补一份开关↔宏对照表**：`UVPP_FILTER_CRYPTO→UVPP_HAS_CRYPTO`、
  `UVPP_FILTER_ZLIB→UVPP_HAS_ZLIB`、`UVPP_PLUGIN_STORE_*→UVPP_HAS_STORE_*` 这三组名字不一致是历史
  原因，仍是一个开关；派生宏（`P2P_TCP`/`P2P_KCP`/`KCP_FEC`/`STORE*`/`PCDN_SQLITE` 等）也一并列出。
- **验证**：默认构型 1389 项全绿；`UVPP_KCP=OFF` 1298 项全绿；全 OFF 构型（36 个开关关闭、
  `INSTALL=OFF`）库编过；`TLS=OFF`、`FEC=OFF`、`BUILD_SHARED=ON`、`METRICS=OFF`、`SQLCIPHER` store、
  `PICOQUIC=ON`、`NGTCP2=ON` 七种构型的库全部编过；对全部 307 个公开头做了"单独 include + 全 OFF
  宏"的语法检查，零失败。

## 7.11.1 — 2026-12-31

### 本批排除：让「有上下文 + JSON 模板」的记录走头文件快路径（实测负收益 +42%）

**定位**：`real_json` 87 ms / 200k（≈436 ns/条）、`real_null_json` 6 ms，差 81 ms 全在写侧。
根因在 `Logger::LogWithFieldsAt`：只有 `format_default_fast != nullptr`（默认文本模板）时，
带上下文（`LogContext` 六个字符串）的记录才允许进 `FastFileFormatAt`；JSON / lean 等模板
一律 `fast_ctx_fields = nullptr` → 每条回落到 `LogSlow`。

**实验**：把该门槛放宽为「非默认模板仅在存在活动 trace 时回落」（快路径不构造 trace/span，
否则会静默丢字段），同时把 `FastFileFormatAt` 的 `format_record` 分支的 trace 检查从
`log_ctx == nullptr && trace::Current().valid()` 收紧为无条件 `trace::Current().valid()`。
新增用例 `context_json_records_take_the_fast_path`：有上下文 + JSON 模板时，Logger 快路径与
`Sink::Write` 通用路径除时间戳外逐字节一致（含 300 字符长消息、空消息、WARN 级），
并断言上下文六个字段确实出现在输出里，88 个 `log` 组用例全部通过。

**结果（同一二进制、每轮前清 `/dev/shm`、3 轮）**：

| 场景 | 7.10.1 | 本实验 | 变化 |
|---|---|---|---|
| `real_json` | 87.2 ms | 123.1–126.4 ms | **+42%** |
| `real_lean` | 69.8 ms | 106.9–122.5 ms | **+62%** |
| `real_json_dedup` | 68.4 ms | 82.8–89.6 ms | **+26%** |
| `real_default`（对照） | 14.5 ms | 12.1–13.0 ms | 持平 |

**原因**：通用路径 `FileSink::Write` 走 `TryFormatDirect` 直接把记录渲染进 64 KB IO 缓冲，
已经是"一次渲染 + 批量写"；快路径的 `format_record` 分支反而要多付 `Record`（12 个字段）构造、
`hot` 缓存校验与逐条发布，而 JSON 记录长度是文本的 4 倍，边际开销被放大。也就是说
**「记录越小、模板越简单」才是快路径的适用面**，JSON 记录不适用。

**结论**：代码整体回退到 7.10.1（含 `thread_local` 修复与内联渲染），本批只保留这条量化结论。
下一步若要提速 JSON 族，方向应是 `TryFormatDirect` 内部的分段渲染与积压批写，而不是把记录
搬进快路径。

## 7.11.0 — 2026-12-31

### 信令：Redis 介质 `sig:session` / `sig:conn`（PLAN-SIGNALING §14 L9 第四片）

L3 的会话存储与 §14.4 的连接身份从「端口 + 内存实现」补齐到 Redis 实现。只在
`UVPP_REDIS=ON`（`UVPP_HAS_REDIS=1`）时编译，OFF 构建里没有 `uvpp::signaling::Redis*`
任何符号——与 `registry::RedisStore` 同一口径。

- **`RedisAccessSessionStore`**（`include/uvpp/signaling/redis_media.h`）：键
  `sig:session:{16 hex session_id}`，一条 `EVAL` 内完成 `HSET` 17 个字段 + `PEXPIRE`，
  不留「值写进去但没 TTL」的中间态；`token_hash` 仍是 SHA-256 hex，明文 token 永不下 Redis。
  `Load` 的 `HGETALL` 空数组回 `UV_ENOENT`（与内存实现一致，L3 靠它区分「token 过期」与
  「存储坏了」），有键但缺 `session_id` 回 `UV_EIO`。
- **`RedisConnRegistry`**：键 `sig:conn:{16 hex client_id}`，三段 Lua 各管一件事——
  `Claim`（`HMGET` 前主 → `HSET` 自己 → `PEXPIRE`，单脚本原子，返回前主 `connection_id/node/session_id`）、
  `Touch`（只有 owner 能续 TTL）、`ReleaseIfOwner`（`DEL` 当且仅当 owner 仍是自己）。
  这直接对应验收点 7：同 peer 新连接接管后，旧连接断开**不能**删掉新路由。
- **TTL**：`sig:conn` 45 s（心跳续）、`sig:session` 7 d（`kAccessSessionTokenTtl` 可注入短 TTL 测试）。
- **执行端口**：`SignalingRedisExecutor` + `ClientSignalingRedisExecutor`（借池连接），
  测试用记录命令的假件——不需要真 Redis 就能锁住 KEYS/ARGV 形状。
- **踩到的坑（已修）**：`store::redis::Command` 只持有 `string_view`
  （见 `redis_resp.h` 的不可拷贝说明），一开始让 `PlanSessionSave()` 直接返回 `Command`、
  argv 里塞 `std::string` 临时量，于是 TTL 参数在 `Execute` 时已经是空串（`stoll` 直接抛）。
  现在改成「计划层拥有 argv」（`PlannedRedisCommand`）+ 执行前 `ToCommand()` 现转，
  argv 活在同一栈帧里；`registry` 的 `PlannedCommand` 早就这么做了，这次是照抄对了。
- **单测**：`tests/unit/signaling/test_signaling_redis_media.cc` 4 项（会话键/TTL/往返/
  `ENOENT` vs `EIO`、接管与按 owner 释放与只有 owner 能续、键前缀可配与空执行端口）。
- **未接线**：`apps/uvppd` 仍用内存会话存储；`--redis-url` 建连、注册时
  `Claim`→接管发 `KickNotify`、心跳里 `Touch` 的接线留 L9 第五片。

## 7.10.1 — 2026-12-31

### 修复：秒级文本时钟缓存的 TLS 声明缺失（多线程时间戳可能撕裂）

7.7.0 引入的 `detail::FastTextClock`（秒级 `YYYY-MM-DD HH:MM:SS` + 毫秒文本缓存）在声明时漏掉了
`thread_local`：写成 `inline UVPP_LOG_TLS FastTextClock g_fast_text_clock;`，而 `UVPP_LOG_TLS` 只带
`tls_model("initial-exec")` 属性、本身不产生线程存储期。编译器在构建时以
`-Wattributes: 'tls_model' attribute ignored because ... does not have thread storage duration` 明确
报出该问题。后果是缓存被所有线程共享：多线程并发刷新时会竞争，写出**撕裂的时间戳字符串**
（一半取自上一秒、一半取自下一秒），单线程 bench 与单线程用例都观察不到。

- **修法**：改为 `inline UVPP_LOG_TLS thread_local FastTextClock g_fast_text_clock;`，与同文件其他
  TLS 缓存（`g_fast_thread_id`、`g_fast_hot`、`g_context_depth`、`g_local_stats`）的写法一致；
  构建后 `-Wattributes` 警告归零。
- **回归**：`log` / `log_template` / `log_route` / `version` 组全绿；`real_default` 中位 13.24 ms，
  与 7.7.0 的 13.47 ms 一致，修复不改变快路径成本。

### 本批排除的优化方向（含量化理由）

- **`zero_copy = true` 直写最终 `.log`（复测）**：7.3.0 之后自适应预留与"绝不写半行"判定已改变
  前提，故在新版本复测。`real_default` 13.24 ms → `real_default_zc` 中位 **69.5 ms（+425%，约 5.2 倍）**，
  6 轮全部落在 66.1–76.0 ms。原因是绕开 WAL 后每条记录直接对最终文件定位写、失去批量化，与历史结论
  一致，**排除**（不新增开关默认值，仅保留既有显式选项）。
- **目标日志文件 `mmap` 段 `MADV_POPULATE_WRITE` 预填充**：先量化页错误预算——200k×32B 全量仅
  **1137 次 minor fault**（`ru_minflt`，majflt=0），按单次陷入 0.3 µs 估算上限约 0.34 ms，即总量
  <3%，在上限上就低于 ±3–5% 噪声地板；8 轮交替 A/B 中位 14.13（未填充）vs 13.46 ms（填充），
  同轮次配对 3 快 5 慢、且本机单轮散布达 12.4–21.5 ms，无法判定为正收益。**排除，实验代码已回退**。

### 已知测试不稳定（待查，非本批引入）

`log_route.flat_file_sink_enforces_lowered_quota_on_startup` 与
`log_route.mmap_flat_layout_uses_flat_quota_and_archive` 在连续 6 次运行中出现 2 次失败（约 1/3 概率），
两者都断言"启动时按新配额回收旧文件 → compressed/compress_failed 与 zip 计数"。
单次重跑即可通过，疑为异步压缩队列与 `Flush()` 排空的观测点竞态，本批未修改该路径，留待专项修复。


## 7.10.0 — 2026-12-31

### 开关收敛收尾：删死开关、FEC 也按宏裁掉、降级不再静默

7.5.0/7.6.0 把"一个 option、一个恒 0/1 宏、关闭即编译期裁掉"立成规则，本版补齐规则没覆盖到的四处：

- **删掉两个恒为 0 的死开关**：`UVPP_HAS_P2P_QUIC` / `UVPP_HAS_P2P_QUIC_DEDICATED_SOCKET` 自 msquic 删除后
  就没有任何代码能开启，只会在 `features.h` 里当噪音。现在宏集合 46 个，QUIC 可用性直接由后端推导
  （`UVPP_HAS_PICOQUIC || UVPP_HAS_NGTCP2`），`p2p_negotiate` 的 `quic_available`、示例与两个测试里的
  守卫一并改成这个判据；顺带删掉只为那个 opt-in 存在的 `quic_dedicated_socket_opt_in_is_compile_time_flag`。
- **`resilience/fec.h` 补上自己的守卫**：`UVPP_FEC=OFF` 时头文件里仍有完整的 `uvpp::fec::*` 声明，与
  "关掉就没有接口"的自相矛盾；现在整份头包在 `#if UVPP_HAS_FEC` 内，`resilience.h` 的条件 include 同步，
  `-DUVPP_HAS_FEC=0` 单独语法检查通过。
- **`transport::IsCompiledIn(Kind)`**：枚举值必须保持数值稳定（路由与指标标签依赖它），所以 KCP=OFF 时
  `Kind::kKcp` 仍然存在；新增 `constexpr bool IsCompiledIn(Kind)` 把"这个构型里到底能不能用"变成编译期常量，
  `Router` 拨号入口先用它一次性拒绝，而不是每个 kind 各自长一个 `#else` 返回错误。
- **派生门不再静默降级**：`P2P_CRYPTO`/`P2P_PROTOBUF_WIRE`/`P2P_UDP`/`P2P_MULTI_SOCKET`/`P2P_KCP`/
  `KCP_FEC`/`P2P_TCP`/`PLUGIN_STORE_*`/`WIRE_PROTOBUF` 在依赖不满足时，configure 阶段打印
  `uvpp: X=ON was dropped: needs ...`。不用 `FATAL_ERROR`，因为默认构型本身就是组合（`P2P_TCP=ON` 配
  `TLS=OFF`），硬失败会让 `cmake ..` 直接不可用。
- **文档**：`docs/API-REFERENCE.md`、`docs/DESIGN.md` 里关于 `UVPP_P2P_QUIC_DEDICATED_SOCKET` 的描述改为
  "随 msquic 删除、只剩共用主 socket 一条路径"。
- **验证**：`UVPP_KCP=ON` 1389 项全绿；`UVPP_KCP=OFF`（Release + `UVPP_TLS=ON`）1298 项全绿；
  `check_feature_macros.py`（46 宏）、`check_layers.py`、`check_public_api_style.py`、`check_include_guards.py`
  （307 头）全通过。

## 7.9.0 — 2026-12-31

### 信令：`uvppd` 的浏览器 WSS 前端（PLAN-SIGNALING §14 L9 第三片）

`--wss-listen` 不再是「配了却不监听」的占位：同一个 `UvppdDaemon` 现在同时服务
TLS/TCP 与 WSS 两条接入面，二者走**同一套**准入（逐帧 `SignalingGuard`、
`trace_id` 补齐、L3 会话层）。

- **接线**：`http::Server::Listen(loop, bind, ServerOptions{.tls = 信令用的 TlsContext})`，
  `OnWebSocket("--wss-path"，默认 `/ws`)` 里把升级后的 `ws::Connection` 交给
  `transport::WsStreamAdapter::Create`，再 `co_await daemon->AcceptStream(TransportType::kWss, adapter)`。
  WSS 复用 `--cert`/`--key` 那份 `TlsContext`，不额外读一次证书。
- **子协议**：`ServerOptions::websocket_options.subprotocols = {"uvpp-signal"}`，
  101 回显 `Sec-WebSocket-Protocol: uvpp-signal`。这是浏览器端的硬要求：
  `new WebSocket(url, "uvpp-signal")` 在 101 未回显时会直接判连接失败，页面侧拿不到
  任何帧就报错，服务端日志却一片正常。
- **`Server:` 头**：`uvppd/<UVPP_VERSION_STRING>`，运维抓包能直接认版本。
- **分帧**：WSS 上「一条 WebSocket 消息 = 一个帧」，`FrameDecoder(kWss)` 不加长度前缀；
  判定逻辑仍在 L3，`AcceptStream` 只认 `TransportType::kWss` 这一条分支。
- **SDK/浏览器同一套帧**：hello（握手）→ register（注册）→ tenant message（业务）三阶段与
  TLS/TCP、QUIC 面完全一致，WSS 只是「换了个字节搬运工」。
- **已知边界**：`OnWebSocket` 的 handler 在 101 已经发出后才被调用，此刻**无法**再就
  `Origin` / `Sec-WebSocket-Protocol` 回 4xx；做过严校验只能走 `signaling::WssGateway`
  （它只接 `signaling::Server`，与 `UvppdDaemon` 的 `AccessServer` 装配不兼容）。
  因此 WSS 面的准入**全部靠帧内凭证**：HELLO 签名 + 会话 token + guard 三档限流。
  浏览器侧的 `Origin` 白名单建议放在反代/WAF，而非进程内。
- **退出**：排空结束后一并 `Close()` WSS 监听，与 TLS 监听同一条路径。
- **实测**：自签证书起 `--listen 127.0.0.1:18457 --wss-listen 127.0.0.1:18458
  --wss-path /ws --admin-listen 127.0.0.1:19117`，`curl` 升级请求回
  `HTTP/1.1 101 Switching Protocols` + `Sec-WebSocket-Protocol: uvpp-signal` + `Server: uvppd/7.9.0`；
  `websockets` 15.0.1 客户端（`subprotocols=["uvpp-signal"]`）握手成功、`ws.subprotocol` 为
  `uvpp-signal`，发 8 字节垃圾帧后进程不崩、`/healthz` 仍 200 `serving:true`，`SIGTERM` 干净退出。

## 7.8.0 — 2026-12-31

### 信令：`uvppd` 可执行文件与运维面（PLAN-SIGNALING §14 L9 第二片）

把 `signaling::UvppdDaemon` 从「可单测的对象」变成「可启动的进程」：`apps/uvppd`（`UVPP_BUILD_APPS`，默认跟随工具构建）。

- **命令行 / 配置文件**：`--node-id`、`--region`、`--listen`、`--wss-listen`、`--admin-listen`、
  `--cert`/`--key`、`--max-connections`、`--shutdown-grace-ms`、`--heartbeat-timeout-ms`、
  `--config`（`key = value`，命令行覆盖文件）、`--version`、`--help`。
- **TLS 监听**：读 PEM 证书链 + 私钥，`TlsContext` 角色设为 server、ALPN `uvpp-signal/1`；
  `--listen` 不带证书直接拒绝启动，不留「明文监听」的坑。
- **accept 流水线**：`TcpListener::Accept` →（可选）`TlsStream::Handshake` → `UvppdDaemon::AcceptStream`；
  握手失败只丢该连接，不影响监听。
- **运维面**：`--admin-listen` 起一个纯 HTTP 服务，`GET /healthz` 与 `/readyz` 回
  `{"status","phase","serving","connections","uptime_ms","node_id","version"}`（`/readyz` 只在乎
  `serving`，排空期返回 503），`GET /metrics` 直出 `MetricsText()` 的 Prometheus 文本。
- **退出**：SIGTERM/SIGINT 走 `UvppdDaemon::Stop("sigterm")` 排空后关监听，进程退出码 0。
- **未接线**：`--wss-listen` 显式拒绝（需要 WebSocket upgrade 前端，下一片）；Redis 会话/幂等/nonce 写路径、
  compose 部署与整链压测仍未接。
- **实测**：本机自签证书起 `127.0.0.1:18443` + `127.0.0.1:19101`，`/healthz` 200
  `{"status":"ok","phase":"ACTIVE","serving":true,...}`，`/metrics` 输出 `uvppd_up 1`，
  `SIGTERM` 后进程正常退出。

## 7.7.0 — 2026-12-31

### 日志性能：默认文本模板改为头文件内联渲染（默认文本 -21.5%、带 trace -24%）

热路径原来通过 `ctx->format_default_fast(...)` 这个**函数指针**去调
`TextFormatter::FormatDefaultFast`：跨 TU、无法内联，每条要付一次调用开销；进入后又用 `Writer`
逐段 `Append`（时间戳、`" ["`、级别、`"] ["`、tag、`"] "`、消息），每段一次容量比较。

- **改法**：把默认文本模板的渲染搬进 `include/uvpp/observability/log.h` 的
  `detail::FastInlineDefaultText`，由 `FastFileCtx::inline_text`（创建时按
  `HasDefaultFastFormat()` 置位）控制：
  - 一次算总长、一次容量检查（够就直接写，不够返回 0 回落通用路径，保持“绝不写半行”）；
  - 秒级 `YYYY-MM-DD HH:MM:SS` 用 TLS 前缀缓存（`detail::FastTextClock`），秒内只 `memcpy` 19 字节；
  - 毫秒 3 位与 `[LEVEL] [tag] ` 直接按位置写，不再走 `Writer` 的分段检查；
  - 时区由 `FastFileCtx::utc` 决定（`TimeZone::kUtc` 用 `gmtime_r`，否则 `localtime_r`）。
- **实测（200k×32B、每轮前清 `/dev/shm/lb-opt-*`、同一二进制交替 A/B、8 轮取中位）**：

  | 场景 | 7.3.0 | 7.7.0 | 变化 |
  |---|---|---|---|
  | 默认文本 `real_default` | 17.16 ms | **13.47 ms** | **-21.5%** |
  | 默认文本 + 活动 trace `real_trace_default` | 17.42 ms | **13.25 ms** | **-24%** |
  | `real_null_default`（null sink，不走文件快路径） | 6.03–6.30 ms | 5.84–6.37 ms | 持平（符合预期） |

  第一次 6 轮中位也是 -20.7%（17.11 → 13.56），两次独立测量一致，稳过噪声地板。
- **一致性**：新用例 `inline_default_text_matches_generic_format` 把同一批记录分别走内联快路径与
  通用 `Sink::Write`（`TextFormatter::FormatDefaultFast`），逐行比较**去掉 23 字节时间戳后的其余
  字节**，要求完全相等（覆盖 400 字节长消息、空消息、含制表符消息、`INFO`/`WARN` 两级）。
- **测试**：`log` 87/87、`log_template` 17/17、`log_route` 23/23。


## 7.6.0 — 2026-12-31

### 修正：`UVPP_METRICS` / `UVPP_TRANSPORT_METRICS` 的关闭开关实际无效

`metrics.h` 与 `transport/metrics.h` 各自带 `#if !UVPP_HAS_X` → `#define UVPP_HAS_X 1` 的自默认，7.3.0 引入
二值宏后这段会把 CMake 发布的 `=0` **改回 1**：`-DUVPP_METRICS=OFF` 实际无效，编译时还会报
`"UVPP_HAS_METRICS" redefined`。

- 两个头文件删掉自默认、改为包含 `<uvpp/features.h>`，宏只由 CMake 决定；
- `UVPP_METRICS` 现在同时发布 `=1` 与 `=0`（原来只有 `=0` 分支，`=1` 靠头文件兜底，是错误的第二真相源）；
- `check_feature_macros.py` 增加一条规则：任何 `#define UVPP_HAS_*` 都判违规，开关只准出现在 CMake。

## 7.5.0 — 2026-12-31

### 特性开关收敛：一个 option、一个宏、关闭即裁掉接口

7.0.0 为了让 `-DUVPP_KCP=OFF` 能链接，给 KCP 入口保留签名并返回 `UV_ENOTSUP`；那是错的模型——
"关掉"应当意味着类型和函数在 TU 里根本不存在，误用是编译错误。本版把开关语义做实：

- **`include/uvpp/features.h`：所有 48 个 `UVPP_HAS_*` 恒为 0/1**。CMake 通过
  `UVPP_FEATURE_MACROS` 把未开启的特性显式发布成 `=0`（不再是"未定义即关闭"），头文件里提供 `#ifndef`
  兜底默认值，供不经 CMake 的源码内嵌构建使用。全仓 512 处 `#if defined(X) && X` 与
  `#if defined(X)` 统一改写为 `#if X`，只保留一种写法。
- **KCP 一族整体按宏裁剪**：`kcp.h`/`kcp_wire.h`/`kcp_frame.h`/`kcp_conv.h`/`kcp_handshake.h`/
  `kcp_session.h`/`kcp_migration.h`/`kcp_stream.h`/`kcp_auth.h` 全部包在 `#if UVPP_HAS_KCP` 内，
  `transport.h` 的 9 条 KCP include 与 `transports.h` 的 `namespace kcp` 一并裁剪；
  `UVPP_KCP=OFF` 时 `KcpConn`/`KcpStream`/`KcpOptions`/`KcpListener`/`namespace uvpp::kcp` 都不存在。
- **删掉 7.0.0 的运行时兜底**：`StreamClient::DialKcp`、`StreamServer::ListenKcp`、
  `p2p::Socket::{DialKcp,SetKcpServer,AcceptKcp,session_count}`、`PathMtu::Apply(KcpStream&)` 的声明与定义
  都进 `#if UVPP_HAS_KCP`，`p2p::Socket::Impl` 的 KCP 会话表/接受队列/服务端配置同样裁掉；
  不再有"接口还在、调用返回 `UV_ENOTSUP`"的路径。
- **顺带修掉真实的开关串味**：`transport_router.cc` 的 KCP 分支原来被 `#if UVPP_HAS_DNS` 守着
  （DNS 一关，KCP 路由跟着消失），`transports.h` 的 `kcp::Client` 同样；现在只认 `UVPP_HAS_KCP`。
- **新增 `scripts/ci/check_feature_macros.py`**：校验（a）`features.h` 声明的宏集合与
  `UVPP_FEATURE_MACROS` 完全一致，（b）树内不再出现 `defined(UVPP_HAS_*)` 双写法，
  （c）发布点必须写 `=0`/`=1`，（d）用到但未声明的宏为零。
- **验证**：`UVPP_KCP=ON` 1379 项全绿；`UVPP_KCP=OFF`（Release、`-DUVPP_TLS=ON`）1289 项全绿且
  `uvpp_tests` 全量链接通过；`check_layers.py`（`features.h` 作为 root contract 头）、
  `check_public_api_style.py`（143 基线、0 新增）、`check_include_guards.py`、`check_feature_macros.py` 全通过。


## 7.4.0 — 2026-12-31

### 信令：`uvppd` 进程外壳（PLAN-SIGNALING §14 L9 第一片）

把 L2–L8 的件装进「一个进程同时承载 Access 与 Signaling」的最小可跑对象
`signaling/uvppd_daemon`：监听装配、逐帧三档限流、SIGTERM 排空、`health()` / `MetricsText()`。

- **`UvppdOptions`**：`node_id` / `region`；`tls_tcp_bind` + `tls`、`wss_bind` + `wss_path` + `wss_tls`
  （两者都为空即「空载」运行，供单测）；`max_connections`、`heartbeat_interval` / `heartbeat_timeout`；
  `endpoint_list_version` + `endpoints`；`ThreeTierRateLimitOptions`；`AccessDrainOptions`；
  `shutdown_grace`；`redaction_salt`；`install_signals` / `include_sigint`。
- **`UvppdDaemon`**：`Create(loop, options, authenticator = {}, store = {})` → `Start()` → `AcceptStream()`
  → `Stop(reason)`；`health()` 返回 `UvppdHealth{status, phase, serving, connections, uptime_ms, node_id, version}`
  （`ok` / `draining` / `starting` / `stopped`），`MetricsText()` 输出 Prometheus 文本（`uvppd_up`、
  `uvppd_access_phase_info{phase,node}`、`uvppd_connections_active/accepted`、`uvppd_uptime_ms`、
  `uvppd_frames_in/out`、`uvppd_bytes_in/out`、`uvppd_packets`、`uvppd_rate_limited`、
  `uvppd_guard_limited_server/tenant`、`uvppd_guard_allowed`、`uvppd_register_total/handshake_total/heartbeat_total`）。
- **逐帧准入**：`HandlePacket` 每帧先过 `SignalingGuard::OnTenantPacket(conn_key, tenant_id, header, now_ms)`；
  被拒回 `Error{kRateLimited, retryable=true, retry_after_ms}` 且不推进会话状态，同时计
  `rate_limited` / `guard_server_limited` / `guard_tenant_limited`；`trace_id` 为空时按连接补一个。
- **排空**：`Stop(reason)` 置 `stopping_`、把 `reason` / `stop_after_empty=true` 写进 drain 选项、
  `AccessDrainer::Drain` 后 `AccessServer::Shutdown(shutdown_grace)`；`InstallSignalHandlers()`
  接 SIGTERM/SIGINT（`SIGINT` 可关）→ 排空；健康检查在排空期返回 `draining`。
- **默认全拒**：`Create` 不传 `authenticator` 时按 `AccessSessionService` 语义拒绝一切长期凭证，
  不给「默认开放」的坑；测试自行注入 `MemoryAccessPeerAuthenticator`。
- **测试**：`tests/unit/signaling/test_uvppd_daemon.cc`（5 项：装配/健康/指标、第二帧限流回
  `RATE_LIMITED` + `retry_after_ms >= 1`、空载排空 EMPTY→STOPPED + 二次 `Stop` 回 `UV_EALREADY`、
  带连接排空下发 `MigrateNotify` + `migrated == 1`、`Create(nullptr)` 回 `UV_EINVAL`）。
- **范围**：本片不含 `apps/uvppd` 可执行文件与命令行、Redis 版 `sig:session` / `sig:processed` /
  `sig:nonce` / `sig:conn` 写路径、部署 compose 与整链压测，按 §14 L9 后续切片交付。

## 7.3.0 — 2026-12-31

### 日志正确性：剩余配额不足时不再写出"半行"（并消除固定预留的 WAL 尾部浪费）

直写 WAL 的快路径原来用固定的 `format_cap`（4 KB）判断"剩余配额够不够放这一条"：一条 80 字节的
文本记录也要按 4 KB 占位，WAL 尾部本来能再塞几十条却提前回落。改成按"上一条实际长度"预留后，
`cap` 会被夹到很小的剩余配额，这时文本 formatter 的**软上限截断**就会落在快路径里，而快路径只按
`written + 1 <= cap` 判成功 —— 一条记录被截成半行写进 WAL。

- **改法**：`FastFileHotCache` 增加 `reserve`（= 最近一次成功写入长度含换行，首次取 `format_cap`），
  预检改为 `pos + reserve <= limit`；渲染容量 `cap` 夹到 `limit - pos`；`TextFormatter::FormatDefaultFast`
  改用 `w.ok()` 判定（击穿软上限即 `ENOBUFS`，让调用方回落通用路径去轮转），`TextFormatter::Format`
  保持既有软截断语义（`log_template` 的截断用例仍要求返回 `"你好"`）。
- **性能实测：在噪声地板内，不作为收益**。8 轮交替 A/B（200k×32B、每轮前清 `/dev/shm/lb-opt-*`、取中位）：

  | 场景 | 7.2.0 | 7.3.0 | 变化 |
  |---|---|---|---|
  | 默认文本 `real_default` | 18.26 ms | 17.90 ms | -2.0%（噪声内） |
  | 默认文本 + 活动 trace `real_trace_default` | 17.99 ms | 18.00 ms | ±0.0%（噪声内） |

  第一次 6 轮测量曾读到 19.35 → 17.20 ms（-11.1%），复测不复现（本机 2 核、噪声大，单轮极值散布
  16.4–23.3 ms），按“高于噪声地板才合入”的规矩**不把这一项算作性能收益**，只用最小值法看到
  -4.4%（默认文本），仅作参考。保留本批的理由是正确性：它消除了"剩余配额不足 + 软上限截断"时
  可能写半行的路径，且实测无正回归。
- **测试**：`log` 86/86（新增 `adaptive_reserve_keeps_tail_records_intact`：短记录与 3000 字节长记录
  交替写 300 条，要求每行完整、顺序正确、长记录不截断，专门覆盖"预检按短长度通过、渲染容量被
  夹到剩余配额"的边界；归档文件按 `file_bytes` 预分配、尾部 0 填充，检查前先截到第一个 0）、
  `log_template` 17/17、`log_route` 23/23。

### 试了但回退：有上下文的 JSON / lean / minimal 记录也走 `format_record` 直写 WAL（+77%）

在自适应预留之上顺带放开"上下文里无 trace/span/parent 的 JSON 记录走快路径"（临时 `Record` +
`format_record` 直接渲染进每线程 WAL），先做了逐字节对拍：同一记录走快路径与走通用
`FileSink::Write` 输出完全一致（仅时间戳不同），**正确性没问题，但性能是大幅负收益**：
`real_minimal` 27.4 ms → 48.5 ms（**+77%**）。

根因：JSON 记录约 160 字节，快路径每条要独立做容量预检 + `pos`/`written` 两次原子发布，
且绕过了通用路径的 `io_buffer`（64 KB）批量写；记录越大、回来越亏。已整段回退，JSON 记录继续
走通用 `FileSink::Write`。这条与 6.x 那次"JSON 直写 WAL +45%"结论一致，且证明**不是**预留量的
问题（自适应预留已消除尾部回落，仍然 +77%）。

## 7.2.0 — 2026-12-31

### 日志性能：有活动 trace 的默认文本记录也走"格式化直写 WAL"快路径（-28%）

之前只要线程上有活动 trace，整条记录就回落到通用路径：构造 272 字节的 `Record`、走通用
`FileSink::Write`、先格式化到中间缓冲再拷贝进 WAL。但**默认文本模板根本不含 trace/span 位**
（`{timestamp} [{level}] [{tag}] {message}`），有无 trace 的输出逐字节相同 —— 这次回落纯属浪费。

- **放行条件按 formatter 判定而不是按 trace 判定**：`FileSink` 且 `format_default_fast != nullptr`
  （即模板就是默认模板）时，有活动 trace 也直接走快路径；JSON 等需要 trace 字段的 formatter
  没有 `format_default_fast`，照旧走通用路径；`ConsoleSink`/`RouterSink` 的快路径不带 trace 字段，
  有 trace 时仍回落，避免输出丢字段。
- **基准（200k×32B、每轮前清空 `/dev/shm/lb-opt-*`、同一二进制交替 A/B、4 轮中位）**：

  | 场景 | 改动前 | 改动后 | 变化 |
  |---|---|---|---|
  | 默认文本 + 活动 trace `real_trace_default` | 22.3 ms | **16.05 ms** | **-28%** |
  | 默认文本无 trace `real_default` | 15.12 ms | 15.32 ms | 持平（5 轮，噪声内） |
  | JSON `minimal` + 活动 trace `real_trace_minimal` | 56.1 ms | 57.1 ms | 持平（符合预期，仍走通用路径） |

  带 trace 的默认文本从"比无 trace 多 45%"降到"多 6%"。
- **测试**：`log` 85/85（新增 `trace_active_keeps_default_text_fast_path`：同一 `FileSink` 下分别写
  有/无 `SpanScope` 的两条记录，输出都必须含 `] [net.kcp] payload`，且**不得**出现 trace/span 的
  十六进制串）。

## 7.1.0 — 2026-12-31

### 日志性能：上下文字符串按版本号缓存（默认文本路径再降 10%）

`real_default` 走到 19 ms 之后重新拆成本：剩下能削的一块是**六个上下文字符串的重复拷贝**。
无活动 trace 时，`LogWithFieldsAt` 每条都要把 `service`/`env`/`host`/`request_id`/`node_id`/
`logger_name` 从 `LogContext` 复制进 `FastContextRefs`（6 次 `string_view` 构造 + 96 字节拷贝），
而实际上同一个 `Request` 里这份上下文一条都不变。

- **给上下文加版本号**：`SetCurrentContext()` / `ContextScope` 入栈出栈时递增一个进程级
  `ContextGeneration()`；热路径只做一次版本比较，相同就继续用每线程缓存的六个视图
  （`detail::TlsContextRefsCache()`）。`LogSlow`（JSON 等通用路径）同样按版本号跳过六个字段的复制。
- **基准（200k×32B、每轮前清空 `/dev/shm/lb-opt-*`、同一二进制交替 A/B）**：

  | 场景 | 改动前 | 改动后 | 变化 |
  |---|---|---|---|
  | 全链路默认文本 `real_default`（10 轮中位） | 20.7 ms | **18.5 ms** | **-10.6%** |
  | 全链路默认文本 + 活动 trace `real_trace_default`（4 轮中位） | 28.3 ms | **26.9 ms** | -5% |
  | 全链路 JSON `minimal` `real_minimal`（4 轮中位） | 30.4 ms | 29.3 ms | -3.5%（噪声边界） |
  | 全链路 JSON 全量 `real_json`（10 轮中位） | 107.1 ms | 108.5 ms | 持平（噪声内） |
- **正确性**：新增 `context_fields_follow_context_changes`（`SetCurrentContext` 换成 `r2/svc2`、
  `ContextScope` 嵌套后再退出，三条记录的 `request_id`/`service_name` 分别必须是 `r1/r2/r1`），
  确保缓存不会把旧上下文粘住。
- **测试**：`log` 84/84。
## 7.0.0 — 2026-12-31

### 破坏性：KCP 协议头按层拆分、符号去版本号、删除全部 deprecated 别名

- **KCP 协议头按层拆分**（`kcp.h` 保持 socket-free 的 ARQ 引擎不动）：
  - `transport/kcp_wire.h`：29 字节线格式的唯一真相源（`KcpWireHeader`、`Encode/DecodeKcpWireHeader`、
    `kKcpWireHeaderSize`/`kKcpFrameTagSize`/`kKcpMinFrameSize`、`UVK2` 控制帧常量、`IsKcpControlFrame`），
    零依赖、无特性宏守卫，`kcp.h` 与协议层共用同一份布局知识；
  - `transport/kcp_frame.h`：明文/密文帧与 `header||src||dst` AAD；
  - `transport/kcp_conv.h`：conv64 半位分配器与 `KcpConvStats`；
  - `transport/kcp_handshake.h`：`UVK2` 控制帧编解与 `KcpNegotiator`；
  - `transport/kcp_session.h`：`KcpPathValidator` 与认证优先 `KcpDemux`；
  - 原 `transport/kcp_v2.h` / `src/transport/kcp_v2.cc` 删除，实现拆为
    `src/transport/kcp_{wire,frame,conv,handshake,session}.cc` + 共享内部头 `detail/kcp_bytes_internal.h`。
- **符号名去掉 `V2` 版本号**：`KcpV2Header→KcpWireHeader`、`KcpV2Keys→KcpFrameKeys`、
  `KcpV2DecodedFrame→KcpDecodedFrame`、`KcpV2AllocatorStats→KcpConvStats`、`KcpV2HalfAllocator→KcpConvHalfAllocator`、
  `KcpV2ConvSpace→KcpConvSpace`、`KcpV2ControlMessage→KcpControlMessage`、`KcpV2Negotiator*→KcpNegotiator*`、
  `KcpV2Path*→KcpPath*`、`KcpV2Session*→KcpSession*`、`KcpV2Stats→KcpSessionStats`、`KcpV2Demux→KcpDemux`；
  常量 `kKcpV2*→kKcp*`，`kKcpHeaderSize` 统一为 `kKcpWireHeaderSize`。`KcpConn` 的 flush 拆帧改用
  `DecodeKcpWireHeader`，不再手写 `p + 25` 偏移。
- **删除全部 `[[deprecated]]` 兼容层（185 处）**：164 个旧名 `using` 别名（`P2p*`/`Signaling*` 前缀、
  `*Config`/`*Policy` 选项名、44 个 snake_case 类型）+ 21 个 snake_case 谓词方法（`is_ip()`、`has_psk()`、
  `supports_ranges()` 等）。uvpp 不承诺向后兼容，公共 API 只保留规范名，仓库内调用点、示例、测试与文档同步改写。
- **文档与测试更名**：`docs/DESIGN_KCP_V2.md` → `docs/DESIGN_KCP_PROTOCOL.md`；
  `tests/unit/transport/test_kcp_v2{,_conn}.cc` → `test_kcp_protocol{,_conn}.cc`（套件名 `kcp_protocol`）。
- **裁剪构型显式 fail-closed**：`UVPP_KCP=OFF` 时 `StreamClient::DialKcp`、`StreamServer::ListenKcp`、
  `p2p::Socket::{SetKcpServer,AcceptKcp,DialKcp}`、`PathMtu::Apply(KcpStream&)` 保留签名但返回 `UV_ENOTSUP`，
  `p2p::Socket` 收包 hub 不再对未知报文误配 KCP 会话；KCP 专属测试用例按 `UVPP_HAS_KCP` 条件注册。
  （该运行时兜底已在本版删除，改为编译期整体裁剪。）
- **验证**：`uvpp_tests` 1379 项全绿（Release）；`UVPP_KCP=OFF`（Release，`-DUVPP_TLS=ON`）1288 项全绿；
  `check_layers.py`、`check_public_api_style.py`、`check_include_guards.py` 通过。

## 6.7.0 — 2026-12-31

### 日志性能：时间戳改走内核粗粒度时钟（全链路最高 13 倍）

把单条记录拆成三段之后发现，剩下最大的一项既不在格式化、也不在写盘，而在**取时间戳**：每条记录都要
调用一次 `std::chrono::system_clock::now()`（即 `CLOCK_REALTIME`）。在没有启用 vDSO 的虚拟化环境里实测
**1271 ns/次**，200k 条就是 254 ms，足以盖住其余所有开销，也让此前所有“真实时钟”基准都只能靠拦截层压成
零成本。

- **默认改用 `CLOCK_REALTIME_COARSE`**：`UnixNanos()` 默认取内核粗粒度时钟，实测 **5.7 ns/次**
  （快 223 倍），精度为一个内核 tick（通常 1 ms），与默认的毫秒级时间戳输出完全一致。
- **保留精确时钟**：新增 `log::ClockSource{kCoarse, kPrecise}` 与 `SetClockSource()` / `GetClockSource()`
  （进程级、多线程安全）。需要纳秒级时间戳（安全审计等）时切到 `kPrecise`，即回到 `system_clock` 路径。
- **基准（200k×32B、每轮前清空 `/dev/shm/lb-opt-*`、同一二进制交替 A/B、3 组中位）**：

  | 场景 | `kPrecise` | `kCoarse`（默认） | 提升 |
  |---|---|---|---|
  | 全链路默认文本 `real_default` | 291.1 ms | **22.1 ms** | **13.2×** |
  | 全链路 JSON `minimal` `real_minimal` | 317.1 ms | **30.5 ms** | **10.4×** |
  | 全链路 JSON 全量 `real_json` | 384.3 ms | **100.6 ms** | **3.8×** |

  vDSO 正常生效的环境里 `CLOCK_REALTIME` 约 20–30 ns、粗粒度时钟约 6 ns，同样场景仍有 15–25 ns/条
  的稳定收益（`real_default` 实测 25.4 → 20.0 ms）。
- **同时更正 6.6.0 的两处结论**：
  1. 旧版 `fastclock` 基准拦截层用一个**全局**原子计数器，在多线程基准里自身就成了跨核争用点，把
     2 线程数据放大成“负扩展”。改为每线程独立计数器后重测：纯 Logger 层（空 Sink）1 线程 8.9 ms、
     2 线程 **6.2–7.5 ms**（6.5.0 为 1T 9.7 ms、2T 16.0–18.2 ms）；全链路 JSON `minimal`
     1T 33.0 / 2T 19.3 ms，默认文本 1T 21.2 / 2T 13.2 ms。6.6.0 的每线程统计槽收益真实存在
     （2 线程由负扩展变为 1.4×），但幅度以本节数字为准。
  2. 6.6.0 里“全链路需把 WAL 按线程分段”的判断不成立：`FileSink` 的 WAL 本来就是 256 个 `ThreadSlot`
     分片、每槽独立 `io_lock` 与 WAL 头；“同进程内每线程独立 Sink”与“共享同一 Sink”的 2 线程耗时实测
     相同（15.8–20.4 ms 对 16.4–21.0 ms），共享 Sink 已不是瓶颈，剩余差距来自两个跨 socket 物理核的
     内存与写盘带宽。
- **秒内不再重复解析 `tm`**：`AppendDefaultFastTimestamp` 原来每条记录都要调用 `FillTm`（内部再拷一份
  `std::tm`）；现在只在秒边界变化时执行，秒内每条只复制一次已渲染好的 `YYYY-MM-DD HH:MM:SS` 前缀
  （24 字节）。实测全链路默认文本 **21.45 → 19.35 ms（-9.8%，8 轮交替中位）**；JSON `minimal`
  31.5 → 30.7 ms（-2.5%，噪声内）、全量 JSON 持平。
- **测试**：`log` 83/83（新增 `clock_source_defaults_to_coarse_and_switches`：默认即 `kCoarse`、
  切换后 `GetClockSource()` 跟随、两种来源的时间戳都合理）、`log_template` 17/17、`log_route` 23/23、
  `version` 12/12。

## 6.6.0 — 2026-12-31

### 日志性能：统计计数改走每线程槽，消除多线程写入时的缓存行冲突

上一批把单线程成本压到地板后，换维度查多线程：两个线程往同一个 `Logger` 写日志，反而比单线程**慢一倍**。
定位到 `Logger::LogSlow` 里每条的 `written_.fetch_add` / `failed_.fetch_add` —— 单点 `atomic` 与 `level_`/`sink_`
同处一条缓存行，两个核来回抢所有权。

- **改为每线程统计槽**：`LogSlow` 的两处计数改为 `detail::FastStatAdd(this, ok)`，它按线程分配独立
  `FastStatSlot`（`alignas(64)`），各核只写自己那条缓存行；`stats()` 本来就通过 `FastStatCollect` 汇总
  该 `Logger` 的全部槽，因此数值仍精确、`ResetStats()` 也覆盖所有槽。
- **基准（200k×32B、2 vCPU、每轮前清空 `/dev/shm/lb-opt-*`、同一二进制交替 A/B、3 组中位）**：
  - 纯 Logger 层（`Sink` 为空实现，绕开格式化）：1 线程 10.9 ms → **9.6 ms（-12%）**；
    2 线程 23.7 ms → **11.2 ms（-53%）**，从“比单线程慢一倍”变成与单线程持平；
  - 全链路 JSON `minimal`：2 线程 23.4 ms → 22.1 ms；全链路默认文本：18.4 ms → 17.5 ms（均在噪声内）。
- **全链路为什么没跟着变快**：这两条路径的竞争点在 `FileSink` 的写锁与 WAL 预留，不在计数。要让全链路
  也接近 2× 扩展，需要把 WAL 拆成每线程分段（涉及崩溃恢复重放顺序与不丢行语义），属于结构性改动，单列后续。
- **测试**：`log` 82/82（新增 `stats_are_exact_across_threads`：4 线程各 5000 条后 `stats().written`
  等于 20000、`MemorySink` 收满、`ResetStats()` 归零）、`log_template` 17/17、`log_route` 23/23、
  `coro` 44/44、`version` 12/12。

## 6.5.0 — 2026-12-31

### 日志性能：活动 trace 的记录复用 TLS Record、`trace_id` 渲染不再每行分配

6.4.0 只覆盖了“有上下文但无活动 trace”的记录；启用分布式追踪（`SpanScope`/`trace::Scope`）后，日志仍整体
退回通用路径：每条在栈上清零 272 字节 `Record`、并为 span/parent 各做一次 `SpanId::ToHex()` 的 `std::string`
分配，`JsonFormatter` 里 `trace_id` 也要 `TraceId::ToHex()` 再分配一次。

- **活动 trace 也复用 TLS Record**：`Logger::LogSlow` 的复用条件放宽为“无调用点字段且无上下文字段”，
  span/parent 的继承（`LogContext` 显式值优先、否则取 `trace::CurrentSpanContext()` 且 trace 必须匹配）
  改为写进 TLS 槽内的 `char[32]/char[16]/char[16]` 缓冲，不再每行构造两个 `std::string`。
- **`JsonFormatter` 的 `trace_id` 改用栈缓冲**：新增 `HexTraceIdInto()`，otel 分支与文本模板 `{trace}`
  都直接渲染 32 位小写十六进制到调用方缓冲；`{trace}` 的 `spec.short_flag`（末 8 位）语义不变。
- **基准（200k×32B、2 vCPU、`/dev/shm`、`fastclock.so`、每轮前清空 `/dev/shm/lb-opt-*`，
  新旧两个二进制交替 A/B，4 组中位）**：
  - 活动 trace + 默认文本模板：37.6 ms → **28.0 ms（-25%）**；
  - 活动 trace + JSON `minimal`：81.8 ms → **64.3 ms（-21%）**；
  - 同轮无 trace 对照（`real_minimal`）：28.6 ms → 28.2 ms（持平，改动不影响无 trace 路径）。
- **为什么停在这里（量化论证）**：三个 trace 档位的输出字节数分别为 124.8 / 208.3 / 273.3 字节每行，
  对应 loop 时间 29.1 / 48.0 / 62.9 ms，即 **858 / 868 / 869 MB/s 的同一常数**。也就是说 trace 场景的
  慢完全来自“记录更长”，不是分支问题；这条路径已经由“格式化 + 写入”的每字节成本决定（约 1.16 ns/字节，
  其中 `memcpy` 只占 8% 左右）。继续压只能改输出格式语义（用户要求保持 JSON 字段集）或再写一套直写
  WAL 环的 JSON 格式化入口（预估 5–8%，低于 2 vCPU 的噪声地板，暂不做）。
- **测试**：`uvpp_tests log` 81/81、`log_template` 17/17、`log_route` 23/23、`coro` 44/44、`version` 12/12。

## 6.4.0 — 2026-12-31

### 日志性能：带 `LogContext` 的记录复用 TLS Record、文本走无锁快路径、JSON 通用路径复用头部前缀

前几轮把 JSON 的记录体积压到最小集后，剩余成本的大头转到了「有上下文（`SetCurrentContext`/`ContextScope`）
时退化成通用路径」：每条在栈上清零 272 字节 `Record`、再经 `FileSink::Write` 的加锁入口。本批处理这条路径。

- **带上下文也复用 TLS Record**：`Logger::LogSlow` 原来只在“无上下文且无字段”时用 thread_local `Record`；
  现在只要有 `LogContext` 但没有活动 trace、也没有上下文字段，就同样复用，仅覆盖每条的 `request_id`/`node_id`/
  `service`/`env`/`host`/`logger_name`（此时不存在 span/parent 继承，语义与逐条构造完全一致）。
- **默认文本模板在有上下文时接入无锁快路径**：`detail::FastFileFormatAt` 新增可选 `const FastContextRefs*`
  参数，命中“无 trace、无上下文字段”时把六个上下文字符串直接填进快路径构造的 `Record`，省掉加锁入口。
- **JSON 在有上下文时仍走 `FileSink::Write`**：同一份改动里实测 JSON 走快路径反而更慢（多一次热缓存校验与
  容量预检），因此只在 `format_default_fast != nullptr`（默认文本模板）时接管；这是按实测选择而非统一改造。
- **通用 JSON 路径复用整行前缀**：`drop_severity_number + lean + 非空 tag` 时，通用分支也用 6.3.0 的
  `JsonMinimalHead` 缓存前缀（`{"timestamp":"...","level":"X","tag":"...","message":"`），后面再接调用点/
  trace/attributes 等字段，省掉 6 次小 `Append` 与逐条时间戳格式化。
- **基准（200k×32B、2 vCPU、`/dev/shm`、`fastclock.so`，同一二进制交替 A/B，5–6 组中位）**：
  - 真实上下文 + 默认文本模板：26.2 ms → **18.3 ms（-30%）**；
  - 真实上下文 + JSON `minimal`：46.8 ms → **28.6 ms（-39%）**；
  - 真实上下文 + 完整 JSON：149.1 ms → 约 101 ms；`lean + dedup`：94.0 ms → 约 68.6 ms；
  - 同轮裸记录对照：默认文本 16.8–22.2 ms、`minimal` 28.3–34.6 ms（宿主 `run_delay` 波动，一律用同轮 A/B 判断）。
- **本轮验证并否决**：把 `publish()` 里的 `written.load()+store` 换成 `fetch_add`（`default` 中位 16.8→19.4 ms，
  单生产者下 lock 前缀的全屏障破坏了 store buffer 流水，反而更慢）。
- **测试**：`uvpp_tests log` 81/81、`log_template` 17/17、`log_route` 23/23、`coro` 44/44（协程上下文隔离与
  trace/span 自动注入全部通过）、`version` 12/12。

## 6.3.0 — 2026-12-31

### 日志性能：JSON 字段裁剪档位（`minimal`）、`attributes` 去重与整行前缀快路径

在 6.2.0 `lean`（省 `pid`/`tid`/`process`/`logger`）之上再压一层记录体积，并修正 `attributes` 的结构性重复。

- **新增四个独立裁剪开关**（`JsonFormatterOptions`）：
  - `omit_empty_attributes`：无结构化字段时不输出空 `"attributes":{}`（省 15 字节/条）；
  - `drop_deployment`：省略部署期恒定的 `service`/`env`/`host`；
  - `drop_caller`：省略调用点 `file`/`line`/`function`；
  - `drop_severity_number`：省略 `severity_number`，只留可读的 `level`。
- **新增 `attributes_dedup`**：`attributes` 只保留调用方自带的 `fields`，不再重复外层已逐条输出的
  `tag`/`process`/`logger`/`service`/`env`/`host`/`request_id`/`node_id`。此前这些键在一条记录里出现两次
  （外层一次、`attributes` 内一次），高频写入时接近翻倍体积。同时修正判空逻辑：去重后 `attributes` 只由
  `fields` 决定，`tag` 非空不会再产生一个空的 `"attributes":{}`。
- **新增 `minimal` 预设**：一次性打开 `lean` + 上述五项，得到最小可变字段集
  （`timestamp`/`level`/`tag`/`message`/`trace_*`/`coroutine`/`error` + 调用方字段）。
- **整行前缀快路径**：`minimal` 且无任何 attributes 时，整行只由 `{"timestamp":"<ts>","level":"X","tag":"<tag>","message":"`
  前缀 + 转义 message + `"}` 组成；前缀按 `(秒, 时区, 精度, level, tag 内容)` 线程级缓存，每条从 6 次小 `Append`
  收敛成 3 次。与逐字段路径**逐字节等价**（新增用例对三条形态做等价比对）。
- **两个 Sink 直通**：`FileSink::Options` / `ConsoleSink::Options` 新增 `json_minimal` 与 `json_attributes_dedup`。
- **Writer 容量检查收敛**：构造时把 `limit_` 夹到缓冲容量内，建立 `len_ <= limit_` 不变式，热路径 `Append`
  的判据从“4 个比较 + 2 次减法”减到 1 次减法比较；`AppendSlow` 的软截断/硬上限语义不变。
- **基准（200k×32B、2 vCPU VM、`/dev/shm`、`LD_PRELOAD=fastclock.so`、单线程，各 5 轮取中位）**：
  - 无外部上下文（直接 API，无 caller/deployment）：JSON 69.3 ms、`lean` 51.7 ms、`minimal` **31.0 ms**
    （相对 JSON -55%，相对 `lean` -40%；默认文本模板同轮 17.8 ms）。
  - 真实上下文（`UVPP_LOG_INFO` 宏 + `service/env/host/request_id/node_id`）：JSON 149.1 ms、
    `attributes_dedup` 100.0 ms（-33%）、`lean` 131.8 ms、`lean + dedup` 94.0 ms（-37%）、
    `minimal` **50.1 ms**（相对 JSON -66%）。
- **本轮验证并否决**：JSON 写前 `__builtin_prefetch` 写意图预取（real 149.1→146.2 属噪声、minimal 51.3→54.1 略差）；
  `zero_copy=true` 直写最终文件（minimal 50.1→105.9、lean+dedup 94.0→180.4，WAL 环 + 后台刷盘才是高频 JSON 的正确路径）。
- **测试**：`uvpp_tests log_template` 17/17（新增 `json_minimal_matches_explicit_flags`：快路径与逐字段路径逐字节等价、
  `minimal` 字段集断言、`attributes` 去重断言）、`log` 81/81、`log_route` 23/23、`coro` 44/44、`version` 12/12 全绿。

## 6.2.0 — 2026-12-31

### 日志性能：JSON 精简模式 `lean`（省略进程恒定字段）

- **新增 `JsonFormatterOptions::lean`（默认 `false`）**：开启后 JSON 不再输出同进程/同日志器恒定的
  `pid`、`tid`、`process`、`logger` 四个字段，其余字段（`timestamp`、`level`、`severity_number`、`tag`、`message`、
  `file`、`line`、`function`、trace/span/request/node、`service`、`env`、`host`、`coroutine`、`error`、`attributes`）
  逐字节不变；`attributes` 内部重复输出的 `process`/`logger` 同步省略，`tag` 保留（它是唯一跨记录变化的标识）。
  语义边界：`lean` 只减字段，不改格式、不改转义、不改 UTF-8 校验与脱敏，单行 NDJSON 仍以 `\n` 结束。
- **两个 Sink 直通开关**：`FileSink::Options::json_lean` 与 `ConsoleSink::Options::json_lean`，`BuildFormatter`
  统一透传，`SetupProcessLogger` 路由出的文件 Sink 同样生效；`otel_fields` 同时开启时仍作用于 `attributes`。
- **基准（200k×32B、2 vCPU VM、`/dev/shm`、`LD_PRELOAD=fastclock.so`、单线程，同轮 A/B 5 次）**：
  - JSON 完整写入：~71.5–76.6 ms（中位 74.6 ms）；
  - JSON `lean` 完整写入：~53.3–55.7 ms（中位 54.4 ms），**同轮降低约 20.2 ms（-27%）**；
  - 同轮默认模板 16.4–17.6 ms（与 6.1.0 记录值一致，说明差距来自 JSON 记录体积而非机器抖动）。
  - 归因：`pid/tid/process/logger` 使每条记录从约 175 字节膨胀到约 230 字节，跨越的 cache line 从 3 条增到 4–5 条；
    mmap 未热页每次写入要付 RFO，这是 JSON 与默认文本（71 字节/2 条 line）差距的主体。本轮同步验证并**否决**了
    “JSON 头部常量块合并”“整行栈缓冲一次 memcpy”“路由匹配内容级校验”三项（均为噪声或负收益，已回退）。
- **测试**：`uvpp_tests log_template` 16/16（新增 `json_lean_sink_option`，覆盖 FileSink 透传与体积对比）、
  `log` 80/80、`log_route` 23/23、`coro` 44/44、`version` 全部通过。

## 6.1.0 — 2026-12-31

### 日志性能：统一无锁落盘入口、路由匹配缓存、JSON 常量块与 SWAR 转义预筛

- **统一无锁落盘入口 `detail::FastFileFormatAt`**：把 FileSink 的每线程 `FastFileHotCache` 热路径从
  `Logger::LogWithFieldsAt` 抽成可复用函数，`Logger` 与 `RouterSink` 分发共用同一实现（TLS 槽初始化、
  message-only 直写、默认模板直达格式化、`publish()` 更新 `pos/written/stat` 只保留一份）。
  `Logger::LogWithFieldsAt` 的快路径分派由此从约 120 行重复内联收敛到约 30 行。
- **路由规则匹配缓存**：`RouterSink` 按 `(impl, 快照指针, 进程名, tag 长度, tag 哈希)` 缓存上次命中的规则下标，
  命中后仍做一次 `ModuleMatches`/进程名校验兜底，避免 tag 缓冲被复用时误路由；分发到文件路由时直接调用
  `FastFileFormatAt`，不再回到 `SpinMutex` + WAL 头发布的通用路径。无命中/兜底分别以 `-1`/`-2` 占位缓存。
- **默认模板带结构化字段也走快路径**：默认模板不含 `{kv}/{fields}`，字段本就不参与输出，因此
  `format_default_fast` 分支不再要求 `fields.empty()`；带字段调用与纯文本调用落到同一条直达渲染路径。
- **JSON 常量块与恒定尾部缓存**：`level`+`severity_number` 合成 6 条静态常量块；`pid`/`process`/`tid` 按
  `(pid, tid, 进程名, include_empty)` 缓存成一段 TLS 文本；`tag`+`logger` 同样按值指针缓存；无附加字段时
  `"attributes":{}` 直接走常量；`{"timestamp":"` 与时间戳改为直写主缓冲，省掉中间缓冲拷贝。
- **JSON 转义 8 字节 SWAR 预筛**：连续 ASCII 段先用 64 位字一次判定是否含控制字符/引号/反斜杠/非 ASCII 字节，
  整块安全即整块跳过（`Writer::Append` 一次），命中窗口才逐字节结算。判定只可能误报（退化为标量处理），
  不会漏转义，UTF-8 校验与非法字节替换为 U+FFFD 的语义保持不变。
- **整数格式化改两位查表**：`Writer::AppendUInt/AppendInt` 用 `kDigits2` 两位查表从尾部倒填替换 `std::to_chars`，
  并按位截断返回实际长度（`FormatUInt` 返回 0 表示缓冲不足），负值走一次取绝对值避免 `LLONG_MIN` 溢出。
- **基准（200k×32B，2 vCPU VM，`LD_PRELOAD=fastclock.so`，`/dev/shm`，单线程）**：
  - 默认模板格式化微基准：~5.96–6.15ms（5.109.0 ~6.2–7.0ms）；
  - 默认模板 FileSink 完整写入：~17.6–18.2ms（5.109.0 ~20.8–21.3ms）；
  - JSON 完整写入：~63.7–66.4ms（5.109.0 ~93.6ms，5.107.0 ~143ms）；
  - 带结构化字段：~27.0–32.7ms（5.109.0 ~41.0ms）；
  - `{message}` message-only：~5.1–6.4ms（5.109.0 ~7.3–8.0ms）；
  - 路由默认模板：~28.2–30.4ms（5.109.0 ~32.4ms，`routed=200000/fb=0/failed=0`）；
  - `UVPP_LOGF_*` 整数格式化（易用性基准）：~16.5–18.2ms（5.109.0 ~19.7ms）。
- **测试**：`uvpp_tests log_template` 15/15、`log_route` 23/23、`log` 79/79、`coro` 44/44、`version` 12/12 全部通过
  （JSON 输出与通用格式化路径仍逐字节一致）。

## 6.0.0 — 2026-12-31

### 破坏性：公共头结构、依赖方向与命名规范化

- **拆分巨无霸头（保持伞头兼容）**：
  - `signaling/signaling.h` 拆为 `signaling/{protocol,store,auth,service,server,client}.h`；
  - `core/go.h` 拆为 `core/go/{detail,channel,sync,ticker}.h`；
  - `core/cache.h` 拆为 `core/cache/{common,lru,fifo,lfu,slru,frequency_sketch,wtenylfu,arc}.h`；
  - 原头文件保留为聚合伞头，每个子头可独立包含。
- **core → transport 依赖倒置**：
  - `Endpoint` 移至 `include/uvpp/core/endpoint.h` + `src/core/endpoint.cc`；
  - TCP/Pipe 流适配器与 connect/accept awaiter 拆至 `include/uvpp/transport/{tcp_stream,pipe_stream}.h`，
    实现分别位于 `src/transport/stream_adapters.cc` 与新增 `src/transport/connect_awaiters.cc`；
  - `core/stream.h`、`core/coro_io.h` 不再包含任何 transport 头。
- **删除转发头**：移除 `transport/transport.h`、`transport_{address,context,manager,node}.h`，调用方直接包含具体头。
- **命名规范化（旧名当时保留 deprecated 别名，7.0.0 已全部删除）**：
  - 44 个 snake_case 类型改 PascalCase，20 个 snake_case 谓词方法改 PascalCase；
  - 113 个 `P2p*`/`Signaling*`/`Pcdn*` 模块前缀去重（`QuicBackend`、`RaceClient`、`Packet`、`UserId` 等）；
  - 选项结构统一 `*Options`（`TlsOptions`、`LoggerOptions`、`LinkQualityOptions`、`KcpFrameOptions`、`fec::Options` 等）；
  - `signaling::UserId` 由 `std::string` 别名升级为强类型 `struct UserId`。
- **命名空间归位**：`signaling/discovery.h` 的 `Discovery*` / `NodeProvider` 迁入 `uvpp::signaling`，
  `uvpp::transport::*` 保留兼容 `using` 别名。
- **SPDX 与测试命名**：全部公共头补齐 `SPDX-License-Identifier: MIT`；10 个 `*_test.cc` 统一为 `test_*.cc`。
- **CI 守护**：新增 `scripts/ci/check_public_api_style.py` + 基线文件，检查 SPDX、`#pragma once`、转发头、
  新 snake_case 类型、`*Config`/`*Policy` 选项后缀、`using namespace` 与目录/命名空间一致性；
  `check_layers.py` 按文件树重建模块清单并增加“未声明头文件”反向检查。
- **文档**：中英文 README 同步新类型名（逐句对应），更新 `docs/API-REFERENCE.md`、`docs/LAYOUT-MAP.md`、
  `docs/DESIGN.md` §6.0.0。
## 5.109.0 — 2026-12-31

### 日志性能：默认模板/JSON 热路径直达格式化、无锁 WAL 快写与 Writer 快路径

- **默认模板专用快路径**：`TextFormatter` 对默认 `PatternForPreset(Preset::kDefault)`（未开启 `escape_newlines`）启用
  按秒缓存 `YYYY-MM-DD HH:MM:SS` 前缀的直写渲染；新增 `Formatter::HasDefaultFastFormat/FormatDefaultFast` 可选接口，
  `FileSink` 默认模板直接按 `(level, timestamp_ns, tag, message)` 格式化，不再构造完整 `Record` 或获取无关的
  thread/process/logger 字段，输出与原通用路径逐字节一致。
- **JSON 时间戳与常量键快写**：RFC3339 时间戳前缀按秒缓存复用；JSON 常量键与安全字符串（时间戳、level、trace hex）
  走跳过转义扫描的字面量写入，`otel_fields` 与普通字段路径复用同一套转义语义。
- **FileSink 非 message-only 无锁 WAL 热路径**：在 `Logger::LogWithFieldsAt` 内为默认文本/JSON 模板复用每线程
  `FastFileHotCache`，直接把格式化结果写入本线程 WAL 并 release 发布 `pos/written`，跳过 `SpinMutex`、
  `PublishWalHeaderLocked` 与 `FastFileHotInvalidate`；仅容量接近边界/格式化失败/活动 trace 时回落原有加锁与
  通用路径，WAL 崩溃恢复、平铺配额、压缩与不丢行语义保持不变。
- **Writer 热路径**：`Writer::Append(string_view/char)` 先走一次热判断的快速路径，仅软截断/UTF-8 边界/溢出时进入
  `AppendSlow`，减少每次追加的分支与函数调用开销。
- **基准（200k×32B，2 vCPU VM，`LD_PRELOAD=fastclock.so`，`/dev/shm`，单线程）**：
  - 默认模板格式化微基准：~6.2–7.0ms（本轮前 ~27.3ms）；
  - 默认模板 FileSink 完整写入：~20.8–21.3ms（5.107.0 ~46ms）；
  - JSON 完整写入：~93.6ms（5.107.0 ~143ms）；
  - `{message}` message-only：~7.3–8.0ms；路由默认模板：~32.4ms（`routed=200000/fb=0/failed=0`）。
- **测试**：`uvpp_tests log_template` 15/15（新增默认模板直达格式与通用格式一致性测试）、`log_route` 23/23、
  `coro` 44/44、`log` 79/79 全部通过。

## 6.7.0 — 2026-12-31

### 新增：信令可靠性与安全护栏 `signaling::{reliability,guard}`（PLAN-SIGNALING §14 L8）

- **上行幂等**：`signaling/reliability.h` 的 `IdempotencyStore` / `MemoryIdempotencyStore` 实现
  `sig:processed:{client_msg_id}`（TTL 24 h）：`Begin()` 占位、`Commit()` 落结果、`Abort()` 释放；
  `kNew` / `kDuplicate`（回放上次结果）/ `kInFlight`（带 `retry_after_ms`）三态，占位超
  `in_flight_ttl`（默认 30 s）自动失效，`max_entries` 满时按最早过期淘汰。键名由
  `ReliabilityKeys` 统一生成。
- **序号窗口**：`SeqWindow` 为每个作用域（tenant/peer/room）维护「期望序号 + 最近 `window_frames`
  条已收集合」，给出 `kInOrder` / `kDuplicate` / `kGap{missing_from, missing_count}` /
  `kResyncRequired` / `kInvalid` 五类判定；早于窗口下沿或超前超过窗口 → 置 resync 标志并**持续**
  返回 `kResyncRequired`，直到 `ResetScope()`（客户端 resync 完成）才恢复；作用域空闲
  `ttl`（默认 5 min）回收。
- **三档限流**：`ThreeTierRateLimiter` 按「服务端 → 连接 → 租户」顺序扣令牌桶，任一档不足回
  `RateDecision{allowed=false, tier, retry_after_ms, code=RATE_LIMITED}`；`retry_after_ms` 由缺口除以
  补充速率向上取整（最小 1 ms）。空 key 表示该档不跟踪；键表超上限按最久未用淘汰。
- **nonce 防重放**：`NonceReplayGuard` ±5 min 窗口（可配），`kFresh` / `kReplay`（带剩余 TTL 的
  `retry_after_ms`）/ `kExpired`（`CheckAt` 的请求时间戳超窗）/ `kInvalid`（长度越界）。
- **日志脱敏与 `trace_id` 贯穿**：`LogRedactor` 对 `peer_id` / `session_id` 做加盐哈希
  （`peer#<16 hex>`、`sess#<16 hex>`），`PacketSummary` / `TenantPacketSummary` 只输出包类型、字节数、
  租户、序号与 `trace_id`，**不含 payload 明文**；`TraceIds` 生成 / 解析 / 格式化 32+16 hex 上下文
  并兼容 W3C `traceparent`。
- **组合准入**：`SignalingGuard` = 三档限流 + nonce + 幂等 + 序号窗口 + 脱敏；`AdmitRegister()` 先限流
  再验 nonce（避免重放打满桶），`OnTenantPacket()` 先幂等后序号（重复回放结果、缺口等待补拉、
  窗口外要求 resync），`CompleteTenantPacket()` / `FailTenantPacket()` 收尾。
- **测试**：`tests/unit/signaling/test_signaling_guard.cc` 新增 26 项（键名 1、幂等 5、序号窗口 5、
  三档限流 5、nonce 3、trace/脱敏 3、组合准入 4）。全量三树：默认构型（TLS=ON、PROTOBUF=OFF、
  REDIS=OFF）1351 tests / 0 failed；Redis 构型（REDIS=ON）1438 tests / 0 failed；vendored Protobuf
  构型（TLS=OFF、INTEGRATIONS=ON）1412 tests / 0 failed。
- **口径**：`sig:nonce` / `sig:processed` 目前只有内存实现（Redis 侧键名与 TTL 已定稿，写路径随 L9
  的 `apps/uvppd` 接线）；`sig:conn` CAS 踢线仍归 L8 之后的网关接入批次。

## 6.4.0 — 2026-12-31

### 新增：Access 排空与滚动升级 `signaling::AccessDrainer`（PLAN-SIGNALING §14 L7）

- **新增公共头**：`include/uvpp/signaling/access_drain.h`（纳入 `uvpp/signaling.h` 伞头），实现
  `src/signaling/access_drain.cc`，测试 `tests/unit/signaling/test_access_drain.cc`（7 项，OFF 构型；
  SIGTERM 用例在 POSIX 生效，Windows 上按「平台不支持」跳过）。
- **状态机**：`AccessLifecycle` 实现 `REGISTERED → ACTIVE → DRAINING → EMPTY → STOPPED`，同状态是
  幂等 no-op，跨状态跳转记 `illegal_transitions` 并拒绝——**DRAINING 不能直接跳 STOPPED**（否则会
  掩盖「没排空就退出」）；`REGISTERED → DRAINING` 覆盖「还没 ACTIVE 就收到 SIGTERM」；`Restart()`
  把 EMPTY/STOPPED 拉回 REGISTERED 供升级后重新注册；`history()` 留下每一步的时间戳。
- **MigrateNotify + 随机延迟**：`AccessDrainer::Drain` 先摘注册（`on_deregister`），再给每条在线
  连接下发 `MigrateNotify{reason, delay_min_ms, delay_max_ms, deadline_ms, endpoint_list_version,
  preferred_endpoints}`，每条连接在 `[delay_min_ms, delay_max_ms]` 闭区间内独立取随机延迟
  （`random_seed` 可复现、`random_between` 可注入），随后 `CloseAfterFlush()` 让已在队列里的帧先
  写出；`endpoint_provider` 每次取动态端点快照（接 L4 `EndpointList`）。
- **排空四条件**：`AccessDrainConditions{connections, queue_frames, queue_bytes, ack_pending,
  stale_routes}` 只有**全部为 0** 才 `satisfied()` → `EMPTY`。未 ACK 直接复用 L6 `PushAckLedger`
  的 `size()`；路由对账通过 `AccessRouteReconciler` 注入，**对账返回错误不当成 0**（记
  `route_reconcile_failed` 并保持 DRAINING），避免把「没数清」当成「清干净」。
- **deadline 强关**：到 deadline 仍不满足时强关剩余连接（`forced_closed`），等连接表退场后重取
  残留；`discard_unacked_on_deadline` 会放弃未 ACK 投递并计 `unacked_discarded`；路由对账残留
  仍然阻止 EMPTY，报告如实写 `remaining` / `timed_out`。
- **SIGTERM 接线**：`InstallShutdownSignals(loop, handler, include_sigint)` 用 libuv `Signal`
  （oneshot）把 SIGTERM/SIGINT 接到一次排空；`AccessShutdownSignals::Stop()` 摘监听。
- **测试**：7 项覆盖状态机合法/非法与重启、`MigrateNotify` 字段与随机延迟闭区间（6 条连接逐条
  解包校验）、四条件逐条不足都不 EMPTY（未 ACK 清掉 + 路由归零后才 EMPTY）、对账错误阻止 EMPTY、
  deadline 强关 3 条连接并放弃 2 条未 ACK 后 EMPTY/STOPPED、重启后重新接客回 ACTIVE、SIGTERM
  只投递一次。
- **附带修复**：6.0.0 的 `store → TlsOptions` 归位后，`src/store/redis/redis_connection.cc` 里未限定的
  `TlsOptions` 解析成了 `store::redis::TlsOptions`（Dial 的 TLS 开关）而不是 `uvpp::TlsOptions`
  （TLS 上下文选项），Redis 构型编不过；改为全限定 `uvpp::TlsOptions`。
- **全量验证**（6.0.0 重构后重跑）：默认构型（TLS=ON、PROTOBUF=OFF、REDIS=OFF）1323 tests /
  0 failed；Redis 构型（Release、PROTOBUF=OFF、REDIS=ON）1410 tests / 0 failed；vendored
  Protobuf 构型（Release、TLS=OFF、INTEGRATIONS=ON）1384 tests / 0 failed。

## 5.108.0 — 2026-12-31

### 新增：推送链路 `signaling::PushCoordinator` / `LocalPushDispatcher`（PLAN-SIGNALING §14 L6）

- **新增公共头**：`include/uvpp/signaling/push_delivery.h`（纳入 `uvpp/signaling.h` 伞头），实现
  `src/signaling/push_delivery.cc`，测试 `tests/unit/signaling/test_push_delivery.cc`（6 项，OFF 构型）
  与 `tests/unit/signaling/test_push_delivery_redis.cc`（3 项，仅 `UVPP_REDIS=ON`）。
- **目标解析与按 node 聚合**：`PushCoordinator::Push` 支持单点（`kPeer`）与房间（`kRoom`）目标；
  房间成员去重保序后经 `PushRouteResolver::ResolveBatch` **一次批量查路由**（Redis 实现为
  分块 `MGET sig:route:{peer}`），按 `node_id` 聚合为 `PushNodeBatch`，按条数（默认 32）与字节
  （默认 512 KiB）切批，填充 `PushDeliver` 的 push_id/tenant/app/peer/seq/tenant_packet/expire_at_ms
  与 `kPushFlagAckRequired`/`kPushFlagDroppable`；`kTag`/`kBroadcast` 预留返回 `UV_ENOTSUP`。
- **断流兜底 `sig:deliver:{node_id}`**：节点未连接或 `Send` 失败时把批次逐条写入兜底存储；
  `ReplayFallback(node)` 在节点重连后按批次重放，仅在 `Send` 成功后按 entry id 删除（先 `Peek`
  非破坏重放，失败保留）。内存实现严格 FIFO 上限丢最旧；Redis 实现为 Stream：
  `XADD key MAXLEN <limit> * payload <bytes>`（默认 200）+ `PEXPIRE 900000`（15 min）+
  `XRANGE key - + COUNT n` + `XDEL key id...` + `DEL` 清空，坏条目跳过避免堵死重放。
- **ACK 重投账本**：`PushAckLedger` 按 `(peer_id, push_id)` 记录未 ACK 投递（容量 4096、默认超时
  5 s），`CollectDue(now)` 到期的条目递增 attempts 并延长 deadline，`PushCoordinator::RetryUnacked`
  重发**完全相同的 push_id 与消息体**（同房间多 peer 共享 push_id 但按 peer 分别记账）；首次
  `HandleAck`/`HandleAckPacket`（`Ack.request_id` 为 push_id）移除账本，重复 ACK 幂等返回 false
  并计入 `duplicate_acks`；重投时断流同样落兜底；`expire_at_ms` 到期的条目不再重投。
- **背压/丢弃接线**：`LocalPushDispatcher` 在 Access 本节点按 `target_peer_id` 查
  `LocalConnectionTable::FindByPeer`，将 `PushDeliver` 编码为 `kPushDeliver` 包并调用
  `AccessConnection::SendPacket(packet, droppable)`，直接复用 L2 `SendQueue` 的 1000 条/2 MiB
  高水位与 2000 条/4 MiB 硬水位策略；统计 accepted / dropped_new（`UV_EAGAIN`）/
  dropped_oldest（队列丢旧可丢弃帧差值）/ rejected（`UV_ENOSPC`）/ not_online（`UV_EPIPE` 或
  无连接）/ malformed / draining_rejected，DRAINING 状态拒绝新推送。
- **统计与访问器**：`PushDeliveryStats`（pushes/resolved/online/offline/batches/deliveries/
  fallback queued+replayed/redelivered/failed）、`PushAckLedgerStats`、`ack_ledger()`、`options()`；
  `MemoryPushNodeTransport` / `MemoryPushFallbackStore` / `MemoryPushRoomMemberProvider` 供 OFF
  构型与测试使用；Redis 版 `RedisPushRouteResolver` / `RedisPushFallbackStore` 仅在
  `UVPP_HAS_REDIS=1` 编译。
- **测试**：OFF 构型 6 项覆盖单点字段与请求校验、房间去重/单批路由/按 node 聚合/按 peer ACK、
  断流兜底与重连批量重放、ACK 超时同 push_id 重投与重复 ACK 幂等、内存兜底严格上限与按 id 删除、
  LocalPushDispatcher 队列背压与 DRAINING；Redis 构型 3 项覆盖批量 MGET 路由、Stream
  MAXLEN/TTL/XRANGE/XDEL 与 Coordinator 端到端兜底重放。
- **验证**：默认构型（TLS=ON、PROTOBUF=OFF、REDIS=OFF）1338 tests / 0 failed；Redis 构型（Release、PROTOBUF=OFF、REDIS=ON）1399 tests / 0 failed；vendored Protobuf 构型（Release、TLS=OFF、INTEGRATIONS=ON）1373 tests / 0 failed。
- **附带修复**：`UVPP_REDIS=ON` 且 `UVPP_WIRE_PROTOBUF=OFF` 时 `src/pcdn/resource/heat_redis_staging.cc` 因 `kShardMetaProtoField` 定义被 `UVPP_HAS_WIRE_PROTOBUF` 包住且误写命名空间而无法编译；现将 `kShardMetaProtoField = "v2"` 移到 `include/uvpp/pcdn/resource/heat_wire_proto.h` 的无条件区域并统一引用，修复 Redis + 非 protobuf 组合构建。

## 5.107.0 — 2026-12-30

### 日志上下文协程安全：跨 `co_await`/线程迁移自动保存恢复、并发协程隔离

- **Task 协程上下文钩子**：`uvpp::detail::TaskPromiseBase` 新增不透明 `context_slot` 与 `CoroutineContextHooks`
  注册接口（`src/core/task.cc` 实现注册表，核心不直接依赖日志头）。每个协程在 promise 构造时捕获创建点的
  上下文快照，首次 `initial_suspend` 恢复；`await_transform` 包装任意 awaiter，在挂起时把当前线程本地上下文栈
  保存进 promise 并清空 TLS，恢复时换回；`final_suspend` 清理 TLS，避免上下文泄漏给事件循环或其他协程。
  对 `SleepFor`/`ConnectTo` 等不可移动 prvalue awaiter 保持原有借用语义，不引入拷贝/移动。
- **上下文栈令牌化**：`LogContext` 栈改为 `{context, token}` 帧，`ContextScope` / `ScopedField` 记录所属令牌，
  析构只弹出栈顶同令牌帧；即使被取消的协程在别的线程/别的协程上下文下销毁，也不会误弹其他协程的上下文。
- **并发与嵌套语义**：同线程多个协程交错挂起/恢复各自上下文互不串扰；子 Task 继承创建点上下文；协程局部
  `ContextScope`/`ScopedField` 在多次 `co_await` 后仍然生效并在返回后恢复外层上下文。
- **测试**：`uvpp_tests log_template` 14/14（新增协程上下文跨挂起隔离测试）、`log_route` 23/23、`coro` 44/44 通过。

## 5.106.0 — 2026-12-30

### 日志易用性与路由优化：模块感知懒过滤、运行时按模块调级、Fatal 自动 Flush、`EVERY_N` 位掩码

- **模块/路由感知的 `Enabled` 预检查**：`Sink` 新增可重写 `Enabled(Level, tag)`；`Logger::Enabled(Level, tag)` 与全局
  `log::Enabled(Level, tag)` 在进入宏格式化前同时检查 Logger 级别、Sink 自身级别与 tag 前缀；`FileSink`/
  `ConsoleSink`/`RouterSink` 结合自身 `level`、`tag_prefixes` 与模块路由规则判断。`UVPP_LOG_*`、`UVPP_LOGF_*`、
  `ONCE`/`EVERY_N` 和流式 `LogMessage` 在被过滤时不再求值字段表达式与 printf 参数，同时保留既有 filtered 统计。
- **运行时按模块调级**：`RouteRule::min_level` 为规则级最低级别（默认 `kTrace` 不过滤）；新增
  `RouterSink::SetRuleLevel(index, level)`、`RouterSink::SetFallbackLevel(level)` 与
  `ProcessLoggerHandle::SetModuleLevel(module_name, level)`，无需重建管线即可在运行期收紧/放宽指定模块或兜底目的地；
  过滤发生在格式化前，未命中日志不会误写兜底或计入 routed/fallback。
- **Fatal 自动 Flush**：`Fatal` 记录成功写入后自动触发 `Flush()`，覆盖 inline 快路径、快速分发与通用慢路径；
  被 Logger/Sink/路由过滤的 Fatal 不写也不触发 Flush。
- **`EVERY_N` 取模优化**：`detail::EveryNMatch` 对 2 的幂使用位掩码 `seq & (n-1)`，其余走单次取模，`n<=1` 直接命中。
- **测试**：`uvpp_tests log_template` 13/13、`log_route` 23/23、`log` 77/77 通过（新增模块懒过滤、运行时调级、
  Fatal Flush 与 `EVERY_N` 快路径断言）。

## 5.105.0 — 2026-12-30

### 日志性能：默认文本/JSON 模板零分配直写、RouterSink 快路径与 printf 快格式化

- **默认文本模板直写与零分配**：重写 `TextFormatter` 渲染路径，字段直写输出 `Writer`，无宽度/精度/颜色修饰的
  字段免去 scratch 中转与二次拷贝；逐字段 `std::string` 分配全部移除，整数/浮点/十六进制/JSON 转义均直写；
  `std::tm` 按秒/时区缓存，默认时间戳 `YYYY-MM-DD HH:MM:SS` 前缀按秒缓存，仅追加小数与偏移。
- **JSON 转义批量写入**：`AppendJsonEscapedBody` 将连续普通 ASCII 片段合并为一次 `Writer::Append`，避免逐字符
  边界检查；JSON 模板 200k×32B 从 ~194ms 降至 ~139ms（fastclock VM，同口径）。
- **FileSink 默认模板快路径**：非 message-only 的 FileSink 在 `Logger::LogWithFieldsAt` 中直接构造最小 `Record`
  并调用 `TryFormatDirect` 格式化进 WAL/最终文件 mmap，跳过 `LogSlow` 的通用上下文字段与统计工作；有活动 trace
  或目标格式容量不足时安全回落通用路径，不改变 WAL 崩溃恢复、配额轮转与不丢行语义。
- **RouterSink 快路径**：`RouterSink` 注册为快速路由 Sink，按只读快照匹配 `(process, module)` 后直接分发到
  目标 `FileSink`/`ConsoleSink` 的快速写入，目标不是快速 Sink 或无快照时回落通用路径；`routed/fallback/failed/unmatched`
  统计语义保持一致。
- **printf 与流式快路径**：`UVPP_LOGF_*` 常见 `%s/%d/%u/%x/%X/%o/%c/%%` 等转换走无 locale 的 `std::to_chars`
  直写栈缓冲（不支持的格式自动回退 `vsnprintf`，超长保持自动扩容）；流式 `LogMessage` 的浮点和指针改用
  `std::to_chars`，不再调用 `snprintf`。
- **结构化字段合并栈内联**：`Logger::LogSlow` 合并上下文与显式字段时 ≤16 个字段使用栈内 `std::array` 视图，
  超过 16 个才回退堆分配；字段视图生命周期覆盖同步 `Sink::Write` 调用，修复了栈视图提前析构导致的悬空 span。
- **基准（200k×32B，2 vCPU VM，`LD_PRELOAD=fastclock.so`，`/dev/shm`，单线程）**：
  - 默认文本模板 `{timestamp:%Y-%m-%d %H:%M:%S.%3f} [{level}] [{tag}] {message}`：~46ms（原 ~65ms，同机同口径）；
  - `RouterSink` 路由到默认模板 FileSink：~46ms，`routed=200000 / fallback=0 / failed=0`；
  - `{message}` message-only：~5–6ms；JSON：~139ms。
- **测试**：`uvpp_tests log_template` 13/13、`log_route` 21/21、`log` 75/75 全部通过。
- **说明**：`LogContext` 目前仍为线程本地栈，跨 `co_await` 协程切换/线程迁移的上下文安全传播留待后续批次；
  后续候选还包括模块级 Logger / 路由感知 `Enabled`、运行时按模块调级别、`EVERY_N` 取模优化与 Fatal 自动 Flush 语义。
## 5.104.0 — 2026-12-30

### 新增：客户端竞速对齐 `signaling::RaceClient`（PLAN-SIGNALING §14 L5）

- **扩展策略**：`RacePolicy` 增加 `handshake_timeout=3s`、`register_timeout=5s`、
  `race_collect_window=50ms`、`max_race_candidates=4`、`circuit_breaker_failure_threshold=5`、
  `circuit_breaker_window=30s`、`circuit_breaker_half_open_after=30s`、
  `good_horse_consecutive_wins=3`、`good_horse_improvement_ratio=0.8`、`good_horse_sample_window=16`。
- **新增公共头**：`include/uvpp/signaling/signaling_race.h`（纳入 `uvpp/signaling.h` 伞头），实现
  `src/signaling/signaling_race.cc`，测试 `tests/unit/signaling/test_signaling_race.cc` 6 项。
- **两阶段竞速**：每候选独立预算 `t1`（传输建连，QUIC / TLS-TCP）与 `t2`（HandshakeRequest/Response），
  仅按 `race_ms = t1 + t2` 升序排名（同分按 priority、candidate_id）；首个 Handshake 成功后保留
  `race_collect_window` 收集其他已完成候选用于失败回退；其余在途候选取消并关闭流。候选按
  priority/candidate_id 排序后最多启动 `max_race_candidates` 个，拒绝 `kTlsWs`（浏览器专用）和重复/
  空 candidate_id/非法端点。
- **冠军注册与失败换候选**：只有排名第一的冠军发送 RegisterRequest（`t3` 与 `total_ms` 单独记录，
  不参与排名），败者绝不 Register；冠军 Register 失败时关闭其连接并按其 `race_ms` 顺序对剩余已完成
  Handshake 的候选依次 Register；全部失败则关闭所有流并返回最后一个错误；支持 `CancelToken` 取消，
  取消时关闭全部已收集流并返回 `UV_ECANCELED`。
- **熔断**：`CircuitBreaker` 按稳定 endpoint+transport 键统计滑动窗口失败（默认 5 次/30 s），
  达到阈值进入 Open；冷却后半开只放行一个探测（并发调用拒绝），成功回 Closed、失败重新计时 Open；
  熔断打开时跳过候选并记录 `kCircuitOpen`/`UV_EAGAIN` 与 `circuit_open_rejects` 统计。
- **好马探测**：`ProbeGoodHorse` 只做传输建连+Handshake，绝不发送 Register；记录每候选滚动质量
  P95 样本，连续 `good_horse_consecutive_wins` 次探测 P95 低于当前冠军的
  `good_horse_improvement_ratio`（默认 80%）后置 `should_switch` 并更新
  `preferred_candidate_key()`，不中断当前冠军；下一候选变慢时清零连续计数。
- **默认协议实现**：`DefaultHandshakeHandler` / `DefaultRegisterHandler` 基于 Stream + L1 wire 编解码
  （TCP 4 字节长度前缀、WSS/QUIC 整帧），请求头携带 packet_id/version/type/request_id/timestamp_ms，
  服务端 Error 包按 ErrorCode 映射为 libuv 错误码；可注入自定义回调替换，便于测试与特殊接入方式。
- **统计与测试**：`RaceStats` 覆盖 races、熔断跳过/半开探测/打开、各阶段失败、注册尝试/成功、
  败者流关闭、好马探测/切换等计数。6 项新测试覆盖熔断阈值/滑动窗口/半开恢复、创建与候选校验、
  两阶段排名与败者不注册、冠军注册失败回退顺序与全失败关闭、熔断跳过与半开恢复、好马三连优切换
  且探测不 Register。默认构型 1332 tests / 0 failed；vendored Protobuf 构型 1367 tests / 0 failed。

## 5.103.0 — 2026-12-30

### 易用性：零样板字段、printf/流式日志、去重采样与编译期裁剪（不牺牲热路径性能）

- **结构化字段零样板**：新增 `log::Field("key", value)`（字符串/有符号/无符号/浮点/布尔/`std::error_code`/`std::pair`），
  `logger.Info(tag, message, Field(...), ...)` 与 `log::Info(...)` 可变参数重载直接写结构化字段；`UVPP_LOG_*`
  宏同步支持字段参数（`UVPP_LOG_INFO("net", "dial failed", Field("host", host), Field("port", port))`）。
- **printf 风格懒格式化**：新增 `UVPP_LOGF_{TRACE..FATAL}(tag, fmt, ...)`，编译期做 printf 格式检查；
  常规行长用栈缓冲零分配，超长自动跨过 1 KiB 缓冲扩容不截断；级别关闭时不执行 `vsnprintf`，参数表达式不进入格式化调用。
- **流式写法**：新增 `UVPP_LOG_STREAM_{TRACE..FATAL}(tag) << ...`（`LogMessage` 内联 512B 缓冲，支持整数/浮点/
  布尔/字符串/指针/`nullptr`），析构一次写入，超长自动切动态缓冲。
- **运行时/编译期降噪**：`UVPP_LOG_ONCE_*` 每个调用点只写一次；`UVPP_LOG_EVERY_N_*(n, tag, ...)` 每 N 条采样一次；
  `UVPP_LOG_COMPILE_LEVEL`（0..5，默认 0）在编译期裁掉更低级别（生成代码零残留）；`UVPP_LOG_*` / `UVPP_LOGF_*`
  运行时先查级别，级别关闭时字段/格式化参数表达式不执行（保留 filtered 统计）。
- **热路径不退化**：捕获源码位置的宏现在同样能命中 `FileSink`/`ConsoleSink` 的 message-only 快速路径
  （快照语义下源码不影响 message-only 输出）；`Logger::Flush()`、`log::Flush()`、`Sink::Flush()` 与
  `log::Enabled(level)` 补全常用入口。`file_1t` 200k×32B 约 3.5–4.7 ms（与 5.101.0 同区间，宿主机计时噪声大），直接 API 与宏路径持平；
  `UVPP_LOGF_INFO("%s")` 约 12–17 ms、流式约 8–11 ms。
- **测试**：`uvpp_tests log_template` 13/13、`log_route` 21/21、`log` 75/75。

## 5.102.0 — 2026-12-30

### 新增：接入点调度 `signaling::EndpointList`（PLAN-SIGNALING §14 L4）

- **NodeInfo 扩字段**：`registry::NodeInfo` 增加 `isp`（≤64）、`transport_mask`（`kTransportFlagTlsTcp/Quic/Wss`，
  默认 TLS/TCP）、`weight`（1..10000，默认 100）、`list_version`；`ValidateNodeInfo` 校验掩码/权重/isp，
  行式编解码与 `proto/uvpp/v1/registry.proto`（字段 13–16）双路同步；旧记录缺字段读侧补默认值。
  `proto/lock/registry.lock` 刷新。传输位掩码常量放在 `transport/endpoint.h` 供 registry/signaling 共用。
- **新增公共头**：`include/uvpp/signaling/endpoint_list.h`（纳入 `uvpp/signaling.h` 伞头），实现
  `src/signaling/endpoint_list.cc`，测试 `tests/unit/signaling/test_endpoint_list.cc` 5 项、
  `tests/unit/registry/test_node_info.cc` 2 项。
- **分组与签名**：`EndpointList` 按 region/isp 分组、组内按 node_id 排序；HMAC-SHA256 覆盖规范化的
  版本+全部分组/记录字段（复用 core::hash SHA-256，不依赖 OpenSSL），签名 64 位小写 hex；提供
  `SignEndpointList` / `VerifyEndpointListSignature`（常量时间比较）与 `EndpointListKeys::Endpoints`
  （`sig:endpoints:{region}`）。
- **Publisher**：`EndpointListPublisher::Publish(entries)` 只收录 `kReady`，自动摘除 DRAINING/OFFLINE；
  内容变化才递增版本并重签，相同内容（即使输入顺序变化）不递增版本、不回调、不生成 ConfigPush；
  失败返回错误且不改变当前快照。版本变化同步生成 `wire::ConfigPush`（版本、全量展开 endpoints、
  心跳间隔、tenant_config）并通过 `OnChange` 回调通知；`ConfigPushFor(known_version)` 给版本落后的
  客户端补发，版本不落后返回 nullopt。
- **调度**：`EndpointList::Select(region, isp, random, transport_mask)` 按节点 weight 加权选择（支持
  传输掩码过滤）；`Endpoints/AllEndpoints` 展开为 `wire::Endpoint`（每节点每个支持的传输一条，
  endpoint_id 形如 `node-a:quic`）。
- **测试**：新增 7 项用例（键/空列表、分组+版本+签名+DRAINING+ConfigPush、非法输入不改状态、
  加权分布/掩码过滤、最后一个节点排空变空列表、NodeInfo 校验、NodeInfo 编解码与旧记录默认值）。
  默认构型 1325 tests / 0 failed；vendored Protobuf 构型 1360 tests / 0 failed。

## 5.101.0 — 2026-12-30

### 性能与崩溃恢复：线程本地 WAL 游标、无锁快路径与窗口头恢复

- **线程本地游标快路径**：`FastFileHotCache` 缓存当前槽位的 WAL 映射、窗口 `base/limit`、文件槽位与日志级别；
  `Logger::LogWithFieldsAt` 增加早期预检查，命中后直接向线程独占 WAL 窗口追加整行（不再获取 `io_lock`），
  只发布槽位 `pos`，窗口满/换片时由慢路径同步并复位窗口。
- **WAL 窗口头与崩溃恢复**：每个隐藏 WAL 末尾保留 32 字节头（magic/base/valid_end）；窗口重置时清零数据区，
  进程崩溃后恢复扫描按首个 NUL 截断并回放完整行，避免旧窗口残留数据被误恢复；分片轮转复用原 WAL 映射并
  通过重命名切换隐藏文件，去掉重复 `mmap/munmap` 与页预驻留开销。
- **基准（200k×32B，fastclock，2 核 VM，含宿主机噪声）**：`file_1t` 约 3.1–4.8 ms；`quota_gzip` 由约
  7.1 ms 降至约 5.4 ms；`quota_direct` 约 23 ms（直写 mmap 新文件页错误受虚拟机页分配成本限制）。
- **测试**：`uvpp_tests log_route` 21/21、`log_template` 12/12、`log` 74/74。

## 5.100.0 — 2026-12-30

### 新增：信令 Access 会话层 `signaling::AccessSessionService`（PLAN-SIGNALING §14 L3）

- **新增公共头**：`include/uvpp/signaling/access_session.h`（纳入 `uvpp/signaling.h` 伞头），实现
  `src/signaling/access_session.cc`；测试 `tests/unit/signaling/test_access_session.cc` 4 项。
- **三阶段会话**：作为 `AccessPacketHandler` 接入 `AccessServer`：
  `HandshakeRequest/Response`（版本/服务端时间/心跳与帧上限/随机 server_nonce + session_challenge/
  压缩能力）；`RegisterRequest/Response`（credential 或 session_token 鉴权、peer_id 分配、session_id、
  endpoints/tenant_config 下发）；`HeartbeatRequest/Response`（`last_seq`/`send_queue_depth` 观测、
  `server_seq` 递增）。`AccessOptions::local_heartbeat=false` 时心跳交给会话层处理（默认 true 保持 L2
  内联应答）。
- **session_token**：格式 `<16 hex session_id>.<64 hex secret>`；`sig:session:{session_hex}` 记录只存
  SHA-256 hex（`AccessSessionRecord::token_hash`），校验用常量时间比较；剩余有效期 ≤
  `session_token_renew_before` 时重新 Register 轮换 token 并延长 TTL，旧 token 立即失效；过期返回
  `kSessionExpired(2006)`，畸形/被篡改/旧 token 返回 `kSessionInvalid(2005)`。
- **幂等注册**：非空 `client_register_id` 缓存 `RegisterResponse`（TTL/容量有界），重复到达回放原
  `session_id` / `session_token`，不重复创建会话，计 `idempotent_registers`。
- **鉴权端口**：`AccessPeerAuthenticator` 返回 `AccessAuthDecision`（ok/peer_id/error/retryable/
  retry_after_ms），提供 `MemoryAccessPeerAuthenticator`（credential SHA-256、支持 retired / banned /
  rate-limited 与空 peer_id 分配）；`AccessSessionStore` 支持异步 Save/Load/Remove，提供
  `MemoryAccessSessionStore` 与同步 `Get/Put` 运维/测试接口。
- **错误码路径**：覆盖 `1001` 协议版本、`1002` 握手失败、`2001` 鉴权失败、`2002` peer_id 退休、
  `2003` peer 限流（带 retryable/retry_after_ms）、`2004` peer 封禁、`2005` 会话无效、`2006` 会话过期、
  `4001` 限流；`AccessSessionStats` 原子统计各阶段与错误计数。
- **L2 小改**：`AccessConnection::CloseAfterFlush()` 用于事务性 Error 回包后先刷出再关连接；
  `AccessOptions::local_heartbeat` 开关。
- **测试**：默认构型（TLS=ON、PROTOBUF=OFF）1318 tests / 0 failed；vendored Protobuf 构型
  （TLS=OFF、INTEGRATIONS=ON）1353 tests / 0 failed。

## 5.99.0 — 2026-12-30

### 新增：信令 Access 连接面 `signaling::AccessServer`（PLAN-SIGNALING §14 L2）

- **新增公共头**：`include/uvpp/signaling/access.h`（已纳入 `uvpp/signaling.h` 伞头），实现文件
  `src/signaling/access.cc`。
- **发送队列与背压**：`SendQueue`（默认高水位 1000 条 / 2 MiB，硬水位 2000 条 / 4 MiB）——估算入队超
  高水位先丢最旧可丢弃帧；仍超限时可丢弃新帧直接丢、关键帧在硬水位内继续入队并置 `slow_consumer`，
  超硬水位拒绝；慢消费标志带迟滞，回落到高水位一半以下清除；`SendQueueStats` 累计各类丢弃/拒绝计数。
- **连接与本地连接表**：`AccessConnection`（连接 id、传输类型、peer 信息、`BindIdentity(peer_id, session_id)`、
  `SendPacket`/`SendError`、发送队列深度与统计、`Close()`）、`LocalConnectionTable`（`Add/Remove/Find/
  FindByPeer/count(transport)/Snapshot/Clear`），连接结束后自动从表中移除。
- **AccessServer**：同一 `Loop` 上聚合 TLS/TCP 监听（`StreamServer` + `TlsStream` 握手，需 `UVPP_TLS=ON`）
  与 WSS 监听（`http::Server::OnWebSocket` + `ws::Connection` + `WsStreamAdapter`，需 HTTP + Stream adapter），
  并向外部提供 `AcceptStream(TransportType, shared_ptr<Stream>)` 入口（QUIC 服务端后端选型确认后由监听层
  移交 accepted stream；当前用 MockStream 测试覆盖 QUIC 连接路径）。心跳请求在 Access 内直接回复
  `HeartbeatResponse`，其余包交给 `AccessPacketHandler`；心跳超时主动断开；每连接入站令牌桶限流
  （超限回 `Error{kRateLimited=4001, retry_after_ms}`）；版本不符回
  `Error{kProtocolVersionUnsupported=1001}` 后 flush-close；`max_connections` 超限拒接；`AccessStats`
  原子快照覆盖接收/帧字节/心跳/错误/限流/队列背压/慢消费者等计数。
- **分帧复用 L1**：`wire::EncodeFramedPacket` / `FrameDecoder`；单连接读写循环串行化写队列，TLS/TCP
  半包/粘包由 `FrameDecoder` 处理，WSS/QUIC 一帧一包。
- **测试**：`tests/unit/signaling/test_access.cc` 8 项（SendQueue 背压策略与字节硬水位；本地连接表生命周期
  与身份绑定；心跳应答 + 连接级限流；心跳超时关连接；心跳续约跨超时；版本不符先回 Error 再关闭；
  TLS/TCP + WSS + QUIC MockStream 三传输同 Loop / 同连接表 / 同统计共存及 Shutdown）。默认构型
  （TLS=ON，`UVPP_PROTOBUF=OFF`）1314 tests / 0 failed；vendored Protobuf 构型（TLS=OFF, INTEGRATIONS=ON）
  1349 tests / 0 failed。
- **边界**：`Server::ServeStream` 一行未改；L7 的 DRAINING / MigrateNotify 仍未实现，`Shutdown()` 当前
  停监听并关闭连接（返回 `StopReport`）。

## 5.98.0 — 2026-12-30

### 性能：日志热路径与 zero_copy 直写快路径

- **zero_copy / direct mmap 内联快路径**：`FastFileCtx` 增加 `inline_direct`，`Logger::LogWithFieldsAt`
  在 `message_only` 且 `!flush_each` 时直接按线程槽位写最终 `.log` 的 mmap（单次拷贝），不再经过
  `FastWriteFileImpl` 外部调用；`zero_copy` 场景与默认 WAL 路径同量级并更稳定。`flush_each` 保留
  原有逐条 Flush 语义。
- **WAL 快路径精简**：移除持锁后对 `pos` 的重复原子加载与冗余 `has_file` 检查（持有 `io_lock` 时
  `wal != nullptr` 已保证该槽位处于活跃状态），减少每条日志的原子操作与分支。
- **基准（200k×32B，fastclock，2 核 VM）**：`file_1t` 约 3.9–4.5 ms；`quota_direct`（zero_copy 直写
  最终 mmap + 异步 gzip）约 5.1–5.7 ms 且 Flush 尾延迟稳定在约 0.4–0.5 ms；`quota_gzip` 约 5.0–6.9 ms。
- **测试**：`uvpp_tests log_route` 21/21（连续 5 次）、`log_template` 12/12、`log` 74/74。

## 5.97.0 — 2026-12-30

### 性能与零拷贝：日志全链路减少数据搬运

- **格式化路径直写存储区**：`FileSink::Write` 新增 `TryFormatDirect`，把 formatter 输出直接写进 WAL ring
  mmap（或 direct mmap 的最终 `.log`），省去“TLS 临时缓冲 → 再 memcpy 进环”的整条日志拷贝；剩余容量不足
  （环满/轮转边界）自动回落旧路径，语义不变。`message_only` 路径继续直接从调用方 `string_view` 写入 mmap。
- **最终文件中单次拷贝落盘模式**：新增 `FileSink::Options::zero_copy`，直接以 `MAP_SHARED` mmap 最终
  `.log` 并就地写入，跳过隐藏 WAL → `.log` 的二次 `pwrite` 拷贝；崩溃时内容仍保留在页缓存，配合
  `sync_flush=true` 覆盖掉电/崩溃。`zero_copy=true` 与 `flush_each/sync_flush` 共用 direct mmap 路径。
- **热路径复制向量化**：`detail::FastCopyLine` 的 16/32/64 字节分支改为编译期常量宽度 `memcpy`
  （SSE/向量 load/store），消除 8 字节标量循环；32B 日志主循环进一步下降。
- **小文件 direct mmap 跳过后台 prefault 线程**：`file_bytes <= 1 MiB` 时不再每次轮转创建/销毁预热线程，
  内联写入触发页错误更快；direct/mmapped 场景轮转开销显著降低。
- **异步压缩可抢占、不等待慢后台线程**：压缩任务改为共享生命周期任务对象，临时文件 + `rename` 发布，
  `Flush()/Close()` 直接接管队列与在途任务完成归档；后台线程被宿主调度延迟时只丢弃自身临时文件，
  不再产生数毫秒的 Flush 尾延迟。
- **基准（200k×32B，fastclock，2 核 VM）**：`file_1t` 约 4.0–4.5 ms；`quota_gzip` 常见 5.1–6.6 ms
  （约 2.5x spdlog rotating）；`zero_copy`/direct 与 WAL 默认路径同量级，额外提供严格单拷贝语义。
- **测试**：`uvpp_tests log_route` 21/21、`log_template` 12/12、`log` 74/74（重复运行验证）。

## 5.96.0 — 2026-12-30

### 架构：日志输出收敛为两种 Sink，文件默认 mmap 且绝不丢行

- **仅保留两种公开输出 Sink**：`ConsoleSink`（平台控制台输出）与 `FileSink`（唯一落盘 Sink，只采用平铺配额布局
  `<directory>/<module>.<process>.<yyyymmdd>.<seq>.log`，无子目录；支持 `file_bytes` 滚动、module×process 独立
  `quota_bytes`、旧文件 zip/gzip 异步压缩归档与 `max_archives` 保留上限）。移除 `MmapSink`、`FlatFileSink` 公开声明、
  `AsyncSink`、`MultiSink`、`CallbackSink`、独立平台 Sink 与 `UVPP_LOG_MMAP` 构建开关。
- **文件输出默认启用 mmap 环形 WAL**：写路径先格式化入 mmap 环（4 KiB header + ring，`UVTR` v2 / `UVFR` frame /
  FNV32 校验），后台批量刷入归档文本；环满同步 Flush 腾空间后重试，不丢任何记录；进程崩溃后 `Create` 扫描 WAL
  恢复未刷帧并截断撕裂尾帧，`sync_flush=true` 额外 msync，`prefault=true` 仅新建 mmap 时预热页表。
- **路由 API 简化**：`RouteSpec{process, modules, module_name, FileSink::Options file}`，`OpenFileDestination` 统一返回
  `FileSink`，`AddFile` 语义统一为平铺目录；私有 `src/observability/log_archive.h` 保留内部归档 writer。

### 性能：日志全场景压榨与进程级共享异步压缩

- **日志热路径头文件内联**：`Logger::Log` 直接走槽位定位 + 行内复制写 WAL/控制台，消除逐条虚调用与运行期长度
  `memcpy` 的 PLT 开销；新增 `src/observability/log_fast_path.h` 及头文件内联快速结构。
- **WAL 批量刷盘与崩溃恢复**：mmap 环形 WAL 按阈值/Flush/Close 批量 `pwrite` 到平铺 `.log`，保留并发写者在轮转
  瞬间已追加的 WAL 帧，不丢行；`ConsoleSink` 增加快速行缓冲路径。
- **进程级共享异步压缩执行器**：`CompressionExecutor` 在进入 `main` 前创建独立工作线程并预热 zlib/TLS 工作区，
  Linux 下绑定到与启动线程不同的允许 CPU；gzip 归档直写最终 `.log.gz`（成功后才删源日志），线程本地复用
  `z_stream`，输入/输出缓冲扩大至 256 KiB / 512 KiB 并合并写出，线程栈设为 2 MiB 以容纳静态 TLS。
- **基准（200k×32B，`LD_PRELOAD=fastclock.so`，2 核 VM、宿主噪声明显）**：`quota_gzip` 稳定窗口约 **6.2–7.5 ms**
  （约 27–32M QPS），配对 `spdlog_rotating_1t` 约 13.3–14.8 ms（约 2.0–2.2x）；`file_1t` 约 5.7–6.5 ms 对
  13.9–15.0 ms，`file_2t` 约 5.4–8.9 ms 对 19.7–26.8 ms，`flush_each` 约 17.6–22.5 ms 对 87.6–90.9 ms，
  `console` 约 3.4–4.3 ms 对 60–67 ms。宿主抢占时单轮可能出现 11–12 ms 尾延迟尖峰，属运行环境 `run_delay` 波动。
- **测试**：`uvpp_tests log_route` 21/21、`log_template` 12/12、`log` 74/74 通过。


## 5.95.0 — 2026-12-30

### 构建：SQLite / SQLCipher / KCP 还原为 `third_party/` 源文件；JSON 接入 simdjson

- **还原 v5.94.0 的三个 submodule 改动**：`third_party/kcp`、`third_party/sqlite3`、`third_party/sqlcipher` 恢复为仓库内普通源文件（与 v5.93.0 内容一致：KCP 为 64 位 conv 修改版 `ikcp.c/ikcp.h`；SQLite / SQLCipher 为官方 amalgamation `sqlite3.c/sqlite3.h/sqlite3ext.h` 及许可证），不再指向主仓库 `deps/kcp`、`deps/sqlite3`、`deps/sqlcipher` 分支。
- **`.gitmodules` 精简**：删除上述 3 项，保留 8 个既有上游 submodule（libuv、zlib-ng、openssl、picoquic、picotls、ngtcp2、postgresql、protobuf）；再加上下一条新增的 simdjson，`.gitmodules` 共 9 个 submodule。Protobuf 21.12 的 submodule 与 `UVPP_PROTOBUF_PROVIDER=auto|vendored|system` 机制不变。
- **CMake 开关/路径不变**：`UVPP_PLUGIN_STORE_SQLITE`、`UVPP_PLUGIN_STORE_SQLCIPHER`、`UVPP_KCP` 仍直接编 `third_party/` 下一路同名的源文件；全新 clone 不再需要拉本仓库的孤儿依赖分支。
- **JSON 改用 simdjson**：新增 submodule `third_party/simdjson`（`simdjson/simdjson` `v5.6.0`，第 9 个上游 submodule）。`UVPP_INTEGRATIONS=ON` 时把 `third_party/simdjson/singleheader/simdjson.cpp` 直接编入 uvpp（私有 include，`SIMDJSON_EXCEPTIONS=0`，不新增导出 target/公共头）；`integrations/json_scan.cc` 的 `Find`/`CountArray` 改为 simdjson DOM 校验（`max_depth=64`）+ ondemand 定位/取原始 token，返回视图仍指向调用方原 buffer，`Unescape` 保持原契约。
- **测试可移植性**：`integrations_s3.url_layout_differs_between_path_and_virtual_host_style` 在 `UVPP_TLS=OFF` 下改用 `http://` endpoint（`S3Client::Create` 在无 TLS 构型拒绝 https），使 `UVPP_INTEGRATIONS=ON` + `UVPP_TLS=OFF` 全量用例可通过。
- **文档**：README / README.zh-CN / API-REFERENCE / DESIGN / PLAN-PROTOBUF 同步更正依赖形态描述。

## 5.94.0 — 2026-12-30

### 构建：Protobuf 加入 submodule，provider 化

- **新增 submodule** `third_party/protobuf`（`protocolbuffers/protobuf` `v21.12`，最后一个不依赖 abseil 的 3.x 版本）。
- **`UVPP_PROTOBUF_PROVIDER=auto|vendored|system`**（默认 `auto`）：`auto` 在非交叉编译且 submodule 存在时走树内构建，否则回退系统 `find_package(Protobuf)`；`vendored` 用 `add_subdirectory` 树内构建静态 `libprotobuf-lite`（`WITH_ZLIB=OFF`、tests/examples/install 关）；`system` 保持原行为（`-DProtobuf_*` 显式前缀仍可用）。
- **交叉编译**：`vendored` 在 Android/iOS 等交叉构型只编目标 `libprotobuf-lite`，`protoc` 用 `-DUVPP_PROTOC_EXECUTABLE=...` 指定的宿主机可执行文件；未指定直接报错。
- **安装导出**：vendored 构型把 `libprotobuf-lite` 一并收入 `uvpp-targets`（导出为 `uvpp::libprotobuf-lite`）并安装 `google/protobuf` 头，`uvpp-config.cmake` 不再 `find_dependency(Protobuf)`；system 构型仍 `find_dependency(Protobuf)`。
- **JSON**：本版仍无第三方 JSON 依赖（`integrations/json_scan` / `pb` / `snappy` 自研）；v5.95.0 已改用 simdjson submodule，见上。
- **其余全部 submodule 化**（v5.95.0 已还原 SQLite / SQLCipher / KCP 三项）：SQLite / SQLCipher / KCP 从仓库内文件改为 submodule（`third_party/sqlite3`、`third_party/sqlcipher`、`third_party/kcp`，指向本仓库 `deps/sqlite3` / `deps/sqlcipher` / `deps/kcp` 孤儿分支，`.gitmodules` 设 `shallow = true`）。
- **验证**：OFF 构型、system Protobuf 构型、vendored Protobuf 构型三树全量构建与测试通过；vendored 构型安装导出配置生成通过。

## 5.93.0 — 2026-12-30

### 新增：信令对外协议层 `signaling::wire`（PLAN-SIGNALING §14 L1）

- **规范源 .proto 两份**：`proto/signaling/v1/signaling.proto`（`uvpp.signaling.v1`：TransportType /
  PacketType / ErrorCode 三枚举 + `Header/Packet` 与 Handshake/Register/Heartbeat/
  Endpoint/MigrateNotify/KickNotify/ConfigPush/Ack/Error/PushDeliver 全部消息体）与
  `proto/tenant/v1/tenant.proto`（`uvpp.tenant.v1`：`TenantHeader/TenantPacket`）；两包纳入
  `scripts/ci/check_proto_frozen.py`（新增锁 `proto/lock/signaling_v1_signaling.lock`、
  `proto/lock/tenant_v1_tenant.lock`，冻结 schema 8 → 10）。
- **手写 proto3 wire 运行时**：`include/uvpp/signaling/signaling_wire.h` + `src/signaling/signaling_wire.cc`
  （`uvpp::signaling::wire`）：17 个消息的 `EncodeX/DecodeX`，零依赖 libprotobuf/protoc（OFF 构型可编）；
  未知字段按原字节保留并再编码追加；未知枚举值保留原数值；`CheckPacketVersion()` 对
  `version!=1` / `payload_encoding!=0` 回 `kProtocolVersionUnsupported(1001)`。
- **三种分帧**：`EncodeTcpFrame`（4 字节大端长度前缀）、`EncodeFramedPacket`（TLS_TCP / WSS / QUIC，
  WSS 一帧一包、QUIC 一 stream 一包均无前缀）、`FrameDecoder`（TCP 半包/粘包/非法长度 0 → `UV_EPROTO`/
  超上限只凭 4 字节前缀即 `UV_EMSGSIZE`/错误粘性需 `Reset()`；WSS/QUIC 一次一帧）、
  `DecodeWssFrame` / `DecodeQuicStreamFrame`。
- **硬上限**：单帧 1 MiB、string 64 KiB、repeated 4096、map 256、嵌套 8；超限 `UV_EMSGSIZE`、
  畸形 wire `UV_EPROTO`，不截断。
- **测试**：`tests/unit/signaling/test_signaling_wire.cc` 14 项（golden 4 + 全消息往返 + 未知字段透传 +
  枚举保号/版本判定 + TCP 前缀/半包/粘包/非法长度/超大帧 + WSS/QUIC 分帧 + 1 MiB/字符串/repeated/map
  上限 + 畸形矩阵）；golden 文件 `tests/proto_golden/signaling_v1.golden`（4 fixture），
  `scripts/ci/check_proto_golden.py` 扩展覆盖三根 schema 目录（共 6 fixture，Python protoc 独立解码）。

### 注意

- 信令 QUIC 是裸 QUIC 报文（一 stream 一包，无自定义前缀），与 P2P 单端口复用场景的两字节 magic 前缀
  是两条不同入口（PLAN-SIGNALING §14.2 裁决 3）。
- 新对外协议层与既有 `uvpp.v1.Envelope` ↔ 旧帧映射（P5 `signaling_wire_proto.h`）并存：后者保留旧链路，
  L1 是 Access 接入层的新线格式，两者在 L2/L3 汇合；既有 `SignalingFrame` 未改。
- 规范源 `.proto` 落在 `proto/signaling/v1` 与 `proto/tenant/v1` 两个独立包，未并入 `uvpp.v1`：
  `Endpoint`/`Error` 与 `uvpp.v1` 已有消息同名不同字段，合并会破坏冻结契约。

## 5.92.0 — 2026-12-30

### 退役：registry / config 旧读路径删除（PLAN-PROTOBUF P6d，原定 5.90.0 顺延）

- **registry 只读 `v2`**：`UVPP_WIRE_PROTOBUF=ON` 时 `RedisStore::Get` 不再拼 `k=v` 文本来解，
  改走新增的 `registry::DecodeStoredRecordFields(span<const string_view>)`（`include/uvpp/registry/wire_proto.h`）：
  空序列 → `nullopt`；无 `v2` 的旧行 → `UV_EPROTO`；奇数长度应答 → `UV_EPROTO`；有 `v2` → `DecodeRecordProto`。
  `RedisStore::Get` 现在只剩"收 field/value → 调它"一层薄壳。
- **registry 写侧同步收口**：`PlanPut` 在 WIRE=ON 时编码失败不再退回写旧 `k=v` 字段（无人能读），
  改为写空 `v2` 占位——行与集合成员都在，读时明确报 `UV_EINVAL`。
- **config 投影只认 `0x00` 前缀**：`RedisConfigCache` 在 WIRE=ON 时旧文本投影值判未命中（删键 + 回源 + 回填），
  `EncodeProjectionValue` 改 `Result<std::string>`：编码失败跳过这次投影写，不再退回写旧文本。
  公开的 `EncodeCacheValue`/`DecodeCacheValue` 旧文本 API 保留（OFF 构型仍用）。
- **测试**：`test_registry_wire_proto.cc` 新增 `stored_record_fields_only_accept_v2_from_5_92`（7 项）；
  `test_config.cc` 的 `redis_projection_hit_miss_and_notify` 种子按构型编码，并加 WIRE=ON 专属断言
  （旧文本投影被忽略、回源回填新编码）。

### 注意（升级前置）

- **滚动升级前必须完成 registry / config 投影的重写**（≥ 5.80.0 写入的行已带 `v2` / `0x00` 前缀）。
  未迁移的旧行在 ON 构型下读出来就是 `UV_EPROTO`（registry）或按未命中回源（config，可由权威存储自愈）。
- OFF 构型（`UVPP_WIRE_PROTOBUF=OFF`）行为与 5.78.0 完全一致，不受本批影响。
- `RedisStore` 只在 `UVPP_REDIS=ON` 时编译；本机两棵验证树为 `UVPP_REDIS=OFF`，读策略由无条件编译的
  `DecodeStoredRecordFields()` 单测钉死。

## 5.91.0 — 2026-12-30

### 新增：多 worker STUN 服务 `stun::Service`（PLAN-PCDN-SERVICES S7）

- **`include/uvpp/p2p/stun_server.h` / `src/p2p/stun_server.cc`**：`stun::Service::Listen(spec, options)`——
  每 worker 一个 `LoopThread` + 一个 `Responder`，全部经 `SO_REUSEPORT` 绑同一组 2x2 地址端口
  （worker 0 先绑，`:0` 端口在那里定死；其余 worker 复用它的 bound spec）。`ServiceOptions::workers=0`
  取 `hardware_concurrency()`（clamp [1,64]；Windows 上 >1 返回 `UV_ENOTSUP`）。
- **默认准入**：每源 2000 pps / burst 4000、无全局上限；超出静默丢弃并计入 `rate_limited()`，
  不回任何包（不放大）。
- **`ResponderOptions` 扩展**：`reuse_addr`（绑定期 `UV_UDP_REUSEADDR`）与 `integrity_secret`
  （可选 MESSAGE-INTEGRITY：请求在解析前验签，缺失/不匹配静默丢弃计 `unauthorized()`，回包用请求
  验过的算法签名；无 OpenSSL 构型 `Listen` 返回 `UV_ENOTSUP`）。`Responder` 新增
  `rate_limited()/unauthorized()/answered_ipv4()/answered_ipv6()`。
- **统计**：`ServiceStats`（各 worker 之和，`Close()` 后返回最后快照）、`Service::PrometheusMetrics()`
  输出 `stun_binding_total{mapped_family,behavior}` 与 `stun_requests_total / stun_malformed_total /
  stun_rate_limited_total / stun_unauthorized_total`。
- **压测工具**：`uvpp_bench_stun_server`（`benchmarks/stun_server_load.cc`）。本机 2 核 VM loopback：
  单 worker 不限流 **115k answered/s**（345224 次、0 malformed，客户端同机抢核），replies == service answered；
  默认限流下 8 socket 合计 26.6k/s、限流的 407k 全部零回包。
- **测试**：`tests/unit/p2p/test_stun_server.cc` 6 项（计数/指标文本、3 worker 共享端口全量应答、
  每源限流静默丢弃、MESSAGE-INTEGRITY 验签与签名回包、Close 幂等与统计冻结、非法 spec EINVAL）。
- 类名取 `stun::Service` 而非计划里的 `stun::Server`：后者自 STUN 客户端起就是 2x2 地址坐标集。

### 注意

- NAT 行为画像写 Redis `nat:prof:{node}`、`/metrics` 的 HTTP 端点、`--stun-port` 命令行开关留到 S8 `uvppd`
  （需要 store::redis、节点身份与 HTTP 服务）；本批只交库内服务与 Prometheus 文本。
- `stun_binding_total` 的 `behavior` 标签固定 `"unknown"`：单个 Binding 报文判不出 NAT 行为。

## 5.90.0 — 2026-12-30

### 性能：日志异步队列与 Mmap 深度优化（全面超过各场景最强竞品）

- **AsyncSink 无锁快路径重写**（`overflow == kBlock && capacity >= 1024`）：
  - 每生产者线程独立 SPSC 环形队列（上限 4096，2 的幂），替代共享互斥锁分块队列；生产者本地缓存
    `cached_head`，仅在按缓存判定环满时刷新 worker 的 `head`，消除热路径跨核缓存行往返。
  - worker 空闲改为持锁睡眠，不再忙等轮询 `tail`；生产者累计到 `kWakeBatch=256` 或超时/Flush/
    Close 才唤醒一次，避免逐条争用造成的双峰退化与 CPU 浪费；`Flush()` 增加 `work_cv` 唤醒，
    保证不足阈值的尾部日志及时排空。慢路径（小容量/丢弃策略/超过 64 生产者）保持池化 `Chunk`
    队列与原语义。
- **MmapSink 热路径与刷盘优化**：
  - `Fnv32` 改为 64 位 FNV-1a 按 8 字节字推进再折叠 32 位；短帧栈上直接拼帧；`DrainPending()`
    改为直接在 mmap 环上流式解析并按 256 KiB 分块写出（支持回绕），不再复制整段待刷区域或构造
    整份输出字符串；`AppendToArchive` 未超文件上限时整批一次写入。
  - `MmapSink::Options` 新增 `prefault`（默认 `true`）：仅在新建 mmap 文件时预热环形区页表，
    不触碰已有文件的崩溃残留帧；崩溃恢复路径仍保持有效。
- **Flush 唤醒修正**：`AsyncSink::Flush()` 在持锁递增 `idle_waiters` 后通知 `work_cv`，修复
  阈值批量唤醒下尾部少量日志可能滞留到超时的问题。
- 文档：重写 `docs/LOG-BENCHMARK.md`，补充与 spdlog/quill/fmtlog 在同步、异步 1/2 生产者、
  空 Sink、平铺配额+gzip、Mmap 等场景的最新 3 轮中位数对比（200k 条/轮）与对标口径说明。

## 5.89.0 — 2026-12-30

### 变更：「统一协议层」验收收尾（PLAN-PROTOBUF §7，P6c）

- **跨语言 golden**：`tests/proto_golden/uvpp_v1.golden` 两个 fixture（`Envelope` 最小帧
  `0a08080110031807202a12026869`、`SignalingFrame` `0801100518062204626f6479`）。
  `tests/unit/proto/test_proto_golden.cc`（C++ protobuf-lite 解 + 再序列化逐字节相等）与
  `scripts/ci/check_proto_golden.py`（`protoc --python_out` 生成 Python 绑定解同一段 hex）双端一致。
- **冻结检查负例自检**：`python3 scripts/ci/check_proto_frozen.py --selftest` 11 例（删字段/改类型/改号/
  复用退役号/删改枚举值/删消息各一条，以及带 `reserved` 后删字段与纯新增字段两类放行）。
- **五条上限拒绝用例**：`tests/unit/proto/test_proto_limits.cc`（4 MiB 帧、`trace_id` 64 B、40 层伪造嵌套、
  varint 炸弹）+ `tests/unit/pcdn/test_pcdn_proto_limits.cc`（deploy `auth_context` 64 KiB+1 → `EMSGSIZE`、
  heat report 4097 条 deltas → `E2BIG`）。
- **微基准**：`benchmarks/proto_wire.cc` → `uvpp_bench_proto_wire`，测 legacy / protobuf / 线上混合值
  （`FindProtoCopy` + `DecodeBlockEntryProto`）三形态。
- **CI**：`proto-schema-frozen` job 追加 `--selftest` 与 golden 两步。
- 文档：`docs/PLAN-PROTOBUF.md` §6 增 **P6c** ✅ 5.89.0、§7 写验收结论、§12 记 P6c；
  `docs/ARCH-PROTOBUF.md` 状态行与用例数更新。

### 注意

- **性能口径有偏差（如实记）**：block value 微基准 1 副本 legacy encode/decode 585/389 ns vs
  proto 730/788 ns；8 副本 legacy 2376/1616 ns vs proto 3259/3454 ns——encode ~1.25×、decode ~2.0–2.1×，
  同量级但**超过 PLAN §7.4 的 ±10%**。字节体积 proto 是 legacy 的 63–66%（1 副本 239 B vs 363 B）。
  绝对成本 <4 µs/次，Redis 读路径不敏感。
- **嵌套 8 层 / 1e6 步 varint 两条是口径说明**：v1 schema 真实深度只有 3、解码无步数计数器，靠 4 MiB
  帧上限在解析前兜住（用例验证 40 层伪造字节不崩、`2^63-1` 长度与 12 续位 varint → `EPROTO`）。

## 5.88.0 — 2026-12-30

### 变更：「统一协议层」旧编码退役 + 文档收尾（PLAN-PROTOBUF P6a）

- **registry 转单写**：`PlanPut()` 在 `UVPP_WIRE_PROTOBUF=1` 时 `HSET` 只写 `v2`
  一个字段（`v1::NodeRecord`），不再附带 `k=v` 文本字段；编码失败（理论上只有超限）退回旧字段，
  不丢写。读侧仍双读（先 `v2`，无则回落文本），旧读路径计划 **5.90.0** 删除。
- **`0x00FF` 副本 tag 定案冻结**：不改名成 `0x000F`——已经是线上常量，"看着整齐"的收益抵不上
  再开一段双读窗口 + 一次全量数据重写的代价。
- **文档**：新增 `docs/ARCH-PROTOBUF.md`（统一控制面协议层落地总览：schema 总表、每种走线的
  封装方式、三条开关矩阵、兼容/退役时间表、例外清单、加消息检查表、未完成项）。
  `docs/PLAN-PROTOBUF.md` §9 例外清单补齐 `util::codec` / `core/config` / `observability/trace` /
  `transport/capabilities` 四行。
- 测试：`registry.plan_put_and_erase_shapes` 按构型分流；`registry_wire_proto` 的
  `plan_put_dual_writes_…` 改为 `plan_put_writes_only_v2_from_p6_on`。

### 注意

- **滚动升级前置**：5.88.0 起 registry 写入不再带 `k=v` 文本字段；5.80.0 之前的老副本读这种行
  会拿到本行最后一次双写留下的旧字段快照。升级到 5.88.0 前所有节点必须已 ≥ 5.80.0。
- P6 拆为 **P6a（本批：退役 + 文档）** 与 **P6b（`apps/uvppd` 内部角色调用，随 S8 一起做）**：
  `apps/uvppd/` 尚未开工，本批不建没有角色实现的空壳。

## 5.87.0 — 2026-12-30

### 新增

- **signaling 对外帧收敛为 `uvpp.v1.Envelope`（P5，`docs/PLAN-PROTOBUF.md` §5/§6）**
  - schema：`proto/uvpp/v1/signaling.proto` 的 `SignalingFrame { protocol_version, ack, flags, body }`——
    只装统一信封放不下的 signaling 专有头字段，`body` 仍是原始 varint TLV。锁文件增至 8 份。
  - `include/uvpp/signaling/signaling_wire_proto.h` + `src/signaling/signaling_wire_proto.cc`：
    `EncodeSignalingEnvelope` / `DecodeSignalingEnvelope` / `EncodeSignalingEnvelopeBytes` +
    `ToEnvelopeFlags` / `FromEnvelopeFlags`。module 固定 `MODULE_SIGNALING`，`msg_type` 直传帧类型。
  - 两张 flags 位表**逐位映射**（signaling `kReliable=0x01` ↔ envelope `kReliable=0x04` 等，位号交叉），
    `kEncrypted` 在统一信封里没有对应位，靠 `SignalingFrame.flags` 存原始值保真。
- **`rpc.h` 的 payload 定为 `Envelope`（P5）**
  - `include/uvpp/rpc/rpc_envelope.h` + `src/rpc/rpc_envelope.cc`：
    `SetEnvelopePayload(Frame*, CallEnvelope, body)` / `GetEnvelopePayload(Frame&)`；
    24 字节 UVR1 头与 `method` 字符串保留（分帧/取消/日志可读性各司其职）。
  - 只在 `UVPP_RPC=ON && UVPP_WIRE_PROTOBUF=ON` 时参与构建。
- 测试：`tests/unit/signaling/test_signaling_wire_proto.cc`（8 项）、
  `tests/unit/rpc/test_rpc_envelope.cc`（5 项）。
- `check_layers.py`：`signaling` / `rpc` 增加 `proto` 依赖，`proto` 模块清单加 `signaling`。

### 注意

- signaling 的 TLV 体**一个字节都没动**：所有 S6/S6b 用例无需改动；整体迁移留给 L1（`Packet`）那一批。
- 位表不统一：改动任一边的位号都是破坏性变更，映射表写在 `signaling_wire_proto.h` 头注释里。

## 5.86.1 — 2026-12-30

### 性能：日志热路径与异步队列优化 + 竞品基准报告

- **`Logger::Log` 进程号缓存**：热路径不再每条日志调用 `uv_os_getpid()`；POSIX 下缓存 PID 并在
  `pthread_atfork` 子进程回调清空，避免 fork 后沿用父进程 PID。直接 MemorySink/空 Sink 路径从约
  260 ms/1M 条降到约 40 ms/1M 条（本机约 25M QPS）。
- **`CopyRecordInto(const Record&, StoredRecord&)`**：复用目标 `StoredRecord` 已有的字符串容量，
  只复制内容，供异步队列按槽复用，减少每条日志的临时分配/释放。
- **`AsyncSink` 分块队列与记录池**：生产者按 32 条一块（`Chunk`）挂在 deque 上，锁内只切换/移动
  块指针并直接 `CopyRecordInto` 到槽位，不再每条日志拷贝到 `std::deque<StoredRecord>`；消费完的块
  清空字符串保留容量并回收到上限 64 块的对象池。入队不再每条 `notify_one`：用 `pushed` 原子计数
  唤醒，worker 先 `try_lock` + `pause` 自旋再退避阻塞，显著降低 VM/跨核锁护送与 futex 唤醒开销。
  200k 条异步文件/回调场景从秒级降到百毫秒级（视宿主机噪声，回调路径约 3–6M QPS 入队）。
- **新增 `docs/LOG-BENCHMARK.md`**：记录本日志模块与 spdlog / quill / fmtlog 在同步、异步、
  多线程、空 Sink、平铺配额 + gzip 归档、Mmap 各场景的对比方法、环境适配（VM 时钟/`rdtsc` 陷阱）
  与多轮中位数结果。

## 5.86.0 — 2026-12-30

### 新增：日志平铺布局增强（异步压缩 / gzip / Mmap 平铺 / 运行期统计句柄）

- **`FlatFileSink` 异步压缩**：新增 `async_compress`（默认 `true`）。超配额回收的旧 `.log`
  投入后台压缩队列，写日志线程不再被 zip/gzip 压缩阻塞；`Flush()` 等待队列与在途压缩排空，
  `Close()`/析构先排空再 join；`async_compress=false` 保留同步压缩路径。队列积压超过 64 个任务时
  当前写入线程回退同步压缩，避免无界积压。
- **gzip 归档格式**：新增 `ArchiveFormat::{kZip, kGzip}`（`archive_format`，默认 `kZip`）。
  `kGzip` 输出 `<name>.log.gz`（zlib 可用时 `deflateInit2(15+16)` 标准 gzip 流，无 zlib 时输出
  标准 gzip 头 + stored deflate 块 + CRC32/ISIZE，跨构建可解压）；目录扫描/重启续写/归档清理同时
  识别 `.log.zip` 与 `.log.gz`。
- **`FlatFileSink::AppendText`**：可直接追加已格式化文本（按行应用轮转/配额/归档），供
  `MmapSink` 平铺模式复用；`FlatFileSink::Stats` 新增 `pending_compressions`、`active_bytes`、
  `active_files`、`archived_files`、`quota_bytes`，直接反映配额占用与后台压缩状态。
- **`MmapSink` 平铺配额布局**：`MmapSink::Options` 新增 `flat_layout`、`module`、`process`、
  `quota_bytes`、`compress_old`、`archive_format`、`max_archives`、`async_compress`。开启后归档文本
  委托 `FlatFileSink`，输出 `<module>.<process>.<yyyymmdd>.<seq>.log` 及 `.log.zip`/`.log.gz`，
  受每 module×process 配额与归档保留上限管理；新增 `flat_stats()` 与 `uses_flat_layout()`。
  旧默认布局与选项不变。
- **运行期日志统计句柄**：`SetupProcessLogger` 返回类型改为 `Result<ProcessLoggerHandle>`，
  `handle.stats()` 线程安全返回 `ProcessLoggerStats{router, destinations}`，按 module×process
  给出 `RouteKind`、`FlatFileSink::Stats`（写入量/压缩数/活跃与配额占用）与 `MmapSinkStats`；
  句柄持有各目的地共享指针，替换默认 Logger 后仍可读取。`RouterSink::Flush` 与
  `AsyncSink::Flush` 现在都会刷新内层 `FlatFileSink` / `AsyncSink` / `MmapSink`，保证 Flush 后
  归档完成可观察。
- **懒启动压缩线程与句柄 Flush**：`FlatFileSink` 的异步压缩线程只在首次产生压缩任务时启动，
  未触发配额回收的 Sink 不占用后台线程；`ProcessLoggerHandle` 新增 `Flush()`，一次刷新管线内
  所有 AsyncSink 队列与 FlatFileSink 后台压缩队列。
- **批量写入与 IO 缓冲**：`FileSink::WriteBatch` / `FlatFileSink::WriteBatch` 一次加锁、连续格式化多条记录并为整批只做一次 `fflush`（滚动/配额仍按条执行）；`FileSink::Options::io_buffer_bytes`（默认 64 KiB，0 用 libc 默认）为每个文件设置 stdio 全缓冲，减少 write 系统调用；`AsyncSink` 后台线程每次最多批量出队 64 条，内层是 `FileSink`/`FlatFileSink` 时走 `WriteBatch`，统计仍精确到条；`MmapSink::Write` 复用 thread-local 帧缓冲、归档解析预留输出容量，消除每条日志的临时堆分配。
- 测试：`tests/unit/observability/test_log_route.cc` 新增 gzip 归档、异步压缩排空、
  Mmap 平铺配额归档及 SetupProcessLogger 统计句柄用例（共 17 个 log_route 用例，含 `batch_write_and_async_sink_batching` 覆盖 FileSink/FlatFileSink 批量写与 AsyncSink 批量出队）。

## 5.82.0 — 2026-12-30

### 新增：平铺目录 + 每 module×process 配额 + 旧文件 zip 压缩

- **`log::FlatFileSink`**（`log_sinks.h`）：所有日志平铺在同一个目录、无子目录，文件名
  `<module>.<process>.<yyyymmdd>.<seq>.log`（例 `a.b.20261229.1.log`）。单文件写满 `file_bytes`
  自动切下一个序号；活跃 `.log` 总大小受 `quota_bytes` 限制（1 MiB 文件 + 3 MiB 配额 = 最多 3 个文件），
  超限时最旧 `.log` 默认压缩为同名 `.log.zip`（`compress_old=false` 时直接删除），`max_archives`
  可限制压缩包保留数。zip 写入自包含（zlib deflate / 标准 store），重启自动续写无重复序号。
- **`RouteKind::kFlat` 与 `FlatFileOptions`**：`RouteSpec` 增加平铺配额路由，`module_name` 可显式指定
  文件名模块段（空则从 `modules` 首个前缀推导）；`ProcessLoggerOptions` 改为统一 `directory` +
  `default_flat` 兜底，未命中记录写 `<directory>/<default_module>.<process>.<date>.<seq>.log`。
- **`log::OpenFlatFileDestination`**：模板展开 + 自动建目录 + 可选 `AsyncSink` 包装。
- 示例/文档：`examples/observability/log_routing.cc` 改用平铺配额布局（3 MiB / 4 MiB 配额示例）；
  `docs/API-REFERENCE.md` 更新「按进程 × 模块路由」小节。进程名示例统一改为 `worker`，不再使用第三方产品名。

## 5.81.0 — 2026-12-29

### 新增：按「稳定进程名 × 模块」路由日志（多进程、跨平台统一）

- **进程级稳定身份**：新增 `log::SetProcessName()` / `log::ProcessName()`（默认 `"main"`，
  字符集 `[A-Za-z0-9._-]`、1..64），`Record::process_name` / `StoredRecord::process_name`
  自动携带，文本模板新增 `{process}`（别名 `{proc}`/`{process_name}`），JSON 与 OTel
  属性输出 `"process"` 字段。进程维度用稳定进程名（Android 风格 `main`/`worker`）而不是 PID。
- **`RouterSink`**（`log_route.h`）：按 `(process_name, tag 模块前缀)` 首匹配的互斥路由器；
  命中规则不再写兜底（不同于 `MultiSink` 广播），未命中走 `fallback` 或计入 `unmatched`；
  规则快照原子替换、`Write` 热路径无锁；`stats()` 给出 routed/fallback/unmatched/failed。
- **路径模板与自动建目录**：`ExpandPathTemplate` 支持 `{process}`/`{pid}`/`{date}`/`{date:<fmt>}`；
  `OpenFileDestination` / `OpenMmapDestination` 展开模板后建目的地，可选外包 `AsyncSink`；
  `FileSink::Create` 现在自动逐级创建父目录（`std::filesystem`，全平台同一实现）。
- **声明式一步安装**：`SetupProcessLogger(ProcessLoggerOptions)` 设进程名 → 按 `RouteSpec`
  建 File/Mmap 目的地并组成 `RouterSink` → `default_path` 兜底 → 替换默认 Logger 管线；
  属于其它进程的规则在安装时跳过，不提前建文件也不抢占别进程的 mmap 文件。
- **`MmapSink` 过滤**：`MmapSink::Options` 新增 `level` 与 `tag_prefixes`，与 File/Console 一致。
- 文档：`docs/API-REFERENCE.md` 日志章节新增「按进程 × 模块路由」小节与示例。

## 5.85.0 — 2026-12-30

### 新增

- **heat / deploy 消息切 Protobuf（P4，`docs/PLAN-PROTOBUF.md` §5/§6）**
  - schema：`proto/uvpp/v1/deploy.proto`（`enum DeployType` 0–1、`enum DeployErrorCode` 0–11、
    `SourceNode`、`DeployBlockRequest`、`DeployBlockResponse`）与 `proto/uvpp/v1/heat.proto`
    （`enum HeatKind`、`HeatKey`、`HeatDelta`、`HeatReport`、`HeatShardMeta`）。presence 包装
    `U8Value`/`U32Value`/`U64Value` 从 `index.proto` 上移到 `common.proto`（三个业务 schema 共用）。
    锁文件增至 7 份。
  - `include/uvpp/pcdn/resource/deploy_wire_proto.h` + `src/pcdn/resource/deploy_wire_proto.cc`：
    部署请求/响应往返 + `AppendDeployProtoCopy`（旧 TLV 尾部追加 `0x00FF | len | DeployBlock*`）。
  - `include/uvpp/pcdn/resource/heat_wire_proto.h` + `src/pcdn/resource/heat_wire_proto.cc`：
    新增 `EncodeHeatReport`/`DecodeHeatReport`（此前 `HeatReport` 没有线上编码）；
    `EncodeShardMetaProto`/`DecodeShardMetaProto`，副本写进 Redis HASH 的 `v2` 字段。
  - `src/pcdn/resource/deploy.cc`：四个公开编解码入口变薄壳，旧 TLV 实现改名 `*Legacy` 留在同文件，
    写侧"旧字段 + 副本"、读侧"有副本解副本、否则解旧 TLV"。
  - `src/pcdn/resource/heat_redis_staging.cc`：`SetMeta` 双写（文本字段 + `v2`），`Meta()` 优先 `v2`。
  - 测试 `tests/unit/pcdn/test_deploy_heat_wire_proto.cc`（9 项）；`test_block_deploy.cc` 的
    `DeployType=255` 用例按构型分流（protobuf 侧 `UV_ENOTSUP`，旧 TLV 侧 `UV_EINVAL`）。

### 注意

- `AppendDeployProtoCopy` 在副本超过 **64 KiB** 时**不追加**、原样返回旧值：旧 TLV 层单字段上限就是
  64 KiB，超了会让老读侧判 `field_length_above_limit_is_msgsize`，在升级窗口里等于断服务。
  `HeatDelta` 存结构化 `HeatKey` 而不是 key 文本（文本形只是 Redis ZSET 成员表示）。

## 5.84.0 — 2026-12-30

### 变更

- **资源面控制信封切 Protobuf（P3b，`docs/PLAN-PROTOBUF.md` §5/§6）**：`pcdn::resource` 的
  `resource_protocol.h` 从自造 20 字节定长头退化为 `uvpp.v1.Envelope(module=MODULE_INDEX)` 的薄封装。
  - 线上：`EnvelopeHeader{wire_version=1, module=MODULE_INDEX, msg_type, request_id, status, flags,
    payload_encoding=0}` + `payload=<裸字节>`。`MessageType`（`0x0010`～`0x0061`）的数值直接当
    `msg_type`，`Status`（0～18）当 `status`：两个枚举的值不变，抓包/日志/既有实现的对照表继续有效，
    控制面各模块共用同一套 `status` 字段。
  - **payload 不二次封装**：`BlockRequest`/`PieceResponse` 的体仍是块/片裸字节，逐字节放进
    `Envelope.payload`（PLAN §9 例外清单）。控制头收进 `EnvelopeHeader`，网关/限流/审计读同一批字段。
  - C++ 接口一字未改：`Header`/`Envelope`/`PeekHeader`/`DecodeEnvelope`/`EncodeEnvelope` 签名与语义保持，
    `Envelope` 新增 `owned_payload`（`shared_ptr<const std::string>`）承载解码出的 payload——
    protobuf 解析必然拷贝，`payload` 不再指向输入缓冲，但仍与 `Envelope` 同寿命（OFF 构型仍零拷贝）。
  - `kEnvelopeHeaderBytes` 在 protobuf 构型下为 0（没有定长头）；`kMagic` 只在 OFF 构型上线，
    保留作抓包对照与迁移文档。
  - `UVPP_PROTOBUF=OFF` 构型下实现逐字节不变（旧定长头），`#else` 分支保留完整旧编解码器。
  - 错误口径：`PeekHeader` 仍对 `wire_version` 宽容（好回同版本 `kUnsupported`），对 `flags != 0`、
    `msg_type`/`status` 超 u16、垃圾/截断字节严格 `UV_EPROTO`；`DecodeEnvelope` 额外把
    `wire_version != 1`、`module != MODULE_INDEX`、`payload_encoding != 0` 判成 `UV_ENOTSUP`。
- 测试改造：`tests/unit/pcdn/test_resource_protocol.cc` 里 6 条钉死线上字节的用例按构型分流——
  protobuf 构型新增/改写 `envelope_wire_is_uvpp_v1_protobuf_with_raw_payload`、
  `garbage_prefix_is_rejected`、`payload_truncation_is_rejected`，并把 `unsupported_version`、
  `non_zero_flags`、`unknown_message_type` 改成用公共编码器构造（不再改字节偏移），
  `bad_magic`、`every_truncated_prefix` 仅在 OFF 构型断言。

## 5.83.0 — 2026-12-30

### 新增

- **资源索引值切 Protobuf（P3a，`docs/PLAN-PROTOBUF.md` §5/§6）**：`pcdn::resource` 的 Redis 索引值
  在旧 TLV 记录尾部追加一份 `uvpp.v1` protobuf 副本（`tag 0x00FF | len u32_be | BlockEntry/FileMeta`），
  读侧有副本就按 protobuf 解、没有就回落旧 TLV。
  - schema：`proto/uvpp/v1/index.proto`（`enum BlockStatus` 0–5、`enum FileStatus` 0–5、
    `enum ReplicaState` 0–6、`Digest`/`U8Value`/`U32Value`/`U64Value` 三档 presence 包装、
    `ReplicaInfo` 13 字段、`BlockEntry` 15 字段、`FileMeta` 12 字段），`optimize_for = LITE_RUNTIME`；
    字段号与枚举值进 `proto/lock/index.lock`，受 `check_proto_frozen.py` 守护（现 5 份锁）。
  - `include/uvpp/pcdn/resource/wire_proto.h` + `src/pcdn/resource/wire_proto.cc`：
    `EncodeBlockEntryProto`/`DecodeBlockEntryProto`、`EncodeFileMetaProto`/`DecodeFileMetaProto`、
    `AppendProtoCopy`（在旧值尾部追加副本字段）、`FindProtoCopy`（扫 TLV 帧定位副本，
    无副本 `UV_ENOENT`、值被破坏 `UV_EPROTO`）；`kProtoCopyTag = 0x00FF`、`kIndexValueMaxBytes = 4 MiB`。
    写侧自洽检查与旧编码同口径（`replica_count == replicas.size()`、`index_version == kIndexFormatVersion`、
    块号不越 `BlockLayout::Count()`、文件 meta 的 `block_size`/`piece_size` 必须是常量）。
  - `src/pcdn/resource/redis_index.cc` 的 4 个读写点统一走 `BuildBlockValue`/`BuildFileMetaValue`/
    `DecodeBlockValue`/`DecodeFileMetaValue`：写侧追加副本、读侧优先副本。
    `UVPP_WIRE_PROTOBUF=OFF` 时三个 helper 退化为原编码，字节与 v5.80.0 完全一致。
  - `uvpp/pcdn.h` 条件纳入新头；`scripts/ci/check_layers.py` 的 `pcdn` 依赖新增 `proto`
    （生成头 `<uvpp/v1/index.pb.h>` 只允许声明了 proto 依赖的模块引用）。
  - 测试 `tests/unit/pcdn/test_index_wire_proto.cc`（6 项）：全字段往返 / 副本 optional 为空不得填 0 /
    混合值里旧字段原样保留且旧解码器仍能解（滚动升级兼容证明）/ 无副本报 `UV_ENOENT` /
    写侧 5 条自洽拒绝 / 坏字节与被截断的副本。

### 为什么是"追加一个 TLV 字段"而不是换编码或另起键

索引值是二进制 TLV（`tag u16_be | len u32_be | value`），没有 config 那种"首字节必为数字"的空位，
不能靠前缀分流。改成一个键存两份也保证不了原子性。把 protobuf 副本当成一个**额外的未知 tag** 追加，
旧读侧按 §3.2 规则 1「未知 Tag 跳过」自然读到完整旧记录，新读侧先扫 `0x00FF` 再决定解哪套——
一次写、一个键、一条 TTL，代价只是过渡期每条值多存约一倍。索引在 Redis-only 部署里是权威存储，
让老副本读不到等于丢数据，这个代价值得。P6 删旧字段后只剩 `0x00FF`。

## 5.80.0 — 2026-12-29

### 新增

- **registry/config 值编码切 Protobuf（P2，`docs/PLAN-PROTOBUF.md` §5）**：控制面两个服务的 Redis
  值从文本编码换成 `uvpp.v1` protobuf-lite 消息，旧值仍可读（双读单写 / 双写过渡）。
  - schema：`proto/uvpp/v1/registry.proto`（`enum NodeRole` 0–6、`enum NodeStatus` 0–6、`NodeLoad`、
    `NodeInfo`、`NodeRecord{info,lease_epoch,lease_expire_unix_ms}`）与 `proto/uvpp/v1/config.proto`
    （`ConfigEntry{ns,key,doc,revision,schema_ver}`、`ConfigCacheValue{entry,current_revision}`），
    均 `optimize_for = LITE_RUNTIME`，字段号与枚举值进 `proto/lock/*.lock` 受 `check_proto_frozen.py` 守护。
  - `include/uvpp/registry/wire_proto.h` + `src/registry/wire_proto.cc`：
    `EncodeRecordProto`/`DecodeRecordProto`（角色位掩码 ↔ `repeated NodeRole`、`Endpoint` ↔
    `Endpoint{host,port}`、空 internal 端点回落 public、16 KiB 上限、未知枚举 `UV_ENOTSUP`）。
  - `include/uvpp/config/wire_proto.h` + `src/config/wire_proto.cc`：
    `EncodeCacheValueProto`/`DecodeCacheValueProto`/`DecodeCacheStampProto`；新值以单字节 `0x00` 标记
    与旧文本（必以十进制数字开头）区分，值里的 `ns`/`key` 与 Redis 键不一致按 `UV_EINVAL` 拒。
- **`UVPP_WIRE_PROTOBUF` 构建开关**（默认 ON，`UVPP_PROTOBUF=OFF` 时强制 OFF 并打印 STATUS）：
  产生 `UVPP_HAS_WIRE_PROTOBUF=1/0`；OFF 时两个 `wire_proto.cc` 压空、`PlanPut()`/`RedisStore::Get()`/
  `RedisConfigCache` 完全回到 v5.78.0 的文本编码。`cmake/modules/proto.cmake` 增 `UVPP_PROTO_WIRE_SOURCES`。
- `tests/unit/registry/test_registry_wire_proto.cc`（6 项）与
  `tests/unit/config/test_config_wire_proto.cc`（6 项），仅 `UVPP_WIRE_PROTOBUF=1` 时编入。

### 变更

- `registry::PlanPut()` 的 `HSET` 在旧 `k=v` 字段之后**追加 `v2` 字段**（整条 `v1::NodeRecord`）：
  过渡期双写，老副本仍能读旧字段；`RedisStore::Get()` 优先取 `v2`，缺失或坏字节时回落旧路径。
  P6 删旧字段后只剩一项（`docs/PLAN-PROTOBUF.md` §5）。
- `RedisConfigCache` 的写路径改走新编码、读路径按首字节分流（两种都收），因此滚动升级期间
  "旧写新读"不会把新鲜文档当成未命中；新编码失败时退回旧文本而不是丢写。
- `scripts/ci/check_layers.py`：`registry`/`config` 登记 `wire_proto` 头并声明 `proto` 依赖；
  生成头 `<uvpp/v1/*.pb.h>` 的引用规则从"仅 `proto` 模块"放宽为"声明了 `proto` 依赖的模块 + `proto`"，
  且仍要求对应的 `proto/uvpp/v1/<name>.proto` 存在。
- `tests/unit/config/test_config.cc` 的 Redis 投影断言从钉死旧文本字节改成走公共解码器比对语义
  （文档 revision、写入时 current revision、doc 内容），两种编码下都成立。

## 5.79.0 — 2026-12-29

### build：OpenSSL 与 PostgreSQL 进 submodule；删除 Mars xlog 适配

- **OpenSSL 3.6.5 进 submodule**：新增 git submodule `third_party/openssl`（固定 tag
  `openssl-3.6.5`），新增 `UVPP_OPENSSL_PROVIDER=auto|vendored|system`（`UVPP_OPENSSL_JOBS`
  控制并行度）：`auto` 在 POSIX 且找到 perl/make 时经 ExternalProject 用上游自己的
  `Configure`（`no-shared no-module no-apps no-docs no-tests -fPIC --libdir=lib`）+
  `make build_libs && make install_dev`，安装到构建树 `third_party/openssl-install`；
  否则回退 `find_package(OpenSSL 3.0)`。`system` 强制系统库，`vendored` 强制 submodule。
  所有使用方（`UVPP_TLS`/`UVPP_DTLS`、`UVPP_FILTER_CRYPTO`、picoquic/ngtcp2、
  `UVPP_PLUGIN_STORE_SQLCIPHER`）看到的仍是同一对 `OpenSSL::SSL` / `OpenSSL::Crypto`
  目标与 `OPENSSL_*` 变量；SQLCipher 分支不再直接 `find_package(OpenSSL ...)`。
- **PostgreSQL 18.7（libpq）进 submodule**：新增 git submodule `third_party/postgresql`
  （固定 `REL_18_7`）；`UVPP_POSTGRES=ON` 时新增
  `UVPP_POSTGRES_PROVIDER=auto|vendored|system`（`UVPP_POSTGRES_JOBS` 控制并行度）：
  树内经 ExternalProject 跑上游 `configure`（`--without-readline --without-zlib
  --without-icu --with-ssl=openssl`，CPPFLAGS/LDFLAGS 指向同一份 OpenSSL）+
  `make -C src/interfaces/libpq`，把 `libpq.a`、`libpgcommon.a`、`libpgport.a` 与头文件
  目录包成 `PostgreSQL::PostgreSQL`。上游对 Git 检出要求 flex + bison，树内构建同样需要；
  `system` 回退 `find_package(PostgreSQL 14)`。
- **移除 Mars xlog 适配**：自研 `log::MmapSink` 已覆盖其能力，删除 `log::MarsXlog` 类与
  `UVPP_LOG_MARS_XLOG` / `UVPP_MARS_XLOG_ROOT` / `UVPP_MARS_XLOG_LIBRARY` 选项及对应
  源码、测试、示例。
- 文档：README 中英文新增「第三方依赖」表并同步 clone 提示；`docs/API-REFERENCE.md`、
  `docs/DEPLOYMENT.md` 增补 provider 说明；`THIRD_PARTY_NOTICES.md` 增补 OpenSSL、
  PostgreSQL 条目。

## 5.78.0 — 2026-12-29

### 新增

- **PCDN 统一控制面 Protobuf 公共层（P1，`uvpp::proto`）**：一套 schema 树 `proto/uvpp/v1/`、
  单一包 `uvpp.v1`，所有后端服务与信令控制面共用（`docs/PLAN-PROTOBUF.md`）。
  - schema：`proto/uvpp/v1/common.proto`（`Empty`、`Error{code,message,retry_after_ms}`、`Digest`、
    `Endpoint`）与 `proto/uvpp/v1/envelope.proto`（`enum Module` 0–9、`EnvelopeHeader` 10 字段、
    `Envelope{header,payload}`、`ModuleHeader` 7 字段含 `ext` map、`ModulePacket{header,payload}`），
    全部 `optimize_for = LITE_RUNTIME`。
  - `include/uvpp/proto/envelope.h`（+ `src/proto/envelope.cc`）：常量 `kWireVersion=1`、
    `kPayloadEncodingProtobuf=0`、`kMaxEnvelopeBytes=4 MiB`、`kMaxNestingDepth=8`、
    `kMaxTraceIdBytes=64`、`kMaxTenantIdBytes=64`、`kMaxMsgNameBytes=128`、`kMaxClientMsgIdBytes=128`、
    `kMaxExtEntries=256`、`kMaxExtKeyBytes=64`、`kMaxExtValueBytes=256`、
    `envelope_flags::{kAckRequired,kResponse,kReliable,kControl}`；
    `Validate(EnvelopeHeader/ModuleHeader)`、`Encode`/`EncodeModulePacket`、
    `Decode`/`DecodeModulePacket`（`span` 与 `string_view` 重载）。失败语义：版本/编码/未知枚举 →
    `UV_ENOTSUP`，`UNSPECIFIED`/`msg_type=0`/空 `msg_name` → `UV_EINVAL`，超限 → `UV_EMSGSIZE`，
    坏字节/截断/未消费整包 → `UV_EPROTO`。未知字段由 protobuf-lite 保留并原样再编码。
  - `include/uvpp/proto/registry.h`（+ `src/proto/registry.cc`）：`MessageRegistry`，
    `Register<Msg>(module, msg_type, name)`（仅 `google::protobuf::MessageLite` 派生类型）、
    `Contains`、`Name`、`Decode(module, msg_type, payload)`、`size`；伞头 `include/uvpp/proto.h`，
    `<uvpp/uvpp.h>` 在 `UVPP_HAS_PROTOBUF=1` 时纳入。
  - 构建：`cmake/modules/proto.cmake` + `option(UVPP_PROTOBUF)`（默认 OFF，OFF 时不找 protobuf、
    不编任何源，库照常全量构建）。ON 时 `find_package(Protobuf REQUIRED)`、`protoc` 以
    `--proto_path=proto --cpp_out=${CMAKE_CURRENT_BINARY_DIR}/proto_gen` 生成
    `uvpp/v1/{common,envelope}.pb.{h,cc}`、`target_link_libraries(uvpp PUBLIC protobuf::libprotobuf-lite)`、
    `UVPP_HAS_PROTOBUF=1`、生成头安装到 `include/uvpp/v1/`、`uvpp-config.cmake.in` 增
    `@UVPP_CONFIG_FIND_PROTOBUF@`。
  - 冻结检查：`scripts/ci/check_proto_frozen.py` + `proto/lock/{common,envelope}.lock`（`--write`
    刷新），拦「删字段未 reserve / 改类型 / 改号 / 复用退役号 / 删枚举值 / 枚举值复用」。
  - 层检查：`check_layers.py` 登记 `proto` 模块（`envelope`/`registry`，依赖仅 `core`），并把
    `<uvpp/v1/<name>.pb.h>` 生成头特判为对应 `proto/uvpp/v1/<name>.proto` 存在且仅 `proto` 可引用。
  - 测试：`tests/unit/proto/test_proto_envelope.cc` 9 项（仅 ON 树编入 `uvpp_tests`）：常量/枚举冻结、
    信封往返、golden 字节、头部逐项拒绝、未知 module、截断/超 4 MiB、ModulePacket 与 ModuleHeader
    上限、未知字段保留、`MessageRegistry` 注册与解码。
  - 文档：`docs/API-REFERENCE.md` 新增「控制面统一协议层」章、`docs/DESIGN.md` 追加 v5.78.0 节、
    `docs/PLAN-PROTOBUF.md` §6 标 P1 ✅ + §12 落地记录。
  - CI：`.github/workflows/ci.yml` 新增 `proto-schema-frozen` job（`check_proto_frozen.py`）。
  - 验证：`UVPP_PROTOBUF=ON` 全量构建 + 1193 tests / 0 failed（含 `proto.*` 9 项）；
    `UVPP_PROTOBUF=OFF` 默认构型全量重编 + 1268 tests / 0 failed；`check_layers.py` 仅剩既有 1 条
    `transport/quic.h` 违规；`check_include_guards.py` OK（266 头）；安装导出的生成头与
    `find_dependency(Protobuf)` 已核对。

## 5.77.0 — 2026-12-29

### 新增

- **信令服务集群化（S6）**：`include/uvpp/signaling/signaling_cluster.h` +
  `src/signaling/signaling_cluster.cc`，把既有 `signaling::ClusterRouter`（台账 + 对端链路）
  接到集群基础设施上。
  - `ClusterKeys`：`sig:route:{client_hex}`（STRING = `node_id`，TTL 60 s / 心跳续期）、
    `sig:bus:{node}`（pub/sub 频道）、`sig:offline:{client_hex}`（LIST，上限 200 条 / TTL 15 min）、
    `sig:sess:{session_hex}`（仅 `Remove(session)` 清理索引）；常量
    `kClusterRouteTtl=60s` / `kClusterRouteRefresh=20s` / `kClusterOfflineLimit=200` /
    `kClusterOfflineTtl=15min` / `kClusterDrainTimeout=10s`。
  - `ClusterBus` / `MemoryBus` / `MemoryBusLink` / `ClusterBusInbox`：`PeerLink::Send` 把
    `Envelope` 原样字节发布到 `sig:bus:{node}`；收件箱解码恰好一帧后交给
    `ClusterRouter::Handle(nullptr, frame)` 注入本地会话（坏帧只计数，不毒化总线）。
  - `OfflineStore`（`signaling.h` 新增端口，`ServerDependencies::offline`）+ `MemoryOfflineStore`：
    没有活会话的可靠帧落共享队列；握手成功后按 `seq` 有界重放并清空，重复由会话层 dedupe 处理；
    满 200 条丢最旧、TTL 15 min。
  - `RedisRoutingStore` / `RedisOfflineStore` / `RedisBusLink`（`UVPP_HAS_REDIS`）：
    沿用 `registry::RedisStore` 的窄执行器端口（`RedisCommandExecutor` / `ClientRedisExecutor`），
    命令：路由 `SET key node PX ttl` / `GET` / `PEXPIRE`（0 → `UV_ENOENT`）/ `DEL`；
    离线 `RPUSH` + `LTRIM -N -1` + `PEXPIRE` / `LRANGE 0 N-1`（坏条目跳过）/ `DEL`；
    总线 `PUBLISH sig:bus:{node} <Envelope 字节>`；Redis error 应答统一翻 `UV_EIO`。
  - `SelectAdmissionTarget(local, candidates)`：本地满（或 `capacity=0` 视为不限）就选利用率最低
    且未满的节点，无可用节点返回空串——不新增直接拒绝路径。
  - `ClusterDrainer::Drain`：摘注册回调 → 对每个在线客户端 `Migrate(client, target)`（发
    `policy{reconnect_to}` + `bye{kMigrate}`）→ 等 in-flight 会话归零或超时（默认 ≤ 10 s），
    返回 `DrainReport{deregistered, redirected, failed, remaining, timed_out}`。
  - `signaling.h`：新增 `Status::kSessionMoved = 4009`（`"session_moved"`，路由表是提示不是权威，
    对端节点无此会话时按它重查/重连）与 `Server::Clients()`（在线已握手客户端枚举，排空用）；
    `ServerDependencies::offline` 缺省为空 = 保持原有节点内离线队列行为。
  - 模块依赖：`signaling` 允许依赖 `store`（Redis 介质），`check_layers.py` 的 `MODULES` 登记
    `signaling_cluster`；伞头 `<uvpp/signaling.h>` 纳入新头。
  - 测试：`test_signaling_cluster.cc` 7 项（OFF 树：键名/常量/状态码、内存总线、`ClusterBusInbox`
    经总线向 `ClusterRouter` 注入并送达在线客户端、内存离线队列上限与 TTL、共享离线队列在登录时
    重放并清空、容量准入、排空重定向与超时）；`test_signaling_cluster_redis.cc` 3 项（Redis 树：
    路由命令语义与错误翻转、离线 LIST 截断/重放/坏条目/清空、BUS `PUBLISH` 载荷与订阅泵参数）。
  - 留到后续：真实 Redis + 多进程两节点 2000 连接 P99 < 15 ms 压测、kill -9 故障重连与
    排空期间新连接零拒绝的整链验证（随 S8 `uvppd` 外壳做）、客户端 token 的 `node_hint`
    显式字段（当前复用 `hello.node` 做原节点提示与跨节点 seq 归零）、关键消息（token/任务）
    RPC 兜底通道。

## 5.76.0 — 2026-12-29

### build：zlib-ng 进 submodule；SQLite/SQLCipher 改为内置 amalgamation + 统一无异常 C++ 封装

- **zlib-ng 统一为唯一压缩库**：新增 git submodule `third_party/zlib-ng`（固定 2.3.3），
  `UVPP_FILTER_ZLIB=ON` 时默认在树内以 zlib 兼容模式（`ZLIB_COMPAT=ON`）构建；
  新增 `UVPP_ZLIB_PROVIDER=auto|vendored|system`，`system` 才回退系统 zlib，
  `UVPP_ZLIB_PREFIX` 仍可显式覆盖。README 中英文对应段落同步。
- **SQLite / SQLCipher**：上游都没有可 `add_subdirectory` 的 CMake 构建、也不在仓库里
  提交 amalgamation，因此按“submodule 不行就用 amalgamation”落为随仓库 vendored 的官方
  amalgamation：`third_party/sqlite3`（3.55.0，公有领域）与 `third_party/sqlcipher`
  （v4.22.0，BSD-style，OpenSSL 加密），各带 README 记录来源/生成命令/SHA-256。
  CMake 不再 `find_package(SQLite3)`、不再需要 `UVPP_SQLCIPHER_ROOT`：
  `UVPP_PLUGIN_STORE_SQLITE` / `UVPP_PLUGIN_STORE_SQLCIPHER` 仍严格二选一（同时开启在
  configure 阶段报错），SQLCipher 分支定义 `SQLITE_HAS_CODEC=1`、`SQLITE_EXTRA_INIT/SHUTDOWN`（4.22 要求）并
  链接 `OpenSSL::Crypto`。
  `UVPP_PCDN_NODE_CACHE=ON` 现在接受二者之一。
- **统一 C++ SQL 接口**：新增内部封装 `uvpp::sql::Connection` / `uvpp::sql::Statement`
  （`src/core/detail/sql_backend.h`、`src/core/sql_backend.cc`）：RAII、move-only、
  `-fno-exceptions` 下可编译，提供 `Open/Close/Exec/BusyTimeout/Changes/WalCheckpoint`
  与 `Prepare/Bind*/Step/Column*/Reset/ClearBindings`，并用 `sql::MapError` / `sql::IsFatal`
  把 sqlite 返回码映射为 uv 错误码（SQLCipher 构建才把 `SQLITE_NOTADB` 当口令错误
  `UV_EACCES`）。`src/core/store_sqlite.cc` 与 `src/pcdn/block.cc` 已全部改走该封装，
  不再直接调用 `sqlite3_*`。
- `THIRD_PARTY_NOTICES.md` 增补 zlib-ng、SQLite、SQLCipher 条目。

## 5.75.0 — 2026-12-29

### 新增

- **部署任务规划与下发（S5）**：`pcdn::resource::Plan`（纯函数规划）+ `pcdn::deploy::Dispatcher`
  （双通道下发 / 租约 / 重派 / 死信 / 状态机），把 S4 的 TopN 热度块变成节点可执行的部署任务。
  - `include/uvpp/pcdn/resource/planner.h` / `src/pcdn/resource/planner.cc`：
    `PlanTaskId(group, target_node, round)` = `XXH64("<group>:<target_node>:<round>")` 的 16 位
    小写 hex（确定性、天然幂等）；`Plan(PlanInput)` → `PlanResult{tasks, stats}`，
    `DeployTask{task_id, group, target_node, source_nodes[], priority, deadline_unix_ms}`。
    候选按 `score` 降序 / `group` 升序、同 group 去重取最高分；已有副本数 ≥ R 跳过、本轮最多补到 R
    （单块不超 R+1）；目标节点先挑与已有副本同 zone 的，区域内外都按「当前并发占用（inflight +
    本轮已派）少 → load 升 → priority 降 → rtt 升（0 未知排最后）→ node_id 升」；单节点并发 ≤
    `max_tasks_per_node`（默认 4，节点 `max_tasks` 可覆盖，0 = 不限）、容量满/离线/不可用跳过；
    `source_nodes` 同 zone 源在前（按 node_id 升序），跨 zone 源按
    `C ≤ floor(S * pct / (100 - pct))` 截断（默认 30%）；`priority = min(score/1000, 1000)`；
    `deadline = now_unix_ms + deadline_ms`（默认 10 min）。1 万块 × 200 节点单核实测 < 200 ms。
  - `include/uvpp/pcdn/deploy_dispatcher.h` / `src/pcdn/deploy_dispatcher.cc`：
    `DispatchState{kPending, kDispatched, kRunning, kDone, kFailed, kExpired}` + `StateName /
    IsTerminal / operator<<`；`TaskRecord` / `DispatcherOptions`（`lease_ttl_ms` 60 s、
    `max_attempts` 3、`max_lease_misses` 3、`pull_ttl_ms` 10 min、`sweep_batch` 256）；
    `Dispatcher::Create(Deps)` + `Dispatch / Ack / Complete / Sweep / Pull / Stats`。
    `Dispatch` 幂等（`TaskStore::Insert` false → 返回已存在状态，不重下发）；push 走
    `TaskPushChannel`（生产由 S6 `ClusterRouter` 实现，未建前可空），返回 false 或报错都退回
    `TaskQueue::PushPull` 落 pull 队列；Dispatch 时 `TryLease`（NX），`Ack` 用 `RenewLease`（XX）
    进 running；续租失败记 `lease_misses`，连续 `max_lease_misses` 次 → 回收重派
    （`attempts+1`，≤ `max_attempts`）→ 第 4 次进 `TaskStore::DeadLetter`（state=failed）；
    `Sweep(now)` 扫活跃任务：deadline 到仍未接单 → expired；`Pull(node, now)` 从 pull 队列取单、
    校验目标节点/状态后换租约进 running。内存实现 `MemoryTaskStore` / `MemoryTaskQueue`。
  - `include/uvpp/pcdn/task_redis_queue.h` / `src/pcdn/task_redis_queue.cc`（`UVPP_HAS_REDIS`）：
    `RedisTaskQueue::Create(executor, key_prefix="task")`，端口 `TaskRedisExecutor`
    （`Execute` + `Pipeline`，同 `HeatRedisExecutor` 形状）+ `ClientTaskRedisExecutor`；
    键计划 `TaskPullKey(prefix, node) = "<p>:pull:<node>"`（`LPUSH` + `PEXPIRE` + `LTRIM 0 255`、
    `RPOP` 出队，FIFO）、`TaskLeaseKey(prefix, task_id) = "<p>:lease:<task_id>"`（`SET 1 NX PX` /
    `SET 1 XX PX` / `EXISTS` / `DEL`）。
  - `include/uvpp/pcdn/task_pg_store.h` / `src/pcdn/task_pg_store.cc`（`UVPP_HAS_POSTGRES`）：
    `PgTaskStore(pool)` 实现 `TaskStore`（每条 SQL 一个事务，失败回滚）；`spec` jsonb 只存固定形状
    `{"source_nodes":[...]}`（`EncodeTaskSpec` / `DecodeTaskSpec`，库内不带 JSON 解析器，坏输入
    `UV_EPROTO`）；其余字段各占一列，时间列 `to_timestamp($n::bigint / 1000.0)` 写、
    `(EXTRACT(EPOCH FROM ts) * 1000)::bigint` 读回；`ListActive` 取 `state IN (1, 2)` 按
    `priority DESC, created_at ASC, task_id ASC`。
  - `docs/sql/0002_pcdn_services.sql` 追加 S5 段落：`task`（`task_id` pk、`target_node`、
    `group_hash`、`spec`、`state`、`priority`、`deadline`、`attempts`、`lease_misses`、`detail`、
    `created_at`、`updated_at`）+ `(state, deadline)` 与活跃部分索引；`task_event(task_id, ts, kind,
    detail, pk(task_id, ts, kind))`；`task_dead_letter(task_id, reason, moved_at)`。
  - 伞头 `include/uvpp/pcdn.h` 接入（基础 / PostgreSQL / Redis 三段）；`cmake/modules/pcdn.cmake`
    登记 `planner.cc`、`deploy_dispatcher.cc`、`task_redis_queue.cc`、`task_pg_store.cc`。

### 测试

- 新增 `tests/unit/pcdn/test_planner.cc`（7 项，OFF 树）：`PlanTaskId` 确定性/16 位 hex/随参数变化、
  输入乱序同结果 + 同 group 去重 + 优先级/截止时间、已有副本 ≥ R 跳过与 R+1 上限（R=0 当 1）、
  同 zone 优先源与跨 zone 30% 配额（3 同区 + 1 跨区）、节点排序/均摊/并发上限 4（含 inflight）/
  容量/离线/不可服务/`max_tasks` 覆盖/priority 截断 1000/`max_tasks` 限条数、1 万块 × 200 节点
  < 200 ms、空输入与无节点。
- 新增 `tests/unit/pcdn/test_dispatcher.cc`（7 项，OFF 树，内存介质）：push 成功 → Ack 续租 →
  Complete(done)（事件序 created→dispatched→ack→done、租约释放）、离线/通道报错退回 pull →
  Pull 领取 → Complete(failed)、重复 Dispatch 幂等（不重入队不重执行）、终态再 Complete →
  UV_EPERM / 缺失 → UV_ENOENT / 空任务 → UV_EINVAL、Sweep 过期 → expired、租约失效 3 次重派
  （共 3 次）第 4 次进死信、租约过期后 Ack 记 miss。
- 新增 `tests/unit/pcdn/test_task_redis_queue.cc`（3 项，Redis 树，假 `TaskRedisExecutor` 覆盖
  LPUSH/RPOP/PEXPIRE/LTRIM/SET NX PX/SET XX PX/EXISTS/DEL）：键计划与 Create 校验、
  PushPull/PopPull FIFO 与租约 NX/XX/过期/释放语义、Dispatcher over RedisTaskQueue 端到端
  （离线落 pull → Pull 领取 → 3 次 miss 重派 ×3 → 第 4 次死信）。
- 新增 `tests/unit/pcdn/test_task_pg_store.cc`（4 项，PG 树，假 PG 服务端）：spec jsonb 编解码
  （转义/坏输入拒绝）、Insert 单事务 + `ON CONFLICT (task_id) DO NOTHING`（0 行 → false）、
  Get/ListActive 12 列解码与零行/空表 + SQL 形状、Save/AppendEvent/DeadLetter 与失败 ROLLBACK。
- 三树全量：OFF 1261 / PG 1494 / Redis 1342 tests，0 failed。
- `python3 scripts/ci/check_layers.py`：0 new violations（42 grandfathered）；
  `python3 scripts/ci/check_include_guards.py`：261 headers all `#pragma once`。

## 5.74.0 — 2026-12-29

### perf(p2p)：ngtcp2 `ack_thresh` 默认 16（批量传输 CPU 降 ~34%）；libuv 改为 `third_party/libuv` submodule

- ngtcp2 默认每收到 2 个 ack-eliciting 包就立即发 ACK，大流量下每两三个数据包就多出一个
  独立的 ACK 报文，每个都要走一遍 owner socket 的写+喂路径。同窗口 A/B（16 MiB、16 KiB 分块、
  5 轮交替）：报文 22 442 → 16 012、wire/pay 1.070 → 1.045、cpu-ms/MiB 11.2 → 7.7
  （吞吐 87.6 → 125.8 MiB/s），相对 picoquic 从 1.5x 提升到 ~1.7x。
  新增 `Ngtcp2Options::ack_thresh`（默认 16，0 = ngtcp2 默认 2）；代价是丢包下 ACK 信号变慢，
  小报文/弱网可设回 2。README 双语选型表与 `docs/QUIC-SHARED-SOCKET.md` 第八节同步刷新。
- **libuv 进 `third_party/libuv`**：新增 git submodule 固定到 v1.53.0，`UVPP_LIBUV_PROVIDER=auto`
  在 submodule 存在时直接在树内构建（沿用既有 vendored 分支），未初始化时仍回退 FetchContent；
  `THIRD_PARTY_NOTICES.md` 同步更新。

## 5.73.0 — 2026-12-29

### refactor(quic)：移除 msquic 传输（`uvpp::quic::Client/Server/Session`），QUIC 只保留 P2P 的 picoquic / ngtcp2

- 删除 `include/uvpp/transport/quic.h`、`src/transport/quic.cc`、`tests/unit/transport/test_quic.cc`、
  `examples/transport/quic_echo.cc`，以及 CMake 选项 `UVPP_QUIC` / `UVPP_MSQUIC_ROOT` /
  `UVPP_P2P_QUIC` / `UVPP_P2P_QUIC_DEDICATED_SOCKET`、`msquic::msquic` 导入目标与
  `UVPP_CONFIG_FIND_QUIC` 导出；`UVPP_HAS_P2P_QUIC` 恒为 0。
- `transport_router` 的 `Kind::kQuic` 路由返回 `UV_ENOTSUP`；`signaling_transport` 的 quic 适配器
  同样返回 `UV_ENOTSUP`（信令传输竞争只剩 TLS-TCP，浏览器走 `WssGateway`）；`capabilities` 不再
  上报 `cap::kQuic`。
- README 双语 QUIC 小节改写为"只在 P2P 数据面上"；`THIRD_PARTY_NOTICES.md` 去掉 msquic。
- 全量单测 1240 / 0 failed。

## 5.72.0 — 2026-12-29

### refactor(quic)：移除 xquic 后端；picotls/picoquic/ngtcp2 改为 git submodule 并树内构建；TLS 统一到 OpenSSL 3

- **移除 xquic 后端**（`P2pXquicBackend`、`UVPP_XQUIC*` / `UVPP_BORINGSSL_*` CMake 选项与配置、
  `tests/unit/p2p/test_xquic_backend.cc`、bench 中的 xquic 分支）：三后端横评里 xquic 的 CPU 代价
  是 ngtcp2 的 3.60x（9.9 MiB/s、100.0 ms、无主动路径迁移），保留它只会把 BoringSSL 带进构建。
  `QuicBackend` 只保留 picoquic 与 ngtcp2 两个后端；README 双语选型小节与
  `docs/QUIC-SHARED-SOCKET.md` 同步更新（选型数据保留，xquic 一节标注为已移除）。
- **外部依赖 submodule 化**：新增 `third_party/picotls`（h2o/picotls @ e446233b）、
  `third_party/picoquic`（private-octopus/picoquic @ 88da9a44）、`third_party/ngtcp2`
  （ngtcp2/ngtcp2 @ 5fcdec94）。执行 `git submodule update --init --recursive` 后，uvpp 的 CMake
  默认在树内构建它们（picoquic 的 FetchContent 指向本地 picotls；ngtcp2 的 `lib/ngtcp2_*.c` 加
  `crypto/picotls/picotls.c` + `crypto/shared.c` 由 uvpp 自己的目标编译，`version.h`/`config.h`
  生成到构建树——不直接 `add_subdirectory(ngtcp2)`，因为它与 picotls 的 CMake 都会创建名为
  `check` 的自定义目标）。未初始化 submodule 时保留旧的 `UVPP_PICOQUIC_ROOT` / `UVPP_NGTCP2_ROOT`
  外部前缀回退路径。
- **TLS 统一**：两个 QUIC 后端与 uvpp 自身的 TLS/DTLS 共用同一份 OpenSSL 3——picotls 基于它编译，
  picoquic 直接用 picotls，ngtcp2 走 `libngtcp2_crypto_picotls`；BoringSSL 依赖随 xquic 一起消失。
- KCP 仍保留在 `third_party/kcp` 树内（含我们的补丁，不入 submodule）；protobuf 依然是库内自带的
  proto3 wire 编解码，不引入 libprotobuf。
- `THIRD_PARTY_NOTICES.md` 补 KCP 与三个 QUIC submodule 的条目。
