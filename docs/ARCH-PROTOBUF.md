# ARCH-PROTOBUF：uvpp 统一控制面协议层（落地总览）

> 状态：**P1–P6a + P6c 验收收尾 + P6d 旧读退役 + 信令对外协议层 L1 + 依赖 submodule 化已落地**（v5.78.0 → v5.94.0；P6b 随 S8）。本文是"现在到底是什么样"的汇总，不写"打算怎么做"；
> 计划、逐批落地记录与"与计划的偏差"见 [`PLAN-PROTOBUF.md`](PLAN-PROTOBUF.md)，逐接口签名见
> [`API-REFERENCE.md`](API-REFERENCE.md) 的「统一协议层」系列小节。
>
> 一句话：**一条 schema 树（`proto/uvpp/v1/`）、一个包（`uvpp.v1`）、一条外层信封（`Envelope`）、
> 一套上限、一份冻结锁**；所有 PCDN 后端服务与信令控制面共用它，P2P 数据面与标准协议不动。

---

## 0. 一页纸

```
proto/uvpp/v1/                      protoc (LITE_RUNTIME)        运行时（C++）
┌──────────────────────┐            ┌──────────────────┐        ┌───────────────────────────┐
│ common.proto         │  ──┐       │  *.pb.h / .pb.cc │        │ uvpp::proto                │
│ envelope.proto       │    │       │  → build/proto_gen│   ──▶  │   Encode / Decode / 上限   │
│ registry.proto       │    ├─────▶ │  安装到 include/  │        │   MessageRegistry          │
│ config.proto         │    │       │  uvpp/v1/         │        └───────────────────────────┘
│ index.proto          │    │       └──────────────────┘                    │
│ deploy.proto         │    │                                               │ 各模块的 wire bridge
│ heat.proto           │    │                                               ▼
│ signaling.proto      │  ──┘       proto/lock/*.lock  ←  check_proto_frozen.py
└──────────────────────┘
```

五条不变量

1. **一条外层信封**：`uvpp.v1.Envelope{ EnvelopeHeader, payload }`。`module` 决定 payload 归谁，
   `msg_type` 是模块内编号，`wire_version`/`payload_encoding` 不认识就 `UV_ENOTSUP`（fail closed）。
2. **值编码与消息编码分开**：Redis / PG 里存的是业务消息本身（`NodeRecord`/`ConfigEntry`/`BlockEntry`…），
   不套信封；线上传的消息才套信封。
3. **同一份 schema 跨消费方**：C++ 服务、Redis 值、其他语言用 `protoc` 生成的代码读的是同一段字节。
4. **两张构型共存**：`UVPP_PROTOBUF=OFF` 时一行 protobuf 代码都不编，库与旧编码完全一致（开关矩阵见 §3）。
5. **字段号冻结**：删字段 / 改类型 / 复用枚举值被 `scripts/ci/check_proto_frozen.py` 挡住（`proto/lock/` 10 份：uvpp.v1 八份 + 信令/租户对外协议各一份）。

---

## 1. schema 总表

| 文件 | 消息 / 枚举 | 用途 | 接线点（实现） | 批次 |
| --- | --- | --- | --- | --- |
| `common.proto` | `Empty`、`Error`、`Digest`、`Endpoint`、`U8Value`/`U32Value`/`U64Value` | 公共值类型；`*Value` 是 proto3 下的 presence 包装（protoc 3.12 没有 `optional`） | 所有 schema `import` | P1 / P3a（`*Value` 上移）/ P4 |
| `envelope.proto` | `enum Module`、`EnvelopeHeader`、`Envelope`、`ModuleHeader`、`ModulePacket` | 外层信封（L1）与模块包（L2） | `uvpp::proto`（`envelope.h`） | P1 |
| `registry.proto` | `enum NodeRole`、`enum NodeStatus`、`NodeLoad`、`NodeInfo`、`NodeRecord` | S1 节点记录（Redis HASH 的 `v2` 字段） | `registry::EncodeRecordProto`/`DecodeRecordProto` | P2 |
| `config.proto` | `ConfigEntry`、`ConfigCacheValue` | S2 配置条目与缓存投影 | `config::EncodeCacheValueProto` 等 | P2 |
| `index.proto` | `enum BlockStatus`、`FileStatus`、`ReplicaState`、`ReplicaInfo`、`BlockEntry`、`FileMeta` | S3 资源索引值（Redis STRING 尾部 `0x00FF` 副本） | `pcdn::resource::EncodeBlockEntryProto` 等 | P3a |
| `deploy.proto` | `enum DeployType`、`DeployErrorCode`、`SourceNode`、`DeployBlockRequest`、`DeployBlockResponse` | S5 部署请求/响应（值尾部 `0x00FF` 副本） | `pcdn::resource::EncodeDeployRequestProto` 等 | P4 |
| `heat.proto` | `enum HeatKind`、`HeatKey`、`HeatDelta`、`HeatReport`、`HeatShardMeta` | S4 热度上报 + 分片元数据（HASH 的 `v2` 字段） | `pcdn::heat::EncodeHeatReport`、`EncodeShardMetaProto` | P4 |
| `signaling.proto` | `SignalingFrame{ protocol_version, ack, flags, body }` | 信令对外帧里统一信封放不下的那部分（TLV 体原样） | `signaling::EncodeSignalingEnvelope` 等 | P5 |

