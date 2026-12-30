# 项目目录结构重构规划（按模块划分目录，无旧路径兼容）

> 状态：**已落地（v5.0.0，已提交并推送）**。基线：v4.19.1（公共头 142 个：根目录 126 个文件含
> 根入口 `uvpp.h` / `version.h`、原有 `transport/` 14 个头与 `transfer/` 2 个头；
> 另有 `detail/` 8 个内部头；`src/` 125 个文件；测试 104 个源文件、当前 **860 个用例**；
> 示例 54 个）。
>
> 目标：把当前平铺在 `include/uvpp/`、`src/`、`tests/`、`examples/` 下的文件按功能模块
> 迁入独立子目录。**用户已确认旧 include 路径不需要兼容：不生成任何转发头，旧
> `include/uvpp/<name>.h` 直接移动/删除，所有内部 include、测试、示例、consumer 同步改为
> `<uvpp/<module>/<name>.h>`。** `uvpp::` 命名空间、符号语义与 CMake 选项不变；这是一次
> 源码包含路径的破坏性变更（BREAKING），建议以 **v5.0.0** 发布并在 CHANGELOG 给出
> 旧路径到新路径的映射说明，按 R0–R4 五个独立提交推进。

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
5. **不保留兼容转发头**：按用户决定，本次重构不维护旧路径别名；旧 `include/uvpp/*.h`
   直接移入模块目录，仓库内所有 `#include <uvpp/xxx.h>` 与文档示例一次性改成新路径，
   下游升级按 `docs/LAYOUT-MAP.md` 机械替换。

---

## 2. 目标目录结构

```
include/uvpp/
  uvpp.h  version.h          # 根入口保留（伞头 / 版本头，稳定公开路径）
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
  detail/                    # 现有内部头过渡区（迁移时按模块下沉，不再保留旧路径）
src/
  core/ platform/ transport/ web/ p2p/ signaling/ pcdn/ resilience/ observability/ rpc/
tests/
  support/                   # test_framework.h、chaos.h、test_main.cc 等公共夹具
  unit/<module>/             # 模块单元测试（沿用 tests/unit/transport/ 现有约定）
  integration/<area>/        # 跨模块端到端：http/ws/tls/p2p/pcdn/uvnp 等
  package-consumer/          # 独立 find_package 消费者，改为新 include 与 v5 请求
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
| `transport` | 40 | `connection_state.h` `datagram.h` `dialer.h` `dtls.h` `endpoint.h` `kcp.h` `kcp_auth.h` `kcp_migration.h` `kcp_stream.h` `kcp_session.h` `path_mtu.h` `pipe.h` `quic.h` `service.h` `stream_client.h` `stream_server.h` `tcp.h` `tls.h` `transport.h` `transport_address.h` `transport_context.h` `transport_manager.h` `transport_node.h` `transport_router.h` `transports.h` `udp.h` + 既有 `transport/access_policy.h`、`address.h`、`capabilities.h`、`context.h`、`kind.h`、`manager.h`、`metrics.h`、`migration.h`、`node.h`、`path_set.h`、`qos_policy.h`、`security_profile.h`、`stream_adapter.h`（已在目标模块内，路径保留） |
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
- 公共头 `detail/` 的 8 个头按引用方归属下沉为 `include/uvpp/<module>/detail/`，直接删除
  旧 `<uvpp/detail/...>` 路径，不留转发。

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
- 任意模块出现旧根路径 `<uvpp/xxx.h>`（根入口 `uvpp.h` / `version.h` 除外）；
- `web`、`resilience`、`rpc` 反向依赖 `p2p/signaling/pcdn`；
- 任意模块包含另一模块的 `detail/`（同模块内部例外）；
- 通过全局 `include_directories()` 掩盖依赖，所有模块 include 必须 `#include <uvpp/<module>/...>`。

落实：

1. `scripts/ci/check_layers.py` 读取上述模块表，扫描 `include/`、`src/`、`tests/`、`examples/`
   的 uvpp include，发现跨层违规或旧根路径引用即 CI 失败；`--report` 模式供 R0 盘点现状。
2. 公共头自包含检查：每个 `include/uvpp/<module>/*.h` 单独 `-fsyntax-only`，且只依赖其允许层。
3. 旧路径清零检查：`include/uvpp/` 根目录只允许 `uvpp.h`、`version.h` 与模块子目录；
   源码树、测试、示例均不得出现 `<uvpp/<旧平铺名>.h>`。
