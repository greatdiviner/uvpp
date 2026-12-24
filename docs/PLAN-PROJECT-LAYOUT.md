# 项目目录结构重构规划（core / transport / platform / plugins）

> 目标：把当前平铺的 `include/uvpp/`、`src/`、`tests/`、`examples/` 按功能模块收敛到
> **core / transport / platform / plugins** 四个边界清晰的分区；公共头、实现、测试、示例、
> 构建脚本分离；插件按需裁剪；对外 API 与安装包保持兼容；重构后用全量 CI 验证。
>
> 状态：规划中（未实施）。规划基线 v3.65.0，建议排期 **v3.78–v3.82**。
> 与 `docs/PLAN-UNIFIED-TRANSPORT.md`（v3.66–v3.77）的关系：统一传输底座的新增代码从
> 一开始就按本规划的目标分层落位（不新增平铺文件），一次性搬移旧文件放在 v3.78 之后，
> 避免在新功能开发中途大搬迁造成长期冲突。

---

## 1. 现状与问题

当前仓库（v3.65.0）的结构：

```
include/uvpp/        约 97 个公共头全部平铺（外加 detail/）
src/                 约 80 个实现文件全部平铺
tests/               70+ 个测试文件全部平铺
examples/            45 个示例全部平铺
cmake/               Findlibuv.cmake、包配置模板、toolchains/ 混在一起
scripts/             构建脚本（Windows/PowerShell 等）
benchmarks/          离线基准
```

问题：

1. **模块边界不可见**：`core`（错误/结果/任务/取消/事件循环）、`transport`（TCP/UDP/QUIC/KCP/WS）、
   `platform`（OS/FS/DNS/接口/进程）、`plugins`（PCDN/ICE/信令/HTTP/日志等）全靠命名约定，
   无法用构建系统或静态检查阻止反向依赖。
2. **插件裁剪粒度粗**：插件开关是顶层 CMake `if` 里散落的 `target_sources`/`find_package`，
   关闭插件仍要阅读全部源码树才能确定依赖；缺少插件清单（manifest）与自动发现。
3. **测试/示例与模块不对应**：新增模块很难一眼定位该改哪些测试与示例；全量测试编成单个
   `uvpp_tests`，无法单独构建某模块测试。
4. **构建脚本分散**：交叉编译工具链、包配置、平台脚本、CI 逻辑彼此引用，新增目标平台容易漏改。
5. **公共头路径成为事实 API**：`#include <uvpp/xxx.h>` 已被消费者和示例使用，重构时必须保留
   兼容转发头，不能直接移动导致下游源码破坏。

---

## 2. 目标目录结构

```
include/uvpp/
  uvpp.h                      # 伞头（保持路径不变）
  version.h                   # 生成头（保持路径不变）
  core/                       # 基础原语：无传输/平台依赖
    error.h result.h task.h go.h cancel.h clock.h
    handle.h loop.h timer.h async.h poll.h signal.h work.h
    buffer.h codec.h cache.h hash.h heat.h resource.h config.h
    log.h metrics.h metric_sink.h trace.h bandwidth_estimator.h quality.h
    circuit_breaker.h rate_limit.h throttle.h ...
  transport/                  # 传输与连接语义：依赖 core + platform
    stream.h interface.h endpoint.h dialer.h service.h stream_client.h stream_server.h
    tcp.h udp.h pipe.h kcp.h kcp_stream.h quic.h
    tls.h http.h websocket.h http_client.h http_server.h ws_client.h http_pool.h
    transports.h transport_router.h connection_state.h
    ice.h stun.h turn.h nat.h p2p.h p2p_mux.h signaling*.h
  platform/                   # 平台/系统能力：依赖 core，不依赖 transport/plugins
    resolve.h dns.h fs.h os.h process.h random.h interface.h socket_options.h loop_pool.h loop_thread.h
  plugins/                    # 可选上层能力：可单独裁剪
    pcdn/           pcdn_scheduler.h pcdn_server.h deploy_task.h block.h piece.h
    media_http/     compress.h filter.h url.h               # 内容编码/过滤链
    security/       tls_psk.h dtls.h（规划）
    observability/  log_mmap.h                               # 自研 mmap 日志插件
    rpc/            rpc.h（规划）
    transfer/       transfer_range.h（规划）
  detail/                     # 实现细节（不承诺 API，按模块可继续子目录）
src/
  core/ ...
  transport/ ...
  platform/ ...
  plugins/
    pcdn/ ...
    media_http/ ...
    observability/ ...
    rpc/ ...
tests/
  unit/core/ transport/ platform/ plugins/...
  integration/                # 跨模块：HTTP/WS/TLS/ICE/P2P/PCDN 端到端
  package-consumer/           # 安装包消费者（保留独立工程）
  support/                    # test_framework.h / mock / 公共夹具
examples/
  core/ transport/ platform/ plugins/...
cmake/
  uvpp-config.cmake.in version.h.in
  modules/                    # 每个模块/插件一个 .cmake
  toolchains/                 # android/apple/linux/zig 工具链
  Findlibuv.cmake
scripts/
  build/                      # 本地/CI 构建入口
  cross/                      # 交叉编译一键脚本（Windows/Linux/macOS 主机）
  ci/                         # CI 辅助检查脚本（分层检查、头文件转发检查等）
plugins/<name>/               # 可选：插件源码/清单目录（见 §4）
  uvpp-plugin.cmake           # 插件清单：id、开关、源文件、依赖、测试、示例
```

