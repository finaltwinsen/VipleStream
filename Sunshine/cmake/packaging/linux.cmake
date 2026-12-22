# linux specific packaging

install(DIRECTORY "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/assets/"
        DESTINATION "${SUNSHINE_ASSETS_DIR}")

# copy assets (excluding shaders) to build directory, for running without install
file(COPY "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/assets/"
        DESTINATION "${CMAKE_BINARY_DIR}/assets"
        PATTERN "shaders" EXCLUDE)
# use symbolic link for shaders directory
file(CREATE_LINK "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/assets/shaders"
        "${CMAKE_BINARY_DIR}/assets/shaders" COPY_ON_ERROR SYMBOLIC)

# §VR-PKG（2026-12-07）：擷取用的 PTX、OpenXR runtime、xrizer、一卡一眼 layer 裝到 lib/viplestream/vr/
# （server 從 <bin>/../lib/viplestream/vr 找，見 src/platform/linux/vr_linux_guard.h）。沒建出來的就不裝
if(VIPLE_VR_PTX)
    install(FILES "${VIPLE_VR_PTX}" DESTINATION "lib/viplestream/vr")
endif()
if(VIPLE_VR_PKG_DIR)
    install(DIRECTORY "${VIPLE_VR_PKG_DIR}/" DESTINATION "lib/viplestream/vr" USE_SOURCE_PERMISSIONS OPTIONAL)
endif()

# §BROWSER：閘道不是給人直接執行的，裝到 lib/viplestream/（server 從 <bin>/../lib/viplestream 找，見 src/browser_stream.cpp）
if(VIPLE_HAVE_BROWSER_GATEWAY)
    install(TARGETS viplestream-browser RUNTIME DESTINATION "lib/viplestream")
endif()

# §MEDIA-XCODE：影片轉檔用的精簡 FFmpeg（LGPL，獨立子行程）裝到 lib/viplestream/media/（server 從
# <bin>/../lib/viplestream/media 找，見 src/media_xcode.cpp）。由 tools/media_ffmpeg/build_viple_ffmpeg.sh 事先建到
# VIPLE_MEDIA_FFMPEG_DIR；沒有就不裝，server 改用系統的 /usr/bin/ffmpeg（探測能用才用）。
set(VIPLE_MEDIA_FFMPEG_DIR "${CMAKE_BINARY_DIR}/media_ffmpeg" CACHE PATH "Directory with the prebuilt viple-ffmpeg, LICENSE.txt and SOURCE.txt")
if(EXISTS "${VIPLE_MEDIA_FFMPEG_DIR}/viple-ffmpeg")
    install(PROGRAMS "${VIPLE_MEDIA_FFMPEG_DIR}/viple-ffmpeg" DESTINATION "lib/viplestream/media")
    install(FILES "${VIPLE_MEDIA_FFMPEG_DIR}/LICENSE.txt" "${VIPLE_MEDIA_FFMPEG_DIR}/SOURCE.txt" DESTINATION "lib/viplestream/media")
else()
    message(WARNING "§MEDIA-XCODE: ${VIPLE_MEDIA_FFMPEG_DIR}/viple-ffmpeg not found; the package will not include the video transcoder")
endif()

# 可攜版跟 AppImage 一樣，udev／modules-load／systemd unit 範本放進資源目錄，由 install.sh 再裝到系統。
if(${SUNSHINE_BUILD_APPIMAGE} OR ${SUNSHINE_BUILD_FLATPAK} OR ${SUNSHINE_BUILD_PORTABLE})
    install(FILES "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/60-sunshine.rules"
            DESTINATION "${SUNSHINE_ASSETS_DIR}/udev/rules.d")
    install(FILES "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/60-sunshine.conf"
            DESTINATION "${SUNSHINE_ASSETS_DIR}/modules-load.d")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/app-${PROJECT_FQDN}.service"
            DESTINATION "${SUNSHINE_ASSETS_DIR}/systemd/user")
else()
    find_package(Systemd)
    find_package(Udev)

    if(UDEV_FOUND)
        install(FILES "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/60-sunshine.rules"
                DESTINATION "${UDEV_RULES_INSTALL_DIR}")
    endif()
    # §HOTSPOT-BORROW（2026-12-13）：頭盔熱點用的 polkit 規則。套件把它放在資源目錄，由 postinst 複製到
    # /etc/polkit-1/rules.d/（使用者決定由套件自動裝；範圍只限 server 的 system unit 與 NetworkManager 的兩個動作），
    # postrm 在移除套件時刪掉。不直接裝進 /etc：dpkg 會把它當成 conffile，remove 時不會刪。
    install(FILES "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/50-viplestream-server-hotspot.rules"
            DESTINATION "${SUNSHINE_ASSETS_DIR}/polkit")
    if(SYSTEMD_FOUND)
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/app-${PROJECT_FQDN}.service"
                DESTINATION "${SYSTEMD_USER_UNIT_INSTALL_DIR}")
        install(FILES "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/60-sunshine.conf"
                DESTINATION "${SYSTEMD_MODULES_LOAD_DIR}")
    endif()
