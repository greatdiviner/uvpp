# uvpp HTTP/1.1 · HTTPS · WebSocket · WSS 最终验收报告

- 版本：uvpp **v5.5.5**（`include/uvpp/version.h`）
- 代码提交：`838d0b4`（含本报告的提交见文末「提交记录」）
- 任务书：<https://feishu.doubao.com/docx/LlaGdyeRto7d7YxJj5ocjgBOnrb>
- 审计计划：`docs/PLAN-HTTP-WS-TLS-AUDIT.md`（§10～§16 为逐轮记录）
- 明细矩阵：`docs/audits/http-ws/2026-12-25/matrix.md`（319 行，逐条含原始证据）
- 原始结果：`docs/audits/http-ws/2026-12-25/results.json`（机器可读，`run_audit.py` 直出）
- 最终结论：**L1 有条件通过**（Linux x86_64 服务端/客户端口径）；Windows / Android / iOS 无本轮运行证据，不得对外声明覆盖

---

## 1. 审计范围与版本

| 项 | 值 |
|---|---|
| 被测对象 | uvpp（libuv 的 C++23 协程封装）HTTP/1.1 · HTTPS · WebSocket · WSS 全部公共接口 |
| 版本 | v5.5.5（`UVPP_VERSION_MAJOR/MINOR/PATCH = 5/5/5`） |
| 提交 | `838d0b4`（审计文档）+ `e12bbf1`（3-D 库修复） |
| 任务书条目 | 196 个唯一条目编号（H 111 / X 22 / W 60 / T 27 / S 30 / R 26 / IOP 31 次出现，去重 196） |
| 执行记录 | `results.json` 319 条：P0 **66** 条、P1 **120** 条、INFO **133** 条（其中 132 条为 `@https` 重放） |

覆盖映射说明（任务书编号 → 执行记录）：196 个编号中 183 个在 `results.json` 中有独立记录；其余 13 个按同源证据映射，不新增 PASS 行：

| 编号 | 处置 | 证据 |
|---|---|---|
| H-35 Expect:100-continue（客户端） | 同源覆盖 | H-43/H-44 的 100-continue 往返；互操作方 Apache/Go/Node 的 `interim=True` 记录（IOP-02/03/04） |
| H-36 Content-Encoding | 同源覆盖 | H-57 压缩协商 + `Vary` 断言；`br` 不在 `ContentCodec` 枚举，不会声明 |
| H-37 Upgrade → 101 | 同源覆盖 | W 组全部握手用例（W-01…W-09）+ IOP-09 浏览器 101 |
| H-38 absolute-form | **阶段 4 补测** | 裸发 `GET http://127.0.0.1:PORT/ HTTP/1.1` → `200 OK`（支持） |
| H-39 `OPTIONS *` | **阶段 4 补测** | 裸发 `OPTIONS * HTTP/1.1` → `404 Not Found`（明确拒绝，非静默误解析；任务书要求「支持或明确 400/501」，404 属明确答复，差异已记入 §10） |
| H-40 CONNECT | **阶段 4 补测** | 裸发 `CONNECT example.com:443` → `405 Method Not Allowed`（符合「不支持时明确 405」） |
| W-03 子协议 | 同源覆盖 | `ServerOptions::websocket_options.protocols` 选择/回填，W-06 断言 |
| W-04 扩展协商 | 同源覆盖 | 不支持的 `permessage-deflate` 不回填（W-05 断言） |
| W-08 长度编码 | 同源覆盖 | Autobahn 1.* 全 OK（IOP-08：243 OK / 3 INFORMATIONAL / 0 non-OK） |
| W-14 禁止发送的状态码 | 同源覆盖 | Autobahn 7.* 全 OK（1005/1006/1015 均未出现在 close 帧） |
| W-15 close reason UTF-8 | 同源覆盖 | Autobahn 7.5.1 非法 UTF-8 → 1007 |
| R-02 读背压 | 同源覆盖 | R-01（1 KB/s 慢读 100 MiB，RSS 不增长）为同一用例族的强版本 |
| IOP-12 企业网 HTTP 代理 | 单测 + 手工实测 | 单测 `http_client.proxy_407_asks_for_credentials_and_retries_with_basic`；本地 407 挑战代理实测：无凭据 `UV_EACCES`、正确凭据 200 且第二次 CONNECT 携带 `Basic`、错误凭据 `-13` |

