// uvpp - signaling: umbrella header for the signaling session layer.
//
// SPDX-License-Identifier: MIT
#pragma once

// ---------------------------------------------------------------------------
// signaling: 一个长连接上的会话层（客户端 <-> 信令节点）
// ---------------------------------------------------------------------------
//
// 这一层解决的问题是「一条 TCP/TLS 长连接上，两个进程怎么认人、怎么续传、
// 怎么不让重复请求把副作用做两遍」，而不是「怎么把字节发出去」——后者是
// `Stream` 已经做完的事。所以这里只有五样东西：
//
//   * `Envelope`  线格式的帧（20 字节头 + TLV 体），业务不认识的字段原样带过；
//   * `Message`   协议消息的强类型视图（`hello`/`heartbeat`/`bye`/...）；
//   * `Session`   服务端一条连接的会话对象，业务通过它回话；
//   * `Server`    监听 + 握手 + 路由表 + 离线队列 + 优雅关停；
//   * `Client`    拨号 + 握手 + 心跳 + 请求/应答配对 + 断线续传。
//
// 三个必须先讲清楚的设计决定（后面写代码时会反复用到）：
//
//   1. **seq/ack 不是重传。** 底下是 TCP，TCP 已经保证「不丢、不重、有序」；
//      在这一层再做重传只会把延迟做坏。seq/ack 干三件事：断线后告诉服务端
//      「我收到第几条了」（续传）、给客户端一个去重窗口的锚点（同一条业务
//      请求不执行两遍）、让 catalog 增量能判断「基线还在不在窗口里」。
//      所以 `ack` 只前进不后退，且从不触发发送方重发——除了重连那一刻把
//      「已经发过但没被确认」的消息补一遍。
//   2. **服务端方向的 seq 是「每个 ClientId 一条流」，不是「每条连接一条流」。**
//      否则重连之后 seq 从 1 开始，客户端存的 `last_server_seq` 就永远对不上，
//      续传也就无从谈起。换节点（迁移）时 seq 不连续，所以 `hello_ok` 带
//      `node`：客户端发现 `node` 变了就把 `last_server_seq` 归零重新对齐。
//   3. **业务错误不是传输错误。** `error{status}` 是一次成功的协议交互
//      （连接还好着，`Status != kOk`）；`Result` 里的负 errno 才表示链路已经
//      不可用。把两者混在一个返回值里，业务就没法区分「重试」和「重连」。
//
// 边界（和非目标）写在 `docs/PLAN-SIGNALING.md`：传输层只管传输，业务缓存、
// 分片路由、调度算法都在上层；本头文件不引入任何业务概念（没有 PCDN、没有
// 文件系统、没有计费）。

// 拆分后的各部分见同目录 protocol/store/auth/service/server/client.h；本文件保留为伞头，包含全部内容以保持兼容。
#include <uvpp/signaling/protocol.h>
#include <uvpp/signaling/store.h>
#include <uvpp/signaling/auth.h>
#include <uvpp/signaling/service.h>
#include <uvpp/signaling/server.h>
#include <uvpp/signaling/client.h>
