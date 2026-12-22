# §BROWSER：瀏覽器串流的閘道（viplestream-browser），由 server 啟動的獨立行程。
# 協定見 docs/specs/browser_streaming.md；原始碼與相依套件見 tools/browser_gateway。
# 在 targets/common.cmake 的最後才加：它要用到主專案已經準備好的 Boost、OpenSSL、nlohmann_json 與 enet。
#
# 沒有這支程式時 server 照常建置與執行，只是打開 browser_stream 會回報「沒有安裝」。

set(VIPLE_BROWSER_GATEWAY_DIR "${CMAKE_SOURCE_DIR}/tools/browser_gateway")
# 閘道把自己當成一般 client 連進來，用的是 moonlight-qt 那份完整的 moonlight-common-c。
# 只拿到 Sunshine 資料夾的原始碼（發行版自己打包、上游的建置方式）沒有它，略過就好，不要讓整個 configure 失敗。
set(VIPLE_BROWSER_MLCC_DIR "${CMAKE_SOURCE_DIR}/../moonlight-qt/moonlight-common-c")

option(VIPLE_BROWSER_GATEWAY "Build the browser streaming gateway (viplestream-browser)" ON)

set(VIPLE_HAVE_BROWSER_GATEWAY OFF)
if(NOT VIPLE_BROWSER_GATEWAY)
    message(STATUS "Browser gateway: disabled (VIPLE_BROWSER_GATEWAY=OFF)")
elseif(APPLE OR FREEBSD)
    message(STATUS "Browser gateway: skipped (Windows and Linux only)")
elseif(NOT EXISTS "${VIPLE_BROWSER_GATEWAY_DIR}/CMakeLists.txt")
    message(STATUS "Browser gateway: skipped (tools/browser_gateway not present)")
elseif(NOT EXISTS "${VIPLE_BROWSER_MLCC_DIR}/moonlight-common-c/src/Limelight.h")
    message(STATUS "Browser gateway: skipped (../moonlight-qt/moonlight-common-c not present)")
else()
    add_subdirectory("${VIPLE_BROWSER_GATEWAY_DIR}" "${CMAKE_BINARY_DIR}/tools/browser_gateway")
    if(NOT TARGET viplestream-browser)
        message(FATAL_ERROR "tools/browser_gateway did not define the viplestream-browser target")
    endif()
    set(VIPLE_HAVE_BROWSER_GATEWAY ON)
    if(UNIX)
        # 和 server 一樣不依賴建置機的 libstdc++ 版本（targets/linux.cmake）
        target_link_options(viplestream-browser PRIVATE -static-libgcc -static-libstdc++)
    endif()
    message(STATUS "Browser gateway: enabled")
endif()
