# common compile definitions
# this file will also load platform specific definitions

if(NOT MSVC)
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Wall -Wno-sign-compare)
endif()
# Wall - enable all warnings
# Werror - treat warnings as errors
# Wno-maybe-uninitialized/Wno-uninitialized - disable warnings for maybe uninitialized variables
# Wno-sign-compare - disable warnings for signed/unsigned comparisons
# Wno-restrict - disable warnings for memory overlap
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC specific compile options

    # GCC 12 and higher will complain about maybe-uninitialized
    if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 12)
        list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-maybe-uninitialized)

        # Disable the bogus warning that may prevent compilation (only for GCC 12).
        # See https://gcc.gnu.org/bugzilla/show_bug.cgi?id=105651.
        if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
            list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-restrict)
        endif()
    endif()

    # GCC 15 will complain about uninitialized variables in some cases (Simple-Web-Server)
    if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15)
        list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-uninitialized)
    endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # Clang specific compile options

    # Clang doesn't actually complain about this this, so disabling for now
    # list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-uninitialized)
endif()
if(BUILD_WERROR)
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Werror)
endif()

# setup assets directory
# 可攜版的安裝目的地固定是 share/viplestream-server（執行期由 /proc/self/exe 推，不烤進二進位）。
# 就算命令列另外傳了 SUNSHINE_ASSETS_DIR 也覆寫，避免裝出去的目錄跟執行期對不上。
if(SUNSHINE_BUILD_PORTABLE AND UNIX AND NOT APPLE AND NOT FREEBSD)
    set(SUNSHINE_ASSETS_DIR "share/viplestream-server")
elseif(NOT SUNSHINE_ASSETS_DIR)
    set(SUNSHINE_ASSETS_DIR "assets")
endif()

# platform specific compile definitions
if(WIN32)
    include(${CMAKE_MODULE_PATH}/compile_definitions/windows.cmake)
elseif(UNIX)
    include(${CMAKE_MODULE_PATH}/compile_definitions/unix.cmake)

    if(APPLE)
        include(${CMAKE_MODULE_PATH}/compile_definitions/macos.cmake)
    else()
        include(${CMAKE_MODULE_PATH}/compile_definitions/linux.cmake)
    endif()
endif()

include_directories(BEFORE SYSTEM "${CMAKE_SOURCE_DIR}/third-party/nv-codec-headers/include")
file(GLOB NVENC_SOURCES CONFIGURE_DEPENDS "src/nvenc/*.cpp" "src/nvenc/*.h")
add_subdirectory("${CMAKE_SOURCE_DIR}/third-party/pyrowave" EXCLUDE_FROM_ALL)
list(APPEND PLATFORM_LIBRARIES pyrowave)
list(APPEND PLATFORM_TARGET_FILES ${NVENC_SOURCES})

