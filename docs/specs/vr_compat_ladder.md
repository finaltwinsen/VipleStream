# PCVR 遊戲啟動的相容性階梯（§VR-COMPAT）

2026-12-09 設計並實作。目標：每一次 PCVR 遊戲啟動都先用最好的方式，健康檢查不通過就自動退到下一步，
並以「遊戲＋Steam build」記住哪一步可用、哪一步失敗過（原因寫清楚）。沒人測過的遊戲也照這套走。
Linux 與 Windows server 共用同一套規則。

程式：

| 檔案 | 內容 |
|---|---|
| `Sunshine/src/vr/vr_compat.h` | 純邏輯：三個步驟、每款遊戲的紀錄模型、`step_blocked()`／`choose()`、結果怎麼記（`note_failure`／`note_ok`／換 build）、appmanifest 的 buildid |
| `Sunshine/src/vr/vr_compat_health.h` | 純邏輯：等 runtime 失敗的歸咎、接上之後的判斷（`evaluate_active`）、轉換層 log 的解析、開場前的介面掃描（ASCII＋UTF-16LE） |
| `Sunshine/src/vr/vr_compat_store.h` | 紀錄檔 `vr_compat_state.json` 的讀寫、清除、舊紀錄移轉 |
| `Sunshine/src/vr/vr_compat_outcome.h` | 純邏輯：單次 PCVR 啟動結果行的組裝與字元過濾（`format_outcome()`） |
| `Sunshine/src/vr/vr_compat_host.h`、`vr_compat.cpp` | server 端：檔案位置、buildid 快取、協商時查紀錄、記結果（log 標籤 `[VIPLE-VR-COMPAT]`）、亮度取樣介面、轉換層 log 監看、介面掃描的讀檔 |
| `Sunshine/src/nvhttp.cpp`（`vr_negotiate`） | 協商時照階梯決定這一場走哪一步 |
| `Sunshine/src/vr/vr_orchestrator.cpp` | `run_with_ladder()`＋兩條 runtime 路徑的「一次嘗試」（`linux_attempt`、`windows_runtime_attempt`）與 `compat_track_t`、`outcome_tracker_t` |
| `Sunshine/src/logdrop.h`、`logdrop.cpp` | `# summary:` 掃描 outcome 行並加上 `vrCompat=` |
| `Sunshine/tests/unit/test_vr_compat.cpp`、`test_vr_compat_store.cpp`、`test_vr_compat_outcome.cpp`、`test_logdrop_summary.cpp` | 單元測試 |

## 1. 階梯

由好到差（可不可用由平台與設定決定，判斷沿用既有的 `decide()`，階梯只看結果）：

| 步驟 | 名稱（紀錄、log） | Linux | Windows |
|---|---|---|---|
| 1 | `dual`（異色瞳：我們的 runtime＋一卡一眼 layer） | `vr_dualgpu_decision.h` 的 `decide()` 成立 | 同左，平台條件是 runtime 路徑收得了一卡一眼（M2，`vr_dualgpu_win.h`） |
| 2 | `runtime`（單卡、我們的 runtime） | 一定可用（**最底一步**） | `vr_windows_runtime_path`（預設 `auto`）：`auto` 時不單獨選為第一階，只當 `dual` 同一次啟動退回用；`enabled` 時依 `vr_win_runtime_policy.h` 的 `decide()`（遊戲表 `kGames` 或自動設定檔、隨附檔…）；`disabled` 時不可用 |
| 3 | `steamvr`（傳統 SteamVR 路徑） | 沒有 | 一定可用（**最底一步**） |

### 三種模式（client 的 `vrDualGpu`）與主機設定（§DUAL-RULES，2.1.28）

client 設定頁（Settings → VR Streaming）的「Dual-GPU VR acceleration」：`Automatic`／`On`／`Off`（預設 `Automatic`），`/launch` 帶
`vrDualGpu=auto|on|off`（舊 client／Android 不帶＝`auto`）。下表是唯一的準則（程式：`vr_dualgpu_decision.h` 的 `decide()`、
`vr_compat.h` 的 `step_blocked()`）：

| 情況 | 自動 | 啟用 | 關閉 |
|---|---|---|---|
| 做不到：不是 PCVR／網路測試／沒有 Steam appid；client 沒提 HEVC 一幀兩張；主機設定停用；NVIDIA 卡少於兩張；任一張卡沒有 HEVC 編碼器；Windows 隨附檔不齊、使用者自己開著 SteamVR、反作弊、只用 D3D12、自帶 D3D11 檔、分不出執行檔 | 一張＋原因 | 一張＋原因 | 一張 |
| 兩張卡不合適（型號、效能比、顯示記憶體、PCIe 頻寬，`pair_ok()`） | 一張＋原因 `PAIR` | **照用兩張**，log 記一行 | — |
| 遊戲有沒有已知設定（`kProfiles`） | 不看（`kAutoDualAllGames = true`，見第 6 節）；Linux 上沒有已知設定的遊戲另外要沒有反作弊（原因 `ANTICHEAT`） | 不看 | — |
| 速度比一張卡慢、分工比例低、第二張卡過熱 | **不退**，只記 log（頭盔狀態面板顯示分工比例） | 同左 | — |
| 這一場偵測到真的有問題：第二張卡出錯、那一眼沒有畫面、兩眼一起停滿 120 秒、layer 回報做不到 | 改一張＋原因 | 改一張＋原因 | — |
| 核對到第二張卡畫的右眼不對（§DUAL-VERIFY） | 右眼空白或凍住：改一張（`dual_degraded`）。其他不同：只記 log，狀態面板顯示「右眼可能不正確」（`kVerifyContentActs = false`） | 同左 | — |
| 之前失敗過、遊戲根本跑不起來（`shim`、`shim_scan`、`hello_timeout`、接上 runtime 之前就結束的 `game_exited`）。這個 build 在這一步成功過的話，`game_exited`／`hello_timeout` 要連續兩次才算（偶發的開場閃退） | 跳過 | 跳過（只在記下它的那個 server 版本；更新 server 自動再試一次） | — |
| 之前失敗過、其他種類 | 跳過（`dual_degraded` 換 server 版本就失效；`game_exited_early` 要同一個 build 連續兩次、而且從沒用兩張卡成功過） | **每場重試**，再犯由當場的偵測處理 | — |

