/**
 * @file src/platform/linux/kwin_vdisplay_logic.h
 * @brief §LINUX-VDISP：KWin 虛擬螢幕的純邏輯（解析 kscreen-doctor -j、標記檔、恢復決策、模式核對、輸入座標外框）。
 *
 * 這裡不碰 Wayland、不開子行程、不寫 log，單元測試（tests/linux_vdisplay）直接連這個檔。
 * 實際的建立／關閉／子行程在 kwin_vdisplay.cpp。
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "src/fruc_display_rate.h"

namespace kwin_vdisplay::logic {

  /// 虛擬螢幕的固定名稱。KWin 依名稱記住它的設定（模式、位置），每種解析度用同一個名字，紀錄不會一直長。
  inline constexpr std::string_view k_virtual_name = "VipleStream";
  /// KWin 建出來的輸出名稱是 "Virtual-" + 名稱
  inline constexpr std::string_view k_virtual_prefix = "Virtual-";

  std::string virtual_output_name();

  struct mode_t {
    std::string id;
    int width = 0;
    int height = 0;
    double hz = 0.0;
  };

  struct output_t {
    int id = 0;
    std::string name;
    bool enabled = false;
    bool connected = false;
    std::string mode_id;  ///< currentModeId
    int width = 0;  ///< 目前模式的像素大小（停用時仍是上次的模式）
    int height = 0;
    double hz = 0.0;
    int x = 0;
    int y = 0;
    int priority = 0;  ///< 1＝主螢幕
    double scale = 1.0;
    std::vector<mode_t> modes;
  };

  bool is_virtual(const output_t &o);

  /// 解析 `kscreen-doctor -j` 的輸出。失敗回 nullopt，原因寫進 err。
  std::optional<std::vector<output_t>> parse_kscreen_json(std::string_view json, std::string *err = nullptr);

  const output_t *find_output(const std::vector<output_t> &outputs, std::string_view name);

  /// 實際更新率是否「等於」要求的更新率：差 0.5% 以內（CVT reduced 的 120 Hz 實際是 119.88）。
  bool refresh_matches(double actual, double requested);

  /// 在輸出的模式清單找 width×height、更新率最接近 hz（且 refresh_matches）的模式編號。
  std::optional<std::string> find_mode(const output_t &o, int width, int height, double hz);

  /// kscreen-doctor 的新增自訂模式參數：output.<name>.addCustomMode.<w>.<h>.<mHz>.reduced
  std::string custom_mode_arg(std::string_view output, int width, int height, double hz);

  // ---------------- 標記檔（關實體螢幕前的輸出設定） ----------------

  struct saved_output_t {
    std::string name;
    bool enabled = false;
    int width = 0;
    int height = 0;
    double hz = 0.0;
    int x = 0;
    int y = 0;
    int priority = 0;
    double scale = 1.0;
  };

  struct marker_t {
    int version = 1;
    long pid = 0;  ///< 寫標記檔的 server 行程
    std::int64_t created = 0;  ///< unix 秒
    std::vector<saved_output_t> outputs;  ///< 只記實體輸出（虛擬的不記）
  };

  /// 從目前的輸出清單做出標記內容（虛擬輸出不記）。
  marker_t snapshot(const std::vector<output_t> &outputs, long pid, std::int64_t now);

  std::string serialize_marker(const marker_t &m);
  std::optional<marker_t> parse_marker(std::string_view text, std::string *err = nullptr);

  /// 標記裡至少有一台實體螢幕原本是開的（沒有的話「恢復」沒有意義，也不該去關任何東西）。
  bool marker_has_enabled_output(const marker_t &m);

  /**
   * @brief 依標記恢復實體螢幕：比對目前狀態，回傳要交給 kscreen-doctor 的參數（空的＝已經是原樣）。
   *
   * 規則（安全優先）：
   *  - 只處理標記裡原本「開著」、而且現在還接著的實體輸出：沒開就 enable，模式、位置、主螢幕順位、縮放不同就改回。
   *  - 原本關著的輸出不碰（不會因為恢復而關掉任何螢幕）。
   *  - 模式用目前清單裡大小相同、更新率最接近的編號（KWin 在輸出增減時會重編模式編號，標記裡不存編號）。
   */
  std::vector<std::string> restore_args(const marker_t &m, const std::vector<output_t> &current);

  /// 給看門狗用的恢復參數（不看目前狀態、不含模式）：每台原本開著的實體輸出 enable＋位置＋順位。
  /// 重新開啟時 KWin 用那台輸出停用前的模式，所以不必帶模式（模式編號也會變）。
  std::vector<std::string> watchdog_args(const marker_t &m);

  /// 恢復完成了嗎（restore_args 為空，而且標記裡開著的實體輸出至少有一台現在是開的）。
  bool restored(const marker_t &m, const std::vector<output_t> &current);

  /// 串流期間只留虛擬螢幕：虛擬螢幕設為主螢幕、放到 0,0，其他開著的輸出全部停用。已經是這樣就回空的。
  std::vector<std::string> exclusive_args(const std::vector<output_t> &current, std::string_view vname);

  /// 只留虛擬螢幕的狀態成立了嗎（虛擬開著、其他全關）。
  bool exclusive_ok(const std::vector<output_t> &current, std::string_view vname);

  // ---------------- 輸入座標 ----------------

  struct geometry_t {
    int offset_x = 0;  ///< 虛擬螢幕相對桌面外框左上角的位置
    int offset_y = 0;
    int env_width = 0;  ///< 所有開著的輸出的外框（邏輯像素）
    int env_height = 0;
    int width = 0;  ///< 虛擬螢幕的像素大小
    int height = 0;
  };

  /// 依目前的輸出排列算 uinput 絕對座標要用的外框與位移（同 kmsgrab 的做法：位置＋桌面外框）。
  std::optional<geometry_t> virtual_geometry(const std::vector<output_t> &current, std::string_view vname);

  /**
   * @brief §LINUX-VDISP-ASYNC：背景建立好的虛擬螢幕和擷取端事先假設的版面（client 要的大小、它是唯一的螢幕、位置 0,0）一樣嗎。
   * 一樣就直接接上 PipeWire；不一樣（模式沒改成、實體螢幕沒關掉）要重建 display，讓編碼大小與 uinput 外框照實際值。
   */
  bool matches_assumed_layout(const geometry_t &geo, int width, int height);

  /// 要求的更新率（client 的 framerateX100 優先）。
  inline double requested_hz(int framerate, int framerate_x100) {
    if (framerate_x100 > 0) {
      return framerate_x100 / 100.0;
    }
    return framerate > 0 ? static_cast<double>(framerate) : 60.0;
  }

  /**
   * @brief §FPS-CHANGE-LINUX：建立虛擬螢幕用的更新率。
   * 主機協力補幀的場次中途會改幀率（三倍 40 ↔ 兩倍 60），虛擬螢幕的更新率改不了（重建要黑畫面好幾秒），
   * 擷取就被卡在開場的更新率。幀率低的協力補幀場次一開始就建成三倍，1/3 與 1/2 都整除得到。
   * 倍數的規則在 src/fruc_display_rate.h。兩倍的場次看 has_headroom（來自 fruc_display_learn：這個遊戲
   * 在一倍時顯示卡有沒有餘裕）決定要不要開兩倍；沒有或還不知道時維持一倍。
   */
  inline double display_hz(int framerate, int framerate_x100, bool server_assisted_fruc, bool triple = false, bool has_headroom = false) {
    const double hz = requested_hz(framerate, framerate_x100);
    return hz * fruc_display_rate::multiplier(hz, server_assisted_fruc, triple, has_headroom);
  }

}  // namespace kwin_vdisplay::logic
