// pose_policy.h - VipleStream §VR（2026-10-05、2026-10-31）：tracking 送給 SteamVR 的速度與 poseTimeOffset 怎麼決定（純函式）。
//
// 不依賴 OpenVR 與 Win32，tracking.cpp 與單元測試共用。
//   - 舊規則（legacy）：超過 2T（stale_zero_vel_us）沒有新樣本就重送上一個 pose，速度與 HMD 的 poseTimeOffset 歸零；
//     控制器的 poseTimeOffset 一直是 0。
//   - §VR-CTRL-OFFSET（pose_flags bit0）：控制器的 poseTimeOffset 與 HMD 用同一個目標時間（client 以同一個預測時間
//     locate 頭與雙手），上限改用 ctrl_extrap_cap_us。
//   - §VR-STALE-HOLD（pose_flags bit1）：2T < age ≤ hold_max_us（stale_oor_ctrl_us，300 ms）時保留線速度，
//     poseTimeOffset 照實設成「目標 − 現在」（下限放寬到 −hold_max_us），SteamVR 從樣本的目標時間繼續外插；
//     角速度在 50 ms 內線性衰減到 0。超過 hold_max_us 回到舊規則。
//   - §VR-STALE-BLEND（pose_flags bit3，2026-10-31）：新預設 stale 政策。進 stale 後 offset 不歸零（保持最後一筆有效值），
//     線速度與角速度在 40 ms 內線性衰減到 0；衰減期間位置與旋轉外插，超過 40 ms 後姿態停在外插終點不再前進；
//     新樣本到達後 40 ms 內，回報姿態在凍結/外插終點與新姿態間線性內插/slerp，消除硬跳。空窗 < 2T（未進 stale）不混合。
//   - §VR-STALE-COAST（pose_flags bit4，2026-11-13，vr_stale_policy = coast；預設仍是 blend）：修 blend 的三個問題。
//     SteamVR 的語意是「姿態時刻＝回報時刻＋poseTimeOffset，之後照回報的速度外插」。blend 進 stale 重送時 offset 不變、
//     位置卻只補了「過了門檻之後」那一小段，等於把同一個位置重新標成晚 25～50 ms 的時刻——SteamVR 已經外插出去的
//     「速度×25～50 ms」整段被收回，拍子往回跳（外出 15 分鐘 453 次，右手最大約 14 cm）；接著 40 ms 內速度被壓到 0，
//     而七成的空窗不到 40 ms；恢復時又拿固定的凍結點對移動中的新位置做內插，拍子持續落後。coast 的做法：
//       1. 重送的姿態取自一條連續的軌跡：姿態時刻每前進 x 秒，位置前進「速度×g(x)」。空窗 60 ms 以內 g(x)＝x
//          （照最後的速度等速前進，和完全不重送時 SteamVR 自己外插的結果相同）；之後 40 ms 內速度線性降到 0。
//          衰減從「第一次在 60 ms 之後重送」的那一刻起算，重送晚了也不會跳。
//       2. 恢復時算出「舊軌跡走到新樣本的姿態時刻時在哪裡」與新樣本的落差，把落差當成一個 40 ms 內線性消掉的偏移量
//          加在之後的新樣本上（等速運動時落差是 0，完全沒有副作用）；速度直接用新樣本的。
//       3. stale 期間每 5 ms 重送一次（原本每 25 ms：衰減曲線只被取樣一兩次，中間是鋸齒）。
//     空窗裡的加速度沒有資料，誤差修不掉（½·a·t²）；這裡只保證我們自己不再製造跳動。
//   - §VR-HEAD-PREDICT（2026-12-27，pose_flags bit6）：HMD 的位置外插也補上加速度二次項與接軌。
//     理由和 §VR-HEAD-SMOOTH 的 runtime 相同：SteamVR 只照回報的速度等速外插，外地線路的外插長度 E＝pred−offset
//     每筆在 77～100 ms 之間跳，漏掉的 ½·a·E² 跟著跳；>100 ms 時 SteamVR 又把它夾住。hmd_predictor_t 在交進
//     stale_blender 前把樣本改成「在顯示時刻斜率為 v＋g·a·E、位置為 P(E)」的那一份，E 太大再先推 s 秒並把
//     poseTimeOffset 加 s，讓 SteamVR 剩下的外插有餘裕；關掉旗標時 tracking 完全不碰輸入（逐位相同）。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#include "vr_math.h"
#include "../../../vr/head_acc.h"
#include "../../../vr/head_extrap.h"

namespace vrdrv {

  constexpr double k_offset_floor_s = -0.05;  ///< 平常的 poseTimeOffset 下限（-50 ms）
  constexpr double k_hold_ang_fade_us = 50000.0;  ///< hold 期間角速度衰減到 0 的時間（50 ms）

  /// §VR-STALE-BLEND 常數（2026-10-31）：
  /// 40 ms 速度線性衰減時間（約 120 Hz 下 5 幀、90 Hz 下 3.6 幀）：
  /// 避免一步歸零帶來的加速度衝擊與頓挫感，同時防止長時間以舊速度外插導致大幅過衝；超過 40 ms 後停在外插終點不再前進。
  constexpr uint32_t k_blend_decay_us = 40000;
  constexpr double k_blend_decay_s = 0.040;

  /// 40 ms 恢復混合時間：
  /// 新樣本到達後 40 ms 內在「凍結（或外插終點）姿態」與新姿態之間以線性/slerp 內插，權重依時間 0→1，
  /// 速度直接用新樣本值；既能完全消除空窗恢復時的硬跳（jump），又不會產生拖泥帶水的黏滯感。
  constexpr uint32_t k_blend_recover_us = 40000;
  constexpr double k_blend_recover_s = 0.040;

  /// §VR-STALE-COAST 常數（2026-11-13）：
  /// 等速前進到空窗 60 ms：外出實測的空窗七成不到 40 ms、九成不到 80 ms，這一段不動速度就是零誤差（等速時）；
  /// SteamVR 自己的外插在約 100 ms 封頂，所以 60 ms 起用 40 ms 把速度降到 0，剛好在 100 ms 停下來。
  constexpr double k_coast_start_s = 0.060;
  constexpr double k_coast_start_min_s = 0.025;  ///< SteamVR 的外插很長時，最早這麼久就開始降速（不早於 stale 門檻）
  constexpr double k_coast_total_s = 0.080;  ///< 顯示出來的總外插（SteamVR 的那一段＋空窗）到這麼多就開始降速
  constexpr double k_coast_decay_s = 0.040;
  constexpr double k_coast_recover_s = 0.040;  ///< 恢復時的落差在這段時間內線性消掉（最短）
  /// §VR-RECOVER-SMOOTH（2026-12-07）：落差大時拉長消掉的時間，讓「追回落差」額外加在顯示位置上的速度不超過這個值（m/s）。
  /// 2026-12-07 配戴：恢復時的落差最大 253 mm，40 ms 消掉等於拍子瞬間多出 6.3 m/s。0＝不拉長（回到固定 40 ms）
  constexpr double k_coast_recover_vmax = 1.0;
  constexpr double k_coast_recover_max_s = 0.100;  ///< 再大的落差也在這段時間內消完（手不會晚超過約 0.1 秒）
  constexpr uint32_t k_coast_resend_ms = 5;  ///< stale 期間的重送週期

  /// §VR-RECOVER-SMOOTH：恢復時的落差（公尺）要用多久消掉。vmax ≤ 0＝固定 k_coast_recover_s
  inline double coast_recover_s(double jump_m, double vmax) {
    if (!(vmax > 0.0) || !std::isfinite(jump_m)) {
      return k_coast_recover_s;
    }
    return std::clamp(jump_m / vmax, k_coast_recover_s, k_coast_recover_max_s);
  }
  constexpr uint32_t k_coast_resend_until_ms = 200;  ///< 軌跡還在變的期間才密集重送（60＋40 ms，留餘裕）；之後回到原本的週期

  struct pose_policy_in_t {
    int64_t age_us = 0;  ///< 距上一張新樣本（新樣本那一次是 0）
    uint32_t zero_vel_us = 25000;  ///< stale 門檻：max(2T, 25 ms)（session config 的 stale_zero_vel_us）
    uint32_t hold_max_us = 300000;  ///< hold 上限／控制器 OOR 門檻（300 ms，原 100 ms）
    bool ctrl_offset = true;  ///< pose_flags bit0（預設 enabled）
    bool stale_hold = false;  ///< pose_flags bit1
    bool stale_blend = true;  ///< pose_flags bit3（VRIPC_POSE_F_STALE_BLEND，預設 enabled）
    bool stale_coast = false;  ///< pose_flags bit4（VRIPC_POSE_F_STALE_COAST）；設了就優先於 blend／hold
    double raw_off_s = 0.0;  ///< (樣本的目標時間 − 現在)，秒
    uint32_t hmd_cap_us = 50000;  ///< hmd_extrap_cap_us（0＝50 ms）
    uint32_t ctrl_cap_us = 50000;  ///< ctrl_extrap_cap_us（0＝50 ms）
  };

  struct pose_policy_t {
    bool stale = false;  ///< age > zero_vel_us
    bool hold = false;  ///< §VR-STALE-HOLD 生效中
    bool blend = false;  ///< §VR-STALE-BLEND 生效中
    /// §REVIEW-1103：設定上有沒有開 §VR-STALE-BLEND（不論目前是否 stale）。恢復混合要看這個——
    /// 新樣本到達那一刻 age＝0、stale＝false，blend 必為 false，拿 blend 判斷會讓恢復混合永遠不觸發。
    bool blend_enabled = false;
    /// §VR-STALE-COAST 開著（不論目前是否 stale）。stale 時 blend 也會是 true（沿用 keep_offset、pose_history 記錄等既有路徑），
    /// 但倍率與外插量由 stale_blender_t 依實際時間算，這裡的 lin_scale／ang_scale／extrap_dt_s 不用
    bool coast = false;
    bool zero_vel = false;  ///< 速度與 offset 歸零（legacy 或 blend 衰減完畢）
    bool keep_offset = false;  ///< 進 stale 後保持最後一筆有效 offset（blend 模式為 true）
    double lin_scale = 1.0;  ///< 線速度衰減倍率
    double ang_scale = 1.0;  ///< 角速度衰減倍率
    double extrap_dt_s = 0.0;  ///< blend 模式下的外插時間積分量（秒，上限 20 ms）
    double hmd_off_s = 0.0;  ///< HMD 的 poseTimeOffset
    double ctrl_off_s = 0.0;  ///< 控制器的 poseTimeOffset
  };