- 每個「一張卡」都帶 `VIPLE_VR_DUAL_UNAVAIL_*` 代碼。`neg->gpu_reason` 三種模式都填（兩張卡時 0），經 STATS 給頭盔的串流狀態面板；
  client 選「啟用」而協商成一張卡時另送 NOTICE 7（`VIPLE_VR_NOTICE_DUAL_GPU_UNAVAILABLE`），頭盔顯示原因。
- `kProfiles` 只是已知的 layer 設定（`select_layer_profile()`），不是准入條件；沒有任何依遊戲名稱拒絕的清單。
- **server 總開關優先**：`vr_dual_gpu = disabled` 優先於 client（client 選 `on` 也不走）。
- 2.1.28 拿掉的設定鍵 `vr_dual_gpu_try_unlisted`、`vr_compat_record_baseline`、`vr_compat_perf_fallback`：舊設定檔留著時只在啟動印一行
  `[VIPLE-CFG-RETIRED]`（info），網頁存一次設定就會從檔案清掉（`Sunshine/src/config_retired.h`）。
- **Windows `vr_windows_runtime_path = auto|enabled|disabled`（預設 `auto`）**：
  - `auto`：協商時先檢查這款遊戲是否走得了 runtime 路徑（隨附檔、SteamVR 非使用者自開、HEVC、`resolve_game`），再做一卡一眼判斷；只有這一場會走一卡一眼時 `neg->win_runtime` 才成立，單卡場次照舊走 SteamVR。相容階梯裡單卡 `runtime` 步驟不單獨選為第一階（只作 `dual -> runtime` 同一次啟動的退回用）；一卡一眼不可用或被紀錄擋下時直接走 SteamVR。
  - `enabled`：遊戲可用時一律走 runtime 路徑（含單卡）。
  - `disabled`：永不走 runtime 路徑（Windows 也就沒有一卡一眼）。

### Windows 自動遊戲設定檔（`vr_win_game_probe.h`／`vr_win_runtime_policy.h`）

Windows runtime 路徑原本只收硬編碼表 `kGames` 裡的遊戲；未列在表上的遊戲可由 `resolve_game()` 自動從 Steam 安裝目錄探測建立設定檔，讓相容性階梯能嘗試 `dual`／`runtime`（失敗同樣依 `(appid, buildid)` 記下並退回 `steamvr`）：

- **優先順序與時機**：`kGames` 維持人工覆寫（有寫一律優先）。不在表上的遊戲，這一場真的會用到 runtime 路徑時才自動探測；「自動」先確認有兩張合適的卡再探測，單卡主機不會為了判斷每次去讀遊戲檔案。沒有任何依遊戲名稱拒絕的清單。
- **一卡一眼 layer 設定（Windows DXVK D3D11）**：走 Windows runtime 路徑且為 DXVK D3D11（`is_auto_dxvk_d3d11()` 或 `kGames` 標 `dxvk=true`）時，沒有已知設定的遊戲與 `kProfiles` 裡 `verified="smoke"` 的遊戲皆以 `kWinDxvkTrialLayer`（`VIPLE_MIRROR_BDA_DIFF=ignore`、`VIPLE_MIRROR_VRAM_SPECTATOR=1`、`VIPLE_MIRROR_VRAM_LAZY=1`、`VIPLE_MIRROR_VRAM_MINHEAP=1`）疊加於原設定上（衝突鍵以 `kWinDxvkTrialLayer` 為準），避免 DXVK D3D11 因兩張卡 BDA 位址不同偶發退階並減輕第二張卡負擔；`verified="worn"`／`"emulated"`、純 Vulkan、`unknown` API 與 Linux 皆維持原本設定。
- **找遊戲執行檔目錄與主檔名**：
  - 優先以 `steam_appinfo`（`appcache\appinfo.vdf` v28／v29，僅取指定 appid 且全程邊界檢查）篩選 `oslist` 為空或含 `windows`、`osarch` 為空或 `64` 的 `config/launch` 項，依 `type` 優先序 `openxr > vr > 空`（空僅於唯一一項時採用）選出 `preferred_exe` 直接比對清單；`type=openxr` 同步設 OpenXR 提示。
  - 讀不到 appinfo 時退回目錄結構規則：
    - Unity：同時含 `UnityPlayer.dll` 與 `<X>_Data` 資料夾的目錄 → `<X>.exe`；多候選時先排除路徑含 `desktop`／`nonvr`／`flat` 的，再取最淺一層。
    - Unreal：`<Proj>/Binaries/Win64/<Proj>-Win64-Shipping.exe` 或 `-Win64-Test.exe`（忽略根目錄 bootstrap 啟動器）。
    - 其他：含 `openvr_api.dll`（或 `openxr_loader.dll`）且恰好只有一個非 helper（略過 `UnityCrashHandler*`、`CrashReportClient*`、`UE4PrereqSetup*`、`vc_redist*`、`vconsole*`、`*cfg`、`dxsetup`、`*setup*`／`*install*`）`.exe` 的目錄。找不到或超過一個候選則不建檔。
- **圖形 API（安全 PE 匯入表掃描）**：只讀位元組並做完整邊界檢查（不載入或執行），掃描目標 exe（Unity 另掃 `UnityPlayer.dll`、Unreal 另掃同目錄 DLL）是否匯入 `d3d11.dll`、`d3d12.dll`、`vulkan-1.dll`、`opengl32.dll`。有 `d3d12` 且無 `d3d11` → 拒絕（`D3D12`）；純 Vulkan（無 `d3d11`／`d3d12`）→ 不放 DXVK，OpenVR 與 OpenXR 原生都照探測結果建設定檔（OpenXR＋純 Vulkan 原本預防性拒絕，2.1.28 起放行，跑不起來由健康檢查處理）；僅匯入 `opengl32.dll` 不當作 OpenGL 依據，Unity 除純 Vulkan／D3D12 外一律報 `d3d11`、其餘 `d3d11` 或未知均放 DXVK，且自動設定檔預設 `dxgi.hideNvidiaGpu = False`。
- **OpenVR／OpenXR 與防護**：僅見 `openxr_loader.dll` 而無 `openvr_api.dll`（或 appinfo `type=openxr`）→ 設 `openxr=true`、`openvr=false`（`game_t::openxr_native=true`），不檢查／複製 OpenComposite（不切換 `openvrpaths.vrpath`、不跑 OpenVR 介面掃描與 shim log 監看，outcome `shim=-`）。目錄內出現反作弊標記（`EasyAntiCheat/`、`BattlEye/`、`EAC*.exe/dll`、`vgk`、`nProtect` 等）→ 拒絕（`anti-cheat`）。需放 DXVK 時若 exe 旁已自帶 `d3d11.dll`／`dxgi.dll`／`dxvk.conf` → 拒絕（`game ships its own d3d11/dxgi`），絕不覆蓋。
- **log**：`[VIPLE-VR-WINRT] auto profile appid=… exe=… sub=… api=… dxvk=… openvr=… openxr=…`（只記相對路徑）或 `[VIPLE-VR-WINRT] no auto profile appid=…: <reason>`。

