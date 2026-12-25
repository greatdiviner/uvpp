# 统一异步传输底座规划（客户端 ↔ 服务端 / P2P / 服务器互联）

> 定位：**uvpp = 统一的异步传输底座**。同一套库、同一进程内同时承载三类场景：
> 终端客户端 ↔ 服务端、P2P 节点互联、服务器集群间通信。
> 业务策略不写死，全部做成可插拔、可配置、可编译关闭的能力。
>
> 本文档是能力盘点 + 差距分析 + 开发排期；实现状态以本文档「状态」列和 `CHANGELOG.md` 为准。
> 规划基线：v3.65.0（动静态链接矩阵）；排期 **v3.66–v3.77**；**v3.66.0 已交付**。

---

## 1. 架构原则与边界

### 1.1 两层划分

- **底座原语（P0，三类场景共用）**：地址、流、连接上下文、连接管理器、握手能力协商、
  统一错误/取消/超时模型。这些能力不包含业务决策，只提供稳定、可组合的抽象。
- **场景策略（P1/P2，插件式）**：ICE/STUN/TURN 套件、多路径选路、接入限流/ACL、
  QoS/WFQ、TLS/mTLS/DTLS 策略、分片传输、连接迁移、服务发现、流量镜像、RPC。
  策略通过 `transport::ConnectionManager` 的回调/插件接口挂载，不进入核心数据路径。

### 1.2 边界约定（防止越做越重）

1. **不内置业务策略**：例如「P2P 优先直连」「服务器之间轮询负载均衡」属于策略插件，
   不是库的强制行为。
2. **不把媒体、语音、业务文件调度逻辑放进 uvpp**；只提供字节流、分片、优先级等原语。
3. **所有新增能力都可通过编译开关关闭**；轻量构建只保留基础传输（TCP/UDP/Pipe + 统一流）。
4. **指标按连接标签分流**：客户端、P2P、服务器互联分别观测打洞成功率、RTT、重传率、
   连接数；标签必须是低基数枚举，租户名只进可选维度且做基数上限保护。
5. **不引入新的强制外部依赖**：P0 全部零第三方依赖；P1 的 ICE/TLS/mTLS 复用现有
   `stun::`/`ice::`/`turn::`/OpenSSL；DTLS/RPC 等可选模块不得反向拖入核心。
6. **沿用既有模型**：所有错误走错误码、库内无异常、句柄由 `shared_ptr` 拥有、
   协程取消统一走 `CancelToken`/`CancelSource` 树、资源释放优先 `defer`。

---

## 2. 现状盘点（v3.65.0）

### 2.1 P0 基础必加（三类场景共用）

| # | 能力 | 已有实现 | 差距 | 结论 |
| --- | --- | --- | --- | --- |
| 1 | 多角色身份抽象 | `Tcp`/`Pipe`/`Kcp`/`Quic` 各自有 client/server；`p2p::Socket` 同端口复用 STUN/KCP/NAT-PMP；`ice::Agent` 可同时 Gather/Connect | 没有**进程级统一角色对象**把「监听 + 主动出站 + P2P 候选接收」收在一个生命周期里；`transport::Router` 只有拨号 | 新增 `transport::Node`（或 `ConnectionManager` 的多角色入口），复用现有 listener/client，不重写协议 |
| 2 | 统一连接上下文与标签 | `Endpoint`、`ConnectionState`、`metrics::Registry`、`signaling::Caps`、`resource::Registry` 可用 | 没有统一 `ConnectionContext`（role/tag/tenant/priority/local/remote/transport）；指标未按 `client/p2p_peer/server_to_server` 分流 | 新增 `transport::ConnectionContext` + 枚举标签；manager 与 metrics 接入 |
| 3 | 统一连接管理器 | `transport::Router` 负责 TCP/KCP/QUIC 路由与 fallback；`http::Pool` 管 HTTP 复用；`circuit::Breaker`、`quality::`、`watchdog`、`resource::Registry` 已有 | 没有面向**所有传输链路**的统一管理器：保活、超时、重连、熔断、坏连接剔除分散在各协议外壳；策略不可挂载 | 新增 `transport::ConnectionManager`；把现有 `Router`/`Pool`/`Breaker` 作为策略适配，不复制逻辑 |
| 4 | 地址抽象层 | `Endpoint` 仅 IPv4/IPv6 数值地址；`ice::Candidate` 有 host/srflx/relay；`turn::` 有中继地址；`Resolver` 支持域名 | 没有统一 `Address` 变体同时表达 IPv4/IPv6、域名、STUN 反射、TURN 中继、P2P 候选，并标注 scope/来源 | 新增 `transport::Address`（tagged union / variant），提供 `Endpoint` 互转、候选转换、可读文本 |
| 5 | 统一流抽象 | `Stream` 是 TCP/Pipe/KCP/QUIC 的公共基类（`Read`/`Write`/`WriteV`/`WriteShared`/`Drain`/`Shutdown`/`WaitClosed`）；`ws::Connection`、`p2p::Mux::Stream` 尚未继承它 | WS 与 P2P mux 流没有适配到 `Stream`；不同传输的取消/关闭/背压语义需要统一测试矩阵 | 新增 `transport::StreamAdapter`/`Stream` 适配层，把 WS/P2P 流包成 `Stream`；统一语义用例 |
| 6 | 可配置握手协商能力位图 | `signaling::Caps` 已存在；`tlv::` 可承载扩展；TLS ALPN、QUIC ALPN 已支持 | 没有建联首包的通用能力交换协议（加密/FEC/CC/压缩/协议版本/角色），也没有按场景选择默认协商策略的入口 | 新增 `transport::Capabilities` + `transport::Negotiate`（基于 `tlv`/现有 `Caps`），支持位图/版本与优雅降级 |
| 7 | 统一错误、取消、超时模型 | `CancelSource::Derived` 树、`CancelToken`、`Deadline`、`Result<T>`、所有 IO 返回错误码 | manager/策略层尚未统一接入取消树；需要明确连接关闭→取消所有子任务、超时错误码与原因透传 | 在 `ConnectionManager`/`Node` 全链路接入 `CancelToken`；补级联取消与超时测试 |

