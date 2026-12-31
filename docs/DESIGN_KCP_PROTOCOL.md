# KCP CONV64 协议与实现说明

对应计划：`docs/PLAN-CONV64.md`。实现入口：`include/uvpp/transport/kcp_wire.h`（29B 线格式）、`kcp_frame.h`（帧/AEAD）、
`kcp_conv.h`（conv64 分配器）、`kcp_handshake.h`（控制帧与协商）、`kcp_session.h`（路径验证与 demux），
实现分别位于 `src/transport/kcp_wire.cc`、`kcp_frame.cc`、`kcp_conv.cc`、`kcp_handshake.cc`、`kcp_session.cc`；
测试：`tests/unit/transport/test_kcp_protocol.cc`、`test_kcp_protocol_conn.cc`、`test_kcp_migration.cc`。

## 1. 线格式

### 1.1 29 字节统一数据头

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9
+-------------------------------+-----+-----+-----+-----------+
|            conv64             |ctrl | cmd | frg |    wnd    |
+-------------------------------+-----+-----+-----+-----+-----+
|               ts              |              sn             |
+-------------------------------+-----------------------------+
|              una              |             len             |
+-------------------------------+-----------------------------+
```

小端序。`ctrl` 的 bit5..4 是 `keyphase`（0..3），其余位保留且发送必须为 0、接收侧非 0 直接判 malformed。

```text
明文： header(29) | payload(len)
密文： header(29) | AEAD(key[phase], nonce=sn, AAD=header||src||dst, plaintext=payload) | tag(16)
```

- `len` 只统计明文载荷长度，不包含 16 字节 AEAD tag。
- AAD 规范：`29B 线头 || endpoint(src) || endpoint(dst)`；endpoint 编码为
  `family(1: 4/6) | addr bytes(4/16) | port(2 LE)`。
- 保留 v1 的 4 字节 session tag 完全删除；密文只靠 AEAD，明文只靠 conv 匹配。
- 各 conv 世代不混跑：独立端口/socket，禁止读头猜版本；`KcpDemux` 对 `<29B` 的非控制帧直接
  `short_packet` 丢弃，不会把 24B/32B 旧帧当 29B 帧。

### 1.2 控制帧（PING/PONG/CONFIRM/PATH）

```text
"UVK2"(4) | ver=1(1) | cmd(1) | len(2 LE) | payload(len)
```

- `PING 0xC1` / `PONG 0xC2` payload：`half_conv(4 LE) | nonce(8 LE) | pub_len(2 LE) | pub(pub_len)`。
- `CONFIRM 0xC3` payload：`conv64(8 LE) | data`。
- `PATH_CHALLENGE 0xC4` / `PATH_RESPONSE 0xC5` payload：`conv64(8) | nonce(8)`（随机 64 位挑战值）。
- 控制帧固定上限 512 字节载荷；未知 `cmd` 结构合法但由 demux 归入 `control_unknown` 丢弃。

## 2. conv64 分配器

节点两套独立分配器：发起方用 high 32，响应方用 low 32，各自维护全局活跃集合
`high_set/low_set`（不是按 peer 分表）。

```text
seed = CSPRNG32()            # 节点启动/重建时一次；失败 fail closed
next = seed; used = 0
allocate():
  if used >= 2^32: reseed()  # CSPRNG 失败 -> 错误，不返回候选值
  loop:
    next += 1 (uint32 wrap)
    used += 1
    if next in active: dup_on_alloc++; continue
    active.insert(next); return next
