# windows specific compile definitions

add_compile_definitions(SUNSHINE_PLATFORM="windows")

# Require Windows 10 APIs (WaitOnAddress, etc.)
# NOMINMAX: prevent windows.h min/max macros from conflicting with std::numeric_limits
# D3D11_NO_HELPERS: suppress C++ operator== definitions in d3d11.h that cause
#   extern "C" linkage conflicts when d3d11.h is pulled in by FFmpeg headers
if(MSVC)
    add_compile_definitions(_WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX D3D11_NO_HELPERS)
endif()

enable_language(RC)
if(NOT MSVC)
    set(CMAKE_RC_COMPILER windres)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
    # gcc complains about misleading indentation in some mingw includes
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-misleading-indentation)
endif()

# Disable warnings for Windows ARM64
if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64")
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-dll-attribute-on-redeclaration)  # Boost
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-unknown-warning-option)  # ViGEmClient
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-unused-variable)  # Boost
endif()

# see gcc bug 98723
add_definitions(-DUSE_BOOST_REGEX)

# curl
add_definitions(-DCURL_STATICLIB)
include_directories(SYSTEM ${CURL_STATIC_INCLUDE_DIRS})
link_directories(${CURL_STATIC_LIBRARY_DIRS})

# miniupnpc
add_definitions(-DMINIUPNP_STATICLIB)

# VERSIONINFO for helper exes. Version macros match windows.rc (windres -D).
# configure_file only fills FileDescription and OriginalFilename.
# Separate OBJECT library with empty INCLUDE_DIRECTORIES, same reason as
# sunshine_rc_object: windres dies with "line too long" if it inherits the
# project include path.
# CMAKE_PROJECT_* (not PROJECT_*): tools/CMakeLists.txt calls
# project(sunshine_tools), which clears PROJECT_VERSION* in that directory.
# RC_VERSION_BUILD / RC_VERSION_REVISION are left alone by project().
function(viple_add_versioninfo target original_filename file_description)
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "viple_add_versioninfo: unknown target '${target}'")
    endif()
    if(TARGET "${target}_versioninfo")
        message(FATAL_ERROR "viple_add_versioninfo(${target}) called twice")
    endif()
    if("${original_filename}" STREQUAL "" OR "${file_description}" STREQUAL "")
        message(FATAL_ERROR "viple_add_versioninfo(${target}): filename and description are required")
    endif()
    if(NOT CMAKE_PROJECT_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$"
            OR NOT RC_VERSION_BUILD MATCHES "^[0-9]+$"
            OR NOT RC_VERSION_REVISION MATCHES "^[0-9]+$")
        message(FATAL_ERROR
                "viple_add_versioninfo(${target}): version macros are empty or not numeric "
                "(CMAKE_PROJECT_VERSION='${CMAKE_PROJECT_VERSION}' "
                "RC_VERSION_BUILD='${RC_VERSION_BUILD}' "
                "RC_VERSION_REVISION='${RC_VERSION_REVISION}')")
    endif()

    set(RC_FILE_DESCRIPTION "${file_description}")
    set(RC_ORIGINAL_FILENAME "${original_filename}")
    set(_rc_out "${CMAKE_BINARY_DIR}/generated/versioninfo/${target}.rc")
    configure_file(
            "${CMAKE_SOURCE_DIR}/src/platform/windows/versioninfo.rc.in"
            "${_rc_out}"
            @ONLY)

    set(_rc_tgt "${target}_versioninfo")
    add_library("${_rc_tgt}" OBJECT "${_rc_out}")
    set_source_files_properties("${_rc_out}" PROPERTIES LANGUAGE RC)
    set(_ver_defs
            "PROJECT_NAME=${CMAKE_PROJECT_NAME}"
            "PROJECT_VENDOR=${SUNSHINE_PUBLISHER_NAME}"
            "PROJECT_VERSION=${CMAKE_PROJECT_VERSION}"
            "PROJECT_VERSION_MAJOR=${CMAKE_PROJECT_VERSION_MAJOR}"
            "PROJECT_VERSION_MINOR=${CMAKE_PROJECT_VERSION_MINOR}"
            "PROJECT_VERSION_PATCH=${CMAKE_PROJECT_VERSION_PATCH}"
            "RC_VERSION_BUILD=${RC_VERSION_BUILD}"
            "RC_VERSION_REVISION=${RC_VERSION_REVISION}")
    set_target_properties("${_rc_tgt}" PROPERTIES
            COMPILE_DEFINITIONS "${_ver_defs}"
            INCLUDE_DIRECTORIES "")
    # Same link form as sunshine_rc_object ($<TARGET_OBJECTS:...>), which
    # also orders the build. Callers must already be using the PRIVATE
    # signature (plain and keyword forms cannot be mixed).
    target_link_libraries("${target}" PRIVATE "$<TARGET_OBJECTS:${_rc_tgt}>")
endfunction()

# extra tools/binaries for audio/display devices
add_subdirectory(tools)  # todo - this is temporary, only tools for Windows are needed, for now

