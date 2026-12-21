# A throw-away consumer of the *installed* uvpp package. Not part of the uvpp
# build: CI installs uvpp to a prefix and configures this directory with only
# CMAKE_PREFIX_PATH, which is the only way to notice that the exported targets,
# the package config or Findlibuv.cmake are broken.
#
#   cmake -S tests/package-consumer -B build/consumer \
#         -DCMAKE_PREFIX_PATH=<prefix> [-Dlibuv_ROOT=<prefix>]
#   cmake --build build/consumer && ./build/consumer/uvpp_package_consumer

cmake_minimum_required(VERSION 3.20)

project(uvpp_package_consumer LANGUAGES CXX)

find_package(uvpp 3.15 REQUIRED)

message(STATUS "consumer: uvpp package version = ${uvpp_VERSION}")

add_executable(uvpp_package_consumer main.cc)
target_link_libraries(uvpp_package_consumer PRIVATE uvpp::uvpp)
target_compile_features(uvpp_package_consumer PRIVATE cxx_std_23)

if(MSVC)
  target_compile_options(uvpp_package_consumer PRIVATE /W4 /utf-8)
else()
  target_compile_options(uvpp_package_consumer PRIVATE -Wall -Wextra)
endif()

# The header must agree with the package version that find_package resolved.
target_compile_definitions(uvpp_package_consumer PRIVATE
  UVPP_EXPECTED_PACKAGE_VERSION="${uvpp_VERSION}")
