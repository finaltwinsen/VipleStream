/**
 * @file src/vr/vr_dualgpu_profiles.h
 * @brief §VR-DUALGPU 一卡一眼的遊戲白名單與每款遊戲的 layer 設定（server 在握手時下發給雙卡 layer）。
 *
 * 設定是 layer 認得的 KEY=VALUE（鍵名＝開發用的 VIPLE_MIRROR_* 環境變數名稱，見 tools/linux_vr/dualgpu/README.md）。
 * 正式場次 layer 只照 server 給的這份設定，不讀環境變數（Steam 開的遊戲也收不到環境變數）。
 *
 * 加一款遊戲之前要做到：開發用的逐像素核對（VIPLE_MIRROR_MP_VERIFY）兩眼 0 差異、5 分鐘端到端沒有掉幀與顯示卡錯誤；
 * 只在模擬頭盔驗過的標 verified="emulated"，真頭盔配戴過的標 "worn"。
 * verified="smoke"（2026-12-08）：只做過冒煙測試——模擬頭盔跑 5 分鐘，layer 回報 dual-ready、兩張卡各自穩定出幀、沒有掉幀與
 * 顯示卡錯誤，兩眼畫面抽樣目視正確；沒有做逐像素核對。這一級一律用「不在清單也試用」那組保守設定（kTrialLayer：記憶體位址
 * 兩張卡要一致、顯示記憶體只開 MINHEAP），不開任何靠遊戲特性的節省。做過逐像素核對再升成 emulated、調設定。
 * 顯示記憶體三項（SPECTATOR／LAZY／MINHEAP）只在驗過的遊戲開：LAZY 會讓兩張卡的記憶體位址不同步，只能和 BDA_DIFF=ignore 一起用。
 * layer 裡這三項沒設時預設是開（BDA_DIFF 不是 ignore 時 layer 自己關掉 SPECTATOR／LAZY），所以沒驗過的遊戲要明確寫 =0。
 */
#pragma once

// standard includes
#include <cstdint>
#include <string>
#include <string_view>

namespace vr::dualgpu {

  enum class platform_e : uint8_t {
    none = 0,
    linux_os = 1 << 0,
    windows = 1 << 1,
    both = linux_os | windows,
  };

  inline constexpr platform_e operator|(platform_e a, platform_e b) {
    return static_cast<platform_e>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
  }

  inline constexpr platform_e operator&(platform_e a, platform_e b) {
    return static_cast<platform_e>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
  }

#ifdef _WIN32
  inline constexpr platform_e kCurrentPlatform = platform_e::windows;
#else
  inline constexpr platform_e kCurrentPlatform = platform_e::linux_os;
#endif

  struct profile_t {
    uint32_t steam_appid;
    const char *name;
    const char *verified;  ///< "worn"＝真頭盔配戴過、"emulated"＝只在模擬頭盔驗過、"smoke"＝只做過冒煙測試（見上）
    platform_e platforms;  ///< 這個設定檔適用的作業系統（linux_os／windows／both）
    const char *layer;  ///< 這款遊戲額外的 layer 設定（每行 KEY=VALUE），接在共同設定之後
  };

  /// 所有一卡一眼場次共用：依繪圖的 viewport 分眼、各卡就地擷取、兩條 VXR1 擷取連線、多 pass 遊戲逐 pass 判斷眼別
  inline constexpr const char *kCommonLayer =
    "VIPLE_MIRROR_SPLIT=viewport\n"
    "VIPLE_MIRROR_OUT=local\n"
    "VIPLE_MIRROR_PROTO=vxr1x2\n"
    "VIPLE_MIRROR_MP=1\n";

  /// 「不在清單也試用」與 verified="smoke" 的遊戲共用的保守設定：記憶體位址兩張卡要一致（BDA_DIFF 不設＝嚴格）、
  /// 顯示記憶體只開「回報較小的那張」，多 pass 的眼別要連續猜對才分（MP=1 本來的行為），立體繪圖認不出單眼版就兩張卡都畫
  inline constexpr const char *kTrialLayer =
    "VIPLE_MIRROR_VRAM_SPECTATOR=0\n"
    "VIPLE_MIRROR_VRAM_LAZY=0\n"
    "VIPLE_MIRROR_VRAM_MINHEAP=1\n";

