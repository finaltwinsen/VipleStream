/**
 * @file src/platform/windows/nvprefs/nvprefs_interface.cpp
 * @brief Definitions for nvidia preferences interface.
 */
// standard includes
#include <cassert>
#include <system_error>

// local includes
#include "driver_settings.h"
#include "nvprefs_interface.h"
#include "undo_file.h"

namespace {

  const auto sunshine_program_data_folder = "Sunshine";
  const auto nvprefs_undo_file_name = "nvprefs_undo.json";

}  // namespace

namespace nvprefs {

  struct nvprefs_interface::impl {
    bool loaded = false;
    driver_settings_t driver_settings;
    std::filesystem::path undo_folder_path;
    std::filesystem::path undo_file_path;
    std::optional<undo_data_t> undo_data;
    std::optional<undo_file_t> undo_file;
    bool undo_file_lost = false;  ///< §REVIEW-1103（B033-1）：寫入失敗後檔案已刪，下次 modify 要重建
  };

  nvprefs_interface::nvprefs_interface():
      pimpl(new impl()) {
  }

  nvprefs_interface::~nvprefs_interface() {
    if (owning_undo_file() && load()) {
      restore_global_profile();
    }
    unload();
  }

  bool nvprefs_interface::load() {
    if (!pimpl->loaded) {
      // Check %ProgramData% variable, need it for storing undo file
      wchar_t program_data_env[MAX_PATH];
      auto get_env_result = GetEnvironmentVariableW(L"ProgramData", program_data_env, MAX_PATH);
      if (get_env_result == 0 || get_env_result >= MAX_PATH) {
        error_message("Missing or malformed %ProgramData% environment variable");
        return false;
      }

      std::error_code ec;
      if (!std::filesystem::is_directory(program_data_env, ec) || ec) {
        error_message("Missing or malformed %ProgramData% environment variable directory");
        return false;
      }

      // Prepare undo file path variables
      pimpl->undo_folder_path = std::filesystem::path(program_data_env) / sunshine_program_data_folder;
      pimpl->undo_file_path = pimpl->undo_folder_path / nvprefs_undo_file_name;

      // Dynamically load nvapi library and load driver settings
      pimpl->loaded = pimpl->driver_settings.init();
    }

    return pimpl->loaded;
  }

  void nvprefs_interface::unload() {
    if (pimpl->loaded) {
      // Unload dynamically loaded nvapi library
      pimpl->driver_settings.destroy();
      pimpl->loaded = false;
    }
  }

  bool nvprefs_interface::restore_from_and_delete_undo_file_if_exists() {
    if (!pimpl->loaded) {
      return false;
    }

    // Check for undo file from previous improper termination
    bool access_denied = false;
    bool in_use = false;
    if (auto undo_file = undo_file_t::open_existing_file(pimpl->undo_file_path, access_denied, in_use)) {
      // Try to restore from the undo file
      info_message("Opened undo file from previous improper termination");
      auto undo_data = undo_file->read_undo_data();
      if (!undo_data) {
        // §REVIEW-1215 R013：壞檔（包含建立後還沒寫入就中斷留下的空檔）重試也讀不出來，留在原檔名只會讓之後
        // 永遠建不出新的 undo 檔。不刪除，改名成 .bad 留作證據後照「沒有 undo 檔」繼續。
        if (!undo_file->quarantine()) {
          error_message("Couldn't read undo file and couldn't move it aside");
          return false;
        }
        error_message("Couldn't read undo file - moved it aside as .bad");
        return true;
      }
      if (!pimpl->driver_settings.restore_global_profile_to_undo(*undo_data) || !pimpl->driver_settings.save_settings()) {
        // §REVIEW-1215 R013：還原或儲存失敗時不刪掉還原依據，但也不留在原檔名——驅動不接受檔案裡的值這類失敗
        // 每次重試都一樣，留著會讓之後永遠建不出新的 undo 檔。改名成 .bad 保住內容後照「沒有 undo 檔」繼續。
        if (!undo_file->quarantine()) {
          error_message("Failed to restore global profile settings from undo file, and couldn't move the file aside");
          return false;
        }
        error_message("Failed to restore global profile settings from undo file - moved it aside as .bad");
        return true;
      }
      info_message("Restored global profile settings from undo file - deleting the file");
      if (!undo_file->delete_file()) {
        error_message("Couldn't delete undo file");
        return false;
      }
    } else if (in_use) {
      // §LD-019：檔案被另一個行程開著，不是打不開的殘檔；open_existing_file 已記錄。
      // 仍回 false（沒有確認過檔案狀態），但不印「previous improper termination」那行 Error。
      // 三個呼叫點（main.cpp、entry_handler.cpp、misc.cpp）都不看回傳值，行為不變。
      return false;
    } else if (access_denied) {
      error_message("Couldn't open undo file from previous improper termination, or confirm that there's no such file");
      return false;
    }

    return true;
  }