> 说明：表中的头文件归属是**迁移目标**，以实际依赖审计结果为准；个别类型（例如 `Endpoint`
> 同时被 core 的地址抽象与 transport 使用）可按「core 定义值类型、transport 提供连接语义」
> 拆分，迁移前先在 R0 产出精确映射表，不凭文件名拍脑袋。

---

## 3. 分层与依赖规则

允许的依赖方向（箭头表示“可以 include”）：

```
core        -> 仅标准库/libuv 基础类型（不 include transport/platform/plugins）
platform    -> core
transport   -> core, platform
plugins     -> core, platform, transport
```

禁止：

- `core` include `transport`/`platform`/`plugins`；
- `platform` include `transport`/`plugins`；
- `transport` include `plugins`（插件通过注册/回调注入，不得反向依赖）；
- 任意模块 include 另一个模块的 `detail/`（除同一模块内部）。

落实手段：

1. `scripts/ci/check_layers.py`（或 CMake 脚本）：扫描 `include/` 与 `src/` 的 `#include <uvpp/...>`，
   按映射表检查方向；发现反向依赖直接 CI 失败。
2. 头文件自包含检查：每个公共头单独编译（`-fsyntax-only`）且只依赖本层允许的头。
3. 内部 CMake 目标拆分：`uvpp_core`、`uvpp_platform`、`uvpp_transport`、
   `uvpp_plugin_<name>`（OBJECT/STATIC 内部目标），最终统一聚合成 `uvpp`（静态或共享）
   与导出目标 `uvpp::uvpp`；目标间用 `target_link_libraries` 显式声明，
   禁止用全局 `include_directories()` 掩盖依赖。
4. ABI/导出面：公共头中仅 `UVPP_API` 类型导出；内部模块边界不改变外部 namespace。

---

## 4. 插件可裁剪设计

每个可选能力是一个插件，带独立清单（`cmake/modules/plugins/<name>.cmake` 或
`plugins/<name>/uvpp-plugin.cmake`）：

```cmake
uvpp_add_plugin(NAME pcdn
  OPTION UVPP_PLUGIN_PCDN
  DEFAULT ON
  SOURCES src/plugins/pcdn/...
  HEADERS include/uvpp/plugins/pcdn/...
  TESTS tests/unit/plugins/pcdn/...
  EXAMPLES examples/plugins/pcdn/...
  DEPENDS uvpp_core uvpp_transport uvpp_platform
  EXTERNAL_DEPS ""            # 例如 quic -> msquic，tls -> OpenSSL 3
)
```

规则：

- 插件开关统一命名 `UVPP_PLUGIN_<NAME>`（大小写不敏感的唯一映射）；**保留旧开关为别名**：
  `UVPP_HTTP`/`UVPP_KCP`/`UVPP_QUIC`/`UVPP_TLS`/`UVPP_PCDN` 等继续生效，内部映射到对应插件，
  configure 日志打印「旧开关 -> 新插件」映射，至少保留到 3.x 生命周期结束。
- 关闭插件时：不添加其源文件、不查找其外部依赖、不安装其公共头/插件清单；对应符号不进入库，
  调用方在链接期或运行期按既有错误码语义得到 `UV_ENOTSUP`/未定义（保持与当前关闭行为一致）。
- 插件之间不得互相 `#include` 公共/私有头；需要协作时通过 `core`/`transport` 的接口或回调。
- 插件可独立测试/独立示例：`cmake --build build --target uvpp_plugin_pcdn_test`；
  全量测试目标仍聚合成 `uvpp_tests` 以保持 CI 兼容。