  /// 「不在清單也試用」Windows DXVK D3D11 自動設定檔專用（vr_win_game_probe 的 dxvk=true、api=d3d11）：
  /// DXVK D3D11 取得 buffer 位址不會交給 GPU 使用，因此設 BDA_DIFF=ignore 避免兩張卡位址差異誤退階，
  /// 並開啟 SPECTATOR 與 LAZY 省下第二張卡工作與顯示記憶體；其餘（MINHEAP 等）照保守設定
  inline constexpr const char *kWinDxvkTrialLayer =
    "VIPLE_MIRROR_BDA_DIFF=ignore\n"
    "VIPLE_MIRROR_VRAM_SPECTATOR=1\n"
    "VIPLE_MIRROR_VRAM_LAZY=1\n"
    "VIPLE_MIRROR_VRAM_MINHEAP=1\n";

  inline constexpr profile_t kProfiles[] = {
    // DXVK／D3D11、經 xrizer。12-06 真頭盔區網配戴；12-07 顯示記憶體三項（第二張卡省約 400 MB）兩眼逐像素 0 差異
    // 12-09 另一眼的前置繪圖層（左眼的深度 prepass、陰影圖、螢幕空間陰影，每幀 3 層 18 draw）不在第二張卡畫：
    // Windows host（recv 代打、練習選單、每場 ≤75 秒）同幀核對（MP_VERIFY=A）右眼逐像素 0 差異、安全網沒有改回；
    // 240 Hz 第二張卡每幀 4.29→3.76 ms、208→234 fps（同時脈）。90 Hz 時 B 掉一級時脈（1829→1502 MHz），67→45 W
    {488310, "Eleven Table Tennis", "worn", platform_e::both,
     "VIPLE_MIRROR_BDA_DIFF=ignore\n"
     "VIPLE_MIRROR_VRAM_SPECTATOR=1\n"
     "VIPLE_MIRROR_VRAM_LAZY=1\n"
     "VIPLE_MIRROR_VRAM_MINHEAP=1\n"
     "VIPLE_MIRROR_SKIP_OTHER_EYE_PRE=1\n"},
    // 單一 render pass 畫兩眼（multiview 立體繪圖）：MVS=2 認單眼版才分。顯示記憶體三項還沒在這款驗過，明確關掉
    // （layer 的這三項沒設時預設是開）
    // 僅限 Linux：Windows 這條路 OpenComposite 會中止
    {494150, "The Thrill of the Fight", "emulated", platform_e::linux_os,
     "VIPLE_MIRROR_BDA_DIFF=ignore\n"
     "VIPLE_MIRROR_MVS=2\n"
     "VIPLE_MIRROR_VRAM_SPECTATOR=0\n"
     "VIPLE_MIRROR_VRAM_LAZY=0\n"
     "VIPLE_MIRROR_VRAM_MINHEAP=0\n"},
    // ── 以下 12-08 冒煙測試（模擬頭盔、每眼 1440@90、各 5 分鐘），都是 DXVK／D3D11 經 xrizer ──
    // Moss（846470）與 Moss: Book II（2059670）12-08 先拿掉：這兩款（Unreal，兩眼並排畫在同一張貼圖，走 layer 的並排判斷
    // mp_sbs_set）每眼 1440@90 的冒煙測試有過，但當天每眼 2160@144 一卡一眼時，測試主機兩次在它們啟動後十幾秒整機斷線
    // （06:32 Moss: Book II、08:58 Moss；核心紀錄沒有錯誤訊息）。同一台機器其他幾款與單卡模式都沒有發生。原因查清楚、
    // 能穩定重複啟動之前不放回來——不在清單的遊戲自動走單卡
    // Unity：立體繪圖一次畫兩眼，layer 改寫出單眼版（MVS 統計：立體繪圖層全部分眼）
    {810500, "PowerBeatsVR", "smoke", platform_e::both, kTrialLayer},
    {2494440, "Toy Trains", "smoke", platform_e::both, kTrialLayer},
    {3133010, "Tiny Flock", "smoke", platform_e::both, kTrialLayer},
    // 僅限 Linux：Windows 上遊戲 13 秒後自己結束
    {2899670, "Sword Trip", "smoke", platform_e::linux_os, kTrialLayer},
    // ── 12-10 遊戲庫全測（CachyOS 兩張 GTX 1660 Ti、模擬頭盔每眼 2160@144、選單畫面；Windows host 真頭盔）加入 ──
    // 都用保守設定（kTrialLayer）；Windows 的 DXVK D3D11 遊戲在 smoke 等級另外疊 kWinDxvkTrialLayer（select_layer_profile）。
    // Moss／Moss: Book II（Unreal，兩眼並排、instanced stereo，§SBS-ISR 起才分得開）：12-08 拿掉的原因是測試主機兩次整機斷電，
    // 後來查明是那台的電源（450 W、兩張卡共用一條分岔供電線、同時滿載的瞬間功耗），與遊戲無關；12-10 Linux 雙卡分眼 93%／85%、
    // 先前的逐像素核對 0 差異。僅限 Linux：Windows 2.0.566 起畫面正確，但兩張卡沒有分工（notSplitting）、fps 很低，所以仍只限 Linux
    {846470, "Moss", "smoke", platform_e::linux_os, kTrialLayer},
    {2059670, "Moss: Book II", "smoke", platform_e::linux_os, kTrialLayer},
    // All-In-One Sports VR 分眼 95%～96%、Pixel Dungeon VR 98%（Linux 與 Windows 都跑過）
    {1514840, "All-In-One Sports VR", "smoke", platform_e::both, kTrialLayer},
    {3063750, "Pixel Dungeon VR", "smoke", platform_e::both, kTrialLayer},
    // Dance Dash 分眼約 55%（Linux 與 Windows）
    {2005050, "Dance Dash", "smoke", platform_e::both, kTrialLayer},
    // 僅限 Windows：DeoVR 99.6%（Windows 已驗過，Linux 沒測）
    {837380, "DeoVR Classic - VR Video Player", "smoke", platform_e::windows, kTrialLayer},
    // The Light Brigade: Definitive Edition（12-10 使用者新裝）：Linux 雙卡分眼 70.6%、Windows 72%，兩邊畫面都正確
    {1579880, "The Light Brigade: Definitive Edition", "smoke", platform_e::both, kTrialLayer},
    // Hellsweeper VR：vrmanifest 同時登記 /VR 與 /openxr，Windows 2.0.569 起照 vrmanifest 走 /openxr；
    // Linux 雙卡分眼 83.0%（模擬頭盔），Windows 83.1%（真頭盔），兩邊畫面都正確
    {1341490, "Hellsweeper VR", "smoke", platform_e::both, kTrialLayer},
  };

