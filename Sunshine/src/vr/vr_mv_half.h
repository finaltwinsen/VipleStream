/**
 * @file src/vr/vr_mv_half.h
 * @brief §VR-MV-HALF（2026-12-05）：協力向量「只在半速時才算、才送」的協商與每張影像的閘門。
 *
 * 背景：§VR-FRUC-SRV 的向量原本協商了就每一張都算、都送。設定是「自動」（全速、網路不穩時降半速，§VR-RATE-AUTO）
 * 的場次大部分時間在全速，那一段用不到向量（頭盔不補幀），卻要多付向量的流量與主機 GPU。client 改帶 vrMvHalf=1
 * （不帶 vrSrvFruc=1）表示「要向量，但只在主機已經把串流分頻（rate_div > 1）的那一段」。
 *
 * 相容：
 * - 舊主機不認得 vrMvHalf（/launch 的參數是逐一查名字，沒查的鍵等於不存在），也沒收到 vrSrvFruc=1 → 整場不算不送，
 *   回覆裡沒有 vrSrvFruc／vrMvHalf，client 照舊用頭盔自己估的位移。
 * - 帶 vrSrvFruc=1 的 client（開場就選半速並補幀、舊 client）行為不變：每一張都算、都送，回覆也不多欄位。
 *   兩個鍵都帶時以 vrSrvFruc 為準（half_only＝false）。
 *
 * 這個檔只有純函式，不依賴平台；video.cpp、nvhttp.cpp 與兩個平台的估計器共用，單元測試直接測。
 */
#pragma once

namespace vr::mv_half {

  /// client 有沒有要協力向量（整場都要，或只在半速時要）。nvhttp 拿它取代原本只看 vrSrvFruc 的條件
  constexpr bool wants_vectors(bool asked_srv_fruc, bool asked_mv_half) {
    return asked_srv_fruc || asked_mv_half;
  }

  /// 這一場是不是「只在半速時才算、才送」：主機同意送向量（agreed_srv_fruc，含平台、設定、多連線、不是一幀兩張影像
  /// 這些既有條件），而且 client 只帶了 vrMvHalf。回覆裡的 vrMvHalf=1 就是這個值
  constexpr bool half_only(bool asked_srv_fruc, bool asked_mv_half, bool agreed_srv_fruc) {
    return agreed_srv_fruc && asked_mv_half && !asked_srv_fruc;
  }

  /// 交給估計器的分頻。0＝這一張不估、不送（估計器要把上一張參考作廢，下一次真的要估時從乾淨狀態開始）；
  /// 其餘＝編碼分頻（至少 1）。half_only＝false 時和原本直接傳 enc_div 完全相同
  constexpr int stage_div(bool half_only, int enc_div) {
    if (half_only && enc_div <= 1) {
      return 0;
    }
    return enc_div < 1 ? 1 : enc_div;
  }

  /// stage_div 的結果是不是「這一張不估、不送」
  constexpr bool idle(int stage_div_value) {
    return stage_div_value <= 0;
  }

}  // namespace vr::mv_half
