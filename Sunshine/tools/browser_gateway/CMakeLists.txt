# §BROWSER 閘道行程（viplestream-browser）。協定與分工見 docs/specs/browser_streaming.md，相依與建置見同資料夾的 README.md。
#
# 兩種用法：
#   1. 被 Sunshine 主專案 add_subdirectory：Boost、OpenSSL、nlohmann_json、enet 都用主專案已經找好的。
#   2. 單獨 configure（cmake -S Sunshine/tools/browser_gateway -B <build>）：只給試編與測試用，不產生發佈檔。
cmake_minimum_required(VERSION 3.21)  # libsrtp 2.7 要 3.21

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(VIPLE_BROWSER_STANDALONE ON)
else()
    set(VIPLE_BROWSER_STANDALONE OFF)
endif()

project(viplestream-browser LANGUAGES C CXX)

# 主專案在自己的目錄加了一堆全域的標頭路徑與定義，add_subdirectory 會整份繼承。其中 VIPLE_MPQUIC=1 會改變
# moonlight-common-c 的結構大小、並要求 picoquic；標頭路徑則可能讓同名標頭（config.h）抓錯。這裡全部清掉，自己要的自己加。
set_directory_properties(PROPERTIES INCLUDE_DIRECTORIES "" COMPILE_DEFINITIONS "" COMPILE_OPTIONS "")
# 主專案在 Linux 開 LTO；這支程式與 usrsctp／libsrtp 用不到，省連結時間也少一個變數。
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION OFF)

get_filename_component(VIPLE_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(VIPLE_MLCC_DIR "${VIPLE_REPO_ROOT}/moonlight-qt/moonlight-common-c/moonlight-common-c")
if(NOT EXISTS "${VIPLE_MLCC_DIR}/src/Limelight.h")
    message(FATAL_ERROR "viplestream-browser: moonlight-common-c not found at ${VIPLE_MLCC_DIR}")
endif()

if(VIPLE_BROWSER_STANDALONE)
    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
    endif()
    set(CMAKE_MODULE_PATH "${VIPLE_REPO_ROOT}/Sunshine/cmake")
    find_package(OpenSSL REQUIRED)
    set(BOOST_USE_STATIC ON)
    include("${VIPLE_REPO_ROOT}/Sunshine/cmake/dependencies/Boost_Sunshine.cmake")
    include("${VIPLE_REPO_ROOT}/Sunshine/cmake/dependencies/nlohmann_json.cmake")
    set(OPUS_USE_STATIC ON CACHE BOOL "Static linking for libopus")
    include("${VIPLE_REPO_ROOT}/Sunshine/cmake/dependencies/FindOpus.cmake")
    set(ENET_NO_INSTALL ON CACHE BOOL "" FORCE)
    add_subdirectory("${VIPLE_MLCC_DIR}/enet" "${CMAKE_BINARY_DIR}/enet" EXCLUDE_FROM_ALL)
else()
    find_package(OpenSSL REQUIRED)
endif()
find_package(Threads REQUIRED)

if(NOT TARGET enet)
    message(FATAL_ERROR "viplestream-browser: the enet target must exist before this directory is added")
endif()

# 主專案（dependencies/common.cmake）找到的那一份，Windows 與 Linux 都優先用靜態的：server 自己本來就靠它，不會多一個相依。
if(NOT Opus_LIBRARY OR NOT Opus_INCLUDE_DIR)
    message(FATAL_ERROR "viplestream-browser: Opus must be found before this directory is added")
endif()

# ── Boost ────────────────────────────────────────────────────────────────────
# 只用到標頭（Asio、Beast、PropertyTree）。系統的 Boost 是一整包標頭；FetchContent 抓的那份只有列出的元件，
# 少列 beast 時標頭根本不在，早點講清楚要去哪裡加。
if(TARGET Boost::beast)
    set(VIPLE_BROWSER_BOOST Boost::beast Boost::asio Boost::property_tree)
elseif(FETCH_CONTENT_BOOST_USED)
    message(FATAL_ERROR "viplestream-browser needs Boost.Beast: add 'beast' to the FetchContent-only component list in cmake/dependencies/Boost_Sunshine.cmake")
elseif(TARGET Boost::headers)
    set(VIPLE_BROWSER_BOOST Boost::headers)
else()
    message(FATAL_ERROR "viplestream-browser: Boost headers not found")
endif()

# ── libdatachannel（WebRTC）──────────────────────────────────────────────────
# MPL-2.0。釘在完整 commit：這份程式解析網路來的資料，版本要能稽核，不能跟著分支跑。
include(FetchContent)
set(VIPLE_LDC_COMMIT a782fe7d2863baa2c1221801e61476c6c2e4f6cf)

# 選項只在這個資料夾生效（一般變數，CMP0077），不要寫進主專案的 cache。
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_SHARED_LIBS OFF)
set(BUILD_SHARED_DEPS_LIBS OFF)
set(NO_WEBSOCKET ON)
set(NO_EXAMPLES ON)
set(NO_TESTS ON)
set(NO_MEDIA OFF)
set(USE_GNUTLS OFF)
set(USE_MBEDTLS OFF)
set(USE_NICE OFF)
set(PREFER_SYSTEM_LIB OFF)
set(ENABLE_OPENSSL ON)
set(LIBSRTP_TEST_APPS OFF)
set(ENABLE_WARNINGS OFF)
set(ENABLE_WARNINGS_AS_ERRORS OFF)
set(sctp_build_programs OFF)
set(sctp_werror OFF)
set(WARNINGS_AS_ERRORS OFF)

