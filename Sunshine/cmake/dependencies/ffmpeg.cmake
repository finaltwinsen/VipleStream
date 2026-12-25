#
# Loads FFmpeg pre-compiled binaries from GitHub releases or a user-specified path
#
include_guard(GLOBAL)

# Windows 的建置腳本看到 <build>/_deps/ffmpeg 就用 -DFFMPEG_PREPARED_BINARIES 指回來。那是下面自己下載解壓的目錄，
# 不是使用者另外準備的套件；當成「使用者指定」的話換版後會一直用舊的，也不會核對雜湊，所以改回由下面管理。
if(DEFINED FFMPEG_PREPARED_BINARIES)
    get_filename_component(_viple_ffmpeg_given "${FFMPEG_PREPARED_BINARIES}" ABSOLUTE)
    get_filename_component(_viple_ffmpeg_managed "${CMAKE_BINARY_DIR}/_deps/ffmpeg" ABSOLUTE)
    if(WIN32)
        string(TOLOWER "${_viple_ffmpeg_given}" _viple_ffmpeg_given)
        string(TOLOWER "${_viple_ffmpeg_managed}" _viple_ffmpeg_managed)
    endif()
    if(_viple_ffmpeg_given STREQUAL _viple_ffmpeg_managed)
        unset(FFMPEG_PREPARED_BINARIES CACHE)
        unset(FFMPEG_PREPARED_BINARIES)
    endif()
endif()

