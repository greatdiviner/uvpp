# cmake/modules/web.cmake — uvpp web 模块源码清单（单一来源）。

set(UVPP_WEB_SOURCES
  src/web/filter.cc
  src/web/filter_deflate.cc
  src/web/filter_crypto.cc
)

set(UVPP_WEB_HTTP_SOURCES
  src/web/http.cc
  src/web/websocket.cc
  src/web/compress.cc
  src/web/http_server.cc
  src/web/http_content.cc
  src/web/http_service.cc
  src/web/http_client.cc
  src/web/http_pool.cc
  src/web/ws_client.cc
)
