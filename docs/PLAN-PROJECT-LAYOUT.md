# 项目目录结构重构规划（按模块划分目录）

> 状态：**开发计划（待实施）**。基线：v4.19.1（公共头 142 个：根目录 126 个文件含
> 根入口 `uvpp.h` / `version.h`、原有 `transport/` 14 个头与 `transfer/` 2 个头；
> 另有 `detail/` 8 个内部头；`src/` 125 个文件；测试 104 个源文件、当前 **860 个用例**；
> 示例 54 个）。
>
> 目标：在不改变 `uvpp::` 命名空间、公共符号、CMake 包接口与任何消费者源码的前提下，
> 把当前平铺在 `include/uvpp/`、`src/`、`tests/`、`examples/` 下的文件按功能模块迁入
> 独立子目录，旧 `include/uvpp/<name>.h` 全部保留为转发头；实现、测试、示例与构建清单
> 同步归位，并用分层依赖检查、全量测试、安装 consumer、跨平台与裁剪矩阵验证无回归。
> 建议排期 **v4.20.0–v4.24.0**（每阶段一个独立可回退提交）。

---

## 1. 现状与问题

截至 v4.19.1：

```
include/uvpp/          根目录 126 个头平铺 + transport/（14 头）+ transfer/（2 头）+ detail/（8 个内部头）
src/                   125 个实现文件，仅 src/transport/、src/transfer/ 已有子目录
tests/                 104 个 test_*.cc 平铺 + tests/unit/transport/ 10 个文件 + package-consumer
examples/              54 个示例平铺
cmake/                 Findlibuv.cmake、安装/包配置模板、toolchains 混杂
scripts/               构建与检查脚本数量少且未按用途分类
docs/                  设计与计划文档（保留不动）
```

问题：

1. **模块归属不可见**：公共头与实现全部平铺，`core / platform / transport / web /
   p2p / signaling / pcdn / resilience / observability / rpc` 十个模块只能靠文件名猜；
   新增文件容易随手放根目录，依赖方向无法自动检查。
2. **构建清单与文件树脱节**：`CMakeLists.txt` 是单文件长列表，模块裁剪开关散落；关闭
   某个特性时难以确认到底编了哪些源文件。
3. **测试、示例与模块不对应**：新增模块很难一眼定位对应测试/示例；只有 `tests/unit/transport/`
   部分归位。
4. **旧 `core/transport/platform/plugins` 计划已过时**：原 `PLAN-PROJECT-LAYOUT` 以 v3.65
   为基线，写的是 97 个头/709 用例；本次按当前 v4.19.1 文件清单重新盘点（含已存在的
   `include/uvpp/transport/` 与 `include/uvpp/transfer/`），以「功能模块」为一级目录，
   旧四分区计划作废并由本文件替代。
5. **公共头路径已是事实 API**：`#include <uvpp/xxx.h>` 被示例、测试与下游消费者直接使用，
   迁移必须保留兼容转发头，只改变物理位置和内部 include 路径。

---

## 2. 目标目录结构

```
include/uvpp/
  uvpp.h  version.h          # 根入口不动（伞头 / 版本头，稳定公开路径）
  core/                      # 基础运行时、协程、通用值类型（无上层依赖）
  platform/                  # OS / FS / DNS / 进程 / 网卡 / socket 选项 / URL
  transport/                 # Stream/Endpoint/TCP/UDP/Pipe/TLS/DTLS/QUIC/KCP 与统一传输管理
  web/                       # HTTP/1.1、WebSocket、连接池、压缩与过滤器链
  p2p/                       # STUN/TURN/ICE/NAT/UVNP/P2P 数据面与迁移
  signaling/                 # 信令帧、会话、路由、策略、发现与集群目录
  pcdn/                      # piece/block 缓存、取片调度、出片服务、部署任务、分片传输
  resilience/                # FEC、探测、质量评估、限速、熔断、流量镜像
  observability/             # 日志、指标导出、追踪埋点
  rpc/                       # RPC 帧与调用封装
  detail/                    # 现有内部头过渡区（后续按模块下沉，见 R4）
src/
  core/ platform/ transport/ web/ p2p/ signaling/ pcdn/ resilience/ observability/ rpc/
tests/
  support/                   # test_framework.h、chaos.h、test_main.cc 等公共夹具
  unit/<module>/             # 模块单元测试（沿用 tests/unit/transport/ 现有约定）
  integration/<area>/        # 跨模块端到端：http/ws/tls/p2p/pcdn/uvnp 等
  package-consumer/          # 独立 find_package 消费者，位置不变
examples/<module>/           # 按模块归位的 54 个示例
benchmarks/ third_party/ docs/   # 位置不变
cmake/
  modules/<module>.cmake     # 每模块头/源/宏/开关清单（单一来源）
  toolchains/                # 交叉编译工具链
  Findlibuv.cmake uvpp-config.cmake.in
scripts/
  build/ cross/ ci/          # 本地构建、交叉编译、分层/头文件检查脚本
```

