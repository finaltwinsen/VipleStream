# common target definitions
# this file will also load platform specific macros

if(APPLE AND NOT SUNSHINE_BUILD_HOMEBREW)
    add_executable(sunshine MACOSX_BUNDLE ${SUNSHINE_TARGET_FILES})
else()
    add_executable(sunshine ${SUNSHINE_TARGET_FILES})
endif()
foreach(dep ${SUNSHINE_TARGET_DEPENDENCIES})
    add_dependencies(sunshine ${dep})  # compile these before sunshine
endforeach()

# §VRDUAL-7A：每次建置重寫 build id（內容沒變就不動檔案時間）。§VRDUAL-4A：ABI 表與標頭不一致就失敗。
set(VIPLE_BUILD_ID_GEN "${CMAKE_BINARY_DIR}/generated/viple_build_id_gen.h")
add_custom_target(viple-build-id
        COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DOUT=${VIPLE_BUILD_ID_GEN}
        -P ${CMAKE_SOURCE_DIR}/cmake/prep/write_viple_build_id.cmake
        COMMENT "Writing viple_build_id_gen.h (git commit + dirty)"
        VERBATIM)
add_dependencies(sunshine viple-build-id)

find_program(VIPLE_PYTHON NAMES python3 python py)
if(VIPLE_PYTHON)
    add_custom_target(vripc-abi-check
            COMMAND "${VIPLE_PYTHON}" "${CMAKE_SOURCE_DIR}/scripts/gen_vr_ipc_abi_table.py" --check
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            COMMENT "Checking VR IPC ABI table against vr_ipc_abi.h"
            VERBATIM)
else()
    add_custom_target(vripc-abi-check
            COMMAND ${CMAKE_COMMAND} -E echo "WARNING: VR IPC ABI check skipped - Python (python3, python, or py) not found."
            COMMENT "Checking VR IPC ABI table against vr_ipc_abi.h"
            VERBATIM)
endif()
add_dependencies(sunshine vripc-abi-check)

# VipleStream rebrand: keep CMake target name "sunshine" so the rest of
# the build system (target_link_libraries, etc) doesn't ripple, but
# emit the binary as viplestream-server[.exe].  Build scripts and
# service code reference the on-disk name; nothing else cares.
set_target_properties(sunshine PROPERTIES OUTPUT_NAME "viplestream-server")

if(TARGET viple_vr_ptx)
    add_custom_command(TARGET sunshine POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${VIPLE_VR_PTX}"
                    "$<TARGET_FILE_DIR:sunshine>/vr_bgra_to_nv12.ptx"
            VERBATIM)
endif()

# platform specific target definitions
if(WIN32)
    include(${CMAKE_MODULE_PATH}/targets/windows.cmake)
elseif(UNIX)
    include(${CMAKE_MODULE_PATH}/targets/unix.cmake)

    if(APPLE)
        include(${CMAKE_MODULE_PATH}/targets/macos.cmake)
    else()
        include(${CMAKE_MODULE_PATH}/targets/linux.cmake)
    endif()
endif()

# todo - is this necessary? ... for anything except linux?
if(NOT DEFINED CMAKE_CUDA_STANDARD)
    set(CMAKE_CUDA_STANDARD 17)
    set(CMAKE_CUDA_STANDARD_REQUIRED ON)
endif()

target_link_libraries(sunshine ${SUNSHINE_EXTERNAL_LIBRARIES} ${EXTRA_LIBS})
target_compile_definitions(sunshine PUBLIC ${SUNSHINE_DEFINITIONS})
if(APPLE AND NOT SUNSHINE_BUILD_HOMEBREW)
    # codesign on Mac won't sign an .app that uses a symlink
    set_target_properties(sunshine PROPERTIES CXX_STANDARD 23)
else()
    # symlink sunshine -> sunshine-PROJECT_VERSION
    set_target_properties(sunshine PROPERTIES CXX_STANDARD 23
            VERSION ${PROJECT_VERSION}
            SOVERSION ${PROJECT_VERSION_MAJOR})
endif()

# CLion complains about unknown flags after running cmake, and cannot add symbols to the index for cuda files
if(CUDA_INHERIT_COMPILE_OPTIONS)
    foreach(flag IN LISTS SUNSHINE_COMPILE_OPTIONS)
        list(APPEND SUNSHINE_COMPILE_OPTIONS_CUDA "$<$<COMPILE_LANGUAGE:CUDA>:--compiler-options=${flag}>")
    endforeach()
endif()

target_compile_options(sunshine PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${SUNSHINE_COMPILE_OPTIONS}>;$<$<COMPILE_LANGUAGE:CUDA>:${SUNSHINE_COMPILE_OPTIONS_CUDA};-std=c++17>)  # cmake-lint: disable=C0301

