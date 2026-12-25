# PLAN-VERSION-HEADER：uvpp 版本号头文件

> 状态：**已落地（v4.18.0；v4.19.0 完成唯一来源收敛，见 §7；v4.19.1 版本字符串改为宏推导，见 §8）**。范围：把当前仅在构建/安装树生成的
> `uvpp/version.h` 收敛为源码树内的公开头文件，并补齐运行时版本查询 API。
> 不影响 v4.17.0 已发布的 64 位 conv KCP 实现。

## 1. 现状与问题（v4.17.0）

- 版本宏来自 `cmake/version.h.in`，在配置阶段 `configure_file` 到
  `build/generated/uvpp/version.h`；`uvpp.h` 第 121 行和 `src/signaling_ops.cc`
  通过 `<uvpp/version.h>` 使用它。
- 源码树没有 `include/uvpp/version.h`：直接从源码目录用 IDE 打开、或不做
  CMake configure 就按头文件路径索引时，头文件不存在；生成头与源码头混用也
  容易在 include 顺序上产生歧义。
- 已有宏：`UVPP_VERSION_MAJOR/MINOR/PATCH/STRING/NUMBER`，以及 C++ 的
  `uvpp::LibuvVersionString()`；缺少 uvpp 自身的运行时字符串查询入口，调用方
  只能依赖宏字符串或自己拼装版本。
- `project(uvpp VERSION ...)` 是当前唯一版本来源；`install(DIRECTORY include/uvpp)`
  安装源码头，另外用单独 `install(FILES .../generated/uvpp/version.h)` 补生成头。

## 2. 目标与约束

1. **源码树直接可用**：`include/uvpp/version.h` 纳入版本控制，`#include
   <uvpp/version.h>` 不依赖 CMake 生成步骤即可解析；安装树包含同一份头文件。
2. **单一版本来源不漂移**：版本号仍以顶层 `CMakeLists.txt` 的
   `project(uvpp VERSION X.Y.Z)` 为准；配置阶段读取源码 `version.h` 的四个宏并与
   `PROJECT_VERSION` 比对，不一致立即 `FATAL_ERROR`（文案指明两处文件），避免
   手工改头文件或 CMake 版本漏改。
3. **不破坏已有 API**：`UVPP_VERSION_MAJOR/MINOR/PATCH/STRING/NUMBER` 宏名称和
   `uvpp::LibuvVersionString()` 保持不变，`uvpp/uvpp.h` 继续包含
   `<uvpp/version.h>`；`signaling_ops` 的 `version` 字段继续使用
   `UVPP_VERSION_STRING`。
4. **头文件可独立包含**：C 侧只暴露纯宏（可直接用于 `#if`）；C++ 侧额外提供
   `uvpp::VersionString()` 运行时函数，模板不引入 libuv 头或其它依赖，仅依赖
   `uvpp/export.h` 做 `UVPP_API` 导出。

## 3. 方案

### 3.1 版本头内容

`include/uvpp/version.h`（源码树唯一头文件，替代 `cmake/version.h.in`）：

```cpp
#pragma once

#define UVPP_VERSION_MAJOR 4
#define UVPP_VERSION_MINOR 18
#define UVPP_VERSION_PATCH 0
#define UVPP_VERSION_STRING "4.18.0"
#define UVPP_VERSION_NUMBER \
  (UVPP_VERSION_MAJOR * 10000 + UVPP_VERSION_MINOR * 100 + UVPP_VERSION_PATCH)
#define UVPP_VERSION_AT_LEAST(major, minor, patch) \
  (UVPP_VERSION_NUMBER >= ((major) * 10000 + (minor) * 100 + (patch)))

#ifdef __cplusplus
#include <uvpp/export.h>
namespace uvpp {
/// uvpp 自身版本，等于 UVPP_VERSION_STRING。
UVPP_API const char* VersionString() noexcept;
/// 编译 uvpp 时链接的 libuv 版本（保留原有接口）。
UVPP_API const char* LibuvVersionString() noexcept;
}  // namespace uvpp
#endif
```

- 运行时实现放在 `src/version.cc`：`VersionString()` 返回
  `UVPP_VERSION_STRING`；保留 libuv 最低版本 `static_assert` 和
  `LibuvVersionString()` 实现不动。
