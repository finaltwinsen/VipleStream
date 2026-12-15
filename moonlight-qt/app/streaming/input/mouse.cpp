#include "input.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include "streaming/streamutils.h"
#include "streaming/xr/xrhotkeyevent.h"  // §XR-HOTKEYS

void SdlInputHandler::handleMouseButtonEvent(SDL_MouseButtonEvent* event)
{
    int button;

    if (event->which == SDL_TOUCH_MOUSEID) {
        // Ignore synthetic mouse events
        return;
    }
    else if (!isCaptureActive()) {
        if (event->button == SDL_BUTTON_LEFT && event->state == SDL_RELEASED &&
                isMouseInVideoRegion(event->x, event->y)) {
            // Capture the mouse again if clicked when unbound.
            // We start capture on left button released instead of
            // pressed to avoid sending an errant mouse button released
            // event to the host when clicking into our window (since
            // the pressed event was consumed by this code).
            setCaptureActive(true);
        }

        // Not capturing
        return;
    }
    else if (m_AbsoluteMouseMode && !isMouseInVideoRegion(event->x, event->y) && event->state == SDL_PRESSED) {
        // Ignore button presses outside the video region, but allow button releases
        return;
    }

    switch (event->button)
    {
        case SDL_BUTTON_LEFT:
            button = BUTTON_LEFT;
            break;
        case SDL_BUTTON_MIDDLE:
            button = BUTTON_MIDDLE;
            break;
        case SDL_BUTTON_RIGHT:
            button = BUTTON_RIGHT;
            break;
        case SDL_BUTTON_X1:
            button = BUTTON_X1;
            break;
        case SDL_BUTTON_X2:
            button = BUTTON_X2;
            break;
        default:
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Unhandled button event: %d",
                        event->button);
            return;
    }

    if (m_SwapMouseButtons) {
        if (button == BUTTON_RIGHT)
            button = BUTTON_LEFT;
        else if (button == BUTTON_LEFT)
            button = BUTTON_RIGHT;
    }

    LiSendMouseButtonEvent(event->state == SDL_PRESSED ?
                               BUTTON_ACTION_PRESS :
                               BUTTON_ACTION_RELEASE,
                           button);
}

void SdlInputHandler::handleMouseMotionEvent(SDL_MouseMotionEvent* event)
{
    if (!isCaptureActive()) {
        // Not capturing
        return;
    }
    else if (event->which == SDL_TOUCH_MOUSEID) {
        // Ignore synthetic mouse events
        return;
    }

    // Batch all pending mouse motion events to save CPU time
    Sint32 x = event->x, y = event->y, xrel = event->xrel, yrel = event->yrel;
    SDL_Event nextEvent;
    while (SDL_PeepEvents(&nextEvent, 1, SDL_GETEVENT, SDL_MOUSEMOTION, SDL_MOUSEMOTION) > 0) {
        event = &nextEvent.motion;

        // Ignore synthetic mouse events
        if (event->which != SDL_TOUCH_MOUSEID) {
            x = event->x;
            y = event->y;
            xrel += event->xrel;
            yrel += event->yrel;
        }
    }

    // We should not reference the original event anymore
    event = nullptr;

    if (m_AbsoluteMouseMode) {
        int windowWidth, windowHeight;
        SDL_GetWindowSize(m_Window, &windowWidth, &windowHeight);

        SDL_Rect src, dst;
        bool mouseInVideoRegion;

        src.x = src.y = 0;
        src.w = m_StreamWidth;
        src.h = m_StreamHeight;

        dst.x = dst.y = 0;
        dst.w = windowWidth;
        dst.h = windowHeight;

        // Use the stream and window sizes to determine the video region
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        mouseInVideoRegion = isMouseInVideoRegion(x, y, windowWidth, windowHeight);

        // Clamp motion to the video region
        x = qMin(qMax(x - dst.x, 0), dst.w);
        y = qMin(qMax(y - dst.y, 0), dst.h);

        // Send the mouse position update if one of the following is true:
        // a) it is in the video region now
        // b) it just left the video region (to ensure the mouse is clamped to the video boundary)
        // c) a mouse button is still down from before the cursor left the video region (to allow smooth dragging)
        Uint32 buttonState = SDL_GetMouseState(nullptr, nullptr);
        if (buttonState == 0) {
            if (m_PendingMouseButtonsAllUpOnVideoRegionLeave) {
                // Stop capturing the mouse now
                SDL_CaptureMouse(SDL_FALSE);
                m_PendingMouseButtonsAllUpOnVideoRegionLeave = false;
            }
        }
        if (mouseInVideoRegion || m_MouseWasInVideoRegion || m_PendingMouseButtonsAllUpOnVideoRegionLeave) {
            LiSendMousePositionEvent((short)x, (short)y, dst.w, dst.h);
        }

        // Adjust the cursor visibility if applicable
        if (mouseInVideoRegion ^ m_MouseWasInVideoRegion) {
            SDL_ShowCursor((mouseInVideoRegion && m_MouseCursorCapturedVisibilityState == SDL_DISABLE) ? SDL_DISABLE : SDL_ENABLE);
            if (!mouseInVideoRegion && buttonState != 0) {
                // If we still have a button pressed on leave, wait for that to come up
                // before we stop sending mouse position events.
                m_PendingMouseButtonsAllUpOnVideoRegionLeave = true;
            }
        }

        m_MouseWasInVideoRegion = mouseInVideoRegion;
    }
    else {
        // 協定是 short；超出範圍的 Sint32 窄化會反向暴衝，先夾住（opt B047）
        LiSendMouseMoveEvent((short)qBound<Sint32>(-32768, xrel, 32767), (short)qBound<Sint32>(-32768, yrel, 32767));
    }
}

