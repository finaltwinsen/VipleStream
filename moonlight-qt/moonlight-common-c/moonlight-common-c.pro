#-------------------------------------------------
#
# Project created by QtCreator 2018-05-05T17:41:00
#
#-------------------------------------------------

QT -= core gui

TARGET = moonlight-common-c
TEMPLATE = lib

# Build a static library
CONFIG += staticlib

# Include global qmake defs
include(../globaldefs.pri)

win32 {
    contains(QT_ARCH, i386) {
        INCLUDEPATH += $$PWD/../libs/windows/include/x86
    }
    contains(QT_ARCH, x86_64) {
        INCLUDEPATH += $$PWD/../libs/windows/include/x64
    }
    contains(QT_ARCH, arm64) {
        INCLUDEPATH += $$PWD/../libs/windows/include/arm64
    }

    INCLUDEPATH += $$PWD/../libs/windows/include
    DEFINES += HAS_QOS_FLOWID=1 HAS_PQOS_FLOWID=1
}
macx {
    INCLUDEPATH += $$PWD/../libs/mac/include
}
unix:!macx:!android {
    CONFIG += link_pkgconfig
    PKGCONFIG += openssl
    DEFINES += HAVE_CLOCK_GETTIME=1
}
android {
    isEmpty(QUEST_DEPS_PREFIX): QUEST_DEPS_PREFIX = $$PWD/../../temp/quest_port/deps/install/arm64-v8a
    INCLUDEPATH += $$QUEST_DEPS_PREFIX/include
    DEFINES += HAVE_CLOCK_GETTIME=1
}

COMMON_C_DIR = $$PWD/moonlight-common-c
ENET_DIR = $$COMMON_C_DIR/enet
SOURCES += \
    $$ENET_DIR/callbacks.c \
    $$ENET_DIR/compress.c \
    $$ENET_DIR/host.c \
    $$ENET_DIR/list.c \
    $$ENET_DIR/packet.c \
    $$ENET_DIR/peer.c \
    $$ENET_DIR/protocol.c \
    $$ENET_DIR/unix.c \
    $$ENET_DIR/win32.c \
    $$COMMON_C_DIR/src/rswrapper.c \
    $$COMMON_C_DIR/src/AudioStream.c \
    $$COMMON_C_DIR/src/ByteBuffer.c \
    $$COMMON_C_DIR/src/Connection.c \
    $$COMMON_C_DIR/src/ConnectionTester.c \
    $$COMMON_C_DIR/src/ControlStream.c \
    $$COMMON_C_DIR/src/FakeCallbacks.c \
    $$COMMON_C_DIR/src/InputStream.c \
    $$COMMON_C_DIR/src/LinkedBlockingQueue.c \
    $$COMMON_C_DIR/src/Misc.c \
    $$COMMON_C_DIR/src/Platform.c \
    $$COMMON_C_DIR/src/PlatformCrypto.c \
    $$COMMON_C_DIR/src/PlatformSockets.c \
    $$COMMON_C_DIR/src/RtpAudioQueue.c \
    $$COMMON_C_DIR/src/RtpVideoQueue.c \
    $$COMMON_C_DIR/src/VrMultiLink.c \
    $$COMMON_C_DIR/src/RtspConnection.c \
    $$COMMON_C_DIR/src/RtspParser.c \
    $$COMMON_C_DIR/src/SdpGenerator.c \
    $$COMMON_C_DIR/src/SimpleStun.c \
    $$COMMON_C_DIR/src/HolePunch.c \
    $$COMMON_C_DIR/src/UdpTunnel.c \
    $$COMMON_C_DIR/src/VideoDepacketizer.c \
    $$COMMON_C_DIR/src/VideoStream.c
HEADERS += \
    $$COMMON_C_DIR/src/Limelight.h \
    $$COMMON_C_DIR/src/VipleVr.h \
    $$COMMON_C_DIR/src/VrMultiLink.h \
    $$COMMON_C_DIR/src/VrRepairRtt.h \
    $$COMMON_C_DIR/src/StreamGuards.h \
    $$COMMON_C_DIR/src/InputHeld.h \
    $$COMMON_C_DIR/src/InputLatest.h \
    $$COMMON_C_DIR/src/AudioHeartbeat.h \
    $$COMMON_C_DIR/src/HolePunch.h \
    $$COMMON_C_DIR/src/UdpTunnel.h
