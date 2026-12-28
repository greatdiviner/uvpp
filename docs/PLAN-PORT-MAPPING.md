# PLAN-PORT-MAPPING：端口映射设备发现与多协议端口映射能力

> 状态：**v5.56.0 补上“本机 IPv6 该用哪个”（`Socket::LocalIpv6()`：显式绑定优先，否则借路由表
`connect()` 取源地址、不发包；只认 `kGlobalUnicast`/`kUniqueLocal`）与一键针孔入口
`Socket::MapPinholeAuto()`，把 v5.53.0 要求调用方自己给 IPv6 的前提收进库内；v5.53.0 打通“针孔 → P2P 候选”：IGDv2 `AddPinhole` 只放行本机 IPv6+内部端口、网关不返回外部端点，所以 `mapping_lease::external_endpoint` 为空、`BuildMappingCandidate()` 必然 `UV_EINVAL`——本版补上 `BuildPinholeCandidate()` / `UpsertPinholeCandidate()`（候选端点 = {本机 IPv6, internal_port}，只认 `kGlobalUnicast`/`kUniqueLocal`，回环/链路本地/文档前缀/IPv4-mapped 一律 `UV_EADDRNOTAVAIL`），并把 `p2p::Socket::MapPortAuto` 的针孔路径收口（无本机 IPv6 客户端在发现前 `UV_EINVAL`、不再为针孔白跑一次 IPv4 内网查询、成功/续期都按 `lease.pinhole` 走 `BuildPinholeCandidate`）；v5.47.0 给 PCP `FILTER` 补上“整组换过滤”（`BuildPcpFilterReplacement` + `PortMapper/Socket::ReplacePcpFilters`：清空项+新过滤、沿用外部端口与租期、先校验后发包，失败不动旧租约）；v5.45.0 把 PCP `FILTER` 接到 `PortMapper`（`port_mapping_request::pcp_filters` + `allow_pcp_filter` 闸门，带过滤只走 PCP、绝不回退 NAT-PMP/UPnP，Renew 沿用、Release 不带）；v5.42.0 补上 PCP `FILTER` 选项（RFC 6887 §13.3）的线格式与受控入口：`PcpFilter` + `PcpEncodeMapFiltered`/`PcpDecodeMapFilters` + `Pcp::MapFiltered`（`pcp_peer_policy::allow_filter` 默认拒绝）；此前 v5.39.0 已把 IGDv2 IPv6 防火墙针孔接进 `PortMapper`（`ipv6_pinhole` 两态、`UniqueID` 进入租约、`Renew` 走 `UpdatePinhole`、`Release` 走 `DeletePinhole`）。真实网关/移动端平台矩阵与 ASan 在本云主机 BLOCKED（见 §18/§20/§22/§24/§26/§28/§30）**。排期 **v5.22.0–v5.56.0**，依赖 `PLAN-IP-NAT-DISCOVERY`（NAT 画像/缓存/候选策略）与 `PLAN-CLOCK`（`clock::uptime_ns()`）。
> 输入需求：补充端口映射设备发现能力，补充缺失的各种端口映射能力，增强设备 P2P 打洞成功率。

---

## 1. 结论前置与现状盘点

现有 `include/uvpp/p2p/nat.h` / `src/p2p/nat.cc` 已实现：

- **NAT-PMP（RFC 6886）**：`nat::Pmp` 的 `ExternalAddress` / `Map` / `Unmap`，公开线格式 `PmpEncode*` / `DecodePmp*`；`p2p::Socket::ExternalAddress` / `MapPort` 复用主 UDP socket 发 NAT-PMP（保证映射落在真正收发数据的端口）。
- **PCP（RFC 6887）`MAP` 仅 IPv4**：`nat::Pcp` 独立 socket 的 `Map`/`Unmap`；`Pcp::Create` 遇 IPv6 网关返回 `UV_ENOTSUP`。
- **默认网关**：`FindDefaultGatewayIpv4()` 读取 IPv4 默认路由（Linux/Android `/proc/net/route`、macOS/iOS `PF_ROUTE`、Windows `GetBestRoute`）。
- **测试**：`tests/unit/p2p/test_nat.cc` 用本地假网关覆盖 NAT-PMP/PCP 正常、拒绝、重传、取消、nonce/错误、IPv6 不支持。

明确缺失（本计划补齐）：

| 缺口 | 影响 |
|---|---|
| 没有统一**端口映射设备发现**：不会主动判断局域网网关到底支持 NAT-PMP / PCP / UPnP IGD（v1/v2）中的哪一种，协议探测与回退靠调用方硬编码 | 家庭路由器大多只开 UPnP IGD 或只开 PCP；盲选一种协议导致映射经常失败，只能退回中继 |
| **UPnP IGD 完全未实现**（无 SSDP `M-SEARCH`、description XML 解析、SOAP `AddPortMapping`/`DeletePortMapping`/`GetExternalIPAddress`/`GetGenericPortMappingEntry`、IGDv2 `WANIPConnection:2`） | 失去覆盖面最广的家宽端口映射通路 |
| **PCP 能力不全**：仅 `MAP` v4；缺 IPv6 pinhole、`ANNOUNCE`、`PEER`（端口集/对端显式映射）、`THIRD_PARTY`/`FILTER` 受控选项、结果码细分与重试抖动 | IPv6-only / 双栈网络无法通过 PCP 开 pinhole；对称 NAT 下无法用 PEER 提高可预测性 |
| **NAT-PMP/PCP 未接入统一管理**：`Socket::MapPort` 只发 NAT-PMP，不会自动升级 PCP；没有租约续期、端口冲突重试、协议回退、失败熔断 | 映射过期后对端候选失效；网关不支持 NAT-PMP 时即使支持 PCP 也不可用 |
| **映射结果未接入候选生成/打洞**：映射出的外网端点没有作为可直连候选注入 P2P；没有按映射协议做端口保持/预测/重试；映射丢失无重测触发 | 已有映射没有转化为打洞成功率；NAT 变化/租约失效后仍用旧候选 |
| **可观测性不足**：无发现耗时、各协议尝试/拒绝/超时、租约到期/续期、外部端口冲突、映射生命周期指标 | 线上无法判断是网关不支持、被拒绝、租约过期还是防火墙拦截 |
| **平台差异**未收口：Android 多网络/蜂窝切换、iOS 本地网络权限、Windows 多默认网关、IPv6 网关发现 | 移动端/双网卡主机上发现到错误网关或无法发现 |

---

## 2. 目标与非目标

**目标：**

1. **发现**：给定 Loop 和可选配置，在一次预算内发现本机可达的端口映射设备（NAT-PMP、PCP、UPnP IGDv1/v2，按平台可配置开关），输出结构化设备列表与能力（协议、地址族、TCP/UDP、最大租期、控制 URL、可信度/优先级）。
2. **映射**：统一 `PortMapper` 选择可用协议完成映射；**NAT-PMP/PCP 必须从 `p2p::Socket` 主 UDP socket 发出**（映射绑定源端口，测试与生产一致）；UPnP 通过网关控制面 SOAP 映射到主 socket 的本地端口，不要求从主 socket 发 SOAP。
3. **续期与回退**：租约按授予时长的一半在 `clock::uptime_ns()` 上续期；网关拒绝/超时/协议不支持时按确定顺序回退且对失败协议做短期熔断；网络变更立即失效重发现；映射丢失回调通知 P2P 重测/降级。
4. **打洞增强**：映射成功后的外网端点进入 P2P 直连候选并标注来源（NAT-PMP/PCP/UPnP/STUN）；在对称 NAT + PCP/UPnP 支持的场景优先使用固定外部端口（端口保持），减少随机端口不可预测性；映射失败不阻塞原有打洞/中继路径。
5. **可测与可诊断**：全部协议编解码/状态机纯逻辑无网络可测；假网关/假 SSDP/假 SOAP 服务端覆盖；结构化指标与日志事件；不新增 C++ 异常、不引入第三方依赖。

**非目标：**

- 不做通用 UPnP 设备控制/媒体服务，不做 SSDP 全网设备发现以外的服务发现；
- 不绕过网关鉴权、不实现端口映射的远程管理；
- 默认不启用 `THIRD_PARTY`、不开放任意 `FILTER` 规则、不做公网端口扫描；
- 不替代 TURN 中继；映射失败时中继仍为兜底；
- 不修改公网标准 STUN/TURN 服务。

---

## 3. 架构与模块落点（不新增顶层平行目录）

| 能力 | 公共头 / 源文件 | 说明 |
|---|---|---|
| 现有 NAT-PMP / PCP | `include/uvpp/p2p/nat.h`、`src/p2p/nat.cc` | 保留现有 API/线格式；扩展 `nat::` 能力 |
| 端口映射设备发现 | 新增 `include/uvpp/p2p/nat_gateway.h`、`src/p2p/nat_gateway.cc` | `nat::GatewayDiscovery`：并发探测 NAT-PMP/PCP/SSDP；统一结果与缓存 |
| UPnP IGD 编解码/客户端 | 新增 `include/uvpp/p2p/nat_upnp.h`、`src/p2p/nat_upnp.cc` | SSDP M-SEARCH/响应、XML description 解析、SOAP Action 编解码、极简 HTTP/1.1 control 请求（走 `transport`，不依赖 `web`，满足层检查 `p2p` 允许集合） |
| 统一映射管理 | 新增 `include/uvpp/p2p/port_mapper.h`、`src/p2p/port_mapper.cc` | 协议选择、租约续期、回退/熔断、状态机、事件与统计 |
| P2P 主 socket 接入 | `include/uvpp/p2p/p2p.h`、`src/p2p/p2p.cc` | 复用 `Socket` 已有主 UDP 分发：NAT-PMP/PCP 线格式在主 socket 收发；暴露 `MapPortAuto` / `ReleasePortMapping` / 映射状态与回调 |
| 候选/打洞集成 | `include/uvpp/p2p/nat_discovery.h` / `.cc`、P2P 候选生成调用方 | 复用 `nat_link_strategy`；注入 mapped 外网端点候选、端口保持/预测策略；与 `PLAN-IP-NAT-DISCOVERY` 的 cache 失效联动 |
| 独立诊断示例 | `examples/p2p/port_mapping_probe.cc`（后续） | 发现→映射→续期→卸载全流程打印 |

依赖方向保持：`p2p` 仅依赖 `core/platform/transport/resilience`，**不引入 `web`**；UPnP 的 SOAP HTTP 请求使用 `transport::TcpStream`/`TcpClient`（局域网明文 HTTP，仅访问网关 `LOCATION` 同主机的 control URL），不调用 `http::Client`。SSDP 使用独立临时 UDP socket（多播 M-SEARCH 不污染主 P2P 映射），发现到网关后 NAT-PMP/PCP 映射仍走主 socket。

---

## 4. 数据模型（草案）

```cpp
namespace uvpp::nat {

enum class mapping_protocol : std::uint8_t {
  kUnknown = 0,
  kNatPmp,      // RFC 6886
  kPcp,         // RFC 6887
  kUpnpIgd,     // UPnP IGD WANIPConnection/WANPPPConnection
};

struct gateway_device {
  mapping_protocol protocol = mapping_protocol::kUnknown;
  Endpoint gateway;                 // 网关地址（NAT-PMP/PCP 为默认网关:5351；UPnP 为 control 主机）
  Endpoint control_endpoint;        // UPnP: LOCATION 解析出的 host:port；其他为空
  std::string control_url;          // UPnP: controlURL 路径
  std::string service_type;         // WANIPConnection:2 / WANIPConnection:1 / WANPPPConnection:1
  std::string model_name;           // 仅诊断，不参与决策
  bool supports_ipv4 = false;
  bool supports_ipv6 = false;
  bool supports_udp = true;
  bool supports_tcp = true;
  bool supports_peer = false;       // PCP PEER
  std::uint32_t min_lifetime_seconds = 0;
  std::uint32_t max_lifetime_seconds = 0;
  std::uint16_t priority = 0;       // 越大越优先，由发现层按协议/能力给出
  std::uint32_t rtt_ms = 0;
  std::int32_t last_error = 0;      // 最近一次探测失败原因（0=成功）
  bool usable = false;
};

struct gateway_discovery_options {
  bool enable_natpmp = true;
  bool enable_pcp = true;
  bool enable_upnp = true;
  std::chrono::milliseconds total_budget{1500};
  std::chrono::milliseconds per_probe_timeout{400};
  Endpoint explicit_gateway;        // 空=读取系统默认网关；多网卡测试可显式指定
  bool allow_link_local_upnp = false; // 默认只接受与网关同主机的 LOCATION
  std::uint32_t max_description_bytes = 64 * 1024;
};

struct port_mapping_request {
  mapping_protocol preferred = mapping_protocol::kUnknown; // kUnknown = 自动选择
  Protocol protocol = Protocol::kUdp;                     // UDP/TCP/（预留 PCP pinhole）
  std::uint16_t internal_port = 0;                         // 0=使用主 socket 端口
  std::uint16_t suggested_external_port = 0;               // 0=网关分配；P2P 端口保持时可指定
  std::uint32_t lifetime_seconds = 7200;
  std::string description;
  bool allow_pcp_peer = false;                             // 默认关闭
  bool allow_third_party = false;                          // 默认关闭且需显式白名单
};

enum class mapping_state : std::uint8_t {
  kIdle = 0, kDiscovering, kMapping, kActive, kRenewing, kFailed, kClosed,
};

struct mapping_lease {
  mapping_protocol protocol = mapping_protocol::kUnknown;
  mapping_state state = mapping_state::kIdle;
  Mapping mapping;                    // 复用现有 nat::Mapping
  Endpoint external_endpoint;         // 可注入候选的外部地址:端口
  std::uint64_t granted_at_ns = 0;    // clock::uptime_ns()
  std::uint64_t expires_at_ns = 0;
  std::uint64_t renewal_at_ns = 0;    // 默认一半租期，提前上限/下限夹取
  std::uint32_t requested_lifetime_seconds = 0;
  std::int32_t last_error = 0;
  std::uint32_t attempt_count = 0;
  bool from_cache = false;
};

}  // namespace uvpp::nat
```

说明：`mapping_protocol`/`gateway_device`/`port_mapping_request` 为发现与映射公共输入；`mapping_lease` 由 `PortMapper` 维护，P2P 只读快照。所有超时/租约时间使用 `clock::uptime_ns()`（不使用墙钟/`continuous`；休眠期间网关链路不存在，唤醒后按网络变化/到期触发重测）。

---

## 5. 分工作包

### P1. 端口映射设备发现（`nat::GatewayDiscovery`）

