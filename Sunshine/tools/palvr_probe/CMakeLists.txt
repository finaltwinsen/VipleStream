cmake_minimum_required(VERSION 3.20)
project(palvr_probe LANGUAGES CXX)

add_executable(palvr_probe palvr_probe.cpp)
target_compile_features(palvr_probe PRIVATE cxx_std_20)
target_include_directories(palvr_probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../src/vr")

if(MSVC)
  target_compile_options(palvr_probe PRIVATE /W4 /EHsc /utf-8)
endif()

target_link_libraries(palvr_probe PRIVATE d3d11 d3d12 dxgi dxguid wtsapi32 ole32)
