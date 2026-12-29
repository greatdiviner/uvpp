# PLAN-PROTOBUF：PCDN 全后端统一协议层（一套 Protobuf）

> 状态：**计划（2026-12-29 定稿，待评审后开 P1）**。输入决策：PCDN 后端所有服务统一使用 Protobuf
> 定义协议、编解码与序列化；**共用一套 schema 与一套编解码层**，不按服务各写一套；分层方式照信令服务的
> 「外层通用头 + 中层模块/租户头 + 内层业务 payload」三级嵌套。
> 关联：`PLAN-PCDN-SERVICES.md`（S1–S8 服务批次）、`PLAN-SIGNALING.md`（§14 L1–L9，信令对外层）、
> `PLAN-CODEC.md`（`util::codec` 底座）、`docs/PROTOBUF.md`（UVNP v2 proto3 子集契约）。

---

## 0. 结论先行

1. **一套 schema，一个编解码层**。所有服务共用 `proto/uvpp/v1/` 一棵树（一个 `module` 枚举区分服务），
   共用 `uvpp::proto::` 编解码层与 `MessageRegistry`；服务只提供自己的消息集，**不各自造信封、不各自写
    varint/TLV 读写**。
2. **三级嵌套照信令**：`Envelope{EnvelopeHeader, payload}` → `ModulePacket{ModuleHeader, payload}` →
   业务 `XxxRequest/XxxResponse`。外层只做路由/可靠性，中层做模块与租户隔离，内层才是业务；
   **核心不解析内层**，所以新增业务消息不改核心。
3. **不引 libprotobuf / protoc**。编解码复用 `util::codec`（v5.2.0 已落地）的 primitive/varint/reader/writer
   与 `p2p/p2p_wire.h` 已验证的 proto3 wire 子集；`.proto` 是**规范源**，实现是手写结构，
   两者由 golden 字节串 + 字段号锁定脚本双向校验。
4. **统一的是「消息」，不是「传输」**。TCP 长度前缀、WS 二进制帧、QUIC stream 消息、UDP 数据报、
   Redis RESP、PG wire、STUN/TURN/ICE 的 RFC 线格式、TLS/HTTP 帧**都不改**——它们不是服务自定义协议，
   换成 protobuf 会破坏互通与性能（见 §9 例外清单）。

---

## 1. 目标与非目标

**目标**

- 同一份 `.proto` 同时服务：服务间 RPC（`rpc.h` / P1 gRPC）、服务↔客户端（信令、PCDN 数据面控制消息）、
  Redis/PG 的值编码（跨进程可读）、抓包与跨语言实现（Go/Python/JS 直接用同一份 proto 生成）。
- 消息**只增不删**：字段号与枚举值冻结，未知字段透传，旧端可忽略新字段。
- 一套上限与错误码：`UV_EMSGSIZE` / `UV_EPROTO` / `UV_ENOTSUP` 三档，各服务不再自定错误语义。
- 一套测试基建：golden 字节串、字段号锁定、往返与坏输入模糊用例。

**非目标**

- 不做 IDL 代码生成流水线（不引入 protoc）；手写结构 + `.proto` 校验，换取 OFF 构建零依赖。
- 不做 protobuf 反射、不做 `Any` / `google.protobuf.Timestamp` 等外部依赖类型（时间统一 uint64 毫秒）。
- 不改传输层与标准协议线格式（§9）。
- 不为每个服务单独建 `.proto` 包：包只有一个 `uvpp.v1`，服务差异由 `module` + `msg_type` 表达。

---

## 2. 三级嵌套模型（照信令）

```text
┌────────────────────────────────────────────────────────────────┐
│ 传输分帧（不在统一范围内）：TCP 4B 大端长度前缀 / WS 一帧一包 /  │
│ QUIC 一 stream 消息 / UDP 单数据报                              │
├────────────────────────────────────────────────────────────────┤
│ ① Envelope：EnvelopeHeader + bytes payload                     │
│    通用：wire_version、module、msg_type、request_id、trace_id、  │
│          flags（ack/response/…）、status、seq、timestamp_ms     │
├────────────────────────────────────────────────────────────────┤
│ ② ModulePacket：ModuleHeader + bytes payload                   │
│    模块/租户：module、tenant_id、msg_name、seq、client_msg_id、  │
│              version、ext{}（跨服务透传）                       │
├────────────────────────────────────────────────────────────────┤
│ ③ 业务消息：XxxRequest / XxxResponse / XxxEvent                 │
│    各服务自己的字段；核心与其它服务不解析                        │
└────────────────────────────────────────────────────────────────┘
```

