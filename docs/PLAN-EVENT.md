# PLAN-EVENT：订阅原语收敛与协程事件流

> 状态：**待实现**。本文是交给实现 Agent 的施工单，按第 6 节顺序执行，做不完就停在最后一个绿的检查点，不要一次改完再回头找问题。  
> 输入需求：uvpp 该不该新增 EventBus 模块；如果不该加，现有的事件与订阅能力该怎么收敛。  
> 结论：**不新增公开 EventBus 模块**。`Channel<T>`、`Event`、`Select`、`CancelToken` 已经把「协程等事件」这件事做完了，缺的是上面那层「一次发布、多消费、回调与协程同源」的广播源，以及 `config`、`registry` 两处各写一遍的订阅实现。本轮只做这两件事，并把「哪些场景不准走总线」写成规矩。

> 来源：飞书文档《PLAN-EVENT：订阅原语收敛与协程事件流》（https://feishu.doubao.com/docx/YcoHd5mi8oHutvxaYbOcAzbv6Ac），2026-12-30 加入开发计划。

## 1. 结论与范围

### 1.1 为什么不加公开 EventBus

三条理由，按否决强度排。

**能力已经在 core 里。**`Event`（`include/uvpp/core/go.h:820`）是可 `co_await` 的一次性信号，`Set()` 幂等、同时唤醒当前与未来的等待者、能被 `CancelToken` 打断成 `UV_ECANCELED`；`Channel<T>`（`go.h:195`）带 `TrySend`、`TryRecv`、`Close`，可以进 `Select` 多路等待（`include/uvpp/core/select.h`）；`WaitGroup`、`Mutex` 也都是协程感知的。再包一层 EventBus，只是在这些原语上多一层间接，不增加任何表达力。

**两处订阅已经在破坏「一份实现」。**`include/uvpp/config/config.h:40-41` 自己写着「订阅句柄（与 `registry::SubscriptionId` 同一形状，但两者不互通）」。两个模块各自维护 `std::map<id, handler>`、各自的容量检查、各自的派发循环。第三个模块出现时就会复制第三遍，而且第三遍肯定和前面两遍不一样。

**数据面不能用总线。** 现在 `resilience/tap.h` 走 opt-in 采样加捕获预算，`observability/metrics.h` 走聚合快照，`core/go.h` 的 tick 用 `TrySend` 加 `dropped` 合并背压。这三处都是「有界、可丢、带统计」的旁路。给每包每 RPC 再加一条广播路径，代价是 fan-out 随订阅者数量线性放大，百万 pps 量级上不可接受。

### 1.2 那为什么还要做 Topic

因为「回调式消费」和「协程式消费」必须是同一个源。现在 `config` 只能回调：协程里想等一次配置变更，得自己写一个 `std::function` 转 `Channel` 的桥，桥里没有容量、没有丢弃统计、没有关闭语义，每个调用方都付一遍这笔钱。

`detail::Topic<T>` 就是这一层：一个发布点、N 个订阅者，订阅者可以是回调也可以是 `Channel` 流；容量、丢弃策略、统计、退订语义由它一处决定。

### 1.3 本轮范围

| 任务 | 交付物 | 完成判据 |
|-|-|-|
| A 收敛 | `include/uvpp/core/detail/topic.h` + `config`、`registry` 改为它的使用者 | 两个模块不再各自出现 `std::map<id, handler>` 与派发快照拷贝 |
| B 协程流 | `Topic::SubscribeStream()`，返回可 `co_await` 的流 | 协程侧不再需要写回调到 `Channel` 的桥 |
| C 边界书面化 | `docs/EVENT-DESIGN.md` 一页规矩表 | 「什么事件走哪条路、什么不准走总线」有可引用的书面依据 |
| 不做 | 进程级 shutdown/reload 广播 | 见第 7 节，本轮明确排除 |

## 2. 现状与问题

