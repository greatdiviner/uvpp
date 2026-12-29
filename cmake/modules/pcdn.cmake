# cmake/modules/pcdn.cmake — uvpp pcdn 模块源码清单（单一来源）。

set(UVPP_PCDN_SOURCES
  src/pcdn/resource.cc
  src/pcdn/resource/resource_protocol.cc
  src/pcdn/resource/resource_codec.cc
  src/pcdn/resource/file_id.cc
  src/pcdn/resource/layout.cc
  src/pcdn/resource/redis_index.cc
  src/pcdn/resource/catalog.cc
  src/pcdn/resource/query.cc
  src/pcdn/resource/deploy.cc
  src/pcdn/resource/data_plane.cc
  src/pcdn/resource/downloader.cc
  src/pcdn/resource/security.cc
  src/pcdn/resource/observability.cc
  src/pcdn/resource/rollout.cc
  src/pcdn/resource/index_service.cc
  src/pcdn/resource/index_redis_cache.cc
  src/pcdn/resource/heat_aggregate.cc
  src/pcdn/resource/heat_redis_staging.cc
  src/pcdn/resource/planner.cc
  src/pcdn/deploy_dispatcher.cc
  src/pcdn/task_redis_queue.cc
)

# PCDN 目录的 PostgreSQL 适配层：只有 UVPP_POSTGRES=ON 时才加入 uvpp（见 CMakeLists.txt）。
set(UVPP_PCDN_POSTGRES_PORT_SOURCES
  src/pcdn/resource/pg_port.cc
  src/pcdn/resource/index_pg_store.cc
  src/pcdn/resource/heat_pg_rollup.cc
  src/pcdn/task_pg_store.cc
)

set(UVPP_PCDN_TRANSFER_SOURCES
  src/pcdn/transfer/range.cc
  src/pcdn/transfer/piece_source.cc
)
