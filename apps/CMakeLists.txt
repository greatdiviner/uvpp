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
