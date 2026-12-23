/**
 * @file file_handler.cpp
 * @brief Definitions for file handling functions.
 */

// standard includes
#include <filesystem>
#include <fstream>

// local includes
#include "file_handler.h"
#include "logging.h"
#include "stream_read.h"

namespace file_handler {
  std::string get_parent_directory(const std::string &path) {
    // remove any trailing path separators
    std::string trimmed_path = path;
    while (!trimmed_path.empty() && trimmed_path.back() == '/') {
      trimmed_path.pop_back();
    }

    std::filesystem::path p(trimmed_path);
    return p.parent_path().string();
  }

  bool make_directory(const std::string &path) {
    // first, check if the directory already exists
    if (std::filesystem::exists(path)) {
      return true;
    }

    return std::filesystem::create_directories(path);
  }

  std::string read_file(const char *path, bool *read_error) {
    if (read_error) {
      *read_error = false;
    }
    if (!std::filesystem::exists(path)) {
      BOOST_LOG(debug) << "Missing file: " << path;
      return {};
    }

    std::ifstream in(path);
    auto text = stream_read::rest(in);
    if (in.bad()) {
      // §REVIEW-1223：半份內容比沒有更糟（設定檔會少掉後面的設定，存檔時就真的不見），一律當成沒讀到
      BOOST_LOG(error) << "Could not read all of " << path;
      if (read_error) {
        *read_error = true;
      }
      return {};
    }
    return text;
  }

  int write_file(const char *path, const std::string_view &contents) {
    std::ofstream out(path);

    if (!out.is_open()) {
      return -1;
    }

    out << contents;
    out.flush();
    // §REVIEW-1215 R002：磁碟滿或寫入失敗時要回傳 -1，呼叫端才不會把截斷的檔案當成功。
    if (!out.good()) {
      return -1;
    }

    return 0;
  }
}  // namespace file_handler
