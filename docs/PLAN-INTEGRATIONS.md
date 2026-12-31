# uvpp 外部服务适配层（SigV4 / protobuf / snappy / S3 / ES / Consul / Prometheus）落地计划

来源：《uvpp 外部服务适配层（SigV4 / protobuf / snappy / S3 / ES / Consul / Prometheus）实现方案与任务书》v1.0（<https://feishu.doubao.com/docx/KwMJdLv2Co6syUxAFVtc62Ljnmb>，抓取时 revision 4）。
定位：`web::Client` 之上的「HTTP API 型外部服务」适配层——S3/MinIO（PCDN 回源拉取、对象存在性检查）、Elasticsearch（日志检索）、Consul（服务发现）、Prometheus remote-write（指标外推）；**零新增第三方依赖**（不引 aws-sdk-cpp / libcurl / protobuf / snappy / nlohmann）。
本文只记录：归属裁决、与仓库现状的差异、批次排期、不可协商项、风险与验收口径；接口签名、算法细节、用例编号一律以任务书为准。

---

## 1. 归属与边界（已裁决）

| 项 | 结论 |
| --- | --- |
| 位置 | `include/uvpp/integrations/`（8 个头：`sigv4.h`、`pb.h`、`snappy.h`、`json_scan.h`、`s3_client.h`、`es_client.h`、`consul_client.h`、`prom_remote_write.h`）+ `src/integrations/`（8 个 `.cc`）+ `tests/unit/integrations/`（8 个测试 + 2 个横切测试 `test_integrations_metrics.cc` / `test_integrations_tls_off.cc`）+ 模块伞头 `include/uvpp/integrations.h` |
| 构建 | `option(UVPP_INTEGRATIONS ... OFF)`；ON 时追加 8 个源文件 + `target_compile_definitions(uvpp PUBLIC UVPP_HAS_INTEGRATIONS=1)`；**默认不编译** |
| 依赖 | 零新增第三方；只依赖本仓模块：`web`（`Client`/`Server`、`http.h` 的 `Method`/`Headers`）、`core`（`hash`/`util`/`cancel`/`timer`/`clock`/`result`/`task`）、`platform`（`url.h`）、`observability`（`MetricSink`）。`UVPP_HTTP=OFF` 时 `UVPP_INTEGRATIONS=ON` 直接 `FATAL_ERROR`（客户端建在 `web::Client` 上） |
| 层登记 | `scripts/ci/check_layers.py` 的 `MODULES` 目前只有十个模块 → 补 `"integrations": {"core", "platform", "transport", "web", "observability"}`；`include/uvpp/integrations.h` 只聚合本模块；**不并进 `uvpp/uvpp.h`**（其注释里的「ten modules」不动，可选层显式 include） |
| 零符号 | `UVPP_INTEGRATIONS=OFF` 时产物无 `uvpp::integrations` 符号，且没有任何 umbrella 头引用 `integrations/*` |
| 不放进 | 不往 `web/` 塞（`web` 是协议栈，`integrations` 是业务适配）、不进 `pcdn::`、不引第二个 socket 路径（不得出现 `uv_tcp_t` 等，代码评审项） |
| 本机前提（已复验） | 当前 `build/` 构型 `UVPP_HTTP=ON`、`UVPP_TLS=ON`（OpenSSL 3 在）、`UVPP_FILTER_ZLIB=ON`、`UVPP_FILTER_CRYPTO=ON`，因此 `hash::Available(kSha256)==true`、`web::Server` 可用 → **算法层单测 + 环回假服务器用例本地可跑**。**无 MinIO / ES / Consul / Prometheus** → 真服务门控用例（`S3TEST_ENDPOINT` 等）标「待环境」；Python `snappy` 若不可导入，交叉验证按任务书跳过并打印原因 |

---

## 2. 与当前仓库的差异与裁决

