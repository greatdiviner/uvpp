// uvpp - registry 伞头：注册发现（`registry::`）。
//
// SPDX-License-Identifier: MIT
//
// 用法（单进程/测试）：
//
//     auto reg = uvpp::registry::CreateInMemoryRegistry().value();
//     auto lm  = uvpp::registry::LeaseManager::Create(reg, node, {}).value();
//     co_await lm->RegisterOnce();
//     co_await lm->Run(token);          // 心跳循环
//     co_await lm->Deregister();        // 退出前
//
// 集群部署用 `CreateRedisRegistry(client)` 换后端，业务代码一行不改。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/registry/event.h>
#include <uvpp/registry/lease.h>
#include <uvpp/registry/node_info.h>
#include <uvpp/registry/node_provider.h>
#include <uvpp/registry/options.h>
#include <uvpp/registry/registry.h>
#include <uvpp/registry/store.h>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS
#include <uvpp/registry/redis_store.h>
#endif

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/registry/wire_proto.h>
#endif