  inline pose_policy_t decide_pose_policy(const pose_policy_in_t &in) {
    pose_policy_t r;
    r.stale = in.age_us > (int64_t) in.zero_vel_us;
    r.coast = in.stale_coast;
    r.blend = r.stale && (in.stale_blend || in.stale_coast);
    r.blend_enabled = in.stale_blend || in.stale_coast;
    r.hold = r.stale && !r.blend && in.stale_hold && in.age_us <= (int64_t) in.hold_max_us;

    if (r.blend && r.coast) {
      // §VR-STALE-COAST：offset 保持最後一筆有效值（姿態時刻跟著「現在」走），速度不在這裡歸零——軌跡由 stale_blender_t 算
      r.keep_offset = true;
      r.zero_vel = false;
    } else if (r.blend) {
      r.keep_offset = true;
      const int64_t stale_dt_us = in.age_us - (int64_t) in.zero_vel_us;
      if (stale_dt_us < (int64_t) k_blend_decay_us) {
        const double u = (double) stale_dt_us / (double) k_blend_decay_us;
        r.lin_scale = std::clamp(1.0 - u, 0.0, 1.0);
        r.ang_scale = r.lin_scale;
        const double t_s = (double) stale_dt_us / 1e6;
        // ∫₀ᵗ (1 - τ/T) dτ = t - t²/(2T)
        r.extrap_dt_s = t_s - (t_s * t_s) / (2.0 * k_blend_decay_s);
        r.zero_vel = false;
      } else {
        r.lin_scale = 0.0;
        r.ang_scale = 0.0;
        // 超過 40 ms：停在外插終點（∫₀ᵀ (1 - τ/T) dτ = T/2 = 20 ms），不再前進
        r.extrap_dt_s = k_blend_decay_s * 0.5;
        r.zero_vel = true;
      }
    } else if (r.hold) {
      r.ang_scale = std::clamp(1.0 - (double) (in.age_us - (int64_t) in.zero_vel_us) / k_hold_ang_fade_us, 0.0, 1.0);
      r.lin_scale = 1.0;
      r.zero_vel = false;
    } else {
      r.zero_vel = r.stale;
      if (r.stale) {
        r.lin_scale = 0.0;
        r.ang_scale = 0.0;
      }
    }

    const double off_floor = (r.hold || r.blend) ? -(double) in.hold_max_us / 1e6 : k_offset_floor_s;
    auto clamp_off = [&](uint32_t cap_us) {
      const double cap = (double) (cap_us != 0 ? cap_us : 50000) / 1e6;
      double o = in.raw_off_s;
      if (!std::isfinite(o) || o < off_floor) {
        o = off_floor;
      }
      if (o > cap) {
        o = cap;
      }
      return (r.zero_vel && !r.keep_offset) ? 0.0 : o;
    };
    r.hmd_off_s = clamp_off(in.hmd_cap_us);
    r.ctrl_off_s = in.ctrl_offset ? clamp_off(in.ctrl_cap_us) : 0.0;
    return r;
  }

  /// SteamVR 會把「offset 是 off_s 的回報」再照回報的速度外插多久：pred_s − off_s，夾在 0～100 ms（SteamVR 自己在約 100 ms 封頂）。
  /// pred_s＝SteamVR 目前替 app 預測姿態的時間（從「現在」起算；driver 從 scene 層的 SubmitLayer 得知，0＝不知道 → 回 0）。
  /// 提交畫面比 app 取姿態晚一個算圖時間，所以這個估計值偏小幾毫秒。
  inline double steamvr_extrap_s(double pred_s, double off_s) {
    if (!(pred_s > 0.0) || !std::isfinite(off_s)) {
      return 0.0;
    }
    return std::clamp(pred_s - off_s, 0.0, 0.1);
  }

  /// §VR-CTRL-EXTRAP（2026-11-13，vr_ctrl_extrap_ms）：SteamVR 對控制器最多只外插 keep_s 秒（< 0＝不限制＝原本的行為）。
  /// SteamVR 只有一個預測時間（HMD 的 vsync-to-photons），我們為了讓頭對上串流畫面顯示的時刻把它設成 30～60 ms，控制器
  /// 也跟著被外插到那裡：頭盔已經預測了約 24 ms 之後，SteamVR 再用「回報當下的速度」直線外插 18～25 ms（區網）／45～55 ms
  /// （外出），而且回給遊戲的速度不跟著外插。揮拍是高加速度的動作——位置被直線延伸、速度卻是舊的，桌球的力道與方向
  /// 因此忽大忽小（頭盔直接執行遊戲時只有前面那 24 ms）。
  /// 做法：回報之前把姿態沿著它自己的速度往回推「超過上限的那一段」，poseTimeOffset 不動。SteamVR 照樣外插整段，結果等於
  /// 只外插了 keep_s（等速時嚴格成立）；不必把 offset 加大，所以不依賴 SteamVR 對 50 ms 以上 offset 的行為。
  /// 回傳值＝要往回推多久（秒）。
  inline double ctrl_backdate_s(double pred_s, double off_s, double keep_s) {
    if (keep_s < 0.0) {
      return 0.0;
    }
    const double full = steamvr_extrap_s(pred_s, off_s);
    return full - (std::min)(full, keep_s);
  }

  /// §VR-CTRL-PREDICT（2026-11-15，pose_flags 的 VRIPC_POSE_F_CTRL_PREDICT；vr_ctrl_extrap_ms = auto）：控制器預測到畫面顯示的
  /// 時刻，而且軌跡不因為上行的抖動變粗。
  ///
  /// 背景。SteamVR 把最新一筆樣本照它的速度直線外插到顯示時刻（外地約 40～60 ms）。兩個問題：
  ///   1. 每一格拿到的樣本年齡不一樣（上行抖動 δ）。直線外插的斜率是樣本的速度 v，但「外插之後的那條軌跡」真正的斜率是
  ///      v＋a·E（E＝外插長度、a＝加速度）——差的那一項 a·E·δ 就是每一格的位置雜訊（揮拍 30 m/s²、E 41 ms、δ 5 ms → 6 mm），
  ///      回給遊戲的速度也是舊的（v，不是顯示時刻的速度）。桌球的反彈因此忽大忽小。
  ///   2. 11-13～14 的做法是把外插縮短（上限 20 ms，後來依抖動再縮）：軌跡平滑了，但手比畫面晚 31～47 ms，
  ///      擊球的時機對不上（2026-11-15 配戴回報）。
  /// 做法。照樣外插到顯示時刻，但把斜率改對：回報的速度＝v＋a·K，位置＝x − v·B − a·K·E。
  ///   E＝SteamVR 會外插的長度（pred − offset）的平滑值（約 2 秒）；K＝要保留的預測長度（平常＝E）；B＝E − K（平常＝0）。
  ///   SteamVR 算出來的是 位置＋速度×(E＋δ) ＝ x ＋ v·(K＋δ) ＋ a·K·δ：等於「從樣本往前直線預測 K」那條軌跡，沿著它自己的
  ///   斜率走 δ——抖動只剩二階的量；遊戲拿到的速度就是這條軌跡的斜率（位置的差分和 API 的速度一致）。旋轉同理（角加速度）。
  ///   a 取相鄰兩筆樣本速度的差分（用樣本自己的時刻，和到達時間無關），再以 12 ms 的時間常數平滑。
  /// 扳機按著的那隻手（held）：K 慢慢降到 0（每秒 0.25 秒，40 ms 約 160 ms 走完）、放開之後再慢慢回到 E。
  ///   預測到顯示時刻的姿態比按鍵「新」了 E＋上行延遲（外地 80 ms 上下）：拋球時手往上、放開、馬上停住，遊戲在放開的那一格
  ///   拿到的是 80 ms 之後、已經慢下來（v＋a·E 甚至是負的）的手，球就往下掉。按著扳機的手在做的是「放開那一刻要準」的事
  ///   （拿球、拋、抓），所以那隻手不預測，交給遊戲的是樣本那一刻的位置與速度；另一隻手（拍子）照常預測。
  struct ctrl_predictor_t {
    static constexpr double k_acc_tau_s = 0.012;  ///< 加速度的平滑時間常數
    static constexpr double k_dt_min_s = 0.0003;  ///< 兩筆樣本的時刻差小於這個值：不更新加速度（同一筆或重複）
    static constexpr double k_dt_max_s = 0.030;  ///< 大於這個值（空窗）：加速度歸零重新估
    static constexpr double k_acc_max = 150.0;  ///< m/s²
    static constexpr double k_alpha_max = 3000.0;  ///< rad/s²
    static constexpr int k_e_warm_n = 64;
    static constexpr double k_e_alpha_warm = 1.0 / 16.0;
    static constexpr double k_e_alpha = 1.0 / 1024.0;
    static constexpr double k_keep_slew = 0.25;  ///< K 每秒最多變這麼多秒
    static constexpr double k_keep_held_s = 0.0;  ///< 扳機按著時的 K
    /// 放開扳機之後這麼久才開始回到預測：K 在變的時候位置的差分會比真的速度多（或少）25%，遊戲算拋出速度用的那幾格
    /// （放開的那一格與前後）要落在 K 不動的時候（2026-11-15 無人量測：放開就開始回升時，放開那一格的差分速度偏高 16%）
    static constexpr double k_release_hold_s = 0.15;
    /// §VR-RECOVER-SMOOTH（2026-12-07）：上行停頓之後不立刻加回 a·K。
    /// 2026-12-07 配戴（家用 Wi-Fi＋頭盔熱點同一顆無線電、每秒一次 40～150 ms 的上行停頓）：最快的四顆球（11～21 m/s，平常約 6.3）
    /// 都在停頓恢復後 4～5 ms 擊出。恢復那一刻速度從空窗前的值直接換成新樣本，再加上 a·K（停頓剛結束的那幾筆樣本成批到達、
    /// 速度差分算出來的加速度最不可靠）。做法：兩筆新樣本「到達」相隔超過 k_recover_gap_s 就算停頓過；之後 k_recover_hold_s 內
    /// a·K 完全不加，到 k_recover_ramp_s 線性加回，這段期間 a·K 對速度的修正最多 k_recover_dv_max。
    /// 顯示位置不受影響（x＋v·K 和 a 無關，見 on_fresh 的推導），變的只是回報的速度（斜率），所以手不會因此變晚。
    /// 顯示位置的衝刺（主因）在 stale_blender_t::process_coast 的「晚到的樣本重新接軌」處理；這裡只管回報給遊戲的速度。
    static constexpr double k_recover_gap_s = 0.025;
    static constexpr double k_recover_hold_s = 0.020;
    static constexpr double k_recover_ramp_s = 0.060;
    static constexpr double k_recover_dv_max = 1.0;  ///< m/s
    bool recover_smooth = true;  ///< false＝停頓之後照常加 a·K（這項修正之前的行為；單元測試對照用）