详细头文件归属（根目录 124 个模块头 + 既有 `transport/` 14 头 + `transfer/` 2 头 = 140 个模块头；
根入口 `uvpp.h` / `version.h` 不迁移）：

| 模块 | 数量 | 目标头文件（原文件名不变，实际路径为 `include/uvpp/<module>/<name>.h`） |
| --- | ---: | --- |
| `core` | 31 | `async.h` `buffer.h` `cache.h` `cancel.h` `clock.h` `codec.h` `combinators.h` `config.h` `context.h` `coro_io.h` `error.h` `export.h` `go.h` `handle.h` `hash.h` `loop.h` `loop_pool.h` `loop_thread.h` `mock_stream.h` `phases.h` `poll.h` `result.h` `select.h` `signal.h` `stall.h` `stream.h` `task.h` `timer.h` `tlv.h` `util.h` `work.h` |
| `platform` | 9 | `dns.h` `fs.h` `interface.h` `os.h` `process.h` `random.h` `resolve.h` `socket_options.h` `url.h` |
| `transport` | 40 | `connection_state.h` `datagram.h` `dialer.h` `dtls.h` `endpoint.h` `kcp.h` `kcp_auth.h` `kcp_migration.h` `kcp_stream.h` `kcp_v2.h` `path_mtu.h` `pipe.h` `quic.h` `service.h` `stream_client.h` `stream_server.h` `tcp.h` `tls.h` `transport.h` `transport_address.h` `transport_context.h` `transport_manager.h` `transport_node.h` `transport_router.h` `transports.h` `udp.h` + 既有 `transport/access_policy.h`、`address.h`、`capabilities.h`、`context.h`、`kind.h`、`manager.h`、`metrics.h`、`migration.h`、`node.h`、`path_set.h`、`qos_policy.h`、`security_profile.h`、`stream_adapter.h`（已在目标模块内，路径保留） |
| `web` | 9 | `compress.h` `filter.h` `http.h` `http_client.h` `http_pool.h` `http_server.h` `http_service.h` `websocket.h` `ws_client.h` |
| `p2p` | 17 | `ice.h` `nat.h` `p2p.h` `p2p_crypto.h` `p2p_kcp.h` `p2p_metrics.h` `p2p_mux.h` `p2p_negotiate.h` `p2p_path.h` `p2p_scenario_metrics.h` `p2p_signaling_wire.h` `p2p_socket_group.h` `p2p_transport.h` `p2p_udp.h` `p2p_wire.h` `stun.h` `turn.h` |
| `signaling` | 10 | `discovery.h` `signal_channel.h` `signaling.h` `signaling_catalog.h` `signaling_negotiate.h` `signaling_ops.h` `signaling_policy.h` `signaling_query.h` `signaling_router.h` `signaling_transport.h` |
| `pcdn` | 10 | `block.h` `deploy_task.h` `heat.h` `pcdn_scheduler.h` `pcdn_server.h` `piece.h` `resource.h` `transfer.h` + 既有 `transfer/piece_source.h`、`transfer/range.h`（迁至 `pcdn/transfer/`） |
| `resilience` | 8 | `bandwidth_estimator.h` `circuit_breaker.h` `fec.h` `probe.h` `quality.h` `rate_limit.h` `tap.h` `throttle.h` |
| `observability` | 5 | `log.h` `log_mmap.h` `metric_sink.h` `metrics.h` `trace.h` |
| `rpc` | 1 | `rpc.h` |