### 2.2 P1 三类场景差异化能力

| # | 能力 | 已有实现 | 差距 | 结论 |
| --- | --- | --- | --- | --- |
| 1 | ICE/STUN/TURN 完整 P2P 套件 | `stun::`（含 MESSAGE-INTEGRITY/主备重传）、`ice::Agent`（host/srflx/relay、Lite、Restart、候选对预算）、`turn::`、`nat::`、`p2p::Socket` | 无 **Trickle ICE** 增量候选事件与增量交换；单 Agent 单地址族/单 component；候选优先级策略较固定 | 在现有 `ice::Agent` 上补 Trickle 回调与 `AddRemoteCandidate` 增量接口；策略（直连优先/中继兜底）作为 `ice::SelectionPolicy` |
| 2 | 多路径与链路探测 | `transport::Router` 路由 fallback；`quality::` RTT/丢包/goodput；`BandwidthEstimator`；`ice::` 候选对探测 | 没有「一条业务流多候选路径并行评估、按 RTT/丢包/成本选优/切换」的路径集抽象 | 新增 `transport::PathSet`（策略层）：对候选/路由打分、探测、主备切换；不改变 `Stream` 接口 |
| 3 | 接入限流、来源白名单、访问控制 | `throttle::Limiter`/`WeightedQueue`、`rate_limit.h`、`socket_options`、`signaling::` 的 peer policy | 监听端口级接入限速、IP 分级、连接数配额与 ACL 规则未统一；服务器间/客户端策略需可配 | 新增 `transport::AccessPolicy`（IP/CIDR/标签/角色/连接数/速率），挂在 `Node`/listener 前；按场景挂不同策略 |
| 4 | 流量分级 QoS 与 WFQ | `throttle::WeightedQueue`、三档共享预算 700/250/50、借用/Refund；`fec`/`pacer` | QoS 尚未绑定 `ConnectionContext::priority/tag`；服务器间同步任务独立权重需要配置入口 | 在 `ConnectionContext` 上接入优先级枚举，复用 `WeightedQueue`；新增 `transport::QosPolicy` 映射 |
| 5 | 灵活 TLS/mTLS/DTLS 策略 | `TlsContext` 支持 `verify_peer`、`require_client_certificate`、SNI 多证书、ALPN、密码套件白名单、轮换/到期预警 | 缺按场景的 TLS profile（客户端校验、服务器间 mTLS、P2P DTLS/PSK）；DTLS 尚未统一接入 P2P 数据面策略 | 新增 `transport::SecurityProfile`（包装 `TlsOptions`）；mTLS 直接复用现有能力；DTLS 已作为可选编译插件落地（`UVPP_TLS=ON` + `UVPP_DTLS=ON`，v4.12），待业务数据面接入 |
| 6 | 批量传输、piece 调度原语 | `piece::Cache`/`Reader`、`block::Store`、`pcdn::Scheduler`、`deploy::TaskManager`、`hash::`/`verify::` | 分片能力目前偏 PCDN 命名；缺面向通用大文件的 `RangeRequest`/并行拉取/完整性钩子抽象 | 从 `piece::` 抽 `transfer::Range`/`transfer::PieceSource` 薄层，PCDN 与服务器同步共用；不移动现有实现 |
| 7 | 连接迁移 hint | `ice::Agent::Restart`、QUIC 会话管理、`p2p::Mux` 可重连 | 无统一网络切换事件/迁移 hint；msquic 连接迁移能力需能力探测与回退策略 | 新增 `transport::MigrationHint`（建议迁移/重新 ICE/保持）；移动端切换由业务触发，库只执行探测与回退 |

