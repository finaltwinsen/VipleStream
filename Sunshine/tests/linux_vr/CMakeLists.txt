cmake_minimum_required(VERSION 3.16)
project(viple_linux_vr_p1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(GTest REQUIRED)
find_package(Threads REQUIRED)

set(SUNSHINE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(VIPLE_VR_PTX ${CMAKE_CURRENT_BINARY_DIR}/bgra_to_nv12.ptx)

# 整合測試的外部程式。預設空：空的話執行檔印出指定方式並跳過，不把這次測試算失敗。
set(VIPLE_SYNTH "" CACHE STRING "viple_synth 執行檔。空的就跳過整合測試。")
set(VIPLE_XR_RUNTIME_A "" CACHE STRING "第一個 OpenXR runtime JSON。空的就跳過整合測試。")
set(VIPLE_XR_RUNTIME_B "" CACHE STRING "備援 OpenXR runtime JSON。空的就跳過整合測試。")

add_custom_command(
  OUTPUT ${VIPLE_VR_PTX}
  COMMAND clang -O2 -x cuda --cuda-device-only -nocudainc -nocudalib --cuda-gpu-arch=sm_75 -S -o ${VIPLE_VR_PTX} ${SUNSHINE_ROOT}/src/platform/linux/vr_bgra_to_nv12.cu
  DEPENDS ${SUNSHINE_ROOT}/src/platform/linux/vr_bgra_to_nv12.cu ${SUNSHINE_ROOT}/src/platform/linux/vr_nv12_color.h
  VERBATIM
)
add_custom_target(viple_vr_ptx DEPENDS ${VIPLE_VR_PTX})

add_library(viple_linux_vr STATIC
  ${SUNSHINE_ROOT}/src/platform/linux/vr_linux_capture.cpp
  ${SUNSHINE_ROOT}/src/platform/linux/vr_linux_ipc.cpp
  ${SUNSHINE_ROOT}/src/platform/linux/nvenc_cuda.cpp
)
target_compile_definitions(viple_linux_vr PUBLIC VIPLE_VR_LINUX_STANDALONE)
target_include_directories(viple_linux_vr PUBLIC
  ${SUNSHINE_ROOT}
  ${SUNSHINE_ROOT}/third-party/nv-codec-headers/include
)
target_compile_options(viple_linux_vr PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(viple_linux_vr PUBLIC dl Threads::Threads)

add_executable(viple_linux_vr_tests
  test_proto.cpp
  test_slots.cpp
  test_nvenc_params.cpp
  test_dual.cpp
  test_color_range.cpp
  test_ipc.cpp
)
target_include_directories(viple_linux_vr_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/linux_vr/runtime)
target_compile_options(viple_linux_vr_tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(viple_linux_vr_tests PRIVATE viple_linux_vr GTest::gtest_main)

add_executable(viple_vr_linux_it it_main.cpp)
target_compile_definitions(viple_vr_linux_it PRIVATE
  "VIPLE_VR_PTX_DEFAULT=\"${VIPLE_VR_PTX}\""
  "VIPLE_SYNTH_DEFAULT=\"${VIPLE_SYNTH}\""
  "VIPLE_XR_RUNTIME_A_DEFAULT=\"${VIPLE_XR_RUNTIME_A}\""
  "VIPLE_XR_RUNTIME_B_DEFAULT=\"${VIPLE_XR_RUNTIME_B}\""
)
target_compile_options(viple_vr_linux_it PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(viple_vr_linux_it PRIVATE viple_linux_vr)
add_dependencies(viple_vr_linux_it viple_vr_ptx)

enable_testing()
add_test(NAME linux_vr COMMAND viple_linux_vr_tests)
