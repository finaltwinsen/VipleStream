# - Try to find Libcap
# Once done this will define
#
#  LIBCAP_FOUND - system has Libcap
#  LIBCAP_INCLUDE_DIRS - the Libcap include directory
#  LIBCAP_LIBRARIES - the libraries needed to use Libcap
#  LIBCAP_DEFINITIONS - Compiler switches required for using Libcap

# Use pkg-config to get the directories and then use these values
# in the find_path() and find_library() calls
find_package(PkgConfig)
pkg_check_modules(PC_LIBCAP libcap)

set(LIBCAP_DEFINITIONS ${PC_LIBCAP_CFLAGS})

find_path(LIBCAP_INCLUDE_DIRS sys/capability.h PATHS ${PC_LIBCAP_INCLUDEDIR} ${PC_LIBCAP_INCLUDE_DIRS})
if(SUNSHINE_BUILD_PORTABLE)
    set(_viple_libcap_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
    find_library(VIPLE_LIBCAP_A NAMES cap PATHS ${PC_LIBCAP_LIBDIR} ${PC_LIBCAP_LIBRARY_DIRS})
    set(CMAKE_FIND_LIBRARY_SUFFIXES ${_viple_libcap_suffixes})
    if(VIPLE_LIBCAP_A)
        # 一般變數蓋過 cache，不把 .a 寫進 LIBCAP_LIBRARIES 的 cache。
        set(LIBCAP_LIBRARIES "${VIPLE_LIBCAP_A}")
        message(STATUS "SUNSHINE_BUILD_PORTABLE: libcap ${VIPLE_LIBCAP_A}")
    else()
        message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: libcap.a not found")
    endif()
else()
    find_library(LIBCAP_LIBRARIES NAMES libcap.so PATHS ${PC_LIBCAP_LIBDIR} ${PC_LIBCAP_LIBRARY_DIRS})
endif()
mark_as_advanced(LIBCAP_INCLUDE_DIRS LIBCAP_LIBRARIES)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(LIBCAP REQUIRED_VARS LIBCAP_LIBRARIES LIBCAP_INCLUDE_DIRS)
