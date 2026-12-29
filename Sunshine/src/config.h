/**
 * @file src/config.h
 * @brief Declarations for the configuration of Sunshine.
 */
#pragma once

// standard includes
#include <bitset>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// local includes
#include "nvenc/nvenc_config.h"
#include "vr/vr_av1_policy.h"
#include "vr/vr_compat.h"
#include "vr/vr_win_runtime_policy.h"

namespace config {
  // track modified config options
  // VipleStream §S1-02（K25）：這裡只存「可以寫進 log 的值」（loggable_value 的結果），
  // 機密鍵存的是 `<redacted len=N>`。它只用於 main.cpp 在 logging::init() 之後重印，
  // 設定解析一律用 apply_config 收到的 vars 原值，不從這裡讀。
  inline std::unordered_map<std::string, std::string> modified_config_settings;

  /**
   * @brief VipleStream §S1-02（K25）：設定鍵是否為機密（值一律不得進 log 或 stdout）。
   *
   * 判定不分大小寫：完全等於 `relay_psk`、`relay_url`，或以 `_psk`、`_password`、
   * `_secret`、`_token`、`_key` 結尾。
   */
  bool is_secret_key(std::string_view name);

  /**
   * @brief VipleStream §S1-02（K25）：回傳可以寫進 log 的值。
   *
   * 機密鍵回 `<redacted len=N>`（N＝原值的位元組數），其餘鍵回原值。已經是這個佔位字串的值
   * 原樣返回（冪等），所以 main.cpp 重印 modified_config_settings 時再套一次，長度也不會
   * 變成佔位字串自己的長度。
   */
  std::string loggable_value(std::string_view name, std::string_view value);

  // VipleStream §CFG.defer: logging::init() 在 config::parse() 之後才跑
  // （main.cpp 的 parse 在 init 之前幾行），在那之前 BOOST_LOG 只會流向 Boost 的
  // 隱含 console sink，永遠進不了 sunshine.log（以 Windows 服務執行時等於完全看不到）。
  // 設定解析期間產生的警告先存進這個緩衝區，由 main.cpp 在 logging::init() 之後補播 ——
  // 做法與上面的 modified_config_settings 一致。
  //
  // 不變條件：只在啟動時的主執行緒（config::parse -> apply_config）寫入，補播後清空，
  // 因此不需要加鎖。日後若讓 Web UI 執行緒也呼叫 apply_config，這裡要改成有鎖的容器。
  inline std::vector<std::string> deferred_config_warnings;
  /// §CFG-RETIRED：同上，但補寫成 info（已經拿掉的設定鍵：不是錯，只說明它沒有作用了）。不變條件同上
  inline std::vector<std::string> deferred_config_notes;

  struct video_t {
    // ffmpeg params
    int qp;  // higher == more compression and less quality

    int hevc_mode;
    int av1_mode;

    int min_threads;  // Minimum number of threads/slices for CPU encoding

    struct {
      std::string sw_preset;
      std::string sw_tune;
      std::optional<int> svtav1_preset;
    } sw;

    nvenc::nvenc_config nv;
    bool nv_realtime_hags;
    bool nv_opengl_vulkan_on_dxgi;
    bool nv_sunshine_high_power_mode;

    struct {
      std::string preset;  ///< FFmpeg *_nvenc 的 preset 名稱「p1」～「p7」（數字值在 FFmpeg 9 改過，不可用數字）
      int multipass;
      int h264_coder;
      std::optional<int> spatial_aq;  ///< FFmpeg *_nvenc 的 spatial-aq；沒有值＝不送這個選項（nvenc/nvenc_ffmpeg_opts.h）
      int vbv_percentage_increase;
    } nv_legacy;

    struct {
      std::optional<int> qsv_preset;
      std::optional<int> qsv_cavlc;
      bool qsv_slow_hevc;
    } qsv;

    struct {
      std::optional<int> amd_usage_h264;
      std::optional<int> amd_usage_hevc;
      std::optional<int> amd_usage_av1;
      std::optional<int> amd_rc_h264;
      std::optional<int> amd_rc_hevc;
      std::optional<int> amd_rc_av1;
      std::optional<int> amd_enforce_hrd;
      std::optional<int> amd_quality_h264;
      std::optional<int> amd_quality_hevc;
      std::optional<int> amd_quality_av1;
      std::optional<int> amd_preanalysis;
      std::optional<int> amd_vbaq;
      int amd_coder;
    } amd;

    struct {
      int vt_allow_sw;
      int vt_require_sw;
      int vt_realtime;
      int vt_coder;
    } vt;

    struct {
      bool strict_rc_buffer;
    } vaapi;

    struct {
      int tune;  // 0=default, 1=hq, 2=ll, 3=ull, 4=lossless
      int rc_mode;  // 0=driver, 1=cqp, 2=cbr, 4=vbr
    } vk;

    std::string capture;
    std::string encoder;
    std::string adapter_name;
    std::string output_name;

    struct dd_t {
      struct workarounds_t {
        std::chrono::milliseconds hdr_toggle_delay;  ///< Specify whether to apply HDR high-contrast color workaround and what delay to use.
      };

      enum class config_option_e {
        disabled,  ///< Disable the configuration for the device.
        verify_only,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_active,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_primary,  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
        ensure_only_display  ///< @seealso{display_device::SingleDisplayConfiguration::DevicePreparation}
      };

      enum class resolution_option_e {
        disabled,  ///< Do not change resolution.
        automatic,  ///< Change resolution and use the one received from Moonlight.
        manual  ///< Change resolution and use the manually provided one.
      };

      enum class refresh_rate_option_e {
        disabled,  ///< Do not change refresh rate.
        automatic,  ///< Change refresh rate and use the one received from Moonlight.
        manual  ///< Change refresh rate and use the manually provided one.
      };

      enum class hdr_option_e {
        disabled,  ///< Do not change HDR settings.
        automatic  ///< Change HDR settings and use the state requested by Moonlight.
      };

      struct mode_remapping_entry_t {
        std::string requested_resolution;
        std::string requested_fps;
        std::string final_resolution;
        std::string final_refresh_rate;
      };

      struct mode_remapping_t {
        std::vector<mode_remapping_entry_t> mixed;  ///< To be used when `resolution_option` and `refresh_rate_option` is set to `automatic`.
        std::vector<mode_remapping_entry_t> resolution_only;  ///< To be use when only `resolution_option` is set to `automatic`.
        std::vector<mode_remapping_entry_t> refresh_rate_only;  ///< To be use when only `refresh_rate_option` is set to `automatic`.
      };

      config_option_e configuration_option;
      resolution_option_e resolution_option;
      std::string manual_resolution;  ///< Manual resolution in case `resolution_option == resolution_option_e::manual`.
      refresh_rate_option_e refresh_rate_option;
      std::string manual_refresh_rate;  ///< Manual refresh rate in case `refresh_rate_option == refresh_rate_option_e::manual`.
      hdr_option_e hdr_option;
      std::chrono::milliseconds config_revert_delay;  ///< Time to wait until settings are reverted (after stream ends/app exists).
      bool config_revert_on_disconnect;  ///< Specify whether to revert display configuration on client disconnect.
      mode_remapping_t mode_remapping;
      workarounds_t wa;
    } dd;

