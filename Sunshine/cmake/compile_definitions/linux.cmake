# linux specific compile definitions

if(FREEBSD)
    add_compile_definitions(SUNSHINE_PLATFORM="freebsd")
else()
    add_compile_definitions(SUNSHINE_PLATFORM="linux")
endif()

# 可攜版跟 AppImage／Flatpak 的資源路徑、KMS 訊息互相衝突；FreeBSD 沒有這條安裝布局。
if(SUNSHINE_BUILD_PORTABLE AND (SUNSHINE_BUILD_APPIMAGE OR SUNSHINE_BUILD_FLATPAK OR FREEBSD))
    message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE cannot be combined with AppImage, Flatpak, or FreeBSD")
endif()
if(SUNSHINE_BUILD_PORTABLE)
    list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_BUILD_PORTABLE=1)
    message(STATUS "SUNSHINE_BUILD_PORTABLE: runtime assets <exe>/../share/viplestream-server")
endif()

# AppImage
if(${SUNSHINE_BUILD_APPIMAGE})
    # use relative assets path for AppImage
    string(REPLACE "${CMAKE_INSTALL_PREFIX}" ".${CMAKE_INSTALL_PREFIX}" SUNSHINE_ASSETS_DIR_DEF ${SUNSHINE_ASSETS_DIR})
endif()

# VipleStream §SELF-UPDATE (4)：自我更新的安裝 helper 放在固定路徑（root 擁有），polkit 政策檔
# （packaging/linux/*.self-update.policy.in）的 exec.path 與 self_update.cpp 都用這個路徑；
# 安裝規則在 cmake/packaging/linux.cmake。AppImage／Flatpak 不是用 .deb 更新，不裝也不定義。
# 可攜版不能把建置機的絕對路徑烤進去；P3 再補可搬移的 helper。沒定義時 self_update 走內嵌腳本。
if(NOT FREEBSD AND NOT SUNSHINE_BUILD_APPIMAGE AND NOT SUNSHINE_BUILD_FLATPAK AND NOT SUNSHINE_BUILD_PORTABLE)
    set(SUNSHINE_UPDATE_HELPER "${CMAKE_INSTALL_PREFIX}/libexec/viplestream-server/self-update")
    list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_UPDATE_HELPER="${SUNSHINE_UPDATE_HELPER}")
endif()

# cuda
set(CUDA_FOUND OFF)
if(${SUNSHINE_ENABLE_CUDA})
    include(CheckLanguage)
    check_language(CUDA)

    if(CMAKE_CUDA_COMPILER)
        set(CUDA_FOUND ON)
        enable_language(CUDA)

        message(STATUS "CUDA Compiler Version: ${CMAKE_CUDA_COMPILER_VERSION}")
        set(CMAKE_CUDA_ARCHITECTURES "")

        # https://docs.nvidia.com/cuda/archive/12.0.0/cuda-compiler-driver-nvcc/index.html
        if(CMAKE_CUDA_COMPILER_VERSION VERSION_GREATER_EQUAL 12.0)
            list(APPEND CMAKE_CUDA_ARCHITECTURES 75 80 86 87 89 90)
        else()
            message(FATAL_ERROR
                    "Sunshine requires a minimum CUDA Compiler version of 12.0.
                    Found version: ${CMAKE_CUDA_COMPILER_VERSION}"
            )
        endif()

        # https://docs.nvidia.com/cuda/archive/12.8.0/cuda-compiler-driver-nvcc/index.html
        if(CMAKE_CUDA_COMPILER_VERSION VERSION_GREATER_EQUAL 12.8)
            list(APPEND CMAKE_CUDA_ARCHITECTURES 100 101 120)
        endif()

        # https://docs.nvidia.com/cuda/archive/12.9.0/cuda-compiler-driver-nvcc/index.html
        if(CMAKE_CUDA_COMPILER_VERSION VERSION_GREATER_EQUAL 12.9)
            list(APPEND CMAKE_CUDA_ARCHITECTURES 103 121)
        endif()

        # https://docs.nvidia.com/cuda/archive/13.0.0/cuda-compiler-driver-nvcc/index.html
        if(CMAKE_CUDA_COMPILER_VERSION VERSION_GREATER_EQUAL 13.0)
            list(REMOVE_ITEM CMAKE_CUDA_ARCHITECTURES 101)
            list(APPEND CMAKE_CUDA_ARCHITECTURES 110)
        else()
            list(APPEND CMAKE_CUDA_ARCHITECTURES 50 52 53 60 61 62 70 72)
        endif()

        # sort the architectures
        list(SORT CMAKE_CUDA_ARCHITECTURES COMPARE NATURAL)

        # message(STATUS "CUDA NVCC Flags: ${CUDA_NVCC_FLAGS}")
        message(STATUS "CUDA Architectures: ${CMAKE_CUDA_ARCHITECTURES}")
    elseif(${CUDA_FAIL_ON_MISSING})
        message(FATAL_ERROR
                "CUDA not found.
                If this is intentional, set '-DSUNSHINE_ENABLE_CUDA=OFF' or '-DCUDA_FAIL_ON_MISSING=OFF'"
        )
    endif()
