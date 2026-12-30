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
3. **控制面统一 `protobuf-lite`，数据面归 `util::codec`**（2026-12-29 决策，见 §11）：
   客户端/移动端与信令服务之间、以及 PCDN 后端服务之间，**完全使用 protobuf-lite**（`optimize_for = LITE_RUNTIME`、
   `protoc` 生成，线格式即标准 proto3）；客户端/SDK 之间的 **P2P 通信不用 protobuf**，用
   `util::codec`（v5.2.0 已落地）的定长/变长二进制自定义协议。`.proto` 是唯一规范源，
   无论哪一侧实现都按它对齐，字段号与枚举值由 `scripts/ci/check_proto_frozen.py` 锁定。
4. **统一的是「控制面消息」，不是「传输」也不是「数据面」**。TCP 长度前缀、WS 二进制帧、
   QUIC stream 消息、UDP 数据报、Redis RESP、PG wire、STUN/TURN/ICE 的 RFC 线格式、TLS/HTTP 帧**都不改**；
   P2P 数据面（Binder/Probe、候选交换后的直连报文、piece 负载）走 `util::codec` 自定义二进制，
   不引入 protobuf（见 §9 例外清单、§11 分档）。

---

## 1. 目标与非目标

**目标**

- 同一份 `.proto` 同时服务：服务间 RPC（`rpc.h` / P1 gRPC）、服务↔客户端（信令、PCDN 数据面控制消息）、
  Redis/PG 的值编码（跨进程可读）、抓包与跨语言实现（Go/Python/JS 直接用同一份 proto 生成）。
- 消息**只增不删**：字段号与枚举值冻结，未知字段透传，旧端可忽略新字段。
- 一套上限与错误码：`UV_EMSGSIZE` / `UV_EPROTO` / `UV_ENOTSUP` 三档，各服务不再自定错误语义。
- 一套测试基建：golden 字节串、字段号锁定、往返与坏输入模糊用例。

**非目标**

- 不把 protobuf 引到 P2P 数据面与热路径：那里用 `util::codec`（定长/变长）而不是 protobuf-lite。
- 控制面**要**用 protoc + protobuf-lite 生成（不再手写 C++ 结构），因此构建链新增一条可选依赖：
  `UVPP_PROTOBUF=ON` 才编控制面协议；OFF 时库仍可构建，只是协议层不导出（与 `UVPP_REDIS`/`UVPP_POSTGRES` 同策略）。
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

**与信令的对应**：`EnvelopeHeader` ↔ `Header`，`ModulePacket` ↔ `TenantPacket`，
`module` ↔ `tenant_id/app_id`，`MessageType=TENANT_MESSAGE` ↔ `module=xxx` + 内层业务消息。
信令的 `Packet` 收敛为「`module = signaling` 的 Envelope」特例，不算第二套协议。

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
| `index`（S3） | 自定义信封（Magic `0x5550` + MessageType + RequestId + Status + TLV payload）；值编码 `EncodeBlockEntry/FileMeta/ReplicaInfo`（u16 tag + u32 len 定长 TLV） | `index.proto` 值消息 + `Envelope(module=index)` 承载控制消息；**piece 负载保持裸字节**（不二次封装） | P3a ✅ 5.83.0（值）/ P3b ✅ 5.84.0（控制消息）|
| `heat`（S4） | 上报走资源面信封；聚合落 PG（SQL 表不变） | `heat.proto` 上报/查询消息；PG 表结构不动 | P4 ✅ 5.85.0 |
| `deploy`（S5） | 任务 payload 走资源面信封 TLV；push/pull 走 `rpc.h` UVR1 | `deploy.proto` 请求/响应 + heat 上报；push/pull 的 payload 换成 `Envelope`（推迟到 P5） | P4 ✅ 5.85.0 |
| `signaling`（S6/S6b/L1） | 自造帧头（version/type/flags/seq/ack/request_id）+ varint TLV 体 | 对外帧换成 `module=signaling` 的 `Envelope`，signaling 专有头字段收进 `SignalingFrame`（`signaling.proto`），**TLV 体不动**；两张 flags 位表逐位映射 | P5 ✅ 5.87.0 |
| `rpc.h`（UVR1） | 24 B 头 + method 字符串 + opaque payload | 头保留（分帧/取消语义），**payload 定为 `Envelope`**；method 字符串保留兼容 | P5 ✅ 5.87.0 |
| `p2p` 协商（UVNP v2） | `p2p_wire.h` proto3 子集（已 protobuf） | 编解码收口到 `uvpp::proto`（不再自带一份 varint），**线格式不变** | P1 |
| `stun`（S7） | STUN 是 RFC 5389 标准线格式 | **不改**；服务内部 RPC 与指标用统一层 | — |
| `uvppd`（S8/L9） | 无协议（进程外壳） | 内部角色间调用的 payload 用统一层 | P6b（等 S8） |

**兼容手段（每批同一套）**：`wire_version` 分支 + **双读单写**（读新旧两种、写只写新）+ 开关
（`UVPP_WIRE_PROTOBUF=ON` 时新编码默认开，OFF 回旧编码）+ 保留期（一个 MINOR 版本内保留旧解码器，
两个 MINOR 后删除并写 CHANGELOG「已退役」）。

---

## 6. 批次

| 批次 | 内容 | 交付物 | 退出条件 |
| --- | --- | --- | --- |
| **P1** ✅ 5.78.0 | 控制面公共层：`proto/uvpp/v1/{envelope,common}.proto` + `protoc` 生成 + `uvpp::proto`（Envelope/ModulePacket/Registry/上限）；`UVPP_PROTOBUF` 开关；`p2p_wire.h` 保持自有实现（数据面不换） | `include/uvpp/proto/{envelope,registry}.h`、`proto/uvpp/v1/*.proto`、`cmake/modules/proto.cmake`、`scripts/ci/check_proto_frozen.py`、`tests/unit/proto/*` | 往返/坏输入（截断、超上限、未知字段、未知 module）全绿；`protoc` 生成的类型与 `.proto` 一致；`UVPP_PROTOBUF=OFF` 时库仍全量构建与测试通过 |
| **P2** ✅ 5.80.0 | `registry` + `config` 值编码切 protobuf（registry 双写过渡 / config 双读单写） | `proto/uvpp/v1/{registry,config}.proto`、`src/registry/redis_store.cc`、`src/config/redis_cache.cc`、对应测试 | 新旧值互读、旧写新读不崩、开关 OFF 回到文本编码；S1/S2 既有用例全绿 |
| **P3a** ✅ 5.83.0 | `pcdn::resource` **值编码**切 protobuf（`BlockEntry`/`FileMeta`，副本骑在旧 TLV 的 `0x00FF` 字段上，双写双读） | `proto/uvpp/v1/index.proto`、`src/pcdn/resource/redis_index.cc`、`include/uvpp/pcdn/resource/wire_proto.h` + `.cc`、测试 | 值往返、副本 optional 保留、旧值双读、4 MiB 上限生效；S3 用例全绿；`WIRE=OFF` 字节不变 |
| **P3b** ✅ 5.84.0 | **控制消息**切 protobuf：`resource_protocol.h` 信封退化为 `uvpp.v1.Envelope(module=MODULE_INDEX)` 的薄封装，`MessageType`→`msg_type`、`Status`→`status` 按数值直传 | `resource_protocol.{h,cc}`、测试 | 控制消息往返、**piece 裸负载不变**、`PeekHeader` 对版本宽容；S3 既有用例全绿 |
| **P4** ✅ 5.85.0 | `heat` + `deploy`：部署请求/响应、heat 上报、heat 分片元数据切 protobuf（副本骑 `0x00FF` / HASH 的 `v2` 字段） | `proto/uvpp/v1/{heat,deploy}.proto`、`deploy_wire_proto.{h,cc}`、`heat_wire_proto.{h,cc}`、`src/pcdn/resource/{deploy,heat_redis_staging}.cc`、测试 | S4/S5 用例全绿；老节点仍能读旧字段；副本超 64 KiB 不追加 |
| **P5** ✅ 5.87.0 | `signaling` 对外层收敛 + `rpc.h` payload 换成 `Envelope` | `proto/uvpp/v1/signaling.proto`、`signaling_wire_proto.{h,cc}`、`rpc_envelope.{h,cc}`、测试 | signaling 帧往返（TLV 体不动、未知 type 保留、异构 module 拒）；`rpc` method 字符串共存；旧帧解码器原样保留 |
| **P6a** ✅ 5.88.0 | 旧编码退役（registry 转单写 + 冻结 `0x00FF`）+ 文档收尾（`docs/ARCH-PROTOBUF.md` 汇总表/例外清单） | `src/registry/registry.cc`、`registry/wire_proto.h`、两份 registry 用例、`docs/ARCH-PROTOBUF.md` | registry 写侧只剩 `v2`；`EncodeVarint`/`tlv::Writer` 剩余 7 个站点全在例外表；ARCH 总览成文 |
| **P6b** | `uvppd` 内部角色调用（等 S8 `apps/uvppd` 骨架） | `apps/uvppd/`、角色间调用套 `Envelope` | 随 S8 的退出条件；不另立第二次迁移 |
| **P6c** ✅ 5.89.0 | §7 验收收尾：跨语言 golden、冻结检查负例自检、五条上限拒绝用例、block value 微基准 | `tests/proto_golden/uvpp_v1.golden`、`scripts/ci/check_proto_golden.py`、`check_proto_frozen.py --selftest`、`tests/unit/proto/test_proto_{golden,limits}.cc`、`tests/unit/pcdn/test_pcdn_proto_limits.cc`、`benchmarks/proto_wire.cc`、CI 的 `proto-schema-frozen` 两步 | golden 字节 C++/Python 双解一致；selftest 11 例拦截三类改动；五条上限各 1 条拒绝用例；微基准出数并如实记录与 ±10% 口径的偏差 |
| **P6d** ✅ 5.92.0 | 旧读路径退役：`UVPP_WIRE_PROTOBUF=ON` 时 registry/config **只读 protobuf**，旧 `k=v`/文本读回落删除；OFF 构型照旧 | `src/registry/redis_store.cc`、`include/uvpp/registry/wire_proto.h` + `.cc`（`DecodeStoredRecordFields`）、`src/config/redis_cache.cc`、`src/registry/registry.cc`、两份 wire_proto 用例 + `test_config.cc` | ON 下无 `v2` 行 → `UV_EPROTO`、旧文本投影 → 未命中回源；OFF 构型旧文本路径原样全绿 |