- 可选但不默认增加：不引入 `Version` 结构体/整型 getter，避免为三个宏再扩散
  ABI；调用方需要数值时用 `UVPP_VERSION_AT_LEAST` 或 `UVPP_VERSION_NUMBER`。
- C 兼容性：宏区在 C 编译器下也可包含；C++ 区仅由 `#ifdef __cplusplus` 包装。

### 3.2 CMake 与安装

- 删除 `configure_file(cmake/version.h.in -> generated/uvpp/version.h)` 与
  `cmake/version.h.in`；删除 build interface 的
  `${CMAKE_CURRENT_BINARY_DIR}/generated` include 路径（若没有其它生成头；当前
  `grep generated CMakeLists.txt` 仅版本头相关命中）。
- 删除单独的 `install(FILES .../generated/uvpp/version.h ...)`；现有的
  `install(DIRECTORY include/uvpp DESTINATION ...)` 已安装源码 `version.h`。
- 在 `project()` 之后加入一致性检查：用正则读取
  `include/uvpp/version.h` 的 `UVPP_VERSION_MAJOR/MINOR/PATCH`，与
  `PROJECT_VERSION_MAJOR/MINOR/PATCH` 比较；不一致报错并给出两处修改位置。
  检查失败不生成半成品头（因为不再生成）。
- 保持 `UVPP_BUILD_SHARED=ON` 下 `UVPP_API` 导出 `VersionString`；确认
  Windows DLL 符号导出与静态库消费者均可链接。

### 3.3 文档与版本

- `README.md`：在公共头列表/API 说明中补充 `uvpp/version.h` 与运行时版本查询；
  文档列表加入本计划。
- `docs/DESIGN.md`：新增一节（§17.90）说明版本头单一来源、configure 期一致性
  守卫、C/C++ 包含边界、安装路径。
- `CHANGELOG.md`：v4.18.0 条目记录源码树版本头、`uvpp::VersionString()`、移除
  生成头与新增一致性检查；同步升级 CMake `VERSION 4.18.0` 与头文件宏。

## 4. 测试计划

新增 `tests/test_version.cc`（注册到现有 `UVPP_BUILD_TESTS`）：

1. 宏一致性：`UVPP_VERSION_AT_LEAST(MAJOR, MINOR, PATCH)` 为真，且对
   `(MAJOR, MINOR, PATCH+1)` 为假（边界边界用实际宏值计算，避免写死）。
2. `std::string_view(uvpp::VersionString()) == UVPP_VERSION_STRING`；
   `uvpp::LibuvVersionString()` 非空（不改变既有 libuv 最低版本
   `static_assert` 与实现）。
3. 独立包含：一个只 `#include <uvpp/version.h>` 的测试编译单元能通过（不通过
   `uvpp/uvpp.h`），并在 C++ 侧调用 `uvpp::VersionString()`。
4. CMake 守卫：人工改 `include/uvpp/version.h` 的 patch 号后重新配置必须失败
   （作为开发验证步骤记录，不写成运行时测试；或加一个 CMake 脚本负例检查）。
5. 安装/consumer：`cmake --install` 后安装目录存在
   `include/uvpp/version.h`，且安装树中无旧的 `generated/uvpp/version.h`
   重复来源；`find_package(uvpp)` consumer 只 include 版本头并调用
   `VersionString()` 编译链接通过。
6. 回归：`build/uvpp_tests` 全量通过；KCP 相关 60 项不受影响；Windows/Linux
   aarch64/macOS arm64/Android aarch64 至少做 `version.h` + `version.cc` 的
   交叉编译检查。

## 5. 实施顺序与检查表

- [x] 1. 新建 `include/uvpp/version.h`，把 `cmake/version.h.in` 的宏与
      `VersionString()` 声明迁入；`src/version.cc` 实现 `VersionString()`。
- [x] 2. CMake 删除 `configure_file`/生成 include 路径/单独 install，新增
      `project(VERSION)` 与头宏一致性校验；删除 `cmake/version.h.in`。
- [x] 3. 新增 `tests/test_version.cc` 并接入 `CMakeLists.txt` 测试源列表。
- [x] 4. 跑全量测试、安装与 `find_package` consumer、四平台交叉编译；更新
      `README.md`/`docs/DESIGN.md`/`CHANGELOG.md`，版本升至 `4.18.0`。
