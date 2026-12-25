# Use this file with CMake directly, or through the "android-arm64" preset.
#
#   cmake -S . -B build/android-arm64 \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/android-aarch64.cmake \
#         -DANDROID_NDK=$ANDROID_NDK \
#         -DCMAKE_BUILD_TYPE=Release
#
# Anything can be overridden from the command line or the environment, e.g.
#   -DANDROID_PLATFORM=android-30  -DANDROID_STL=c++_static
#
# The NDK ships its own toolchain file; this wrapper only fills in the defaults,
# so upgrading the NDK never requires editing this file.

if(NOT DEFINED ANDROID_NDK AND DEFINED CMAKE_ANDROID_NDK)
  set(ANDROID_NDK "${CMAKE_ANDROID_NDK}")
endif()
if(NOT DEFINED ANDROID_NDK)
  if(DEFINED ENV{ANDROID_NDK})
    set(ANDROID_NDK "$ENV{ANDROID_NDK}")
  elseif(DEFINED ENV{ANDROID_NDK_HOME})
    set(ANDROID_NDK "$ENV{ANDROID_NDK_HOME}")
  elseif(DEFINED ENV{ANDROID_NDK_ROOT})
    set(ANDROID_NDK "$ENV{ANDROID_NDK_ROOT}")
  else()
    message(FATAL_ERROR
      "uvpp: ANDROID_NDK is not set. Pass -DANDROID_NDK=/path/to/ndk "
      "or export ANDROID_NDK / ANDROID_NDK_HOME.")
  endif()
endif()
# Promote to the cache: CMake re-reads the toolchain inside try_compile
# subprojects, where a non-cached -D/variable is no longer visible.
set(ANDROID_NDK "${ANDROID_NDK}" CACHE PATH "Android NDK root" FORCE)

set(ANDROID_ABI "arm64-v8a" CACHE STRING "Android ABI")
# Android 11 (API 30) is the platform baseline in docs/SUPPORTED_PLATFORMS.
set(ANDROID_PLATFORM "android-30" CACHE STRING "Minimum Android API level")
# c++_static by default: a library that ships as c++_shared forces every
# consumer to package libc++_shared.so and to match our NDK's ABI exactly, and
# two different NDK versions in one APK is a link error nobody enjoys debugging.
# An app that already uses c++_shared should pass -DANDROID_STL=c++_shared so
# that only one copy of the runtime ends up in the APK.
set(ANDROID_STL "c++_static" CACHE STRING "C++ standard library")

# try_compile() subprojects re-read this file without the parent command-line
# cache, so explicitly forward ANDROID_NDK alongside the NDK's own variables.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ANDROID_NDK)

include("${ANDROID_NDK}/build/cmake/android.toolchain.cmake")