依赖：P1 → P2/P3a（可并行）→ P3b → P4 → P5 ✅ → P6。每批固定动作不变（三树全量测试 + 层检查 + 头卫哨 +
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

### 验收结论（v5.89.0，P6c）

1. **跨语言 golden ✅（部分）**：`tests/proto_golden/uvpp_v1.golden` 两个 fixture（`Envelope` 最小帧
   `0a08080110031807202a12026869`、`SignalingFrame` `0801100518062204626f6479`）。C++ 侧
   `tests/unit/proto/test_proto_golden.cc` 用 protobuf-lite `ParseFromString` 解、字段断言、再
   `SerializeAsString()` 逐字节比对；跨语言侧 `scripts/ci/check_proto_golden.py` 用 `protoc --python_out`
   生成 Python 绑定解同一段 hex（`SerializeToString()==raw` + 字段值），已本地跑通。
   **Python 可以装进 ubuntu-latest，Go 也可以**，本轮只落了 Python 一种（计划写的是"Go/Python"二选一）。
   CI：`proto-schema-frozen` job 追加 `--selftest` 与 golden 两步（protoc 找不到或无 python protobuf 时
   golden 脚本打印 SKIP 并返回 0，不阻断）。
   **C++ 服务 / Redis 值**这两种消费方由 P2–P6a 的既有用例覆盖（同一 key 的跨进程读写）。
2. **字段号冻结负例自检 ✅**：`python3 scripts/ci/check_proto_frozen.py --selftest` 11 例全过，覆盖
   「删字段 / 改类型 / 改字段号 / 复用已退役字段号 / 删枚举值 / 改枚举名 / 改枚举号 / 复用已退役枚举值 /
   删消息 / 加了 `reserved` 后删字段放行 / 纯新增字段放行」。
3. **上限拒绝用例 ✅（两条口径说明）**：`proto_limits.*`（proto-only：4 MiB 帧、`trace_id` 64 B、
   40 层伪造嵌套、varint 炸弹）+ `pcdn_proto_limits.*`（deploy `auth_context` 64 KiB+1 → `EMSGSIZE`、
   heat report 4097 条 deltas → `E2BIG`）。**口径说明**：v1 schema 最大真实嵌套深度只有 3
   （`ModulePacket → ModuleHeader → map entry`），"8 层嵌套拒绝"没有真实消息可构造，用例断言的是
   `kMaxNestingDepth==8` 且 40 层伪造字节不崩、不进 `Decode`；"1e6 步 varint 炸弹"同理没有步数计数器——
   解码工作在解析前被 4 MiB 字节上限兜住（炸弹用例验证的是 `2^63-1` 长度声明与 12 续位 varint → `EPROTO`，
   4 MiB 的 2 字节字段袋 → `EMSGSIZE`）。
4. **性能 ⚠️ 有偏差，如实记录**：`uvpp_bench_proto_wire`（Release，200k 次/项，两次运行取第二次）：

   | BlockEntry | legacy encode | legacy decode | proto encode | proto decode | 线上值读（`FindProtoCopy`+proto decode） |
   | --- | --- | --- | --- | --- | --- |
   | 1 副本（legacy 363 B / proto 239 B / 值 608 B） | 529–585 ns | 389–395 ns | 700–730 ns | 788–808 ns | 797–832 ns |
   | 8 副本（legacy 1518 B / proto 953 B / 值 2477 B） | 2376–2468 ns | 1616–1665 ns | 3238–3259 ns | 3454–3554 ns | 3434–3518 ns |

   结论：**同量级但不满足 ±10%**——`proto-lite` 的 encode 是手写 TLV 的 ~1.25×，decode 是 ~2.0–2.1×
   （解码多出字段分发 + `std::string`/`optional` 赋值）。绝对成本：1 副本 <1 µs、8 副本 ~3.5 µs，
   而一次 Redis 往返是几十 µs 量级，读路径不敏感。**不改写口径**：±10% 这条当时按"手写编解码可替换"
   写的，实际换成 protobuf-lite 值编码后字节体积降到 legacy 的 63–66%，但解码 CPU 代价如实翻倍。
   - **信封开销**：最小 `Envelope`（`EnvelopeHeader` 8 B 体 + 2 B 头 = 10 B，payload 字段 2 B 头 + 2 B `hi`）
     共 14 B → 相对 payload 开销是定值 12 B，只有 body ≥ 240 B 才 ≤5%。心跳/ACK 这类小帧不满足，
     按 §8.1 归"紧凑变体"允许项（`signaling.proto` 的 `SignalingFrame` 已把 signaling 专有头收进来）。
5. **可退役 ✅**：`grep -r "tlv::Writer\|EncodeVarint" src/` 剩 7 个站点全在 §9 例外表；业务侧（registry /
   config / index / deploy / heat / signaling 外层 / rpc payload）已全部走 protobuf 或 `Envelope`。
   `docs/API-REFERENCE.md` 的「协议层落地总览」只指向一个入口 `docs/ARCH-PROTOBUF.md`。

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
| P2P 数据面（客户端/SDK 之间的直连协议） | 走 `util::codec` 自定义二进制：定长优先、零拷贝视图、每秒数万包；protobuf 的逐字段复制与信封开销在这里是纯亏（§11） |
| KCP 内部头（`kcp_wire`/`kcp_frame`/`kcp_conv`/`kcp_handshake`/`kcp_session`） | 传输内部 ARQ 头，不对外 |
| Redis RESP / PostgreSQL wire | 数据库协议，不是我们的消息 |
| PCDN piece 负载 | 裸字节传输，二次封装纯亏；只统一「请求/响应头」 |
| `util::codec` 的 `EncodeVarint` | 这是底层原语本身，`uvpp::proto` 建在它上面，不能自己依赖自己 |
| `core/config` 快照、`observability/trace` 上下文 | `core` 层不能依赖 `proto`（层次方向）；且都是进程内/极小的传播头 |
| `transport/capabilities` 能力协商 | 握手期就要能解，且必须与 `UVPP_PROTOBUF=OFF` 的库互通；换编码等于换传输协议 |

---

## 10. 与其它计划的关系

