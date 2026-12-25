/**
 * @file src/vr/vr_win_runtime_policy.h
 * @brief 異色瞳 Windows M1（§VR-WIN-RUNTIME，2026-12-08）：Windows server 走「我們的 OpenXR runtime＋CUDA 編碼」那條路的
 *        純邏輯——設定鍵解析、遊戲表（與自動設定檔）、隨附檔位置、這一場要不要走這條路。不依賴 Boost、Windows API 與
 *        server 全域狀態，單元測試直接打（tests/unit/test_vr_win_runtime.cpp、test_vr_win_game_probe.cpp）。
 *
 * 這條路（設定鍵 vr_windows_runtime_path：auto 只給一卡一眼、enabled 單卡也走）：Steam 開的遊戲載入 viple_openxr.dll（D3D11／OpenVR 的遊戲經
 * DXVK＋OpenComposite），runtime 經 named pipe 連上 server（控制＋擷取），server 把擷取的 OPAQUE_WIN32 影像匯入 CUDA、
 * PTX 轉 NV12、NVENC 編碼（跟 Linux 同一份 display_linux_vr.cpp／nvenc_cuda.cpp）。不經 SteamVR 與我們的 SteamVR driver。
 * 預設 auto：只有一卡一眼的場次走這條路，其他照舊走 SteamVR driver（display_vr_t）。
 *
 * ── 遊戲表與自動設定檔（resolve_game）──
 *   - kGames 是人工覆寫表（find_game 只查這張表），表上有寫一律優先。
 *   - 不在表上的遊戲，這一場真的會用到這條路時（allow_auto=true，見 vr_dualgpu_negotiate.h）才由 Steam 安裝目錄自動探測設定檔
 *     （vr_win_game_probe.h）：找實際 exe 目錄／主檔名（搭配 Steam appinfo.vdf 或 Unity／Unreal／OpenVR／OpenXR）、
 *     掃 PE 匯入表判繪圖 API（D3D12 拒絕、Vulkan-only 免 DXVK、D3D11／未知放 DXVK 且 hide_nvidia_gpu=false）、
 *     擋下反作弊與遊戲自帶的 d3d11／dxgi／dxvk.conf、支援 OpenXR 原生遊戲（不需 OpenComposite；純 Vulkan 的也不放 DXVK）。
 *     失敗時透過相容性階梯（docs/specs/vr_compat_ladder.md）以 (appid, buildid) 記錄並退回 SteamVR。
 *
 * 編碼格式（§VR-WIN-AV1，2026-12-09）：8-bit HEVC，或協商成 AV1 且編碼卡（runtime 預設交給遊戲的那張）的 NVENC 有 AV1 時出 AV1。
 * 一卡一眼（§VR-WIN-DUAL，M2）：一律 HEVC（兩張卡各開一個 NVENC，第二張可能沒有 AV1），隨附檔多要 layer；
 * 要不要一卡一眼照 Linux 的規則（vr_dualgpu_decision.h，Windows 的部分見 vr_dualgpu_win.h）。
 *
 * 決定只在 /launch 協商時做一次（nvhttp.cpp 的 vr_negotiate），結果存在 negotiated_t::win_runtime，RTSP（選 display）與
 * 編排器（選流程）都讀同一個值：不會一邊建了 CUDA display、另一邊卻開了 SteamVR。條件不成立就照舊走 SteamVR（記一行原因）；
 * 協商之後才出問題（例：SteamVR 中途被開起來）就讓這一場失敗，不中途換路。
 *
 * ── 隨附檔放哪裡（server 安裝目錄底下，隨正式安裝包／zip 打包於 vr\；由 tools/win_vr/Stage-VipleVrRuntime.ps1 收集）──
 *   <install>\vr\viple_openxr.json            OpenXR runtime manifest（library_path 指同目錄的 viple_openxr.dll）
 *   <install>\vr\viple_openxr.dll
 *   <install>\vr\opencomposite\bin\vrclient_x64.dll   OpenComposite 的來源。OC 每次啟動要在自己的 DLL 旁寫 applist.json，
 *                                                      protected 目錄寫不進去，所以開場前以主控台使用者身分複製到
 *                                                      %LOCALAPPDATA%\VipleStream\vr\opencomposite\bin\，openvrpaths.vrpath 的 runtime
 *                                                      指到那一份（vr_win_runtime.h 的 stage_opencomposite_for_user，2.0.513 起）
 *   <install>\vr\dxvk\d3d11.dll、dxgi.dll     DXVK（x64）；只有遊戲表或自動設定檔標了 dxvk 的遊戲才需要
 *   <install>\vr\VkLayer_viple_dualgpu.dll    異色瞳 layer（M2，一卡一眼的場次才需要）。場次期間守護在
 *                                              <install>\config\oddeye\layer\VkLayer_viple_dualgpu.json 寫 manifest（library_path
 *                                              指這個 DLL、enable_environment SteamAppId＝這一場的遊戲），並在 HKLM
 *                                              SOFTWARE\Khronos\Vulkan\ImplicitLayers 登錄，收場刪掉（vr_win_guard.h 第 4 項）
 *   <install>\vr_bgra_to_nv12.ptx 或 <install>\vr\vr_bgra_to_nv12.ptx   擷取轉 NV12 的 PTX（建置時產生在執行檔旁）
 * 安裝目錄是 server 的 protected 目錄（一般使用者不可寫），HKLM ActiveRuntime 指到這裡的 manifest；
 * 使用者可寫的只有上面那份 OpenComposite 副本（它本來就只被那個使用者自己的遊戲載入）。
 */