    void reset() {
      arrival_valid_ = false;
      recover_active_ = false;
      last_acc_w_ = 1.0;
      have_prev_ = false;
      acc_ = math::vec3_t {};
      alpha_ = math::vec3_t {};
      e_valid_ = false;
      e_s_ = 0.0;
      e_warm_ = 0;
      keep_valid_ = false;
      keep_s_ = 0.0;
      held_seen_ = false;
      out_valid_ = false;
    }

    /**
     * @brief 每一筆新樣本呼叫一次。
     * @param target_qpc 這一筆姿態所在的時刻（server tick）
     * @param full_s SteamVR 會把這一筆外插多久（steamvr_extrap_s；0＝還不知道預測時間 → 不改動樣本）
     * @param held 這隻手的扳機按著
     */
    void on_fresh(const float pos[3], const float rot[4], const float lin_vel[3], const float ang_vel[3], int64_t target_qpc, double full_s, bool held,
                  int64_t now_qpc, int64_t qpf) {
      const double qf = qpf > 0 ? (double) qpf : 1.0;
      const math::vec3_t x {pos[0], pos[1], pos[2]};
      const math::quat_t q = math::normalize(math::quat_t {rot[0], rot[1], rot[2], rot[3]});
      const math::vec3_t v {lin_vel[0], lin_vel[1], lin_vel[2]};
      const math::vec3_t w {ang_vel[0], ang_vel[1], ang_vel[2]};

      // §VR-RECOVER-SMOOTH：上行停頓過（到達時間，不是樣本時刻：成批到達的樣本時刻是連續的）→ 從這一筆起算恢復期
      if (arrival_valid_ && (double) (now_qpc - arrival_prev_qpc_) / qf > k_recover_gap_s) {
        recover_active_ = true;
        recover_qpc_ = now_qpc;
      }
      arrival_valid_ = true;
      arrival_prev_qpc_ = now_qpc;

      // 加速度：相鄰兩筆的速度差分（樣本自己的時刻）＋一階平滑
      bool take_prev = true;
      if (have_prev_) {
        const double dt = (double) (target_qpc - tau_prev_qpc_) / qf;
        if (dt < 0.0 || dt > k_dt_max_s) {
          acc_ = math::vec3_t {};
          alpha_ = math::vec3_t {};
        } else if (dt < k_dt_min_s) {
          take_prev = false;
        } else {
          const double g = 1.0 - std::exp(-dt / k_acc_tau_s);
          acc_ = clamp_len(math::vec3_t {acc_.x + ((v.x - v_prev_.x) / dt - acc_.x) * g, acc_.y + ((v.y - v_prev_.y) / dt - acc_.y) * g,
                                         acc_.z + ((v.z - v_prev_.z) / dt - acc_.z) * g},
                           k_acc_max);
          alpha_ = clamp_len(math::vec3_t {alpha_.x + ((w.x - w_prev_.x) / dt - alpha_.x) * g, alpha_.y + ((w.y - w_prev_.y) / dt - alpha_.y) * g,
                                           alpha_.z + ((w.z - w_prev_.z) / dt - alpha_.z) * g},
                             k_alpha_max);
        }
      }
      if (take_prev) {
        have_prev_ = true;
        tau_prev_qpc_ = target_qpc;
        v_prev_ = v;
        w_prev_ = w;
      }

      // E：SteamVR 外插長度的平滑值
      if (!(full_s > 0.0) || !std::isfinite(full_s)) {
        e_valid_ = false;
        e_s_ = 0.0;
        e_warm_ = 0;
      } else if (!e_valid_) {
        e_valid_ = true;
        e_s_ = full_s;
        e_warm_ = 1;
      } else {
        e_s_ += (full_s - e_s_) * (e_warm_ < k_e_warm_n ? k_e_alpha_warm : k_e_alpha);
        if (e_warm_ < k_e_warm_n) {
          ++e_warm_;
        }
      }

      // K：保留的預測長度。平常＝E；扳機按著時慢慢降到 0，放開之後過 k_release_hold_s 才開始回升
      if (held) {
        held_seen_ = true;
        held_qpc_ = now_qpc;
      }
      const bool hold = held || (held_seen_ && (double) (now_qpc - held_qpc_) / qf < k_release_hold_s);
      const double target = hold ? (std::min)(k_keep_held_s, e_s_) : e_s_;
      if (!keep_valid_) {
        keep_valid_ = true;
        keep_s_ = target;
      } else {
        const double step = k_keep_slew * std::clamp((double) (now_qpc - keep_qpc_) / qf, 0.0, 0.1);
        keep_s_ += std::clamp(target - keep_s_, -step, step);
      }
      keep_s_ = std::clamp(keep_s_, 0.0, e_s_);
      keep_qpc_ = now_qpc;

      const double k = keep_s_;
      const double b = e_s_ - k;
      const double ke = k * e_s_;
      // §VR-RECOVER-SMOOTH：恢復期間加速度項的權重（位置與速度用同一個，軌跡仍是「從樣本直線預測 K」那一條）
      double acc_w = 1.0, alpha_w = 1.0;
      if (recover_active_) {
        const double t = (double) (now_qpc - recover_qpc_) / qf;
        if (!recover_smooth || t < 0.0 || t >= k_recover_ramp_s) {
          recover_active_ = false;
        } else {
          // 只壓「讓速度變大」的那一部分（加速中）；減速時 a·K 讓回報的速度變小，照常加
          const double ramp = std::clamp((t - k_recover_hold_s) / (k_recover_ramp_s - k_recover_hold_s), 0.0, 1.0);
          if (acc_.x * v.x + acc_.y * v.y + acc_.z * v.z > 0.0) {
            acc_w = ramp;
            const double dv = acc_len() * k * acc_w;
            if (dv > k_recover_dv_max) {
              acc_w *= k_recover_dv_max / dv;
            }
          }
          if (alpha_.x * w.x + alpha_.y * w.y + alpha_.z * w.z > 0.0) {
            alpha_w = ramp;
          }
        }
      }
      const math::vec3_t a {acc_.x * acc_w, acc_.y * acc_w, acc_.z * acc_w};
      const math::vec3_t al {alpha_.x * alpha_w, alpha_.y * alpha_w, alpha_.z * alpha_w};
      const math::vec3_t xo {x.x - v.x * b - a.x * ke, x.y - v.y * b - a.y * ke, x.z - v.z * b - a.z * ke};
      const math::vec3_t vo {v.x + a.x * k, v.y + a.y * k, v.z + a.z * k};
      // 旋轉向量 −(ω·B ＋ α·K·E)（世界座標，和 stale_blender_t 往回推的寫法相同）
      const math::vec3_t r {-(w.x * b + al.x * ke), -(w.y * b + al.y * ke), -(w.z * b + al.z * ke)};
      const math::quat_t qo = math::normalize(math::mul(math::quat_from_angvel(r, 1.0), q));
      const math::vec3_t wo {w.x + al.x * k, w.y + al.y * k, w.z + al.z * k};
      last_acc_w_ = acc_w;
      out_pos_ = xo;
      out_rot_ = qo;
      out_lin_vel_ = vo;
      out_ang_vel_ = wo;
      out_valid_ = true;
    }

    /// 把最近一筆算好的結果寫回去（沒有結果就不動）
    void apply(float pos[3], float rot[4], float lin_vel[3], float ang_vel[3]) const {
      if (!out_valid_) {
        return;
      }
      pos[0] = (float) out_pos_.x;
      pos[1] = (float) out_pos_.y;
      pos[2] = (float) out_pos_.z;
      rot[0] = (float) out_rot_.x;
      rot[1] = (float) out_rot_.y;
      rot[2] = (float) out_rot_.z;
      rot[3] = (float) out_rot_.w;
      lin_vel[0] = (float) out_lin_vel_.x;
      lin_vel[1] = (float) out_lin_vel_.y;
      lin_vel[2] = (float) out_lin_vel_.z;
      ang_vel[0] = (float) out_ang_vel_.x;
      ang_vel[1] = (float) out_ang_vel_.y;
      ang_vel[2] = (float) out_ang_vel_.z;
    }

    double keep_s() const {
      return keep_s_;
    }

    /// 手比顯示時刻晚多久（＝E − K；平常是 0）
    double lag_s() const {
      return e_s_ - keep_s_;
    }

    double extrap_s() const {
      return e_s_;
    }

    double acc_len() const {
      return std::sqrt(acc_.x * acc_.x + acc_.y * acc_.y + acc_.z * acc_.z);
    }

    /// §VR-RECOVER-SMOOTH：最近一筆的加速度項權重（1＝照常；< 1＝停頓恢復期間）
    double acc_weight() const {
      return last_acc_w_;
    }

  private:
    static math::vec3_t clamp_len(const math::vec3_t &a, double max_len) {
      const double n = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
      if (n <= max_len || n <= 0.0) {
        return a;
      }
      const double s = max_len / n;
      return math::vec3_t {a.x * s, a.y * s, a.z * s};
    }

    bool arrival_valid_ = false;
    int64_t arrival_prev_qpc_ = 0;
    bool recover_active_ = false;
    int64_t recover_qpc_ = 0;
    double last_acc_w_ = 1.0;
    bool have_prev_ = false;
    int64_t tau_prev_qpc_ = 0;
    math::vec3_t v_prev_ {};
    math::vec3_t w_prev_ {};
    math::vec3_t acc_ {};
    math::vec3_t alpha_ {};
    bool e_valid_ = false;
    double e_s_ = 0.0;
    int e_warm_ = 0;
    bool keep_valid_ = false;
    double keep_s_ = 0.0;
    int64_t keep_qpc_ = 0;
    bool held_seen_ = false;
    int64_t held_qpc_ = 0;
    bool out_valid_ = false;
    math::vec3_t out_pos_ {};
    math::quat_t out_rot_ {};
    math::vec3_t out_lin_vel_ {};
    math::vec3_t out_ang_vel_ {};
  };