---

## 2. 测试环境

| 项 | 值 |
|---|---|
| CPU | 2 vCPU（共享，客户端与服务端同机） |
| 内存 | 4 GiB（`free -m` 4032 MiB 总量） |
| OS | Linux 6.6.95.bck.4-rc6-amd64 x86_64（Ubuntu 22.04 用户态） |
| 编译器 | g++ 11.4.0（`-std=c++23`）、CMake 3.22.1 |
| 加密库 | OpenSSL 3.0.2 |
| 互操作方 | nginx 1.26.2（自编译）、Apache httpd 2.4.62（自编译，静态模块）、Go 1.23.0、Node v22.24.0、Chromium 146.0.7680.31、Python 3.12 + requests 2.34.2 / websockets 15.0.1、Autobahn testsuite 246 用例 |
| 权限 | uid 1234 非 root、无 sudo；`sch_netem` 不可用（`tc qdisc add … netem` 返回 `Operation not permitted`，user namespace 内报 `Specified qdisc kind is unknown`） |
| 文件描述符 | soft 20480（可自升到 200000）/ hard 1048576 |

**环境能力边界（必须在读性能数据前知道）**：2 核共享、客户端与服务端同机、无 root、无 netem、无公网 CDN、无移动端工具链。因此「8 核 5 万 QPS」「2000 次握手/秒/核」「10 万连接」这类门禁在本环境只能用**同核对比 + 外推**判定，全部标注为估算或相对值。

---

## 3. 最终统计结果

| 级别 | 总数 | PASS | PARTIAL | BLOCKED | FAIL |
|---|---|---|---|---|---|
| P0 | 66 | **66** | 0 | 0 | 0 |
| P1 | 120 | 114 | 5 | 1 | 0 |
| INFO（`@https` 重放） | 133 | 133 | 0 | 0 | 0 |
| 合计 | **319** | **313** | **5** | **1** | **0** |

分组执行量：H 156 / X 32 / W 59 / T 21 / S 21 / R 17 / IOP 13 条记录。

P1 未 PASS 的 6 条（详见 §10）：

| 条目 | 状态 | 一句话原因 |
|---|---|---|
| R-07 | PARTIAL | Linux 主集全量复跑；无 Windows 目标机/wine，Windows 主集未执行 |
| R-10 | PARTIAL | TLS 握手 983 次/秒（OpenSSL `s_server` 基线 821 次/秒，1.20×）；绝对门禁受 Python 单进程客户端上限约束 |
| R-12 | PARTIAL | WS 单连接 12.4k msg/s，受 Python 驱动限制；门禁 10 万/秒无法在同机单进程复现 |
| R-14 | PARTIAL | 24 h 长跑以 60 s 替代（本轮样例 RSS 漂移 0.45%、fd 漂移 0）；24 h 需专用环境 |
| R-15 | PARTIAL | 无 `sch_netem`，用用户态慢速中继注入 100 ms RTT + 1% 丢包：错误率 1.00%、无挂起 |
| R-16 | BLOCKED | 无 Android NDK / Xcode / 设备，移动端主集未执行 |

---

## 4. P0 结论

**66/66 P0 全部 PASS**，逐条证据见 `matrix.md` 与 `report.md`。P0 覆盖：请求行/头部解析稳健性（H-01～H-08）、头部与 body 体积上限（H-04/H-05/H-12/H-13）、chunked 与长度不一致（H-11/H-19）、100-continue 与 Expect（H-14/H-43/H-44）、keep-alive 与半关闭（H-20/H-21/H-22）、TLS 最低版本与证书校验（T-01～T-06）、WSS 握手与帧校验（W-17/W-18/W-19）、关闭语义（S-01～S-05）。

