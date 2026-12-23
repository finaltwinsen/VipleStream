/**
 * @file src/stream_read.h
 * @brief §REVIEW-1223 R3-M1：把一個輸入串流剩下的內容讀完，讀取錯誤不丟例外。
 *
 * std::istreambuf_iterator 直接碰 filebuf，讀取錯誤（磁碟錯誤、路徑其實是資料夾）會讓例外一路往外丟，在背景執行緒裡就是整個
 * server 結束。istream::read 把同樣的例外轉成 badbit。
 */
#pragma once

#include <istream>
#include <string>

namespace stream_read {
  /// 回傳讀到的內容；要分辨「讀到一半出錯」就在之後看 in.bad()
  inline std::string rest(std::istream &in) {
    std::string text;
    char chunk[8192];
    while (in) {
      in.read(chunk, sizeof(chunk));
      text.append(chunk, static_cast<std::size_t>(in.gcount()));
    }
    return text;
  }
}  // namespace stream_read
