cmake_minimum_required(VERSION 3.16)
project(viple_linux_vdisplay LANGUAGES CXX)

# §LINUX-VDISP：KWin 虛擬螢幕純邏輯的單元測試。獨立建置（不改 Sunshine/CMakeLists.txt），用法見 build.sh。

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(GTest REQUIRED)
set(SUNSHINE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
include(${SUNSHINE_ROOT}/cmake/dependencies/nlohmann_json.cmake)

add_executable(viple_linux_vdisplay_tests
  test_kwin_vdisplay_logic.cpp
  ${SUNSHINE_ROOT}/src/platform/linux/kwin_vdisplay_logic.cpp
)
target_include_directories(viple_linux_vdisplay_tests PRIVATE ${SUNSHINE_ROOT})
target_compile_options(viple_linux_vdisplay_tests PRIVATE -Wall -Wextra)
target_link_libraries(viple_linux_vdisplay_tests PRIVATE GTest::gtest_main nlohmann_json::nlohmann_json)

enable_testing()
add_test(NAME linux_vdisplay COMMAND viple_linux_vdisplay_tests)