# Homebrew build fails the vite build if we set these environment variables
if(${SUNSHINE_BUILD_HOMEBREW})
    set(NPM_SOURCE_ASSETS_DIR "")
    set(NPM_ASSETS_DIR "")
    set(NPM_BUILD_HOMEBREW "true")
else()
    set(NPM_SOURCE_ASSETS_DIR ${SUNSHINE_SOURCE_ASSETS_DIR})
    set(NPM_ASSETS_DIR ${CMAKE_BINARY_DIR})
    set(NPM_BUILD_HOMEBREW "")
endif()

#WebUI build
find_program(NPM npm REQUIRED)

set(NPM_INSTALL_FLAGS "--ignore-scripts")
if (NPM_OFFLINE)
    set(NPM_INSTALL_FLAGS "${NPM_INSTALL_FLAGS} --offline")
endif()

add_custom_target(web-ui ALL
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        COMMENT "Installing NPM Dependencies and Building the Web UI"
        COMMAND "$<$<BOOL:${WIN32}>:cmd;/C>" "${NPM}" install ${NPM_INSTALL_FLAGS}
        COMMAND "${CMAKE_COMMAND}" -E env "SUNSHINE_BUILD_HOMEBREW=${NPM_BUILD_HOMEBREW}" "SUNSHINE_SOURCE_ASSETS_DIR=${NPM_SOURCE_ASSETS_DIR}" "SUNSHINE_ASSETS_DIR=${NPM_ASSETS_DIR}" "$<$<BOOL:${WIN32}>:cmd;/C>" "${NPM}" run build  # cmake-lint: disable=C0301
        COMMAND_EXPAND_LISTS
        VERBATIM)

# docs
if(BUILD_DOCS)
    add_subdirectory(third-party/doxyconfig docs)
endif()

# tests
if(BUILD_TESTS)
    add_subdirectory(tests)
endif()

# custom compile flags, must be after adding tests

if (NOT BUILD_TESTS)
    set(TEST_DIR "")
else()
    set(TEST_DIR "${CMAKE_SOURCE_DIR}/tests")
endif()

# src/upnp
if(NOT MSVC)
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/upnp.cpp"
            DIRECTORY "${CMAKE_SOURCE_DIR}" "${TEST_DIR}"
            PROPERTIES COMPILE_FLAGS -Wno-pedantic)
endif()

# third-party/nanors
if(NOT MSVC)
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/rswrapper.c"
            DIRECTORY "${CMAKE_SOURCE_DIR}" "${TEST_DIR}"
            PROPERTIES COMPILE_FLAGS "-ftree-vectorize -funroll-loops")
endif()

# third-party/ViGEmClient
set(VIGEM_COMPILE_FLAGS "")
if(NOT MSVC)
    string(APPEND VIGEM_COMPILE_FLAGS "-Wno-unknown-pragmas ")
    string(APPEND VIGEM_COMPILE_FLAGS "-Wno-misleading-indentation ")
    string(APPEND VIGEM_COMPILE_FLAGS "-Wno-class-memaccess ")
    string(APPEND VIGEM_COMPILE_FLAGS "-Wno-unused-function ")
    string(APPEND VIGEM_COMPILE_FLAGS "-Wno-unused-variable ")
endif()
set_source_files_properties("${CMAKE_SOURCE_DIR}/third-party/ViGEmClient/src/ViGEmClient.cpp"
        DIRECTORY "${CMAKE_SOURCE_DIR}" "${TEST_DIR}"
        PROPERTIES
        COMPILE_DEFINITIONS "UNICODE=1;ERROR_INVALID_DEVICE_OBJECT_PARAMETER=650"
        COMPILE_FLAGS "${VIGEM_COMPILE_FLAGS}")

# src/nvhttp
string(TOUPPER "x${CMAKE_BUILD_TYPE}" BUILD_TYPE)
if("${BUILD_TYPE}" STREQUAL "XDEBUG")
    if(WIN32)
        if (NOT BUILD_TESTS)
            set_source_files_properties("${CMAKE_SOURCE_DIR}/src/nvhttp.cpp"
                    DIRECTORY "${CMAKE_SOURCE_DIR}"
                    PROPERTIES COMPILE_FLAGS -O2)
        else()
            set_source_files_properties("${CMAKE_SOURCE_DIR}/src/nvhttp.cpp"
                    DIRECTORY "${CMAKE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/tests"
                    PROPERTIES COMPILE_FLAGS -O2)
        endif()
    endif()
else()
    add_definitions(-DNDEBUG)
endif()

# §BROWSER：瀏覽器串流的閘道程式
include(${CMAKE_MODULE_PATH}/targets/browser_gateway.cmake)