endif()
if(CUDA_FOUND)
    include_directories(SYSTEM "${CMAKE_SOURCE_DIR}/third-party/nvfbc")
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/cuda.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/cuda.cu"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/cuda.cpp"
            "${CMAKE_SOURCE_DIR}/third-party/nvfbc/NvFBC.h")

    add_compile_definitions(SUNSHINE_BUILD_CUDA)
endif()

# libdrm is required for both DRM (KMS) and Wayland
# §REVIEW-1213 L-BUILD：Vulkan 編碼（vulkan_encode.cpp、flat_fruc_mv_vk.cpp 的 <drm_fourcc.h>）與 portal 擷取
# （portalgrab.cpp）也要 libdrm 的標頭。以前只在 DRM 或 Wayland 開啟時才找，DRM 與 Wayland 都關掉的組合
# 會因為少了 -I/usr/include/libdrm 編譯失敗（容器實測：vulkan_encode.cpp: drm_fourcc.h: No such file）。
# Wayland 關、portal 開時 portalgrab.cpp 以前用到 wl::display_t 建不過；§REVIEW-1213 PORTAL-NOWL 已在原始碼改成
# 沒有 Wayland 就走記憶體緩衝（容器實測 DRM 開、Wayland 關、portal 開建得過）。DRM、Wayland、portal 都關的組合也已實測建得過。
if(${SUNSHINE_ENABLE_DRM} OR ${SUNSHINE_ENABLE_WAYLAND} OR ${SUNSHINE_ENABLE_VULKAN} OR ${SUNSHINE_ENABLE_PORTAL})
    find_package(LIBDRM REQUIRED)
else()
    set(LIBDRM_FOUND OFF)
endif()
if(LIBDRM_FOUND)
    include_directories(SYSTEM ${LIBDRM_INCLUDE_DIRS})
    list(APPEND PLATFORM_LIBRARIES ${LIBDRM_LIBRARIES})
endif()

# libcap
# src/platform/linux/misc.cpp 在 Linux 一律用到 libcap（重新執行自己之前保留 capability，[VIPLE-CAP]），
# 跟 KMS 開不開無關。以前只在 SUNSHINE_ENABLE_DRM 開啟時才找、才連結，關掉 DRM 就建不起來
# （沒裝標頭時編譯失敗，有裝時連結失敗）。FreeBSD 沒有那段程式，只有開 DRM 時才需要。
if(NOT FREEBSD OR ${SUNSHINE_ENABLE_DRM})
    find_package(LIBCAP REQUIRED)
else()
    set(LIBCAP_FOUND OFF)
endif()
if(LIBCAP_FOUND)
    include_directories(SYSTEM ${LIBCAP_INCLUDE_DIRS})
    list(APPEND PLATFORM_LIBRARIES ${LIBCAP_LIBRARIES})
endif()

# drm（KMS 擷取）
set(VIPLE_DRM_CAPTURE OFF)
if(${SUNSHINE_ENABLE_DRM} AND LIBDRM_FOUND AND LIBCAP_FOUND)
    set(VIPLE_DRM_CAPTURE ON)
    add_compile_definitions(SUNSHINE_BUILD_DRM)
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/drm_broker_proto.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/drm_broker.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/drm_broker.cpp"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/kmsgrab.cpp")
    list(APPEND SUNSHINE_DEFINITIONS EGL_NO_X11=1)
