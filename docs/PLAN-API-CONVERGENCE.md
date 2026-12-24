# 开发计划：对外接口完全协程化、风格统一、命名对齐

## 目标

uvpp 对外暴露的公共 API 做到：

1. **完全协程化**：所有可能阻塞、等待、I/O、定时、协商、握手的操作都提供 `Task<Result<T>>` 形式；
   回调式旧接口只作为薄兼容层存在，不再是新代码推荐路径。
2. **风格完全统一**：工厂/构造、生命周期、资源释放、取消、错误码、选项包、结果返回在所有模块一致。
3. **命名完全对齐**：同类概念全库一个名字，消除历史别名漂移（例如 `LocalName` 与 `local_endpoint`、
   `XxxPolicy` 与 `XxxOptions`、`Dial`/`Connect`/`Open` 混用等）。

约束：不破坏已发布 API 的源码兼容性（除经评审的 major 变更）；所有改造分波推进、每波全量测试 +
consumer 测试；纯错误码、`-fno-exceptions`、不用裸指针所有权。

## 统一规范（目标形态）

### 命名

| 概念 | 统一命名 | 禁止/淘汰 |
| --- | --- | --- |
| 类型/枚举 | `PascalCase` | 下划线类型名 |
| 方法/函数 | `PascalCase`（全库现有习惯） | 同一概念混用 snake_case |
| 选项包 | `XxxOptions` | `XxxPolicy`/`XxxConfig` 混用（旧名保留 alias 并标注弃用） |
| 工厂 | `Create(...)->Result<shared_ptr<T>>`；监听类 `Listen(...)`；拨号类 `Dial(...)`；客户端封装 `Client::Create` | 同义多词（`Make`/`New`/`Open` 随场景漂移） |
| 地址访问 | `local_endpoint()` / `peer_endpoint()`；名称型传输返回空并配 `local_name()` | 各层自造 `Local`/`Remote`/`Addr` |
| 字节读 | `Read` / `ReadExactly` / `ReadUntil` | 回调式 `ReadStart` 作为底层逃生口，不推荐业务直接用 |
| 字节写 | `Write` / `WriteV` / `WriteShared` / `Drain` | 返回裸 int 的新接口 |
| 取消参数 | 统一为最后一个参数 `CancelToken token = {}` | 混用 `CancelToken*`、`deadline` 指针 |
| 超时 | `Options::timeout` 或 `Deadline`/`WithTimeout` token，不在每层各造 timeout 参数 | 同函数混用毫秒 int 和 `CancelToken` |
| 关闭 | `Close()` noexcept（立即、幂等）；优雅停 `Shutdown(...)` 返回 `Task<Result<void>>` | 同义 `Stop`/`Cancel`/`Teardown` 漂移 |
| 统计 | `stats()` 返回值类型；`ResetStats()` | 各层 `GetXxxCount` 散装 getter 作为唯一入口 |

### 形状

- 可能失败的操作只返回 `Task<Result<T>>` 或 `Result<T>`，不通过输出参数回传错误。
- 协程入口统一注入取消 token；可组合原语（Channel/Mutex/Sleep/Select）同样遵守。
- 选项对象统一 `XxxOptions`，给 `Default()` 或聚合默认值；预设以静态工厂给出（如 `TlsClient()`）。
- 资源所有权统一 `shared_ptr` / RAII 值类型，接口不接受所有权不明的裸指针；回调参数用 `std::function` 仅在逃生口/适配器层。
- 所有新增开关默认保守（插件默认 OFF），关闭后头文件仍可包含但为空壳，二进制不增加目标文件。

## 分波实施

### 波次 A1：审计与自动检查（先建立约束）

1. 生成公共 API 清单（脚本扫描 `include/uvpp/**/*.h` 中 `UVPP_API` 类/函数与命名空间）。
2. 加一条静态检查（脚本或测试）检查：新增/修改公共同步阻塞接口、snake_case 方法、裸指针参数、缺少 `CancelToken` 的等待接口。
3. 在 `docs/DESIGN.md` 固化命名与形状规范，并在 `README.md` 提供对照表。

### 波次 A2：回调式入口协程化收口

1. 梳理仍以回调为主入口的模块（`Udp`、`Resolver`、`Timer`、`fs` 旧接口、`Process`、`Signal` 等），
   为每个模块提供完整协程入口，并把回调接口标为底层逃生口。
2. 补齐缺失的 `await` 适配器：定时器等待、子进程等待、文件元数据、信号下一次投递、UDP 收包队列等。
3. 确保适配器支持取消且无泄漏；旧回调 API 保留但不再在示例/文档中主推。

### 波次 A3：命名与类型对齐

1. `LocalName`/`local_endpoint`/`Local` 等别名统一：主名唯一，旧名保留 inline 转发并标记弃用。
2. `XxxPolicy` -> `XxxOptions` 别名对齐；`DialResult`/`Route` 等跨模块重复类型收敛。
3. 命名空间和文件命名对齐：同类能力放同一层级目录（配合 `PLAN-PROJECT-LAYOUT.md`），聚合头同步。
4. 示例与测试全部迁移到主名字，旧别名只留兼容性测试。

### 波次 A4：风格细节与易用性

1. 统一错误码约定（`UV_EINVAL` 参数、`UV_EBADF` 生命周期、`UV_EOF` 对端结束、`UV_ETIMEDOUT` 超时、
   `UV_ECANCELED` 取消、`UV_ENOTSUP` 未编译/未支持）。
2. 统一日志/统计入口与可观测性 hooks。
3. 统一文档模板：每个模块 README 段包含「协程入口、选项、取消/超时、错误码、编译开关」。

## 验收标准

- 公共 API 清单中不再存在「推荐入口是回调、协程缺失」的模块；所有等待型新接口均带 `CancelToken`。
- 静态检查 0 违规；旧别名均有弃用说明和转发测试。
- 全量测试、示例、consumer 安装测试在 Linux 与 Windows 对象编译检查通过；文档与 CHANGELOG 同步。
