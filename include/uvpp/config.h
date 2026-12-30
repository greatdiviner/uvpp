// uvpp - config 伞头：配置中心（`config::`）。
//
// SPDX-License-Identifier: MIT
//
// 用法（单进程/测试）：
//
//     auto cfg = uvpp::config::CreateInMemoryConfig().value();
//     uvpp::config::ConfigEntry entry;
//     entry.ns = "signaling"; entry.key = "router.max_sessions"; entry.doc = R"({"v":4096})";
//     co_await cfg->Publish("signaling", std::span(&entry, 1), {});
//     auto one = co_await cfg->Get("signaling", "router.max_sessions");
//
// 生产形态（PG 权威 + Redis 投影）：
//
//     auto cfg = uvpp::config::CreatePostgresConfig(pool).value();   // 需 UVPP_POSTGRES=ON
//     cfg = uvpp::config::AttachRedisCache(cfg, uvpp::config::MakeRedisCacheExecutor(client))
//               .value();                                          // 需 UVPP_REDIS=ON
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/config/config.h>
#include <uvpp/config/options.h>
#include <uvpp/config/redis_cache.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES
#include <uvpp/config/pg_store.h>
#endif

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/config/wire_proto.h>
#endif