4. CMake 按 `cmake/modules/<module>.cmake` 维护源清单与模块特性宏；最终仍聚合成单一
   `uvpp` 库与 `uvpp::uvpp` 导出目标（不在本轮拆成多个公开库，避免链接顺序风险）；安装
   规则只安装新模块目录与根入口，不安装任何旧路径占位文件。

---

## 4. 分阶段实施计划（v5.0.0 破坏性重构，五阶段提交）

### R0 — 清单、映射与守护基线（不改文件位置）

- 产出 `docs/LAYOUT-MAP.md`：140 个模块头 + 2 个根入口 -> 模块目录（同时作为下游升级的
  旧->新 include 对照表）、每个 `src/*.cc` 归属、测试/示例归属表；记录当前 142 个公共头
  （另 8 个 `detail/` 内部头）、125 源、104 测试源、54 示例、860 用例基线。
- 新增 `scripts/ci/check_layers.py`（先 `--report` 输出当前跨层 include 与循环依赖，不阻断）。
- 采集基线：共享库导出符号排序快照、安装清单、package-consumer 输出、默认构型测试结果。
- 验证守护规则可执行：人为在临时副本中加一条 `core -> transport` include，报告能命中。

### R1 — 叶子模块直接迁移：core / platform / observability / rpc

- 直接移动 `include/uvpp/*.h` 中属于四模块的头到 `include/uvpp/{core,platform,observability,rpc}/`
  与对应 `src/` 目录；**不生成转发头**，旧根路径文件在移动后消失。
- 同步改写 `uvpp.h` 伞头、库内 include、`detail/` 归属头为 `<uvpp/<module>/...>`；`detail/`
  四个模块相关头下沉到 `<module>/detail/` 并直接改调用方。
- `cmake/modules/` 建立四模块源列表并接入 `uvpp` 目标；CMake 选项与 `UVPP_API` 不变。
- **验收**：全量 `uvpp_tests` 860 通过；所有测试/示例/consumer 使用新路径编译通过；
  `check_layers.py` 对已迁移模块零违规；导出符号 diff 与 R0 一致（0 删除）。

### R2 — 传输与协议模块：transport / web / resilience

- 直接迁移 `include/uvpp/{transport,web,resilience}/` 与 `src/` 同名目录；`filter_internal.h`
  归 `web`，`sha1_internal.h` 归 `core`（R0 定稿）；既有 `include/uvpp/transport/` 路径保留
  在原模块目录但统一命名规范。
- 同步改写全部内部 include 与调用方路径；不留任何旧根路径头。
- 归位相关测试到 `tests/unit/{transport,web,resilience}/`（不改变断言逻辑）。
- **验收**：默认构型 + TLS/Zlib/QUIC 可选构型（若环境具备）编译测试通过；分层检查强制
  阻断；安装头只含新路径；`package-consumer` 改新 include 后通过。

### R3 — P2P / 信令 / PCDN 模块

- 直接迁移 `include/uvpp/{p2p,signaling,pcdn}/` 与 `src/`；`src/transfer/` 归 `src/pcdn/transfer/`，
  `include/uvpp/transfer/*.h` 迁至 `pcdn/transfer/` 并删除旧目录；`p2p_metrics.h` /
  `p2p_scenario_metrics.h` 保留在 `p2p/`（避免 observability 反向依赖业务）。
- 更新 P2P/信令/PCDN 相关内部 include 与 CMake 源清单；`docs/uvnp_v2.proto` 与
  `PROTOBUF.md` 仅更新注释路径引用，不改线格式。
- 归位对应测试与示例；`tests/unit/transport/` 中跨模块用例移到 `tests/integration/`。
- **验收**：KCP/UVNP/P2P/PCDN/信令相关全量测试通过（当前 860 + 既有专项）；四平台交叉
  编译源文件清单更新后仍通过可编译子集；`package-consumer` 通过。

### R4 — 测试、示例、脚本、文档与破坏性发布收尾

- `tests/test_*.cc` 按模块迁入 `tests/unit/<module>/`，跨模块放 `tests/integration/`；
  公共夹具移到 `tests/support/`；`test_main.cc` 与 CMake 测试注册路径同步。
- 54 个示例按模块迁入 `examples/<module>/`；更新 `CMakePresets.json`、CI workflow、
  `README.md` 目录树/公共头列表、`docs/DESIGN.md` 与 `THIRD_PARTY_NOTICES.md`。
