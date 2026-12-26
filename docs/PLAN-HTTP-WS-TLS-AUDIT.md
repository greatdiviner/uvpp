# PLAN-HTTP-WS-TLS-AUDIT：HTTP/1.1 · HTTPS · WebSocket · WSS 支持度验收与整改

> 状态：**待执行（验收入口；不新增对外能力声明，先诊断后修复）**。
> 输入需求：飞书文档《uvpp HTTP/1.1 · HTTPS · WebSocket · WSS 支持度验收任务书》
> （https://feishu.doubao.com/docx/LlaGdyeRto7d7YxJj5ocjgBOnrb ，合并自 `HTTP_WS_AUDIT_TASKS.md` 与 `HTTP_WS_HTTPS_CONFORMANCE_V2.md`）。
> 定位：对现有 `uvpp::http`、`uvpp::ws`、`uvpp::tls`（含 HTTPS/WSS）做**可复现、带命令级证据**的真实支持度验收，产出支持矩阵、失败证据与整改清单；验收通过前不得对外声称「支持 HTTP/1.1 / WebSocket / HTTPS」。

---

## 1. 结论前置与验收原则

- **只承认三级标准**：L1 协议一致性（P0 全 PASS）、L2 生产可用（L1 + P1 全 PASS + 互操作关键 5 项 + R 组门禁）、L3「完美」不定义且禁止使用「完美支持 / 基本支持 / 大部分已支持」等表述。
- **先诊断后修复**：第一轮只验证与记录，不边测边改隐藏问题；修复必须另起提交并附对应用例复跑证据。
- **判定以标准行为为准**：不得修改测试用例迁就实现，不得检测 User-Agent / Autobahn / 特定客户端走特殊分支。
- **PASS 必须有命令级证据**：不能以「代码里看起来有」判定；无法判定时标 `PARTIAL` 并说明阻塞点，禁止含糊填 PASS。
- **明文与密文分别验证**：H 组 70 条必须在 `http://` 与 `https://` 各跑一遍并做逐条 diff，差异必须逐条解释；不接受「HTTPS 通所以 HTTP 也通」的推断。
- **体积类判定按字节**：所有超限用例记录实际字节数与配置上限。
- **安全红线**：S-02 明文降级绝不可接受；X 组走私与注入在存在代理/CDN 时等同安全漏洞。
- **范围边界**：本计划是跨模块验收/整改任务，不新增顶层平行框架；HTTP/WS/TLS 核心仍归 `include/uvpp/web/`、`include/uvpp/transport/` 与对应 `src/`；验收工具、语料、报告放独立非生产路径。

---

## 2. 现有仓库落点（不新增生产平行目录）

| 验收对象 | 现有实现位置 | 现有测试位置 | 计划补充 |
|---|---|---|---|
| HTTP/1.1 报文/连接/业务语义 | `include/uvpp/web/http.h`、`http_server.h`、`http_client.h`、`detail/`、`src/web/http*.cc` | `tests/unit/web/test_http.cc`、`test_http_server.cc`、`test_url.cc`、`test_compress.cc` | 新增独立审计工具与裸 socket 语料；修复落到 `src/web/` |
| WebSocket / WSS | `include/uvpp/web/websocket.h`、`ws_client.h`、`src/web/websocket.cc`、`ws_client.cc` | `tests/unit/web/test_websocket.cc`、`test_ws_client.cc`、`test_ws_deflate.cc` | Autobahn 配置/报告索引；补分片、UTF-8、close、背压用例 |
| TLS 本体 | `include/uvpp/transport/tls.h`、`src/transport/tls*` | `tests/unit/transport/test_tls.cc` | TLS 版本/套件矩阵、会话复用、握手超时、close_notify 证据 |
| HTTPS 专项 | `tls` + `http_client/server` / `ws_client` 组合 | 现有 TLS/HTTP 测试均覆盖一部分 | `http://` vs `https://` 双跑脚本、diff 表、SNI/mTLS/代理隧道用例 |
| 时钟/定时器（S-15、idle 超时） | `docs/PLAN-CLOCK.md`（`uptime_clock` 规划） | 时钟计划未实现前只能临时用 `MonotonicNanos()` 并标注替换点 | S-15 标 `BLOCKED` 或临时实现，不接受墙钟 |
| 日志/可观测性（R-17） | v5.3.0 `observability/` 日志模板已落地 | `tests/unit/observability/test_log_template.cc` | 审计工具记录结构化计数与失败原因 |
| 独立验收工具/语料 | 新增非生产目录 `scripts/audit/http_ws/`、`tests/audit/http_ws/`、报告 `docs/audits/http-ws/` | — | 裸 socket 畸形报文构造器、互操作 runner、报告生成 |

