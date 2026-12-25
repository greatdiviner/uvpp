# uvpp 调度器设计：Go 风格协程模型（DESIGN_GO_STYLE_SCHEDULER.md）

用途：面向实现 Agent 的调度层最终方案。目标是业务侧完全屏蔽 Loop、线程、事件循环细节，go() 全局入口对齐 Go；对内实现 M:N 协作式协程调度，基于 libuv。边界：不做跨进程协商；多进程 CPU 争抢靠“进程内自适应 + 外部编排”解决。

## 1. 设计目标与定位

### 1.1 对外目标

- 业务代码不再手动指定协程跑在哪个 Loop 上，不再要求传入 Loop*。
- 内部自动决定：哪个 Worker 线程、哪个 libuv Loop 执行该协程。
- 写法对齐 Go：go(...)、channel、select、sleep 全部全局，不暴露事件循环句柄。
- 协程数量与 OS 线程数量解耦：协程可成千上万，Worker 并行上限由配置/CPU 决定。


### 1.2 对内目标

- 基于 libuv 事件循环 + C++23 协程实现 M:N 调度。
- 任务队列 + 任务窃取实现负载均衡。
- 阻塞同步调用独立线程池隔离，不卡住 IO Worker。
- 可观测、可配置、可测试、可 benchmark，与传输层、协议层、PCDN 业务解耦。


### 1.3 红线约束

- 不实现跨进程调度、不探测其他进程负载、不自动跨进程收缩避让。
- 库内部不引入跨进程通信；多进程资源分配交给 cgroup / cpuset / 编排层。
- 普通业务代码禁止访问内部 Loop；Loop 是 Worker 私有资源。


## 2. 核心模型映射

|uvpp 内部概念|Go 对应概念|说明|
|-|-|-|
|Task（协程，task<void> 等）|G / goroutine|业务协程，数量无上限；协作式调度|
|Worker|P 逻辑处理器|1 个 Worker = 1 个 OS 线程 + 1 个私有 libuv Loop，是 IO 驱动单元与并行槽位|
|阻塞线程池|阻塞 M 池|专门承接同步阻塞调用，不占用 IO Worker，有独立上限|
|Runtime 全局单例|Go runtime|管理 Worker 集合、任务队列、阻塞池、指标、生命周期|
|全局任务队列 + Worker 本地队列|Go 全局/本地运行队列|配合任务窃取做负载均衡|

### 2.1 与 Go 的本质差异（必须写进文档与注释）

- Go 是抢占式：runtime 可在运行时强制切换 goroutine。
- uvpp 是协作式 C++ 协程：只有在 co_await 异步原语时才会让出 Worker；业务代码若写死循环且不 co_await，会一直占住当前 Worker。
- 约束：业务热路径不得写纯 CPU 死循环；长计算任务必须主动让出或放入阻塞线程池。
- C++ 没有 runtime 自动拦截阻塞 syscall 的能力，阻塞隔离靠显式 API 约定（见第 5 节）。


## 3. Worker 数量策略（对标 GOMAXPROCS）

优先级从高到低：

1. 1. 显式配置（最高优先级）
  - 部署脚本 / 业务主动调用 uvpp::runtime::set_worker_count(n)，直接覆盖自动策略。
  - 适合 K8s、裸机预先规划 CPU 分片。
2. Cgroup 自动感知（容器默认）
  - 启动时优先读 cgroup v2 CPU 配额（cpu.max），兼容 v1（cpu.cfs_quota_us / cpu.cfs_period_us）。
  - 按配额换算合理 Worker 数量；配额小于 1 核时允许小数折算，至少保留 1 个 Worker。
  - 目的：避免容器内进程直接读取宿主机核数导致超额争抢。
3. 兜底：主机逻辑 CPU 数量
  - 裸机无 cgroup 限制场景的默认行为。
4. 运行时动态调整
  - 支持在运行时增/减 Worker 数量；平滑扩容缩容，不暴力终止正在运行的协程。


### 3.1 其他策略配置

- 阻塞线程池最大线程数：默认 std::max(4, 逻辑核数)，可配置上限。
- CPU 亲和绑定：runtime::set_cpu_affinity({...})，供部署脚本把不同进程绑定到不重叠核心。


## 4. 任务分发与队列调度

### 4.1 队列结构

每个 Worker 持有：

- 本地可运行队列：优先本地消费，减少跨线程开销；使用无锁队列或细粒度锁。
- 全局共享队列：外部投递入口、本地队列溢出时的承接。


### 4.2 投递规则

- 在 Worker 线程内调用 go()：优先入当前 Worker 本地队列。
- 在非 Worker 线程调用 go()：投递全局队列。
- 跨 Worker 唤醒：统一使用 uv_async_t，严格遵守 libuv “Loop 线程绑定”约束；禁止跨线程直接调用 Loop 方法。


### 4.3 调度与任务窃取

Worker 在事件循环空闲时按顺序消费：

1. 1. 本地队列；
2. 全局队列；
3. 任务窃取：从其他繁忙 Worker 队列尾部窃取任务（Go 同款均衡思路）。


### 4.4 协程挂起与恢复

- 协程 co_await 等待 IO / 定时器 / channel：协程挂起，让出当前 Worker；Loop 继续调度其他就绪协程。
- IO 事件就绪后：协程重新放回可运行队列，由调度器再分配给任意 Worker。


## 5. 阻塞调用隔离（重点）

### 5.1 分层约定

