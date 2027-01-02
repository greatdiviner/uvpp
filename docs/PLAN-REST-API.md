# uvpp REST API 客户端 / 服务端落地计划（JSON 依赖：minijson）

来源：2027-01-02 用户指示「开发 rest api client、server，json 库依赖 minijson」。
定位：PCDN 后端与 uvppd 的**管理面（control/ops plane）**接口层——配置查询、任务下发、状态与指标
查询这类"人看、脚本调、监控打"的接口。它**不替代**服务之间的 protobuf RPC：内部东西向走
`proto/`（PLAN-PROTOBUF），对外/对运维的南北向走 REST + JSON。

本文只记录归属裁决、依赖口径、批次排期、不可协商项与验收标准；具体签名在实现时按 API-REFERENCE
的既有风格补齐，不在这里预写代码。

---

## 1. 归属与边界（已裁决）

| 项 | 结论 |
| --- | --- |
| 服务端 | `include/uvpp/web/rest_server.h` + `src/web/rest_server.cc`，命名空间 `uvpp::web::rest`；**薄封装**现有 `uvpp::web::Server`（`Listen` / `Serve` / `RequestContext::Respond*`），不另起 HTTP 栈 |
| 客户端 | `include/uvpp/web/rest_client.h` + `src/web/rest_client.cc`，命名空间 `uvpp::web::rest`；薄封装现有 `uvpp::web::Client`（`Get/Post/Put/Del/Do`、`Prewarm`、重试） |
| 伞头 | `include/uvpp/web.h` 里追加两个 include；不新建顶层伞头，`uvpp/uvpp.h` 不动 |
| JSON | **唯一依赖 minijson**（单头 `mjs.h`，submodule `third_party/minijson`）；REST 层不得出现第二套 JSON（不许 `#include <simdjson.h>`、不许 nlohmann） |
| 与 simdjson 的关系 | simdjson 仍只服务 `-DUVPP_INTEGRATIONS=ON` 的既有路径（`integrations/`），**不进** `web/` 层；两层各用自己的 JSON 库，互不 include，靠 `check_layers.py` 保证没有反向依赖 |
| 与 protobuf 的关系 | 内部服务间 RPC 继续 protobuf；REST 只在"客户端不是 gRPC 客户端"的场景出现（运维脚本、浏览器、第三方回调） |
| 构建 | 复用 `UVPP_HTTP`（默认 ON）；**不新增** option；`third_party/minijson` 以 submodule 存在，随 `UVPP_HTTP=ON` 一起编入，不引 CMake target、不导出依赖 |
| 层登记 | `check_layers.py`：`web` 模块新增 `rest_server` / `rest_client` 两个文件；不新增跨模块边（`web` 已可依赖 `core` / `log` / `transport`） |

## 2. minijson 依赖口径（不可协商）

1. **形态**：单头 `mjs.h` + 其内核（yyjson）随头分发；仓库里以 submodule 固定在
   `third_party/minijson`，pin 到 **1.0.0**（minijson 的公开 API 自 1.0.0 起冻结：1.x 只增不改，
   破坏性变更只进 2.0.0）。upstream：`https://github.com/greatdiviner/minijson`。
2. **只读头**：`include` 路径由 `CMakeLists.txt` 的 `target_include_directories` 加
   `third_party/minijson/singleheader`（或仓库实际布局下的单头目录），**不**生成库目标、不装头、
   不进 `uvpp.pc`。
3. **不泄漏**：公共头**只**在 `.cc` 里 include `mjs.h`；`rest_server.h` / `rest_client.h` 对外只出现
   `uvpp::` 自有类型（`Json` 视图类型若必须出现，就用 pimpl/前向声明包一层，与 ngtcp2/OpenSSL
   的处理方式一致）。
4. **零符号与零头污染**：`UVPP_HTTP=OFF` 时产物里没有 `web::rest` 符号、没有 `mjs_*` 未定义符号；
   `grep -r simdjson include/uvpp/web` 必须为空。
5. **不做的兼容**：minijson 与 simdjson 之间不做互转层、不做统一 `JsonValue` 抽象——两层的用途不
   重叠（一层解析内部 integration 报文，一层解析 REST 报文）。

## 3. 批次排期

