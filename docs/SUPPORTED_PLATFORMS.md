# Supported Platforms (uvpp)

基线策略：主线常态化 CI 验证；可选兼容仅保证可编译，不做全量回归；其余不主动维护。系统版本统一对齐 2020 年前后发布版本；过旧版本不再做兼容性保证。

|Platform|Minimum OS Version|Kernel / Baseline|Main Arch|Optional Arch|Not Maintained|
|-|-|-|-|-|-|
|Windows|Windows 10 20H2 (19042)|NT 10.0.19042，兼容 Win11|x86_64|arm64|32-bit, Win7/8, older Win10|
|Linux|—|Kernel ≥ 5.4 (recommended ≥ 5.5)|x86_64, aarch64|riscv64 (on demand)|Kernel < 5.4, 32-bit, armv7|
|Android|Android 11 (API 30)|Vendor-defined kernel|aarch64 (arm64-v8a)|armv7 (on demand)|API ≤ 29, legacy ABI|
|macOS|macOS 11 Big Sur|XNU, support universal binary|arm64|x86_64 (transitional universal)|macOS ≤ 10.15|
|iOS (device)|iOS 14|XNU|arm64|simulator arch (debug only)|iOS ≤ 13, 32-bit|

## 分项说明

### Windows

- 最低 Windows 10 20H2；所有 Win11 版本天然高于基线，直接支持。
- arm64 属于可选，面向 Surface、ARM 笔记本等，不作为默认 CI 必跑。
- 不再投入精力适配 32 位。


### Linux

- 内核 5.4 为折中选择：大量云、边缘、服务器 LTS 发行版以此为基底；若业务环境全部是新云实例，可将推荐基线上调到 5.10。
- aarch64 不是小众架构：云 ARM 服务器、边缘盒子属于主线，CI 必须跑。
- 发行版只是参考，判定标准优先看内核版本。


### Android

- 判定标准以 API Level 30 为准，不卡死内核版本；厂商定制内核差异很大。
- Android 11 首发设备允许的上游 Linux 内核分支：
  - android-4.14-stable（上游 4.14）
  - android-4.19-stable（上游 4.19）
  - android11-5.4（上游 5.4）
- 老设备升级到 Android 11 时，仍可能沿用更早的 4.9、4.4 等厂商定制内核；这类场景不纳入强制基线。
- 主线只面向 arm64-v8a；armv7 仅在业务明确需要时自行开启，不做默认验证。


### macOS

- macOS 11 Big Sur 是跨架构一代系统：同期存在 Intel x86_64 版本与 M1 arm64 版本，支持 Universal 二进制与 Rosetta 2。
- 长期方向：主线重心 arm64；短期商用可输出 universal 二进制，后续时机成熟再移除 x86_64。


### iOS

- 真机交付只认 arm64；模拟器（x86_64 / arm64）只是调试工具，不纳入发布验证。
- iOS 14 已完全淘汰 32 位设备，无需考虑。


## 工程落地约束

- 平台检测：编译期校验是否低于基线，输出明确警告或错误。
- 平台抽象层（platform/）内的系统调用、socket 选项、文件 API 按基线能力编写，不堆砌大量 #ifdef 兼容老系统。
- 可选插件（protobuf_codec、xlog、quic、kcp 等）同样遵循这套基线，在不支持的平台自动 disable，而不是编译报错。


## 单调时钟矩阵（v5.20.0 / `uvpp::clock`）

| 平台 | `uptime_clock` | `continuous_clock` | 降级 |
|---|---|---|---|
| Windows x86_64 | `QueryPerformanceCounter` | `QueryUnbiasedInterruptTimePrecise`（运行时探测） | 不可用时 `GetTickCount64`（ms 粒度），`continuous_degraded=true` |
| Linux x86_64/aarch64 | `CLOCK_MONOTONIC` | `CLOCK_BOOTTIME` | 老内核无 `CLOCK_BOOTTIME` 时回落 `CLOCK_MONOTONIC`，`continuous_degraded=true` |
| Android aarch64 | `CLOCK_MONOTONIC` | `CLOCK_BOOTTIME` | 不可用时回落 `CLOCK_MONOTONIC`，`continuous_degraded=true` |
| macOS arm64 / iOS arm64 | `mach_absolute_time` | `mach_continuous_time` | 低 deployment target 编译期回落 `mach_absolute_time`，`continuous_degraded=true` |

读取失败返回负 libuv 错误码（不返回 0）；`clock::Capabilities()` 暴露后端名称与降级状态。`continuous` 定时器不承诺后台唤醒，冻结恢复后在下一次 loop 迭代补偿。