P0 期间修复的真实缺陷（v5.5.0/v5.5.1，见 §10 修复清单）包括：头部超限未回 431、`..` 段未拒绝、chunk size 无上限、`Connection: close` 后仍复用、chunked 尾部未解析等。

---

## 5. 四个协议面各自能声明到什么程度

| 面 | 可声明 | 不可声明 |
|---|---|---|
| HTTP/1.1 服务端 | 生产可用：请求解析、keep-alive、chunked、100-continue、Range（单/多段/`If-Range`）、条件请求（304）、限流/超时/体积上限、访问日志与 `/stats` 计数；与 nginx/Apache/Go/Node/uvpp 自身互操作实测通过 | 未声明 HTTP/2、h2c、pipelining（明确 404/不支持）、trailer 之外的扩展 |
| HTTP/1.1 客户端 | 生产可用：连接复用、重定向（含跨 scheme 安全策略）、代理 CONNECT（含 407 Basic 重试）、超时与计时（`ClientTimings`）、Range/压缩协商 | 未声明 HTTP/2、自动重试幂等语义、cookie jar |
| HTTPS | 生产可用：TLS 1.2/1.3、AEAD 套件、SNI 多证书、证书链、热轮换、会话票据、close_notify、证书/主机名校验；nginx/Apache/Go/Node/Chromium 互操作实测通过 | 未声明 0-RTT、OCSP stapling、client certificate 的完整 PKI 策略（有基础支持） |
| WebSocket | 生产可用：握手（含子协议/Origin/扩展不回填）、分片与自动分片、ping/pong 心跳、close code 语义、消息上限、生命周期；Autobahn 246 用例 0 non-OK，Chromium 1 MiB 大消息实测通过 | 未声明 permessage-deflate（不协商即不回填）、多路复用扩展 |
| WSS | 与 WS 同能力，TLS 面同 HTTPS；`@https` 重放 132 条全部与明文结果一致 | 同上 |

---

## 6. 明文与加密路径差异

- `results.json` 中 132 条 `@https` 记录：全部 PASS，**与对应明文条目行为差异 0 条**（状态码、头集合、body 长度、close 语义一致）。
- 唯一差异类别是有意为之的：明文路径不做 `close_notify` 的 TLS 收尾（S-05），HTTPS/WSS 路径在关闭前发送 `close_notify` 并把 `SSL_ERROR_ZERO_RETURN` 归一为 `UV_EOF`；已由 S-05 与其 `@https` 行分别断言。
- 端口混淆场景（明文打到 TLS 端口）在 v5.5.4 修复为「握手失败 + 清理读回调」，不再出现 heap-use-after-free；由 T-19 与 S-05 覆盖。

---

## 7. Autobahn 最终结果

| 项 | 值 |
|---|---|
| 用例数 | 246（fuzzingclient，`case 1.*`～`13.*`） |
| OK | 243 |
| INFORMATIONAL | 3（7.1.6、7.13.1、7.13.2） |
| NON-STRICT | 0 |
| FAILED | 0 |
| 索引 | `results.json` 中 `IOP-08` 行（`cases=246 behavior={'OK': 243, 'INFORMATIONAL': 3}`） |

INFORMATIONAL 三条是 Autobahn 对「收到 close 后仍可能收到少量数据帧」的容忍判定，uvpp 的实现是收到 close 立即停止解析（更严格），因此被判 INFO 而非 OK。

---

## 8. 互操作结果