| # | 项 | 现状 | 裁决 |
| --- | --- | --- | --- |
| 1 | 基线版本 | 任务书按 v5.6.1 写；实况 **v5.6.4** | 以仓库为准。任务书 §1 列的 `web::Client` 能力**逐条核对属实**：`Do(Method, const Url&, vector<pair<string,string>> headers, string_view body, CancelToken)` ✓、`Open(const Url&, CancelToken)` ✓、`ClientResponse{head, content_encoding, decoded, body, url, redirects, reused, timings}` ✓ |
| 2 | `ClientResponse::decoded` 与 `Content-Length` | `http_client.h:130-146` 明确写着：`head` 原样保留线上头，`Content-Length` 是**线上长度**，gzip 解码后 `body.size()` 与之不等 | S3 `GetObject` 的「`Content-Length` ≠ `body.size()` → `UV_EPROTO`」截断判定**只在 `decoded == false` 时做**；`decoded == true` 时只判 `body` 是否为空（任务书 §11-6 没写这条，补进实现与用例） |
| 3 | `util` 编码函数签名 | 真实签名：`int HexEncode(std::string* out, std::span<const std::uint8_t> bytes, bool upper=false)`、`int Base64Encode(std::string* out, std::span<const std::uint8_t> bytes, bool url_safe=false, bool padding=true)`、`int PercentEncode(std::string* out, std::string_view text, std::string_view extra_unsafe={})` | 返回 `int`（0 成功）不是 `Result`；字节入参是 `uint8_t` span（`string_view` 要 `reinterpret_cast`）。调用处**必须检查返回值**，不得假定百分号编码不会失败 |
| 4 | `hash` 的真实签名与可用性 | `hash::Digest(Algorithm, std::span<const std::byte>) -> Result<std::string>`（`std::byte` 不是 `uint8_t`）；`hash::Available(kSha256)` 仅在 `UVPP_HAS_FILTER_CRYPTO`（`UVPP_TLS` 或 `UVPP_FILTER_CRYPTO` 打开）时为真（`src/core/hash.cc:279-292`）；`hash` 没有 HMAC | HMAC-SHA256 用 `hash::Digest(kSha256, …)` 组合实现（放 `sigv4.h/.cc`，导出 `HmacSha256` 供单测）；`hash::Available(kSha256)==false` 时 `sigv4::Sign()` 返回 `UV_ENOTSUP`，绝不静默跳过签名 |
| 5 | 时钟 API | `core/clock.h` 提供的是**顶层** `uvpp::UnixSeconds()` / `UnixMillis()` / `FormatRfc3339`，没有 `uvpp::clock::*` 命名空间 | 任务书 §4.2 的「`uvpp::clock`」按 `UnixSeconds()` 落；时间戳 → `(y,m,d,H,M,S)` 用整型 civil-from-days，**不用 `strftime`** |
| 6 | `Url` / `Method` / `Headers` 位置 | `platform/url.h`：`Url::Parse(string_view)`、`path`（恒以 `/` 开头）、`query`（不含 `?`）、`secure()`、`Authority()/Target()/Origin()`；`web/http.h`：`Method`、`MethodText()`、`MethodFromString()`、`Headers::{Get,GetAll,GetJoined,entries}` | sigv4 / 四客户端直接用 `web`/`platform` 既有类型，不新造 `Method`/`Headers` 等价物 |
| 7 | T4 依赖自相矛盾 | 任务表写「T4 依赖 T3（PercentEncode 已在 util，无需等）」 | **T4 不依赖 T3（`json_scan`）**；只依赖 `util`/`hash`/`clock`/`url`。`json_scan` 只服务 ES/Consul 客户端（S3 的错误 XML 用独立 30 行标签提取器，不用 JSON） |
| 8 | 任务编号引用残迹 | 任务表出现「§17.6 的 38–39」等不存在的编号（§17.6 是分服务的 1–6 条） | 按服务条目对应，不按编号 |
| 9 | `snappy::Encode` 返回类型 | 任务书同时给了 `Result<std::string> Encode(...)`，而 literal-only 编码不可能失败（与 `pb::Writer` 全 `void` 一致） | `Encode(std::string_view) -> std::string`（不失败）；`Decode(std::string_view, std::size_t expected_size) -> Result<std::string>` 保留（只给测试，截断输入 `UV_EINVAL`） |
| 10 | `integrations.sigv4.clock_skew_s` 指标 | 任务书 §10.3 想用响应 `Date` 头反推时钟偏差；仓库 `web` 没有 RFC1123 日期解析器 | v1 **不做**该指标（为一条 gauge 写一个 HTTP 日期解析器不划算），列进 §6；其余 §16 指标全做，未配置 `MetricSink` 时热路径零额外分配 |
| 11 | ES 的 AWS SigV4 变体 | 任务书 §12 末句「留作配置项开关，复用 `sigv4::Sign`」 | v1 只支持 Basic / ApiKey，**不加** `use_sigv4` 开关（避免半成品分支），列进 §6；`sigv4::Sign` 的 `service` 字段已为将来留好 |
| 12 | 测试用假服务器 | 仓库自带 `include/uvpp/web/http_server.h` 的 `web::Server`（`UVPP_HTTP=ON` 时可用） | S3/ES/Consul/Prom 的环回假服务器用例全部基于 `web::Server` 起本地端口，**不依赖外网**；真服务（MinIO 等）一律门控环境变量，未设门控时不得声称已连真服务 |
| 13 | 网关/代理/重定向 | `web::Client` 自带池、重定向、超时、取消 | 四客户端只调 `web::Client::Do`/`Open`，不自行处理重定向与连接复用；S3 的 `range` 用 `Range: bytes=<off>-<off+len-1>` 头（右闭区间），与任务书 §17.5-4 一致 |

---

## 3. 批次划分（T0–T9 → X1–X6）

| 批次 | 覆盖任务 | 交付物 | 依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| **X1 ✅** | T0 | 目录树、`UVPP_INTEGRATIONS` option（`UVPP_HTTP=OFF` 时 ON 即 `FATAL_ERROR`）、`UVPP_HAS_INTEGRATIONS`、空实现、`include/uvpp/integrations.h` 伞头、`check_layers.py` 登记 `integrations` 模块、测试登记 | 无 | ON/OFF 双构型构建通过；OFF 时 `nm` 无 `uvpp::integrations` 符号、无 umbrella 引用；层检查 0 new violation |
| **X2 ✅** | T1、T2、T3 | `pb.{h,cc}`（Writer：varint/zigzag/length-delimited/fixed32/fixed64/nested/packed repeated）、`snappy.{h,cc}`（literal-only + 测试用 Decode）、`json_scan.{h,cc}`（`Find`/`CountArray`/`Unescape`）；单测 §17.1 / §17.2 / §17.3 | X1 | `WriteRequest` golden 逐字节一致；空 repeated 不写标签；`int32(-1)` 10 字节；snappy 空输入 `\x00` + round-trip + 截断 `UV_EINVAL`；`json_scan` 字符串内括号/转义不误命中、深度 65 → `nullopt`、`\u4e2d` → 3 字节；ASan 干净 |
| **X3 ✅** | T4 | `sigv4.{h,cc}`（`HmacSha256`、civil-from-days 时间格式化、`CanonicalRequest`/`StringToSign`/`SigningKey`/`Sign`/`Presign`），单测 §17.4 | X1（**不依赖 X2**） | AWS 官方向量 ≥4 条逐字节一致；S3 路径不归一化 / 归一化两模式；`UNSIGNED-PAYLOAD` 仅 https（`http` 下 `kAuto` 自动切真实哈希，`http` + `kUnsigned` 拒绝）；key 含空格/`+`/中文/`~`；session token 参与签名；闰年/世纪/负数时间戳各一条 |
| **X4 ✅** | T5、T6、T7 | `s3_client.{h,cc}`（Put/Get(Range)/Head/Delete + 错误 XML 提取 + 按段编码）、`es_client.{h,cc}`、`consul_client.{h,cc}`；单测 §17.5 / §17.6 | X3（S3）、X2（ES/Consul） | 环回 `web::Server` 假服务器用例全绿：签名头格式、404→`exists=false`（Head）、Range 头、`decoded==false` 才做截断判定、`<Code>` 提取、按段编码、`path_style`；ES `hits.total` 双形态；Consul `?raw` 不截断、空地址跳过计数。真 MinIO 门控用例标「待环境」 |
| **X5 ✅** | T8 | `prom_remote_write.{h,cc}`（`WriteRequest` 编码 + snappy + 推送 + 标签校验前置）；单测 §17.6 Prom | X2 | 头三件套（`Content-Encoding: snappy`、`Content-Type: application/x-protobuf`、`X-Prometheus-Remote-Write-Version: 0.1.0`）；假服务器解 snappy 再解 protobuf 还原 series；缺 `__name__`/重复 label/空 value 各自 `UV_EINVAL` 且**不发请求** |
| **X6 ✅** | T9 | 四客户端 `MetricSink` 指标、CI 作业（`-DUVPP_INTEGRATIONS=ON` + MinIO 容器门控）、ASan/UBSan、`check_layers.py`、`UVPP_TLS=OFF` 下 `https://` 端点 `Create()` 返回 `UV_ENOTSUP` 用例、CHANGELOG 与本文档落 ⏳→✅ | X4、X5 | §18 的 12 条逐条给证据（代码位置或用例名）；真服务门控项标「待环境」；层检查 0 new violation |