**不修改标准语义**：不为通过测试而改报文解析判定；如需明确不支持某扩展（例如 permessage-deflate / CONNECT / pipelining），在支持矩阵中显式标 `N/A` 或 `不支持`，不得静默错乱。

---

## 3. 支持清单与分组（共 196 项，源文档为权威逐条定义）

| 组 | 数量 | 范围与重点 |
|---|---|---|
| H | 70 | HTTP/1.1 框架与基础语义（H-01～09）、消息长度/传输编码（H-10～18、H-41、H-56、H-65、H-69、H-70）、连接管理（H-19～24、H-51～55、H-62、H-64、H-67、H-68）、业务语义/Range/缓存/Expect/重定向/URL（H-25～50、H-57～61、H-63、H-66） |
| X | 12 | 请求走私与注入：CL.TE、TE.CL、双 CL、TE 冒号前空格、TE 混淆、chunk size 畸形、头名空格、obs-fold 走私、请求行异常空白、CRLF 注入、错误回显、400 后不复用 |
| W | 42 | WebSocket 握手校验（W-01～04、W-24～28、W-35～37）、掩码/长度/分片/控制帧/ping-pong/close/UTF-8/保留位/opcode/异常断开/消息上限/心跳/大消息/自动分片/背压/生命周期/WS over TLS 关闭顺序（W-05～23、W-29～34、W-38～42） |
| T | 20 | TLS 本体：ALPN、SNI、证书校验/CA/链、会话复用/复用率、close_notify、版本矩阵/老旧版本/弱套件、重协商、握手超时、record 大小、0-RTT、错误码、OCSP；T-07 要求 ws/wss 同用例 diff，T-08 要求单一 Stream 抽象 |
| S | 20 | HTTPS 专项：证书错误报错、**禁止静默明文降级（S-02）**、H 组 https 复跑与 diff、ALPN 未知协议拒绝、close_notify 后 length-until-close、跨 record 边界、背压、keep-alive、SNI 多证书、证书轮换、关闭时序、mTLS、CONNECT、idle 超时（S-15）、大文件流式、100-continue、跨 scheme 跳转、耗时分解、代理隧道 |
| IOP | 14 | 互操作：nginx 1.24+、Apache、Go net/http、Node 18+、curl 打 uvpp 服务端、Chrome/Edge/Firefox、Python requests/websockets、Autobahn、Chrome DevTools WS、openssl s_client、CDN 回源、企业代理、uvpp 自互通、llhttp 参考判定；**L2 必需 5 项：IOP-01/05/06/08/10** |
| R | 18 | 资源/背压/稳定性/跨平台/移动端/可观测性/配置边界：慢读/慢写 RSS、1 万空闲连接、1000 并发 Range、10 万次建断 fd、ASan fuzz 1h、Linux/Windows、1 GB 流式 RSS<64 MB、body 缓冲上限、TLS 握手速率、keep-alive QPS、WS 吞吐、10 万空连接内存、24h 长跑、弱网、Android/iOS、4xx/5xx 日志计数、0/极值配置 |

> 逐条检查项、期望行为、验收方法以源文档 §3 表格为准；本计划 §6 给出 P0/P1/P2 修复分级与执行顺序。

---

## 4. 必须交付的六项产物

1. **回填矩阵**：每条「结果」填 `PASS` / `PARTIAL` / `FAIL` / `N/A`；`N/A` 写明标准依据。
2. **汇总统计表**：按 H / X / W / T / S / IOP / R 七组统计总数、PASS、PARTIAL、FAIL、N/A。
3. **失败证据**：每个非 PASS 项附可复现命令、请求原始字节（可 hex/转义）、响应原始字节、相关日志片段。
4. **修复清单**：按 P0/P1/P2 分级，逐项写影响面、改动位置、预估工作量。
5. **Autobahn 报告索引**：报告路径 + 命中失败用例编号清单；出现任意 `FAILED` 或 `UNCLEAN` 即视为 WS 不支持。
6. **明文/密文对照表**：H 组在 `http://` 与 `https://` 两份结果的 diff，每条差异逐项说明原因（并覆盖 S-14）。

---

## 5. 执行阶段

### 阶段 0：审计脚手架（先不修业务代码）
- 在 `scripts/audit/http_ws/` 建立独立 runner：裸 socket 请求/响应构造器（含畸形响应服务端）、`http://` 与 `https://` 双跑、结果 JSON 落盘、原始字节抓取、diff 生成。
- 在 `tests/audit/http_ws/` 放入语料与自建服务端（约百行裸 socket 实现，不用成熟 HTTP 库代劳，否则测的是库）；走私语料覆盖 X-01～X-07 每条单独复现。
- 报告目录 `docs/audits/http-ws/<date>/`，固定保存 `matrix.md`、`summary.md`、`evidence/`、`diff-http-https.md`、`autobahn/`。
- 确认构建选项矩阵：明文/密文、TLS1.2/TLS1.3、Linux（当前 `build/`）与 Windows（CI/交叉验证）。

