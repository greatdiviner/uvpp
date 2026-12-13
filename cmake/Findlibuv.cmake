# Minimal finder for a system / SDK supplied libuv.
#
# Result variables:
#   libuv_FOUND
#   LIBUV_INCLUDE_DIR
#   LIBUV_LIBRARY
# Imported targets:
#   libuv::libuv   (canonical)
#   libuv::uv_a    (alias, compatibility with exported uvpp-targets.cmake)
#   libuv::uv
#
# Why the compatibility aliases: when uvpp is exported, CMake rewrites the
# interface link of `libuv::libuv` (an ALIAS inside libuv's own build) into the
# name it will look for on the consumer side, i.e. `libuv::uv_a`. A consumer that
# only provides `libuv::libuv` would then fail with "imported targets are
# referenced, but are missing: libuv::uv_a". Creating the aliases here keeps the
# installed package usable no matter which flavour was exported.
#
# Hints (any of them):
#   -DLIBUV_INCLUDE_DIR=... -DLIBUV_LIBRARY=...
#   -DLIBUV_ROOT=...   (expects <root>/include/uv.h and <root>/lib/libuv.*)

if(DEFINED LIBUV_ROOT)
  list(APPEND _libuv_hints "${LIBUV_ROOT}")
endif()

find_path(LIBUV_INCLUDE_DIR
  NAMES uv.h
  HINTS ${_libuv_hints}
  PATH_SUFFIXES include uv)

find_library(LIBUV_LIBRARY
  NAMES uv libuv
  HINTS ${_libuv_hints}
  PATH_SUFFIXES lib lib64)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(libuv
  REQUIRED_VARS LIBUV_LIBRARY LIBUV_INCLUDE_DIR)

if(libuv_FOUND)
  if(NOT TARGET libuv::libuv)
    # A static libuv pulls in platform libraries that a plain .lib/.a does not
    # carry with it; list them so consumers do not have to know.
    if(WIN32)
      # Mirrors libuv's own uv_libraries list.
      set(_libuv_system_libs psapi user32 advapi32 iphlpapi userenv ws2_32
                             dbghelp ole32 shell32 synchronization)
    elseif(APPLE)
      find_library(_libuv_corefoundation CoreFoundation)
      set(_libuv_system_libs "${_libuv_corefoundation}" pthread)
    else()
      set(_libuv_system_libs pthread dl rt)
    endif()

    add_library(libuv::libuv UNKNOWN IMPORTED GLOBAL)
    set_target_properties(libuv::libuv PROPERTIES
      IMPORTED_LOCATION "${LIBUV_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${LIBUV_INCLUDE_DIR}"
      INTERFACE_LINK_LIBRARIES "${_libuv_system_libs}")
    unset(_libuv_system_libs)
    unset(_libuv_corefoundation CACHE)
  endif()

  foreach(_libuv_alias libuv::uv_a libuv::uv)
    if(NOT TARGET ${_libuv_alias})
      add_library(${_libuv_alias} ALIAS libuv::libuv)
    endif()
  endforeach()
  unset(_libuv_alias)
endif()

unset(_libuv_hints)
mark_as_advanced(LIBUV_INCLUDE_DIR LIBUV_LIBRARY)