    int max_bitrate;  // Maximum bitrate, sets ceiling in kbps for bitrate requested from client
    double minimum_fps_target;  ///< Lowest framerate that will be used when streaming. Range 0-1000, 0 = client's requested framerate.
    /// §LAT-2D（2026-11-05）：abr_cut_idr。2D（非 VR）ABR 降碼時要不要 reset 編碼器＋IDR（舊的快速收斂做法）。
    /// 預設 disabled＝比照 VR 平滑降碼：限速 15 Mbps A/B 裡平滑降碼不比 IDR 差，解除後恢復更乾淨（解碼 p95 18～70 → 約 1 ms），
    /// 塞車當下再送一張大 IDR 只會更塞。enabled＝舊行為
    bool abr_cut_idr = false;
    /// §FLAT-FRUC-SRV（2026-12-01）：flat_fruc_srv。平面串流的補幀——client 開了補幀並要求時，在編碼前
    /// 用原始畫面算動態向量、隨影像送出。預設開；只在 client 要求的場次才會做事。
    bool flat_fruc_srv = true;
    /// §FLAT-FRUC-SRV-AUTO（2026-12-02，診斷用）：故意在每幀向量計算後加延遲，模擬慢主機，驗證「自動停用／再試」。
    /// delay_secs = 0 表示整場都加延遲；> 0 表示只在前 N 秒加，之後恢復正常（同一場可看到停用後再試成功）。
    /// 正式使用保持 0（關閉）。
    int flat_fruc_srv_test_delay_ms = 0;
    int flat_fruc_srv_test_delay_secs = 0;
    /// §FLAT-FRUC-SRV Linux 診斷：協商成功但不送向量，用來驗證 client 超過 2 秒沒向量會停補、改收完整幀率。Windows 的估計器不讀這個值。
    bool flat_fruc_srv_test_suppress = false;
    /// （dev）dev_fps_change_fail（0 預設＝關）：串流中途改成這個幀率時假裝編碼器建不起來，驗 §REVIEW-1214 FPS-FALLBACK 的退回
    int dev_fps_change_fail = 0;
    /// §LINUX-VDISP（2026-12-07）：linux_virtual_display = auto|disabled。Linux 的 KDE Plasma（KWin Wayland）上，
    /// 平面串流時建一個依 client 解析度／更新率的虛擬螢幕來擷取，串流期間只留它（實體螢幕停用，結束後恢復）。
    /// auto＝環境支援就用（capture 沒設、kwin_virtual、kms、portal 時）；disabled＝照舊擷取實體螢幕。其他平台不讀。
    std::string linux_virtual_display = "auto";
  };

  struct audio_t {
    std::string sink;  ///< Audio output device/sink to use for audio capture
    std::string virtual_sink;  ///< Virtual audio sink for audio routing
    bool stream;  ///< Enable audio streaming to clients
    bool install_steam_drivers;  ///< Install Steam audio drivers for enhanced compatibility
  };

  constexpr int ENCRYPTION_MODE_NEVER = 0;  // Never use video encryption, even if the client supports it
  constexpr int ENCRYPTION_MODE_OPPORTUNISTIC = 1;  // Use video encryption if available, but stream without it if not supported
  constexpr int ENCRYPTION_MODE_MANDATORY = 2;  // Always use video encryption and refuse clients that can't encrypt

  struct stream_t {
    std::chrono::milliseconds ping_timeout;

    std::string file_apps;

    int fec_percentage;

    // Video encryption settings for LAN and WAN streams
    int lan_encryption_mode;
    int wan_encryption_mode;

    // VipleStream: NAT traversal
    std::string stun_server;   // default: "stun.l.google.com"
    std::string relay_url;     // signaling relay WebSocket URL (empty = disabled)
    std::string relay_psk;     // relay pre-shared key

    // VipleStream: UDP tunnel preference for this server.
    //   "auto"       — try direct → relay UDP → relay WS (default)
    //   "direct"     — never use relay for streaming (classic P2P only)
    //   "udp_tunnel" — always use relay UDP (useful for known-broken P2P paths)
    //   "ws_tunnel"  — always use relay WS (fallback when both direct and UDP fail)
    std::string udp_tunnel_mode;

    // VipleStream: MP-QUIC multipath transport
    // 2026-12-30 起預設開：用戶端的選項本來就預設關，要兩端都開才會用；主機預設關時，使用者照說明在用戶端打開也沒有作用
    bool mpquic_enabled = true;
    int mpquic_port = 48010;
    int mpquic_scheduler = 0;     // 0=auto, 1=min_rtt, 2=aggregate, 3=redundant, 4=ecf
    int mpquic_fec_floor = 1;     // minimum FEC % when QUIC is active (LAN mode)
    int mpquic_congestion = 1;    // 0=newreno, 1=bbr (default, bandwidth-based), 2=cubic
    int abr_floor_kbps = 1500;    // §ABR-FLOOR-DERP: AIMD 絕對下限（窄路徑 2-3Mbps goodput 要餵得飽）

    // §F7 送出 pacing：true = 依串流碼率 ×1.25 攤平每幀封包的送出節拍（見
    // stream.cpp [VIPLE-SMOOTH-PACING]），false = 上游的 ~800 Mbps 線速 burst。
    // 預設 false，等同舊版「沒設 VIPLE_SMOOTH_PACING 環境變數」的行為。
    // 環境變數 VIPLE_SMOOTH_PACING 只保留為 dev-only 覆寫（優先於這裡的值），
    // 在 apply_config 解析完 config 後套用，所以本欄位存的是最終生效值。
    bool smooth_pacing = false;

    // §CAP-PHASE（2026-11-11）：桌面擷取的節拍貼著畫面出現的時間（見 display_base.cpp）。預設開。
    bool capture_phase_lock = true;
  };

  /**
   * @brief VipleStream 2.0 §VR：PCVR 設定（docs/vr_architecture.md §3.4、§3.6）。
   *
   * 預設 disabled：VR session 一律回 VR_DISABLED，/serverinfo 不宣告 PCVR。
   * M1a 只有 stub（開發驗證用：沒有 SteamVR driver，VR session 直接擷取目前桌面、
   * 把 client 的 tracking 樣本回填進每一幀）。M1b 會再加 auto／enabled。
   */
  struct vr_t {
    enum class pcvr_e {
      disabled,  ///< 不接受 VR session
      stub,  ///< M1a 開發驗證：桌面擷取＋tracking 回聲
      enabled,  ///< M1b V5（S1-11）：真正的 PCVR（SteamVR driver＋display_vr_t＋編排器）（預設，2.0.0 發佈後改）
    };

