# PLAN-CLOCK：跨平台双时钟抽象与定时器补偿

> 状态：**已实现（v5.20.0；原目标版本 v5.4.0，计划期间主版本已推进到 5.19.x）**。
> 输入需求：提供一个跨平台时钟抽象模块，包含两类可选择的单调时钟（设备系统休眠时停止计数的 `uptime_clock` 与休眠期间继续递增的 `continuous_clock`），清晰区分「设备系统休眠」和「App 后台冻结」；定时器支持选择时钟源，事件循环在进程恢复运行时基于选中的时钟自动补偿并批量检查超时；不尝试突破操作系统调度限制。
> 定位：在现有 `uvpp::MonotonicNanos()`（`uv_hrtime` 封装）基础上，补齐**双时钟语义、平台适配层、定时器时钟源选择与冻结恢复补偿**；保持无 C++ 异常、纯错误码、C++23、核心零第三方依赖，并兼容现有 `MonotonicNanos()` / `Stopwatch` / `Timer` 调用方。

---

## 1. 目标与边界

### 1.1 做什么

- **两类单调时钟**：
  - `uptime_clock`：设备系统休眠（suspend-to-idle / S3）时停止计数；单调递增，不受墙钟修改影响。用于 KCP 重传、心跳、RTT 统计、滑动窗口、拥塞控制、协议超时等。
  - `continuous_clock`：设备系统休眠期间继续递增；单调递增，不受墙钟修改影响，重启重置。用于跨待机超时的会话有效期、离线任务过期、缓存 TTL 等需要计入休眠时长的业务。
- **平台适配层**：把 Linux / Android / Darwin（iOS / macOS）/ Windows 的原生时钟统一换算为纳秒；能力差异（Android `CLOCK_BOOTTIME`、Darwin `mach_continuous_time`、Windows `QueryUnbiasedInterruptTimePrecise`）在运行时或编译期检测，不支持时按约定降级并记录日志提示。
- **定时器时钟源**：`Timer` 支持显式指定 `clock_type::uptime` 或 `clock_type::continuous`，默认 `uptime`；不提供全局默认切换开关，避免业务误用。
- **冻结恢复补偿**：事件循环正常阻塞等待；进程从后台冻结恢复后，读取选中时钟快照、计算真实流逝时间，遍历对应定时器队列并批量触发已到期的回调；不承诺后台唤醒执行。
- **协议栈统一口径**：KCP/QUIC/ICE/P2P/拨测/限速/心跳等协议路径显式或默认使用 `uptime`；会话 TTL、离线任务、缓存 TTL、业务退避截止时间显式使用 `continuous`；日志时间戳与自然时间窗口对齐继续走墙钟（`UnixMillis` / `UnixSeconds` / `log` 现有时间格式器）。
- **兼容现有 API**：`MonotonicNanos()` 保留并委托到 `clock::uptime_ns()` 的快路径；`Stopwatch` 继续使用单调时钟；现有 `Timer::Start(delay, cb)` / `Loop::RunAfter` / `RunEvery` 行为不变。

### 1.2 不做什么

- 不实现后台唤醒或将进程从系统挂起/Jetsam 恢复（由操作系统决定）。
- 不使用墙钟参与超时计算（墙钟跳变会造成提前或推迟触发）。
- 不改变 libuv 内部 `uv_now` / `uv_timer` 的既有实现语义给所有调用方；仅扩展 uvpp 层 `Timer` 与 loop 补偿队列。
- 不提供全局 `default_clock` 配置开关；业务必须按语义显式选择，协议层默认 `uptime`。
- 不尝试跨重启保持 `continuous_clock` 连续性（重启后从零/新起点重新计数，仅保证单次开机周期内单调）。

---

## 2. 时钟定义与平台映射

