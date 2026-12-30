#include "input.h"

#include <Limelight.h>
#include <QScopeGuard>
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

    bool heldChanged = false;
    // §CLIENT-CURSOR：記住按鍵是否按著（模式決定的輸入：按著時延後由相對切到本機指標）
    if (event->button >= SDL_BUTTON_LEFT && event->button <= SDL_BUTTON_X2) {
        const Uint32 bit = 1u << (event->button - SDL_BUTTON_LEFT);
        if (event->state == SDL_PRESSED) {
            m_ClientCursorButtonMask |= bit;
        }
        else {
            m_ClientCursorButtonMask &= ~bit;
        }
        const bool held = m_ClientCursorButtonMask != 0;
        heldChanged = held != m_ClientCursorButtonHeld;
        m_ClientCursorButtonHeld = held;
    }
    // 等這一下按鍵送出去之後才換模式：先換的話，放開會落在搬過去的位置上
    const auto applyHeld = qScopeGuard([&] {
        if (heldChanged) {
            clientCursorApply(m_ClientCursor.setButtonHeld(m_ClientCursorButtonHeld), isCaptureActive());
        }
    });

    if (!isCaptureActive()) {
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
    else if (absoluteMouseEffective() && !isMouseInVideoRegion(event->x, event->y) && event->state == SDL_PRESSED) {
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

    if (absoluteMouseEffective()) {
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
        // §CLIENT-CURSOR：本機指標顯示時用「在影像區內才顯示」取代使用者藏游標的狀態
        // （藏游標的快捷鍵已觸發 override，不會在自動模式下進來這裡）
        if (mouseInVideoRegion ^ m_MouseWasInVideoRegion) {
            SDL_ShowCursor(m_ClientCursorLocal ? (mouseInVideoRegion ? SDL_ENABLE : SDL_DISABLE)
                           : ((mouseInVideoRegion && m_MouseCursorCapturedVisibilityState == SDL_DISABLE) ? SDL_DISABLE : SDL_ENABLE));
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

    if (absoluteMouseEffective()) {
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
        // §CLIENT-CURSOR：使用者設定是相對模式、自動切到本機指標時指標一律鎖在影像區內
        // （黑邊按不到）；使用者按過區域鎖快捷鍵（m_PointerRegionLockToggledByUser）
        // 就照原本行為由使用者控制。
        if (m_ClientCursorLocal && !m_AbsoluteMouseMode) {
            m_PointerRegionLockActive = true;
        }
        else {
        // Lock the pointer in true full-screen mode or in any fullscreen mode when only a single monitor is present
        Uint32 fullscreenFlags = SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
        m_PointerRegionLockActive = (fullscreenFlags == SDL_WINDOW_FULLSCREEN) ||
                                    (fullscreenFlags != 0 && SDL_GetNumVideoDisplays() == 1);
        }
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
                    (int)absoluteMouseEffective());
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

    // §CLIENT-CURSOR：影像區大小變了（縮放／全螢幕切換）時游標圖案的縮放也要跟著重做
    if (m_ClientCursorLocal) {
        clientCursorRefreshShape();
    }
}

// ── §CLIENT-CURSOR：本機指標的執行面（只在主執行緒）──────────────────────

// 影像區（黑邊之外、畫面真正佔的矩形），跟 isMouseInVideoRegion 同一套算式。
static SDL_Rect clientCursorVideoRegion(SDL_Window* window, int streamW, int streamH)
{
    int windowWidth = 0, windowHeight = 0;
    SDL_GetWindowSize(window, &windowWidth, &windowHeight);
    SDL_Rect src = {0, 0, streamW, streamH};
    SDL_Rect dst = {0, 0, windowWidth, windowHeight};
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);
    return dst;
}

void SdlInputHandler::setClientCursorEnabled(bool enabled)
{
    m_ClientCursor.setEnabled(enabled);
}

void SdlInputHandler::handleClientCursorState(const VipleCcState& state)
{
    clientCursorApply(m_ClientCursor.onState(state), isCaptureActive());
}

void SdlInputHandler::handleClientCursorChunk(const VipleCcShapeChunk& chunk)
{
    clientCursorApply(m_ClientCursor.onShapeChunk(chunk), isCaptureActive());
}

void SdlInputHandler::clientCursorApply(ClientCursor::Action action, bool remainCaptured)
{
    switch (action) {
    case ClientCursor::Action::SwitchToLocal:
        clientCursorSwitchToLocal();
        break;
    case ClientCursor::Action::SwitchToRelative:
        clientCursorSwitchToRelative(remainCaptured);
        break;
    case ClientCursor::Action::UpdateShape:
        clientCursorRefreshShape();
        break;
    case ClientCursor::Action::None:
        break;
    }
}

// 用 shape（BGRA）建 SDL 游標並設上；像素依影像區與主機螢幕的比例縮放（純邏輯層算好尺寸）。
// 成功才回 true 並記下（形狀編號＋影像區大小），失敗不動既有游標。
bool SdlInputHandler::clientCursorApplyShapeImage(const ClientCursor::Shape& shape, const SDL_Rect& videoRegion)
{
    if (shape.width == 0 || shape.height == 0 ||
            shape.bgra.size() < (size_t)shape.width * shape.height * 4) {
        return false;
    }
    const VipleCcState* hostState = m_ClientCursor.state();
    const ClientCursor::ScaledShape scaled = ClientCursor::scaledSize(
        shape.width, shape.height, shape.hotX, shape.hotY,
        videoRegion.w, videoRegion.h,
        hostState != nullptr ? hostState->displayWidth : 0,
        hostState != nullptr ? hostState->displayHeight : 0);
    if (scaled.width <= 0 || scaled.height <= 0) {
        return false;
    }

    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(0, scaled.width, scaled.height, 32, SDL_PIXELFORMAT_BGRA32);
    if (surface == nullptr) {
        return false;
    }
    if (SDL_LockSurface(surface) != 0) {
        SDL_FreeSurface(surface);
        return false;
    }
    const std::vector<uint8_t> pixels = ClientCursor::resample(shape, scaled.width, scaled.height);
    for (int y = 0; y < scaled.height; y++) {
        memcpy((uint8_t*)surface->pixels + (size_t)y * surface->pitch,
               pixels.data() + (size_t)y * scaled.width * 4, (size_t)scaled.width * 4);
    }
    SDL_UnlockSurface(surface);
    SDL_Cursor* cursor = SDL_CreateColorCursor(surface, scaled.hotX, scaled.hotY);
    SDL_FreeSurface(surface);
    if (cursor == nullptr) {
        return false;
    }
    SDL_SetCursor(cursor);
    if (m_ClientCursorSdlCursor != nullptr) {
        SDL_FreeCursor(m_ClientCursorSdlCursor);
    }
    m_ClientCursorSdlCursor = cursor;
    m_ClientCursorShownShapeId = shape.shapeId;
    m_ClientCursorShownDstW = videoRegion.w;
    m_ClientCursorShownDstH = videoRegion.h;
    return true;
}

void SdlInputHandler::clientCursorRefreshShape()
{
    if (!m_ClientCursorLocal || m_Window == nullptr) {
        return;
    }
    const ClientCursor::Shape* shape = m_ClientCursor.currentShape();
    if (shape == nullptr) {
        return;
    }
    const SDL_Rect region = clientCursorVideoRegion(m_Window, m_StreamWidth, m_StreamHeight);
    if (m_ClientCursorSdlCursor != nullptr && shape->shapeId == m_ClientCursorShownShapeId &&
            region.w == m_ClientCursorShownDstW && region.h == m_ClientCursorShownDstH) {
        return;  // 圖案與大小都同上次，不重做
    }
    if (clientCursorApplyShapeImage(*shape, region)) {
        SDL_ShowCursor(SDL_ENABLE);
    }
    // 失敗就留著舊圖案，下一個狀態／形狀／縮放事件再試（shown 沒記就不會誤判同上次）
}

// 切到本機指標：順序照任務約定——離開相對模式 → 把指標放到狀態位置（Wayland
// 搬不動指標，失敗就算了）→ 換圖案並顯示 → 送一次絕對座標 → 最後才請主機不要畫。
bool SdlInputHandler::clientCursorSwitchToLocal()
{
    const ClientCursor::Shape* shape = m_ClientCursor.currentShape();
    const VipleCcState* hostState = m_ClientCursor.state();
    if (shape == nullptr || hostState == nullptr || m_Window == nullptr) {
        m_ClientCursor.noteSwitchFailed();
        return false;
    }

    SDL_SetRelativeMouseMode(SDL_FALSE);

    const SDL_Rect region = clientCursorVideoRegion(m_Window, m_StreamWidth, m_StreamHeight);
    int warpX = region.x, warpY = region.y;
    ClientCursor::fractionToRegion(hostState->x, hostState->y, region.x, region.y, region.w, region.h, warpX, warpY);
    if (!m_AbsoluteMouseMode) {
        SDL_WarpMouseInWindow(m_Window, warpX, warpY);
        // 還排在佇列裡的移動是相對模式時產生的，座標不是指標真正的位置，不可以當絕對座標送
        SDL_FlushEvent(SDL_MOUSEMOTION);
    }

    if (!clientCursorApplyShapeImage(*shape, region)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-CLIENT-CURSOR] could not create the local cursor image - the host-drawn cursor stays");
        m_ClientCursor.noteSwitchFailed();
        if (!m_AbsoluteMouseMode) {
            // 還原成原本的相對模式（平台不支援時退回 fake capture，跟 setCaptureActive(true) 同一套）
            if (SDL_SetRelativeMouseMode(SDL_TRUE) < 0) {
                m_FakeCaptureActive = true;
                SDL_ShowCursor(m_MouseCursorCapturedVisibilityState);
            }
        }
        updatePointerRegionLock();
        return false;
    }

    m_ClientCursorLocal = true;
    // 離開了真的相對模式，用 fake capture 維持 isCaptureActive()（之後的切回走本檔案的還原路徑）
    m_FakeCaptureActive = true;
    SDL_ShowCursor(SDL_ENABLE);

    // 使用者本來就是絕對模式：指標已經在使用者放的位置，主機也跟著它，不搬、不送
    if (!m_AbsoluteMouseMode) {
        m_MouseWasInVideoRegion = true;
    // 送一次絕對座標同步主機游標（影像區座標，跟 handleMouseMotionEvent 絕對分支同一套）
    const int absX = qBound(0, warpX - region.x, 32767);
    const int absY = qBound(0, warpY - region.y, 32767);
    LiSendMousePositionEvent((short)absX, (short)absY, (short)qBound(0, region.w, 32767), (short)qBound(0, region.h, 32767));
    }

    // 最後才告訴主機影像裡不要畫游標
    LiSendClientCursorDraw(true);
    m_ClientCursorDrawOffSent = true;

    clientCursorLogSwitch(true);
    updatePointerRegionLock();
    updateKeyboardGrabState();
    return true;
}

// 切回相對：順序是先請主機照畫、還原預設指標，最後才（在擷取中時）重新進相對模式。
// remainCaptured=false 是「正在放開擷取／失焦」的還原，只退出本機指標，不重新進相對模式。
void SdlInputHandler::clientCursorSwitchToRelative(bool remainCaptured)
{
    const bool wasLocal = m_ClientCursorLocal;
    m_ClientCursorLocal = false;

    if (m_ClientCursorDrawOffSent) {
        LiSendClientCursorDraw(false);
        m_ClientCursorDrawOffSent = false;
    }
    if (m_ClientCursorSdlCursor != nullptr) {
        SDL_SetCursor(nullptr);
        SDL_FreeCursor(m_ClientCursorSdlCursor);
        m_ClientCursorSdlCursor = nullptr;
        m_ClientCursorShownShapeId = 0;
        m_ClientCursorShownDstW = 0;
        m_ClientCursorShownDstH = 0;
    }

    if (!m_AbsoluteMouseMode) {
        // 自動模式翻過的是這一格：退出本機指標時還原（擷取中就重新進相對模式）
        m_FakeCaptureActive = false;
        if (remainCaptured) {
            if (SDL_SetRelativeMouseMode(SDL_TRUE) < 0) {
                m_FakeCaptureActive = true;
                SDL_ShowCursor(m_MouseCursorCapturedVisibilityState);
            }
        }
        else {
            SDL_ShowCursor(SDL_ENABLE);
        }
    }
    else {
        // 使用者本來就是絕對模式：模式不動，只還原游標顯示狀態
        SDL_ShowCursor(m_MouseCursorCapturedVisibilityState);
    }

    if (wasLocal) {
        clientCursorLogSwitch(false);
    }
    updatePointerRegionLock();
    updateKeyboardGrabState();
}

// 使用者按了「切換游標顯示」或「切換滑鼠模式」：停用自動切換，這一場以使用者為準。
void SdlInputHandler::clientCursorUserOverride()
{
    if (m_ClientCursor.disableAutomation()) {
        clientCursorSwitchToRelative(isCaptureActive());
    }
}

void SdlInputHandler::clientCursorLogSwitch(bool toLocal)
{
    m_ClientCursorSwitchCount++;
    const uint32_t nowMs = SDL_GetTicks();
    if (m_ClientCursorLogLastMs != 0 && nowMs - m_ClientCursorLogLastMs < 10000) {
        return;  // 每 10 秒最多一行，累計次數還在下一行
    }
    m_ClientCursorLogLastMs = nowMs;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-CLIENT-CURSOR] %s (switch #%u)",
                toLocal ? "local pointer on" : "local pointer off",
                m_ClientCursorSwitchCount);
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
