#include "input.h"

#include <Limelight.h>
#include "SDL_compat.h"

#include <QtMath>

#include <cstdint>
#include <mutex>

// How long the mouse button will be pressed for a tap to click gesture
#define TAP_BUTTON_RELEASE_DELAY 100

// How long the fingers must be stationary to start a drag
#define DRAG_ACTIVATION_DELAY 650

// How far the finger can move before it cancels a drag or tap
#define DEAD_ZONE_DELTA 0.01f

// §REVIEW-1215 R055：SDL 計時器回呼在背景執行緒執行，SDL_RemoveTimer 也不等待已在執行的回呼。
// 回呼不能持有 SdlInputHandler*（Session 解構後會變懸空），所以拖曳狀態放在永遠存活的檔案靜態
// 變數、以 mutex 與主執行緒同步；每次啟動把遞增的 token 編碼進 param，取消／銷毀時讓 token
// 失效，回呼看到不符就不碰狀態也不送按鍵。
static std::mutex g_DragTimerMutex;
static uint32_t g_DragTimerToken = 0;
static int g_DragFingers = 0;
static char g_DragButton = 0;

Uint32 SdlInputHandler::releaseLeftButtonTimerCallback(Uint32, void*)
{
    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT);
    return 0;
}

Uint32 SdlInputHandler::releaseRightButtonTimerCallback(Uint32, void*)
{
    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_RIGHT);
    return 0;
}

Uint32 SdlInputHandler::dragTimerCallback(Uint32, void *param)
{
    const uint32_t token = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param));
    std::lock_guard<std::mutex> lock(g_DragTimerMutex);
    // §REVIEW-1215 R055：已取消／已啟動新一輪（token 不符）就不動狀態、不送按鍵
    if (token == 0 || g_DragTimerToken != token) {
        return 0;
    }
    g_DragTimerToken = 0;   // one-shot

    // Check how many fingers are down now to decide
    // which button to hold down
    char button = 0;
    if (g_DragFingers == 2) {
        button = BUTTON_RIGHT;
    }
    else if (g_DragFingers == 1) {
        button = BUTTON_LEFT;
    }

    // §REVIEW-1103：0 指或 3 指以上時維持 0，原本會送出 button 0 的按下事件
    if (button != 0) {
        g_DragButton = button;
        LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, button);
    }

    return 0;
}

void SdlInputHandler::cancelDragTimer()
{
    // §REVIEW-1215 R055：解構時讓背景回呼的 token 失效，之後它只會看到不符而返回
    std::lock_guard<std::mutex> lock(g_DragTimerMutex);
    g_DragTimerToken = 0;
    g_DragButton = 0;
}