- [x] 5. 自查后提交并推送 GitHub `main`。

## 6. 风险与回滚

- **风险**：消费者在 `-I` 顺序中同时带旧 build/generated 与源码 include 时出现
  同名头。缓解：删除生成头与 generated include 路径，只保留源码头；升级说明中
  写明“旧 `build/generated/uvpp/version.h` 已被移除”。
- **风险**：手工只改 CMake 或只改头文件导致不一致。缓解：配置期宏校验直接
  fail closed，CI 任何一次 configure 都能拦住。
- **回滚**：本计划只涉及头文件/宏/查询函数和构建脚本；回滚单个提交即可恢复
  v4.17.0 的生成头方案，无网络协议、ABI 数据结构或持久化格式变更。


## 7. v4.19 收敛：version.h 成为唯一版本来源

v4.18 的落地形态仍是 `CMakeLists.txt` 的 `project(VERSION)` 为准、配置期拿头文件做一致性
比对。按用户进一步要求，v4.19 改为：

- `CMakeLists.txt` 在 `project()` **之前**读取 `include/uvpp/version.h`，用正则提取
  `UVPP_VERSION_MAJOR/MINOR/PATCH`，拼接 `major.minor.patch` 后作为
  `project(uvpp VERSION ...)` 的参数；`PROJECT_VERSION`、包配置版本（`PACKAGE_VERSION`）、
  SONAME/安装路径全部派生自该头，CMake 不再书写版本字面量。
- `project()` 前校验四个宏存在，且 `UVPP_VERSION_STRING` 必须等于
  `MAJOR.MINOR.PATCH` 拼接结果；缺失或不一致直接 `FATAL_ERROR`。删除 v4.18 的
  “CMake 为准”比对块与报错文案。
- `include/uvpp/version.h` 注释同步改为唯一来源说明；公开宏/API/ABI 不变，版本升至
  `4.19.0`。
- 验证：
  - 干净目录配置生成 `uvpp-config-version.cmake` 中 `PACKAGE_VERSION "4.19.0"`。
  - 仅临时改 `version.h` 的 `PATCH/STRING` 为 `4.19.7`（未动 CMake），配置通过且生成
    `PACKAGE_VERSION "4.19.7"`，证明头文件单独驱动 CMake 版本。
  - 仅临时改 `UVPP_VERSION_STRING` 为 `4.19.9`（与数字宏不一致），配置按预期
    `FATAL_ERROR` 并提示内部不一致，验证后恢复。
  - 全量 `build/uvpp_tests` 与安装 `find_package` consumer 回归通过（详见 CHANGELOG
    v4.19.0）。
- 检查表：
  - [x] `CMakeLists.txt` 在 `project()` 前解析并派生 `PROJECT_VERSION`
  - [x] 删除 CMake 版本字面量与旧的镜像比对块，保留头内部一致性校验
  - [x] 仅改头文件的版本驱动负例/正例验证
  - [x] 文档、CHANGELOG、README 同步并提交推送


## 8. v4.19.1：UVPP_VERSION_STRING 由数字宏推导

- `version.h` 用两级字符串化宏 `UVPP_DETAIL_STRINGIFY` / `UVPP_DETAIL_STRINGIFY_IMPL`
  把 `UVPP_VERSION_STRING` 定义为
  `STRINGIFY(MAJOR) "." STRINGIFY(MINOR) "." STRINGIFY(PATCH)`，避免第四处字符串字面量。
- `CMakeLists.txt` 删除 `UVPP_VERSION_STRING` 正则解析和比对段，仅保留三个数字宏解析；
  `project(VERSION)` / 包版本仍由数字宏派生。
- 验证：C11 与 C++23 独立程序检查宏字符串与 `UVPP_VERSION_NUMBER`；干净目录配置生成包
  版本 `4.19.1`；全量 `uvpp_tests` 与安装 consumer 回归通过（详见 CHANGELOG v4.19.1）。
- 检查表：
  - [x] 版本字符串改为两级字符串化推导
  - [x] CMake 去掉字符串字面量解析
  - [x] C/C++ 宏验证、配置验证、全量测试与 consumer 验证
  - [x] 文档/CHANGELOG/README 同步并提交推送