  bool nvprefs_interface::modify_application_profile() {
    if (!pimpl->loaded) {
      return false;
    }

    // Modify and save sunshine.exe application profile settings, if needed
    bool modified = false;
    if (!pimpl->driver_settings.check_and_modify_application_profile(modified)) {
      error_message("Failed to modify application profile settings");
      return false;
    } else if (modified) {
      if (pimpl->driver_settings.save_settings()) {
        info_message("Modified application profile settings");
      } else {
        error_message("Couldn't save application profile settings");
        return false;
      }
    } else {
      info_message("No need to modify application profile settings");
    }

    return true;
  }

  bool nvprefs_interface::modify_global_profile() {
    if (!pimpl->loaded) {
      return false;
    }

    // Modify but not save global profile settings, if needed
    std::optional<undo_data_t> undo_data;
    if (!pimpl->driver_settings.check_and_modify_global_profile(undo_data)) {
      error_message("Couldn't modify global profile settings");
      return false;
    } else if (!undo_data) {
      info_message("No need to modify global profile settings");
      return true;
    }

    auto make_undo_and_commit = [&]() -> bool {
      // Create and lock undo file if it hasn't been done yet
      if (!pimpl->undo_file) {
        // §REVIEW-1215 R013：create_new_file 會自行建立只有 SYSTEM／Administrators 可寫的受保護目錄
        // Create undo file to handle improper termination of nvprefs.exe
        pimpl->undo_file = undo_file_t::create_new_file(pimpl->undo_file_path);
        if (!pimpl->undo_file) {
          error_message("Couldn't create undo file");
          return false;
        }
      } else if (pimpl->undo_file_lost) {
        // §REVIEW-1103（B033-1）：上次寫 undo 檔失敗、檔案已刪，重建一份（失敗就保留舊物件，結束時的還原仍可用）
        auto recreated = undo_file_t::create_new_file(pimpl->undo_file_path);
        if (!recreated) {
          error_message("Couldn't recreate undo file");
          return false;
        }
        pimpl->undo_file = std::move(recreated);
        pimpl->undo_file_lost = false;
      }

      assert(undo_data);
      undo_data_t merged = *undo_data;
      if (pimpl->undo_data) {
        // Merge undo data if settings has been modified externally since our last modification
        merged = *pimpl->undo_data;
        merged.merge(*undo_data);
      }

      // Write undo data to undo file
      if (!pimpl->undo_file->write_undo_data(merged)) {
        // §REVIEW-1215 R013：寫入失敗時保留既有 undo 檔與 handle，不再刪檔；下次 modify 可直接原地重試
        error_message("Couldn't write to undo file");
        return false;
      }
      pimpl->undo_data = std::move(merged);

      // Save global profile settings
      if (!pimpl->driver_settings.save_settings()) {
        error_message("Couldn't save global profile settings");
        return false;
      }

      return true;
    };

    if (!make_undo_and_commit()) {
      // Revert settings modifications
      pimpl->driver_settings.load_settings();
      return false;
    }

    return true;
  }

  bool nvprefs_interface::owning_undo_file() {
    return pimpl->undo_file.has_value();
  }

  bool nvprefs_interface::restore_global_profile() {
    if (!pimpl->loaded || !pimpl->undo_data || !pimpl->undo_file) {
      return false;
    }

    // Restore global profile settings with undo data
    if (pimpl->driver_settings.restore_global_profile_to_undo(*pimpl->undo_data) &&
        pimpl->driver_settings.save_settings()) {
      // Global profile settings successfully restored, can delete undo file
      if (!pimpl->undo_file->delete_file()) {
        error_message("Couldn't delete undo file");
        return false;
      }
      pimpl->undo_data = std::nullopt;
      pimpl->undo_file = std::nullopt;
    } else {
      error_message("Couldn't restore global profile settings");
      return false;
    }

    return true;
  }

}  // namespace nvprefs
