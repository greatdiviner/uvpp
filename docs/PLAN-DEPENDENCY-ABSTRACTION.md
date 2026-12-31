# 第三方依赖抽象接口与适配器规划

> 目标：**所有第三方依赖尽量收敛到项目自定义的抽象接口 + 适配器实现**，
> 业务/公共 API 不直接依赖第三方库类型，未来替换实现（例如换 QUIC/TLS/KCP/压缩/存储引擎）
> 只改适配器与构建开关，不改业务代码与公共头文件。
>
> 边界：libuv 是 uvpp 的运行时基座，短期不重写事件循环；但把它收敛到 `platform` 层的
> 内部适配边界，公共头文件不新增 libuv 类型，新增能力一律先经过抽象接口。
>
> 状态：规划中（未实施）。排期 **v3.87–v3.91**，位于目录重构（v3.78–v3.82）与元数据存储
> 插件（v3.83–v3.86）之后；目录落位遵循 `docs/PLAN-PROJECT-LAYOUT.md`。

---

## 1. 原则

1. **公共头不泄漏第三方类型**：`include/uvpp/**` 不出现 `ikcp.h`、`msquic.h`、`openssl/*.h`、
   `zlib.h`、`sqlite3.h`、`xlog.h` 等；现有仅通过 `error.h` 引入的 libuv 错误码常量逐步收口为
   uvpp 自有错误码映射（保留兼容别名）。
2. **一个依赖一个抽象接口**：接口只描述 uvpp 需要的语义，不照搬第三方 API；适配器负责类型转换、
   生命周期、错误码映射、线程/回调边界。
3. **运行时/编译时可选可替换**：后端通过配置或 CMake 选项选择；未启用的后端不参与编译，
   请求未编译的后端返回 `UV_ENOTSUP`，绝不静默回退到错误实现。
4. **契约测试统一**：每个抽象接口配一套可复用的 conformance 测试，所有适配器跑同一套；
   失败注入、半开/取消/关闭、边界值必须覆盖。
5. **默认零第三方变化**：默认构型仍为 libuv + 标准库；新增适配层不改变默认依赖与行为。

---

## 2. 依赖清单与抽象设计

| 依赖 | 当前用途 | 目标抽象接口 | 适配器（首个） | 何时需要 |
| --- | --- | --- | --- | --- |
| libuv | 事件循环、句柄、socket、DNS、fs | `platform::LoopBackend` / `HandleCore`（内部缝） | `platform/libuv` | 基础必选，不提供外部插件实现；隔离边界 |
| KCP | 可靠 UDP 传输 | `transport::ReliableDatagramBackend`（会话/收发/时钟/回调） | `plugins/kcp/ikcp` | 需要 KCP 时；默认随 `UVPP_KCP` |
| msquic | QUIC 客户端/服务端 | `quic::Backend`（会话/流/证书/ALPN/配置） | `plugins/quic/msquic` | `UVPP_QUIC=ON` |
| OpenSSL | TLS、证书、摘要/HMAC/随机 | `crypto::Backend` + `tls::Backend` | `plugins/tls/openssl` | `UVPP_TLS` / `UVPP_FILTER_CRYPTO` |
| zlib | 压缩过滤 | `filter::Compressor`（已有接口收口） | `plugins/filter/zlib` | `UVPP_FILTER_ZLIB=ON` |
| SQLite / SQLCipher | 元数据持久化 | `store::MetadataStore`（见元数据规划） | `plugins/store/sqlite` / `sqlcipher` | 对应存储插件 ON |
| Mars xlog | 可选日志后端（独立 mmap 实现已替代） | `log::Sink` / `log::Backend`（已有抽象收口） | `plugins/log/xlog`（历史兼容，默认 OFF） | 仅兼容旧开关时 |
| HTTP/WS、JSON | 自研，无第三方 | 不新增第三方 | — | — |

---

## 3. 各抽象边界

### 3.1 平台层：libuv 隔离

- **接口**：内部 `platform::LoopBackend`/`platform::HandleCore` 不进入公共头；公共 API 保持
  `Loop`/`Handle`/`Stream`/`Timer`/`Resolver`/`Fs` 等自有类型与 `Result<T>` 错误码。