    pcvr_e pcvr = pcvr_e::enabled;  ///< vr_pcvr
    /// vr_linux_capture：Linux PCVR 擷取（VXR1＋CUDA NVENC）。2026-12-07 起預設 enabled＝依環境自動：有 NVIDIA 卡、
    /// 擷取用的 PTX 在（vr_stub.cpp 的 pcvr_available()）才真的宣告 PCVR、列出 VR 遊戲、啟動編排器；disabled＝整個關掉。
    /// 所有平台都解析這個鍵，只有 Linux 會讀。
    bool linux_capture = true;
    /// vr_linux_capture_socket：Linux VR 擷取聽的 socket 路徑（絕對路徑）。空的＝預設 $XDG_RUNTIME_DIR/viple-vr/capture.sock。
    /// 同一台機器要另外開一個測試用的 server 時用：兩個 server 聽同一個路徑，後開的會把先開的那個 socket 檔換掉。
    std::string linux_capture_socket;
    /// vr_windows_runtime_path（§VR-WIN-RUNTIME，異色瞳 Windows M1/M2）：auto（預設）｜enabled｜disabled。
    /// auto＝只有這一場走一卡一眼時才用「我們的 OpenXR runtime＋CUDA 編碼」（單卡照舊走 SteamVR）；
    /// enabled＝遊戲可用時一律走這條路（含單卡）；disabled＝永不（也就沒有 Windows 一卡一眼）。
    /// 所有平台都解析這個鍵，只有 Windows 會讀。
    ::vr::win_runtime::mode_e windows_runtime_path = ::vr::win_runtime::mode_e::automatic;
    int intra_refresh_frames = 8;  ///< vr_intra_refresh_frames：LOSS 觸發的 intra-refresh wave 長度（2–60 幀）
    int intra_refresh_safety_ms = 2000;  ///< vr_intra_refresh_safety_ms：週期性 intra refresh 安全網（0 = 關閉；否則 500–10000 ms）
    /// vr_vsync_to_photons_us：HMD 的 Prop_SecondsFromVsyncToPhotons（µs）。SteamVR 依它決定遊戲的姿態要預測到多久之後。
    /// 0（預設）＝自動（§VR-PREDICT）：session 從「一個顯示週期＋30 ms」或上一個 session 學到的值開始，再依 client 回報的
    /// 姿態落後調整；1000–200000＝固定、不調。
    int vsync_to_photons_us = 0;

    /// §VR-LATCH-V2：vr_latch_mode。legacy＝M4a R3 原版；v2（2.0.30 起預設）＝相位取模、環狀中位數、anti-windup、目標 vr_latch_target_pct；
    /// v3（§VR-LATCH-V3）＝環狀中位數＋最短路徑、節拍閘門、積分保留並跨場沿用（src/vr/vr_latch.h）
    enum class latch_e {

      legacy,
      v2,
      v3,
    };

