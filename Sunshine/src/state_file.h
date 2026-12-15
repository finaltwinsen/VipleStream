/**
 * @file src/state_file.h
 * @brief 配對清單與 Web UI 帳密檔（sunshine_state.json）的安全讀寫。
 *
 * 原本用 pt::write_json 直接截斷寫入，而且讀不懂舊檔就放棄：檔案只要壞一次（寫到一半被中止、磁碟滿、被別的程式改壞），
 * 所有裝置的配對全部失效，之後重新配對、改密碼也永遠存不進去，Web UI 還會退回「第一次設定」。
 * 這裡改成：
 *   - 寫入：先把新內容寫成 `<檔名>.bak`，再寫暫存檔、讀回驗證、一次改名換上主檔（§REVIEW-1215 R021：避免主檔換新後留下舊備份）。
 *   - 讀取：主檔**讀得到但內容壞了**時用 `.bak`。主檔不存在時不看 `.bak`（刪檔重設配對是使用者明確的動作）。
 *   - 主檔存在但**讀不到**（權限、被鎖住、磁碟錯誤）時內容可能是好的：可以先用 `.bak` 頂著，但呼叫端不可以覆寫主檔。
 *   - `.bak` 永遠是最後一次已知正常的內容（不是上一份）；更新不了就刪掉，所以已經取消配對的裝置不會因為還原而復活。
 *
 * 不依賴 boost 與 logging：純文字進、純文字出，內容是否有效由呼叫端的 valid 判斷，單元測試可以單獨編。
 */
#pragma once

// standard includes
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace state_file {
  /// 內容是不是有效的狀態檔（例如能不能解析成 JSON 物件）
  using validator_t = std::function<bool(const std::string &)>;

  enum class source_e {
    none,  ///< 沒有可用的內容
    main,  ///< 主檔
    backup  ///< 主檔壞了或讀不到，用 .bak
  };

  struct loaded_t {
    source_e from = source_e::none;
    bool existed = false;  ///< 主檔存在（可能是壞的）
    bool unreadable = false;  ///< 主檔存在但讀不到（權限、被鎖住、磁碟錯誤）。內容可能是好的，不可以覆寫它
    std::string text;
  };

  /// 「讀出、修改、寫回」整段都要持有：配對（nvhttp）與帳密（Web UI）寫的是同一個檔
  std::mutex &rmw_mutex();

  /// `<file>.bak`
  std::filesystem::path backup_path(const std::filesystem::path &file);

  /// 讀不到時會短暫重試（最多約 0.2 秒），避開防毒或備份程式暫時鎖住檔案
  loaded_t load(const std::filesystem::path &file, const validator_t &valid);

  /**
   * @brief 寫入 text，並把同樣的內容寫到 `.bak`。主檔原本的內容看不懂時，先另存成 `<file>.damaged`。
   * @param error 失敗時的原因（不含檔案內容）
   * @return 主檔寫成功就回 true；§REVIEW-1215 R021：`.bak` 寫不成且舊備份刪不掉時不覆寫主檔、回 false
   */
  bool store(const std::filesystem::path &file, std::string_view text, const validator_t &valid, std::string &error);

  /**
   * @brief 主檔剛讀成功（內容是 text）時呼叫：`.bak` 不存在或內容不同就補上。
   *
   * 從舊版升級上來的安裝沒有 `.bak`，不補的話要等下一次配對或改密碼才受保護；手動改過主檔時也要跟上。
   * @return `.bak` 已經相同，或補成功
   */
  bool ensure_backup(const std::filesystem::path &file, std::string_view text, const validator_t &valid, std::string &error);

  /// 存檔途中被中止會留下暫存檔（內容和主檔一樣敏感）。啟動時呼叫；一分鐘內的不動，別的行程可能正在寫
  void remove_leftovers(const std::filesystem::path &file);

#ifdef _WIN32
  /**
   * @brief §REVIEW-1204 U012#1：Windows 上新建的檔案拿不到既有檔的權限可沿用時（主檔還不存在、或讀不到它的 DACL），
   *        要帶的安全描述元。
   *
   * 參數是即將建立的檔案（暫存檔）路徑；回傳 self-relative 安全描述元的位元組，空的就沿用所在目錄的繼承權限（原本的行為）。
   * 這個模組不依賴平台層（單元測試要能單獨編），由 platform/windows/config_acl.cpp 在程式啟動時登記
   * config_acl::new_secret_file_sd；沒有登記時照舊繼承。
   */
  using new_file_sd_t = std::vector<unsigned char> (*)(const std::filesystem::path &file);

  /// 登記上面的提供者（nullptr＝取消）。可以在任何執行緒、程式啟動的靜態初始化期間呼叫。
  void set_new_file_sd(new_file_sd_t provider);
#endif
}  // namespace state_file