| 时钟名称 | 语义 | 适用场景 |
|---|---|---|
| `uptime_clock` | 设备系统休眠时停止计数；单调递增，不受墙钟修改影响 | KCP 重传、心跳、RTT 统计、滑动窗口、拥塞控制、协议建连/探测超时 |
| `continuous_clock` | 设备系统休眠期间继续递增；单调递增，不受墙钟修改影响，重启重置 | 跨待机超时、会话有效期、离线任务过期、缓存 TTL、业务退避绝对截止时间 |

### 2.1 平台底层映射

| 平台 | `uptime_clock` | `continuous_clock` | 备注 |
|---|---|---|---|
| Linux | `clock_gettime(CLOCK_MONOTONIC)` | `clock_gettime(CLOCK_BOOTTIME)` | 两者均需检查返回值；`CLOCK_BOOTTIME` 老内核可能不支持 |
| Android | `clock_gettime(CLOCK_MONOTONIC)` | 优先 `clock_gettime(CLOCK_BOOTTIME)`，不支持时 fallback 到 `clock_gettime(CLOCK_REALTIME)` 与 `SystemClock.elapsedRealtime()` 语义对齐（实现优先 JNI `elapsedRealtime()`；无 JNI 环境降级到 `CLOCK_MONOTONIC` 并置降级标志） | 运行时探测支持；fallback 记录日志告警 |
| iOS / macOS（Darwin） | `mach_absolute_time()` + `mach_timebase_info` 换算纳秒 | `mach_continuous_time()` + `mach_timebase_info` 换算纳秒；系统版本不支持时降级到 `mach_absolute_time()` 并置降级标志 | 编译期/运行期做版本兼容保护；只可靠差值 |
| Windows | `QueryPerformanceCounter` + `QueryPerformanceFrequency` 换算纳秒 | 优先 `QueryUnbiasedInterruptTimePrecise`；不支持则降级 `GetTickCount64`（精度降低），置降级标志 | `QueryUnbiasedInterruptTimePrecise` 高精度、包含休眠 |

### 2.2 时钟读取失败与降级

- 所有平台封装必须检查原生 API 返回值/状态；读取失败返回明确错误状态（`Result<std::uint64_t>` 或等价的负错误码输出），**不返回未初始化的非法时间值**。
- 平台能力不足（如 Android 无 `CLOCK_BOOTTIME`、旧 Windows 无 `QueryUnbiasedInterruptTimePrecise`、旧 Darwin 无 `mach_continuous_time`）属于**可降级能力**：首次探测后缓存降级结果，记录一次性日志提示（降级原因、实际使用时钟与精度），之后按降级时钟继续返回合法单调值；调用方可通过 `clock::Capabilities()` 查询当前实际使用的时钟与 `degraded` 标志。
- 若连最低限度的单调时钟都不可用（理论上仅极端环境），返回 `UV_EIO`/平台错误码，调用方不得把 0 当作有效时间参与差值。
- 时钟值统一为纳秒 `std::uint64_t`；差值计算使用无符号回绕减法 `now - then`（当 `now >= then`）以兼容重启/溢出边界，测试里校验单调性与差值。

---

## 3. 场景选择建议

默认一律使用 `uptime_clock`；只有业务语义明确要求「关机、休眠的时间也要计入」时，才显式传 `clock_type::continuous`。定时器 API 不提供全局默认切换开关，避免业务误用。