    latch_e latch_mode = latch_e::v2;
    /// vr_latch_target_pct：v2 的目標 slack，佔週期的百分比（25–65）。2026-12-20 起 v2 的相位估計改成最近 7 筆的環狀中位數，
    /// 沒有折返點的限制，預設 40 → 55、上限 50 → 65（目標 slack 越大，影像越早到、越不容易錯過 latch，代價是多等一點）
    int latch_target_pct = 55;
    /// §VR-LATCH-V3：vr_latch_target_v3_pct。v3 的目標（25–65）；0（預設）＝沿用 vr_latch_target_pct。
    /// 50 以上會把影像往「早到」那一側推，要先看過 client 的早到分佈再用。
    int latch_target_v3_pct = 0;
    /// §VR-LATCH-V3：vr_latch_ab（預設空＝關）。開發用的同場 A/B：`<秒>:<模式>:<target%>`（例 `60:v2:50`），每隔這麼多秒
    /// 在設定的模式與這裡指定的模式之間切換一次。原樣字串，格式錯誤要到 VR session 建立時才警告（stream.cpp）。
    std::string latch_ab;
    /// §VR-LATCH-V3／§VR-LATCH-V2-ACQ：vr_latch_acquire（2.0.30 起 enabled 預設；v3 與 v2 有作用，v2 只在開場）。enabled＝相位誤差大時把虛擬 vsync
    /// 的週期暫時改 ±vr_latch_acquire_ppm 一段算好的時間（burst），一次把相位移到位
    bool latch_acquire = true;
    int latch_acquire_ppm = 4000;  ///< vr_latch_acquire_ppm：burst 相對基準的週期修正量（1000–5000 ppm）
    /// §VR-BUFFER-REFILL（2026-10-29）：vr_buffer_refill（enabled 預設；vr_latch_mode = v2 才有作用）。client 開了緩衝
    /// （§VR-BUFFER）而它連續 2 秒幾乎都空著時，用一次 burst 把虛擬 vsync 的相位提前一整格——host 多送一張，緩衝補回來
    /// （不重複也不跳張）。disabled＝舊行為：緩衝空了只有延遲碰巧往下跳時才會補回來
    bool buffer_refill = true;
    /// §VR-PADMODE（2026-11-04）：vr_padmode（enabled 預設）。SteamVR 的場景程式是 Steam 商店沒有「Tracked Controller Support」的
    /// 遊戲（例：Assetto Corsa、ACC、GRIP——只吃手把或方向盤）時，另外插一支虛擬 Xbox 360 手把，把 Frame 兩手的狀態送過去；
    /// 兩支選單鍵長按 2 秒手動切換並記住。disabled＝不做（Frame 手把只交給 SteamVR）
    bool padmode = true;
    /// §VR-SHORTCUT：vr_shortcuts（預設空）。以 `;` 分隔，每項 `<appid>[,auto|vr|xbox|touch|direct] [參數]`。
    /// 把不在 steamapps.vrmanifest 的 Steam 遊戲當成 VR；參數只在 VR 啟動時經 `steam.exe -applaunch` 帶上，2D 啟動不變。
    /// auto＝照 §VR-PADMODE、vr＝一律 VR 手把、xbox＝一律手把模式、touch＝以 Touch 型別出現、direct＝§PALVR-DIRECT 這一場。
    /// `direct` 可與一個手把 token 並用（`1623730,xbox,direct`）。不合法的項目在套用設定時警告並略過。
    std::string shortcuts;
    /// §VR-LAUNCH-HOOK：vr_launch_hooks（預設空）。`;;` 分隔，每項 `<appid>|<延遲秒>|<指令列>`：VR 啟動該遊戲後隔幾秒以主控台使用者執行
    /// （例：注入 UEVR）。格式見 vr/vr_shortcuts.h 的 parse_hooks。
    std::string launch_hooks;
    /// §VR-MIC（2026-11-05）：vr_mic（enabled 預設）。頭盔麥克風寫進 host 的「Steam Streaming Microphone」（Steam 裝的虛擬裝置），
    /// 遊戲或 Discord 選「Microphone (Steam Streaming Microphone)」就收得到。disabled＝不宣告、收到也丟
    bool mic = true;
    /// §VR-RENDER-SCALE（2026-10-08）：vr_render_scale_pct。告訴 SteamVR 的建議算圖尺寸＝串流的每眼尺寸 × 這個百分比
    /// （50–250）。串流尺寸決定編碼、傳輸、解碼的負擔（也就是延遲），算圖尺寸決定畫面細節；Steam 內建串流是
    /// 算圖 2160、編碼寬度 1152。100＝舊行為（兩者相同）。§VR-RSCALE-AUTO 開著時這是「上限」：server 只會在這以下
    /// 依量到的幀時間自動調整（見 vr_render_scale.h）。
    int render_scale_pct = 100;
    /// §VR-RSCALE-AUTO（2026-12-02）：vr_render_scale_auto（auto 預設）。auto＝每款遊戲各自記住一個建議算圖比例，
    /// 依 server 量到的幀時間與掉幀自動升降（下降優先於降幀率：幀率與延遲不變，只犧牲清晰度）；fixed＝一律用
    /// vr_render_scale_pct，不自動調整。判斷在 src/vr/vr_render_scale_auto.h，記憶在設定目錄的 vr_render_scale.json。
    bool render_scale_auto = true;
    /// §VR-RENDER-CAP（2026-10-30）：vr_render_target_max。上面倍率算出來的每眼算圖尺寸上限（像素，不低於串流尺寸）。
    /// 倍率固定時串流尺寸一大算圖跟著暴增（每眼 2160 × 188%＝4060），較重的遊戲撐不住 144 fps；2700 約等於 Steam 內建串流的算圖。
    int render_target_max = 2700;
    /// §VR-DIRECT-KICK（2026-10-10）：vr_direct_kick（disabled 預設）。enabled＝host 直通落在「多一格」的時序（合成器送的是
    /// 遊戲上一格就交好的幀，多一個 host 週期的延遲）滿 3 秒時，bridge 自動讓 driver 的 PostPresent 立刻返回一小段
    /// （週期 × 1.25，夾在 20～40 ms），把它推回「等遊戲這一格」；之後確認有沒有成功，沒有就退避再試
    /// （判斷都在 src/vr/vr_direct_kick.h）。只在 host 的週期 ≥ 11 ms（約 90 Hz 以下，例如半速串流的 60 Hz）時動作。
    /// 2026-10-11 起判定要兩個量都成立：Present 落在格內的位置，加上擷取端交過來的回聲年齡（影像 Present 的時刻減掉
    /// 它用的姿態被發布的時刻；多一格時多將近一個週期，60 Hz 量到多 13 ms）——所以只有串流在擷取、影像對得到姿態時
    /// 才會動作。
    /// 開著時 WELCOME 會帶 dev 旗標（driver 才接受那個節拍模式）。只有 Windows 的 PCVR 會用到。
    bool direct_kick = false;
    /// §VR-HEAD-SMOOTH（2026-12-26；第二輪 2026-12-27）：vr_head_smooth（enabled 預設）。兩條頭盔路徑都套用頭部
    /// 位置與轉動的加速度修正（轉動也吃 vr_head_smooth，關掉時兩者都照舊）：
    ///   - 走我們自己 OpenXR runtime 的場次（雙卡／Linux 全部／Windows runtime 路徑）：server 從未扣 lead 的姿態時刻
    ///     估計頭部線加速度（相鄰樣本速度差分，一階平滑 30 ms、長度上限 20 m/s²）與世界座標角加速度（同一個
    ///     head_acc_t，上限 80 rad/s²），寫進共享追蹤區的 HeadAcc／HeadAngAcc 並帶 kHeadSmooth；runtime 用二次項
    ///     修正頭部位置，有角加速度時轉動用 qexp(ω·ec＋g·α·二次項)·q（回報給遊戲的角速度維持樣本的 ω）。
    ///   - Windows SteamVR 場次（§VR-HEAD-PREDICT，2026-12-27）：server 的 session config 設
    ///     VRIPC_POSE_F_HEAD_PREDICT（pose_flags bit6），driver 的 hmd_predictor_t 用同一份 head_acc_t 估線加速度與
    ///     角加速度，把回報速度與位置改成 P(E)＝x＋v·E＋g·½·a·E² 的斜率／截距、轉動回報 Q(E)＝exp(ω·ec＋g·α·二次項)·q
    ///     的 q'＝exp(−ω'·(E_s−s))·Q(E_s) 與斜率 ω'；E>90 ms 時預推 s 秒並把 poseTimeOffset 加 s，讓 SteamVR 剩下的
    ///     外插 ≤60 ms；樣本替換落差用 τ＝0～20 ms 接軌。disabled＝flags／旗標不設、gain＝0，兩條路徑都照舊等速外插
    ///     （SteamVR 場次輸出逐位相同）。
    /// 為什麼要開：SteamVR／runtime 都只照速度等速外插，區網 E 約 20 ms；外地線路約 89 ms 而且每張在 77～100 ms
    /// 之間變，漏掉的 ½·a·E² 跟著跳（位置抖動中位數 3.6 mm）；上行停頓 50～120 ms 時 E 撞到 100 ms 上限、位置凍住，
    /// 樣本補到後一次跳回（p95 24.5 mm）。轉動只補等角速度漏掉 ½·α·E²（快速轉頭角度誤差 7.6→4.2 度）。估計在
    /// src/vr/head_acc.h（head_acc_t，runtime 與 driver 共用）。設定在場次開始時讀，改值下一場生效（與
    /// vr_ctrl_extrap_ms 等 pose_flags 一樣）。
    bool head_smooth = true;
    /// §VR-HEAD-SMOOTH：vr_head_accel_gain（0–100 的整數百分比，預設 70）。是加速度二次項的比例（線加速度與角加速度
    /// 共用；0＝不用加速度、100＝完全照估計值修正）：runtime 寫進 HeadAcc::gain＝百分比/100；SteamVR 場次寫進 session
    /// config 的 head_accel_gain_pct 位元組（0＝driver 用預設 70、1–100＝百分比、255＝明確的 0%）。只有 vr_head_smooth
    /// 開著時有作用；改值下一場才生效。
    int head_accel_gain = 70;
    /// §VR-A-KICK 的實驗（dev，2026-10-10）：vr_dev_kick_every_s（0 預設＝關，5–600）。每隔這麼多秒讓 driver 的 PostPresent
    /// 立刻返回 vr_dev_kick_ms 毫秒（1–200，預設 20），用來確認 host 直通的時序能不能由「多一格」推回「等遊戲這一格」
    /// （docs/steam_frame_client.md「host 直通時的兩種時序」）。開著時 WELCOME 會帶 dev 旗標（driver 才接受這個節拍模式）。
    int dev_kick_every_s = 0;
    int dev_kick_ms = 20;
    /// （dev）vr_dev_haptic_every_ms（0 預設＝關，20–60000）：每隔這麼多毫秒送一次短震動給頭盔，左右手輪流。
    /// 用來在沒有人玩的場次驗震動的傳送路徑，例如控制連線斷掉期間改走影像連線（§VR-CTRL-DOWN-S2C）。
    int dev_haptic_every_ms = 0;
    /// §PALVR-DIRECT（dev）：vr_dev_palvr_barcode（0＝關）。1–10000＝每這麼多幀印一行條碼統計。
    /// 大於 0 時 server 會把 palvr bridge 留著，沒有頭盔樣本就寫合成姿態，讓探針不必開遊戲。說明在 docs/specs/palvr_direct_submit.md。
    int dev_palvr_barcode = 0;
    /// §VR-RAWDUMP（dev，2026-10-29）：vr_dev_rawdump = <開始秒>:<張數>（預設空＝關）。VR 擷取收到第一張影像後第 <開始秒> 秒起，
    /// 把 driver 交來的原始畫面（編碼前、BGRA 8-bit、打包尺寸）連續存 <張數> 張到 config 目錄的 rawdump_<寬>x<高>_<張數>f.bgra。
    /// 先在 GPU 複製到 staging 貼圖、抓滿才讀回寫檔（寫檔那幾秒擷取會停）。給離線比較編碼器用
    std::string dev_rawdump;
    /// §VR-NETBENCH（2026-11-08）：vr_netbench_clip＝VR 網路測試播放的片段（.mp4，HEVC／H.264，兩眼左右並排）。
    /// 預設空＝config 目錄的 netbench/clip.mp4。檔案存在時 VR 應用清單多一個「VR Network Test」
    std::string netbench_clip;

