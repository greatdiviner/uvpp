# PLAN-IP-NAT-DISCOVERY：IPv4/IPv6 可用性探测与 NAT 两轴行为判定

> 状态：**部分实现（v5.4.0 已落地本地能力/标签推导、四套接字 Responder 与主 socket `DiscoverNatProfile`；v5.21.0 已落地结果缓存 TTL/网络变更失效/连续失败重测触发、结构化上报与候选策略对接；netns 与跨平台真机验证待续；计划原定依赖 `PLAN-CLOCK` 的 `clock::uptime_ns()`，v5.20.0 已改为 `clock::uptime_ns()`）。端口映射设备发现/多协议映射本体另见 [`PLAN-PORT-MAPPING.md`](PLAN-PORT-MAPPING.md)（规划中）。**
> 输入需求：判断本机 IPv4 / IPv6 的可用状态（区分「有地址」「能出网」「能被连」），判定每个地址族的 NAT 映射/过滤两轴行为，提供自建 STUN 探测服务端（RFC 5780 行为发现、双栈、双 IP、双端口），输出结构化结果供 P2P 建联、调度排序与拨测诊断使用。
> 定位：在现有 `p2p::stun::`（RFC 5389 Binding + RFC 5780 `Discover` + `Responder`）之上，补齐**本机四层能力探测、IPv6 地址分类、两轴行为→标签推导、完整 2×2 探测服务端、双族探测状态机与 P2P/调度对接**；保持无 C++ 异常、纯错误码、零第三方依赖、与现有 `p2p::Socket` 单端口复用模型一致。

---

## 1. 结论前置与边界

- **IPv4、IPv6 都要做判定**；不要用一维 NAT 类型枚举，使用「映射行为（mapping）+ 过滤行为（filtering）」两条正交轴，再由两轴推导对外展示标签 `nat_label`；其中 `open_internet` 表示**真正公网直连**（IPv4 无 NAT，或 IPv6 有 `2000::/3` 公网前缀且 STUN 反射地址与本地地址一致）。
- 必须使用最终发送 P2P 数据的那个主 UDP socket 做探测（绑定固定本地端口）；每个地址族各一个 socket、绑定同一端口号，族内所有流量共用该 socket。两族映射天然独立，不违背「单 socket 复用同一 NAT 映射」原则。
- 探测全程使用 `clock::uptime_ns()`（休眠期间链路不存在，禁止 `continuous`）；按 `PLAN-CLOCK` 目标 v5.4.0 落地，若实现时该模块尚未合入，临时使用 `uvpp::MonotonicNanos()` 并标注待替换，不得使用墙钟。
- 判定结果只用于排序与策略选择，不当作「一定能打通」的判据；实际建联仍靠多候选并行 + 中继兜底。
- **明确不做**：TURN 中继实现（另行规划）、ICMP 探测（权限/被丢弃/结果不可用）、把第三方公共 STUN 用于判定与上报（无法保证 `OTHER-ADDRESS`，可能失真）、后台唤醒探针、突破 OS 调度限制。

---

## 2. 与现有仓库结构的映射（不新增平行顶层目录）

原设计中的 `net/capability`、`net/stun`、`net/nat`、`apps/stun-server` 在 uvpp 中按现有模块归位，避免另起一套命名空间：

| 原设计位置 | uvpp 落地位置 | 说明 |
|---|---|---|
| `net/capability/*` | `include/uvpp/p2p/ip_capability.h` + `src/p2p/ip_capability.cc`（或平台适配放 `src/platform/ip_capability_*.cc`） | 地址分类、网卡/地址枚举、`capability_snapshot` 组装；纯本地无网络 |
| `net/stun/*` | 扩展现有 `include/uvpp/p2p/stun.h`、`src/p2p/stun.cc`（必要时拆 `stun_discovery.cc`） | 复用成熟编解码/Client/Responder；仅补缺口属性、服务端能力与扩展选项，保持旧 API 行为 |
| `net/nat/*` | 新增 `include/uvpp/p2p/nat_discovery.h` + `src/p2p/nat_discovery.cc` | 两轴枚举/标签推导纯函数、探针计划、客户端状态机、`nat_profile`/`capability_snapshot` 高层接口 |
| `apps/stun-server/*` | 嵌入库：扩展 `stun::Responder`（或 `stun::DiscoveryServer`）；独立可执行：`examples/p2p/stun_server.cc` | 不新增与现有目录不一致的 `apps/`；配置结构、套接字矩阵、限流、指标都在库内可测 |
| `net/endpoint.hpp` | 复用 `include/uvpp/transport/endpoint.h` | 不重复造地址类型 |

依赖方向：`p2p/ip_capability` 只依赖 `platform`/`core`；`p2p/stun` 只依赖 `core` + `transport/endpoint`（保持既有依赖）；`p2p/nat_discovery` 依赖上述两者与 `clock`；示例仅依赖公共头。公共头不包含 `<uv.h>`，符合分层检查 `scripts/ci/check_layers.py`。

---

## 3. 数据模型

### 3.1 IPv6 地址分类

```cpp
namespace uvpp::net {  // 或 uvpp::p2p::net，最终以公共头命名评审为准

enum class ipv6_addr_class : std::uint8_t {
  kNone,               // 无 IPv6 地址
  kLoopbackOnly,       // 只有 ::1
  kLinkLocalOnly,      // 只有 fe80::/10，等价于没有 IPv6
  kUlaOnly,            // 只有 fc00::/7，私网
  kGlobal,             // 2000::/3，有公网前缀
  kTunnel6to4,         // 2002::/16，低质量，不建议用于 P2P
  kTunnelTeredo,       // 2001::/32，不建议用于 P2P
  kNat64Synthesized,   // 64:ff9b::/96，翻译地址，不是自身公网地址
};

}  // namespace uvpp::net
```

