# iOS device build (arm64) with Xcode or Ninja:
#
#   cmake -S . -B build/ios-arm64 -G Xcode \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/ios-aarch64.cmake
#   cmake --build build/ios-arm64 --config Release --target uvpp
#
# Only the static/shared library is built; tests and examples are host binaries
# and are therefore disabled by default when cross compiling (see CMakeLists).
#
# Set IPHONEOS_DEPLOYMENT_TARGET to match the app that consumes uvpp.

set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_SYSTEM_PROCESSOR arm64)

set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "iOS architecture")
set(CMAKE_OSX_SYSROOT "iphoneos" CACHE STRING "iOS SDK")
if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "iOS deployment target")
endif()

# uvpp is a library: nothing to sign, and code signing requires a provisioning
# profile that a plain `cmake --build` run does not have.
set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO" CACHE STRING "")
set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED "NO" CACHE STRING "")

# Do not pick up host frameworks/libraries while cross compiling.
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
