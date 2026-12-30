/**
 * @file src/fruc_display_learn.h
 * @brief §FRUC-HOSTHZ：記住每個遊戲在補幀場次裡顯示卡有沒有餘裕，決定下一場主機螢幕開一倍還是兩倍。規則在 src/fruc_display_rate.h。
 */
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace fruc_display_learn {
  /// 一次顯示器設定對應的遊戲。設定是排程執行的，可能比串流晚完成，所以用共用物件，不靠「目前是誰」去猜。
  struct target_t {
    std::string key;
    bool raise = false;  ///< 這一場要不要開兩倍
    std::atomic<bool> raised {false};  ///< 真的套用成功了
  };

  /// 每次設定顯示器一開始呼叫：上一個遊戲不可以沿用（這一場可能不補幀、或顯示器不在而提早離開）
  void clear();

  /**
   * @brief 設定顯示器之前呼叫：這個遊戲＋尺寸＋幀率上次看起來有沒有餘裕。
   * @param resumed 接回還在跑的遊戲：沿用這次遊玩一開始的決定，斷線重連不可以讓螢幕換模式。
   */
  std::shared_ptr<target_t> begin(int app_id, int width, int height, int fps, bool resumed);

  /// 桌面（裡面會換不同的程式）：沒吃滿過就直接開兩倍；開著的時候顯示卡吃滿過，一陣子內不再開。
  std::shared_ptr<target_t> begin_desktop(int width, int height, int fps, bool resumed);

  /// 目前這一場的目標（還沒 begin() 或已 clear() 回 nullptr）。Linux 的虛擬螢幕建立時取用，不重新決定。
  std::shared_ptr<target_t> current();

  /// 模式表裡有、實際上設不上去：這個遊戲過一陣子再試
  void unavailable(const std::shared_ptr<target_t> &target);

  /**
   * @brief 一場補幀串流期間每 10 秒記一次顯示卡使用率，解構時更新結論並存檔。這次設定顯示器沒有走到 begin() 就什麼都不做。
   */
  class watch_t {
  public:
    explicit watch_t(bool enabled);
    ~watch_t() = default;  // jthread 自己要求停止並等執行緒結束
    watch_t(const watch_t &) = delete;
    watch_t &operator=(const watch_t &) = delete;

  private:
    std::jthread worker_;
  };
}  // namespace fruc_display_learn