void SdlInputHandler::handleMouseWheelEvent(SDL_MouseWheelEvent* event)
{
    if (!isCaptureActive()) {
        // Not capturing
        return;
    }
    else if (event->which == SDL_TOUCH_MOUSEID) {
        // Ignore synthetic mouse events
        return;
    }

    if (m_AbsoluteMouseMode) {
        int mouseX, mouseY;
        SDL_GetMouseState(&mouseX, &mouseY);
        if (!isMouseInVideoRegion(mouseX, mouseY)) {
            // Ignore scroll events outside the video region
            return;
        }
    }

#if SDL_VERSION_ATLEAST(2, 0, 18)
    if (event->preciseY != 0.0f) {
        // Invert the scroll direction if needed
        if (m_ReverseScrollDirection) {
            event->preciseY = -event->preciseY;
        }

#ifdef Q_OS_DARWIN
        // HACK: Clamp the scroll values on macOS to prevent OS scroll acceleration
        // from generating wild scroll deltas when scrolling quickly.
        event->preciseY = SDL_clamp(event->preciseY, -1.0f, 1.0f);
#endif

        LiSendHighResScrollEvent((short)(event->preciseY * 120)); // WHEEL_DELTA
    }

    if (event->preciseX != 0.0f) {
        // Invert the scroll direction if needed
        if (m_ReverseScrollDirection) {
            event->preciseX = -event->preciseX;   // 原本誤用 Y 軸（opt B047）
        }

#ifdef Q_OS_DARWIN
        // HACK: Clamp the scroll values on macOS to prevent OS scroll acceleration
        // from generating wild scroll deltas when scrolling quickly.
        event->preciseX = SDL_clamp(event->preciseX, -1.0f, 1.0f);
#endif

        LiSendHighResHScrollEvent((short)(event->preciseX * 120)); // WHEEL_DELTA
    }
#else
    if (event->y != 0) {
        // Invert the scroll direction if needed
        if (m_ReverseScrollDirection) {
            event->y = -event->y;
        }

#ifdef Q_OS_DARWIN
        // See comment above
        event->y = SDL_clamp(event->y, -1, 1);
#endif

        LiSendScrollEvent((signed char)event->y);
    }

    if (event->x != 0) {
        // Invert the scroll direction if needed
        if (m_ReverseScrollDirection) {
            event->x = -event->x;
        }

#ifdef Q_OS_DARWIN
        // See comment above
        event->x = SDL_clamp(event->x, -1, 1);
#endif

        LiSendHScrollEvent((signed char)event->x);
    }
#endif
}