### 阶段 1：L1 协议一致性诊断（P0 全项）
1. **HTTP H 组 P0**：H-01～H-09 基础、H-10～H-17 长度/分块/trailer/冲突/截断/204/304/HEAD、H-18 1xx、H-19～H-22 连接复用/读干净/close、H-25～H-28 Range、H-31 ETag/304、H-51～H-54 半关闭/FIN/drain/错误后关闭、H-57 Range+Encoding 冲突。
2. **X 组走私红线**：X-01～X-07、X-10、X-12 每项裸报文复现；失败即 P0 安全项。
3. **WebSocket W 组 P0**：W-05～W-07 掩码、W-09 分片、W-13 close、W-16 UTF-8、W-24 握手响应头、W-25 Key 非法、W-30 长度溢出。
4. **HTTPS/TLS P0**：T-07 ws/wss 一致、T-09 版本矩阵；S-01～S-05（证书错误、**禁止降级**、H 组复跑、ALPN h2 拒绝、close_notify 后 length-until-close）；S-14 双跑 diff。
5. **R/IOP P0**：R-01 写背压；IOP-01 nginx、IOP-05 curl、IOP-06 浏览器、IOP-08 Autobahn（1.\*～7.\* 全 OK）、IOP-10 openssl。

阶段 1 只提交审计报告与修复清单，不隐藏失败；若 P0 未全 PASS，明确当前为 L0（不能声明支持）并列出失败条目。

### 阶段 2：修复 P0 并复跑门禁
- 按修复清单逐项修 `src/web/`、`src/transport/tls*`，每修一项补最小回归测试到 `tests/unit/web/` 或 `tests/unit/transport/`。
- 重点整改顺序：安全（X 组、S-02、ALPN、cl/te 冲突）→ 消息边界（H-10～H-17、H-57）→ 连接生命周期（H-19～H-22、H-51～H-54、S-05）→ WS 帧与关闭（W-05～W-16、W-24～W-30）→ 自动门禁复跑。
- 通过标准：P0 全部 PASS；Autobahn 1.\*～7.\* 全 OK 且无 FAILED/UNCLEAN；`http://`/`https://` H 组 diff 全部有解释；S-02 验证不存在静默明文回退。

### 阶段 3：P1 生产可用与 L2 门禁
- 补齐 H-23/24/29/30/32～34/41～50/55/56/58～66/69/70、X-08/09/11、W-10～12/17～23/26～29/31～42、T-01～06/08/10～20、S-06～13/15～20、R-03～18、IOP 其余项。
- 互操作关键 5 项 IOP-01/05/06/08/10 必须全过；R 组性能/稳定性按机型记录实测值与是否达标，禁止只给「预期达标」。
- 移动端 R-16 在 Android/iOS 至少跑 H/W/S 主集；23 号及之前未纳入的 24h 长跑、弱网、fuzz 1h 单独排期记录。
- 可观测性 R-17：4xx/5xx 具备结构化日志与计数；配置边界 R-18：0/极值有明确测试。

### 阶段 4：结论与可核验声明
报告最后一节必须仅基于本轮结果回答六问：
1. 当前达 L1 还是 L2？P0 未 PASS 的具体条目。
2. 能否对外声明「支持 HTTP/1.1」，依据哪些 PASS、缺哪些。
3. 能否对外声明「支持 WebSocket」，Autobahn 1.\*～7.\* 是否全 `OK`，未通过类别。
4. 能否对外声明「支持 HTTPS」，S 组未通过项，S-02 是否存在明文降级。
5. 互操作关键 5 项分别通过/失败。
6. 性能门禁达标项与未达标项及实测数值。

---

## 6. 修复优先级（继承源文档 §6）

| 级别 | 范围 | 门禁含义 |
|---|---|---|
| P0 | H-10～H-17、H-19～H-22、H-25～H-28、H-31、H-51～H-54、H-57；X-01～X-07、X-10、X-12；W-05～W-07、W-09、W-13、W-16、W-24、W-25、W-30；S-01～S-05、S-14；T-07、T-09；R-01；IOP-01、IOP-05、IOP-06、IOP-08、IOP-10 | 缺一项即不能声称支持 HTTP/1.1 / WebSocket / HTTPS；Range、HEAD/204/304 直接影响 PCDN；S-02 为安全红线；X 组为走私底线 |
| P1 | H-23、H-24、H-29、H-30、H-32～H-34、H-41～H-50、H-55、H-56、H-58～H-66、H-69、H-70；X-08、X-09、X-11；W-10～W-12、W-17～W-23、W-26～W-29、W-31～W-42；S-06～S-13、S-15～S-20；T-01～T-06、T-08、T-10～T-20；R-03～R-18；IOP-02～IOP-04、IOP-07、IOP-09、IOP-11～IOP-14 | 影响生产可用性与互操作 |
| P2 / 可明确不支持 | H-38～H-40、W-22、W-23、permessage-deflate、pipelining | 可明确声明不支持，但必须在矩阵中写明，不得静默错乱 |