INCLUDEPATH += \
    $$ENET_DIR/include \
    $$COMMON_C_DIR/src \
    $$COMMON_C_DIR/nanors \
    $$COMMON_C_DIR/nanors/deps \
    $$COMMON_C_DIR/nanors/deps/obl
DEFINES += HAS_SOCKLEN_T

CONFIG(debug, debug|release) {
    # Enable asserts on debug builds
    DEFINES += LC_DEBUG
    # §VIPLE-QUEST-SHELL（P4）：Android（Quest）的 immersive app 在同一個行程裡結束一場 PCVR 串流後還要回到
    # VR 介面，但 moonlight-common-c 的 VrMultiLink 有兩把「刻意留到行程結束才刪」的鎖（trkMutex／pendMutex），
    # debug 的 cleanupPlatform() 會在每一場結束時以 activeMutexes != 0 中止整個行程。Frame／桌面版是 release，
    # 看不到這個問題；Android 這份先關掉 common-c 的斷言（正式 APK 本來就是 release）。
    # §CTRL-LOCK-ONCE（2.1.11）起那兩把鎖（以及 ControlStream 的 enetMutex／vrRecMutex）都改用
    # PltCreatePersistentMutex，不算進 activeMutexes。Quest 建置驗過之後就可以拿掉下面這一行：
    #     android: DEFINES -= LC_DEBUG
    android: DEFINES -= LC_DEBUG
}

# Older GCC versions defaulted to GNU89
*-g++|android {
    QMAKE_CFLAGS += -std=gnu99
}

# Disable unused parameter warnings on GCC and Clang
*-g++|*-clang* {
    QMAKE_CFLAGS_WARN_ON += -Wno-unused-parameter
}

# VipleStream: MP-QUIC multipath transport (opt-in)
# Enable with: qmake DEFINES+=VIPLE_MPQUIC
contains(DEFINES, VIPLE_MPQUIC) {
    # §M2a（F8）：可從 qmake 命令列覆寫（Flatpak sandbox 內的快照路徑）；預設值不變。
    isEmpty(PICOQUIC_DIR): PICOQUIC_DIR = $$PWD/../../Sunshine/third-party/picoquic/picoquic
    SOURCES += \
        $$COMMON_C_DIR/src/PlatformNetIf.c \
        $$COMMON_C_DIR/src/QuicTransport.c
    HEADERS += \
        $$COMMON_C_DIR/src/PlatformNetIf.h \
        $$COMMON_C_DIR/src/QuicTransport.h \
        $$COMMON_C_DIR/src/QuicFailoverPolicy.h \
        $$COMMON_C_DIR/src/QuicLossPolicy.h \
        $$COMMON_C_DIR/src/QuicRttPick.h \
        $$COMMON_C_DIR/src/QuicAckOnlyWatch.h \
        $$COMMON_C_DIR/src/QuicDup.h \
        $$COMMON_C_DIR/src/QuicPunch.h
    INCLUDEPATH += $$PICOQUIC_DIR
    # §REVIEW-1213 H4：QuicTransport.c 的 QUIC 憑證指紋驗證要 picotls 標頭（picotls.h、picotls/openssl.h）。
    # 預設是 picoquic 的 CMake FetchContent 抓下來的原始碼（Windows 的 build_picoquic_client.cmd、AppImage 容器都在這裡）；
    # Flatpak 由 build-viplestream.sh 傳 PICOTLS_INCDIR；Quest（android）的 QUEST_DEPS_PREFIX/include 本來就有。
    isEmpty(PICOTLS_INCDIR): PICOTLS_INCDIR = $$PICOQUIC_DIR/../build/_deps/picotls-src/include
    !android: INCLUDEPATH += $$PICOTLS_INCDIR
    win32 {
        DEFINES += _WINDOWS
        SOURCES += $$PICOQUIC_DIR/wintimeofday.c
        LIBS += -liphlpapi
    }
}