| 场景 | 时钟选择 | 理由 |
|---|---|---|
| KCP RTO / 重传、QUIC idle timeout | `uptime` | 休眠期间链路本就不存在，用连续时钟会导致唤醒后瞬间大量重传 |
| 心跳间隔、保活探测 | `uptime` | 心跳应反映链路活跃时间，不是自然时间 |
| RTT / 带宽 / 丢包滑动窗口统计 | `uptime` | 指标只统计真实收发期间，休眠数据会污染均值 |
| 令牌桶、限速、拥塞窗口衰减 | `uptime` | 休眠不需要补发配额，否则唤醒后出现突发洪峰 |
| 打洞探测、ICE 候选超时、P2P 协商计时 | `uptime` | 建连过程不存在跨休眠语义，超时应反映实际等待 |
| 拨测任务超时、单次探测耗时统计 | `uptime` | 量的就是实际网络耗时 |
| 优雅关闭等待超时 | `uptime` | 只看进程还活着的时间，与自然时间无关 |
| 会话有效期、登录态过期 | `continuous` | 用户关机 8 小时回来，会话应已过期 |
| 离线任务、下载任务、部署任务超时与过期 | `continuous` | 业务语义是自然时间，跨待机也应继续计时 |
| 缓存条目 TTL、资源热度衰减窗口 | `continuous` | 缓存应按自然时间失效，不能靠休眠延长寿命 |
| 业务重试退避的绝对截止时间 | `continuous` | 避免唤醒后大批任务同时到点集中爆发 |
| 日志时间戳、审计记录 | 都不用，走墙钟 | 需要人类可读的绝对时间 |
| 指标窗口聚合的整分钟 / 整小时对齐 | 都不用，走墙钟 | 需要与自然时间边界对齐 |

> **硬约束**：协议栈必须使用 `uptime`。进程冻结 30 分钟，`continuous` 差值就是 30 分钟，RTO 判定会立刻触发几十次重传，直接把链路打穿；这类时钟误用在移动端比在服务端更容易暴露，因为服务端几乎不会进入休眠。

---

## 4. 关键边界说明

1. **系统休眠（device sleep）**：`continuous_clock` 继续走时；`uptime_clock` 暂停。
2. **App 后台冻结（suspension / Jetsam）**：两个时钟本身依然在递增；但进程被操作系统挂起，事件循环和定时器回调无法在冻结期间执行。只能等 App 唤醒后，再计算时间差、批量检查超时。库无法实现后台自动回调。
3. 两个时钟都是**相对时钟**，只适合算差值，不能当作开机绝对时间；禁止用它们序列化持久化为绝对时间戳。
4. 平台存在能力差异时，做降级处理并保留日志提示，不返回非法时间值。
5. `continuous_clock` 重启后重置，因此持久化会话 TTL/离线任务过期时间必须同时保存墙钟基线（或重启后按墙钟重新锚定），不能只保存 `continuous_ns()` 数值跨进程重启使用。

---

## 5. 对外 API 设计

```cpp
namespace uvpp {

enum class clock_type {
  uptime,      // 系统休眠时停止计数
  continuous,  // 系统休眠期间继续递增
};

namespace clock {

using Nanos = std::uint64_t;

struct Capabilities {
  bool uptime_available = true;
  bool continuous_available = true;
  bool continuous_degraded = false;  // true 表示 continuous 实际退化为 uptime/低精度时钟
  const char* uptime_backend = "";   // 诊断用：如 "CLOCK_MONOTONIC"
  const char* continuous_backend = "";
};

/// 读取相对起点的纳秒值，单调递增。失败返回负错误码（Result 携带错误），
/// 成功返回有效纳秒样本。
Result<Nanos> uptime_ns();
Result<Nanos> continuous_ns();

/// 按显式时钟源读取；协议层默认传 clock_type::uptime。
Result<Nanos> now_ns(clock_type type);

/// 首次探测并缓存平台时钟能力/降级状态（进程内幂等、线程安全）。
const Capabilities& Capabilities();

}  // namespace clock

// 兼容现有 API：委托到 clock::uptime_ns() 的快路径；
// 若极端情况下底层不可用，返回 0 并已在首次探测记录错误日志。
UVPP_API std::uint64_t MonotonicNanos();

}  // namespace uvpp
```

`Timer` 支持指定时钟源，默认 `clock_type::uptime`；新增重载不破坏现有调用：

