/**
 * @file src/platform/linux/portable.h
 * @brief § LINUX-PORTABLE：可攜版的執行期資源目錄與 CA 憑證路徑。
 *
 * 只有 SUNSHINE_BUILD_PORTABLE 會編進來。一般 Linux／Windows 建置不要 include。
 * 單元測試會自己定義 SUNSHINE_ASSETS_DIR（可寫的暫存目錄），那種情況維持編譯期字串，
 * 不走這裡的執行期路徑。
 */
#pragma once

#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)

#include <string>
#include <string_view>

namespace platf {
  /// `<執行檔目錄>/../share/viplestream-server`。推不出來就是空字串。行程內只算一次。
  const std::string &portable_assets_dir();

  /// 依序找發行版的 CA 憑證，回傳第一個存在的一般檔。都沒有就是空字串。
  const std::string &ca_bundle_path();

  /// `curl` 是 CURL*。空路徑就不設 CURLOPT_CAINFO。
  void apply_portable_ca_info(void *curl);

  /// logging::init() 之後呼叫一次，把資源目錄與 CA 路徑寫進 log。
  void log_portable_paths();
}  // namespace platf

/// @param suffix 相對於資源目錄，有沒有開頭的 `/` 都可以。
inline std::string portable_asset(std::string_view suffix) {
  std::string path = platf::portable_assets_dir();
  // §REVIEW-1215 R008：資源目錄解析失敗時要回空路徑，否則會組出根目錄下的 /box.png 等錯誤路徑。
  if (path.empty()) {
    return {};
  }
  if (suffix.empty()) {
    return path;
  }
  if (!path.empty() && path.back() == '/') {
    path.pop_back();
  }
  if (suffix.front() != '/') {
    path.push_back('/');
  }
  path.append(suffix.data(), suffix.size());
  return path;
}

// 沒有編譯期 SUNSHINE_ASSETS_DIR 時，預設封面不能再跟字串字面值相接。
#if !defined(SUNSHINE_ASSETS_DIR)
#define VIPLE_PORTABLE_ASSETS 1
#define DEFAULT_APP_IMAGE_PATH portable_asset("/box.png")
#endif

#endif
