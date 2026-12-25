# PLAN-CONV64：KCP 会话标识扩展到 64 位并移除 tag 字段

> 实施状态（v4.17.0，最终形态）：按用户决定「KCP 只保留 64 位 conv 实现和接口」，v1 / 32 位 conv 路径已从代码库彻底删除，不再采用 §1.4 的 v1/v2 双 socket 灰度共存。vendored `third_party/kcp/ikcp.{h,c}` 唯一实现 29B 统一头 + `IUINT64 conv`；`KcpConn`/`KcpOptions`、`KcpStream`/`KcpListener`、`KcpMigrationState` 外层头与 AEAD AAD、`p2p::Socket` 会话表、`P2pKcpHub`/`UFEC`（28B 头）、`P2pCommit::conv`/`TransportRouterOptions::kcp_conv` 全部为 `uint64_t`。删除旧 32 位协商模块 `kcp_conv.{h,cc}` 与 `KcpConvNegotiator`/`KcpSessionRegistry`/`DialNegotiated`/`AttachConvNegotiator`/`AttachConvRegistry`，协商统一走 `KcpV2Negotiator`/`KcpV2ConvSpace`。`KcpAuthProvider` 抽到 `include/uvpp/kcp_auth.h` 供 v2 与 P2P 共用。保留的 §1.4 仅作历史设计记录，以本状态为准；实现细节见 `docs/DESIGN_KCP_V2.md`。


实现规范。目标读者：实现 Agent / 编码人员。版本：v1.0 适用：uvpp 传输层 KCP 通道（v2 帧）本文所有"必须/禁止"均为硬约束，不可按实现习惯调整。

## 0. 决策摘要（先读这一节）

|项|决定|
|-|-|
|conv 宽度|32 → 64 位。高 32 位由发起方生成，低 32 位由响应方生成|
|生成方式|节点启动时取一次 CSPRNG 32 位随机种子，之后每次自增 1；分配前在本节点全部活跃会话的对应半位集合中查重，冲突则继续自增|
|tag 字段|整体删除。明文、密文都不再有 4 字节 tag|
|认证|密文态由 AEAD 的 16 字节 tag 承担（保持现状，本次不改算法）；明文态无认证|
|连接迁移|两种模式判定逻辑相同：conv 匹配即可认定同一会话并进入迁移流程；密文态额外要求 AEAD 解密认证通过|
|conv 在迁移中|永不改变|
|线上版本区分|不靠包头探测（conv 全随机，首字节无判别力），v1 走独立 socket / 端口|

删除 tag 的理由：conv 扩展到 64 位后，明文态的误撞概率已由 conv 自身的 (n/2^{64}) 覆盖，tag 原有的"防误撞"职责被完整吸收；密文态的认证本就在 AEAD，4 字节 header tag 只是冗余。

## 1. 帧格式（v2）

### 1.1 单一帧，明文密文共用布局

偏移  0        8        9        10       11       13       17       21       25       29
      +--------+--------+--------+--------+--------+--------+--------+--------+--------+
      | conv64 |  ctrl  |  cmd   |  frg   |  wnd   |   ts   |   sn   |  una   |  len   |
      +--------+--------+--------+--------+--------+--------+--------+--------+--------+
      |<---------------------- 29 字节统一头（明文 AAD 范围）--------------------->|
      |                                  payload (len 字节)                          |


