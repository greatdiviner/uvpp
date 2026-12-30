# PLAN-CODEC：uvpp 统一二进制编解码工具 `util::codec`

> 状态：**已落地（v5.2.0，核心组件 + 首批 TLV/KCP 迁移完成；其余批次按 §9.5 继续清理）**。输入方案：`DESIGN_CODEC.md`（2026-12-25）。
> 目标：把 uvpp 内所有字节级序列化/反序列化场景统一收口到 `uvpp::util::codec`：
> 私有协议头/协议帧读写、TLV 编解码、KCP 内部字段编解码、P2P 协商与信令附属二进制字段、
> 网络报文构造、本地持久化元数据读写。
> 定位：底层轻量二进制编解码工具，**不做反射、不做 schema、不替代 Protobuf**；
> 复杂业务结构化消息仍走可选 Protobuf 插件。
> 补充（2026-12-29）：**P2P 数据面（客户端/SDK 之间）固定用本工具表达**，不引 protobuf；
> 控制面（客户端↔信令、PCDN 后端服务互调）走 `protobuf-lite`，见 `PLAN-PROTOBUF.md` §11。
> 不影响已发布的 v5.1.0 API；`uvpp/core/codec.h` 的流分帧 Codec 保持原职责不变。


## 0. 落地记录（v5.2.0）

- 公共入口：`include/uvpp/core/util/codec.h`（已收录进 `<uvpp/core.h>` 与 `<uvpp/uvpp.h>`）；公共头不包含 `<uv.h>`，
  `detail::ErrorCode()` 在 `src/core/util/codec.cc` 映射到 `UV_ENOBUFS / UV_EINVAL / UV_EMSGSIZE / UV_E2BIG / UV_EPROTO / UV_ENOTSUP`。
- 分层实现：`detail/codec/primitive.h`（`load/store_u16_be|u16_le` 等类型名在前、`_be/_le` 后缀的标量读写（覆盖 u16/i16/u32/i32/u64/i64/f32/f64）、`VarintSize/EncodeVarint/DecodeVarint/AppendVarint`、`CodecLimits`）、
  `primitive_c.h`（C 兼容底层）、`writer.h`（固定 span / `measuring()` / sticky error / 失败回滚）、
  `reader.h`（原子读取 / 零拷贝 `string()`、`bytes()` / `Rewind`）、`container.h`（`vector/set/map/unordered_set/unordered_map` 的 `_be`/`_le`，
  支持嵌套；元素数与嵌套深度上限）。
- 构建：`src/core/util/codec.cc` 加入 `cmake/modules/core.cmake` 的 `UVPP_CORE_SOURCES`，不新增独立 target，零第三方依赖。
- 首批迁移：`src/core/tlv.cc` 的 canonical varint 与字节读写、`src/core/codec.cc` 旧 varint（薄转发，保留宽松行为与 `UV_EINVAL`）；
  `src/transport/kcp.cc`、`kcp_{wire,frame,conv,handshake,session}.cc`、`kcp_migration.cc`、`kcp_stream.cc`、`src/p2p/p2p_kcp.cc` 的字节序读写统一为 `util::codec` primitive；
  `include/uvpp/core/detail/endian.h` 收敛为 `primitive_c.h` 的薄包装，`third_party/kcp/ikcp.c` 无需改动 C 源码。
- 测试：新增 `tests/unit/core/test_util_codec.cc`（15 项），覆盖显式大小端/非对齐、varint 边界与非法编码、混合字段往返、
  sticky writer/回滚、reader 原子性与 `Rewind`、字符串/容器/嵌套/输入总字节限制、容器稳定性与零拷贝视图；
  既有 TLV/KCP 全量测试与 `scripts/ci/check_layers.py` 通过，wire 字节格式不变。
- 后续：按 §9.5 继续清理 signaling/rpc/p2p wire/STUN/TURN/FEC/持久化等手写字节解析，并补跨平台交叉编译实测。

---

## 1. 目标与边界

### 1.1 统一收口

后续 uvpp 内所有需要把内存数据映射为可发送/可落盘二进制 buffer 的场景，统一调用本组件：

- 私有二进制协议头、协议帧字段读写；
- TLV 的 tag/length/value 编解码；
- KCP 协议字段（64 位 conv、序列号、确认号、窗口、FEC 元数据、迁移与认证载荷头等）；
- P2P 协商报文、信令附属二进制字段（UVNP 固定头/Probe/Binder 等）；
- 本地缓存、元数据存储等二进制读写；
- 其他网络报文构造与解析。

### 1.2 核心要求