| 编号 | 问题 | 证据位置 | 后果 |
|-|-|-|-|
| E1 | 两套订阅同形不互通 | `config.h:40-41`；`registry.h:75-78`；`config.h:203-204` | 句柄、RAII 工具、配额语义无法共用；新模块第三次复制 |
| E2 | 每次派发全量拷贝 | `src/config/config.cc:541-556`；`src/registry/registry.cc:665-681` | 每轮一次 `vector` 分配 + N 次 `std::function` 拷贝，派发路径上出现不可控的分配点 |
| E3 | 语义分叉 | `config` 按 `ns` 过滤（`config.cc:546-549`），`registry` 全量派发（`registry.cc:669-673`）；统计一处增量维护（`config.cc:467`）、一处重算（`registry.cc:890`） | 同一形状两种行为，给协程侧做桥要各写一遍 |
| E4 | 只能回调 | `config.h:203`、`registry.h:75` | 协程消费必须手写桥，桥里没有背压与丢弃统计 |
| E5 | 没有背压表达 | 同上 | 慢消费者要么阻塞发布方，要么无声堆积 |
| E6 | 没有 RAII 句柄 | 两处都只有 `Unsubscribe(id)` | 漏退订会一直占 `max_subscribers` 配额，只能靠 `UV_ENOENT` 事后发现 |
| E7 | 数据面禁令没落纸 | `resilience/tap.h`、`observability/metrics.h` 各有一套旁路，规矩只在注释里 | 新模块容易把「通知」当「管道」用 |

### 2.1 派发成本实测

复刻两种派发形状，负载用 `RegistryEvent` 的近似体（两个字符串加三个标量），回调真读负载避免被优化掉。形状 A 是现状（`map<id, std::function>` 加每轮快照拷贝），形状 B 是提案（`vector<Slot{fn, ctx}>` 缓存 `data()` 直接调）。基准在 `EventCenter-v2/bench/emitshape.cpp`，`g++ -O2 -std=c++17` 三轮，纳秒每次派发：

| 订阅数 | A 现状 | B 槽位 | 倍数 |
|-|-|-|-|
| 1 | 20.1 至 30.3 | 1.9 至 7.2 | 波动大，不作结论 |
| 8 | 71.5 至 73.8 | 12.6 至 13.0 | 5.7 |
| 64 | 499.7 至 509.7 | 77.2 至 81.3 | 6.5 |

差值是 59 纳秒（8 订阅）和 422 纳秒（64 订阅）每次派发。`registry` 的事件只在节点注册、负载变更、进入 draining、下线、过期清扫时产生，量级在每秒十到数百次，折算下来每秒不到一百微秒。

**所以这条改动不是性能任务。** 立项理由是 E2 的分配点、E3 的语义分叉、E6 的生命周期，性能只是顺带的副作用。如果谁把这次改动包装成「性能优化」，评审时按需求不成立退回。64 订阅那一列只在 `config` 的极端多订阅场景里可能出现，也不足以撑起一个性能结论。

## 3. 设计

### 3.1 复用既有原语，不要重造

| 既有原语 | 位置 | 本轮用途 | 不要重造的东西 |
|-|-|-|-|
| `detail::ParkNode` | `include/uvpp/core/go.h` 内部 | 等待者挂起与唤醒 | 不要自己写等待队列 |
| `Channel<T>` | `go.h:195` | 流的载体 | 不要写真协程唤醒逻辑 |
| `CancelToken` / `CancelState` | `include/uvpp/core/cancel.h:82-90` | 流等待的超时与取消 | 不要写独立超时机制 |
| `Select` | `include/uvpp/core/select.h` | 流与定时器、其他通道混等 | 不要写多路等待器 |
| `Loop::Post` | `include/uvpp/core/loop.h` | 跨线程发布切回 loop | 不要自建线程队列 |

**硬约束**：`Topic` 只依赖 `core` 内部头。`scripts/ci/check_layers.py` 里 `core` 的依赖集是空集，`config` 只允许 `core`、`store`、`proto`，`registry` 允许 `core`、`platform`、`transport`、`store`、`proto`。新头放 `core/detail/` 下，不新增跨模块边。

### 3.2 数据结构

```
Topic<T>
├── std::vector<Slot> slots_         // 派发热路径只碰这一段
│   Slot { Handler fn; void* ctx;    // 回调订阅：fn 为空表示流订阅
│          Channel<T>* stream;       // 流订阅：所有权在 Topic
│          std::string key;          // 空 = 全量订阅
│          SubscriptionId id;
│          bool dead; }              // 墓碑
├── std::unordered_map<SubscriptionId, std::size_t> index_   // 冷路径：id 到下标
├── std::mutex mutex_                // 只保护 slots_ 与 index_ 的结构变更
├── Loop* loop_                      // Publish 与流的线程归属
├── Stats stats_                     // published / delivered / dropped / subscribers
└── std::uint64_t next_id_ = 1
```