生成头在 `build/proto_gen/uvpp/v1/*.pb.h`（安装后 `include/uvpp/v1/`），`#include <uvpp/v1/envelope.pb.h>`；
schema 清单与生成规则在 `cmake/modules/proto.cmake`。

---

## 2. 每一处"用什么包什么"

| 走线 | 外层 | 内层 | 备注 |
| --- | --- | --- | --- |
| 资源面控制消息（`resource_protocol.h`） | `Envelope(module=MODULE_INDEX)` | payload = 业务消息或**裸 piece 字节** | 只一层信封，不套 `ModulePacket`；`MessageType`/`Status` 按数值直传 `msg_type`/`status`；`PeekHeader` 对 `wire_version` 宽容（要先读到头才能回同版本 `kUnsupported`） |
| 部署请求/响应（`deploy.h`） | 资源面 `Envelope` | 旧 TLV 字段 + `0x00FF` 副本 | 副本 > 64 KiB 不追加（旧层单字段上限），老读侧不会判超限 |
| 信令对外帧（`signaling.h`） | `Envelope(module=MODULE_SIGNALING)` | `SignalingFrame{…, body}`，`body` 仍是 varint TLV | `type`→`msg_type`；两张 flags 表逐位映射（位号交叉，不统一）；未知 `msg_type` 保留（≤0xFF）交给上层回 `kUnsupported` |
| rpc 帧（`rpc.h`，UVR1） | 24 B UVR1 头不动 | `payload` = `Envelope` | `method` 字符串保留（日志/路由坐标）；响应帧 `Frame::status` 镜像进 `header.status` |
| Redis 值（registry / config / index / heat 元数据） | 无信封 | 业务消息 | 双写过渡 + 双读（见 §4） |

`ModulePacket`（L2：租户 / `msg_name` / `client_msg_id` / `ext`）目前**没有被任何服务使用**——
它是给 P6 之后需要租户隔离与幂等键的服务预留的一层，本次（P5）明确没有提前套上。

---

## 3. 开关矩阵（三条构型）

| 开关 | 默认 | 打开后发生什么 | 关闭时 |
| --- | --- | --- | --- |
| `UVPP_PROTOBUF` | OFF | 按 `UVPP_PROTOBUF_PROVIDER`（`auto\|vendored\|system`）取 protobuf-lite + protoc：默认 `auto` 在非交叉编译时用 `third_party/protobuf` submodule 树内构建（21.12），交叉编译用 `UVPP_PROTOC_EXECUTABLE` 宿主机 protoc；生成 `*.pb.*`；编 `uvpp::proto`（`envelope.cc`/`registry.cc`）；`UVPP_HAS_PROTOBUF=1`；链 `protobuf::libprotobuf-lite`（PUBLIC）；`<uvpp/proto.h>` 非空；vendored 构型安装时 `libprotobuf-lite` 随 `uvpp-targets` 导出并一并安装 protobuf 头 | 不找依赖、不编任何源；`UVPP_HAS_PROTOBUF=0` |
| `UVPP_WIRE_PROTOBUF` | 跟随 | 启用各模块的 wire bridge（`UVPP_PROTO_WIRE_SOURCES`：registry/config/index/deploy/heat/signaling/rpc）；`UVPP_HAS_WIRE_PROTOBUF=1`；写侧新编码、读侧双读 | 各 bridge 编译成空 TU；值编码与线格式回到旧实现 |
| `UVPP_RPC` | OFF | rpc 模块参与构建；`UVPP_WIRE_PROTOBUF=1` 时 `rpc_envelope.cc` 一并编入 | rpc 模块不存在 |