合成工作量按任务书约 **17 人日**（仅作排期参考，不承诺工期）。

与主线的次序：X1–X3 只依赖 `core`/`platform`/`web` 头与既有 `util`/`hash`，可与 PCDN P6、`PLAN-REDIS`、`PLAN-POSTGRES` 并行；X4 交付后 PCDN 的「回源拉取 / 对象存在性检查」即可改走 `S3Client`（当前 P4/P5 的 HTTP(S) 下载器规划仍走 `web::Client`，二者不冲突，S3 是可选源站类型）；X5 是唯一需要 X2 两个编码器的任务。

---

## 4. 不可协商项（写死在实现里）

1. **零新增第三方**：源码、CMake、测试中不得出现 aws-sdk / curl / protobuf / snappy / nlohmann 的 include 或 link（Python `snappy` 只允许作为可选测试交叉验证，缺失即跳过）。
2. **四个客户端只用 `web::Client`**，不得出现第二条 socket 路径（评审项：搜 `uv_tcp_t`、`socket(`）。
3. **错误三层**：非 2xx 是**值** `HttpError{status, code, message}`；`Result` 只承载「没拿到 HTTP 响应」（连接失败、超时、取消）；算法层只可能 `UV_EINVAL` / `UV_ENOTSUP`。
4. **SigV4**：路径**按段** `PercentEncode` 再拼（不得整体编码，`/` 变 `%2F` 是经典的「PUT 成功 GET 不到」）；S3 `normalize_path=false` 原样保留 `.`/`..`/双斜杠；`SignedHeaders` 必含 `host` 与全部 `x-amz-*`；`UNSIGNED-PAYLOAD` 仅 https，http 必须真实 SHA256（`http` + `kUnsigned` 拒绝）；HMAC 中间量**二进制**逐级传递；`x-amz-security-token` 参与签名。
5. **时间格式化不用 `strftime`**：整型 civil-from-days，覆盖闰年/世纪规则/月末/跨年/Unix 0 与负数时间戳；时钟取 `uvpp::UnixSeconds()`。
6. **protobuf**：`int32`/`int64` 负数符号扩到 64 位再 varint（10 字节），zigzag 只用于 `Sint*`；空 repeated 不写标签；`Message` 长度前缀 == 载荷字节数；`double`/`float` 显式小端写字节。
7. **snappy v1 literal-only**：先写 `varint(原长)`，再按 ≤60 字节切片、每片 1 字节 tag `(len-1)<<2`；空输入 `\x00`；copy 匹配器只有达到 70% 压缩门槛才允许合入，且解码器（仅测试）的 copy 必须逐字节前进（可重叠）。
8. **`json_scan`**：区分字符串内外、遇 `\` 跳过下一字符、深度上限 64、零分配返回 `string_view`（指向原 buffer）、重复键取第一个；`Unescape` 仅 BMP，代理对原样保留并计数。
9. **S3**：key 按段编码；`PutObject` 超 `max_body_bytes` → `UV_EMSGSIZE` 不分片；`HeadObject` 404 → `exists=false`（不是错误），`GetObject` 404 → `HttpError{404}`；截断判定只在 `decoded==false` 时做；ETag 去引号但保留 `-N` 后缀。
10. **Consul**：KV 用 `?raw` 拿原始字节（不做 base64 解码）；`KvPut` 按字节比较 `true`/`false`；`HealthService` 空地址实例跳过并计数。
11. **Prometheus**：标签校验前置（`__name__` 存在、label 名不重复、值非空、timestamp 毫秒且非 0），失败 `UV_EINVAL` 且不发请求；2xx 成功、`429` 交调用方退避、不自动重试。
12. **开关组合**：`UVPP_INTEGRATIONS=OFF` 零符号零依赖；`UVPP_HTTP=OFF` 时禁止 `UVPP_INTEGRATIONS=ON`（`FATAL_ERROR`）；`UVPP_TLS=OFF` 时 `https://` 端点 `Create()` 即 `UV_ENOTSUP`，不得静默降级明文；`hash::Available(kSha256)==false` 时 `sigv4::Sign()` 返回 `UV_ENOTSUP`。

---

## 5. 风险（含本仓库实证）