- **NAT-PMP 探测**：对默认网关 `:5351` 发 `Address Query`（已公开线格式），收到合法应答 → `kNatPmp`、记录公网地址、映射能力；网关回 `unsupported version` 立即标记不支持，不再重试；超时按 `per_probe_timeout` 只试 1 个周期，不占用 2 分钟默认重试（发现探测有总预算）。
- **PCP 探测**：对网关 `:5351` 发最小 `MAP`（internal_port=当前主端口，lifetime 短/0 或 `ANNOUNCE` 仅用于探测，按 RFC 6887 探测可发 `ANNOUNCE` 不产生映射；若实现初期只做 `MAP` 探测，必须用可立即删除的短租约或 `lifetime=0` 的 `MAP` 请求，避免遗留映射）→ 校验 PCP 应答版本/nonce/结果码，记录 `kPcp`、IPv4/IPv6 能力、是否支持 `PEER`；`PCP` 与 `NAT-PMP` 共用 5351，按应答版本首字节区分，探测可并发但每个端点独立事务/取消。
- **UPnP IGD 探测**：独立 UDP socket 发 SSDP `M-SEARCH`（IPv4 `239.255.255.250:1900`，可选 IPv6 `[FF02::C]:1900`），`ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1`（兼容 `:2`/`WANIPConnection`）；收集 `LOCATION`（限制同一私网/回环主机、最多 N 个、去重、大小/超时上限），用极简 HTTP GET 拉取 description XML（大小上限 64 KiB、解析深度/节点数上限、无 `DOCTYPE`/外部实体解析），查找 `WANIPConnection:2`、`WANIPConnection:1`、`WANPPPConnection:1` 的 `controlURL` + `serviceType` + `SCPDURL`；必要时 GET SCPD 确认可用 action 并读取允许的最小/最大租期；`LOCATION` 主机与网关同链路/同主机的校验防止 SSRF；**不向任意主机发 SOAP**。
- **统一结果**：`Discover()` 在总预算内返回 `gateway_devices`（按可用性/能力/优先级排序）；发现结果按短 TTL（默认 30 min 或网络变更失效）缓存，失败协议写入负缓存（带退避）避免每次建联都做 SSDP。
- **平台**：Linux/macOS/Windows 先走 IPv4 默认网关；Android/iOS 仅使用系统允许的本地网络接口（iOS 本地网络权限被拒返回 `UV_EACCES`，不重试风暴）；IPv6 网关发现作为后续子项（PCP over IPv6 / UPnP IPv6 control），不可用时显式记录原因。

### P2. 补齐缺失的端口映射协议能力

- **UPnP IGD（`nat::UpnpIgd` / `nat_upnp`）**：
  - SOAP Action：`GetExternalIPAddress`、`AddPortMapping`、`DeletePortMapping`、`GetSpecificPortMappingEntry`、`GetGenericPortMappingEntry`；`WANIPConnection:2` 优先，失败回退 `WANIPConnection:1`/`WANPPPConnection:1`；
  - `AddPortMapping`：`NewProtocol`（UDP/TCP）、`NewExternalPort`（0 由实现挑/遍历本地高位端口）、`NewInternalPort`（主 socket 端口）、`NewInternalClient`、`NewEnabled=1`、`NewPortMappingDescription`、`NewLeaseDuration`；解析 UPnP 错误码（718 ConflictInMappingEntry、725 OnlyPermanentLeasesSupported、726 RemoteHostOnlySupportsWildcard、401/501 等）并映射为 libuv 负错误码 + 诊断字段；
  - 端口冲突：按配置范围（默认 49152–65535 或调用方指定）最多尝试 N 次；`726` 时改用 remote host 通配/调整字段重试；`725` 时按网关最大租期降级并标注；
  - IPv6 pinhole（`WANIPConnection:2` 支持时）列为可选增强，默认关闭。
- **PCP 扩展**：
  - 解除 `Pcp::Create` 对 IPv6 网关的 `UV_ENOTSUP`：支持 IPv6 地址族与 `MAP` 的 IPv6 pinhole；
  - `ANNOUNCE`（能力/生命周期公告）、`PEER`（显式对端地址/端口映射，受配置白名单与调用方显式开启；写入默认关闭）、`THIRD_PARTY` 默认拒绝（`UV_EACCES`），`FILTER` 仅白名单受控开放；
  - `PCP` 结果码细分（`UNSUPP_VERSION`/`NOT_AUTHORIZED`/`NO_RESOURCES`/`UNSUPP_OPCODE`/`UNSUPP_OPTION`/`MALFORMED_REQUEST` 等）保留在结构化错误字段，便于上层回退而不是一律 `EPROTO`；
  - 重传按 RFC 6887 退避加随机抖动（使用 `Random`/`RandomBytes`），避免多客户端同步风暴；`PcpOptions` 增加 `gateway_port`（已有）与 IPv6 支持说明。
- **NAT-PMP**：补 `PMP` 外部地址缓存与错误细分透传（`UV_EACCES`/`UV_ENOTSUP`/`UV_ETIMEDOUT` 已有，保留并补结果码原文）；`Socket::ExternalAddress/MapPort` 继续走主 socket，线格式不变。

### P3. 统一端口映射管理（`nat::PortMapper` + `p2p::Socket`）

- **状态机**：`Idle → Discovering → Mapping → Active → Renewing → Active`；失败进入 `Failed` 并按指数退避；`Close/Unmap` → `Closed`。
- **协议选择**：优先顺序可配置（默认：显式 preferred > PCP（若网关支持且 v4/v6 匹配）> NAT-PMP > UPnP IGD）；每个协议失败结果写熔断表（例如 `UV_ENOTSUP` 缓存至网络变更/长 TTL，超时短 TTL），避免每次重试都打网关。
- **主 socket 约束**：NAT-PMP/PCP 映射请求必须由 `p2p::Socket` 主 UDP socket 发出（`impl_->NatQuery` 或等价公共 wire 接口），禁止为了映射另开 socket；UPnP 只需 `internal_port`/`internal_client` 与主 socket 一致，SOAP 控制面独立 TCP；`Socket::MapPortAuto(request, options)` 返回 `mapping_lease`，并为真实映射填入 `external_endpoint`。
- **续期/清理**：在 `renewal_at_ns = granted_at + max(min(granted/2, 1800s), 30s)` 到期前续期；重复续期失败进入重发现/回退；析构或显式 `ReleasePortMapping()` 默认发送删除（可配置 `leave_on_exit`）；租约到期自动从候选撤回并回调 `on_mapping_lost`。
- **网络变更/缓存联动**：复用/对接 `NatProfileCache::InvalidateOnNetworkChange()`（或同一 network generation）——网络变化立即清空发现缓存、熔断表和活动租约状态并重发现；主 socket 端口变化时重新映射（旧映射删除失败尽力而为）。
- **事件/统计**：`GatewayDiscoveryStats`（各协议探测次数/成功/超时/拒绝、发现耗时、SSDP 响应数、XML 解析失败数）与 `PortMapperStats`（映射尝试/成功/续期/删除/冲突重试/回退次数、当前协议、租约剩余）；错误字段保留协议原始结果码。

### P4. P2P 打洞增强（接入候选生成与路径探测）

- **直连候选注入**：映射成功（`mapping_lease.state == kActive` 且 `external_endpoint` 有效）时，把 `external_endpoint` 以 `P2pReachability::kDirectPublic`（UPnP/NAT-PMP/PCP 得到的公网端口映射）加入本地候选，优先级高于仅 STUN 反射候选；候选带来源 TLV/字段（协议、租约到期、是否固定外部端口），去重规则：同 `(family, port)` 保留最高优先级。
- **与 `PLAN-IP-NAT-DISCOVERY` 策略协同**：`EvaluateNatLinkStrategy()` 结果决定是否优先 IPv6/直连/中继；`ApplyNatPolicyToCandidates()` 在映射候选存在时不再把该地址族判为仅打洞；映射失败保持原打洞/中继路径，不阻塞建联。
- **端口保持与对称 NAT**：
  - 对 `symmetric` 或 `port_restricted` 且网关支持 NAT-PMP/PCP/UPnP（能得到固定外部端口）的场景，优先请求保持本地端口（`suggested_external_port = internal_port`，冲突时按范围递增并记录实际端口），作为可预测候选；
  - PCP `PEER` 仅显式开启后用于对端显式映射/端口集探测，默认关闭避免成为端口扫描工具；
  - 映射的外部端口在 ICE/UVNP 候选交换中与 srflx/host 候选同时发布，按 `nat_link_strategy` 排序；若对端只支持 host 候选，仍可用映射端口直连。
- **失效处理**：租约到期/续期失败/网络变更回调 `on_mapping_lost(protocol, reason)`，P2P 更新候选、取消旧路径探测、触发一次低优先级重发现；与连续失败 ≥3 次/60s 的重测触发共享 `NatProfileCache` 失败计数。
- **与现有单端口复用兼容**：映射只改变网关侧 NAT 表项，不新增数据面 socket；主 socket 仍是一个 `RecvStart` 分发 STUN/NAT-PMP/PCP/KCP；PCP 数据面仍走既有 P2P 传输协商（QUIC/KCP）。

### P5. 可观测性与诊断入口

- 结构化日志事件（可选接入 `observability/log`，p2p 不强制依赖）：`nat.gateway.discovered`、`nat.gateway.probe_failed`、`nat.mapping.added/renewed/lost/removed`、`nat.mapping.conflict`；字段含协议、网关、内/外部端口、租约、结果码、耗时（`uptime_ms`）、network generation。
- 指标计数（可接 `metrics::Registry` 或 `stats()` 快照）：发现各协议成功/失败、映射成功/失败/回退、续期次数、外部端口冲突、SSDP/XML/SOAP 错误。
- 独立示例/诊断命令（后续）：`examples/p2p/port_mapping_probe.cc --discover --map udp` 打印发现结果、映射 lease、续期与删除结果，便于家庭路由器/真机联调。

---

## 6. 顺序与版本排期

| 版本 | 内容 | 验收出口 |
|---|---|---|
| **v5.22.0（已完成）** | 发现框架 + NAT-PMP/PCP 探测 + SSDP/UPnP description 解析 + `gateway_device`/缓存；不改 `Socket` 数据面 | 假网关/假 SSDP/假 XML 测试全绿；`Discover()` 在预算内返回正确协议与能力；负缓存/网络失效生效 |
| **v5.23.0** | `nat_upnp` SOAP 客户端（GetExternalIPAddress/Add/Delete/GetSpecific/GetGeneric）+ `PortMapper` 状态机 + `p2p::Socket::MapPortAuto/ReleasePortMapping`（NAT-PMP/PCP 走主 socket）+ 续期/回退/熔断 | 假 UPnP/假 PCP/PMP 网关测试覆盖成功/冲突(718)/仅永久租期(725)/拒绝/超时/续期/删除；主 socket 源端口断言一致 |
| **v5.24.0** | PCP IPv6 pinhole/ANNOUNCE/PEER（受控）、候选注入与端口保持策略、失效回调、指标/统计 | `nat_discovery` 策略单测 + 映射候选注入单测；对称 NAT 端口保持用例；租约丢失重测用例 |
| **v5.26.0** | 能力收口：PCP `THIRD_PARTY`（默认 `EACCES`+白名单）、主 socket PCP IPv6 pinhole（`LocalAddressToward`，解掉 `UV_ENOTSUP`）、映射结果并入 `NatProfileCache` 连续失败计数（`on_connect_result`/`connect_result_sink`） | 线格式往返/坏包拒绝、策略门三态、失败计数与成功归零、IPv6 回环假网关 Map 全绿；全量测试与层检查通过；真实 IPv6 网关/`FILTER` 选项仍待平台验证 |
| **v5.25.0** | P5 结构化诊断事件 + `port_mapping_probe` 示例；平台真机/netns 网关矩阵（OpenWrt/miniupnpd/UPnP IGDv2、PCP server、NAT-PMP）、IPv6 pinhole、Android/iOS 本地网络行为、性能/功耗 | 事件/示例单测与示例语法检查通过；全量测试、层检查通过；真实网关/移动端/ASan 在云主机 **BLOCKED**（见 §18，假网关证据见测试） |
| **v5.35.0** | IPv6 SSDP 发现（`[ff02::c]:1900` + `WANIPv6FirewallControl` ST、同主机校验、`AF_INET6` LOCATION）与 IGDv2 IPv6 防火墙针孔客户端（Add/Update/Delete/GetPinholePackets/CheckPinholeWorking、701–708 错误码细分）；`gateway_discovery_options` 收成平凡可拷贝以规避 GCC 11 协程帧缺陷 | 假 SOAP/假 SSDP 全链路、错误码映射、prvalue 实参回归全绿；ON 1378 / OFF 1157 全量通过；真实 IPv6 网关与运营商 pinhole 行为待平台验证（§22） |
| **v5.39.0** | `PortMapper` 接通 IPv6 防火墙针孔：`port_mapping_request::ipv6_pinhole`（`remote_host`/`remote_port`/`internal_client`，选项 `upnp_ipv6_internal_client`）、`FindPinholeDevice` 选防火墙命名空间、`Map → GetFirewallStatus → AddPinhole`、`Renew → UpdatePinhole`（704 不熔断，回退重新 AddPinhole）、`Release → DeletePinhole`；`Mapping::pinhole_unique_id` 与 `mapping_lease::pinhole/pinhole_unique_id` | 假 SOAP 网关 5 项全绿（请求序列/命名空间、入参状态门、生命周期、704 回退、设备选择）；ON/OFF 全量通过；真实 IPv6 网关待平台验证（§24） |
| **v5.42.0** | PCP `FILTER` 选项线格式（`PcpFilter` 24 字节 TLV、IPv4 必须用 96..128 的映射前缀长度、`prefix 0` = 清空）、`PcpEncodeMapFiltered` / `PcpDecodeMapFilters`、`Pcp::MapFiltered`（`allow_filter` 默认 `UV_EACCES`，空列表 / 非法项 / lifetime 0 都 `UV_EINVAL`） | `nat_pcp_filter` 3 项（编解码与校验、解析健壮性、策略门 + 回环假网关 84 字节请求 + 结果码 13 → `UV_ENOSPC`）；真实网关对 FILTER 的支持仍 BLOCKED |
| **v5.45.0** | `PortMapper` 接通 PCP `FILTER`：`port_mapping_filter` 文本形态 + `port_mapping_request::pcp_filters` + `port_mapper_options::allow_pcp_filter`（默认关，未开 `UV_EACCES`）；带过滤只走 PCP、`enable_pcp=false` → `UV_ENOTSUP` 不回退；`PcpEncodeMap` 用 `request.filters`；Renew 沿用、Release 不带；`p2p::Socket::PcpMapPort` 透传 | `port_mapping_v545` 4 项（编解码载具、闸门/校验 0 次发现 0 次调用、假 backend 转发/续期/释放、`Pcp::Map(request{filters})` 同闸门 + 回环假网关 84 字节）；真实网关 FILTER 仍 BLOCKED |
| **v5.47.0** | PCP FILTER 整组换过滤：`BuildPcpFilterReplacement()`（`{清空项, 新过滤...}`，空列表=清空全部）、`PortMapper::ReplacePcpFilters(filters, token)`（活动 PCP 租约上同端口同租期重发 MAP；ENOENT/ENOTSUP/EACCES/EINVAL 都先拒绝不发包；成功后续期沿用新过滤）、`p2p::Socket::ReplacePcpFilters` 透传 | `port_mapping_v547` 4 项（builder、闸门与校验 0 次新调用、假 backend 6 次调用覆盖 Map/Replace/Renew/清空/Release、Socket 未映射 ENOENT）；真实网关 FILTER 替换语义仍 BLOCKED |
| **v5.53.0** | IPv6 针孔 → 直连候选：`BuildPinholeCandidate(lease, local_ipv6, id, priority)`（端点 `{local_ipv6, internal_port}`，`kDirectPublic`；只收 `kGlobalUnicast`/`kUniqueLocal`）、`UpsertPinholeCandidate()`（去重规则与普通映射共用）、`Socket::MapPortAuto` 针孔路径收口（客户端缺失/IPv4 → 发现前 `UV_EINVAL`，不白跑 IPv4 内网查询，成功与续期都按 `lease.pinhole` 建候选） | `port_mapping_v553` 5 项（global/ULA/TCP 位、地址闸门 5 类、租约闸门 4 项、Upsert 去重与覆盖、Socket 早退 EINVAL 且不留在途候选）；真实 IPv6 网关针孔仍 BLOCKED |
| **v5.56.0** | 本机 IPv6 自动挑选 + 一键针孔：`Socket::LocalIpv6()`（显式绑定原样返回；否则临时 UDP socket
`connect()` 读源地址、不发包；只认 global/ULA，链路本地/回环/文档前缀 → `UV_EADDRNOTAVAIL`）、
`Socket::MapPinholeAuto(options, token)`（`ipv6_pinhole` + 本端口 + 自动 IPv6 → `MapPortAuto`）、
`port_mapper_options::ipv6_probe_target`（默认 `2001:4860:4860::8888:53`，非 IPv6 → `UV_EAFNOSUPPORT`）
 | `port_mapping_v556` 4 项（显式绑定、探测可用或说得清的负错误码、取消令牌、探测目标族闸门）；真实 IPv6 出口与网关仍 BLOCKED |