判定规则：枚举网卡地址，按上表前缀分类；`ff00::/8` ICMPv6 组播与 `::ffff:0:0/96` IPv4-mapped 地址一律忽略；嵌套前缀按特殊优先（`nat64_synthesized` 优先于 `global`，`tunnel_6to4`/`tunnel_teredo` 优先于 `global`）。同时检测 DNS64/CLAT 环境（`nat64_env`）与 `v6_only_network`（仅 IPv6 且有 global 地址、无 IPv4 全球地址）。

### 3.2 两轴行为枚举与对外标签

```cpp
enum class mapping_behavior : std::uint8_t {
  kUnknown,
  kOpen,                      // 无 NAT
  kEndpointIndependent,       // EIM：映射只跟源端口有关，可预测
  kAddressDependent,          // ADM：映射随目标 IP 变化
  kAddressPortDependent,      // APDM：映射随目标 IP + 端口变化（对称 NAT）
};

enum class filtering_behavior : std::uint8_t {
  kUnknown,
  kOpen,                      // 无防火墙
  kEndpointIndependent,       // 任意外部地址端口可入
  kAddressDependent,          // 只接受已通信过的 IP
  kAddressPortDependent,      // 只接受已通信过的 IP + 端口
};

enum class nat_label : std::uint8_t {
  kUnknown,
  kOpenInternet,              // 真正公网直连：mapping == open（或 IPv6 公网且 mapped == local）
  kFullCone,
  kRestrictedCone,
  kPortRestrictedCone,
  kSymmetric,                 // ADM 与 APDM 统一归入，均不可预测
  kNat66,                     // IPv6 存在前缀转换（仍可能作为可直连候选）
  kUdpBlocked,                // 该族 UDP 完全不通
};
```

标签推导（`derive.hpp` 等价纯函数，必须单测覆盖全部组合）：

| mapping | filtering | label |
|---|---|---|
| `kOpen` | 任意 | `kOpenInternet`（过滤信息仍保留在 `filtering` 字段） |
| `kEndpointIndependent` | `kOpen` / `kEndpointIndependent` | `kFullCone` |
| `kEndpointIndependent` | `kAddressDependent` | `kRestrictedCone` |
| `kEndpointIndependent` | `kAddressPortDependent` | `kPortRestrictedCone` |
| `kAddressDependent` / `kAddressPortDependent` | 任意 | `kSymmetric` |
| `kUnknown`（探测失败） | 任意 | `kUnknown` 或 `kUdpBlocked`（按失败归因） |

- **`open_internet` 覆盖两种真实形态**：IPv4 无 NAT；IPv6 有 `2000::/3` 且 STUN 反射地址与本地地址一致。
- **IPv6 前缀转换**：有公网前缀但 `mapped != local` → `nat66`（NPTv6 只改前缀仍可预测），仍保留为可直连候选但降权；不能简单当作 `symmetric`。
- **IPv6 状态防火墙**：运营商多为 stateful 防火墙，主动发出的包建立会话后对端回包被允许，所以「先出后入」即可双向通信，等价于零成本打洞；真正不可用的只有 `link_local_only`、`ula_only`、有前缀但无上游路由三种（以及协议栈 disabled）。
- 与现有 `stun::Mapping`/`stun::Filtering` 的关系：保留旧枚举/旧 `Client::Discover` 行为不破坏；新层把旧结果映射为 `mapping_behavior`/`filtering_behavior`，并补充 `open` 与 `unknown`/失败归因信息。可在 `stun::Mapping` 尾部追加 `kOpen` 不改变既有枚举值，转换函数集中在一处。

### 3.3 结果结构

```cpp
struct nat_profile {
  int family = 0;                    // AF_INET / AF_INET6
  mapping_behavior mapping = mapping_behavior::kUnknown;
  filtering_behavior filtering = filtering_behavior::kUnknown;
  nat_label label = nat_label::kUnknown;
  Endpoint local;                    // 主 socket 本地地址（端口固定）
  Endpoint mapped;                   // STUN 反射地址
  bool mapped_equals_local = false;
  std::uint32_t rtt_ms = 0;
  std::uint64_t probed_at_ns = 0;    // clock::uptime_ns
  ProbeMode mode = ProbeMode::kUnknown;  // kRfc5780SingleNode / kMultiNode
  bool valid = false;
};

struct capability_snapshot {
  bool v4_has_global = false;
  ipv6_addr_class v6_class = ipv6_addr_class::kNone;
  bool v6_only_network = false;
  bool nat64_env = false;
  bool expensive_link = false;
  bool constrained_link = false;
  std::optional<nat_profile> v4;
  std::optional<nat_profile> v6;
  std::uint64_t generated_at_ns = 0;
};
```

（实现时字段命名可按 uvpp 新表面惯例采用 snake_case，并同时提供读写访问器；不得改变现有 `stun::Behavior`/`Endpoint` 已有字段语义。）

---

## 4. 本机可用性探测（四级）

