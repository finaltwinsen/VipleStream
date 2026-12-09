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
        "${CMAKE_SOURCE_DIR}/src/fs_picker.h"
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

if(NOT MSVC)
    set(OPENSSL_LIBRARIES
            libssl.a
            libcrypto.a)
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

# §VR-WIN-RUNTIME（異色瞳 Windows M1）：擷取轉 NV12 的 PTX，跟 Linux 同一份原始碼、同一組參數（linux.cmake 的 viple_vr_ptx）。
# 產在執行檔旁邊（server 執行期在 <install>\vr_bgra_to_nv12.ptx 或 <install>\vr\ 找，vr/vr_win_runtime_policy.h）。
# 要有能產 nvptx64 的 clang（例：MSYS2 的 mingw-w64-ucrt-x86_64-clang）；找不到或那支 clang 沒有 nvptx64 目標就跳過並警告：
# 少了 PTX，vr_windows_runtime_path 協商時一律不成立（照舊走 SteamVR），server 其他功能不受影響。
find_program(VIPLE_VR_CLANG NAMES clang)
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
            # -O2 必開（同 linux.cmake：沒開時 clang 不內聯 device 函式，轉換會慢幾十倍）
            COMMAND ${VIPLE_VR_CLANG} -O2 -x cuda --cuda-device-only -nocudainc -nocudalib --cuda-gpu-arch=sm_75 -S
                    -o "${VIPLE_VR_PTX}"
                    "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_bgra_to_nv12.cu"
            DEPENDS "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_bgra_to_nv12.cu"
                    "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_nv12_color.h"
            COMMENT "Compiling VR BGRA to NV12 PTX (sm_75)"
            VERBATIM)
    add_custom_target(viple_vr_ptx DEPENDS "${VIPLE_VR_PTX}")
    set(SUNSHINE_TARGET_DEPENDENCIES ${SUNSHINE_TARGET_DEPENDENCIES} viple_vr_ptx)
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