依赖：v5.21.0 的 NAT 发现缓存/报告/候选策略（`NatProfileCache`、`EvaluateNatLinkStrategy`、`ApplyNatPolicyToCandidates`）与本计划直接衔接；`PLAN-HTTP-WS-TLS-AUDIT` 不受影响（UPnP SOAP 不新增 `p2p → web` 依赖）。

---

## 7. 测试与验收

### 7.1 单元测试（无真实网关）

- **发现**：NAT-PMP 正常/unsupported version/超时；PCP `ANNOUNCE`/`MAP` 应答版本区分、nonce 不匹配丢弃、超时；SSDP 多响应/重复 LOCATION/私有主机校验失败/超大 XML/含 DOCTYPE 拒绝/缺 WANIPConnection 服务；总预算到期立即返回已发现结果；缓存 TTL 与网络变更失效。
- **UPnP SOAP**：每种 Action 请求 XML/HTTP 头逐字节或结构断言；响应解析（GetExternalIPAddress、AddPortMapping、错误 718/725/714/401）；冲突端口重试与上限；controlURL/serviceType 选择优先级（`WANIPConnection:2` > `:1` > `WANPPPConnection:1`）。
- **PCP/NAT-PMP**：IPv6 MAP/pinhole 编解码、PEER 请求格式（默认拒绝）、结果码映射、重传退避/取消；现有 `test_nat.cc` 全回归。
- **PortMapper/主 socket**：协议选择顺序与熔断；租约一半续期与提前/最晚夹取；网关拒绝后回退；`MapPortAuto` 从主 socket 发出的源端口等于 `Socket::port()`；网络变化注销旧租约并重发现；析构清理（删除失败不崩溃/不泄露）。
- **候选/打洞**：映射成功注入 `kDirectPublic` 候选且去重/优先级正确；IPv6 链路本地/ULA/udp_blocked 过滤；租约丢失撤回候选并触发重测；无映射时行为与当前一致。

### 7.2 集成测试

- Linux netns 或本机回环：假 NAT-PMP/PCP 网关（UDP 5351）与假 UPnP HTTP/SSDP 服务端（可绑定 127.0.0.2 多地址），端到端验证发现→映射→续期→删除与主 socket 端口一致。
- 与 `stun::Responder` 共用主 socket 回归：STUN/NAT-PMP/PCP/KCP 分发互不干扰，未知报文仍计数。
- 双族：IPv4 NAT-PMP + IPv6 PCP pinhole 同时可用时按候选优先级与 `dual_stack` 策略发布。

### 7.3 真机/路由器矩阵（v5.25.0，云主机不可用项如实标注）

- OpenWrt + miniupnpd（IGDv1/v2）、家用路由器（UPnP 默认开启）、FRITZ!Box/PCP 网关（支持 PCP MAP/ANNOUNCE）、纯 NAT-PMP 网关；每项记录发现协议、映射结果、外部端口、续期、P2P 直连成功率相对无映射基线提升；无法获得设备项标 `BLOCKED` 并给出可用模拟证据。
- Android/iOS：本地网络权限拒绝（`UV_EACCES`）、Wi-Fi/蜂窝切换触发 network generation 变化、移动端功耗（发现预算/SSDP 次数上限）。

---

## 8. 安全与资源约束

- **SSDP/UPnP**：只允许向局域网多播地址发 M-SEARCH；只接受 `LOCATION` 主机与所选网关同主机/同链路（显式 `allow_link_local_upnp` 才放宽）；XML 解析限制大小/深度/节点数、禁用 DOCTYPE/实体扩展；SOAP 仅 POST 到解析出的同主机 `controlURL`，不跟随跨主机重定向，不发送任何凭据/环境信息；每个发现周期 SSDP 次数和响应数量有上限。
- **PCP**：`THIRD_PARTY` 默认拒绝；`PEER` 默认关闭，开启后目标地址/端口受配置白名单限制；`FILTER` 仅显式白名单；不把网关返回地址当作可信外部地址直接广播，需经 STUN/候选校验流程。
- **NAT-PMP/PCP 源端口**：映射必须由主数据 socket 发出；不存在旁路临时端口发起映射（发现探测除外且不创建真实映射；探测 `MAP` 必须 `lifetime=0` 或不改变现有映射）。
- **资源**：无阻塞，全部协程化、可取消；发现/映射/续期不持有无限队列；失败退避与负缓存避免网关洪泛；不新增长时间后台轮询（租约为事件/定时器驱动，网络变化按需触发）；全部定时器/租约使用 `clock::uptime_ns()`。

---

## 9. 交付与自检清单

- [x] `nat::GatewayDiscovery` 能发现 NAT-PMP / PCP / UPnP IGD（v1/v2），预算内返回，缓存/负缓存/网络失效生效（v5.22.0；SCPD/租期读取与 IPv6 SSDP 留后续）。
- [x] UPnP IGD `GetExternalIPAddress`/`AddPortMapping`/`DeletePortMapping`/`GetSpecificPortMappingEntry`/`GetGenericPortMappingEntry` 可用，错误码（718/725/714/401/501）有明确处理与重试（v5.23.0）。
- [x] PCP 支持 IPv4/IPv6 `MAP`（pinhole）、`ANNOUNCE`，`PEER` 默认关闭且受控（`pcp_peer_policy` 精确白名单）；`THIRD_PARTY` 未暴露请求路径、`FILTER` 仅保留策略开关；NAT-PMP 既有行为不回归（v5.24.0）。
- [~] `p2p::Socket` 主 socket 自动协议选择映射/删除已落地（NAT-PMP/PCP 走主 socket，UPnP SOAP 控制面）；后台定时自动续期、续期失败 `on_mapping_lost` 回调、网络变化 `InvalidateOnNetworkChange` 清理并通知已落地（v5.24.0）；主端口变化时重新调用 `MapPortAuto` 由调用方触发（Socket 端口创建后固定）。
- [x] 映射外部端点通过 `BuildMappingCandidate/UpsertMappingCandidate/RemoveMappingCandidate` 注入 `kDirectPublic` 候选（默认优先级 50，高于反射候选，同 `(family,port)` 保留最高优先级；`Socket::port_mapping_candidate()` 暴露当前候选并在租约丢失时撤回）；映射丢失/失败不阻塞原打洞/中继路径；无映射行为不变（v5.24.0）。
- [x] `port_mapper_stats` 含 `auto_renew_ticks/lost_events` 及各协议尝试/成功/回退/冲突/熔断计数；v5.25.0 新增 `on_mapping_event` 结构化诊断事件（`mapping_event_kind`/`mapping_event`/`MappingEventName`，覆盖 `nat.gateway.discovered/probe_failed`、`nat.mapping.attempt/added/failed/conflict/renewed/renew_failed/lost/removed/removed_failed/fallback/circuit_open`，含网关、内外部端口、租约、错误码、`uptime_ms/duration_ms/network_generation`；不强制依赖 log 模块，可在回调中桥接日志/指标）与 `examples/p2p/port_mapping_probe.cc`（`--discover --map udp[:port] --gateway --upnp-client --lifetime --timeout` 打印网关/事件/统计）。
- [~] Linux x86_64 ON/OFF 全量测试 0 failed、`check_layers.py` 与 include guard 通过；ASan/UBSan 与 Windows x86_64 / Linux aarch64 / Android aarch64 / macOS arm64 / iOS arm64 **待平台验证**。
- [x] 已更新 `CHANGELOG.md`、`docs/DESIGN.md`、`docs/API-REFERENCE.md`、`docs/PLAN-PORT-MAPPING.md`（含 v5.25.0 事件/诊断示例与真机矩阵 BLOCKED 记录）。

---

## 10. 实施顺序（给实现 Agent）

1. `nat_upnp` 纯编解码（SSDP 报文、description XML 解析、SOAP request/response/error）；单测先行。
2. `nat_gateway.cc`：GatewayDiscovery 并发探测 NAT-PMP/PCP/SSDP，结果排序/负缓存/预算；单测（假网关、假 HTTP）。
3. `nat_upnp` 极简 HTTP GET/POST（基于 `transport`，非 `web`）+ 假 UPnP 服务端集成测试。
4. `nat.cc` PCP IPv6/ANNOUNCE/PEER（受控）/结果码扩展；回归 `test_nat.cc`。
5. `PortMapper` 状态机 + 续期/回退/熔断/统计；`p2p::Socket::MapPortAuto/ReleasePortMapping` 主 socket 接入（NAT-PMP/PCP 用现有主 socket 事务；UPnP 用 control 客户端），单测/集成测试。
6. 候选注入/端口保持：`nat_discovery` 策略扩展 + 候选生成调用方 + 失效回调；与 `NatProfileCache` 网络失效/失败触发联动。
7. 跨平台网关/路由/移动端权限适配与真机矩阵；最后补文档、示例、CHANGELOG 与全量验证。

---

## 11. 落地记录（v5.22.0，2026-12-28）

**已实现：**

- `include/uvpp/p2p/nat_upnp.h` / `src/p2p/nat_upnp.cc`
  - `SsdpBuildMSearch()`：标准 `M-SEARCH * HTTP/1.1`、`HOST: 239.255.255.250:1900`、`MAN: "ssdp:discover"`、`MX: 1..5`、`ST` 默认 `urn:schemas-upnp-org:device:InternetGatewayDevice:1`。
  - `ParseSsdpResponse()`：解析状态行与头（大小写不敏感），`valid = status==200 && LOCATION 非空`；畸形状态行/头返回 `UV_EPROTO`（注意 `UV_EPROTO` 通过 `core/error.h`+`core/loop.h` 引入）。
  - `ParseUpnpDescription()`：手写流式 XML 扫描，不引入第三方库；支持 `<?xml?>`、注释、自闭合标签与 `&amp;/&lt;/&gt;/&quot;/&apos;`；**拒绝 `<!DOCTYPE`、`<!ENTITY` 及任何其它 `<!` 声明**；限制默认 64 KiB、256 元素、32 层嵌套、单文本 4 KiB；标签不匹配/未闭合返回 `UV_EPROTO`，空/超大输入返回 `UV_EINVAL`。
  - `SelectWanConnectionService()`：`WANIPConnection:2`（rank 3）> `WANIPConnection:1`（2）> `WANPPPConnection:1`（1），优先选带 `controlURL` 的服务；`IsWanConnectionServiceType()` 判断类型。
  - `ResolveUpnpControlUrl()`：`Url::Parse/Resolve` 解析相对 `controlURL`，仅允许 `http`（`https` 返回 `UV_ENOTSUP`），解析后 host 必须与 `LOCATION` host 相同（否则 `UV_EACCES`）。
- `include/uvpp/p2p/nat_gateway.h` / `src/p2p/nat_gateway.cc`
  - 公共模型：`mapping_protocol{kUnknown,kNatPmp,kPcp,kUpnpIgd}`、`MappingProtocolName()`、`gateway_device`（`priority/gateway/model_name/service_type/control_endpoint/control_url/supports_udp/supports_tcp/supports_ipv4/supports_ipv6/protocol/usable/discovered_at_ns`）。
  - **字段与 §4 草案的差异**：v5.22.0 的 `priority` 为**越小越优先**（NAT-PMP 10 < PCP 20 < UPnP 100），草案中的“越大越优先”未采用；`min_lifetime_seconds/max_lifetime_seconds/supports_peer/rtt_ms/last_error` 未在 v5.22.0 填入（`last_error` 由 v5.23 `PortMapper`/SOAP 阶段补充，`rtt` 与租期上下限随 SCPD 查询补充）。`gateway_discovery_options` 字段名使用 `enable_nat_pmp`（无下划线 `natpmp`）、`timeout_ms`、`gateway_override`、`ssdp_target`、`ssdp_bind`、`fetch_upnp_description`、`max_gateways`。
  - `DiscoverGateways(Loop*, options, token)`：`clock::uptime_ns()` 上层不直接计时；`Deadline total(timeout_ms, token)`，`TaskGroup` 并发三个探测；每个探测各自 `Deadline` 400 ms 并挂在 total 之下；默认网关取 `FindDefaultGatewayIpv4()`，`gateway_override` 用于测试/多网卡指定；SSDP 目标默认 `239.255.255.250:1900`，可覆盖为单播测试端点；`fetch_upnp_description=false` 时仅证明 SSDP 可达。
  - **NAT-PMP 探测**：独立临时 UDP socket（绑定 `0.0.0.0:0`，不占用 `p2p::Socket` 主 socket，不发 MAP、不产生映射），发 `PmpEncodeAddressQuery()`，仅接受来自网关的 `IsPmpReply(payload,0)`，`DecodePmpAddressReply()` 成功即生成 `kNatPmp` 设备（priority 10，`supports_udp/tcp=true`）。
  - **PCP 探测**：独立临时 UDP socket，发 24 B `ANNOUNCE`（version=2, R=0, opcode=0, reserved=0, lifetime=0, client IP 16×0），仅接受来自同一网关的响应：version=2、`R=1`、opcode=0、result=0、bytes[8..24] 回显非全零 client IP；成功生成 `kPcp` 设备（priority 20）。`UNSUPP_VERSION` 等错误结果直接视为不支持，不重试。
  - **SSDP/UPnP 探测**：独立临时 UDP socket 绑定 `ssdp_bind` 或 `0.0.0.0:0` 并向 `ssdp_target` 发 M-SEARCH；收到合法 200+LOCATION 后，校验 `LOCATION` scheme 为 `http` 且 host 与响应源 host 相同（不解析 DNS，`LOCATION` 必须是数字 IP 或与源主机字符串一致）；用 `Tcp::Create/Connect` + `TcpStream::Create` 发极简 HTTP/1.1 GET（`Host`、`Connection: close`、`User-Agent: uvpp-nat/1.0`），响应仅接受 200，支持 `Content-Length`（读取精确长度）或连接关闭读到 EOF，拒绝 `Transfer-Encoding: chunked`（`UV_ENOTSUP`）与超过 64 KiB body（`UV_EMSGSIZE`）；解析 description 并选服务，`control_endpoint` 取解析后的 control URL host/port，`control_url` 存 `Target()`（路径+查询）。**每个 SSDP 探测收到第一个有效 UPnP 设备即返回**（避免健康局域网等满预算）。
  - `GatewayDiscoveryCache`：`positive_ttl_ns` 默认 30 min、`negative_ttl_ns` 默认 5 min；时间全部由调用方传入/源自 `clock::uptime_ns()`；`Lookup/HasRecentFailure/Store/RecordSuccess/RecordFailure/InvalidateOnNetworkChange/Clear`；`InvalidateOnNetworkChange` 清空正/负缓存并递增 `network_generation()`；`DiscoverGatewaysCached()` 先查正向缓存，跳过负缓存协议，探测后写入正/负结果（错误/取消不写缓存）。
  - 结果排序：`usable` 优先、`priority` 升序、`gateway.ToString()` 次级；`max_gateways` 截断。