| 级别 | 判定 | 手段 |
|---|---|---|
| L1 栈支持 | `socket(AF_INET6, SOCK_DGRAM, 0)` 成功；Linux 再查 `/proc/sys/net/ipv6/conf/all/disable_ipv6` | 失败即该族不可用；不产生网络流量 |
| L2 地址就绪 | 存在非 loopback、非 link-local 地址 | 按平台接口枚举并做 §3.1 分类 |
| L3 路由就绪 | `connect()` UDP 后检查 `SO_ERROR` 非 `ENETUNREACH`/`EHOSTUNREACH` | 有地址不代表能走；探测 socket 不发送数据 |
| L4 端到端 | STUN Binding 收到响应 | 只有这级算「通」；结果进入 `nat_profile` |

### 4.1 平台接口

| 平台 | 接口 | 注意 |
|---|---|---|
| Linux | `getifaddrs`、`/proc/net/if_inet6`、`/proc/sys/net/ipv6/conf/all/disable_ipv6` | 容器里可能 `disable_ipv6=1`；只给 `fe80::` 判 `link_local_only` |
| Windows | `GetAdaptersAddresses(GAA_FLAG_INCLUDE_PREFIX)` | `IPV6_V6ONLY` 默认 1，与 Linux 相反；双栈单 socket 需显式关闭；`WSAStartup` 由 libuv 已处理 |
| macOS / iOS | `getifaddrs`；优先 `NWPathMonitor` 的 `supportsIPv4`/`supportsIPv6`/`status`/`isExpensive`/`isConstrained` | iOS 不自己拼网卡枚举，系统结论更准；ObjC 部分隔离在 `.mm`/平台适配文件，公共头不暴露 |
| Android | `ConnectivityManager` + `LinkProperties.getAddresses()` 或 `NetworkInterface.getNetworkInterfaces()`；`NetworkCallback` 触发重测 | 需 `INTERNET` 权限；优先 JNI 调用系统网络能力，无 JNI 环境降级到 `getifaddrs` 并标注能力限制 |

平台不可用/权限拒绝时返回 `UV_ENOTSUP`/`UV_EACCES` 等错误码，不猜测可用性；`capability_snapshot` 仍可只含本地已知部分，但 `valid=false` 的族不得伪造开放标签。

---

## 5. IPv6 专项判定（三步）

1. **有公网前缀**：地址属于 `2000::/3`，且不属于 6to4（`2002::/16`）/ Teredo（`2001::/32`）/ NAT64（`64:ff9b::/96`）；只有 `fe80::`（`link_local_only`）或 `fc00::/7`（`ula_only`）直接判无可用 IPv6；`nat64_env` 时必须遵循 IPv6-only + NAT64 语义（应用一律走域名，不硬编码 IPv4 字面量）。
2. **能出网**：主 UDP socket 对 IPv6 STUN 服务端发 Binding，收到响应。
3. **有没有 NAT66**：比较 `XOR-MAPPED-ADDRESS` 与本地地址：
   - 相等 → `mapping = kOpen`（或前端为 NPTv6 但主机位端口保留，判 `kEndpointIndependent`），标签按表推导为 `open_internet`；
   - 不等 → 存在前缀转换，标签记 `nat66`，仍可作为可直连候选（NPTv6 只改前缀，仍可预测），但调度降权；需记录 `mapped_equals_local=false` 供上报。

---

## 6. NAT 两轴判定算法

### 6.1 前提约束（关键）

- 必须用最终发送 P2P 数据的那个 socket 做探测，绑定固定本地端口，因为映射与 `(源 IP, 源端口)` 绑定。
- 每个地址族一个 socket、绑定同一个端口号；族内所有流量共用该 socket；探测不得另建临时 socket 代替主 socket（否则测到的不是后续建联的映射）。
- 探测全程用 `clock::uptime_ns()` 计时；禁止 `continuous`/墙钟。
- 探测包只发往自建 STUN 服务端（不做公共 STUN 判定/上报）；IPv4、IPv6 两族探测可并行但各自遵守总预算。
- 客户端不修改公网标准 STUN 服务；只与自身协议栈兼容的标准报文交互。

### 6.2 模式 A：RFC 5780 单节点双 IP（首选）

服务端提供 primary / alternate 两个 IP，各自监听 primary 端口（默认 3478）与 alternate 端口（默认 3479），即四个 `(IP × port)` 组合。客户端固定本地端口，依次发四个探针：

| 探针 | `CHANGE-REQUEST` | 作用 |
|---|---|---|
| P0 | 不带 | 取 `mapped1`、RTT、`RESPONSE-ORIGIN`、`OTHER-ADDRESS` |
| P1 | `change-IP`（0x04） | 取 `mapped2`，判断映射是否随目标 IP 变 |
| P2 | `change-port`（0x02） | 取 `mapped3`，判断映射是否随目标端口变；响应是否到达用于过滤分级 |
| P3 | `change-IP + change-port`（0x06） | 响应是否到达，判断过滤是否为完全开放 |

**映射推导**

| 观察 | 结论 |
|---|---|
| `mapped1 == local` | `kOpen`（无 NAT） |
| `mapped2 == mapped1` 且 `mapped3 == mapped1` | `kEndpointIndependent` |
| `mapped3 == mapped1` 且 `mapped2 != mapped1` | `kAddressDependent` |
| `mapped3 != mapped1` | `kAddressPortDependent`（对称 NAT） |

**过滤推导**

| 观察 | 结论 |
|---|---|
| P3 收到响应 | `kEndpointIndependent`（完全开放） |
| P3 未收到、P2 收到 | `kAddressDependent` |
| P2、P3 均未收到 | `kAddressPortDependent` |

