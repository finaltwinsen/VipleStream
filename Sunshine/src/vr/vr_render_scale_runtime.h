/**
 * @file src/vr/vr_render_scale_runtime.h
 * @brief §VR-RSCALE-RT（2026-12-20）：算圖比例接到「我們自己的 OpenXR runtime」的場次（Linux 全部、Windows 的 runtime 路徑；
 *        單顯卡與一卡一眼都是）要用的純邏輯。
 *
 * 只用標準函式庫與同目錄的純標頭，不印 log、不讀時鐘，單元測試 tests/unit/test_vr_render_scale_runtime.cpp。
 *
 * 1. 這一場的基準與算圖尺寸（base_pct／eye_size）。遊戲只在開 session 時問一次建議尺寸，所以比例在協商時就定下來，
 *    中途量到撐不住只記住，下一場生效。
 * 2. 記憶的鍵（memory_key）。同一款遊戲走 SteamVR、runtime 單顯卡、一卡一眼的負載差很多，三種各記各的；
 *    SteamVR 沿用原本的鍵，舊的記憶檔照讀。runtime 的兩種再依目標幀率分開（§VR-RSCALE-TIGHT，2026-12-21）：
 *    全速 144 Hz 量到顯示卡吃緊降到 90% 之後，同一款遊戲的半速場次（72 Hz，週期兩倍寬、顯示卡只用三成）也被帶成 90%；
 *    反過來半速升上去的比例拿到全速會馬上吃緊。舊的（沒有幀率的）鍵不再讀，各自從基準重新量。
 * 3. 取樣（sampler_t）：擷取端每收到一張（一對）影像餵一次，換成控制器看得懂的「幾張、晚了幾格」。
 *
 * 取樣的兩個重點：
 *  - runtime 的 xrWaitFrame 在遊戲落後時從「現在」重新起算，不對齊格點：遊戲只有 85% 速度時每張間隔是 1.18 個週期，四捨五入永遠
 *    是 1 格、看不出落後。所以累計小數缺額，滿一格才算一次「晚到」。
 *  - 影像編號（tick）跳號＝那幾張遊戲有交、但沒有送到：擷取的三個 slot 都還沒空出來，或兩眼沒配成對。原因可能是顯示卡
 *    畫不完，也可能是編碼端來不及收。只有同時看到較慢那張顯示卡積了 1.5 個週期以上的工作，才算到算圖頭上。
 * 兩張顯示卡以較慢的那張為準：等待時間由呼叫端取兩眼較大的（vr_runtime_health.h 的 worst_eye）。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstdint>
#include <string>

// local includes
#include "vr_fovea_profile.h"
#include "vr_render_scale_auto.h"

namespace vr::rscale {

  /// 這一場的影像是誰交出來的
  enum class path_e : uint8_t {
    steamvr = 0,  ///< Windows 的 SteamVR driver
    runtime_one_gpu,  ///< 我們的 runtime，一張顯示卡畫兩眼
    runtime_two_gpus,  ///< 我們的 runtime，一卡一眼
  };

  inline const char *path_name(path_e p) {
    switch (p) {
      case path_e::runtime_one_gpu:
        return "runtime-one-gpu";
      case path_e::runtime_two_gpus:
        return "runtime-two-gpus";
      default:
        return "steamvr";
    }
  }

  /// `vr_render_scale.json` 的鍵。SteamVR 用原本的鍵；app 是空的時候原樣回空（呼叫端當成沒有記憶）
  inline std::string memory_key(const std::string &app_key, path_e p, int target_hz) {
    if (app_key.empty() || p == path_e::steamvr) {
      return app_key;
    }
    std::string key = app_key + (p == path_e::runtime_two_gpus ? "@two-gpus" : "@one-gpu");
    if (target_hz > 0) {
      key += "@" + std::to_string(target_hz) + "hz";
    }
    return key;
  }

  /// 比例夾在 50–250，再套每眼算圖寬度的上限（vr_render_target_max，不低於串流尺寸）
  inline int clamp_pct(int eye_w, int pct, int render_target_max) {
    pct = std::clamp(pct, k_min_pct, k_max_pct);
    if (eye_w > 0) {
      const int cap = std::max(render_target_max, eye_w);
      if (eye_w * pct / 100 > cap) {
        pct = std::max(k_min_pct, cap * 100 / eye_w);
      }
    }
    return pct;
  }

  /// §VR-DUAL-TILES-RSCALE：一卡一眼、90 Hz 以下時，分塊要有原生清晰的注視點可裁，算圖基準至少拉到這麼大
  inline constexpr int k_tiles_floor_pct = 150;
  inline constexpr int k_tiles_floor_max_hz = 90;

  /// 設定值要不要拉到分塊的下限。設定低於 100 是使用者明確要省顯示卡，不拉
  inline bool tiles_floor_wanted(path_e p, int hz, int configured_pct) {
    return p == path_e::runtime_two_gpus && hz > 0 && hz <= k_tiles_floor_max_hz && configured_pct >= 100 && configured_pct < k_tiles_floor_pct;
  }

  /**
   * @brief 這一場的基準（自動調整的上限，也是固定比例時用的值）。
   *
   * 拉高只套在基準，不套在記住的值上：記住的值是量到撐不住才降的，再拉回 150 就等於自動調整沒有作用。
   * @param would_tile 拉到下限之後真的會分塊（client 懂、檔位沒關、算圖夠大）；不會分塊就不必多算
   */
  inline int base_pct(path_e p, int eye_w, int hz, int configured_pct, int render_target_max, bool would_tile) {
    const int pct = would_tile && tiles_floor_wanted(p, hz, configured_pct) ? k_tiles_floor_pct : configured_pct;
    return clamp_pct(eye_w, pct, render_target_max);
  }

  /// §VR-TILES-LEARN（2026-12-22）：為了注視點分塊，量到有餘裕才拉高的那一段。goal＝0 表示不用
  struct tiles_goal_t {
    int from = 0;  ///< 使用者設的比例：沒有紀錄時從這裡開始
    int min = 0;  ///< 能分塊的最低比例
    int goal = 0;  ///< 想要的比例；也是這一場自動調整的上限
    int eye_w = 0;  ///< 這一場的每眼串流寬度：高於 from 的比例只對量過的尺寸有效
  };

  /**
   * @brief 這一場要不要學著拉到分塊的門檻。已經直接拉高（tiles_floor_wanted）、設定低於 100（要省顯示卡）、設定本來就夠高、
   *        使用者關掉自動調整時都不用。SteamVR 路徑沒有顯示卡時間可以推算，也不用。
   * @param tiles_on 某個比例（%）會不會分塊；呼叫端照協商的條件算（client 懂、檔位沒關、算圖夠大）
   */
  template<class F>
  tiles_goal_t tiles_goal(path_e p, int eye_w, int hz, int configured_pct, int render_target_max, bool auto_mode, F &&tiles_on) {
    if (!auto_mode || p == path_e::steamvr || configured_pct < 100 || tiles_floor_wanted(p, hz, configured_pct)) {
      return {};
    }
    const int from = clamp_pct(eye_w, configured_pct, render_target_max);
    if (tiles_on(from)) {
      return {};
    }
    const int goal = clamp_pct(eye_w, std::max(configured_pct, k_tiles_floor_pct), render_target_max);
    for (const int step : {125, 140, goal}) {
      if (step > from && step <= goal && tiles_on(step)) {
        return {from, step, goal, eye_w};
      }
    }
    return {};
  }

  /// 一款遊戲記住的比例（`vr_render_scale.json` 的一筆裡和起點有關的部分）
  struct saved_t {
    int pct = 100;
    int base = 100;  ///< 記住時的上限
    int from = 0;  ///< 記住時使用者設的比例（沒有分塊目標時等於 base）；0＝舊紀錄沒有，當成 base
    int eye_w = 0;  ///< 記住時的每眼串流寬度；0＝沒有分塊目標，或舊紀錄沒有
    int probe_prev = 0;  ///< §REVIEW-1203 #7：上一場試升前的比例（0＝沒有待確認的試升）；下一場以 pct 開始並負責確認
    int up_wait_s = 0;  ///< §REVIEW-1203 #7：目前的試升等待時間（秒；0＝預設 60 秒）。試升失敗會加倍，跨場次保留

    bool operator==(const saved_t &) const = default;
  };

  /// 沒有紀錄時的起點，也就是使用者設的比例
  inline int fresh_pct(int base, const tiles_goal_t &tiles) {
    return tiles.goal > 0 ? std::clamp(tiles.from, k_min_pct, std::max(k_min_pct, base)) : base;
  }

  /**
   * @brief §VR-TILES-LEARN：照這一場的上限與設定值整理舊紀錄；這一場從回傳的 pct 開始。協商（preview_pct）與開場（begin_locked）
   *        都用這一個，兩邊的起點一定相同。
   *  - 使用者改了比例（from 不同）：整筆重新學。沒有分塊目標時 from 就是 base，和以前「base 不同就重新學」一樣。
   *  - 設定沒變、只有上限或每眼尺寸變了（開關注視點、換解析度）：量到撐不住才降的（不高於 from）照舊沿用；
   *    高於 from 的是在別的條件下量的，從 from 重新量。
   */
  inline saved_t adopt_saved(saved_t m, int base, const tiles_goal_t &tiles) {
    const int from = fresh_pct(base, tiles);
    if ((m.from > 0 ? m.from : m.base) != from) {
      return {from, base, from, tiles.eye_w};
    }
    if (m.pct > from && (m.base != base || m.eye_w != tiles.eye_w)) {
      m.pct = from;
      m.probe_prev = 0;
    }
    m.base = base;
    m.from = from;
    m.eye_w = tiles.eye_w;
    return m;
  }

  struct eye_size_t {
    int w = 0;
    int h = 0;
  };

  /// 每眼算圖尺寸。跟分塊協商、SteamVR driver 同一條式子（兩軸同一個倍率、取偶數）；100%＝原本的串流尺寸，一個像素都不動
  inline eye_size_t eye_size(int eye_w, int eye_h, int pct, int render_target_max) {
    if (eye_w <= 0 || eye_h <= 0) {
      return {};
    }
    if (pct <= 0 || pct == 100) {
      return {eye_w, eye_h};
    }
    const int w = ::vr::fovea::render_width(eye_w, pct, render_target_max);
    return {w, (int) ((int64_t) eye_h * w / eye_w) & ~1};
  }

  /// 擷取端每張影像餵一次，定期把累計交給控制器。只給擷取執行緒用，沒有鎖
  class sampler_t {
  public:
    /// 來源換了或斷了：下一張重新起算（累計的張數留著）
    void restart() {
      have_ = false;
      owed_ = 0.0;
      last_wait_ns_ = 0;
    }

    /**
     * @param tick 遊戲的幀序號；兩眼同一個
     * @param stamp_ns 這一幀在遊戲時間軸上的時刻：有 displayTime 用它，沒有（雙顯卡的 layer 不填）用送出擷取複製的時刻
     * @param slow_wait_ns 兩眼裡較慢那張顯示卡「送出擷取複製 → 做完」的時間；< 0＝沒有
     * @param slow_eye 較慢的是哪一眼（0 左、1 右）
     */
    void on_image(uint64_t tick, int64_t stamp_ns, int64_t slow_wait_ns, int slow_eye, int64_t period_ns) {
      if (slow_wait_ns >= 0) {
        const int64_t w = std::min<int64_t>(slow_wait_ns, 250 * k_ns_per_ms);  // 載入時可以到好幾秒
        b_.gpu_sum_ns += w;
        ++b_.gpu_frames;
        ++b_.gpu_slower[slow_eye == 1 ? 1 : 0];
      }
      const int64_t wait = std::max<int64_t>(slow_wait_ns, 0);
      const bool usable = have_ && tick > last_tick_ && tick - last_tick_ <= 1000 && stamp_ns > last_stamp_ns_ && stamp_ns > 0 && period_ns > 0;
      if (!usable) {
        ++b_.presents;
        ++b_.submits;
        owed_ = 0.0;
      } else {
        const auto frames = (uint32_t) (tick - last_tick_);
        const bool gpu_backlog = std::max(wait, last_wait_ns_) * 2 >= period_ns * 3;
        b_.presents += frames;
        b_.submits += gpu_backlog ? 1 : frames;
        // 比一個週期多用掉的部分一直累計。早到最多抵一個週期：雙顯卡用的是送出擷取複製的時刻，準時的遊戲前後也會差好幾 ms，
        // 完全不抵的話 144 Hz 時抖動超過一個週期（6.9 ms）就每隔幾張算一次落後。displayTime 的間隔不會短於一個週期，用不到這個額度
        owed_ = std::max(-1.0, owed_ + (double) (stamp_ns - last_stamp_ns_) / (double) period_ns - (double) frames);
        if (owed_ >= 1.0) {
          const double whole = std::min(1000.0, (double) (int64_t) std::min(owed_, 1e9));
          b_.missed_slots += (uint64_t) whole;
          ++b_.late_frames;
          owed_ -= (double) (int64_t) std::min(owed_, 1e9);
        }
      }
      have_ = stamp_ns > 0;
      last_tick_ = tick;
      last_stamp_ns_ = stamp_ns;
      last_wait_ns_ = wait;
    }

    bool empty() const {
      return b_.presents == 0;
    }

    /// 取走累計（歸零）；起算點與小數缺額留著
    batch_t take() {
      const batch_t b = b_;
      b_ = {};
      return b;
    }

  private:
    batch_t b_ {};
    bool have_ = false;
    uint64_t last_tick_ = 0;
    int64_t last_stamp_ns_ = 0;
    int64_t last_wait_ns_ = 0;
    double owed_ = 0.0;  ///< 還沒滿一格的缺額（週期）；負的＝早到的額度，最多一個週期
  };

}  // namespace vr::rscale