#pragma once

// standard includes
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// local includes
#include "vr_win_game_probe.h"

namespace vr::win_runtime {

  // ── 設定鍵 vr_windows_runtime_path ───────────────────────────────────────

  /// §VR-WIN-RUNTIME（2026-12-10）：auto（預設，只有一卡一眼時才走 runtime 路徑）｜enabled（單卡也走）｜disabled（永不）
  enum class mode_e : uint8_t {
    disabled,
    automatic,
    enabled,
  };

  inline const char *mode_name(mode_e m) {
    switch (m) {
      case mode_e::disabled:
        return "disabled";
      case mode_e::automatic:
        return "auto";
      case mode_e::enabled:
        return "enabled";
    }
    return "auto";
  }

  /// 只收 auto／enabled／disabled（大小寫要相符）。其他值回 nullopt（呼叫端警告並維持預設 auto）
  inline std::optional<mode_e> parse_mode(std::string_view value) {
    if (value == "auto") {
      return mode_e::automatic;
    }
    if (value == "enabled") {
      return mode_e::enabled;
    }
    if (value == "disabled") {
      return mode_e::disabled;
    }
    return std::nullopt;
  }

  // ── 遊戲表 ───────────────────────────────────────────────────────────────

  /// runtime 的 D3D11 只接 DXVK：D3D11／OpenVR 的遊戲一定要 dxvk=true。不在表上的遊戲不走這條路（照舊 SteamVR）。
  struct game_t {
    uint32_t steam_appid;
    const char *name;
    bool dxvk;  ///< exe 旁放 DXVK 的 d3d11.dll／dxgi.dll／dxvk.conf
    bool hide_nvidia_gpu;  ///< dxvk.conf 的 dxgi.hideNvidiaGpu（DXVK 預設 True；桌球要 False，否則球桌變白）
    const char *exe_subdir;  ///< 遊戲 exe 所在目錄，相對於 Steam 的安裝目錄（空＝安裝目錄本身）
    const char *exe_stem;  ///< 遊戲 exe 的主檔名（不含 .exe）：DXVK 的 log 叫 <exe_stem>_d3d11.log／_dxgi.log。空＝不清 log
    bool openxr_native = false;  ///< OpenXR 原生遊戲（不放 OpenComposite、不切 openvrpaths.vrpath）
  };

  inline constexpr game_t kGames[] = {
    // Unity、OpenVR、D3D11。12-08 host 經 Steam＋DXVK＋OpenComposite＋viple_openxr.dll 實測出畫面（temp/agents/1208/w3/FINDINGS.md）；
    // exe 是安裝目錄下的 pong_waves_vr.exe
    {488310, "Eleven Table Tennis", true, false, "", "pong_waves_vr"},
    // Unity、OpenXR 原生、Vulkan。12-16 host 單卡經 viple_openxr.dll 實測 143～144 fps。不放 DXVK、不放 OpenComposite
    {2482940, "Little Nightmares VR", false, false, "", "Little Nightmares VR", true},
  };

  /// DXVK 在 exe 旁寫的兩個 log 的檔名（DXVK_LOG_PATH 沒設時寫在工作目錄，Steam 開的遊戲＝exe 所在目錄）。
  /// 不用 DXVK 或沒填 exe_stem 的遊戲回空。exe_stem 含路徑字元時也回空（防表寫錯）
  inline std::vector<std::wstring> dxvk_log_names(const game_t &game) {
    if (!game.dxvk || game.exe_stem == nullptr || game.exe_stem[0] == '\0') {
      return {};
    }
    std::wstring stem;
    for (const char *c = game.exe_stem; *c; ++c) {
      if (*c == '\\' || *c == '/' || *c == ':' || static_cast<unsigned char>(*c) >= 0x80) {
        return {};
      }
      stem.push_back(static_cast<wchar_t>(*c));
    }
    return {stem + L"_d3d11.log", stem + L"_dxgi.log"};
  }

  inline const game_t *find_game(uint32_t steam_appid) {
    if (steam_appid == 0) {
      return nullptr;
    }
    for (const game_t &g : kGames) {
      if (g.steam_appid == steam_appid) {
        return &g;
      }
    }
    return nullptr;
  }

  /// 持有遊戲表指標或自動設定檔的儲存空間（壽命須長於使用 game_t 指標的場次／決策）。
  /// 複製或移動時會自動重綁 auto_game 內的字串指標，不會產生懸空指標。
  struct resolved_game_t {
    const game_t *table = nullptr;
    std::optional<game_t> auto_game;
    std::string name;
    std::string exe_subdir;
    std::string exe_stem;
    bool from_table = false;
    bool probed = false;
    std::string api;
    bool openvr = true;
    bool openxr = false;
    std::string reject_reason;  ///< probe 拒絕或沒建檔的原因（空＝沒有）
    uint8_t reject_code = 0;  ///< 同上，給頭盔看的代碼（VIPLE_VR_DUAL_UNAVAIL_*）