```cpp
class UVPP_API Timer : public Handle {
 public:
  struct Options {
    clock_type clock = clock_type::uptime;  // 协议默认行为
    bool self_closing = false;
  };

  static std::shared_ptr<Timer> Create(Loop* loop, int* error = nullptr);
  static std::shared_ptr<Timer> Create(Loop* loop, Options options, int* error = nullptr);

  int Start(std::chrono::milliseconds delay, Callback callback);
  int Start(std::chrono::milliseconds delay, Callback callback, clock_type clock);
  int Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat,
            Callback callback);
  int Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat,
            Callback callback, clock_type clock);

  clock_type clock() const noexcept;
  // ...既有 Again/Stop/SetRepeat/SetSelfClosing 保持不变
};
```

`Loop` 便捷入口增加带时钟源的重载，保留现有签名：

```cpp
std::shared_ptr<Timer> RunAfter(std::chrono::milliseconds delay,
                                std::function<void()> callback,
                                clock_type clock = clock_type::uptime);
std::shared_ptr<Timer> RunEvery(std::chrono::milliseconds interval,
                                std::function<void()> callback,
                                clock_type clock = clock_type::uptime);
```

设计要点：

- 协议层（KCP tick、QUIC idle、ICE/P2P 探测、心跳、限速、优雅关闭）一律显式或默认 `uptime`；业务会话/Session TTL、离线任务管理器、cache TTL 显式 `continuous`。
- `Result<Nanos>` 满足纯错误码与“读取失败返回错误状态”的要求；热点路径可先通过 `Capabilities()`/启动探测确认可用，再在确定成功场景使用 `clock::uptime_ns_unchecked()`？不引入 unchecked 前，若担心热路径开销，`Result<Nanos>` 为值内错误码结构（无异常、无堆分配），调用方可 `UVPP_TRY` 或在已知可用路径直接取 `.value()`（并断言）。实现阶段以零分配、单次系统调用为目标。
- 不提供全局 `SetDefaultClock`。

---

## 6. 事件循环与定时器补偿逻辑

### 6.1 两种定时器路径

- **`uptime` 定时器**：与现有 `uv_timer_t` 同源（libuv 的 `uv_now` 基于 `uv_hrtime`，即 `CLOCK_MONOTONIC` 语义），继续直接复用 libuv 定时器；`uv_timer` 在系统休眠期间停止计时，唤醒后不会把休眠时长算进 RTO/心跳超时，符合协议语义。
- **`continuous` 定时器**：libuv 原定时器无法感知系统休眠后的真实流逝，因此 uvpp 维护独立的 `continuous` 截止时间队列（`std::multimap<uint64_t, Timer*>` 或最小堆 + 稳定序列号），每次由 loop 的短周期 `uv_timer`（或 `uv_prepare`/`uv_check` 与 `uv_async` 唤醒）驱动检查；触发条件按 `clock::continuous_ns()` 判断。
  - 为减少无谓唤醒，内部补偿定时器只按“最近一个 `continuous` 截止时间”设置下一次 libuv 超时；若无 `continuous` 定时器则不创建内部定时器。
  - 回调在 loop 线程执行；`Start/Stop/Again` 仍要求 loop 线程调用（跨线程走 `RunInLoop`），与现有 `Timer` 约束一致。
  - `again()` / 重复定时器下一次截止时间基于**触发时刻的对应时钟快照**推进；若恢复后已过期多个周期，按“补跑最近若干次还是合并/跳过期次”需明确策略：对心跳/保活类合并为一次触发并推进到下一个未来周期（避免唤醒后风暴），对一次性超时全部按到期顺序各触发一次。实现中用 `catch_up` 策略：重复定时器默认合并到期周期（coalesce），一次性定时器逐个触发。

### 6.2 冻结恢复补偿流程