### 2.3 P2 高阶可选插件

| # | 能力 | 现状 | 规划 |
| --- | --- | --- | --- |
| 1 | 集群侧服务发现与节点列表刷新 | `signaling::` 有目录同步/节点列表；`dns::`/`Resolver` 可用 | 新增 `transport::Discovery` 抽象（DNS/配置中心/自定义回调），绝不内置负载均衡算法；策略由上层注册 |
| 2 | 流量镜像、审计钩子 | `filter::` 链可插只读旁路；`trace::` 有 TraceId | 新增 `transport::Tap` 钩子（按 `ConnectionContext` 标签采样，默认关闭，不影响主路径） |
| 3 | 带宽预算、按角色限速 | `throttle::Limiter`、`rate_limit.h` | 新增 `transport::BudgetPolicy`：按角色/租户/标签分配桶；默认无限制，业务配置后生效 |
| 4 | 独立信令通道抽象 | `signaling::Transport` 可走 TCP/KCP；`p2p::Mux` 可传数据 | 新增 `transport::Channel` 抽象（可靠有序流/数据报/复用），信令与数据分离或同通道复用由配置决定 |
| 5 | 可选私有 RPC 原语 | 无 | 新增 `rpc::`（`Request`/`Notify`/超时/取消/错误码），基于统一 `Stream`；默认 OFF，不引入 protobuf/gRPC 依赖 |

---

## 3. 开发计划（v3.66–v3.77）

> 版本只表示建议交付顺序，不改变既有版本号的单一来源（`CMakeLists.txt`）。
> 每一步都要求：默认构型 0 警告、无异常、跨平台可编译、对应编译开关可 OFF、测试覆盖失败路径与取消路径。

### v3.66 — P0 上下文与地址：`ConnectionContext` + `Address`（已完成，v3.66.0）

- **新增头/实现**：实际落位 `include/uvpp/transport/{address,context,kind}.h` + `src/transport/`，并保留 `uvpp/transport.h` / `transport_address.h` / `transport_context.h` 转发头。
- **`Address`**：`Kind { kIp, kDomain, kReflexive, kRelay, kCandidate }`，保存 `Endpoint`/域名+端口/候选类型/来源；
  `FromEndpoint`/`FromCandidate`/`ToEndpoint`（需要解析时返回 `UV_EAI_*` 错误）/`ToString`。
- **`ConnectionContext`**：`role`（accepted/dialed/p2p）、`tag`（`kClient`/`kP2pPeer`/`kServerToServer`）、
  `tenant`（可选短字符串）、`priority`（枚举，映射既有 QoS 档位）、`local`/`remote`、`transport::Kind`、
  `connection_id`、创建时间。
- **接入点**：`Stream` 暴露只读 `context()`（或由 `ConnectionManager` 持有 handle 附带 context）；
  `transport::Router::DialResult` 填充 context；`metrics::BridgeSink` 支持按 tag 分桶（低基数）。
- **开关**：`UVPP_TRANSPORT_CONTEXT`（默认 ON，零依赖、无额外线程）。
- **验收**：三类标签的 context 往返/不可变拷贝；`Address` 与 `Endpoint`/`ice::Candidate` 互转单测；
  metrics 标签分流单测；关闭开关后默认 API 不受影响。

### v3.67 — P0 多角色 + 统一连接管理器（已完成，v3.67.0）

- **`transport::Node`**：一个对象同时 `Listen`（TCP/QUIC/WS 等）、`Dial`、`AcceptP2pCandidate`；
  内部复用 `StreamServer`/`Router`/`p2p::Socket`，不复制协议栈。
- **`transport::ConnectionManager`**：按 `ConnectionContext` 管理所有活跃连接：
  - 保活（心跳/空闲超时）、建连超时（复用 `CancelToken`/`Deadline`）；
  - 重连策略（指数退避+抖动，可插拔）、熔断（复用 `circuit::Breaker`）、坏连接剔除；
  - 所有子任务挂在同一 `CancelSource` 树，`Close()`/根取消自动回收流、IO、定时器；
  - 策略接口 `ConnectionPolicy`（`OnConnected`/`ShouldEvict`/`ReconnectDelay`/`OnState`），默认实现保持现有 `Router` 行为。
- **开关**：`UVPP_TRANSPORT_MANAGER`（默认 ON；若业务只用裸流可关闭）。
- **验收**：同进程监听+出站+P2P 候选接收并发；取消根任务回收所有连接；坏连接自动剔除与
  `Breaker` 半开探测联动；重连退避时间可注入测试时钟。
- **落地**：`include/uvpp/transport/{manager,node}.h` + `src/transport/{manager,node}.cc`；
  `UVPP_TRANSPORT_MANAGER`；`tests/unit/transport/manager_test.cc`；全量 717 tests 通过。

### v3.68 — P0 统一流与能力协商