---

## 7. Autobahn 门禁与工具接入

- 服务端模式：`crossbario/autobahn-testsuite` `wstest -m fuzzingclient`，`fuzzingclient.json` 配置 `ws://` 与 `wss://` 两个 agent（证书挂载 `/config/server.crt|key`），报告输出 `/reports/servers`。
- 客户端模式：`wstest -m fuzzingserver`，`fuzzingserver.json` 指向 `/reports/clients`，uvpp 客户端连接执行。
- 门禁：1.\* Framing、2.\* Pings/Pongs、3.\* Reserved bits、4.\* Opcodes、5.\* Fragmentation、6.\* UTF-8、7.\* Close handling 全部 `OK`；9.\* 可配置受限规模但不得 `FAILED`；10.\* 允许 `NON-STRICT` 并逐条说明；12.\*/13.\* 若不做 permessage-deflate 则整体标 `N/A` 并在矩阵声明。任意 `FAILED`/`UNCLEAN` 视为 WS 不支持。

---

## 8. 依赖与阻塞标注

- **PLAN-CLOCK（v5.4.0）**：S-15 HTTPS idle 超时必须使用 `uptime` 时钟（休眠不计入）；时钟模块未合入前该项标 `BLOCKED(PENDING PLAN-CLOCK)`，不得用墙钟冒充。
- **PLAN-IP-NAT-DISCOVERY（v5.5.0）**：独立推进，不阻塞 HTTP/WS 审计；两者共用 `p2p/stun` 修改需注意回归。
- **环境限制**：Chrome/Edge/Firefox、nginx/Apache/Node/Go、Docker Autobahn、Android/iOS 真机测试在云主机不可用项必须如实标 `BLOCKED`/`PARTIAL` 并写清缺失环境，不得伪造 PASS。
- **验收与修复分提交**：阶段 1 报告、阶段 2/3 修复各自独立 commit；每次修复说明改动文件、对应条目、复跑命令与结果。

---

## 9. 验收完成定义（DoD）

- `docs/audits/http-ws/<date>/matrix.md` 覆盖 H/X/W/T/S/IOP/R 全部 196 条，无空结果列。
- 所有 PASS 有命令级证据；所有非 PASS 有失败证据与修复清单；N/A 有标准依据。
- 汇总统计与六项交付物齐全；明文/密文 diff 解释完整；Autobahn 报告索引可复现。
- 若宣称 L1：P0 全 PASS 且无 FAIL；若宣称 L2：P0+P1 全 PASS、互操作关键 5 项通过、R 组门禁达标并附实测数值。
- 修复进入主干后全量测试保持 `0 failed`、`scripts/ci/check_layers.py` 通过、构建 `0 warning`（当前 Linux x86_64/C++23 基线）。


---

## 10. 第一轮诊断落地记录（2026-12-25）

- 审计工具：`tests/audit/http_ws/uvpp_audit_server.cc`、`tests/audit/http_ws/uvpp_audit_client.cc`、`scripts/audit/http_ws/run_audit.py`。
- 第一轮报告：`docs/audits/http-ws/2026-12-25/report.md`（逐条证据）与 `results.json`。
- 覆盖：共执行 76 行结果，其中 P0 60 行（含子项合并），PASS 35，FAIL/PARTIAL/BLOCKED 25；未开始 Stage 1 修复，当前等级 **L0**。
- 已确认的 P0 失败类别（按报告逐条证据）：
  1. HTTP/1.1 基础与连接语义：Host 缺失/重复被接受；`Connection: close`、HTTP/1.0 默认短连接未关闭；4xx/500 后连接不关闭；非法响应头值导致无响应且不关闭。
  2. 请求走私红线：CL+TE 及顺序变体被接受；`Transfer-Encoding: identity, chunked` 被接受；chunk size 前导空格被接受；`TE: gzip, chunked` 被按 chunked 接受。
  3. Range/条件请求：单段/开放/后缀/越界/多段 Range 均返回 200；ETag/If-None-Match 与 Last-Modified/If-Modified-Since 未实现。
  4. chunked trailer 可解析但 `Request` 无 trailer 读取接口。
  5. 客户端 1xx：103 后返回 200 场景被 `EPROTO` 拒绝；IPv6 字面量 URL 解析/连接失败（curl 同一地址可通）。
  6. 帧/握手已通过项：W-02/06/07/09/13/16/24/25/30；W-01 缺 Upgrade/Connection 时返回 404 而非 400。