1. **GCC 11.4 协程缺陷**（与 `PLAN-REDIS` 风险 1 同条，`CHANGELOG` 5.6.2 实证）：`co_await http_->Do(Method::kPut, url, headers, body, token)` 这类调用里，构造 `headers`/`url`/`body` 的结果临时量最容易踩「聚合体临时析构双析构」。**准入检查项**：四客户端里请求参数一律先落具名局部量，ASan 跑一遍再合。
2. **SigV4 路径编码整体化**：`/` 变 `%2F`，症状是「PUT 成功但 GET 404/403」。
3. **http + `UNSIGNED-PAYLOAD`**：AWS 只在 TLS 上接受；明文请求必须真实哈希，否则 400 且排查会被误导到密钥上。
4. **HMAC 中间量误用 hex**：最常见的 SigV4 实现错误，官方第一条测试向量就不过。
5. **`json_scan` 字符串内结构字符**：`{"url":"http://a/b?c=d"}` 会跑偏；必须有专门用例。
6. **snappy 重叠 copy 越界**：v1 literal-only 完全绕开；若将来加匹配器，测试解码器必须逐字节前进。
7. **`web::ClientResponse::decoded`**（本仓库实证）：gzip 响应下 `head` 的 `Content-Length` 是线上长度，直接和 `body.size()` 比会误报 `UV_EPROTO`；见裁决 #2。
8. **真服务缺席**：本机无 MinIO/ES/Consul/Prometheus，`S3TEST_ENDPOINT` 等门控用例一律标「待环境」；环回假服务器的覆盖不等于真服务兼容性验收。
9. **`web::Limits::max_body_bytes` 默认 64 MiB**：S3 拉大对象需显式放宽或走 `Open()` 流式；不要以为默认值够用（任务书 §21-12）。

---

## 6. 不做（与任务书 §2.2 一致，另加三条裁决）

JSON DOM / 序列化框架、protobuf 解码与 `.proto` 代码生成、snappy 解码进生产路径（只在测试代码）、S3 Multipart / `ListObjects(V2)` / bucket 管理 / `STREAMING-AWS4-HMAC-SHA256-PAYLOAD` 流式签名、ES scroll / DSL 构造器 / **ES 的 SigV4 认证变体**（裁决 #11）、Consul session/lock/watch/agent 注册、Prometheus remote-read / OTLP / gRPC / HTTP/2、**`integrations.sigv4.clock_skew_s` 指标**（裁决 #10，不解析 `Date` 头）。

---

## 7. 验收口径

| 项 | 口径 |
| --- | --- |
| 双构型 | `UVPP_INTEGRATIONS=OFF/ON` 均从零构建通过；OFF 时 `nm` 无 `uvpp::integrations` 符号、链接线零新增库 |
| 零第三方 | 源码/CMake 搜不到 aws-sdk / curl / protobuf / snappy / nlohmann 的 include 或 link |
| 算法层（本地可验收） | §17.1–§17.4 全部单测本地通过：AWS 官方向量 ≥4 条逐字节一致、golden 字节、snappy round-trip、json_scan 边界；ASan + UBSan 干净 |
| 客户端层（本地环回） | §17.5 的假服务器条目、§17.6 的 ES/Consul/Prom 条目基于 `web::Server` 本地通过；真 MinIO / ES / Consul / Prometheus 门控项标「待环境」 |
| 降级 | `UVPP_TLS=OFF` 时 `https://` 端点 `Create()` 返回 `UV_ENOTSUP`；`hash::Available(kSha256)==false` 时 `Sign()` 返回 `UV_ENOTSUP` |
| 卫生 | `check_layers.py` 0 new violation（含新增 `integrations` 模块）；`UVPP_HTTP=OFF && UVPP_INTEGRATIONS=ON` 被 `FATAL_ERROR` 拦住 |
| 评审项 | 四客户端无第二条 socket 路径；非 2xx 是值不是 `Result` 错误；未配置 `MetricSink` 热路径零额外分配；请求参数先落具名局部量（GCC 11.4） |
---

## 8. 落地记录

### 5.19.0 — X6（T9：指标 / TLS=OFF 用例 / CI / §18 验收证据，2026-12-27）

- **交付物**：4 个客户端 `Options` 增 `std::shared_ptr<metrics::MetricSink> sink`（`include/uvpp/integrations/{s3_client,es_client,consul_client,prom_remote_write}.h`）；`src/integrations/client_util.h` 新增 `detail::ClientMetrics`（`Begin/End/Signed/Counter/Histogram`）；`src/integrations/{s3_client,es_client,consul_client,prom_remote_write}.cc` 在每次 `http_->Do` 前后与业务计数点接入；新增 `tests/unit/integrations/test_integrations_metrics.cc`（3 条）与 `tests/unit/integrations/test_integrations_tls_off.cc`（1 条，仅 `NOT UVPP_TLS` 编入）；`test_s3_client.cc` 增 `minio_roundtrip_gated`（`S3TEST_ENDPOINT` 门控）；`.github/workflows/ci.yml` 增 `integrations-on-minio` job。
- **指标口径**（§16；未配置 sink 时 `ClientMetrics` 全部在空指针分支直接返回，标签字符串与 `steady_clock::now()` 均不发生）：
  - `integrations.http.requests{service=s3|es|consul|prom}` counter，`Begin()` 发；
  - `integrations.http.latency_us{service}` histogram（`us`），`End()` 发；
  - `integrations.http.errors{service,status}` counter，仅当拿到响应且状态非 2xx；
  - `integrations.sigv4.signed` counter（S3 `SignRequest` 成功处）；
  - `integrations.s3.bytes_out` = PutObject 请求体字节、`integrations.s3.bytes_in` = GetObject 响应体字节；
  - `integrations.pb.bytes`、`integrations.snappy.ratio`（histogram）、`integrations.prom.series_sent` / `samples_sent`（Prom `Write` 发送前计数，校验/超限失败不计）。
  - 不做：`integrations.sigv4.clock_skew_s`（§2 #10）、`integrations.json_scan.misses`（任务书标注「低基数才加」，未加，列 §6 之外仅此处说明）。
- **§18 验收 12 条逐条证据**：

