/**
 * @file src/browser_stream.h
 * @brief §BROWSER：瀏覽器串流的 server 端（docs/specs/browser_streaming.md 第 3 節）。
 *
 * server 不自己處理瀏覽器的連線：另外開一個閘道行程（viplestream-browser）當作 loopback 上的一般 client。
 * 網路來的 HTTP／WebRTC 資料都在那個行程裡解析，它當掉不會帶走 server 與其他場次。
 * 這裡負責：開關、啟動與監看閘道、它在 HTTP 埠的身分 token、配對碼與已配對瀏覽器的清單。
 *
 * browser_stream = disabled（預設）時不建執行緒、不建目錄、不開行程。
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "platform/common.h"

namespace browser_stream {
  /**
   * @brief server 模式啟動時呼叫一次；設定是啟用就開始監看閘道。
   * @return 解構時停掉閘道（先請它自己結束，逾時才強制）並等監看執行緒結束。
   */
  std::unique_ptr<platf::deinit_t> start();

  /**
   * @brief nvhttp 的 HTTP 埠開始接受連線時呼叫（可以早於 start()）。在這之前不啟動閘道。
   *
   * 閘道每個請求都把 token 送到 127.0.0.1 的這個埠。埠還沒綁好時，先占住它的別支程式會收到 token，
   * 再把埠讓出來就能拿著 token 打我們。
   */
  void server_listening();

  struct status_t {
    bool enabled = false;
    /// disabled｜starting｜running｜restarting｜config_error｜missing｜bind_address｜unsupported
    std::string state;
    int port = 0;
    std::string public_url;  ///< browser_public_url；沒設或不合規就是空的
    bool public_url_invalid = false;
  };

  status_t status();

  /**
   * @brief 開關：寫回 sunshine.conf 的 browser_stream 並立刻生效，不必重啟 server。
   * @return 寫檔失敗回 false，這時執行中的狀態也不變。
   */
  bool set_enabled(bool enabled);

  struct pair_code_t {
    std::string code;  ///< 8 位數字，只在這裡出現一次；檔案裡只有加鹽的雜湊，不可以寫進 log
    std::int64_t expires_unix = 0;
    int ttl_s = 0;
  };

  /// 產生新的配對碼（舊的立刻作廢）。寫不進設定目錄時回空，原因在 reason（不含路徑）
  std::optional<pair_code_t> create_pair_code(std::string &reason);

  // ── 驗證器 App（TOTP，規則見 browser_otp.h）────────────────────────────────

  /// off｜on｜locked（錯太多次而鎖住，或檔案讀不出來）。不是 off 時，已配對的瀏覽器每次使用都要輸入 6 位數
  std::string_view otp_state();

  struct otp_setup_t {
    std::string secret;  ///< base32。和 uri 都只在這裡出現一次，不可以寫進 log
    std::string uri;  ///< otpauth://，給 App 掃
  };

  /// 產生新的密鑰，等使用者確認；確認之前原本的照常有效。失敗時回空，原因在 reason
  std::optional<otp_setup_t> otp_begin(std::string &reason);

  enum class otp_confirm_e {
    ok,
    wrong,
    expired,
    failed  ///< 存不了檔
  };

  otp_confirm_e otp_confirm(std::string_view code);
  /// 放棄還沒確認的密鑰
  void otp_cancel();
  /// 停用並刪掉密鑰
  bool otp_disable();
  /// 錯太多次而鎖住之後解鎖，密鑰不變
  bool otp_reopen();
  /// 閘道送來的 6 位數對不對。對的話這一組就用掉了
  bool otp_verify(std::string_view code);

  struct device_t {
    std::string id;
    std::string name;
    std::int64_t created = 0;
    std::int64_t last_seen = 0;
  };

  std::vector<device_t> devices();

  enum class revoke_e {
    ok,
    not_found,
    failed
  };

  /// 刪掉裝置檔。閘道每 5 秒檢查一次，連線中的瀏覽器最慢那時候斷線
  revoke_e revoke_device(std::string_view id);

  /**
   * @brief HTTP 請求帶的 X-Viple-Browser 是不是目前這個閘道的 token（常數時間比較）。
   * token 每次啟動閘道都重新產生，閘道沒在跑的時候永遠是 false。
   */
  bool token_matches(std::string_view provided);
}  // namespace browser_stream