订阅与退订是低频操作，可以用哈希表换 O(1) 的下标定位；派发是唯一需要快的路径，只顺序扫 `slots_`。这个取舍要写进头文件注释，否则下一个人会把 `slots_` 换成 `std::map` 图省事。

### 3.3 派发语义

这张表是本轮的核心契约，实现时逐条落测试，不许自行发挥。

| 场景 | 本轮行为 | 理由 |
|-|-|-|
| 派发顺序 | 按订阅顺序（`id` 升序，即 `slots_` 下标序），稳定 | 快照式实现的顺序同样稳定，不能退化成哈希序 |
| 派发中 `Subscribe` | 本轮不收到，下一轮开始 | `slots_` 尾部 append，缓存的数量不包含新元素，`data()` 指针不会因扩容失效 |
| 派发中 `Unsubscribe` | **本轮立即不再调用** | 置 `dead` 墓碑，不移动元素。注意这是行为变更：现在 `registry` 是先拷快照再调用，已退订者本轮仍会收到一次 |
| 派发中压缩 | 只在派发结束后做；派发中只置墓碑 | 元素移动会让缓存的 `data()` 指针失效 |
| 墓碑压缩时机 | 派发结束时若 `dead` 过半则压缩 | 摊还 O(1)，且防住「订阅退订反复循环把 `slots_` 撑爆」这个坑 |
| 回调内重入同一 `Topic` 的 `Publish` | 允许，深度上限 4；超出丢弃并 `++dropped`，只记一次日志 | 不留递归爆炸的口子，也不为此上锁 |
| 回调抛异常 | 不捕获。uvpp 零异常，调用方自己保证 | 与全库口径一致 |
| 回调内 `Subscribe` 自己 | 按「派发中 Subscribe」处理，下一轮生效 | 避免无限自增长 |
| 跨 `Topic` 嵌套发布 | 允许，不设深度限制 | 与同一 topic 的重入区分开 |

`Unsubscribe` 未知 id 返回 `UV_ENOENT`，这条既有约定保留：`registry.cc:896` 的注释明说「让多取消一次变成可观测的调用方 bug」。新实现不许改成静默成功。

### 3.4 线程模型

**硬约束**：`Topic` 构造时绑定 `Loop*`，`Publish` 与 `SubscribeStream` 都是 loop-affine，和 `Channel`、`Event`、`Mutex` 同一条规矩。

- 回调订阅：`Subscribe`、`Unsubscribe` 允许从任意线程调用，`mutex_` 保护结构变更。
- 流订阅：`SubscribeStream` 必须在 `loop_` 线程调用，因为 `Channel` 是 loop-affine。
- 非 loop 线程 `Publish`：内部 `Loop::Post` 切回 loop 再串行派发，返回 `void`，**不承诺同步完成**。要求同步可见的调用方自己先切线程。
- 派发期间不加锁：`Publish` 在循环开始前把 `slots_` 数量与 `data()` 取好，回调里只读。回调回查 `Get()`、`Fetch()` 时不会自锁，这正是现在两处实现写「锁外分发」的原因，要保留这个性质。

### 3.5 背压策略

| 策略 | 行为 | 适用 |
|-|-|-|
| `kDropOldest` | 环形缓冲，满则丢最旧，`++dropped` | 默认。事件是通知不是数据，丢中间态无损 |
| `kLatestOnly` | 只保留最新一条，中间的合并掉 | 配置变更、节点状态快照这类「只关心当前值」的源 |
| `kKeepAll` | 无界增长 | 仅用于明确低频、且调用方要求一条不丢的源。用的时候要在注释里写清为什么 |

流深度默认 32，`Options` 可覆盖。**硬约束**：`kKeepAll` 不给默认值，任何使用点都要在代码里显式选择并写明理由。

### 3.6 错误码

| 情况 | 返回 |
|-|-|
| handler 为空、`key` 非法（`config` 的 `ns` 为空） | `UV_EINVAL` |
| 订阅数达到 `max_subscribers` | `UV_ENOSPC` |
| `Unsubscribe` 未知 id | `UV_ENOENT` |
| 向已关闭的流发布 | `UV_EPIPE`，并按 `dropped` 计 |
| 等待被取消 | `UV_ECANCELED`，由 `CancelToken` 给出 |

### 3.7 接口草案

