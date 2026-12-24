/**
 * @file src/media_share_ext.h
 * @brief 影片分享認得的影片副檔名（純邏輯，單元測試直接 include）。
 */
#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iterator>
#include <string>

namespace media_share::ext {

  // 清單與 media_share.cpp 的舊行為一致；.vob 是 MPEG-PS（DVD）影片。
  inline constexpr const char *k_video_exts[] = {
    ".mp4", ".m4v", ".mkv", ".webm", ".mov", ".avi", ".ts", ".m2ts", ".mts", ".flv", ".mpg", ".mpeg", ".vob"
  };

  inline std::string lower_ascii(std::string s) {
    for (auto &c : s) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
  }

  inline bool is_video_extension(std::string ext) {
    ext = lower_ascii(std::move(ext));
    return std::any_of(std::begin(k_video_exts), std::end(k_video_exts), [&](const char *e) {
      return ext == e;
    });
  }

  inline bool is_video_path(const std::filesystem::path &p) {
    return is_video_extension(p.extension().string());
  }

}  // namespace media_share::ext
