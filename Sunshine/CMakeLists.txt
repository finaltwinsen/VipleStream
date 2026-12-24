cmake_minimum_required(VERSION 3.20)
# `CMAKE_CUDA_ARCHITECTURES` requires 3.18
# `set_source_files_properties` requires 3.18
# `cmake_path(CONVERT ... TO_NATIVE_PATH_LIST ...)` requires 3.20
# todo - set this conditionally

project(VipleStream-Server VERSION 2.1.208
        DESCRIPTION "Self-hosted game stream host for VipleStream"
        HOMEPAGE_URL "https://github.com/finaltwinsen/VipleStream")

set(PROJECT_LICENSE "GPL-3.0-only")

set(PROJECT_FQDN "app.viplestream.server")

set(PROJECT_BRIEF_DESCRIPTION "GameStream host for VipleStream")  # must be <= 35 characters

set(PROJECT_LONG_DESCRIPTION "VipleStream-Server offers low latency, cloud gaming server capabilities with support \
for AMD, Intel, and Nvidia GPUs for hardware encoding. Software encoding is also available. You can connect to \
VipleStream-Server from any VipleStream client (or the upstream Moonlight client) on a variety of devices. A web UI \
is provided to allow configuration, and client pairing, from your favorite web browser. Pair from the local server \
or any mobile device.")

include(CheckIPOSupported)
check_ipo_supported(RESULT result)
if(result AND NOT MINGW AND NOT VIPLE_NO_LTO)  # VIPLE_NO_LTO：測試建置可關掉 LTO（連結約省 6 分鐘），正式版不要設
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
    message(STATUS "LTO / IPO (Interprocedural Optimization) enabled for maximum performance")
else()
    message(STATUS "LTO disabled (MinGW + Boost compatibility)")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    message(STATUS "Setting build type to 'Release' as none was specified.")
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose the type of build." FORCE)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    set(FREEBSD ON)
endif()

# set the module path, used for includes
set(CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

# export compile_commands.json
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# set version info for this build
include(${CMAKE_MODULE_PATH}/prep/build_version.cmake)

# cmake build flags
include(${CMAKE_MODULE_PATH}/prep/options.cmake)

# initial prep
include(${CMAKE_MODULE_PATH}/prep/init.cmake)

# configure special package files, such as sunshine.desktop, Flatpak manifest, Portfile , etc.
include(${CMAKE_MODULE_PATH}/prep/special_package_configuration.cmake)

# Exit early if END_BUILD is ON, i.e. when only generating package manifests
if(${END_BUILD})
    return()
endif()

# project constants
include(${CMAKE_MODULE_PATH}/prep/constants.cmake)

# load macros
include(${CMAKE_MODULE_PATH}/macros/common.cmake)

# __FILE__（錯誤訊息、assert）不要帶建置機的絕對路徑，第三方原始碼也算；除錯資訊不受影響
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
    foreach(_viple_lang C CXX)
        foreach(_viple_dir "${CMAKE_BINARY_DIR}" "${CMAKE_SOURCE_DIR}")
            add_compile_options("$<$<COMPILE_LANGUAGE:${_viple_lang}>:-fmacro-prefix-map=${_viple_dir}/=>")
        endforeach()
    endforeach()
endif()

# load dependencies
include(${CMAKE_MODULE_PATH}/dependencies/common.cmake)

# setup compile definitions
include(${CMAKE_MODULE_PATH}/compile_definitions/common.cmake)

# target definitions
include(${CMAKE_MODULE_PATH}/targets/common.cmake)

# packaging
include(${CMAKE_MODULE_PATH}/packaging/common.cmake)