```cpp
// include/uvpp/core/detail/topic.h  —— 内部头，不进 uvpp.h 伞头，不加 UVPP_API
namespace uvpp::detail {

enum class Overflow : std::uint8_t { kDropOldest, kLatestOnly, kKeepAll };

template <typename T>
class Topic {
 public:
  using Handler = std::function<void(const T&)>;

  struct Options {
    std::size_t max_subscribers = 256;
    std::size_t stream_depth = 32;
    Overflow overflow = Overflow::kDropOldest;
  };

  struct Stats {
    std::uint64_t published = 0;
    std::uint64_t delivered = 0;
    std::uint64_t dropped = 0;
    std::size_t subscribers = 0;
  };

  /// 绑定 loop。`nullptr` 是调用方 bug，构造即断言并返回无效状态由调用方检查。
  Topic(Loop* loop, Options options = {});

  /// 回调订阅。`key` 为空表示全量；非空时只收 `Publish(value, key)` 匹配的。
  Result<SubscriptionId> Subscribe(std::string_view key, Handler handler);
  Result<void> Unsubscribe(SubscriptionId id);

  /// 协程流：每个订阅者一条独立 `Channel<T>`。必须在 loop 线程调用。
  class Stream {
   public:
    Stream(Stream&&) noexcept;
    ~Stream();                       // 析构即退订，且关闭通道
    Channel<T>& channel() noexcept;
    SubscriptionId id() const noexcept;
  };
  Result<Stream> SubscribeStream(std::string_view key);

  /// 同步发布：当前线程把回调与流投递都走完才返回（loop 线程调用时）。
  /// 非 loop 线程调用时 Post 到 loop，返回不代表已派发。
  void Publish(const T& value, std::string_view key = {});

  Stats stats() const;
};

}  // namespace uvpp::detail
```

`Stream` 的形态是踩过坑的结论：**不要**让订阅返回一个「析构就退订」的裸句柄。EventCenter v2 里 `bus.on<Ev>(&app);` 这句最自然的写法会让临时对象立刻析构，订阅完立即退订，是一次真实的易用性事故。所以这里分两个角色：`SubscriptionId` 是纯值、可以随便丢；`Stream` 才持有生命周期。

### 3.8 与现有 API 的关系

- `config::Subscribe(ns, handler)` 与 `registry::Subscribe(handler)` 签名不动，内部改成 `Topic` 使用者，`ns` 映射到 `Topic` 的 `key` 参数，`registry` 传空 key（全量）。
- `config` 的 `Stats.subscribers` 与 `registry` 的 `Stats.subscribers` 改为从 `Topic::stats()` 取，不再各自增量维护或重算。
- 新增 `SubscribeStream`，与既有 `Subscribe` 并列，不改既有调用方。

## 4. 改造清单

### 4.1 新增文件

| 文件 | 内容 |
|-|-|
| `include/uvpp/core/detail/topic.h` | `Topic<T>` 全部实现，header-only，`#pragma once` |
| `tests/unit/core/test_topic.cc` | 第 5.1 节的用例，命名与既有 `test_go_parity.cc` 同风格 |
| `docs/EVENT-DESIGN.md` | 第 1.2 节的定位加上「事件分类规矩表」 |

`core/detail/` 下现有 `endian.h`、`frame_pool.h` 等，检查脚本 `check_layers.py` 只枚举模块一级目录里的头，`detail/` 不进白名单，所以不需要改脚本。`check_include_guards.py` 会扫全部头，必须 `#pragma once`。

### 4.2 `config` 改造

1. `src/config/config.cc` 里 `struct Subscription`、`subscribers_`、`next_subscription_` 删除，换成 `detail::Topic<ConfigEvent> topic_`。
2. `Subscribe`（`config.cc:459`）改为：校验 `ns` 与 handler 后调 `topic_.Subscribe(ns, handler)`，`UV_EINVAL` 与 `UV_ENOSPC` 的来源不变。
3. `Emit`（`config.cc:541`）改为：先 `event.event_seq = ++event_seq_`（这个序号仍归 `config` 自己，`Topic` 不管业务序号），再 `topic_.Publish(event, event.ns)`。
4. `Unsubscribe`（`config.cc:471`）直接委托，`UV_ENOENT` 语义不变。
5. `Stats` 里 `subscribers` 从 `topic_.stats()` 取。

### 4.3 `registry` 改造