  /// 這個設定檔是否適用於指定平台（預設為目前編譯的平台）
  inline constexpr bool supports_platform(const profile_t &p, platform_e platform = kCurrentPlatform) {
    return (p.platforms & platform) != platform_e::none;
  }

  /// 白名單裡的這款遊戲（依目前編譯平台或指定平台過濾）；不在清單或不適用回 nullptr
  inline const profile_t *find(uint32_t steam_appid, platform_e platform = kCurrentPlatform) {
    if (steam_appid == 0) {
      return nullptr;
    }
    for (const profile_t &p : kProfiles) {
      if (p.steam_appid == steam_appid && supports_platform(p, platform)) {
        return &p;
      }
    }
    return nullptr;
  }

  /// 「不在清單也試用」：共同設定＋保守設定（kTrialLayer，定義在白名單前面）
  inline std::string trial_profile() {
    return std::string(kCommonLayer) + kTrialLayer;
  }

  /// 「不在清單也試用」Windows DXVK D3D11 自動設定檔：共同設定＋較積極設定（kWinDxvkTrialLayer）
  inline std::string win_dxvk_trial_profile() {
    return std::string(kCommonLayer) + kWinDxvkTrialLayer;
  }

  struct selected_profile_t {
    const profile_t *listed = nullptr;
    bool win_dxvk_d3d11_auto = false;
    bool win_dxvk_d3d11_smoke = false;
    std::string layer_profile;
    std::string description;  ///< log 用：描述採用哪一組設定
  };

