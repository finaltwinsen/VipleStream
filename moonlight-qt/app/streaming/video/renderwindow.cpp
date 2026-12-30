#include "renderwindow.h"

#ifdef _WIN32
#include <SDL_syswm.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace {
std::atomic<HWND> s_Parent {nullptr};     // s_Cover 屬於哪個串流視窗
std::atomic<HWND> s_Cover {nullptr};
std::atomic<HWND> s_LastStream {nullptr};
std::atomic<uint32_t> s_GuardEpoch {0};

LRESULT CALLBACK coverProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;  // 滑鼠交給底下的串流視窗
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND streamHwnd(SDL_Window* window)
{
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (window == nullptr || !SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_WINDOWS) {
        return nullptr;
    }
    return info.info.win.window;
}
}  // namespace

HWND RenderWindow::target(HWND streamWindow)
{
    s_LastStream.store(streamWindow);
    const HWND cover = s_Cover.load();
    return cover != nullptr && s_Parent.load() == streamWindow && IsWindow(cover) ? cover : streamWindow;
}

bool RenderWindow::covered(SDL_Window* window)
{
    const HWND parent = streamHwnd(window);
    return parent != nullptr && target(parent) != parent;
}

bool RenderWindow::cover(SDL_Window* window)
{
    const HWND parent = streamHwnd(window);
    if (parent == nullptr) {
        return false;
    }
    static const ATOM cls = [] {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = coverProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"VipleStreamRenderCover";
        return RegisterClassExW(&wc);
    }();
    RECT rc = {};
    GetClientRect(parent, &rc);
    const HWND created = cls == 0 ? nullptr
        : CreateWindowExW(WS_EX_NOPARENTNOTIFY, MAKEINTATOM(cls), L"", WS_CHILD | WS_VISIBLE | WS_DISABLED | WS_CLIPSIBLINGS,
                          0, 0, rc.right, rc.bottom, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (created == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RESCUE] could not create a new output window (%lu)", GetLastError());
        return false;
    }
    SetWindowPos(created, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    // 上一層只藏起來：卡住的執行緒可能還握著它的 swapchain，銷毀會一起等。串流視窗關閉時系統會一併收掉
    const HWND old = s_Parent.load() == parent ? s_Cover.load() : nullptr;
    s_Parent.store(parent);
    s_Cover.store(created);
    if (old != nullptr && IsWindow(old)) {
        ShowWindow(old, SW_HIDE);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RESCUE] drawing to a new output window %ldx%ld", rc.right, rc.bottom);
    return true;
}

void RenderWindow::fit(SDL_Window* window)
{
    const HWND parent = streamHwnd(window);
    if (parent == nullptr) {
        return;
    }
    const HWND cover = target(parent);
    RECT rc = {};
    if (cover != parent && GetClientRect(parent, &rc)) {
        SetWindowPos(cover, HWND_TOP, 0, 0, rc.right, rc.bottom, SWP_NOACTIVATE);
    }
}

bool RenderWindow::minimized()
{
    const HWND hwnd = s_LastStream.load();
    return hwnd != nullptr && IsIconic(hwnd);
}

void RenderWindow::armExitGuard(int seconds)
{
    const uint32_t epoch = s_GuardEpoch.fetch_add(1) + 1;
    std::thread([epoch, seconds] {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        if (s_GuardEpoch.load() == epoch) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RESCUE] rebuilding the video output did not finish in %d s - closing", seconds);
            TerminateProcess(GetCurrentProcess(), 3);
        }
    }).detach();
}

void RenderWindow::disarmExitGuard()
{
    s_GuardEpoch.fetch_add(1);
}
#endif