1. `src/registry/registry.cc` 里 `subscribers_`、`next_subscription_`（`registry.cc:650-651`）删除，换成 `detail::Topic<RegistryEvent> topic_`。
2. `Dispatch`（`registry.cc:665-681`）整体删除，`Emit` 尾部改成 `topic_.Publish(event)`。
3. `Subscribe`（`registry.cc:884-891`）、`Unsubscribe`（`registry.cc:894-897`）委托，`UV_ENOSPC` 与 `UV_ENOENT` 语义不变。
4. **行为变更**：派发中退订的订阅者本轮不再收到事件（见 3.3 表）。这一条要进 `CHANGELOG.md`，并检查现有调用方有没有依赖旧行为。
5. `event_seq_` 与 `stats_.events_total` 保持在 `registry` 内，`Topic` 不接管业务序号。

### 4.4 不碰的东西

`resilience/tap.h`、`core/go.h` 的 tick、`observability/metrics.h`、`metric_sink.h`、`trace.h`、`log_route.h` 全部保持原样。它们各自有采样、预算、聚合、路由语义，套进 `Topic` 是净损失。

## 5. 验收标准

### 5.1 单测

| 用例 | 期望 |
|-|-|
| 回调订阅收到发布 | `delivered` 与回调次数一致 |
| 两订阅者按订阅顺序收到 | 顺序等于 `id` 升序，重复 1000 轮稳定 |
| 派发中订阅 | 本轮不收，下一轮收到 |
| 派发中退订自己 | 本轮后续订阅者仍收到，自己不收，无 `UAF`（ASan 下必跑） |
| 派发中退订别人 | 被退订者本轮不再被调用 |
| 订阅退订循环 10 万次 | `slots_` 容量不随循环次数增长，单次耗时回到基线 |
| 流订阅收到有序值 | 无丢、无重、顺序一致 |
| 流深度满且 `kDropOldest` | 丢最旧，`dropped` 计数准确 |
| `kLatestOnly` | 只留最新，中间的合并 |
| 流等待带 `Deadline` | 超时返回 `UV_ECANCELED` 或约定错误码 |
| `Stream` 析构 | 自动退订，通道关闭，后续发布不上报 |
| 未知 id 退订 | `UV_ENOENT` |
| 达到 `max_subscribers` | `UV_ENOSPC`，且已订阅者不受影响 |
| 回调内重入 `Publish` 5 层 | 第 5 层被丢弃，`dropped` 加一，不崩不栈溢出 |
| 多线程 `Subscribe` 与 `Publish` 并发（TSan） | 无数据竞争，无死锁 |
| `config`、`registry` 既有单测 | 全绿，不改断言（除 3.3 的行为变更点） |

### 5.2 性能门槛

| 指标 | 门槛 | 依据 |
|-|-|-|
| `Publish` 8 订阅（纯回调） | 小于 20 ns | 实测 12.6 ns，留 50% 余量 |
| `Publish` 64 订阅 | 小于 120 ns | 实测 77 至 81 ns |
| `Publish` 8 订阅且带 key 匹配 | 小于 28 ns | 多一次 `string_view` 比较 |
| `Subscribe` 加 `Unsubscribe` | 各小于 200 ns | 冷路径，含一次哈希表操作 |
| 稳态派发零分配 | 是 | 压测期间 `operator new` 计数不变 |

门槛用 `benchmarks/` 下既有基准框架加一个 `topic` 用例，跟仓库现有的性能回归脚本一起跑。

### 5.3 工程约束

- `-Wall -Wextra -Wpedantic` 零警告；无异常、无 RTTI 依赖。
- ASan、UBSan、TSan 三种构建下 `test_topic` 全绿。
- `python3 scripts/ci/check_include_guards.py` 与 `python3 scripts/ci/check_layers.py` 通过。
- 现有构建树（`build-matrix`、`build-min`、`build-notls`、`build-quic`、`build-asan`、`build-redis`、`build-pg`）逐个能编译通过；本改动只碰 header 与两个模块的 `src`，不允许引入新的第三方依赖。
- `uvpp.h` 伞头不加 `topic.h`，`tests/unit/core/test_api_surface.cc` 不新增 `Topic` 条目——它是内部原语，不是公开 API。

### 5.4 文档与版本