規則（`vr_compat.h` 的 `choose()`）：

- 從最好的可用步驟往下，挑第一個沒被紀錄擋下的。
- 被擋＝這個 build 在這一步失敗過，而且這種失敗在這一場的模式下會擋（`dual` 這一步的規則見上面的表；`step_blocked()` 把「啟用／自動」當輸入）；
  速度、過熱、兩張卡重複畫、`legacy`、開發用故障注入的紀錄一律不算。`dual` 另外在 `runtime` 失敗過時也擋（同一套 runtime 與轉換層，規則同上）；
  非 `steamvr` 的步驟在「開場前介面掃描判 unsupported、而且掃描的 build 與 server 版號都對得上」時也擋。
- 每一步都被擋還是用最底那一步（不能因為紀錄就不開遊戲），log 標 `floor`。
- 遊戲換了 build（快取裡現在的 buildid 跟紀錄的不同）：一律不擋，從最好的那一步再試一次；那一次的結果寫回紀錄時，
  舊 build 的結果清掉（舊 build 號留在 `prev_buildid`）。「再試一次」靠紀錄改成新 build 號自然成立：失敗一次之後就又被擋。
- 開發開關 `vr_dual_eye` 照舊不看紀錄。`/resume` 照進行中那一場的決定（Windows 的既有快照），不走階梯。

協商（HTTP 執行緒）只讀 server 自己設定目錄裡的紀錄檔與記憶體。現在的 buildid 來自記憶體快取
（`note_buildid()`），由編排器的維護執行緒在重建 Steam 清單時填（Windows `steam_scanner` 的 `App::buildid`、
Linux `steam_app_t::buildid`），編排器開場時也會從 appmanifest 讀一次。快取還沒有（server 剛啟動）時照紀錄原樣；
該場開場時讀到新 build、記結果時就會清掉舊的結果，下一場再試最好的那一步。

## 2. 健康檢查

只有「能歸咎於這一步」的失敗才記進紀錄、才讓階梯往下：

| check | 什麼時候 | 歸咎 | 收場 |
|---|---|---|---|
| `shim_scan` | 開場前介面掃描：遊戲的 IVRSystem／IVRCompositor 版本，隨附的轉換層一個都沒有 | `runtime`（dual 跟著擋） | Windows：不開遊戲，直接結束這一場；Linux：最底一步，只記 log、照開 |
| `shim` | 轉換層 log：放棄（xrizer 的 ClientCore 版本不認得／panic；OpenComposite 的 `Abort!`、`Hit stubbed file at`、`Failed to enumerate XR extensions`／`xrCreateInstance` 失敗），或遊戲要的核心介面它沒有 | `runtime` | 是（等 Hello 期間幾秒內就判，不必等 90 秒） |
| `game_exited` | 遊戲起來過、接上 runtime 之前就結束（或自行啟動主機 SteamVR） | 這一步（同次啟動不重試） | 是 |
| `game_exited_early` | 遊戲接上 runtime 後、尚未通過健康檢查（`works`）前就自己結束（非使用者或 client 結束） | 這一步（安全類，同次啟動不重試） | 是 |
| `hello_timeout` | 遊戲在跑，90 秒內 runtime 沒送 Hello | `runtime`（不從 `dual` 同次退單卡） | 是 |
| `no_first_frame` | Hello 之後 120 秒沒有任何擷取的幀 | 這一步 | 不是最底才收（最底只記 log） |
| `frames_stalled` | 進 ACTIVE 且已有幀之後沒有新幀。看得出是擷取端的問題（一卡一眼只有一眼停、或遊戲還在交幀而擷取沒有幀）：10 秒；一卡一眼兩眼一起停而遊戲沒交幀（載入）：120 秒；最底一階遊戲沒交幀：120 秒 | `dual`（一卡一眼）／`runtime`（單卡） | 是（一卡一眼同次啟動退單卡，兩眼一起停時 NOTICE 6 reason `0x82`；最底一階遊戲沒交幀只記、不收場） |
| `black_frames` | 有亮度取樣時：在幀率 ≥ 15 fps 的期間累計全黑滿 120 秒（低於 15 fps 的慢載入畫面不累計） | 這一步 | 不是最底才收（最底只記 log） |
| `dual_not_split` | 有放 layer，幀送了 30 秒、第二張卡那一眼從沒有配對的幀 | `dual` | 否（畫面照常由第一張卡出），之後照單卡判可用 |
| `dual_not_splitting` | layer 的分眼統計（見下）：進 ACTIVE 10 秒之後，每幀 draw ≥ 20 的視窗裡「分到單眼的 draw」與「因逐眼路由只送一張卡的 draw」都低於 20%，連續 10 秒 | 不歸咎（只記 log，每場一次） | 否 |
| `dual_overheat` | 一卡一眼期間第二張卡溫度達觸發值（`GPU_MAX` 優先，否則 `SLOWDOWN - 2`，預設 90 °C，夾在 `[80, 95]`）或硬體降頻連續 ≥ 10 秒 | 不歸咎：只當量測，每場最多一行「開始」與一行「恢復」（散熱是主機自己的課題） | 否 |
| `dual_degraded` | layer 中途停分眼（既有的 DualDegraded；第二張卡記憶體不足、出錯、沒回應時第一張卡當場接手兩眼，§DUAL-BFAIL） | `dual`（「自動」在同一個 server 版本內略過；「啟用」每場重試） | 否（退成單卡繼續；不記 `works step=dual`，若後續健康則記 `works step=runtime`，outcome 記 `final=runtime result=fallback`） |
| `second_gpu` | Xid、第二條擷取停送、兩個編碼器重試用完還開不起來（既有的判斷） | `dual` | 是（同一次啟動裡退單卡，NOTICE 6 reason `0x81`） |
| `healthy` | 幀連續送了 20 秒（dual 要兩張卡都送）、有亮度取樣時看過不黑的幀、且未發生 `frames_stalled`；分眼統計不再是條件 | 記 `last_ok`（不降階覆寫較高階步驟，除非較高階失敗過） | — |

