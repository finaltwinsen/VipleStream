# § LINUX-PORTABLE：把 pkg-config 列出的函式庫改成連結 .a。
# glibc 那一層（pthread、dl、rt、m、c、resolv）維持動態。其餘找不到 .a 就讓 configure 失敗，
# 避免靜默退回 .so（有 file capability 時 RUNPATH 的 $ORIGIN 不會生效）。
# 呼叫端要已經跑過 pkg_check_modules(<prefix> ...)。

function(viple_prefer_static_from_pkgconfig prefix out_var)
    # 不加引號，分號才會維持成清單。
    set(_names ${${prefix}_STATIC_LIBRARIES})
    if(NOT _names)
        set(_names ${${prefix}_LIBRARIES})
    endif()

    set(_hint_dirs ${${prefix}_STATIC_LIBRARY_DIRS} ${${prefix}_LIBRARY_DIRS} ${${prefix}_LIBDIR})
    set(_result "")
    set(_static_paths "")
    set(_missing "")
    set(_saved_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})

    foreach(_raw IN LISTS _names)
        set(_name "${_raw}")
        if(_name STREQUAL "pthread" OR _name STREQUAL "-pthread" OR _name STREQUAL "-lpthread")
            list(APPEND _result "-pthread")
            continue()
        endif()
        if(_name MATCHES "^-l")
            string(REGEX REPLACE "^-l" "" _name "${_name}")
        elseif(_name MATCHES "^-")
            # 可攜產物不能把建置機的 rpath 或 $ORIGIN 烤進去。
            if(_name MATCHES "rpath|\\$ORIGIN|\\$\\{ORIGIN\\}|/usr/local/lib")
                message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: refusing linker flag from ${prefix}: ${_name}")
            endif()
            list(APPEND _result "${_name}")
            continue()
        endif()
        # 這些屬於 glibc，有 file capability 時也不該靜態連結。
        # gcc_s 不放進連結列：-static-libgcc 已經處理，再寫 -lgcc_s 會把動態 libgcc 拉回來。
        if(_name STREQUAL "gcc_s")
            continue()
        endif()
        if(_name MATCHES "^(dl|rt|m|c|resolv)$")
            list(APPEND _result "${_name}")
            continue()
        endif()
        if(_name MATCHES "^/")
            if(_name MATCHES "\\.a$")
                list(APPEND _result "${_name}")
                list(APPEND _static_paths "${_name}")
            else()
                list(APPEND _missing "${_name}")
            endif()
            continue()
        endif()

        string(MAKE_C_IDENTIFIER "VIPLE_${prefix}_${_name}" _id)
        set(_static_cache "${_id}_A")
        set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        find_library(${_static_cache} NAMES "${_name}" HINTS ${_hint_dirs})
        set(CMAKE_FIND_LIBRARY_SUFFIXES ${_saved_suffixes})

        if(${_static_cache})
            list(APPEND _result "${${_static_cache}}")
            list(APPEND _static_paths "${${_static_cache}}")
        else()
            list(APPEND _missing "${_name}")
        endif()
    endforeach()

    # pkg-config 的其它旗標（-L、-pthread）可以留。rpath 與建置機的 /usr/local/lib 不行。
    if(${prefix}_STATIC_LDFLAGS_OTHER)
        foreach(_flag IN LISTS ${prefix}_STATIC_LDFLAGS_OTHER)
            if(_flag MATCHES "rpath|\\$ORIGIN|\\$\\{ORIGIN\\}|/usr/local/lib")
                message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: refusing linker flag from ${prefix}: ${_flag}")
            endif()
            list(APPEND _result "${_flag}")
        endforeach()
    endif()

    if(_missing)
        message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: ${prefix} has no static library for: ${_missing}")
    endif()
    message(STATUS "SUNSHINE_BUILD_PORTABLE: ${prefix} link: ${_result}")

    set(${out_var} "${_result}" PARENT_SCOPE)
    set(_acc ${VIPLE_PORTABLE_STATIC_LIBS})
    list(APPEND _acc ${_static_paths})
    set(VIPLE_PORTABLE_STATIC_LIBS "${_acc}" PARENT_SCOPE)
endfunction()