# VipleStream: MP-QUIC multipath transport (opt-in)
option(VIPLE_MPQUIC "Enable MP-QUIC multipath transport" OFF)
if(VIPLE_MPQUIC)
    add_compile_definitions(VIPLE_MPQUIC=1)
    # picoquic + picotls use #ifdef _WINDOWS to skip POSIX headers.
    # MinGW defines _WIN32 but not _WINDOWS — add it globally so both
    # the library code and Sunshine's own #include <picoquic.h> work.
    if(WIN32 AND NOT MSVC)
        add_compile_definitions(_WINDOWS)
    endif()

    # picoquic submodule
    if(EXISTS "${CMAKE_SOURCE_DIR}/third-party/picoquic/CMakeLists.txt")
        set(PICOQUIC_FETCH_PTLS ON CACHE BOOL "" FORCE)
        # picoquic 自己固定 picotls 的 commit；舊的建置目錄會把上一個 commit 留在快取裡，每次都清掉
        unset(PICOQUIC_FETCH_PTLS_TAG CACHE)
        # MinGW compat: poll() doesn't exist.
        if(WIN32 AND NOT MSVC)
            set(WITH_SELECT ON CACHE BOOL "" FORCE)
        endif()
        add_subdirectory("${CMAKE_SOURCE_DIR}/third-party/picoquic" EXCLUDE_FROM_ALL)

        # picotls guards POSIX headers with #ifndef _WINDOWS but MinGW
        # doesn't define _WINDOWS (only _WIN32). Inject it so the POSIX
        # includes are correctly skipped.
        if(WIN32 AND NOT MSVC)
            # picotls's wincompat.h lives in picotlsvs/picotls/ — not in
            # the default include path. Also need to suppress MinGW/GCC
            # warnings for upstream third-party code we don't control.
            set(_ptls_src "${CMAKE_BINARY_DIR}/_deps/picotls-src")

            # picotls' wincompat.h (MSVC compat shim) redefines ssize_t
            # and struct timezone that MinGW already provides. Write a
            # thin wrapper that skips the conflicting parts.
            set(_compat_dir "${CMAKE_BINARY_DIR}/picotls-mingw-compat")
            file(MAKE_DIRECTORY "${_compat_dir}")
            file(WRITE "${_compat_dir}/wincompat.h" [=[
#ifndef VIPLE_MINGW_WINCOMPAT_H
#define VIPLE_MINGW_WINCOMPAT_H
/* MinGW compat shim for picotls + picoquic.
 * Both libraries ship a wincompat.h that redefines ssize_t, struct timezone,
 * and __attribute__ for MSVC.  MinGW already provides all three, so this shim
 * includes only what's actually needed and adds the wintimeofday() decl that
 * picoquic expects.
 */
#include <stdint.h>
#include <sys/types.h>    /* MinGW ssize_t */
#include <Winsock2.h>
#include <ws2tcpip.h>
#include <malloc.h>
#include <sys/time.h>     /* MinGW struct timezone + gettimeofday */

#ifndef strcasecmp
#define strcasecmp _stricmp
#endif

/* MinGW has real gettimeofday — do NOT remap to wintimeofday.
 * The original wincompat.h does #define gettimeofday wintimeofday for MSVC,
 * but on MinGW that creates an undefined reference at link time. */

#endif /* VIPLE_MINGW_WINCOMPAT_H */
]=])

            foreach(_ptls_tgt picotls-core picotls-openssl picotls-minicrypto)
                if(TARGET ${_ptls_tgt})
                    target_compile_definitions(${_ptls_tgt} PRIVATE _WINDOWS)
                    # Our shim takes priority over picotlsvs/picotls/
                    target_include_directories(${_ptls_tgt} BEFORE PRIVATE
                        "${_compat_dir}"
                        "${_ptls_src}/picotlsvs/picotls")
                    # Suppress warnings + GCC 15 hard errors for
                    # upstream third-party code we don't modify.
                    target_compile_options(${_ptls_tgt} PRIVATE
                        -w
                        -Wno-incompatible-pointer-types
                        -Wno-error=incompatible-pointer-types
                        -Wno-error)
                endif()
            endforeach()
        endif()

        # picoquic also uses #ifdef _WINDOWS for POSIX header guards
        # and has its own wincompat.h with timezone/ssize_t redefs.
        if(WIN32 AND NOT MSVC)
            if(TARGET picoquic-core)
                target_compile_definitions(picoquic-core PRIVATE _WINDOWS)
                target_include_directories(picoquic-core BEFORE PRIVATE
                    "${_compat_dir}")
                target_compile_options(picoquic-core PRIVATE
                    -w -Wno-error
                    -Wno-incompatible-pointer-types
                    -Wno-error=incompatible-pointer-types)
            endif()
        endif()

        include_directories(SYSTEM
            "${CMAKE_SOURCE_DIR}/third-party/picoquic/picoquic"
            "${CMAKE_SOURCE_DIR}/third-party/picoquic/picoquicfirst"
            # picotls headers for minicrypto signing bypass
            # (picoquic marks PTLS_INCLUDE_DIRS PRIVATE, so we need
            #  explicit access for quic_server.cpp to call
            #  ptls_minicrypto_load_private_key / ptls_load_certificates)
            "${CMAKE_BINARY_DIR}/_deps/picotls-src/include")
        list(APPEND PLATFORM_LIBRARIES picoquic-core picotls-minicrypto)
    else()
        message(WARNING "VIPLE_MPQUIC=ON but third-party/picoquic not found. "
                        "Run: git submodule add https://github.com/private-octopus/picoquic.git "
                        "third-party/picoquic && git submodule update --init --recursive")
    endif()

    list(APPEND PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/quic_server.h"
        "${CMAKE_SOURCE_DIR}/src/quic_server.cpp")
