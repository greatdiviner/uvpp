// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file cache.h
/// @brief 有界缓存：LRU / FIFO / LFU / SLRU 四个策略，外加统一的 TTL 与统计。
///
/// 一个"统一基础设施库"里，缓存几乎总是出现在同一批位置：资源目录、DNS 结果、
/// 凭证/票据、分片位置表、按 peer 的链路画像。它们的共同需求不是"能存"，而是
/// **有界 + 可解释的淘汰 + 能看出命中率**：
///
///   * 有界：内存必须由容量决定，而不是由对端发来多少 key 决定；
///   * 可解释：淘汰策略决定了"什么会活下来"，扫描一把就冲掉热数据是最常见的线上事故；
///   * 可观测：命中/未命中/淘汰/过期计数是判断"缓存到底有没有用"的唯一依据。
///
/// 四个策略的选择依据（这是本文件唯一需要先想清楚的事）：
///
/// | 策略 | 活下来的是 | 什么时候选它 |
/// | --- | --- | --- |
/// | `Lru` | 最近被访问过的 | 默认。热点会持续被访问，访问间隔能反映价值 |
/// | `Fifo` | 最早进来的 | 访问顺序与价值无关（一次性扫表、纯日志回放），或不希望"命中改变顺序" |
/// | `Lfu` | 访问次数最多的 | 热点集合稳定、长期不变（节点画像、静态资源），且能接受频率饱和 |
/// | `Slru` | 先证明过自己、再被反复访问的 | 有周期性全量扫描（备份、巡检、审计），需要抵抗扫描污染 |
///
/// 这四者都是**值类型、单线程受限**（与 `TokenBucket`、`Limiter` 同一个约定）：
/// 一个实例只归一个 loop/线程使用，跨线程请用 `Loop::Post` 或按线程各持一份。
/// 不做内置锁：加锁的缓存会在高并发下退化成一把全局互斥量，而分片（每线程一份、
/// 按 key 哈希选片）本来就是使用者的选择，库不该替他决定。
///
/// 时间一律外部注入（`now_nanos`），因此淘汰与过期都是纯函数，可以完全单测——
/// 这一条与 `rate_limit.h` / `throttle.h` 一致。
///
/// @code
/// #include <uvpp/core/cache.h>
///
/// uvpp::cache::Options options;
/// options.capacity = 4096;              // 0 = 无上限（只用 TTL 控制生命周期）
/// options.ttl_nanos = 30'000'000'000;   // 30s；0 = 不过期
/// uvpp::cache::Slru<std::string, Blob> cache(options);
///
/// if (auto* hit = cache.Find(key, uvpp::MonotonicNanos())) {
///   return *hit;                        // 命中：Slru 会把它挪进 protected 段
/// }
/// auto loaded = co_await Load(key);
/// cache.Put(key, std::move(loaded));
/// @endcode

// 拆分后的各部分见同目录 cache/{common,lru,fifo,lfu,slru,frequency_sketch,wtenylfu,arc}.h；
// 本文件保留为伞头，包含全部内容以保持兼容。
#include <uvpp/core/cache/common.h>
#include <uvpp/core/cache/lru.h>
#include <uvpp/core/cache/fifo.h>
#include <uvpp/core/cache/lfu.h>
#include <uvpp/core/cache/slru.h>
#include <uvpp/core/cache/frequency_sketch.h>
#include <uvpp/core/cache/wtenylfu.h>
#include <uvpp/core/cache/arc.h>