|字段|长度|说明|
|-|-|-|
|conv|8|uint64，小端。`(high32 << 32)|
|ctrl|1|bit7-6 保留(0)；bit5-4 keyphase(0-3)；bit3-0 保留(0)|
|cmd|1|沿用 KCP 命令字（81/82/83/84），控制帧另定义（见 §4）|
|frg|1|分片号|
|wnd|2|接收窗口|
|ts|4|时间戳|
|sn|4|序列号|
|una|4|确认号|
|len|4|载荷长度|

- 头部从 24 字节变为 29 字节（conv +4、ctrl +1）。
- 字节序沿用 KCP 原生小端，不得混用网络序。
- ctrl 的 keyphase 用于密钥代次选择，每包必读，解密前必须先按它选密钥。


### 1.2 密文态

- payload = AEAD(key[phase], nonce=sn, AAD=29 字节头 || 源地址:端口 || 目的地址:端口, plaintext)。
- AEAD tag（16 字节）追加在 payload 之后，不计入 len。
- AAD 必须包含地址，这是迁移完成后的路径绑定，不可省略。


### 1.3 明文态

- payload 原样，无 AEAD，无 tag。
- 仅允许在可信内网 / 调试 / 灰度使用，配置项必须显式开启，默认关闭。


### 1.4 v1 共存（历史方案，v4.17 已废弃）

> 注意：最终决定只保留 64 位 conv，不做 v1/v2 双栈；本章仅保留为历史权衡记录。

- v1 帧（conv32 + tag32 + ...）与本格式不做线上混跑。
- 灰度方式：同一进程监听两个 socket（v1 端口、v2 端口），或按对端配置强制协议版本。
- 禁止通过读取包头字节猜测版本：conv 全随机，首字节任何值都可能出现。


## 2. conv 分配

### 2.1 角色与半位

|角色|负责的半位|集合名|
|-|-|-|
|发起方（PING 发送侧）|高 32 位|high_set|
|响应方（PONG 发送侧）|低 32 位|low_set|

一个节点可能同时是两种角色，因此两套分配器、两个集合并存，各自独立。

### 2.2 分配器状态

struct ConvAllocator {
    uint64_t next;          // 内部计数器，初始 = seed
    uint32_t seed;          // 本轮种子
    uint64_t used;          // 本轮已分配次数
    std::mutex mu;          // 保护 next/used 与集合的一致性
    ConvSet*  set;          // 指向 high_set 或 low_set（全局，非按 peer）
};


### 2.3 算法（必须严格按此顺序）

uint32_t ConvAllocator::allocate() {
    std::lock_guard lk(mu);
    for (;;) {
        if (used >= (1ull << 32)) reseed();      // 走完一轮，重抽种子
        uint32_t v = (uint32_t)next;
        next++; used++;
        if (!set->contains(v)) {                 // 全局活跃集查重
            set->insert(v);
            return v;
        }
        // 命中说明处于 wrap/重抽后的复用窗口，继续自增即可
    }
}


要点：

1. 1. 查重范围是本节点全部活跃会话的对应半位，不是"与某个 peer 的会话"——conv 是整个 socket 的全局命名空间，查重表必须全局。
2. 插入必须与返回在同一临界区内完成，否则两个线程可能拿到同一个值。
3. 半开会话必须立即插入集合（发起方在发出 PING 之前、响应方在发出 PONG 之前），不能等握手完成。
4. 会话销毁时从集合移除自己那一半的值；不需要"归还"给计数器，计数器只前进不回头。
5. 一轮 \(2^{32}\) 次分配后 reseed()：seed = csprng32(); next = seed; used = 0;。重抽后可能立刻与在用量冲突，靠循环里继续自增解决。


### 2.4 为什么要"自增 + 查重"而不是每会话独立随机

- 纯随机会有生日碰撞：本节点 65536 个活跃会话时，重复概率就过半。
- 自增 + 只查活跃集，使一个值被复用的间隔恒为 \(2^{32}\) 次分配（1000 新会话/秒 → 50 天），天然形成极长的隔离窗口，无需任何 quarantine 逻辑。


### 2.5 种子生成（整个方案的强度全押在这里）

uint32_t csprng32();   // 必须由下列之一实现，失败则返回错误


|平台|推荐 API|
|-|-|
|Linux|getrandom(&v, 4, 0)，失败回退 read("/dev/urandom")|
|Windows|BCryptGenRandom(NULL, buf, 4, BCRYPT_USE_SYSTEM_PREFERRED_RNG)，或 SystemFunction036|
|macOS / iOS|arc4random_buf / SecRandomCopyBytes|
|Android|getrandom（API 28+），否则 /dev/urandom|

禁止事项（违反即引入系统性失效）：

- ❌ 用 time(NULL)、clock()、gettimeofday() 派生的种子。
- ❌ 用 rand() / srand(time) / std::default_random_engine。
- ❌ 用 PID、机器 ID、MAC 地址、启动序号混时间。
- ❌ 在 CSPRNG 失败时"降级到弱随机"。必须 fail closed：取不到种子就拒绝新建会话并记错误日志。


为什么这条这么硬：种子差 d 的两个节点，其值集合分别是 {s, s+n} 与 {s+d, s+d+n}；只要 (d < n)（n 为本节点会话数），两个集合必然大面积重叠。用秒级时间种子时，同批部署、相隔几小时启动的两台机器，各自的几千个会话值会几乎重合，(2^{-32}) 直接塌成接近 1。

## 3. 会话唯一性（正确性论证，实现时用于自检）

设响应方 B 的低 32 位在其全部活跃会话中唯一，发起方 A 的高 32 位同理。

|场景|结果|
|-|-|
|B 的客户端 C 发往 B 的包|C 的低 32 位在 B 的活跃集中唯一指向 C 自身的会话 → 正确路由，无碰撞机会|
|A 的客户端发往 B 的包|其高位在 A 侧唯一，指向 A ↔ 该节点的会话；在 B 侧需低位撞上（\(n_B/2^{32}\)）且高位撞上（\(2^{-32}\)）|
|与本节点无关的第三方包|\(n_B/2^{64}\)|
|B 自身表内两会话|低 32 位唯一 → conv 必然不同，无内部冲突|

结论：本节点表内不存在 conv 冲突（由构造保证）；跨节点的误撞概率为 (n/2^{64})。

n=1e4、λ=1e5 pps 时约 (5.4\times10^{-11})/s，即 587 年一次。

这套性质成立的前提只有两条：种子是密码学随机、查重是全局的。实现自检时先验证这两条。

## 4. 协商流程

### 4.1 消息

|消息|cmd|载荷|
|-|-|-|
|PING|0xC1|`ver(1)|
|PONG|0xC2|`ver(1)|
|CONFIRM|0xC3|首包加密数据（或空 + 认证）|

PING/PONG 是控制帧，不套用 §1 的 29 字节数据头，字段布局按上表固定解析。

### 4.2 时序

A                                          B
|-- PING(conv_hi, nonce, pub_A) ----------->|
|   (发出前已把 conv_hi 插入 high_set)        |  限速检查
|                                           |  conv_lo = low_alloc(); 插入 low_set
|                                           |  建会话 conv=(hi|lo)，状态 HALF_OPEN
|<-- PONG(conv_lo, nonce, pub_B) -----------|
|  建会话 conv=(hi|lo)，派生子密钥            |
|-- CONFIRM / 首包数据 -------------------->|
|                                           |  置 ESTABLISHED


### 4.3 硬性要求

1. 1. 幂等：B 必须缓存 (conv_hi, ping_nonce) → conv_lo，有效期 10 秒。重复 PING 必须返回同一个 conv_lo，不得重新分配——否则丢包重传会持续消耗低位空间。
2. 限速：单源地址 PING ≤ 1 次 / 5 秒；全局 PING 队列有界（如 4096），溢出直接丢弃。
3. 超时回收：HALF_OPEN 超时（建议 10 秒）后销毁会话，并从对应集合移除半位。
4. 不分配即不回复：限速命中、队列满、CSPRNG 失败，一律静默丢弃，不回任何错误包。


## 5. 收包与 demux

void on_udp_packet(buf, len, src, dst) {
    if (len < 29) { drop(); return; }

    uint64_t conv = rd64(buf);
    Session* s = table.find(conv);

    if (!s) {
        if (is_control(buf) && cmd(buf) == PING) enqueue_negotiation(buf, src);
        else count_unknown_conv();
        return;
    }

    if (s->ciphertext) {
        // 必须先认证，再触碰任何状态
        if (!aead_verify(s, buf, len, src, dst)) {
            count_auth_fail(src);
            return;
        }
    }

    // 到这里才允许更新会话状态
    if (!same_path(s->current_path, src)) path_candidate_hint(s, src);
    ikcp_input(s, payload(buf), payload_len(buf));
}


禁止：在 aead_verify 之前调用 ikcp_input，或在此之前更新 sn 窗口 / RTT / wnd。否则认证失败也已被计入统计，状态被污染。

## 6. 连接迁移（明文 / 密文统一判定）

### 6.1 三层，逐层推进

|层|明文态|密文态|
|-|-|-|
|① 判定层：认定"是同一会话"|conv 匹配|conv 匹配 且 AEAD 解密认证通过|
|② 验证层：确认"该路径可达且非伪造"|PATH_CHALLENGE / RESPONSE|同左（主要用于解除 anti-amplification）|
|③ 切换层：更新 current_path，发送转向新地址|挑战通过后|挑战通过后|

### 6.2 说明

- conv 在迁移全程不改变，这是本方案与旧方案最关键的区别。旧方案迁移要重协商 conv，必然丢在途包；现在不需要。
- 判定层完全按"conv 匹配即进入迁移"的要求实现；密文态多一道 AEAD 认证。
- 验证层必须保留，理由：
  - 明文态没有认证，任何知道 conv 的人都能发一个包。若"conv 匹配即切换发送方向"，一个伪造包就能把会话切到攻击者地址（黑洞或中间人）。
  - 未验证地址上发送数据存在 反射放大 风险。
  - 因此验证层不是"额外的安全措施"，而是切换的前置条件；它不改变"conv 匹配即可进入迁移流程"的语义。


### 6.3 参数

|项|值|
|-|-|
|候选路径表容量|每会话 ≤ 4 条|
|挑战发起间隔|每路径 ≥ 5 秒 1 次|
|挑战超时 / 重试|1 秒 / 3 次，超限丢弃候选|
|未验证路径发送上限|≤ 3 × 该路径已收到字节数（anti-amplification）|
|候选路径老化|30 秒无包则移除|
|迁移完成后|旧路径保留 2×RTT 的接收窗口，之后不再接收|

### 6.4 密文态的特殊约束

- AAD 含源/目的地址，因此换路径的包必须用新地址重新计算 AEAD——这也正是"认证通过即说明对方确实从该地址发出"的原因。
- 认证失败的包不得计入路径候选（否则定向攻击者可以用无效包刷候选表）。


## 7. 参数总表

|参数|建议值|备注|
|-|-|-|
|conv 宽度|64 bit|高 32：发起方；低 32：响应方|
|头部长度|29 B|明文密文一致|
|种子|CSPRNG 32 bit|启动一次 + 每 wrap 一次|
|复用间隔|\(2^{32}\) 次分配|自增的天然隔离|
|keyphase|2 bit，4 代并行|ctrl[5:4]|
|密钥轮换|min(\(2^{31}\) 包, 24 h)|必须严格小于 sn 回绕周期|
|老代次宽限|max(2×RTT, 3×保活周期)|期内两代均可解|
|PING 限速|1 次 / 5 s / 源地址|全局队列 4096|
|HALF_OPEN 超时|10 s|超时移出集合|
|PING 幂等窗口|10 s|(conv_hi, nonce) → conv_lo|
|候选路径|≤ 4 条 / 会话|挑战间隔 5 s|

## 8. 对 KCP 内核的改动

|位置|改动|
|-|-|
|ikcpcb::conv|IUINT32 → uint64_t|
|ikcp_create(conv, user)|参数类型同步|
|头部编解码|4 字节 conv → 8 字节；新增 1 字节 ctrl；偏移整体后移|
|IKCP_OVERHEAD|24 → 29|
|ikcp_input|不变（会话已由上层 demux 定位）|
|sn / una / wnd / ts|不变|
|拥塞控制 / 重传 / FEC|不变|

注意事项：

- 仓库内所有 conv 相关的日志格式化（%u → %llu / PRIu64）必须同步。
- 第三方工具、抓包 dissector 需同步更新，否则解析错位。
- 不做 header 版本探测；v1 走另一个 socket。


## 9. 数据结构

struct NodeConvSpace {          // 每节点一份（不是每 socket，除非显式分片）
    ConvAllocator high;         // 发起时用
    ConvAllocator low;          // 响应时用
    ConvSet       high_set;     // 活跃高 32 位
    ConvSet       low_set;      // 活跃低 32 位
};

struct Session {
    uint64_t conv;
    Role     role;              // INITIATOR / RESPONDER
    State    state;             // HALF_OPEN / ESTABLISHED / DRAINING
    Path     current;           // {sockaddr, validated}
    Path     candidates[4];
    KeySet   keys[4];           // 按 keyphase
    // KCP 内核对象...
};


- 若采用"每 socket 一线程"的模型，分配器可退化为无锁（但集合仍须全局）。
- 若多线程共享一个 socket，allocate() 的 mutex 是必需的，不可用 lock-free 近似替代。


## 10. 可观测性（计数器）

|计数器|用途|
|-|-|
|conv_unknown|陌生 conv，正常噪声，仅统计|
|conv_dup_on_alloc|分配时命中活跃集（只在 wrap/重抽后出现），>0 说明即将 wrap|
|conv_reseed|重抽种子次数|
|csprng_fail|必须告警，说明节点无法建立新会话|
|aead_fail[src]|认证失败，按源地址聚合|
|ping_rate_limited|协商限速命中|
|path_challenge_ok / fail|迁移健康度|
|half_open_timeout|协商超时|

conv_dup_on_alloc 与 csprng_fail 是这套设计的"心脏监护"，必须进监控告警，不能只打日志。

## 11. 测试矩阵

|类别|用例|
|-|-|
|分配器|单线程连续分配 \(10^7\) 次，无重复|
|分配器|8 线程并发分配 \(10^7\) 次，无重复、无丢值|
|分配器|强制 used = 2^32 - 1 触发 reseed，验证不崩溃且不与活跃值冲突|
|分配器|注入固定种子，验证序列可复现（仅测试用）|
|种子|mock CSPRNG 返回固定值 → 断言启动被拒绝（fail closed）|
|协商|PING 重传 5 次，断言只分配一个 conv_lo|
|协商|限速命中时静默丢弃，不回包|
|协商|HALF_OPEN 超时后集合已清理（用 high_set.size() 断言）|
|误撞（模拟）|构造第三方包携带碰撞 conv，断言：明文态不进入会话、密文态 AEAD 失败丢弃|
|迁移|明文：Wi-Fi → 4G 切换，conv 不变，在途包不丢|
|迁移|密文：同上 + 地址进 AAD，换源地址的伪造包认证失败|
|迁移|明文：伪造包触发迁移尝试，断言被挑战层拦下、限速生效|
|迁移|NAT 重绑定（仅端口变）|
|放大|未验证路径发送量不超过 3× 接收量|
|认证顺序|构造只坏 AEAD 的包，断言 sn 窗口/RTT 未被更新|
|互操作|v1 与 v2 双 socket 并行，互不干扰|
|性能|1e6 pps 收包，29 字节头，无锁竞争热点；allocate() P99 < 1 µs|
|内存|1e5 活跃会话，high_set + low_set + table 增量 < 20 MB|

## 12. 禁止事项汇总

1. 1. ❌ 用时间 / PID / rand() 做种子；CSPRNG 失败时降级。
2. ❌ 按 peer 分表查重（会让两个会话共享同一半位）。
3. ❌ 查重只覆盖 ESTABLISHED，漏掉 HALF_OPEN 与宽限期会话。
4. ❌ 在 allocate() 里"先返回后插入"。
5. ❌ 在 AEAD 认证通过之前调用 ikcp_input 或更新任何会话状态。
6. ❌ 迁移时重协商 conv。
7. ❌ 在明文态跳过路径挑战，直接用"conv 匹配"切换发送方向。
8. ❌ 靠读包头猜测 v1/v2 版本。
9. ❌ 把 keyphase 轮换周期设到 sn 回绕之后。
10. ❌ 在 AAD 中省略源/目的地址。


## 13. 已评估并放弃的方案（ADR，供评审）

|方案|结论|理由|
|-|-|-|
|conv32 + 4B 会话随机 tag（明文）|放弃|conv64 后误撞已到 \(n/2^{64}\)，tag 职责重复；且多一层字段语义与一条易错的校验路径|
|conv32 + 4B keyed MAC（密文）|放弃|AEAD 已提供 \(2^{-128}\) 认证；4 字节 MAC 若作为安全边界仅 \(2^{-32}\)，单独不可用；若要作预过滤，per-IP 令牌桶更便宜|
|conv 每会话独立全随机|放弃|有生日碰撞（65536 会话时约 50%）；自增+查重给出 \(2^{32}\) 的复用间隔，更稳|
|conv 扩展到 128 位|放弃|\(2^{-64}\) 已是"物理上不会发生"，再加宽度只增头部开销|
|迁移时重协商 conv|放弃|在途包必然丢失；现在 conv 冻结即可迁移|
|包内版本位（首字节探测）|放弃|conv 全随机，首字节无判别力；改用独立 socket 灰度|

## 14. 验收标准

1. 1. 全部测试矩阵通过，--parallel 2 在 2 核机器上串行执行通过。
2. 编译 0 warning；ASan / TSan 无报告（重点看分配器并发与 demux 状态触碰顺序）。
3. 1e6 pps 压测：无丢包异常、allocate() P99 < 1 µs、单核占用有量化数据。
4. 迁移用例：Wi-Fi/4G 切换、NAT 重绑定、伪造包三种场景的抓包证据齐全。
5. 监控面板包含 §10 全部计数器，csprng_fail 与 conv_dup_on_alloc 已接入告警。
6. 文档产出：帧格式图、分配流程图、迁移状态机图各一张，与本规范一致。
