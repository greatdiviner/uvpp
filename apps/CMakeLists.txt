# uvppd: 信令 + 接入同进程的可执行文件（PLAN-SIGNALING §14 L9）。
add_executable(uvppd uvppd/main.cc)
target_link_libraries(uvppd PRIVATE uvpp)
target_compile_features(uvppd PRIVATE cxx_std_23)
set_target_properties(uvppd PROPERTIES OUTPUT_NAME uvppd)
install(TARGETS uvppd RUNTIME DESTINATION bin)