| 对端 | 编号 | 结果 | 关键证据 |
|---|---|---|---|
| nginx 1.26.2 反代/静态 | IOP-01 | PASS | `get=200/1048576`、`range=206/100`、keep-alive 复用、`@https` 全通过 |
| Apache httpd 2.4.62 | IOP-02 | PASS | Range 206/100、keep-alive `[200,200]`、100-continue `interim=True`、304 |
| Go net/http 1.23 | IOP-03 | PASS | Range 206/100、chunked 64B、keep-alive、304（If-Modified-Since） |
| Node 22 http | IOP-04 | PASS | Range 206/100、chunked、keep-alive、304、WS echo 23458 条 |
| curl / Python requests | IOP-05 / IOP-07 | PASS | curl 首行 `HTTP/1.1 200 OK`；requests Range 206/100（修复前为 200 全量）、websockets 15.0.1 三帧回环 |
| Chromium 146 | IOP-06 / IOP-09 | PASS | HTTP GET/POST/404/HTTPS 全通过；CDP WebSocket 1 MiB 大消息回显、close 1000 |
| uvpp ↔ uvpp | IOP-13 | PASS | GET/Range/chunked/POST echo/WS echo 全通过 |
| llhttp（Node 参考） | IOP-14 | PASS | 12 条畸形语料 `missed=[]`；3 条 uvpp 更严格，1 条记录在案的宽容（bare LF） |
| 边缘缓存近似（nginx `proxy_cache`） | IOP-11 | PASS | `MISS → HIT`，body 一致，Range 206/1024 |

---

## 9. 性能结果（同机 2 核，客户端与服务端共享 CPU）

| 指标 | 修复前 | 修复后 | 同机参照 | 说明 |
|---|---|---|---|---|
| keep-alive 1 KiB 响应 QPS | 190 | **15503** | nginx 9792 | 每核 7751/s，已超 8 核门禁折算值 6250/s；客户端同机，绝对值为下界 |
| 单连接 1 KiB 响应延迟 | ~40 ms | ~0.09 ms（`/`）、~1.3 ms→0.1 ms（Range 路径去掉每请求 ETag 哈希） | — | 40 ms 为 Nagle + 延迟 ACK |
| 连接接入速率 | 216/s | **1823/s** | nginx 3600/s | backlog 128→1024 + TCP_NODELAY |
| 单连接内存（空连接） | 24.9 KiB | **8.8 KiB** | nginx ~0.2 KiB | 16 KiB 读缓冲改为按需分配 |
| 10 万空连接内存 | 约 2.5 GiB（实测每连接外推） | **约 861 MiB（估算值）** | — | 外推公式：8.8 KiB × 100000；非实测，100k 同机不可达（客户端同样占内核缓冲，约 30k 时 connect 超时） |
| 1 GiB 顺序下行 | — | 1695 MiB/s | — | R-08，同机回环 |
| 短连接 10 万次 | — | 3387 次/秒 | — | R-05 |
| TLS 握手 | — | 983 次/秒（每核 492） | OpenSSL `s_server` 821 次/秒 | 受 Python 单进程客户端限制，1.20× |
| WS 单连接 1 KiB 回显 | — | 12.4k msg/s | — | 受 Python 驱动限制 |

**适用范围**：以上均为 loopback、单机、2 核数据，不含真实网络 RTT/丢包与多核扩展性；不得作为对外 SLA 引用，只作为「同核不低于 nginx」的回归基线。

---

## 10. 本轮发现并修复的真实缺陷