endif()

set(SUNSHINE_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/src/Input.h"
        "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/src/Rtsp.h"
        "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/src/RtspParser.c"
        "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/src/Video.h"
        "${CMAKE_SOURCE_DIR}/third-party/tray/src/tray.h"
        "${CMAKE_SOURCE_DIR}/src/upnp.cpp"
        "${CMAKE_SOURCE_DIR}/src/upnp.h"
        "${CMAKE_SOURCE_DIR}/src/stun.cpp"
        "${CMAKE_SOURCE_DIR}/src/stun.h"
        "${CMAKE_SOURCE_DIR}/src/relay.cpp"
        "${CMAKE_SOURCE_DIR}/src/relay.h"
        "${CMAKE_SOURCE_DIR}/src/relay_auth.cpp"
        "${CMAKE_SOURCE_DIR}/src/relay_auth.h"
        "${CMAKE_SOURCE_DIR}/src/relay_tls.h"
        "${CMAKE_SOURCE_DIR}/src/udp_tunnel.cpp"
        "${CMAKE_SOURCE_DIR}/src/udp_tunnel.h"
        "${CMAKE_SOURCE_DIR}/src/tunnel_session.cpp"
        "${CMAKE_SOURCE_DIR}/src/tunnel_session.h"
        "${CMAKE_SOURCE_DIR}/src/cbs.cpp"
        "${CMAKE_SOURCE_DIR}/src/utf_utils.h"
        "${CMAKE_SOURCE_DIR}/src/utf_utils.cpp"
        "${CMAKE_SOURCE_DIR}/src/utility.h"
        "${CMAKE_SOURCE_DIR}/src/uuid.h"
        # §BROWSER：瀏覽器串流的 server 端（閘道本身是另一支程式，見 cmake/targets/browser_gateway.cmake）
        "${CMAKE_SOURCE_DIR}/src/browser_otp.h"
        "${CMAKE_SOURCE_DIR}/src/browser_policy.h"
        "${CMAKE_SOURCE_DIR}/src/cursor_visibility.h"
        "${CMAKE_SOURCE_DIR}/src/cursor_watch.h"
        "${CMAKE_SOURCE_DIR}/src/browser_sandbox.h"
        "${CMAKE_SOURCE_DIR}/src/browser_sandbox.cpp"
        "${CMAKE_SOURCE_DIR}/src/browser_stream.h"
        "${CMAKE_SOURCE_DIR}/src/browser_stream.cpp"
        "${CMAKE_SOURCE_DIR}/src/exclusive_listener.h"
        "${CMAKE_SOURCE_DIR}/src/config.h"
        "${CMAKE_SOURCE_DIR}/src/config.cpp"
        "${CMAKE_SOURCE_DIR}/src/display_device.h"
        "${CMAKE_SOURCE_DIR}/src/display_device.cpp"
        "${CMAKE_SOURCE_DIR}/src/fruc_display_rate.h"  # §FRUC-HOSTHZ
        "${CMAKE_SOURCE_DIR}/src/fruc_display_learn.h"  # §FRUC-HOSTHZ
        "${CMAKE_SOURCE_DIR}/src/gpu_load.h"  # §FRUC-HOSTHZ
        "${CMAKE_SOURCE_DIR}/src/entry_handler.cpp"
        "${CMAKE_SOURCE_DIR}/src/entry_handler.h"
        "${CMAKE_SOURCE_DIR}/src/file_handler.cpp"
        "${CMAKE_SOURCE_DIR}/src/file_handler.h"
        "${CMAKE_SOURCE_DIR}/src/media_share.cpp"
        "${CMAKE_SOURCE_DIR}/src/media_share.h"
        "${CMAKE_SOURCE_DIR}/src/media_thumb.cpp"
        "${CMAKE_SOURCE_DIR}/src/media_xcode.cpp"
        "${CMAKE_SOURCE_DIR}/src/media_xcode.h"
        "${CMAKE_SOURCE_DIR}/src/media_xcode_logic.h"
        "${CMAKE_SOURCE_DIR}/src/file_transfer.cpp"
        "${CMAKE_SOURCE_DIR}/src/file_transfer.h"
        "${CMAKE_SOURCE_DIR}/src/globals.cpp"
        "${CMAKE_SOURCE_DIR}/src/globals.h"
        "${CMAKE_SOURCE_DIR}/src/logging.cpp"
        "${CMAKE_SOURCE_DIR}/src/logging.h"
        "${CMAKE_SOURCE_DIR}/src/main.cpp"
        "${CMAKE_SOURCE_DIR}/src/main.h"
        "${CMAKE_SOURCE_DIR}/src/crypto.cpp"
        "${CMAKE_SOURCE_DIR}/src/crypto.h"
        "${CMAKE_SOURCE_DIR}/src/nvhttp.cpp"
        "${CMAKE_SOURCE_DIR}/src/nvhttp.h"
        "${CMAKE_SOURCE_DIR}/src/httpcommon.cpp"
        "${CMAKE_SOURCE_DIR}/src/httpcommon.h"
        "${CMAKE_SOURCE_DIR}/src/state_file.cpp"
        "${CMAKE_SOURCE_DIR}/src/state_file.h"
        "${CMAKE_SOURCE_DIR}/src/confighttp.cpp"
        "${CMAKE_SOURCE_DIR}/src/confighttp.h"
        "${CMAKE_SOURCE_DIR}/src/rtsp.cpp"
        "${CMAKE_SOURCE_DIR}/src/rtsp.h"
        "${CMAKE_SOURCE_DIR}/src/stream.cpp"
        "${CMAKE_SOURCE_DIR}/src/stream.h"
        "${CMAKE_SOURCE_DIR}/src/video.cpp"
        "${CMAKE_SOURCE_DIR}/src/pyrowave_encode.cpp"
        "${CMAKE_SOURCE_DIR}/src/pyrowave_encode.h"
        "${CMAKE_SOURCE_DIR}/src/video.h"
        "${CMAKE_SOURCE_DIR}/src/video_colorspace.cpp"
        "${CMAKE_SOURCE_DIR}/src/video_colorspace.h"
        "${CMAKE_SOURCE_DIR}/src/input.cpp"
        "${CMAKE_SOURCE_DIR}/src/input.h"
        "${CMAKE_SOURCE_DIR}/src/audio.cpp"
        "${CMAKE_SOURCE_DIR}/src/audio.h"
        "${CMAKE_SOURCE_DIR}/src/platform/common.h"
        "${CMAKE_SOURCE_DIR}/src/process.cpp"
        "${CMAKE_SOURCE_DIR}/src/process.h"
        "${CMAKE_SOURCE_DIR}/src/network.cpp"
        "${CMAKE_SOURCE_DIR}/src/network.h"
        "${CMAKE_SOURCE_DIR}/src/move_by_copy.h"
        "${CMAKE_SOURCE_DIR}/src/self_update.cpp"
        "${CMAKE_SOURCE_DIR}/src/logdrop.cpp"
        "${CMAKE_SOURCE_DIR}/src/logdrop.h"
        "${CMAKE_SOURCE_DIR}/src/self_update.h"
        "${CMAKE_SOURCE_DIR}/src/system_tray.cpp"
        "${CMAKE_SOURCE_DIR}/src/system_tray.h"
        # §TS-PATH：Tailscale 中繼時嘗試恢復直連（不接 stream.cpp，接線另外做）
        "${CMAKE_SOURCE_DIR}/src/tailscale_cli.h"
        "${CMAKE_SOURCE_DIR}/src/tailscale_path.cpp"
        "${CMAKE_SOURCE_DIR}/src/tailscale_path.h"
        "${CMAKE_SOURCE_DIR}/src/task_pool.h"
        "${CMAKE_SOURCE_DIR}/src/thread_pool.h"
        "${CMAKE_SOURCE_DIR}/src/thread_safe.h"
        "${CMAKE_SOURCE_DIR}/src/sync.h"
        "${CMAKE_SOURCE_DIR}/src/round_robin.h"
        "${CMAKE_SOURCE_DIR}/src/stat_trackers.h"
        "${CMAKE_SOURCE_DIR}/src/stat_trackers.cpp"
        "${CMAKE_SOURCE_DIR}/src/rswrapper.h"
        "${CMAKE_SOURCE_DIR}/src/rswrapper.c"
        # VipleStream 2.0 §VR：與平台無關的 VR 協定／session 狀態；平台部分在 vr_platform.h 後面
        "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/src/VipleVr.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_platform.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_session.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_session.cpp"
        # §VR-PADMODE：不使用 VR 手把的遊戲自動切 Xbox 手把模式
        "${CMAKE_SOURCE_DIR}/src/vr/vr_padmode_map.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_padmode.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_padmode.cpp"
        # §VR-UNIFY：VrKind 判斷（純標頭）與 Steam 商店分類 52／54 的共用快取
        "${CMAKE_SOURCE_DIR}/src/vr/vr_kind.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_storecats.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_storecats.cpp"
        # §VR-LIST-FRESH：Steam 的狀態變了就重建 app 清單（純標頭；重建本身在 process.cpp）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_list_fresh.h"
        # §VR M1b V2：IPC ABI（與 SteamVR driver／vr_probe 共用的單一來源）、bridge 平台中立介面、
        # 時鐘對映（純模組）、selftest 協調（平台無關；Linux 也編譯，平台部分走 vr_stub.cpp）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_ipc_abi.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_ipc_abi_table.h"
        # §VRDUAL-7A：編譯期 build id（產生檔在建置目錄，不進來源樹）
        "${CMAKE_SOURCE_DIR}/src/vr/viple_build_id.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_bridge.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_clock.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_clock.cpp"
        # §VR M4a R3：LATCH 相位回授的頻率鎖控制器（純模組）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_latch.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_latch.cpp"
        # §VR-LATCH-ONTIME：影像從不從虛擬 vsync 的格線上開始（純標頭）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_host_phase.h"
        # §VR-CADENCE：LATCH 樣本的相位一致性（log 的 lockR；純標頭，只是診斷）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_latch_coherence.h"
        # §VR-PREDICT：依 client 量到的姿態落後調整 SecondsFromVsyncToPhotons（純模組）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_predict.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_predict.cpp"
        # §VR-ABR-OUTAGE：VR 斷訊後把位元率拉回斷訊前的值（純函式標頭）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_abr_outage.h"
        # §VR-FENCE-LATE：VR 擷取端等 fence 的等待預算、卡死／餓死、退避、過載旗標（純邏輯標頭；Linux 也編譯）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_capture_health.h"
        # §VR-DUAL-AUTO：主機端延遲（姿態發布→編碼完成）每 10 秒一個窗口的 p95 直方圖（純邏輯標頭）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_dualgpu_latency.h"
        # §VR-CADENCE：擷取端發布快照的時機、狀態變化要印哪幾行 log（純邏輯標頭；兩個平台的擷取端都用）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_capture_publish.h"
        # §VR-RUNTIME-HEALTH：runtime 路徑（一卡一眼、Linux 全部）的擷取健康判定（純邏輯標頭）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_runtime_health.h"
        # §VR-GPU-PRIO-AUTO：依逐幀時間決定行程的 GPU 排程優先權（純邏輯標頭；只有 Windows 會用到結果）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_gpu_prio_auto.h"
        # §VR-DIRECT-KICK：host 直通落在「多一格」的時序時的判定、確認與退避（純邏輯標頭；只有 Windows 的 bridge 與單元測試用到）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_direct_kick.h"
        # §VR-RSCALE-AUTO：依量到的遊戲幀時間自動調整每款遊戲的建議算圖比例（判斷在純標頭；記憶與 session 黏著層在 .cpp）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_render_scale_auto.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_render_scale_runtime.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_render_scale.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_render_scale.cpp"
        # §VR-DIRECT-KICK：回聲年齡從擷取執行緒交到 bridge 執行緒的緩衝（只用標準函式庫；只有 Windows 的 bridge 與單元測試用到）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_echo_handoff.h"
        # §VR-CADENCE：從 driver 的 timing ring 判斷 Present 鎖不鎖得住虛擬 vsync（純邏輯標頭；Linux 也編譯）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_present_cadence.h"
        # §VR-MULTILINK：多連線（純邏輯在 _logic.h，socket／執行緒在 .cpp；Linux 也編譯）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_multilink_logic.h"
        # §VR-GAME-MV-LATE：遊戲 MV 工作逾時補送的期限／佇列純邏輯標頭（Windows、Linux 都編；背景執行緒在 stream.cpp）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_game_mv_late.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_multilink.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_multilink.cpp"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_selftest.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_selftest.cpp"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_orchestrator.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_orchestrator.cpp"
        # §VR-COMPAT：PCVR 遊戲啟動的相容性階梯（docs/specs/vr_compat_ladder.md）
        "${CMAKE_SOURCE_DIR}/src/vr/vr_compat.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_compat_health.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_compat_store.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_compat_host.h"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_compat.cpp"
        "${CMAKE_SOURCE_DIR}/src/vr/steam_appinfo.h"
        "${CMAKE_SOURCE_DIR}/src/vr/steam_appinfo.cpp"
        ${PLATFORM_TARGET_FILES})