| # | 验收项 | 状态 | 证据 |
| --- | --- | --- | --- |
| 1 | OFF/ON 从零构建；OFF 零新增符号、零新增依赖 | ✅ | X1（5.16.0）从零 configure/build 双构型；X6 因 `version.h` 全量重编两棵树（ON 116 TU / OFF 103 TU）均通过；ON 全量 **1339 tests, 0 failed**，OFF **1118 tests, 0 failed**；`nm build/libuvpp.a | grep -c 'uvpp::integrations'` = **0**，`grep -c 'src/integrations' build/build.ninja` = **0**；OFF 链接线无新增库 |
| 2 | 零新增第三方库（aws-sdk / curl / protobuf / snappy / nlohmann 无 include / link） | ✅ | `grep -rnE 'aws-sdk|aws_sdk|curl/curl.h|libcurl|google/protobuf|nlohmann|#include <snappy' include/uvpp/integrations* src/integrations cmake/modules/integrations.cmake` = **0**；`cmake/modules/integrations.cmake` 仅列 8 个本仓 `.cc` |
| 3 | SigV4 AWS 官方测试向量 ≥4 条逐字节一致 | ✅ | `test_sigv4.cc`：`aws_official_get_vanilla_vector`、`aws_official_query_order_vector`、`aws_official_post_vanilla_vector`、`aws_official_header_value_trim_vector`（另有 RFC 4231 HMAC 向量 1 条） |
| 4 | https→`UNSIGNED-PAYLOAD`、http→真实 SHA256 自动切换；http + `kUnsigned` 拒绝 | ✅ | `test_sigv4.cc::unsigned_payload_is_https_only_and_auto_hashes_on_http` |
| 5 | S3 key 按段编码（`/`、空格、中文、`+`、`~` 正确） | ✅ | `test_sigv4.cc::key_encoding_handles_space_plus_cjk_tilde`；`test_s3_client.cc::put_signs_and_encodes_per_segment`、`url_layout_differs_between_path_and_virtual_host_style`；MinIO 门控 `minio_roundtrip_gated` 的 key 为 `目录/带 空格+plus~.txt`（本机未设 `S3TEST_ENDPOINT` 打印 SKIP，**待环境**） |
| 6 | `json_scan` 字符串内括号/冒号不破坏结构；深度上限生效 | ✅ | `test_json_scan.cc::ignores_keys_inside_string_values_and_escapes`、`depth_limit_is_64` |
| 7 | snappy 输出可被标准 snappy 解码（测试解码器 + 可选 Python）；截断输入不崩 | ✅ | `test_snappy.cc::round_trips_sizes_around_chunk_boundaries_and_large_random`（测试内独立 Decode 读回）、`decoder_rejects_truncated_and_length_mismatch`、`short_literal_layout_matches_spec`、`empty_input_is_single_zero_byte`；本机无 Python `snappy` 模块，可选交叉验证**待环境** |
| 8 | Prom `Write` body 可 snappy 解 + protobuf 解还原原始 series | ✅ | `test_prom_remote_write.cc::write_sends_remote_write_headers_and_roundtrips_series`（测试内手写长度 varint + `snappy::Decode` + 独立 protobuf reader） |
| 9 | protobuf 空 repeated 不写标签，与 protoc golden 一致 | ✅ | `test_pb.cc::packed_repeated_matches_raw_concatenation_and_empty_is_omitted`、`write_request_golden_bytes_match_protoc` |
| 10 | 四客户端只用 `web::Client`，无第二条 socket 路径 | ✅ | `grep -rnE 'uv_tcp_t|PQsocket|socket\(' src/integrations include/uvpp/integrations` = **0**；请求均经 `http_->Do/Open`（`web::Client`） |
| 11 | 错误三层：非 2xx 是值（`HttpError`），`Result` 只承载「没拿到 HTTP 响应」 | ✅ | `test_s3_client.cc::get_missing_key_is_an_http_error_value`、`delete_ok_and_forbidden_maps_to_http_error`；`test_es_client.cc::error_body_maps_type_and_reason`；`test_prom_remote_write.cc::status_429_and_400_are_reply_errors_with_body_message`；`test_consul_client.cc::kv_get_missing_key_is_not_an_error` |
| 12 | 指标在未配置 `MetricSink` 时热路径零额外分配 | ✅（结构保证） | `src/integrations/client_util.h` 的 `ClientMetrics::Begin/End/Signed/Counter/Histogram` 首行均 `if (sink_ == nullptr) return {};`/`return;`，标签 `std::string` 与 `steady_clock::now()` 只在该分支之后；四客户端不预拼标签字符串。未配置 sink 的全部既有环回用例（57 条过滤 / 1339 ON / 1118 OFF）行为不变。未做堆分配计数探针（会混入 HTTP 自身分配），证据为代码评审项 |

- **TLS=OFF 用例实测**：
  - `build-notls/` 配置：`cmake -S . -B build-notls -G Ninja -DCMAKE_BUILD_TYPE=Debug -DUVPP_INTEGRATIONS=ON -DUVPP_TLS=OFF -DUVPP_FILTER_CRYPTO=ON -DUVPP_FILTER_ZLIB=ON -DUVPP_POSTGRES=OFF -DUVPP_BUILD_TESTS=OFF -DUVPP_BUILD_EXAMPLES=OFF -DUVPP_BUILD_BENCHMARKS=OFF -DUVPP_LIBUV_PROVIDER=fetch -DFETCHCONTENT_SOURCE_DIR_LIBUV=<build-pg/_deps/libuv-src>`；`grep -c UVPP_HAS_TLS build-notls/build.ninja` = **0**，`UVPP_HAS_DNS=1`/`UVPP_HAS_HTTP=1`/`UVPP_HAS_INTEGRATIONS=1`。启用 `UVPP_FILTER_CRYPTO=ON`/`UVPP_FILTER_ZLIB=ON` 是为了让 SigV4 的 SHA-256 与 snappy 在无 TLS 下仍可用（S3 `Create` 在 SHA-256 不可用时按裁决 #4 返回 `UV_ENOTSUP`，与 TLS 无关）。
  - 独立链接 `build-notls/libuvpp.a` 编译 `test_integrations_tls_off.cc`（不定义 `UVPP_HAS_TLS`）运行：**1 tests, 0 failed**——S3/ES/Consul/Prom 对 `https://` 端点 `Create()` 全部 `UV_ENOTSUP`，`http://` 端点全部创建成功。
  - 与远端 v5.18.1 的关系：`UVPP_TLS=OFF` 构型所需的 `DeflateCodec` 空实现 `Reset()/Prepare()` 由 v5.18.1 补齐；但 v5.18.1 把 `compress.cc` 与 `websocket.cc` 的 `Reset()` 改成 `deflateResetKeep` 引入回归（保留上一消息窗口/哈希，独立 gzip 响应与 no_context_takeover WS 消息会引用对端未见数据、解压失败；rebase 后全量单测 `compress.head_describes_the_encoded_body_it_does_not_send` 报 49 != 80）。本批改回完整 `deflateReset`（zlib 独立复现：ResetKeep 下第二条 gzip / 第三条 WS 消息 inflate 失败），修复后全量单测全绿。