三棵验证树：`build`（默认 OFF：OFF/OFF）、`build-proto`（ON + WIRE + RPC）。
用例数（v5.92.0）：ON 1267（全过）、OFF 1290（全过）（`UVPP_WIRE_PROTOBUF` 相关用例只在 ON 编入）。
验收手段：`scripts/ci/check_proto_frozen.py`（10 schema 冻结）、`--selftest`（11 负例）、`scripts/ci/check_proto_golden.py`（6 fixture 跨语言：uvpp.v1 2 + 信令/租户 4）、`tests/unit/proto/test_proto_{golden,limits}.cc`、`tests/unit/pcdn/test_pcdn_proto_limits.cc`、`benchmarks/proto_wire.cc`。

---

## 4. 兼容手段与退役时间表

| 数据 | 写 | 读 | 旧路径何时删 |
| --- | --- | --- | --- |
| `registry` 节点记录 | **5.88.0 起单写 `v2`**（5.80.0–5.87.x 双写） | **5.92.0 起只认 `v2`**（`DecodeStoredRecordFields`）：无 `v2` 旧行 → `UV_EPROTO` | 旧读 5.92.0 已删 |
| `config` 缓存投影 | 单写 protobuf（5.92.0 起编码失败跳过投影写，不回退旧文本） | **5.92.0 起只认 `0x00` 前缀**；旧文本值判未命中回源 | 旧读 5.92.0 已删 |
| `index` 块/文件值 | 旧 TLV 字段 + `0x00FF` protobuf 副本（双写） | 先 `0x00FF`，无则旧 TLV | 副本名冻结，只留副本待数据迁移 |
| `deploy` 请求/响应 | 旧 TLV 字段 + `0x00FF` 副本（>64 KiB 不追加） | 先 `0x00FF`，无则旧 TLV | 同上 |
| `heat` 分片元数据 | 文本字段 `t60/t300/t3600/top/rollup` + `v2` | 先 `v2`，无则文本 | 同上 |
| `heat` 上报 | `HeatReport` protobuf（**新增编码**，旧层无字节契约） | 同一份 | — |
| 信令 `body` | varint TLV（**没换**） | 原样 | 归 L1（`SignalingPacket`） |
| rpc `payload` | `Envelope`（`Payload` 约定） | `proto::Decode` | 无旧编码要删（原为 opaque） |

"双读"两档失败语义统一：**有 `v2` 但解不动 → 报错，不回落**（把坏的当旧的凑出个值，比报错更危险）。

---

## 5. 例外清单（明确不换的，写清理由）

| 站点 | 为什么保留旧编码 |
| --- | --- |
| `src/core/util/codec.cc` 的 `EncodeVarint` | 这是底层原语本身（`util::codec`），`uvpp::proto` 建在它上面，自己不能依赖自己 |
| `src/core/config.cc`（配置快照 `tlv::Writer`） | `core` 层不能依赖 `proto`（层次方向：`proto` 依赖 `core`）；快照是进程内/本机缓存，不跨服务 |
| `src/observability/trace.cc`（trace 上下文 `tlv::Writer`） | 传播头要小、无 schema，且观测层不应为了传播多引一个协议依赖 |
| `src/transport/capabilities.cc`（能力协商 TLV） | 在握手/协商期就要能解，且要和 `UVPP_PROTOBUF=OFF` 的库互通；换编码等于换传输协议 |
| `src/signaling/*` 的 varint TLV 体 | 60+ tag 被 12 个 op 共享；整体迁移是 L1（`SignalingPacket`）那一批，P5 只换外层信封 |
| `p2p_wire.h` / `p2p_signaling_wire.h`（UVNP v2） | 冻结契约 + 每秒数万包的热路径（见 `docs/PROTOBUF.md`） |
| P2P 数据面（客户端/SDK 互连） | 走 `util::codec` 自定义二进制：定长优先、零拷贝视图（`PLAN-PROTOBUF` §11） |
| STUN/TURN/ICE、TLS、HTTP、WS 帧、QUIC、KCP 头、Redis RESP、PG wire、piece 负载 | 标准协议 / 分帧 / 裸负载；统一层只在"其内部业务负载"上生效 |
| core/config 的文本行格式、traceparent 等标准头 | 标准格式 |

结论：`grep -r "tlv::Writer\|EncodeVarint" src/` 剩 7 个文件，**全部在例外表里**，无业务侧命中。