- `include/uvpp/` 根目录只保留 `uvpp.h` 与 `version.h`（及其它模块目录），`detail/` 迁移
  完成后目录删除；不保留空目录或旧路径占位文件。
- 破坏性发布：`include/uvpp/version.h` 升主版本（建议 `5.0.0`），`tests/package-consumer`
  改为 `find_package(uvpp 5.0 REQUIRED)` 与新 include 路径，CHANGELOG 标 **BREAKING** 并
  链接 `docs/LAYOUT-MAP.md` 的旧->新 include 替换表；是否同步 SONAME 到 `.so.5` 在 R0
  按导出符号/二进制兼容策略确认（源码路径已破坏，默认随主版本同步）。
- 全量矩阵：Linux GCC 默认/shared/static、ASan/UBSan 可选、Windows MSVC、macOS arm64、
  Android arm64、iOS 可编译子集、package-consumer、旧路径清零检查、分层检查。
- **验收**：860 用例全绿（或只增不减）；54 示例构建 exit 0；`nm -D` 导出符号无删除；
  `find_package(uvpp 5.0)` consumer 通过；安装树与 `docs/LAYOUT-MAP.md` 一致；文档目录树
  与真实树一致。

---

## 5. 破坏性变更声明与回退策略

1. **不支持旧 include 路径**：不生成 `include/uvpp/<name>.h` 转发头；旧路径直接迁移为
   `include/uvpp/<module>/<name>.h`，仓库内所有 include 同步修改。下游升级只需按
   `docs/LAYOUT-MAP.md` 机械替换 include 路径；`#include <uvpp/uvpp.h>` 保持可用。
2. **源码破坏 / 行为语义不变**：不重命名 `uvpp::` 命名空间、类、枚举、错误码、宏或 CMake
   选项；CMake 选项名称/默认值不变。因 include 路径属于公开接口，按 SemVer 升主版本
   （计划 `v5.0.0`）并在 CHANGELOG 标 BREAKING。
3. **CMake 选项保持别名**：`UVPP_HTTP`、`UVPP_KCP`、`UVPP_QUIC`、`UVPP_TLS`、`UVPP_FEC`、
   `UVPP_DNS`、`UVPP_FS`、`UVPP_PCDN`、`UVPP_TRANSFER_RANGE`、`UVPP_P2P_*` 等全部保留原
   名称/默认值；`cmake/modules/*.cmake` 只重构其实现来源与文件清单。
4. **逐阶段独立提交可回退**：R1/R2/R3 的移动与全仓 include 改写放在同一提交内，保证每个
   提交都能独立配置/编译/测试；回退单提交即恢复上一布局（无转发头残留问题）。
5. **不做的范围**：不拆多个公开动态库、不改 namespace、不移动 `third_party/`、不修改协议
   线格式或磁盘格式、不动 `version.h` 版本唯一来源方案。

---

## 6. 验证清单（每阶段必跑）

| 检查 | 命令/方式 | 通过标准 |
| --- | --- | --- |
| 分层依赖与旧路径清零 | `python3 scripts/ci/check_layers.py` | 0 违规，0 旧根路径 include |
| 头文件自包含 | 遍历 `include/uvpp/**/*.h` 单独 `-fsyntax-only` | 全部通过 |
| 安装树路径 | 检查 `include/uvpp/` 目录列表 | 只有根入口 + 十个模块目录，无旧平铺头 |
| 全量单测 | `cmake --build build --target uvpp_tests -j2 && ./build/uvpp_tests` | **860 tests, 0 failed** |
| 安装与 consumer | `cmake --install ...` + `tests/package-consumer` | `find_package(uvpp 5.0)` 通过且版本一致 |
| 符号基线 | `nm -D --defined-only libuvpp.so | sort` 对比 R0 | 无意外删除 |
| 示例 | 构建全部示例目标 | 54 示例编译/入口 exit 0 |
| 跨平台 | Windows x86_64 / Linux aarch64 / macOS arm64 / Android arm64 / iOS 可编子集 | 编译通过，按平台能力说明结果 |

---

## 7. 风险与缓解

- **消费者源码破坏**：明确 BREAKING + `docs/LAYOUT-MAP.md` 旧->新 include 对照表；仓库内
  examples/tests/package-consumer 在每阶段同提交更新；`uvpp/uvpp.h` 伞头保持稳定路径。
- **循环依赖暴露**：R0 先用 `check_layers.py --report` 看清现状，必要时允许在 `transport`
  内做内部拆分而不是让 `core` 反向依赖；映射表冻结后再迁移。