- **指针级证据（本轮实测）**：
  - `./build-pg/uvpp_tests integrations_`：**57 tests, 0 failed**（53 + metrics 3 + gated 1 条 SKIP 按通过计）。
  - ON 全量：**1339 tests, 0 failed**；OFF 全量：**1118 tests, 0 failed**。
  - ASan+UBSan（`test_integrations_metrics.cc` + `test_s3_client.cc` + `test_prom_remote_write.cc` + 8 集成源 + `libuvpp.a`）：**19 tests, 0 failed**，无报告。
  - `check_layers.py`：OK（0 new / 42 grandfathered）；`check_include_guards.py`：228 头全部 `#pragma once`；`src/integrations` 无 `try/catch/throw`。
  - ON 产物：`nm -C build-pg/libuvpp.a | grep -c 'uvpp::integrations::'` = 274；`strings build-pg/libuvpp.a | grep -c '^5.19.0$'` = 2。
- **rebase 到远端 v5.18.1（`1d8d81c`）后复测**（含本批改回 `deflateReset` 修复）：ON 全量 **1339 tests, 0 failed**、OFF 全量 **1118 tests, 0 failed**、ASan+UBSan **19 tests, 0 failed**、TLS=OFF 独立用例 **1 tests, 0 failed**；`compress.head_describes_the_encoded_body_it_does_not_send` 由失败恢复通过。
- **待环境/待远端**：GitHub Actions `integrations-on-minio` 未在本机实跑（**待远端 CI**）；MinIO / ES / Consul / Prometheus 真服务本机缺席（**待环境**）；Python `snappy` 可选交叉验证本机无模块（**待环境**）。
- **收口**：`docs/PLAN-INTEGRATIONS.md` 批次表 X6 标 ✅；本模块任务书 T0–T9 全部落地。下一步可接 `pcdn` 回源 / 对象存在性检查改用 `S3Client`。

### 5.18.0 — X5（Prometheus remote-write，2026-12-27）

- **交付物**：`include/uvpp/integrations/prom_remote_write.h` + `src/integrations/prom_remote_write.cc` + `tests/unit/integrations/test_prom_remote_write.cc`；`integrations.cmake` 追加第 8 个源；`CMakeLists.txt` 登记测试；伞头按 `UVPP_HAS_DNS` 聚合。
- **接口**：`PromWriteOptions{url, username, password, bearer_token, max_batch_bytes=32MiB}`、`PromSample`/`PromSeries`（`PromWriter::Sample/Series` 别名）、`ValidatePromSeries`、`EncodeWriteRequest`、`PromWriter::Create/Write`。`Write` 返回 `Result<VoidReply>`：校验/超限是 `Result` 错误，非 2xx 是 `Reply::error`（与 X4 同一口径；任务书的 `Result<void>` 被 `VoidReply` 取代）。
- **校验前置**：缺 `__name__` / label 名为空 / label 名重复 / label 值为空 / sample `timestamp_ms==0` → `UV_EINVAL`；未压缩 WriteRequest > `max_batch_bytes` → `UV_EMSGSIZE`；两者都零请求。`Create` 拒绝空 url、根路径 url、Basic+Bearer 同配。
- **线上形状**：POST `{url}`，`Content-Encoding: snappy`、`Content-Type: application/x-protobuf`、`X-Prometheus-Remote-Write-Version: 0.1.0`；Basic（`Base64Encode`）或 Bearer；`snappy::Encode(pb::Writer WriteRequest)`；429/400 作为 `Reply::error{status, body 前 512 字节}` 不自动重试。用 `Do()` 而非 `Post()`，避免 Content-Type 被辅助函数覆盖。
- **测试证据**（环回 `web::Server`）：7 条。写入往返用**独立**解码路径验证（手读 snappy 长度 varint → `snappy::Decode` → 测试内自写 protobuf reader），还原 2 条 series 的 label 顺序/值、double 样本与毫秒时间戳、负时间戳十字节 varint；三头精确值；4 类校验错误与超限均零请求；Bearer/Basic 头精确；429/400 状态与正文；`Create` 四种非法组合。
- **实测**（本机 Linux x86_64 / g++ 11.4 / 2 核，版本串 `5.18.0`）：
  - `./build-pg/uvpp_tests integrations_`：**53 tests, 0 failed**（X2/X3 28 + X4 18 + X5 7）。
  - ON 全量（`build-pg/`）：**1335 tests, 0 failed**（原 1328 + 7）。
  - OFF 全量（`build/`）：**1118 tests, 0 failed**；`nm build/libuvpp.a` 中 `uvpp::integrations` 0 个。
  - ASan+UBSan（prom 测试 + 全部 8 个集成源 + `libuvpp.a`）：**7 tests, 0 failed**，无报告。
  - `check_layers.py`：OK（0 new / 42 grandfathered）；`check_include_guards.py`：228 头全部 `#pragma once`。
  - ON 产物：`nm -C build-pg/libuvpp.a | grep -c 'uvpp::integrations::'` = 263；`strings … | grep -c '^5.18.0$'` = 2；OFF `nm` / `build.ninja` 中 `integrations` 均为 0。
  - 真 Prometheus 门控：本机无服务端，**待环境**。
  - rebase 到远端并发提交 `d21d8c9`(v5.17.1)/`ea047d0`(v5.17.2 TLS 修复) 后重跑：ON 全量 **1335 tests, 0 failed**、OFF 全量 **1118 tests, 0 failed**。