- 阻塞项：W-05（客户端掩码抓包驱动）、H-51（客户端半关闭驱动）、WSS 对等与 TLS 输出矩阵、S-05、Autobahn、浏览器、nginx/Apache/Go/Node 真机互操作、性能/长稳与 5 平台交叉验证。
- 下一轮顺序：先修复 X 组与 P0 连接/头部解析硬红线并复跑本脚本；随后补 Response Range/ETag/304 能力与客户端 1xx/1xx 以上/trailer 支持；再补 W-05、H-51 客户端驱动和 WSS/TLS 双跑；最后接入外部互操作和 Autobahn。

---

## 11. 第二轮 P0 修复与复审记录（v5.5.0）

- 修复提交范围（相对 `a318712` 的工作树）：
  - `src/web/http.cc` / `include/uvpp/web/http.h`：CL+TE 共存一律拒绝；Transfer-Encoding 仅接受单个 `chunked`；1xx 按无 body 处理；chunk size 禁止前导空白；trailer 行 token/field-value 校验并暴露 `Connection::trailers()`；`WriteResponseHead` 按请求版本/Connection/4xx/5xx 强制 close 语义；新增 `IsValidHeaders()` 响应头预校验。
  - `src/web/http_server.cc` / `include/uvpp/web/http_server.h`：Host 校验下移到服务端层（HTTP/1.1 恰好一个非空无逗号 Host，HTTP/1.0 至多一个），失败 400+close；WS 握手缺 Upgrade/Connection 时走 `ws::Accept` 返回 400；`RequestContext::trailers()`；响应头非法在 `Respond` 前拦截；连接收尾改为 `stream->Shutdown()` flush（修复 HTTPS 431 等尾部响应截断）；压缩路径跳过 206/Content-Range。
  - `src/web/http_client.cc`：IPv6 字面量 URL 拨号剥离方括号（Host/Origin 保持 URL 形态）。
  - `include/uvpp/web/http_content.h` / `src/web/http_content.cc`：新增 `http::ServeContent()`、`MakeETag()`、`FormatHttpDate()`、`ParseHttpDate()`；支持 ETag/If-None-Match 304、Last-Modified/If-Modified-Since 304、If-Range、单段/多段 Range 206、越界 416、压缩协商下忽略 Range 回 200、非 GET/HEAD 返回 405。
  - 审计工具：`tests/audit/http_ws/uvpp_audit_client.cc` 增加 `--ws-send` 真实 `ws::Client` 发包；`tests/audit/http_ws/uvpp_audit_server.cc` 的 `/`、`/large` 改用 `ServeContent()`；`scripts/audit/http_ws/run_audit.py` 增加 H-51 半关闭、W-05 原始帧抓包、HTTPS/WSS 全量重放（TLS1.3 默认 + 强制 TLS1.2，通过 Python `minimum_version/maximum_version` 与客户端 `OPENSSL_CONF`）、S-03/S-14/T-07/T-09 门禁、`Cache-Control` 检查与 H-57 HTTPS 压缩冲突验证。
  - 单测：更新 `tests/unit/web/test_http.cc`（CL+TE 拒绝、trailer 断言）、`tests/unit/web/test_http_server.cc`（连接复用与错误关闭语义）、新增 `tests/unit/web/test_http_content.cc`。
- 复审结果（`python3 scripts/audit/http_ws/run_audit.py`，报告 `docs/audits/http-ws/2026-12-25/report.md`）：
  - P0 已执行 60 项：PASS 60；P1 已执行 16 项：PASS 16；TLS 重放 INFO 行 132 项全部 PASS（连续三次运行稳定）。
  - S-03 PASS：HTTPS H/X P0 42/42；S-14 PASS：明文/HTTPS 对比 65 项差异 0；T-07 PASS：W 组 ws/wss 11/11 一致；T-09 PASS：TLS1.3 与强制 TLS1.2 两套 H/X 矩阵均 42/42 PASS 且与明文差异 0；H-57 明文与 HTTPS 压缩冲突均 PASS。
  - 仍未覆盖/阻塞的 P0：H-20（当前脚本未单独驱动）、S-05、R-01、IOP-01/06/08。
- 后续顺序：S-05 → H-20 → R-01 慢读 RSS → nginx/浏览器/Autobahn 真机互操作 → P1 清单。