  namespace detail {
    inline std::string_view line_key(std::string_view line) {
      const size_t eq = line.find('=');
      return eq == std::string_view::npos ? std::string_view() : line.substr(0, eq);
    }

    inline bool contains_key(std::string_view block, std::string_view key) {
      if (key.empty()) {
        return false;
      }
      size_t pos = 0;
      while (pos < block.size()) {
        const size_t nl = block.find('\n', pos);
        const std::string_view line = block.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        pos = nl == std::string_view::npos ? block.size() : nl + 1;
        if (line_key(line) == key) {
          return true;
        }
      }
      return false;
    }

    /// 把 overlay 的設定行疊在 base 之上；相同的鍵以 overlay 為準
    inline std::string merge_layer_lines(std::string_view base, std::string_view overlay) {
      std::string out;
      size_t pos = 0;
      while (pos < base.size()) {
        const size_t nl = base.find('\n', pos);
        const std::string_view line = base.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        pos = nl == std::string_view::npos ? base.size() : nl + 1;
        if (line.empty()) {
          continue;
        }
        const std::string_view k = line_key(line);
        if (!k.empty() && contains_key(overlay, k)) {
          continue;
        }
        out.append(line);
        out.push_back('\n');
      }
      out.append(overlay);
      if (!out.empty() && out.back() != '\n') {
        out.push_back('\n');
      }
      return out;
    }
  }  // namespace detail

  /// 依白名單、不在清單試用旗標與是否為 Windows DXVK D3D11 路徑，選出下發給 layer 的設定與 log 描述。
  /// Windows DXVK D3D11 上 verified="smoke" 的遊戲改以 kWinDxvkTrialLayer 疊在原本設定上；"worn"／"emulated" 維持原樣。
  inline selected_profile_t select_layer_profile(uint32_t steam_appid, bool try_unlisted, bool win_dxvk_d3d11 = false, platform_e platform = kCurrentPlatform) {
    selected_profile_t out;
    out.listed = find(steam_appid, platform);
    if (out.listed) {
      if (win_dxvk_d3d11 && out.listed->verified && std::string_view(out.listed->verified) == "smoke") {
        out.win_dxvk_d3d11_smoke = true;
        out.layer_profile = std::string(kCommonLayer) + detail::merge_layer_lines(out.listed->layer, kWinDxvkTrialLayer);
        out.description = std::string(out.listed->name) +
                          " (verified smoke; Windows DXVK D3D11 overlay: BDA_DIFF=ignore, VRAM_SPECTATOR=1, VRAM_LAZY=1, VRAM_MINHEAP=1)";
      } else {
        out.layer_profile = std::string(kCommonLayer) + out.listed->layer;
        out.description = std::string(out.listed->name) + " (verified " + out.listed->verified + ")";
      }
      return out;
    }
    if (steam_appid != 0 && try_unlisted) {
      if (win_dxvk_d3d11) {
        out.win_dxvk_d3d11_auto = true;
        out.layer_profile = win_dxvk_trial_profile();
        out.description = "not on the list - trying Windows DXVK D3D11 auto profile (BDA_DIFF=ignore, VRAM_SPECTATOR=1, VRAM_LAZY=1, VRAM_MINHEAP=1)";
      } else {
        out.layer_profile = trial_profile();
        out.description = "not on the list - trying with conservative settings";
      }
      return out;
    }
    return out;
  }

  /// 這款遊戲要下發給 layer 的完整設定（共同設定＋遊戲專屬）。不在白名單（或非指定平台）回空字串。
  inline std::string layer_profile(uint32_t steam_appid, platform_e platform = kCurrentPlatform) {
    const profile_t *p = find(steam_appid, platform);
    if (!p) {
      return {};
    }
    return std::string(kCommonLayer) + p->layer;
  }

}  // namespace vr::dualgpu