- **规则**：
  - 新增源码禁止在 `include/uvpp/**` 直接 include `<uv.h>`；
  - 错误码从 `uv_*` 常量映射到 `UVPP_E*`（与 libuv 数值兼容的别名），公共文档只承诺 uvpp 错误码；
  - 句柄实现一律在 `src/platform/libuv/` 内，pimpl 不暴露 `uv_*` 成员；
  - 不为“假想的新事件循环”重写 libuv 封装，但保持内部调用点集中，未来替换有单一切口。
- **验收**：头文件扫描无 `<uv.h>` 直接出现在新增公共头；`nm -D` 检查 uvpp 导出符号只含自有 API
  （除明确保留的 `uvpp::` 命名空间符号）。

### 3.2 KCP：`transport::ReliableDatagramBackend`

- **接口职责**：会话创建/销毁、`Send`/`Recv` 回调或轮询、`Update(now_ms)`、RTO/窗口/MTU 配置、
  `Close`、统计（重传/丢包）。
- **适配器**：`plugins/kcp/ikcp` 包装当前 `third_party/kcp`（保留未对齐 UB 修复，不在业务层扩散
  `ikcpcb`）；`KcpStream`/`KcpListener` 只依赖接口。
- **替换路径**：未来可换自研 ARQ 或其他可靠 UDP 库，只需新增适配器 + conformance 测试。
- **验收**：KCP 收发/重传/关闭/取消用例只通过接口；业务和公共头不出现 `ikcpcb`。

### 3.3 QUIC：`quic::Backend`

- **接口职责**：`Client`/`Server`/`Session`/`Stream` 生命周期、打开/接受流、读写与背压、
  0-RTT/迁移 hint 能力查询、证书与 ALPN 配置、错误码映射。
- **适配器**：`plugins/quic/msquic` 封装 msquic 回调到 `Task/Result`；无 QUIC 时返回 `UV_ENOTSUP`。
- **替换路径**：可替换为 quiche/picoquic/自研，公共 API 不变。
- **验收**：同一套 QUIC 会话/流契约测试可指向不同后端；msquic 构型全绿，OFF 构型无符号/依赖。

### 3.4 TLS 与密码学：`crypto::Backend` + `tls::Backend`

- **`crypto::Backend`**：随机、摘要、HMAC、常量时间比较、密钥派生（后续）；适配 OpenSSL，
  业务不直接调用 `RAND_bytes`/`EVP_*`。
- **`tls::Backend`**：客户端/服务端会话、握手推进、明文读写、关闭通知、对端证书与 ALPN 信息、
  mTLS 校验回调；适配 OpenSSL（memory BIO）。
- **替换路径**：BoringSSL/mbedTLS/Schannel 通过新适配器接入；`tls::Stream` 语义不变。
- **验收**：TLS 握手/读写/半关/取消/证书失败测试只依赖接口；`UVPP_TLS=OFF` 无 OpenSSL 查找。

### 3.5 压缩：`filter::Compressor`

- 收口现有 zlib 过滤为 `filter::Compressor` 接口 + `plugins/filter/zlib` 适配器；
  支持按帧压缩/解压、最大输出保护、错误码；业务不直接 include `zlib.h`。
- **验收**：压缩/解压/截断/超限/关闭用例只走接口；`UVPP_FILTER_ZLIB=OFF` 无 zlib 依赖。

### 3.6 元数据存储：`store::MetadataStore`

- 见 `docs/PLAN-METADATA-STORE.md`：核心抽象 + Memory/SQLite/SQLCipher 适配器；
  SQLite 与 SQLCipher 共享驱动代码但不同插件目标，业务不直接依赖 `sqlite3.h`。

### 3.7 日志：`log::Sink`

- 已有 `log::Sink` 收口为唯一日志出口；mmap 日志、Mars xlog 兼容适配器都实现 `log::Sink`；
  业务只写 `UVPP_LOG_*`，不得直接调用第三方日志 API。
- **验收**：关闭 `UVPP_LOG_MARS_XLOG` 后无 Mars 符号；切换 sink 不改业务代码。

---

## 4. 目录与构建约定（与目录重构规划对齐）

