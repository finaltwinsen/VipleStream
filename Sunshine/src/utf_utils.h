/**
 * @file src/utf_utils.h
 * @brief 跨平台錯誤訊息轉 UTF-8 工具（§LOG-ERRMSG-UTF8）。
 * @details 不可在此標頭引入 <windows.h>，平台轉碼實作放在 utf_utils.cpp。
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <system_error>

// boost 的錯誤碼只做前置宣告：這個標頭的純邏輯要能在沒有 boost 的獨立測試環境編過，用到的呼叫端自己本來就有 include
namespace boost {
  namespace system {
    class error_code;
  }
}  // namespace boost

namespace utf_utils {
  /**
   * @brief 檢查位元組序列是否為合法 UTF-8（嚴格依 RFC 3629）。
   */
  bool is_valid_utf8(std::string_view s) noexcept;

  /**
   * @brief 去掉字串尾端的 ASCII 空白與換行（space、tab、CR、LF、VT、FF）。
   */
  std::string_view trim_trailing_ws(std::string_view s) noexcept;

  /**
   * @brief 丟棄非法的 UTF-8 位元組序列，保留合法區段，確保結果一定是合法 UTF-8。
   */
  std::string strip_invalid_utf8(std::string_view s) noexcept;

  /// 將系統字碼頁文字轉成 UTF-8 的函式指標；回傳 std::nullopt 代表轉換失敗。
  using acp_convert_fn = std::optional<std::string> (*)(std::string_view);

  /**
   * @brief 將錯誤碼組合成固定格式 `<類別>:<數值> <UTF-8 訊息>`（供純函式測試注入轉碼器）。
   * @details 已是合法 UTF-8 時不重複轉碼；轉換失敗或訊息為空時只回傳 `<類別>:<數值>`。
   */
  std::string format_errmsg(std::string_view category, int value, std::string_view raw_message, acp_convert_fn convert_acp = nullptr) noexcept;

  /**
   * @brief 將可能為系統字碼頁的字串轉成 UTF-8（供純函式測試注入轉碼器）。
   * @details 已是合法 UTF-8 時原樣回傳（僅去尾端空白）；轉換失敗時丟棄非法位元組以保住合法 UTF-8。
   */
  std::string acp_to_utf8_with(std::string_view s, acp_convert_fn convert_acp) noexcept;

  /**
   * @brief 格式化 std::error_code 為 `<類別>:<數值> <UTF-8 訊息>`，不丟例外。
   */
  std::string errmsg(const std::error_code &ec) noexcept;

  /**
   * @brief 格式化 boost::system::error_code 為 `<類別>:<數值> <UTF-8 訊息>`，不丟例外。
   */
  std::string errmsg(const boost::system::error_code &ec) noexcept;

  /**
   * @brief 將例外 what() 等可能帶系統字碼頁文字的字串轉成 UTF-8，不丟例外。
   */
  std::string acp_to_utf8(std::string_view s) noexcept;
}  // namespace utf_utils