# ffmpeg pre-compiled binaries
if(NOT DEFINED FFMPEG_PREPARED_BINARIES)
    # Set platform-specific libraries
    if(WIN32)
        if(MSVC)
            # vpl.lib (Intel oneVPL) is not bundled with Windows SDK; omit it for MSVC builds.
            # FFmpeg loads the oneVPL dispatcher at runtime via LoadLibrary when available.
            set(FFMPEG_PLATFORM_LIBRARIES mfplat ole32 strmiids mfuuid)
        else()
            set(FFMPEG_PLATFORM_LIBRARIES mfplat ole32 strmiids mfuuid vpl)
        endif()
    elseif(FREEBSD)
        # numa is not available on FreeBSD
        set(FFMPEG_PLATFORM_LIBRARIES va va-drm va-x11 X11)
    elseif(UNIX AND NOT APPLE)
        set(FFMPEG_PLATFORM_LIBRARIES numa va va-drm va-x11 X11)
    endif()

    # Determine download location
    set(FFMPEG_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_deps")

    # VipleStream：third-party/build-deps 是直接 vendor 的檔案（不是 git submodule），下面的 tag 查詢一定落空、
    # 退回「latest」release；latest 會隨上游換版，所以兩個平台固定同一個 tag，建置才可重現。
    # §FFMPEG9：這一版是 FFmpeg n9.1，附的 NVENC 標頭是 13.1（由 src/nvenc/nvenc_api.h 固定以 13.0 溝通）；FFmpeg 自己的
    # *_nvenc 依驅動在 11.0／12.0／13.0／13.1 之間選，不抬高驅動下限（v2026.724～v2026.905 的 release 沒有這個補丁，
    # 只有 13.1，不要用）。取只有編碼器的 -ffmpeg-encode 套件：完整的 -ffmpeg 多了解碼器、dav1d、opus 與 swresample，
    # 我們用不到，下面的連結清單也不含它們。
    # 換版時先確認 ffnvcodec/nvEncodeAPI.h 的版本並同步 nvenc_api.h 與 nvenc_base.cpp 的檢查，SHA256 也要一起換。
    if(NOT APPLE AND NOT DEFINED VIPLE_FFMPEG_BUILD_DEPS_TAG)
        set(VIPLE_FFMPEG_BUILD_DEPS_TAG "v2026.1207.15500")
        # GitHub release 的 asset digest；靜態連結進 server，下載後一定要核對。
        set(VIPLE_FFMPEG_SHA256_Linux-x86_64 "c41b14e740a0c7796455818d48a76bdee41bb28e66c18d2a42cbd5d3df041ded")
        set(VIPLE_FFMPEG_SHA256_Linux-aarch64 "8959798fd16ce00002c361a8c740fb5cab7de191865f7f66991337fc096935bf")
        set(VIPLE_FFMPEG_SHA256_Windows-AMD64 "7f567ae3a8c380d0af0bb9a9d3c5ad2ec207452b8cd12a25c002e2d0bc9524d5")
        set(VIPLE_FFMPEG_SHA256_Windows-ARM64 "4888641aee8388730a7b4affd0eb3984ac1e6a0e98b7cc84314dafd74b533811")
    endif()

    # 已經固定 tag 就不必查；build-deps 不是獨立的 repo 時更不能查：git 會往上找到 VipleStream 自己的 repo，
    # fetch --depth=1 會把整個主 repo 變成淺層（本機看不到舊歷史，2026-12-26 才發現）。
    if(NOT VIPLE_FFMPEG_BUILD_DEPS_TAG AND EXISTS "${CMAKE_SOURCE_DIR}/third-party/build-deps/.git")
        # Fetch tags for the build-deps submodule so tag lookups work in CI shallow clones
        execute_process(
            COMMAND git -C "${CMAKE_SOURCE_DIR}/third-party/build-deps" fetch --tags --depth=1
            OUTPUT_QUIET
            ERROR_QUIET
        )

        # Get the current commit/tag from the build-deps submodule
        execute_process(
            COMMAND git -C "${CMAKE_SOURCE_DIR}/third-party/build-deps" describe --tags --exact-match
            OUTPUT_VARIABLE FFMPEG_RELEASE_TAG
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )

        # If no exact tag match, try to get the commit hash and look for a tag
        if(NOT FFMPEG_RELEASE_TAG)
            execute_process(
                COMMAND git -C "${CMAKE_SOURCE_DIR}/third-party/build-deps" rev-parse HEAD
                OUTPUT_VARIABLE BUILD_DEPS_COMMIT
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
            )

            # Try to find a tag that points to this commit
            execute_process(
                COMMAND git -C "${CMAKE_SOURCE_DIR}/third-party/build-deps" tag --points-at ${BUILD_DEPS_COMMIT}
                OUTPUT_VARIABLE FFMPEG_RELEASE_TAG
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
            )
        endif()
    endif()

    if(VIPLE_FFMPEG_BUILD_DEPS_TAG)
        set(FFMPEG_RELEASE_TAG "${VIPLE_FFMPEG_BUILD_DEPS_TAG}")
    endif()

    # Set GitHub release URL
    set(FFMPEG_GITHUB_REPO "LizardByte/build-deps")
    if(FFMPEG_RELEASE_TAG)
        set(FFMPEG_RELEASE_URL "https://github.com/${FFMPEG_GITHUB_REPO}/releases/download/${FFMPEG_RELEASE_TAG}")
        set(FFMPEG_VERSION_DIR "${FFMPEG_DOWNLOAD_DIR}/ffmpeg-${FFMPEG_RELEASE_TAG}")
        message(STATUS "Using FFmpeg from build-deps tag: ${FFMPEG_RELEASE_TAG}")
    else()
        set(FFMPEG_RELEASE_URL "https://github.com/${FFMPEG_GITHUB_REPO}/releases/latest/download")
        set(FFMPEG_VERSION_DIR "${FFMPEG_DOWNLOAD_DIR}/ffmpeg-latest")
        message(STATUS "Using FFmpeg from latest build-deps release")
    endif()

    # Set extraction directory and prepared binaries path
    set(FFMPEG_EXTRACT_DIR "${FFMPEG_DOWNLOAD_DIR}")
    set(FFMPEG_PREPARED_BINARIES "${FFMPEG_EXTRACT_DIR}/ffmpeg")

    # Set the archive filename based on architecture（tag 用 -D 換成更早的 release 時，資產名稱是「ffmpeg」）
    if(NOT DEFINED VIPLE_FFMPEG_ASSET)
        set(VIPLE_FFMPEG_ASSET "ffmpeg-encode")
    endif()
    set(FFMPEG_ARCHIVE_NAME "${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}-${VIPLE_FFMPEG_ASSET}.tar.gz")
    set(FFMPEG_ARCHIVE_PATH "${FFMPEG_VERSION_DIR}/${FFMPEG_ARCHIVE_NAME}")
    set(FFMPEG_DOWNLOAD_URL "${FFMPEG_RELEASE_URL}/${FFMPEG_ARCHIVE_NAME}")

    # 解壓目錄不分版本，用標記檔記住裡面是哪一包；換了 tag 或資產就清掉重來，不會默默沿用舊版。
    set(VIPLE_FFMPEG_STAMP_FILE "${FFMPEG_PREPARED_BINARIES}/.viple-ffmpeg-archive")
    set(VIPLE_FFMPEG_STAMP "${FFMPEG_RELEASE_URL}/${FFMPEG_ARCHIVE_NAME}")
    set(VIPLE_FFMPEG_CURRENT "")
    if(EXISTS "${VIPLE_FFMPEG_STAMP_FILE}")
        file(READ "${VIPLE_FFMPEG_STAMP_FILE}" VIPLE_FFMPEG_CURRENT)
    endif()
    if(EXISTS "${FFMPEG_PREPARED_BINARIES}" AND NOT VIPLE_FFMPEG_CURRENT STREQUAL VIPLE_FFMPEG_STAMP)
        message(STATUS "FFmpeg binaries at ${FFMPEG_PREPARED_BINARIES} are not from ${VIPLE_FFMPEG_STAMP}; replacing them")
        file(REMOVE_RECURSE "${FFMPEG_PREPARED_BINARIES}")
    endif()

    # Check if already downloaded and extracted
    if(NOT EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libavcodec.a")
        # Check if we need to download the archive
        if(NOT EXISTS "${FFMPEG_ARCHIVE_PATH}")
            message(STATUS "Downloading FFmpeg binaries from ${FFMPEG_DOWNLOAD_URL}")

            # Download the archive
            file(DOWNLOAD
                "${FFMPEG_DOWNLOAD_URL}"
                "${FFMPEG_ARCHIVE_PATH}"
                SHOW_PROGRESS
                STATUS FFMPEG_DOWNLOAD_STATUS
                TIMEOUT 300
            )

            # Check download status
            list(GET FFMPEG_DOWNLOAD_STATUS 0 FFMPEG_DOWNLOAD_STATUS_CODE)
            list(GET FFMPEG_DOWNLOAD_STATUS 1 FFMPEG_DOWNLOAD_STATUS_MESSAGE)

            if(NOT FFMPEG_DOWNLOAD_STATUS_CODE EQUAL 0)
                file(REMOVE "${FFMPEG_ARCHIVE_PATH}")
                message(FATAL_ERROR "Failed to download FFmpeg binaries: ${FFMPEG_DOWNLOAD_STATUS_MESSAGE}")
            endif()
        else()
            message(STATUS "Using cached FFmpeg archive at ${FFMPEG_ARCHIVE_PATH}")
        endif()

        # 固定版本才有登記雜湊；快取的檔也一併核對，不符就刪掉停下來，不拿來連結。
        set(VIPLE_FFMPEG_EXPECTED_SHA256 "${VIPLE_FFMPEG_SHA256_${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}}")
        if(VIPLE_FFMPEG_EXPECTED_SHA256)
            file(SHA256 "${FFMPEG_ARCHIVE_PATH}" VIPLE_FFMPEG_ACTUAL_SHA256)
            if(NOT VIPLE_FFMPEG_ACTUAL_SHA256 STREQUAL VIPLE_FFMPEG_EXPECTED_SHA256)
                file(REMOVE "${FFMPEG_ARCHIVE_PATH}")
                message(FATAL_ERROR "FFmpeg archive sha256 mismatch: ${VIPLE_FFMPEG_ACTUAL_SHA256}")
            endif()
        else()
            message(WARNING "No sha256 registered for ${FFMPEG_ARCHIVE_NAME}; the archive was not verified")
        endif()

        # Extract the archive
        # TOUCH：檔案時間用現在，不用壓縮檔內的。否則新標頭比既有的 .o 還舊，增量建置不會重編，會拿舊版的結構版面去連新的程式庫。
        message(STATUS "Extracting FFmpeg binaries to ${FFMPEG_EXTRACT_DIR}")
        file(ARCHIVE_EXTRACT  # cmake-lint: disable=E1126
            INPUT "${FFMPEG_ARCHIVE_PATH}"
            DESTINATION "${FFMPEG_EXTRACT_DIR}"
            TOUCH
        )

        # Verify extraction
        if(NOT EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libavcodec.a")
            message(FATAL_ERROR "FFmpeg extraction failed or unexpected directory structure")
        endif()

        # Linux 套件附了自己的 libva 標頭，而這個 include 目錄排在系統之前；我們連結系統的 libva，標頭要用同一份。
        file(REMOVE_RECURSE "${FFMPEG_PREPARED_BINARIES}/include/va")
        file(WRITE "${VIPLE_FFMPEG_STAMP_FILE}" "${VIPLE_FFMPEG_STAMP}")
        message(STATUS "FFmpeg binaries successfully downloaded and extracted")
    else()
        message(STATUS "Using existing FFmpeg binaries at ${FFMPEG_PREPARED_BINARIES}")
    endif()

    # Set FFmpeg libraries
    if(EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libhdr10plus.a")
        set(HDR10_PLUS_LIBRARY "${FFMPEG_PREPARED_BINARIES}/lib/libhdr10plus.a")
    endif()

    set(FFMPEG_LIBRARIES
        "${FFMPEG_PREPARED_BINARIES}/lib/libavcodec.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libswscale.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libavutil.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libcbs.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libSvtAv1Enc.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libx264.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libx265.a"
        ${HDR10_PLUS_LIBRARY}
        ${FFMPEG_PLATFORM_LIBRARIES}
    )
else()
    # User provided FFMPEG_PREPARED_BINARIES path
    message(STATUS "Using user-specified FFmpeg binaries at ${FFMPEG_PREPARED_BINARIES}")

    # Set platform-specific libraries
    if(NOT DEFINED FFMPEG_PLATFORM_LIBRARIES)
        if(WIN32)
            if(MSVC)
            # vpl.lib (Intel oneVPL) is not bundled with Windows SDK; omit it for MSVC builds.
            # FFmpeg loads the oneVPL dispatcher at runtime via LoadLibrary when available.
            set(FFMPEG_PLATFORM_LIBRARIES mfplat ole32 strmiids mfuuid)
        else()
            set(FFMPEG_PLATFORM_LIBRARIES mfplat ole32 strmiids mfuuid vpl)
        endif()
        elseif(FREEBSD)
            set(FFMPEG_PLATFORM_LIBRARIES va va-drm va-x11 X11)
        elseif(UNIX AND NOT APPLE)
            set(FFMPEG_PLATFORM_LIBRARIES numa va va-drm va-x11 X11)
        endif()
    endif()

    # Set base FFmpeg libraries (always required)
    set(FFMPEG_LIBRARIES
        "${FFMPEG_PREPARED_BINARIES}/lib/libavcodec.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libswscale.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libavutil.a"
        "${FFMPEG_PREPARED_BINARIES}/lib/libcbs.a"
    )

    # Add optional libraries if they exist (e.g., from prebuilt packages)
    if(EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libSvtAv1Enc.a")
        list(APPEND FFMPEG_LIBRARIES "${FFMPEG_PREPARED_BINARIES}/lib/libSvtAv1Enc.a")
    endif()
    if(EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libx264.a")
        list(APPEND FFMPEG_LIBRARIES "${FFMPEG_PREPARED_BINARIES}/lib/libx264.a")
    endif()
    if(EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libx265.a")
        list(APPEND FFMPEG_LIBRARIES "${FFMPEG_PREPARED_BINARIES}/lib/libx265.a")
    endif()
    if(EXISTS "${FFMPEG_PREPARED_BINARIES}/lib/libhdr10plus.a")
        list(APPEND FFMPEG_LIBRARIES "${FFMPEG_PREPARED_BINARIES}/lib/libhdr10plus.a")
    endif()

    # Add platform libraries
    list(APPEND FFMPEG_LIBRARIES ${FFMPEG_PLATFORM_LIBRARIES})
endif()

set(FFMPEG_INCLUDE_DIRS "${FFMPEG_PREPARED_BINARIES}/include")

# numa 在上面已經被展開成 FFMPEG_LIBRARIES 裡的裸名稱。可攜版改成 .a 的完整路徑。
if(SUNSHINE_BUILD_PORTABLE AND UNIX AND NOT APPLE AND NOT FREEBSD)
    set(_viple_numa_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
    find_library(VIPLE_LIBNUMA_A NAMES numa)
    set(CMAKE_FIND_LIBRARY_SUFFIXES ${_viple_numa_suffixes})
    if(VIPLE_LIBNUMA_A)
        set(_viple_ffmpeg_libs "")
        foreach(_viple_ffmpeg_lib IN LISTS FFMPEG_LIBRARIES)
            if(_viple_ffmpeg_lib STREQUAL "numa")
                list(APPEND _viple_ffmpeg_libs "${VIPLE_LIBNUMA_A}")
            else()
                list(APPEND _viple_ffmpeg_libs "${_viple_ffmpeg_lib}")
            endif()
        endforeach()
        set(FFMPEG_LIBRARIES ${_viple_ffmpeg_libs})
        list(APPEND VIPLE_PORTABLE_STATIC_LIBS "${VIPLE_LIBNUMA_A}")
        message(STATUS "SUNSHINE_BUILD_PORTABLE: libnuma ${VIPLE_LIBNUMA_A}")
    else()
        message(FATAL_ERROR "SUNSHINE_BUILD_PORTABLE: libnuma.a not found")
    endif()
endif()