不歸咎（不記、不往下退）：遊戲從沒出現（Steam 在主機等使用者，HOLD）、開場前遊戲就開著、設定沒切到我們的
runtime（別的 VR runtime 在用）、使用者停止、主控台沒人或鎖定、使用者自己的 SteamVR 在跑（若為 VipleStream 上一場留下、無活躍場次的閒置 SteamVR，協商時不擋 runtime 路徑，由 runtime precheck 請它退出並等最多 20 秒）、控制 socket／pipe 綁不上、隨附檔缺。

### 一卡一眼名義上成立、其實沒分眼（`dual_not_splitting`，只記 log）

draw 比例（`split_permille`／`one_gpu_permille`）只是「完全沒分眼」的快速篩檢，不是畫面有問題：兩張卡都畫整張時畫面照樣正確，
只是吃不到第二張卡的好處。2.1.28 起兩種模式都只記 log，分工比例顯示在頭盔的串流狀態面板，要不要用兩張卡由使用者決定。
原本拿雙卡幀率比單卡基準的 `dual_slower`、單卡基準的記錄與它的設定鍵，2.1.28 整組拿掉。

12-09 host 實例：Eleven Table Tennis 新版＋OpenComposite 跑一卡一眼，layer 認不出眼睛陣列——MP-STAT 左眼=0 右眼=0、每個 draw
兩張卡都送。第二張卡畫全部，比單卡還慢（116 對 234 fps），GTX 1660 Ti 約 30 秒就過熱，但沒有任何錯誤、第二張卡也照樣送幀。

以前 layer 給 server 的只有「中途停分眼」（LayerReport 的 DualDegraded），MP-STAT 只寫在 layer 自己的 log。這次加一個最小的訊號：

- 線上格式（`Sunshine/tools/linux_vr/common/viple_vr_ipc_proto.h`）：`LayerState::SplitStats = 4`，走既有的 LayerReport（版面、大小、
  `kVersion` 都不變）。`reason` 低 16 位＝分到單眼的 draw 千分比（逐眼分類的左／右眼＋multiview 分眼的 draw）、高 16 位＝因逐眼路由
  （左右眼貼圖或 SBS viewport）而只送一張卡的 draw 千分比（不含旁觀鏡頭、桌面鏡像、`VIPLE_MIRROR_VRAM_SPECTATOR`、前置繪圖層跳過
  `VIPLE_MIRROR_SKIP_OTHER_EYE_PRE` 等非眼別單卡繪製）、`reserved`＝每幀 draw 數、`detail`＝每幀數字（含 `eyeOne=… nonEyeOne=…` 供 log 診斷）。
  `make_split_stats()`／`split_stats_fields()` 編解碼。舊 server 收到只記一行 log；舊 layer 不送，server 就照以前判（30 秒後只看第二張卡有沒有幀）。
- layer 端的掛點（`viple_layer_s1.inc`、`viple_layer_mp.inc`、`viple_layer_cfg.inc`）：`s1_draw_flags()` 區分每個單卡 draw 是逐眼路由
  （`n_side_eye`）或非眼別路由（`n_side_noneye`）；`viple_layer_mp.inc` 的 `mp_stats_tick()`（MP-STAT 每 5 秒）把這個視窗的
  `n_eye` 差值、`g_mvs.s[2]`（multiview 分眼的 draw）與 `n_side_eye` 差值交給 `viple_layer_cfg.inc` 的 `report_split_stats()`，
  它在分眼成立（DualReady）、有控制連線時經同一條連線送出；每個行程最多 60 則（約 5 分鐘：判斷只看開場那一段，也免得舊 server 一直記 log）。
- server 端：`vr_linux_ipc.cpp`／`vr_win_ipc.cpp` 收下記在 `Stats::last_split`，`ipc_layer_split()` 給編排器；判斷是
  `vr_compat_health.h` 的 `judge_split()`：兩個比例都要低才算「沒分」——multiview 的遊戲每個 draw 都送兩張卡（各畫一眼），
  只看「逐眼只送一張卡」會誤判，要靠「分到單眼」高；並排（SBS）遊戲分到單眼為 0，則靠「逐眼只送一張卡」高來證實第二張卡有省到眼別工作。
  非眼別原因只送 A 卡的 draw（如 12-09 實例裡眼睛未認出但仍因旁觀／前置跳過送出約半數 draw 給 A）不計入高 16 位，因此不會誤判成有分眼。
  每幀 draw 少於 20 的視窗（載入、黑畫面）不算好也不算壞。第一則可疑記 `[VIPLE-VR-COMPAT] dual may not be splitting`，
  判定時記 `[VIPLE-VR-COMPAT] dual not splitting appid=… - both GPUs draw most of the picture; keeping two GPUs`（warning，每場一次）。
  兩種模式都只記 log：不記失敗、不退單卡、也不擋 `works step=dual`。

「第一張幀」用新的 `note_capture_any()`：擷取 server（`vr_linux_capture.cpp`、`vr_win_capture.cpp`）每收下一張幀就記，
任何模式都算（既有的 `note_capture_frame()` 只在一卡一眼配對模式記）。

### 亮度取樣

`vr::compat::note_frame_luma(int mean_y, int max_y, bool full_range)` 接收編排／擷取端的亮度取樣（0–255），並每 10 秒於 debug 層級記錄一次 `mean`/`max`。只有「最大取樣亮度也全黑」（limited range ≤ 32、full range ≤ 16）才算黑畫面，避免偏暗但正常的遊戲場景被誤判：