  /// §VR-HEAD-PREDICT（2026-12-27，pose_flags 的 VRIPC_POSE_F_HEAD_PREDICT）：SteamVR 場次的 HMD 加速度外插與接軌。
  ///
  /// SteamVR 的模型是「回報姿態（時刻＝回報現在＋poseTimeOffset），照回報速度等速外插到顯示時刻」，
  /// 外插長度 E＝pred_s−offset（夾在 0～100 ms）。目標是讓顯示位置等於
  ///   P(E)＝x＋v·E＋g·½·a·E²，斜率＝v＋g·a·E。
  /// 所以回報速度 v'＝v＋g·a·E、位置 x'＝P(E)−v'·E；SteamVR 算完 x'＋v'·E 就回到 P(E)，回給遊戲的速度也是
  /// 顯示時刻的斜率。E 超過 120 ms 之後的收斂與上限直接沿用 viple_xr_head.h 的 head_pos_at 規則（head_extrap.h）。
  /// E 用約 2 秒的一階低通：offset 每筆都在抖，pred_s 只需慢慢跟；平滑過的 E 套進 v' 與 x' 後，實際 SteamVR
  /// 外插長度 E_actual 與平滑值不同造成的殘差只有 ½·g·a·(E_actual−E_s)²。
  ///
  /// 加速度就是 head_acc_t 的輸出乘上 g，不另外補它 30 ms 平滑的延遲、也不收縮小加速度（2026-12-27 模擬對照）：補延遲
  /// 在單一正弦上最好，但一般動作（多個頻率疊加）的抖動 p95 反而比完全不修還大（7.2 對 6.3 mm），速度有 0.004 m/s 的雜訊
  /// 時 p50 也輸；頭盔靜置時實際的速度雜訊約 0.0005 m/s，收縮小加速度沒有可壓的東西。
  ///
  /// 為什麼要預推（>90 ms）：SteamVR 自己把外插夾在 100 ms，接近上限時一點 jitter 就撞上限、位置凍住。E_raw 超過
  /// 90 ms 時把姿態沿著 P/v' 往前推 s＝E_raw−60 ms，poseTimeOffset 同時加 s（姿態時刻往前、剩餘外插變 60 ms）；
  /// 位置 x_rep＝P(E_s)−v'·(E_s−s)，SteamVR 剩下的外插 R＝E_raw−s 算完仍是 P(E_s)＋v'·(E_raw−E_s)，
  /// 與有無預推無關，所以跨過門檻時單純是座標約定改變、顯示位置連續。
  /// §VR-HEAD-SMOOTH 第二輪（2026-12-27）：轉動也補角加速度二次項（世界座標，方向慣例同 pose_history 的
  /// q(t)＝exp(ω t)·q 與 stale_blender）：Q(E)＝exp(ω·ec＋g·α·(½q²＋q·(ec−q)))·q、ω'＝ω＋g·α·q_lim，
  /// 回報 q'＝exp(−ω'·(E_s−s))·Q(E_s)、角速度 ω'；s 是預推秒數，α＝0 時與舊版只轉 exp(ω·s) 相同。
  ///
  /// 接軌：樣本替換時把舊樣本以二次式外推到新樣本時刻，與新樣本位置的落差 delta 記進平滑位移，
  /// 每次新樣本乘上 exp(−dt/τ)（與 head_smoother_t 相同：τ＝0～20 ms 由平均外插長度決定，區網 <35 ms ⇒ τ＝0，
  /// >70 ms ⇒ 20 ms；落差 >0.30 m 或換 space_epoch、取樣時刻倒退／空窗 >250 ms 直接到位）。
  /// 為什麼用樣本時刻而不是顯示時刻比：平滑是為了消除樣本替換造成的不連續；在顯示時刻比較會把 Taylor 截斷誤差
  /// （jerk·E²·dt／2）也當成落差，τ＝20 ms 時會積成約 4 mm 的穩態偏移（τ 50 ms 時約 10 mm）；在樣本時刻比只剩 O(jerk·dt³) 的殘差。
  ///
  /// 安全退回：pred_s＝0（還沒有畫面）、任何非有限輸入、追蹤中斷、重新置中（reset 或 space_epoch 改變）都
  /// 讓 out_valid_＝false、完全不改輸入（等於舊規則）。stale／coast／recover 仍全交給 stale_blender_t。
  struct hmd_predictor_t {
    static constexpr double k_e_tau_s = 2.0;  ///< E 的低通時間常數（約 2 秒）
    static constexpr double k_preshift_on_s = 0.090;  ///< E_raw 超過這個值才預推（SteamVR 封頂 100 ms，留 10 ms）
    static constexpr double k_preshift_rem_s = 0.060;  ///< 預推後 SteamVR 剩下的外插上限（約 60 ms）
    /// 單元測試對照用：false＝不做樣本替換接軌（其他公式照常）
    bool trajectory_smooth = true;

    void reset() {
      acc_.reset();
      ang_acc_.reset();
      have_epoch_ = false;
      epoch_ = 0;
      have_sample_base_ = false;
      sample_base_qpc_ = 0;
      prev_sample_valid_ = false;
      prev_sample_qpc_ = 0;
      prev_raw_pos_ = math::vec3_t {};
      prev_raw_vel_ = math::vec3_t {};
      prev_raw_acc_ = math::vec3_t {};
      e_valid_ = false;
      e_s_ = 0.0;
      e_avg_valid_ = false;
      e_avg_ = 0.0;
      tau_ = 0.0;
      have_frame_ = false;
      smooth_off_ = math::vec3_t {};
      out_valid_ = false;
      out_pos_ = math::vec3_t {};
      out_rot_ = math::quat_t {};
      out_lin_vel_ = math::vec3_t {};
      out_ang_vel_ = math::vec3_t {};
      out_pre_shift_s_ = 0.0;
      out_extrap_s_ = 0.0;
      out_smooth_len_ = 0.0;
      out_acc_len_ = 0.0;
      out_ang_acc_len_ = 0.0;
    }

