#include <SDL.h>
#include <SDL_syswm.h>
#include <SDL_ttf.h>
#include <SDL_vulkan.h>

// 所有 Quest 版不使用的 SDL2 / SDL_ttf 函式空殼集中於此
namespace {
constexpr const char* kUnusedStubMsg = "SDL subsystem not used on Quest";
}

extern "C" {

// ── 視窗、顯示器與系統視窗管理（Quest 版虛擬無頭視窗，驅動 Session::exec） ────
struct SDL_Window {
    Uint32 id;
    int x;
    int y;
    int w;
    int h;
    Uint32 flags;
};

namespace {
Uint32 g_NextWindowId = 1;
}

const char* SDLCALL SDL_GetCurrentVideoDriver(void) { return "android"; }
int SDLCALL SDL_GetNumVideoDisplays(void) { return 1; }
int SDLCALL SDL_GetDisplayBounds(int /*displayIndex*/, SDL_Rect* rect) {
    if (rect) *rect = {0, 0, 1920, 1080};
    return 0;
}
int SDLCALL SDL_GetDisplayUsableBounds(int /*displayIndex*/, SDL_Rect* rect) {
    if (rect) *rect = {0, 0, 1920, 1080};
    return 0;
}
int SDLCALL SDL_GetNumDisplayModes(int /*displayIndex*/) { return 1; }
int SDLCALL SDL_GetDisplayMode(int /*displayIndex*/, int /*modeIndex*/, SDL_DisplayMode* mode) {
    if (mode) {
        mode->format = SDL_PIXELFORMAT_ABGR8888;
        mode->w = 1920;
        mode->h = 1080;
        mode->refresh_rate = 90;
        mode->driverdata = nullptr;
    }
    return 0;
}
int SDLCALL SDL_GetDesktopDisplayMode(int displayIndex, SDL_DisplayMode* mode) {
    return SDL_GetDisplayMode(displayIndex, 0, mode);
}
int SDLCALL SDL_GetCurrentDisplayMode(int displayIndex, SDL_DisplayMode* mode) {
    return SDL_GetDisplayMode(displayIndex, 0, mode);
}
SDL_Window* SDLCALL SDL_CreateWindow(const char* /*title*/, int x, int y, int w, int h, Uint32 flags) {
    auto* win = new SDL_Window{};
    win->id = g_NextWindowId++;
    win->x = x;
    win->y = y;
    win->w = w > 0 ? w : 1920;
    win->h = h > 0 ? h : 1080;
    win->flags = flags;
    if ((flags & SDL_WINDOW_HIDDEN) == 0) {
        SDL_Event ev{};
        ev.type = SDL_WINDOWEVENT;
        ev.window.windowID = win->id;
        ev.window.event = SDL_WINDOWEVENT_SHOWN;
        SDL_PushEvent(&ev);
    }
    return win;
}
void SDLCALL SDL_DestroyWindow(SDL_Window* window) { delete window; }
Uint32 SDLCALL SDL_GetWindowID(SDL_Window* window) { return window ? window->id : 0; }
Uint32 SDLCALL SDL_GetWindowFlags(SDL_Window* window) { return window ? window->flags : 0; }
int SDLCALL SDL_GetWindowDisplayIndex(SDL_Window* /*window*/) { return 0; }
int SDLCALL SDL_SetWindowDisplayMode(SDL_Window* /*window*/, const SDL_DisplayMode* /*mode*/) { return 0; }
int SDLCALL SDL_GetWindowDisplayMode(SDL_Window* /*window*/, SDL_DisplayMode* mode) {
    return SDL_GetDisplayMode(0, 0, mode);
}
void SDLCALL SDL_SetWindowIcon(SDL_Window* /*window*/, SDL_Surface* /*icon*/) {}
void SDLCALL SDL_SetWindowPosition(SDL_Window* window, int x, int y) {
    if (window) { window->x = x; window->y = y; }
}
void SDLCALL SDL_GetWindowPosition(SDL_Window* window, int* x, int* y) {
    if (x) *x = window ? window->x : 0;
    if (y) *y = window ? window->y : 0;
}
void SDLCALL SDL_SetWindowSize(SDL_Window* window, int w, int h) {
    if (window) { window->w = w; window->h = h; }
}
void SDLCALL SDL_GetWindowSize(SDL_Window* window, int* w, int* h) {
    if (w) *w = window ? window->w : 0;
    if (h) *h = window ? window->h : 0;
}
void SDLCALL SDL_MinimizeWindow(SDL_Window* /*window*/) {}
int SDLCALL SDL_SetWindowFullscreen(SDL_Window* window, Uint32 flags) {
    if (window) window->flags = (window->flags & ~SDL_WINDOW_FULLSCREEN_DESKTOP) | flags;
    return 0;
}
void SDLCALL SDL_SetWindowGrab(SDL_Window* /*window*/, SDL_bool /*grabbed*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_SetWindowKeyboardGrab(SDL_Window* /*window*/, SDL_bool /*grabbed*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_SetWindowMouseGrab(SDL_Window* /*window*/, SDL_bool /*grabbed*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_SetWindowMouseRect(SDL_Window* /*window*/, const SDL_Rect* /*rect*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_bool SDLCALL SDL_GetWindowWMInfo(SDL_Window* /*window*/, SDL_SysWMinfo* /*info*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
void SDLCALL SDL_DisableScreenSaver(void) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_EnableScreenSaver(void) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用

// ── 2D Renderer 與 Surface（Quest 版不用） ──────────────────────────────────
int SDLCALL SDL_GetNumRenderDrivers(void) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GetRenderDriverInfo(int /*index*/, SDL_RendererInfo* /*info*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_Renderer* SDLCALL SDL_CreateRenderer(SDL_Window* /*window*/, int /*index*/, Uint32 /*flags*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_DestroyRenderer(SDL_Renderer* /*renderer*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GetRendererInfo(SDL_Renderer* /*renderer*/, SDL_RendererInfo* /*info*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GetRendererOutputSize(SDL_Renderer* /*renderer*/, int* w, int* h) { if (w) *w = 0; if (h) *h = 0; return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_Texture* SDLCALL SDL_CreateTexture(SDL_Renderer* /*renderer*/, Uint32 /*format*/, int /*access*/, int /*w*/, int /*h*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_Texture* SDLCALL SDL_CreateTextureFromSurface(SDL_Renderer* /*renderer*/, SDL_Surface* /*surface*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_DestroyTexture(SDL_Texture* /*texture*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_SetTextureBlendMode(SDL_Texture* /*texture*/, SDL_BlendMode /*blendMode*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_SetTextureScaleMode(SDL_Texture* /*texture*/, SDL_ScaleMode /*scaleMode*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_LockTexture(SDL_Texture* /*texture*/, const SDL_Rect* /*rect*/, void** /*pixels*/, int* /*pitch*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_UnlockTexture(SDL_Texture* /*texture*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_UpdateYUVTexture(SDL_Texture* /*texture*/, const SDL_Rect* /*rect*/, const Uint8* /*Yplane*/, int /*Ypitch*/, const Uint8* /*Uplane*/, int /*Upitch*/, const Uint8* /*Vplane*/, int /*Vpitch*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_UpdateNVTexture(SDL_Texture* /*texture*/, const SDL_Rect* /*rect*/, const Uint8* /*Yplane*/, int /*Ypitch*/, const Uint8* /*UVplane*/, int /*UVpitch*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_SetRenderDrawColor(SDL_Renderer* /*renderer*/, Uint8 /*r*/, Uint8 /*g*/, Uint8 /*b*/, Uint8 /*a*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_RenderClear(SDL_Renderer* /*renderer*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_RenderCopy(SDL_Renderer* /*renderer*/, SDL_Texture* /*texture*/, const SDL_Rect* /*srcrect*/, const SDL_Rect* /*dstrect*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_RenderPresent(SDL_Renderer* /*renderer*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_RenderSetViewport(SDL_Renderer* /*renderer*/, const SDL_Rect* /*rect*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_RenderGetViewport(SDL_Renderer* /*renderer*/, SDL_Rect* rect) { if (rect) *rect = {0, 0, 0, 0}; SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_MODE /*mode*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_Surface* SDLCALL SDL_CreateRGBSurfaceWithFormat(Uint32 /*flags*/, int /*width*/, int /*height*/, int /*depth*/, Uint32 /*format*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_Surface* SDLCALL SDL_CreateRGBSurfaceWithFormatFrom(void* /*pixels*/, int /*width*/, int /*height*/, int /*depth*/, int /*pitch*/, Uint32 /*format*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_FreeSurface(SDL_Surface* /*surface*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_SetSurfaceBlendMode(SDL_Surface* /*surface*/, SDL_BlendMode /*blendMode*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_FillRect(SDL_Surface* /*dst*/, const SDL_Rect* /*rect*/, Uint32 /*color*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_UpperBlit(SDL_Surface* /*src*/, const SDL_Rect* /*srcrect*/, SDL_Surface* /*dst*/, SDL_Rect* /*dstrect*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_ConvertPixels(int /*width*/, int /*height*/, Uint32 /*src_format*/, const void* /*src*/, int /*src_pitch*/, Uint32 /*dst_format*/, void* /*dst*/, int /*dst_pitch*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_PremultiplyAlpha(int /*width*/, int /*height*/, Uint32 /*src_format*/, const void* /*src*/, int /*src_pitch*/, Uint32 /*dst_format*/, void* /*dst*/, int /*dst_pitch*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_UnionRect(const SDL_Rect* /*A*/, const SDL_Rect* /*B*/, SDL_Rect* result) { if (result) *result = {0, 0, 0, 0}; SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用

// ── OpenGL 與 Vulkan 視窗介面（Quest 版不用） ────────────────────────────────
SDL_GLContext SDLCALL SDL_GL_CreateContext(SDL_Window* /*window*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_GL_DeleteContext(SDL_GLContext /*context*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GL_MakeCurrent(SDL_Window* /*window*/, SDL_GLContext /*context*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GL_SetAttribute(SDL_GLattr /*attr*/, int /*value*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GL_GetAttribute(SDL_GLattr /*attr*/, int* value) { if (value) *value = 0; return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GL_SetSwapInterval(int /*interval*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_GL_GetDrawableSize(SDL_Window* /*window*/, int* w, int* h) { if (w) *w = 0; if (h) *h = 0; SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_GL_SwapWindow(SDL_Window* /*window*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_bool SDLCALL SDL_GL_ExtensionSupported(const char* /*extension*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
int SDLCALL SDL_GL_BindTexture(SDL_Texture* /*texture*/, float* /*texw*/, float* /*texh*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GL_UnbindTexture(SDL_Texture* /*texture*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_Vulkan_LoadLibrary(const char* /*path*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void* SDLCALL SDL_Vulkan_GetVkGetInstanceProcAddr(void) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_Vulkan_UnloadLibrary(void) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_bool SDLCALL SDL_Vulkan_GetInstanceExtensions(SDL_Window* /*window*/, unsigned int* pCount, const char** /*pNames*/) { if (pCount) *pCount = 0; SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
SDL_bool SDLCALL SDL_Vulkan_CreateSurface(SDL_Window* /*window*/, VkInstance /*instance*/, VkSurfaceKHR* surface) { if (surface) *surface = 0; SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
void SDLCALL SDL_Vulkan_GetDrawableSize(SDL_Window* /*window*/, int* w, int* h) { if (w) *w = 0; if (h) *h = 0; SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用

// ── 鍵盤、滑鼠、觸控與剪貼簿（Quest 版不用） ──────────────────────────────────
SDL_Keymod SDLCALL SDL_GetModState(void) { SDL_SetError("%s", kUnusedStubMsg); return KMOD_NONE; } // Quest 版不用
void SDLCALL SDL_StopTextInput(void) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_ShowCursor(int /*toggle*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
Uint32 SDLCALL SDL_GetMouseState(int* x, int* y) { if (x) *x = 0; if (y) *y = 0; SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
Uint32 SDLCALL SDL_GetGlobalMouseState(int* x, int* y) { if (x) *x = 0; if (y) *y = 0; SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
int SDLCALL SDL_SetRelativeMouseMode(SDL_bool /*enabled*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_bool SDLCALL SDL_GetRelativeMouseMode(void) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
int SDLCALL SDL_CaptureMouse(SDL_bool /*enabled*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GetNumTouchDevices(void) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
SDL_TouchID SDLCALL SDL_GetTouchDevice(int /*index*/) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
const char* SDLCALL SDL_GetTouchName(int /*index*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_TouchDeviceType SDLCALL SDL_GetTouchDeviceType(SDL_TouchID /*touchID*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_TOUCH_DEVICE_INVALID; } // Quest 版不用
int SDLCALL SDL_GetNumTouchFingers(SDL_TouchID /*touchID*/) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
SDL_Finger* SDLCALL SDL_GetTouchFinger(SDL_TouchID /*touchID*/, int /*index*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_bool SDLCALL SDL_HasClipboardText(void) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
char* SDLCALL SDL_GetClipboardText(void) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用

// ── 搖桿、遊戲手把、震動與 HIDAPI（Quest 版不用） ─────────────────────────────
int SDLCALL SDL_NumJoysticks(void) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_JoystickUpdate(void) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
const char* SDLCALL SDL_JoystickNameForIndex(int /*device_index*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_JoystickGUID SDLCALL SDL_JoystickGetDeviceGUID(int /*device_index*/) { SDL_JoystickGUID g = {}; SDL_SetError("%s", kUnusedStubMsg); return g; } // Quest 版不用
Uint16 SDLCALL SDL_JoystickGetDeviceVendor(int /*device_index*/) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
SDL_Joystick* SDLCALL SDL_JoystickOpen(int /*device_index*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_JoystickClose(SDL_Joystick* /*joystick*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_JoystickGUID SDLCALL SDL_JoystickGetGUID(SDL_Joystick* /*joystick*/) { SDL_JoystickGUID g = {}; SDL_SetError("%s", kUnusedStubMsg); return g; } // Quest 版不用
void SDLCALL SDL_JoystickGetGUIDString(SDL_JoystickGUID /*guid*/, char* pszGUID, int cbGUID) { if (pszGUID && cbGUID > 0) pszGUID[0] = '\0'; SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_JoystickID SDLCALL SDL_JoystickInstanceID(SDL_Joystick* /*joystick*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_JoystickNumAxes(SDL_Joystick* /*joystick*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_JoystickNumHats(SDL_Joystick* /*joystick*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_JoystickNumButtons(SDL_Joystick* /*joystick*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_JoystickPowerLevel SDLCALL SDL_JoystickCurrentPowerLevel(SDL_Joystick* /*joystick*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_JOYSTICK_POWER_UNKNOWN; } // Quest 版不用
SDL_bool SDLCALL SDL_IsGameController(int /*joystick_index*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
int SDLCALL SDL_GameControllerAddMapping(const char* /*mappingString*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
// §REVIEW-1215 R054：Quest 沒有 SDL 手把映射可載入，回 0（成功但無新增）而非 -1，避免 MappingManager 誤判檔案損壞並刪快取
int SDLCALL SDL_GameControllerAddMappingsFromRW(SDL_RWops* /*rw*/, int /*freerw*/) { return 0; } // Quest 版不用
char* SDLCALL SDL_GameControllerMapping(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_GameController* SDLCALL SDL_GameControllerOpen(int /*joystick_index*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_GameController* SDLCALL SDL_GameControllerFromInstanceID(SDL_JoystickID /*joyid*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_GameControllerClose(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
const char* SDLCALL SDL_GameControllerName(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_GameControllerType SDLCALL SDL_GameControllerGetType(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_CONTROLLER_TYPE_UNKNOWN; } // Quest 版不用
int SDLCALL SDL_GameControllerGetPlayerIndex(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return -1; } // Quest 版不用
void SDLCALL SDL_GameControllerSetPlayerIndex(SDL_GameController* /*gamecontroller*/, int /*player_index*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
Uint16 SDLCALL SDL_GameControllerGetVendor(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
Uint16 SDLCALL SDL_GameControllerGetProduct(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
SDL_Joystick* SDLCALL SDL_GameControllerGetJoystick(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_GameControllerUpdate(void) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_GameControllerButtonBind SDLCALL SDL_GameControllerGetBindForAxis(SDL_GameController* /*gamecontroller*/, SDL_GameControllerAxis /*axis*/) { SDL_GameControllerButtonBind b = {}; SDL_SetError("%s", kUnusedStubMsg); return b; } // Quest 版不用
SDL_GameControllerButtonBind SDLCALL SDL_GameControllerGetBindForButton(SDL_GameController* /*gamecontroller*/, SDL_GameControllerButton /*button*/) { SDL_GameControllerButtonBind b = {}; SDL_SetError("%s", kUnusedStubMsg); return b; } // Quest 版不用
Sint16 SDLCALL SDL_GameControllerGetAxis(SDL_GameController* /*gamecontroller*/, SDL_GameControllerAxis /*axis*/) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
SDL_bool SDLCALL SDL_GameControllerHasButton(SDL_GameController* /*gamecontroller*/, SDL_GameControllerButton /*button*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
int SDLCALL SDL_GameControllerGetNumTouchpads(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
int SDLCALL SDL_GameControllerRumble(SDL_GameController* /*gamecontroller*/, Uint16 /*low_frequency_rumble*/, Uint16 /*high_frequency_rumble*/, Uint32 /*duration_ms*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GameControllerRumbleTriggers(SDL_GameController* /*gamecontroller*/, Uint16 /*left_rumble*/, Uint16 /*right_rumble*/, Uint32 /*duration_ms*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_bool SDLCALL SDL_GameControllerHasRumble(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
SDL_bool SDLCALL SDL_GameControllerHasRumbleTriggers(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
SDL_bool SDLCALL SDL_GameControllerHasLED(SDL_GameController* /*gamecontroller*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
int SDLCALL SDL_GameControllerSetLED(SDL_GameController* /*gamecontroller*/, Uint8 /*red*/, Uint8 /*green*/, Uint8 /*blue*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_GameControllerSendEffect(SDL_GameController* /*gamecontroller*/, const void* /*data*/, int /*size*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_bool SDLCALL SDL_GameControllerHasSensor(SDL_GameController* /*gamecontroller*/, SDL_SensorType /*type*/) { SDL_SetError("%s", kUnusedStubMsg); return SDL_FALSE; } // Quest 版不用
int SDLCALL SDL_GameControllerSetSensorEnabled(SDL_GameController* /*gamecontroller*/, SDL_SensorType /*type*/, SDL_bool /*enabled*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_Haptic* SDLCALL SDL_HapticOpenFromJoystick(SDL_Joystick* /*joystick*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_HapticClose(SDL_Haptic* /*haptic*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
unsigned int SDLCALL SDL_HapticQuery(SDL_Haptic* /*haptic*/) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
int SDLCALL SDL_HapticNewEffect(SDL_Haptic* /*haptic*/, SDL_HapticEffect* /*effect*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_HapticRunEffect(SDL_Haptic* /*haptic*/, int /*effect*/, Uint32 /*iterations*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
void SDLCALL SDL_HapticDestroyEffect(SDL_Haptic* /*haptic*/, int /*effect*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_HapticRumbleSupported(SDL_Haptic* /*haptic*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_HapticRumbleInit(SDL_Haptic* /*haptic*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_HapticRumblePlay(SDL_Haptic* /*haptic*/, float /*strength*/, Uint32 /*length*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_HapticRumbleStop(SDL_Haptic* /*haptic*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_hid_init(void) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_hid_exit(void) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
Uint32 SDLCALL SDL_hid_device_change_count(void) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
SDL_hid_device_info* SDLCALL SDL_hid_enumerate(unsigned short /*vendor_id*/, unsigned short /*product_id*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_hid_free_enumeration(SDL_hid_device_info* /*devs*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_hid_device* SDLCALL SDL_hid_open_path(const char* /*path*/, int /*bExclusive*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_hid_close(SDL_hid_device* /*dev*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_hid_read(SDL_hid_device* /*dev*/, unsigned char* /*data*/, size_t /*length*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_hid_set_nonblocking(SDL_hid_device* /*dev*/, int /*nonblock*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_hid_send_feature_report(SDL_hid_device* /*dev*/, const unsigned char* /*data*/, size_t /*length*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL SDL_hid_get_feature_report(SDL_hid_device* /*dev*/, unsigned char* /*data*/, size_t /*length*/) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用

// ── 動態載入與 RWops（Quest 版不用） ──────────────────────────────────────────
void* SDLCALL SDL_LoadObject(const char* /*sofile*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void* SDLCALL SDL_LoadFunction(void* /*handle*/, const char* /*name*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL SDL_UnloadObject(void* /*handle*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_RWops* SDLCALL SDL_RWFromConstMem(const void* /*mem*/, int /*size*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用

// ── SDL_ttf（Quest 版不用） ─────────────────────────────────────────────────
int SDLCALL TTF_Init(void) { return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL TTF_WasInit(void) { SDL_SetError("%s", kUnusedStubMsg); return 0; } // Quest 版不用
void SDLCALL TTF_Quit(void) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
TTF_Font* SDLCALL TTF_OpenFont(const char* /*file*/, int /*ptsize*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
TTF_Font* SDLCALL TTF_OpenFontRW(SDL_RWops* /*src*/, int /*freesrc*/, int /*ptsize*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
void SDLCALL TTF_CloseFont(TTF_Font* /*font*/) { SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
int SDLCALL TTF_SizeUTF8(TTF_Font* /*font*/, const char* /*text*/, int* w, int* h) { if (w) *w = 0; if (h) *h = 0; return SDL_SetError("%s", kUnusedStubMsg); } // Quest 版不用
SDL_Surface* SDLCALL TTF_RenderText_Blended(TTF_Font* /*font*/, const char* /*text*/, SDL_Color /*fg*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_Surface* SDLCALL TTF_RenderUTF8_Blended(TTF_Font* /*font*/, const char* /*text*/, SDL_Color /*fg*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用
SDL_Surface* SDLCALL TTF_RenderUTF8_Blended_Wrapped(TTF_Font* /*font*/, const char* /*text*/, SDL_Color /*fg*/, Uint32 /*wrapLength*/) { SDL_SetError("%s", kUnusedStubMsg); return nullptr; } // Quest 版不用

} // extern "C"