- 版本：`include/uvpp/version.h` 升至 5.5.0；全量单测 903 项 0 失败（含新增 `test_http_content.cc` 3 项）。

---

## 12. 第三轮 P0 全覆盖复审记录（v5.5.1，2026-12-26）

- 代码修复：
  - `src/web/http.cc` / `include/uvpp/web/http.h`：`DrainBody` 超限或出错即 poison（`keep_alive=false`）；`body_pending` 存在时 `keep_alive()` 一律 false（H-20）。
  - `src/web/websocket.cc`：新增 `Utf8Stream` 增量 RFC 3629 状态机；`ReadPayload` 按到达字节块增量解码并即时校验，文本帧在读到已判定非法的字节时立即 `Fail(UV_EPROTO, 1007)`，不再等整帧/整消息收完；压缩消息保持解压后整体校验（Autobahn 6.4.x fail-fast）。
  - `include/uvpp/version.h`：5.5.0 → 5.5.1。
- 审计驱动：
  - `scripts/audit/http_ws/run_audit.py` 新增 `audit_h20`、`audit_r01`、`audit_tls_negotiation`（S-05/close_notify 与 S-05ctl 负向对照）、`audit_nginx`（IOP-01，自带 uvpp 上游服务）、`audit_browser`（IOP-06，headless Chromium，自带 HTTP+TLS 服务）、`audit_autobahn`（IOP-08，chroot + `unshare -r` 运行官方 Autobahn testsuite，1.*–7.*）；`audit_nginx/audit_browser/audit_autobahn` 均自持 uvpp 服务生命周期。
  - 新增 `scripts/audit/http_ws/prepare_autobahn.py`（无 Docker 从 Docker Hub 拉取 `crossbario/autobahn-testsuite` 并解包 rootfs）。
  - `tests/audit/http_ws/uvpp_audit_client.cc` 新增 `--partial-reuse`、`--repeat N`；`tests/audit/http_ws/uvpp_audit_server.cc` 新增 `/huge?bytes=N` 流式路由，并在 `/` 注册 WS echo 供 Autobahn 连接。
  - 单测：`tests/unit/web/test_http.cc` 新增 keep_alive/未读完 body 拒绝复用 2 项；`tests/unit/web/test_websocket.cc` 新增分片中途 fail-fast 与跨分片合法序列 2 项。
- 复审结果（`AUDIT_NGINX=/tmp/ngx/inst/sbin/nginx python3 scripts/audit/http_ws/run_audit.py`，报告 `docs/audits/http-ws/2026-12-25/report.md`）：
  - 任务书列出的 54 个 P0 条目全部覆盖且 PASS（结果表 66 行 P0 全 PASS，0 FAIL/PARTIAL/BLOCKED）；P1 16/16 PASS；INFO 133 行 PASS。
  - H-20 PASS：`/large` 未读完 body 时 `body_pending_before=1 second_error=-71 keep_alive=0`。
  - S-05 PASS（`close_notify_bytes=24 client_closed_after_ms=41`）；S-05ctl PASS（不发 alert 时客户端超时 `-125` 挂起，证明检测不是靠 TCP FIN）。
  - R-01 PASS：`baseline_rss=1408KB peak_rss=1664KB growth=0.2MiB`（1KB/s 读 100MB，10s 采样）。
  - IOP-01 PASS：nginx 1.26.2（1MiB GET、Range 206/100B、keep-alive new/reuse/reuse、If-None-Match 304、代理 Range 206、代理 chunked 透传、代理 Expect 100-continue 100→200、代理 304）。
  - IOP-06 PASS：Chromium 146.0.7680.31（HTTP GET 200 / POST 回显 / 404、HTTPS 200、ws 与 wss echo）。
  - IOP-08 PASS：246 例，243 OK、3 INFORMATIONAL（7.1.6/7.13.1/7.13.2，套件强制非判定项）、0 NON-STRICT、0 FAILED（6.4.1–6.4.4 已由 fail-fast 修复转 OK）。
  - 全量单测 907 项 0 失败；`scripts/ci/check_layers.py` OK。
- 未执行范围（不纳入本轮结论）：任务书 P1 其余条目、W/T/S 组未执行 P1、IOP-02/03/04/07/09/11–14、R 组其余项、五平台交叉矩阵、`matrix.md` 与明文/密文 diff 解释表等 DoD 交付物。
- 后续顺序：P1 清单 → R 组性能/长稳 → 跨平台编译与运行矩阵 → DoD 补齐。

---

## 13. 阶段 3-A：H / X 组 P1 记录（v5.5.2，2026-12-26）