- Linux／Windows runtime 與雙卡路徑：在 `Sunshine/src/platform/linux/nvenc_cuda.cpp`（`sample_luma()`）於 `convert` 同步後對 Y 平面取 8 列、每 4 像素取 1 點計算平均與最大亮度，並由 `display_linux_vr.cpp`（含單卡與 `linux_vr_dual_device_t` 一卡一眼路徑）餵給 `note_frame_luma()`。
- Windows SteamVR 路徑：`Sunshine/src/platform/windows/display_vr.cpp`（`luma_maybe_copy()`／`luma_poll_readback()`）約每秒一次將來源 BGRA 貼圖等距 8 列拷貝至小型 staging 貼圖，並以 `D3D11_MAP_FLAG_DO_NOT_WAIT` 非同步讀回、透過 `vr::compat::sample_bgra_luma()` 換算 BT.709 平均與最大亮度後呼叫 `note_frame_luma()`；編排器 SteamVR `ACTIVE` 迴圈亦使用 `evaluate_active()`（`floor=true`），使全黑畫面不記 `works step=steamvr`，累計有效幀率全黑滿 120 秒記 `black_frames`。

## 3. 轉換層

| | Windows（OpenComposite，`<install>\vr\opencomposite`） | Linux（xrizer v0.6，`lib/viplestream/vr/xrizer`） |
|---|---|---|
| log | 主控台使用者的 `%LOCALAPPDATA%\OpenComposite\logs\opencomposite.log` | `$XDG_STATE_HOME/xrizer/xrizer.txt`，沒設時 `~/.local/state/xrizer/xrizer.txt`（也印 stderr） |
| 不認得的介面 | 產生的 `CreateInterfaceByName` 直接回 NULL、**不記 log**；README 說會跳對話框然後當掉 | `app requested unknown interface "IVR…_nnn"`（回 NULL、不當掉） |
| 放棄 | `Abort!`＋訊息、"OpenComposite Error" 對話框、`Hit stubbed file at …`、`Failed to enumerate XR extensions`／`xrCreateInstance` 失敗 | `Application requested unknown ClientCore version`、panic（記 log、對話框、abort） |

server 怎麼看：送出啟動之前記下 log 的大小與開頭 256 位元組（`shim_watch_t::begin()`），之後每秒讀一次修改時間在那之後的檔：
開頭不同＝轉換層重寫了檔案，整份都是這一次的；開頭相同＝接在後面寫，只看多出來的部分。Windows 以主控台使用者身分、
經 `read_console_user_file`（拒絕 reparse point、核對最終路徑、大小上限）讀；Linux server 本來就是那個使用者。
log 裡只取 `IVR<字母>_<三位數>` 與截短、過濾成可印 ASCII 的一行，不把整份內容寫進 server log。

OpenComposite 不記不認得的介面，所以 Windows 主要靠開場前的介面掃描：

- 遊戲那邊：安裝目錄深度 6 以內，檔名含 openvr、steamvr、xrsdk、unityplayer、assembly-csharp 的 dll／so，IL2CPP 的
  `global-metadata.dat`，安裝目錄與下一層（以及 Unreal 的 `Binaries/Win64`）的 exe。上限 32 個檔、每檔 128 MiB、合計 512 MiB。
  Valve 的 `openvr_api.dll` 只有 `IVRClientCore_*`，遊戲實際用的版本在遊戲本體與外掛裡（跟 `tools/third_party/openvr_iface_check.py`
  的結論與規則一致）。
- 轉換層那邊：直接掃隨附的二進位（`vrclient_x64.dll`／`vrclient.so`），不手打支援表。轉換層裡找不到 IVRSystem／IVRCompositor
  的字串時判 `unknown`、不擋（xrizer 的 Rust 字串常數是否原樣存在，要在實機上確認）。
- 判 `unsupported` 只看核心介面（IVRSystem、IVRCompositor）：遊戲那邊的每一種核心介面，轉換層至少要有其中一個版本。
  其他介面缺版本只寫在 detail（綁定表會列出整套 SDK 的介面，用不用都在）。
- 結果以 (buildid, server 版號) 記在紀錄的 `scan`，同一個 build 不再掃。

## 4. 退下一步的方式（client 看到什麼）

client 在 ORCHESTRATING 期間沒有逾時：server 的 display 送等待畫面（`DualMode::Pattern`），client 停在 loading，
直到 HMD_ACTIVE 或 ERROR。所以：

- **dual → runtime：同一次啟動裡退。** 一卡一眼的錯（`second_gpu`——含兩個編碼器重試用完還開不起來——、`no_first_frame`／`frames_stalled`／`black_frames` 發生在
  dual 那一次；`hello_timeout` 與 `shim` 跟一卡一眼無關，直接記在 `runtime` 並結束；`game_exited`／`game_exited_early` 記在當下這一步且同一次啟動不重試，避免遊戲被開兩次）時，`run_with_ladder()` 結束遊戲、還原守護，再以「不放 layer」重跑一次（`attempt_opts_t::no_layer`）。
  「自動」與「啟用」都一樣：這些是這一場真的出了問題。速度、分工比例、溫度不會走到這裡。
  串流形狀照協商（兩段位元流、HEVC），runtime 在 xrCreateSession 看到 layer 沒載入就自己擷取並排，display 走 `DualMode::Sbs`
  切成兩眼——跟開發開關 `vr_dual_eye` 不放 layer 的那條路相同。STATE 回到 ORCHESTRATING 從 PRECHECK 再走一遍（舊 client 只看到
  進度又走一次）；另外送 NOTICE 6（`VIPLE_VR_NOTICE_DUAL_GPU_DEGRADED`），reason 依檢查種類：第二張卡出錯送 `0x81`
  （`VIPLE_VR_DUAL_NOTICE_SECOND_GPU`）、沒有畫面送 `0x82`（`VIPLE_VR_DUAL_NOTICE_NO_PICTURE`），其他 `0x80`（`VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU`）；
  新 client 在頭盔顯示原因並留在串流狀態面板，舊 client 顯示既有的「雙顯卡 VR 加速：已關閉」。
  layer 中途停分眼（`dual_degraded`）不重開：第二張卡出錯（原因 7／8／9）時第一張卡當場接手兩眼（§DUAL-BFAIL），NOTICE 6 照送 layer 的原因。
  一次啟動最多重試一次。重試前先等上一個遊戲真的走了（Windows：`proc::steam_game_closing()` 不再成立；Linux：遊戲行程都沒了；
  最多 30 秒、可被停止），再多等 3 秒讓 Steam 收完，否則 Steam 會放棄這次啟動、或第二次被當成「開場前就開著」。
  這取代 12-06 的「不自動以單卡重開」。