- `docs/EVENT-DESIGN.md`：事件分类规矩表（见 5.5），加一句「本文件是事件路径的唯一依据」。
- `CHANGELOG.md`：新增条目，写清 `config`、`registry` 内部改造与派发中退订的行为变更。
- 版本号按 MINOR 推进；按仓库现行单一来源规则，只改 `include/uvpp/version.h` 的版本宏，顶层 `CMakeLists.txt` 在 `project()` 前解析该头推导 `PROJECT_VERSION`（见 `docs/PLAN-VERSION-HEADER.md`），不再维护两处版本号。

### 5.5 事件分类规矩表（写进 `docs/EVENT-DESIGN.md`）

| 事件类型 | 走哪条路 | 理由 |
|-|-|-|
| 配置变更、注册表节点变更 | `config` 与 `registry` 既有 `Subscribe`，落 `Topic` | 多消费者、低频、需要跨进程对账 |
| 连接建立、会话状态、拨测结果 | 直接回调或 `co_await`，不广播 | 单个所有者，广播只会让责任不清 |
| 每包、每 RPC 的观测 | 直接调用加 `tap` 采样 | 数据面不能有 fan-out |
| 指标、追踪、日志路由 | `metric_sink`、`trace`、`log_route` | 已有聚合与路由语义 |
| 请求与响应配对 | 禁止走总线，用 `Task` 或 `rpc` | 总线不承载应答，语义会糊 |
| 进程关闭、模块重载 | 本轮不做，见第 7 节 | 需要全局顺序，属于另一件事 |

## 6. 实施顺序

| 步骤 | 内容 | 检查点 |
|-|-|-|
| S1 | 写 `topic.h` 与 `test_topic.cc`，不动任何调用方 | 单测全绿，三种 sanitizer 通过，层检查通过 |
| S2 | `config` 切到 `Topic`（含 `ns` 到 key 的映射） | `tests/unit/config` 全绿，`Publish` 性能达 5.2 门槛 |
| S3 | `registry` 切到 `Topic`，删除 `Dispatch` | `tests/unit/registry` 全绿，行为变更点有新用例覆盖 |
| S4 | `docs/EVENT-DESIGN.md`、`CHANGELOG.md`、版本号 | 文档能独立回答「某个事件该走哪条路」 |

每个步骤单独一个提交，提交信息写清「改了什么、行为变更在哪」。S2 与 S3 不合并，因为它们影响不同的调用方；一旦 S3 出问题，能只回退 S3。

## 7. 明确不做

| 方向 | 为什么封死 | 替代 |
|-|-|-|
| 公开 EventBus 模块 | 公开 API 面要覆盖 11 个构建树、`uvpp.h` 伞头、`test_api_surface`；换来的表达力为零 | `detail::Topic<T>` 内部原语 |
| 字符串事件名 | 哈希与拼写错误不可编译期检查，注册表还得维护字符串生命周期 | 编译期整数 id 或 `enum class` |
| 热路径用任意 `std::function` | 同场景外部参照里 8 订阅 68 ns，比槽位慢五倍，还带捕获堆分配 | 槽位加函数指针，或编译期函数指针模板参数 |
| 跨线程广播总线 | fan-out 随订阅者线性放大，数据面扛不住；跨线程只该传指针 | 跨线程用 `Loop::Post`，不要广播语义 |
| 事件优先级、条件监听 | 复杂度换不来收益，调用方自己 `if` 更清楚 | 订阅侧自行过滤 |
| 异步队列总线 | 延迟不可控，语义滑向消息队列，出问题无法定位 | `kDropOldest` 的流订阅 |
| 进程级 shutdown/reload 广播 | 需要全局顺序与依赖排序，属于生命周期管理，不是事件分发。触发条件：出现两个以上模块需要统一关闭顺序时，另立设计做集中注册表 | 各模块现有 `Shutdown()` 顺序调用 |
| 把 `tap`、`metrics` 改成 `Topic` | 两套已有采样、预算、聚合语义，改造是净损失 | 保持原样 |

## 8. 交接约束

1. 从 `main` 拉 `feat/topic` 分支，不直接推 `main`。
2. 不改 `config`、`registry` 的公开签名，不改 `max_subscribers` 的默认值。
3. `detail/` 下不引入第三方依赖，不 include 除 `core` 之外的模块头。
4. 派发语义遇到歧义，以 3.3 表为准；表里没有的，先在提交信息里写清判断再实现，不要自行发明第三条语义。
5. 完成后回报：改了哪些文件、单测名单与结果、5.2 实测数字、行为变更点、遗留项。回报里不要写「已优化性能」这类结论，只写数字。
