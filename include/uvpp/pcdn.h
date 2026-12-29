// uvpp pcdn module umbrella header.
// Include this to get the whole module, or include a specific header under
// <uvpp/pcdn/...> for a smaller dependency footprint.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/pcdn/block.h>
#include <uvpp/pcdn/cache_source.h>
#include <uvpp/pcdn/deploy_dispatcher.h>
#include <uvpp/pcdn/deploy_task.h>
#include <uvpp/pcdn/pcdn_server.h>
#include <uvpp/pcdn/heat.h>
#include <uvpp/pcdn/pcdn_scheduler.h>
#include <uvpp/pcdn/piece.h>
#include <uvpp/pcdn/resource.h>
#include <uvpp/pcdn/resource/catalog.h>
#include <uvpp/pcdn/resource/data_plane.h>
#include <uvpp/pcdn/resource/deploy.h>
#include <uvpp/pcdn/resource/downloader.h>
#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/heat_aggregate.h>
#include <uvpp/pcdn/resource/planner.h>
#include <uvpp/pcdn/resource/index_service.h>
#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES
#include <uvpp/pcdn/resource/heat_pg_rollup.h>
#include <uvpp/pcdn/resource/index_pg_store.h>
#include <uvpp/pcdn/task_pg_store.h>
#endif
#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS
#include <uvpp/pcdn/resource/heat_redis_staging.h>
#include <uvpp/pcdn/resource/index_redis_cache.h>
#include <uvpp/pcdn/task_redis_queue.h>
#endif
#include <uvpp/pcdn/resource/layout.h>
#include <uvpp/pcdn/resource/query.h>
#include <uvpp/pcdn/resource/redis_index.h>
#include <uvpp/pcdn/resource/resource_codec.h>
#include <uvpp/pcdn/resource/resource_protocol.h>
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/pcdn/resource/deploy_wire_proto.h>
#include <uvpp/pcdn/resource/heat_wire_proto.h>
#include <uvpp/pcdn/resource/wire_proto.h>
#endif
#include <uvpp/pcdn/transfer.h>
#include <uvpp/pcdn/transfer/piece_source.h>
#include <uvpp/pcdn/transfer/range.h>