`src/` 采用与头文件逐模块对应的目录：

- 核心归属按同名头文件：`src/core/loop.cc` 等；
- 平台后端子文件保持在所属模块：`resolve.cc`、`resolve_apple.cc`、`resolve_threadpool.cc`、
  `resolve_windows.cc` -> `src/platform/`；
- 内部实现头随所属模块下沉为 `src/<module>/detail/`：`filter_internal.h`（web）、
  `sha1_internal.h`（core/hash 或 resilience，R0 定稿）、`signaling_internal.h`（signaling）；
- `src/transport/*.cc` 现有文件归入模块后继续保持 `src/transport/`；`src/transfer/*.cc`
  归入 `src/pcdn/transfer/`；
- 公共头 `detail/` 的 8 个头按引用方归属下沉为 `include/uvpp/<module>/detail/`，旧路径
  `<uvpp/detail/...>` 生成兼容转发头。

> 归属以 R0 依赖审计结果最终冻结；本表已覆盖 100% 现有非 detail 公共头（140 个模块头 +
> 2 个根入口 = 142 个），若审计发现跨模块强耦合，只能在不破坏模块边界的前提下拆分头文件，
> 不得把跨层 include 留进默许清单。

---

## 3. 模块依赖规则

目标依赖方向（下层不反向 include 上层；允许同层/下层按列出的白名单）：

```
core            仅标准库 + libuv + export/version，不 include 其它模块
platform        -> core
observability   -> core（允许被所有上层使用；不得依赖 transport/p2p 业务类型）
transport       -> core, platform
resilience      -> core, platform, transport（probe 需要 Endpoint/Clock）
web             -> core, platform, transport（compress/filter 在 web 内）
rpc             -> core, transport
p2p             -> core, platform, transport, resilience
signaling       -> core, platform, transport, p2p（p2p_signaling_wire 归 p2p）
pcdn            -> core, platform, transport, p2p, signaling（按需）
```

禁止：

- 低层 include 高层（例如 `core` 出现 `<uvpp/transport/...>`）；
- `web`、`resilience`、`rpc` 反向依赖 `p2p/signaling/pcdn`；
- 任意模块包含另一模块的 `detail/`（同模块内部例外）；
- 通过全局 `include_directories()` 掩盖依赖，所有模块 include 必须 `#include <uvpp/<module>/...>`。

落实：

1. `scripts/ci/check_layers.py` 读取上述模块表，扫描 `include/`、`src/`、`tests/`、`examples/`
   的 uvpp include，发现违规即 CI 失败；`--report` 模式供 R0 盘点当前违规清单。
2. 公共头自包含检查：每个 `include/uvpp/<module>/*.h` 单独 `-fsyntax-only`，且只依赖其允许层。
3. 兼容转发头检查：每个旧 `include/uvpp/<name>.h` 必须只包含一行
   `#include <uvpp/<module>/<name>.h>`，可独立编译；禁止在转发头写实现或额外声明。
4. CMake 按 `cmake/modules/<module>.cmake` 维护源清单与模块特性宏；最终仍聚合成单一
   `uvpp` 库与 `uvpp::uvpp` 导出目标（不在本轮拆成多个公开库，避免 ABI 与链接顺序风险）。

---

## 4. 分阶段实施计划（v4.20.0–v4.24.0）

### R0 / v4.20.0 — 清单、映射与守护基线（不改文件位置）

- 产出 `docs/LAYOUT-MAP.md`：140 个模块头 + 2 个根入口 -> 模块目录、每个 `src/*.cc`
  归属、测试/示例归属表；记录当前 142 个公共头（另 8 个 `detail/` 内部头）、125 源、
  104 测试源、54 示例、860 用例基线。