**为什么三层，而不是两层或一层**

| 层 | 谁读 | 不这样会怎样 |
| --- | --- | --- |
| ① 外层 | 网关 / Access / 限流 / 转发 / 审计 | 塞进一层：转发方必须先解业务消息才能路由，等于让所有人依赖所有人的 schema |
| ② 模块/租户层 | 目标服务入口 | 省掉它：`tenant_id` 与幂等键只能混在外层头里，外层就变成业务字段垃圾桶（信令任务书 §2.2 明令禁止） |
| ③ 业务层 | 只有该服务 | 提前定死：新增一个字段要动公共头，所有服务重发版本 |

**字段（照信令冻结口径，v1 只允许 protobuf 编码）**

`EnvelopeHeader`：

| # | 字段 | 类型 | 说明 |
| --- | --- | --- | --- |
| 1 | `wire_version` | uint32 | 统一协议层版本，v1 = 1；不认识即 `UV_ENOTSUP`，不降级 |
| 2 | `module` | enum | `registry`/`config`/`index`/`heat`/`deploy`/`signaling`/`stun`/`rpc`/`node`（数值冻结） |
| 3 | `msg_type` | uint32 | 模块内消息号，由各模块 `.proto` 分配，**全局唯一不可复用** |
| 4 | `request_id` | uint64 | 请求/应答配对与去重 |
| 5 | `trace_id` | string | 全链路追踪（≤ 64 B） |
| 6 | `flags` | uint32 | bit0 需 ACK、bit1 response、bit2 可靠（进离线队列）、bit3 控制帧 |
| 7 | `status` | uint32 | 业务结果码；0 = 成功，其余按模块定义（不再混用 libuv errno） |
| 8 | `seq` | uint64 | 每方向单调递增（重放与补拉用） |
| 9 | `timestamp_ms` | uint64 | 发送方墙上时钟（毫秒） |
| 10 | `payload_encoding` | uint32 | v1 只允许 `0 = Protobuf`；其它值 `UV_ENOTSUP` |

`ModuleHeader`：

| # | 字段 | 类型 | 说明 |
| --- | --- | --- | --- |
| 1 | `module` | enum | 与外层一致，便于只读中层的消费方校验 |
| 2 | `tenant_id` | string | 业务租户（P0 可为空 = 默认租户）；隔离边界 |
| 3 | `msg_name` | string | 消息名（如 `pcdn.index.AnnounceRequest`），调试与跨语言友好 |
| 4 | `seq` | uint64 | 模块内序号（房间/资源维度由模块自定义） |
| 5 | `client_msg_id` | string | 幂等键（客户端/节点生成） |
| 6 | `version` | uint32 | 模块协议版本（模块内演进用，不替代 `wire_version`） |
| 7 | `ext` | map<string,string> | 跨服务透传的少量键值（核心不解释） |

**与信令的对应**：`EnvelopeHeader` ↔ `SignalingHeader`，`ModulePacket` ↔ `TenantPacket`，
`module` ↔ `tenant_id/app_id`，`MessageType=TENANT_MESSAGE` ↔ `module=xxx` + 内层业务消息。
信令的 `SignalingPacket` 收敛为「`module = signaling` 的 Envelope」特例，不算第二套协议。

---

## 3. 目录、包名与命名

```text
proto/
├── uvpp/v1/
│   ├── envelope.proto        # Envelope / EnvelopeHeader / ModulePacket / ModuleHeader / Module 枚举
│   ├── registry.proto        # NodeInfo / NodeLoad / 事件（S1）
│   ├── config.proto          # ConfigEntry / Revision / 事件（S2）
│   ├── index.proto           # BlockEntry / FileMeta / ReplicaInfo / announce/lookup（S3）
│   ├── heat.proto            # 上报 / 三窗口 / TopN（S4）
│   ├── deploy.proto          # Task / Plan / Push / Pull / 租约 / 死信（S5）
│   ├── signaling.proto       # 信令对外层（L1）+ 会话消息
│   └── common.proto          # Digest / Endpoint / Error / Empty 等共享标量消息
└── lock/                     # 字段号快照（CI 校验用，不手改）
```

