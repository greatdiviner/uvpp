# Linux arm64 (aarch64) cross build:
#
#   cmake -S . -B build/linux-arm64 -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/linux-aarch64.cmake \
#         -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/linux-arm64 --target uvpp
#
# Requires an aarch64 Linux cross toolchain, for example on Ubuntu:
#   apt-get install g++-aarch64-linux-gnu gcc-aarch64-linux-gnu
#
# Override CMAKE_C_COMPILER / CMAKE_CXX_COMPILER on the command line when the
# cross compiler has a different prefix. Tests and examples are host binaries
# and are therefore disabled by default when cross compiling (see CMakeLists).

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

if(NOT DEFINED CMAKE_C_COMPILER)
  set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc CACHE FILEPATH "aarch64 C compiler")
endif()
if(NOT DEFINED CMAKE_CXX_COMPILER)
  set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++ CACHE FILEPATH "aarch64 C++ compiler")
endif()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