- **下一步**：X6（T9）：四客户端 `MetricSink` 指标、CI 作业（`-DUVPP_INTEGRATIONS=ON` + MinIO 容器门控）、`UVPP_TLS=OFF` 下 `https://` 端点 `Create()` → `UV_ENOTSUP` 用例、§18 验收 12 条逐条证据、文档收口。

### 5.17.0 — X4（S3 / ES / Consul 客户端，2026-12-27）

- **交付物**：`include/uvpp/integrations/{http_error,s3_client,es_client,consul_client}.h` + `src/integrations/{s3_client,es_client,consul_client}.cc` + 内部共享头 `src/integrations/client_util.h`（`ToHeaderList`/`Clip`/`XmlTag`/`ParseU64`）；`cmake/modules/integrations.cmake` 追加 3 源；`CMakeLists.txt` 追加 3 测试源；伞头增 `http_error.h` 并在 `UVPP_HAS_DNS` 下聚合三客户端。
- **签名裁决（覆盖任务书）**：任务书写作 `Task<Result<T>>`，但 `Result` 只承载 `int`，无法同时表达「2xx 的值」与「4xx 的状态」。按 §4 #3「非 2xx 是值」一律包一层 `Reply<T>{value, HttpError error}`：`Reply::ok()` 为唯一成功判据，`status==0` 表示 2xx；`Result` 只保留连接失败/超时/取消/截断。`HeadObject` 仍直接返回 `Result<ObjectInfo>`（404 是答案不是错误，`exists=false`）。
- **S3**：`path_style` 决定 `endpoint/bucket/key` 还是 `bucket.endpoint/key`；key 按段 `PercentEncode`（`/` 保留，空格→`%20`）；`ObjectUrl()` 公开出来供 presign/CDN 规则与测试检查布局；`prefix` 去尾 `/`、key 去头 `/`。签名走 `sigv4::Sign(service="s3", normalize_path=false)`，`host`/`content-length` 从签名头列表剔除（`web::Client` 自己写）。超 `max_body_bytes` → `UV_EMSGSIZE` 且零请求；`GetObject` 404 → `Reply.error{404,NoSuchKey}`，`DeleteObject` 404 视为成功；ETag 去引号保留 `-N`；截断判定只在 `!decoded` 时比对 `Content-Length`（不一致 `UV_EPROTO`）。
- **ES**：Basic（`Base64Encode`）与 ApiKey 二选一，同时给 → `UV_EINVAL`；不做 SigV4 变体（`service="es"` 路径已在 `sigv4` 可用，v1 不建半成品分支）。`Index` 有 id 走 PUT、无 id 走 POST 并读回 `_id`；`Bulk` 只补末尾 `
` + `application/x-ndjson`，按 `index/create/update/delete` 四 action 找 `error.reason` 统计 `failed`/`first_error`；`Search` 先试 `hits.total.value`（ES 7+）再试裸数字（ES 6），两条分支各一条用例。
- **Consul**：KV 读 `?raw` 拿原始字节（不 base64、不解析 JSON 数组），404 → `exists=false` 且 `ok()`；写读裸文本 `true`/`false`（不当 JSON）；DELETE 404 视为成功；`HealthService` 地址取 `Service.Address` 否则回退 `Node.Address`，两者都空则跳过计数，顶层数组按下标 `json_scan` 取（上限 4096 条）。
- **测试**：新增 `tests/unit/integrations/client_fixture.h`（`LoopThreadHolder`——**必须 `Start()`**，否则 `LoopThread::loop()` 为 null；`StartHttp/StopHttp`；`SeenRequest` 记录 method/target/body/query/全部 header 小写快照/首次请求体/计数）。三个客户端全部打真实环回 `web::Server` 假服务器，不 mock `web::Client`。
  - `test_s3_client.cc` 8 条、`test_es_client.cc` 6 条、`test_consul_client.cc` 4 条，共 **18 条**。
  - 覆盖：签名头（`Credential=…/s3/aws4_request`、`SignedHeaders=content-type;host;x-amz-content-sha256;x-amz-date`、`x-amz-date` 16、`x-amz-content-sha256` 64）、按段编码（`/bucket/a/b%20c.txt`）、超限零请求、`Range: bytes=10-19` + `206→partial`、GET 404 的 `Code/Message`、HEAD 42 字节/ETag 去引号/404 不算错、DELETE + 403 `AccessDenied`、path vs virtual-host 布局与 `prefix`、`Create` 缺项；ES PUT/POST 动词与 `_id`、`Basic ZWxhc3RpYzpjaGFuZ2VtZQ==`、bulk 补换行 + `taken=1/failed=2/first_error`、`hits.total` 双形态（9 / 7）、400 `error.type`/`error.reason`、双认证拒绝；Consul `?raw` + `raw&dc=dc1` + `X-Consul-Token`、404 不算错、`true` 解析与 DELETE 404、health 的 `Node.Address` 回退与空地址跳过（`instances=2, skipped=1`）。