- **统一流适配**：`ws::Connection` 与 `p2p::Mux` 的流通过 `transport::StreamAdapter` 适配为 `Stream`；
  统一 `Read/Write/WriteV/WriteShared/Drain/Shutdown/WaitClosed/Cancel` 语义与背压测试矩阵。
- **`transport::Capabilities`**：基于 `tlv` 编码的建联首包能力交换，字段：
  `version`、`transports` 位图、`encryption`、`fec`、`compression`、`cc`、`multipath`、`roles`；
  两端取交集并输出 `NegotiationResult`；不支持字段忽略，未知扩展透传；旧对端无能力包时走默认降级。
- **场景默认策略**：`CapabilityPolicy` 按 `tag` 提供默认值（客户端/服务器间/P2P 可不同）。
- **开关**：`UVPP_TRANSPORT_NEGOTIATE`（默认 ON；能力包可通过配置关闭）；流适配器独立开关
  `UVPP_TRANSPORT_ADAPTERS`（默认 ON）；两者关闭时不编译对应源文件并导出
  `UVPP_HAS_TRANSPORT_NEGOTIATE=0` / `UVPP_HAS_TRANSPORT_ADAPTERS=0`。
- **验收**：TCP/KCP/QUIC/WS/P2P 上的能力交换与降级；未知能力兼容；每个流适配器跑同一套读写/半关/取消测试。
- **落地（已完成）**：`include/uvpp/transport/{capabilities,stream_adapter}.h` +
  `src/transport/{capabilities,stream_adapter}.cc`；`transport::cap` 位常量覆盖 transports/encryption/fec/
  compression/congestion/multipath/roles，`Capabilities` 经 `tlv::Writer`/`tlv::Map` 编解码，未知字段透传，
  缺失/非法 version 返回 `UV_EPROTO`；`Negotiate` 取交集并给出 `compatible`/`legacy_peer`，
  `ExchangeCapabilities` 以 4 字节大端长度 + TLV 交换；`CapabilityPolicy` 按 `ConnectionTag` 给默认角色/传输；
  `WsStreamAdapter`（依赖 `UVPP_HTTP`）把 WS 数据消息映射为字节流、关闭帧映射 `UV_EOF`，
  `P2pStreamAdapter` 通过 `SendFn` + `Pump()`/`OnDatagram()` 驱动 `p2p::Mux`，窗口满/无数据时 1ms 协作让出并响应
  `CancelToken`；`tests/unit/transport/{capabilities,stream_adapter}_test.cc`（6 个用例）；全量 **724 tests, 0 failed**；
  关闭两个开关的独立构型编译通过。

### v3.69 — P1 ICE 套件增强（Trickle + 策略）

- `ice::Agent` 增加 Trickle 候选回调与 `AddRemoteCandidate` 增量通知；保留一次性交换兼容。
- `ice::SelectionPolicy`：直连优先、中继兜底、RTT/丢包/成本权重；候选优先级与 foundation 可配置。
- 复用现有 `stun::`/`turn::`/`nat::`，不新增第三方库；DTLS 不在此版本。
- **验收**：Trickle 与标准 ICE 两种流程都能连通；候选到达顺序打乱仍能选出同一对；
  中继回落触发条件与错误码明确；跨族/IPv6 回归。
- **落地（已完成）**：`include/uvpp/ice.h` + `src/ice.cc`：
  - Trickle：`AgentOptions::trickle`、`on_local_candidate` / `on_local_candidates_complete` 回调；
    `SignalEndOfLocalCandidates()`、`SignalEndOfRemoteCandidates()`、`remote_candidates_complete()`；
    `AddRemoteCandidate()` 增量入表并通过 loop 内 `Event` 唤醒等待中的 Controlling `Connect()`，检查进行中
    新到的候选会在下一轮候选对重建时被纳入；`Connect()` 返回错误码明确：无候选且对端结束 `UV_ENOENT`，
    候选全部失败且对端结束 `UV_ETIMEDOUT`，被策略禁用中继且无直连可用 `UV_EHOSTUNREACH`，取消 `UV_ECANCELED`。
  - `SelectionPolicy`：`prefer_direct` / `allow_relay` / `relay_fallback`、`cost_weight` / `rtt_weight` /
    `loss_weight`、可选 `quality`（RTT/丢包提示）、`priority` 与 `foundation` 钩子；`PairScore` 越低越优先；
    `candidate_pairs()` 导出按策略过滤排序的候选对计划（直连优先、中继兜底；同分按 pair priority、foundation、
    地址确定性排序，与远端候选到达顺序无关）。
  - 测试：`tests/unit/transport/ice_trickle_policy_test.cc`（8 个用例：评分/钩子、乱序候选对顺序、回调与结束标记、
    等待增量候选、检查中新增候选、结束/取消错误码、relay 策略 `UV_EHOSTUNREACH` 与回落排序、IPv6 Trickle 连通）；
    全量 **732 tests, 0 failed**。

