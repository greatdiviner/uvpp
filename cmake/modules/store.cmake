# cmake/modules/store.cmake — uvpp store 模块（可选存储客户端插件）源码清单（单一来源）。
#
# 协议层（redis_resp.h / redis_error.h）与超时工具（redis_timeout.h）是 header-only，
# 不在此列；需要编译的 Connection / Pool / Subscriber / Client 落在这里。PostgreSQL
# 客户端（UVPP_POSTGRES）落地时追加 UVPP_STORE_POSTGRES_SOURCES，不另起一个模块文件。

set(UVPP_STORE_REDIS_SOURCES
  src/store/redis/redis_connection.cc
  src/store/redis/redis_pool.cc
  src/store/redis/redis_subscriber.cc
  src/store/redis/redis_client.cc
)

set(UVPP_STORE_POSTGRES_SOURCES
  src/store/postgres/pg_error.cc
  src/store/postgres/pg_param.cc
  src/store/postgres/pg_result.cc
  src/store/postgres/pg_connection.cc
  src/store/postgres/pg_pool.cc
  src/store/postgres/pg_client.cc
)