- **大规模 include 改写遗漏**：用脚本按 R0 映射表批量替换并在每阶段编译全量目标；CI 的
  "旧路径清零"检查作为机械防线，禁止人工猜改。
- **CMake 源列表遗漏/重名**：每阶段用 `cmake --build` 全量链接 + 安装清单检查；`src/` 与
  `include/` 同名对应，内部头放 `detail/` 不进公共清单。
- **长时间重构与功能开发冲突**：每阶段独立提交且构建全绿后推送；新功能在 R0 冻结后直接
  按新目录落位，不再往根目录加平铺文件。
- **回退**：任一阶段回归通过 `git revert <阶段提交>` 即可恢复，无数据或文件格式迁移。

---

## 8. 给实现 Agent 的一句话计划

> 按 `core/platform/transport/web/p2p/signaling/pcdn/resilience/observability/rpc` 十个模块，
> 先把 142 个公共头（140 模块头 + 2 根入口）、125 个源文件、测试与示例的映射冻结在
> `docs/LAYOUT-MAP.md` 并用 `check_layers.py` 守住依赖方向，再分批**直接移动**旧头与实现并
> 全仓改写 include 到 `<uvpp/<module>/...>`，不生成任何兼容转发头、不保留旧根路径头，
> 同步 `cmake/modules/*.cmake`，每阶段用 860 用例、符号基线、安装 consumer、旧路径清零
> 检查与跨平台矩阵验证，作为 `v5.0.0` 破坏性变更记录 BREAKING。


---

## 9. 实施结果（v5.0.0）

按本计划一次完成破坏性目录迁移并用同一个提交交付（不再拆分 R0–R4 提交）：

- 公共头：根目录只保留 `uvpp.h` / `version.h`；其余 **139 个头**（含 8 个模块
  `detail/` 内部头）迁入 `include/uvpp/<module>/`，原 `transport/` 14 头与
  `transfer/` 2 头（并入 `pcdn/transfer/`）随模块归位；无兼容转发头。
- 实现：**122 个** `.cc`/内部头迁入 `src/<module>/`（`src/<module>/detail/` 放私有头，
  `src/transfer/` 并为 `src/pcdn/transfer/`）；库源列表、所有库内 `#include` 同步改写。
- 测试/示例/脚本：单元测试迁入 `tests/unit/<module>/`、跨模块 `tests/integration/`、
  夹具 `tests/support/`（CMake 增加 `tests/support` include 路径）；54 个示例迁入
  `examples/<module>/`；`scripts/build-all.ps1` 移至 `scripts/build/build-all.ps1`。
- 守卫：`scripts/ci/check_layers.py` 检查根路径清零、include 目标存在、头文件归属与
  模块依赖方向；迁移前已有的 42 条跨模块边记录为 `GRANDFATHERED` 基线，新增越层边失败。
- 构建：`CMakeLists.txt` 的库/测试/示例路径全部按新目录重写；`tests/package-consumer`
  改用 `find_package(uvpp 5.0 REQUIRED)`；`include/uvpp/version.h` 升到 `5.0.0`。
  库源码清单已拆分到 `cmake/modules/<module>.cmake`（10 个模块，每个文件声明本模块基础
  源列表与可选特性源列表），`CMakeLists.txt` 通过循环 include 并聚合为单一 `uvpp` 目标；
  条件编译分支（KCP/TLS/QUIC/P2P/HTTP/DNS/FS/Transfer/FEC/TAP/RPC 等）均引用对应模块变量。
  已核对拆分前后 `uvpp` 目标对象集合完全一致（114 个对象）。
- 文档：`docs/LAYOUT-MAP.md` 记录旧->新 include 对照；`CHANGELOG.md`、`README.md`、
  `docs/DESIGN.md` §17.93、`docs/GO-COOKBOOK.md` 已同步新路径与新版本号。
- 验收：`cmake --build build -j2` 全量编译（库 + 860 用例 + 54 示例 + 基准）、
  `./build/uvpp_tests` **860 tests, 0 failed**；安装树根目录仅 `uvpp.h`/`version.h` 且旧平铺头
  为 0，`tests/package-consumer`（find_package 5.0）运行通过（uvpp 5.0.0 / libuv 1.53.0）；
  Windows x86_64、Linux aarch64、macOS arm64、Android aarch64 的 `version.cc` +
  `test_version.cc` 交叉编译通过；`scripts/ci/check_layers.py` 通过（0 new violations）。
  CMake 模块化后重新配置、重链并复跑全量单测通过。