### v3.70 — P1 多路径评估与迁移 hint

- `transport::PathSet`：给一组候选/路由并行探测（RTT/丢包/带宽/成本），选主路径并保留备路径；
  切换时通过 `Stream` 适配层保持上层无感；与 `transport::Router` fallback 复用状态机。
- `MigrationHint`：Wi-Fi/蜂窝切换事件后执行 QUIC 迁移（msquic 支持范围内）或
  `ice::Agent::Restart`/重连；业务可配置「保持旧连接/立即迁移」。
- **验收**：模拟主路径劣化自动切换且无重复数据；迁移失败回退旧路径；Android/iOS/Windows 文件可编。
- **落地（已完成）**：`include/uvpp/transport/{path_set,migration}.h` + `src/transport/{path_set,migration}.cc`，
  编译开关 `UVPP_TRANSPORT_MULTIPATH`（默认 ON，PUBLIC 宏 `UVPP_HAS_TRANSPORT_MULTIPATH`）：
  - `transport::PathSet`：`PathCandidate`（id/name/endpoint/kind/cost）、`PathMetrics`（reachable/rtt_ms/loss_rate/
    bandwidth_mbps/status）、`PathHealth`（unknown/healthy/degraded/failed）；`Evaluate()` 并行探测所有路径
    （`probe` 钩子可注入；默认用单路由 `transport::Router` 拨号计时，`probe_timeout` 到时报 `UV_ETIMEDOUT`），
    按 `rtt_weight` / `loss_weight` / `bandwidth_weight` / `cost_weight` 计算越低越优的 score，阈值
    （`max_rtt_ms` / `max_loss_rate` / `min_bandwidth_mbps`）判 degraded，连续失败达
    `max_consecutive_failures` 判 failed；`Report()` 可喂入运行时遥测并即时重算。选 healthy 优先、按 score/id
    确定性排序的主路径与备路径；`auto_switch=false` 时保留仍可用的旧主路径，主路径失效仍会切换；主路径变化
    触发 `on_switch` 事件（previous/primary/reason），`SwitchReason` 区分 initial/degraded/failed/better_score。
  - `transport::PathStream`：实现统一 `Stream` 接口的切换适配层；`SwitchTo()` 替换 active、递增 generation、
    取消旧流上挂起操作并关闭旧流；挂起的 Read/WriteV/WriteShared/Drain/Shutdown/WaitClosed 在检测到 generation
    变化且调用方未取消时自动在新流重试，已返回的字节不重放，因此切换不产生重复数据。
  - `MigrationCoordinator`：`MigrationHint`（from/to network、trigger、interface、roaming、generation）与
    `MigrationOptions`（`kKeepOldConnection` / `kMigrateImmediately`、`reconnect_on_failure`、`timeout`）；
    `OnNetworkSwitch()`/`OnHint()` 优先执行 `SetQuicMigrator` QUIC 迁移钩子（msquic 支持范围内由 QUIC 层绑定），
    其次 `SetIceAgent` 触发 `ice::Agent::Restart()`，最后按需 `SetReconnect` 新拨流并通过 `PathStream` 无缝换入；
    全部失败或超时（`UV_ETIMEDOUT`）时不触碰旧流，`MigrationOutcome::fallback_to_old=true` 并带 `status`，
    `MigrationStats` 记录 hints/kept_old/migrated/reconnected/fallback/failures。
  - 测试：`tests/unit/transport/path_set_test.cc`（7 个用例：并行探测选主备、劣化/失效切换与 auto_switch、
    PathStream 切换无重复数据、保持旧连接与 QUIC 迁移、ICE Restart、迁移失败回退旧流、重连切换与超时回退）；
    全量 **739 tests, 0 failed**；关闭 `UVPP_TRANSPORT_MULTIPATH` 等开关构型编译并运行 726 用例通过；
    ASan 下 7 个新增用例通过；Android arm64（NDK r27c）`libuvpp.a` 构建通过、Windows x86_64（zig c++ 目标）
    `path_set.cc`/`migration.cc` 对象编译通过；iOS 仅依赖标准 C++/libuv 接口，正式验证仍走 macOS 构建节点。

### v3.71 — P1 接入控制、QoS 与安全策略

- `transport::AccessPolicy`：监听端口接入限速、IP/CIDR 白黑名单、每标签连接数配额；
  默认放过，服务器间可配宽松策略，客户端严格策略通过配置切换。
- `transport::QosPolicy`：把 `ConnectionContext::priority` 映射到 `WeightedQueue` 权重；
  `BudgetPolicy`（P2）可先落最小版本：按 tag 的基础带宽桶。
- `SecurityProfile`：封装客户端 TLS 校验、服务器间 mTLS（`require_client_certificate`）、
  证书轮换/到期预警；DTLS 已以 `UVPP_DTLS` 可选插件落地（`UVPP_TLS=ON` + `UVPP_DTLS=ON`，v4.12，socket-free 会话），不纳入默认构型。