    /**
     * @brief 每一筆新 HMD 樣本呼叫一次（旗標開著才呼叫）。
     * @param sample_qpc 這一筆姿態的時刻（server tick；用樣本自己的時刻估加速度與 E 平滑）
     * @param off_s 這一筆的 nominal poseTimeOffset（pose_policy 夾過，秒）
     * @param pred_s SteamVR 最近幾幀的姿態預測時間（0＝還不知道）
     * @param gain 0～1 的加速度比例（vr_head_accel_gain/100）
     * @param space_epoch 樣本的空間 epoch（變了／重新置中直接到位）
     * @param now_qpc 這一筆回報進來的時刻（stale_blender 用同一個 now）
     * @param qpf QPC 頻率
     * @return true＝有產生輸出（apply 可用）；false＝安全退回，輸入維持舊值
     */
    bool on_fresh(const float pos[3], const float rot[4], const float lin_vel[3], const float ang_vel[3], int64_t sample_qpc, double off_s,
                  double pred_s, double gain, uint16_t space_epoch, int64_t now_qpc, int64_t qpf) {
      (void) now_qpc;
      out_valid_ = false;
      const double qf = qpf > 0 ? (double) qpf : 1.0;
      if (!finite3(pos) || !finite3(lin_vel) || !finite3(ang_vel) || !std::isfinite(rot[0]) || !std::isfinite(rot[1]) ||
          !std::isfinite(rot[2]) || !std::isfinite(rot[3]) || !std::isfinite(off_s) || !std::isfinite(pred_s) || !std::isfinite(gain)) {
        reset();
        return false;
      }
      if (!(pred_s > 0.0)) {
        reset();  // 還不知道 SteamVR 的預測時間：完全照舊值，狀態也不跨過未知區段
        return false;
      }

      if (!have_epoch_ || space_epoch != epoch_) {
        const uint16_t keep_epoch = space_epoch;
        reset();
        have_epoch_ = true;
        epoch_ = keep_epoch;
      }

      if (!have_sample_base_) {
        sample_base_qpc_ = sample_qpc;
        have_sample_base_ = true;
      }
      const int64_t sample_ns = (int64_t) std::llround((double) (sample_qpc - sample_base_qpc_) * 1e9 / qf);

      // 先算樣本時刻間隔；倒退或空窗 >250 ms 和 head_smoother 一樣整段重新到位
      bool reset_gap = false;
      double dt_s = 0.0;
      if (prev_sample_valid_) {
        dt_s = (double) (sample_qpc - prev_sample_qpc_) / qf;
        if (!(dt_s > 0.0) || dt_s > viple_xr::kHeadMaxStepGap) {
          reset_gap = true;
        }
      }
      if (reset_gap) {
        // 只清接軌與 E；head_acc_t 自己處理小幅倒退（保留估計）與 >30 ms 空窗（重啟），
        // 不能在這裡把它 reset，否則到達順序偶爾倒過來時加速度每次都被歸零。
        e_valid_ = false;
        e_avg_valid_ = false;
        have_frame_ = false;
        smooth_off_ = math::vec3_t {};
        tau_ = 0.0;
        prev_sample_valid_ = false;
      }

      acc_.on_sample(lin_vel, sample_ns);
      // §VR-HEAD-SMOOTH 第二輪：角加速度用同一個估計器（上限 80 rad/s²），世界座標角速度差分、重置時機同線加速度
      ang_acc_.on_sample(ang_vel, sample_ns);
      math::vec3_t acc_now {acc_.lin[0], acc_.lin[1], acc_.lin[2]};
      math::vec3_t ang_acc_now {ang_acc_.lin[0], ang_acc_.lin[1], ang_acc_.lin[2]};
      if (!finite3v(acc_now) || !finite3v(ang_acc_now)) {
        reset();
        return false;
      }

      const double e_raw = pred_s - off_s;
      if (!std::isfinite(e_raw)) {
        reset();
        return false;
      }
      // E 約 2 秒低通：offset 的抖動不進 v'；第一筆直接採用，批次內照樣本自己的 dt 積分
      if (!e_valid_) {
        e_s_ = e_raw;
        e_valid_ = true;
      } else if (dt_s > 0.0) {
        const double alpha = 1.0 - std::exp(-dt_s / k_e_tau_s);
        e_s_ += (e_raw - e_s_) * alpha;
      }
      if (!std::isfinite(e_s_)) {
        reset();
        return false;
      }

      // 平均外插長度與 τ：和 head_smoother_t 同一條規則（第一筆直接採用，之後只在新樣本更新）
      const double e_c = std::clamp(e_raw, 0.0, (double) viple_xr::kHeadExtrapCap);
      if (!e_avg_valid_ || prev_sample_qpc_ == sample_qpc) {
        e_avg_ = e_c;
        e_avg_valid_ = true;
      } else if (dt_s > 0.0) {
        const double alpha = 1.0 - std::exp(-dt_s / viple_xr::kHeadAvgTau);
        e_avg_ += (e_c - e_avg_) * alpha;
      }
      tau_ = viple_xr::detail::head_tau_for_avg(e_avg_);
      if (!std::isfinite(tau_) || !(tau_ > 0.0)) {
        tau_ = 0.0;
      }

      // 預推：E 接近 SteamVR 的 100 ms 封頂就先把姿態時刻往前推 s，剩餘外插固定 ≤60 ms
      double s = 0.0;
      if (e_raw > k_preshift_on_s) {
        s = e_raw - k_preshift_rem_s;
      }
      if (!(s > 0.0) || !std::isfinite(s)) {
        s = 0.0;
      }

      const double g = std::clamp(gain, 0.0, 1.0);
      const math::vec3_t acc_use = clamp_len(acc_now, vr::runtime_lead::head_acc_t::k_acc_max);
      if (!finite3v(acc_use)) {
        reset();
        return false;
      }
      const math::vec3_t ang_acc_use = clamp_len(ang_acc_now, ang_acc_.max_len());
      if (!finite3v(ang_acc_use)) {
        reset();
        return false;
      }

      // P(E) 與斜率：用共用 head_extrap 的 120 ms 收斂／150 ms 上限規則
      const double e_arg = e_s_;
      const double e_eff = std::max(e_arg, viple_xr::kHeadExtrapMin);
      double q_lim = 0.0;
      const double ec = viple_xr::detail::head_extrap_len(e_eff, q_lim);
      const double extra = viple_xr::detail::head_quad_extra(ec, q_lim);
      const math::vec3_t x {pos[0], pos[1], pos[2]};
      const math::vec3_t v {lin_vel[0], lin_vel[1], lin_vel[2]};
      math::vec3_t p;
      math::vec3_t vp;
      math::vec3_t xbase;
      const double sub_s = e_arg - s;
      p.x = x.x + v.x * ec + g * acc_use.x * extra;
      p.y = x.y + v.y * ec + g * acc_use.y * extra;
      p.z = x.z + v.z * ec + g * acc_use.z * extra;
      vp.x = v.x + g * acc_use.x * q_lim;
      vp.y = v.y + g * acc_use.y * q_lim;
      vp.z = v.z + g * acc_use.z * q_lim;
      xbase.x = p.x - vp.x * sub_s;
      xbase.y = p.y - vp.y * sub_s;
      xbase.z = p.z - vp.z * sub_s;
      if (!finite3v(xbase) || !finite3v(vp)) {
        reset();
        return false;
      }

      // 旋轉（§VR-HEAD-SMOOTH 第二輪）：世界座標角速度的慣例 q(t)＝exp(ω·t)·q（同 pose_history 與 stale_blender）。
      // Q(E)＝exp(ω·ec＋g·α·二次項)·q、ω'＝ω＋g·α·q_lim（E 處的斜率）；回報 q'＝exp(−ω'·(E_s−s))·Q(E_s)，
      // SteamVR 用它剩下的外插 exp(ω'·R) 算完就回到 Q(E_s)。s＝0 時同樣成立。
      float alpha_f[3] {(float) ang_acc_use.x, (float) ang_acc_use.y, (float) ang_acc_use.z};
      const viple_xr::HeadRot rot_f = viple_xr::head_rot_fields(ang_vel, alpha_f, g, e_arg);
      if (!std::isfinite(rot_f.rot.x) || !std::isfinite(rot_f.rot.y) || !std::isfinite(rot_f.rot.z) ||
          !std::isfinite(rot_f.slope.x) || !std::isfinite(rot_f.slope.y) || !std::isfinite(rot_f.slope.z)) {
        reset();
        return false;
      }
      const math::quat_t q_in = math::normalize(math::quat_t {rot[0], rot[1], rot[2], rot[3]});
      const math::vec3_t q_rotvec {rot_f.rot.x, rot_f.rot.y, rot_f.rot.z};
      const math::quat_t q_at_e = math::normalize(math::mul(math::quat_from_angvel(q_rotvec, 1.0), q_in));
      const math::vec3_t w_slope {rot_f.slope.x, rot_f.slope.y, rot_f.slope.z};
      const math::quat_t q_base = math::normalize(math::mul(quat_exp_neg(w_slope, sub_s), q_at_e));

      // 樣本替換的落差（在新樣本的樣本時刻比較，避免 Taylor 截斷誤差累積成穩態偏移）
      math::vec3_t delta {};
      if (!reset_gap && prev_sample_valid_) {
        const double dts = (double) (sample_qpc - prev_sample_qpc_) / qf;
        const double half_dt2 = 0.5 * dts * dts;
        math::vec3_t old_pred {
          prev_raw_pos_.x + prev_raw_vel_.x * dts + prev_raw_acc_.x * half_dt2,
          prev_raw_pos_.y + prev_raw_vel_.y * dts + prev_raw_acc_.y * half_dt2,
          prev_raw_pos_.z + prev_raw_vel_.z * dts + prev_raw_acc_.z * half_dt2,
        };
        delta = math::vec3_t {old_pred.x - x.x, old_pred.y - x.y, old_pred.z - x.z};
      }
      if (!finite3v(delta)) {
        delta = math::vec3_t {};
      }

      if (!have_frame_ || reset_gap || !trajectory_smooth) {
        smooth_off_ = math::vec3_t {};
        have_frame_ = true;
      } else if (tau_ < viple_xr::kHeadMinTau) {
        smooth_off_ = math::vec3_t {};  // 區網（外插短）：不接軌
      } else {
        const math::vec3_t pre {smooth_off_.x + delta.x, smooth_off_.y + delta.y, smooth_off_.z + delta.z};
        const double pre_len = std::sqrt(pre.x * pre.x + pre.y * pre.y + pre.z * pre.z);
        if (!std::isfinite(pre_len) || pre_len > viple_xr::kHeadMaxOff) {
          smooth_off_ = math::vec3_t {};  // 真的大幅移動：直接到位，不留拖尾
        } else if (dt_s > 0.0) {
          const double decay = std::exp(-dt_s / tau_);
          smooth_off_ = math::vec3_t {pre.x * decay, pre.y * decay, pre.z * decay};
        } else {
          smooth_off_ = pre;
        }
      }

      out_pos_ = math::vec3_t {xbase.x + smooth_off_.x, xbase.y + smooth_off_.y, xbase.z + smooth_off_.z};
      out_rot_ = q_base;
      out_lin_vel_ = vp;
      out_ang_vel_ = w_slope;
      out_pre_shift_s_ = s;
      out_extrap_s_ = e_raw;
      out_smooth_len_ = std::sqrt(smooth_off_.x * smooth_off_.x + smooth_off_.y * smooth_off_.y + smooth_off_.z * smooth_off_.z);
      out_acc_len_ = std::sqrt(acc_use.x * acc_use.x + acc_use.y * acc_use.y + acc_use.z * acc_use.z);
      out_ang_acc_len_ = std::sqrt(ang_acc_use.x * ang_acc_use.x + ang_acc_use.y * ang_acc_use.y + ang_acc_use.z * ang_acc_use.z);

      prev_sample_qpc_ = sample_qpc;
      prev_sample_valid_ = true;
      prev_raw_pos_ = x;
      prev_raw_vel_ = v;
      prev_raw_acc_ = acc_use;
      out_valid_ = true;
      return true;
    }

    /// 把最近一筆的結果寫回去（沒有任何輸出就不動，維持舊值）
    void apply(float pos[3], float rot[4], float lin_vel[3], float ang_vel[3]) const {
      if (!out_valid_) {
        return;
      }
      pos[0] = (float) out_pos_.x;
      pos[1] = (float) out_pos_.y;
      pos[2] = (float) out_pos_.z;
      rot[0] = (float) out_rot_.x;
      rot[1] = (float) out_rot_.y;
      rot[2] = (float) out_rot_.z;
      rot[3] = (float) out_rot_.w;
      lin_vel[0] = (float) out_lin_vel_.x;
      lin_vel[1] = (float) out_lin_vel_.y;
      lin_vel[2] = (float) out_lin_vel_.z;
      ang_vel[0] = (float) out_ang_vel_.x;
      ang_vel[1] = (float) out_ang_vel_.y;
      ang_vel[2] = (float) out_ang_vel_.z;
    }

    bool valid() const {
      return out_valid_;
    }
    /// 預推的 s（秒）；tracking 把它加進傳給 stale_blender 的 nominal offset，讓姿態時刻一起往前
    double pre_shift_s() const {
      return out_valid_ ? out_pre_shift_s_ : 0.0;
    }
    /// 這一筆的原始 SteamVR 外插長度 E_raw＝pred_s−offset（還沒夾 100 ms；log 用）
    double extrap_s() const {
      return out_valid_ ? out_extrap_s_ : 0.0;
    }
    /// 接軌平滑位移的長度（公尺；log 的 offMm 用）
    double smooth_offset_m() const {
      return out_valid_ ? out_smooth_len_ : 0.0;
    }
    /// 這一筆採用的加速度長度（m/s²；log 的 accMax 用）
    double acc_len() const {
      return out_valid_ ? out_acc_len_ : 0.0;
    }
    /// 這一筆採用的角加速度長度（rad/s²；log 的 angAccMax 用）
    double ang_acc_len() const {
      return out_valid_ ? out_ang_acc_len_ : 0.0;
    }
    /// 接軌時間常數（秒；測試用）
    double tau_s() const {
      return tau_;
    }
    /// 最近一筆平滑過的 E（秒；測試用）
    double smoothed_extrap_s() const {
      return e_s_;
    }