- **runtime → steamvr（Windows）：下一次啟動。** RTSP 在協商之後就照 `neg.win_runtime` 建了 CUDA 那份 display，同一個串流
  換不了 SteamVR 的 display（還牽涉編碼格式、注視點、協力向量），所以這一次以 STATE ERROR
  `VIPLE_VR_STATE_CODE_COMPAT_NEXT_MODE`（26）結束，紀錄已經寫好，下一次啟動協商時直接選 SteamVR。新 client 的訊息：
  「這款遊戲用 VipleStream 的 VR runtime 起不來，host 已記下、下次會改用較相容的方式，請再啟動一次」；舊 client 顯示
  「could not start VR (error 26)」。
- **Linux 沒有下一步。** 單卡的 runtime 失敗照既有的錯誤碼結束；轉換層不支援（`shim`）時用
  `VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED`（27）：「這款遊戲用到 VipleStream 的 VR runtime 還不支援的 OpenVR 功能」。
  最底一步的 `no_first_frame`／`black_frames` 只記 log、不收場（沒有別的路，收了也只是黑畫面變錯誤畫面）；`frames_stalled` 則記失敗、結束這一次並通知 client。

client 改動只有 `moonlight-qt/app/streaming/session.cpp` 的兩個錯誤訊息與一個 NOTICE 原因；三份 `VipleVr.h` 加了定義。
Android（Quest）client 沒改：新代碼照「一般錯誤」顯示。

從頭盔的 VR 介面開的場次收到 26 時會自動再送一次 `/launch`（§VR-COMPAT-RETRY，`moonlight-qt/app/backend/vrcompatretry.h`），
Windows 的 runtime → SteamVR 也像同一次啟動；其他開法與 Android client 要使用者自己再開一次。

## 5. 紀錄檔與移轉

`<server 設定目錄>/vr_compat_state.json`（一把行程鎖、每次重讀，網頁清除立刻生效；先寫 `.tmp` 再換名）：

```json
{"version": 1,
 "games": {"488310": {"name": "Eleven Table Tennis", "buildid": "16754321", "prev_buildid": "",
                      "last_ok": "runtime", "last_ok_version": "2.0.528", "last_ok_time": 1765250000,
                      "failed": {"dual": {"reason": "second GPU failed: Xid 79 on GPU 1", "check": "second_gpu",
                                          "server_version": "2.0.528", "time": 1765249000, "count": 1}},
                      "scan": {"buildid": "16754321", "server_version": "2.0.528", "verdict": "ok", "detail": "", "time": 1765248000}}}}
```

舊的 `vr_dualgpu_state.json`（12-09 以前的一卡一眼失敗紀錄）2.1.28 起不再移轉：來源不明的 `legacy` 紀錄一律不算。server 第一次啟動
看到舊檔時改名成 `vr_dualgpu_state.json.migrated` 並印一行 `old one-GPU-per-eye failure records … are no longer used`；
之前移轉進來的 `check=legacy` 紀錄讀檔時就丟掉。`vr_dualgpu_state.h` 的舊讀寫函式只剩測試在用。

讀檔時一律丟掉（`vr_compat.h` 的 `failure_ignored()`）：`dual_slower`、`dual_not_splitting`、`dual_overheat`、`legacy`、開發用故障注入
（原因裡有 `development fault injection`）。舊版留下的單卡基準欄位（`single_*`）讀到就略過。

網頁 VR 分頁：「VR 遊戲相容性」區塊列出每一款有紀錄的遊戲（build、可用的步驟、各步驟失敗原因與次數、介面掃描結果、
「遊戲已更新、下次會再試」），單筆或全部清除。單卡主機也顯示。雙顯卡區塊（2.1.28）顯示這台主機是「自動會用」「只有頭盔選『啟用』才用」
還是「做不到」與原因，PCIe 頻寬低於門檻時提示「可能較慢」，不再列遊戲清單。API：`GET /api/vr-dualgpu`（`pair_state`＝`auto`｜`on_only`｜`none`、
`pair_why`、`auto_all_games`；Windows 另有 `win_runtime_disabled`；`compat` 欄位列相容紀錄，`failures` 照舊列一卡一眼失敗過的；
`gpus_ok`／`reason` 留給舊網頁，意思是「自動會不會用」）＝`GET /api/vr-compat`；`POST /api/vr-dualgpu/clear`＝`POST /api/vr-compat/clear`
（清整款遊戲的紀錄）。字串 20 個語系都有。

## 6. 「自動」對所有遊戲開放（§AUTO-ALL，2026-12-20）

2.1.28 起沒有任何寫死的遊戲名單。原本一個常數 `kDualVerifyActs` 同時管「自動能不能給清單外的遊戲」與「核對到右眼不同要不要停分眼」，
現在是兩個互不為前提的常數（`Sunshine/tools/linux_vr/common/viple_vr_ipc_proto.h`，兩個平台同值）：

| 常數 | 值 | 管什麼 |
|---|---|---|
| `kAutoDualAllGames` | `true` | server：「自動」也給沒有已知設定的遊戲。`false` 時那些遊戲回一張卡、原因 `OTHER` |
| `kVerifyContentActs` | `false` | layer：核對到右眼**內容不同**時要不要停分眼。`false`＝只記 log；連續兩次在狀態面板顯示「右眼可能不正確」，兩張卡照用 |

右眼**空白或凍住**（§DUAL-VERIFY-HARD）是明確故障，不看這兩個常數，連續兩輪就由第一張卡畫兩眼。

### 為什麼開放、為什麼內容不同仍不動作

- 開放不需要「核對很準」：清單外遊戲的主要風險是起不來、沒有畫面、第二張卡出錯、右眼空白或凍住，這些不靠內容比對就偵測得到。
- 會動作的核對（空白、凍住）的誤判證據：兩個平台各 16 款的 5 分鐘場次與 2.1.29 的 Windows 複測（各 3 分鐘）都沒有誤觸發；
  注入 `bblank`、`bfreeze` 兩台都退回一張卡（約 20 秒、70 秒）。**這些幾乎都是有已知設定的遊戲**，清單外的樣本很少。