# 可攜版不定義 SUNSHINE_ASSETS_DIR。呼叫端在沒有這個巨集時改走 portable_asset()。
# 單元測試會自己再定義一個可寫的暫存路徑，所以這裡略過不影響測試。
if(SUNSHINE_BUILD_PORTABLE AND UNIX AND NOT APPLE AND NOT FREEBSD)
    message(STATUS "SUNSHINE_BUILD_PORTABLE: not baking SUNSHINE_ASSETS_DIR (install dest ${SUNSHINE_ASSETS_DIR})")
else()
    if(NOT SUNSHINE_ASSETS_DIR_DEF)
        set(SUNSHINE_ASSETS_DIR_DEF "${SUNSHINE_ASSETS_DIR}")
    endif()
    list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_ASSETS_DIR="${SUNSHINE_ASSETS_DIR_DEF}")
endif()

list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_TRAY=${SUNSHINE_TRAY})

# Publisher metadata
list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_PUBLISHER_NAME="${SUNSHINE_PUBLISHER_NAME}")
list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_PUBLISHER_WEBSITE="${SUNSHINE_PUBLISHER_WEBSITE}")
list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_PUBLISHER_ISSUE_URL="${SUNSHINE_PUBLISHER_ISSUE_URL}")

include_directories(BEFORE "${CMAKE_SOURCE_DIR}")