void SdlInputHandler::handleRelativeFingerEvent(SDL_TouchFingerEvent* event)
{
    int fingerIndex = -1;

    // Observations on Windows 10: x and y appear to be relative to 0,0 of the window client area.
    // Although SDL documentation states they are 0.0 - 1.0 float values, they can actually be higher
    // or lower than those values as touch events continue for touches started within the client area that
    // leave the client area during a drag motion.
    // dx and dy are deltas from the last touch event, not the first touch down.

    // Determine the index of this finger using our list
    // of fingers that are currently active on screen.
    // This is also required to handle finger up which
    // where the finger will not be in SDL_GetTouchFinger()
    // anymore.
    // §REVIEW-1103：槽位以 m_TouchDownEvent 自己管（type==0 表示空槽）。原本 FINGERDOWN 用 SDL 的暫態索引，
    // SDL_DelFinger 是「最後一個搬到被刪的位置」，「放 A、放 B、抬 A、放 C」時 C 拿到索引 1、覆寫 B 的紀錄，
    // 之後 B 的 motion／up 找不到。另外 fingerId 可能是 0，空槽（全零）也要排除在比對之外。
    if (event->type != SDL_FINGERDOWN) {
        for (int i = 0; i < MAX_FINGERS; i++) {
            if (m_TouchDownEvent[i].type != 0 && event->fingerId == m_TouchDownEvent[i].fingerId) {
                fingerIndex = i;
                break;
            }
        }
    }
    else {
        for (int i = 0; i < MAX_FINGERS; i++) {
            if (m_TouchDownEvent[i].type == 0) {
                fingerIndex = i;
                break;
            }
        }
    }

    if (fingerIndex < 0 || fingerIndex >= MAX_FINGERS) {
        // Too many fingers
        return;
    }

    // Handle cursor motion based on the position of the
    // primary finger on screen
    if (fingerIndex == 0) {
        // The event x and y values are relative to our window width
        // and height. However, we want to scale them to be relative
        // to the host resolution. Fortunately this is easy since we
        // already have normalized values. We'll just multiply them
        // by the stream dimensions to get real X and Y values rather
        // than the client window dimensions.
        short deltaX = static_cast<short>(event->dx * m_StreamWidth);
        short deltaY = static_cast<short>(event->dy * m_StreamHeight);
        if (deltaX != 0 || deltaY != 0) {
            LiSendMouseMoveEvent(deltaX, deltaY);
        }
    }

    // Start a drag timer when primary or secondary
    // fingers go down
    if (event->type == SDL_FINGERDOWN &&
            (fingerIndex == 0 || fingerIndex == 1)) {
        uint32_t token;
        {
            std::lock_guard<std::mutex> lock(g_DragTimerMutex);
            if (++g_DragTimerToken == 0) g_DragTimerToken = 1;
            token = g_DragTimerToken;
        }
        SDL_RemoveTimer(m_DragTimer);
        m_DragTimer = SDL_AddTimer(DRAG_ACTIVATION_DELAY,
                                   dragTimerCallback,
                                   reinterpret_cast<void*>(static_cast<uintptr_t>(token)));
    }

    if (event->type == SDL_FINGERMOTION) {
        // If it's outside the deadzone delta, cancel drags and taps
        if (qSqrt(qPow(event->x - m_TouchDownEvent[fingerIndex].x, 2) +
                  qPow(event->y - m_TouchDownEvent[fingerIndex].y, 2)) > DEAD_ZONE_DELTA) {
            {
                std::lock_guard<std::mutex> lock(g_DragTimerMutex);
                g_DragTimerToken = 0;
            }
            SDL_RemoveTimer(m_DragTimer);
            m_DragTimer = 0;

            // This effectively cancels the tap logic below
            m_TouchDownEvent[fingerIndex].timestamp = 0;
        }
    }

    if (event->type == SDL_FINGERUP) {
        // Cancel the drag timer on finger up and release any drag while holding the
        // same lock as the timer callback so a late callback cannot press after release
        bool hadDrag = false;
        {
            std::lock_guard<std::mutex> lock(g_DragTimerMutex);
            g_DragTimerToken = 0;
            SDL_RemoveTimer(m_DragTimer);
            m_DragTimer = 0;
            if (g_DragButton != 0) {
                hadDrag = true;
                LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, g_DragButton);
                g_DragButton = 0;
            }
        }
        if (!hadDrag) {
            // 2 finger tap
            if (event->timestamp - m_TouchDownEvent[1].timestamp < 250) {
                // Zero timestamp of the primary finger to ensure we won't
                // generate a left click if the primary finger comes up soon.
                m_TouchDownEvent[0].timestamp = 0;

                // Press down the right mouse button
                LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_RIGHT);

                // Queue a timer to release it in 100 ms
                SDL_RemoveTimer(m_RightButtonReleaseTimer);
                m_RightButtonReleaseTimer = SDL_AddTimer(TAP_BUTTON_RELEASE_DELAY,
                                                         releaseRightButtonTimerCallback,
                                                         nullptr);
            }
            // 1 finger tap
            else if (event->timestamp - m_TouchDownEvent[0].timestamp < 250) {
                // Press down the left mouse button
                LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT);

                // Queue a timer to release it in 100 ms
                SDL_RemoveTimer(m_LeftButtonReleaseTimer);
                m_LeftButtonReleaseTimer = SDL_AddTimer(TAP_BUTTON_RELEASE_DELAY,
                                                        releaseLeftButtonTimerCallback,
                                                        nullptr);
            }
        }
    }

    const int fingers = SDL_GetNumTouchFingers(event->touchId);
    {
        std::lock_guard<std::mutex> lock(g_DragTimerMutex);
        g_DragFingers = fingers;
    }

    if (event->type == SDL_FINGERDOWN) {
        m_TouchDownEvent[fingerIndex] = *event;
    }
    else if (event->type == SDL_FINGERUP) {
        m_TouchDownEvent[fingerIndex] = {};
    }
}
