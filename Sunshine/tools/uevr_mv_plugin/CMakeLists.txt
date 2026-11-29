# ============================================================================
# CMakeLists.txt
# VipleStream §VR-GAME-MV (M-MV0) — 獨立 UEVR 動態向量擷取外掛建置設定
#
# 注意：
#   - 此 CMakeLists.txt 完全獨立，不納入 Sunshine 主專案 CMake。
#   - 透過同目錄下的 build.cmd 呼叫建置，產出 x64 Release DLL 至 repo 根目錄的
#     temp/uevr_mv_plugin/viple_uevr_mv_plugin.dll。
# ============================================================================

cmake_minimum_required(VERSION 3.20)
project(viple_uevr_mv_plugin VERSION 0.1.0 LANGUAGES C CXX)

# third_party/uevr/API.hpp 使用了 C++20 consteval，因此必須啟用 C++20
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 強制 FetchContent 的第三方庫（MinHook）以靜態連結方式建置
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static libraries for dependencies" FORCE)

include(FetchContent)
FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        v1.3.4
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(minhook)

add_library(viple_uevr_mv_plugin SHARED
    plugin_main.cpp
    ngx_minimal.h
    cs_downsample_mv_8x8.hlsl
)

# 標記 .hlsl 為 HEADER_FILE_ONLY，避免 MSBuild/VS 內建 FXC 自動以錯誤的 entry point 編譯它
# （外掛於執行時透過 D3DCompileFromFile / D3DCompile 動態編譯 cs_downsample_mv_8x8）
set_source_files_properties(cs_downsample_mv_8x8.hlsl PROPERTIES HEADER_FILE_ONLY TRUE)

target_include_directories(viple_uevr_mv_plugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/vr"
)

target_compile_definitions(viple_uevr_mv_plugin PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(viple_uevr_mv_plugin PRIVATE
        /utf-8
        /EHsc
        /W4
        /O2
        /Gy
        /Zc:inline
    )
endif()

target_link_libraries(viple_uevr_mv_plugin PRIVATE
    d3d12
    dxgi
    d3dcompiler
    advapi32
)

# 統一將輸出 DLL 放置在 CMAKE_BINARY_DIR (即 temp/uevr_mv_plugin/)
set_target_properties(viple_uevr_mv_plugin PROPERTIES
    OUTPUT_NAME "viple_uevr_mv_plugin"
    PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
)

# 建置完成後將 cs_downsample_mv_8x8.hlsl 一併複製到輸出目錄，方便與 DLL 一起部署
add_custom_command(TARGET viple_uevr_mv_plugin POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/cs_downsample_mv_8x8.hlsl"
        "${CMAKE_BINARY_DIR}/cs_downsample_mv_8x8.hlsl"
    COMMENT "Copying cs_downsample_mv_8x8.hlsl to output directory"
)

# ============================================================================
# 第二個建置目標：viple_mv_native（原生 VR + D3D11 遊戲用，輸出為 native/version.dll）
# ============================================================================
set(VIPLE_MV_NATIVE_OUT_DIR "${CMAKE_BINARY_DIR}/native")

add_library(viple_mv_native SHARED
    native_d3d11_main.cpp
    ngx_minimal.h
    cs_downsample_mv_8x8.hlsl
)

target_include_directories(viple_mv_native PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/vr"
)

target_compile_definitions(viple_mv_native PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(viple_mv_native PRIVATE
        /utf-8
        /EHsc
        /W4
        /O2
        /Gy
        /Zc:inline
    )
endif()

target_link_libraries(viple_mv_native PRIVATE
    minhook
    d3d11
    dxgi
    d3dcompiler
    advapi32
)

set_target_properties(viple_mv_native PROPERTIES
    OUTPUT_NAME "version"
    PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY "${VIPLE_MV_NATIVE_OUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY "${VIPLE_MV_NATIVE_OUT_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${VIPLE_MV_NATIVE_OUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${VIPLE_MV_NATIVE_OUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${VIPLE_MV_NATIVE_OUT_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY_RELEASE "${VIPLE_MV_NATIVE_OUT_DIR}"
)

add_custom_command(TARGET viple_mv_native POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${VIPLE_MV_NATIVE_OUT_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/cs_downsample_mv_8x8.hlsl"
        "${VIPLE_MV_NATIVE_OUT_DIR}/cs_downsample_mv_8x8.hlsl"
    COMMENT "Copying cs_downsample_mv_8x8.hlsl to native output directory"
)

# ============================================================================
# 第三個建置目標：viple_mv_native_d3d12（D3D12 遊戲用，不經 UEVR）
# 輸出為 native_d3d12/version.dll，與 D3D11 的 native/version.dll 分開，避免互相覆蓋。
# ============================================================================
set(VIPLE_MV_NATIVE_D3D12_OUT_DIR "${CMAKE_BINARY_DIR}/native_d3d12")

add_library(viple_mv_native_d3d12 SHARED
    native_d3d12_main.cpp
    palvr_submit_d3d12.cpp
    palvr_submit_d3d12.h
    mv_ngx_owner.h
    ngx_minimal.h
    cs_downsample_mv_8x8.hlsl
)

set_source_files_properties(cs_downsample_mv_8x8.hlsl PROPERTIES HEADER_FILE_ONLY TRUE)

target_include_directories(viple_mv_native_d3d12 PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/vr"
)

target_compile_definitions(viple_mv_native_d3d12 PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(viple_mv_native_d3d12 PRIVATE
        /utf-8
        /EHsc
        /W4
        /O2
        /Gy
        /Zc:inline
    )
endif()

target_link_libraries(viple_mv_native_d3d12 PRIVATE
    minhook
    d3d12
    dxgi
    d3dcompiler
    advapi32
    user32
)

set_target_properties(viple_mv_native_d3d12 PROPERTIES
    OUTPUT_NAME "version"
    PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY "${VIPLE_MV_NATIVE_D3D12_OUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY "${VIPLE_MV_NATIVE_D3D12_OUT_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${VIPLE_MV_NATIVE_D3D12_OUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${VIPLE_MV_NATIVE_D3D12_OUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${VIPLE_MV_NATIVE_D3D12_OUT_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY_RELEASE "${VIPLE_MV_NATIVE_D3D12_OUT_DIR}"
)

add_custom_command(TARGET viple_mv_native_d3d12 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${VIPLE_MV_NATIVE_D3D12_OUT_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/cs_downsample_mv_8x8.hlsl"
        "${VIPLE_MV_NATIVE_D3D12_OUT_DIR}/cs_downsample_mv_8x8.hlsl"
    COMMENT "Copying cs_downsample_mv_8x8.hlsl to native_d3d12 output directory"
)