- 构建/头文件：`cmake/modules/p2p.cmake` 增加 `src/p2p/nat_gateway.cc`、`src/p2p/nat_upnp.cc`；`include/uvpp/p2p.h` umbrella 增加 `nat_gateway.h`/`nat_upnp.h`。
- 测试：新增 `tests/unit/p2p/test_nat_gateway.cc` 5 项（见 §12 实测）。

**本批未做/限制（按计划留给后续版本）：**

- 未查询 `SCPDURL` 确认 action、未读取允许租期上下限；未实现 UPnP SOAP（`GetExternalIPAddress`/`AddPortMapping`/`DeletePortMapping`/`GetSpecificPortMappingEntry`/`GetGenericPortMappingEntry`）与 `PortMapper` 状态机/续期/回退/熔断（v5.23.0）。
- 未实现 PCP IPv6 pinhole/`PEER`/`THIRD_PARTY`/`FILTER` 与 PCP 结果码细分字段（v5.24.0）；`ProbePcp` 仅用 `ANNOUNCE` 探测能力。
- 未接入 `p2p::Socket::MapPortAuto/ReleasePortMapping`、候选注入/端口保持/失效回调/统计指标/诊断示例（v5.23–v5.25）。
- SSDP 只做 IPv4 多播/单播目标，未发送 IPv6 SSDP `[FF02::C]:1900`；`LOCATION` 若用主机名且与响应源主机字符串不一致会被拒绝（§8 的同主机校验；测试/生产网关通常返回数字 IP）。
- 真机路由器、Android/iOS 本地网络权限、Windows/macOS 实机未验证（v5.25.0）。
- `HttpGetSmall` 仅支持 `http` 与 `Content-Length`/关闭连接，不支持 chunked；README/API 示例后续随 v5.23 补充。

## 12. v5.22.0 实测与交付（2026-12-28，Linux x86_64）

- 新增/修改文件：`include/uvpp/p2p/nat_upnp.h`、`src/p2p/nat_upnp.cc`、`include/uvpp/p2p/nat_gateway.h`、`src/p2p/nat_gateway.cc`、`tests/unit/p2p/test_nat_gateway.cc`、`include/uvpp/p2p.h`、`cmake/modules/p2p.cmake`、`CMakeLists.txt`、`include/uvpp/version.h`（5.22.0）、`CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE,LAYOUT-MAP}.md`。
- 测试：`./build-pg/uvpp_tests nat_gateway` → **5 tests, 0 failed**；ON 全量 `build-pg/uvpp_tests` → **1356 tests, 0 failed**；OFF 全量 `build/uvpp_tests` → **1135 tests, 0 failed**；`check_layers.py` OK（0 new / 42 grandfathered）；`check_include_guards.py` 231 headers 全部 `#pragma once`；`strings build-pg/libuvpp.a | grep -c '^5\.22\.0$'` = 2；`nm -C` 命中相关符号 35 个。
- 平台：仅 Linux x86_64 实跑；Windows x86_64 / Linux aarch64 / Android aarch64 / macOS arm64 / iOS arm64 未实跑，代码只使用 `Tcp`/`Udp`/`TcpStream`/`Url`/`Task`/`Deadline` 等跨平台抽象，**待平台 CI/真机验证**。
- 已知限制/后续：见 §11；下一步 v5.23.0 实现 `nat_upnp` SOAP 客户端 + `PortMapper` 状态机 + `p2p::Socket::MapPortAuto/ReleasePortMapping` 与租约续期/回退/熔断。


---

## 13. 落地记录（v5.23.0，2026-12-28）

**已实现：**

- `src/p2p/nat_http.h` / `src/p2p/nat_http.cc`（p2p 内部 HTTP/1.1 请求助手）
  - `nat::detail::HttpRequest(loop, url, method, extra_headers, body, max_bytes, token)`：仅 `http`，`Tcp::Create/Connect` + `TcpStream::Create`；支持 `Content-Length` 与关闭连接两种帧，拒绝 `Transfer-Encoding: chunked`（`UV_ENOTSUP`）与超限 body（`UV_EMSGSIZE`）；非 2xx 作为 `http_reply` 返回（SOAP fault 是 HTTP 500）；连接/读超时经 `Deadline` 映射为 `UV_ETIMEDOUT`（父 token 取消仍 `UV_ECANCELED`）。
  - `nat_gateway.cc` 复用该助手删除重复 GET 实现，仍不引入 `web` 依赖。
- `include/uvpp/p2p/nat_upnp.h` / `src/p2p/nat_upnp.cc` 扩展（SOAP 客户端）
  - 错误码枚举 `upnp_error_code`、`UpnpErrorName()`、`MapUpnpError()`（718/728/729→`UV_EADDRINUSE`；725→`UV_ENOTSUP`；714→`UV_ENOENT`；401→`UV_ENOSYS`；402/726/732→`UV_EINVAL`；501/未知→`UV_EIO`）。
  - 请求编解码：`UpnpSoapActionValue`、`UpnpBuildSoapEnvelope`、`UpnpBuildAddPortMappingArgs`、`UpnpBuildDeletePortMappingArgs`、`UpnpBuildGetSpecificPortMappingArgs`、`UpnpBuildGetGenericPortMappingArgs`（XML 转义 `& < > " '`）；`upnp_port_mapping_request`（protocol/external_port/internal_port/remote_host/internal_client/enabled/description/lease_seconds）。
  - 响应编解码：`ParseUpnpSoapFault`（识别 `<errorCode>`/`<errorDescription>`，无 namespace 前缀依赖）、`ParseUpnpExternalIpResponse`（`NewExternalIPAddress`，IPv4/IPv6）、`ParseUpnpMappingEntryResponse`（GetSpecific/GetGeneric 字段，缺 `NewInternalPort` 返回 `UV_EPROTO`）。
  - `UpnpIgd` 客户端：`Create(loop, upnp_igd_options{control_endpoint,control_url,service_type,timeout_ms,max_response_bytes})`；`GetExternalIPAddress`、`AddPortMapping`、`DeletePortMapping`、`GetSpecificPortMappingEntry`（补齐应答未回显的 protocol/external_port/remote_host）、`GetGenericPortMappingEntry`；POST `SOAPACTION: "<service_type>#<action>"`，同主机校验在 `Create` 完成，响应拒绝 `DOCTYPE/ENTITY`，响应超限 64 KiB，非 200 且无 fault 返回 `UV_EPROTO`。
- 新增 `include/uvpp/p2p/port_mapper.h` / `src/p2p/port_mapper.cc`
  - 数据模型与 §4 对齐：`port_mapping_request`、`mapping_state{kIdle,kDiscovering,kMapping,kActive,kRenewing,kFailed,kClosed}`、`mapping_lease`（协议/状态/Mapping/external_endpoint/granted_at_ns/expires_at_ns/renewal_at_ns/requested_lifetime_seconds/last_error/attempt_count/from_cache/permanent_lease）、`port_mapper_stats`、`port_mapper_options`、`port_mapper_backend`。
  - `PortMapper::Create/Map/Renew/Release/InvalidateOnNetworkChange`：协议顺序默认 **PCP > NAT-PMP > UPnP IGD**（`preferred` 优先；`enable_*` 过滤；发现设备不存在/可用性检查）；发现走 `DiscoverGatewaysCached`（或注入 `backend.discover`）；主 socket 线协议通过 `backend.map`/`external_address` 注入（NAT-PMP 映射后补地址）；UPnP 通过 `UpnpIgd` 执行。
  - 失败处理：UPnP **718** 换下一个外部端口（默认范围 49152–65535，`max_port_conflicts` 限次，`stats.conflict_retries++`）；**725** 自动降级 `NewLeaseDuration=0` 同端口重试并标 `mapping_lease.permanent_lease=true`（`expires_at_ns=renewal_at_ns=0`）；NAT-PMP/PCP 遇 `UV_EADDRINUSE`/`UV_ENOSPC`/`UV_EADDRNOTAVAIL` 同样按范围换端口重试；拒绝/超时/不支持按序回退。
  - 熔断：每协议记录 `{until_ns,error}`；`UV_ENOTSUP`/`UV_ENOSYS`/`UV_EACCES` 长熔断（默认 30 min）、`UV_ETIMEDOUT` 短熔断（30 s）、其余 60 s；熔断期跳过该协议且保留其错误码；`InvalidateOnNetworkChange()` 清缓存/熔断/活动租约状态。
  - 续期：`Renew()` 使用原协议/原外部端口/原请求租期重发；`renewal_at_ns = granted_at + clamp(granted/2, 30 s, 1800 s)`（极短租期取 half 且不超过租期）；续期失败 `renew_failures++`、对旧协议开熔断并 `fallbacks++` 后调用 `Map()` 重新选择协议；永久租期直接返回。
  - `Release()` 对 PCP/NAT-PMP 发 lifetime=0 MAP、对 UPnP 发 `DeletePortMapping`；删除失败记录 `delete_failures` 并返回错误。
- `include/uvpp/p2p/nat.h` / `src/p2p/nat.cc`：公开 PCP 线格式 `PcpEncodeMap(request, nonce, client)`、`PcpDecodeMap(nonce, client, payload)`（`PcpMapReply`）、`PcpResultError(result)`；原匿名实现重命名为 `PcpEncodeMapWire/PcpDecodeMapWire/PcpReplyInternal`，`nat::Pcp` 行为不变。
- `include/uvpp/p2p/p2p.h` / `src/p2p/p2p.cc`：
  - 主 socket 分发新增 PCP 应答识别（来自网关、version=2、`R=1`、opcode=MAP、长度≥24→计入 `stats.nat` 入 inbox）；`Impl::PcpMapPort` 在主 socket 上完成 PCP MAP 请求/重传/应答校验（nonce+client IP+internal port；客户端 IPv4 由临时 UDP `Connect(gateway)` 读路由源地址获得，若绑定具体 IPv4 直接采用；不发包、不创建映射），`Impl::LocalIpv4Toward` 提供本地 IPv4。
  - `Socket::MapPortAuto(request, options, token)`：内部创建 `PortMapper`，后端绑定主 socket NAT-PMP（`MapPort`/`ExternalAddress`）与 PCP（`PcpMapPort`）；自动填充 `internal_port=port()`、`discovery.gateway_override=P2pOptions.gateway`、`upnp_internal_client`（若未指定）；请求端口不等于主端口返回 `UV_EINVAL`。
  - `Socket::ReleasePortMapping(token)`：调用内部 `PortMapper::Release()`。
- 构建/umbrella：`cmake/modules/p2p.cmake` 加 `nat_http.cc`、`port_mapper.cc`；`include/uvpp/p2p.h` 加 `port_mapper.h`；`version.h` 升至 `5.23.0`。
- 测试：新增 `tests/unit/p2p/test_port_mapper.cc` 6 项（见 §14）；回归 `test_nat.cc`、`test_nat_gateway.cc` 全绿。

**本批边界/未做（留给 v5.24.0+）：**

- 没有后台定时器自动续期与 `on_mapping_lost` 回调；`Renew()` 由调用方按 `renewal_at_ns` 驱动，网络变化自动注销/候选撤回未接入（v5.24.0 P4）。
- 未实现 PCP IPv6 pinhole/`ANNOUNCE` 独立 API/`PEER`/`THIRD_PARTY`/`FILTER` 与结果码结构化字段；`Pcp` 仍只支持 IPv4 MAP（v5.24.0）。
- 未做映射外部端点→P2P 候选注入、端口保持策略/对称 NAT 预测、与 `NatProfileCache` 联动（v5.24.0）。
- UDP 主 socket 上未实现 PCP `ANNOUNCE` 分发（发现阶段临时 socket 发 ANNOUNCE；主 socket 仅 MAP 应答）。
- 平台真机/网关矩阵（OpenWrt/miniupnpd、FRITZ!Box、Android/iOS 权限）仍待 v5.25.0 验证。

## 14. v5.23.0 实测与交付（2026-12-28，Linux x86_64）

- 新增/修改文件：`include/uvpp/p2p/nat_upnp.h`、`src/p2p/nat_upnp.cc`、`src/p2p/nat_http.h`、`src/p2p/nat_http.cc`、`include/uvpp/p2p/port_mapper.h`、`src/p2p/port_mapper.cc`、`include/uvpp/p2p/nat.h`、`src/p2p/nat.cc`、`include/uvpp/p2p/p2p.h`、`src/p2p/p2p.cc`、`include/uvpp/p2p.h`、`cmake/modules/p2p.cmake`、`CMakeLists.txt`、`tests/unit/p2p/test_port_mapper.cc`、`include/uvpp/version.h`（5.23.0）、`CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE,LAYOUT-MAP}.md`。
- 测试：`./build-pg/uvpp_tests port_mapper` → **6 tests, 0 failed**（SOAP 编解码/错误码、UpnpIgd 5 个 action+718/401/畸形/超时、回退/熔断/续期/删除/网络失效、UPnP 718 换端口/725 永久租期/删除、UPnP 501 熔断与超时、Socket MapPortAuto PCP/NAT-PMP 主端口源端口一致）；`nat` 回归通过、`nat_gateway` 5 tests 0 failed；ON 全量（`build-pg`）**1362 tests, 0 failed**；OFF 全量（`build`）**1141 tests, 0 failed**。
- 平台：仅 Linux x86_64 实跑；Windows x86_64 / Linux aarch64 / Android aarch64 / macOS arm64 / iOS arm64 **待平台 CI/真机验证**（新增代码只使用 `Tcp`/`TcpStream`/`Udp`/`Url`/`Task`/`Deadline`/`RandomUInt64` 等跨平台抽象）。


## 15. 落地记录（v5.24.0，2026-12-28）

**PCP 扩展（`nat.h` / `src/p2p/nat.cc`）：**