    /// §VR-CTRL-OFFSET：vr_ctrl_pose_offset（enabled 預設）。enabled＝控制器也設 poseTimeOffset（driver pose_flags bit0）
    bool ctrl_pose_offset = true;

    /// §VR-ANGVEL-LOCAL：vr_angvel_local（2.0.30 起 enabled 預設）。enabled＝driver 把 client 的世界座標角速度轉成機體座標再交給
    /// SteamVR（pose_flags bit2；SteamVR 把 vecAngularVelocity 當本地座標，10-05 vr_probe --mode predict 實測）
    bool angvel_local = true;

    /// §VR-ABR-FAST（2026-10-30）：vr_abr_fast（enabled 預設）。enabled＝VR 反應式快速降碼率（學 Steam 策略）；
    /// disabled＝完全舊行為。
    bool abr_fast = true;

    /// §ABR-ADAPT（2026-11-03）：vr_abr_ceiling_kbps（150000 預設；0＝關，10000–400000）。VR 開了快速碼率控制時，編碼器以
    /// max(client 設定碼率, 這個值) 初始化（決定 level／tier 與碼率上限），client 設定的碼率只當起始值；實際碼率由控制器依鏈路容量、
    /// 畫質飽和（QP）與 client 解碼負載決定。level 在 session 開始時就鎖住（§SF-PARAMSETS），所以上限只能在這裡先給夠。
    /// Intel、AMD 與 Media Foundation 除外：改碼率要重建編碼器，照 qsv_rebuild_policy.h 的 vr_open_kbps() 建立。
    int abr_ceiling_kbps = 150000;

    /// §VR-HOTSPOT-AUTO（2026-10-30）：vr_hotspot_autoconnect。enabled（預設）＝收到頭盔熱點 TLV 時
    /// 自動以 Windows Native Wifi API 挑選可見該 SSID 且未連線的無線網卡設定 all-user profile 並連線。
    bool hotspot_autoconnect = true;

    /// §HOTSPOT-BORROW（2026-12-13）：vr_hotspot_borrow_wifi（只有 Linux 用）。enabled（預設）＝沒有閒著的無線網卡時，
    /// 借用已經連著別的網路的那張去加入頭盔熱點——前提是這一場 client 的路徑不在那張卡上、而且那條路徑活著（例如 client 走有線）。
    /// 串流結束把那張卡接回原本的連線。disabled＝只用閒著的無線網卡（2.0.466 起的舊行為）。
    bool hotspot_borrow_wifi = true;

    /// §VR-HOTSPOT-WATCHDOG（2026-10-31）：vr_hotspot_restart_max。VR 串流中，連頭盔熱點的那張網卡斷線連續
    /// 30 s 就重啟網卡（停用再啟用驅動），每場最多這麼多次、兩次間隔至少 2 min；0＝不重啟。
    /// 上限要小：USB 裝置連續軟體重置可能卡成 Port Reset Failed，只剩實體重插救得回來。
    int hotspot_restart_max = 2;

    /// §VR-HAPTIC-REDUNDANT（2026-10-31）：vr_haptic_redundancy。enabled（預設）＝HAPTIC S2C 採用 0/8/20 ms
    /// 三次冗餘發送，並在 multilink_ctrl 啟用時鏡像至每條活連線；disabled＝舊行為（單次發送、只走 ENet）。
    bool haptic_redundancy = true;

    /// §VR-ML-HOTADD（2026-10-31）：vr_multilink_hotadd。enabled（預設）＝串流中途新出現的網卡（插上適配器、主機連上頭盔
    /// 熱點）會加入多連線，死掉的連線可重新綁定；disabled＝只在串流開始時建立連線（舊行為）。
    bool multilink_hotadd = true;

    /// §VR-STALE-HOLD／§VR-STALE-BLEND（2026-10-31）：vr_stale_policy。blend（預設）＝平滑混合＋速度衰減；
    /// hold＝100 ms 內的空窗保留速度與 offset（driver pose_flags bit1）
    /// §VR-STALE-COAST（2026-11-13）：coast＝空窗 60 ms 內照最後的速度等速前進、之後 40 ms 降到 0，重送與恢復都接在
    /// 同一條軌跡上。修 blend 進 stale 時把姿態往回拉「速度×25～50 ms」、25 ms 就開始把速度壓到 0、恢復時持續落後這三點
    /// （外出經 VPN、上行有空檔時拍子亂跳）。2026-11-14 起是預設：單元測試（SteamVR 的外插語意、掉包型與成批到達的空窗）
    /// 與區網無人實測（每 540 ms 斷 40 ms：恢復時的落差 blend 中位數 5.2 mm、coast 0.8 mm）都過；blend 留著當對照
    enum class stale_e {
      blend,

      legacy,
      hold,
      coast,
    };

    stale_e stale_policy = stale_e::coast;

    /// §VR-CTRL-EXTRAP（2026-11-13）：vr_ctrl_extrap_ms＝auto（預設）或 0～50。SteamVR 只有一個預測時間（HMD 的
    /// vsync-to-photons），我們為了讓頭對上串流畫面顯示的時刻把它設成 30～60 ms，控制器也跟著被外插到那裡：頭盔已經
    /// 預測了約 24 ms 之後，SteamVR 再用「回報當下的速度」直線外插 18～25 ms（區網）／45～55 ms（外出），而且回給遊戲的
    /// 速度不跟著外插。揮拍是高加速度的動作——位置被直線延伸、速度卻是舊的，桌球的力道與方向因此忽大忽小
    /// （頭盔直接執行遊戲時只有前面那 24 ms）。設成數值＝SteamVR 對控制器最多只外插這麼多毫秒（0＝遊戲拿到的就是頭盔
    /// 預測的姿態與同一時刻的速度；代價：畫面上的手比實際晚被砍掉的那一段）。auto＝不限制＝現況。還沒配戴驗過，預設不變。
    /// 2026-11-14：auto（−2，預設）＝上限 20 ms——區網本來就只外插約 20 ms，等於不變；外出時外插 45～55 ms，砍到 20 ms。
    /// unlimited（−1）＝不限制（2.0.186 之前的行為）
    int ctrl_extrap_ms = -2;
    /// §VR-EDGE-HOLD（2026-11-14）：vr_edge_hold_ms（0 或 4～30，預設 12）。按鍵或扳機／握把的變化比平常晚到（上行有空窗）時，
    /// 那一筆樣本寫給 driver 之後這麼多毫秒內不寫沒有變化的樣本——遊戲下一格同時讀到這個變化和「變化那一刻」的手，
    /// 而不是空窗結束時最新的手（拋球：放開扳機之後手馬上停住，晚幾十毫秒看到放開，球就拋不起來）。0＝關。
    /// 規則與依據見 src/vr/vr_edge_hold.h
    int edge_hold_ms = 12;