# nvidia
include_directories(SYSTEM "${CMAKE_SOURCE_DIR}/third-party/nvapi")
file(GLOB NVPREFS_FILES CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/third-party/nvapi/*.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/nvprefs/*.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/nvprefs/*.h")

# vigem
include_directories(SYSTEM "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include")

# sunshine icon
if(NOT DEFINED SUNSHINE_ICON_PATH)
    set(SUNSHINE_ICON_PATH "${CMAKE_SOURCE_DIR}/sunshine.ico")
endif()

# Create a separate object library for the RC file with minimal includes
add_library(sunshine_rc_object OBJECT "${CMAKE_SOURCE_DIR}/src/platform/windows/windows.rc")

# Set minimal properties for RC compilation - only what's needed for the resource file
# Otherwise compilation can fail due to "line too long" errors
set_target_properties(sunshine_rc_object PROPERTIES
    COMPILE_DEFINITIONS "PROJECT_ICON_PATH=${SUNSHINE_ICON_PATH};PROJECT_NAME=${PROJECT_NAME};PROJECT_VENDOR=${SUNSHINE_PUBLISHER_NAME};PROJECT_VERSION=${PROJECT_VERSION};PROJECT_VERSION_MAJOR=${PROJECT_VERSION_MAJOR};PROJECT_VERSION_MINOR=${PROJECT_VERSION_MINOR};PROJECT_VERSION_PATCH=${PROJECT_VERSION_PATCH};RC_VERSION_BUILD=${RC_VERSION_BUILD};RC_VERSION_REVISION=${RC_VERSION_REVISION}"  # cmake-lint: disable=C0301
    INCLUDE_DIRECTORIES ""
)

# ViGEmBus version
set(VIGEMBUS_PACKAGED_V "1.21.442")
set(VIGEMBUS_PACKAGED_V_2 "${VIGEMBUS_PACKAGED_V}.0")
list(APPEND SUNSHINE_DEFINITIONS VIGEMBUS_PACKAGED_VERSION="${VIGEMBUS_PACKAGED_V_2}")

if(MINGW)
    # Asio 看「引入它之前有沒有先引入過 pthread.h」決定用哪一種執行緒與鎖；各檔不一致時 io_context 的大小會不同，
    # 記憶體就被寫壞（瀏覽器閘道 2.1.194 發生過）。目前每個檔剛好都是 POSIX，這裡固定下來
    list(APPEND SUNSHINE_DEFINITIONS BOOST_ASIO_HAS_PTHREADS=1)
endif()

set(PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/platform/windows/publish.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/misc.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/misc.cpp"
        # §CONSOLE-LOGIN：中斷的工作階段接回主控台。Wtsapi32 下面已經有連結。
        "${CMAKE_SOURCE_DIR}/src/platform/windows/console_session.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/console_session.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/config_acl.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/config_acl.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/input.cpp"
        # §STREAM-MENU：2D 串流期間把 Windows 的電源選單換成串流控制選單
        "${CMAKE_SOURCE_DIR}/src/platform/windows/stream_menu.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/stream_menu.cpp"
        # §KBD-IME-STATE：前景視窗輸入法的中／英切換（不靠快速鍵）
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ime_state.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/ime_state.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_base.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_vram.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_vram.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/cs_set.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/cs_set.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/flat_fruc_mv.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/flat_fruc_mv.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_fruc_mv.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_fruc_mv.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/gpu_priority.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/gpu_priority.cpp"
        # §QSV-OLD-DRIVER：FFmpeg 開不成 Quick Sync 時自己開
        "${CMAKE_SOURCE_DIR}/src/platform/windows/qsv_session.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/qsv_session.cpp"
        # §VR-GPU-STATE：停頓降級時查開機多久與開機以來 nvlddmkm／Display 4101 的系統事件
        "${CMAKE_SOURCE_DIR}/src/platform/windows/gpu_state.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/gpu_state.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_ram.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_wgc.cpp"
        # §VR M1b V3（S1-08）：display_vr_t（VR bridge frame ring 擷取）
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_vr.cpp"
        # §PALVR-DIRECT：captureSource=2 的擷取，以及 pipe／共享記憶體（只編進 Windows）
        "${CMAKE_SOURCE_DIR}/src/platform/windows/display_palvr.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/palvr_bridge_win.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/palvr_bridge_win.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_clip_source.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/audio.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/utf_utils.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/utf_utils.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/fs_picker.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/browser_firewall.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/browser_firewall.cpp"
        "${CMAKE_SOURCE_DIR}/src/fs_picker.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/final_path.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/steam_scanner.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/steam_scanner.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vdf_parser.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/sc_hid_driver/VipleSCHid.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/sc_hid_driver/VipleSCHid.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_platform_win.cpp"
        # 異色瞳（Windows 一卡一眼）場次守護：HKLM OpenXR／Vulkan layer、使用者 openvrpaths、遊戲資料夾 DXVK（尚未接上 orchestrator）
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_user.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_guard.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_guard.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_guard_ops.cpp"
        # §VR-WIN-RUNTIME（異色瞳 Windows M1，設定鍵 vr_windows_runtime_path，預設關）：我們的 OpenXR runtime 經 named pipe 交
        # OPAQUE_WIN32 擷取環 → CUDA 匯入、PTX 轉 NV12、NVENC。display／編碼器／姿態與 Linux 共用 src/platform/linux 的那幾份
        # （平台差異用 #if _WIN32），控制與擷取 pipe 的 server 端、行程與隨附檔在下面的 Windows 檔
        "${CMAKE_SOURCE_DIR}/src/vr/vr_win_game_probe.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_win_runtime_policy.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_runtime.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_runtime.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_ipc.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_capture.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_os_handle.h"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/display_linux_vr.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/nvenc_cuda.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_linux_capture.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/linux_vr_pose.cpp"
        # §VR-WIN-DUAL（異色瞳 Windows M2）：一卡一眼。條件與編碼格式的純邏輯在 vr_dualgpu_win.h；NVML 看雙卡／聽 Xid 是
        # src/platform/linux/vr_gpu_probe.h 的 Windows 實作（System32 的 nvml.dll）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_dualgpu_win.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_win_gpu_probe.cpp"
        "${CMAKE_SOURCE_DIR}/src/fruc_display_learn.cpp"  # §FRUC-HOSTHZ
        "${CMAKE_SOURCE_DIR}/src/platform/windows/gpu_load.cpp"  # §FRUC-HOSTHZ：顯示卡使用率
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_mic_win.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_scene_focus_win.cpp"  # §VR-FOCUS
        # §VR M1b V2：vr_bridge（pipe／shm／ring 貼圖／握手）、admin pipe（--vr-selftest 的 server 端）、
        # selftest 的 Windows 平台層（T0／T2／T6）
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_bridge_win.cpp"
        # §VR-GAME-MV（M-MV1）：遊戲運動向量 IPC 橋接、配對、編解碼與 LZ4
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_mv_bridge_win.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_mv_bridge_win.cpp"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_pair.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_pair.cpp"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_budget.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_dual.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_codec.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_codec.cpp"
        "${CMAKE_SOURCE_DIR}/third-party/lz4/lz4.h"
        "${CMAKE_SOURCE_DIR}/third-party/lz4/lz4.c"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_admin_pipe.h"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_admin_pipe.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/vr_selftest_win.cpp"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/src/ViGEmClient.cpp"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include/ViGEm/Client.h"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include/ViGEm/Common.h"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include/ViGEm/Util.h"
        "${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/include/ViGEm/km/BusShared.h"
        ${NVPREFS_FILES})

# §QSV-OLD-DRIVER：oneVPL 的標頭。FFmpeg 已經連結了它的派工程式；找不到標頭（MSVC）時這個檔只轉呼叫 FFmpeg
if(NOT MSVC)
    find_path(VIPLE_VPL_INCLUDE_DIR mfx.h PATH_SUFFIXES vpl)
    if(VIPLE_VPL_INCLUDE_DIR)
        set_source_files_properties("${CMAKE_SOURCE_DIR}/src/platform/windows/qsv_session.cpp" PROPERTIES
                COMPILE_DEFINITIONS "VIPLE_HAVE_VPL"
                INCLUDE_DIRECTORIES "${VIPLE_VPL_INCLUDE_DIR}")
    else()
        message(STATUS "oneVPL headers not found: old Intel drivers will use the CPU to encode")
    endif()
endif()

if(NOT MSVC)
    # 指定了 OPENSSL_ROOT_DIR（建置腳本自己編的那一份）就用完整路徑，不讓連結器從 MSYS2 的目錄挑到另一個版本
    if(OPENSSL_ROOT_DIR AND EXISTS "${OPENSSL_ROOT_DIR}/lib/libssl.a")
        set(OPENSSL_LIBRARIES
                "${OPENSSL_ROOT_DIR}/lib/libssl.a"
                "${OPENSSL_ROOT_DIR}/lib/libcrypto.a")
    else()
        set(OPENSSL_LIBRARIES
                libssl.a
                libcrypto.a)
    endif()
endif()

# §STREAM-MENU：gdi32（選單繪製）、oleaut32（UI Automation 回傳的 BSTR）、powrprof（SetSuspendState）
# §KBD-IME-STATE：imm32（ImmGetDefaultIMEWnd）
# §RELAY-TLS：crypt32（用 Windows 的憑證鏈引擎驗 relay 的憑證）
if(MSVC)
    list(PREPEND PLATFORM_LIBRARIES
            ${CURL_STATIC_LIBRARIES}
            avrt
            cfgmgr32
            crypt32
            d3d11
            D3DCompiler
            mfplat
            mfreadwrite
            mfuuid
            dwmapi
            dxgi
            gdi32
            hid
            imm32
            iphlpapi
            ksuser
            ${MINHOOK_LIBRARY}
            ntdll
            pdh  # §FRUC-HOSTHZ：顯示卡使用率
            setupapi
            ole32
            oleaut32
            powrprof
            shell32
            shlwapi
            uuid
            windowscodecs
            synchronization.lib
            userenv
            ws2_32
            wsock32
            wtsapi32
    )
else()
    list(PREPEND PLATFORM_LIBRARIES
            ${CURL_STATIC_LIBRARIES}
            avrt
            cfgmgr32
            crypt32
            d3d11
            D3DCompiler
            mfplat
            mfreadwrite
            mfuuid
            dwmapi
            dxgi
            gdi32
            hid
            imm32
            iphlpapi
            ksuser
            libssp.a
            libstdc++.a
            libwinpthread.a
            minhook::minhook
            ntdll
            pdh  # §FRUC-HOSTHZ：顯示卡使用率
            setupapi
            ole32
            oleaut32
            powrprof
            shell32
            shlwapi
            uuid
            windowscodecs
            synchronization.lib
            userenv
            ws2_32
            wsock32
            wtsapi32
    )
endif()

# §VR-WIN-RUNTIME（異色瞳 Windows M1）：擷取轉 NV12 的 PTX，跟 Linux 同一份原始碼（linux.cmake 的 viple_vr_ptx）。
# 產在執行檔旁邊（server 執行期在 <install>\vr_bgra_to_nv12.ptx 或 <install>\vr\ 找，vr/vr_win_runtime_policy.h）。
# 要有能產 nvptx64 的 clang（MSYS2 的 mingw-w64-ucrt-x86_64-clang）；找不到或那支 clang 沒有 nvptx64 目標就跳過並警告：
# 少了 PTX，release stage 預設會擋下，開發期可用 --allow-incomplete-vr 過渡。
find_program(VIPLE_VR_CLANG NAMES clang HINTS "C:/msys64/ucrt64/bin")
set(_viple_vr_clang_nvptx FALSE)
if(VIPLE_VR_CLANG)
    execute_process(COMMAND "${VIPLE_VR_CLANG}" --print-targets
            OUTPUT_VARIABLE _viple_vr_clang_targets
            ERROR_QUIET
            RESULT_VARIABLE _viple_vr_clang_rc)
    if(_viple_vr_clang_rc EQUAL 0 AND _viple_vr_clang_targets MATCHES "nvptx64")
        set(_viple_vr_clang_nvptx TRUE)
    endif()
endif()
if(NOT _viple_vr_clang_nvptx)
    message(WARNING "clang with the nvptx64 target not found; skipping vr_bgra_to_nv12.ptx (the Windows runtime VR path stays unavailable)")
else()
    set(VIPLE_VR_PTX "${CMAKE_BINARY_DIR}/vr_bgra_to_nv12.ptx")
    add_custom_command(
            OUTPUT "${VIPLE_VR_PTX}"
            # 明確鎖定 +ptx78（不依賴建置機 PATH 上的 ptxas／CUDA 版本，維持 PTX ISA 7.8）
            COMMAND ${VIPLE_VR_CLANG} -x cuda --cuda-device-only --cuda-gpu-arch=sm_75 -nocudainc -nocudalib -Xclang -target-feature -Xclang +ptx78 -O3 -S
                    -o "${VIPLE_VR_PTX}"
                    "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_bgra_to_nv12.cu"
            DEPENDS "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_bgra_to_nv12.cu"
                    "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_nv12_color.h"
                    "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_mv_est_core.h"
            COMMENT "Compiling VR BGRA to NV12 PTX (sm_75, ptx78)"
            VERBATIM)
    add_custom_target(viple_vr_ptx DEPENDS "${VIPLE_VR_PTX}")
    set(SUNSHINE_TARGET_DEPENDENCIES ${SUNSHINE_TARGET_DEPENDENCIES} viple_vr_ptx)
endif()

# §VR-WIN-PKG（Windows 雙顯卡 VR 加速隨附檔）：runtime、layer、DXVK 建到 ${CMAKE_BINARY_DIR}/vr/。
# 不掛進 ALL 也不加進 SUNSHINE_TARGET_DEPENDENCIES（layer 單一 TU 尖峰記憶體較高，由 build_sunshine_inner.sh 在主建置後另跑 --target viple_vr_pkg --parallel 1）。
# OpenComposite（MSVC 工具鏈）由 Stage-VipleVrRuntime.ps1 呼叫 Build-OpenComposite.ps1 另建並快取。
set(VIPLE_VR_PKG_DIR "${CMAKE_BINARY_DIR}/vr")
set(VIPLE_VR_PINS_FILE "${CMAKE_SOURCE_DIR}/tools/win_vr/vr_pkg_pins.json")
set(_viple_vr_pkg_outputs "")
if(NOT MSVC AND EXISTS "${VIPLE_VR_PINS_FILE}")
    file(READ "${VIPLE_VR_PINS_FILE}" _viple_vr_pins_json)
    string(JSON _viple_dxvk_ver GET "${_viple_vr_pins_json}" "dxvk" "version")
    string(JSON _viple_dxvk_url GET "${_viple_vr_pins_json}" "dxvk" "url")
    string(JSON _viple_dxvk_sha256 GET "${_viple_vr_pins_json}" "dxvk" "sha256")
    string(JSON _viple_dxvk_d3d11_sha256 GET "${_viple_vr_pins_json}" "dxvk" "files" "x64/d3d11.dll")
    string(JSON _viple_dxvk_dxgi_sha256 GET "${_viple_vr_pins_json}" "dxvk" "files" "x64/dxgi.dll")
    string(JSON _viple_vkxml_pin_sha256 GET "${_viple_vr_pins_json}" "vulkan_sdk" "vk_xml_sha256")

    find_program(VIPLE_VR_BASH NAMES bash HINTS "C:/msys64/usr/bin")
    find_program(VIPLE_VR_PYTHON3 NAMES python3 python HINTS "C:/msys64/ucrt64/bin")
    find_program(VIPLE_VR_WINDRES NAMES windres HINTS "C:/msys64/ucrt64/bin")

    set(_viple_vksdk "")
    if(DEFINED ENV{VULKAN_SDK} AND NOT "$ENV{VULKAN_SDK}" STREQUAL "")
        cmake_path(CONVERT "$ENV{VULKAN_SDK}" TO_CMAKE_PATH_LIST _viple_vksdk)
    endif()
    set(_viple_vksdk_ok FALSE)
    if(_viple_vksdk
            AND EXISTS "${_viple_vksdk}/Include/vulkan/vulkan.h"
            AND EXISTS "${_viple_vksdk}/Lib/vulkan-1.lib"
            AND EXISTS "${_viple_vksdk}/share/vulkan/registry/vk.xml")
        set(_viple_vksdk_ok TRUE)
        file(SHA256 "${_viple_vksdk}/share/vulkan/registry/vk.xml" _viple_vkxml_got)
        if(NOT _viple_vkxml_got STREQUAL _viple_vkxml_pin_sha256)
            message(WARNING "§VR-WIN-PKG: vk.xml sha256 (${_viple_vkxml_got}) differs from pins (${_viple_vkxml_pin_sha256})")
        endif()
    endif()

    set(_viple_vr_glslc "")
    if(_viple_vksdk_ok AND EXISTS "${_viple_vksdk}/Bin/glslc.exe")
        set(_viple_vr_glslc "${_viple_vksdk}/Bin/glslc.exe")
    else()
        find_program(_viple_vr_glslc NAMES glslc HINTS "C:/msys64/ucrt64/bin")
    endif()

    get_filename_component(_viple_repo_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
    set(_viple_vr_bld "${CMAKE_BINARY_DIR}/vr_build")

    if(VIPLE_VR_BASH AND VIPLE_VR_WINDRES AND _viple_vksdk_ok AND _viple_vr_glslc)
        file(GLOB _viple_rt_src LIST_DIRECTORIES false CONFIGURE_DEPENDS
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/runtime/*"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/common/*")
        set(_viple_rt_bld "${_viple_vr_bld}/runtime")
        set(_viple_rt_obj "${_viple_rt_bld}/viple_openxr.o")
        set(_viple_rt_rc "${_viple_vr_bld}/runtime_version.rc")
        set(_viple_rt_rc_obj "${_viple_vr_bld}/runtime_version.o")
        set(_viple_rt_bid_c "${_viple_vr_bld}/runtime_build_id.c")
        set(_viple_rt_bid_obj "${_viple_vr_bld}/runtime_build_id.o")

        add_custom_command(
                OUTPUT "${_viple_rt_obj}"
                COMMAND "${CMAKE_COMMAND}" -E env
                        "VIPLE_STAGE=compile"
                        "VIPLE_OBJ_OUT=${_viple_rt_obj}"
                        "VIPLE_REPO_ROOT=${_viple_repo_root}"
                        "${VIPLE_VR_BASH}" "${CMAKE_SOURCE_DIR}/tools/linux_vr/runtime/build_win.sh" "${_viple_rt_bld}"
                DEPENDS ${_viple_rt_src}
                COMMENT "Compiling VipleStream Windows OpenXR runtime (viple_openxr.o)"
                VERBATIM)

        set(VIPLE_VR_FILE_DESCRIPTION "VipleStream VR runtime")
        set(VIPLE_VR_INTERNAL_NAME "viple_openxr")
        set(VIPLE_VR_ORIGINAL_FILENAME "viple_openxr.dll")
        set(VIPLE_VR_PRODUCT_NAME "VipleStream VR runtime")
        configure_file("${CMAKE_SOURCE_DIR}/tools/win_vr/viple_vr_version.rc.in" "${_viple_rt_rc}" @ONLY)
        add_custom_command(
                OUTPUT "${_viple_rt_rc_obj}"
                COMMAND "${VIPLE_VR_WINDRES}" -i "${_viple_rt_rc}" -o "${_viple_rt_rc_obj}"
                DEPENDS "${_viple_rt_rc}"
                COMMENT "Compiling viple_openxr version resource"
                VERBATIM)

        execute_process(
                COMMAND "${CMAKE_COMMAND}"
                        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
                        "-DBID_PATHS=tools/linux_vr/runtime,tools/linux_vr/common"
                        "-DOUT=${_viple_rt_bid_c}"
                        -P "${CMAKE_SOURCE_DIR}/tools/win_vr/write_viple_vr_build_id.cmake")
        add_custom_command(
                OUTPUT "${_viple_rt_bid_obj}"
                COMMAND "${CMAKE_C_COMPILER}" -c -O2 "${_viple_rt_bid_c}" -o "${_viple_rt_bid_obj}"
                DEPENDS "${_viple_rt_bid_c}"
                COMMENT "Compiling viple_openxr build id"
                VERBATIM)

        add_custom_command(
                OUTPUT "${VIPLE_VR_PKG_DIR}/viple_openxr.dll" "${VIPLE_VR_PKG_DIR}/viple_openxr.json"
                COMMAND "${CMAKE_COMMAND}" -E env
                        "VIPLE_STAGE=link"
                        "VIPLE_OBJ_OUT=${_viple_rt_obj}"
                        "VIPLE_EXTRA_OBJS=${_viple_rt_rc_obj} ${_viple_rt_bid_obj}"
                        "${VIPLE_VR_BASH}" "${CMAKE_SOURCE_DIR}/tools/linux_vr/runtime/build_win.sh" "${_viple_rt_bld}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${VIPLE_VR_PKG_DIR}"
                COMMAND "${CMAKE_COMMAND}" -E copy "${_viple_rt_bld}/viple_openxr.dll" "${VIPLE_VR_PKG_DIR}/viple_openxr.dll"
                COMMAND "${CMAKE_COMMAND}" -E copy "${_viple_rt_bld}/viple_openxr.json" "${VIPLE_VR_PKG_DIR}/viple_openxr.json"
                DEPENDS "${_viple_rt_obj}" "${_viple_rt_rc_obj}" "${_viple_rt_bid_obj}"
                COMMENT "Linking VipleStream Windows OpenXR runtime (viple_openxr.dll)"
                VERBATIM)
        list(APPEND _viple_vr_pkg_outputs "${VIPLE_VR_PKG_DIR}/viple_openxr.dll" "${VIPLE_VR_PKG_DIR}/viple_openxr.json")
    else()
        message(WARNING "§VR-WIN-PKG: bash, windres, or Vulkan SDK not found; skipping viple_openxr.dll")
    endif()

    if(VIPLE_VR_BASH AND VIPLE_VR_WINDRES AND VIPLE_VR_PYTHON3 AND _viple_vksdk_ok)
        file(GLOB_RECURSE _viple_layer_src LIST_DIRECTORIES false CONFIGURE_DEPENDS
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/*.cpp"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/*.inc"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/*.h"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/gen/*"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/common/*")
        set(_viple_layer_bld "${_viple_vr_bld}/dualgpu")
        set(_viple_layer_obj "${_viple_layer_bld}/VkLayer_viple_dualgpu.o")
        set(_viple_layer_rc "${_viple_vr_bld}/dualgpu_version.rc")
        set(_viple_layer_rc_obj "${_viple_vr_bld}/dualgpu_version.o")
        set(_viple_layer_bid_c "${_viple_vr_bld}/dualgpu_build_id.c")
        set(_viple_layer_bid_obj "${_viple_vr_bld}/dualgpu_build_id.o")

        add_custom_command(
                OUTPUT "${_viple_layer_obj}"
                COMMAND "${CMAKE_COMMAND}" -E env
                        "VIPLE_STAGE=compile"
                        "VIPLE_OBJ_OUT=${_viple_layer_obj}"
                        "VIPLE_REPO_ROOT=${_viple_repo_root}"
                        "PYTHON=${VIPLE_VR_PYTHON3}"
                        "${VIPLE_VR_BASH}" "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/build_win.sh" "${_viple_layer_bld}"
                DEPENDS ${_viple_layer_src}
                COMMENT "Compiling VipleStream Windows dual-GPU layer (VkLayer_viple_dualgpu.o)"
                VERBATIM)

        set(VIPLE_VR_FILE_DESCRIPTION "VipleStream dual-GPU layer")
        set(VIPLE_VR_INTERNAL_NAME "VkLayer_viple_dualgpu")
        set(VIPLE_VR_ORIGINAL_FILENAME "VkLayer_viple_dualgpu.dll")
        set(VIPLE_VR_PRODUCT_NAME "VipleStream dual-GPU layer")
        configure_file("${CMAKE_SOURCE_DIR}/tools/win_vr/viple_vr_version.rc.in" "${_viple_layer_rc}" @ONLY)
        add_custom_command(
                OUTPUT "${_viple_layer_rc_obj}"
                COMMAND "${VIPLE_VR_WINDRES}" -i "${_viple_layer_rc}" -o "${_viple_layer_rc_obj}"
                DEPENDS "${_viple_layer_rc}"
                COMMENT "Compiling VkLayer_viple_dualgpu version resource"
                VERBATIM)

        execute_process(
                COMMAND "${CMAKE_COMMAND}"
                        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
                        "-DBID_PATHS=tools/linux_vr/dualgpu,tools/linux_vr/common"
                        "-DOUT=${_viple_layer_bid_c}"
                        -P "${CMAKE_SOURCE_DIR}/tools/win_vr/write_viple_vr_build_id.cmake")
        add_custom_command(
                OUTPUT "${_viple_layer_bid_obj}"
                COMMAND "${CMAKE_C_COMPILER}" -c -O2 "${_viple_layer_bid_c}" -o "${_viple_layer_bid_obj}"
                DEPENDS "${_viple_layer_bid_c}"
                COMMENT "Compiling VkLayer_viple_dualgpu build id"
                VERBATIM)

        add_custom_command(
                OUTPUT "${VIPLE_VR_PKG_DIR}/VkLayer_viple_dualgpu.dll"
                COMMAND "${CMAKE_COMMAND}" -E env
                        "VIPLE_STAGE=link"
                        "VIPLE_OBJ_OUT=${_viple_layer_obj}"
                        "VIPLE_EXTRA_OBJS=${_viple_layer_rc_obj} ${_viple_layer_bid_obj}"
                        "${VIPLE_VR_BASH}" "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/build_win.sh" "${_viple_layer_bld}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${VIPLE_VR_PKG_DIR}"
                COMMAND "${CMAKE_COMMAND}" -E copy "${_viple_layer_bld}/VkLayer_viple_dualgpu.dll" "${VIPLE_VR_PKG_DIR}/VkLayer_viple_dualgpu.dll"
                DEPENDS "${_viple_layer_obj}" "${_viple_layer_rc_obj}" "${_viple_layer_bid_obj}"
                COMMENT "Linking VipleStream Windows dual-GPU layer (VkLayer_viple_dualgpu.dll)"
                VERBATIM)
        list(APPEND _viple_vr_pkg_outputs "${VIPLE_VR_PKG_DIR}/VkLayer_viple_dualgpu.dll")
    else()
        message(WARNING "§VR-WIN-PKG: bash, windres, python3, or Vulkan SDK not found; skipping VkLayer_viple_dualgpu.dll")
    endif()

    # §VR-DXVK-SHARE：ON＝自己從原始碼建的 DXVK（docs/third_party/patches/dxvk.patch：同一個行程內開得了共用貼圖，Unity 遊戲裡的影片才看得到）；
    # OFF（預設）＝官方預建檔。兩種都放在 ${VIPLE_VR_PKG_DIR}/dxvk/，自建的多一個 build.json，Stage-VipleVrRuntime.ps1 靠它分辨。
    option(VIPLE_DXVK_SELF_BUILD "Build the bundled DXVK from source with docs/third_party/patches/dxvk.patch" OFF)
    if(VIPLE_DXVK_SELF_BUILD)
        find_program(VIPLE_VR_POWERSHELL NAMES powershell HINTS "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0")
        if(NOT VIPLE_VR_POWERSHELL)
            message(FATAL_ERROR "§VR-DXVK-SHARE: VIPLE_DXVK_SELF_BUILD=ON but powershell was not found")
        endif()
        add_custom_command(
                OUTPUT "${VIPLE_VR_PKG_DIR}/dxvk/d3d11.dll" "${VIPLE_VR_PKG_DIR}/dxvk/dxgi.dll" "${VIPLE_VR_PKG_DIR}/dxvk/build.json"
                COMMAND "${VIPLE_VR_POWERSHELL}" -NoProfile -ExecutionPolicy Bypass
                        -File "${CMAKE_SOURCE_DIR}/tools/win_vr/dxvk/Build-Dxvk.ps1"
                        -SunshineDir "${CMAKE_SOURCE_DIR}"
                        -CacheDir "${CMAKE_BINARY_DIR}/_deps/dxvk-viple"
                        -OutDir "${VIPLE_VR_PKG_DIR}/dxvk"
                DEPENDS "${CMAKE_SOURCE_DIR}/tools/win_vr/dxvk/Build-Dxvk.ps1"
                        "${VIPLE_VR_PINS_FILE}"
                        "${_viple_repo_root}/docs/third_party/patches/dxvk.patch"
                COMMENT "Building patched DXVK (vr/dxvk)"
                VERBATIM)
        list(APPEND _viple_vr_pkg_outputs "${VIPLE_VR_PKG_DIR}/dxvk/d3d11.dll" "${VIPLE_VR_PKG_DIR}/dxvk/dxgi.dll")
    else()
    # 從自建切回官方檔時，留下的 build.json 會讓 Stage 以為還是自建的
    file(REMOVE "${VIPLE_VR_PKG_DIR}/dxvk/build.json")
    # DXVK 預建 DLL：下載官方 tarball 並驗 sha256（支援 -DVIPLE_DXVK_TARBALL=<離線路徑>）
    set(VIPLE_DXVK_TARBALL "" CACHE FILEPATH "Pre-downloaded DXVK release tarball (offline builds)")
    set(_viple_dxvk_tarball "${CMAKE_BINARY_DIR}/_deps/dxvk-${_viple_dxvk_ver}.tar.gz")
    if(VIPLE_DXVK_TARBALL)
        set(_viple_dxvk_tarball "${VIPLE_DXVK_TARBALL}")
    else()
        set(_viple_dxvk_need_dl TRUE)
        if(EXISTS "${_viple_dxvk_tarball}")
            file(SHA256 "${_viple_dxvk_tarball}" _viple_dxvk_got)
            if(_viple_dxvk_got STREQUAL _viple_dxvk_sha256)
                set(_viple_dxvk_need_dl FALSE)
            else()
                file(REMOVE "${_viple_dxvk_tarball}")
            endif()
        endif()
        if(_viple_dxvk_need_dl)
            file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/_deps")
            file(DOWNLOAD "${_viple_dxvk_url}" "${_viple_dxvk_tarball}" STATUS _viple_dxvk_dl TIMEOUT 120)
            list(GET _viple_dxvk_dl 0 _viple_dxvk_rc)
            if(NOT _viple_dxvk_rc EQUAL 0)
                file(REMOVE "${_viple_dxvk_tarball}")
            endif()
        endif()
    endif()
    set(_viple_dxvk_ok OFF)
    if(EXISTS "${_viple_dxvk_tarball}")
        file(SHA256 "${_viple_dxvk_tarball}" _viple_dxvk_got)
        if(_viple_dxvk_got STREQUAL _viple_dxvk_sha256)
            set(_viple_dxvk_ok ON)
        else()
            message(WARNING "§VR-WIN-PKG: DXVK tarball sha256 mismatch (${_viple_dxvk_got}); skipping DXVK")
        endif()
    endif()
    if(_viple_dxvk_ok)
        set(_viple_dxvk_tmp "${CMAKE_BINARY_DIR}/_deps/dxvk-extract")
        file(REMOVE_RECURSE "${_viple_dxvk_tmp}")
        file(ARCHIVE_EXTRACT INPUT "${_viple_dxvk_tarball}" DESTINATION "${_viple_dxvk_tmp}")
        set(_viple_dxvk_d3d11 "${_viple_dxvk_tmp}/dxvk-${_viple_dxvk_ver}/x64/d3d11.dll")
        set(_viple_dxvk_dxgi "${_viple_dxvk_tmp}/dxvk-${_viple_dxvk_ver}/x64/dxgi.dll")
        file(SHA256 "${_viple_dxvk_d3d11}" _viple_got_d3d11)
        file(SHA256 "${_viple_dxvk_dxgi}" _viple_got_dxgi)
        if(_viple_got_d3d11 STREQUAL _viple_dxvk_d3d11_sha256 AND _viple_got_dxgi STREQUAL _viple_dxvk_dxgi_sha256)
            file(MAKE_DIRECTORY "${VIPLE_VR_PKG_DIR}/dxvk")
            file(COPY_FILE "${_viple_dxvk_d3d11}" "${VIPLE_VR_PKG_DIR}/dxvk/d3d11.dll")
            file(COPY_FILE "${_viple_dxvk_dxgi}" "${VIPLE_VR_PKG_DIR}/dxvk/dxgi.dll")
            list(APPEND _viple_vr_pkg_outputs "${VIPLE_VR_PKG_DIR}/dxvk/d3d11.dll" "${VIPLE_VR_PKG_DIR}/dxvk/dxgi.dll")
        else()
            message(WARNING "§VR-WIN-PKG: extracted DXVK DLL sha256 mismatch; skipping DXVK")
        endif()
        file(REMOVE_RECURSE "${_viple_dxvk_tmp}")
    else()
        message(WARNING "§VR-WIN-PKG: DXVK ${_viple_dxvk_ver} not available; skipping vr/dxvk")
    endif()
    endif()  # VIPLE_DXVK_SELF_BUILD

    if(_viple_vr_pkg_outputs)
        add_custom_target(viple_vr_pkg DEPENDS ${_viple_vr_pkg_outputs})
    endif()
endif()

if(SUNSHINE_ENABLE_TRAY)
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/third-party/tray/src/tray_windows.c")
endif()

# ── viple-splash.exe ──────────────────────────────────────────────────────────
# VipleStream H Phase 2.3: tiny Win32 GUI exe that spawns in the user
# session (via Sunshine's detached-command path) to cover the desktop
# with a black topmost window while a Steam game loads. Keeps the
# "launching game" transition from leaking the user's desktop to the
# streaming client for 5-15 seconds.
#
# Built as a standalone executable — no link against Sunshine or its
# boost/ssl deps. Install next to sunshine.exe so Sunshine can locate it
# at runtime via its own GetModuleFileName(NULL) -> dirname path.
add_executable(viple_splash WIN32
        "${CMAKE_SOURCE_DIR}/src/tools/viple_splash.cpp"
)
if(MSVC)
    target_link_libraries(viple_splash PRIVATE user32 gdi32 shcore kernel32)
else()
    # MinGW with `-static` (inherited from SUNSHINE exe linker flags) will
    # skip implicit libs — spell out every DLL the code actually touches:
    #   user32  — CreateWindowEx / ShowWindow / EnumWindows / FillRect /
    #             GetSystemMetrics / LoadCursor / RegisterClassEx / ...
    #   gdi32   — GetStockObject (BLACK_BRUSH)
    #   shcore  — SetProcessDpiAwarenessContext
    #   kernel32— GetTickCount64 / Sleep (via std::this_thread / std::chrono)
    # mingwthrd / mingw32 / msvcrt / pthread are all auto-pulled by the
    # C++ standard-library link line; std::thread / std::chrono compile
    # cleanly against them.
    target_link_libraries(viple_splash PRIVATE user32 gdi32 shcore kernel32)

    # Our entry point is wWinMain (wide-char) — MinGW's default crtexewin.c
    # looks for WinMain unless we pass -municode at both compile and link
    # time. Without this we get:
    #   undefined reference to `WinMain'
    # at the link stage even though wWinMain is defined.
    target_compile_options(viple_splash PRIVATE -municode)
    target_link_options(viple_splash PRIVATE -municode)
endif()
set_target_properties(viple_splash PROPERTIES
        OUTPUT_NAME "viple-splash"
)
viple_add_versioninfo(viple_splash "viple-splash.exe" "VipleStream Splash")

# ── viple-fs-picker.exe ───────────────────────────────────────────────────────
# VipleStream §N.x：file-transfer 「Send file to client」picker 的 helper
# 子程序。viplestream-server.exe 跑 LocalSystem，直接 in-process 開
# IFileOpenDialog 會踩到 shell 內部 worker thread 用 SYSTEM token 查
# known-folder「Desktop」→ 解到 systemprofile\Desktop → 跳「位置無法
# 使用」警示窗（即使主 thread 已 ImpersonateLoggedOnUser 也救不到 worker
# thread）。
#
# 解：把 dialog 整個搬到獨立 process，由 viplestream-server.exe 透過
# CreateProcessAsUserW spawn 進 active console user session，整個 process
# token 都是 user，shell 不會看到 SYSTEM 路徑。Console subsystem (非 WIN32)
# 但因為 IFileOpenDialog 自己會建 GUI window，所以對使用者可見的仍是
# native file picker；console subsystem 純粹讓 fdopen / cout 之類在 debug
# 時可用，正式運作走 --result <tempfile> IPC，不依賴 stdin/stdout 重導。
add_executable(viple_fs_picker WIN32
        "${CMAKE_SOURCE_DIR}/src/tools/viple_fs_picker.cpp"
)
if(MSVC)
    target_link_libraries(viple_fs_picker PRIVATE shell32 ole32 shlwapi user32)
else()
    # 跟 viple_splash 同樣 pattern：MinGW + -static 需要明確列出 DLL，
    # entry point 是 wWinMain (wide-char) 必須加 -municode 在 compile + link
    # 兩端，否則 linker 找不到 WinMain（C runtime 預設找窄字元入口）。
    target_link_libraries(viple_fs_picker PRIVATE shell32 ole32 shlwapi user32)
    target_compile_options(viple_fs_picker PRIVATE -municode)
    target_link_options(viple_fs_picker PRIVATE -municode)
endif()
set_target_properties(viple_fs_picker PROPERTIES
        OUTPUT_NAME "viple-fs-picker"
)
viple_add_versioninfo(viple_fs_picker "viple-fs-picker.exe" "VipleStream File Picker")