- `Pcp::Create` 接受 IPv4/IPv6 网关；`PCP client IP`/建议外部地址字段按 IPv4-mapped 或原生 IPv6 编解码；`PcpDecodeMap` 对 IPv6 客户端解析原生 IPv6 外部地址（IPv4 客户端仍拒绝 IPv6 赋值），支持 IPv6 pinhole `MAP`。
- 新增 `Pcp::Announce(lifetime, token)` 与 `PcpEncodeAnnounce/PcpDecodeAnnounce`（24 B ANNOUNCE，不创建映射，校验版本/R=1/opcode=0 与回显地址）。
- 新增 `PcpPeerRequest`、`Pcp::Peer`、`PcpEncodePeer/PcpDecodePeer`（80 B PEER），受 `pcp_peer_policy{allow_peer, peer_allowlist, allow_filter}` 约束：默认全部关闭，`Peer()` 在 `allow_peer=false` 或对端未精确命中白名单时返回 `UV_EACCES`；`THIRD_PARTY` 未暴露请求接口（默认拒绝），`FILTER` 仅留策略开关。
- 结构化结果码：`pcp_result_code` 枚举、`PcpResultCode()`、`PcpResultName()`、`PcpMapReply.code`/`PcpPeerReply.code`；原 `PcpResultError()` 与错误码映射保持不变。
- PCP 重传窗口加入 0..window/8 随机抖动（`RandomUInt64`，避免多客户端同步风暴）；NAT-PMP 保持原严格退避。
- 主 socket `Dispatch` 识别网关 PCP 应答扩展为 opcode 0/1/2（ANNOUNCE/MAP/PEER）。

**PortMapper 自动续期与失效事件（`port_mapper.h` / `src/p2p/port_mapper.cc`）：**

- `port_mapper_options` 新增：`auto_renew`（默认 true）、`min_renewal_ns=30s`、`max_renewal_ns=1800s`、`preserve_internal_port`（默认 true）、`on_mapping_updated`、`on_mapping_lost`。
- 续期定时器基于 `uvpp::Timer` 一次性调度，按 `renewal_at_ns` 触发；到期自动 `Renew()`，成功重新排程并通知 `on_mapping_updated`；续期失败触发 `mapping_lost_event{protocol, reason, expired, lease}` 后熔断旧协议并回退 `Map()`；网络变化 `InvalidateOnNetworkChange()` 停止定时器、清缓存/熔断并通知 `UV_ENETUNREACH` 丢失；析构/`Release()` 停止并释放定时器。
- `preserve_internal_port=true` 且请求 `suggested_external_port==0` 时，映射请求优先使用 `internal_port`（NAT-PMP/PCP 主 socket 请求同端口，UPnP 在范围约束内同端口），冲突继续按既有 718/端口递增重试。
- `port_mapper_stats` 新增 `auto_renew_ticks`、`lost_events`。

**候选注入与端口保持（`nat_discovery.h` / `src/p2p/nat_discovery.cc` / `p2p.h` / `src/p2p/p2p.cc`）：**

- 新增 `mapping_candidate_meta{protocol, expires_at_ns, fixed_external_port}`、`kDirectMappingCandidatePriority=50`、`BuildMappingCandidate()`、`UpsertMappingCandidate()`、`RemoveMappingCandidate()`：仅 `mapping_state::kActive` 且外部端点有效时生成 `P2pReachability::kDirectPublic`/`direct_public=true` 候选；UDP 映射带 KCP/QUIC mask，TCP 额外带 TCP；同 `(family, port)` 保留优先级更高（数值更小）的候选。
- `p2p::Socket::MapPortAuto` 自动把活动租约写入 `port_mapping_candidate()`，`ReleasePortMapping()` 或 `on_mapping_lost` 时撤回；`SetPortMappingLostCallback()` 供上层触发候选撤回/重探；无映射时行为与旧版一致。

**本版边界/未做（留给 v5.25.0+）：**

- 未提供 `THIRD_PARTY`/`FILTER` 实际线格式请求（默认拒绝，仅保留策略开关）；`PEER` 白名单精确匹配 IP+端口。
- 结构化日志事件与 `examples/p2p/port_mapping_probe.cc` 诊断命令未实现；`NatProfileCache::RecordConnectResult()` 与映射失败计数的自动联动未接线。
- Socket 主端口变化不会自动重新映射（主端口由 `Create` 后固定；网络变化由调用方调用 `InvalidateOnNetworkChange`/再次 `MapPortAuto`）。
- 真实网关矩阵（OpenWrt/miniupnpd、FRITZ!Box、Android/iOS 权限）与 ASan/UBSan、非 Linux x86_64 平台仍待验证。

## 16. v5.24.0 实测与交付（2026-12-28，Linux x86_64）

- 新增/修改文件：`include/uvpp/p2p/nat.h`、`src/p2p/nat.cc`、`include/uvpp/p2p/port_mapper.h`、`src/p2p/port_mapper.cc`、`include/uvpp/p2p/nat_discovery.h`、`src/p2p/nat_discovery.cc`、`include/uvpp/p2p/p2p.h`、`src/p2p/p2p.cc`、`tests/unit/p2p/test_nat.cc`、`tests/unit/p2p/test_port_mapper.cc`、`tests/unit/p2p/test_port_mapper_v524.cc`、`CMakeLists.txt`、`include/uvpp/version.h`（5.24.0）、`CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 测试：新增 `test_port_mapper_v524.cc` 4 项全绿（IPv6 MAP 编解码与结果码名称；ANNOUNCE/PEER 编解码+假 UDP 网关实际交换+PEER 默认/白名单拒绝；PortMapper 自动续期保持内部端口并触发 `on_mapping_lost`；候选注入去重/优先级/撤回）；`port_mapper` 10 项 0 failed；`nat` 38 项 0 failed；ON 全量（`build-pg`）**1366 tests, 0 failed**；OFF 全量（`build`）见 CHANGELOG/实测日志。
- 平台：仅 Linux x86_64 实跑；Windows x86_64 / Linux aarch64 / Android aarch64 / macOS arm64 / iOS arm64 **待平台 CI/真机验证**；ASan/UBSan **待平台验证**。


## 17. 落地记录（v5.25.0，2026-12-28）

**目标**：补齐 P5 可观测性与诊断入口（真实网关/移动端矩阵见 §18 的 BLOCKED 记录）。

- **结构化诊断事件**（`include/uvpp/p2p/port_mapper.h` / `src/p2p/port_mapper.cc`）：
  - 新增 `mapping_event_kind`：`kGatewayDiscovered`、`kGatewayProbeFailed`、`kMappingAttempt`、`kMappingAdded`、`kMappingFailed`、`kMappingConflict`、`kMappingRenewed`、`kMappingRenewFailed`、`kMappingLost`、`kMappingRemoved`、`kMappingRemovedFailed`、`kFallback`、`kCircuitOpen`。
  - 新增 `MappingEventName()`（稳定事件名：`nat.gateway.discovered`、`nat.gateway.probe_failed`、`nat.mapping.attempt/added/failed/conflict/renewed/renew_failed/lost/removed/removed_failed/fallback/circuit_open`）。
  - 新增 `mapping_event`：`kind`、`mapper`（实际协议）、`transport`（UDP/TCP）、`gateway`、`internal_port`、`external_port`、`lifetime_seconds`、`lease` 快照、`error`（libuv 负码）、`uptime_ms`、`duration_ms`、`network_generation`。
  - `port_mapper_options::on_mapping_event` 可选回调；p2p 层不依赖 `observability/log`，调用方可在回调中桥接结构化日志/指标。
  - 事件发射点：发现成功逐可用网关 `GatewayDiscovered`，启用协议缺失 `GatewayProbeFailed(UV_ENOENT)`，发现失败逐启用协议 `GatewayProbeFailed(error)`；每次协议尝试 `MappingAttempt`，失败 `MappingFailed` + `CircuitOpen`，全部失败汇总 `MappingFailed(mapper=unknown)`；端口冲突重试 `MappingConflict`（记录下一个候选外部端口）；添加成功 `MappingAdded`；续期成功 `MappingRenewed`；续期失败 `MappingRenewFailed` + `MappingLost` + `CircuitOpen` + `Fallback`；到期/网络变化 `MappingLost`；删除成功 `MappingRemoved`，删除失败 `MappingRemovedFailed`。
  - `PortMapper` 维护 `network_generation_`，每次 `InvalidateOnNetworkChange()` 递增并写入此后事件（含网络变化触发的 `MappingLost`）。
- **独立诊断示例**（新增 `examples/p2p/port_mapping_probe.cc`，注册到 `CMakeLists.txt` 的 `uvpp_example_port_mapping_probe`）：
  - 参数：`--discover`（默认）、`--map udp[:port]|tcp[:port]`、`--gateway host[:port]`、`--upnp-client ipv4`、`--lifetime N`、`--timeout ms`。
  - 调用 `DiscoverGatewaysCached` 打印发现设备（协议/地址/能力/模型），用 `PortMapper` + Pmp/Pcp 后端完成 Map → Renew（非永久租期）→ Release，打印每条结构化事件、丢失事件与统计快照；无活动映射时跳过 Release。
  - 说明：独立示例使用临时协议 socket 仅用于诊断；生产 P2P 仍用 `p2p::Socket::MapPortAuto` 从主数据 socket 发 NAT-PMP/PCP。
- **测试**（新增 `tests/unit/p2p/test_port_mapper_v525.cc`，2 项）：事件全生命周期（发现/尝试/添加/续期/删除字段与 `network_generation` 递增、网络变化丢失事件）；冲突重试、续期失败回退、删除失败、启用协议缺失探测失败与总发现失败的 `EACCES` 事件。
- **边界**：`NatProfileCache::RecordConnectResult()` 自动联动仍未接线（上层可通过 `SetPortMappingLostCallback` / `on_mapping_event` 驱动）；未实现 IPv6 SSDP 发现与主 socket PCP IPv6 映射；`THIRD_PARTY`/`FILTER` 仍默认拒绝/仅策略开关。

## 18. v5.25.0 实测与平台矩阵记录（2026-12-28，Linux x86_64 云主机）

- 新增/修改：`include/uvpp/p2p/port_mapper.h`、`src/p2p/port_mapper.cc`、`examples/p2p/port_mapping_probe.cc`、`tests/unit/p2p/test_port_mapper_v525.cc`、`CMakeLists.txt`、`include/uvpp/version.h`（5.25.0）、`CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 测试与检查：`port_mapper_v525` 2 tests, 0 failed；`port_mapper` 12 tests, 0 failed；示例通过与库相同编译标志的 `-fsyntax-only` 检查；ON 全量（`build-pg`）**1368 tests, 0 failed**；OFF 全量（`build`）**1147 tests, 0 failed**；`check_layers.py` / `check_include_guards.py` 通过；ASan/UBSan **待平台验证**。
- 真机/平台矩阵（本云主机无物理路由器、无 Android/iOS 真机、无 netns/移动权限环境）：

| 项目 | 状态 | 可用替代证据 |
|---|---|---|
| OpenWrt + miniupnpd（IGDv1/v2） | **BLOCKED** | UPnP SOAP 编解码与假 HTTP 服务端测试（`test_port_mapper.cc`、`test_nat.cc`） |
| 家用路由器/FRITZ!Box（PCP MAP/ANNOUNCE） | **BLOCKED** | 假 PCP UDP 网关回环测试（`test_nat.cc`、`test_port_mapper_v524.cc`） |
| 纯 NAT-PMP 网关 | **BLOCKED** | 假 NAT-PMP 后端与主 socket 源端口测试（`test_port_mapper.cc`） |
| Android/iOS 本地网络权限拒绝（`UV_EACCES`） | **BLOCKED** | 发现失败 `UV_EACCES` 事件/回退路径单测；平台权限需真机 |
| Wi-Fi/蜂窝切换 network generation | **BLOCKED** | `InvalidateOnNetworkChange()` 单测（清理缓存/熔断/租约并发 `MappingLost`、generation 递增） |
| 移动端性能/功耗与直连成功率提升 | **BLOCKED** | 无真机/真实网关流量，未测量，不给出数字 |

## 19. 落地记录（v5.26.0，2026-12-28）

### 19.1 PCP `THIRD_PARTY`（opcode 3，受控）

- 类型与线格式（`include/uvpp/p2p/nat.h` / `src/p2p/nat.cc`）：`PcpThirdPartyRequest`（protocol/internal_port/suggested_external_port/lifetime/third_party/third_party_port）、`PcpThirdPartyReply`（result/code/lifetime/internal_port/external_port/external_address/third_party/third_party_port）；`PcpEncodeThirdParty` / `PcpDecodeThirdParty` 固定 80 字节，沿用 PEER 的 24 字节公共头（version/opcode/lifetime/client/nonce/protocol/ports），末尾地址段语义换成第三方内部地址。
- 策略：`pcp_peer_policy{allow_third_party=false, third_party_allowlist}`；`Pcp::ThirdParty()` 三道门——未开启、地址/端口未命中白名单（IP 相同端口不同也不算命中）、参数非法——分别 `UV_EACCES`/`UV_EACCES`/`UV_EINVAL`，只有全过才发包。这样即使误开开关，也不会把本机变成任意第三方的打洞跳板。
- 主 socket 分流：`p2p::Socket::Impl::Dispatch` 的网关 PCP 应答判定从 `opcode<=2` 扩到 `<=3`，THIRD_PARTY 应答不会误落 KCP/未知分支。

### 19.2 主 socket 的 PCP IPv6 pinhole

- `Socket::Impl::PcpMapPort` 去掉 `target.family() != AF_INET → UV_ENOTSUP`；新增 `LocalAddressToward()`：IPv4 直接走 `LocalIpv4Toward()`，IPv6 用一个临时 connected UDP socket 让内核给出源地址（`Endpoint` 没有 `ParseIpv6`，这条路不猜地址）。
- PCP 请求与应答的 client 地址按实际族编码/校验（`PcpClientAddress` 原生 16 字节），`net::Mapping::external_address` 可为 IPv6；回环假网关用例实测外部地址 `2001:db8::7`、外部端口 42000。

### 19.3 映射结果并入 `NatProfileCache`

- `port_mapper_options::on_connect_result(bool success, std::uint64_t now_ns)`：映射添加成功后 `true`，续期成功后 `true`，`Map()` 全协议失败后 `false`，`EmitLost()`（续期失败/到期/网络变化/net-loss 路径）后 `false`。
- `NatProfileCache::connect_result_sink()` 把 `RecordConnectResult` 绑成该回调：`options.on_connect_result = cache.connect_result_sink();`。端口映射失败与 P2P 连接失败共用同一连续失败窗口，`NeedsReprobe()` 的 `kConsecutiveFailures` 口径不再有两份账。
- 头文件方向：`nat_discovery.h` 已经包含 `port_mapper.h`，所以后者只声明 `std::function`，不引入前者，避免成环。

### 19.4 本版边界（未做，写明留给后续）

- PCP `FILTER` 仍只是策略开关，未上线 `FILTER` 选项的线格式。
- IPv6 SSDP（`[FF02::C]`）发现未实现，IPv6 网关目前只能显式给出或由路由表 `/proc/net/ipv6_route` 后续补齐。
- IPv6 PCP 只在本机回环假网关上实测，运营商 IPv6 网关（DHCPv6-PD 后 pinhole 行为）仍待平台验证。
- `on_connect_result` 只记失败，不决定何时重测；重测节奏仍由宿主按 `NatProfileCache::NeedsReprobe()` 调度。

## 20. v5.26.0 实测记录（2026-12-28，Linux x86_64 云主机）

