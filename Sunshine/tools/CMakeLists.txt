cmake_minimum_required(VERSION 3.20)

project(sunshine_tools)

include_directories(
        "${CMAKE_SOURCE_DIR}"
        "${FFMPEG_INCLUDE_DIRS}"  # this is included only for logging
        "${CMAKE_SOURCE_DIR}/third-party"  # config.h 經 vr 的標頭用到 moonlight-common-c/src/VipleVr.h
)

set(TOOL_SOURCES
        "${CMAKE_SOURCE_DIR}/src/logging.cpp"
        "${CMAKE_SOURCE_DIR}/src/utf_utils.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/utf_utils.cpp"
)

add_executable(dxgi-info dxgi.cpp ${TOOL_SOURCES})
set_target_properties(dxgi-info PROPERTIES CXX_STANDARD 23)
target_link_libraries(dxgi-info PRIVATE
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        dxgi
        libdisplaydevice::display_device  # this is included only for logging
        ${PLATFORM_LIBRARIES}
)
target_compile_options(dxgi-info PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

add_executable(audio-info audio.cpp ${TOOL_SOURCES})
set_target_properties(audio-info PROPERTIES CXX_STANDARD 23)
target_link_libraries(audio-info PRIVATE
        ${Boost_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        ${FFMPEG_LIBRARIES}  # this is included only for logging
        libdisplaydevice::display_device  # this is included only for logging
        ksuser
        ${PLATFORM_LIBRARIES}
)
target_compile_options(audio-info PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

add_executable(sunshinesvc sunshinesvc.cpp)
# VipleStream rebrand: keep CMake target name; emit binary as
# viplestream-svc.exe so on-disk artefact matches the main server.
set_target_properties(sunshinesvc PROPERTIES
    CXX_STANDARD 23
    OUTPUT_NAME "viplestream-svc")
target_link_libraries(sunshinesvc PRIVATE
        ${CMAKE_THREAD_LIBS_INIT}
        wtsapi32
        ${PLATFORM_LIBRARIES})
target_compile_options(sunshinesvc PRIVATE ${SUNSHINE_COMPILE_OPTIONS})

# VERSIONINFO from the same PROJECT_VERSION macros as viplestream-server.exe.
# viple_add_versioninfo is defined in cmake/compile_definitions/windows.cmake
# before this directory is added. CMake target names stay; OriginalFilename
# is the on-disk exe name.
viple_add_versioninfo(dxgi-info "dxgi-info.exe" "VipleStream DXGI Info")
viple_add_versioninfo(audio-info "audio-info.exe" "VipleStream Audio Info")
viple_add_versioninfo(sunshinesvc "viplestream-svc.exe" "VipleStream Service")
