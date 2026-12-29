// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-SWAP-EYES（2026-12-30）：把強卡（A）畫的那隻眼對調成使用者的右眼（慣用眼）的純邏輯
// （tests/unit/test_dualgpu_swap_eyes.cpp）。做法只有兩端對調、中間不動：
//   - 執行環境 xrLocateViews 把第 0 眼拿到右眼的 pose／fov（遊戲第 0 眼畫的就是使用者右眼）；
//   - layer 送擷取環給主機時的左右眼標籤跟著對調（A 的環標右眼、B 的環標左眼）。
// layer 內部「第 0 眼給 A、第 1 眼給 B」的路由一律不動。
//
// 對調必須兩邊同心：只有一邊對調、另一邊沒有，左右眼會相反。所以這裡只有一條規則——
// 兩邊都確定要對調（decision_e::on）才對調；任一邊確定不對調（off）就不對調；
// 哪一邊還沒確定（unknown：layer 沒載入、舊版 layer 沒有匯出、場次還沒決定）也不對調（fail-safe 關）。
// 「哪一邊」指：layer 的決定來自它自己的設定（vcfg 的 VIPLE_MIRROR_SWAP_EYES，正式場次是 server
// 下發的 profile、開發場次是環境變數）；執行環境在 xrCreateSession 時用 layer 匯出的
// viple_dualgpu_swap_eyes() 問 layer、決定後用 viple_vr_swap_eyes_state() 公布，layer 送標籤前再問回來。
#pragma once

#include <cstdint>
#include <cstring>

namespace vswap {

  /// 一邊的決定：unknown＝還沒確定（沒問到、舊版、場次未決定），off／on＝已確定
  enum class decision_e : uint32_t {
    unknown = 0,
    off = 1,
    on = 2,
  };

  /// 設定值：只有 "1" 是 on；其他（含沒設）都是 off。「沒設」在 layer 這邊就是確定 off（vcfg 的規則）。
  /// 沒設與 off 不分開：unknown 只留給「根本問不到對方」。
  inline decision_e parse(const char *v) {
    return v && std::strcmp(v, "1") == 0 ? decision_e::on : decision_e::off;
  }

  inline bool enabled(decision_e d) {
    return d == decision_e::on;
  }

  /// 兩邊都確定才對調：都 on → on；任一邊 off → off；剩下「有 unknown、沒有 off」→ unknown（還不能決定）
  inline decision_e decide(decision_e layer, decision_e runtime) {
    if (layer == decision_e::off || runtime == decision_e::off) return decision_e::off;
    if (layer == decision_e::on && runtime == decision_e::on) return decision_e::on;
    return decision_e::unknown;
  }

  /// 遊戲第 game_eye 眼（0／1，跟畫它的卡無關）對調後是使用者的右眼嗎
  inline bool user_right(int game_eye, bool swap) {
    return (game_eye == 1) != swap;
  }

  /// 送出去時的位置：第 game_eye 眼放到 wire 的第幾位（0＝左／第 0 段、1＝右／第 1 段）。
  /// 兩眼並排在同一張（SBS）時這就是它落在哪一段；分開兩條連線時這就是標籤的左右。
  inline int wire_index(int game_eye, bool swap) {
    return user_right(game_eye, swap) ? 1 : 0;
  }

  /// 一段畫面在圖裡的位置（x 起點、寬）。SBS 的左右兩段各一份。
  struct seg_t {
    int32_t x = 0;
    int32_t w = 0;
  };

  /// 第 game_eye 眼那一段對調後的位置（每眼寬 eye_w、總寬 2*eye_w 的並排圖）
  inline seg_t dst_seg(int game_eye, bool swap, int32_t eye_w) {
    return {wire_index(game_eye, swap) * eye_w, eye_w};
  }

  /// 左右兩段的 x、w 對調（不對調時原樣）。段的內容（哪隻眼的畫面）由呼叫端照 wire_index 放，
  /// 這支只管描述段落的數字怎麼跟著換。
  inline void swap_segments(seg_t &left, seg_t &right, bool swap) {
    if (!swap) return;
    const seg_t t = left;
    left = right;
    right = t;
  }

}  // namespace vswap
