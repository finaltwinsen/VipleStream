#pragma once

// §WIN-RESCUE：建 Vulkan 的視窗 surface。平常就是 SDL 那一個；串流視窗上蓋了新的出口（renderwindow.h）時改畫到那一層。

#include <SDL_vulkan.h>

#ifdef _WIN32
#include <SDL_syswm.h>
#include "../renderwindow.h"
#include <vulkan/vulkan_win32.h>
#endif

inline bool viple_create_window_surface(SDL_Window* window, VkInstance instance, PFN_vkGetInstanceProcAddr getProc,
                                        VkSurfaceKHR* surface)
{
#ifdef _WIN32
    if (RenderWindow::covered(window)) {
        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        auto create = (PFN_vkCreateWin32SurfaceKHR)getProc(instance, "vkCreateWin32SurfaceKHR");
        if (create != nullptr && SDL_GetWindowWMInfo(window, &info)) {
            VkWin32SurfaceCreateInfoKHR ci = {};
            ci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
            ci.hinstance = GetModuleHandleW(nullptr);
            ci.hwnd = RenderWindow::target(info.info.win.window);
            const VkResult vr = create(instance, &ci, nullptr, surface);
            if (vr == VK_SUCCESS) {
                return true;
            }
            SDL_SetError("vkCreateWin32SurfaceKHR on the replacement window failed (%d)", (int)vr);
            return false;
        }
    }
    else {
        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        if (SDL_GetWindowWMInfo(window, &info) && info.subsystem == SDL_SYSWM_WINDOWS) {
            RenderWindow::target(info.info.win.window);  // 記下目前的串流視窗，看門狗要知道它是不是最小化
        }
    }
#else
    (void)getProc;
#endif
    return SDL_Vulkan_CreateSurface(window, instance, surface) == SDL_TRUE;
}