1. 事件循环正常阻塞等待（不轮询、不休眠忙等）。
2. 进程从冻结恢复后，loop 迭代开始/结束时读取选中时钟快照，计算距上次检查的真实流逝时间。
3. 遍历对应定时器队列，收集所有 `deadline <= now` 的定时器节点；按 deadline 顺序批量触发已到期回调。
4. 回调执行期间若注册新定时器或修改定时器，按稳定规则处理：本轮已收集列表按序执行；回调执行的副作用在下一轮检查中生效；正在执行的回调对应的 Timer 若被 `Stop()` 则不再触发后续重复。
5. 触发后计算下一个最近的 deadline，重新武装内部 libuv 定时器；若队列空则解除内部定时器，避免空转。
6. 不承诺后台唤醒执行：冻结期间不会触发任何回调。

### 6.3 与现有 libuv 的边界

- `Loop::UpdateTime()` 等 `uv_update_time` 行为不变；libuv 自身的 `uv_timer` 只服务 `uptime` 时钟。
- 不在 `uv_run` 外部阻塞检查；补偿必须嵌入 loop 迭代，避免多线程竞争和回调线程归属错误。
- 若业务自己在 `Loop` 上使用原生 `uv_timer_t`，不受影响；只有 `uvpp::Timer` 中显式 `continuous` 的实例进入补偿队列。

---

## 7. 平台适配层约束

1. **Darwin（iOS / macOS）**
   - `mach_continuous_time` 是相对时钟，起点无业务意义，只可靠差值。
   - 编译期/运行期判断系统版本，对老旧不支持的版本做降级并记录日志告警（降级到 `mach_absolute_time`，`continuous_degraded = true`）。
   - 使用 `mach_timebase_info` 做 numer/denom 换算，避免 32 位乘法溢出（先除后乘或 `__uint128_t` / 分步换算）；统一换算为纳秒返回。
2. **Android**
   - `CLOCK_BOOTTIME` 存在于新版 Android；运行时检测支持与否；不支持时 fallback 到 `elapsedRealtime()`（或等效单调时钟），置降级标志并记录日志告警。
   - 不依赖额外第三方库；JNI 不可用时优先 `CLOCK_BOOTTIME`，仍失败则降级到 `CLOCK_MONOTONIC`。
3. **Linux**
   - `CLOCK_MONOTONIC` 为 `uptime`；`CLOCK_BOOTTIME` 为 `continuous`；`clock_gettime` 可能返回负错误码（如 `EINVAL`/`EPERM` 在受限 seccomp 环境），需转换为 uv 错误码。
4. **Windows**
   - `QueryPerformanceCounter` 为 `uptime`；`QueryUnbiasedInterruptTimePrecise` 是包含休眠的优选，运行时不支持则 `GetTickCount64`（精度约 10–16ms，置降级标志）。
   - QPC 频率在进程启动时查询一次并缓存，换算时避免溢出（使用 128 位中间值或分步除法）。
5. **所有平台**
   - 时钟读取失败返回错误状态，不返回非法时间值。
   - 降级告警只记录一次（避免日志风暴），诊断信息可通过 `clock::Capabilities()` 读取并在启动日志中输出。

---

## 8. 协议栈与业务接入

- **KCP**：`KcpConn`/`KcpStream` 的 `Update` 调度、RTO、重传、探测、空闲回收全部基于 `uptime`；当前 `KcpStream` 的 `Tick` 定时器默认 `uptime`，不得因新增时钟能力改成 `continuous`。
- **QUIC**：idle timeout、PING/ACK 延时、拥塞控制采样使用 `uptime`；`msquic` 适配层维持现有语义。
- **ICE / P2P / STUN 探测**：候选超时、打洞重试、协商状态机、拨测超时全部 `uptime`。
- **业务层**：会话有效期、下载/部署任务超时、离线队列过期、cache TTL 显式使用 `continuous`；日志/审计/指标分钟对齐继续墙钟。
- 具体接入点由实现 Agent 在各模块完成后自查，禁止在协议代码里直接调用 `clock_gettime`/`QueryPerformanceCounter`/`mach_continuous_time`；统一走 `uvpp::clock`。