    /// §VR-MULTILINK：vr_multilink。disabled（預設）＝單一路徑，行為與之前相同；
    /// all＝client 的每張網卡各一條連線，影像、音訊、追蹤每條各送一份（送不動的連線會自動暫停送影像）；
    /// primary＝連線照建、追蹤與音訊每條都送，但影像只走 session 本身那條（其餘待命）。
    /// 只有 client 也支援時才會啟用（/launch 協商）。
    enum class multilink_e {
      disabled,
      all,
      primary,
      automatic,  ///< auto：session 本身那條先送，其餘量到夠快才送影像；送不動的退回量測
      always,  ///< always：每條都一直送，送不完的批次過期就丟，不暫停任何一條（2026-10-07 對照 Steam 的做法）
    };

    /// 2026-10-29：預設改 auto（使用者指示「以後預設都是多連線」）。頭盔只有一顆無線電、家用 Wi-Fi 與熱點輪流切頻道，
    /// 兩條各送一份才能讓空檔互補（Steam 內建串流也是這樣做）；auto 先量第二條的速率、送不動就退回量測
    multilink_e multilink = multilink_e::automatic;

    /// §VR-LINK-CTRL：vr_multilink_ctrl（2026-10-29 起 enabled 預設，跟著多連線一起開）。enabled＝client 也支援時，時間敏感的控制訊息走連線：
    /// client 的 LOSS／LATCH 在每條已確認的連線各送一份，server 的 REFRESH_START 也是。session 位址那條鏈路
    /// 變弱時，掉幀的恢復不再被它拖住（2026-10-07 頭盔實測：走開後 LOSS 送不到，退回 IDR 花了 832 ms）。
    bool multilink_ctrl = true;
    /// §VR-LINK-REPAIR：vr_multilink_repair（2026-10-29 起 enabled 預設；要 vr_multilink_ctrl 也開）。enabled＝server 保留最近
    /// 幾幀已加密的封包，client 回報某個 FEC block 缺哪些 shard 時原樣補送。
    bool multilink_repair = true;
    /// §VR-REPAIR-RTT（2026-10-10）：vr_multilink_repair_rtt（disabled 預設；要 vr_multilink_repair 也開）。enabled＝client
    /// 也支援時，補包的門檻、等待上限與重報由 client 照它量到的往返時間決定（只在一條連線送影像時），server 對這種回報
    /// 把年齡上限由三個幀週期放寬到 100 ms。原本這幾道上限都用幀週期訂，往返 10 ms 上下、120 Hz 時補包多半趕不上。
    /// 關著時（或 client 不支援）兩端的行為與之前完全相同。
    bool multilink_repair_rtt = false;
    /// §VR-REPAIR-WAN（2026-11-15）：vr_multilink_repair_far（enabled 預設；要 vr_multilink_repair 也開）。往返時間的補包規則
    /// 只用在原本規則不補的路徑上（往返比一個半幀週期長：遠端）。原本那種路徑缺一個封包就是一次 intra refresh（恢復 120～190 ms、
    /// 破圖）；補一輪是 30～45 ms 的定格、畫面乾淨。區網（原本規則會補的）完全不變。vr_multilink_repair_rtt = enabled 時
    /// RTT 規則到處都用，這個選項沒有作用。只有認得這個限制的 client（2.0.202 起）才會啟用
    bool multilink_repair_far = true;
    /// §PERF-1113：vr_multilink_uso（enabled 預設）。enabled＝多連線的影像整批一次系統呼叫送出（Windows USO），
    /// 不支援或送失敗的連線自動退回逐包。線上封包不變。2026-12-25 A/B（平面 4K60、兩條連線）：主機行程的 CPU
    /// 53～56% → 15～24%，都沒有掉幀；VR 開關也沒有差別 → 預設開
    bool multilink_uso = true;
    /// §VR-PACE（2026-11-13）：vr_pace_spread_pct（0～95，預設 0）。多連線送影像時，把每一幀的封包平均攤開在
    /// 「串流幀週期 × 這個百分比」內送；0＝一次送完。線路有每秒數次、每次幾毫秒的全斷時（外出經 VPN 實測），攤開後
    /// 每次中斷只損失一小部分、FEC 補得回來；代價是幀尾晚這麼久到齊（72 fps、85% ≈ 11.8 ms）。區網不需要
    /// §VR-PACE-AUTO（2026-11-14）：−1＝auto（預設）。由線路狀況自動開關：只有一條連線在送、沒有補包請求、救不回的 block
    /// 持續出現才開（比例照幀週期算，攤開約 6.5 ms），連續兩分鐘乾淨才關；條件與依據見 src/vr/vr_pace_auto.h。
    /// 0＝固定關；1～95＝固定開在這個比例（對照測試用）
    int pace_spread_pct = -1;
    /// §VR-PACE-AB（2026-11-13，對照測試用）：vr_pace_ab_s（0 或 10～600，預設 0）。vr_pace_spread_pct 有設時，同一場內每這麼多秒
    /// 在「攤開」與「一次送完」之間輪流（從攤開開始），每次切換印一行 [VIPLE-VR-LINK] pacing A/B。0＝不切換
    int pace_ab_s = 0;

    /// 開發用：vr_multilink_fault = <linkId>:<on_ms>:<off_ms>[:<phase_ms>][,…]，在指定連線上週期性丟掉全部收送，
    /// 用來在單一網卡上模擬鏈路空檔。空字串＝關閉。
    std::string multilink_fault;

    /// §VR-AV1-DEFAULT（2026-12-17）：vr_av1 = auto（預設）｜enabled｜disabled。一張卡的 VR 預設用 AV1（Windows 主機、NVENC
    /// 有 AV1、client 有硬體解碼）；雙顯卡與 Linux 主機照舊 HEVC。auto 只對丟幀後會停送的 client（2.1.28 起）宣告，
    /// enabled 連舊 client 也宣告。要改回 HEVC：client 的「影像編碼」、主機網頁的「AV1 Support」，或這裡寫 disabled。
    /// 條件與宣告的位元在 vr/vr_av1_policy.h。
    ::vr::av1_mode_e av1 = ::vr::av1_mode_default;
    /// 調校用：vr_av1_recovery = idr_wait｜idr_feed｜idr_hold（預設）｜rfi_hold｜wave，AV1 的 VR 場次丟幀後怎麼恢復（見 vr/vr_av1_policy.h）。
    ::vr::av1_recovery_e av1_recovery = ::vr::av1_recovery_default;

