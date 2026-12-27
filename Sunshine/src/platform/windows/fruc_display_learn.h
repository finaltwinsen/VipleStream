/**
 * @file src/platform/windows/fruc_display_learn.h
 * @brief §FRUC-HOSTHZ：記住每個遊戲在補幀場次裡顯示卡有沒有餘裕，決定下一場主機螢幕開一倍還是兩倍。規則在 src/fruc_display_rate.h。
 */
#pragma once

#include <string>
#include <thread>

namespace fruc_display_learn {
  /**
   * @brief 設定顯示器之前呼叫：這個遊戲＋尺寸＋幀率上次看起來有沒有餘裕。同時記住這一場是誰，給 watch_t 用。
   */
  bool begin(int app_id, int width, int height, int fps);

  /// 螢幕真的開到兩倍之後呼叫
  void raised();

  /**
   * @brief 一場補幀串流期間每 10 秒記一次顯示卡使用率，解構時更新結論並存檔。沒有先呼叫 begin() 就什麼都不做。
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