if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.28")
    # EXCLUDE_FROM_ALL：libdatachannel 有自己的 install 規則，不排除的話它的標頭與 .a 會被 CPack 收進 server 套件。
    FetchContent_Declare(libdatachannel
            GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
            GIT_TAG ${VIPLE_LDC_COMMIT}
            GIT_SUBMODULES deps/plog deps/usrsctp deps/libjuice deps/libsrtp
            GIT_SUBMODULES_RECURSE OFF
            EXCLUDE_FROM_ALL
            SYSTEM)
    FetchContent_MakeAvailable(libdatachannel)
else()
    FetchContent_Declare(libdatachannel
            GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
            GIT_TAG ${VIPLE_LDC_COMMIT}
            GIT_SUBMODULES deps/plog deps/usrsctp deps/libjuice deps/libsrtp
            GIT_SUBMODULES_RECURSE OFF)
    FetchContent_GetProperties(libdatachannel)
    if(NOT libdatachannel_POPULATED)
        FetchContent_Populate(libdatachannel)
        add_subdirectory("${libdatachannel_SOURCE_DIR}" "${libdatachannel_BINARY_DIR}" EXCLUDE_FROM_ALL)
    endif()
endif()

if(TARGET usrsctp AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(usrsctp PRIVATE -w)
    if(MINGW)
        # libdatachannel 對整個資料夾加了 NOMINMAX，但 usrsctp 是 C 程式，在 MinGW 上就是靠 windows.h 的 min／max
        target_compile_options(usrsctp PRIVATE -UNOMINMAX)
    endif()
endif()

# ── OpenSSL ──────────────────────────────────────────────────────────────────
# MinGW 的 FindOpenSSL 找到的是 .dll.a（匯入庫），照用的話 exe 會依賴 MSYS2 的 libssl／libcrypto DLL，裝到使用者機器上跑不起來。
# OpenSSL::SSL 是主專案共用的目標，不能在這裡改它，所以自己包一個指向 .a 的介面庫，並把第三方目標連的也換過來。
add_library(viple-browser-openssl INTERFACE)
if(MINGW)
    get_filename_component(VIPLE_OPENSSL_LIBDIR "${OPENSSL_CRYPTO_LIBRARY}" DIRECTORY)
    find_file(VIPLE_BROWSER_LIBSSL NAMES libssl.a HINTS "${VIPLE_OPENSSL_LIBDIR}" REQUIRED)
    find_file(VIPLE_BROWSER_LIBCRYPTO NAMES libcrypto.a HINTS "${VIPLE_OPENSSL_LIBDIR}" REQUIRED)
    target_include_directories(viple-browser-openssl SYSTEM INTERFACE ${OPENSSL_INCLUDE_DIR})
    target_link_libraries(viple-browser-openssl INTERFACE
            "${VIPLE_BROWSER_LIBSSL}" "${VIPLE_BROWSER_LIBCRYPTO}" ws2_32 crypt32 bcrypt gdi32 user32 advapi32)
    foreach(tgt datachannel-static srtp2 juice-static)
        if(NOT TARGET ${tgt})
            continue()
        endif()
        foreach(prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
            get_target_property(libs ${tgt} ${prop})
            if(libs)
                # 換成檔案路徑而不是目標：libdatachannel 有 install(EXPORT)，連到不在匯出清單的目標會讓 configure 失敗
                string(REPLACE "OpenSSL::SSL" "${VIPLE_BROWSER_LIBSSL}" libs "${libs}")
                # 系統函式庫跟在後面：靜態連結照順序找符號，libcrypto.a 要在 crypt32 之前
                string(REPLACE "OpenSSL::Crypto" "${VIPLE_BROWSER_LIBCRYPTO};crypt32;ws2_32;bcrypt;gdi32;user32;advapi32" libs "${libs}")
                set_property(TARGET ${tgt} PROPERTY ${prop} "${libs}")
            endif()
        endforeach()
    endforeach()
else()
    target_link_libraries(viple-browser-openssl INTERFACE OpenSSL::SSL OpenSSL::Crypto)
endif()

# ── moonlight-common-c（client 那份）─────────────────────────────────────────
# 主專案的 third-party/moonlight-common-c 只有 enet 與 server 要的標頭，沒有完整的串流 client，所以編 moonlight-qt 那份。
# 不加它自己的 CMakeLists：那裡會再加一次 enet（目標重名），而且預設編成共享函式庫。不定義 VIPLE_MPQUIC（迴路用不到）。
file(GLOB VIPLE_MLCC_SOURCES CONFIGURE_DEPENDS "${VIPLE_MLCC_DIR}/src/*.c")
add_library(viple-browser-mlcc STATIC ${VIPLE_MLCC_SOURCES})
set_target_properties(viple-browser-mlcc PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
target_include_directories(viple-browser-mlcc SYSTEM PUBLIC "${VIPLE_MLCC_DIR}/src")
target_include_directories(viple-browser-mlcc SYSTEM PRIVATE
        "${VIPLE_MLCC_DIR}/nanors"
        "${VIPLE_MLCC_DIR}/nanors/deps"
        "${VIPLE_MLCC_DIR}/nanors/deps/obl"
        "${VIPLE_MLCC_DIR}/enet/include"
        ${OPENSSL_INCLUDE_DIR})
target_compile_definitions(viple-browser-mlcc PRIVATE HAS_SOCKLEN_T NDEBUG)
target_link_libraries(viple-browser-mlcc PRIVATE enet viple-browser-openssl Threads::Threads)
if(WIN32)
    target_link_libraries(viple-browser-mlcc PRIVATE ws2_32 winmm iphlpapi)
else()
    include(CheckSymbolExists)
    set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
    foreach(clock CLOCK_MONOTONIC CLOCK_MONOTONIC_RAW)
        check_symbol_exists(${clock} time.h VIPLE_MLCC_HAVE_${clock})
        if(VIPLE_MLCC_HAVE_${clock})
            target_compile_definitions(viple-browser-mlcc PRIVATE HAVE_${clock})
        endif()
    endforeach()
    unset(CMAKE_REQUIRED_DEFINITIONS)
    target_compile_definitions(viple-browser-mlcc PRIVATE HAVE_CLOCK_GETTIME)
endif()
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(viple-browser-mlcc PRIVATE -w)
    set_source_files_properties("${VIPLE_MLCC_DIR}/src/rswrapper.c" PROPERTIES COMPILE_OPTIONS "-ftree-vectorize;-funroll-loops")
endif()

# ── 閘道本體 ─────────────────────────────────────────────────────────────────
# 除了 main 與 moonlight_session 之外的東西編成一個函式庫，測試程式可以直接連。
add_library(viple-browser-core STATIC EXCLUDE_FROM_ALL
        src/admission.cpp
        src/audio_convert.cpp
        src/auth.cpp
        src/codec_info.cpp
        src/config.cpp
        src/controller.cpp
        src/host_client.cpp
        src/http_rules.cpp
        src/http_server.cpp
        src/input.cpp
        src/input_queue.cpp
        src/log.cpp
        src/rate_control.cpp
        src/rtc_peer.cpp
        src/util.cpp
        src/ws_transport.cpp)
set_target_properties(viple-browser-core PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(viple-browser-core PUBLIC src)
target_include_directories(viple-browser-core SYSTEM PRIVATE "${Opus_INCLUDE_DIR}")
target_link_libraries(viple-browser-core PUBLIC
        ${VIPLE_BROWSER_BOOST}
        nlohmann_json::nlohmann_json
        LibDataChannel::LibDataChannelStatic
        viple-browser-openssl
        "${Opus_LIBRARY}"
        Threads::Threads)
if(WIN32)
    target_compile_definitions(viple-browser-core PUBLIC _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(viple-browser-core PUBLIC ws2_32 mswsock bcrypt crypt32)
endif()
if(MINGW)
    # Asio 看「引入它之前有沒有先引入過 pthread.h」決定用 POSIX 還是 Windows 的執行緒與鎖。同一支程式裡各檔引入的順序不同，
    # io_context 在各檔的大小就不同，會寫壞記憶體（2.1.194 就是這樣當掉的）。固定用同一種
    target_compile_definitions(viple-browser-core PUBLIC BOOST_ASIO_HAS_PTHREADS=1)
endif()
target_compile_options(viple-browser-core PRIVATE -Wall -Wextra)
if(MINGW)
    # Beast 的樣板會讓目的檔超過 COFF 的區段上限
    target_compile_options(viple-browser-core PRIVATE -Wa,-mbig-obj)
endif()

add_executable(viplestream-browser src/main.cpp src/moonlight_session.cpp)
set_target_properties(viplestream-browser PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_link_libraries(viplestream-browser PRIVATE viple-browser-core viple-browser-mlcc)
target_compile_options(viplestream-browser PRIVATE -Wall -Wextra)
if(MINGW)
    target_compile_options(viplestream-browser PRIVATE -Wa,-mbig-obj)
    # 不依賴 MinGW 的 DLL；子系統用 console，server 以無視窗方式啟動它
    target_link_options(viplestream-browser PRIVATE -static $<$<CONFIG:Release,MinSizeRel>:-s>)
endif()
if(COMMAND viple_add_versioninfo)
    viple_add_versioninfo(viplestream-browser "viplestream-browser.exe" "VipleStream Browser Gateway")
endif()

# ── 單獨建置時的測試程式（不會進主專案）──────────────────────────────────────
if(VIPLE_BROWSER_STANDALONE)
    foreach(t rtc_loopback page_harness)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/${t}.cpp")
            add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cpp)
            set_target_properties(${t} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
            target_include_directories(${t} SYSTEM PRIVATE "${Opus_INCLUDE_DIR}")
            target_link_libraries(${t} PRIVATE viple-browser-core)
            if(MINGW)
                target_compile_options(${t} PRIVATE -Wa,-mbig-obj)
                target_link_options(${t} PRIVATE -static)
            endif()
        endif()
    endforeach()
endif()