  private:
    static bool finite3(const float v[3]) {
      return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
    }
    static bool finite3v(const math::vec3_t &v) {
      return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }
    static math::vec3_t clamp_len(const math::vec3_t &v, double max_len) {
      const double n = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
      if (!(n > max_len) || !(n > 0.0)) {
        return v;
      }
      const double sc = max_len / n;
      return math::vec3_t {v.x * sc, v.y * sc, v.z * sc};
    }
    /// quat_from_angvel 對負的 dt 會回單位四元數；這裡把 exp(−w·dt) 的符號分開處理
    static math::quat_t quat_exp_neg(const math::vec3_t &w, double dt) {
      if (dt < 0.0) {
        return math::quat_from_angvel(w, -dt);
      }
      return math::quat_from_angvel(math::vec3_t {-w.x, -w.y, -w.z}, dt);
    }

    vr::runtime_lead::head_acc_t acc_;
    vr::runtime_lead::head_acc_t ang_acc_ {vr::runtime_lead::head_acc_t::k_ang_acc_max};
    bool have_epoch_ = false;
    uint16_t epoch_ = 0;
    bool have_sample_base_ = false;
    int64_t sample_base_qpc_ = 0;
    bool prev_sample_valid_ = false;
    int64_t prev_sample_qpc_ = 0;
    math::vec3_t prev_raw_pos_ {};
    math::vec3_t prev_raw_vel_ {};
    math::vec3_t prev_raw_acc_ {};
    bool e_valid_ = false;
    double e_s_ = 0.0;
    bool e_avg_valid_ = false;
    double e_avg_ = 0.0;
    double tau_ = 0.0;
    bool have_frame_ = false;
    math::vec3_t smooth_off_ {};
    bool out_valid_ = false;
    math::vec3_t out_pos_ {};
    math::quat_t out_rot_ {};
    math::vec3_t out_lin_vel_ {};
    math::vec3_t out_ang_vel_ {};
    double out_pre_shift_s_ = 0.0;
    double out_extrap_s_ = 0.0;
    double out_smooth_len_ = 0.0;
    double out_acc_len_ = 0.0;
    double out_ang_acc_len_ = 0.0;
  };

  /// 輸出 log 的頻率限制器（以 QPC 計時，每秒最多 allow 次）
  struct rate_limiter_t {
    int64_t window_start_qpc = 0;
    uint32_t count = 0;

    bool allow(int64_t now_qpc, int64_t qpf, uint32_t max_per_sec = 5) {
      if (window_start_qpc == 0 || (now_qpc - window_start_qpc) >= qpf) {
        window_start_qpc = now_qpc;
        count = 1;
        return true;
      }
      if (count < max_per_sec) {
        ++count;
        return true;
      }
      return false;
    }
  };

  struct stale_blend_result_t {
    math::vec3_t pos {};
    math::quat_t rot {};
    math::vec3_t lin_vel {};
    math::vec3_t ang_vel {};
    double off_s = 0.0;
    double back_s = 0.0;  ///< §VR-CTRL-EXTRAP：這一筆被往回推了多久（0＝沒有）

    // log 事件
    bool log_enter = false;
    double enter_age_ms = 0.0;
    double enter_off0_ms = 0.0;
    double enter_speed_mps = 0.0;

    bool log_recover = false;
    double recover_gap_ms = 0.0;
    double recover_jump_mm = 0.0;
    bool recover_blended = false;
    double recover_ms = 0.0;  ///< §VR-RECOVER-SMOOTH：coast 恢復的落差要用多久消掉（basic 政策恆為 0）
    bool recover_reanchor = false;  ///< §VR-RECOVER-SMOOTH：恢復期間晚到的樣本重新接軌（不算一次新的恢復）
  };

  /// 單一追蹤裝置（HMD 或手把）的姿態外插衰減與恢復混合器
  class stale_blender_t {
  public:
    /// §VR-RECOVER-SMOOTH：coast 恢復時追回落差的速度上限（m/s）；0＝固定 40 ms，也不重新接軌（這項修正之前；單元測試對照用）
    double coast_recover_vmax = k_coast_recover_vmax;

    void reset() {
      coast_recover_s_ = k_coast_recover_s;
      ontime_valid_ = false;
      ontime_off_s_ = 0.0;
      back_valid_ = false;
      back_smooth_s_ = 0.0;
      back_warm_ = 0;
      has_last_output_ = false;
      in_stale_ = false;
      was_stale_ = false;
      recovering_ = false;
      recover_start_qpc_ = 0;
      last_new_qpc_ = 0;
      coast_decaying_ = false;
      coast_decay_start_s_ = 0.0;
      coast_dpos_ = {};
      coast_drot_ = {};
    }

    /**
     * @param pred_s SteamVR 目前替 app 預測姿態的時間（從「現在」起算，秒；0＝不知道）。§VR-STALE-COAST 與 §VR-CTRL-EXTRAP 用
     * @param keep_s §VR-CTRL-EXTRAP：SteamVR 對這個裝置最多外插多久（秒；< 0＝不限制）。只有控制器傳值
     * @param raw_off_s 這一筆樣本沒夾過的「目標時間 − 現在」（NaN＝不知道）。§VR-STALE-COAST 用它認出過期的樣本
     * @param expired_max_s 過期的樣本最多連續略過多久（之後照舊接受，免得整條路徑變慢時追蹤一直停著）
     */
    stale_blend_result_t process(bool fresh, const float in_pos[3], const float in_rot[4], const float in_lin_vel[3],
                                 const float in_ang_vel[3], const pose_policy_t &pol, double nominal_off_s,
                                 int64_t now_qpc, int64_t qpf, double pred_s = 0.0, double keep_s = -1.0,
                                 double raw_off_s = std::numeric_limits<double>::quiet_NaN(), double expired_max_s = 0.3) {
      // §VR-CTRL-EXTRAP-SMOOTH：先決定這一筆要往回推多少（平滑值，說明見下面套用的地方）。coast 要知道這個量——它算
      // 「SteamVR 實際會把這一筆外插多久」時用的是 pred_s − offset − 這個量
      double back = 0.0;
      if (keep_s >= 0.0 && pred_s > 0.0) {
        if (!back_valid_ || fresh) {
          // 只照新樣本更新：過期重送沿用上一筆的 offset
          const double back_now = ctrl_backdate_s(pred_s, nominal_off_s, keep_s);
          if (!back_valid_) {
            back_smooth_s_ = back_now;
            back_valid_ = true;
            back_warm_ = 1;
          } else {
            const double alpha = back_warm_ < k_back_warm_n ? k_back_alpha_warm : k_back_alpha;
            back_smooth_s_ += (back_now - back_smooth_s_) * alpha;
            if (back_warm_ < k_back_warm_n) {
              ++back_warm_;
            }
          }
        }
        back = back_smooth_s_;
      } else {
        back_valid_ = false;  // 不限制、或還不知道 SteamVR 的預測時間：下一次知道的時候重新起算
      }
      stale_blend_result_t res = pol.coast ?
                                   process_coast(fresh, in_pos, in_rot, in_lin_vel, in_ang_vel, nominal_off_s, now_qpc, qpf, pred_s, keep_s, raw_off_s, expired_max_s, back) :
                                   process_basic(fresh, in_pos, in_rot, in_lin_vel, in_ang_vel, pol, nominal_off_s, now_qpc, qpf);
      // §VR-CTRL-EXTRAP：最後一步，所有政策共用——把姿態沿著「這一筆回報的速度」往回推超過上限的那一段。
      // 內部狀態（軌跡、上一筆輸出）都留在沒推過的座標，推的只有交出去的這一份
      //
      // §VR-CTRL-EXTRAP-SMOOTH（2026-11-14）：往回推的量要用「平滑過的」，不可以每一筆照自己的 offset 算。
      // 每一筆照自己的 offset 算時，SteamVR 交給遊戲的位置＝樣本位置＋速度×（回報至今的時間＋上限）——樣本自己的時刻被
      // 消掉了，換成它「到達」的時刻。上行每一筆的到達時間都在抖（Wi-Fi、VPN：幾毫秒），這個抖動就一比一變成位置的抖動
      // （速度×到達抖動）。11-14 無人量測（真頭盔經 VPN、合成揮手 2～5 m/s，vr_probe --mode swing）：遊戲相鄰兩格看到的
      // 拍子速度平均差 0.95 m/s、5% 的格差 4.7 m/s 以上、4.4% 的格瞬間衝出去——桌球的力道與方向因此亂跳。
      // 用同一個量去推每一筆時，位置＝樣本位置＋速度×（查詢時刻＋預測時間−樣本時刻−這個量）：樣本的時刻留著，晚到的樣本
      // 自然被多外插一點，等速時軌跡是連續的。這個量跟著（預測時間−offset−上限）的慢變化走：時間常數約 2 秒。
      if (back > 0.0) {
        res.pos = math::vec3_t {res.pos.x - res.lin_vel.x * back, res.pos.y - res.lin_vel.y * back, res.pos.z - res.lin_vel.z * back};
        // quat_from_angvel 不吃負的時間：把角速度反過來轉 back 秒（世界座標的角速度，和 SteamVR 的 q·exp(ω_local·t) 同軸）
        const math::vec3_t neg_w {-res.ang_vel.x, -res.ang_vel.y, -res.ang_vel.z};
        res.rot = math::normalize(math::mul(math::quat_from_angvel(neg_w, back), res.rot));
        res.back_s = back;
      }
      return res;
    }