规则：

1. 包名只有 `uvpp.v1`（一个包，一个命名空间）；**不建 `uvpp.pcdn.v1` / `uvpp.signaling.v1` 子树**，
   避免「一次改动跨多个包、版本号打架」。
2. 消息命名 `XxxRequest` / `XxxResponse` / `XxxEvent` / `Xxx`（值类型）；字段 snake_case；
   `msg_type` 数值在模块内从 1 开始，`reserved` 留 1000+ 给实验。
3. **字段号只增不删、枚举值不复用、改类型视为破坏**：由 `scripts/ci/check_proto_frozen.py` 对比
   `proto/lock/*.lock` 快照，删字段/改类型/复用枚举即失败（提交前跑，CI 也跑）。
4. 手写实现与 `.proto` 的对应关系在 `docs/PROTOBUF.md` 里维护一张「消息 ↔ 结构体 ↔ golden 用例」表，
   新增消息必须同时补 golden 字节串（固定 hex），否则评审直接打回。

---

## 4. 编解码层 `uvpp::proto`

```cpp
namespace uvpp::proto {

// 底层读写：直接复用 util::codec（v5.2.0）的 primitive / varint / reader / writer
class Writer;                       // 追加字段；measuring() 预计算长度；sticky error
class Reader;                       // 零拷贝 bytes()/string()；未知字段跳过；越界即 UV_EPROTO

struct EnvelopeHeader { /* §2 的 10 个字段 */ };
struct ModuleHeader   { /* §2 的 7 个字段  */ };

// 头部是 protobuf 消息（与外层一致），不是定长二进制；分帧由传输层负责
Result<std::vector<std::uint8_t>> EncodeEnvelope(const EnvelopeHeader&, std::span<const std::uint8_t> payload);
Result<EnvelopeView>              DecodeEnvelope(std::span<const std::uint8_t> bytes);   // payload 零拷贝视图

// 模块消息注册：module + msg_type -> encode/decode 函数指针
class MessageRegistry {
 public:
  bool Register(Module, std::uint32_t msg_type, Codec codec);   // 重复注册 = 启动期失败
  Task<Result<void>> Dispatch(std::span<const std::uint8_t> envelope, Handler&);
};

// 上限（全局统一，不再各服务各配）：单帧 ≤ 4 MiB、string ≤ 64 KiB、repeated ≤ 4096、
// 嵌套深度 ≤ 8、map 条目 ≤ 256、总解码步数 ≤ 1e6（防 varint 炸弹）
}  // namespace uvpp::proto
```

- **零拷贝优先**：`EnvelopeView::payload` 指向调用方缓冲，缓冲活了 view 才活（与 `resource_protocol.h` 现有约定一致）。
- **失败一律 fail closed**：未知 `wire_version` / `module` / `msg_type` / `payload_encoding` 返回 `UV_ENOTSUP`，
  不做「按猜测解码」；截断/越界 `UV_EPROTO`；超上限 `UV_EMSGSIZE`。
- **不抛异常**：全部 `Result<T>`，与库内既有约定一致。

---

## 5. 迁移矩阵（现状 → 目标）