| 计划 | 关系 |
| --- | --- |
| `PLAN-CODEC.md` | `util::codec` 是**底层原语**（varint/primitive/reader/writer），本文的 `uvpp::proto` 建在它上面；两者不重叠：codec 不做 schema，proto 做 schema 与注册表 |
| `docs/PROTOBUF.md` | UVNP v2 的冻结契约；P1 把它的 wire 实现收口到 `uvpp::proto`，**契约与字节布局不变** |
| `PLAN-SIGNALING.md` §14 | L1 的 `Packet` 收敛为「`module=signaling` 的 Envelope」特例；L9 与本文 P6 合并交付 `uvppd` |
| `PLAN-PCDN-SERVICES.md` | S1–S5 已交付的服务在 P2–P4 做「值编码换 protobuf」的改造；S6/S6b 的会话内核不改 |
| `PLAN-REDIS.md` | Redis 键名与结构不变，只换 **value** 的编码；键计划仍是纯函数 |

---

## 11. 运行时分档（2026-12-29 决策）

**决策**：客户端 / 移动端与信令服务之间**完全使用 protobuf-lite**；客户端与 SDK 之间的 **P2P 通信使用
`util::codec` 的二进制自定义协议**（不用 protobuf）。PCDN 后端各服务之间沿用同一套 protobuf-lite 消息。

| 路径 | 线格式 / 运行时 | 为什么 |
| --- | --- | --- |
| 客户端 / 移动端 ↔ 信令服务（Access） | **protobuf-lite**，`protoc` 生成 | 跨语言（C++/Kotlin/Swift/JS）共用一份 schema；字段演进由工具保证；消息不大，lite 的 200–500 KB/ABI 可接受 |
| 信令 Access ↔ Signaling、Signaling ↔ 业务服务 | **protobuf-lite**（P0 进程内同一套消息类型，P1 换 gRPC 时不改） | 与任务书 §12.4 的 gRPC 边界一致；进程内调用零序列化，拆进程后天然可复用 |
| PCDN 后端服务互调（registry/config/index/heat/deploy） | **protobuf-lite** | 一套 schema、一套注册表；Redis/PG 的 value 也用它，跨进程可读 |
| 客户端 / SDK ↔ 客户端 / SDK（P2P 数据面） | **`util::codec` 自定义二进制**（定长优先 + 零拷贝视图） | 每秒数万包、弱网、包体敏感；protobuf 的逐字段复制与两层信封在这里是纯亏 |
| UVNP v2 Binder / Probe | 保持既有 `p2p_wire.h` 定长布局 | 冻结契约，不改 |
| STUN/TURN/ICE、TLS/HTTP/WS/QUIC、KCP 头、Redis RESP、PG wire、piece 负载 | 不改 | 标准协议 / 分帧 / 裸负载 |

**这条分档的后果（必须一起落地，否则只做一半）**

1. **构建链新增可选依赖**：`UVPP_PROTOBUF=ON` 时用 `protoc`（host 工具）生成 C++ 代码并入 `uvpp::proto`；
   `OFF` 时库照常全量构建与测试（协议层不导出）。Android/iOS 交叉编译要单独准备 host `protoc`，
   这是本决策唯一的硬成本，写进 `DEPLOYMENT.md`。
2. **移动端体积预算**：lite 运行时 + 生成代码按 **≤ 400 KB/ABI** 设门禁；CI 对每 ABI 的 `.so`/`.a` 做增量比对，
   超阈值失败；用 `nm --size-sort` / `bloaty` 出 top 符号。
3. **protobuf 不进 UI 层**：Java/Kotlin 与 Swift 层不链 protobuf，SDK 对外只暴露不透明句柄 + 字节缓冲；
   protobuf 只活在 C++ 内核。这样 dex 与 Swift 侧体积增量为 0，也免掉 R8 keep 规则。
4. **lite 的排障缺口要补**：lite 没有 `TextFormat`/`DebugString`/反射 JSON，因此在服务端（可用 full 或
   单独 dump 工具）提供「按 schema 打印」的离线工具，抓包排查依赖它。
5. **P2P 数据面的 codec 口径要钉死**：字段布局、字节序（`_be`/`_le` 后缀规范沿用 v5.x 的命名口径）、
   版本号与未知字段策略，写进 `PLAN-CODEC.md` 与 `ARCH` 的对应章节；**不允许**为了省事在 P2P 报文里塞 protobuf。
6. **两边共享枚举与字段语义**：即使 P2P 不用 protobuf，`client_id`/`session_id`/错误码/端点等语义仍来自同一份
   `common.proto` 的定义（代码里用 codec 表达，不重新发明语义），避免「控制面一套码、数据面另一套码」。

**代价与收益的直白结论**：这套分档换来的是「控制面 schema 驱动 + 跨语言一致」和「数据面零拷贝 + 最小包体」，
代价是仓库里同时存在两套序列化实现（protobuf-lite 与 `util::codec`）。界线必须清楚：**按消息类型分，
不按心情分**——凡是「人对人」的控制消息走 protobuf-lite，凡是「机器对机器、每毫秒都在跑」的数据报文走 codec。

---

## 12. 落地记录

### P1（v5.78.0，2026-12-29）控制面公共层

**交付物**

- schema：`proto/uvpp/v1/common.proto`（`Empty`、`Error{code,message,retry_after_ms}`、`Digest`、
  `Endpoint`）与 `proto/uvpp/v1/envelope.proto`（`enum Module` 0–9、`EnvelopeHeader` 10 字段、
  `Envelope{header,payload}`、`ModuleHeader` 7 字段含 `ext` map、`ModulePacket{header,payload}`），
  均 `syntax = "proto3"`、`package uvpp.v1`、`option optimize_for = LITE_RUNTIME`。
- 公共层：`include/uvpp/proto/envelope.h` + `registry.h` + 伞头 `include/uvpp/proto.h`；
  `src/proto/envelope.cc`（`Validate`、`Encode`/`EncodeModulePacket`、`Decode`/`DecodeModulePacket`）、
  `src/proto/registry.cc`（`MessageRegistry`：`Register<Msg>`、`Contains`、`Name`、`Decode`、`size`）。
- 构建：`cmake/modules/proto.cmake` + `CMakeLists.txt` 的 `option(UVPP_PROTOBUF)`（默认 OFF）；
  ON 时 `find_package(Protobuf REQUIRED)`、`protobuf::protoc` 生成到
  `${CMAKE_CURRENT_BINARY_DIR}/proto_gen/uvpp/v1/`、链接 `protobuf::libprotobuf-lite`（`PUBLIC`）、
  `UVPP_HAS_PROTOBUF=1`、生成头随 `install()` 落到 `include/uvpp/v1/`、`uvpp-config.cmake.in` 增
  `@UVPP_CONFIG_FIND_PROTOBUF@`。OFF 时不找依赖、不编任何源、`UVPP_HAS_PROTOBUF=0`。
- 冻结检查：`scripts/ci/check_proto_frozen.py` + `proto/lock/{common,envelope}.lock`（`--write`
  刷新；拦删字段未 reserve、改类型、改号、复用退役号、删枚举值、枚举值改名/改值/复用；已用
  「改类型 / 删字段 / reserve 后删 / 复用退役号」四条负例验证）。
- 层检查：`scripts/ci/check_layers.py` 登记 `proto: [envelope, registry]`、`DEPENDENCIES["proto"] =
  {"core"}`；`<uvpp/v1/<name>.pb.h>` 生成头特判为「`proto/uvpp/v1/<name>.proto` 存在且仅 `proto`
  模块可引用」，`include/uvpp/proto.h` 伞头的生成头包含放行。
- 测试：`tests/unit/proto/test_proto_envelope.cc` 9 项（仅 `UVPP_PROTOBUF=ON` 时编入 `uvpp_tests`）：
  枚举/常量冻结、信封往返、**golden 字节**（header `08 01 10 03 18 07 20 2a`，Envelope
  `0a 08 ... 12 02 68 69`）、头部逐项拒绝（wire_version/encoding→ENOTSUP，UNSPECIFIED/msg_type=0→EINVAL，
  trace_id 超长→EMSGSIZE）、未知 module（wire 值 10）拒绝、截断→EPROTO / 4 MiB+1→EMSGSIZE /
  超帧 payload 编码→EMSGSIZE、ModulePacket 往返 + ModuleHeader 上限（空 msg_name、tenant/ext 超限）、
  未知字段 `78 05` 解码后原样保留、`MessageRegistry`（注册/重复/0/空名/未登记 ENOTSUP/坏字节 EPROTO/
  超限 EMSGSIZE/解码出 `Error` 字段）。

**与 §4 设计草案的偏差（以落地实现为准）**