---

## 9. 实现要求

1. 独立平台适配层，隔离各操作系统原生 API（建议 `src/platform/clock_*.cc` 或 `src/core/clock_*.cc`，公共头保持 `include/uvpp/core/clock.h` 的 umbrella 导出）。
2. 时钟读取失败返回错误状态（纯错误码/`Result`），保证安全；降级路径可观测、只告警一次。
3. `Timer` 支持 `clock_type` 选择；保留旧签名与默认行为；`Loop::RunAfter/RunEvery` 增加时钟源重载。
4. 事件循环在进程恢复运行时，基于选中时钟自动补偿、批量检查超时；不改变现有 `uv_timer` 语义。
5. 配套单元测试，验证单调性、差值计算、降级策略、定时器时钟选择、冻结恢复补偿、重复定时器合并触发、停止/析构语义。
6. 对外文档明确区分两类时钟能力、平台降级风险、后台冻结限制，并更新 README / DESIGN / CHANGELOG / LAYOUT-MAP 与平台支持矩阵。

---

## 10. 测试与验收

- **时钟单元测试**：
  - `uptime_ns()` / `continuous_ns()` 多次读取单调不减，差值换算微秒/毫秒与 `Stopwatch` 一致。
  - `clock::Capabilities()` 幂等、线程安全；Linux 下至少 `uptime_backend` 为 `CLOCK_MONOTONIC`，`continuous_backend` 为 `CLOCK_BOOTTIME`（或记录降级）。
  - 模拟读取失败注入（适配层可注入测试钩子）：返回负错误码、不返回 0/垃圾值。
- **定时器测试**：
  - 默认 `Start` 仍走 `uptime`，现有全部 timer 用例通过。
  - 显式 `clock_type::continuous` 的 `Start`/`Again`/`Stop` 与重复定时器行为正确；`due_in()/clock()` 回读正确。
  - 冻结补偿：测试注入可控时钟快照，模拟 30 分钟冻结后调用 loop 检查，验证一次性定时器全部触发、重复定时器合并触发不风暴、新注册定时器在下一轮生效、已 Stop 的定时器不触发。
  - 未到期定时器不被提前触发；批量到期按 deadline 顺序触发；回调抛错策略与现有 timer 一致（异常禁用编译选项下不适用）。
- **回归**：全量 `uvpp_tests`、平台构型（Windows x86_64 / Linux x86_64&aarch64 / Android aarch64 / macOS arm64 / iOS arm64）编译检查；`python3 scripts/ci/check_layers.py` OK；独立头/consumer 验证。
- **文档验收**：README 明确给出 `clock_type` 选择表与最小示例；CHANGELOG 记录 v5.4.0；DESIGN/LAYOUT-MAP 说明适配层位置与降级行为；计划文档标记已实现。

---

## 11. 分阶段落地（建议）

1. **阶段 A（v5.4.0）**：`uvpp::clock` 双时钟接口 + 四平台适配层 + `Capabilities()`/降级告警 + 单元测试；`MonotonicNanos()` 委托到 `uptime` 保持兼容。
2. **阶段 B（v5.4.0）**：`Timer` 时钟源选择 + `continuous` 截止队列 + loop 冻结恢复补偿 + 测试。
3. **阶段 C（v5.4.1）**：业务层与协议栈审计（KCP/QUIC/ICE/P2P/限速/心跳确认 `uptime`；会话 TTL/离线任务/cache TTL 确认 `continuous`）；文档、示例与平台矩阵更新。


---

## 12. 落地记录（v5.20.0）