- 跨平台兼容：Windows x86_64、Linux x86_64/aarch64、Android aarch64、macOS arm64、iOS arm64；
- 显式处理大端/小端，禁止依赖主机字节序；
- 边界检查安全：防止越界读写、恶意超长分配与容器元素数爆炸；
- 错误模型对齐 uvpp：无 C++ 异常，统一负的错误码；
- 模块独立：不依赖 libuv 事件循环、协程 runtime、传输层；核心只依赖标准库与 uvpp 错误码约定；
- 无反射：自定义结构体由业务显式组合基础接口拼装，不自动推导字段。

### 1.3 不做的事（红线）

- 不做反射：不自动序列化任意 C++ `struct`/`class`；
- 不做 schema 管理：不管理消息版本与字段演进；复杂业务对象走可选 Protobuf 插件；
- 不绑定传输层：codec 只产出/解析字节 buffer，不关心来自网络、文件还是内存；
- 不内置压缩/加密：压缩、加密作为独立过滤器挂在 buffer 之上；
- 不序列化容器内部布局/哈希桶状态：`unordered_*` 只序列化元素集合；
- 禁止直接 `memcpy` 结构体或容器内部内存布局，所有字段逐个编码，规避 padding、对齐、ABI 跨平台差异。

---

## 2. 支持类型清单

### 2.1 基础原子类型

- 固定宽度整数：`int8_t`、`uint8_t`、`int16_t`、`uint16_t`、`int32_t`、`uint32_t`、`int64_t`、`uint64_t`；
- 浮点：`float`、`double`（IEEE-754，所有目标平台满足；按原始位模式传输）；
- 原始字节：`std::span<std::uint8_t>` / `std::span<const std::uint8_t>`、定长 `char` 数组；
- 字符串：`std::string`、`std::string_view`（长度前缀 + 原始 UTF-8 字节，不自动补 `\0`）。

### 2.2 容器类型

- `std::vector<T>`（list，有序可重复）；
- `std::set<T>`（有序唯一集合）；
- `std::map<K, V>`（有序键值映射）；
- `std::unordered_set<T>`（无序集合）；
- `std::unordered_map<K, V>`（无序键值映射）。

### 2.3 可选附加

- `varint` / LEB128 变长整数，用于长度前缀、容器元素计数等高频小整数；
- 与现有 `uvpp/core/tlv.h`、Protobuf wire 共用 canonical varint 规则（拒绝超长编码、最多 10 字节）。

---

## 3. 二进制编码规则（固定，跨平台一致）

1. **字节序显式**：所有多字节数值必须显式指定大端（`be`，网络序）或小端（`le`）。网络报文/TLV 推荐大端，本地持久化可自选小端。禁止依赖主机字节序；内部用基于 `memcpy` + 位移的 C 兼容 primitive 实现，不运行时探测、不依赖非对齐访问。
2. **容器统一范式**：`vector` / `set` / `map` / `unordered_set` / `unordered_map` 一律先写 varint 元素数量，再逐个序列化元素；`map` / `unordered_map` 条目依次写 key、value。解码时严格校验元素数量上限，防止恶意超长分配。
3. **字符串/字节块**：`varint 长度 + 原始字节`；字符串按 UTF-8 字节原样传输，不做本地编码转换、不补结尾 `\0`。
4. **禁止结构体直拷**：禁止直接 `memcpy` 结构体、容器内部布局；字段逐个编码。
5. **有序 vs 无序容器顺序约定**：`set`/`map` 遍历顺序稳定，相同数据产出二进制稳定，可用于校验、签名、去重；`unordered_set`/`unordered_map` 遍历顺序由哈希实现决定，二进制顺序不保证稳定，签名/校验场景必须优先使用有序容器。
6. **定长数值**：整数与浮点固定宽度、显式字节序；浮点按 IEEE-754 位模式保存，不使用文本格式。

---

## 4. 内部分层（对外统一 `uvpp::util::codec`）

对外命名空间统一为 `uvpp::util::codec`；内部按三层组织，便于维护与单元测试：

### 4.1 primitive（原子转换，无状态）

- 纯函数：单个值 ↔ 字节的大小端转换；
- 不持有缓冲区、不维护游标；
- 多字节接口统一“类型名在前，`_be`/`_le` 后缀”：`u32_be`、`i64_le`、`f64_be` 等；容器同样为 `vector_be`、`map_le`、`unordered_map_be` 等；单字节 `u8`/`i8`、`bytes`/`raw_bytes`/`string` 不区分大小端、不附加 `_be/_le` 后缀；
- 浮点用 `std::bit_cast`（或等价 memcpy）在 `float`/`double` 与同宽无符号整数间转换，保持位模式。