- 第三方依赖声明集中在插件清单与 `THIRD_PARTY_NOTICES.md`，关闭插件不触发 `find_package`
  （QUIC/msquic、TLS/OpenSSL、zlib、Mars xlog 等）。

---

## 5. 对外 API 兼容策略

重构是**物理布局 + 构建组织**调整，不是公共 API 重命名：

1. **旧 include 路径永久保留转发头**（至少整个 3.x）：
   `include/uvpp/stream.h` 变成：
   ```cpp
   #pragma once
   #include <uvpp/transport/stream.h>
   ```
   所有原 `#include <uvpp/xxx.h>`、`uvpp::` 命名空间、类/函数签名、错误码语义不变。
   新代码鼓励使用新路径；安装包同时安装转发头，`uvpp/uvpp.h` 包含全部新路径。
2. **旧 CMake 选项与变量继续有效**：`UVPP_BUILD_SHARED`、`UVPP_DEPS_SHARED`、`UVPP_BUILD_TESTS`、
   `UVPP_BUILD_EXAMPLES`、`UVPP_LIBUV_PROVIDER`、`UVPP_TLS`、`UVPP_QUIC`、`UVPP_KCP`、
   `UVPP_HTTP`、`UVPP_FEC`、`UVPP_DNS`、`UVPP_FS`、`UVPP_FILTER_ZLIB`、`UVPP_FILTER_CRYPTO`、
   `UVPP_METRICS`、`UVPP_LOG_MMAP`、`UVPP_LOG_MARS_XLOG`、`UVPP_MSQUIC_ROOT` 等名称与默认值不变。
3. **安装包目标不变**：`find_package(uvpp 3.x)` 仍得到 `uvpp::uvpp`；安装路径
   `include/uvpp/...`、`lib/cmake/uvpp/...` 不变；`tests/package-consumer/` 必须继续只靠
   `CMAKE_PREFIX_PATH` 配置/构建/运行通过。
4. **ABI 基线**：共享库 `SONAME` 维持 `libuvpp.so.3`；R1 前后用导出符号快照
   （`nm -D --defined-only` 排序 diff）确认只有新增/无意外删除；若确实需要移除符号，
   在 CHANGELOG 标 BREAKING 并升级主版本（不在 3.x 内做）。
5. **旧测试/示例不改逻辑**：R1 只改 include 和 CMake 路径，测试断言不改，证明行为未变；
   新增测试只针对新分层/插件裁剪/转发头。

---

## 6. 分阶段实施计划（v3.78–v3.82）

### R0 / v3.78 — 盘点与守护基线

- 产出 `docs/LAYOUT-MAP.md`：97 个头文件 + 源文件 -> `core/transport/platform/plugins` 精确映射；
- 新增 `scripts/ci/check_layers.py`（初版只报告，不阻断），列出当前跨层 include；
- 记录基线：`nm -D` 导出符号、安装清单、公共头列表、测试数（709/730）与 45 示例；
- 在 CI 增加 `layout-check` 草稿作业（允许失败，仅提示）。
- **验收**：映射表覆盖 100% 公共头；默认构建/test 不变。

### R1 / v3.79 — 公共头与实现的物理迁移（兼容转发头）

- 按 `LAYOUT-MAP` 移动 `include/uvpp/*.h` 到 `core/`、`transport/`、`platform/`、`plugins/` 子目录；
  原路径全部生成转发头；
- 移动 `src/*.cc` 到对应 `src/<layer>/[plugin]/`，更新内部 include 为稳定新路径；
- `detail/` 按归属下沉（如 `core/detail`、`transport/detail`），对外 `uvpp/detail/*` 保留兼容转发；
- 安装规则递归安装全部公共头与转发头；`uvpp/uvpp.h` 更新为新路径。
- **验收**：**不改测试与示例**编译后全量通过；旧 include 路径与新 include 路径各写一个编译用例；
  `check_layers.py` 无违规；导出符号 diff 与基线一致（允许新增转发无关符号为 0 变化）。

### R2 / v3.80 — CMake 模块化与插件清单

- 拆分 `cmake/modules/`：`core.cmake`、`transport.cmake`、`platform.cmake`、`plugins/<name>.cmake`；
- 建立内部目标 `uvpp_core` / `uvpp_platform` / `uvpp_transport` / `uvpp_plugin_*`，
  聚合成 `uvpp` 与 `uvpp::uvpp`；保持静态/共享与 `UVPP_DEPS_SHARED` 四组合行为；