| # | 缺陷 | 影响 | 修复 | 提交 | 验证 |
|---|---|---|---|---|---|
| 1 | 头部超限未回 431、`..` 段与畸形 `%` 未拒绝 | 解析健壮性/路径穿越 | 头部预算映射 431、目标单次解码后拒绝 `..` 与 `%00` | `eba5a92` | H-04/H-05/H-67 |
| 2 | chunk size 无上限、`Connection: close` 后仍复用、chunked trailer 未解析 | 内存放大 / 语义错误 | 引入 `max_chunk_bytes`→413；close 后不再处理下一请求；解析 trailer | `eba5a92` / `dbcb76f` | H-11/H-19/H-20 |
| 3 | 活上下文热轮换失败（返回 `-71`）、每流 SNI 丢失 | HTTPS 多站点/轮换不可用 | `UseCertificatePem` 先校验后替换并清旧链；`TlsStream::Create(..., server_name)` | `20a980a` | T-04/T-16 |
| 4 | `Signaling`/`Cancel` 跨线程析构 double-free、`StreamReadStart` 失败留悬空读回调 | 崩溃（heap-use-after-free） | 捕获 `shared_ptr<CancelState>`；失败路径清 `read_callback` | `8886f26` / `20a980a` | W 心跳用例、T-19 |
| 5 | `Accept-Encoding` 非 identity 时一律丢 Range | **真实客户端（requests/curl/浏览器/CDN）Range 全部退化为 200 全量** | `RequestContext::response_compression_enabled()`：只有服务端真会改表示时才丢 Range | `e12bbf1` | IOP-07 修复前 200/1048576、修复后 206/100；单测 `range_survives_accept_encoding_when_compression_is_off` |
| 6 | 监听 backlog 128、接受连接无 `TCP_NODELAY` | 接入 216 连接/秒、小响应固定 +40 ms | `ListenOptions::backlog=1024`、`tcp_no_delay=true`、`Tcp::SetAcceptNoDelay` | `e12bbf1` | R-13 接入 1823/s；R-11 QPS 190→15503 |
| 7 | 每连接预分配 16 KiB 读缓冲 | 24.9 KiB RSS/连接，10 万连接破 2 GiB | `StreamReadStart` 不再预分配，首包时由 `OnAlloc` 按需分配 | `e12bbf1` | R-03/R-13 8.8 KiB/连接 |
| 8 | `WriteResponse` 头/体两次写 | 包数翻倍、与 Nagle 叠加 | `PrepareResponseHead` + 一次 `WriteV(head, body)` | `e12bbf1` | R-11 10921→15503 QPS |
| 9 | `ContentOptions::etag` 留空时每请求哈希整个 body | 1 MiB 对象 1.3 ms/请求 | 文档写明热路径预计算；审计服务端启动算一次 | `e12bbf1` | R-11 769→10036 QPS（中间态） |

---

## 11. 仍存在的问题、环境限制与后续任务

**已知行为差异（不是缺陷，但需对外声明）**

1. `OPTIONS *` 返回 `404`（任务书要求「支持或明确 400/501」）——语义清晰但不完全对齐，列入 P2 整改。
2. bare LF 作为行结束符被接受（RFC 9112 §2.2 允许），llhttp 拒绝；代理场景存在走私风险，建议后续提供严格模式开关。
3. `ServeContent` 在 `etag` 为空时按 body 全量哈希（O(n) 每请求），已在文档写明，但仍是易踩的默认值。
4. WS 不支持 permessage-deflate（不协商、不回填）。

**环境受限、需在专用环境补测**

| 编号 | 缺口 | 需要什么 | 当前替代证据 |
|---|---|---|---|
| R-06 | fuzz 1 h → 120 s | 专用 CI 长跑 | 120 s 无崩溃、无 sanitizer 报告 |
| R-07 | Windows 主集 | Windows 目标机/VM | Linux 主集全量复跑 |
| R-14 | 24 h 稳定性 | 专用长跑机 | 60 s 长跑：RSS 漂移 0.45%、fd 漂移 0、无 fd 泄漏 |
| R-15 | 真实 netem 丢包 | 有 `CAP_NET_ADMIN` 的环境 | 用户态中继：100 ms RTT + 1% 丢包，错误率 1.00%、0 挂起 |
| R-16 | Android / iOS 主集 | NDK + 设备 / Xcode + 真机 | 无（BLOCKED） |
| R-10 / R-12 | 单核/驱动上限 | 独立压测进程或 Go/Rust 客户端 | 与 OpenSSL `s_server` 同条件对比（1.20×） |
| IOP-11 | 公网 CDN 回源 | 可控 CDN/边缘节点 | nginx `proxy_cache` 复现 MISS/HIT/Range |

**后续整改清单（按优先级）**