# §VRDUAL-7A：viple_build_id.h 用 __has_include("viple_build_id_gen.h") 找到這份產生檔
include_directories(BEFORE "${CMAKE_BINARY_DIR}/generated")

# VipleStream §SELF-UPDATE（2026-11-20 審查 F7）：self_update.cpp 的內嵌備援腳本 kLinuxScript 與 .deb 安裝的
# helper 共用同一份來源 src_assets/linux/misc/self-update-helper.sh。建置時把它包成 C++ raw string 標頭，
# 不再手動維持兩份。只有非 Windows 會 include（Windows 的自我更新路徑不受影響）。
if(NOT WIN32)
    set(SUNSHINE_SELF_UPDATE_HELPER_SRC "${CMAKE_SOURCE_DIR}/src_assets/linux/misc/self-update-helper.sh")
    set(SUNSHINE_SELF_UPDATE_LAYOUT_SRC "${CMAKE_SOURCE_DIR}/packaging/linux/portable/layout-common.sh")
    set(SUNSHINE_SELF_UPDATE_GEN_DIR "${CMAKE_BINARY_DIR}/generated-self-update")
    # 內嵌腳本把共用佈局接在 helper 前面，寫到使用者目錄時不必再找旁邊的檔。
    file(READ "${SUNSHINE_SELF_UPDATE_LAYOUT_SRC}" SUNSHINE_SELF_UPDATE_LAYOUT_SCRIPT)
    file(READ "${SUNSHINE_SELF_UPDATE_HELPER_SRC}" SUNSHINE_SELF_UPDATE_HELPER_BODY)
    set(SUNSHINE_SELF_UPDATE_HELPER_SCRIPT "${SUNSHINE_SELF_UPDATE_LAYOUT_SCRIPT}${SUNSHINE_SELF_UPDATE_HELPER_BODY}")
    string(FIND "${SUNSHINE_SELF_UPDATE_HELPER_SCRIPT}" ")VIPLESH\"" _viple_sh_delim)
    if(NOT _viple_sh_delim EQUAL -1)
        message(FATAL_ERROR "self-update helper scripts must not contain the raw string delimiter )VIPLESH\"")
    endif()
    # helper 或共用佈局改了就重新 configure，標頭跟著更新
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${SUNSHINE_SELF_UPDATE_HELPER_SRC}"
            "${SUNSHINE_SELF_UPDATE_LAYOUT_SRC}")
    file(CONFIGURE
            OUTPUT "${SUNSHINE_SELF_UPDATE_GEN_DIR}/self_update_helper_script.h"
            CONTENT [==[// Generated by cmake/compile_definitions/common.cmake from src_assets/linux/misc/self-update-helper.sh.
// Do not edit; edit the .sh instead.
#pragma once
static constexpr const char *kViplestreamSelfUpdateHelperScript = R"VIPLESH(@SUNSHINE_SELF_UPDATE_HELPER_SCRIPT@)VIPLESH";
]==]
            @ONLY)
    include_directories(BEFORE "${SUNSHINE_SELF_UPDATE_GEN_DIR}")
endif()

include_directories(
        BEFORE
        SYSTEM
        "${CMAKE_SOURCE_DIR}/third-party"
        "${CMAKE_SOURCE_DIR}/third-party/moonlight-common-c/enet/include"
        "${CMAKE_SOURCE_DIR}/third-party/nanors"
        "${CMAKE_SOURCE_DIR}/third-party/nanors/deps/obl"
        ${OPENSSL_INCLUDE_DIR}
        ${Opus_INCLUDE_DIR}
        ${FFMPEG_INCLUDE_DIRS}
        ${Boost_INCLUDE_DIRS}  # has to be the last, or we get runtime error on macOS ffmpeg encoder
)

list(APPEND SUNSHINE_EXTERNAL_LIBRARIES
        ${MINIUPNP_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        enet
        libdisplaydevice::display_device
        nlohmann_json::nlohmann_json
        ${Opus_LIBRARY}
        ${FFMPEG_LIBRARIES}
        ${Boost_LIBRARIES}
        ${OPENSSL_LIBRARIES}
        ${PLATFORM_LIBRARIES})
