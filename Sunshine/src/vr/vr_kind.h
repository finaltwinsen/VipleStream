/**
 * @file src/vr/vr_kind.h
 * @brief §VR-UNIFY：一個 app 該用 VR、可選、還是平面開。純函式，不讀檔、不連網，單元測試直接呼叫。
 *
 * 分類 54 的數字出處不確定，需要對真實 Steam 商店回應實測。依 Steam 商店 appdetails 的 categories：
 * 52＝Tracked Controller Support、53＝VR Supported、54＝VR Only。
 */
#pragma once

namespace vr::kind {

  /// 商店分類 54（VR Only）這次知不知道
  enum class cat54_e {
    unknown,  ///< 沒快取、離線、商店沒這款。當成 optional，不要鎖成只能 VR
    yes,
    no,
  };

  enum class result_e {
    flat,
    only,
    optional,
  };

  /**
   * @brief 判斷用的事實。applist 從 ctx_t 填；測試自己填。
   *
   * vr_manifest：steamapps.vrmanifest（vr_launch_url 是 steam://launch/…）。
   * vr_shortcut：vr_shortcuts（vr_pad 非空，或網址是 steam://rungameid/…）。
   * 兩邊都有時先看 manifest（官方 VR 網址還在）。
   * cat54 只有 manifest 且不是 vr_class 時才有意義；其他情況 classify() 不看它。
   * vr_store_only：§VR-LIST-FRESH。不在 manifest、也不是使用者設的 shortcut，只因為商店分類是 VR Only 才列成 VR
   * （剛裝好、SteamVR 還沒啟動過，Steam 還沒把它寫進 vrmanifest）。呼叫端已經查過商店才會設它。
   */
  struct facts_t {
    bool vr_class = false;
    bool vr_manifest = false;
    bool vr_shortcut = false;
    cat54_e cat54 = cat54_e::unknown;
    bool vr_store_only = false;
  };

  /// vr_class（SteamVR Home、VR Network Test）→ only，不查商店。
  /// manifest：分類 54 → only，否則（含未知）→ optional。
  /// 商店說 VR Only、還沒進 manifest（vr_store_only）→ only：平面啟動它只會得到一個找不到頭盔的遊戲。
  /// 只有 shortcut（UEVR 之類）→ optional。其餘 → flat。
  inline result_e classify(const facts_t &facts) {
    if (facts.vr_class) {
      return result_e::only;
    }
    if (facts.vr_manifest) {
      if (facts.cat54 == cat54_e::yes) {
        return result_e::only;
      }
      return result_e::optional;
    }
    if (facts.vr_store_only) {
      return result_e::only;
    }
    if (facts.vr_shortcut) {
      return result_e::optional;
    }
    return result_e::flat;
  }

  inline const char *name(result_e result) {
    switch (result) {
      case result_e::only:
        return "only";
      case result_e::optional:
        return "optional";
      case result_e::flat:
        return "flat";
    }
    return "flat";
  }

}  // namespace vr::kind