  private:
    stale_blend_result_t process_basic(bool fresh, const float in_pos[3], const float in_rot[4], const float in_lin_vel[3],
                                       const float in_ang_vel[3], const pose_policy_t &pol, double nominal_off_s,
                                       int64_t now_qpc, int64_t qpf) {
      stale_blend_result_t res;

      if (fresh) {
        const math::vec3_t new_pos {in_pos[0], in_pos[1], in_pos[2]};
        const math::quat_t new_rot = math::normalize(math::quat_t {in_rot[0], in_rot[1], in_rot[2], in_rot[3]});
        const math::vec3_t new_lin_vel {in_lin_vel[0], in_lin_vel[1], in_lin_vel[2]};
        const math::vec3_t new_ang_vel {in_ang_vel[0], in_ang_vel[1], in_ang_vel[2]};

        if (was_stale_ && has_last_output_) {
          // 只有先前進入過 stale（空窗 >= 2T）才在恢復時混合；空窗 < 2T 不混合
          const double dx = new_pos.x - last_output_pos_.x;
          const double dy = new_pos.y - last_output_pos_.y;
          const double dz = new_pos.z - last_output_pos_.z;
          const double jump_mm = std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0;
          const double gap_ms = last_new_qpc_ != 0 ? (double) (now_qpc - last_new_qpc_) * 1000.0 / (double) qpf : 0.0;

          res.log_recover = true;
          res.recover_gap_ms = gap_ms;
          res.recover_jump_mm = jump_mm;

          if (pol.blend_enabled) {  // §REVIEW-1103：原本看 pol.blend，在新樣本那一刻必為 false
            recovering_ = true;
            recover_start_qpc_ = now_qpc;
            blend_from_pos_ = last_output_pos_;
            blend_from_rot_ = last_output_rot_;
            res.recover_blended = true;
          } else {
            recovering_ = false;
            res.recover_blended = false;
          }
        }

        in_stale_ = false;
        was_stale_ = false;

        base_pos_ = new_pos;
        base_rot_ = new_rot;
        base_lin_vel_ = new_lin_vel;
        base_ang_vel_ = new_ang_vel;
        last_valid_off_ = nominal_off_s;
        last_new_qpc_ = now_qpc;

        if (recovering_) {
          const int64_t dt_us = qpf > 0 ? (now_qpc - recover_start_qpc_) * 1000000 / qpf : (int64_t) k_blend_recover_us;
          if (dt_us < (int64_t) k_blend_recover_us) {
            const double alpha = std::clamp((double) dt_us / (double) k_blend_recover_us, 0.0, 1.0);
            res.pos = math::lerp(blend_from_pos_, base_pos_, alpha);
            res.rot = math::slerp(blend_from_rot_, base_rot_, alpha);
            // 速度直接用新樣本的值
            res.lin_vel = base_lin_vel_;
            res.ang_vel = base_ang_vel_;
            res.off_s = nominal_off_s;
          } else {
            recovering_ = false;
            res.pos = base_pos_;
            res.rot = base_rot_;
            res.lin_vel = base_lin_vel_;
            res.ang_vel = base_ang_vel_;
            res.off_s = nominal_off_s;
          }
        } else {
          res.pos = base_pos_;
          res.rot = base_rot_;
          res.lin_vel = base_lin_vel_;
          res.ang_vel = base_ang_vel_;
          res.off_s = nominal_off_s;
        }

        last_output_pos_ = res.pos;
        last_output_rot_ = res.rot;
        has_last_output_ = true;
      } else {
        // stale 期間重送
        if (!in_stale_) {
          in_stale_ = true;
          was_stale_ = true;
          recovering_ = false;

          res.log_enter = true;
          res.enter_age_ms = (last_new_qpc_ != 0 && qpf > 0) ? (double) (now_qpc - last_new_qpc_) * 1000.0 / (double) qpf : 0.0;
          res.enter_off0_ms = last_valid_off_ * 1000.0;
          res.enter_speed_mps = std::sqrt(base_lin_vel_.x * base_lin_vel_.x + base_lin_vel_.y * base_lin_vel_.y + base_lin_vel_.z * base_lin_vel_.z);
        }

        if (pol.blend) {
          // 線速度與角速度在 40 ms 內線性衰減到 0，姿態外插並停在終點不再前進；保持最後一筆 offset
          res.pos = math::vec3_t {
            base_pos_.x + base_lin_vel_.x * pol.extrap_dt_s,
            base_pos_.y + base_lin_vel_.y * pol.extrap_dt_s,
            base_pos_.z + base_lin_vel_.z * pol.extrap_dt_s,
          };
          const math::quat_t rot_delta = math::quat_from_angvel(base_ang_vel_, pol.extrap_dt_s);
          res.rot = math::normalize(math::mul(rot_delta, base_rot_));
          res.lin_vel = math::vec3_t {
            base_lin_vel_.x * pol.lin_scale,
            base_lin_vel_.y * pol.lin_scale,
            base_lin_vel_.z * pol.lin_scale,
          };
          res.ang_vel = math::vec3_t {
            base_ang_vel_.x * pol.ang_scale,
            base_ang_vel_.y * pol.ang_scale,
            base_ang_vel_.z * pol.ang_scale,
          };
          res.off_s = last_valid_off_;
        } else if (pol.hold) {
          res.pos = base_pos_;
          res.rot = base_rot_;
          res.lin_vel = base_lin_vel_;
          res.ang_vel = math::vec3_t {
            base_ang_vel_.x * pol.ang_scale,
            base_ang_vel_.y * pol.ang_scale,
            base_ang_vel_.z * pol.ang_scale,
          };
          res.off_s = nominal_off_s;
        } else {
          // legacy：速度歸零，offset 歸零，姿態停留在原始樣本位置
          res.pos = base_pos_;
          res.rot = base_rot_;
          res.lin_vel = math::vec3_t {0.0, 0.0, 0.0};
          res.ang_vel = math::vec3_t {0.0, 0.0, 0.0};
          res.off_s = 0.0;
        }

        last_output_pos_ = res.pos;
        last_output_rot_ = res.rot;
        has_last_output_ = true;
      }

      return res;
    }

