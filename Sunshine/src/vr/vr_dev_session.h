/**
 * @file src/vr/vr_dev_session.h
 * @brief §VR-DEV-NOLEARN（2026-12-19）：開發用無人場次不寫進 host 學到的姿態預測時間。
 *
 * host 在行程記憶體裡記兩份「學到的姿態預測時間」，下一場直接拿來當起點：
 *   - SteamVR 路徑：vr_predict.cpp 的 g_learned（SecondsFromVsyncToPhotons，依 host 週期與顯示週期分開存），
 *     以及「SteamVR 採不採用中途改值」的判斷（g_runtime、g_not_honored_streak）；
 *   - 我們的 OpenXR runtime 路徑：vr_runtime_lead.h 的 tracker_t::learned_（姿態時間提前量，依顯示週期與分頻分開存）。
 * 兩者都由 client 每秒回報的姿態落後（CLIENT_TIMING 的 poseLagP50）推出來。開發用的無人場次（真頭盔上換成合成頭部姿態、
 * puppet 腳本、注入抖動或上行空檔……）量到的落後不代表有人戴著玩的情況，寫進去之後，下一場真人配戴的起點就是錯的，
 * 以前只能重啟 server 清掉。
 *
 * 做法：client 在 /launch 帶選填的 `vrDev=<十進位遮罩>`，說明這一場開了哪些開發用的姿態／時序替代（位元見下）。
 * 遮罩不是 0 的場次照常使用既有的學到值、場次內照常調整，只是不寫回（也不改 SteamVR 採不採用的判斷）。
 * 相容性：舊 server 的 /launch 解析是逐鍵查詢，不認得的鍵直接略過（vr_session.cpp 的 parse_launch_params），所以新 client
 * 對舊 server 照常串流、照舊學；舊 client 不帶這個鍵＝0，新 server 照舊學。值看不懂時不回 400，當成「不明的開發旗標」（不寫回）。
 *
 * 位元與 moonlight-qt/app/streaming/vr/vrdevsession.h 相同，兩邊要一起改。純標頭，單元測試：tests/unit/test_vr_dev_session.cpp。
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace vr::dev_session {

  constexpr uint32_t k_emulate = 1u << 0;  ///< --vr-emulate：沒有 XR runtime，頭與手都是合成姿態
  constexpr uint32_t k_synthetic_hmd = 1u << 1;  ///< --vr-synthetic-hmd：真頭盔，頭部姿態換成合成動作
  constexpr uint32_t k_puppet = 1u << 2;  ///< --vr-puppet：頭與手照文字檔動（無人操作選單）
  constexpr uint32_t k_synthetic_hands = 1u << 3;  ///< --vr-synthetic-hands：手換成合成揮動（給無人場次）
  constexpr uint32_t k_synthetic_toss = 1u << 4;  ///< --vr-synthetic-toss：左手合成拋球
  constexpr uint32_t k_menu_at = 1u << 5;  ///< --vr-synthetic-menu-at：定時按 MENU（無人時關掉 SteamVR 主控台）
  constexpr uint32_t k_uplink_gap = 1u << 6;  ///< --vr-synthetic-uplink-gap：刻意把追蹤樣本壓住再一起送
  constexpr uint32_t k_test_jitter = 1u << 7;  ///< --vr-test-jitter：刻意注入影像到達抖動
  constexpr uint32_t k_uplink_replay = 1u << 8;  ///< --vr-synthetic-uplink-replay：照量到的外地線路外插序列抖動送出追蹤樣本
  constexpr uint32_t k_known_mask = (1u << 9) - 1u;
  constexpr uint32_t k_unparsed = 1u << 31;  ///< vrDev 有帶但看不懂：當成不明的開發旗標

  /// /launch 的 vrDev 值 → 遮罩。沒帶＝0；十進位 0～4294967295 照收（不認得的位元保留，之後的 client 多帶也不寫回）；
  /// 其他（空字串、負號、非數字、超出 32 位元）＝k_unparsed。永遠不讓 /launch 失敗：這只是開發用的提示。
  inline uint32_t parse_mask(const std::optional<std::string_view> &value) {
    if (!value) {
      return 0;
    }
    const std::string_view v = *value;
    if (v.empty() || v.size() > 10) {
      return k_unparsed;
    }
    uint64_t n = 0;
    for (const char c : v) {
      if (c < '0' || c > '9') {
        return k_unparsed;
      }
      n = n * 10u + static_cast<uint64_t>(c - '0');
    }
    if (n > 0xFFFFFFFFull) {
      return k_unparsed;
    }
    return static_cast<uint32_t>(n);
  }

  /// 這一場學到的姿態預測時間可不可以寫回（給同一個 server 行程之後的場次當起點）：沒有任何開發旗標才可以
  inline bool keeps_learning(uint32_t mask) {
    return mask == 0;
  }

  /// log 用：遮罩裡的旗標名稱（逗號分隔，用 client 的命令列參數名）；不認得的位元印成 unknown=0x…
  inline std::string describe(uint32_t mask) {
    static constexpr struct {
      uint32_t bit;
      const char *name;
    } k_names[] = {
      {k_emulate, "vr-emulate"},
      {k_synthetic_hmd, "vr-synthetic-hmd"},
      {k_puppet, "vr-puppet"},
      {k_synthetic_hands, "vr-synthetic-hands"},
      {k_synthetic_toss, "vr-synthetic-toss"},
      {k_menu_at, "vr-synthetic-menu-at"},
      {k_uplink_gap, "vr-synthetic-uplink-gap"},
      {k_test_jitter, "vr-test-jitter"},
      {k_uplink_replay, "vr-synthetic-uplink-replay"},
      {k_unparsed, "unparsed"},
    };
    std::string out;
    uint32_t rest = mask;
    for (const auto &n : k_names) {
      if (mask & n.bit) {
        if (!out.empty()) {
          out += ',';
        }
        out += n.name;
        rest &= ~n.bit;
      }
    }
    if (rest != 0) {
      if (!out.empty()) {
        out += ',';
      }
      static constexpr char k_hex[] = "0123456789abcdef";
      std::string hex;
      for (uint32_t r = rest; r != 0; r >>= 4) {
        hex.insert(hex.begin(), k_hex[r & 0xFu]);
      }
      out += "unknown=0x" + hex;
    }
    return out.empty() ? std::string("none") : out;
  }

}  // namespace vr::dev_session