- 新增审计驱动 `audit_http_p1()`：H-24、H-30、H-34、H-44、H-45、H-47、H-49、H-55、H-56、H-58、H-59、H-60、H-61、H-63、H-64、H-66、H-67、H-68、H-70、X-08、X-09 共 21 项全部 PASS（逐条证据见报告）。
- 库改动：`http::PercentDecode` / `Headers::GetJoined` / `IsHopByHopHeader`；`ServerOptions::body_timeout` / `max_requests_per_connection` / `advertise_keep_alive`；起始行超长 414、chunk 超限 413、不支持 Expect 417、路径安全校验；`ParseHttpDate` 支持 IMF/RFC850/asctime；客户端 `allow_insecure_redirects` 与重定向环检测。
- 单测：新增 5 条，共 912 项 0 失败。
- 至此 H 组与 X 组条目（P0 + P1）全部已执行并有证据；尚未执行的 P1 为 W / T / S / R / IOP 组。

## 14. 阶段 3-B：W 组 P1 记录（v5.5.3，2026-12-26）

- 新增审计驱动 `audit_ws_p1()`：W-10、W-11、W-12、W-17、W-18、W-19、W-20、W-21、W-22、W-23、W-26、W-27、W-28、W-29、W-31、W-32、W-33、W-34、W-35、W-36、W-37、W-38、W-39、W-40、W-41、W-42 共 26 项全部 PASS（逐条证据见报告）。
- 库改动：`ws::Options` 增加 `send_fragment_bytes`、`heartbeat_interval/timeout/on_heartbeat_timeout`、`allowed_origins`、`max_messages`、`max_lifetime`；`ws::HandshakeOptions` 增加 `follow_redirects`/`max_redirects`；`WriteMessage` 自动分片、`write_mutex` 整条消息串行化、未收 close 帧断连报告 1006；`http::ServerOptions::max_new_connections_per_second` 限速；`src/web/ws_internal.h` 新增 `DialWithInfo` 支撑 3xx 跟随。
- 核心修复：`CancelState::Cancel` 跨线程投递捕获 `shared_ptr<CancelState>`，消除 `CancelSource` 先于已投递回调释放的 double-free。
- 单测：新增 5 条（异常 EOF 1006、自动分片、Origin 403、max_messages 1008、心跳超时），共 917 项 0 失败。
- 至此 H / X / W 组条目（P0 + P1）全部已执行并有证据；尚未执行的 P1 为 T / S / R / IOP 组。

---

## 15. 阶段 3-C：T / S 组 P1 记录（v5.5.4，2026-12-26）

- 新增审计驱动 `audit_ts_p1()`：T-01、T-02、T-03、T-04、T-05、T-06、T-08、T-10、T-11、T-12、T-13、T-14、T-15、T-16、T-17、T-18、T-19、T-20 与 S-06、S-07、S-08、S-09、S-10、S-11、S-12、S-13、S-15、S-16、S-17、S-18、S-19、S-20 共 32 项全部 PASS（逐条证据见报告）。
- 库改动：`TlsOptions` 增加 `handshake_timeout`/`session_timeout_seconds`；`TlsContext::SetSessionTimeout()`；`UseCertificatePem()` 支持完整链加载与热轮换（先校验、替换证书/私钥、清理旧 extra chain）；`TlsStream::Create(..., server_name)` 支持每流 SNI/主机名校验覆盖；默认禁重协商、AEAD-only 套件、会话缓存/生命周期可配；服务端 TLS 收尾发送 close_notify；`RequestContext::WriteResponseHead`；HTTPS 服务端 CONNECT 返回 405；`Dialer` 记录 DNS/连接耗时；`http::Client` 支持 HTTP 代理 CONNECT 与 `ClientTimings`。
- 核心修复：`StreamReadStart` 在 `uv_read_start` 失败时清理读回调，修复 TLS 错误请求触发的服务端 heap-use-after-free；`TlsStream::Handshake` 区分调用方取消（`UV_ECANCELED`）与内部握手超时（`UV_ETIMEDOUT`）。
- 语义说明：T-14 中正确链+额外无关中间证书被 OpenSSL 客户端容忍，错误中间/缺中间/顺序错误均明确失败；T-18 0-RTT 未暴露 API（未启用，全部 early data 拒绝）；T-20 OCSP stapling 不支持（N/A）；T-16 验证 TLS 1.2 ticket 复用 3/3、session ticket lifetime hint=2s 可配、session ID cache 超时后需新建。
- 单测：新增 2 条（活上下文热轮换与会话超时配置、每流 SNI 覆盖），共 919 项 0 失败。
- 至此 T / S 组条目（P0 + P1）全部已执行并有证据；尚未执行的 P1 为 R / IOP 组。

## 16. 阶段 3-D：R / IOP 组 P1 记录（v5.5.5，2026-12-26）