**早停规则**：P0 后若 `mapped1 == local`，只需再做 P3 判过滤，跳过 P1、P2；若 P0 超时则该族直接进入失败归因（`udp_blocked`/`STUN_UNREACHABLE`），不盲目发剩余探针。P1/P2/P3 在 P0 成功后**可并发**（各自独立事务 ID），但过滤判定和映射判定要分别记录是否真的收到来自对应坐标的响应（不能只看收到任意回包）。

### 6.3 模式 B：多节点（服务端不支持 `OTHER-ADDRESS` 时）

向两台位于不同 IP 的自建节点各发一次基础请求，比较映射判 IP 维度；再向同一节点的第二端口发一次，判端口维度。能测出映射行为，但过滤行为无法判定（响应都来自通信过的地址），此时 `filtering = kUnknown`，标签按映射推导并在 `probe_mode = kMultiNode` 中记录。多节点配置由应用通过 `DiscoveryOptions::servers` 提供，不在库内硬编码公网地址。

### 6.4 可选：端口可预测性探测（增强项）

对对称 NAT，用 `RESPONSE-PORT` 属性让服务端回包到源 IP 的另一个端口，观察 NAT 是否放行、以及下一个端口号的分配规律。这对「对称 NAT 也能打洞」有价值；默认关闭，实现时标记为可选能力，失败不影响主判定。探测目标端口必须受配置白名单/范围约束，避免被当作端口扫描工具。

---

## 7. STUN 协议子集与现有 `stun::` 的补齐项

### 7.1 报文头（20 字节）与消息类型

- 偏移 0..2：两个 0 位 + 14 位消息类型；偏移 2..4：属性区长度（不含头，4 字节对齐）；4..8：Magic Cookie `0x2112A442`；8..20：96 位事务 ID。
- 消息类型：`0x0001 Binding Request`、`0x0101 Binding Success`、`0x0111 Binding Error`、`0x0011 Binding Indication`（Indication 静默丢弃）。

### 7.2 属性清单与缺口

现有 `stun.h` 已覆盖 `MAPPED-ADDRESS`、`CHANGE-REQUEST`、`ERROR-CODE`、`UNKNOWN-ATTRIBUTES`、`XOR-MAPPED-ADDRESS`、`RESPONSE-PORT`、`SOFTWARE`、`FINGERPRINT`、`RESPONSE-ORIGIN`、`OTHER-ADDRESS`、`MESSAGE-INTEGRITY`(SHA1/SHA256) 等；本计划补齐：

| 属性 | 类型值 | 用途 |
|---|---|---|
| `PADDING` | 0x0026 | 忽略但需正确计算长度/补齐 |
| `CACHE-TIMEOUT` | 0x8027 | 建议客户端缓存时长，建议 600s |
| `SOURCE-ADDRESS` / `CHANGED-ADDRESS` | 0x0004 / 0x0005 | RFC 3489 兼容读取，可选发送 |

### 7.3 编解码要求

- 属性长度非 4 字节倍数时补 padding，长度字段只记真实长度；解析时容忍并忽略 `PADDING`，不得把 padding 当属性或造成越界。
- `XOR-MAPPED-ADDRESS`：端口异或 `cookie >> 16`；IPv4 地址异或 cookie；IPv6 地址异或 `cookie || transaction_id`。
- 收到 comprehension-required 未知属性（类型 `< 0x8000` 且未实现）时回 `420` + `UNKNOWN-ATTRIBUTES`；comprehension-optional（`>= 0x8000`）未知属性忽略并透传/丢弃均可，不报错。
- 所有整数字段使用 `util::codec` 的大端接口（`u16_be`/`u32_be` 等），不手写移位；`FINGERPRINT` 使用 CRC32 后异或 `0x5354554E` 并放在最后；`MESSAGE-INTEGRITY` 按现有实现保持 SHA1/SHA256 兼容。
- 事务 ID 使用 CSPRNG（`uv_random` / `uvpp::Random`），不可复用全局递增计数；响应按事务 ID + 期望源地址匹配。

---

## 8. 自建 STUN 探测服务端（`stun::DiscoveryServer` / 扩展 `Responder`）

### 8.1 套接字矩阵（关键实现点）

要能从任意组合的 `(源 IP × 源端口)` 发包，必须在每个组合上分别 bind，不能依赖路由自动选源：

| socket | 绑定 | 用途 |
|---|---|---|
| S1 | primary IP : primary port (3478) | 正常响应、change-port 响应 |
| S2 | primary IP : alternate port (3479) | change-port 响应的另一端口 |
| S3 | alternate IP : primary port (3478) | change-IP 响应 |
| S4 | alternate IP : alternate port (3479) | change-IP + change-port 响应 |

每个地址族独立一套，共最多 8 个 socket（双栈可选其一族）；发送必须显式从对应 socket 发出，禁止 `connect()`；现有 `ResponderSpec` 只有 3 个坐标，需扩展为四 socket 配置或内部由 `primary`/`alternate_ip`/`alternate_port` 推导第四坐标，并保留旧三字段构造的兼容语义（旧调用方无需修改）。

### 8.2 请求处理规则