- 新增/修改：`include/uvpp/p2p/nat.h`、`src/p2p/nat.cc`、`include/uvpp/p2p/port_mapper.h`、`src/p2p/port_mapper.cc`、`include/uvpp/p2p/nat_discovery.h`、`src/p2p/nat_discovery.cc`、`src/p2p/p2p.cc`、`tests/unit/p2p/test_port_mapping_v526.cc`、`CMakeLists.txt`、`include/uvpp/version.h`（5.26.0）、`CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 定向：`port_mapping_v526` 5 tests, 0 failed（线格式往返、策略门、失败计数、成功回调、IPv6 假网关 Map）；`port_mapper` 回归 12 tests, 0 failed；`nat` 回归通过。
- 全量：ON（`build-pg`）**1373 tests, 0 failed**；OFF（`build`）**1152 tests, 0 failed**；`check_layers.py`（0 new / 42 grandfathered）、`check_include_guards.py`（全部 `#pragma once`）通过。
- 平台矩阵：与 §18 相同仍为 BLOCKED（无物理路由器/无 Android·iOS 真机/无 netns 权限）；本版新增的 IPv6 证据仅限回环假网关，不代替真机结论。

## 21. 落地记录（v5.35.0，2026-12-28）

### 21.1 IPv6 SSDP 发现

- 常量与 M-SEARCH（`include/uvpp/p2p/nat_upnp.h`）：`kSsdpMulticastIpv6 = "ff02::c"`、`kUpnpIpv6FirewallSearchTarget = "urn:schemas-upnp-org:service:WANIPv6FirewallControl:1"`；`SsdpBuildMSearch(search_target, mx_seconds, host_header)` 新增第三参数，空串仍走 IPv4 默认 `HOST: 239.255.255.250:1900`（与 v5.22 线格式逐字节相同），IPv6 侧传 `[ff02::c]:1900`——IPv6 字面量不带方括号不是合法 `HOST`。
- 服务识别：`IsWanIpv6FirewallServiceType()`（大小写不敏感匹配 `urn:schemas-upnp-org:service:wanipv6firewallcontrol:` 前缀，故 `:1`/`:2` 都认）、`SelectWanIpv6FirewallService(desc)`（跳过没有 `controlURL` 的服务；设备根本没有该服务时返回 `nullptr`，这是 IGDv1 与"IPv6 防火墙不可远程驱动"路由器的正常情况）。
- 探测（`src/p2p/nat_gateway.cc`）：`ProbeUpnpIpv6()` 与 `ProbeUpnp()` 同形状——bind `AnyIpv6(0)` + `UV_UDP_IPV6ONLY`，组播加入尽力而为（失败不终止探测，单播测试目标照样可用），`M-SEARCH` 用防火墙 ST，收到的应答要求 `LOCATION` 与应答主机**同一主机**（`SameHostText()` 先各自 `Endpoint::ParseIpv6(...,0,&e)` 再比较，端口都是 0 所以 `operator==` 只比地址），且 `LOCATION` 必须解析成 `AF_INET6`；随后拉 description 填 `supports_ipv6_pinhole` / `ipv6_firewall_service_type` / `ipv6_firewall_control_url`。
- 选项与设备字段：`gateway_discovery_options{enable_upnp_ipv6=true, ssdp_target_ipv6=[ff02::c]:1900, ssdp_bind_ipv6, ssdp_ipv6_interface[32]}`；`gateway_device{supports_ipv6_pinhole, ipv6_firewall_service_type, ipv6_firewall_control_url}`。IPv4 与 IPv6 两路**独立开关**：一台路由器常常只有 IPv6 侧开放针孔，关掉 IPv4 UPnP 不应连带关掉 IPv6 探测。
- `PortMapper::FindDevice()` 保护：`kUpnpIgd` 且设备是"防火墙专属"（`supports_ipv6_pinhole && ipv6_firewall_service_type == service_type`，即没有 WAN 连接服务）时跳过——否则 IPv4 `AddPortMapping` 会打到防火墙命名空间，只换回 401 `InvalidAction`。

### 21.2 IGDv2 IPv6 防火墙针孔

语义与 IPv4 端口映射不同：针孔是**按来源地址+端口**放行入站，不是把端口转给内网某台机器，所以 `remote_host` 为空只表示"任意来源"，多数固件会以 708 `WildcardNotPermittedInSrcAddr` 拒绝。

- 请求/状态：`upnp_pinhole_request{remote_host, remote_port(0=通配), internal_client(必填), internal_port(0=通配), protocol, lease_seconds}`、`upnp_firewall_status{firewall_enabled, inbound_pinhole_allowed}`。
- 线格式：`UpnpBuildAddPinholeArgs`（六个参数按 IGDv2 §5.A.2.1 的**位置顺序**输出：RemoteHost / RemotePort / InternalClient / InternalPort / Protocol / LeaseTime，部分协议栈按位置而非名字匹配）、`UpnpBuildUpdatePinholeArgs`、`UpnpBuildDeletePinholeArgs`、`UpnpBuildGetPinholePacketsArgs`、`UpnpBuildCheckPinholeWorkingArgs`。
- 应答解析：`ParseUpnpFirewallStatus`（`NewFirewallEnabled` / `NewInboundPinholeAllowed`，同时兼容省略 `New` 前缀的固件；两个字段都缺 → `UV_EPROTO`，不能当成"防火墙关着"）、`ParseUpnpAddPinholeResponse`（`NewUniqueID`）、`ParseUpnpPinholePackets`（`NewPinholePackets`）、`ParseUpnpPinholeWorking`（`NewIsWorking`）。
- 客户端：`UpnpIgd` 增 `GetFirewallStatus` / `AddPinhole` / `UpdatePinhole` / `DeletePinhole` / `GetPinholePackets` / `CheckPinholeWorking`，全部走既有 `PostSoap`（同一套大小限制、拒 DOCTYPE/ENTITY、超时与取消）。`options.service_type` 必须是防火墙服务类型，否则网关回 401。`AddPinhole` 对空 `internal_client` 直接 `UV_EINVAL`，不发包。
- 错误码映射（`MapUpnpError`）：701 `PinholeSpaceExhausted` → `UV_ENOSPC`（换设备或等回收）、702 `FirewallDisabled` → `UV_EACCES`（提示用户开防火墙）、703 `InboundPinholeNotAllowed` → `UV_EPERM`（策略禁止）、704 `NoSuchEntry` → `UV_ENOENT`（针孔已被网关清掉）、705/706/707/708 → `UV_EINVAL`。分开放是刻意的：上层能区分"换设备"、"让用户动手"、"这个针孔没了"三种处置。

### 21.3 `gateway_discovery_options` 收成平凡可拷贝（真实缺陷，必须记）

改动过程中发现一个**编译器层面的真实崩溃**，与本版功能无关、但被本版的结构体增长暴露：

- 现象：`DiscoverGateways(loop, gateway_discovery_options{.timeout_ms = 0})`（用**临时对象**做实参）在同一进程内第二次调用前后 `free(): invalid pointer` → `SIGABRT`；把这个临时对象先落到具名变量再传，一切正常。
- 定位：把帧内的 `fprintf` / ASan 都用上后确认——GCC 11.4（Ubuntu 22.04 默认 `g++`）在"协程按值参数是非平凡可拷贝类型 + 实参是 prvalue + 帧较大"时，会在 `.actor` 的收尾里对一个错位的指针做释放（ASan：`attempting free on address which was not malloc()-ed`，偏移落在协程帧内部）。改私有帧池、去自定义 `operator new/delete`、换 `-O0` 都不影响结论。
- 处置：把 `gateway_discovery_options` 里唯一的 `std::string ssdp_ipv6_interface` 换成定长 `char ssdp_ipv6_interface[32]`。结构体因此变成平凡可拷贝（POD），参数拷贝/省略退化为 `memcpy`，不再和协程帧中的非平凡析构纠缠；接口名本来就是定长（`IFNAMSIZ`=16）。**约定**：会作为协程按值参数、且可能被 prvalue 实参调用的 options 结构一律保持平凡可拷贝，非平凡字段放堆上或改用定长缓冲。
- 反向证据：`nat_gateway` 5 项（含原先用 prvalue 实参的 `discovery_validates_arguments_and_handles_no_probes`）在修复后全绿；`v527` 5 项亦全绿。

### 21.4 本版边界（未做，写明留给后续）

- `PortMapper` 仍未按 IPv6 请求自动走 pinhole 路径：当前 pinhole 只能由调用方直接用 `UpnpIgd` 驱动，`PortMapper` 只在 `FindDevice` 里跳过防火墙专属设备。把 `port_mapping_request` 扩成"v4 MAP / v6 pinhole"两态、并把 pinhole 的 `UniqueID` 纳入租约续期，是下一版的事。
- `FILTER` 的 PCP 选项线格式仍未做（v5.26 起只有策略开关）。
- IPv6 SSDP / 针孔只在回环假网关（`udp6` 上的假 SSDP + 假 SOAP）上验证；真实运营商 IPv6 网关（DHCPv6-PD 后的 pinhole 行为）与 OpenWrt/FRITZ!Box 差异仍待平台验证，见 §22。

## 22. v5.35.0 实测记录（2026-12-28，Linux x86_64 云主机）

- 新增/修改：`include/uvpp/p2p/nat_upnp.h`、`src/p2p/nat_upnp.cc`、`include/uvpp/p2p/nat_gateway.h`、`src/p2p/nat_gateway.cc`、`src/p2p/port_mapper.cc`、`tests/unit/p2p/test_port_mapping_v527.cc`、`CMakeLists.txt`、`include/uvpp/version.h`（5.35.0）、`CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 定向：`port_mapping_v527` 5 tests, 0 failed（IPv6 M-SEARCH `HOST` 头与默认线格式不变；防火墙服务识别/选择；针孔参数线格式与漏 `New` 前缀解析；假 SOAP 网关上的 GetFirewallStatus→AddPinhole→Update→GetPinholePackets→CheckPinholeWorking→Delete 全链路 + 空 `internal_client` 拦在发包前；701/702/703/704/705/708 错误码映射与选项默认值）；`port_mapper` 回归 12 tests, 0 failed；`nat_gateway` 5 tests, 0 failed（含 §21.3 的 prvalue 回归）。
- 全量：ON（`build-pg`）**1378 tests, 0 failed**；OFF（`build`）**1157 tests, 0 failed**；`check_layers.py`（0 new / 42 grandfathered）、`check_include_guards.py`（全部 `#pragma once`）通过。
- 平台矩阵：与 §18/§20 相同仍为 BLOCKED（无物理路由器、无 Android·iOS 真机、无 netns 权限）。本版 IPv6 证据仅限回环假网关与假 SOAP 服务，不代替真机结论。

## 23. 落地记录（v5.39.0，2026-12-28）

上一版（§21）只做到"针孔客户端 + `PortMapper` 跳过防火墙专属设备"，针孔仍要调用方自己拿 `UpnpIgd` 驱动。本版把针孔收进 `PortMapper` 统一状态机：一次 `Map()` 得到可续期、可释放、可回退的租约。

### 23.1 请求两态（v4 MAP / v6 pinhole）

- `port_mapping_request`（`include/uvpp/p2p/port_mapper.h`）新增：`ipv6_pinhole`、`remote_host`、`remote_port`（0 = 通配）、`internal_client`（内网 IPv6；空时取 `port_mapper_options::upnp_ipv6_internal_client`，两者都空 → `UV_EINVAL`，不发包）。
- 针孔**没有外部端口可协商**：`suggested_external_port` 被忽略（`preserve_internal_port` 的自动填充也不做），`mapping.internal_port == external_port == 请求端口`。
- 网关不返回外部地址：`mapping_lease::external_endpoint` 保持为空。**对端要拨的是本机自己的全球 IPv6 地址 + `internal_port`**——调用方本来就知道自己的地址，`PortMapper` 不去猜。
- 租期：`AddPinhole` 应答只有 `NewUniqueID`，没有授权租期，所以 `mapping.lifetime_seconds` 记请求值；到点由 `UpdatePinhole` 续。
- 协议顺序：`ProtocolOrder()` 对 `ipv6_pinhole` 只返回 `{kUpnpIgd}`（`enable_upnp=false` 时为空 → `UV_ENOTSUP`）。PCP 的 IPv6 针孔/`FILTER` 由主 socket（`p2p::Socket`）负责，不经过 `PortMapper`。
- 设备选择：`FindPinholeDevice()` 要求 `protocol == kUpnpIgd && usable && supports_ipv6_pinhole && control_endpoint.valid() && !ipv6_firewall_control_url.empty()`。客户端（`MakePinholeClient`）的 `service_type` 取 `ipv6_firewall_service_type`（空则退回标准 `WANIPv6FirewallControl:1`），`control_url` 取 `ipv6_firewall_control_url`，**不是 IPv4 MAP 那一对**。

### 23.2 租约带针孔身份

- `Mapping::pinhole_unique_id`（`nat.h`，`AddPinhole` 的 `NewUniqueID`；0 = 非针孔）。
- `mapping_lease::pinhole` 与 `pinhole_unique_id`，随租约快照进入 `mapping_event` / `mapping_lost_event`。
- `mapping_lease::protocol` 仍是 `mapping_protocol::kUpnpIgd`（协议栈没变，变的是动作名与命名空间）。

### 23.3 动作与错误语义

- **Map**：`GetFirewallStatus` → `FirewallEnabled=0` 直接 `UV_EACCES`、`InboundPinholeAllowed=0` 直接 `UV_EPERM`（与 `AddPinhole` 的 702/703 同义，省掉一次必败的 AddPinhole）。固件没实现 `GetFirewallStatus`（非取消错误）**不拦路**，继续 `AddPinhole`，让网关自己的 701–708 走既有 `MapUpnpError` 映射。
- **Renew**：`RenewPinhole()` → `UpdatePinhole(unique_id, lease)`。失败时 `EmitLost → kFallback → Map()` 重试；**但 704 `NoSuchEntry`（`UV_ENOENT`）不熔断**——那是"这一条针孔被网关清掉/网关重启"，不是映射器坏了；UPnP 是针孔唯一的协议，一旦熔断，回退的 `Map()` 根本走不到 `AddPinhole`，等于永远救不回来。其他错误（超时/拒绝）仍照常熔断。
- **Release**：`ReleaseCurrent()` → `DeletePinhole(unique_id)`。

### 23.4 本版边界（未做）

- 针孔只在回环假 SOAP 网关上验证；真实运营商 IPv6 网关（DHCPv6-PD 后的 pinhole 行为、按来源地址/端口限制的 708、针孔表容量 701）仍待平台验证。
- `p2p::Socket` 还没有"按 `NatProfileCache` 的 IPv6 结论自动发针孔请求"的衔接：目前仍需调用方构造 `port_mapping_request{.ipv6_pinhole = true}`。
- PCP `FILTER` 选项线格式仍未做（与 §21.4 相同）。

## 24. v5.39.0 实测记录（2026-12-28，Linux x86_64 云主机）

