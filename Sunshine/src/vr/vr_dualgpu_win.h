/**
 * @file src/vr/vr_dualgpu_win.h
 * @brief 異色瞳 Windows M2（§VR-WIN-DUAL，2026-12-09）：Windows server 一卡一眼的純邏輯——開發覆寫檔的解析、
 *        覆寫雙卡條件、一卡一眼時的編碼格式。不依賴 Boost、Windows API 與 server 全域狀態，單元測試直接打
 *        （tests/unit/test_vr_dualgpu_win.cpp）。
 *
 * Windows 的一卡一眼跟 Linux 用同一套規則（vr_dualgpu_decision.h 的 decide()：client、PCVR、HEVC、平台、vr_dual_gpu、
 * 兩張卡夠不夠（pair_ok）、Steam 遊戲、失敗紀錄、白名單或 vr_dual_gpu_try_unlisted），差別只在「平台」：
 * Windows 要這一場走得了「我們的 runtime＋CUDA 編碼」那條路（vr_win_runtime_policy.h，設定鍵 vr_windows_runtime_path），
 * 而且以一卡一眼的條件（HEVC、隨附檔多了 layer）判斷，結果放在 decision_inputs_t::windows_runtime_host。
 *
 * ── 開發覆寫（照 Linux 的 dual-test.conf）──
 * Windows server 以 SYSTEM 跑，只讀自己 protected 設定目錄裡的 <install>\config\vr\dual-test.conf
 * （display_linux_vr.cpp 的 read_dual_test 讀同一個檔；不讀環境變數、不讀使用者寫得到的地方）。這裡只多一個鍵：
 *   force_gpu_pair = 1   兩張卡（甚至只有一張）不符合 pair_ok() 也當成可以一卡一眼。量測與開發用：host 是
 *                        RTX 5060 Ti＋GTX 1660 Ti，實測 r＝0.38，pair_ok 用 NVML 的核心數×最高時脈估的比值也低於門檻 0.5（門檻不改）。
 *                        檔案要是 ASCII／無 BOM 的 UTF-8（PS 5.1 請用 Set-Content -Encoding ascii）：BOM 會讓第一行的鍵對不上。
 *                        其他條件（client、HEVC、runtime 路徑、白名單、失敗紀錄）照常判斷；只有一張卡時要另外以
 *                        layer_extra 讓 layer 在同一張卡上分眼，否則 layer 找不到第二張卡、不分眼。
 * 檔案其他的鍵（force、dump、layer_extra…）由 read_dual_test 解析，這裡略過；文法一樣：每行「key = value」，# 開頭是註解。
 *
 * ── 編碼格式 ──
 * 兩張卡各開一個 NVENC，兩個都要能編同一種格式：GTX 1660 Ti（Turing）的 NVENC 沒有 AV1，所以一卡一眼一律 HEVC
 * （decide() 本來就要求 HEVC）。協商先選出 AV1、而 client 也收得了 HEVC 的一幀兩張、改成 HEVC 這一場就會一卡一眼時，改用 HEVC。
 * §VR-DUAL-OFFER（2026-12-09）起 nvhttp.cpp 用 vr_codec_offer.h 的 switch_to_hevc（client 以 vrDualCodecs 提 HEVC）；
 * 下面的 hevc_for_dual 規則相同，留給既有的單元測試。client 沒提 HEVC 的一卡一眼時維持 AV1、這一場單卡。
 */
#pragma once

// standard includes
#include <cstddef>
#include <string>
#include <string_view>

namespace vr::dualgpu::win {

  /// 開發覆寫檔的檔名（放在 platf::appdata() / "vr" 底下，跟 display_linux_vr.cpp 的 read_dual_test 同一個檔）
  inline constexpr const char *kDevOverrideFile = "dual-test.conf";

  struct dev_override_t {
    bool present = false;  ///< 有這個檔
    bool force_pair = false;  ///< force_gpu_pair = 1
  };

  namespace detail {
    inline std::string_view trim(std::string_view s) {
      const auto first = s.find_first_not_of(" \t\r");
      if (first == std::string_view::npos) {
        return {};
      }
      const auto last = s.find_last_not_of(" \t\r");
      return s.substr(first, last - first + 1);
    }
  }  // namespace detail

  /// 解析檔案內容（present 由呼叫端依檔案在不在設定；這裡只看內容）。文法同 read_dual_test：key = value、# 開頭略過、
  /// 前後空白（含 \r）不算；值要剛好是 "1" 才算開
  inline dev_override_t parse_dev_override(std::string_view text) {
    dev_override_t o;
    o.present = true;
    size_t pos = 0;
    while (pos <= text.size()) {
      const size_t nl = text.find('\n', pos);
      const std::string_view line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      pos = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
      const size_t eq = line.find('=');
      if (eq == std::string_view::npos || line.empty() || line[0] == '#') {
        continue;
      }
      const std::string_view key = detail::trim(line.substr(0, eq));
      const std::string_view value = detail::trim(line.substr(eq + 1));
      if (key == "force_gpu_pair") {
        o.force_pair = value == "1";
      }
    }
    return o;
  }

  struct pair_result_t {
    bool ok = false;
    std::string why;
    bool overridden = false;  ///< 是覆寫讓它成立的（log 要標出來）
  };

  /// 覆寫雙卡條件。probe_ok／probe_why 是 pair_ok() 的結果（或「只有 N 張」）、gpu_count 是找到的 NVIDIA 卡數。
  /// force_gpu_pair 開著、而且至少有一張 NVIDIA 卡（CUDA 編碼一定要有）時成立；本來就成立的不動
  inline pair_result_t apply_pair_override(const dev_override_t &o, size_t gpu_count, bool probe_ok, const std::string &probe_why) {
    pair_result_t r {probe_ok, probe_why, false};
    if (probe_ok || !o.force_pair) {
      return r;
    }
    if (gpu_count == 0) {
      r.why = probe_why + " (force_gpu_pair in dual-test.conf ignored: no NVIDIA GPU)";
      return r;
    }
    r.ok = true;
    r.overridden = true;
    r.why = "development override force_gpu_pair in dual-test.conf (" + (probe_why.empty() ? std::string("GPU pair check failed") : probe_why) + ")" +
            (gpu_count < 2 ? "; only one NVIDIA GPU: the layer needs a same-GPU setting in layer_extra to split" : "");
    return r;
  }

  /// 協商先選了 AV1：client 也帶了 HEVC、server 有 HEVC，而且改用 HEVC 這一場就會一卡一眼（dual_if_hevc）→ 改 HEVC。
  /// 其他情況維持原本選的格式（不是 AV1、client 只帶 AV1、或改了也不會一卡一眼）
  inline bool hevc_for_dual(bool negotiated_av1, bool client_hevc, bool server_hevc, bool dual_if_hevc) {
    return negotiated_av1 && client_hevc && server_hevc && dual_if_hevc;
  }

}  // namespace vr::dualgpu::win