- §4 用 `Writer`/`Reader` 手写 protobuf 的草案作废：按 §11 决策改为 `protoc` 生成的 protobuf-lite
  类型，公共层不再自带 varint/TLV 编解码，也不再提供 `EnvelopeView` 零拷贝视图（lite 消息反序列化
  持有自己的 bytes；`payload` 仍是不透明 `bytes`，业务消息解码由 `MessageRegistry` 完成）。
- `Validate` 返回 `Result<void>` 而非 bool，错误码区分 `UV_ENOTSUP` / `UV_EINVAL` / `UV_EMSGSIZE`。
- `MessageRegistry::Register` 返回 `bool`（启动期失败语义保留），只接受 `protobuf-lite`
  （`google::protobuf::MessageLite`）派生类型；`Decode` 按槽位返回 `shared_ptr<MessageLite>`。
- 字段级上限里 §4 的「repeated ≤ 4096 / 解码步数 ≤ 1e6」在 P1 无 repeated 字段与手写解析器，未设；
  §11 新增的「消息字符串上限 + `ext` map 上限（256 条 / key 64 B / value 256 B）」已设。
  嵌套上限 `kMaxNestingDepth = 8` 通过 `CodedInputStream::SetRecursionLimit` 生效。
- `p2p_wire.h`（§5 表中列在 P1 的「收口到 `uvpp::proto`」）本批**未动**：它属于 P2P 数据面冻结契约，
  按 §11 口径留在自有实现，后续若收口只换实现不改字节（见 §9 例外清单）。
- 构建验证记录：`UVPP_PROTOBUF=ON` 树（protoc/libprotobuf-lite 3.12.4，本地取自 Ubuntu 22.04 包 +
  GitHub release protoc）全量构建 + `uvpp_tests` **1193 tests, 0 failed**（含 `proto.*` 9 项；
  该树默认 TLS/FILTER_CRYPTO/FILTER_ZLIB 关闭，故基线少于 OFF 默认构型）；`UVPP_PROTOBUF=OFF`
  默认构型全量重编 + 全量测试 **1268 tests, 0 failed**（与 v5.77.0 持平，库在 OFF 下行为不变）。
  `cmake --install` 验证生成头落 `include/uvpp/v1/{common,envelope}.pb.h`、`uvpp-config.cmake`
  写入 `find_dependency(Protobuf)`、`uvpp-targets.cmake` 链接 `protobuf::libprotobuf-lite`。
  `.github/workflows/ci.yml` 新增 `proto-schema-frozen` job 跑 `check_proto_frozen.py`；
  protobuf 版本矩阵与 Android/iOS 交叉编译用的 host `protoc` 流水线留待 P2 之前补。

### P2（v5.80.0，2026-12-29）registry + config 值编码

**交付物**

- schema：`proto/uvpp/v1/registry.proto`（`enum NodeRole` 0–6、`enum NodeStatus` 0–6、`NodeLoad`、
  `NodeInfo` 12 字段、`NodeRecord{info, lease_epoch, lease_expire_unix_ms}`）与
  `proto/uvpp/v1/config.proto`（`ConfigEntry{ns,key,doc,revision,schema_ver}`、
  `ConfigCacheValue{entry, current_revision}`），均 `LITE_RUNTIME`；`proto/lock/{registry,config}.lock`
  由 `check_proto_frozen.py --write` 生成并纳入 CI（job `proto-schema-frozen` 现在管 4 份快照）。
- 值编码桥：`include/uvpp/registry/wire_proto.h` + `src/registry/wire_proto.cc`（`kRecordProtoField="v2"`、
  `kRecordProtoMaxBytes=16 KiB`、`EncodeRecordProto`/`DecodeRecordProto`）；
  `include/uvpp/config/wire_proto.h` + `src/config/wire_proto.cc`（`kProtoValuePrefix='\x00'`、
  `EncodeCacheValueProto`/`DecodeCacheValueProto`/`DecodeCacheStampProto`）。两个头各自纳入
  `<uvpp/registry.h>` / `<uvpp/config.h>` 伞头，且整体包在 `#if UVPP_HAS_WIRE_PROTOBUF` 里。
- 构建：`option(UVPP_WIRE_PROTOBUF ... ON)`（`UVPP_PROTOBUF=OFF` 时强制 OFF 并打 STATUS）；
  `cmake/modules/proto.cmake` 增 `UVPP_PROTO_WIRE_SOURCES`（两个 wire 源，仅 `UVPP_PROTOBUF=ON`
  时进 `uvpp`）；`UVPP_HAS_WIRE_PROTOBUF=1/0` 由 `CMakeLists.txt` 的 PROTOBUF 块定义。
- 落地点：`registry::PlanPut()` 在同一 `HSET` 追加 `v2`（双写）；`RedisStore::Get()` 优先 `v2`、
  缺失才回落文本；`RedisConfigCache` 的 2 个写点与 2 个读点改走 `EncodeProjectionValue`/
  `DecodeProjectionValue`/`DecodeProjectionStamp` 三个内部分派函数（公开的
  `EncodeCacheValue`/`DecodeCacheValue` 仍是旧文本契约）。
- 层检查：`registry`/`config` 各登记 `wire_proto` 头、各声明 `proto` 依赖；生成头规则从
  「仅 `proto` 模块」放宽为「声明了 `proto` 依赖的模块 + `proto`」，仍要求 `proto/uvpp/v1/<name>.proto` 存在。
- 测试：`tests/unit/registry/test_registry_wire_proto.cc` 6 项（字段全量往返、IPv6 端点 + 空 internal
  回落、`PlanPut` 双写形状 + 老文本仍可解、缺必填拒绝、坏字节/截断/未知枚举拒绝、超 16 KiB 拒绝）、
  `tests/unit/config/test_config_wire_proto.cc` 6 项（多行 doc 往返 + stamp、空 doc、ns/key 不一致拒绝、
  旧文本/坏字节拒绝（含"只有前缀"→`UV_EPROTO`）、新值交旧解码器只读不懂不崩、超长 doc/key/ns 拒绝）；两文件仅
  `UVPP_WIRE_PROTOBUF=1` 编入。

**与 §6 计划表的偏差（以落地实现为准）**

- **registry 是双写而非"写只写新"**：§5/§6 写"双读单写"，但节点记录一旦只写 `v2`，滚动升级期间老副本
  读到没有 `k=v` 字段的 HASH 会 `UV_EINVAL` 拒解，表现是"节点莫名消失"而不是"读不到新值"。所以过渡期
  在同一个 `HSET` 里两类字段都写（一次 RTT，原子），P6 删旧字段时回归单写。已写进
  `docs/DESIGN.md` v5.80.0 与 `wire_proto.h` 头部注释。
- **config 单写**：投影可重建、TTL 10 min，无需为老副本保鲜；读侧按首字节分派两种都收。新编码失败
  （理论上只有超限）时退回旧文本而不是丢写——丢写会让新鲜文档在 TTL 内读不到，代价比编码不一致更大。
- **`DecodeRecordProto` 解码失败不回落文本**：若 `v2` 在但解不动，直接报错，不尝试旧字段拼装。
  一个坏字段的记录被当成有效记录，比被当成坏数据更危险。
- **`DecodeCacheValueProto` 校验 ns/key 一致性**：值里带了 `ns`/`key` 就必须与 Redis 键一致，
  否则 `UV_EINVAL`（键下挂了别人的文档是数据损坏）。
- **既有断言改造**：`tests/unit/config/test_config.cc` 的 `redis_projection_hit_miss_and_notify`
  原先把投影值钉成 `"1 1 1\n1"` / `"1 2 1\n1"`，现在改走公共解码器比对语义（文档 revision、
  写入时 current revision、doc 内容），两种编码下都成立。`tests/unit/registry/test_registry.cc`
  的 HSET 形状断言（`(argv.size()-2) % 2 == 0`、必带 `epoch`/`exp`）在双写后仍成立，未改。
- **构建验证**：`UVPP_PROTOBUF=ON` + `UVPP_WIRE_PROTOBUF=ON` 树全量构建 + **1204 tests, 0 failed**
  （= 本批前的 1192 + 本批 12）；`UVPP_PROTOBUF=OFF` 默认构型全量重编 + **1267 tests, 0 failed**
  （与 5.79.0 基线逐项持平，本批在 OFF 下零行为变化）。两树都以 `UVPP_OPENSSL_PROVIDER=system`
  配置（5.79.0 起的 vendored OpenSSL submodule 与离线环境无关本批判断）。层检查仍只有既有的 `include/uvpp/transport/quic.h` 1 条违规。