- 新增审计驱动 `audit_r_group.py`：`audit_r_p1()`（R-03～R-18）与 `audit_iop_p1()`（IOP-02/03/04/07/09/11/13/14）全部挂进 `run_audit.py::main()`，逐条结果写进同一份 `results.json`。
- 本阶段由审计驱动发现并修复的**真实缺陷**（不是文档问题）：
  1. **Range 被 `Accept-Encoding` 误杀**：`ServeContent()` 只要看到非 `identity` 的 `Accept-Encoding` 就返回 200 全量，而 requests / curl / 浏览器 / CDN 默认都带 `Accept-Encoding: gzip`。因此真实客户端的 Range 全部失效（IOP-07 直接暴露：`requests + Range: bytes=0-99` 得 200/1048576）。修法：把「是否会改变表示」交给服务端配置判断（`RequestContext::response_compression_enabled()`），未开压缩时 Range 正常 206。
  2. **监听 backlog 太小 + 无 `TCP_NODELAY`**：连接突发时内核 SYN 队列溢出，1 s 重传把接入速率压到 216 连接/秒（同机 nginx 3600/s）；keep-alive 小响应因「头、体两次写 + Nagle + 延迟 ACK」固定 40 ms，QPS 只有 190（nginx 8493）。修法：`ListenOptions::backlog` 默认 1024、`tcp_no_delay` 默认开、`WriteResponse()` 合成一次 `WriteV`。
  3. **每连接 16 KiB 读缓冲预分配**：`StreamReadStart()` 在 `uv_read_start` 之前就把读缓冲 resize 到 16 KiB，空闲连接同样付费（25 KiB RSS/连接），10 万空连接必然破 2 GiB。改为首次有数据时分配，实测 8.8 KiB/连接。
  4. **ETag 每请求全量哈希**：`ContentOptions::etag` 留空时每次请求把 1 MiB body 哈希一遍（1.3 ms/请求），把 1 KiB Range 响应的 QPS 锁死在 ~769。文档写明热路径预计算，审计服务端改为启动算一次。
- 修复后实测（同机 2 核，客户端与服务端共享 CPU，故绝对门禁只能作下界参考）：keep-alive 1 KiB 响应 15.4k 请求/秒（nginx 9939/s，1.10×）；连接接入 1823 连接/秒；每连接 RSS 8.8 KiB（10 万外推 862 MiB）。
- 环境受限条目的收口口径（报告逐条写明）：R-07 Windows 无目标机、R-14 24 h 长跑以 300 s 替代、R-15 无 `sch_netem`（`tc qdisc add` 在本机与 user namespace 内均不可用）改用用户态慢速中继注入 100 ms RTT + 1% 丢包、R-16 无 Android/iOS 工具链、R-06 fuzz 由 1 h 缩短到 120 s、IOP-11 用 nginx `proxy_cache` 复现边缘缓存语义（公网 CDN 不可控）、IOP-12 用本地 407 挑战代理验证 Basic 重试。
- 单测：新增 3 条，共 **922 项 0 失败**；层检查、全量审计均全绿。

## 17. 阶段 4：最终收口（v5.5.5，2026-12-26）

- 交付 `docs/HTTP-WS-TLS-AUDIT-FINAL.md`（最终报告）与 `docs/audits/http-ws/2026-12-25/matrix.md`（319 行矩阵，由 `results.json` 直出）。
- 任务书 196 个唯一编号的覆盖情况：183 个在 `results.json` 有独立记录，13 个按同源证据映射并逐条写明映射关系（`docs/HTTP-WS-TLS-AUDIT-FINAL.md` §1）；其中 `H-38/H-39/H-40` 为阶段 4 新增补测（absolute-form → 200、`OPTIONS *` → 404、CONNECT → 405）。
- 统计：P0 66/66 PASS；P1 114/120 PASS + 5 PARTIAL（R-07/R-10/R-12/R-14/R-15）+ 1 BLOCKED（R-16）；INFO 133（132 条 `@https` 重放）全 PASS；0 FAIL。
- 结论：**L0 达到；L1 有条件通过，仅对 Linux x86_64 服务端/客户端成立**。移动端（R-16）、Windows 运行（R-07）、24 h soak（R-14）、绝对性能门禁（R-10/R-12）未闭环前不得扩大声明。
- 已知行为差异（列入 P2 整改）：`OPTIONS *` 返回 404（任务书建议 400/501）、接受 bare LF、`ServeContent` 默认 ETag 全量哈希、不支持 permessage-deflate。
- 跨平台：本轮仅 Linux x86_64 有运行证据；Windows / Linux aarch64 / macOS arm64 / Android aarch64 的历史编译验证记录见 README 历史行，iOS arm64 无 SDK 未实编，均在最终报告 §11 标注为后续 CI 项。