```text
include/uvpp/core/            # 公共抽象值类型（无第三方头）
include/uvpp/transport/       # 传输抽象/公共 API
src/platform/libuv/           # libuv 适配实现（内部）
src/adapters/                 # 内部抽象接口 + 通用契约（若不对公共暴露）
src/plugins/kcp/ikcp/         # KCP 适配器
src/plugins/quic/msquic/      # QUIC 适配器
src/plugins/tls/openssl/      # TLS/crypto 适配器
src/plugins/filter/zlib/      # 压缩适配器
src/plugins/store/{memory,sqlite,sqlcipher}/  # 存储适配器
src/plugins/log/{mmap,xlog}/  # 日志适配器
tests/conformance/            # 各抽象接口契约测试
```

- 每个插件用 `uvpp_add_plugin` 声明：源码、公共/内部头、依赖查找、编译开关、测试与安装规则；
- 切换后端只改配置/CMake 选项；如果接口支持运行时分发（如 `store::OpenStore`、`tls`、
  `quic`），通过工厂按枚举选择，未编译返回 `UV_ENOTSUP`；
- 公共头安装包不随可选插件引入第三方头文件或 `INTERFACE_LINK_LIBRARIES` 泄漏；
- 动静态矩阵复用 `UVPP_LINK_DEPS_SHARED` 规则，静态第三方链接进共享 uvpp 时隐藏符号。

---

## 5. 开发排期（v3.87–v3.91）

### v3.87 — 依赖边界盘点与契约骨架

- 产出依赖清单（上述表）与头文件扫描脚本：检查公共头中第三方 include、导出符号泄漏；
- 新增内部适配接口头（KCP/QUIC/TLS/crypto/compress）与 `tests/conformance/` 骨架；
- 补齐 `THIRD_PARTY_NOTICES.md`（KCP 修改说明、libuv/OpenSSL/zlib/msquic/SQLite/SQLCipher 许可）；
- **验收**：默认构型不变、全量测试绿；扫描脚本进入 CI（先告警后阻断）。

### v3.88 — KCP 与 QUIC 适配器

- KCP：`ikcpcb` 只出现在适配器内，`KcpStream`/`KcpListener` 经 `ReliableDatagramBackend`；
- QUIC：`quic::Backend` 抽象 + msquic 适配器，公共 API 不暴露 `msquic.h` 类型；
- **验收**：KCP/QUIC conformance 测试通过；`UVPP_KCP=OFF`/`UVPP_QUIC=OFF` 无对应头与符号。

### v3.89 — TLS、crypto 与压缩适配器

- `crypto::Backend` + `tls::Backend` 抽象，OpenSSL 实现迁移到 `plugins/tls/openssl`；
- `filter::Compressor` 收口 zlib 适配器；
- **验收**：TLS/压缩 conformance 测试、mTLS/轮换回归、结构 fuzz 通过；OFF 构型无 OpenSSL/zlib。

### v3.90 — 存储与日志适配器收口

- SQLite/SQLCipher 驱动代码统一到 `plugins/store/` 适配器（配合 v3.84/v3.85 成果）；
- 日志统一走 `log::Sink`；Mars xlog 仅保留可选兼容适配器；
- **验收**：所有存储后端跑同一套 `MetadataStore` 契约测试；关闭日志插件无对应符号。

### v3.91 — 平台层收敛与全矩阵 CI

- 新增公共头禁止直接 include libuv/第三方头（存量 `error.h` 兼容处理）；
- 导出符号基线检查（`uv_*`/`sqlite3_*`/`SSL_*`/`ikcp_*`/`inflate*` 不泄漏）；
- CI 增加“关闭全部可选依赖”与“逐依赖替换适配器”构型，package-consumer 验证；
- **验收**：全矩阵绿；公共头扫描、符号基线、安装包 consumer 均通过。

---

## 6. 风险与回退

- **抽象过度**：接口只覆盖 uvpp 实际使用的最小语义，不做通用框架；新方法必须有明确调用方；
- **性能回退**：适配层零拷贝路径保留（`WriteShared`/buffer 所有权不复制），热点路径加基准对比；
- **libuv 泄漏存量**：不要求一次清零存量 `<uv.h>`；新增代码严格阻断，存量随模块重构逐步收敛；
- **插件组合爆炸**：CI 只跑代表性组合 + 每插件独立 OFF/ON；构建脚本自动生成开关矩阵；
- **回退**：每个适配器保留原直接调用实现作为临时 fallback（仅限迁移期，默认走适配器），
  若新后端有回归可用构建开关切回上一适配器。