    /// §VR-DUAL-EYE（2026-12-05）開發用：vr_dual_eye = disabled（預設）｜enabled。enabled 而且 client 解得了時，左右眼各編一段
    /// 位元流、接在同一幀裡送（格式見 VipleVr.h）。Linux：兩張顯示卡各畫、各編一隻眼；Windows：同一張卡編兩次，只用來驗 client。
    bool dual_eye = false;
    /// §VR-DUALGPU（2026-12-07）：vr_dual_gpu = auto（預設）｜disabled。auto＝照頭盔選的模式（自動｜啟用｜關閉）；
    /// disabled＝頭盔選「啟用」也只用一張卡。規則在 vr/vr_dualgpu_decision.h。
    bool dual_gpu_auto = true;
    /// §VR-DUALGPU B5 開發用：vr_dual_gpu_dev_fault = degrade:<秒>｜stall:<秒>｜badeye:<秒>｜stale:<秒>｜bblank:<秒>｜bfreeze:<秒>｜blost:<秒>｜bhang:<秒>｜
    /// balloc:<秒>｜stopcmd:<秒>｜gpu:<秒>（預設空＝不注入）。
    /// 驗一卡一眼的退路（vr/vr_dualgpu_state.h 的 parse_dev_fault）；正式使用不要設
    std::string dual_gpu_dev_fault;
    /// §VR-CAP-WAIT：vr_wait_capture_fence（enabled 預設，只有 Linux 主機）。遊戲的 xrWaitFrame 等第 k−2 幀的擷取 fence，
    /// 顯示卡吃滿時少排一幀。實測約少 9 ms、張數不變；沒吃滿時一次都不會等
    bool wait_capture_fence = true;
    /// §VR-DUAL-CONSIST（2026-12-12）：兩眼一致性檢查的門檻（見 vr/vr_dual_consist.h；預設值由 CachyOS 白名單遊戲的
    /// 一卡一眼正常場次分布訂）。min_ratio＝右／左平均亮度比下限（上限是倒數）；min_corr＝容許水平位移後的相關係數下限；
    /// warn_after＝連續幾次不一致才印警告（約 2 秒一次）。
    /// 12-13 CachyOS 實測（ETT／Moss II／Toy Trains／Pixel Dungeon，73 個有內容的樣本）：亮度比 p1=0.98、p99=1.02，
    /// 相關係數 p1=0.61（Pixel Dungeon 的高頻場景）、p99=0.92；留餘裕後取 0.85／0.50（見報告）。
    double dual_consist_min_ratio = 0.85;
    double dual_consist_min_corr = 0.50;
    int dual_consist_warn_after = 5;
    /// 開發用：每個樣本都印一行（調門檻時開，預設關；正式只印每 10 秒摘要與警告）
    bool dual_consist_log_samples = false;
    /// §VR-THERMAL-POLL（2026-12-21）：雙顯卡場次中讀第二張卡的溫度與降頻旗標（NVML），過熱時在 log 記一行。預設關：
    /// 結果只拿來寫 log、不改任何行為，而每讀一次都會讓那張卡正在畫的那一張多花約 10 ms（Windows 主機實測，每秒讀時
    /// 100 秒有 18 張到 14～17 ms，不讀就沒有）。排查過熱時才打開，打開後每 10 秒讀一次
    bool dual_thermal_log = false;

    /// §VR-FENCE-LATE（2026-10-09）：vr_capture_late（2.0.30 起 enabled 預設）。enabled＝擷取端等 driver 的 fence 逾時後不丟這一張，
    /// 繼續等到它到值或超過等待預算（晚到照收）；拆線改由「完成值 3 s 不動」「5 s 沒有一張複製成功」判定並有退避，
    /// 不再用「連續逾時滿 1 s」。disabled＝行為與之前相同（只多 log）。等 fence 的部分只有 Windows 的 SteamVR 擷取會用到；
    /// runtime 路徑（一卡一眼、Linux）用它當過載旗標的開關（§VR-RUNTIME-HEALTH，src/vr/vr_runtime_health.h）。
    bool capture_late = true;
    /// vr_capture_late_max_ms：一張影像從被叫醒起最多等多久（20–250 ms）；實際的等待預算是
    /// 3 個發布間隔，夾在 3 個顯示週期與這個值之間（src/vr/vr_capture_health.h）。
    /// 預設值要等於 vr::capture::k_max_wait_ms_default（config.cpp 有 static_assert 對住那個常數；要改兩邊一起改）
    int capture_late_max_ms = 100;
    /// §VR-CADENCE（2026-10-10）：vr_capture_overload（只在 vr_capture_late = enabled 時有作用）。過載時 LATCH 的頻率鎖與
    /// §VR-PREDICT 要不要取樣看哪個訊號。late（預設）＝過載旗標（晚到＋放棄 ≥ 30%），兩者都不取樣，決定和之前相同；
    /// cadence＝LATCH 只在合成器的 Present 鎖不住虛擬 vsync（driver 回報的跨格數）或放棄的影像 ≥ 30% 時不取樣，
    /// §VR-PREDICT 是過載旗標或鎖不住；節拍說不準時兩者都照過載旗標（src/vr/vr_present_cadence.h、vr_capture_health.h）。
    /// 兩種模式下節拍都照算、照印（late 是影子模式）
    enum class overload_e {
      late,
      cadence,
    };

    overload_e capture_overload = overload_e::late;

    /// §VR-GPU-PRIO（2026-10-11）：vr_gpu_priority（只影響 Windows 的 PCVR 擷取期間）。high＝2.0.133 以前的預設：擷取期間
    /// 把 server 行程的 GPU 排程優先權由 REALTIME 降成 HIGH。realtime＝從 REALTIME 開始（硬體加速 GPU 排程開著、而且
    /// nvenc_realtime_hags 關著時仍然用 HIGH，和桌面串流的規則相同），NVIDIA 顯示卡上看到轉色偶爾停很久才自動降成
    /// HIGH、降了反而慢就換回來（§VR-GPU-PRIO-AUTO，vr/vr_gpu_prio_auto.h）。
    /// 為什麼要有這個鍵：HIGH 和遊戲在同一個排程層級，遊戲把 GPU 佔滿時 server 的複製、色彩轉換與編碼器的前處理要排在
    /// 遊戲那一幀後面，Present→第一個封包多一個遊戲幀週期；SteamVR 的合成器與 vrserver 本來就是 REALTIME。
    enum class gpu_priority_e {
      high,
      realtime,
    };

    gpu_priority_e gpu_priority = gpu_priority_e::realtime;  // 2026-11-11 使用者定案改預設（原本 high）

    /// §VR-GAZE-FOVEA（2026-10-31）：vr_gaze_fovea（2.0.30 起 enabled 預設）。enabled＝眼動追蹤驅動注視點渲染（需 client 宣告支援）。
    bool gaze_fovea = true;
    /// vr_fovea_gaze_slew_dps：注視點中心角速度上限（30–600 deg/s，預設 200）。
    int fovea_gaze_slew_dps = 200;
    /// §VR-FOVEA-TILES（2026-11-10）：vr_fovea_tiles。注視點改成每眼兩塊影像（全視野縮小一塊＋注視點原生裁切一塊），
    /// 不做幾何變形；需要 client 宣告支援（否則照舊用注視點曲線）。0＝disabled（一律不分塊）；1＝small（像素量約等於
    /// 不分塊）、2＝medium、3＝large（每塊＝串流的每眼尺寸）是 client 沒有指定大小時用的值——2.0.122 起 client 的設定頁
    /// 有「小／中／大」，會隨 /launch 帶來。預設 small
    int fovea_tiles = 1;
    /// §VR-FOVEA-QP（2026-11-11）：vr_fovea_periph_qp。分塊時，全視野那一塊（縮小過、只填注視點那塊以外的地方）的量化
    /// 比注視點那塊粗多少（QP 差，0＝不分、0–30）。Steam 內建串流的做法就是這樣：實測它周邊那塊 QP 約 44、注視點約 18，
    /// 位元八成以上花在注視點那塊，頭盔解碼也因此快。周邊越粗流量越少、頭盔解碼越快，但視線以外的地方越糊。
    /// 預設 26＝和 Steam 內建串流同級（使用者 2026-11-11 指定先用這個當預設）。
    int fovea_periph_qp = 26;