    resolved_game_t() = default;

    resolved_game_t(const resolved_game_t &o) {
      *this = o;
    }

    resolved_game_t(resolved_game_t &&o) noexcept {
      *this = std::move(o);
    }

    resolved_game_t &operator=(const resolved_game_t &o) {
      if (this != &o) {
        table = o.table;
        auto_game = o.auto_game;
        name = o.name;
        exe_subdir = o.exe_subdir;
        exe_stem = o.exe_stem;
        from_table = o.from_table;
        probed = o.probed;
        api = o.api;
        openvr = o.openvr;
        openxr = o.openxr;
        reject_reason = o.reject_reason;
        reject_code = o.reject_code;
        rebind();
      }
      return *this;
    }

    resolved_game_t &operator=(resolved_game_t &&o) noexcept {
      if (this != &o) {
        table = o.table;
        auto_game = std::move(o.auto_game);
        name = std::move(o.name);
        exe_subdir = std::move(o.exe_subdir);
        exe_stem = std::move(o.exe_stem);
        from_table = o.from_table;
        probed = o.probed;
        api = std::move(o.api);
        openvr = o.openvr;
        openxr = o.openxr;
        reject_reason = std::move(o.reject_reason);
        reject_code = o.reject_code;
        rebind();
      }
      return *this;
    }

    void rebind() {
      if (auto_game) {
        auto_game->name = name.c_str();
        auto_game->exe_subdir = exe_subdir.c_str();
        auto_game->exe_stem = exe_stem.c_str();
      }
    }

    const game_t *game() const {
      if (table) {
        return table;
      }
      return auto_game ? &*auto_game : nullptr;
    }

    explicit operator bool() const {
      return game() != nullptr;
    }
  };

  using probe_fn = std::function<win_game_probe::result_t(const std::filesystem::path &)>;

  /// 先查人工覆寫表 kGames；不在表上且 allow_auto=true 時，用 probe 從 Steam 安裝目錄建自動設定檔。
  inline resolved_game_t resolve_game(uint32_t steam_appid, const std::filesystem::path &install_dir, bool allow_auto, const probe_fn &probe) {
    resolved_game_t out;
    if (const game_t *g = find_game(steam_appid)) {
      out.table = g;
      out.from_table = true;
      return out;
    }
    if (!allow_auto || steam_appid == 0 || install_dir.empty() || !probe) {
      return out;
    }
    const win_game_probe::result_t pr = probe(install_dir);
    out.probed = true;
    out.api = pr.api;
    out.openvr = pr.openvr;
    out.openxr = pr.openxr;
    if (!pr.ok) {
      out.reject_reason = pr.reason;
      out.reject_code = pr.code;
      return out;
    }
    out.name = pr.exe_stem;
    out.exe_subdir = pr.exe_subdir;
    out.exe_stem = pr.exe_stem;
    out.auto_game = game_t {
      steam_appid,
      nullptr,
      pr.dxvk,
      false,  // 自動設定檔預設不偽裝成 AMD（讓遊戲原生看到 NVIDIA GPU）
      nullptr,
      nullptr,
      pr.openxr,
    };
    out.rebind();
    return out;
  }

  inline resolved_game_t resolve_game(uint32_t steam_appid, const std::filesystem::path &install_dir, bool allow_auto) {
    return resolve_game(steam_appid, install_dir, allow_auto, [](const std::filesystem::path &dir) {
      return win_game_probe::probe_directory(dir);
    });
  }

  /// 經自動設定檔探測成立、且使用 DXVK 跑 D3D11 的遊戲（Windows runtime 一卡一眼用來選擇較積極的 layer 設定）
  inline bool is_auto_dxvk_d3d11(const resolved_game_t &r) {
    const game_t *g = r.game();
    return g != nullptr && !r.from_table && r.probed && g->dxvk && r.api == "d3d11";
  }