### P3a（v5.83.0，2026-12-30）`pcdn::resource` 值编码

**交付物**

- schema：`proto/uvpp/v1/index.proto`（`enum BlockStatus` 0–5、`enum FileStatus` 0–5、
  `enum ReplicaState` 0–6；`Digest{bytes sha256}`；`U8Value`/`U32Value`/`U64Value` 三档 presence 包装；
  `ReplicaInfo` 13 字段、`BlockEntry` 15 字段、`FileMeta` 12 字段），`LITE_RUNTIME`；
  `proto/lock/index.lock` 纳入 `check_proto_frozen.py`（现 5 份快照）。
- 桥：`include/uvpp/pcdn/resource/wire_proto.h` + `src/pcdn/resource/wire_proto.cc`
  （`kProtoCopyTag = 0x00FF`、`kIndexValueMaxBytes = 4 MiB`、`EncodeBlockEntryProto`/
  `DecodeBlockEntryProto`/`EncodeFileMetaProto`/`DecodeFileMetaProto`/`AppendProtoCopy`/`FindProtoCopy`）；
  头整体包在 `#if UVPP_HAS_WIRE_PROTOBUF` 里，由 `<uvpp/pcdn.h>` 条件纳入。
- 落地点：`src/pcdn/resource/redis_index.cc` 新增 4 个内部 helper —— `BuildBlockValue`/
  `BuildFileMetaValue`（旧 TLV + 追加副本）、`DecodeBlockValue`/`DecodeFileMetaValue`（有副本解副本，
  否则回落旧 TLV）—— 分别替换 `PutBlocks`、`PutFileMeta` 的写值，`DecodeBlockReply`、`GetFileMeta`
  的解值。`EncodeBlockEntry`/`DecodeBlockEntry`/`EncodeFileMeta`/`DecodeFileMeta` 的**公开契约不变**
  （仍是旧 TLV），因此旧解码器在这批里同时充当"读老值"和"读混合值"两条路径。
- 层检查：`scripts/ci/check_layers.py` 的 `DEPENDENCIES["pcdn"]` 增 `proto`；`resource/*.h` 是二级头
  不进 `MODULES` 枚举，无需登记。
- 测试：`tests/unit/pcdn/test_index_wire_proto.cc` 6 项，全部只 `UVPP_WIRE_PROTOBUF=1` 时编入。

**与 §6 计划表的偏差（以落地实现为准）**

- **P3 拆成 P3a（值）与 P3b（控制消息）**。原先一行做两件事，但控制消息体量更大：
  `resource_protocol.{h,cc}` 的 `MessageType` 0x0010–0x0061、`Status` 0–18、20 字节 Header 被
  `data_plane.cc`/`index_service.cc`/`deploy.cc` 三处消费，换信封要同步改这三处与 12 个往返用例。
  值编码是纯存储层、可独立验证，先落地（P3a），控制消息单独一批（P3b）。
- **值编码走"追加 TLV 字段"，不是"换编码"也不是"另起键"**。§5 的目标列只写了"`index.proto` 值消息"，
  没规定怎么和旧值共处。索引值没有 config 那种"首字节必为数字"的空位（旧值首字节恒是 tag 高字节
  `0x00`），单字节前缀分流不可用；一个键存两份则无法保证原子性。最终在旧记录尾部追加
  `tag 0x00FF | len u32_be | BlockEntry`：旧读侧靠 §3.2 规则 1「未知 Tag 跳过」自然读到完整旧记录，
  新读侧先扫 `0x00FF`。**一次写、一个键、一条 TTL**，过渡期每条值多存约一倍；索引在 Redis-only 部署里
  是权威存储，让老副本读不到等于丢数据，这个代价值得。P6 删旧字段后只剩 `0x00FF`（是否改名成正式
  字段号 `0x000F` 留待 P6 定）。
- **`0x00FF` 落在 tag 表空档**：现有 tag 最大 `0x010C`，`0x00FF` 从未被占用，不会撞上旧字段。
- **`FindProtoCopy` 的失败语义分两档**：没找到副本返回 `UV_ENOENT`（调用方回落旧解码，这是正常的
  滚动升级路径）；TLV 帧被截断/长度越界返回 `UV_EPROTO`（值已被破坏，宁可当损坏也不猜成"旧值"，
  否则会把一条坏记录静默解成半条）。
- **presence 用包装消息而不是 proto3 `optional`**：工具链是 protoc 3.12，`optional` 需要
  `--experimental_allow_proto3_optional`，与 CI 的 `protoc` 调用口径冲突。`U8Value`/`U32Value`/`U64Value`
  三个一行包装让"没设"和"设成 0"可区分（`verified=0`、`load=0`、`priority=0` 都是有效值）。
- **写侧自洽检查与旧编码同口径**：`replica_count == replicas.size()`、`index_version == kIndexFormatVersion`、
  块号不越 `BlockLayout::Count()`、`FileMeta` 的 `block_size`/`piece_size` 必须是常量、`block_count`
  必须等于 `Count(total_size)`。这些是调用方错误，新编码一样拒（`UV_EINVAL`），不写进 Redis 让读侧猜。
- **读侧放宽一档拒绝**：副本里 `index_version` 认不出（>1）报 `UV_ENOTSUP` 而不是 `UV_EINVAL`，
  与 P2 的未知枚举口径一致；`block_id` 越界仍 `UV_EINVAL`。

**构建验证**

- `UVPP_PROTOBUF=ON` + `UVPP_WIRE_PROTOBUF=ON`：全量构建 + **1216 tests, 0 failed**（= P2 的 1204 + 上游 v5.81.0 日志路由 6 + 本批 6）。
- `UVPP_PROTOBUF=OFF` 默认构型：全量重编 + **1273 tests, 0 failed**（1267 + 上游 v5.81.0 日志路由 6；本批在 OFF 下零行为变化，
  三个 helper 的 `#else` 分支就是原编码）。
- 层检查：仅既有 `include/uvpp/transport/quic.h` 1 条；头卫哨 270 头。

### P3b（v5.84.0，2026-12-30）资源面控制信封

**交付物**

- `include/uvpp/pcdn/resource/resource_protocol.h`：C++ 接口一字未改，线上换族：
  `uvpp.v1.Envelope{header{wire_version=1, module=MODULE_INDEX, msg_type, request_id, status, flags,
  payload_encoding=0}, payload=<裸字节>}`。`Envelope` 新增 `owned_payload`
  （`std::shared_ptr<const std::string>`）承载解码出的 payload。
- `src/pcdn/resource/resource_protocol.cc`：按 `UVPP_HAS_PROTOBUF` 分两份实现——
  ON 走 `v1::Envelope`（用 `CodedInputStream` 裸解析，不用 `proto::Decode`，因为后者一上来就把
  版本不符报 `UV_ENOTSUP`，而 `PeekHeader` 必须在版本不符时也能交出 header）；OFF 原样保留
  20 字节定长头编解码器。
- 测试 `tests/unit/pcdn/test_resource_protocol.cc`：6 条钉死线上字节的用例按构型分流，
  新增 `envelope_wire_is_uvpp_v1_protobuf_with_raw_payload`、`garbage_prefix_is_rejected`、
  `payload_truncation_is_rejected`；`bad_magic`、`every_truncated_prefix` 仅 OFF 断言。

**与 §6 计划表的偏差（以落地实现为准）**

- **枚举不搬进 `index.proto`，直接按数值直传 `EnvelopeHeader.msg_type` / `.status`**。
  计划表写的是「`MessageType`/`Status` 映射到 `index.proto`」；实际做下来发现两边是同一组
  冻结数值（`0x0010`～`0x0061`、0～18），搬到 proto 里再映射一次等于制造第二份真相，
  还要为它加一套 `check_proto_frozen` 守护。直传后：抓包对照表不变、日志不变、
  网关看不到 `msg_type` 的具体语义也不影响路由（`module=MODULE_INDEX` 已经够）。
- **只做一层信封，不做 `ModulePacket`**。资源面是点对点控制 + 裸负载，没有租户/幂等键需求；
  再套一层会把 4 MiB 上限和 payload 偏移搞复杂。等 P5 signaling / P6 uvppd 真需要 tenant 时再上第二层。