### 4.2 buffer stream（reader / writer，带游标）

- 持有 `std::span<std::uint8_t>`（writer）或 `std::span<const std::uint8_t>`（reader）+ 内部偏移游标；
- 顺序读写、自动推进游标、越界检查；内部调用 primitive；
- 支持“仅测量编码长度”模式：不写入，只计算序列化占用字节；
- writer 采用与现有 `tlv::Writer` 一致的粘滞错误（sticky error）语义：任一步失败后后续操作 no-op，`ok()` 为 false；
- reader 单次读取失败时游标回滚到该次调用前的位置（可预期、可重试/报错），容器读到一半失败不得留下半消费状态。

### 4.3 container（容器扩展）

- 基于 reader/writer 实现 `vector` / `set` / `map` / `unordered_set` / `unordered_map` 编解码；
- 统一“varint 数量前缀 + 逐元素”规则；不引入哈希函数、哈希种子、桶结构的序列化；
- 容器模板定义放在公共入口包含的内部头文件中，保证使用者无需额外 include 私有分片。

---

## 5. 对外 API 风格（C0 定稿参考）

### 5.1 写入

```cpp
uvpp::util::codec::writer w(buf_span);   // 固定输出 buffer，或 measure 模式

w.u32_be(1234);
w.i64_be(-5678);
w.f32_be(3.14f);
w.string("hello");

w.vector_be<int32_t>(vec_data);
w.map_be<std::string, uint64_t>(kv_map);
w.unordered_set_be<uint32_t>(uset);
w.unordered_map_be<std::string, uint16_t>(umap);

if (!w.ok()) {
  // w.error() 给出首个错误码；失败操作不推进游标（或保持失败前的一致前缀）
}
```

- writer 的每个字段/容器方法支持链式调用（返回 `writer&`），错误通过 `ok()/error()` 查询；
- 也提供直接返回 `Result<void>` 的显式检查形式，供需要逐字段早退的调用点使用；
- `measure` 模式不写字节、不分配，只累加编码长度。

### 5.2 读取

```cpp
uvpp::util::codec::reader r(buf_span);

auto v1 = r.u32_be();          // Result<uint32_t>
auto v2 = r.i64_be();          // Result<int64_t>
auto v3 = r.f32_be();          // Result<float>
auto s  = r.string();          // Result<std::string_view>（视图指向输入 buffer）

auto vec = r.vector_be<int32_t>();
auto m   = r.map_be<std::string, uint64_t>();
auto us  = r.unordered_set_be<uint32_t>();
auto um  = r.unordered_map_be<std::string, uint16_t>();
```

### 5.3 长度测量

```cpp
std::size_t n = uvpp::util::codec::measure([&](uvpp::util::codec::writer& w) {
  w.u32_be(1234);
  w.string("hello");
});
```

（具体函数签名允许在 C0 设计评审时微调，但必须保持“只测长度、不分配/不写出”语义。）

---

## 6. 错误模型与校验

- 不抛 C++ 异常；所有可能失败的操作返回错误码或通过 sticky writer 暴露首个错误码，对齐 uvpp 全局负错误码体系；
- 错误码约定（实现前在 `codec.h` 固化并写测试）：

| 错误码 | 场景 |
| --- | --- |
| `UV_ENOBUFS` | writer 目标 buffer 空间不足，无法写入当前完整字段 |
| `UV_EINVAL` | reader 输入被截断、参数为空/非法、长度/游标越界 |
| `UV_EMSGSIZE` | 字符串/字节块/整包超过配置上限，或编码结果超过目标尺寸 |
| `UV_E2BIG` | 容器元素数量超上限，或嵌套深度超限 |
| `UV_EPROTO` | 非规范 varint（超长编码）、容器长度与数据不自洽等协议级错误 |
| `UV_ENOTSUP` | 请求了未支持的编解码类型/字节序选项 |

- 读取失败时游标状态保持可预期：单次读取失败回滚游标，便于上层回滚或报错；
- `CodecLimits`（或等价配置）提供硬上限：单字符串/字节块长度、容器元素数量、总字节数等；用于防恶意超长分配；
- 解码提供“严格校验”开关（默认开启）：开启后对超长字符串、超大容器、非法/非规范 varint 直接失败；硬上限始终生效，不因关闭严格模式而放开内存安全边界。

---

## 7. 跨平台兼容约束

