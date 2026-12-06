/**
 * @file src/vr/vr_dualgpu_profiles.h
 * @brief §VR-DUALGPU 一卡一眼的遊戲白名單與每款遊戲的 layer 設定（server 在握手時下發給雙卡 layer）。
 *
 * 設定是 layer 認得的 KEY=VALUE（鍵名＝開發用的 VIPLE_MIRROR_* 環境變數名稱，見 tools/linux_vr/dualgpu/README.md）。
 * 正式場次 layer 只照 server 給的這份設定，不讀環境變數（Steam 開的遊戲也收不到環境變數）。
 *
 * 加一款遊戲之前要做到：開發用的逐像素核對（VIPLE_MIRROR_MP_VERIFY）兩眼 0 差異、5 分鐘端到端沒有掉幀與顯示卡錯誤；
 * 只在模擬頭盔驗過的標 verified="emulated"，真頭盔配戴過的標 "worn"。
 * 顯示記憶體三項（SPECTATOR／LAZY／MINHEAP）只在驗過的遊戲開：LAZY 會讓兩張卡的記憶體位址不同步，只能和 BDA_DIFF=ignore 一起用。
 * layer 裡這三項沒設時預設是開（BDA_DIFF 不是 ignore 時 layer 自己關掉 SPECTATOR／LAZY），所以沒驗過的遊戲要明確寫 =0。
 */
#pragma once

// standard includes
#include <cstdint>
#include <string>

namespace vr::dualgpu {

  struct profile_t {
    uint32_t steam_appid;
    const char *name;
    const char *verified;  ///< "worn"＝真頭盔配戴過、"emulated"＝只在模擬頭盔驗過
    const char *layer;  ///< 這款遊戲額外的 layer 設定（每行 KEY=VALUE），接在共同設定之後
  };

  /// 所有一卡一眼場次共用：依繪圖的 viewport 分眼、各卡就地擷取、兩條 VXR1 擷取連線、多 pass 遊戲逐 pass 判斷眼別
  inline constexpr const char *kCommonLayer =
    "VIPLE_MIRROR_SPLIT=viewport\n"
    "VIPLE_MIRROR_OUT=local\n"
    "VIPLE_MIRROR_PROTO=vxr1x2\n"
    "VIPLE_MIRROR_MP=1\n";

  inline constexpr profile_t kProfiles[] = {
    // DXVK／D3D11、經 xrizer。12-06 真頭盔區網配戴；12-07 顯示記憶體三項（第二張卡省約 400 MB）兩眼逐像素 0 差異
    {488310, "Eleven Table Tennis", "worn",
     "VIPLE_MIRROR_BDA_DIFF=ignore\n"
     "VIPLE_MIRROR_VRAM_SPECTATOR=1\n"
     "VIPLE_MIRROR_VRAM_LAZY=1\n"
     "VIPLE_MIRROR_VRAM_MINHEAP=1\n"},
    // 單一 render pass 畫兩眼（multiview 立體繪圖）：MVS=2 認單眼版才分。顯示記憶體三項還沒在這款驗過，明確關掉
    // （layer 的這三項沒設時預設是開）
    {494150, "The Thrill of the Fight", "emulated",
     "VIPLE_MIRROR_BDA_DIFF=ignore\n"
     "VIPLE_MIRROR_MVS=2\n"
     "VIPLE_MIRROR_VRAM_SPECTATOR=0\n"
     "VIPLE_MIRROR_VRAM_LAZY=0\n"
     "VIPLE_MIRROR_VRAM_MINHEAP=0\n"},
  };

  /// 白名單裡的這款遊戲；不在清單回 nullptr
  inline const profile_t *find(uint32_t steam_appid) {
    if (steam_appid == 0) {
      return nullptr;
    }
    for (const profile_t &p : kProfiles) {
      if (p.steam_appid == steam_appid) {
        return &p;
      }
    }
    return nullptr;
  }

  /// 「不在清單也試用」的保守設定：記憶體位址兩張卡要一致（BDA_DIFF 不設＝嚴格）、顯示記憶體只開「回報較小的那張」，
  /// 多 pass 的眼別要連續猜對才分（MP=1 本來的行為），立體繪圖認不出單眼版就兩張卡都畫
  inline constexpr const char *kTrialLayer =
    "VIPLE_MIRROR_VRAM_SPECTATOR=0\n"
    "VIPLE_MIRROR_VRAM_LAZY=0\n"
    "VIPLE_MIRROR_VRAM_MINHEAP=1\n";

  inline std::string trial_profile() {
    return std::string(kCommonLayer) + kTrialLayer;
  }

  /// 這款遊戲要下發給 layer 的完整設定（共同設定＋遊戲專屬）。不在白名單回空字串。
  inline std::string layer_profile(uint32_t steam_appid) {
    const profile_t *p = find(steam_appid);
    if (!p) {
      return {};
    }
    return std::string(kCommonLayer) + p->layer;
  }

}  // namespace vr::dualgpu
