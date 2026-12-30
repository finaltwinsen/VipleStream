/**
 * @file util.h
 * @brief 共用小工具：時間、十六進位、雜湊、常數時間比較、檔案讀寫。
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gw {
  using bytes_t = std::vector<uint8_t>;
  using shared_bytes_t = std::shared_ptr<const bytes_t>;

  /// 單調時鐘毫秒（行程啟動時為 0 起算，放得進 u32 約 49 天；協定裡的 sendMs／ptsMs 都用它）
  uint64_t now_ms();
  /// 系統時間秒（配對碼到期、裝置建立時間）
  int64_t unix_seconds();

  std::string to_hex(std::span<const uint8_t> data);
  std::string base64_encode(std::span<const uint8_t> data);  ///< 標準 base64（含補齊）
  std::optional<bytes_t> from_hex(std::string_view hex);
  bool is_hex(std::string_view s, size_t exact_length);

  bytes_t random_bytes(size_t n);  ///< 失敗會丟例外：亂數拿不到時寧可不配對
  std::string random_hex(size_t n_bytes);

  bytes_t sha256(std::string_view data);
  std::string sha256_hex(std::string_view data);

  /// 長度不同直接回 false（長度本身不是秘密），長度相同時比較時間固定
  bool ct_equal(std::string_view a, std::string_view b);

  std::filesystem::path path_from_utf8(std::string_view utf8);

  /// 超過 max_size 或讀不到回 nullopt
  std::optional<std::string> read_file(const std::filesystem::path &path, size_t max_size);
  /// 先寫暫存檔再改名，讀的那一方不會看到寫一半的內容。Linux 上權限設 0600。
  bool write_file_atomic(const std::filesystem::path &path, std::string_view content);
  /// 只寫已經存在的檔，從頭蓋過去；檔案不在就回 false，絕不建立
  bool overwrite_existing(const std::filesystem::path &path, std::string_view content);

  bool valid_utf8(std::string_view s);
  /// 裝置名稱：去掉控制字元、截到 max_chars 個字元；空的或不是 UTF-8 時回 fallback
  std::string clean_name(std::string_view s, size_t max_chars, std::string_view fallback);
  size_t utf8_length(std::string_view s);
  /// 頁面自己回報的一行紀錄：只留英數與少數標點、截短。斜線不留，就算頁面有錯也不會把網址寫進 log
  std::string clean_note(std::string_view s);
}  // namespace gw
