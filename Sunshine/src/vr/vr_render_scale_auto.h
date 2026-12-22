/**
 * @file src/vr/vr_render_scale_auto.h
 * @brief VipleStream 2.0 §VR-RSCALE-AUTO（2026-12-02）：依 server 端量到的遊戲幀時間，自動調整「這款遊戲的建議算圖比例」。
 *
 * 純邏輯：只用標準函式庫、不讀時鐘（時間一律由呼叫端以奈秒整數傳入）、不碰平台標頭，可以脫離整個 server
 * 單獨編譯測試（tests/unit/test_vr_render_scale_auto.cpp）。只給一條執行緒用（Windows bridge 執行緒餵樣本、
 * 控制執行緒收窗），沒有內部鎖。
 *
 * 為什麼是這個控制點（詳細理由見 docs/specs/vr_render_scale_auto.md）：
 *   - `GetRecommendedRenderTargetSize`（driver 回給 SteamVR 的建議算圖尺寸）是遊戲決定 render target 大小的來源，
 *     改了不必動串流尺寸、編碼、傳輸或解碼；畫面變柔但幀率與延遲完全不變，符合「流暢優先、清晰度可以讓」。
 *   - SteamVR 的全域／每個 app 的 supersample 設定（steamvr.vrsettings）只能調高、而且要重開遊戲，還會和使用者
 *     自己的設定打架；遊戲內建的動態解析度則不是每款都有。driver 這條是唯一「每一款 VR 遊戲都吃得到」的點。
 *   - 遊戲多半只在啟動時讀一次建議尺寸，所以調整是「記住，下一次啟動生效」。server 另外把新值即時送給 driver
 *     （VRIPC_ST_SET_RENDER_SCALE）：同一場 SteamVR 裡遊戲自己重開時就吃得到，不必等 SteamVR 重啟。
 *
 * 量什麼（只看量到的幀時間與掉幀，不看 GPU 型號、不看幀率設定以外的硬體資訊）：
 *   - presents：driver 的虛擬 vsync 次數（SteamVR 合成器每送出一格算一次）。目標幀率是這一場的串流幀率
 *     （半速串流是顯示更新率的一半，例如 72 Hz；驅動的虛擬 vsync 就是這個週期）。
 *   - missed：每次虛擬 vsync 的 arg1＝這張畫面用掉了幾格；1＝準時，>1＝遊戲這一幀來不及、合成器跳過幾格。
 *     這是「遊戲本身撐不住目標幀率」最直接的證據，和網路、編碼、client 解碼都無關。
 *   - late：arg1 > 1 的次數。單一次長載入會讓 missed 衝高但 late 只有一兩張，用 late 比例把載入畫面擋掉。
 *   - submits：driver 收到 SubmitLayer 的次數。正常的 A 時序一個 present 至少一個 submit；遊戲跟不上時合成器
 *     拿不到新畫面（重投影），submit/present 會掉下來。兩個訊號都成立才判定「撐不住」，避免單一訊號的誤判。
 *   - 開場 20 秒（從第一張 present 起算）不判斷：SteamVR、driver、遊戲都還在載入。視窗內 presents 少於預期的
 *     四分之一（選單、暫停、載入）不算有效視窗；兩類視窗都不會推進任何計時。
 *
 * 決策（全部有遲滯）：
 *   - 降：連續 2 個有效視窗（20 秒）都 late ≥ 5% 且 missed ≥ 3%，或 submit/present < 97% → 降一階。
 *   - 升：連續 6 個有效視窗（60 秒）都 late ≤ 1%、missed ≤ 0.5%、submit/present ≥ 99.5% → 升一階。
 *   - 一場之內只做一次決策（§REVIEW-1203 #7）：改建議尺寸要等遊戲下一次啟動才生效，這一場的負載不會因此改變，
 *     繼續判斷只會連降或連升到底。降、升或退回之後就凍結到這一場結束（視窗照收、不再決策），下一場才再評估。
 *   - 試升的確認在下一場（以升上去的比例開始的那一場）：開場寬限之後的 40 秒內又量到撐不住＝試升失敗，退回原本的
 *     比例，下一次試升的等待時間加倍（60→120→240→480→600 秒）；撐過 40 秒就確認成功，等待時間回到 60 秒。
 *     試升狀態與等待時間由呼叫端每 app 記住（carry_over() 帶進下一場）。
 *   - 已經到下限（50%）還撐不住：不再往下，回報一次 at_min（每 120 秒最多一次）。下一個手段是 client 的
 *     §VR-RATE-AUTO（半速）；server 不直接改 client 的選擇。
 *   - 上限是使用者設定的 `vr_render_scale_pct`（再經 `vr_render_target_max` 夾住）：自動只會往使用者给的上限以内調整，
 *     不會自己超過使用者要的清晰度。
 *
 * 我們自己的 runtime 的場次（§VR-RSCALE-RT，取樣在 vr_render_scale_runtime.h）另外有「較慢那張顯示卡每張做多久」，多三條規則；
 * SteamVR 場次沒有這個數字，行為和以前一樣：
 *   - 撐不住、但那張顯示卡每張用不到半個週期（實際兩張之間的一半）：卡在處理器或遊戲自己，縮小算圖沒有用，不降（記一行 log）。
 *   - 吃緊（§VR-RSCALE-TIGHT）：還沒掉幀，但較慢那張顯示卡每張平均達目標週期的 72% 以上、連續 3 個有效視窗（30 秒）→ 降一階
 *     （down-tight）；試升中量到則算試升失敗，退回並把等待時間加倍；已經在下限就不動（不報 at-min）。
 *     這裡跟「目標週期」比、不是跟實際幀間隔比：吃緊的定義是「再多一點就放不進一個週期」。
 *     門檻來自 2026-12-21 Windows 主機＋頭盔雙顯卡 144 Hz（週期 6.94 ms）實測：90% 約 4.24 ms、95% 約 4.82 ms、
 *     100% 達 5.0～5.5 ms（≥ 72%，第 95 百分位貼近一個週期）時雖仍每秒 143～144 張且 late／missed／submit 正常，
 *     但遊戲交出畫面的節奏變亂（offGrid 達一成）、頭盔端重複格數增為兩三倍；降回 90% 後全部恢復正常。
 *   - 試升避開吃緊：只要有顯示卡時間，每一次試升前都照像素數推算升一階後的時間（gpu_avg × next² / pct²），
 *     達目標週期的 72% 以上就不升（hold-no-room），免得每隔幾場升一次、退一次。
 *
 * 注視點分塊的門檻（§VR-TILES-LEARN，2026-12-22；只有我們自己的 runtime、頭盔要了注視點、比例還不夠分塊時，set_tiles_goal）：
 *   - 分塊要遊戲畫得比串流大 1.25 倍以上才有清晰的注視點可裁，預設 100% 永遠做不到。以前只有「一卡一眼＋90 Hz 以下」直接拉到
 *     150%，144 Hz 與單顯卡的使用者怎麼換解析度都開不了（使用者 12-22：兩張 1660 Ti、每眼 1152、顯示卡每張只用 0.5 ms）。
 *   - 不一階一階升：110% 多花顯示卡、注視點仍然沒有。推算放得下（同一個 72% 門檻）就直接跳到目標（通常 150%），放不下試最低門檻
 *     （125%），都放不下就停在使用者設的比例。一樣記住、下一次啟動生效，下一場負責確認，吃緊或掉幀就退回。
 *   - 推算只看觸發那一刻的視窗，可能是很輕的標題選單。所以升到高於設定值之後，同一場剩下的時間繼續看：照像素數換算成新比例，
 *     連續 3 個視窗會吃緊、或連續 2 個視窗掉幀且顯示卡不閒，就在生效之前撤回（revert），等待時間加倍。
 *   - 從高於設定值的比例往下降（掉幀或吃緊）時，直接回到使用者設的比例、等待時間加倍，不停在中間：停在 140% 的話，下一場
 *     又會在選單裡升回 150%，每一場都用撐不住的比例玩。
 *   - 高於設定值的比例確認成功時，等待時間不重設（confirm_probe）：開場的選單就足以撐過 40 秒，重設的話上面的加倍永遠累積不起來。
 *
 * 階梯（百分比是「串流每眼尺寸」的倍率；100＝遊戲算圖和串流一樣大）：
 *   50, 60, 70, 80, 90, 100, 110, 125, 140, 160, 180, 200, 225, 250
 *   100 以下每階 10 點（每眼 1152 時是 115 px）；100 以上越往上越大格，避免高倍率時一次掉太多。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace vr::rscale {

  inline constexpr int64_t k_ns_per_ms = 1'000'000;
  inline constexpr int64_t k_ns_per_s = 1'000'000'000;

  /// 允許的算圖比例（%）：低於 50 會糊到失去意義；250 是 driver／ABI 的上限
  inline constexpr int k_min_pct = 50;
  inline constexpr int k_max_pct = 250;

  /// 建議比例的階梯。往下、往上都只在相鄰兩階之間移動
  inline constexpr std::array<int, 14> k_ladder {50, 60, 70, 80, 90, 100, 110, 125, 140, 160, 180, 200, 225, 250};

  /// 把任意百分比夾到允許範圍（不改變數值本身；0 或負值視為 100）
  inline int normalize_pct(int pct) {
    if (pct <= 0) {
      pct = 100;
    }
    return std::clamp(pct, k_min_pct, k_max_pct);
  }

  /// 下一階（往下）。不是階梯上的值（例如使用者設 188）也會落在最近的低一階；已經在下限就回下限
  inline int lower_step(int pct) {
    pct = normalize_pct(pct);
    int prev = k_min_pct;
    for (const int step : k_ladder) {
      if (step >= pct) {
        return prev;
      }
      prev = step;
    }
    return k_min_pct;
  }

  /// 上一階（往上），不超過 max_pct。已經在上限就回上限
  inline int raise_step(int pct, int max_pct) {
    pct = normalize_pct(pct);
    const int cap = normalize_pct(max_pct);
    for (const int step : k_ladder) {
      if (step > pct) {
        return std::min(step, cap);
      }
    }
    return cap;
  }

  enum class action_e : uint8_t {
    none = 0,
    lower,   ///< 降一階（下一次啟動生效；server 也會即時通知 driver）
    raise_,  ///< 升一階（試升；40 秒內又撐不住會退回）
    revert,  ///< 試升失敗，退回試升前的比例
    at_min,  ///< 已經到下限還撐不住
    not_gpu,  ///< 撐不住，但顯示卡很閒：不降（比例不變，只給 log）
    no_room,  ///< 有一段時間都撐得住，但推算升上去會吃緊：不升（比例不變，只給 log）
    tight,   ///< 還沒掉幀，但較慢那張顯示卡已經吃緊：降一階（下一次啟動生效）
  };

  inline const char *action_name(action_e a) {
    switch (a) {
      case action_e::lower:
        return "down";
      case action_e::tight:
        return "down-tight";
      case action_e::raise_:
        return "up";
      case action_e::revert:
        return "revert";
      case action_e::at_min:
        return "at-min";
      case action_e::not_gpu:
        return "hold-not-gpu";
      case action_e::no_room:
        return "hold-no-room";
      default:
        return "none";
    }
  }

  /// 一個 10 秒視窗的量測值（permille＝千分比，整數運算，沒有浮點誤差）
  struct window_t {
    uint32_t presents = 0;        ///< 虛擬 vsync 次數
    uint32_t submits = 0;         ///< SubmitLayer 次數
    uint32_t late_frames = 0;     ///< arg1 > 1 的次數
    uint64_t missed_slots = 0;    ///< 所有 (arg1 − 1) 的總和
    int late_permille = 0;        ///< late_frames / presents
    int missed_permille = 0;      ///< missed_slots / (presents + missed_slots)
    int submit_permille = 1000;   ///< min(1, submits / presents)
    bool valid = false;           ///< presents 夠多（不是選單、暫停或載入）
    uint32_t gpu_frames = 0;      ///< 有顯示卡時間的張數（0＝這條路徑沒有量）
    int64_t gpu_sum_ns = 0;
    int64_t gpu_avg_ns = 0;       ///< 較慢那張顯示卡每張平均多久（收窗時算）
    uint32_t gpu_slower[2] = {0, 0};  ///< 較慢的是左眼／右眼的張數
  };

  /// §VR-RSCALE-RT：擷取端累計一小段時間的樣本，一次交給控制器
  struct batch_t {
    uint32_t presents = 0;
    uint32_t submits = 0;
    uint32_t late_frames = 0;
    uint64_t missed_slots = 0;
    uint32_t gpu_frames = 0;
    int64_t gpu_sum_ns = 0;
    uint32_t gpu_slower[2] = {0, 0};
  };

  struct decision_t {
    action_e action = action_e::none;
    int pct = 100;        ///< 決策後的比例（套用前的呼叫端要拿這個值）
    int prev_pct = 100;   ///< 決策前的比例
    window_t window {};   ///< 觸發這次決策的視窗（log 用）
  };

  struct config_t {
    int64_t window_ns = 10 * k_ns_per_s;          ///< 收窗長度
    int64_t startup_grace_ns = 20 * k_ns_per_s;   ///< 從第一張 present 起算的開場寬限
    int down_windows = 2;                         ///< 連續幾個壞視窗才降
    int up_windows = 6;                           ///< 連續幾個好視窗才試升
    int down_late_permille = 50;                  ///< late ≥ 5%
    int down_missed_permille = 30;                ///< missed ≥ 3%
    int down_submit_permille = 970;               ///< submit/present < 97%
    int up_late_permille = 10;                    ///< late ≤ 1%
    int up_missed_permille = 5;                   ///< missed ≤ 0.5%
    int up_submit_permille = 995;                 ///< submit/present ≥ 99.5%
    int64_t probe_ns = 40 * k_ns_per_s;           ///< 試升後的觀察期
    int64_t up_wait_ns = 60 * k_ns_per_s;         ///< 第一次試升前的乾淨時間
    int64_t max_up_wait_ns = 600 * k_ns_per_s;    ///< 失敗退避的上限
    int64_t max_tiles_wait_ns = 3600 * k_ns_per_s;  ///< §VR-TILES-LEARN：有分塊目標時的上限。單場常超過 10 分鐘，用 600 秒的話撐不住的比例每隔一場就再試一次
    int64_t at_min_log_ns = 120 * k_ns_per_s;     ///< at_min 的重複 log 間隔
    int down_gpu_permille = 500;                  ///< 有顯示卡時間時，每張至少用掉「實際兩張之間」的一半才算是它撐不住
    int up_fit_permille = 1000;                   ///< 試升失敗過之後，推算的每張時間要放得進一個週期
    int down_tight_permille = 720;                ///< 有顯示卡時間時，平均占到目標週期的 72% 以上就算吃緊
    int tight_windows = 3;                        ///< 連續幾個吃緊的視窗才降（30 秒）
  };

  class controller_t {
  public:
    /// 開始一場（或重新開始計時）。start_pct 會被夾到 [50, max_pct]；target_hz 是這一場的目標幀率（串流幀率）
    void reset(int start_pct, int max_pct, int target_hz, int64_t now_ns) {
      max_pct_ = normalize_pct(max_pct);
      start_pct_ = std::clamp(normalize_pct(start_pct), k_min_pct, max_pct_);
      pct_ = start_pct_;
      target_hz_ = target_hz > 0 ? target_hz : 60;
      first_present_ns_ = 0;
      win_start_ns_ = 0;
      last_tick_ns_ = now_ns;
      clear_window();
      bad_windows_ = 0;
      good_windows_ = 0;
      idle_gpu_windows_ = 0;
      tight_windows_ = 0;
      tiles_from_ = tiles_min_ = tiles_goal_ = 0;
      watch_raise_ = false;
      up_wait_ns_ = cfg_.up_wait_ns;
      probe_ = false;
      probe_prev_pct_ = pct_;
      probe_at_ns_ = 0;
      last_at_min_ns_ = 0;
      last_not_gpu_ns_ = 0;
      no_room_told_ = false;
      decided_ = false;
      active_ = true;
    }

    /// §REVIEW-1203 #7：reset() 之後呼叫，把上一場留下的狀態帶進這一場。probe_prev_pct > 0＝上一場升了一階（從
    /// probe_prev_pct 升到這一場的起始比例），這一場負責確認；up_wait_ns > 0＝目前的試升等待時間（退避）。
    void carry_over(int probe_prev_pct, int64_t up_wait_ns) {
      if (up_wait_ns > 0) {
        up_wait_ns_ = std::clamp(up_wait_ns, cfg_.up_wait_ns, max_wait_ns());
      }
      if (probe_prev_pct > 0) {
        const int prev = std::clamp(normalize_pct(probe_prev_pct), k_min_pct, max_pct_);
        if (prev < pct_) {
          probe_ = true;
          probe_prev_pct_ = prev;
          probe_at_ns_ = 0;  // 開場寬限過後的第一個有效視窗才開始計 40 秒
        }
      }
    }

    /// §VR-TILES-LEARN：reset() 之後呼叫。from＝使用者設的比例、min＝能分塊的最低比例、goal＝想要的比例（不超過 max_pct）。
    /// 不成立（min <= from、goal < min）就當成沒有目標，行為和以前一樣
    void set_tiles_goal(int from, int min, int goal) {
      goal = std::min(goal, max_pct_);
      if (from <= 0 || min <= from || goal < min) {
        tiles_from_ = tiles_min_ = tiles_goal_ = 0;
        return;
      }
      tiles_from_ = from;
      tiles_min_ = min;
      tiles_goal_ = goal;
    }

    /// 還沒確認的試升（呼叫端存起來，下一場 carry_over）；沒有回 0
    int pending_probe_prev_pct() const {
      return probe_ ? probe_prev_pct_ : 0;
    }

    /// 這一場已經做過決策、凍結中
    bool decided() const {
      return decided_;
    }

    /// 結束這一場（之後的樣本全部忽略，直到下一次 reset）
    void stop() {
      active_ = false;
    }

    bool active() const {
      return active_;
    }

    /// 使用者把「自動」關掉時呼叫：之後只收樣本、不判斷（比例維持呼叫端送進來的固定值）
    void set_auto_enabled(bool on) {
      auto_enabled_ = on;
      bad_windows_ = 0;
      good_windows_ = 0;
      tight_windows_ = 0;
    }

    bool auto_enabled() const {
      return auto_enabled_;
    }

    int pct() const {
      return pct_;
    }

    int start_pct() const {
      return start_pct_;
    }

    int max_pct() const {
      return max_pct_;
    }

    int target_hz() const {
      return target_hz_;
    }

    int64_t up_wait_ns() const {
      return up_wait_ns_;
    }

    /// driver 的虛擬 vsync：missed_slots＝arg1（1＝準時，>1＝跳過的格數）。不可信的值先夾住
    void on_present(int64_t now_ns, int64_t missed_slots) {
      if (!active_ || !auto_enabled_) {
        return;
      }
      if (win_start_ns_ == 0) {
        first_present_ns_ = now_ns;
        win_start_ns_ = now_ns;
      }
      const int64_t missed = std::clamp<int64_t>(missed_slots > 0 ? missed_slots - 1 : 0, 0, 1000);
      ++win_.presents;
      win_.missed_slots += (uint64_t) missed;
      if (missed > 0) {
        ++win_.late_frames;
      }
    }

    /// driver 的 SubmitLayer（每一次都算；合成器重投影時不會有新畫面，submit 比例會掉）
    void on_submit(int64_t now_ns) {
      (void) now_ns;  // 時間目前不參與判斷；留著讓呼叫端的介面與 present 對稱
      if (!active_ || !auto_enabled_) {
        return;
      }
      if (win_start_ns_ == 0) {
        // 只有 submit、還沒有 present：先不開窗（等第一張真的送出去）
        return;
      }
      ++win_.submits;
    }

    /// §VR-RSCALE-RT：擷取端累計好的一批（同一段時間的 present 與 submit 一起）
    void on_batch(int64_t now_ns, const batch_t &b) {
      if (!active_ || !auto_enabled_ || b.presents == 0) {
        return;
      }
      if (win_start_ns_ == 0) {
        first_present_ns_ = now_ns;
        win_start_ns_ = now_ns;
      }
      win_.presents += b.presents;
      win_.submits += b.submits;
      win_.late_frames += b.late_frames;
      win_.missed_slots += b.missed_slots;
      win_.gpu_frames += b.gpu_frames;
      win_.gpu_sum_ns += b.gpu_sum_ns;
      win_.gpu_slower[0] += b.gpu_slower[0];
      win_.gpu_slower[1] += b.gpu_slower[1];
    }

    /// 控制執行緒定期呼叫。時間跨過一個視窗就結算，必要時回傳一個決策
    std::optional<decision_t> tick(int64_t now_ns) {
      if (!active_ || !auto_enabled_ || win_start_ns_ == 0) {
        return std::nullopt;
      }
      last_tick_ns_ = now_ns;
      if (now_ns - win_start_ns_ < cfg_.window_ns) {
        return std::nullopt;
      }

      window_t w;
      w.presents = win_.presents;
      w.submits = win_.submits;
      w.late_frames = win_.late_frames;
      w.missed_slots = win_.missed_slots;
      w.gpu_frames = win_.gpu_frames;
      w.gpu_sum_ns = win_.gpu_sum_ns;
      w.gpu_slower[0] = win_.gpu_slower[0];
      w.gpu_slower[1] = win_.gpu_slower[1];
      w.gpu_avg_ns = w.gpu_frames > 0 ? w.gpu_sum_ns / w.gpu_frames : 0;
      const int64_t window_ns = now_ns - win_start_ns_;
      const int64_t expected = std::max<int64_t>(1, window_ns * target_hz_ / k_ns_per_s);
      w.valid = w.presents >= 10 && (int64_t) w.presents * 4 >= expected;
      if (w.presents > 0) {
        w.late_permille = (int) ((int64_t) w.late_frames * 1000 / w.presents);
        w.missed_permille = (int) ((int64_t) w.missed_slots * 1000 / ((int64_t) w.presents + (int64_t) w.missed_slots));
        w.submit_permille = (int) std::min<int64_t>(1000, (int64_t) w.submits * 1000 / w.presents);
      }

      win_start_ns_ = now_ns;
      clear_window();

      // 開場寬限：SteamVR／driver／遊戲都還在載入。樣本照收，但不推進任何計時
      if (now_ns < first_present_ns_ + cfg_.startup_grace_ns) {
        bad_windows_ = 0;
        good_windows_ = 0;
        tight_windows_ = 0;
        return std::nullopt;
      }
      if (!w.valid) {
        // 選單、暫停、載入：兩個方向都不算，避免把「沒有在玩」當成撐不住或很有餘裕
        bad_windows_ = 0;
        good_windows_ = 0;
        return std::nullopt;
      }

      const bool bad = (w.late_permille >= cfg_.down_late_permille && w.missed_permille >= cfg_.down_missed_permille) || w.submit_permille < cfg_.down_submit_permille;
      const bool good = w.late_permille <= cfg_.up_late_permille && w.missed_permille <= cfg_.up_missed_permille && w.submit_permille >= cfg_.up_submit_permille;

      const int64_t period_ns = k_ns_per_s / target_hz_;
      // 和實際的幀間隔比，不是和目標週期比：遊戲只有 40 fps（25 ms 一張）而顯示卡每張 5 ms 時，慢的是 CPU，
      // 但 5 ms 已經超過 144 Hz 的半個週期（2026-12-20 GRIP 實機：因此被降到 90%，幀率沒有變）
      const int64_t frame_ns = std::max<int64_t>(period_ns, window_ns / std::max<uint32_t>(1u, w.presents));

      // §REVIEW-1203 #7：這一場已經決策過，遊戲要下一次啟動才吃到新比例，負載不會變：不再判斷，留給下一場
      if (decided_) {
        if (watch_raise_) {
          return check_raise(w, bad, period_ns, frame_ns);  // §VR-TILES-LEARN：升到高於設定值的那一次例外
        }
        bad_windows_ = 0;
        good_windows_ = 0;
        tight_windows_ = 0;
        return std::nullopt;
      }
      if (probe_ && probe_at_ns_ == 0) {
        // 上一場帶進來的試升：從第一個有效視窗結束時起算觀察期
        probe_at_ns_ = now_ns - window_ns;
      }

      if (bad && w.gpu_frames > 0 && w.gpu_avg_ns * 1000 < frame_ns * cfg_.down_gpu_permille) {
        // 顯示卡大半時間閒著：縮小算圖也不會變快（試升中也一樣，這不是升上去造成的）
        bad_windows_ = 0;
        good_windows_ = 0;
        tight_windows_ = 0;
        ++idle_gpu_windows_;
        if (probe_ && now_ns - probe_at_ns_ >= cfg_.probe_ns) {
          confirm_probe();
        }
        // 比例低於上限、升一階之後顯示卡照樣閒著也放得進目標週期：升回去。CPU 跟不上的遊戲永遠沒有「完全不掉幀」的視窗，
        // 只靠下面的試升會一直卡在降過的比例
        if (pct_ < max_pct_ && (int64_t) idle_gpu_windows_ * cfg_.window_ns >= up_wait_ns_) {
          // 上限和下面的檢查用同一個（而且不超過吃緊的門檻），選到的目標才不會接著被擋下、放得下的最低門檻卻沒有試
          const int64_t next = raise_to(w.gpu_avg_ns, w.gpu_frames, std::min(period_ns * cfg_.down_tight_permille, frame_ns * cfg_.down_gpu_permille));
          const int64_t fit_ns = w.gpu_avg_ns * next * next / ((int64_t) pct_ * pct_);
          if (next > pct_ && fit_ns * 1000 < frame_ns * cfg_.down_gpu_permille && fit_ns * 1000 <= period_ns * cfg_.up_fit_permille) {
            decision_t d;
            d.window = w;
            d.action = action_e::raise_;
            d.prev_pct = pct_;
            pct_ = (int) next;
            d.pct = pct_;
            probe_ = true;
            probe_prev_pct_ = d.prev_pct;
            probe_at_ns_ = now_ns;
            idle_gpu_windows_ = 0;
            decided_ = true;
            watch_raise_ = tiles_goal_ != 0 && pct_ > tiles_from_;
            return d;
          }
        }
        if (last_not_gpu_ns_ != 0 && now_ns - last_not_gpu_ns_ < cfg_.at_min_log_ns) {
          return std::nullopt;
        }
        last_not_gpu_ns_ = now_ns;
        return decision_t {action_e::not_gpu, pct_, pct_, w};
      }
      idle_gpu_windows_ = 0;

      if (bad) {
        good_windows_ = 0;
        tight_windows_ = 0;
        ++bad_windows_;
        if (bad_windows_ < cfg_.down_windows) {
          return std::nullopt;
        }
        bad_windows_ = 0;

        decision_t d;
        d.window = w;
        d.prev_pct = pct_;
        if (probe_) {
          // 試升後 40 秒內就撐不住：退回，並把下一次試升的等待加倍
          probe_ = false;
          pct_ = probe_prev_pct_;
          up_wait_ns_ = std::min(max_wait_ns(), up_wait_ns_ * 2);
          d.action = action_e::revert;
          decided_ = true;
        } else if (pct_ <= k_min_pct) {
          if (last_at_min_ns_ == 0 || now_ns - last_at_min_ns_ >= cfg_.at_min_log_ns) {
            last_at_min_ns_ = now_ns;
            d.action = action_e::at_min;
          } else {
            return std::nullopt;
          }
        } else {
          pct_ = lower_to();
          d.action = action_e::lower;
          decided_ = true;
          // 降完之後先維持目前的等待時間（不要在連續下降時把退避縮短）
        }
        d.pct = pct_;
        return d;
      }

      // §VR-RSCALE-TIGHT：還沒掉幀，但較慢那張顯示卡已經貼近目標週期（不是實際幀間隔）
      const bool tight = w.gpu_frames > 0 && w.gpu_avg_ns * 1000 >= period_ns * cfg_.down_tight_permille;
      if (tight) {
        bad_windows_ = 0;
        good_windows_ = 0;
        ++tight_windows_;
        if (tight_windows_ < cfg_.tight_windows) {
          return std::nullopt;
        }
        tight_windows_ = 0;

        if (probe_) {
          // 試升中量到吃緊＝試升失敗：退回並把下一次試升的等待加倍
          decision_t d;
          d.window = w;
          d.prev_pct = pct_;
          probe_ = false;
          pct_ = probe_prev_pct_;
          up_wait_ns_ = std::min(max_wait_ns(), up_wait_ns_ * 2);
          d.action = action_e::revert;
          d.pct = pct_;
          decided_ = true;
          return d;
        }
        if (pct_ <= k_min_pct) {
          // 已經在下限就不動；at_min 留給真的撐不住（掉幀）用
          return std::nullopt;
        }
        decision_t d;
        d.window = w;
        d.prev_pct = pct_;
        pct_ = lower_to();
        d.action = action_e::tight;
        d.pct = pct_;
        decided_ = true;
        return d;
      }
      tight_windows_ = 0;

      if (good) {
        bad_windows_ = 0;
        ++good_windows_;
        // §REVIEW-1215 R029：不修——試升只在遇到好視窗時確認；改成觀察期一到就確認，會改變跨到期點的壞視窗是 revert 還是一般降階（調校過的狀態機，沒有實機資料）
        if (probe_ && now_ns - probe_at_ns_ >= cfg_.probe_ns) {
          confirm_probe();
        }
        if (pct_ < max_pct_ && (int64_t) good_windows_ * cfg_.window_ns >= up_wait_ns_) {
          const int64_t next = raise_to(w.gpu_avg_ns, w.gpu_frames, period_ns * cfg_.down_tight_permille);
          // §VR-RSCALE-TIGHT：算圖時間大致跟像素數（比例的平方）成正比；只要有顯示卡時間，每次試升前都避開吃緊
          const int64_t fit_ns = w.gpu_avg_ns * next * next / ((int64_t) pct_ * pct_);
          if (w.gpu_frames > 0 && fit_ns * 1000 >= period_ns * cfg_.down_tight_permille) {
            good_windows_ = 0;
            if (no_room_told_) {
              return std::nullopt;
            }
            no_room_told_ = true;
            return decision_t {action_e::no_room, pct_, pct_, w};
          }
          decision_t d;
          d.window = w;
          d.prev_pct = pct_;
          pct_ = (int) next;
          d.pct = pct_;
          if (pct_ == d.prev_pct) {
            return std::nullopt;  // 已經到上限
          }
          d.action = action_e::raise_;
          probe_ = true;
          probe_prev_pct_ = d.prev_pct;
          probe_at_ns_ = now_ns;
          good_windows_ = 0;
          decided_ = true;  // 試升的確認在下一場（以新比例啟動的那一場）
          watch_raise_ = tiles_goal_ != 0 && pct_ > tiles_from_;
          return d;
        }
        return std::nullopt;
      }

      // 不是好、也不是壞：兩邊的連續計數都重來，等下一次明確的視窗
      bad_windows_ = 0;
      good_windows_ = 0;
      return std::nullopt;
    }

    /// 目前視窗還沒結算的量（log／測試用）
    window_t pending_window() const {
      window_t w;
      w.presents = win_.presents;
      w.submits = win_.submits;
      w.late_frames = win_.late_frames;
      w.missed_slots = win_.missed_slots;
      if (w.presents > 0) {
        w.late_permille = (int) ((int64_t) w.late_frames * 1000 / w.presents);
        w.missed_permille = (int) ((int64_t) w.missed_slots * 1000 / ((int64_t) w.presents + (int64_t) w.missed_slots));
        w.submit_permille = (int) std::min<int64_t>(1000, (int64_t) w.submits * 1000 / w.presents);
      }
      return w;
    }

    const config_t &config() const {
      return cfg_;
    }

    config_t &config() {
      return cfg_;
    }

  private:
    int64_t max_wait_ns() const {
      return tiles_goal_ != 0 ? cfg_.max_tiles_wait_ns : cfg_.max_up_wait_ns;
    }

    void clear_window() {
      win_ = window_t {};
    }

    /// 試升的下一站（不檢查放不放得下；呼叫端照原本的規則檢查）。§VR-TILES-LEARN：低於分塊門檻時直接跳過去
    /// @param limit_ns_x1000 呼叫端接受的每張顯示卡時間上限，ns × 1000（奈秒乘千分比，不先除，和呼叫端的檢查同一個值）
    int raise_to(int64_t gpu_avg_ns, uint32_t gpu_frames, int64_t limit_ns_x1000) const {
      if (tiles_goal_ == 0 || pct_ >= tiles_min_) {
        return raise_step(pct_, max_pct_);
      }
      if (pct_ < tiles_from_) {
        return raise_step(pct_, tiles_from_);  // 之前降過：先一階一階回到使用者設的比例
      }
      if (gpu_frames == 0) {
        return pct_;  // 沒有顯示卡時間就無法推算，不猜
      }
      const int64_t fit_ns = gpu_avg_ns * tiles_goal_ * tiles_goal_ / ((int64_t) pct_ * pct_);
      return fit_ns * 1000 < limit_ns_x1000 ? tiles_goal_ : tiles_min_;
    }

    /// 試升撐過了觀察期：確認成功，下一次試升的等待回到基準。§VR-TILES-LEARN：高於使用者設的比例時等待時間不動——撐過的可能只是
    /// 很輕的選單，進遊玩才掉幀；這裡重設的話 lower_to 的加倍累積不起來，每隔一場就用撐不住的比例玩一次
    void confirm_probe() {
      probe_ = false;
      if (tiles_goal_ == 0 || pct_ <= tiles_from_) {
        up_wait_ns_ = cfg_.up_wait_ns;
      }
    }

    /// 降一階。§VR-TILES-LEARN：高於使用者設的比例時直接回到那裡，並把下一次試升的等待加倍
    int lower_to() {
      if (tiles_goal_ == 0 || pct_ <= tiles_from_) {
        return lower_step(pct_);
      }
      up_wait_ns_ = std::min(max_wait_ns(), up_wait_ns_ * 2);
      return tiles_from_;
    }

    /// §VR-TILES-LEARN：這一場升到高於設定值、還沒生效（遊戲仍以 probe_prev_pct_ 在畫）。之後看到真實負載放不下就撤回
    std::optional<decision_t> check_raise(const window_t &w, bool bad, int64_t period_ns, int64_t frame_ns) {
      const bool has_gpu = w.gpu_frames > 0;
      const auto too_slow = [&](int64_t gpu_ns) {
        return bad && (!has_gpu || gpu_ns * 1000 >= frame_ns * cfg_.down_gpu_permille);
      };
      const auto too_tight = [&](int64_t gpu_ns) {
        return has_gpu && gpu_ns * 1000 >= period_ns * cfg_.down_tight_permille;
      };
      const int64_t next_ns = w.gpu_avg_ns * pct_ * pct_ / ((int64_t) probe_prev_pct_ * probe_prev_pct_);
      bad_windows_ = too_slow(next_ns) ? bad_windows_ + 1 : 0;
      tight_windows_ = too_tight(next_ns) ? tight_windows_ + 1 : 0;
      if (bad_windows_ < cfg_.down_windows && tight_windows_ < cfg_.tight_windows) {
        return std::nullopt;
      }
      bad_windows_ = 0;
      tight_windows_ = 0;
      watch_raise_ = false;
      probe_ = false;
      up_wait_ns_ = std::min(max_wait_ns(), up_wait_ns_ * 2);
      decision_t d;
      d.window = w;
      d.action = action_e::revert;
      d.prev_pct = pct_;
      // 連現在的比例都放不下（例：125% 升 150%，遊玩時 125% 就吃緊）：和 lower_to 一樣直接回設定值
      pct_ = too_slow(w.gpu_avg_ns) || too_tight(w.gpu_avg_ns) ? std::min(probe_prev_pct_, tiles_from_) : probe_prev_pct_;
      d.pct = pct_;
      return d;
    }

    config_t cfg_ {};
    bool active_ = false;
    bool auto_enabled_ = true;
    int pct_ = 100;
    int start_pct_ = 100;
    int max_pct_ = 250;
    int target_hz_ = 60;
    int tiles_from_ = 0;  ///< §VR-TILES-LEARN：見 set_tiles_goal；goal＝0 表示沒有
    int tiles_min_ = 0;
    int tiles_goal_ = 0;
    bool watch_raise_ = false;  ///< §VR-TILES-LEARN：這一場升到高於設定值，還在看真實負載放不放得下
    int64_t first_present_ns_ = 0;
    int64_t win_start_ns_ = 0;
    int64_t last_tick_ns_ = 0;
    window_t win_ {};
    int bad_windows_ = 0;
    int good_windows_ = 0;
    int idle_gpu_windows_ = 0;  ///< 連續幾個視窗「撐不住、但顯示卡很閒」
    int tight_windows_ = 0;     ///< 連續幾個視窗「還沒掉幀、但顯示卡吃緊」
    int64_t up_wait_ns_ = 60 * k_ns_per_s;
    bool probe_ = false;
    int probe_prev_pct_ = 100;
    int64_t probe_at_ns_ = 0;
    int64_t last_at_min_ns_ = 0;
    int64_t last_not_gpu_ns_ = 0;
    bool no_room_told_ = false;
    bool decided_ = false;
  };

}  // namespace vr::rscale