- 內容不同不動作是使用者 2026-12-18 的決定，不是「驗過就打開」：只畫在右眼的 HUD、兩張卡各自模擬的粒子本來就會不同，
  用左眼當裁判先天分不出來（`viple_layer_verify.h`）；誤判一次就整場退回一張卡。

### 開場前就擋掉的（「自動」）

- 兩個平台：不是 PCVR、沒有 Steam appid、client 沒提 HEVC 一幀兩張、主機停用、卡不足或沒有編碼器、兩張卡不合適（`PAIR`）、同一個 build 之前失敗過。
- Windows（`query_runtime`，「啟用」也擋）：反作弊、只用 D3D12、自帶 `d3d11.dll`／`dxgi.dll`、分不出執行檔、使用者自己開著 SteamVR。
- Linux：反作弊（`compat::linux_auto_dual_allowed()` → `win_game_probe::scan_anticheat()`，2026-12-20 新增）。檔名規則與 Windows 共用，
  只列檔名、不讀內容，同一個 build 只看一次；資料夾讀不到、是空的、裡面有讀不了的目錄、或超過 50000 項＝說不出有沒有，也用一張卡（原因 `HOST_CONDITION`）。
  只有「自動」＋沒有已知設定的遊戲才檢查；「啟用」照舊不檢查。Linux 其他做不到的類型（例如 Proton 的 D3D12）開場前不擋，由 layer 在開場後回報。

### 現有的安全網

接得住：

| 失敗 | 當場 | 下一場（「自動」） |
|---|---|---|
| 第二張卡出錯、沒有第一幀、幀停住、兩眼都黑 | 同一次啟動改一張卡重開（中途出錯由第一張卡接手） | 略過兩張卡 |
| layer 分不了眼、遊戲不支援（`dual_not_split`） | 繼續用一張卡 | 略過 |
| 右眼空白或凍住（layer 核對得了的引擎） | 連續兩輪 → 第一張卡畫兩眼，畫面不斷 | 同一個 server 版本略過，換版本再試 |
| Windows：遊戲跑不了我們的 runtime（`shim`、`hello_timeout`、`game_exited`） | **這一次啟動會結束**；從頭盔 VR 介面開的場次收到代碼 26 會自動重開一次（§VR-COMPAT-RETRY），其他開法與舊 client 要自己再開 | 經 SteamVR（`game_exited`／`hello_timeout` 在這個 build 成功過時要連續兩次） |
| Windows：DXVK 共用貼圖開不起來（遊戲內影片空白） | 同上 | 經 SteamVR |
| 進 VR 後很快閃退（`game_exited_early`） | 這一場結束 | 同一個 build 連續兩次、從沒成功過才略過 |

接不住（只有提示，或完全沒有）：

| 失敗 | 現況 |
|---|---|
| 右眼內容不對但不是空白或凍住（少陰影、少物件，例如 Assetto Corsa Competizione） | 狀態面板提示；使用者自己選「關閉」 |
| 比一張卡慢 | 依規則不退；面板顯示分工比例與幀率 |
| 直接用 Vulkan 的引擎、格式不能縮圖、第二張卡降著色密度時，右眼空白或凍住 | layer 不核對（log `second-GPU check off`）；server 的兩眼比對只記錄與提示 |
| 左眼錯 | 核對只看右眼 |
| 只有一眼黑 | `black_frames` 看的是兩眼合併的亮度，任一眼亮就算有畫面；只能靠上面的右眼空白核對 |
| 健康檢查通過之後才當掉（不是顯示卡錯誤） | 不留紀錄，下一場照樣用兩張卡 |
| 要在遊戲裡切到 VR、要在桌面按按鈕的遊戲 | 與幾張卡無關，等不到畫面就結束 |
| 兩次核對之間才壞 | 等 server 的兩眼比對要求核對，或下一次定期核對（3～10 分鐘） |

### 還沒在實機驗過

- Windows 的「自動」從沒在合適的一對卡上跑過（測試主機的兩張卡會回 `PAIR`）；Windows 的證據都來自「啟用」。
  清單外的遊戲在這種主機上會從 SteamVR（單卡 AV1）換到我們的 runtime（HEVC）。
- Linux 的反作弊檢查還沒對真的帶反作弊的遊戲跑過，只有單元測試。

## 7. 硬體測試計畫（還沒執行）

前置：`vr_pcvr=enabled`；Windows host 的 `vr_windows_runtime_path` 預設為 `auto`（單卡測試需暫設 `enabled`）；每一項跑完看 server log 的 `[VIPLE-VR-COMPAT]`、
`[VIPLE-VR-ORCH] step=` 與網頁 VR 分頁的紀錄。頭盔場次前照規定先跑 `scripts/vr/precheck_updates.sh`。

CachyOS（雙 1660 Ti，Linux server）：

1. 舊紀錄：放一份舊的 `vr_dualgpu_state.json`（含 Eleven Table Tennis）→ 重啟 server → log 有
   `old one-GPU-per-eye failure records (vr_dualgpu_state.json) are no longer used`、舊檔變 `.migrated`、網頁沒有這筆失敗；
   開 ETT → 協商 `choice=dual`。
2. 同一次啟動退單卡：`vr_dual_gpu_dev_fault=gpu:20` 開 ETT → 20 秒後 `second_gpu` → `fallback in the same launch: dual -> runtime`
   → 頭盔沒有斷、遊戲重開成單卡、`works step=runtime`；client log 有 NOTICE reason=129（SECOND_GPU）。注入造成的失敗不寫紀錄
   （`failure not recorded … development fault injection is configured`），下一場照樣 `choice=dual`。
   同樣用 `stall:20`、`degrade:20` 各一次（degrade 不重開，layer 當場由第一張卡接手兩眼）。
3. layer 沒分眼：client 選「啟用」，挑一款沒有已知設定、layer 會 DualDeclined 的遊戲 → 30 秒後 `dual_not_split`，
   之後 `works step=runtime`，畫面不斷。
4. xrizer 不認得的介面：挑一款已知 xrizer v0.6 不支援的舊 OpenVR 遊戲（或暫時換一個刪掉某個 IVRSystem 版本的 xrizer 建置），
   確認 `~/.local/state/xrizer/xrizer.txt` 的實際內容、server 在幾秒內以 `shim` 結束並給 COMPAT_UNSUPPORTED（27），
   不是 90 秒逾時。確認 Proton 遊戲（容器內）的 xrizer log 也寫在同一個路徑。