bool SdlInputHandler::isMouseInVideoRegion(int mouseX, int mouseY, int windowWidth, int windowHeight)
{
    SDL_Rect src, dst;

    if (windowWidth < 0 || windowHeight < 0) {
        SDL_GetWindowSize(m_Window, &windowWidth, &windowHeight);
    }

    src.x = src.y = 0;
    src.w = m_StreamWidth;
    src.h = m_StreamHeight;

    dst.x = dst.y = 0;
    dst.w = windowWidth;
    dst.h = windowHeight;

    // Use the stream and window sizes to determine the video region
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    return (mouseX >= dst.x && mouseX <= dst.x + dst.w) &&
           (mouseY >= dst.y && mouseY <= dst.y + dst.h);
}

void SdlInputHandler::updatePointerRegionLock()
{
    // Pointer region lock is irrelevant in relative mouse mode
    if (SDL_GetRelativeMouseMode()) {
        return;
    }

    // Our pointer lock behavior tracks with the fullscreen mode unless the user has
    // toggled it themselves using the keyboard shortcut. If that's the case, they
    // have full control over it and we don't touch it anymore.
    if (!m_PointerRegionLockToggledByUser) {
        // Lock the pointer in true full-screen mode or in any fullscreen mode when only a single monitor is present
        Uint32 fullscreenFlags = SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
        m_PointerRegionLockActive = (fullscreenFlags == SDL_WINDOW_FULLSCREEN) ||
                                    (fullscreenFlags != 0 && SDL_GetNumVideoDisplays() == 1);
    }

    // If region lock is enabled, grab the cursor so it can't accidentally leave our window.
    if (isCaptureActive() && m_PointerRegionLockActive) {
#if SDL_VERSION_ATLEAST(2, 0, 18)
        SDL_Rect src, dst;

        src.x = src.y = 0;
        src.w = m_StreamWidth;
        src.h = m_StreamHeight;

        dst.x = dst.y = 0;
        SDL_GetWindowSize(m_Window, &dst.w, &dst.h);

        // VipleStream §INPUT.linux: GNOME/X11 fullscreen timing guard.
        //
        // On GNOME with X11, SDL_GetWindowSize() can transiently return a
        // size smaller than the full display (e.g. 3072x1680 instead of
        // 3072x1728) when the top panel or dock is momentarily visible
        // during fullscreen transitions or focus changes.  If we lock the
        // mouse rect to this smaller region, the cursor gets physically
        // stuck above the bottom edge — and the rect is never updated
        // because no further window event fires after GNOME re-hides the
        // panel.
        //
        // Fix: when in fullscreen mode, cross-check SDL_GetWindowSize()
        // against the desktop display mode.  If the window reports smaller
        // than the display, use the display dimensions instead.
        Uint32 fullscreenFlags = SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
        if (fullscreenFlags != 0) {
            int displayIndex = SDL_GetWindowDisplayIndex(m_Window);
            SDL_DisplayMode desktopMode;
            if (displayIndex >= 0 && SDL_GetDesktopDisplayMode(displayIndex, &desktopMode) == 0) {
                if (dst.w < desktopMode.w || dst.h < desktopMode.h) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-INPUT] Pointer region lock: SDL_GetWindowSize returned %dx%d "
                                "but display mode is %dx%d — using display mode to prevent cursor "
                                "from being stuck above the bottom edge (GNOME panel timing issue)",
                                dst.w, dst.h, desktopMode.w, desktopMode.h);
                    dst.w = desktopMode.w;
                    dst.h = desktopMode.h;
                }
            }
        }

        // Use the stream and window sizes to determine the video region
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        // SDL 2.0.18 lets us lock the cursor to a specific region
        SDL_SetWindowMouseRect(m_Window, &dst);

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-INPUT] Pointer region lock SET: rect={%d,%d,%d,%d} "
                    "stream=%dx%d absMode=%d",
                    dst.x, dst.y, dst.w, dst.h,
                    m_StreamWidth, m_StreamHeight,
                    (int)m_AbsoluteMouseMode);
#elif SDL_VERSION_ATLEAST(2, 0, 15)
        // SDL 2.0.15 only lets us lock the cursor to the whole window
        SDL_SetWindowMouseGrab(m_Window, SDL_TRUE);
