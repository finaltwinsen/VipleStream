// §VR-XR-PORT（2026-12-08，異色瞳 Windows 化 W2）DXVK 的 Vulkan interop COM 介面宣告（只取 runtime 用得到的部分）。
// Windows 的 D3D11 binding 從遊戲（經 DXVK）的 ID3D11Device／ID3D11Texture2D 拿 VkDevice、VkQueue、VkImage，
// 不靠 D3D11 共享資源（DXVK 在 Windows 上不支援）。原生 D3D11 驅動沒有這些介面：QueryInterface 失敗＝不是 DXVK。
//
// 來源：https://github.com/doitsujin/dxvk tag v3.1.1，src/dxgi/dxgi_interfaces.h（IDXGIVkInteropSurface、
// IDXGIVkInteropDevice、IDXGIVkInteropFactory 的宣告與 IID）。vtable 順序必須與 DXVK 原檔一致，不可增刪方法。
// §REVIEW-1215 R032（待確認第 2 項）：已核對 repo 內出貨鎖定的 DXVK 版本（tools/win_vr/vr_pkg_pins.json 為 v3.1.1）
// 與該版本 dxgi_interfaces.h 的 vtable 完全一致；若遊戲自帶其他版本的 DXVK 且修改此私有介面仍需另行確認。
// DXVK 的授權（zlib/libpng，原文照錄）：
//   Copyright (c) 2017 Philip Rebohle
//   Copyright (c) 2019 Joshua Ashton
//   Copyright (c) 2019 Robin Kertels
//   Copyright (c) 2023 Jeffrey Ellison
//   This software is provided 'as-is', without any express or implied warranty. In no event will the authors be held
//   liable for any damages arising from the use of this software.
//   Permission is granted to anyone to use this software for any purpose, including commercial applications, and to
//   alter it and redistribute it freely, subject to the following restrictions:
//   1. The origin of this software must not be misrepresented; you must not claim that you wrote the original software.
//      If you use this software in a product, an acknowledgment in the product documentation would be appreciated but
//      is not required.
//   2. Altered source versions must be plainly marked as such, and must not be misrepresented as being the original software.
//   3. This notice may not be removed or altered from any source distribution.
// 本檔是上述檔案的節錄（只留三個介面的宣告），不是原檔。
#pragma once

#include <windows.h>
#include <unknwn.h>
#include <d3d11.h>
#include <dxgi.h>
#include <vulkan/vulkan.h>

struct IDXGIVkInteropDevice;

MIDL_INTERFACE("5546cf8c-77e7-4341-b05d-8d4d5000e77d")
IDXGIVkInteropSurface : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetDevice(IDXGIVkInteropDevice **ppDevice) = 0;
  /// pLayout：影像「平常」所在的 layout（DXVK 用完會轉回這裡）。pInfo 可為 nullptr；它的 flags 一律是 0（不反映 MUTABLE）
  virtual HRESULT STDMETHODCALLTYPE GetVulkanImageInfo(VkImage *pHandle, VkImageLayout *pLayout, VkImageCreateInfo *pInfo) = 0;
};

MIDL_INTERFACE("e2ef5fa5-dc21-4af7-90c4-f67ef6a09323")
IDXGIVkInteropDevice : public IUnknown {
  virtual void STDMETHODCALLTYPE GetVulkanHandles(VkInstance *pInstance, VkPhysicalDevice *pPhysDev, VkDevice *pDevice) = 0;
  virtual void STDMETHODCALLTYPE GetSubmissionQueue(VkQueue *pQueue, uint32_t *pQueueFamilyIndex) = 0;
  virtual void STDMETHODCALLTYPE TransitionSurfaceLayout(IDXGIVkInteropSurface *pSurface, const VkImageSubresourceRange *pSubresources, VkImageLayout OldLayout,
                                                         VkImageLayout NewLayout) = 0;
  /// 把 D3D11 immediate context 累積的指令送進 queue（runtime 自己送指令之前要先呼叫）
  virtual void STDMETHODCALLTYPE FlushRenderingCommands() = 0;
  /// 拿／放 DXVK 送出佇列的鎖：vkQueueSubmit、vkDeviceWaitIdle 等需要外部同步 queue 的呼叫要包在裡面
  virtual void STDMETHODCALLTYPE LockSubmissionQueue() = 0;
  virtual void STDMETHODCALLTYPE ReleaseSubmissionQueue() = 0;
};

MIDL_INTERFACE("4c5e1b0d-b0c8-4131-bfd8-9b2476f7f408")
IDXGIVkInteropFactory : public IUnknown {
  virtual void STDMETHODCALLTYPE GetVulkanInstance(VkInstance *pInstance, PFN_vkGetInstanceProcAddr *ppfnVkGetInstanceProcAddr) = 0;
};

#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL(IDXGIVkInteropFactory, 0x4c5e1b0d, 0xb0c8, 0x4131, 0xbf, 0xd8, 0x9b, 0x24, 0x76, 0xf7, 0xf4, 0x08);
__CRT_UUID_DECL(IDXGIVkInteropDevice, 0xe2ef5fa5, 0xdc21, 0x4af7, 0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x23);
__CRT_UUID_DECL(IDXGIVkInteropSurface, 0x5546cf8c, 0x77e7, 0x4341, 0xb0, 0x5d, 0x8d, 0x4d, 0x50, 0x00, 0xe7, 0x7d);
#endif