- **验收**：限流/配额拒绝路径错误码；ACL 命中；mTLS 双向认证失败/成功；QoS 权重下高优先级不被后台流量饿死。
- **落地（已完成）**：`include/uvpp/transport/{access_policy,qos_policy,security_profile}.h` +
  `src/transport/{access_policy,qos_policy,security_profile}.cc`，编译开关 `UVPP_TRANSPORT_POLICY`（默认 ON，
  PUBLIC 宏 `UVPP_HAS_TRANSPORT_POLICY`）：
  - `transport::Cidr`（IPv4/IPv6/裸地址解析，IPv4-mapped 匹配）与 `transport::AccessPolicy`（白/黑名单、默认拒绝、
    每 tag/总连接配额、每 IP/全局限速，`UV_EACCES`/`UV_EMFILE`/`UV_EAGAIN`，move-only `AccessLease` RAII 归还，
    有界 peer 表、`Default`/`StrictClient`/`ServerToServer`/`AllowlistOnly` 预设）；`NodeOptions::access_policy`
    使 `Node::Listen()` 在 Adopt 前准入并在用户处理器结束时自动释放租约。
  - `transport::QosPolicy`（`TrafficPriority` → `throttle::Priority` 映射与 `WeightedQueue` 权重，`SignalingFirst`
    预设、`Push` 封装）与 `transport::BudgetPolicy`（按 tag 带宽令牌桶，`TryConsume`/`NanosUntil`/`Refund`/统计）。
  - `transport::SecurityProfile`（TLS client/server 与 mTLS client/server 预设、CA/默认信任库、mTLS 服务端
    `require_client_certificate`、`RotateCertificate` 原子轮换且失败保留旧上下文、`CheckExpiry` 支持注入时间）；
    TLS 关闭时 `Create`/`CheckExpiry` 返回 `UV_ENOTSUP`。
  - DTLS 保持为可选插件（v4.12 已落地 `UVPP_TLS=ON` + `UVPP_DTLS=ON`），不在默认构型内。
  - 验证：`tests/unit/transport/policy_test.cc` 9 用例；全量 **748 tests, 0 failed**；关闭
    `UVPP_TRANSPORT_POLICY`/`MULTIPATH`/`NEGOTIATE`/`ADAPTERS` 的独立构型 726 全绿；Windows x86_64（zig c++，无 TLS 宏）与 Android arm64（NDK r27c）
    新源文件对象编译通过。

### v3.72 — P1 通用分片传输与完整性钩子（落地，已完成）

- 在 `piece::`/`block::` 之上抽 `transfer::Range`（offset/length/unit）：支持 `Bytes`/`Pieces`/`Blocks` 三种单位、
  `Valid`/`Empty`/`End`/`Contains`/`Intersects`/`Intersect`/`Clamp`/`Split`/`Slice`，并与 HTTP Range 互转
  （`ToHttpHeaderValue`/`ParseHttpHeader`，多段请求明确 `UV_ENOTSUP`）。实现见 `include/uvpp/transfer/range.h`、
  `src/transfer/range.cc`。
- 抽 `transfer::PieceSource`（分片/范围拉取回调 + 分片/范围校验钩子 + 按源统计）与 `transfer::PieceFetcher`
  （协程化并行拉取、按在途最少选源、失败换源重试、校验失败累计达阈值自动隔离坏源、`Isolate`/`Reinstate`
  人工干预、取消传播、`AddSource`/`RemoveSource` 并发安全）；结果分别按分片序号与范围输入顺序返回，业务不依赖
  PCDN 命名。`pcdn::Scheduler`/`deploy::TaskManager` 仍作为上层策略使用，不需要修改即可共存。实现见
  `include/uvpp/transfer/piece_source.h`、`src/transfer/piece_source.cc`，聚合头 `include/uvpp/transfer.h`。
- 编译开关 `UVPP_TRANSFER_RANGE`（默认 ON，PUBLIC 宏 `UVPP_HAS_TRANSFER_RANGE`）；关闭后 `src/transfer/*`、测试与
  示例均不编译，`uvpp.h` 不引入额外依赖。
- **验收（已完成）**：`tests/unit/transfer_test.cc` 7 用例，覆盖 Range 单位/切分/交并/HTTP、PieceSource 回调与校验、
  并行重试与自动隔离、失败重试耗尽、预取消与在途取消、范围拆分/校验/并行度，以及 `Range::Pieces(3,2)` 与
  `pcdn::Scheduler::DemandRange(42,3,2)` 分片键对齐的 PCDN 兼容回归；示例 `examples/transfer_sync.cc` 用同一套
  `PieceFetcher` 完成 2 MiB 范围同步，坏镜像两次校验失败后自动隔离并由好镜像补齐（retries=2、
  verification_failures=2、bad_mirror_isolated=yes，exit 0）。
