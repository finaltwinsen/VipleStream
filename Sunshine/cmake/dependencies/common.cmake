# load common dependencies
# this file will also load platform specific dependencies

# Resolve OpenSSL before subprojects run their own find_package(OpenSSL) calls.
# This ensures a user-provided OPENSSL_ROOT_DIR is honored consistently.
# 可攜版只要 .a。CMake ≥ 3.20 的 FindOpenSSL 看到這個旗標就不會退回 .so；沒有靜態庫時 configure 直接失敗。
if(SUNSHINE_BUILD_PORTABLE AND UNIX AND NOT APPLE AND NOT FREEBSD)
    set(OPENSSL_USE_STATIC_LIBS TRUE)
endif()
find_package(OpenSSL REQUIRED)

# boost, this should be before Simple-Web-Server as it also depends on boost
include(dependencies/Boost_Sunshine)

# submodules
# moonlight common library
set(ENET_NO_INSTALL ON CACHE BOOL "Don't install any libraries built for enet")
add_subdirectory("${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/enet")

# web server
add_subdirectory("${CMAKE_SOURCE_DIR}/third-party/Simple-Web-Server")

# libdisplaydevice
add_subdirectory("${CMAKE_SOURCE_DIR}/third-party/libdisplaydevice")

# common dependencies
include("${CMAKE_MODULE_PATH}/dependencies/nlohmann_json.cmake")
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(CURL REQUIRED libcurl)

# miniupnp
pkg_check_modules(MINIUPNP miniupnpc REQUIRED)
include_directories(SYSTEM ${MINIUPNP_INCLUDE_DIRS})

# ffmpeg pre-compiled binaries
include("${CMAKE_MODULE_PATH}/dependencies/ffmpeg.cmake")

# Opus
# Homebrew provides opus as a dynamic library only, so disable static linking for Homebrew builds
if(SUNSHINE_BUILD_HOMEBREW)
    set(OPUS_USE_STATIC OFF CACHE BOOL "Static linking for libopus")
else()
    set(OPUS_USE_STATIC ON CACHE BOOL "Static linking for libopus")
endif()
include("${CMAKE_MODULE_PATH}/dependencies/FindOpus.cmake")

# § LINUX-PORTABLE：curl／miniupnpc 的 pkg-config 預設是 .so。改成 .a；找不到就 configure 失敗。
# unix.cmake 會把 CURL_LIBRARIES 放進連結列，所以必須在那之前改完。
if(SUNSHINE_BUILD_PORTABLE AND UNIX AND NOT APPLE AND NOT FREEBSD)
    include("${CMAKE_MODULE_PATH}/macros/portable_static.cmake")
    viple_prefer_static_from_pkgconfig(CURL VIPLE_CURL_LINK)
    if(VIPLE_CURL_LINK)
        set(CURL_LIBRARIES ${VIPLE_CURL_LINK})
        # 靜態 curl 裝在自己的前綴，標頭不在系統路徑；/usr/include 不可用 -isystem 帶進去（會打亂 C++ 標頭的 include_next）
        set(VIPLE_CURL_INCLUDE ${CURL_INCLUDE_DIRS})
        list(REMOVE_ITEM VIPLE_CURL_INCLUDE "/usr/include")
        if(VIPLE_CURL_INCLUDE)
            include_directories(SYSTEM ${VIPLE_CURL_INCLUDE})
        endif()
    endif()
    viple_prefer_static_from_pkgconfig(MINIUPNP VIPLE_MINIUPNP_LINK)
    if(VIPLE_MINIUPNP_LINK)
        set(MINIUPNP_LIBRARIES ${VIPLE_MINIUPNP_LINK})
    endif()
    foreach(_viple_ssl IN ITEMS ${OPENSSL_SSL_LIBRARY} ${OPENSSL_CRYPTO_LIBRARY})
        if(_viple_ssl MATCHES "\\.a$")
            list(APPEND VIPLE_PORTABLE_STATIC_LIBS "${_viple_ssl}")
        else()
            message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: OpenSSL library is not static: ${_viple_ssl}")
        endif()
    endforeach()
    message(STATUS "SUNSHINE_BUILD_PORTABLE: OpenSSL ssl=${OPENSSL_SSL_LIBRARY} crypto=${OPENSSL_CRYPTO_LIBRARY}")
    if(Opus_LIBRARY MATCHES "\\.a$")
        list(APPEND VIPLE_PORTABLE_STATIC_LIBS "${Opus_LIBRARY}")
    else()
        message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: Opus is not a static library: ${Opus_LIBRARY}")
    endif()
    if(NOT BOOST_USE_STATIC)
        message(WARNING "SUNSHINE_BUILD_PORTABLE: BOOST_USE_STATIC is OFF; boost will stay shared")
    endif()
endif()

# platform specific dependencies
if(WIN32)
    include("${CMAKE_MODULE_PATH}/dependencies/windows.cmake")
elseif(UNIX)
    include("${CMAKE_MODULE_PATH}/dependencies/unix.cmake")

    if(APPLE)
        include("${CMAKE_MODULE_PATH}/dependencies/macos.cmake")
    else()
        include("${CMAKE_MODULE_PATH}/dependencies/linux.cmake")
    endif()
endif()