- **`payload` 不再是零拷贝**：protobuf 解析必然拷贝 payload，`Envelope::payload` 改为指向
  `owned_payload`。代价是每次解码多一次 payload 拷贝（`PieceResponse` 最大 4 MiB）；
  收益是控制头与其它服务统一。若要回到零拷贝，只能让调用方直接持有 `v1::Envelope`——
  那是 P6「全仓只剩一套编解码」时再评估的事。
- **`kEnvelopeHeaderBytes` 在 ON 构型取 0**：保留常量名是为了让既有代码（日志里打印"头长度"）
  不改；语义变成"本构型的定长头长度"，protobuf 自然为 0。

**构建验证**

- ON 树（`UVPP_PROTOBUF=ON` + `WIRE=ON`）：**1219 tests, 0 failed**。
- OFF 默认树：**1278 tests, 0 failed**（= 1273 + 本批新增的分流用例在 OFF 侧的变体）。
- 层检查：仍只有既有 `include/uvpp/transport/quic.h` 1 条；头卫哨全绿。

### P4（v5.85.0，2026-12-30）heat + deploy

**交付物**

- schema：`proto/uvpp/v1/deploy.proto`（`enum DeployType` 0–1、`enum DeployErrorCode` 0–11、
  `SourceNode`、`DeployBlockRequest` 11 字段、`DeployBlockResponse` 13 字段）与
  `proto/uvpp/v1/heat.proto`（`enum HeatKind` 1–2、`HeatKey`、`HeatDelta`、`HeatReport`、`HeatShardMeta`）；
  `presence` 包装 `U8Value`/`U32Value`/`U64Value` 从 `index.proto` **上移到 `common.proto`**（三处共用，
  放在某个业务 schema 里会让别的模块被迫 import 它）。锁文件增至 7 份。
- 桥：`include/uvpp/pcdn/resource/deploy_wire_proto.h` + `.cc`（`EncodeDeployRequestProto` /
  `DecodeDeployRequestProto` / `EncodeDeployResponseProto` / `DecodeDeployResponseProto` /
  `AppendDeployProtoCopy`，`kDeployProtoCopyMaxBytes = 64 KiB`）；
  `include/uvpp/pcdn/resource/heat_wire_proto.h` + `.cc`（`EncodeHeatReport` / `DecodeHeatReport` /
  `EncodeShardMetaProto` / `DecodeShardMetaProto`，`kShardMetaProtoField = "v2"`）。三个头由 `<uvpp/pcdn.h>` 条件纳入。
- 落地点：
  - `src/pcdn/resource/deploy.cc`：公开的 `EncodeDeployBlockRequest`/`DecodeDeployBlockRequest`/
    `EncodeDeployBlockResponse`/`DecodeDeployBlockResponse` 变薄壳，走 `BuildRequestValue`/
    `BuildResponseValue`/`DecodeRequestValue`/`DecodeResponseValue`；旧 TLV 编解码器改名 `*Legacy` 留在同文件，
    仍是"读老值"和"读混合值"的实际解码器。
  - `src/pcdn/resource/heat_redis_staging.cc`：`SetMeta` 在同一 `HSET` 里追加 `v2`（双写），
    `Meta()` 先找 `v2` 命中就按 protobuf 解、没命中回落文本字段。
- 测试：`tests/unit/pcdn/test_deploy_heat_wire_proto.cc` 9 项（请求/响应全字段往返、`requested_at`
  presence、混合值里旧字段原样保留且旧解码器仍能解、副本超 64 KiB 不追加、写侧 4 条拒绝、坏字节、
  上报往返与拒绝、分片元数据往返）；`tests/unit/pcdn/test_block_deploy.cc` 的"DeployType=255"用例按构型分流。

**与 §6 计划表的偏差（以落地实现为准）**

- **P4 只做 deploy 请求/响应 + heat 上报/元数据，不碰 `rpc.h` 的 push/pull**。计划表把"push/pull 的
  payload 换成 `Envelope`"也放在 P4，但那是 `rpc.h`（UVR1 帧）的事，与 signaling 共用同一批改动面，
  放到 **P5** 一起做更省一次全量回归；本批把 deploy 的**内容**换了，`rpc` 的**容器**在 P5 换。
- **副本超 64 KiB 时策略是"不追加"而不是"报错"**。旧 TLV 层给单字段 64 KiB / 整包 1 MiB
  （`DeployLimits()`），副本一旦超过 64 KiB，老读侧会判 `field_length_above_limit_is_msgsize` ——
  升级窗口里等于断服务。所以 `AppendDeployProtoCopy` 在超限时原样返回旧值：宁可这一条不带副本
  （老节点照样能读、新节点回落旧码），也不能让对端解析失败。
- **heat 上报是新增编码，不是迁移**。`HeatReport` 之前只存在于进程内（没有字节契约），
  本批给它补上 `EncodeHeatReport`/`DecodeHeatReport`（直接 protobuf 字节，没有旧格式要兼容）。
- **`HeatDelta` 存结构化 `HeatKey` 而不是 key 文本**。文本形（`p:<16hex>:<idx>` / `f:<32hex>`）
  只是 Redis ZSET 的成员表示，线上传结构化字段更省字节也没有解析歧义；两边转换由
  `EncodeHeatKey`/`ParseHeatKey` 负责，proto 不存冗余文本。
- **`ShardMeta.initialized` 不进 protobuf**：它表示"这条 meta 是否真的存在过"，由"读出空 HASH"
  判定；编码里再存一份状态位只会制造两个真相。
- **未知 `DeployType` 在 protobuf 侧报 `UV_ENOTSUP`**（与 registry/index 同一条规则），
  而旧 TLV 侧报 `UV_EINVAL`；两种情况都拒，不降级成默认值。

### P5（v5.87.0，2026-12-30）signaling 外层 + rpc payload

**交付物**

- schema：`proto/uvpp/v1/signaling.proto` 的 `SignalingFrame { protocol_version, ack, flags, body }`——
  只装"统一信封放不下的 signaling 专有头字段"，`body` 仍是原始 varint TLV。锁文件增至 8 份。
- `include/uvpp/signaling/signaling_wire_proto.h` + `src/signaling/signaling_wire_proto.cc`：
  `EncodeSignalingEnvelope`/`DecodeSignalingEnvelope`/`EncodeSignalingEnvelopeBytes` +
  `ToEnvelopeFlags`/`FromEnvelopeFlags`。由 `<uvpp/signaling.h>` 条件纳入。
- `include/uvpp/rpc/rpc_envelope.h` + `src/rpc/rpc_envelope.cc`：
  `SetEnvelopePayload(Frame*, CallEnvelope, body)` / `GetEnvelopePayload(const Frame&)`。
  `CallEnvelope` 带 `module`/`msg_type`/`trace_id`/`seq`/`flags`。由 `<uvpp/rpc.h>` 条件纳入。
  只在 `UVPP_RPC=ON && UVPP_WIRE_PROTOBUF=ON` 时参与构建。
- 测试：`tests/unit/signaling/test_signaling_wire_proto.cc`（8 项）、
  `tests/unit/rpc/test_rpc_envelope.cc`（5 项，仅 rpc + wire 都开时编入）。
- CMake：schema 清单加 `signaling.proto`，`UVPP_PROTO_WIRE_SOURCES` 加两个新 `.cc`；
  `check_layers.py` 给 `signaling`/`rpc` 加 `proto` 依赖、`proto` 模块清单加 `signaling`。

**与 §6 计划表的偏差（以落地实现为准）**

- **signaling 只换外层，不换 TLV 体**。计划表写的 `src/signaling/access_session.cc`（L3 内）暗示要把
  会话内核也切过去；实际做法是把 `signaling::Envelope`（帧头）与 `uvpp.v1.Envelope`（外层）
  用一对纯函数互转，`body` 原样透传。理由：signaling 的 TLV 体有 60+ 个 tag 被 12 个 op 共享，
  整体迁移是 L1 那一批（`Packet`）的事；本轮只需要"对外只有一套信封"这件事成立，
  网关/限流/审计因此不必认识第二套帧格式。所有 S6/S6b 用例因此一条也不需要改。
- **两张 flags 位表逐位映射，不统一位号**。signaling 的 `kReliable=0x01`、`kAckRequested=0x02`、
  `kResponse=0x04`，统一信封是 `kAckRequired=0x01`、`kResponse=0x02`、`kReliable=0x04`——
  位 0 和位 2 的语义正好交叉。两张表都已冻结、`envelope.proto` 的注释写明 bit 含义，
  为了"看起来一致"去改任何一边都是破坏性变更。所以映射表写在头文件里，逐位搬运；
  `kEncrypted=0x10` 在统一信封里没有对应位，`SignalingFrame.flags` 存原始值保真往返。