- 新增/修改：`include/uvpp/p2p/nat.h`、`include/uvpp/p2p/port_mapper.h`、`src/p2p/port_mapper.cc`、`include/uvpp/p2p/nat_upnp.h`（注释版本号）、`tests/unit/p2p/test_port_mapping_v536.cc`、`CMakeLists.txt`、`include/uvpp/version.h`（5.39.0）、`CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 定向：`port_mapping_v536` 5 tests, 0 failed（`pinhole_map_uses_firewall_namespace`：假网关对非 `/ctl/Firewall` 路径或非防火墙 namespace 一律回 401，请求序列必须为 GetFirewallStatus → AddPinhole，body 带 `NewRemoteHost/NewRemotePort/NewInternalClient/NewInternalPort/NewLeaseTime`，租约 `pinhole=true`、`pinhole_unique_id=7`、`external_endpoint` 为空；`pinhole_input_and_status_gates`：空 `internal_client` → `UV_EINVAL` 且 0 请求、选项兜底、`UV_EACCES`/`UV_EPERM` 不浪费 AddPinhole、GetFirewallStatus 失败不拦路且 708 → `UV_EINVAL`；`pinhole_renew_and_release_lifecycle`：UpdatePinhole(7, 1800) 与 DeletePinhole(7) 的线格式；`pinhole_renew_704_falls_back_to_new_pinhole`：704 → `renew_failures=1/fallbacks=1/lost_events=1`，回退 AddPinhole 拿新 ID 8，随后续期与释放都打在新 ID 上；`pinhole_and_v4_device_selection`：无防火墙服务的设备 → 针孔 `UV_ENOTSUP` 且不向 IPv4 控制面发包、`ipv6_pinhole=false` 永不碰 `/ctl/Firewall`、`enable_upnp=false` → `UV_ENOTSUP`）。
- 回归：`port_mapper` 12 tests、`port_mapping_v526` 5、`nat_gateway` 5、`nat_v527` 5，均 0 failed。
- 全量（合入上游 `e910f57` 后以版本串 `5.39.0` 重编重跑）：ON（`build-pg`）**1387 tests, 0 failed**；OFF（`build`）**1166 tests, 0 failed**（1378/1157 + 本版 5 项 + 上游 sha256 4 项）；`check_layers.py`（0 new / 42 grandfathered）、`check_include_guards.py`（全部 `#pragma once`）。
- 平台矩阵：与 §18/§20/§22 相同仍为 BLOCKED（无物理路由器、无 Android·iOS 真机、无 netns 权限）。本版 IPv6 证据仅限回环假 SOAP 网关。

## 25. 落地记录（v5.42.0，2026-12-28）

### 25.1 一条 FILTER 的线上形状

RFC 6887 §13.3 的 FILTER 选项 24 字节：`Option Code=3 | Reserved | Option Length=20`，
随后 `Reserved | Prefix Length | Remote Peer Port(2)`，再接 16 字节远端地址（IPv4 用
`::ffff:0:0/96` 映射格式，与 MAP 头里其它地址字段同一套编码）。MAP 请求可带多条，按线上
顺序叠加成并集；`Prefix Length == 0` 表示"清空已有过滤器"，所以"换一条过滤" = 先发
`prefix 0` 再发新的，两条一起带。`PcpEncodeMapFiltered()` 只在 `lifetime_seconds != 0` 时
出包——带 FILTER 的删除请求按 RFC 会被网关回 MALFORMED_OPTION，本地直接拒绝更省一轮。

### 25.2 前缀长度按线上语义，不按"直觉"

`PcpFilter::prefix_length` 就是线上的那个字节：IPv6 `0..128`；IPv4 因为要叠加
`::ffff:0:0/96` 的 96 位，合法区间是 `96..128`（单主机 128、/24 子网 120）。调用方若按
IPv4 直觉填 24，`PcpFilterValid()` 返回 false，`PcpEncodeFilter()` / `PcpEncodeMapFiltered()`
返回空串、`Pcp::MapFiltered()` 返回 `UV_EINVAL`——不静默改写成 120，避免"以为过滤了 /24
其实过滤了别的"。

### 25.3 公开 API 与受控入口

- `struct PcpFilter { Endpoint remote; std::uint8_t prefix_length = 128; std::uint16_t remote_port = 0; }`
- `bool PcpFilterValid(const PcpFilter&)`；`std::string PcpEncodeFilter(const PcpFilter&)`
- `std::string PcpEncodeMapFiltered(request, nonce, client, filters)`（60 + 24*N 字节）
- `std::optional<std::vector<PcpFilter>> PcpDecodeMapFilters(payload)`（跳过未知选项；
  截断 TLV / 长度非 4 的倍数 / `code=3` 但 `length != 20` / 非 MAP opcode → nullopt）
- `Pcp::MapFiltered(request, std::vector<PcpFilter> filters, token)`：`pcp_peer_policy::allow_filter`
  不开时 `UV_EACCES`（一个包不发）；空列表、`lifetime_seconds == 0`、`internal_port == 0`、
  任一条非法都 `UV_EINVAL`。`filters` 按值收进协程帧（`Pcp::Map` / `Unmap` 走
  `PcpMap(..., {})`），和 `THIRD_PARTY` 的受控风格一致。

### 25.4 本版边界（未做）

- FILTER 只在回环假网关上验证；真实网关 / CPE 对 FILTER 的支持率与
  EXCESSIVE_REMOTE_PEERS 的实际行为仍 BLOCKED（同 §18/§20/§22/§24）。
- `PortMapper` 与 `p2p::Socket` 的 PCP 映射路径还没有接 FILTER：要过滤入站对端，调用方
  目前得自己拿 `Pcp::MapFiltered()`（`PortMapper` 仍只发不带选项的 MAP）。
- "换过滤 = 先 `prefix 0` 再新 filter" 需要调用方自己拼两条，本版没提供便捷封装。

## 26. v5.42.0 实测记录（2026-12-28，Linux x86_64 云主机）

- 新增/修改：`include/uvpp/p2p/nat.h`、`src/p2p/nat.cc`、`tests/unit/p2p/test_nat_pcp_filter.cc`、
  `CMakeLists.txt`、`include/uvpp/version.h`（5.42.0）、`CHANGELOG.md`、
  `docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 定向：`nat_pcp_filter` 3 tests, 0 failed（`filter_codec_layout_and_rules`：24 字节布局逐字节核对、
  IPv6 /64 与 IPv4-mapped /32 两种地址、`{prefix 0, 新 filter}` 两条、`PcpDecodeMapFilters` 回读、
  IPv4 前缀 24 / IPv6 129 / 无地址 / prefix 0 带端口 全部拒绝、lifetime 0 与短 nonce 空串；
  `filter_option_parsing_robustness`：未知选项跳过、截断 / 错长 / 越界 / FILTER 长度 16 / 非 MAP
  全 nullopt、回显 FILTER 的 84 字节 MAP 应答仍被 `PcpDecodeMap` 接受；
  `pcp_map_filtered_policy_and_gateway`：默认 `UV_EACCES` 0 包、4 种 `UV_EINVAL` 0 包、合法请求
  假网关收到的就是 84 字节带 FILTER、结果码 13 → `UV_ENOSPC`）。
- 回归：`nat_v527`、`nat_gateway`、`port_mapper`、`port_mapping_v526`、`port_mapping_v536` 均 0 failed。
- 全量：ON（`build-pg`）**1390 tests, 0 failed**；OFF（`build`）**1169 tests, 0 failed**
  （上一版 1387/1166 + 本版 3 项；测得于 `3daaa18` + 本版树，之后 rebase 到上游 `f3a9d72`
  ——ws 解掩码宽向量，只改 `src/web/websocket.cc` 并新增 1 项 ws 用例，不触及本版路径——合入后未再重跑全量）；`check_layers.py`（0 new / 42 grandfathered）、
  `check_include_guards.py`（全部 `#pragma once`）。
- 平台矩阵：与 §18/§20/§22/§24 相同仍为 BLOCKED（无物理路由器、无 Android·iOS 真机、无 netns 权限）。

## 27. 落地记录（v5.45.0，2026-12-28）

### 27.1 文本形态与线上语义

`port_mapping_filter { remote_host, prefix_length = 128, remote_port = 0 }` 是 FILTER 的
文本形态；`port_mapping_request::pcp_filters` 是它的列表。`PortMapper` 在 `Map()` 入口用
`ConvertPcpFilters()` 转成 `PcpFilter`：`remote_host` 走 `Endpoint::FromString(text, 0)`
（IPv4、裸 IPv6、带方括号 IPv6 都行），`prefix_length` **原样照抄线上语义**（IPv4 写
`96 + 位数`，写 24 直接 `UV_EINVAL`，不静默改写），然后逐条过 `PcpFilterValid()`。
`prefix_length == 0` 的清空项允许 `remote_host` 留空且要求 `remote_port == 0`；非零前缀时
空 host、`0.0.0.0`、`::` 都拒。`port_mapping_filter` 被放在 `port_mapping_request` 之前声明，
方便调用方写 `request.pcp_filters = {{"203.0.113.7", 120, 0}}`；放在哪一级命名空间不随
`nat.h` 的 `PcpFilter` 走。

### 27.2 闸门顺序与"绝不回退"

`Map()` 在 `internal_port` 校验之后、`Discover()` 之前处理 `pcp_filters`，顺序是：

1. `!options_.allow_pcp_filter` → `UV_EACCES`（默认关，防误用）；
2. `request.ipv6_pinhole` → `UV_EINVAL`（针孔只走 UPnP，表达不了 PCP 过滤）；
3. `ConvertPcpFilters()` 失败 → `UV_EINVAL`；
4. `!Enabled(kPcp)` → `UV_ENOTSUP`（PCP 被配置关闭，别的协议表达不了过滤）。

四种情况都是 0 次 `backend.discover`、0 次 `backend.map`、0 个 UDP 包。`ProtocolOrder()`
在 `pcp_filters` 非空时只返回 `{kPcp}`：不回退 NAT-PMP/UPnP 是刻意的——"映射建好了但过滤没
生效"意味着任意公网地址都能打进来，比"没有映射"更糟。不带 filters 的请求完全走老路径。

### 27.3 透传与生命周期

- `MapWithProtocol()` 只给 `protocol == kPcp` 构造 `wire.filters`（NAT-PMP/UPnP 分支不碰）；
- `p2p::Socket::Impl::PcpMapPort()` 增按值 `std::vector<nat::PcpFilter> filters`（在 callable
  参数之前），仅当 `lifetime_seconds != 0` 才写到 `MappingRequest::filters`——删除 MAP 不带
  FILTER（RFC 6887 §13.3 回 MALFORMED_OPTION）；
- `PcpEncodeMap()` 改用 `request.filters`：非空时要求 `lifetime != 0` 且每条
  `PcpFilterValidWire`，否则返回空串；`PcpEncodeMapFiltered()` 仍只认显式参数；
- `Pcp::Map()` 见到非空 `request.filters` 转 `MapFiltered(request, request.filters, token)`，
  共用 `pcp_peer_policy::allow_filter` 闸门；`MapFiltered()` 的 `filters` 仍按值收进协程帧；
- `Renew()` 用 `active_request_`（保存了 `pcp_filters`）重走 `MapWithProtocol`，自动沿用同组
  过滤；`ReleaseCurrent()` 构造的删除 `MappingRequest` 默认空 filters。

### 27.4 本版边界（未做）

- 仅有回环假网关 / 假 backend 的证据；真实网关对 FILTER 的支持、多 FILTER 的并集语义、
  EXCESSIVE_REMOTE_PEERS 行为仍 BLOCKED（同 §18/§20/§22/§24/§26）。
- "换过滤 = `{prefix 0, 新 filter}`" 仍需调用方自己拼两条，没有便捷封装（也没有把上次的
  过滤缓存下来做差量）。
- IPv6 针孔与 FILTER 不共存（`UV_EINVAL`）；它是 UPnP `AddPinhole` 的语义，没有 PCP FILTER
  等价物。

## 28. v5.45.0 实测记录（2026-12-28，Linux x86_64 云主机）

- 版本号 **5.45.0**：本批开发期间共享 main 上另有两个 Agent 连续占号——`3514f8d`（WS 压测客户端
  批量化）写了 CHANGELOG 的 `## 5.43.0` 节、`34afcb7`（多 worker HTTP + nginx 2-worker 窗口）
  写了 `## 5.44.0` 节并改了 `version.h`；本批按"一版一号"先让 43 再让 44，最终落在 5.45.0
  （CHANGELOG 顶部 5.45.0 → 5.44.0 → 5.43.0 → 5.42.0），中间在 5.44.0 树上已跑过一次全量
  （ON 1395 / OFF 1174 全绿），抬到 45 后再重编重跑。
- 新增/修改：`include/uvpp/p2p/nat.h`、`src/p2p/nat.cc`、`src/p2p/p2p.cc`、
  `include/uvpp/p2p/port_mapper.h`、`src/p2p/port_mapper.cc`、
  `tests/unit/p2p/test_port_mapping_v545.cc`、`CMakeLists.txt`、`include/uvpp/version.h`（5.45.0）、
  `CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 定向：`port_mapping_v545` 4 tests, 0 failed；`nat_pcp_filter` 3 tests, 0 failed。
- 回归：见下方全量结果。
- 全量：ON（`build-pg`）**1395 tests, 0 failed**；OFF（`build`）**1174 tests, 0 failed**（上一版
  1390/1169 + 本版 4 项 + 上游 ws/HTTP 变更）。ON 首轮跑出 1 个既有偶发失败
  `port_mapper_v524.auto_renew_preserves_port_and_emits_lost`（`test_port_mapper_v524.cc:399`
  的 `state() == kFailed` 在整机高负载下竞速；单独重跑与整树重跑均通过，与本版改动无关，
  未动该用例）。`check_layers.py`（0 new / 42 grandfathered）、`check_include_guards.py`
  （235 header 全部 `#pragma once`）。
- 平台矩阵：与 §18/§20/§22/§24/§26 相同仍为 BLOCKED（无物理路由器/CPE、无 Android·iOS 真机、
  无 netns 权限、无 Windows/macOS 实跑）。本版 FILTER 证据仅限回环假网关与假 backend。

## 29. 落地记录（v5.47.0，2026-12-28）

### 29.1 为什么需要"清空项"

RFC 6887 §13.3 的 FILTER 选项在同一个 MAP 里按线上顺序叠加成并集，`Prefix Length == 0` 的一条
是"清空已有过滤器"。5.45.0 把 FILTER 接进 `PortMapper` 后，调用方能传 `pcp_filters`，但"换成
另一组"必须自己拼 `{prefix 0, 新...}`——漏了清空项就变成只加不删，网关侧悄悄留着一堆旧白名单。

### 29.2 公开 API

- `std::vector<port_mapping_filter> BuildPcpFilterReplacement(const std::vector<port_mapping_filter>& filters)`
  （`port_mapper.h`）：`{清空项(prefix_length=0, remote_port=0, 空 host), filters...}`；
  `filters` 为空 → 只有清空项 = 清掉全部过滤、回到不过滤的映射。