#else
        SDL_SetWindowGrab(m_Window, SDL_TRUE);
#endif
    }
    else {
        // Allow the cursor to leave the bounds of our video region or window
#if SDL_VERSION_ATLEAST(2, 0, 18)
        SDL_SetWindowMouseRect(m_Window, nullptr);
#elif SDL_VERSION_ATLEAST(2, 0, 15)
        SDL_SetWindowMouseGrab(m_Window, SDL_FALSE);
#else
        SDL_SetWindowGrab(m_Window, SDL_FALSE);
#endif
    }
}

// §VR M3a X4：XR 射線滑鼠。座標以串流解析度為參考（host 依自己的桌面縮放），與 abstouch 的
// LiSendMousePositionEvent 用法一致。
void SdlInputHandler::handleXrPointer(uint16_t u16, uint16_t v16)
{
    if (m_StreamWidth <= 0 || m_StreamHeight <= 0) {
        return;
    }
    const int x = (int)((uint32_t)u16 * (uint32_t)(m_StreamWidth - 1) / 65535u);
    const int y = (int)((uint32_t)v16 * (uint32_t)(m_StreamHeight - 1) / 65535u);
    LiSendMousePositionEvent((short)x, (short)y, (short)m_StreamWidth, (short)m_StreamHeight);
}

void SdlInputHandler::handleXrButton(int button, bool pressed)
{
    // §REVIEW-1215 R055：呼叫端只有 session.cpp 的 XR inputSink（xrinput 只送 BUTTON_LEFT／BUTTON_RIGHT），
    // 不是外部輸入，不需再加白名單。
    LiSendMouseButtonEvent(pressed ? BUTTON_ACTION_PRESS : BUTTON_ACTION_RELEASE, button);
}

// §VR M3a：XR 虛擬鍵盤。VK 與修飾鍵由螢幕鍵盤依實體按鍵的順序產生（修飾鍵先按後放），這裡直接送出。
// §KBD-IME-STATE：flags 原樣交給 host（「中/英」帶 VIPLE_KBE_FLAG_IME_TOGGLE；其餘為 0）。
void SdlInputHandler::handleXrKey(int vk, bool down, uint8_t modifiers, uint8_t flags)
{
    // §XR-HOTKEYS／§XR-SCREEN-SIZE（2026-12-01）：頭盔的虛擬鍵盤也認 Ctrl+Alt+Shift＋「+」／「-」／H（頭盔上 2D 串流的子行程沒有
    // 平面視窗，實體鍵盤收不到，虛擬鍵盤是唯一的鍵盤）。主鍵盤的 =／+、- 與數字鍵盤的 +／- 都認；這一顆不送給 host
    constexpr uint8_t kAll3 = MODIFIER_CTRL | MODIFIER_ALT | MODIFIER_SHIFT;
    if (xrhotkeys::g_Active.load(std::memory_order_relaxed) && (modifiers & kAll3) == kAll3) {
        xrhotkeys::Action a = xrhotkeys::Action::None;
        if (vk == 0xBB /* VK_OEM_PLUS */ || vk == 0x6B /* VK_ADD */) {
            a = xrhotkeys::Action::SizeUp;
        }
        else if (vk == 0xBD /* VK_OEM_MINUS */ || vk == 0x6D /* VK_SUBTRACT */) {
            a = xrhotkeys::Action::SizeDown;
        }
        else if (vk == 'H') {
            a = xrhotkeys::Action::Help;
        }
        if (a != xrhotkeys::Action::None) {
            if (down) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] virtual keyboard combo: action %d", static_cast<int>(a));
                xrhotkeys::postAction(a, xrhotkeys::Kind::VrController);
            }
            return;
        }
    }
    // §REVIEW-1215 R055：vk 只來自 XrKeyboard 表的鍵值／修飾鍵常數（不是外部輸入），短整數轉型安全。
    LiSendKeyboardEvent2((short)vk, down ? KEY_ACTION_DOWN : KEY_ACTION_UP, (char)modifiers, (char)flags);
}

void SdlInputHandler::handleXrScroll(int amount)
{
    if (amount > 32767) amount = 32767;
    if (amount < -32768) amount = -32768;
    LiSendHighResScrollEvent((short)amount);
}
