/**
 * @file src/platform/windows/nvprefs/undo_file.h
 * @brief Declarations for the nvidia undo file.
 */
#pragma once

// standard includes
#include <filesystem>

// local includes
#include "nvprefs_common.h"
#include "undo_data.h"

namespace nvprefs {

  class undo_file_t {
  public:
    static std::optional<undo_file_t> open_existing_file(const std::filesystem::path &file_path, bool &access_denied);

    static std::optional<undo_file_t> create_new_file(const std::filesystem::path &file_path);

    bool delete_file();

    // §REVIEW-1215 R013：讀不出來的 undo 檔改名成 <檔名>.bad 留作證據、讓出原檔名
    // （重試解析不會成功，留在原檔名只會擋住新的 undo 檔）。
    bool quarantine();

    bool write_undo_data(const undo_data_t &undo_data);

    std::optional<undo_data_t> read_undo_data();

  private:
    undo_file_t() = default;
    safe_handle file_handle;
    // §REVIEW-1215 R013：原子替換與重開檔案需要記住路徑（寫入失敗時保留原檔，不再靠刪檔重建）
    std::filesystem::path file_path;
  };

}  // namespace nvprefs