- 固定宽度整数使用 `<cstdint>` 标准别名，不自定义 `int8` 等宏；
- 浮点约定 IEEE-754，并在公共文档/静态断言标注该前提；
- 大小端转换基于显式 `memcpy` + 移位实现（`primitive_c.h`），不运行时探测、无不经 `memcpy` 的非对齐解引用；
- 字符编码统一 UTF-8，不依赖平台本地编码；
- codec 模块不引入 libuv、协程、传输、第三方编解码库；可在所有目标平台独立编译；
- 遵循 `docs/SUPPORTED_PLATFORMS.md` 基线：Windows x86_64、Linux x86_64/aarch64、Android aarch64、macOS arm64、iOS arm64。

---

## 8. 在 uvpp v5.1 仓库中的落位与命名适配

v5.0.0 起公共头按十个模块组织并禁止新增平铺根头，因此本计划的落地位置按当前架构适配如下：

### 8.1 头文件与命名空间

- 命名空间保持输入方案要求的 `uvpp::util::codec`；
- 公共入口：`include/uvpp/core/util/codec.h`（归 `core` 模块；由模块伞头 `<uvpp/core.h>` 收录）；
- 分层实现头：`include/uvpp/core/detail/codec/primitive.h`、`primitive_c.h`（C 兼容底层，供 vendored `ikcp.c` 与旧 `endian.h` 薄包装共享）、`writer.h`、`reader.h`、`container.h`
  （`detail` 目录不作为独立 API 承诺；由 `codec.h` 统一包含/转发，模板定义必须随入口可见）；
- 不新增顶层 `util` 模块、不改 `scripts/ci/check_layers.py` 的十模块模型；`core` 模块本身无上层依赖，
  符合 codec“不依赖 libuv/协程/传输”的定位；
- 现有 `include/uvpp/core/codec.h` 是流分帧层（`LengthPrefixedCodec` / `LineCodec`）与 varint 辅助函数，
  职责独立，保持路径与命名不变；新二进制编解码统一使用 `uvpp::util::codec` 命名空间，不与其冲突。

### 8.2 构建接入

- uvpp v5.1 使用单一 `uvpp` 聚合目标与 `cmake/modules/<module>.cmake` 源清单；
  本组件加入 `cmake/modules/core.cmake` 的 `UVPP_CORE_SOURCES`（零第三方依赖、默认随 core 编译），
  不另建 CMake target（避免破坏单目标导出/安装 consumer 模型；如未来拆库再评估独立 target）；
- 非模板实现统一放 `src/core/util/codec.cc`，
  公共非模板函数（`VarintSize`/`EncodeVarint`/`DecodeVarint`/`AppendVarint` 与 `detail::ErrorCode`）标 `UVPP_API`，模板放公共头；
- 新增头文件后重新生成 `include/uvpp/core.h` 模块伞头并跑 `scripts/ci/check_layers.py`。

### 8.3 与现有工具的关系

- `include/uvpp/core/codec.h` 的 `uvpp::codec::AppendVarint/VarintSize/DecodeVarint`：
  实现下沉到 `util::codec` 的 varint/reader/writer；旧函数保留为薄转发（保持现有调用方与 ABI/行为兼容），
  后续大版本再决定是否移除；
- `include/uvpp/core/detail/endian.h`（当前 C 兼容 `uvpp_load_*`/`uvpp_store_*`，被
  `third_party/kcp/ikcp.c` 与多个 KCP/P2P 源文件使用）：作为首批迁移对象，统一到 primitive 的底层
  C 兼容 `static inline` 实现；保留旧函数名作为薄包装直到迁移完成，避免一次性破坏 vendored C 代码；
- `include/uvpp/core/tlv.h`：TLV 的 tag/len 仍保持 canonical varint 与 tag 0 拒绝语义，字节级
  varint/bytes 读写委托 codec；
- `core/util.h` 的 hex/base64/percent/CRC/HexDump 是业务级编码与校验，不属于二进制编解码，
  不并入 `util::codec`。

---

## 9. 典型落地场景与首批迁移范围

### 9.1 二进制协议 / TLV

- 协议头字段（magic、msg_type、payload_len 等）用 writer/reader 读写；
- TLV 的 type、length 用基础整数/varint 接口；value 调用字节块/容器接口；
- TLV 层只负责嵌套与类型分发，字节级编解码全部委托 codec。

### 9.2 KCP 内部编解码

- uvpp KCP 封装层的 64 位 conv、序列号、确认号、窗口、重传计数、FEC 元数据、迁移/认证载荷头等，
  统一走 codec 整数/字节接口；
- 首批文件：`src/transport/kcp.cc`、`src/transport/kcp_{wire,frame,conv,handshake,session}.cc`、`src/transport/kcp_migration.cc`、
  `src/transport/kcp_stream.cc`、`src/p2p/p2p_kcp.cc`；`third_party/kcp/ikcp.c` 通过共享的 C 兼容
  primitive 底层头使用同一实现，不改变上游 KCP 24B 头的线上格式；
