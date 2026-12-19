/**
 * @file src/windows/settings_manager_revert.cpp
 * @brief Definitions for the methods for reverting settings in SettingsManager.
 */
// class header include
#include "display_device/windows/settings_manager.h"

// system includes
#include <algorithm>
#include <boost/scope/scope_exit.hpp>
#include <string>
#include <vector>

// local includes
#include "display_device/logging.h"
#include "display_device/windows/json.h"
#include "display_device/windows/settings_utils.h"

namespace display_device {
  namespace {
    /**
     * @brief Function that does nothing.
     */
    void noopFn() {
    }

    /**
     * VIPLE patch (§K.dd.revert.2，LD-012)：列出拓撲裡目前系統已經列舉不到的裝置。
     *
     * 存檔裡的拓撲指到已經拔掉的螢幕時（例：筆電闔蓋後只剩虛擬顯示器），setTopology 一定失敗，
     * 而且每次還原（啟動、開場、結束）都印兩筆 Error。先比對裝置清單，缺裝置就不呼叫。
     * 裝置清單取不到（空的）時不下判斷，照原本的流程走。
     */
    std::vector<std::string> findMissingDevices(const ActiveTopology &topology, const EnumeratedDeviceList &available_devices) {
      std::vector<std::string> missing;
      if (available_devices.empty()) {
        return missing;
      }

      for (const auto &group : topology) {
        for (const auto &device_id : group) {
          const bool is_available {std::ranges::any_of(available_devices, [&device_id](const auto &dev) {
            return dev.m_device_id == device_id;
          })};
          if (!is_available) {
            missing.push_back(device_id);
          }
        }
      }
      return missing;
    }

    /**
     * VIPLE patch (§K.dd.revert.2)：把裝置 id 串成一行，給 log 用。
     */
    std::string joinDeviceIds(const std::vector<std::string> &device_ids) {
      std::string joined;
      for (const auto &device_id : device_ids) {
        if (!joined.empty()) {
          joined += ", ";
        }
        joined += device_id;
      }
      return joined;
    }
  }  // namespace

  SettingsManager::RevertResult SettingsManager::revertSettings() {
    const auto &cached_state {m_persistence_state->getState()};
    if (!cached_state) {
      return RevertResult::Ok;
    }

    const auto api_access {m_dd_api->isApiAccessAvailable()};
    DD_LOG(info) << "Trying to revert applied display device settings. API is available: " << toJson(api_access);

    if (!api_access) {
      return RevertResult::ApiTemporarilyUnavailable;
    }

    const auto current_topology {m_dd_api->getCurrentTopology()};
    if (!m_dd_api->isTopologyValid(current_topology)) {
      DD_LOG(error) << "Retrieved current topology is invalid:\n"
                    << toJson(current_topology);
      return RevertResult::TopologyIsInvalid;
    }

    bool system_settings_touched {false};
    boost::scope::scope_exit hdr_blank_always_executed_guard {[this, &system_settings_touched]() {
      if (system_settings_touched) {
        win_utils::blankHdrStates(*m_dd_api, m_workarounds.m_hdr_blank_delay);
      }
    }};
    boost::scope::scope_exit topology_prep_guard {[this, &current_topology, &system_settings_touched]() {
      auto topology_to_restore {win_utils::createFullExtendedTopology(*m_dd_api)};
      if (!m_dd_api->isTopologyValid(topology_to_restore)) {
        topology_to_restore = current_topology;
      }

      const bool is_topology_the_same {m_dd_api->isTopologyTheSame(current_topology, topology_to_restore)};
      system_settings_touched = system_settings_touched || !is_topology_the_same;
      if (!is_topology_the_same && !m_dd_api->setTopology(topology_to_restore)) {
        DD_LOG(error) << "failed to revert topology in revertSettings topology guard! Used the following topology:\n"
                      << toJson(topology_to_restore);
      }
    }};

    // We can revert the modified setting independently before playing around with initial topology.
    bool switched_to_modified_topology {false};
    if (const auto result = revertModifiedSettings(current_topology, system_settings_touched, &switched_to_modified_topology); result != RevertResult::Ok) {
      // Error already logged
      return result;
    }

    if (!m_dd_api->isTopologyValid(cached_state->m_initial.m_topology)) {
      DD_LOG(error) << "Trying to revert to an invalid initial topology:\n"
                    << toJson(cached_state->m_initial.m_topology);
      return RevertResult::TopologyIsInvalid;
    }

    const bool is_topology_the_same {m_dd_api->isTopologyTheSame(current_topology, cached_state->m_initial.m_topology)};
    const bool need_to_switch_topology {!is_topology_the_same || switched_to_modified_topology};
    system_settings_touched = system_settings_touched || !is_topology_the_same;
    if (need_to_switch_topology) {
      // VIPLE patch (§K.dd.revert.2，LD-012)：初始拓撲裡有裝置已經不在系統上時，setTopology 注定失敗。
      // 不呼叫、只印一行，存檔照留；回傳值跟原本失敗時一樣，上層仍會在裝置清單變動時重試。
      // 檢查放在 system_settings_touched 指派之後，失敗路徑的 HDR blank 行為跟原本一致。
      const auto missing_devices {findMissingDevices(cached_state->m_initial.m_topology, m_dd_api->enumAvailableDevices())};
      if (!missing_devices.empty()) {
        DD_LOG(warning) << "[VIPLE-DD] revert: saved initial topology " << toJson(cached_state->m_initial.m_topology, JSON_COMPACT)
                        << " refers to device(s) that are not present now: " << joinDeviceIds(missing_devices)
                        << " - not switching; the saved state is kept and the revert is retried when the device list changes "
                           "(reset the display device persistence to discard it)";
        return RevertResult::SwitchingTopologyFailed;
      }
    }
    if (need_to_switch_topology && !m_dd_api->setTopology(cached_state->m_initial.m_topology)) {
      DD_LOG(error) << "Failed to change topology to:\n"
                    << toJson(cached_state->m_initial.m_topology);
      return RevertResult::SwitchingTopologyFailed;
    }

    if (!m_persistence_state->persistState(std::nullopt)) {
      DD_LOG(error) << "Failed to save reverted settings! Undoing initial topology changes...";
      return RevertResult::PersistenceSaveFailed;
    }

    if (m_audio_context_api->isCaptured()) {
      m_audio_context_api->release();
    }

    // Disable guards
    topology_prep_guard.set_active(false);
    return RevertResult::Ok;
  }