| 模块 | 现有编码 | 目标 | 批次 |
| --- | --- | --- | --- |
| `registry`（S1） | Redis `k=v` 文本记录（`redis_store.h`） | `registry.proto` 的 `NodeInfo` 消息（Redis 值） | P2 |
| `config`（S2） | Redis 值 `"<entry_rev> <cur_rev> <schema>\n<doc>"` 文本头 + doc 原文 | `config.proto` 的 `ConfigEntry`（doc 仍是不透明 bytes，便于整段校验） | P2 |
| `index`（S3） | 自定义信封（Magic `0x5550` + MessageType + RequestId + Status + TLV payload）；值编码 `EncodeBlockEntry/FileMeta/ReplicaInfo`（u16 tag + u32 len 定长 TLV） | `index.proto` 值消息 + `Envelope(module=index)` 承载控制消息；**piece 负载保持裸字节**（不二次封装） | P3 |
| `heat`（S4） | 上报走资源面信封；聚合落 PG（SQL 表不变） | `heat.proto` 上报/查询消息；PG 表结构不动 | P4 |
| `deploy`（S5） | 任务 payload 走资源面信封 TLV；push/pull 走 `rpc.h` UVR1 | `deploy.proto` Task/Plan/Lease/DeadLetter；push/pull 的 payload 换成 `Envelope` | P4 |
| `signaling`（S6/S6b/L1） | 对外：Protobuf `SignalingPacket`（L1 计划）；库内：`Envelope` + varint TLV | 对外收敛为 `module=signaling` 的 `Envelope`；库内信封保留（L1 的 Access 转换层） | P5（复用 P1 公共层） |
| `rpc.h`（UVR1） | 24 B 头 + method 字符串 + opaque payload | 头保留（分帧/取消语义），**payload 定为 `Envelope`**；method 字符串保留兼容 | P5 |
| `p2p` 协商（UVNP v2） | `p2p_wire.h` proto3 子集（已 protobuf） | 编解码收口到 `uvpp::proto`（不再自带一份 varint），**线格式不变** | P1 |
| `stun`（S7） | STUN 是 RFC 5389 标准线格式 | **不改**；服务内部 RPC 与指标用统一层 | — |
| `uvppd`（S8/L9） | 无协议（进程外壳） | 内部角色间调用的 payload 用统一层 | P6 |

**兼容手段（每批同一套）**：`wire_version` 分支 + **双读单写**（读新旧两种、写只写新）+ 开关
（`UVPP_WIRE_PROTOBUF=ON` 时新编码默认开，OFF 回旧编码）+ 保留期（一个 MINOR 版本内保留旧解码器，
两个 MINOR 后删除并写 CHANGELOG「已退役」）。

---

## 6. 批次

| 批次 | 内容 | 交付物 | 退出条件 |
| --- | --- | --- | --- |
| **P1** | 公共层：`uvpp::proto`（Envelope/ModulePacket/Registry/上限）+ `proto/uvpp/v1/{envelope,common}.proto`；`p2p_wire.h` 收口到公共层（线格式不变） | `include/uvpp/proto/{wire,envelope,registry}.h`、`src/proto/*.cc`、`proto/uvpp/v1/*.proto`、`scripts/ci/check_proto_frozen.py`、`tests/unit/proto/*` | 往返/golden/坏输入（截断、超长 varint、超上限、未知字段、未知 module）全绿；`p2p_wire` 既有用例一条不改全绿；OFF 构建零第三方依赖 |
| **P2** | `registry` + `config` 值编码切 protobuf（双读单写） | `proto/uvpp/v1/{registry,config}.proto`、`src/registry/redis_store.cc`、`src/config/redis_cache.cc`、对应测试 | 新旧值互读、旧写新读不崩、开关 OFF 回到文本编码；S1/S2 既有用例全绿 |
| **P3** | `pcdn::resource` 值编码 + 控制消息切 protobuf；`resource_protocol.h` 信封退化为 `Envelope(module=index)` 的薄封装 | `proto/uvpp/v1/index.proto`、`src/pcdn/resource/redis_index.cc`、`resource_protocol.cc`、测试 | 值往返、控制消息往返、**piece 裸负载不变**、4 MiB 上限生效；S3 用例全绿 |
| **P4** | `heat` + `deploy`：上报、规划、任务、租约、死信消息切 protobuf | `proto/uvpp/v1/{heat,deploy}.proto`、`src/pcdn/resource/{heat_aggregate,planner,deploy_dispatcher}.cc`、测试 | S4/S5 用例全绿；任务 payload 双读兼容 |
| **P5** | `signaling` 对外层收敛 + `rpc.h` payload 换成 `Envelope` | `proto/uvpp/v1/signaling.proto`、`src/signaling/access_session.cc`（L3 内）、`src/rpc/*`、测试 | L1/L3 用例全绿；`rpc` 的 method 兼容用例；旧 `SignalingPacket` 解码器保留一届 |
| **P6** | `uvppd` 内部角色调用 + 旧编码退役 + 文档收尾 | `apps/uvppd/`、CHANGELOG 退役条目、`docs/PROTOBUF.md` 汇总表、`ARCH` 一章 | 全仓只剩 `uvpp::proto` 一套编解码；`grep -r "EncodeVarint\|tlv::Writer" src/` 无业务侧命中 |

依赖：P1 → P2/P3（可并行）→ P4 → P5 → P6。每批固定动作不变（三树全量测试 + 层检查 + 头卫哨 +
文档 + 版本抬 MINOR + fetch/rebase/push）。

