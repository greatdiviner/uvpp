# UVNP v2 线格式契约（内置 proto3 子集）

本文件与 [`uvnp_v2.proto`](uvnp_v2.proto) 是 `src/p2p_wire.cc` / `src/p2p_signaling_wire.cc`
的冻结契约说明。uvpp 不依赖
libprotobuf 或 protoc；实现只包含 proto3 wire 的受控子集：varint、fixed32/fixed64、
length-delimited 与未知字段跳过。线类型 group（3/4）、字段号 0、越界/溢出 varint 一律拒绝。
每个长度、嵌套、varint 与集合数量都有硬上限，超限返回 `UV_E2BIG`，畸形/截断返回 `UV_EINVAL`，
未知版本/未知非零 flags/未知 critical 字段返回 `UV_ENOTSUP`。

## 1. 公共 20 字节头（非 Protobuf）

| 偏移 | 大小 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | 4 | magic | ASCII `"UVNP"` |
| 4 | 1 | version | `1` = v4.06 TLV；`2` = 固定二进制 / Protobuf |
| 5 | 1 | type | v2：`0x01` Binder、`0x02` Probe、`0x03` P2P Negotiate、`0x04` KCP、`0x05` QUIC、`0x20..0x3F` 信令；v1 沿用 `P2pMessageType` |
| 6 | 2 | flags | v2：Protobuf/Critical/Response/Nomination/Relay/Trickle/Authenticated；v1 沿用 `kP2pMsgFlag*` |
| 8 | 8 | session_id | 网络序 |
| 16 | 4 | body_len | 网络序；必须与数据报剩余长度完全相等 |

按 `version` 分派：v1 只接受 v4.06 的 1..6 类型；v2 Binder/Probe 拒绝 `kUvnpFlagProtobuf`，
Negotiate 与信令必须带 `kUvnpFlagProtobuf`。

## 2. 固定结构报文

- **TYPE_BINDER**：整包 24..64B，body 恰好 24B：`txid(8) challenge(8) priority(4) nonce(4)`；
  请求/响应由 `kUvnpFlagResponse` 区分（未知非零 flags 仍 fail closed）；不是 Protobuf，
  当前版本不携带尾部 MAC，认证依赖后续路径密钥阶段（v4.08）与签名报文。
- **TYPE_PROBE_PING / PONG**：固定 40B body：`path_id(4) txid(8) challenge(8) priority(4)
  ttl_ms(4) seq(4) payload_len(2) reserved(2) sent_ms(4)`，后接 `payload_len` 字节不透明填充，
  可选尾部 16B `k_path` MAC（`kUvnpFlagAuthenticated`）。整包硬上限 1200B，默认 76B 固定开销
  （20 头 + 40 body + 16 MAC）；Pong 原样回显 Ping 的 payload，满足 `Pong <= Ping + 64B`。
  MAC 覆盖最终包去掉尾部 16B 的全部字节（含已置位的 Authenticated 标志）。

## 3. Protobuf 信封与消息

- 外层：`TYPE_P2P_NEGOTIATE`，`flags` 至少带 `kUvnpFlagProtobuf`，整包 ≤1200B。
- `NegotiateEnvelope` 的 oneof 字段 `1..6` 对应 Offer / Answer / CandidateSignal / Select /
  Commit / Abort。必须且只能出现一个已识别成员；未知字段在非 critical 时跳过，critical 时
  `UV_ENOTSUP`；出现两个已识别成员返回 `UV_EINVAL`。
- 字段编号、类型见 `uvnp_v2.proto`。`Answer.flags` 为字段 10、TLV blob 为字段 11；
  其余消息 flags=11、TLV blob=12（Offer 的 TLV blob=13、version=14）。`flags` 只允许
  `kP2pMsgKnownFlags` 位，未知位 `UV_ENOTSUP`；`version` 只允许 1/2。
- `Capability` 在规划字段 1..7 之外附加 8=`transport`、9=`security`，保证逐项无损往返；
  解码优先读取扩展，缺失时才由位掩码推断。
- `extra_tlvs` 是 v1 TLV 列表的规范二进制 blob（`u16 count + (u16 id, u16 flags, u16 len,
  value)` 按 `(id, flags, value)` 排序），使 v1/v2 扩展语义一致。critical TLV 在编码与解码
  两端均 `UV_ENOTSUP`，可选未知 TLV 原样透传。