  SettingsManager::RevertResult SettingsManager::revertModifiedSettings(const ActiveTopology &current_topology, bool &system_settings_touched, bool *switched_topology) {
    const auto &cached_state {m_persistence_state->getState()};
    if (!cached_state || !cached_state->m_modified.hasModifications()) {
      return RevertResult::Ok;
    }

    if (!m_dd_api->isTopologyValid(cached_state->m_modified.m_topology)) {
      DD_LOG(error) << "Trying to revert modified settings using invalid topology:\n"
                    << toJson(cached_state->m_modified.m_topology);
      return RevertResult::TopologyIsInvalid;
    }

    const bool is_topology_the_same {m_dd_api->isTopologyTheSame(current_topology, cached_state->m_modified.m_topology)};
    system_settings_touched = !is_topology_the_same;
    if (!is_topology_the_same) {
      // VIPLE patch (§K.dd.revert.2，LD-012)：跟初始拓撲同一個檢查，這裡是串流時用的那份拓撲。
      const auto missing_devices {findMissingDevices(cached_state->m_modified.m_topology, m_dd_api->enumAvailableDevices())};
      if (!missing_devices.empty()) {
        DD_LOG(warning) << "[VIPLE-DD] revert: saved modified topology " << toJson(cached_state->m_modified.m_topology, JSON_COMPACT)
                        << " refers to device(s) that are not present now: " << joinDeviceIds(missing_devices)
                        << " - not switching; the saved state is kept and the revert is retried when the device list changes "
                           "(reset the display device persistence to discard it)";
        return RevertResult::SwitchingTopologyFailed;
      }
    }
    if (!is_topology_the_same && !m_dd_api->setTopology(cached_state->m_modified.m_topology)) {
      DD_LOG(error) << "Failed to change topology to:\n"
                    << toJson(cached_state->m_modified.m_topology);
      return RevertResult::SwitchingTopologyFailed;
    }
    if (switched_topology) {
      *switched_topology = !is_topology_the_same;
    }

    DdGuardFn hdr_guard_fn {noopFn};
    boost::scope::scope_exit<DdGuardFn &> hdr_guard {hdr_guard_fn};
    if (!cached_state->m_modified.m_original_hdr_states.empty()) {
      const auto current_states {m_dd_api->getCurrentHdrStates(win_utils::flattenTopology(cached_state->m_modified.m_topology))};
      if (current_states != cached_state->m_modified.m_original_hdr_states) {
        system_settings_touched = true;

        DD_LOG(info) << "Trying to change back the HDR states to:\n"
                     << toJson(cached_state->m_modified.m_original_hdr_states);
        if (!m_dd_api->setHdrStates(cached_state->m_modified.m_original_hdr_states)) {
          // Error already logged
          return RevertResult::RevertingHdrStatesFailed;
        }

        hdr_guard_fn = win_utils::hdrStateGuardFn(*m_dd_api, current_states);
      }
    }

    DdGuardFn mode_guard_fn {noopFn};
    boost::scope::scope_exit<DdGuardFn &> mode_guard {mode_guard_fn};
    if (!cached_state->m_modified.m_original_modes.empty()) {
      const auto current_modes {m_dd_api->getCurrentDisplayModes(win_utils::flattenTopology(cached_state->m_modified.m_topology))};
      if (current_modes != cached_state->m_modified.m_original_modes) {
        DD_LOG(info) << "Trying to change back the display modes to:\n"
                     << toJson(cached_state->m_modified.m_original_modes);
        if (!m_dd_api->setDisplayModes(cached_state->m_modified.m_original_modes)) {
          system_settings_touched = true;
          // Error already logged
          return RevertResult::RevertingDisplayModesFailed;
        }

        // It is possible that the display modes will not actually change even though the "current != new" condition is true.
        // This is because of some additional internal checks that determine whether the change is actually needed.
        // Therefore, we should check the current display modes after the fact!
        if (current_modes != m_dd_api->getCurrentDisplayModes(win_utils::flattenTopology(cached_state->m_modified.m_topology))) {
          system_settings_touched = true;
          mode_guard_fn = win_utils::modeGuardFn(*m_dd_api, current_modes);
        }
      }
    }

    DdGuardFn primary_guard_fn {noopFn};
    boost::scope::scope_exit<DdGuardFn &> primary_guard {primary_guard_fn};
    if (!cached_state->m_modified.m_original_primary_device.empty()) {
      const auto current_primary_device {win_utils::getPrimaryDevice(*m_dd_api, cached_state->m_modified.m_topology)};
      if (current_primary_device != cached_state->m_modified.m_original_primary_device) {
        // VIPLE patch (§K.dd.revert.1): 在 setAsPrimary 之前先確認原 primary device
        // 還在 active topology 內。若 user 在 stream 期間手動 disable 該 monitor
        // (Windows 顯示設定), device 會從 active enumeration 消失但 cached_state
        // 還記得舊 GUID. 直接 setAsPrimary 到 ghost device 會讓 Windows display
        // API 卡死, 連帶把 server 整個 web/RTSP listener thread group 拖死
        // (process 不 crash 但 47984/47989/47990 全部 stop listening, log 停寫).
        //
        // 改成: enum available devices, 若原 primary 已不在 → log warning + skip
        // 這步驟, 繼續其他 revert. 上層收到 Ok 就好, 不需要區分 "primary 真的
        // restore 回去" vs "primary 因 device 不在而 skip", 因為 Sunshine 主流程
        // 不會根據 RevertingPrimaryDeviceFailed 做 retry / 額外動作.
        //
        // 觀察根據: 2026-05-19 22:33:42 + 23:54:38 兩次 VipleStream-Server log
        // 在 "Trying to change back the original primary device to {GUID}" 之後
        // 完全停寫, 確認卡死點在 setAsPrimary call.
        const auto available_devices {m_dd_api->enumAvailableDevices()};
        const bool original_still_available {std::ranges::any_of(available_devices, [&](const auto &dev) {
          return dev.m_device_id == cached_state->m_modified.m_original_primary_device;
        })};

        if (!original_still_available) {
          DD_LOG(warning) << "Original primary device " << toJson(cached_state->m_modified.m_original_primary_device)
                          << " is no longer available in the system (likely manually disabled by user during stream); "
                          << "skipping primary device revert to avoid Windows API hang.";
          // Fall through — 不呼叫 setAsPrimary, primary_guard_fn 保持 noopFn
          // (沒實際改動所以沒東西要 guard).
        } else {
          system_settings_touched = true;

          DD_LOG(info) << "Trying to change back the original primary device to: " << toJson(cached_state->m_modified.m_original_primary_device);
          if (!m_dd_api->setAsPrimary(cached_state->m_modified.m_original_primary_device)) {
            // Error already logged
            return RevertResult::RevertingPrimaryDeviceFailed;
          }

          primary_guard_fn = win_utils::primaryGuardFn(*m_dd_api, current_primary_device);
        }
      }
    }

    auto cleared_data {*cached_state};
    cleared_data.m_modified = {cleared_data.m_modified.m_topology};
    if (!m_persistence_state->persistState(cleared_data)) {
      DD_LOG(error) << "Failed to save reverted settings! Undoing changes to modified topology...";
      return RevertResult::PersistenceSaveFailed;
    }

    // Disable guards
    hdr_guard.set_active(false);
    mode_guard.set_active(false);
    primary_guard.set_active(false);
    return RevertResult::Ok;
  }
}  // namespace display_device
