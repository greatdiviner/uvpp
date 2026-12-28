# cmake/modules/registry.cmake — uvpp registry 模块（控制面注册发现）源码清单。
#
# 与 signaling/pcdn 同样的组织：语义层（registry.cc / node_provider.cc /
# lease_manager.cc）无条件编译；Redis 介质（redis_store.cc）只在 UVPP_REDIS=ON
# 时追加——OFF 构建里没有 `uvpp::registry::RedisStore` 的任何符号。

set(UVPP_REGISTRY_SOURCES
  src/registry/registry.cc
  src/registry/node_provider.cc
  src/registry/lease_manager.cc
)

set(UVPP_REGISTRY_REDIS_SOURCES
  src/registry/redis_store.cc
)

if(NOT UVPP_REGISTRY)
  message(STATUS "uvpp: UVPP_REGISTRY=OFF, control-plane registry disabled")
  set(UVPP_REGISTRY_SOURCES "")
  set(UVPP_REGISTRY_REDIS_SOURCES "")
elseif(UVPP_REDIS)
  list(APPEND UVPP_REGISTRY_SOURCES ${UVPP_REGISTRY_REDIS_SOURCES})
endif()