- **双时钟 API**：`include/uvpp/core/clock.h` 新增 `clock_type { uptime, continuous }`、`uvpp::clock::{Nanos, Capabilities, uptime_ns, continuous_ns, now_ns, Capabilities, SetSourceForTest}`；`MonotonicNanos()` 改为委托 `clock::uptime_ns()`（读取失败返回 0）。
- **平台适配**（`src/core/clock.cc`，公共头不引入平台头，`core` 层不新增依赖）：
  - Linux / Android：`CLOCK_MONOTONIC` / `CLOCK_BOOTTIME`，后者不可用时降级 `CLOCK_MONOTONIC` 并置 `continuous_degraded`；`clock_gettime` 失败转负 libuv 错误码。
  - Darwin：`mach_absolute_time` / `mach_continuous_time`（deployment target 低于 10.12/10.0 时编译期降级），`mach_timebase_info` 换算（`__int128` 或分步）。
  - Windows：`QueryPerformanceCounter` / 运行时 GetProcAddress 探测 `QueryUnbiasedInterruptTimePrecise`（不可用降级 `GetTickCount64`，毫秒粒度并标 degraded）。
  - `Capabilities()` 进程内幂等、线程安全；降级或 uptime 不可用时向 stderr 打印一次告警（`core` 不依赖 observability 日志模块，调用方仍可按 `Capabilities()` 结构化记录）。
  - `SetSourceForTest` 为测试注入读时钟/失败钩子，不改变真实平台能力探测。
- **Timer / Loop**：
  - `Timer::Options { clock_type clock = uptime; bool self_closing = false; }`、`Timer::Create(loop, options, error)`、`Start(..., clock_type)` 重载、`clock()`；旧签名保留并沿用 Options 中选定的时钟（默认 uptime）。
  - `Timer` 的 `uptime` 路径继续直接使用 `uv_timer_t`；`continuous` 路径由每个 loop 维护独立注册表，按 `(deadline_ns, sequence)` 排序，每个 Timer 自身 `uv_timer_t` 只作为唤醒器；loop 内建一个 unref 的内部 `uv_prepare_t` 在每次 libuv 迭代开始时驱动补偿，并用每 loop 迭代序号保证回调中新建/重启的定时器只在下一轮生效（`ArmWake` 至少 1 ms 避免同轮折叠）。
  - `Loop` 内建一个 unref 的内部 `uv_prepare_t`，在每次 libuv 迭代开始调用 `detail::PollContinuousTimers(loop)`，读取连续时钟快照并批量触发到期回调；一次性按 deadline 顺序逐个触发，重复定时器以触发时刻快照推进到下一个未来周期（合并错过周期，不产生风暴）；回调中 Stop 的定时器不会在同批后续被触发；新注册/重启的定时器进入下一轮；`Stop/Close/loop 析构` 从注册表移除。
  - 新增 `Loop::MakeTimer(clock_type, int*)`、`RunAfter(delay, cb, clock_type, int* = nullptr)`、`RunEvery(interval, cb, clock_type, int* = nullptr)`；保留原 `RunAfter/RunEvery` 签名（原第三参是 `int* error`，因此带时钟源版本采用重载而非默认参数）。
  - 限制与边界：不承诺后台唤醒/冻结期间执行回调；进程恢复后的补偿发生在下一次 loop 迭代开始；`continuous` 定时器在 `due_in()`/`repeat()`/`clock()`/`IsActive()`/`Again()` 上语义与 uptime 对齐（one-shot `Again()` 仍返回 `UV_EINVAL`）。
- **测试**：`tests/unit/core/test_clock.cc` 新增单调性/差值、Linux 后端名与 Capabilities 幂等、失败注入、注入源驱动；`tests/unit/core/test_timer.cc` 新增真实时钟 continuous、Options/Start/Again/Stop/due_in/repeat/clock、30 分钟冻结批量补偿（顺序、coalesce、停止、回调内新建下一轮）、失败注入与工厂重载、RunAfter/RunEvery。
- **协议/业务口径**：默认 `uptime` 的现有调用方行为不变；`docs/API-REFERENCE.md` 增加双时钟选择表与示例，`src/p2p/ip_capability.cc` 的探测时间戳改用 `clock::uptime_ns()`。