5. 介面掃描：第一次開某個 build 時 log 有 `interface scan ... verdict=... files=[...] ms=...`，看讀了哪些檔、花多久；
   同一個 build 第二次不再掃。確認 xrizer 的 `vrclient.so` 掃得到 IVRSystem 版本（否則全部是 unknown）。
6. 換 build：手改紀錄檔把 buildid 改成舊值（或等遊戲更新）→ 下一場 `new build: retrying`，結果寫回時 `earlier results cleared`。
7. HOLD 不歸咎：清掉某款遊戲的 EULA 接受狀態再開 → HOLD → 取消 → 紀錄沒有新增失敗。

Windows host（RTX 5060 Ti＋GTX 1660 Ti）：

1. runtime 路徑正常：ETT 單卡 → `works step=runtime`；M2 一卡一眼（`force_gpu_pair`）→ `works step=dual`。
2. 沒分眼（12-09 的實例）：ETT 新版＋OpenComposite 跑一卡一眼（含旁觀鏡頭／前置跳過讓 `A≈84`）→ layer log 有 MP-STAT 左眼=0 右眼=0；
   server log 每 5 秒一行 `split stats: split=0% one-GPU=0%`（括號內 `detail` 顯示 `eyeOne=0 nonEyeOne=84` 等）、約第 10 秒 `dual may not be splitting`、
   約第 20 秒 `dual not splitting … keeping two GPUs`（每場一次）→ 遊戲**不重開**、不記失敗、20 多秒後照樣 `works step=dual`；頭盔狀態面板的分工比例很低。
   對照：分得開的 build（或 Linux 上已驗證的遊戲）統計是 split 高、不印 `dual not splitting`。
3. 同一次啟動退單卡：M2 下 `vr_dual_gpu_dev_fault=gpu:20` → 同 CachyOS 2，確認 Windows 的 HKLM implicit layer 在重試前已撤掉、
   重試那一次 `layer=none`、畫面由 runtime 並排擷取正常。
4. 下一場換 SteamVR：讓 runtime 路徑起不來（例：暫時把 DXVK 的 d3d11.dll 換成壞檔，遊戲接上前就結束）→ `game_exited`
   記在 runtime、STATE ERROR 26、新 client 顯示「下次會改用較相容的方式」；再開一次 → 協商 `choice=steamvr`、走 SteamVR 正常。
5. OpenComposite 放棄：用會觸發 `Hit stubbed file`／`Abort!` 的遊戲（或 OC 的除錯建置）確認 `%LOCALAPPDATA%\OpenComposite\logs\opencomposite.log`
   的實際位置與內容、server 在幾秒內判 `shim` 並結束遊戲（對話框卡住的遊戲行程要被 finish 結束）、下一場走 SteamVR。
   同時確認 OC 每次啟動是重寫還是接著寫 log（`shim_watch_t` 兩種都處理，但要實測）。
6. 介面掃描在 SYSTEM＋模擬使用者身分下讀得到 Steam 收藏庫的遊戲檔案，`verdict` 合理；對 ETT（Unity）看讀了
   `XRSDKOpenVR.dll`／`global-metadata.dat` 哪些。
7. 舊 client（2.0.528 以前）連新 server：錯誤 26 顯示成一般錯誤、NOTICE 0x80 顯示成既有的「雙顯卡已關閉」，不當掉。

## 8. 單次啟動結果行與匿名 log 摘要（§VR-COMPAT-LOGDROP）

每一次 PCVR 遊戲 `/launch`（含同一次啟動裡的退階重開；SteamVR、runtime、dual 三階皆涵蓋）結束時，編排器（`vr_orchestrator.cpp` 的 `outcome_tracker_t`）只寫一行（格式與字元白名單過濾在 `vr_compat_outcome.h`）：

```text
[VIPLE-VR-COMPAT] outcome appid=<n> build=<id|?> os=<win|linux> shim=<opencomposite|xrizer|native|-> first=<step> final=<step> result=<ok|fallback|failed|aborted> checks=<check[,check…]|-> streamed=<秒> fps=<平均|-> split=<千分比|-> gpus=<1|2> pair=<dual|single|->
```

- `first`／`final`：這次啟動最初選的與最後落點的階梯步驟（`dual`／`runtime`／`steamvr`）。
- `result`：`ok`＝`final` 記成可用；`fallback`＝同次啟動有退階且最後可用；`failed`＝最後一階仍失敗；`aborted`＝判定前就結束（使用者／client 停止或 server 關閉）。
- `checks`：啟動期間發生的失敗健康檢查名稱（去重、依發生順序、最多 6 個，無則 `-`）。
- `streamed`／`fps`／`split`：`final` 那一階的串流秒數、平均幀率（SteamVR 由 `bridge::capture_health().pushed_fps` 取樣；runtime／雙卡路徑由 `capture_pushed_stats()` 與 `compute_mean_fps()` 依推出幀數與跨距計算，無足夠資料時 `-`）、`final=dual` 時最後一則分眼統計的 `split_permille`（非 dual 時 `-`）。
- `consist`：§VR-DUAL-CONSIST 的兩眼一致性（只有 `final=dual` 且場次中有取樣時才有）：`ok`＝全部一致、`warn`＝零星不一致、`bad`＝曾有連續 N 次不一致（`checks` 會同時帶 `dual_inconsistent`）。先只記錄、不自動退回單卡，門檻 `vr_dual_consist_min_ratio`／`vr_dual_consist_min_corr`／`vr_dual_consist_warn_after` 在 `sunshine.conf`。
- 隱私：不含路徑、使用者名稱、主機名稱、遊戲名稱或自由文字；`build` 僅留數字、`checks` 僅留 `[a-z0-9_-]`。
- 匿名 log 摘要：`logdrop.cpp` 的 `scan_summary_body()` 掃描 `[VIPLE-VR-COMPAT] outcome` 行，`build_summary()` 以 `keep_chars()` 過濾後在 `# summary:` 加上 `vrCompat=<appid>:<final>:<result>[:<consist>][,…]`（依出現順序、最多 8 筆；consist 只有一卡一眼場次才有）。PCVR 串流場次結束後經 `rtsp.cpp` → `stream::session::join()`（`stream.cpp`）呼叫 `logdrop::auto_upload_async("session-end")`，沿用原本同意設定與節流上限。