| 批次 | 交付 | 验收 |
| --- | --- | --- |
| R1 | submodule `third_party/minijson`（pin 1.0.0）+ include 路径 + `include/uvpp/web/rest.h` 伞头骨架 + `check_layers.py` 登记 + `UVPP_HTTP=OFF` 时零符号校验 | 默认树能 `#include <uvpp/web/rest.h>` 编过；`UVPP_HTTP=OFF` 树链接线无 `mjs` 符号 |
| R2 | 服务端路由：`Router`（`Add(Method, "/v1/rooms/:id/members", handler)`，支持路径参数与 query）+ 方法不匹配 405 + 未命中 404 | 6 条用例：精确匹配 / 参数捕获 / query 解析 / 405 / 404 / 尾斜杠规范 |
| R3 | 服务端 JSON 绑定：请求体解析（`mjs` DOM）、`Result<T>` → 状态码映射（`UV_EINVAL`→400、`UV_ENOENT`→404、`UV_ENOSPC`→413、`UV_EPERM`→403、其他→500）、响应序列化走 `RespondJson` | 8 条用例：正常 200/token 错误 400/体过大 413/未知字段策略/响应头 `content-type`/空体/非法 UTF-8/错误体不透传内部错误码文本 |
| R4 | 客户端：`rest::Client`（`Get/Post/Put/Del` + `Result<Response>`，请求体由 `mjs` 序列化，响应体反序列化到调用方提供的 `mjs` doc）；超时、`CancelToken`、复用 `web::Client` 的连接池与重试 | 6 条用例：与本进程 R2/R3 起的 server 对打；超时返回 `UV_ETIMEDOUT`；`CancelToken` 取消；非 2xx 不抛、按状态码返回；大 body 流式读取；keep-alive 复用连接（`Prewarm` 命中） |
| R5 | 运维面中间件：`X-Request-Id` 透传（没有就生成，进 `uvpp::log` 的日志字段）、访问日志（方法/路径/状态/耗时/字节数）、body 上限、CORS 预检 | 4 条用例：请求 id 透传到 processor/响应头/日志；访问日志字段齐全；超限 413 且连接不挂；OPTIONS 预检 204 |
| R6 | 与 PCDN 服务对接一条真实路由（`GET /v1/pcdn/nodes`、`POST /v1/pcdn/tasks`，数据来自 `pcdn::resource` 与任务下发）+ `uvppload` 一个 REST 场景 + 文档（API-REFERENCE / DESIGN / CHANGELOG） | 端到端用例 2 条；`uvppload` 场景跑出数字；六条 CI 全绿 |

## 4. 不可协商项

- **不引第三方 REST 框架**（cpp-httplib、pistache、Drogon、crow 一律不引）；HTTP 栈只用仓库已有的
  `web::Server` / `web::Client`。
- **不引第二个 JSON 库**；minijson 是 REST 层唯一 JSON 依赖。
- **不做 OpenAPI/Swagger 生成与校验**、不做客户端代码生成、不做 JSON Schema 校验（列进 §6）。
- **不做 HTTP/2、不做 WebSocket**：REST 层跑在现有 HTTP/1.1（含 TLS）之上；WSS 是信令面的事
  （PLAN-SIGNALING S6b）。
- 服务端**不得**把内部错误码/堆栈/文件路径写进响应体；错误体固定 `{"error":{"code":"...","message":"..."}}`。
- 客户端**不得**默认重试非幂等方法（`POST` 只在调用方显式开启时重试）。
- 每一批都必须能在 `UVPP_HTTP=OFF` 与默认树上分别编过；REST 相关代码整段被 option 裁掉，
  不允许"运行时才发现没开"。

## 5. 风险与已知坑

1. **minijson 与 yyjson 的同名符号**：minijson 内核就是 yyjson，若将来有别的依赖把 yyjson 编进同一
   链接单元会出现重复符号。R1 就要验证"编进 uvpp 后 `nm` 里 `yyjson_*` 只有一份"。
2. **单头体积与编译时间**：`mjs.h` 只允许被 `rest_server.cc` / `rest_client.cc` 两个 TU include，
   不许进任何公共头——否则每个包含 `uvpp/web.h` 的 TU 都会被它拖慢（本机 2 vCPU，全量重编代价
   已多次踩过）。
3. **`RequestContext` 的响应只能写一次**：错误路径要保证"处理器返回错误时没人已经写过头"，
   R3 用"先算完再写"的顺序实现，不做流式错误。
4. **访问日志与现有 log 模板的字段名**：`X-Request-Id` 落到日志时沿用 `PLAN-LOG-TEMPLATE` 已定的
   `trace_id` 字段，不新造第二套名字。

## 6. 不做（明确排除）

- OpenAPI 描述文件的生成、校验、文档站渲染。
- 从 IDL 生成客户端 SDK。
- HTTP/2、HTTP/3 的 REST 入口（QUIC 只用于信令面与 P2P 数据面）。
- 认证授权体系（JWT/OAuth/mTLS 策略引擎）：R1–R6 只留一个"鉴权钩子"位置，具体策略等用户定。
- 限流、熔断、缓存层（属服务侧策略，不是 REST 层职责）。