1. 1. 所有 uvpp 原生原语（read/write/sleep/channel/DNS/传输读写）必须是 co_await 异步，不阻塞 Worker。
2. 业务必须执行同步阻塞代码（同步文件、第三方阻塞库、同步系统调用）时，使用 uvpp::dispatch_blocking()。
3. 阻塞任务进入独立阻塞线程池，有最大上限，防止线程爆炸。
4. 阻塞任务完成后，结果回调投递回 Runtime 调度队列，恢复对应协程。


### 5.2 禁止行为

- 不得在 Worker 线程内直接执行同步阻塞系统调用而不走阻塞池。
- 不得在协程内写不 co_await 的长 CPU 密集循环。


## 6. 对外 API 规范

### 6.1 业务侧标准写法（对齐 Go）

// 可选：提前配置；不配置则自动懒加载
uvpp::runtime::config()
    .blocking_pool_max(8)
    .auto_worker_detect(true);

// 可选显式启动；第一次 go() 也可懒启动
uvpp::runtime::start();

// 业务标准写法
go([]() -> uvpp::task<void> {
    auto ch = uvpp::make_channel<int>();
    go([ch]() -> uvpp::task<void> {
        co_await ch.send(42);
    });
    auto val = co_await ch.recv();
});

// 优雅停止：等待所有协程、阻塞任务完成
uvpp::runtime::stop();


### 6.2 高级部署接口（仅运维/部署层使用）

uvpp::runtime::set_worker_count(4);
uvpp::runtime::set_cpu_affinity({0, 1, 2, 3});


### 6.3 内部逃逸出口（普通业务禁用，仅插件/传输层使用）

// 仅在 Worker 内部安全调用，获取当前绑定的 Loop
uvpp::this_worker::loop();


### 6.4 对外接口清理

- 废弃旧的业务侧 Loop->go(...) 重载，标记为内部/不推荐。
- 文档明确：业务代码不出现 Loop* 参数。


## 7. 多进程 CPU 竞争：分层解决方案

### 7.1 框架内能力（库内置，不跨进程通信）

1. 1. cgroup 配额感知：容器环境自动压低 Worker 数量，避免超额。
2. CPU 亲和绑定 API：部署脚本可把不同进程绑定到不重叠核心。
3. 可观测指标暴露：Worker 利用率、就绪协程数、阻塞队列长度、CPU 占用，供监控采集。
4. 运行时动态调参：外部编排可根据负载通过 set_worker_count 调整。


### 7.2 外部编排方案（标准、稳定、优先推荐）

1. 1. K8s / cgroup：设置 CPU request/limit，使用 cpuset 静态分区。
2. 部署脚本：按机器总核数规划所有进程的 Worker 总和，不超额。
3. 操作系统：nice、cgroup 权重调整优先级。
4. 流量调度：避免单机器高密度 CPU 密集任务堆积。


### 7.3 红线

- 库内部不实现跨进程协商、不探测其他进程负载、不自动收缩避让。


## 8. 可观测性、安全与边界

### 8.1 指标埋点

- Runtime 内置轻量统计（不引入 OpenTelemetry）：Worker 利用率、就绪协程数、阻塞队列长度、协程创建/退出计数、任务窃取计数。
- 通过回调上报，采样策略由业务层控制。


### 8.2 协程生命周期

- 协程泄漏检测：stop() 时统计未完成协程，日志告警。
- 协程取消树：协程级联取消，连接/读写任务/定时器可批量取消。
- 全局 Runtime 单例做静态初始化保护，兼容静态库、动态库场景；注意析构顺序，避免 double free、句柄崩溃。


### 8.3 调度公平性

- 协作式模型下，框架不做时间片抢占。
- 长任务需主动 co_await 让出；阻塞计算走阻塞池。
- 队列设计做无锁/细粒度锁，避免调度本身成为瓶颈。


## 9. 实现顺序（给 Agent）

1. 1. 实现 Runtime 单例；Worker 封装（每个 Worker 启动线程 + 新建 libuv Loop）。
2. 实现本地队列、全局队列、任务窃取调度逻辑。
3. 实现全局 go()、make_channel、select、sleep 等原语。
4. 实现阻塞线程池 + dispatch_blocking()。
5. 实现 cgroup 读取、Worker 自动计算、CPU 亲和绑定。
6. 实现运行时动态增减 Worker、优雅停止。
7. 增加指标、协程泄漏检测、单元测试、benchmark。
8. 清理旧的业务侧 Loop->go() 对外接口，标记内部/废弃。


## 10. 测试与验收要求

### 10.1 单元测试

- 任务投递：Worker 内 / 非 Worker 线程投递均正确入队。
- 队列与窃取：本地队列空时从全局/其他 Worker 取任务。
- 阻塞隔离：阻塞任务不卡住 IO Worker。
- 生命周期：start/stop 干净退出，无残留句柄、无协程泄漏告警。


### 10.2 Benchmark

- 协程创建/调度吞吐、延迟、内存占用。
- 多 Worker 下任务窃取均衡性。
- 阻塞池满载表现。


### 10.3 跨平台验证

- 遵循 SUPPORTED_PLATFORMS.md 基线：Windows x86_64、Linux x86_64/aarch64、Android aarch64、macOS arm64、iOS arm64。
- cgroup 读取在 Linux 容器环境验证；Windows/macOS/iOS 走 CPU 数量兜底与亲和配置。


## 11. 一句话总结

业务侧像写 Go 一样只调用 go()，看不到 Loop 和线程；内部由 Runtime 管理 Worker（线程+Loop）、任务队列与窃取、阻塞池；Worker 数量按显式配置 → cgroup 配额 → 主机核数自适应；多进程争抢靠进程内自适应 + 外部编排隔离，库内不做跨进程调度。协作式协程的让出约束必须在接口与文档中明确告知调用方。
