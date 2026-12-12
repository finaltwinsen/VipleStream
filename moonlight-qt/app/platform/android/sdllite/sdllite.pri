# Quest 版精簡 SDL2 相容層（sdl-lite）
DEFINES += SDL_MAIN_HANDLED

INCLUDEPATH += $$PWD/include/SDL2

SOURCES += \
    $$PWD/sdllite_core.cpp \
    $$PWD/sdllite_thread.cpp \
    $$PWD/sdllite_events_timer.cpp \
    $$PWD/sdllite_audio.cpp \
    $$PWD/sdllite_stubs.cpp

LIBS += -llog -laaudio