- 插件开关迁移为 `UVPP_PLUGIN_<NAME>`，旧开关映射别名；自动发现插件清单；
- 加 `uvpp_plugin_<name>` 独立测试/示例目标。
- **验收**：四组合（static/shared uvpp × static/shared deps）全部构建通过；旧选项逐个等价；
  关闭某插件后 configure 日志确认未查找其外部依赖、未编译其源文件；
  `check_layers.py` 在 CI 强制阻断。

### R3 / v3.81 — 测试、示例、脚本按模块归位

- 测试文件迁移到 `tests/unit/<layer>/[plugin]/`，跨模块用例到 `tests/integration/`，
  公共夹具 `tests/support/`；测试框架保持 `test_framework.h` 兼容宏；
- 示例迁移到 `examples/<layer>/[plugin]/`，`examples/CMakeLists.txt` 按模块生成目标；
- 构建/交叉脚本整理到 `scripts/build/`、`scripts/cross/`、`scripts/ci/`；
- 更新 CMakePresets/CI 路径引用。
- **验收**：测试数量与 R0 基线一致（709/730）；45 个示例全部构建并 exit 0；
  一键交叉编译脚本与 Windows/Linux/Android/macOS 基础验证路径不回归。

### R4 / v3.82 — 插件目录收口与全量 CI

- 可选：把插件实现/测试/示例进一步收进 `plugins/<name>/`（清单自包含），顶层 CMake
  只保留发现逻辑；评估收益后再决定是否执行，不做无收益的二次搬迁；
- 清理残余平铺文件；`docs/LAYOUT-MAP.md` 更新为最终布局；README/目录结构说明/THIRD_PARTY 更新；
- 全量 CI 矩阵：Linux GCC/Clang（默认、shared、四组合）、Ubuntu 22.04 容器、Windows MSVC
  Debug/Release、macOS arm64、Android arm64、iOS 基础验证、QUIC/TLS/Zlib/Log/Metrics 开关、
  package-consumer、旧头转发编译、分层检查。
- **验收**：全矩阵绿；`find_package(uvpp)` 旧消费者不修改源码即可通过；无 BREAKING 记录。

---

## 7. CI 与验证清单

| 检查 | 内容 | 失败即阻断 |
| --- | --- | --- |
| 分层检查 | `check_layers.py` 扫描 include 方向 | 是 |
| 头文件自包含 | 每个公共头与新路径头单独 `-fsyntax-only` | 是 |
| 转发头兼容 | 每个旧路径生成 `#include <新路径>` 并可编译 | 是 |
| 旧选项等价 | 遍历旧 CMake 选项 -> 新插件开关，检查配置/编译行为 | 是 |
| 插件裁剪 | 每个插件 OFF 全量构建 + ON 对应测试；OFF 时无依赖查找 | 是 |
| 安装包消费者 | `tests/package-consumer` 仅靠 `CMAKE_PREFIX_PATH` | 是 |
| 符号基线 | 共享库导出符号 diff 无意外减少 | 是 |
| 全量测试/示例 | 默认构型 + QUIC 构型；示例 exit 0 | 是 |
| 跨平台交叉 | Linux x64/aarch64、Android armv7/arm64、macOS/iOS 基础库 | 是 |

---

## 8. 风险与回退

- **风险 1：公共头路径迁移破坏消费者** -> 全部旧路径保留转发头，R1 单独提交可回退；
  测试同时编译旧/新路径。
- **风险 2：CMake 内部目标拆分改变链接顺序/符号导出** -> 保持最终 `uvpp::uvpp` 聚合目标与
  `UVPP_API` 导出规则不变；用符号快照与 package-consumer 验证；按插件逐批迁移，每批可独立回退。
- **风险 3：分层判定争议导致反复搬迁** -> R0 先产出映射表并冻结；后续改动只允许在新目录内调整，
  不再搬旧文件。
- **风险 4：插件间隐式依赖** -> `check_layers.py` 禁止插件互相 include；需要协作走
  core/transport 接口或可注册回调。

---

## 9. 给 Agent 的一句话计划

> 在不破坏任何消费者源码与 `uvpp::uvpp` 包接口的前提下，把平铺的 uvpp 仓库重组为
> `core / transport / platform / plugins` 四层，公共头用旧路径转发保持兼容、实现/测试/示例/脚本
> 按层归位、插件清单化可裁剪，并以分层检查、符号基线、四组合构建、全量 CI 与 package-consumer
> 验证重构无回归。