1. 只处理 Binding Request；其他类型丢弃（Indication 静默丢弃）。
2. 解析 `CHANGE-REQUEST`：需要换 IP 但未配置 alternate IP 时，按正常响应处理，不返回错误；请求了不支持/未配置的坐标时选择可用的最近坐标。
3. 响应源选择：按 `(change-ip, change-port)` 选 S1～S4 之一，`RESPONSE-ORIGIN` 必须与实际发送源完全一致（用实际 socket 的本地/发送地址，不用配置猜测）。
4. 有 `RESPONSE-PORT` 时，目标端口改为该值，目标 IP 仍为请求源 IP；若响应端口为 0 或非法则忽略该属性按原端口回复。
5. 必须包含 `XOR-MAPPED-ADDRESS`、`RESPONSE-ORIGIN`、`SOFTWARE`、`FINGERPRINT`；`OTHER-ADDRESS` 在配置了 alternate IP 时始终下发（除非与 `RESPONSE-ORIGIN` 相同）。
6. 可选包含 `MAPPED-ADDRESS`（兼容旧客户端）；`CACHE-TIMEOUT` 建议 600 秒，与客户端默认缓存对齐。
7. 丢弃源端口为 0、长度非法、magic cookie 错误、截断属性、非 4 字节补齐错误的报文，计入 `malformed`。
8. 不响应 Response 类型报文，防止反射环路。

### 8.3 配置

```yaml
stun:
  families: [v4, v6]
  primary:
    v4: { bind: 0.0.0.0,      advertise: 203.0.113.10, port: 3478 }
    v6: { bind: "::",         advertise: "2001:db8::10", port: 3478 }
  alternate:
    v4: { advertise: 203.0.113.11, port: 3478 }
    v6: { advertise: "2001:db8::11", port: 3478 }
  alternate_port: 3479
  software: "uvpp-stun/1.0"
  cache_timeout_sec: 600
  auth: { mode: none, secret: "" }      # none | hmac_short_term
  ratelimit: { per_ip_pps: 50, burst: 100, global_pps: 20000 }
```

库侧提供等价 C++ `DiscoveryServerOptions`（`std::vector<int> families`、每族 `bind`/`advertise`/`port` 端点、软件名、缓存时长、鉴权模式、限流参数）；`examples/p2p/stun_server.cc` 负责命令行/配置解析并打印实际绑定地址供测试/运维读取。

### 8.4 安全与限流

- 每源 IP 令牌桶限速（`per_ip_pps`/`burst`），超限静默丢弃不回错误（避免放大）；全局限流 `global_pps` 防止单机打满。
- 响应体积控制在请求体积的 2 倍以内；开启 `hmac_short_term` 时可放宽，但必须校验凭据失败静默丢弃。
- 同一事务 ID + 源地址在 5 秒内重复请求只回一次，防重放放大（使用有界 LRU/哈希表，容量上限与过期清理明确）。
- 服务端必须部署在真实公网 IP，且 IPv6 侧不能做 NAT66/NPTv6 转换，否则判定失真；部署文档明确这一前置条件。
- 面向运维的输出：请求数（按 family、`change` 位组合）、限流丢弃数、420 响应数、响应字节数与请求字节数比值、每源 IP 峰值 PPS；通过 `stats()` 快照暴露，不强制接指标框架。

---

## 9. 客户端探测状态机

```
idle
 → local_capability        （纯本地，0 网络开销）
 → skip_if_no_addr         （无 global 地址则直接产出结论）
 → probe_p0                （基础探针，单族串行/双族并行）
 → probe_p3                （过滤：换 IP + 换端口）
 → probe_p1 / probe_p2     （映射两轴，可并行；P0 后 mapped==local 时跳过）
 → derive                  （两轴 → 标签）
 → done / failed
```

### 9.1 预算、重试与触发

| 项 | 默认值 |
|---|---|
| 单探针超时 | 400 ms |
| 总预算（每族/每轮） | 1500 ms |
| 重试 | 每个探针最多 1 次 |
| 并发 | P0 单独串行，其后 P1/P2/P3 可并发；IPv4/IPv6 两族可并行但共享调用方总预算 |
| 触发 | 启动后低优先级执行；网络变更（`NetworkCallback`/路径变化）；连续 P2P 失败 ≥3 次/60s |
| 缓存 TTL | 600 s（与 `CACHE-TIMEOUT` 对齐）；网络变更立即失效 |
| 优先级 | 不阻塞业务主流程，预算耗尽立即返回当前已有结论/`unknown` |

失败时不阻塞业务：返回 `unknown` 并在上报中标注；建联照常走 Happy Eyeballs/多候选策略。状态机所有定时器默认 `clock_type::uptime`，需 `PLAN-CLOCK` 的冻结补偿语义（后台冻结期间不执行探针，唤醒后按需补测）。

### 9.2 降级路径

| 情况 | 处理 |
|---|---|
| 服务端无 `OTHER-ADDRESS` | 切模式 B（多节点）；没有多节点配置则 `mapping`/`filtering` 标 `unknown` 并记录 `mode` |
| 只有单节点且不能换 IP | 只判端口维度，映射精度降为部分可用，标 `unknown` 并附 `probe_mode` |
| 全部探针超时 | `udp_blocked`（该族），记录失败归因 |
| 结果两轴矛盾（mapped 稳定但端口跳变，或 P2/P3 响应与推导冲突） | 标 `unknown`，不猜；记录 `PROBE_INCONSISTENT` |

### 9.3 失败归因码

`NO_ADDR_V4`、`NO_ADDR_V6`、`V6_LINK_LOCAL_ONLY`、`V6_NAT66`、`STUN_UNREACHABLE`、`PROBE_TIMEOUT`、`SYMMETRIC_V4`、`BOTH_SYMMETRIC`、`PROBE_INCONSISTENT`（按结果可同时记录多族归因）。归因码写入打洞失败日志/调度上报，用于区分「网络不允许」和「打洞算法或时序问题」。

---

## 10. 与 P2P 建联、调度上报的对接

### 10.1 建联策略矩阵

