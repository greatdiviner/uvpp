# cmake/modules/platform.cmake — uvpp platform 模块源码清单（单一来源）。

set(UVPP_PLATFORM_SOURCES
  src/platform/socket_options.cc
  src/platform/interface.cc
  src/platform/os.cc
  src/platform/process.cc
  src/platform/random.cc
  src/platform/dns.cc
)

set(UVPP_PLATFORM_DNS_SOURCES
  src/platform/resolve.cc
  src/platform/resolve_threadpool.cc
)

set(UVPP_PLATFORM_DNS_WINDOWS_SOURCES
  src/platform/resolve_windows.cc
)

set(UVPP_PLATFORM_DNS_APPLE_SOURCES
  src/platform/resolve_apple.cc
)

set(UVPP_PLATFORM_FS_SOURCES
  src/platform/fs.cc
)

set(UVPP_PLATFORM_URL_SOURCES
  src/platform/url.cc
)
