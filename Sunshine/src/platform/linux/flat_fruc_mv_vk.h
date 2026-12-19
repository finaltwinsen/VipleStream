/**
 * @file src/platform/linux/flat_fruc_mv_vk.h
 * @brief §FLAT-FRUC-SRV：Linux server 的平面協力補幀向量（Vulkan compute，不綁廠商）。
 *
 * 跟 Windows 的 D3D11 估計器同一套網格、同一份 flat_mv_wire、同一套量測型自動停用。
 * 畫面來自擷取的 dmabuf（匯入 Vulkan）或編碼前就在 CPU 上的像素。沒有可匯入的 GPU 影像時走 CPU 上傳。
 */
#pragma once

#include <cstdint>
#include <vector>

namespace platf {
  struct encode_device_t;
  struct img_t;

  namespace flat_mv_vk {
    /// 這台機器有沒有能跑向量的 Vulkan compute。不看廠商。失敗就不要宣告能力位元。
    bool available();

    /// convert() 開頭呼叫：這一張若有畫面就送出計算（跟後面的編碼重疊）。dummy／自動停用時不做事。
    void observe(encode_device_t &dev, img_t &img);

    /// 編碼完成後呼叫。true＝nal 裡是這一張的 SEI／OBU（含 host_off）。false＝這一張不附加。
    /// early＝在硬體編碼進行中先取（video.cpp 的 take_early）；只影響 10 秒統計行的 pipe= 欄位，不影響取到的內容。
    bool take(encode_device_t &dev, std::vector<uint8_t> &nal, bool early = false);

    /// 編碼裝置銷毀前呼叫，把這一場的 GPU 資源放掉。
    void release(encode_device_t &dev);
  }  // namespace flat_mv_vk
}  // namespace platf