- **signaling 侧对外层 `msg_type` 宽容，与 P3b 有意不同**。signaling 协议允许业务扩展类型
  （0x80 起），未知类型由上层回 `Status::kUnsupported` 让客户端降级；资源面（P3b）的 `msg_type`
  是闭集，未知即 `UV_ENOTSUP`。只有 `msg_type > 0xFF` 才拒（`Envelope::type` 是 `uint8_t`，超了没法保真）。
- **rpc 的 `method` 字符串保留**。它是 rpc 层的日志/路由坐标（"谁在调谁"），与信封里的
  `module + msg_type` 是两套坐标：前者给人看，后者给协议演进用。删掉它换不来任何字节收益，
  却会让现有 `Client::Call("registry.Lookup")` 的调用点全部改写。
- **`Frame::status` 与 `header.status` 双写**（仅响应帧）。传输层状态位（响应 payload 前 4 字节）
  不动，因为那是 UVR1 的既有契约；信封里镜像一份是为了让业务侧读一处就够。

### P6a（v5.88.0，2026-12-30）旧编码退役 + 文档收尾

**交付物**

- **registry 转单写**（`src/registry/registry.cc` 的 `PlanPut`）：`UVPP_WIRE_PROTOBUF=1` 时 `HSET`
  只写一个 `v2` 字段（`HSET <key> v2 <v1::NodeRecord>`），不再附带 `k=v` 文本字段——§5 的"单写"目标兑现。
  编码失败（理论上只有超限）时退回旧字段，不丢写。**读侧仍双读**（先 `v2`、无则回落文本），
  覆盖升级窗口里还留着旧行的数据；旧读路径按保留期原定 5.90.0 删除（5.90.0 被 log 性能批次占用、5.91.0 交付 S7，顺延到 **5.92.0**）。
  回归单写的代价写在 `CHANGELOG` 的「注意」里：Rolling 升级前所有节点必须已 ≥ 5.80.0
  （否则老副本读到的是本行最后一次双写留下的旧字段快照）。
- **`0x00FF` 定案：改名取消**。P3a 留下的"是否把副本 tag 改名成正式字段号 `0x000F`"的议题结论是**不改**——
  它已经是冻结的线上常量，改名换来的是"看着整齐"，代价是再开一段双读窗口 + 一次全量数据重写。
  只能靠数据迁移决定"何时只留副本"，与 tag 叫什么都无关。写进 `wire_proto.h` 头注释。
- **文档收尾**：新增 [`docs/ARCH-PROTOBUF.md`](ARCH-PROTOBUF.md)——落地总览（schema 总表、每一处"用什么包什么"、
  三条开关矩阵、兼容/退役时间表、例外清单、加消息检查表、未完成项）。文中明确：
  `grep -r "tlv::Writer\|EncodeVarint" src/` 剩余 7 个站点（`core/util/codec`、`core/config`、
  `observability/trace`、`transport/capabilities`、`signaling/*` ×3）**全部在例外表里**，无业务侧命中。
- 测试：`tests/unit/registry/test_registry.cc` 的 `plan_put_and_erase_shapes` 按构型分流；
  `tests/unit/registry/test_registry_wire_proto.cc` 的 `plan_put_dual_writes_…` 改为
  `plan_put_writes_only_v2_from_p6_on`（断言 `HSET` 只有 `v2` 一项 + 旧文本仍可解）。
- `docs/PLAN-PROTOBUF.md` §9 例外清单补上 `util::codec` / `core/config` / `trace` / `capabilities` 四行。

**与 §6 计划表的偏差（以落地实现为准）**

- **P6 拆成 P6a + P6b**。计划表把 `apps/uvppd/` 与旧编码退役放在同一批；但 `apps/uvppd/` 还不存在
  （S8 的活，`PLAN-PCDN-SERVICES.md` 的 G8 未开工），不能为了凑一批去新建一个没有角色实现的空壳。
  所以本轮只交付**退役 + 文档**（P6a，5.88.0），`uvppd` 内部角色调用记作 **P6b**，随 S8 一起做，
  不再另立第二次迁移——schema 与 `Envelope`/`ModulePacket` 已就绪，S8 只需套上。
- **`docs/PROTOBUF.md` 不动**：它是 UVNP v2（P2P 数据面）的冻结契约，不是统一控制面协议层的文档。
  汇总表落在**新建的 `docs/ARCH-PROTOBUF.md`**（"ARCH 一章"）；`docs/PROTOBUF.md` 保持"只讲 UVNP v2"
  这一件事，两者在 ARCH 的 §5 例外表里互相引用。
- **旧读路径不随本批删**：计划表写"保留期一个 MINOR，两个 MINOR 后删除"。registry 旧读（`k=v` 文本）
  与 config 旧读原定留到 5.90.0（顺延到 5.92.0）——删它们会让升级前写入的 Redis 行立刻不可读，需要一次全量数据重写
  作为前置，这属于数据迁移而不是协议层能替它决定的事。
- **index/deploy/heat 的旧字段本轮不删**：它们与副本写在同一个值里（单键单值），删旧字段要等
  数据侧确认全部值都带副本；`0x00FF` 已冻结，这条可以慢慢来，接口不变。

### P6c（v5.89.0，2026-12-30）验收收尾（PLAN §7 四条）

**交付物**

- **跨语言 golden**：`tests/proto_golden/uvpp_v1.golden`（两个 fixture：`Envelope` 最小帧、`SignalingFrame`）、
  `tests/unit/proto/test_proto_golden.cc`（C++ protobuf-lite 解 + 字段断言 + 再序列化逐字节相等）、
  `scripts/ci/check_proto_golden.py`（`protoc --python_out` 到临时目录，遍历 `uvpp/v1/*_pb2.py`
  按类名找消息，`SerializeToString()==raw` + 字段值；需 `PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION=python`
  绕开 protoc 3.12 的 py 输出与 protobuf 7 运行时的不兼容；找不到 protoc/无 protobuf 时打印 SKIP 返回 0）。
  注意 `SignalingFrame` 在 `signalling_pb2` 而不是同名模块——脚本按 `hasattr` 遍历，不按类名推导模块名。
- **冻结检查负例自检**：`check_proto_frozen.py --selftest`（11 例，内嵌一份临时 proto 改坏 N 次，直接调
  `check_one`，走 `tempfile.TemporaryDirectory`，不碰仓库文件）。
- **五条上限**：`tests/unit/proto/test_proto_limits.cc`（proto-only 4 项）+ `tests/unit/pcdn/test_pcdn_proto_limits.cc`
  （pcdn 侧 2 项：deploy 64 KiB+1 → `EMSGSIZE`、heat 4097 条 deltas → `E2BIG`）。
  拆成两个目录的原因：`check_layers.py` 禁止 `proto -> pcdn` 依赖（测试目录也算模块归属）。
- **微基准**：`benchmarks/proto_wire.cc` → `uvpp_bench_proto_wire`（`UVPP_PROTOBUF && UVPP_WIRE_PROTOBUF`
  时注册），测 legacy encode/decode、proto encode/decode、`FindProtoCopy`+`DecodeBlockEntryProto` 三形态，
  1 副本与 8 副本两档。
- **CI**：`proto-schema-frozen` job 追加 `python3 scripts/ci/check_proto_frozen.py --selftest` 与 golden 两步
  （`apt-get install protobuf-compiler` + `pip install protobuf`）。
- CMake：`uvpp_tests` 清单加 golden / limits（`UVPP_PROTOBUF` 下）与 pcdn limits（`UVPP_WIRE_PROTOBUF` 下）；
  benchmark 注册。

**与 §7 验收口径的偏差（以落地实现为准）**

- **性能 ±10% 未达成**（proto decode ~2× legacy，encode ~1.25×）：实测数字与解释见 §7「验收结论 4」。
  同量级、绝对成本 <4 µs，但确实不是 ±10%；不粉饰，CHANGELOG 里也照写。
- **跨语言只落 Python**（计划写 Go/Python 二选一），C++ 服务/Redis 值两路消费由既有用例覆盖。
- **8 层嵌套 / 1e6 步 varint 两条是"口径说明"而非真能构造的拒绝**：v1 schema 最大深度 3、无步数计数器；
  前者断言配置值与伪造深字节不崩，后者靠 4 MiB 帧上限在解析前兜住。
