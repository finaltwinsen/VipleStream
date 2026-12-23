/**
 * @file src/fruc_srv_auto_off.h
 * @brief §FRUC-SRV-AUTO-SPLIT：主機協力補幀「自動停用」的純邏輯（平面 Windows／Linux 與 Linux VR 共用）。
 *
 * 不依賴 D3D11／Vulkan，單元測試在 tests/unit/test_fruc_srv_auto_off.cpp。
 *
 * 為什麼抽出來（2026-12-18，docs/TODO.md「主機端動態向量」）：
 *   - 平面的退避原本寫成 60·2^n（60／120／240 秒），規格（docs/specs/flat_fruc_server_assist.md）寫的是 60／180／300，
 *     VR 也是 60／180／300。三份實作各寫各的才會分岔，改成同一個函式。
 *   - Linux VR 的連續停用計數在開場 15 秒後、任何一張不慢的幀就歸零，每次停用都只等 60 秒；
 *     Windows（§REVIEW-1203 #44）是「從這次重試或最後一張慢幀起，連續 15 秒不慢」才歸零。改成共用的 streak_t。
 *   - 平面「成本超標」與「來源出幀比目標慢」原本混在同一個計數、同一行 over budget log 裡。來源慢（遊戲本身掉幀、
 *     擷取跟不上）不是算向量造成的，停掉向量也不會變快，所以分開計數、分開 log，停用只看成本。
 *     k_source_slow_disables 留著一行就能改回舊行為（出幀間隔也算進停用）。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <tuple>

namespace fruc_srv_auto {

  /// 來源慢要不要也算進自動停用。false＝只記錄（§FRUC-SRV-AUTO-SPLIT）；改回 true＝舊行為（成本或出幀間隔任一超標都算）。
  constexpr bool k_source_slow_disables = false;

  constexpr double k_cost_ratio = 0.40;  ///< 每秒平均成本超過預算的這個比例＝成本超標（留 60% 給擷取、轉換、編碼）
  constexpr double k_interval_ratio = 1.25;  ///< 連續兩張新畫面的平均間隔超過預算的這個倍數＝來源慢
  constexpr int k_warm_secs = 3;  ///< 開場、重試、改幀率、加粗格子之後前幾秒不判斷（載入與切換的暫態）
  constexpr int k_bad_secs_to_disable = 15;  ///< 連續幾秒成本超標才停用
  /// §FRUC-SRV-SEVERE（2026-12-19）：平均成本整個超過一幀預算＝主機出幀一定被拖慢（實測 72 fps 場次掉到 30～50 fps、
  /// 主機延遲 p50 13→50～68 ms），等 15 秒太久、每次重試都卡 20 秒。這種情況連續 3 秒就停用。
  constexpr double k_severe_ratio = 1.0;
  constexpr int k_severe_secs_to_disable = 3;
  constexpr int k_stable_secs_to_reset = 60;  ///< 重試後連續幾秒正常才把退避歸零（平面）
  constexpr double k_vr_streak_reset_secs = 15.0;  ///< VR：從最近一次重試或最後一張慢幀起，連續幾秒不慢才把退避歸零

  /// §FRUC-SRV-HOPELESS（2026-12-19）：內顯筆電實測，向量工作每幀 30～50 ms（預算 16.7 ms），主機出幀掉到 15～23 fps。
  /// 這種「成本超過整幀預算」的機器三件事都不對：(1) 先加粗格子沒有用（32→64 px 實測 51→47 ms，搜尋格大小不變），
  /// 白拖一輪暖機；(2) 60 秒後重試又是一段 15 fps，長場次變成週期性跳格；(3) 每一場都從頭再測一次。
  /// 所以：嚴重超標不加粗、直接數秒停用；嚴重停用的重試改等 5／15／30 分鐘，重試時的暖機與判定都縮短；
  /// 行程裡記住結果（session_memory），同一個尺寸與幀率的下一場直接從停用開始。
  constexpr int k_probe_warm_secs = 1;  ///< 嚴重停用後的重試：暖機幾秒
  constexpr int k_probe_severe_secs = 2;  ///< 嚴重停用後的重試：連續幾秒嚴重就再停用
  constexpr double k_memory_expire_secs = 1800.0;  ///< 記住的結果在「可以重試」之後多久沒被用到就丟掉

  /// 第 streak 次停用（從 1 起算）要等多久再試：60／180／300 秒（之後都是 300）。
  /// severe＝這次是成本超過整幀預算才停用的：300／900／1800 秒。
  inline double retry_cooldown_secs(int streak, bool severe = false) noexcept {
    if (severe) {
      return streak <= 1 ? 300.0 : (streak == 2 ? 900.0 : 1800.0);
    }
    if (streak <= 1) {
      return 60.0;
    }
    if (streak == 2) {
      return 180.0;
    }
    return 300.0;
  }

  /**
   * §LOG-TRIM（2026-12-23）：「server 10s」統計行現在要不要印。
   * 開場第一行、已停用、或平均成本超過預算一半的一段＝10 秒一行（出問題時線索照舊）；其餘 30 秒一行。
   */
  constexpr bool stats_line_due(double secs, bool first, bool auto_off, double avg_cost_ms, double budget) noexcept {
    return secs >= 30.0 || (secs >= 10.0 && (first || auto_off || avg_cost_ms > budget * 0.5));
  }

  /// 每幀預算（ms）＝1000／主機目標出幀率。fps ≤ 0 當 60。
  inline double budget_ms(int fps) noexcept {
    return 1000.0 / static_cast<double>(fps > 0 ? fps : 60);
  }

  /**
   * 一張的向量工作成本（ms）＝打包（不含等 GPU）＋max(等 GPU 的時間, GPU 計算時間)。
   * §FLAT-MV-OVERLAP 之後 take() 在硬體編碼期間就呼叫，Map／等 fence 會等到向量計算做完，等的那段其實就是 GPU 時間；
   * 原本「take 的全部時間＋GPU 時間」會把 GPU 算兩次（gpu 4.4 ms、60 fps 的卡從 30% 變 57%，15 秒後誤停用）。
   * 編碼完才取時 GPU 早做完、等待約 0，結果跟原本一樣。
   */
  inline double frame_cost_ms(double pack_ms, double wait_ms, double gpu_ms) noexcept {
    return std::max(0.0, pack_ms) + std::max(std::max(0.0, wait_ms), std::max(0.0, gpu_ms));
  }

  /// 場次的目標出幀率：有 framerateX100（Android 一律送）就用它四捨五入，否則用整數 framerate。跟 video.cpp 建向量時同一個算法。
  inline int session_fps(int framerate, int framerate_x100) noexcept {
    const int fps = framerate_x100 > 0 ? (framerate_x100 + 50) / 100 : framerate;
    return fps > 0 ? fps : 60;
  }

  /// 一秒窗口的量測。have_interval＝這一秒有「連續兩張都是新畫面」的間隔可看（事件驅動擷取永遠沒有）。
  struct window_t {
    double avg_cost_ms = 0.0;
    double avg_interval_ms = 0.0;
    bool have_interval = false;
    double budget_ms = 16.6667;
  };

  struct verdict_t {
    bool cost_over = false;  ///< 向量工作本身超過預算的 40%
    bool source_slow = false;  ///< 新畫面之間的間隔超過預算的 1.25 倍（來源慢，不是向量的錯）
  };

  inline verdict_t classify(const window_t &w) noexcept {
    verdict_t v;
    v.cost_over = w.avg_cost_ms > k_cost_ratio * w.budget_ms;
    v.source_slow = w.have_interval && w.avg_interval_ms > k_interval_ratio * w.budget_ms;
    return v;
  }

  enum class action_e {
    none,
    coarsen,  ///< 內顯：成本超標，先加粗一級格子（§FLAT-FRUC-SRV-IGPU）
    disable,  ///< 連續 15 秒成本超標：停用，呼叫端接著呼叫 on_disable() 拿等待秒數
  };

  /// 平面估計器每秒一個窗口的狀態機（Windows flat_fruc_mv.cpp 與 Linux flat_fruc_mv_vk.cpp 共用）。
  struct flat_monitor_t {
    int warm_secs = 0;
    int cost_bad_secs = 0;  ///< 連續成本超標的秒數（停用只看這個）
    int severe_secs = 0;  ///< 連續「成本超過整幀預算」的秒數（§FRUC-SRV-SEVERE）
    int source_slow_secs = 0;  ///< 連續來源慢的秒數（只記錄）
    int good_secs = 0;
    int retries = 0;  ///< 已停用幾次（退避的級數）；穩定 60 秒才歸零
    bool last_severe = false;  ///< 最近一次停用是嚴重超標觸發的（§FRUC-SRV-HOPELESS：決定等多久、重試怎麼量）
    bool probing = false;  ///< 嚴重停用後的重試中：暖機與判定都縮短，量不過就馬上再停

    struct step_t {
      action_e action = action_e::none;
      verdict_t verdict {};
      bool warm = false;
      bool log_cost = false;  ///< 該印「成本超標 N 秒」那一行（第 1 秒與每 5 秒）
      bool log_source = false;  ///< 該印「來源慢 N 秒」那一行（第 1 秒與每 5 秒）
      bool stable_reset = false;  ///< 這一秒把退避歸零了（印「穩定 60 秒」）
      bool severe = false;  ///< 這次停用是「成本超過整幀預算 3 秒」觸發的（§FRUC-SRV-SEVERE）
    };

    step_t on_window(const window_t &w, bool can_coarsen) noexcept {
      step_t s;
      s.verdict = classify(w);
      ++warm_secs;
      s.warm = warm_secs > (probing ? k_probe_warm_secs : k_warm_secs);
      const bool severe_now = w.avg_cost_ms > k_severe_ratio * w.budget_ms;
      if (s.warm && s.verdict.source_slow) {
        ++source_slow_secs;
        s.log_source = source_slow_secs == 1 || source_slow_secs % 5 == 0;
      } else {
        source_slow_secs = 0;
      }
      const bool counts = s.warm && (s.verdict.cost_over || (k_source_slow_disables && s.verdict.source_slow));
      if (counts) {
        // 內顯先加粗再觀察；只有「成本」超標才加粗，單純來源慢加粗沒有幫助。
        // §FRUC-SRV-HOPELESS：成本已經超過整幀預算時加粗救不回來（要降到四成以下），不加粗、直接往下數
        if (s.verdict.cost_over && can_coarsen && !severe_now) {
          s.action = action_e::coarsen;
          cost_bad_secs = 0;
          severe_secs = 0;
          warm_secs = 0;
          return s;
        }
        ++cost_bad_secs;
        good_secs = 0;
        if (severe_now) {
          ++severe_secs;
        } else {
          severe_secs = 0;
        }
        s.severe = severe_secs >= (probing ? k_probe_severe_secs : k_severe_secs_to_disable);
        s.log_cost = cost_bad_secs == 1 || cost_bad_secs % 5 == 0 || s.severe;
        if (cost_bad_secs >= k_bad_secs_to_disable || s.severe) {
          s.action = action_e::disable;
          last_severe = s.severe;
        }
        return s;
      }
      ++good_secs;
      cost_bad_secs = 0;
      severe_secs = 0;
      if (good_secs >= k_stable_secs_to_reset && retries > 0) {
        retries = 0;
        last_severe = false;
        probing = false;
        s.stable_reset = true;
      }
      return s;
    }

    /// 停用：退避加一級，回傳這次要等幾秒（60／180／300；嚴重超標是 300／900／1800）。
    double on_disable() noexcept {
      ++retries;
      return retry_cooldown_secs(retries, last_severe);
    }

    /// 場次開始時接上行程記住的結果（session_memory）：退避級數延續，嚴重的話第一次量測用縮短的規則。
    void restore(int retries_before, bool severe) noexcept {
      retries = retries_before;
      last_severe = severe;
      probing = severe;
    }

    /// 等待結束、重新量測：窗口與暖機重來，退避級數保留。
    void on_reenable() noexcept {
      warm_secs = cost_bad_secs = source_slow_secs = good_secs = severe_secs = 0;
      probing = last_severe;
    }

    /// 串流中改了幀率（預算變了）：舊幀率量到的秒數不算，重新暖機；退避級數保留。
    void on_rate_change() noexcept {
      warm_secs = cost_bad_secs = source_slow_secs = severe_secs = 0;
    }
  };

  /**
   * §FRUC-SRV-HOPELESS：行程裡記住「這個尺寸與幀率的向量工作被停用過」，下一場不必再從頭測一次。
   * 只放在記憶體（server 重啟就忘）；鍵不含顯卡型號——同一個行程裡擷取用的顯卡很少換，換了頂多多量一次。
   */
  struct memory_key_t {
    int width = 0;
    int height = 0;
    int fps = 0;
    bool integrated = false;

    bool operator<(const memory_key_t &o) const noexcept {
      return std::tie(width, height, fps, integrated) < std::tie(o.width, o.height, o.fps, o.integrated);
    }
  };

  struct memory_entry_t {
    int retries = 0;
    bool severe = false;
    std::chrono::steady_clock::time_point retry_at {};
    double gpu_ms = 0.0;  ///< 停用當時量到的值，場次一開始就停用時照樣回報給 client
    double cpu_ms = 0.0;
    double budget_ms = 0.0;
    int load_pct = 0;
  };

  struct memory_start_t {
    bool known = false;  ///< 有記住的結果
    bool start_off = false;  ///< 還在等待期：這一場從停用開始，到 entry.retry_at 才試
    memory_entry_t entry {};
  };

  /// 純邏輯（時間由呼叫端給）；多執行緒用 session_memory() 那一份加鎖的。
  struct memory_t {
    std::map<memory_key_t, memory_entry_t> items;

    void remember(const memory_key_t &k, const memory_entry_t &e) {
      items[k] = e;
    }

    void forget(const memory_key_t &k) {
      items.erase(k);
    }

    memory_start_t lookup(const memory_key_t &k, std::chrono::steady_clock::time_point now) {
      memory_start_t r;
      const auto it = items.find(k);
      if (it == items.end()) {
        // 同尺寸在比較低的幀率已經停用、還在等待期：幀率更高，每張的預算只會更少，一樣從停用開始。
        // 串流中改幀率要重建編碼器時（估計器是新的）靠這裡接上，不然剛停用就又打開。
        for (const auto &[key, e] : items) {
          if (key.width == k.width && key.height == k.height && key.integrated == k.integrated && key.fps < k.fps &&
              now < e.retry_at && (!r.known || r.entry.retry_at < e.retry_at)) {
            r.known = r.start_off = true;
            r.entry = e;
          }
        }
        return r;
      }
      if (std::chrono::duration<double>(now - it->second.retry_at).count() > k_memory_expire_secs) {
        items.erase(it);  // 早就可以重試、卻很久沒有場次：負載可能變了，從頭量
        return r;
      }
      r.known = true;
      r.entry = it->second;
      r.start_off = now < it->second.retry_at;
      return r;
    }
  };

  struct shared_memory_t {
    std::mutex mutex;
    memory_t memory;

    void remember(const memory_key_t &k, const memory_entry_t &e) {
      std::lock_guard<std::mutex> lk(mutex);
      memory.remember(k, e);
    }

    void forget(const memory_key_t &k) {
      std::lock_guard<std::mutex> lk(mutex);
      memory.forget(k);
    }

    memory_start_t lookup(const memory_key_t &k, std::chrono::steady_clock::time_point now) {
      std::lock_guard<std::mutex> lk(mutex);
      return memory.lookup(k, now);
    }
  };

  inline shared_memory_t &session_memory() {
    static shared_memory_t s;
    return s;
  }

  /// VR 估計器的退避級數（Linux vr_fruc_mv_vk.cpp；跟 Windows vr_fruc_mv.cpp 的 §REVIEW-1203 #44 同一條規則）。
  struct streak_t {
    using clock = std::chrono::steady_clock;

    int streak = 0;
    clock::time_point retry_tp {};  ///< 最近一次冷卻後重試的時間
    clock::time_point last_slow_tp {};  ///< 最近一張超出預算的時間

    void on_slow(clock::time_point now) noexcept {
      last_slow_tp = now;
    }

    /// 停用：回傳這次要等幾秒。
    double on_disable() noexcept {
      ++streak;
      return retry_cooldown_secs(streak);
    }

    void on_retry(clock::time_point now) noexcept {
      retry_tp = now;
    }

    /// 這一張不慢。從重試或最後一張慢幀起連續 15 秒不慢才歸零；回傳是否剛歸零。
    bool on_good(clock::time_point now) noexcept {
      if (streak > 0 && std::chrono::duration<double>(now - std::max(retry_tp, last_slow_tp)).count() > k_vr_streak_reset_secs) {
        streak = 0;
        return true;
      }
      return false;
    }
  };

}  // namespace fruc_srv_auto
