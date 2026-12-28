# cmake/modules/config.cmake — uvpp config 模块（控制面配置中心）源码清单。
#
# 语义层 + 内存存储（config.cc）与 Redis 投影（redis_cache.cc）无条件编译——投影在
# 没有 Redis 客户端时只是少一条真实现，`RedisCacheExecutor` 端口与装饰器仍然可用，
# 单测也就仍然能在 OFF 树里跑。PG 权威（pg_store.cc）只在 UVPP_POSTGRES=ON 时加入。

set(UVPP_CONFIG_SOURCES
  src/config/config.cc
  src/config/redis_cache.cc
)

set(UVPP_CONFIG_PG_SOURCES
  src/config/pg_store.cc
)

if(NOT UVPP_CONFIG)
  message(STATUS "uvpp: UVPP_CONFIG=OFF, control-plane config center disabled")
  set(UVPP_CONFIG_SOURCES "")
  set(UVPP_CONFIG_PG_SOURCES "")
elseif(UVPP_POSTGRES)
  list(APPEND UVPP_CONFIG_SOURCES ${UVPP_CONFIG_PG_SOURCES})
endif()