- 新增 `scripts/ci/check_layers.py`（先 `--report` 输出当前跨层 include 与循环依赖，不阻断）。
- 采集基线：共享库导出符号排序快照、安装清单、package-consumer 输出、默认构型测试结果。
- 验证守护规则可执行：人为在临时副本中加一条 `core -> transport` include，报告能命中。

### R1 / v4.21.0 — 叶子模块迁移：core / platform / observability / rpc

- 先迁依赖最少的四组：`include/uvpp/{core,platform,observability,rpc}/` 与对应
  `src/` 目录；对应的旧路径公共头逐个生成一行转发头（含 `detail/` 已下沉项）。
- 更新 `uvpp.h` 伞头为模块新路径；更新库内 include 为 `<uvpp/<module>/...>`；`detail/`
  中归属明确的头下沉并保留旧路径转发。
- `cmake/modules/` 建立四模块源列表并接入 `uvpp` 目标；现有开关与 `UVPP_API` 不变。
- **验收**：全量 `uvpp_tests` 860 通过；旧 include 路径/新 include 路径各写临时编译用例通过；
  导出符号 diff 与 R0 一致（0 删除）；`check_layers.py` 对已迁移模块零违规。

### R2 / v4.22.0 — 传输与协议模块：transport / web / resilience

- 迁 `include/uvpp/{transport,web,resilience}/` 与 `src/` 同名目录；`filter_internal.h`
  归 `web`，`sha1_internal.h` 归 `core`（R0 定稿）。
- 迁既有 `src/transport/*.cc` 到新路径/规范命名，保持文件名可对应头；更新 `transport`
  路由/迁移相关 include。
- 归位相关测试到 `tests/unit/{transport,web,resilience}/`（不改变任何断言）。
- **验收**：默认构型 + TLS/Zlib/QUIC 可选构型（若环境具备）编译测试通过；分层检查强制
  阻断；安装头路径与转发头完整；`package-consumer` 通过。

### R3 / v4.23.0 — P2P / 信令 / PCDN 模块

- 迁 `include/uvpp/{p2p,signaling,pcdn}/` 与 `src/`；`src/transfer/` 归 `src/pcdn/transfer/`；
  `p2p_metrics.h`/`p2p_scenario_metrics.h` 保留在 `p2p/`（避免 observability 反向依赖业务）。
- 更新 P2P/信令/PCDN 相关内部 include 与 CMake 源清单；`docs/uvnp_v2.proto` 与
  `PROTOBUF.md` 仅更新注释路径引用，不改线格式。
- 归位对应测试与示例；`tests/unit/transport/` 中跨模块用例移到 `tests/integration/`。
- **验收**：KCP/UVNP/P2P/PCDN/信令相关全量测试通过（当前 860 + 既有专项）；四平台交叉
  编译源文件清单更新后仍通过可编译子集；package-consumer 通过。

### R4 / v4.24.0 — 测试、示例、脚本与文档收尾 + 全量矩阵

- `tests/test_*.cc` 按模块迁入 `tests/unit/<module>/`，跨模块放 `tests/integration/`；
  公共夹具移到 `tests/support/`；`test_main.cc` 与 CMake 测试注册路径同步。
- 54 个示例按模块迁入 `examples/<module>/`；更新 `CMakePresets.json`、CI workflow、
  `README.md` 目录树/公共头列表、`docs/DESIGN.md` 与 `THIRD_PARTY_NOTICES.md`。
- 清理 `include/uvpp/` 根目录除 `uvpp.h`/`version.h` 外的平铺头（仅剩 124 个转发头）；
  `detail/` 旧路径同样只留转发；`include/uvpp/transfer/` 迁入 `pcdn/transfer/` 后旧路径保留
  转发头；不再保留空目录。
- 全量矩阵：Linux GCC 默认/shared/static、ASan/UBSan 可选、Windows MSVC、macOS arm64、
  Android arm64、iOS 可编译子集、package-consumer、旧/新 include 兼容、分层检查。
- **验收**：860 用例全绿（或只增不减）；54 示例构建 exit 0；`nm -D` 导出符号无删除；
  `find_package(uvpp 4.0)` consumer 不改源码通过；文档目录树与真实树一致。

---

## 5. 兼容与回退策略

