#pragma once

#include "SDL_compat.h"

class QScreen;

class StreamUtils
{
public:
    static
    Uint32 getPlatformWindowFlags();

    static
    void scaleSourceToDestinationSurface(SDL_Rect* src, SDL_Rect* dst);

    static
    void screenSpaceToNormalizedDeviceCoords(SDL_FRect* rect, int viewportWidth, int viewportHeight);

    static
    void screenSpaceToNormalizedDeviceCoords(SDL_Rect* src, SDL_FRect* dst, int viewportWidth, int viewportHeight);

    static
    bool getNativeDesktopMode(int displayIndex, SDL_DisplayMode* mode, SDL_Rect* safeArea);

    static
    int getDisplayRefreshRate(SDL_Window* window);

    // §REVIEW-1224 P6-1: actual (fractional) refresh rate of the display the window is on, 0 if unknown.
    // Pass the Qt screen of the same display; only Linux uses it. Call from the main thread.
    static
    double getExactDisplayRefreshRate(SDL_Window* window, QScreen* screen);

#ifdef _WIN32
    // Same, by HWND. Only Win32 calls, so any thread may use it. Not cheap while a mode change is in progress.
    static
    double getExactMonitorRefreshRate(void* hwnd);
#endif

    static
    bool hasFastAes();

    static
    int getDrmFdForWindow(SDL_Window* window, bool* needsClose);

    static
    int getDrmFd(bool preferRenderNode);

    static
    void enterAsyncLoggingMode();

    static
    void exitAsyncLoggingMode();
};