- **实测证据**（本机 Linux x86_64 / g++ 11.4 / 2 核，版本串 `5.17.0`）：
  - 组内过滤 `./build-pg/uvpp_tests integrations_`：**46 tests, 0 failed**（X2/X3 的 28 + 本批 18）。
  - ON 全量（`build-pg/`，`UVPP_POSTGRES=ON`、`UVPP_TLS=ON`、`UVPP_INTEGRATIONS=ON`）：**1328 tests, 0 failed**（原 1310 + 18）。
  - OFF 全量（`build/`，`UVPP_INTEGRATIONS=OFF`）：**1118 tests, 0 failed**；`nm build/libuvpp.a | grep -c 'uvpp::integrations'` = 0；`grep -c 'src/integrations' build/build.ninja` = 0；`-lpq` 0。
  - ON 产物：`nm -C build-pg/libuvpp.a | grep -c 'uvpp::integrations::'` = 235；`strings … | grep -c '^5.17.0$'` = 2。
  - ASan+UBSan（本批 3 测试源 + 7 集成源 + `libuvpp.a`）：**18 tests, 0 failed**，无报告。
  - `check_layers.py`：OK（0 new / 42 grandfathered）；`check_include_guards.py`：227 头全部 `#pragma once`。
  - 真服务门控（MinIO / ES / Consul）：本机无服务端，**待环境**，未跑。
- **下一步**：X5（T8 `prom_remote_write`，依赖 X2 的 `pb` + `snappy`），随后 X6（`MetricSink` 指标、CI 作业、`UVPP_TLS=OFF` 下 https `Create()` → `UV_ENOTSUP` 用例、§18 验收逐条证据）。
### 5.16.0 — X1 + X2 + X3（2026-12-27）

- **X1 脚手架（T0）**：`include/uvpp/integrations/`、`src/integrations/`、`tests/unit/integrations/` 目录建立；`option(UVPP_INTEGRATIONS ... OFF)` + `UVPP_HAS_INTEGRATIONS=1/0`；`cmake/modules/integrations.cmake` 作为源清单单一来源（本批 4 源；S3/ES/Consul/Prom 客户端在 X4/X5 追加，未建空壳文件）；伞头 `include/uvpp/integrations.h` 只包含本模块头，未改动 `include/uvpp/uvpp.h`；`scripts/ci/check_layers.py` 增 `integrations` 模块与 `core/platform/transport/web/observability` 依赖集合；`UVPP_HTTP=OFF && UVPP_INTEGRATIONS=ON` 在 configure 阶段 `FATAL_ERROR`。
- **X2 编码/扫描（T1–T3）**：`pb.cc`（`pb::Writer` 全量标量 / 嵌套 / packed / 长度自洽；golden `WriteRequest` = `0a220a0e0a085f5f6e616d655f5f12027570121009000000000000f03f1080d095ffbc31`）、`snappy.cc`（literal-only `Encode` + 测试用 `Decode`，按 §2 #9 裁决返回 `std::string`）、`json_scan.cc`（`Find`/`CountArray`/`Unescape`，深度上限 64、零分配、字符串/转义安全）。
- **X3 SigV4（T4）**：`sigv4.cc` 实现 `Sign / Presign / CanonicalRequest / StringToSign / SigningKey / HmacSha256 / FormatAmzDate / FormatDate`；在任务书 `SignOptions` 上增 `extra_signed_headers`（默认仍只签 `host` + `x-amz-*` + `content-type/content-md5`，用于 `get-header-value-trim` 等显式多头场景）；`x-amz-content-sha256` 仅对 `service == "s3"` 自动注入并签名（非 S3 服务保持 AWS 通用签名形状且仍签调用方传入的任意 `x-amz-*`）；`Presign` payload 固定 `UNSIGNED-PAYLOAD`。时钟偏差指标按 §2 #10 不做。
- **测试**：`test_pb.cc` 6、`test_snappy.cc` 5、`test_json_scan.cc` 6、`test_sigv4.cc` 11，共 28 条；AWS 官方 4 条向量均通过 `Sign` 逐字节比对 CanonicalRequest 与 Authorization。
- **实测证据**（本机 Linux x86_64 / g++ 11.4 / 2 核）：
  - ON（`build-pg/`，`UVPP_POSTGRES=ON`、`UVPP_TLS=ON`、`UVPP_INTEGRATIONS=ON`）：全量单测 **1310 tests, 0 failed**（原 1282 + 28）。
  - OFF（`build/`，`UVPP_INTEGRATIONS=OFF`）：全量单测 **1118 tests, 0 failed**；`nm build/libuvpp.a | grep -c 'uvpp::integrations'` = 0；`grep -c 'src/integrations' build/build.ninja` = 0；无新增链接库。
  - ASan+UBSan：28 条 integrations 单测独立二进制 **28 tests, 0 failed**，无报告。
  - 层检查 `check_layers.py`：OK（0 new / 42 grandfathered）；`check_include_guards.py`：全部头 `#pragma once`。
  - `UVPP_HTTP=OFF && UVPP_INTEGRATIONS=ON`：configure 被 `FATAL_ERROR` 拦截。
  - 外部环境：无 MinIO / ES / Consul / Prometheus（X4/X5 才用环回 `web::Server`，真服务门控项仍待环境）；未用 Python `snappy` 交叉验证（按任务书缺失即跳过，本机不视为必需）。
- **下批**：X4（T5–T7：`s3_client` / `es_client` / `consul_client` + 环回假服务器单测，真服务门控标待环境），随后 X5（T8 `prom_remote_write`）、X6（T9 指标 / CI / ASan / 文档收口）。§18 的 12 条验收在 X6 逐条给证据。

---

### v5.95.0 补充（2026-12-30）：`json_scan` 改用 simdjson

`integrations/json_scan` 的 JSON 校验与路径定位不再使用手写扫描器，改为仓库内 `third_party/simdjson`
submodule（`simdjson/simdjson` `v5.6.0`，`singleheader/simdjson.cpp` 在 `UVPP_INTEGRATIONS=ON` 时直接编入
uvpp，私有 include、不暴露公共头、不新增导出依赖）。对外契约保持不变：`Find`/`CountArray` 返回的视图
仍指向调用方原始 buffer，字符串返回值仍是去引号的原始内层字节，最大嵌套深度 64 由 DOM parser
`max_depth=65`（simdjson 的 root 计数比容器嵌套多 1）强制，`Unescape` 仍由本模块实现以保留代理对原样输出。