release(x): active.erase(x)   # 幂等；半开会话超时/会话销毁移除自己那一半
```

- 依赖平台 CSPRNG：`uvpp::RandomBytes()` 最终走 libuv 的 `uv_random`（`getrandom`、
  `BCryptGenRandom`、`arc4random_buf` 等）；禁止 time/rand/PID 降级。
- `KcpConvHalfAllocator::CreateWithSeed(seed, source, capacity)` 仅用于测试确定性复现和缩小
  reseed 边界；生产使用默认 `capacity=2^32`。

## 3. 协商时序

```text
A                                           B
|-- PING(conv_hi, nonce, pub_A) ----------->|
|   (已在 high_set 占位)                     | Sweep 过期 -> 队列上限 -> 单源 5s 限速
|                                           | (conv_hi,nonce) 幂等命中? 否则 AllocateLow()
|<-- PONG(conv_lo, nonce, pub_B) -----------| 写 half_open + 10s 超时
|-- CONFIRM / 首包密文 -------------------->| MarkEstablished(conv)
|                                           | 移除 half_open 记录（low 半位保留到会话销毁）
```

- 幂等映射 `(conv_hi, nonce) -> conv_lo` TTL 10s，重传不得二次消耗低位空间。
- 单源 PING 最多 1 次 / 5s；全局 pending 上限默认 4096；超限/限速/CSPRNG 失败均静默丢弃。
- HALF_OPEN 10s 未确认由 `Sweep()` 回收并 `ReleaseLow()`；`MarkEstablished()` 之后 low 半位
  仍属于已建立会话，直到上层销毁会话调用 `ReleaseLow/ReleaseConv`。

## 4. 收包与认证顺序（`KcpDemux::OnDatagram`）

1. 非控制帧且 `len < 29`：`short_packet++` 丢弃。
2. 以 `UVK2` magic 识别控制帧：PING 交协商回调；PATH_RESPONSE 进入对应会话路径验证并回写
   当前路径；PATH_CHALLENGE 回显 PATH_RESPONSE；未知 cmd 计入 `control_unknown`。
3. 数据帧按首 8 字节 conv64 查表；查不到 -> `conv_unknown++`（控制 PING 不走此计数器）。
4. 校验 dst 与 session.local 一致；密文会话必须先 `DecodeKcpFrame` 完成 AEAD 验证：
   失败只累加 `aead_fail` 与按源 `AuthFailureCount(src)`，不触碰路径、序列窗口、RTT 或 KCP 输入。
5. 验证通过后才更新路径候选、触发 PATH_CHALLENGE、调用输入回调 `InputCallback(conv, payload)`。
   明文从新地址进入时，若 `plain_auto_migrate=false` 直接 `plaintext_migration_refused` 丢弃；
   仅内网白名单显式开启后才接受并进入路径验证。

## 5. 路径验证与迁移

- 仅验证通过的路径成为 `current_path`；`PATH_CHALLENGE` 的随机 nonce 由 `PATH_RESPONSE`
  原样返回，匹配且未超时（1s）才切换。
- 每会话最多 4 个候选路径，每路径 5s 最多 1 次挑战，超时 1s、最多 3 次重试、30s 老化淘汰。
- 未验证路径发送字节数 ≤ 3 × 已收字节；超出时 `amplification_denied++` 且不发挑战。
- 迁移时 conv 永不改变；旧路径接收窗可通过 `old_path_retain`（默认 0，上层可按 2×RTT 配置）。
- 密文伪造包在 AEAD 阶段被拦截，不会触发挑战或路径切换；明文伪造包只创建候选路径，不能
  直接改变 `current_path`。

## 6. 指标与测试映射

| 计划计数器 | 实现 |
| --- | --- |
| `conv_unknown` | `KcpSessionStats::conv_unknown` |
| `conv_dup_on_alloc` / `conv_reseed` | `KcpConvStats`；`KcpDemux::SetConvSpace` 聚合 |
| `csprng_fail` | 分配器 / 协商器统计；demux 聚合时累加 |
| `aead_fail[src]` | `KcpSessionStats::aead_fail` + `AuthFailureCount(src)` |
| `ping_rate_limited` / 队列溢出 | `KcpNegotiatorStats`；demux `SetNegotiator` 聚合限速 |
| `path_challenge_ok/fail` | `KcpPathStats` / `KcpSessionStats` |
| `half_open_timeout` | `KcpNegotiatorStats`；demux 聚合 |

测试覆盖：29B 布局/保留位、明文/密文帧与 AAD 绑定、tag 不计 len、控制帧畸形、分配器失败
fail closed/自增/碰撞/reseed 边界（容量注入）/8 线程 120 万活跃无重复、PING/PONG 幂等与限速
与队列上限与半开超时、路径挑战限速/超时/伪造/放大/候选淘汰/30s 老化、demux 认证先于状态、
明文默认拒绝新地址、未知 conv 与未知控制帧分类。

## 7. 当前边界（v4.17 最终形态）：唯一 64 位 conv

用户明确决定「KCP 只保留 64 位 conv 实现和接口」后，v4.17 放弃双栈与 32 位回退，
全链路只存在一种 KCP 线格式：

- **唯一内核**：`third_party/kcp/ikcp.{h,c}` 实现 29B 小端统一头与 `IUINT64 conv`；
  `ctrl` 仅允许 bit5..4（keyphase），其余保留位非 0 时 `ikcp_input` 返回 `-4`；
  `mtu` 定义为完整明文帧上限，MSS = `mtu - 29`；密文调用需在 MSS 外预留 16B AEAD tag。
- **`KcpConn` / `KcpOptions`**：`conv` 为 `uint64_t`；`KcpConn::Create` 校验 conv/参数；
  `KcpConn` 输出回调把内核批次按 `29 + len` 切分为单帧数据报（上层拿到即是一条完整
  KCP 帧），错误映射 `-1/-3/-4 -> UV_EPROTO`、`-2 -> UV_EINVAL`。v4.16 曾尝试的
  `KcpV2Conn` 独立类与 `ikcp_v2.*` 副本已删除，`KcpConn` 本身即 64 位 conv 数据面。
- **`KcpStream` / `KcpListener`**：`KcpOptions::conv` / `KcpStream::conv()` 为 `uint64_t`；
  `Dial` 用 `RandomUInt64` 生成非零 conv64（失败 fail closed），`Adopt` 保留调用方 conv；
  会话头 29B、FIN 12B（`conv64 + "uvpp"`）；`KcpListener` 按前 8 字节 conv64 查表；
  旧 `DialNegotiated` / `AttachConvNegotiator` / `AttachConvRegistry` 入口删除。
- **`KcpMigrationState`**：`KcpMigrationContext::conv` 为 `uint64_t`；外层明文 tag 头 12B
  （`conv64 + tag32`，tag 位于偏移 8，内层 KCP 位于 12），密文信封头 16B
  （`conv64 + "UVKE" + ver + flags + rsvd`），AAD 追加 LE64 conv，`ParseKcpHeader` 从偏移 17
  读 `sn`，最小数据报 29B；AEAD 密文认证迁移与显式 PlainTag（默认关、公网禁用）保留。
- **P2P KCP / FEC / 协商**：`KcpHub` 会话表与 `P2pKcpOptions::conv` 为 `uint64_t`，
  `UFEC` 分片头 28B（`conv64 + "UFEC" + ver + flags + rsvd + group_id + shard_index +
  data_shards + parity_shards + sealed_len`，AAD 绑定 LE64 conv）；`Commit::conv` /
  `TransportRouterOptions::kcp_conv` / Protobuf commit `conv` 均为 64 位（二进制 envelope
  用 `AppendU64/U64`，varint 不再限制 `0xFFFFFFFF`）。`P2pKcpOptions::registry` 与
  `KcpSessionRegistry` 已删除。
- **认证接口复用**：`KcpAuthProvider` 从迁移模块抽到 `include/uvpp/kcp_auth.h`，由帧/迁移与 `p2p_crypto` 共用；`KcpDemux::FrameInputCallback` 接收
  `(uint64_t conv, const KcpWireHeader&, span<const uint8_t>)` 并优先于字节级回调。
- **裁剪**：`UVPP_KCP=OFF` 关闭全部 KCP，9 个 `kcp_*.h` 的声明与实现一并消失（`#if UVPP_HAS_KCP` 整体包住，误用是编译错误，不是运行时 `UV_ENOTSUP`）；`UVPP_KCP_CONV_MIGRATION=OFF` 关闭协商/迁移核心及依赖它的 P2P KCP 集成，剩余 KCP 传输仍为 64 位 conv，不存在回退到
  32 位或 v1 的构建分支。
- **验证**：`test_kcp`、`test_kcp_migration`、`test_kcp_protocol`、`test_kcp_protocol_conn`
  （新增 5 项：单帧 29B、64 位 conv 回环、丢包重传、AEAD demux 篡改不触内核、认证源迁移
  保持 conv）及 `p2p_kcp`/`p2p_transport` 等 KCP 匹配项共 60 项全绿；`build/uvpp_tests`
  全量回归与四平台交叉编译结果见 CHANGELOG v4.17.0。

## 8. 与 v4.16 首波的差异

v4.16 交付的是协议核心 + 独立 demux/协商/迁移状态机，并把 ikcp 24B 内核替换与
`KcpStream`/P2P 接线留待后续；v4.17 不再保留 v1 端口，直接完成内核替换、流/监听器/
P2P 全链路 64 位化并删除旧 32 位协商 API。因此 v4.16 的 "v1 保持不动" 描述已被本节取代。