## 4. 上限

| 项 | 上限 | 超限 |
| --- | --- | --- |
| 公共头 | 20B | 截断 `UV_EINVAL` |
| Binder | 总长 24..64B，body 固定 24B | `UV_EINVAL` |
| Probe | 总长 ≤1200B，payload ≤1124B | payload 超限 `UV_E2BIG` |
| P2P Negotiate | 总长 ≤1200B | `UV_E2BIG` |
| 信令（预留 `0x20..0x3F`） | body ≤4096B | `UV_E2BIG` |
| UDP 数据报 | ≤65507B | `UV_E2BIG` |
| 单个 Protobuf 消息 | ≤16MiB 且受外层 1200B 约束 | `UV_E2BIG` |
| 候选 / 能力 / ID 列表 | 32 / 8 / 32 | `UV_E2BIG` |
| key_share / peer_id / ticket / reason | 256 / 256 / 2048 / 2048B | `UV_E2BIG` |

## 5. 双版本兼容

v4.06 的 `EncodeP2p*`/`DecodeP2pMessage`/`PeekP2pMessageType` 仍只处理 v1 TLV，保持既有
调用方与 9 个 `p2p_negotiate` 用例语义不变；v4.07 新入口 `EncodeUvnpNegotiationPacket`/
`DecodeUvnpNegotiationPacket`/`PeekUvnpNegotiationType` 同时理解 v1/v2，v2 编码默认走
`version=2` + Protobuf。`UVPP_P2P_PROTOBUF_WIRE=OFF` 时不提供 v2 编码器，解码保持 v1。


## 6. 信令消息与分片（v4.08）

信令通道（QUIC-TLS/TCP-TLS 竞速胜出的流）上承载 `SignalingMessage`，外层仍是 20B UVNP v2
公共头，`type` 为 `kSignalingFirst=0x20` / `kSignalingLast=0x21`，`flags` 必须带
`kUvnpFlagProtobuf`。单条信令推荐 ≤4096B，`kUvnpMaxSignalingBytes=4096` 为单包 body 硬上限；
更大的消息用 `SignalingEnvelope` 分片：

| 消息 | 字段 | 说明 |
| --- | --- | --- |
| `SignalingEnvelope` | `1 message_id` / `2 fragment_index` / `3 fragment_count` / `4 chunk` | `message_id != 0`，`fragment_index < fragment_count`，`chunk` 使整包 ≤4096B |
| `SignalingMessage` | `1 kind` / `2 session_id` / `3 peer_id` / `4 token` / `5 candidate` / `6 extra_tlvs` / `7 payload` / `8 resource_id` | `kind` 1..9：identity/token/candidate/schedule/resource_index/error/keepalive/mode_switch/mode_switch_ack（8/9 的 payload 为 22B 固定二进制 `P2pModeSwitchMessage`，见 `p2p_transport.h`）；`session_id != 0`；`kind=candidate` 必须带 `candidate` |

- 单条消息总长硬上限 `kP2pSignalingMaxMessageBytes=1MiB`，默认分片载荷 3500B，最多
  `kP2pSignalingMaxFragments=256` 片；`peer_id`/`token`/`resource_id`/`payload` 各 ≤2048B，
  `extra_tlvs` 仍走第 3 节规范 TLV blob，critical 未知字段编码/解码两端 `UV_ENOTSUP`。
- 接收端 `P2pSignalingReassembler(max_message_bytes=1MiB, max_fragments=256, max_pending=64)`
  按 `(session_id, message_id)` 有界重组：要求片元类型（First/单包/Last 与 flags）一致且
  `fragment_count` 恒定，重复片元拒绝、乱序允许、越界/截断/未知关键字段 fail closed；不同
  `(session_id, message_id)` 的 pending 数超限返回 `UV_E2BIG`，超出内存预算同样拒绝。
- `kSignalingFirst + kSignalingLast` 可表示未分片的单包；只有 First 时等待 Last 追加，只有
  Last 时要求已有 First 会话。重组成功后交付完整 `SignalingMessage` payload，不从信令通道
  传输 PCDN 业务数据。