- `PortMapper::ReplacePcpFilters(std::vector<port_mapping_filter> filters, CancelToken token = {})`：
  仅对**活动 PCP 租约**生效，拒绝都发生在发现/发包之前：

  | 条件 | 返回 |
  |---|---|
  | 没有活动租约（`lease_.state != kActive` / 协议未知） | `UV_ENOENT` |
  | 活动租约不是 PCP（NAT-PMP / UPnP / 针孔） | `UV_ENOTSUP` |
  | `options_.allow_pcp_filter == false` | `UV_EACCES` |
  | 过滤文本/前缀非法（同 `Map()` 的 `ConvertPcpFilters` 规则） | `UV_EINVAL` |
  | `token` 已取消 | `UV_ECANCELED` |

  通过后复制 `active_request_`：`preferred = kPcp`、`ipv6_pinhole = false`、
  `pcp_filters = BuildPcpFilterReplacement(filters)`、`suggested_external_port = 当前外部端口`、
  `lifetime_seconds = 请求租期`（有记录时），再走 `Map()`——同 internal_port + 同 external_port 的
  PCP MAP 在网关侧是"更新现有映射"，事件/熔断/自动续期全部复用；带过滤时 `ProtocolOrder()` 只有
  `{kPcp}`，不会回退 NAT-PMP/UPnP。成功后 `active_request_` 换成新请求，`Renew()` 自动带新过滤。
- `p2p::Socket::ReplacePcpFilters(filters, token)`：透传；还没 `MapPortAuto` 过（没有 PortMapper）
  → `UV_ENOENT`。

### 29.3 本版边界（未做）

- 仍是假 backend 验的；真实网关对"同端口 MAP + 新 FILTER 列表"是替换还是合并、多 FILTER 并集上限
  仍 BLOCKED（同 §18/§20/§22/§24/§26/§28）。
- 没有"只加一条 / 只删一条"的差量 API，只有整组替换。
- 替换失败（网关拒绝等）时旧租约在 `Map()` 失败路径里会被标 `Failed`，网关侧旧过滤可能仍生效——
  与 `Map()` 其它失败同语义，不做回滚。

## 30. v5.47.0 实测记录（2026-12-28，Linux x86_64 云主机）

- 版本号 **5.47.0**：本地基线 5.45.0 上 rebase 了上游 `ae9344e`（perf web · 5.46.0），本批按
  一版一号抬到 5.47.0；CHANGELOG 顶部 5.47.0 → 5.46.0 → 5.45.0。
- 新增/修改：`include/uvpp/p2p/port_mapper.h`、`src/p2p/port_mapper.cc`、
  `include/uvpp/p2p/p2p.h`、`src/p2p/p2p.cc`、
  `tests/unit/p2p/test_port_mapping_v547.cc`、`tests/unit/p2p/test_port_mapper_v524.cc`（测试去抖，
  见下）、`CMakeLists.txt`、`include/uvpp/version.h`（5.47.0）、`CHANGELOG.md`、
  `docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 定向：`port_mapping_v547` 4 tests, 0 failed；`port_mapping_v545` 4、`nat_pcp_filter` 3、
  `port_mapper` 14，均 0 failed。
- 顺手修掉一个既有偶发失败：`port_mapper_v524.auto_renew_preserves_port_and_emits_lost`
  （`test_port_mapper_v524.cc`）在 `lost_count > 0` 时立刻断言 `state() == kFailed`，但 `EmitLost`
  在回退 `Map()` 之前调用，回退还在路上时状态是 `kDiscovering`——整机高负载下窗口拉长就偶发
  失败（5.43 批次首轮、本批 OFF 首轮各撞到一次；单跑与轻载整树均通过）。改成
  `WaitFor(lost_count > 0 && state() == kFailed)`；产品代码未动。
- 全量：ON（`build-pg`）**1399 tests, 0 failed**；OFF（`build`）**1178 tests, 0 failed**
  （上一版 1395/1174 + 本版 4 项）。`check_layers.py`（0 new / 42 grandfathered）、
  `check_include_guards.py`（235 header 全部 `#pragma once`）。
- 提交前 rebase 到上游 `a9d5203`（build(bench)：只改 `scripts/bench-regression.sh`、
  `benchmarks/ws/README.md` 与 CHANGELOG，无库代码），未再重编重跑。
- 平台矩阵：与 §18/§20/§22/§24/§26/§28 相同仍为 BLOCKED；本版证据仅假 backend。

## 31. 落地记录（v5.53.0，2026-12-28）

### 31.1 缺口：针孔租约产不出候选

IGDv2 `WANIPv6FirewallControl::AddPinhole` 的语义是"在网关防火墙上为本机某个 IPv6 地址 + 端口
开一个洞"，网关**只回 `UniqueID`，不回外部地址**——放行的就是本机自己的 IPv6。5.39.0 把针孔接进
`PortMapper` 后，租约里 `pinhole = true`、`pinhole_unique_id != 0`，但 `external_endpoint` 是空的
（`mapping.external_port` 也是 0）。而 `BuildMappingCandidate()` 的第一个条件就是
`lease.external_endpoint.valid() && port() != 0`，于是针孔租约**一个候选都产不出来**，
`Socket::port_mapping_candidate()` 永远是空——P2P 侧打通了针孔却没有可注入的直连候选。

### 31.2 公开 API

- `Result<P2pCandidate> BuildPinholeCandidate(const nat::mapping_lease& lease,
  const Endpoint& local_ipv6, std::uint16_t id, std::uint32_t priority = kDirectMappingCandidatePriority)`
  （`nat_discovery.h`）：候选端点 = `{local_ipv6, lease.mapping.internal_port}`，
  `reachability = kDirectPublic`、`direct_public = true`、`transport_mask = KCP|QUIC`（`kTcp` 映射再加 TCP 位）。

  | 条件 | 返回 |
  |---|---|
  | `lease` 非 `kActive` / `!lease.pinhole` / `internal_port == 0` / `id == 0` | `UV_EINVAL` |
  | `local_ipv6` 空或非 `AF_INET6` | `UV_EADDRNOTAVAIL` |
  | 分类不是 `kGlobalUnicast` / `kUniqueLocal`（回环、`fe80::/10`、组播、IPv4-mapped、`2001:db8::/32` 文档前缀、`2001::/32` Teredo、`2002::/16` 6to4、NAT64） | `UV_EADDRNOTAVAIL` |

  为什么按地址类别卡：把 `fe80::` 或 `2001:db8::` 当"公网候选"发出去，对端会拿一个永远不可达的
  地址去敲门，白烧探测预算；ULA 允许（同内网/同运营商场景可打洞），优先级由调用方压。
- `bool UpsertPinholeCandidate(std::vector<P2pCandidate>&, const nat::mapping_lease&,
  const Endpoint& local_ipv6, std::uint16_t id, mapping_candidate_meta* meta = nullptr)`：
  与 `UpsertMappingCandidate()` 共用同一套去重/覆盖规则（同 id 覆盖、同 `(family, port)` 只留更优
  优先级），`meta.fixed_external_port` 对针孔天然为 false（`external_port(0) != internal_port`）。

### 31.3 `p2p::Socket::MapPortAuto` 针孔路径收口

- **本地地址必填**：`request.ipv6_pinhole == true` 时，`request.internal_client` 与
  `options.upnp_ipv6_internal_client` 都为空 → 在网关发现/发包**之前**就 `UV_EINVAL`；
  给成 IPv4 字面量同样 `UV_EINVAL`（针孔要的是本机 IPv6）。
- **不白跑 IPv4 查询**：针孔请求不再走 `LocalIpv4Toward()` 去填 `upnp_internal_client`（那是 IPv4
  MAP/UPnP 端口映射用的字段），省一次建 socket + 连接探路。
- **候选按 `lease.pinhole` 分流**：`Map()` 成功后与 `on_mapping_updated`（续期）里都是
  `lease.pinhole ? BuildPinholeCandidate(lease, pinhole_local, 1) : BuildMappingCandidate(lease, 1)`，
  即针孔续期后候选端点跟着走（IPv6 不变、端口不变，仍刷新 `mapping_candidate` 以备租期变化后重建）。

### 31.4 本版边界（未做）

- 仍是假网关/纯函数验证；真实 IPv6 网关（FRITZ!Box / OpenWrt `miniupnpd` IGDv2）针孔放行后
  "外部可直连"未实测，BLOCKED 同 §18/§20/§22/§24/§26/§28/§30。
- `local_ipv6` 仍由调用方给（`internal_client`），没有"从 IPv6 路由表自动挑本机全球地址"的逻辑
  （§19.4 的 `/proc/net/ipv6_route` 补齐仍标后续）；也没有按 `NatProfileCache` 的 IPv6 结论
  自动决定"要不要发针孔"（§23.4）。
- 候选优先级沿用 `kDirectMappingCandidatePriority`（50），未对 ULA 单独降级。

## 32. v5.53.0 实测记录（2026-12-28，Linux x86_64 云主机）

- 版本号 **5.53.0**（`UVPP_VERSION_MINOR 48`）；CHANGELOG 顶部 5.53.0 → 5.47.0 → 5.46.0。
- 新增/修改：`include/uvpp/p2p/nat_discovery.h`、`src/p2p/nat_discovery.cc`（`EndpointWithPort`
  sockaddr 级换端口 + `UpsertBuiltCandidate` 共用去重 + `BuildPinholeCandidate`/`UpsertPinholeCandidate`）、
  `src/p2p/p2p.cc`（`MapPortAuto` 针孔路径）、`tests/unit/p2p/test_port_mapping_v553.cc`、
  `CMakeLists.txt`、`include/uvpp/version.h`、`CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 定向：`port_mapping_v553` 5 tests, 0 failed；回归 `port_mapping_v547` 4、`port_mapping_v545` 4、
  `nat_pcp_filter` 3、`port_mapper` 14、`nat_discovery`、`p2p` 全部 0 failed。
- 全量：ON（`build-pg`）**1404 tests, 0 failed**；OFF（`build`）**1183 tests, 0 failed**（上一版 1399/1178 + 5）。
- `check_layers.py` 0 new / 42 grandfathered；`check_include_guards.py` 235 header 全部 `#pragma once`。
- 版本号抢占：本批开发期间共享 main 上另一 Agent 以 `## 5.48.0` 提交了 docs-only 条目
  （`docs(bench)` 短连接 2× 归因，`version.h` 未动）。本批先落 5.48.0，fetch 后又连续被抢 5.49.0、5.51.0，最终抬到 **5.53.0**
  （`UVPP_VERSION_MINOR 49`）再 rebase 到 `1b3c5f9`，CHANGELOG 顺序 5.53.0 → 5.51.0 → 5.49.0 → 5.48.0 → 5.47.0，
  测试文件随之改名 `test_port_mapping_v553.cc`、套件 `port_mapping_v553`。
- 平台矩阵：与 §18/§20/§22/§24/§26/§28/§30 相同仍为 BLOCKED；本版证据仅纯函数 + 回环 Socket 早退路径。

## 33. 落地记录（v5.56.0，2026-12-28）

### 33.1 缺口：调用方不知道该拿哪个 IPv6

v5.53.0 之后针孔链路是通的：`MapPortAuto(ipv6_pinhole=true)` → `AddPinhole` → 租约 →
`BuildPinholeCandidate()` → P2P 候选。但前置条件是调用方自己把本机 IPv6 填进
`request.internal_client` / `options.upnp_ipv6_internal_client`。真实客户端没有这个知识：
枚举网卡会拿到一堆 `fe80::`（要 scope id，发到对端没用）、可能的 ULA，以及"到底哪张网卡
是默认出口"这个只有路由表知道的问题。于是"打通了但用不上"变成了"用得上但填不出地址"。

### 33.2 公开 API

- `Task<Result<Endpoint>> Socket::LocalIpv6(CancelToken token = {})`：

  | 情况 | 结果 |
  |---|---|
  | `P2pOptions::bind` 是具体 IPv6（非 `::`） | 原样返回该地址（端口按绑定值，通常是 0） |
  | 未绑定具体 IPv6 | 建临时 UDP socket，`connect()` 探测目标后读 `getsockname()`，**不发包** |
  | 探测结果分类不是 `kGlobalUnicast` / `kUniqueLocal` | `UV_EADDRNOTAVAIL` |
  | 本机没有 IPv6 出口 | `UV_ENETUNREACH` / `UV_EADDRNOTAVAIL` / `UV_EAFNOSUPPORT` 等 |
  | `token` 已取消 | `UV_ECANCELED` |

  显式绑定那条"连回环也返回"是有意的：调用方写了 `bind=[::1]:0` 就是它自己要测回环，库不该
  替它否决；"必须 global/ULA"这条只约束**自动挑**的那条路径。
- `Task<Result<nat::mapping_lease>> Socket::MapPinholeAuto(nat::port_mapper_options options = {},
  CancelToken token = {})`：`request.ipv6_pinhole = true`、`internal_port = port()`、
  `internal_client = AddressOnly(LocalIpv6())`（`options.upnp_ipv6_internal_client` 已填则不覆盖），
  最终仍走 `MapPortAuto()`——所以 v5.53.0 的候选分流、v5.39.0 的续期/释放语义全部继承。
- `port_mapper_options::ipv6_probe_target`（`Endpoint`）：探测目标可换；`MapPinholeAuto` 见到它就
  直接对它探测（便于"按内网/运营商出口判断"），非 IPv6 端点 → `UV_EAFNOSUPPORT`。

### 33.3 本版边界（未做）

- 本机（Linux x86_64 云主机）只有 `fe80::/64`，**没有全局 IPv6**：探测路径实测走的是
  `UV_ENETUNREACH`，所以"成功挑到 global/ULA"这一支只由单测的断言形态兜住
  （要么可用地址、要么说得清的负错误码），没有真实成功样本。
- 仍不做 §23.4 的"按 `NatProfileCache` 的 IPv6 结论自动决定要不要发针孔"；也不读
  `/proc/net/ipv6_route`（走的是跨平台的 `connect()` 借路由表，Android/iOS 同样适用，但未上真机）。
- 真实 IGDv2 网关针孔"外部真能直连"仍 BLOCKED（同 §31.4）。

## 34. v5.56.0 实测记录（2026-12-28，Linux x86_64 云主机）

- 版本号 **5.56.0**（`UVPP_VERSION_MINOR 54`）；CHANGELOG 顶部 5.56.0 → 5.53.0 → 5.52.0。
- 新增/修改：`include/uvpp/p2p/p2p.h`（`LocalIpv6` / `MapPinholeAuto`）、
  `include/uvpp/p2p/port_mapper.h`（`ipv6_probe_target`）、`src/p2p/p2p.cc`
  （`Impl::ProbeLocalIpv6` + `AddressOnly` + 两个公开入口）、
  `tests/unit/p2p/test_port_mapping_v556.cc`、`CMakeLists.txt`、`include/uvpp/version.h`、
  `CHANGELOG.md`、`docs/{PLAN-PORT-MAPPING,DESIGN,API-REFERENCE}.md`。
- 定向：`port_mapping_v556` 4 tests, 0 failed；`port_mapping*` 回归（v553/v547/v545/v524 …）全通过。
- 全量：OFF（`build`）**1187 tests, 0 failed**；ON（`build-pg`）**1408 tests, 0 failed**（上一版 1183/1404 + 4）。
- `check_layers.py` 0 new / 42 grandfathered；`check_include_guards.py` 235 header 全部 `#pragma once`。
- 环境事实：`ip -6 route` 只有 `fe80::/64`；`ip -6 route get 2001:4860:4860::8888` →
  `Network is unreachable`，对应探测路径的 `UV_ENETUNREACH`。