| IPv4 | IPv6 | 策略 |
|---|---|---|
| `open_internet` | 任意 | 直接 IPv4 直连（公网 IP 场景按既有策略优先 TCP/直连） |
| `symmetric` | `open_internet` | 优先 IPv6，无需打洞 |
| `port_restricted_cone` | `open_internet` | 优先 IPv6，回落 IPv4 打洞 |
| `symmetric` | `link_local_only` / `ula_only` | 双方受限，走中继（按既有 P2P relay 路径） |
| 任意 | `tunnel_6to4` / `tunnel_teredo` | 视为不可用，禁用 IPv6 候选 |
| 任意 | `nat66` | 可用但降权，按可预测映射处理 |
| 任意 | `udp_blocked` / 无可用地址 | 该族不生成候选，不消耗打洞预算 |

建联仍须遵守既有 `docs/PLAN-P2P-UNIFIED-NEGOTIATION.md`：候选生成本身不决定最终协议，实际以多候选并行探测 + 认证协商为准；NAT 标签只影响候选排序、预算分配与是否优先尝试 IPv6/直连。

### 10.2 上报字段（给调度层）

`family`、`label`、`mapping`、`filtering`、`mapped_equals_local`、`rtt_ms`、`v6_addr_class`、`dual_stack`、`nat64_env`、`probe_mode`、`generated_at_ns`；建议评分 `score = family_bonus + label_bonus - rtt_penalty`，其中 `open_internet` 加分最高、`symmetric` 扣分、隧道类直接过滤，具体系数由调度层配置而非硬编码在探测模块。上报包含原始两轴字段，调度层可直接做精细排序而不只依赖派生标签。

### 10.3 与拨测/诊断对接

拨测模块复用 `capability_snapshot` 与 `nat_profile` 输出诊断结果（不重复探测）；P2P 打洞失败日志带失败归因码与 `nat_profile` 摘要，便于定位是 NAT 限制还是时序问题。

---

## 11. 平台与移动端约束

| 平台 | 约束 |
|---|---|
| iOS | 必须支持 IPv6-only + NAT64 环境，禁止硬编码 IPv4 字面量，一律走域名；后台冻结期间探针不执行，唤醒后按需补测；`isExpensive` 为真时降低探测频率并压缩预算 |
| Android | `NetworkCallback` 触发重测；蜂窝网络多为对称 NAT + CGNAT，此场景 IPv6 通常优于 IPv4；无 JNI 时按降级路径标注能力 |
| Windows | `IPV6_V6ONLY` 默认 1；若用双栈单 socket 需显式关闭，否则收不到 IPv4-mapped 报文；网卡枚举用 `GetAdaptersAddresses` |
| macOS | `NWPathMonitor` 可用时优先系统结论；`getifaddrs` 作为兜底；区分 `isExpensive`/`isConstrained` |
| Linux | 容器可能关闭 IPv6；只给 `fe80::` 判 `link_local_only`；支持 netns 集成测试 |
| 通用 | 探测耗电与流量要节制，不做周期轮询；一次网络变更只测一次；所有探测 socket 归属主 P2P socket，不另开长期监听 |

---

## 12. 测试与验收

### 12.1 单元测试

- **STUN 编解码**：padding、长度非 4 倍、`FINGERPRINT` 校验、未知 comprehension-required 回 420 与 optional 放行、IPv4/IPv6 两种 XOR 计算、`CHANGE-REQUEST` 位组合、`RESPONSE-PORT`、`CACHE-TIMEOUT`、`SOURCE/CHANGED-ADDRESS` 兼容读取。
- **地址分类**：全部前缀边界、嵌套前缀优先级（NAT64/6to4/Teredo 优先于 global）、`::ffff:` 映射地址忽略、仅 `fe80::` 判 `link_local_only`、仅 `fc00::/7` 判 `ula_only`。
- **标签推导**：两轴全部组合逐一断言；`mapping=open` 任意 filtering 均为 `open_internet`；ADM/APDM 均为 `symmetric`；`nat66` 与 `udp_blocked`/`unknown` 分支。
- **探测状态机**：注入可控时钟与模拟服务端/丢包模型，验证 P0 串行、P0 后早停（mapped==local 仅 P3）、P1/P2/P3 并发与预算（1500ms 上限）、每个探针最多 1 次重试、取消与超时返回 `UV_ECANCELED`/`UV_ETIMEDOUT`；模式 B 降级与矛盾结果标 `unknown`。

### 12.2 集成测试（Linux netns，可在 CI 跑）

- 无 NAT：直接走 netns 内的服务端，断言 `open_internet`。
- EIM NAT：`iptables -t nat -A POSTROUTING -o ethX -j MASQUERADE`，断言 `port_restricted_cone` 或 `restricted_cone`（结合过滤规则）。
- 对称 NAT：加 `--random` 参数模拟端口随机化，断言 `symmetric`。
- 过滤分级：`-m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT` + 默认 `DROP`，断言 `address_port_dependent`。
- 双 IP：在 loopback 上追加 `127.0.0.2`、`127.0.0.3` 作为 primary/alternate，验证四个探针的源地址选择正确、`RESPONSE-ORIGIN` 与实际 socket 一致、S1~S4 均被触发。
- 服务端限流/防放大：同事务 ID 5 秒内重复只回一次；每源 IP 超限静默丢弃；响应体积不超过请求 2 倍；非 Binding/Response 报文丢弃。
- 双族共享端口：IPv4/IPv6 主 socket 绑定同一端口号的回读断言；无 IPv6 环境跳过 IPv6 部分并标注。