- 验证：全量 **755 tests, 0 failed**（97 组）；关闭 `UVPP_TRANSPORT_POLICY`/`MULTIPATH`/`NEGOTIATE`/`ADAPTERS`/
  `TRANSFER_RANGE` 的独立构型 **726 tests, 0 failed**；Windows x86_64（zig c++ 目标）与 Android arm64（NDK r27c）
  新源文件对象编译通过。

### v3.73 — P2 插件化外围能力（落地，已完成）

- 新增四个独立插件，开关默认 OFF、可按需单独开启：
  - `Discovery`（`UVPP_DISCOVERY`，PUBLIC 宏 `UVPP_HAS_DISCOVERY`）：`transport::Discovery` 管理不可变节点快照
    （version/refreshed_at/nodes），`NodeProvider` 抽象提供 `StaticNodeProvider`/`CallbackNodeProvider`/可选
    `DnsNodeProvider`（`UVPP_HAS_DNS`）；`Refresh` 校验空列表/空字段/重复 id/节点上限，失败保留旧快照并计数，
    未变化不升版本，变化通知 observer，预取消与 provider 取消正确传播。
  - `Tap`（`UVPP_TAP`，`UVPP_HAS_TAP`）：`tap::Tap` 装饰任意 `Stream`，默认关闭纯透传；支持确定性采样
    `sample_every`、总字节预算截断并标 `truncated`、按 `ConnectionTag` 过滤，事件携带方向/序号/时间戳/连接上下文，
    读写/取消/关闭/背压结果原样透传。
  - `Channel`（`UVPP_SIGNAL_CHANNEL`，`UVPP_HAS_SIGNAL_CHANNEL`）：`channel::Channel` 统一可靠流/数据报/复用三类
    通道；`StreamChannel` 做 4 字节大端长度前缀分帧（超限 `UV_EMSGSIZE`、畸形计入 `protocol_errors`）；
    `DatagramChannel` 基于 `Udp` + 有界入站队列（队满/超长丢弃计数），关闭后发送 `UV_EPIPE`、接收 `UV_EOF`。
  - `rpc::`（`UVPP_RPC`，`UVPP_HAS_RPC`）：24 字节大端帧头 + 请求/响应/通知/取消四类帧；`Client::Call` 协程化
    请求-响应，支持超时与外部取消并发送取消帧；`Server::On`/`OnNotify` 注册协程处理器，并发上限、坏帧/重复 id
    计数、取消转发到派生取消源；可直接跑在 TCP `Stream` 或 P2P `Mux` 流上。
- 聚合头 `include/uvpp/uvpp.h`、`transport.h` 条件接入；关闭开关时对应源码/PUBLIC 宏/测试对象不启用，
  不增加目标文件与外部依赖。
- **验收（已完成）**：新增 `tests/unit/transport/plugins_test.cc` 9 个用例（Discovery 刷新版本/校验/observer/取消与
  DNS，Tap 透传/采样/预算/过滤/错误，Channel 流分帧与复用、UDP 收发/丢弃/关闭，RPC 帧编解码与坏帧拒绝、TCP
  一元/通知/并发/未知方法、TCP 超时与显式取消传播、P2P mux 流回显与取消传播）；插件全开构型全量
  **764 tests, 0 failed**（98 组）；默认构型（插件全 OFF）**755 tests, 0 failed**（97 组）。

### v3.74 — 跨场景观测、文档与加固收口（落地，已完成）

- `metrics::Registry` 新增低基数标签注册 `AddLabeledCounter/AddLabeledGauge/AddLabeledHistogram`
  与 `MetricMeta/MetricSample::labels`，`Reporter` 按 `(name, labels)` 独立差分。
- 新增 `transport::ScenarioMetrics`（`UVPP_TRANSPORT_METRICS` 默认 ON，PUBLIC 宏
  `UVPP_HAS_TRANSPORT_METRICS`）：固定 4 个 `ConnectionTag` 桶输出连接数（attempts/opened/active/
  closed/failed/timeouts）、RTT 均值/直方图、重传率（retransmits/tx_packets）、打洞成功率
  （succeeded/(succeeded+failed)）与 pending 请求；快照保留 transport kind 细分；可作 MetricSink
  接在 `Router`/`Node`/`ConnectionManager`，`ice::AgentOptions::metric_sink` 输出带标签打洞事件，
  `rpc::Options::metrics/tag/transport` 接入在途/活动请求，`Create({&registry})` 可导出到 Reporter。
- 新增 `tests/unit/transport/observability_test.cc` 与 `examples/deploy_scenarios.cc`（同一进程
  client↔server、p2p_peer、server↔server 三场景共享 Node/ConnectionManager 与 ScenarioMetrics，
  打印按 tag 的连接/RTT/重传率/打洞成功率/pending 统计）。