endif()

# § LINUX-PORTABLE：install.sh 放在安裝前綴根目錄（跟 bin/、share/ 同層）。檔案由另一條工作在寫，
# 還沒進樹時只跳過這條規則，不讓 configure 失敗。
if(SUNSHINE_BUILD_PORTABLE)
    set(_VIPLE_PORTABLE_INSTALL_SH "${CMAKE_SOURCE_DIR}/packaging/linux/portable/install.sh")
    if(EXISTS "${_VIPLE_PORTABLE_INSTALL_SH}")
        install(PROGRAMS "${_VIPLE_PORTABLE_INSTALL_SH}"
                DESTINATION ".")
        install(FILES "${CMAKE_SOURCE_DIR}/packaging/linux/portable/layout-common.sh"
                DESTINATION ".")
    else()
        message(STATUS "SUNSHINE_BUILD_PORTABLE: packaging/linux/portable/install.sh not present; skipping install rule")
    endif()
endif()

# VipleStream §SELF-UPDATE (4)：自我更新的安裝 helper（固定路徑、root 擁有）與它的 polkit 政策檔。
# SUNSHINE_UPDATE_HELPER 在 cmake/compile_definitions/linux.cmake 定義（AppImage／Flatpak 沒有）。
# polkit 只讀 /usr/share/polkit-1/actions，prefix 不是 /usr 時政策檔不會生效（pkexec 退回預設提示，功能不受影響）。
if(SUNSHINE_UPDATE_HELPER)
    get_filename_component(SUNSHINE_UPDATE_HELPER_DIR "${SUNSHINE_UPDATE_HELPER}" DIRECTORY)
    install(PROGRAMS "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/self-update-helper.sh"
            DESTINATION "${SUNSHINE_UPDATE_HELPER_DIR}"
            RENAME "self-update")
    # helper 單獨安裝時會 source 同目錄的 layout-common.sh（內嵌備援則已把這份接在前面）。
    install(FILES "${CMAKE_SOURCE_DIR}/packaging/linux/portable/layout-common.sh"
            DESTINATION "${SUNSHINE_UPDATE_HELPER_DIR}")
    configure_file("${CMAKE_SOURCE_DIR}/packaging/linux/${PROJECT_FQDN}.self-update.policy.in"
            "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_FQDN}.self-update.policy" @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_FQDN}.self-update.policy"
            DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/polkit-1/actions")
endif()

# RPM specific
set(CPACK_RPM_PACKAGE_LICENSE "GPLv3")

# FreeBSD specific
set(CPACK_FREEBSD_PACKAGE_MAINTAINER "${CPACK_PACKAGE_VENDOR}")
set(CPACK_FREEBSD_PACKAGE_ORIGIN "misc/${CPACK_PACKAGE_NAME}")
set(CPACK_FREEBSD_PACKAGE_LICENSE "GPLv3")

# Post install + remove
# VipleStream §K.1: postrm cleans up the symlinks postinst placed under
# each user's ~/.config/systemd/user/ — without it those become dangling
# symlinks after `apt remove` since dpkg has no record of files outside
# the package's manifest.
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
    "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/postinst"
    "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/postrm")
set(CPACK_RPM_POST_INSTALL_SCRIPT_FILE "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/postinst")
set(CPACK_RPM_POST_UNINSTALL_SCRIPT_FILE "${SUNSHINE_SOURCE_ASSETS_DIR}/linux/misc/postrm")

# FreeBSD post install/deinstall scripts
if(FREEBSD)
    # Note: CPack's FreeBSD generator does NOT natively support install/deinstall scripts
    # like CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA or CPACK_RPM_POST_INSTALL_SCRIPT_FILE.
    # This is a known limitation of the CPack FREEBSD generator.
    #
    # Workaround: Use CPACK_POST_BUILD_SCRIPTS to extract the generated .pkg file,
    # add the install/deinstall scripts, and repack the package. This ensures they are
    # recognized as package control scripts rather than installed files.
    set(CPACK_FREEBSD_PACKAGE_SCRIPTS
        "${SUNSHINE_SOURCE_ASSETS_DIR}/bsd/misc/+POST_INSTALL"
        "${SUNSHINE_SOURCE_ASSETS_DIR}/bsd/misc/+PRE_DEINSTALL"
    )
    list(APPEND CPACK_POST_BUILD_SCRIPTS "${CMAKE_MODULE_PATH}/packaging/freebsd_custom_cpack.cmake")
endif()

# Apply setcap for RPM
# https://github.com/coreos/rpm-ostree/discussions/5036#discussioncomment-10291071
set(CPACK_RPM_USER_FILELIST "%caps(cap_sys_admin,cap_sys_nice+p) ${SUNSHINE_EXECUTABLE_PATH}")