- **P1**：`OPTIONS *` 语义对齐（返回 501 或显式支持）；bare LF 严格模式开关；`ServeContent` 默认不哈希（改为要求显式 etag 或自动缓存）。
- **P1**：CI 增加 Windows / macOS / Android 编译矩阵与 Linux aarch64 运行时回归（R-07/R-16 收口）。
- **P2**：24 h soak 纳入夜间流水线（R-14）；真实 netem 弱网用例（R-15）；permessage-deflate 协商（需权衡 CPU 与安全）。
- **P2**：性能门禁改为「同核对比 nginx 不低于 0.9×」的回归判据，替代不可复现的绝对 QPS 门禁。

---

## 12. L0 / L1 判断

| 门禁 | 判断 | 依据 |
|---|---|---|
| L0（功能正确、无崩溃、无内存/描述符泄漏） | **达到** | 66/66 P0 PASS；922 单测 0 失败；R-03/R-04/R-13 无 fd 泄漏；ASan 构建下的审计服务端跑完 R/IOP 全量无 sanitizer 报告 |
| L1（生产可用：互操作 + 性能 + 可观测 + 治理） | **有条件通过** | 互操作 9 类对端全部通过；性能同核不低于 nginx；访问日志/`/stats`/超时/限额齐备。**条件**：R-16（移动端）BLOCKED、R-07（Windows）未执行、R-14（24 h）未执行、R-10/R-12 绝对门禁未验证 —— 这些条件未闭环前，L1 只对「Linux x86_64 服务端/客户端」成立 |

不满足「完全通过」的原因写清楚：1 条 BLOCKED（R-16）+ 5 条 PARTIAL（R-07/R-10/R-12/R-14/R-15）都是执行环境能力不足，不是代码未知；但**没有实测就不能声明**。

---

## 13. 对外声明建议

**可以声明**

- 「uvpp v5.5.5 的 HTTP/1.1 服务端与客户端、HTTPS、WebSocket、WSS 在 Linux x86_64 上通过任务书 L1 验收（66/66 P0、114/120 P1 PASS，5 项环境受限、1 项阻塞，见报告）。」
- 「与 nginx 1.26.2、Apache httpd 2.4.62、Go net/http 1.23、Node 22、Chromium 146、curl、Python requests 互操作通过；Autobahn 246 用例 0 non-OK。」
- 「同机 2 核：keep-alive 1 KiB 响应 15.5k QPS（nginx 9.8k）、空连接 8.8 KiB RSS/连接。」

**不能声明**

- 不能声明支持 Windows / Android / iOS / macOS 的运行时行为（本轮无运行证据，仅有构建配置）。
- 不能声明 8 核 5 万 QPS、10 万连接、2000 次握手/秒/核等绝对门禁已达成（本环境无法测量，只有外推与同核对比）。
- 不能声明支持 HTTP/2、pipelining、permessage-deflate、0-RTT、OCSP stapling。
- 不能把 `861 MiB` 写成实测值（是 8.8 KiB × 100000 的估算）。

---

## 附：交付物索引

| 交付物 | 位置 |
|---|---|
| 最终支持矩阵 | `docs/audits/http-ws/2026-12-25/matrix.md`（319 行） |
| 最终统计表 | 本文件 §3 |
| 失败/阻塞证据 | 本文件 §3、§11；逐条 detail 见 `matrix.md` 的 R-07/R-10/R-12/R-14/R-15/R-16 行 |
| 修复清单及提交 | 本文件 §10 |
| Autobahn 索引 | 本文件 §7；`results.json` 的 `IOP-08` |
| 明文/密文对照表 | 本文件 §6（132 条 `@https` 行，差异 0） |
| 最终验收报告 | 本文件 |
| 后续整改清单 | 本文件 §11 |
| 逐轮记录 | `docs/PLAN-HTTP-WS-TLS-AUDIT.md` §10～§16 |
| 机器可读结果 | `docs/audits/http-ws/2026-12-25/results.json` |