endif()
if(LIBCAP_FOUND)
    # libcap ≥ 2.66 的靜態庫還要 libpsx。22.04 的 2.44 沒有，pkg-config 沒列就不找。
    if(SUNSHINE_BUILD_PORTABLE)
        if(LIBCAP_LIBRARIES MATCHES "\\.a$")
            list(APPEND VIPLE_PORTABLE_STATIC_LIBS ${LIBCAP_LIBRARIES})
        else()
            message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: libcap is not static: ${LIBCAP_LIBRARIES}")
        endif()
        if("psx" IN_LIST PC_LIBCAP_STATIC_LIBRARIES)
            set(_viple_libpsx_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
            find_library(VIPLE_LIBPSX_A NAMES psx
                    HINTS ${PC_LIBCAP_LIBRARY_DIRS} ${PC_LIBCAP_LIBDIR})
            set(CMAKE_FIND_LIBRARY_SUFFIXES ${_viple_libpsx_suffixes})
            if(VIPLE_LIBPSX_A)
                list(APPEND PLATFORM_LIBRARIES ${VIPLE_LIBPSX_A})
                list(APPEND VIPLE_PORTABLE_STATIC_LIBS ${VIPLE_LIBPSX_A})
                message(STATUS "SUNSHINE_BUILD_PORTABLE: libpsx ${VIPLE_LIBPSX_A}")
            else()
                message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: libcap needs libpsx but libpsx.a was not found")
            endif()
        endif()
    endif()
endif()

# §N.7 — file picker stub for Linux tray "Send file to client".  Real
# zenity subprocess impl pending; stub returns nullopt to allow link.
list(APPEND PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/platform/linux/fs_picker.cpp")
# §FRUC-HOSTHZ：兩倍補幀場次的顯示卡餘裕學習（Windows 與 Linux 共用實作，平台各自量使用率）
list(APPEND PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/fruc_display_learn.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/gpu_load.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/gpu_load_logic.h")

# VipleStream 2.0 §VR：macOS 仍走 stub。Linux（不是 FreeBSD）接上 VXR1 擷取與 CUDA NVENC。
list(APPEND PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_stub.cpp"
        "${CMAKE_SOURCE_DIR}/src/vr/vr_mic_stub.cpp"  # §VR-MIC：只有 Windows 有虛擬麥克風
        "${CMAKE_SOURCE_DIR}/src/vr/vr_scene_focus_stub.cpp")  # §VR-FOCUS

if(NOT FREEBSD)
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/nvenc_cuda.cpp"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/nvenc_cuda_flat.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/nvenc_cuda_flat.cpp"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_linux_capture.cpp"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_linux_ipc.cpp"  # §VR-IPC：abstract 控制 socket＋memfd
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_linux_guard.cpp"  # §VR-GUARD：場次期間切換 OpenXR／OpenVR／layer 設定檔
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_gpu_probe.cpp"  # §VR-DUALGPU：NVML 看雙卡條件
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_linux_steam.cpp"  # §VR-LINUX-STEAM：Steam 收藏庫掃描（VR App 清單）
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_linux_game.cpp"  # §VR-LINUX-GAME：Steam 開遊戲、結束遊戲行程
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_linux_hotspot.cpp"  # §HOTSPOT-LINUX：NetworkManager 加入頭盔熱點
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vr_linux_nl80211.h"  # §HOTSPOT-5G-FALLBACK：查網卡能不能用熱點的 6 GHz 頻道
            "${CMAKE_SOURCE_DIR}/src/platform/linux/keep_awake.h"  # §MEDIA-AWAKE／§STREAM-AWAKE：D-Bus 擋閒置睡眠
            "${CMAKE_SOURCE_DIR}/src/platform/linux/keep_awake.cpp"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/display_linux_vr.cpp"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/linux_vr_pose.cpp")

    find_program(VIPLE_VR_CLANG NAMES clang)
    if(NOT VIPLE_VR_CLANG)
        # 正式 release 的 Linux 建置容器不一定有 clang。不建 PTX target；
        # 執行期找不到 vr_bgra_to_nv12.ptx 時 pcvr_available() 不會宣告 PCVR。
        message(WARNING "clang not found; skipping vr_bgra_to_nv12.ptx (Linux VR capture stays unavailable)")
    else()
        set(VIPLE_VR_PTX "${CMAKE_BINARY_DIR}/vr_bgra_to_nv12.ptx")
        add_custom_command(
                OUTPUT "${VIPLE_VR_PTX}"
                # -O2 必開。沒開時 clang 不內聯 device 函式，還會把參數吐到 local memory；
                # 3840x1920 縮到 1920x960 會從約 0.2 ms 變成約 8 ms。
                # PTX 版本要寫明（7.8，跟 windows.cmake 一樣；驅動 520 起支援，VR 用的 NVENC SDK 13 本來就要更新的驅動）：
                # 建置機沒裝 CUDA 時，clang 22 會自己挑 4.2 版，sm_75 不支援，編不過；21 與 23 挑 6.3。
                COMMAND ${VIPLE_VR_CLANG} -O2 -x cuda --cuda-device-only -nocudainc -nocudalib --cuda-gpu-arch=sm_75
                        -Xclang -target-feature -Xclang +ptx78 -S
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

    # §VR-PKG（2026-12-07）：Steam 開的 VR 遊戲要用的 OpenXR runtime、xrizer（OpenVR→OpenXR）與一卡一眼 layer。
    # 建到 ${CMAKE_BINARY_DIR}/vr/（開發建置的執行檔從旁邊的 vr/ 找），安裝到 lib/viplestream/vr/（cmake/packaging/linux.cmake）；
    # VR 場次開始時 server 再部署到使用者家目錄（src/platform/linux/vr_linux_guard.h）。缺建置工具就跳過並警告：
    # 少了這些檔，server 照常運作，只是 Steam 開的遊戲接不上 VR 場次。
    set(VIPLE_VR_PKG_DIR "${CMAKE_BINARY_DIR}/vr")
    find_program(VIPLE_VR_GLSLC NAMES glslc glslangValidator)  # 只有 glslangValidator 時 runtime/build.sh 會改用它
    find_program(VIPLE_VR_PYTHON3 NAMES python3)
    find_program(VIPLE_VR_BASH NAMES bash)
    find_path(VIPLE_VR_OPENXR_INC NAMES openxr/openxr.h)
    find_file(VIPLE_VR_VKXML NAMES vk.xml PATHS /usr/share/vulkan/registry NO_DEFAULT_PATH)
    set(_viple_vr_pkg_outputs "")
    if(VIPLE_VR_BASH AND VIPLE_VR_GLSLC AND VIPLE_VR_OPENXR_INC)
        file(GLOB _viple_rt_src LIST_DIRECTORIES false CONFIGURE_DEPENDS
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/runtime/*"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/common/*")
        add_custom_command(
                OUTPUT "${VIPLE_VR_PKG_DIR}/libviple_openxr.so"
                COMMAND "${VIPLE_VR_BASH}" "${CMAKE_SOURCE_DIR}/tools/linux_vr/runtime/build.sh" "${CMAKE_BINARY_DIR}/vr_build/runtime"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${VIPLE_VR_PKG_DIR}"
                COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_BINARY_DIR}/vr_build/runtime/libviple_openxr.so" "${VIPLE_VR_PKG_DIR}/"
                DEPENDS ${_viple_rt_src}
                COMMENT "Building the VipleStream OpenXR runtime (libviple_openxr.so)"
                VERBATIM)
        list(APPEND _viple_vr_pkg_outputs "${VIPLE_VR_PKG_DIR}/libviple_openxr.so")
    else()
        message(WARNING "§VR-PKG: glslc or OpenXR headers not found; libviple_openxr.so is not built (Steam-launched VR games cannot reach the server)")
    endif()
    if(VIPLE_VR_BASH AND VIPLE_VR_PYTHON3 AND VIPLE_VR_VKXML)
        file(GLOB_RECURSE _viple_layer_src LIST_DIRECTORIES false CONFIGURE_DEPENDS
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/*.cpp"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/*.inc"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/*.h"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/gen/*"
                "${CMAKE_SOURCE_DIR}/tools/linux_vr/common/*")
        add_custom_command(
                OUTPUT "${VIPLE_VR_PKG_DIR}/libVkLayer_viple_dualgpu.so"
                COMMAND "${VIPLE_VR_BASH}" "${CMAKE_SOURCE_DIR}/tools/linux_vr/dualgpu/build.sh" "${CMAKE_BINARY_DIR}/vr_build/dualgpu"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${VIPLE_VR_PKG_DIR}"
                COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_BINARY_DIR}/vr_build/dualgpu/libVkLayer_viple_dualgpu.so" "${VIPLE_VR_PKG_DIR}/"
                DEPENDS ${_viple_layer_src}
                COMMENT "Building the VipleStream dual-GPU Vulkan layer (libVkLayer_viple_dualgpu.so)"
                VERBATIM)
        list(APPEND _viple_vr_pkg_outputs "${VIPLE_VR_PKG_DIR}/libVkLayer_viple_dualgpu.so")
    else()
        message(WARNING "§VR-PKG: python3 or /usr/share/vulkan/registry/vk.xml not found; the dual-GPU layer is not built (one GPU per eye unavailable)")
    endif()

    # xrizer（GPL-3.0；授權全文與原始碼位置一起放進 vr/xrizer/）：優先用 tools/xrizer/build_viple_xrizer.sh 建在
    # <build>/xrizer 的版本（上游 v0.6 加我們的 patch）；沒有才用上游發佈檔，版本與 sha256 固定。
    # 離線建置時可用 -DVIPLE_XRIZER_ZIP=<已下載的 zip> 指定，同樣核對 sha256。
    set(VIPLE_XRIZER_VERSION "v0.6")
    set(VIPLE_XRIZER_SHA256 "9b2105433e48a20f789e20a14113dbd98650afd116bd232419725a4438dd2149")
    set(VIPLE_XRIZER_URL "https://github.com/Supreeeme/xrizer/releases/download/${VIPLE_XRIZER_VERSION}/xrizer-${VIPLE_XRIZER_VERSION}.zip")
    set(VIPLE_XRIZER_ZIP "" CACHE FILEPATH "Pre-downloaded xrizer release zip (offline builds)")
    set(_viple_xrizer_zip "${CMAKE_BINARY_DIR}/_deps/xrizer-${VIPLE_XRIZER_VERSION}.zip")
    set(_viple_xrizer_built "${CMAKE_BINARY_DIR}/xrizer")
    if(EXISTS "${_viple_xrizer_built}/VERSION" AND EXISTS "${_viple_xrizer_built}/bin/linux64/vrclient.so")
        set(_viple_xrizer_use_built ON)
    else()
        set(_viple_xrizer_use_built OFF)
    endif()
    if(_viple_xrizer_use_built)
        set(_viple_xrizer_zip "")
    elseif(VIPLE_XRIZER_ZIP)
        set(_viple_xrizer_zip "${VIPLE_XRIZER_ZIP}")
    elseif(NOT EXISTS "${_viple_xrizer_zip}")
        file(DOWNLOAD "${VIPLE_XRIZER_URL}" "${_viple_xrizer_zip}" STATUS _viple_xrizer_dl)
        list(GET _viple_xrizer_dl 0 _viple_xrizer_rc)
        if(NOT _viple_xrizer_rc EQUAL 0)
            file(REMOVE "${_viple_xrizer_zip}")
        endif()
    endif()
    set(_viple_xrizer_ok OFF)
    if(EXISTS "${_viple_xrizer_zip}")
        file(SHA256 "${_viple_xrizer_zip}" _viple_xrizer_got)
        if(_viple_xrizer_got STREQUAL VIPLE_XRIZER_SHA256)
            set(_viple_xrizer_ok ON)
        else()
            message(WARNING "§VR-PKG: xrizer zip sha256 mismatch (${_viple_xrizer_got}); not packaging xrizer")
        endif()
    endif()
    if(_viple_xrizer_use_built)
        file(READ "${_viple_xrizer_built}/VERSION" _viple_xrizer_built_version)
        string(STRIP "${_viple_xrizer_built_version}" _viple_xrizer_built_version)
        message(STATUS "§VR-PKG: using our xrizer build ${_viple_xrizer_built_version}")
        file(REMOVE_RECURSE "${VIPLE_VR_PKG_DIR}/xrizer")
        file(COPY "${_viple_xrizer_built}/bin" "${_viple_xrizer_built}/viple-xrizer.patch" DESTINATION "${VIPLE_VR_PKG_DIR}/xrizer")
        file(COPY "${CMAKE_SOURCE_DIR}/LICENSE" DESTINATION "${VIPLE_VR_PKG_DIR}/xrizer")
        file(WRITE "${VIPLE_VR_PKG_DIR}/xrizer/SOURCE.txt"
                "xrizer ${_viple_xrizer_built_version} - OpenVR to OpenXR translation layer\n"
                "License: GPL-3.0 (full text in LICENSE)\n"
                "Upstream project: https://github.com/Supreeeme/xrizer\n"
                "Modified by VipleStream: the source of ${VIPLE_XRIZER_VERSION} (https://github.com/Supreeeme/xrizer/tree/${VIPLE_XRIZER_VERSION})\n"
                "with viple-xrizer.patch from this directory applied.\n"
                "Build script: https://github.com/finaltwinsen/VipleStream/tree/main/Sunshine/tools/xrizer\n"
                "Third-party Rust crates and the OpenXR loader bundled in vrclient.so: see dependencies.zip in the upstream ${VIPLE_XRIZER_VERSION} release.\n")
    elseif(_viple_xrizer_ok)
        set(_viple_xrizer_tmp "${CMAKE_BINARY_DIR}/_deps/xrizer-extract")
        file(REMOVE_RECURSE "${_viple_xrizer_tmp}" "${VIPLE_VR_PKG_DIR}/xrizer")
        file(ARCHIVE_EXTRACT INPUT "${_viple_xrizer_zip}" DESTINATION "${_viple_xrizer_tmp}")
        file(COPY "${_viple_xrizer_tmp}/xrizer-${VIPLE_XRIZER_VERSION}/" DESTINATION "${VIPLE_VR_PKG_DIR}/xrizer")
        # 上游發佈檔沒附授權文字：補 GPL-3.0 全文（和 server 同一份）與原始碼位置
        file(COPY "${CMAKE_SOURCE_DIR}/LICENSE" DESTINATION "${VIPLE_VR_PKG_DIR}/xrizer")
        file(WRITE "${VIPLE_VR_PKG_DIR}/xrizer/SOURCE.txt"
                "xrizer ${VIPLE_XRIZER_VERSION} - OpenVR to OpenXR translation layer\n"
                "License: GPL-3.0 (full text in LICENSE)\n"
                "Upstream project: https://github.com/Supreeeme/xrizer\n"
                "Source code for this exact build: https://github.com/Supreeeme/xrizer/tree/${VIPLE_XRIZER_VERSION}\n"
                "Binary taken unmodified from: ${VIPLE_XRIZER_URL}\n"
                "sha256 of that release archive: ${VIPLE_XRIZER_SHA256}\n"
                "Third-party Rust crates and the OpenXR loader bundled in vrclient.so: see dependencies.zip in the same upstream release.\n")
    else()
        message(WARNING "§VR-PKG: xrizer ${VIPLE_XRIZER_VERSION} not available (download failed or sha256 mismatch); OpenVR games launched by Steam cannot reach the server")
    endif()

    if(_viple_vr_pkg_outputs)
        add_custom_target(viple_vr_pkg ALL DEPENDS ${_viple_vr_pkg_outputs})
        set(SUNSHINE_TARGET_DEPENDENCIES ${SUNSHINE_TARGET_DEPENDENCIES} viple_vr_pkg)
    endif()
endif()

# evdev
include(dependencies/libevdev_Sunshine)
if(SUNSHINE_BUILD_PORTABLE)
    if(EVDEV_LIBRARY MATCHES "\\.a$")
        list(APPEND VIPLE_PORTABLE_STATIC_LIBS "${EVDEV_LIBRARY}")
    else()
        message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: libevdev is not static: ${EVDEV_LIBRARY}")
    endif()
endif()

# vaapi
if(${SUNSHINE_ENABLE_VAAPI})
    find_package(Libva REQUIRED)
else()
    set(LIBVA_FOUND OFF)
endif()
if(LIBVA_FOUND)
    add_compile_definitions(SUNSHINE_BUILD_VAAPI)
    include_directories(SYSTEM ${LIBVA_INCLUDE_DIR})
    list(APPEND PLATFORM_LIBRARIES ${LIBVA_LIBRARIES} ${LIBVA_DRM_LIBRARIES})
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vaapi.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vaapi.cpp")
endif()

# vulkan video encoding (via FFmpeg)
if(${SUNSHINE_ENABLE_VULKAN})
    # use Vulkan headers from build-deps submodule (system headers may be too old, e.g. Ubuntu 22.04)
    set(VULKAN_HEADERS_DIR "${CMAKE_SOURCE_DIR}/third-party/build-deps/third-party/FFmpeg/Vulkan-Headers/include")
    if(NOT EXISTS "${VULKAN_HEADERS_DIR}/vulkan/vulkan.h")
        message(FATAL_ERROR "Vulkan headers not found in build-deps submodule")
    endif()

    find_library(VULKAN_LIBRARY NAMES vulkan vulkan-1)
    if(NOT VULKAN_LIBRARY)
        message(FATAL_ERROR "libvulkan not found")
    endif()

    # prefer glslc, fall back to glslangValidator
    find_program(GLSLC_EXECUTABLE glslc)
    if(NOT GLSLC_EXECUTABLE)
        find_program(GLSLANG_EXECUTABLE glslangValidator)
    endif()
    if(NOT GLSLC_EXECUTABLE AND NOT GLSLANG_EXECUTABLE)
        message(FATAL_ERROR "Vulkan shader compiler not found (need glslc or glslangValidator)")
    endif()

    list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_BUILD_VULKAN=1)
    include_directories(SYSTEM ${VULKAN_HEADERS_DIR})
    list(APPEND PLATFORM_LIBRARIES ${VULKAN_LIBRARY})
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vulkan_encode.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/vulkan_encode.cpp"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/flat_fruc_mv_vk.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/flat_fruc_mv_vk.cpp"
            "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_budget.h"
            "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_dual.h"
            "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_codec.h"
            "${CMAKE_SOURCE_DIR}/src/vr/vr_mv_codec.cpp"
            "${CMAKE_SOURCE_DIR}/third-party/lz4/lz4.h"
            "${CMAKE_SOURCE_DIR}/third-party/lz4/lz4.c")

    # compile GLSL -> SPIR-V -> C include at build time
    # flat_mv_* 不加 -O：六支 shader 的 push constant 布局必須逐欄相同，spirv-opt 會刪掉沒讀到的成員。
    set(VULKAN_SHADER_DIR "${CMAKE_BINARY_DIR}/generated-src/shaders")
    file(MAKE_DIRECTORY "${VULKAN_SHADER_DIR}")
    set(VULKAN_SHADER_NAMES
            rgb2yuv
            flat_mv_luma
            flat_mv_down
            flat_mv_search
            flat_mv_refine
            flat_mv_final
            flat_mv_pack)
    set(VULKAN_SHADER_INCS "")
    foreach(_vk_shader IN LISTS VULKAN_SHADER_NAMES)
        set(_vk_src "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/assets/shaders/vulkan/${_vk_shader}.comp")
        set(_vk_spv "${VULKAN_SHADER_DIR}/${_vk_shader}.spv")
        set(_vk_inc "${VULKAN_SHADER_DIR}/${_vk_shader}.spv.inc")
        set(_vk_opt "")
        set(_vk_deps "${_vk_src}")
        # flat_mv_* 不加 -O（見上）
        if(_vk_shader STREQUAL "rgb2yuv" AND GLSLC_EXECUTABLE)
            set(_vk_opt "-O")
        endif()
        if(GLSLC_EXECUTABLE)
            add_custom_command(
                    OUTPUT "${_vk_spv}"
                    COMMAND ${GLSLC_EXECUTABLE} ${_vk_opt} -I "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/assets/shaders/vulkan" "${_vk_src}" -o "${_vk_spv}"
                    DEPENDS ${_vk_deps}
                    COMMENT "Compiling Vulkan shader ${_vk_shader}.comp (glslc)"
                    VERBATIM)
        else()
            add_custom_command(
                    OUTPUT "${_vk_spv}"
                    COMMAND ${GLSLANG_EXECUTABLE} -V "-I${SUNSHINE_SOURCE_ASSETS_DIR}/linux/assets/shaders/vulkan" -o "${_vk_spv}" "${_vk_src}"
                    DEPENDS ${_vk_deps}
                    COMMENT "Compiling Vulkan shader ${_vk_shader}.comp (glslangValidator)"
                    VERBATIM)
        endif()
        add_custom_command(
                OUTPUT "${_vk_inc}"
                COMMAND ${CMAKE_COMMAND} -DSPV_FILE=${_vk_spv} -DOUT_FILE=${_vk_inc}
                    -P "${CMAKE_SOURCE_DIR}/cmake/scripts/binary_to_c.cmake"
                DEPENDS "${_vk_spv}"
                COMMENT "Generating C include from ${_vk_shader}.spv"
                VERBATIM)
        list(APPEND VULKAN_SHADER_INCS "${_vk_inc}")
    endforeach()

    add_custom_target(vulkan_shaders
            DEPENDS ${VULKAN_SHADER_INCS}
            COMMENT "Vulkan shader compilation")
    include_directories(${CMAKE_BINARY_DIR}/generated-src)
    set(SUNSHINE_TARGET_DEPENDENCIES ${SUNSHINE_TARGET_DEPENDENCIES} vulkan_shaders)
endif()

# wayland
if(${SUNSHINE_ENABLE_WAYLAND})
    find_package(Wayland REQUIRED)
else()
    set(WAYLAND_FOUND OFF)
endif()
if(WAYLAND_FOUND)
    add_compile_definitions(SUNSHINE_BUILD_WAYLAND)

    if(NOT SUNSHINE_SYSTEM_WAYLAND_PROTOCOLS)
        set(WAYLAND_PROTOCOLS_DIR "${CMAKE_SOURCE_DIR}/third-party/wayland-protocols")
    else()
        pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
        pkg_check_modules(WAYLAND_PROTOCOLS wayland-protocols REQUIRED)
    endif()

    GEN_WAYLAND("${WAYLAND_PROTOCOLS_DIR}" "unstable/xdg-output" xdg-output-unstable-v1)
    GEN_WAYLAND("${WAYLAND_PROTOCOLS_DIR}" "unstable/linux-dmabuf" linux-dmabuf-unstable-v1)
    GEN_WAYLAND("${CMAKE_SOURCE_DIR}/third-party/wlr-protocols" "unstable" wlr-screencopy-unstable-v1)

    include_directories(
            SYSTEM
            ${WAYLAND_INCLUDE_DIRS}
            ${CMAKE_BINARY_DIR}/generated-src
    )

    list(APPEND PLATFORM_LIBRARIES ${WAYLAND_LIBRARIES} gbm)
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/wlgrab.cpp"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/wayland.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/wayland.cpp")
endif()

# x11
if(${SUNSHINE_ENABLE_X11})
    find_package(X11 REQUIRED)
else()
    set(X11_FOUND OFF)
endif()
if(X11_FOUND)
    add_compile_definitions(SUNSHINE_BUILD_X11)
    include_directories(SYSTEM ${X11_INCLUDE_DIR})
    list(APPEND PLATFORM_LIBRARIES ${X11_LIBRARIES})
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/x11grab.h"
            "${CMAKE_SOURCE_DIR}/src/platform/linux/x11grab.cpp")
endif()

# GIO
pkg_check_modules(GIO gio-2.0 gio-unix-2.0 REQUIRED)
if(GIO_FOUND)
    include_directories(SYSTEM ${GIO_INCLUDE_DIRS})
    list(APPEND PLATFORM_LIBRARIES ${GIO_LIBRARIES})
endif()

# XDG portal
if(${SUNSHINE_ENABLE_PORTAL})
    pkg_check_modules(PIPEWIRE libpipewire-0.3 REQUIRED)
else()
    set(PIPEWIRE_FOUND OFF)
endif()

if(PIPEWIRE_FOUND AND GIO_FOUND)
    add_compile_definitions(SUNSHINE_BUILD_PORTAL)
    include_directories(SYSTEM ${PIPEWIRE_INCLUDE_DIRS})
    list(APPEND PLATFORM_LIBRARIES ${PIPEWIRE_LIBRARIES})
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/portalgrab.cpp")

    # §LINUX-VDISP：KDE Plasma（KWin）的虛擬螢幕，經 PipeWire 交給 portalgrab 的擷取路徑
    if(WAYLAND_FOUND)
        GEN_WAYLAND("${CMAKE_SOURCE_DIR}/third-party" "kde-protocols" zkde-screencast-unstable-v1)
        add_compile_definitions(SUNSHINE_BUILD_KWIN_VDISPLAY)
        list(APPEND PLATFORM_TARGET_FILES
                "${CMAKE_SOURCE_DIR}/src/platform/linux/kwin_vdisplay.h"
                "${CMAKE_SOURCE_DIR}/src/platform/linux/kwin_vdisplay.cpp"
                "${CMAKE_SOURCE_DIR}/src/platform/linux/kwin_vdisplay_logic.h"
                "${CMAKE_SOURCE_DIR}/src/platform/linux/kwin_vdisplay_logic.cpp")
    endif()
endif()

if(NOT ${CUDA_FOUND}
        AND NOT ${WAYLAND_FOUND}
        AND NOT ${X11_FOUND}
        AND NOT ${PIPEWIRE_FOUND}
        AND NOT ${VIPLE_DRM_CAPTURE}
        AND NOT ${LIBVA_FOUND})
    message(FATAL_ERROR "Couldn't find either cuda, libva, pipewire, wayland, x11, or (libdrm and libcap)")
endif()

# tray icon
# 可攜版不連結 GTK／ayatana／libnotify，改由 src/platform/linux/tray_dlopen.cpp 在執行期 dlopen。
# 建置機不必裝那些開發套件；找不到函式庫時托盤停用，伺服器照常。非可攜版仍編 third-party/tray。
if(SUNSHINE_BUILD_PORTABLE)
    set(SUNSHINE_TRAY_PREFIX "${PROJECT_FQDN}")
    list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_TRAY_PREFIX="${SUNSHINE_TRAY_PREFIX}")
    list(APPEND PLATFORM_TARGET_FILES "${CMAKE_SOURCE_DIR}/src/platform/linux/tray_dlopen.cpp")
    message(STATUS "SUNSHINE_BUILD_PORTABLE: tray via dlopen (gtk/ayatana/libnotify not linked)")
elseif(${SUNSHINE_ENABLE_TRAY})
    pkg_check_modules(APPINDICATOR ayatana-appindicator3-0.1)
    if(APPINDICATOR_FOUND)
        list(APPEND SUNSHINE_DEFINITIONS TRAY_AYATANA_APPINDICATOR=1)
    else()
        pkg_check_modules(APPINDICATOR appindicator3-0.1)
        if(APPINDICATOR_FOUND)
            list(APPEND SUNSHINE_DEFINITIONS TRAY_LEGACY_APPINDICATOR=1)
        endif ()
    endif()
    pkg_check_modules(LIBNOTIFY libnotify)
    if(NOT APPINDICATOR_FOUND OR NOT LIBNOTIFY_FOUND)
        message(STATUS "APPINDICATOR_FOUND: ${APPINDICATOR_FOUND}")
        message(STATUS "LIBNOTIFY_FOUND: ${LIBNOTIFY_FOUND}")
        message(FATAL_ERROR "Couldn't find either appindicator or libnotify")
    else()
        include_directories(SYSTEM ${APPINDICATOR_INCLUDE_DIRS} ${LIBNOTIFY_INCLUDE_DIRS})
        link_directories(${APPINDICATOR_LIBRARY_DIRS} ${LIBNOTIFY_LIBRARY_DIRS})

        list(APPEND PLATFORM_TARGET_FILES "${CMAKE_SOURCE_DIR}/third-party/tray/src/tray_linux.c")
        list(APPEND SUNSHINE_EXTERNAL_LIBRARIES ${APPINDICATOR_LIBRARIES} ${LIBNOTIFY_LIBRARIES})
    endif()

    set(SUNSHINE_TRAY_PREFIX "${PROJECT_FQDN}")
    list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_TRAY_PREFIX="${SUNSHINE_TRAY_PREFIX}")
else()
    set(SUNSHINE_TRAY 0)
    message(STATUS "Tray icon disabled")
endif()

# These need to be set before adding the inputtino subdirectory in order for them to be picked up
set(LIBEVDEV_CUSTOM_INCLUDE_DIR "${EVDEV_INCLUDE_DIR}")
set(LIBEVDEV_CUSTOM_LIBRARY "${EVDEV_LIBRARY}")
if(FREEBSD)
    set(USE_UHID OFF)
endif()

add_subdirectory("${CMAKE_SOURCE_DIR}/third-party/inputtino")

# §INPUTTINO-REPRESS：inputtino 有一條執行緒每 50 ms 把按著的鍵再按一次，跟按下／放開之間沒有互斥：剛好排在「放開」後面的那一下會讓鍵
# 一直按著。核心對已經按著的鍵再收到按下一律忽略（input.c 只在狀態改變時才往上送），重送本來就沒有作用，所以直接拿掉。
# 子模組不改，用改過的那一份來編；上游改寫這一段時設定會停下來，要回來重看還需不需要。
set(_viple_kb_in "${CMAKE_SOURCE_DIR}/third-party/inputtino/src/uinput/keyboard.cpp")
set(_viple_kb_out "${CMAKE_CURRENT_BINARY_DIR}/viple_inputtino_keyboard.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_viple_kb_in}")
file(READ "${_viple_kb_in}" _viple_kb)
string(REPLACE "for (auto key : state->cur_press_keys) {" "if (false) { short key = 0;" _viple_kb_new "${_viple_kb}")
if(_viple_kb_new STREQUAL _viple_kb)
    message(FATAL_ERROR "inputtino keyboard.cpp changed; review INPUTTINO-REPRESS in linux.cmake")
endif()
set(_viple_kb_old "")
if(EXISTS "${_viple_kb_out}")
    file(READ "${_viple_kb_out}" _viple_kb_old)
endif()
if(NOT _viple_kb_old STREQUAL _viple_kb_new)
    file(WRITE "${_viple_kb_out}" "${_viple_kb_new}")
endif()
get_target_property(_viple_inputtino_src libinputtino SOURCES)
list(TRANSFORM _viple_inputtino_src REPLACE "^.*src/uinput/keyboard\\.cpp$" "${_viple_kb_out}")
if(NOT _viple_kb_out IN_LIST _viple_inputtino_src)
    message(FATAL_ERROR "inputtino no longer lists src/uinput/keyboard.cpp; review INPUTTINO-REPRESS in linux.cmake")
endif()
set_target_properties(libinputtino PROPERTIES SOURCES "${_viple_inputtino_src}")

list(APPEND SUNSHINE_EXTERNAL_LIBRARIES inputtino::libinputtino)
file(GLOB_RECURSE INPUTTINO_SOURCES
        ${CMAKE_SOURCE_DIR}/src/platform/linux/input/inputtino*.h
        ${CMAKE_SOURCE_DIR}/src/platform/linux/input/inputtino*.cpp)
list(APPEND PLATFORM_TARGET_FILES ${INPUTTINO_SOURCES})

# build libevdev before the libinputtino target
if(EXTERNAL_PROJECT_LIBEVDEV_USED)
    add_dependencies(libinputtino libevdev)
endif()

# AppImage and Flatpak
if (${SUNSHINE_BUILD_APPIMAGE})
    list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_BUILD_APPIMAGE=1)
endif ()
if (${SUNSHINE_BUILD_FLATPAK})
    list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_BUILD_FLATPAK=1)
endif ()

list(APPEND PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/platform/linux/publish.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/graphics.h"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/graphics.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/misc.h"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/misc.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/display_wake.h"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/display_wake.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/linux/audio.cpp")
if(SUNSHINE_BUILD_PORTABLE)
    list(APPEND PLATFORM_TARGET_FILES
            "${CMAKE_SOURCE_DIR}/src/platform/linux/portable.cpp")
endif()

list(APPEND PLATFORM_LIBRARIES
        dl
        pulse
        pulse-simple)

list(APPEND SUNSHINE_EXTERNAL_LIBRARIES glad)