# Dependencies
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "\
            ${CPACK_DEB_PLATFORM_PACKAGE_DEPENDS} \
            debianutils, \
            libcap2, \
            libcurl4, \
            libdrm2, \
            libgbm1, \
            libevdev2, \
            libnuma1, \
            libopus0, \
            libpulse0, \
            libva2, \
            libva-drm2, \
            libwayland-client0, \
            libx11-6, \
            miniupnpc, \
            openssl | libssl3")
set(CPACK_RPM_PACKAGE_REQUIRES "\
            ${CPACK_RPM_PLATFORM_PACKAGE_REQUIRES} \
            libcap >= 2.22, \
            libcurl >= 7.0, \
            libdrm >= 2.4.97, \
            libevdev >= 1.5.6, \
            libopusenc >= 0.2.1, \
            libva >= 2.14.0, \
            libwayland-client >= 1.20.0, \
            libX11 >= 1.7.3.1, \
            mesa-libgbm >= 25.0.7, \
            miniupnpc >= 2.2.4, \
            numactl-libs >= 2.0.14, \
            openssl >= 3.0.2, \
            pulseaudio-libs >= 10.0, \
            which >= 2.21")
list(APPEND CPACK_FREEBSD_PACKAGE_DEPS
        audio/opus
        ftp/curl
        devel/libevdev
        multimedia/pipewire
        net/avahi
        net/miniupnpc
        security/openssl
        x11/libX11
)

if(NOT BOOST_USE_STATIC)
    set(CPACK_DEBIAN_PACKAGE_DEPENDS "\
                ${CPACK_DEBIAN_PACKAGE_DEPENDS}, \
                libboost-filesystem${Boost_VERSION}, \
                libboost-locale${Boost_VERSION}, \
                libboost-log${Boost_VERSION}, \
                libboost-program-options${Boost_VERSION}")
    set(CPACK_RPM_PACKAGE_REQUIRES "\
                ${CPACK_RPM_PACKAGE_REQUIRES}, \
                boost-filesystem >= ${Boost_VERSION}, \
                boost-locale >= ${Boost_VERSION}, \
                boost-log >= ${Boost_VERSION}, \
                boost-program-options >= ${Boost_VERSION}")
    list(APPEND CPACK_FREEBSD_PACKAGE_DEPS
            devel/boost-libs
    )
endif()

# This should automatically figure out dependencies on packages
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_RPM_PACKAGE_AUTOREQ ON)

# application icon
install(FILES "${CMAKE_SOURCE_DIR}/sunshine.svg"
        DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps"
        RENAME "${PROJECT_FQDN}.svg")

# tray icon
if(${SUNSHINE_TRAY} STREQUAL 1)
    install(FILES "${CMAKE_SOURCE_DIR}/sunshine.svg"
            DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/status"
            RENAME "${PROJECT_FQDN}-tray.svg")
    install(FILES "${SUNSHINE_SOURCE_ASSETS_DIR}/common/assets/web/public/images/sunshine-playing.svg"
            DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/status"
            RENAME "${PROJECT_FQDN}-playing.svg")
    install(FILES "${SUNSHINE_SOURCE_ASSETS_DIR}/common/assets/web/public/images/sunshine-pausing.svg"
            DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/status"
            RENAME "${PROJECT_FQDN}-pausing.svg")
    install(FILES "${SUNSHINE_SOURCE_ASSETS_DIR}/common/assets/web/public/images/sunshine-locked.svg"
            DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/status"
            RENAME "${PROJECT_FQDN}-locked.svg")

    set(CPACK_DEBIAN_PACKAGE_DEPENDS "\
                    ${CPACK_DEBIAN_PACKAGE_DEPENDS}, \
                    libayatana-appindicator3-1 | libappindicator3-1, \
                    libnotify4")
    # VipleStream §SELF-UPDATE（2026-09-22）：Ubuntu 26.04 上 libayatana-appindicator3-1 與舊的
    # libappindicator3-1 互相 Conflicts；shlibdeps 又會依實際連結的那一個再加一條，兩者同時
    # 硬列會讓 apt 判定套件不可安裝（linux-builder 實測「未能滿足相依關係」）。改成擇一，
    # 實際需要哪個由 shlibdeps 決定。
    set(CPACK_RPM_PACKAGE_REQUIRES "\
                    ${CPACK_RPM_PACKAGE_REQUIRES}, \
                    libappindicator-gtk3 >= 12.10.0")
    list(APPEND CPACK_FREEBSD_PACKAGE_DEPS
            devel/libayatana-appindicator
            devel/libnotify
    )
endif()

# desktop file
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_FQDN}.desktop"
        DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/applications")
if(NOT ${SUNSHINE_BUILD_APPIMAGE} AND NOT ${SUNSHINE_BUILD_FLATPAK})
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_FQDN}.terminal.desktop"
            DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/applications")
endif()

# metadata file
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_FQDN}.metainfo.xml"
        DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/metainfo")