    /// §VR-GAME-MV（M-MV1）：vr_game_mv = auto|disabled（預設 auto＝有 VR session 就開 pipe 接受外掛；disabled＝不開 pipe）。
    enum class game_mv_e {
      disabled,
      automatic,
    };

    game_mv_e game_mv = game_mv_e::automatic;
    /// §VR-GAME-MV（dev，M-MV1）：vr_dev_mvdump = <開始秒>:<幀數>（比照 vr_dev_rawdump，預設空＝關）。
    std::string dev_mvdump;

    /// §VR-FRUC-SRV：vr_fruc_srv = enabled|disabled|force_image（預設 enabled）
    /// - enabled：client 要求 vrSrvFruc=1 且該幀無遊戲內深度 MV 時，由 host GPU 算扣旋轉殘差 MV 送至頭盔
    /// - force_image：即使有遊戲 MV 也強制以 server 影像 MV 覆寫（對照驗測／除錯用）
    enum class fruc_srv_e {
      disabled,
      enabled,
      force_image,
    };

    fruc_srv_e fruc_srv = fruc_srv_e::enabled;
    /// §VR-FRUC-SRV-AUTO：診斷用（人工加入延遲 ms 與持續秒數以便測試 15s 自動停用與冷卻回復）
    int fruc_srv_test_delay_ms = 0;
    int fruc_srv_test_delay_secs = 0;
  };

  struct nvhttp_t {
    // Could be any of the following values:
    // pc|lan|wan
    std::string origin_web_ui_allowed;

    std::string pkey;
    std::string cert;

    std::string sunshine_name;

    std::string file_state;

    std::string external_ip;

    // VipleStream 2.0 §VR-PLAYER（V3）：已配對的 client（頭盔影片模式）可以瀏覽、播放這台 PC 上的影片。
    // media_share=false＝整個關掉；media_dirs 空（預設）＝只開放預設資料夾（Windows「公用影片」、Linux ~/Videos；§MEDIA-DEFAULT），
    // 有設＝只開放這些資料夾；單獨一個 "*"＝整台 PC（每一個磁碟機，Linux 是 /）
    bool media_share = true;
    std::vector<std::string> media_dirs;
    // §MEDIA-FILEOPS：預設關。打開後已配對的裝置才能改「資料夾」根；整台 PC 的磁碟機根仍然不可寫（見 media_share::root_writable）
    bool media_write = false;

    // §STEAM-SWITCH-ACL：沒有 app 在跑時誰可以切換 host 的 Steam 帳號。paired＝任何已配對裝置（預設）、
    // admin＝只有 Web UI 勾了 Admin 的裝置、disabled＝關閉。有 app 在跑時一律只有啟動它的裝置或 Admin。
    std::string steam_switch = "paired";
  };

  struct input_t {
    std::unordered_map<int, int> keybindings;

    std::chrono::milliseconds back_button_timeout;
    std::chrono::milliseconds key_repeat_delay;
    std::chrono::duration<double> key_repeat_period;

    std::string gamepad;
    bool ds4_back_as_touchpad_click;
    bool motion_as_ds4;
    bool touchpad_as_ds4;
    bool ds5_inputtino_randomize_mac;

    bool keyboard;
    bool mouse;
    bool controller;

    bool always_send_scancodes;

    bool high_resolution_scrolling;
    bool native_pen_touch;

    /// §STREAM-MENU：stream_menu。enabled（預設）＝2D 串流期間，遠端使用者按開始選單的電源圖示、或在桌面按 Alt+F4 時，
    /// 不顯示 Windows 的電源選單，改顯示串流控制選單（中斷串流、結束 App、鎖定、睡眠、關機、重新啟動）。
    /// disabled＝完全不介入，行為與之前相同。只有 Windows 有作用；VR session 不介入。
    bool stream_menu;

    /// §SC-HID-INSTALL：sc_hid_auto_install。client 的 Steam Controller 第一次在串流裡出現、而這台電腦沒裝 Steam Controller
    /// 轉發驅動時，是否由 server（SYSTEM）自動執行安裝腳本。預設 disabled：驅動由安裝程式（預設勾選）或管理員安裝；
    /// enabled＝照舊自動安裝。只有 Windows 有作用。
    bool sc_hid_auto_install;
  };

  namespace flag {
    enum flag_e : std::size_t {
      PIN_STDIN = 0,  ///< Read PIN from stdin instead of http
      FRESH_STATE,  ///< Do not load or save state
      FORCE_VIDEO_HEADER_REPLACE,  ///< force replacing headers inside video data
      UPNP,  ///< Try Universal Plug 'n Play
      CONST_PIN,  ///< Use "universal" pin
      FLAG_SIZE  ///< Number of flags
    };
  }  // namespace flag

  struct prep_cmd_t {
    prep_cmd_t(std::string &&do_cmd, std::string &&undo_cmd, bool &&elevated):
        do_cmd(std::move(do_cmd)),
        undo_cmd(std::move(undo_cmd)),
        elevated(std::move(elevated)) {
    }

    explicit prep_cmd_t(std::string &&do_cmd, bool &&elevated):
        do_cmd(std::move(do_cmd)),
        elevated(std::move(elevated)) {
    }

    std::string do_cmd;
    std::string undo_cmd;
    bool elevated;
  };

  struct sunshine_t {
    std::string locale;
    int min_log_level;
    std::bitset<flag::FLAG_SIZE> flags;
    std::string credentials_file;

    std::string username;
    std::string password;
    std::string salt;

    std::string config_file;

    struct cmd_t {
      std::string name;
      int argc;
      char **argv;
    } cmd;

    std::uint16_t port;
    std::string address_family;
    std::string bind_address;

    std::string log_file;
    bool notify_pre_releases;
    bool system_tray;
    std::string update_mode;  ///< §AUTO-UPDATE：off／notify／install（預設）
    std::string log_upload;  ///< §LOGDROP：ask／enabled／disabled。預設 ask，同意之後才在串流結束與異常結束時送。
    /// §CONSOLE-LOGIN：lock／unlock／off。預設 lock，接回主控台後立刻鎖定，避免實體螢幕直接顯示桌面。
    std::string console_reclaim;
    std::vector<prep_cmd_t> prep_cmds;

    // List of allowed origins for CSRF protection (e.g., "https://example.com,https://app.example.com")
    // Comma-separated list of additional origins. Default includes localhost variants and web UI port.
    std::vector<std::string> csrf_allowed_origins;

    // §BROWSER：瀏覽器串流（browser_stream.h）。預設關閉
    bool browser_stream = false;
    std::string browser_cert;  ///< 閘道的 HTTPS 憑證與私鑰（PEM）；空的就用 server 自己的自簽憑證
    std::string browser_pkey;
    std::string browser_public_url;  ///< 只拿來顯示（例如反向代理後面的網址）
  };

  extern video_t video;
  extern audio_t audio;
  extern stream_t stream;
  extern vr_t vr;
  extern nvhttp_t nvhttp;
  extern input_t input;
  extern sunshine_t sunshine;

  int parse(int argc, char *argv[]);
  std::unordered_map<std::string, std::string> parse_config(const std::string_view &file_content);
}  // namespace config