- **CI 的 golden 步骤允许 SKIP**：ubuntu-latest 上 apt-get 到 protoc 3.12 时 python protobuf 版本由 pip 决定，
  版本不匹配风险不应当阻断整个 CI；本地已用 `/tmp/pbprefix/bin/protoc` 3.12.4 + protobuf 7 跑通。

### P6d（v5.92.0，2026-12-30）旧读路径退役（registry / config 只读 protobuf）

**交付物**

- **registry 读侧只认 `v2`**（`src/registry/redis_store.cc` 的 `RedisStore::Get`）：`UVPP_HAS_WIRE_PROTOBUF=1`
  时不再把 HGETALL 拼成 `k=v` 文本走 `DecodeRecord()`，而是交给新拆出来的
  `DecodeStoredRecordFields(span<const string_view>)`（`include/uvpp/registry/wire_proto.h`）。语义：
  空字段序列（键不存在）→ `nullopt`；奇数长度应答 → `UV_EPROTO`；**有字段但没有 `v2`**（5.88.0 前写入、
  未迁移的旧行）→ `UV_EPROTO`；有 `v2` → `DecodeRecordProto`，错误原样带回。
- **registry 写侧同步收口**（`src/registry/registry.cc` 的 `PlanPut`）：WIRE=ON 时编码失败不再回退写
  `k=v` 旧字段（读了没人认），而是写一个空的 `v2` 占位——行与集合成员都在，读时明确报 `UV_EINVAL`，
  比"没有 `v2` → 旧行 `UV_EPROTO`"更能指向真正的坏记录。
- **config 投影读侧只认 `0x00` 前缀**（`src/config/redis_cache.cc`）：`DecodeProjectionValue()` 在 WIRE=ON 时
  对无前缀的旧文本值直接回 `UV_EPROTO`（`RedisConfigCache::Get` 把解码失败当未命中：删键、回源、回填），
  `DecodeProjectionStamp()` 对旧文本值回 `nullopt`（同样判未命中）。`EncodeProjectionValue()` 改为
  `Result<std::string>`：新编码失败返回错误、调用方跳过这次投影写，不再退回写旧文本（旧文本没人认，
  写进去等于脏缓存）。公开的 `EncodeCacheValue`/`DecodeCacheValue` 旧文本契约保留给 OFF 构型。
- **兼容**：`UVPP_WIRE_PROTOBUF=OFF` / `UVPP_PROTOBUF=OFF` 构型完全不变（仍写/读旧文本），
  `src/registry/wire_proto.{h,cc}` 与 `src/config/redis_cache.cc` 的 WIRE 分支整体不编入。
- **测试**：`tests/unit/registry/test_registry_wire_proto.cc` 新增 `stored_record_fields_only_accept_v2_from_5_92`
  （空序列 nullopt / 混合行认 `v2` / 只有旧字段 → `UV_EPROTO` / 畸形奇数 → `UV_EPROTO` / 空 `v2` → `UV_EINVAL` /
  超限记录 `PlanPut` 也只写空 `v2`）；`tests/unit/config/test_config.cc` 的 `redis_projection_hit_miss_and_notify`
  种子改为按构型编码（`SeedProjection`），并加 WIRE=ON 专属断言：旧文本投影被忽略、回源后回填成新编码。

**口径与偏差**

- **未迁移旧行的错误码取 `UV_EPROTO`**（而非 `UV_ENOENT`）：行存在但内容不再是可识别格式，属数据损坏/未迁移；
  `ENOENT` 留作"键真的不存在"（`nullopt`）。升级前置条件写进 CHANGELOG「注意」：滚动升级前必须完成
  registry / config 投影的全量重写（≥ 5.80.0 写入的行已带 `v2` / `0x00`），否则旧行读出来就是 `UV_EPROTO`。
- **`RedisStore` 本体未在 ON 树直接编译**：`src/registry/redis_store.cc` 只在 `UVPP_REDIS=ON` 时编译，
  本机两棵验证树均为 `UVPP_REDIS=OFF`；因此把读策略拆成无条件编译的 `DecodeStoredRecordFields()` 并在 ON 树
  用单测钉死，`RedisStore::Get` 只剩"收集 field/value → 调它"的一层薄壳。
- **index / deploy / heat 的旧字段副本本批未动**：它们仍是"单键单值内的双写/双读"，退役需数据迁移确认，
  见 §6 与 `docs/ARCH-PROTOBUF.md` §4。本批只退 registry/config 两个"整值双读"的旧读路径（原计划 5.90.0，
  被 log 性能批次占用顺延至 5.92.0）。

### 依赖治理（v5.94.0，2026-12-30）Protobuf 加入 submodule

- **submodule**：新增 `third_party/protobuf`（`protocolbuffers/protobuf`，tag `v21.12`，commit `f0dc78d7e6e331b8c6bb2d5283e06aa26883ca7c`；最后一个不带 abseil 依赖的 3.x 系列，提供 `libprotobuf-lite` + `protoc`）。
- **provider 开关**：`UVPP_PROTOBUF_PROVIDER=auto|vendored|system`（默认 `auto`）。`auto` 在有 submodule 且非交叉编译时走 `vendored`，否则回退 `system`（`find_package(Protobuf)`，`-DProtobuf_*` 显式前缀保持兼容）；`vendored` 用 `add_subdirectory` 树内构建（`protobuf_BUILD_TESTS/CONFORMANCE/EXAMPLES/INSTALL=OFF`、静态、`WITH_ZLIB=OFF`、`MSVC_STATIC_RUNTIME=OFF`），同树构建 `protobuf::protoc`。
- **交叉编译**：Android/iOS 等交叉构型下 `vendored` 只编目标 `libprotobuf-lite`，`protoc` 必须用宿主机可执行文件：`-DUVPP_PROTOC_EXECUTABLE=/path/to/host/protoc`（缺失直接报错，不猜测）。
- **安装导出**：vendored 构型把 `libprotobuf-lite` 收进 `uvpp-targets`（导出为 `uvpp::libprotobuf-lite`）并随 `uvpp` 安装到同一前缀（含 `google/protobuf` 头）；`uvpp-config.cmake` 在此构型下不再 `find_dependency(Protobuf)`。`system` 构型保持原行为。
- **JSON 现状**：本版时仓库没有第三方 JSON 依赖——`integrations/json_scan`、`pb`、`snappy` 为自研零依赖实现（见 `PLAN-INTEGRATIONS.md`）；v5.95.0 已将 `json_scan` 切换到 simdjson submodule（见下）。
- **其余依赖全部 submodule 化**：SQLite / SQLCipher / KCP 也改为 submodule（`third_party/sqlite3`、`third_party/sqlcipher`、`third_party/kcp`），分别固定在本仓库的 `deps/sqlite3`、`deps/sqlcipher`、`deps/kcp` 分支（`shallow = true`）：上游 `sqlite/sqlite`、`sqlcipher/sqlcipher` 不提交 amalgamation 且其 autotools/Tcl 构建不适合跨平台，KCP 为 uvpp 64 位 conv 修改版。当时 `third_party/` 下所有目录都是 git submodule（libuv、zlib-ng、openssl、picoquic、picotls、ngtcp2、postgresql、protobuf、kcp、sqlite3、sqlcipher）；其中 kcp/sqlite3/sqlcipher 已于 v5.95.0 还原为普通源文件（见下）。
- **验证**：OFF 构型全量测试 + 系统 Protobuf 构型 + vendored Protobuf 构型（`build-protobuf-vendor`）全量构建与测试；安装导出配置生成通过。


**v5.95.0 修订（2026-12-30）**：v5.94.0 把 SQLite / SQLCipher / KCP 改为主仓库 `deps/*` 分支 submodule 的做法已回退。
三者恢复为 `third_party/{sqlite3,sqlcipher,kcp}` 下的普通源文件（官方 amalgamation / uvpp KCP 64 位 conv 补丁版），
`.gitmodules` 删除这 3 项后保留 8 个既有上游依赖（libuv、zlib-ng、openssl、picoquic、picotls、ngtcp2、postgresql、protobuf），加上同批新增的 simdjson 共 9 个 submodule；
Protobuf 21.12 的 submodule 与 `UVPP_PROTOBUF_PROVIDER` 机制保持不变。同期新增 `third_party/simdjson`（v5.6.0）submodule，`UVPP_INTEGRATIONS` 的 JSON 解析/定位改由 simdjson 驱动（不再宣称 JSON 零第三方依赖）。