### 12.3 真机验证

家宽（多为端口受限锥形）、蜂窝（多为对称）、企业网（多做过滤/阻断）、IPv6-only 热点各测一轮，记录实测标签与打洞成功率的相关性；iOS IPv6-only + NAT64 与 Android `NetworkCallback` 切换为必测项，结果写入 `CHANGELOG.md`/验证记录。

---

## 13. 实现顺序（给实现 Agent）

1. `p2p/stun` 编解码补齐与单测（不依赖网络）：缺口属性、4 字节补齐、420 响应、IPv4/IPv6 XOR、`PADDING` 容忍。
2. `p2p/ip_capability` 平台层：五平台网卡/地址枚举与 L1~L3 判定、地址分类、`capability_snapshot` 组装；无网络单测。
3. 扩展 `stun::Responder`（或新增 `stun::DiscoveryServer`）：四 socket 矩阵、`CHANGE-REQUEST`、`RESPONSE-PORT`、`OTHER-ADDRESS` 始终下发、事务去重、令牌桶限流、统计；`examples/p2p/stun_server.cc` 独立可执行。
4. `p2p/nat_discovery`：两轴枚举/标签推导纯函数 + 全组合单测；模式 A 四探针状态机（P0/P1/P2/P3、早停、并发、超时预算、重试）。
5. 模式 B 多节点降级与 `RESPONSE-PORT` 端口可预测性增强（可选）。
6. 缓存 TTL、触发条件（启动低优先级/网络变更/连续失败）、失效与失败归因码。
7. 对接 P2P 候选生成与调度上报字段、拨测模块；按 §10.1 策略矩阵接入现有 `p2p::Socket`/`ice::`/协商流程，保持统一 P2P 协商协议不变。
8. `netns` 集成测试、跨平台构型编译（Windows x86_64、Linux x86_64/aarch64、Android aarch64、macOS arm64、iOS arm64）与真机验证。
9. 更新 `CHANGELOG.md`、`README.md`、`docs/DESIGN.md`、`docs/LAYOUT-MAP.md`、`docs/PLAN-IP-NAT-DISCOVERY.md`（落地记录），全量测试与 `check_layers.py` 通过。

---

## 14. 交付前自检清单

- [ ] 探测使用的是 P2P 主 socket，本地端口与后续建联一致；IPv4/IPv6 各一 socket 且端口一致。
- [ ] IPv6 只有 `fe80::` 或 `fc00::/7` 时不会误判为可用；NAT64 环境走域名且不硬编码 IPv4。
- [ ] `mapped == local` 时标签为 `open_internet`，不是全锥形。
- [ ] 服务端 `RESPONSE-ORIGIN` 与实际发送源严格一致，四个 socket 都能被触发；`OTHER-ADDRESS` 始终正确下发。
- [ ] 探测超时不超过总预算，失败不阻塞业务连接；缓存 TTL 与网络变更失效生效。
- [ ] 标签推导与两轴字段同时上报，调度层可直接用两轴精细排序；失败归因码入日志/上报。
- [ ] 所有判定基于 `clock::uptime_ns()`（或降级使用 `MonotonicNanos()` 并标注），不混用墙钟/`continuous`。
- [ ] 现有 `stun::Client`/`Responder`/`ice::` 用例全部回归通过；旧 API 与既有线格式不破坏。

---

## 15. 交付与版本

- **v5.5.0**：上述 1–7 步核心能力（编解码补齐、能力探测、服务端四 socket 矩阵、客户端两轴状态机、缓存/归因、P2P/调度对接）与测试、文档。
  （v5.4.0 已先落地其中 1–4 的核心部分，见 §16；剩余项与 PLAN-CLOCK 依赖继续按原顺序推进。）
- **v5.5.1（可选增强）**：模式 B 多节点自动发现、`RESPONSE-PORT` 端口预测、更多平台原生网络状态监听与真机指标记录。
- 依赖：`PLAN-CLOCK` v5.4.0 的 `clock_type::uptime` 与 `clock::uptime_ns()`；在时钟模块落地前实现者不得引入墙钟替代，统一用现有 `MonotonicNanos()` 暂代并在代码/计划中标记替换点。


---

## 16. 落地记录（v5.4.0）

已实现（并有 `tests/unit/p2p/test_nat_discovery.cc` 覆盖）：

- **`p2p/ip_capability.h/.cc`**：`ipv6_address_class`、`nat_label`、`failure_attribution`、`probe_mode`、
  `ClassifyIpv6Address`、`DeriveNatLabel`、`ProbeLocalIpCapability`、`IsLocalInterfaceAddress`、`nat_probe_result`、
  `nat_profile`。接口枚举复用 `uvpp::InterfaceList`（libuv 跨平台网卡列表）；socket 能力与 UDP 路由可达性
  用本地 socket/`connect()` 做无发包探测。未接入 NWPathMonitor/Android NetworkCallback 的 `metered`/
  `constrained` 结论，字段保持 `metered_known=false`。
- **`p2p/stun.h/.cc`**：属性常量补齐与 `CACHE-TIMEOUT` 读写；`Responder` 4 槽位矩阵
  （`primary`、`alternate_ip`、`alternate_port`、可选 `primary_alternate_port` 自动补 A:P2，失败时优雅保持三槽位）、
  `CHANGE-REQUEST` 按槽位位图选择出口、`OTHER-ADDRESS` 按接收槽位取对角、同源同事务 5 秒去重回放、
  每源 IP/全局令牌桶前置风控、`CACHE-TIMEOUT` 默认 600 秒。