---

## 6. 加一条消息 / 加一个模块的检查表

1. 在对应的 `proto/uvpp/v1/<name>.proto` **追加**字段（新字段号，不复用旧号；`reserved` 标记废弃字段）；
2. `python3 scripts/ci/check_proto_frozen.py --write` 刷新 `proto/lock/<name>.lock`（**改字段号会在这里报错**）；
3. 需要新 schema 文件时：`cmake/modules/proto.cmake` 的 `UVPP_PROTO_SCHEMA_FILES` 追加一行；
4. 写桥（`<mod>/wire_proto.{h,cc}`）按 `#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF` 包住，
   并加进 `UVPP_PROTO_WIRE_SOURCES`；
5. 若模块首次引入生成头：`scripts/ci/check_layers.py` 给该模块的 `DEPENDENCIES` 加 `"proto"`；
6. 上限走 `uvpp::proto` 的同一把尺子（整包 ≤4 MiB、字符串 ≤64 KiB、repeated ≤4096、嵌套 ≤8、map ≤256）；
7. 测试放进 `UVPP_WIRE_PROTOBUF=1` 才编入的清单（`CMakeLists.txt` 的 `UVPP_PROTOBUF` 分支）。

---

## 7. 未完成 / 留给后续

- **`uvppd` 内部角色调用（原 P6 的后半）**：`apps/uvppd/` 还没建（S8 的活），本轮记作 **P6b**，
  等 `apps/uvppd` 起来后按同一层 `Envelope` 接线，不再另立"第二次迁移"。
- **L1 `SignalingPacket`**：信令 TLV 体整体迁移（tag ↔ 字段）与 `signaling.proto` 合并，归 `PLAN-SIGNALING.md` §14。
- **旧读路径删除 ✅ 5.92.0（P6d）**：registry/config 的旧文本读路径原定 5.90.0 删除；5.90.0 被 log 性能批次占用、5.91.0 交付 S7，顺延到 5.92.0 已落地（见 §4 与 `PLAN-PROTOBUF.md` §12「P6d」）。
- **`ModulePacket`（L2）**：目前没有消费者；需要租户/幂等键的服务上线时再套，schema 已就绪。

### 信令对外协议层（L1，v5.93.0）

任务书 §10 的对外两层协议在 `proto/signaling/v1/signaling.proto`（`uvpp.signaling.v1`）与
`proto/tenant/v1/tenant.proto`（`uvpp.tenant.v1`）两份规范源里冻结（锁文件
`proto/lock/signaling_v1_signaling.lock` / `proto/lock/tenant_v1_tenant.lock`，冻结 schema 总数 10），
C++ 运行时是手写 proto3 wire 实现 `include/uvpp/signaling/signaling_wire.h`
（namespace `uvpp::signaling::wire`，不依赖 libprotobuf/protoc，OFF 构型也编译）。

- 消息：`SignalingHeader`/`SignalingPacket` + Handshake/Register/Heartbeat/Endpoint/MigrateNotify/
  KickNotify/ConfigPush/Ack/Error/PushDeliver 共 17 个（含 `TenantHeader`/`TenantPacket`），各有
  `EncodeX`/`DecodeX`；未知字段按原字节保留；枚举数值照任务书冻结表；`CheckPacketVersion()` 判
  `version==1 && payload_encoding==0`，否则回 `kProtocolVersionUnsupported`。
- 分帧：TLS/TCP 4 字节大端长度前缀（`FrameDecoder` 处理半包/粘包/非法长度）、WSS 一帧一包、
  QUIC 一 stream 一包；`EncodeFramedPacket`/`DecodeWssFrame`/`DecodeQuicStreamFrame`。
- 上限：单帧 ≤ 1 MiB、string ≤ 64 KiB、repeated ≤ 4096、map ≤ 256、嵌套 ≤ 8；超限 `UV_EMSGSIZE`，
  畸形 `UV_EPROTO`。
- 校验：`tests/proto_golden/signaling_v1.golden`（4 fixture，C++ 手写实现 + python protoc 双向校验，
  由 `scripts/ci/check_proto_golden.py` 跨三根 schema 目录跑，现共 6 fixture）。

既有 `uvpp.v1.Envelope` ↔ 旧帧的映射（P5 `signaling_wire_proto.h`）保持不变；L1 是新的对外线格式，
两者在 L2/L3 的 Access 接入层汇合。