---

## 7. 验收

1. **同一份 proto 能跑通三种消费方**：C++ 服务、Redis 值（跨进程读同一 key）、跨语言（用 `protoc`
   在容器里生成 Go/Python 解析同一段 golden 字节，结果与 C++ 一致；protoc 只在 CI 的可选 job 里跑，
   不进构建）。
2. **字段号冻结**：`check_proto_frozen.py` 能拦住「删字段 / 改类型 / 复用枚举值」三类改动（各一条负例）。
3. **上限生效**：1e6 步 varint 炸弹、4 MiB 超帧、64 KiB 超长字符串、4096 重复项、8 层嵌套各一条拒绝用例。
4. **性能不退化**：`index` 的 block value 编解码与现状同量级（微基准 ±10% 内）；
   信封加 2 层带来的每消息字节开销 ≤ 典型消息体的 5%（信令小消息单独列表说明）。
5. **可退役**：P6 后全仓业务侧无第二套 varint/TLV 实现；`docs/API-REFERENCE.md` 只剩一个协议入口。

---

## 8. 风险

1. **信封开销**（两层头 ≈ 60–100 B）对小消息（心跳、ACK）比例偏高 → 心跳类允许「紧凑变体」
   （`msg_type` + 单字段 payload），但仍是同一 `.proto` 的同一消息，只省可选字段。
2. **手写 wire 与 `.proto` 漂移** → golden + 锁定脚本 + CI protoc 交叉校验（§7.1）。
3. **迁移期的双格式**（双读单写）→ 每批限定「一个 MINOR 内保留旧解码器」，到期删除并写 CHANGELOG，
   不允许无限期共存（这是过去 `registry` 出现「写一种、读另一种」漂移的根因）。
4. **跨语言生成器差异**（Go 的 `map` 顺序、默认值省略）→ golden 只锁「字段语义」不锁字节顺序，
   并规定「默认值不编码」一条口径。
5. **性能敏感路径**（P2P Binder/Probe、PCDN piece 负载）不进入统一层（§9），避免为了统一牺牲热路径。

---

## 9. 例外清单（不统一的部分，必须在文档里写清）

| 线格式 | 为什么不换 |
| --- | --- |
| STUN / TURN / ICE（RFC 5389 / 5766 / 8445） | 标准协议，换编码即失去与 coturn / 浏览器 / 第三方客户端的互通 |
| TLS / HTTP/1.1 / WebSocket 帧 / QUIC | 标准协议，且由 OpenSSL / 自研栈实现；统一层只在**其内部负载**上生效 |
| TCP 长度前缀、WS 一帧一包、QUIC stream 边界 | 这是**分帧**，不是消息语义；各传输保留自己的分帧 |
| UVNP v2 Binder / Probe（`p2p_wire.h`） | 定长 24/40 字节、每秒数万包的热路径；protobuf 会膨胀且破坏既有冻结契约（`docs/PROTOBUF.md`） |
| KCP 内部头（`kcp_v2`） | 传输内部 ARQ 头，不对外 |
| Redis RESP / PostgreSQL wire | 数据库协议，不是我们的消息 |
| PCDN piece 负载 | 裸字节传输，二次封装纯亏；只统一「请求/响应头」 |

---

## 10. 与其它计划的关系

| 计划 | 关系 |
| --- | --- |
| `PLAN-CODEC.md` | `util::codec` 是**底层原语**（varint/primitive/reader/writer），本文的 `uvpp::proto` 建在它上面；两者不重叠：codec 不做 schema，proto 做 schema 与注册表 |
| `docs/PROTOBUF.md` | UVNP v2 的冻结契约；P1 把它的 wire 实现收口到 `uvpp::proto`，**契约与字节布局不变** |
| `PLAN-SIGNALING.md` §14 | L1 的 `SignalingPacket` 收敛为「`module=signaling` 的 Envelope」特例；L9 与本文 P6 合并交付 `uvppd` |
| `PLAN-PCDN-SERVICES.md` | S1–S5 已交付的服务在 P2–P4 做「值编码换 protobuf」的改造；S6/S6b 的会话内核不改 |
| `PLAN-REDIS.md` | Redis 键名与结构不变，只换 **value** 的编码；键计划仍是纯函数 |