- **`p2p/p2p.h/.cc`**：`Socket::DiscoverNatProfile` 使用**当前主 UDP socket**（`impl_->StunExchange`）完成：
  P0 主探针与 UDP blocked 判定、`mapped==local` 早停、RFC 5780 映射 X1/X2/X3 与过滤 P3（change-IP+port）
  及失败后的 change-port 回落（P2）、`RESPONSE-ORIGIN` 校验、单探针超时/重试/总预算、取消传播、
  模式 B `alternative_nodes`（只测映射，filtering 保持 unknown）。`NatProbeOptions` 位于
  `p2p/nat_discovery.h`，已收录进 `p2p.h` 伞头。
- **构建**：`cmake/modules/p2p.cmake` 加入 `src/p2p/ip_capability.cc`；`CMakeLists.txt` 注册新测试；
  全量 900 tests / 0 failed；`check_layers.py` 通过。

未完成（后续继续）：

1. ~~`clock::uptime_ns()` 替换~~：**v5.21.0 已完成**，`DiscoverNatProfile` 计时与 `probed_at_ns` 及
   `ip_capability` 均走 `clock::uptime_ns()`，读取失败返回负错误码。
2. ~~探测结果缓存 TTL 600s、网络变更失效、连续失败触发与上报结构接入 P2P 候选生成/调度层~~：**v5.21.0 已完成**
   （`NatProfileCache`、`Socket::DiscoverNatProfileCached`、`BuildNatReport`、`EvaluateNatLinkStrategy`、
   `ApplyNatPolicyToCandidates`，见 §17）。
3. 模式 A 中 P1/P2/P3 并发（当前顺序执行，已受总预算约束）、420 comprehension-required 响应与
   `RESPONSE-PORT` 端口预测（可选增强）、`PADDING` 请求侧生成（当前容忍读取）。
4. 独立可执行 `examples/p2p/stun_server.cc`（当前库内 `stun::Responder` 已具备四套接字与限流能力）。
5. Linux netns 集成测试、五平台交叉编译验证（Windows x86_64 / Linux x86_64+aarch64 / Android aarch64 /
   macOS arm64 / iOS arm64）与真机网络切换/NAT 标签实测验。
6. 已完成 `docs/LAYOUT-MAP.md` 源清单与 `docs/DESIGN.md` §17.96 落地记录。

---

## 17. 落地记录（v5.21.0：缓存/触发/上报/候选策略）

- **探测时钟与字段**（`src/p2p/p2p.cc`、`include/uvpp/p2p/ip_capability.h`）：`DiscoverNatProfile` 的预算计时、
  `elapsed_ms()` 与结束时间戳全部使用 `clock::uptime_ns()`；起始读取失败返回对应负错误码；`nat_profile`
  增加 `family`/`rtt_ms`/`probed_at_ns`（默认 0，不破坏既有聚合初始化）。
- **缓存与触发**（`include/uvpp/p2p/nat_discovery.h`、新增 `src/p2p/nat_discovery.cc`）：
  - `NatProfileCache`：线程安全，双族槽位；`kNatProfileCacheTtlNs = 600s`、`kNatReprobeFailureWindowNs = 60s`、
    `kNatReprobeFailureThreshold = 3`；`Store/Lookup/NeedsReprobe/ReprobeReason/InvalidateOnNetworkChange/
    RecordConnectResult/consecutive_failures/network_generation/last_invalidation_ns`。
  - `ReprobeReason` 优先级：连续失败触发 > 网络变更失效 > 无缓存 > TTL 过期；完成一次探测（`Store`）
    会清空失败计数与窗口，避免触发循环；`Lookup` 只返回未失效且 `now - stored < ttl` 的结果。
  - `Socket::DiscoverNatProfileCached`：服务器地址族由 `server.primary.family()` 决定；先 `Lookup`，命中直接
    返回；未命中调用 `DiscoverNatProfile` 并写回；取消/错误不写缓存。
- **上报**（`BuildNatReport`）：输出 `family/dual_stack/label/mapping/filtering/behavior/failure/mode/
  mapped_equals_local/udp_blocked/invalid/rtt_ms/v6_class/nat64_env/v6_only_network/metered/metered_known/
  generated_at_ns`。
- **策略与候选**（`EvaluateNatLinkStrategy` / `ApplyNatPolicyToCandidates`）：优先级 `open_internet=400 >
  full_cone=320 > restricted=300 > port_restricted=280 > nat66=200 > 未探测=120 > symmetric=80 > unknown=60`；
  IPv6 仅当本机 `strongest_v6 == kGlobalUnicast` 且 socket/route 可用；偏好 IPv6 时 IPv6 优先级 +500；
  `relay_fallback` 在 IPv4 对称/不可用且 IPv6 对称/不可用时为真；`ApplyNatPolicyToCandidates` 过滤不可用
  地址族候选并用 `family_priority * 1000 + min(existing, 999)` 折叠优先级（保留族内相对顺序）。
- **验证**：`tests/unit/p2p/test_nat_discovery.cc` 10 项 0 失败（新增 3 项）；ON 全量 1351、OFF 全量 1130
  均 0 失败；`check_layers.py`、`check_include_guards.py` 通过。
- **未纳入本批**：P1/P2/P3 并发、420/`PADDING` 请求侧、`RESPONSE-PORT`、独立 `stun_server` 示例、netns 与
  五平台真机；端口映射设备发现/UPnP IGD/PCP 扩展另立 [`PLAN-PORT-MAPPING.md`](PLAN-PORT-MAPPING.md)。