    /**
     * §VR-STALE-COAST（見檔頭）。新樣本與 stale 重送都從同一條軌跡取值：
     *   上一筆新樣本的姿態時刻之後 x 秒，位置＝base＋速度×g(x)、旋轉＝exp(角速度×g(x))·base、速度倍率＝g'(x)；
     *   還沒開始衰減時 g(x)＝x；衰減從 coast_decay_start_s_ 起 k_coast_decay_s 內線性降到 0。
     * 重送時 offset 用最後一筆有效值，姿態時刻＝現在＋offset，所以 x＝距上一筆新樣本的時間（age）。
     * 恢復的落差（coast_dpos_／coast_drot_）依時間線性消掉；消到一半又進 stale 或又恢復一次，都接著目前的值算，不會跳。
     *
     * 顯示出來的位置還要再加一段：SteamVR 會把回報的姿態照回報的速度外插到 app 要的時刻，那一段的長度是
     * hl＝pred_s − offset（pred_s＝SteamVR 的預測時間，driver 從 SubmitLayer 得知）。只看回報的姿態連不連續還不夠——
     * 降速時「速度×hl」那一段會跟著縮回去（外出 hl 約 50 ms，3 m/s 時回縮 15 cm），恢復時新速度又讓它一次前跳。
     * 所以降速時把回報的位置往前補「速度×hl×(1 − 倍率)」，恢復的落差也在「外插之後」的位置上算：顯示位置平順地減速到停、
     * 恢復時不跳。pred_s 不知道（0）時 hl 當 0，退回只保證回報的姿態連續。
     * §VR-CTRL-EXTRAP 開著（keep_s ≥ 0）時 hl 是「實際會被外插的長度」＝pred_s − offset − back_s：process() 最後會把每一筆
     * 往回推 back_s（各筆共用的平滑值，穩定時＝pred_s − offset − keep_s），降速的補償與恢復的落差都要在這個長度上算。
     *
     * 過期的樣本（2026-11-13 設計評審 C1-a）：外出的空窗多半不是掉包而是延遲，結束時積在路上的樣本成批到達，先讀到的
     * 可能是目標時間已經過去 50 ms 以上的舊樣本——它的 offset 被夾在 −50 ms（k_offset_floor_s），拿夾過的值算落差會多出
     * 「速度×被夾掉的量」，還要 40 ms 才消掉。stale 之後遇到這種樣本就不當新樣本，繼續走軌跡，等同一批裡後面比較新的；
     * 連續 expired_max_s 都只有過期的（整條路徑變慢）才照舊接受。
     */
    stale_blend_result_t process_coast(bool fresh, const float in_pos[3], const float in_rot[4], const float in_lin_vel[3],
                                       const float in_ang_vel[3], double nominal_off_s, int64_t now_qpc, int64_t qpf, double pred_s,
                                       double keep_s, double raw_off_s, double expired_max_s, double back_s) {
      stale_blend_result_t res;
      const double qf = qpf > 0 ? (double) qpf : 1.0;
      // SteamVR 把「offset 是 off 的回報」實際再外插多久（估計值）。§VR-CTRL-EXTRAP 開著時＝整段減掉 process() 會往回推的
      // 那個量（back_s，各筆共用的平滑值）。2026-11-14 之前這裡寫的是 min(整段, keep_s)——晚到的樣本 offset 比較小，
      // 實際會被多外插「晚到的那段時間」，夾在 keep_s 就把它少算了：恢復時的落差多出「速度×空窗」，補上去之後拍子往前
      // 衝 5～11 公分再來回幾格（11-14 無人量測：外地每秒 2～5 次 27～44 ms 的上行空窗，每次都這樣）
      auto lookahead = [&](double off) {
        const double full = steamvr_extrap_s(pred_s, off);
        return keep_s < 0.0 ? full : full - back_s;
      };
      if (fresh && was_stale_ && last_new_qpc_ != 0 && std::isfinite(raw_off_s) && raw_off_s < k_offset_floor_s &&
          (double) (now_qpc - last_new_qpc_) / qf < expired_max_s) {
        fresh = false;  // 過期的樣本：不接受，繼續走軌跡
      }

      // 還沒消完的恢復落差的權重（1→0）
      double w = 0.0;
      if (recovering_) {
        const double dt = (double) (now_qpc - recover_start_qpc_) / qf;
        if (dt < 0.0 || dt >= coast_recover_s_) {
          recovering_ = false;
        } else {
          w = 1.0 - dt / coast_recover_s_;
        }
      }
      auto add_offset = [&](math::vec3_t &pos, math::quat_t &rot, double weight) {
        if (weight <= 0.0) {
          return;
        }
        pos.x += coast_dpos_.x * weight;
        pos.y += coast_dpos_.y * weight;
        pos.z += coast_dpos_.z * weight;
        rot = math::normalize(math::mul(math::slerp(math::quat_t {}, coast_drot_, weight), rot));
      };
      // 舊軌跡在「上一筆新樣本的姿態時刻之後 x 秒」要回報的姿態（hl＝那一筆回報會被 SteamVR 再外插多久）；回傳那一刻的速度倍率
      auto traj = [&](double x, double hl, math::vec3_t &pos, math::quat_t &rot) {
        double g = x > 0.0 ? x : 0.0;
        double scale = 1.0;
        if (coast_decaying_ && g > coast_decay_start_s_) {
          const double y = g - coast_decay_start_s_;
          if (y < k_coast_decay_s) {
            g = coast_decay_start_s_ + y - y * y / (2.0 * k_coast_decay_s);  // ∫₀ʸ (1 − τ/T) dτ
            scale = 1.0 - y / k_coast_decay_s;
          } else {
            g = coast_decay_start_s_ + k_coast_decay_s * 0.5;
            scale = 0.0;
          }
        }
        // 降速時 SteamVR 少外插的那一段（速度×hl×(1 − 倍率)）補在回報的位置上，顯示位置才不會回縮
        const double adv = g + hl * (1.0 - scale);
        pos = math::vec3_t {base_pos_.x + base_lin_vel_.x * adv, base_pos_.y + base_lin_vel_.y * adv, base_pos_.z + base_lin_vel_.z * adv};
        rot = math::normalize(math::mul(math::quat_from_angvel(base_ang_vel_, adv), base_rot_));
        return scale;
      };

      if (fresh) {
        const math::vec3_t new_pos {in_pos[0], in_pos[1], in_pos[2]};
        const math::quat_t new_rot = math::normalize(math::quat_t {in_rot[0], in_rot[1], in_rot[2], in_rot[3]});
        const math::vec3_t new_lin_vel {in_lin_vel[0], in_lin_vel[1], in_lin_vel[2]};
        const math::vec3_t new_ang_vel {in_ang_vel[0], in_ang_vel[1], in_ang_vel[2]};

        // §VR-RECOVER-SMOOTH（2026-12-07）：晚到的樣本重新接軌。上行停頓多半是延遲不是掉包，結束時積在路上的樣本在幾毫秒內
        // 由舊到新湧進來。原本只在第一筆（剛結束 stale）算落差，之後每一筆更新的樣本都讓顯示位置往前跳一段（加速中的揮拍，
        // 第一筆晚到的樣本照它自己的速度外插得不夠遠），幾毫秒內補完整段延遲＝拍子瞬間衝出去（單元測試的揮拍模擬：顯示位置
        // 的差分 16～19 m/s，沒有停頓時 5～6 m/s；配戴最快的四顆球都在恢復後 4～5 ms）。恢復期間每一筆仍然晚到（offset 比準時的
        // 樣本小 k_coast_late_s 以上）的樣本都重新算一次落差，從它起算消掉；準時的樣本不重算（正常追蹤不受影響）
        const bool late = coast_recover_vmax > 0.0 && ontime_valid_ && std::isfinite(raw_off_s) && raw_off_s < ontime_off_s_ - k_coast_late_s;
        const bool reanchor = !was_stale_ && recovering_ && late;
        if (!was_stale_ && !recovering_ && std::isfinite(raw_off_s)) {
          // 準時樣本的 offset（低通；停頓與恢復期間不更新）
          ontime_off_s_ = ontime_valid_ ? ontime_off_s_ + (raw_off_s - ontime_off_s_) * k_ontime_alpha : raw_off_s;
          ontime_valid_ = true;
        }

        if ((was_stale_ || reanchor) && has_last_output_ && last_new_qpc_ != 0) {
          // 只有進過 stale 才處理（空窗 < 門檻時 SteamVR 一直照上一筆樣本外插，直接換成新樣本，和原本相同）。
          // 落差＝「這一刻 SteamVR 顯示出來的位置」在換樣本前後的差：舊的＝現在這一刻重送會回報的姿態（軌跡在 x＝gap 的值）
          // 再照舊速度（已乘倍率）走 hl_old；新的＝新樣本照新速度走 hl。兩個 hl 各用各的 offset 算——晚到的樣本 offset 比較小
          // （甚至是負的），SteamVR 會把它多外插一段，兩者的姿態時刻不同，不可以直接拿回報的姿態相減
          const double gap_s = (double) (now_qpc - last_new_qpc_) / qf;
          const double hl = lookahead(nominal_off_s);
          const double hl_old = lookahead(last_valid_off_);
          math::vec3_t old_pos;
          math::quat_t old_rot;
          const double old_scale = traj(gap_s, hl_old, old_pos, old_rot);
          add_offset(old_pos, old_rot, w);  // 上一次的落差還沒消完：舊軌跡含它
          const double oh = old_scale * hl_old;
          old_pos = math::vec3_t {old_pos.x + base_lin_vel_.x * oh, old_pos.y + base_lin_vel_.y * oh, old_pos.z + base_lin_vel_.z * oh};
          old_rot = math::normalize(math::mul(math::quat_from_angvel(base_ang_vel_, oh), old_rot));
          const math::vec3_t new_disp {new_pos.x + new_lin_vel.x * hl, new_pos.y + new_lin_vel.y * hl, new_pos.z + new_lin_vel.z * hl};
          const math::quat_t new_rot_disp = math::normalize(math::mul(math::quat_from_angvel(new_ang_vel, hl), new_rot));
          coast_dpos_ = math::vec3_t {old_pos.x - new_disp.x, old_pos.y - new_disp.y, old_pos.z - new_disp.z};
          coast_drot_ = math::normalize(math::mul(old_rot, math::conj(new_rot_disp)));
          recovering_ = true;
          recover_start_qpc_ = now_qpc;
          w = 1.0;
          const double jump_m = std::sqrt(coast_dpos_.x * coast_dpos_.x + coast_dpos_.y * coast_dpos_.y + coast_dpos_.z * coast_dpos_.z);
          // §VR-RECOVER-SMOOTH：落差大就消慢一點（追回的速度 ≤ coast_recover_vmax，最長 k_coast_recover_max_s）
          coast_recover_s_ = coast_recover_s(jump_m, coast_recover_vmax);
          if (reanchor) {
            res.recover_reanchor = true;  // 同一次恢復裡的後續接軌：不另外記一次恢復
          } else {
            res.log_recover = true;
            res.recover_gap_ms = gap_s * 1000.0;
            res.recover_jump_mm = jump_m * 1000.0;
            res.recover_blended = true;
            res.recover_ms = coast_recover_s_ * 1000.0;
          }
        }

        in_stale_ = false;
        was_stale_ = false;
        coast_decaying_ = false;
        base_pos_ = new_pos;
        base_rot_ = new_rot;
        base_lin_vel_ = new_lin_vel;
        base_ang_vel_ = new_ang_vel;
        last_valid_off_ = nominal_off_s;
        last_new_qpc_ = now_qpc;

        res.pos = base_pos_;
        res.rot = base_rot_;
        add_offset(res.pos, res.rot, w);
        res.lin_vel = base_lin_vel_;
        res.ang_vel = base_ang_vel_;
        res.off_s = nominal_off_s;
      } else if (last_new_qpc_ == 0) {
        // 還沒有任何樣本（這個裝置一直不在）：沒有軌跡可取，呼叫端也不會把它當成有效姿態
        res.off_s = 0.0;
        return res;
      } else {
        const double age_s = (double) (now_qpc - last_new_qpc_) / qf;
        if (!in_stale_) {
          in_stale_ = true;
          was_stale_ = true;
          res.log_enter = true;
          res.enter_age_ms = age_s * 1000.0;
          res.enter_off0_ms = last_valid_off_ * 1000.0;
          res.enter_speed_mps = std::sqrt(base_lin_vel_.x * base_lin_vel_.x + base_lin_vel_.y * base_lin_vel_.y + base_lin_vel_.z * base_lin_vel_.z);
        }
        const double hl = lookahead(last_valid_off_);
        // 開始降速的時刻：顯示出來的總外插（SteamVR 的 hl＋空窗）到約 80 ms 時開始、120 ms 停，和 SteamVR 自己約 100 ms 封頂
        // 相當；hl 很長時（外出約 50 ms）不早於門檻 25 ms，hl 短或不知道時最晚 60 ms
        const double start_s = std::clamp(k_coast_total_s - hl, k_coast_start_min_s, k_coast_start_s);
        if (!coast_decaying_ && age_s >= start_s) {
          // 衰減從「第一次在這之後重送」的這一刻起算：在這之前 SteamVR 一直照原速外插，從這裡接下去才連續
          coast_decaying_ = true;
          coast_decay_start_s_ = age_s;
        }
        const double scale = traj(age_s, hl, res.pos, res.rot);
        add_offset(res.pos, res.rot, w);
        res.lin_vel = math::vec3_t {base_lin_vel_.x * scale, base_lin_vel_.y * scale, base_lin_vel_.z * scale};
        res.ang_vel = math::vec3_t {base_ang_vel_.x * scale, base_ang_vel_.y * scale, base_ang_vel_.z * scale};
        res.off_s = last_valid_off_;
      }

      last_output_pos_ = res.pos;
      last_output_rot_ = res.rot;
      has_last_output_ = true;
      return res;
    }

    math::vec3_t last_output_pos_ {};
    math::quat_t last_output_rot_ {};
    // §VR-CTRL-EXTRAP-SMOOTH：往回推的量（秒）的低通值。576 Hz 的樣本：前 k_back_warm_n 筆用 1/16 很快收斂，之後 1/1024（約 2 秒）
    static constexpr uint32_t k_back_warm_n = 64;
    static constexpr double k_back_alpha_warm = 1.0 / 16.0;
    static constexpr double k_back_alpha = 1.0 / 1024.0;
    bool back_valid_ = false;
    double back_smooth_s_ = 0.0;
    uint32_t back_warm_ = 0;
    bool has_last_output_ = false;

    math::vec3_t base_pos_ {};
    math::quat_t base_rot_ {};
    math::vec3_t base_lin_vel_ {};
    math::vec3_t base_ang_vel_ {};
    double last_valid_off_ = 0.0;
    int64_t last_new_qpc_ = 0;

    bool in_stale_ = false;
    bool was_stale_ = false;

    bool recovering_ = false;
    int64_t recover_start_qpc_ = 0;
    math::vec3_t blend_from_pos_ {};
    math::quat_t blend_from_rot_ {};

    // §VR-STALE-COAST
    bool coast_decaying_ = false;  ///< 這一次空窗已經開始衰減
    double coast_decay_start_s_ = 0.0;  ///< 開始衰減時距上一筆新樣本多久
    math::vec3_t coast_dpos_ {};  ///< 恢復時的落差（舊軌跡 − 新樣本），依時間消掉
    math::quat_t coast_drot_ {};
    double coast_recover_s_ = k_coast_recover_s;  ///< §VR-RECOVER-SMOOTH：這一次的落差用多久消掉
    static constexpr double k_coast_late_s = 0.003;  ///< offset 比準時的樣本小這麼多＝晚到
    static constexpr double k_ontime_alpha = 1.0 / 32.0;
    bool ontime_valid_ = false;
    double ontime_off_s_ = 0.0;  ///< 準時樣本的「目標時間 − 現在」（低通）
  };

}  // namespace vrdrv