1. **旧路径转发头永久保留在 4.x**：`include/uvpp/<name>.h` -> `#include <uvpp/<module>/<name>.h>`；
   安装包同时安装新路径与转发头。是否在 v5 移除转发头须单独立项，不在本计划内。
2. **公共 API / ABI 不变**：不重命名命名空间、类、枚举、错误码、宏或 CMake 选项；
   `uvpp::uvpp` 目标、`UVPP_API`、`libuvpp.so.4` SONAME 不变。
3. **CMake 选项保持别名**：`UVPP_HTTP`、`UVPP_KCP`、`UVPP_QUIC`、`UVPP_TLS`、`UVPP_FEC`、
   `UVPP_DNS`、`UVPP_FS`、`UVPP_PCDN`、`UVPP_TRANSFER_RANGE`、`UVPP_P2P_*` 等全部保留原
   名称/默认值；`cmake/modules/*.cmake` 只重构其实现来源与文件清单。
4. **逐阶段独立提交可回退**：R1/R2/R3 文件迁移与转发头在同一提交内配对，回退单提交即恢复
   上一布局；不把跨阶段改动混在一个提交里。
5. **不做的范围**：不拆多个公开动态库、不改 namespace、不移动 `third_party/`、不修改协议
   线格式或磁盘格式、不动 `version.h` 版本唯一来源方案。

---

## 6. 验证清单（每阶段必跑）

| 检查 | 命令/方式 | 通过标准 |
| --- | --- | --- |
| 分层依赖 | `python3 scripts/ci/check_layers.py` | 0 违规，R1 起阻断 CI |
| 头文件自包含 | 遍历 `include/uvpp/**/*.h` 单独 `-fsyntax-only` | 全部通过 |
| 转发头兼容 | 编译仅 `#include <uvpp/<old>.h>` 的临时 TU | 全部可编译，包含同一类型 |
| 全量单测 | `cmake --build build --target uvpp_tests -j2 && ./build/uvpp_tests` | **860 tests, 0 failed** |
| 安装与 consumer | `cmake --install ...` + `tests/package-consumer` | `find_package(uvpp 4.0)` 通过且版本一致 |
| 符号基线 | `nm -D --defined-only libuvpp.so | sort` 对比 R0 | 无意外删除 |
| 示例 | `cmake --build build --target uvpp_examples`（按实际目标名） | 54 示例编译/入口 exit 0 |
| 跨平台 | Windows x86_64 / Linux aarch64 / macOS arm64 / Android arm64 / iOS 可编子集 | 编译通过，按平台能力说明结果 |

---

## 7. 风险与缓解

- **消费者破坏**：全部旧路径保留转发头，并加独立编译用例；R1 起每阶段跑 package-consumer。
- **循环依赖暴露**：R0 先用 `check_layers.py --report` 看清现状，必要时允许在 `transport`
  内做内部拆分而不是让 `core` 反向依赖；映射表冻结后再迁移。
- **CMake 源列表遗漏/重名**：每阶段用 `cmake --build` 全量链接 + 安装清单检查；`src/` 与
  `include/` 同名对应，内部头放 `detail/` 不进公共清单。
- **长时间重构与功能开发冲突**：每阶段独立提交且构建全绿后推送；新功能在 R0 冻结后直接
  按新目录落位，不再往根目录加平铺文件。
- **回退**：任一阶段回归通过 `git revert <阶段提交>` 即可恢复，无需数据迁移。

---

## 8. 给实现 Agent 的一句话计划

> 按 `core/platform/transport/web/p2p/signaling/pcdn/resilience/observability/rpc` 十个模块，
> 先把 142 个公共头（140 模块头 + 2 根入口）、125 个源文件、测试与示例的映射冻结在 `docs/LAYOUT-MAP.md` 并用
> `check_layers.py` 守住依赖方向，再分批迁移文件、为所有旧 `include/uvpp/<name>.h` 保留
> 一行转发头、同步 `cmake/modules/*.cmake`，每阶段用 860 用例、符号基线、安装 consumer 与
> 跨平台矩阵验证，API/ABI/协议线格式一律不变。
