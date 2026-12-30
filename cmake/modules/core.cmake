# cmake/modules/core.cmake — uvpp core 模块源码清单（单一来源）。

set(UVPP_CORE_SOURCES
  src/core/async.cc
  src/core/cancel.cc
  src/core/clock.cc
  src/core/coro_io.cc
  src/core/endpoint.cc
  src/core/error.cc
  src/core/handle.cc
  src/core/loop.cc
  src/core/loop_thread.cc
  src/core/loop_pool.cc
  src/core/phases.cc
  src/core/poll.cc
  src/core/signal.cc
  src/core/buffer.cc
  src/core/stream.cc
  src/core/codec.cc
  src/core/mock_stream.cc
  src/core/hash.cc
  src/core/stall.cc
  src/core/config.cc
  src/core/util.cc
  src/core/util/codec.cc
  src/core/tlv.cc
  src/core/task.cc
  src/core/timer.cc
  src/core/version.cc
  src/core/work.cc
  src/core/store.cc
)

# Optional metadata store plugins (controlled by UVPP_PLUGIN_STORE_*).
set(UVPP_CORE_STORE_MEMORY_SOURCES
  src/core/store_memory.cc
)
set(UVPP_CORE_STORE_SQLITE_SOURCES
  src/core/store_sqlite.cc
  src/core/sql_backend.cc
)
