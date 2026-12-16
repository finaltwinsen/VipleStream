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
#include <cstddef>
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

  /// 直接用 Vulkan 畫的 Unity 遊戲（不經 DXVK）：保守設定之外要指定引擎名稱，layer 才會啟用原生 Vulkan 的分眼（§DUAL-NVK）
  inline constexpr const char *kNativeVulkanUnityLayer =
    "VIPLE_MIRROR_VRAM_SPECTATOR=0\n"
    "VIPLE_MIRROR_VRAM_LAZY=0\n"
    "VIPLE_MIRROR_VRAM_MINHEAP=1\n"
    "VIPLE_MIRROR_SPECTATOR_HZ=0\n"
    "VIPLE_MIRROR_MP_ENGINE=Unity\n";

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
    // Windows 另列一筆（下面 12-16 那段），設定不同
    {494150, "The Thrill of the Fight", "emulated", platform_e::linux_os,
     "VIPLE_MIRROR_BDA_DIFF=ignore\n"
     "VIPLE_MIRROR_MVS=2\n"
     "VIPLE_MIRROR_VRAM_SPECTATOR=0\n"
     "VIPLE_MIRROR_VRAM_LAZY=0\n"
     "VIPLE_MIRROR_VRAM_MINHEAP=0\n"},
    // ── 以下 12-08 冒煙測試（模擬頭盔、每眼 1440@90、各 5 分鐘），都是 DXVK／D3D11 經 xrizer ──
    // Moss 兩款 12-08 曾因測試主機整機斷線拿掉，查明原因後重新加入，見下面 12-10 那段
    // Unity：立體繪圖一次畫兩眼，layer 改寫出單眼版（MVS 統計：立體繪圖層全部分眼）
    {810500, "PowerBeatsVR", "smoke", platform_e::linux_os, kTrialLayer},
    {2494440, "Toy Trains", "smoke", platform_e::both, kTrialLayer},
    {3133010, "Tiny Flock", "smoke", platform_e::both, kTrialLayer},
    // Windows 12-16 起（原本開場當掉：runtime 沒列 D3D12 擴充，OVRPlugin 初始化失敗）
    {2899670, "Sword Trip", "smoke", platform_e::both, kTrialLayer},
    // ── 12-10 遊戲庫全測（CachyOS 兩張 GTX 1660 Ti、模擬頭盔每眼 2160@144、選單畫面；Windows host 真頭盔）加入 ──
    // 都用保守設定（kTrialLayer）；Windows 的 DXVK D3D11 遊戲在 smoke 等級另外疊 kWinDxvkTrialLayer（select_layer_profile）。
    // Moss／Moss: Book II（Unreal，兩眼並排、instanced stereo，§SBS-ISR 起才分得開）：12-08 拿掉的原因是測試主機兩次整機斷電，
    // 後來查明是那台的電源（450 W、兩張卡共用一條分岔供電線、同時滿載的瞬間功耗），與遊戲無關；12-10 Linux 雙卡分眼 93%／85%、
    // 先前的逐像素核對 0 差異。Windows 12-16 起：分眼與 NVAPI 重複載入驅動都修好，見下面
    {846470, "Moss", "smoke", platform_e::both, kTrialLayer},
    {2059670, "Moss: Book II", "smoke", platform_e::both, kTrialLayer},
    // All-In-One Sports VR 分眼 95%～96%、Pixel Dungeon VR 98%（Linux 與 Windows 都跑過）
    {1514840, "All-In-One Sports VR", "smoke", platform_e::both, kTrialLayer},
    {3063750, "Pixel Dungeon VR", "smoke", platform_e::linux_os, kTrialLayer},
    // Dance Dash 分眼約 55%（Linux 與 Windows）
    {2005050, "Dance Dash", "smoke", platform_e::both, kTrialLayer},
    // 僅限 Windows：DeoVR 99.6%（Windows 已驗過，Linux 沒測）
    {837380, "DeoVR Classic - VR Video Player", "smoke", platform_e::windows, kTrialLayer},
    // The Light Brigade: Definitive Edition（12-10 使用者新裝）：Linux 雙卡分眼 70.6%、Windows 72%，兩邊畫面都正確
    {1579880, "The Light Brigade: Definitive Edition", "smoke", platform_e::both, kTrialLayer},
    // Hellsweeper VR：vrmanifest 同時登記 /VR 與 /openxr，Windows 2.0.569 起照 vrmanifest 走 /openxr；
    // Linux 雙卡分眼 83.0%（模擬頭盔），Windows 83.1%（真頭盔），兩邊畫面都正確
    {1341490, "Hellsweeper VR", "smoke", platform_e::both, kTrialLayer},
    // ── 12-16 Windows host（5060 Ti＋1660 Ti）真頭盔 144 Hz、無人操作、各 5 分鐘、三個檢查點換畫面，2.1.19 ──
    // 整場雙卡、兩眼一致：Moss 分眼 95%、120 fps；Moss: Book II 71%、88 fps；Sword Trip 81%、120 fps；The Thrill of the Fight 91%、144 fps；
    // The Light Brigade 99%、108 fps；All-In-One Sports VR 96%、140 fps；Eleven Table Tennis 62%、142 fps。
    // 沒列 Arizona Sunshine Remake（2897700）：畫面正確、分眼 70%，但 60 fps 比 SteamVR 單卡（109）慢，瓶頸在 1660 Ti；等兩張相同的卡再測
    {494150, "The Thrill of the Fight", "smoke", platform_e::windows, kTrialLayer},
    // 12-17 原生 Vulkan 的 Unity：Windows（5060 Ti＋1660 Ti，真頭盔）在關卡裡跑了 4 分鐘，144 fps、分眼 87% 以上、兩眼一致；
    // 與 SteamVR 單卡的畫面一致。Linux（兩張 1660 Ti，模擬頭盔）開頭畫面 5 分鐘 144 fps、分眼 87%
    {2482940, "Little Nightmares VR: Altered Echoes", "smoke", platform_e::both, kNativeVulkanUnityLayer},
    // The Forest：用到 transform feedback（§DUAL-XFB，2.1.20 起第二張卡也補做）。主選單 144 fps、分眼 84% 以上，Linux 跑滿 5 分鐘
    {242760, "The Forest", "smoke", platform_e::both, kTrialLayer},
    // Arizona Sunshine Remake：只列 Linux。12-17 兩張 1660 Ti（模擬頭盔）各 5 分鐘：雙卡 78 fps、分眼 70%，單卡 41 fps。
    // Windows（5060 Ti＋1660 Ti）雙卡 60 fps 比 SteamVR 單卡 109 慢，見上
    {2897700, "Arizona Sunshine Remake", "smoke", platform_e::linux_os, kTrialLayer},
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

  // ── 兩份「不要試」的清單（2026-12-16，CachyOS 真頭盔實測 2.1.16）───────────────────────
  //
  // 白名單是「驗過、可以自動開」；下面兩份是「驗過、確定不行」。寫法照白名單：appid、名稱、適用平台、原因（英文，會進 log
  // 與 decide() 的 reason）。拿掉一款之前要有新的實測（layer 或遊戲更新後重跑）。

  struct excluded_t {
    uint32_t steam_appid;
    const char *name;
    platform_e platforms;
    const char *why;  ///< 一句英文，不可含 classify_unavailable_reason() 拿來認其他類別的字（"NVIDIA GPU"、"different GPUs" 等）
  };

  /// 「不適合雙卡」：遊戲本身跑得起來，但 layer 分不開兩眼，雙卡只會更慢。client 選「啟用」（強制）也不走雙卡
  /// （vr_dualgpu_decision.h 的 decide()；開發開關 vr_dual_eye 不受限，改 layer 的人要能拿它重現）。
  inline constexpr excluded_t kDualUnsuitable[] = {
    // Unity 多 pass：場景先畫進中間貼圖，再用一筆 draw 貼到眼睛貼圖（不是 resolve），layer 認不出中間貼圖的眼別。
    // 12-16：每幀 191 筆 draw 只有 4 筆分到單眼（左眼=2 右眼=2 其他=187，both=187）、分眼 1～2%，50 fps、兩張卡都沒滿；
    // 12-10（模擬頭盔）單卡 87.4 fps、雙卡 66.8 fps。兩個平台的 layer 是同一套判斷
    {898580, "Premium Bowling", platform_e::both, "it renders both eyes through intermediate textures the layer cannot attribute to an eye, so two cards are slower than one"},
    // 同一種畫法（中間貼圖）。12-17 Windows 真頭盔 5 分鐘：畫面正確、142 fps，但每幀 182 筆 draw 有 180 筆兩張卡都畫（分眼 1%），
    // 1660 Ti 白忙 47%、75 W；SteamVR 單卡本來就有 141.5 fps
    {327140, "Tilt Brush", platform_e::both, "it renders both eyes through intermediate textures the layer cannot attribute to an eye, so the second card adds no speed"},
    // 12-16 真頭盔：Windows（5060 Ti＋1660 Ti）分眼 39%、1660 Ti 95%，17～22 fps，SteamVR 單卡 67 fps；右眼偏暗、少了陰影（一致性檢查每次都抓到，
    // 兩眼平均 46／17）。更早一場第二張卡的 6 GB 用完、擷取環建不起來。CachyOS（兩張 1660 Ti）分眼 11%、17 fps
    {805550, "Assetto Corsa Competizione", platform_e::both, "most of its passes run on both cards, the second card runs short of memory and the right eye loses shadows"},

    // 12-17 使用者回報、host 實測：遊戲裡的影片（Unity VideoPlayer，另一個 D3D11 裝置解碼、共用貼圖交過來）在 Windows 的 DXVK 上
    // 兩眼都不見，SteamVR 單卡正常。DXVK 開共用貼圖要靠 Wine 專用的介面，原生 Windows 沒有。Pixel Dungeon 的教學看板是空的、
    // 指到有預覽影片的選項時選項消失；PowerBeatsVR 用同一套（layer log 看得到 8 支影片），沒有逐一比對畫面。
    // Linux（Proton）沒有這個問題。DXVK 補好之後重測再放回白名單
    {3063750, "Pixel Dungeon VR", platform_e::windows, "its in-game videos are missing when it does not run through SteamVR"},
    {810500, "PowerBeatsVR", platform_e::windows, "its in-game videos are missing when it does not run through SteamVR"},

    // 12-10 與 12-16（兩次）都一樣：Windows 上經 DXVK＋OpenComposite 開，遊戲從頭到尾沒有呼叫自己的 VR_Init，30 秒後自己結束（沒有當掉）。
    // SteamVR 單卡正常（72 fps）。原因沒查到；列在這裡讓「啟用」也直接走 SteamVR，不要每次都開不起來
    {391220, "Rise of the Tomb Raider", platform_e::windows, "it quits before starting VR when it does not run through SteamVR"},
  };

  /// 「這個平台無法以 VR 啟動」：開場前檢查（PRECHECK）就回報不支援，不讓頭盔等到逾時。
  /// 目前只有 Linux 的場次（vr_orchestrator.cpp 的 linux_attempt）會查；Windows 另有 SteamVR 那條路，還沒有這種案例。
  inline constexpr excluded_t kVrUnlaunchable[] = {
    // 12-10（單卡）與 12-16（雙卡）都一樣：Steam 以 steam://launch/1659040/VR 開，遊戲以平面模式起來（D3D12／vkd3d），
    // 行程裡從頭到尾沒有載入 OpenVR（沒有 xrizer 初始化、沒有 xrCreateInstance），等滿 90 秒逾時。要在遊戲裡切到 VR
    {1659040, "HITMAN World of Assassination", platform_e::linux_os, "it starts in flat-screen mode under Proton and never loads OpenVR"},
  };

  namespace detail {
    template<std::size_t N>
    inline const excluded_t *find_excluded(const excluded_t (&list)[N], uint32_t steam_appid, platform_e platform) {
      if (steam_appid == 0) {
        return nullptr;
      }
      for (const excluded_t &e : list) {
        if (e.steam_appid == steam_appid && (e.platforms & platform) != platform_e::none) {
          return &e;
        }
      }
      return nullptr;
    }
  }  // namespace detail

  /// 這款遊戲在指定平台是否列為「不適合雙卡」；不在清單回 nullptr
  inline const excluded_t *find_dual_unsuitable(uint32_t steam_appid, platform_e platform = kCurrentPlatform) {
    return detail::find_excluded(kDualUnsuitable, steam_appid, platform);
  }

  /// 這款遊戲在指定平台是否列為「無法以 VR 啟動」；不在清單回 nullptr
  inline const excluded_t *find_vr_unlaunchable(uint32_t steam_appid, platform_e platform = kCurrentPlatform) {
    return detail::find_excluded(kVrUnlaunchable, steam_appid, platform);
  }

  /// decide() 的 reason 與 log 用。開頭的固定字串是 classify_unavailable_reason() 認的（對到「這款遊戲不支援」）
  inline constexpr const char *kDualUnsuitablePrefix = "this game is not suited to one GPU per eye";

  inline std::string dual_unsuitable_reason(const excluded_t &e) {
    return std::string(kDualUnsuitablePrefix) + " (" + e.name + ": " + e.why + ")";
  }

  /// PRECHECK 回報與 STATE ERROR 的原因字串
  inline std::string vr_unlaunchable_reason(const excluded_t &e) {
    return std::string(e.name) + " cannot start in VR on this host: " + e.why;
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