  /// 遊戲 exe 目錄＝Steam 的安裝目錄＋exe_subdir。exe_subdir 不可以是絕對路徑或含 ".."（防表寫錯跑出遊戲資料夾）
  inline std::filesystem::path game_exe_dir(const std::filesystem::path &install_dir, const game_t &game) {
    if (install_dir.empty()) {
      return {};
    }
    if (!game.exe_subdir || game.exe_subdir[0] == '\0' || std::string_view(game.exe_subdir) == ".") {
      return install_dir;
    }
    const std::string_view sv(game.exe_subdir);
    const std::filesystem::path sub = std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t *>(sv.data()), sv.size())).make_preferred();
    if (sub.empty()) {
      return install_dir;
    }
    if (sub.is_absolute() || sub.has_root_name() || sub.has_root_directory()) {
      return {};
    }
    for (const auto &part : sub) {
      if (part == "..") {
        return {};
      }
    }
    return install_dir / sub;
  }

  // ── 隨附檔 ───────────────────────────────────────────────────────────────

  inline constexpr const wchar_t *kAssetDir = L"vr";
  inline constexpr const wchar_t *kRuntimeJson = L"viple_openxr.json";
  inline constexpr const wchar_t *kRuntimeDll = L"viple_openxr.dll";
  inline constexpr const wchar_t *kOpenCompositeDir = L"opencomposite";
  inline constexpr const wchar_t *kDxvkDir = L"dxvk";
  inline constexpr const wchar_t *kLayerDll = L"VkLayer_viple_dualgpu.dll";
  inline constexpr const wchar_t *kPtxFile = L"vr_bgra_to_nv12.ptx";
  inline constexpr const wchar_t *kPkgVersionFile = L"viple-vr.version";
  inline constexpr const wchar_t *kPkgSha256File = L"viple-vr.sha256";

  /// 讀取檔案全文的回呼（回 nullopt 表示不存在或無法讀取）；供 vr\ 套件版本核對單元測試注入
  using read_text_fn = std::function<std::optional<std::string>(const std::filesystem::path &)>;
  /// 計算檔案 SHA-256 小寫 64 hex 的回呼（失敗或不存在回空字串）
  using sha256_fn = std::function<std::string(const std::filesystem::path &)>;

  struct pkg_version_t {
    bool valid = false;
    bool incomplete = false;
    std::string version;  ///< X.Y.Z
    std::string hash8;  ///< 8 hex（incomplete 時為空）
  };

  /// 解析 vr\viple-vr.version：接受 ^(\d+\.\d+\.\d+)-h([0-9a-f]{8})$ 或 ^(\d+\.\d+\.\d+)-incomplete$
  inline pkg_version_t parse_pkg_version(std::string_view raw) {
    while (!raw.empty() && (raw.back() == '\n' || raw.back() == '\r' || raw.back() == ' ' || raw.back() == '\t')) {
      raw.remove_suffix(1);
    }
    pkg_version_t out;
    const size_t dash = raw.find('-');
    if (dash == std::string_view::npos || dash == 0) {
      return out;
    }
    const std::string_view ver = raw.substr(0, dash);
    const std::string_view suf = raw.substr(dash + 1);
    // 驗證 X.Y.Z 三段純數字
    int dots = 0;
    size_t seg_len = 0;
    for (char c : ver) {
      if (c == '.') {
        if (seg_len == 0) {
          return out;
        }
        ++dots;
        seg_len = 0;
      } else if (c >= '0' && c <= '9') {
        ++seg_len;
      } else {
        return out;
      }
    }
    if (dots != 2 || seg_len == 0) {
      return out;
    }
    auto is_lower_hex = [](char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    };
    if (suf == "incomplete") {
      out.valid = true;
      out.incomplete = true;
      out.version = std::string(ver);
      return out;
    }
    if (suf.size() == 9 && suf[0] == 'h') {
      for (size_t i = 1; i < 9; ++i) {
        if (!is_lower_hex(suf[i])) {
          return out;
        }
      }
      out.valid = true;
      out.version = std::string(ver);
      out.hash8 = std::string(suf.substr(1));
      return out;
    }
    return out;
  }

  struct pkg_check_result_t {
    bool ok = false;  ///< false＝版號檔案遺失、格式不符或版號 != server（協商須拒走 runtime 路徑）
    bool incomplete = false;  ///< true＝標為 -incomplete（僅記 log，仍可用）
    std::string version_text;  ///< 讀到的 viple-vr.version 原文（去空白）
    std::string why;  ///< ok=false 時的拒絕理由
    size_t file_count = 0;
    std::vector<std::string> differs;  ///< 與 viple-vr.sha256 不符或遺失的項目（只記 log，不拒走）
  };

  /// §4.11 server 端 vr\ 隨附檔版本與雜湊核對：
  /// 只有 viple-vr.version 遺失、格式錯誤或主版號 != expected_version 才拒走；
  /// 清單雜湊不符、個別檔案雜湊不符或 -incomplete 僅記 log，不擋開發抽換。
  inline pkg_check_result_t verify_vr_package(
    const std::filesystem::path &exe_dir,
    std::string_view expected_version,
    const read_text_fn &read_text,
    const sha256_fn &sha256_file
  ) {
    pkg_check_result_t r;
    if (exe_dir.empty()) {
      r.why = "server directory unknown";
      return r;
    }
    const std::filesystem::path dir = exe_dir / kAssetDir;
    const std::filesystem::path ver_path = dir / kPkgVersionFile;
    const std::optional<std::string> ver_raw = read_text ? read_text(ver_path) : std::nullopt;
    if (!ver_raw) {
      r.why = "missing vr\\viple-vr.version";
      return r;
    }
    std::string ver_trimmed = *ver_raw;
    while (!ver_trimmed.empty() && (ver_trimmed.back() == '\n' || ver_trimmed.back() == '\r' || ver_trimmed.back() == ' ' || ver_trimmed.back() == '\t')) {
      ver_trimmed.pop_back();
    }
    r.version_text = ver_trimmed;
    const pkg_version_t pv = parse_pkg_version(ver_trimmed);
    if (!pv.valid) {
      r.why = "invalid vr\\viple-vr.version (" + ver_trimmed + ")";
      return r;
    }
    if (!expected_version.empty() && pv.version != expected_version) {
      r.why = "vr\\viple-vr.version mismatch (got " + pv.version + ", expected " + std::string(expected_version) + ")";
      return r;
    }
    r.ok = true;
    r.incomplete = pv.incomplete;

    const std::filesystem::path manifest_path = dir / kPkgSha256File;
    const std::optional<std::string> manifest_raw = read_text ? read_text(manifest_path) : std::nullopt;
    if (!manifest_raw) {
      r.differs.emplace_back("vr/viple-vr.sha256");
      return r;
    }
    if (!pv.incomplete && sha256_file) {
      const std::string mhash = sha256_file(manifest_path);
      if (mhash.size() < 8 || mhash.substr(0, 8) != pv.hash8) {
        r.differs.emplace_back("vr/viple-vr.sha256");
      }
    }

    auto is_lower_hex = [](char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    };
    auto is_rel_char = [](char c) {
      return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
             c == '_' || c == '.' || c == '-' || c == '/';
    };

    const std::string &mtext = *manifest_raw;
    size_t pos = 0;
    while (pos < mtext.size()) {
      size_t eol = mtext.find('\n', pos);
      if (eol == std::string::npos) {
        eol = mtext.size();
      }
      std::string_view line(mtext.data() + pos, eol - pos);
      pos = eol + 1;
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
      if (line.empty()) {
        continue;
      }
      // 格式：^([0-9a-f]{64})  vr/([A-Za-z0-9_.\-/]+)$
      if (line.size() <= 69 || line.substr(64, 5) != "  vr/") {
        r.differs.emplace_back("vr/viple-vr.sha256");
        break;
      }
      bool hex_ok = true;
      for (size_t i = 0; i < 64; ++i) {
        if (!is_lower_hex(line[i])) {
          hex_ok = false;
          break;
        }
      }
      const std::string_view rel = line.substr(69);
      bool rel_ok = !rel.empty() && rel.front() != '/' && rel.find("..") == std::string_view::npos;
      if (rel_ok) {
        for (char c : rel) {
          if (!is_rel_char(c)) {
            rel_ok = false;
            break;
          }
        }
      }
      if (!hex_ok || !rel_ok) {
        r.differs.emplace_back("vr/viple-vr.sha256");
        break;
      }
      ++r.file_count;
      if (sha256_file) {
        const std::string expected_sha(line.substr(0, 64));
        std::filesystem::path file_path = dir;
        size_t s = 0;
        while (s < rel.size()) {
          size_t slash = rel.find('/', s);
          if (slash == std::string_view::npos) {
            slash = rel.size();
          }
          if (slash > s) {
            const std::string part(rel.substr(s, slash - s));
            file_path /= std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t *>(part.data()), part.size()));
          }
          s = slash + 1;
        }
        const std::string got_sha = sha256_file(file_path);
        if (got_sha != expected_sha) {
          r.differs.emplace_back("vr/" + std::string(rel));
        }
      }
    }
    return r;
  }

  struct assets_t {
    std::filesystem::path dir;  ///< <install>\vr
    std::filesystem::path runtime_json;
    std::filesystem::path opencomposite_dir;  ///< 底下有 bin\vrclient_x64.dll
    std::filesystem::path dxvk_d3d11;  ///< 沒要 DXVK 時是空的
    std::filesystem::path dxvk_dxgi;
    std::filesystem::path layer_dll;  ///< 沒要 layer 時是空的
  };

  struct assets_result_t {
    bool ok = false;
    std::string why;  ///< 缺了什麼（ok=false 時）
    assets_t assets;
  };

  using exists_fn = std::function<bool(const std::filesystem::path &)>;

  /// 找 <exe_dir>\vr 底下的隨附檔。need_dxvk／want_layer／need_opencomposite 決定要不要檢查那幾個檔。exists 由呼叫端提供（測試用假的）。
  inline assets_result_t find_assets(const std::filesystem::path &exe_dir, bool need_dxvk, bool want_layer, bool need_opencomposite, const exists_fn &exists) {
    assets_result_t r;
    if (exe_dir.empty()) {
      r.why = "server directory unknown";
      return r;
    }
    const std::filesystem::path dir = exe_dir / kAssetDir;
    assets_t a;
    a.dir = dir;
    a.runtime_json = dir / kRuntimeJson;
    if (need_opencomposite) {
      a.opencomposite_dir = dir / kOpenCompositeDir;
    }
    std::string missing;
    auto need = [&](const std::filesystem::path &p, const char *label) {
      if (!exists(p)) {
        missing += missing.empty() ? "" : ", ";
        missing += label;
      }
    };
    need(a.runtime_json, "vr\\viple_openxr.json");
    need(dir / kRuntimeDll, "vr\\viple_openxr.dll");
    if (need_opencomposite) {
      need(a.opencomposite_dir / L"bin" / L"vrclient_x64.dll", "vr\\opencomposite\\bin\\vrclient_x64.dll");
    }
    if (need_dxvk) {
      a.dxvk_d3d11 = dir / kDxvkDir / L"d3d11.dll";
      a.dxvk_dxgi = dir / kDxvkDir / L"dxgi.dll";
      need(a.dxvk_d3d11, "vr\\dxvk\\d3d11.dll");
      need(a.dxvk_dxgi, "vr\\dxvk\\dxgi.dll");
    }
    if (want_layer) {
      a.layer_dll = dir / kLayerDll;
      need(a.layer_dll, "vr\\VkLayer_viple_dualgpu.dll");
    }
    if (!missing.empty()) {
      r.why = "missing " + missing;
      return r;
    }
    r.ok = true;
    r.assets = a;
    return r;
  }

  inline assets_result_t find_assets(const std::filesystem::path &exe_dir, bool need_dxvk, bool want_layer, const exists_fn &exists) {
    return find_assets(exe_dir, need_dxvk, want_layer, true, exists);
  }

  /// 擷取用的 PTX：<exe_dir>\vr_bgra_to_nv12.ptx（建置輸出），再 <exe_dir>\vr\vr_bgra_to_nv12.ptx。找不到回空路徑
  inline std::filesystem::path find_ptx(const std::filesystem::path &exe_dir, const exists_fn &exists) {
    if (exe_dir.empty()) {
      return {};
    }
    for (const std::filesystem::path &p : {exe_dir / kPtxFile, exe_dir / kAssetDir / kPtxFile}) {
      if (exists(p)) {
        return p;
      }
    }
    return {};
  }

  // ── 行程歸屬 ─────────────────────────────────────────────────────────────

  /// image（行程映像的完整路徑）在 dir 底下（不分大小寫；dir 本身或它的子目錄）。拿來認「這款遊戲的行程」：
  /// 遊戲還沒接上 runtime（或卡在 OpenComposite 的對話框）時，用遊戲安裝目錄找它的行程
  inline bool image_under(const std::wstring &image, const std::wstring &dir) {
    if (image.empty() || dir.empty()) {
      return false;
    }
    std::wstring d = dir;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) {
      d.pop_back();
    }
    if (d.empty() || image.size() <= d.size()) {
      return false;
    }
    for (size_t i = 0; i < d.size(); ++i) {
      wchar_t a = image[i] == L'/' ? L'\\' : image[i];
      wchar_t b = d[i] == L'/' ? L'\\' : d[i];
      if (std::towlower(a) != std::towlower(b)) {
        return false;
      }
    }
    const wchar_t sep = image[d.size()];
    return sep == L'\\' || sep == L'/';
  }

  /// §VR-STEAM-NOT-GAME：image 是 Steam 用戶端自己的行程（只看檔名、不分大小寫）。場次期間 openvrpaths／ActiveRuntime 是全機的，
  /// Steam 也會載入我們的 runtime、送出 SteamAppId＝0 的 Hello；當成遊戲的話，遊戲結束後場次會一直不收（頭盔停在備用畫面）
  inline bool steam_client_image(const std::wstring &image) {
    const size_t sep = image.find_last_of(L"\\/");
    std::wstring name = sep == std::wstring::npos ? image : image.substr(sep + 1);
    for (auto &c : name) {
      c = static_cast<wchar_t>(std::towlower(c));
    }
    for (const wchar_t *s : {L"steam.exe", L"steamwebhelper.exe", L"steamservice.exe", L"steamerrorreporter.exe", L"steamerrorreporter64.exe", L"gameoverlayui.exe", L"gameoverlayui64.exe"}) {
      if (name == s) {
        return true;
      }
    }
    return false;
  }

  // ── 等 runtime 逾時的原因（對照 Linux 的 vr_linux_game.h；守護切換失敗在 Windows 直接收場，不會走到這裡）──

  enum class wait_fail_e {
    host_action_required,  ///< 遊戲行程從沒出現：Steam 多半在主機桌面跳了對話框（第一次開的 EULA 等）
    game_exited,  ///< 遊戲起來過、還沒接上 runtime 就結束了
    runtime_not_connected,  ///< 遊戲在跑，但 runtime 沒連上（沒走 OpenComposite／DXVK、卡在 OpenComposite 的對話框等）
  };

  /// game_seen＝等待期間看過遊戲行程；running_now＝現在還在
  inline wait_fail_e classify_wait_failure(bool game_seen, bool running_now) {
    if (!game_seen) {
      return wait_fail_e::host_action_required;
    }
    if (!running_now) {
      return wait_fail_e::game_exited;
    }
    return wait_fail_e::runtime_not_connected;
  }

  inline const char *wait_failure_name(wait_fail_e f) {
    switch (f) {
      case wait_fail_e::host_action_required:
        return "the game did not connect within 90 s";
      case wait_fail_e::game_exited:
        return "the game exited before its runtime connected";
      case wait_fail_e::runtime_not_connected:
        return "the game opened but did not enter VR; it may need to be operated on the host desktop first";
    }
    return "?";
  }

  // ── 這一場要不要走這條路 ─────────────────────────────────────────────────

  struct decision_inputs_t {
    bool mode_enabled = false;  ///< vr_windows_runtime_path
    bool pcvr = false;  ///< vr_pcvr = enabled（真的 PCVR 場次）
    bool bench = false;  ///< VR 網路測試（播片段，不開遊戲）
    uint32_t steam_appid = 0;
    bool direct_shortcut = false;  ///< §PALVR-DIRECT 捷徑標了 direct（那條路自己擷取）
    bool hevc = false;  ///< 協商出來的編碼是 HEVC（8-bit）
    bool av1 = false;  ///< §VR-WIN-AV1：協商出來的編碼是 AV1（8-bit）
    int av1_gpu = -1;  ///< §VR-WIN-AV1：編碼卡的 NVENC 有沒有 AV1（1 有、0 沒有、-1 查不到）；只在 av1 時查（runtime_decide 填）
    std::string av1_gpu_why;  ///< 查不到時的原因
    bool dual_eye = false;  ///< §VR-WIN-DUAL：一卡一眼（預設 HEVC；dual_av1 成立時可走 AV1；隨附檔要含 layer，assets_ok 由呼叫端以 want_layer 查）
    bool dual_av1 = false;  ///< §VR-DUAL-AV1：雙卡 AV1 條件全成立（decide_dual_av1().use_av1）
    const game_t *game = nullptr;  ///< find_game(steam_appid) 或 resolve_game(...)
    std::string game_why;  ///< 自動設定檔被拒時的原因（空＝照舊未列在遊戲表）
    uint8_t game_code = 0;  ///< 同上的代碼（resolved_game_t::reject_code）
    bool assets_ok = false;
    std::string assets_why;
    bool ptx_ok = false;
    bool steamvr_running = false;  ///< vrserver.exe 在主控台工作階段跑著
    bool steamvr_started_by_us = false;  ///< §VR-COMPAT：執行中的 SteamVR 由 VipleStream 啟動（已知 PID 相符或有 guard marker）
    bool steamvr_active_session = false;  ///< §VR-COMPAT：目前有活躍的 VipleStream SteamVR 場次（含 HOLD／正在呈現）
  };

  /// §VR-COMPAT：執行中的 SteamVR 是否應擋下 runtime 路徑。
  /// 只有「由 VipleStream 啟動、且目前沒有活躍 VipleStream 場次」的閒置 SteamVR 不擋（由 precheck 請它退出）；
  /// 使用者自己開啟的 SteamVR 或仍有活躍場次時照舊擋下，絕不關閉使用者自己的 SteamVR。
  inline bool steamvr_blocks_runtime(const decision_inputs_t &in) {
    return in.steamvr_running && (!in.steamvr_started_by_us || in.steamvr_active_session);
  }

  /// §T53：/launch 決定雙卡／runtime 前，SteamVR 正在跑時可不可以由主機收掉。
  /// 只有不收掉就會用不了我們的 runtime／雙卡（runtime_needed）才收；使用者自己開著 SteamVR 玩別的東西時絕不可以關。
  struct stop_steamvr_inputs_t {
    bool steamvr_running = false;
    bool runtime_needed = false;  ///< 沒有 SteamVR 擋著時這一場會走我們的 runtime／一卡一眼
    bool force = false;  ///< 這次 /launch 帶 vrForce=1（client 已同意讓主機重啟 SteamVR）
    bool other_vr_session = false;  ///< 另一個 client 的 VR 場次（或 VipleStream 場次）正在跑
    bool leftover_watch = false;  ///< 上一場的 leftover watch 還在進行
    bool steamvr_after_watch = false;  ///< SteamVR 是在 leftover watch 開始之後才啟動的
    bool physical_headset = false;  ///< 有實體頭盔正在使用 SteamVR
  };

  struct stop_steamvr_decision_t {
    bool stop = false;
    const char *reason = "";  ///< force｜leftover；不收＝空字串
  };

  inline stop_steamvr_decision_t decide_stop_steamvr(const stop_steamvr_inputs_t &in) {
    if (!in.steamvr_running || !in.runtime_needed || in.other_vr_session) {
      return {};
    }
    if (in.force) {
      return {true, "force"};
    }
    if (in.leftover_watch && in.steamvr_after_watch && !in.physical_headset) {
      return {true, "leftover"};
    }
    return {};
  }

  struct decision_t {
    bool use = false;
    std::string reason;  ///< 不走時的原因；走的時候是 "ok"
    uint8_t code = 0;  ///< 不走時給頭盔看的代碼（VIPLE_VR_DUAL_UNAVAIL_*）
  };

  inline decision_t decide(const decision_inputs_t &in) {
    decision_t d;
    if (!in.mode_enabled) {
      d.reason = "vr_windows_runtime_path is disabled";
      d.code = VIPLE_VR_DUAL_UNAVAIL_DISABLED;
      return d;
    }
    if (!in.pcvr) {
      d.reason = "not a PCVR session";
      d.code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
      return d;
    }
    if (in.bench) {
      d.reason = "network test session";
      d.code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
      return d;
    }
    if (in.steam_appid == 0) {
      d.reason = "the app has no Steam appid";
      d.code = VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API;
      return d;
    }
    if (in.direct_shortcut) {
      d.reason = "the shortcut is marked direct";
      d.code = VIPLE_VR_DUAL_UNAVAIL_DISABLED;
      return d;
    }
    if (!in.game) {
      if (!in.game_why.empty()) {
        d.reason = "appid " + std::to_string(in.steam_appid) + " cannot use automatic Windows runtime profile (" + in.game_why + ")";
        d.code = in.game_code;
      } else {
        d.reason = "appid " + std::to_string(in.steam_appid) + " is not in the Windows runtime game list";
        d.code = VIPLE_VR_DUAL_UNAVAIL_OTHER;
      }
      return d;
    }
    if (!in.hevc && !in.av1) {
      d.code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
      d.reason = "the negotiated codec is neither HEVC nor AV1 (the CUDA encoder outputs 8-bit HEVC or AV1)";
      return d;
    }
    if (in.dual_eye && !in.hevc && !(in.av1 && in.dual_av1)) {
      // §VR-WIN-DUAL／§VR-DUAL-AV1：一卡一眼預設需 HEVC；僅在雙卡 AV1 條件全成立（dual_av1=true）時放行 AV1
      d.code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
      d.reason = "one GPU per eye needs HEVC (each GPU runs its own encoder and the second GPU may have no AV1)";
      return d;
    }
    if (in.av1 && in.av1_gpu != 1) {
      // 照舊走 SteamVR（D3D11 那條路自己的 AV1）。查不到也當沒有：寧可走已知可行的路
      d.code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
      d.reason = in.av1_gpu == 0 ? std::string("AV1 negotiated but the encoding GPU's NVENC has no AV1") :
                                   "AV1 negotiated but the encoding GPU's AV1 support is unknown (" + (in.av1_gpu_why.empty() ? std::string("not checked") : in.av1_gpu_why) + ")";
      return d;
    }
    if (!in.assets_ok) {
      d.code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
      d.reason = "runtime files beside the server: " + (in.assets_why.empty() ? std::string("not found") : in.assets_why);
      return d;
    }
    if (!in.ptx_ok) {
      d.code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
      d.reason = "vr_bgra_to_nv12.ptx not found beside the server";
      return d;
    }
    if (steamvr_blocks_runtime(in)) {
      d.code = VIPLE_VR_DUAL_UNAVAIL_CLOSE_STEAMVR;
      d.reason = in.steamvr_active_session ?
                   "SteamVR is running with an active VipleStream session (not switching the OpenXR/OpenVR runtime under it)" :
                   "SteamVR is running (not switching the OpenXR/OpenVR runtime under it)";
      return d;
    }
    d.use = true;
    d.reason = "ok";
    return d;
  }

  /// 相容階梯的單卡 runtime 步驟（step_e::runtime）在各種 vr_windows_runtime_path 模式下的可用性：
  /// auto 下單卡不單獨作為第一階（只當一卡一眼同一次啟動退回用）；enabled 看 single_rt；disabled 不可用
  inline decision_t runtime_step_avail(mode_e mode, const decision_t &single_rt) {
    switch (mode) {
      case mode_e::enabled:
        return single_rt;
      case mode_e::automatic:
        return {false, "vr_windows_runtime_path is auto (single-GPU uses SteamVR)"};
      case mode_e::disabled:
        return {false, "vr_windows_runtime_path is disabled"};
    }
    return {false, "vr_windows_runtime_path is disabled"};
  }

  /// 協商後這一場最終要不要走 Windows runtime 路徑（neg->win_runtime）
  inline bool should_use_runtime(mode_e mode, bool dual_eye, bool dual_rt_ok, bool single_rt_ok, bool dev_dual_eye, bool ladder_chose_steamvr = false) {
    switch (mode) {
      case mode_e::disabled:
        return false;
      case mode_e::automatic:
        // auto：只有這一場會走一卡一眼（且非開發開關 vr_dual_eye 單卡模擬）時才用 runtime 路徑
        return !dev_dual_eye && dual_eye && dual_rt_ok;
      case mode_e::enabled:
        if (ladder_chose_steamvr) {
          return false;
        }
        if (dual_eye && !dev_dual_eye) {
          return dual_rt_ok;
        }
        return single_rt_ok;
    }
    return false;
  }

  /// 依 steamapps.vrmanifest（appid → "VR" / "openxr"）決定 Windows runtime 路徑要送給 Steam 的啟動網址；
  /// 查得到這款就用它的選項（"VR" 或 "openxr"），查不到才退回 "VR"。
  inline std::string steam_vr_launch_url(uint32_t appid, const std::map<std::string, std::string> &vr_ids) {
    const std::string id = std::to_string(appid);
    const auto it = vr_ids.find(id);
    const std::string_view suffix = (it != vr_ids.end() && !it->second.empty()) ? std::string_view(it->second) : std::string_view("VR");
    return "steam://launch/" + id + "/" + std::string(suffix);
  }

}  // namespace vr::win_runtime
