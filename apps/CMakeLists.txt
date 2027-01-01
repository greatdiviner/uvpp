# uvppd: 信令 + 接入同进程的可执行文件（PLAN-SIGNALING §14 L9）。
#
# The daemon's listener is TLS/TCP only (it hands every accepted stream to
# `TlsStream::Create`), so it has no meaningful shape without UVPP_TLS: the
# whole target - source, link and install rule - is compiled out instead of
# being shipped as a binary that refuses to listen.
if(UVPP_TLS)
  add_executable(uvppd uvppd/main.cc)
  target_link_libraries(uvppd PRIVATE uvpp)
  target_compile_features(uvppd PRIVATE cxx_std_23)
  set_target_properties(uvppd PROPERTIES OUTPUT_NAME uvppd)
  install(TARGETS uvppd RUNTIME DESTINATION bin)
else()
  message(STATUS "uvpp: uvppd skipped: needs UVPP_TLS=ON (TLS/TCP and WSS only)")
endif()

# uvppload: uvppd 整链压测客户端（L9 第十四片）。和 uvppd 一样只在 UVPP_TLS 下存在：
# 它拨的就是 TLS/TCP 信令口，没有 TLS 时它没有可测的东西。
if(UVPP_TLS)
  add_executable(uvppload uvppload/main.cc)
  target_link_libraries(uvppload PRIVATE uvpp)
  target_compile_features(uvppload PRIVATE cxx_std_23)
  set_target_properties(uvppload PROPERTIES OUTPUT_NAME uvppload)
  install(TARGETS uvppload RUNTIME DESTINATION bin)
else()
  message(STATUS "uvpp: uvppload skipped: needs UVPP_TLS=ON")
endif()