- 更新 `README.md`、`docs/DESIGN.md`、`THIRD_PARTY_NOTICES.md`（无新增第三方依赖）。
- **验收（已完成）**：默认构型 **759 tests, 0 failed**（98 组）；四个 P2 插件全开构型
  **769 tests, 0 failed**（99 组，含 RPC pending 用例）；`deploy_scenarios` exit 0 输出三 tag；
  shared/shared、shared/static、static/shared、static/static 四种链接矩阵构建通过；插件全关且
  `UVPP_TRANSPORT_METRICS=OFF` 构型构建通过；无 OpenSSL/zlib/msquic 构型与 `UVPP_QUIC=ON` 构型库构建通过；
  Windows x64（Zig）、Android arm64（NDK）、macOS arm64（Zig）改动源文件对象编译通过；
  同时补上 `src/coro_io.cc` 的 `UVPP_HAS_FS` 关闭守护。详见 CHANGELOG 3.74.0。

### 后续专项规划（独立文档、分波推进）

- 协程基础设施对标 Go（启动/select/context/channel/同步原语/定时器/组合器）：`docs/PLAN-GO-COROUTINE-PARITY.md`。
- 对外接口完全协程化、风格统一、命名对齐：`docs/PLAN-API-CONVERGENCE.md`。
- 其余已登记专项：`PLAN-PROJECT-LAYOUT.md`、`PLAN-METADATA-STORE.md`、`PLAN-DEPENDENCY-ABSTRACTION.md`、
  `PLAN-DISK-CACHE-GC.md`、`PLAN-RESOURCE-QUERY.md`、`PLAN-DOWNLOAD-SCHEDULER.md`、
  `PLAN-KCP-CONV-MIGRATION.md`（KCP conv 协商、会话 Tag 与密文/明文双路径连接迁移，v4.03–v4.05）、
  `PLAN-CODEC.md`（统一底层二进制编解码 `util::codec`，TLV/KCP 首批迁移）。

---

## 4. 编译开关与轻量构型

| 开关 | 默认 | 作用 | 依赖 |
| --- | --- | --- | --- |
| `UVPP_TRANSPORT_CONTEXT` | ON | `Address`/`ConnectionContext`/指标标签 | 无 |
| `UVPP_TRANSPORT_MANAGER` | ON | `Node`/`ConnectionManager`/策略接口 | 无新增 |
| `UVPP_TRANSPORT_NEGOTIATE` | ON | 能力位图协商 | 无新增（复用 `tlv`） |
| `UVPP_ICE_TRICKLE` | ON | Trickle ICE 增量接口 | 现有 `ice`/`stun` |
| `UVPP_PATH_SET` | OFF | 多路径评估与迁移 hint | 复用现有传输/ICE |
| `UVPP_ACCESS_POLICY` | OFF | 接入限流/ACL/配额 | 现有 `throttle` |
| `UVPP_DTLS` | OFF | P2P DTLS 1.2/PSK 可选插件（需 `UVPP_TLS=ON`，v4.12） | OpenSSL（可选） |
| `UVPP_TRANSFER_RANGE` | ON | 通用分片/范围请求抽象 | 无新增（复用 `piece`） |
| `UVPP_TRANSPORT_METRICS` | ON | 按 tag 三场景观测 `ScenarioMetrics` | 无新增 |
| `UVPP_DISCOVERY` / `UVPP_TAP` / `UVPP_SIGNAL_CHANNEL` / `UVPP_RPC` | OFF | P2 插件（节点发现 / 流量镜像 / 信令通道 / 最小 RPC） | 无新增 |

> 轻量构型示例：`-DUVPP_TRANSPORT_MANAGER=OFF -DUVPP_TRANSPORT_NEGOTIATE=OFF -DUVPP_ICE_TRICKLE=OFF -DUVPP_TRANSFER_RANGE=OFF`
> 只保留 TCP/UDP/Pipe + `Stream` + 现有基础工具。

---

## 5. 指标与可观测性约定

- 统一前缀 `uvpp.transport.*`，核心维度：`tag=client|p2p_peer|server_to_server`、`transport=tcp|kcp|quic|ws|p2p`；
- 三场景分别可查：连接尝试/成功/失败/活跃、握手耗时 p50/p95/p99、RTT、重传、打洞请求/成功/失败/中继回落；
- 租户维度只允许低基数白名单，超过阈值自动折叠为 `other`，防止指标爆炸；
- 关闭 `UVPP_METRICS` 时所有埋点为编译期空操作，不增加热路径开销。

---

## 6. 给 Agent 的一句话计划

> uvpp 提供统一地址、流、连接上下文抽象，同一个进程同时支持客户端接入、P2P 节点建联、
> 服务器间通信；P0 统一连接管理器、协商能力、取消与超时模型；P1 提供 ICE 套件、多路径评估、
> mTLS、流量分级、分片传输；各类场景的策略（限流、选路、QoS）做成可插拔插件，
> 可编译关闭，不强制业务逻辑。