- 不在 uvpp 自己的 KCP 封装层内手写大小端转换、字节偏移解析。

### 9.3 网络报文构造

- 信令帧、P2P 协商报文（UVNP 公共头/固定结构报文/Probe/Binder）、探测包等头部字段统一由 codec
  编码后送入传输层；
- 业务层结构化消息仍走 TLV 或可选 Protobuf 插件，不把字段编号/schema 塞入 codec。

### 9.4 文件持久化

- 本地缓存、元数据索引等二进制落盘格式复用同一套 codec 接口；本地存储可选择小端；
- 持久化格式仍需自带版本号与字段边界，不在 codec 内做 schema 迁移。

### 9.5 后续批次清点

完成 TLV/KCP 首批迁移后，再分批清理其他手写字节解析点（`src/rpc/rpc.cc`、`src/signaling/signaling.cc`、
`src/p2p/p2p_wire.cc` / 信令 wire、STUN/TURN 固定字段、FEC 头、元数据持久化等），
并立下规则：新增二进制协议字段默认使用 `util::codec`，不再新增私有 `load/store` 大小端代码。

---

## 10. 实现顺序（给实现 Agent；C0–C4 已在 v5.2.0 完成，C5 其余批次待继续）

1. **C0 接口定稿**：固化错误码表、`CodecLimits`、`writer/reader` 构造与 `measure` 签名、
   头文件落位（`core/util/codec.h` + `core/detail/codec/*.h`），先写头文件与契约测试。
2. **C1 primitive 与 varint**：实现整数/浮点/字节块 be/le 转换；实现与现有 TLV 一致的
   canonical LEB128 varint（含超长编码拒绝）；`uvpp::codec` 旧 varint 函数改为转发。
3. **C2 writer / reader 骨架**：游标推进、越界检查、sticky writer 错误、reader 失败回滚、
   measure 模式、字符串/字节块长度前缀编解码；单元测试覆盖边界/极值。
4. **C3 容器扩展**：依次实现 `vector` → `set`/`map` → `unordered_set`/`unordered_map`；
   元素数量/嵌套/总字节硬上限；签名场景文档明确优先有序容器。
5. **C4 首批业务迁移**：TLV 与 uvpp KCP 封装层切换到 codec；统一 `core/detail/endian.h` 与
   vendored ikcp 的底层字节序实现，保留旧符号薄包装；清除这批文件中的手写大小端/偏移解析。
6. **C5 收尾与验收**：清理其余批次字节解析、更新 `core.h` 伞头/`LAYOUT-MAP`/`DESIGN`/`README`、
   跑跨平台编译与全量测试；统计迁移前后 wire 字节逐字节一致。

---

## 11. 测试与验收要求

### 11.1 单元测试（`tests/unit/core/test_util_codec.cc`）

- 原子类型：`be`/`le` 往返一致、字节序逐字节正确、正负值、极值、浮点边界（`0.0`、`-0.0`、`±∞`、NaN 位模式保持）；
- 字符串/字节块：空串、含 `\0` 字节、UTF-8 多字节、长度前缀边界；
- 容器：`vector`/`set`/`map`/`unordered_*` 往返一致；空容器、单元素、多元素；有序容器同数据多次编码二进制稳定；无序容器用例只校验往返一致；
- 边界：buffer 不足、游标越界、截断输入、非法长度、非规范 varint、超大容器数量/超长字符串全部被拒并返回约定错误码；
- 失败语义：writer sticky error 后不再写；reader 失败回滚游标且不泄漏半状态；`measure` 长度与真实编码长度一致；
- 与 `tlv`/KCP 的兼容回归：迁移前后同一消息编码字节完全一致，未知 TLV 字段透传不变。

### 11.2 跨平台验证

- 全部目标平台（Windows x86_64、Linux x86_64/aarch64、Android aarch64、macOS arm64、iOS arm64）
  编译通过、0 warning；
- 大小端行为在各平台一致（Linux x86_64 / aarch64 至少实编验证）；
- 无线程、无 libuv/协程依赖（头文件独立包含测试可编译）。

### 11.3 落地验收

- TLV 编码、uvpp KCP 内部字段编解码全部迁移到 `util::codec`；对应文件中的手写大小端/偏移解析清除；
- 既有 `uvpp::codec` varint 与 TLV 行为兼容测试全绿；
- 新增二进制协议字段默认使用 codec，不再新增私有字节解析代码；
- 默认构型全量测试全绿，安装 consumer 通过。
