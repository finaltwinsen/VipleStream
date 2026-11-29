# 帕魯直接提交（palvr）技術規格

日期：2026-11-29；實測與三項修正見文末「實作狀態」（2026-11-30）。狀態：設計；第 0、1 期已寫進程式。本文件只描述 Windows host 上「拿掉第三方注入器之後，兩眼畫面與頭盔姿態怎麼接上」的路徑，並定義 Windows 與 Linux 共用的 palvr 介面。

一句話：**建議走路線 B**。palvr 元件把兩眼畫面以共享貼圖環交給 server，server 把已經收到的頭盔姿態用同一份共享記憶體直接還給 palvr。SteamVR、driver、頭盔端的 `0x81` 都不進這條新路徑的第一期。路線 A 留著當退路，路線 C 只適合當除錯鏡像。

---

## 0. 範圍與不在範圍

在範圍：

- 比較路線 A／B／C，並給建議。
- 定義 palvr 與外界的介面（姿態輸入、畫面輸出、與既有動態向量通道的幀對應）。這份介面要能直接實作。
- 分期，以及第一期可以無人驗證的完成條件。

不在範圍：

- palvr 元件怎麼載入遊戲行程。本文件從「它已經在遊戲行程裡」開始。
- 引擎內部怎麼套視圖矩陣。元件側只保證：每幀能讀到本文件的姿態槽，並把「這一幀實際拿去算圖的那一筆」寫回畫面描述符。
- 改 `0x81`／`0x82` 線上格式、改頭盔端重投影公式、Linux 雙卡編碼。那些沿用 `docs/vr_architecture.md` 與 `docs/specs/linux_vr_backend_v2.md`。
- 真正的 OpenVR 遊戲。它們繼續走現有的 driver 路徑（`captureSource = 1`）。

不確定的事實在本文寫「未確認」，不拿推測冒充已查證。

---

## 1. 現況（本輪查過的程式）

### 1.1 今天的 PCVR 資料流

`docs/vr_architecture.md:162-194` 的流程，對到現在的程式是：

1. 頭盔送 `0x5506`。`stream.cpp:2572-2591` 收進 session，最新的一筆才呼叫 `vr_publish_tracking`（`stream.cpp:2605-2640`）。
2. `vr_publish_tracking` 把 `sampleId`、姿態、手把、`target_server_qpc`（`sampleTime + predictNs + 時鐘對映`）交給 `vr::bridge::publish_tracking`（`vr_bridge_win.cpp:4006-4007`）。driver 從 tracking ring 讀（`vr_ipc_abi.h:438-464`）。
3. driver 在 `SubmitLayer` 記下第 0 層的 `mHmdPose`（`direct_mode.cpp:365-405`），在 `Present` 裡合成 SBS、對 `shared_fence` 發 Signal、寫 `vripc_frame_desc_t`、設 `evtFrm`（`direct_mode.cpp:816-926`）。
4. 這一幀的 `echo_sample_id` 與 `render_pos`／`render_rot` 不是遊戲自己填的。`pose_history_t::match` 用第 0 層姿態在歷史樣本裡找角距離 `< 1°` 的那一筆（`pose_history.cpp:105-186`，呼叫點 `direct_mode.cpp:879-900`）。對不上就 `POSE_FALLBACK` 且 `echo_sample_id = 0`。
5. `display_vr_t::capture`（`display_vr.cpp:914`）等 `evtFrm`（`:1382`），讀描述符（`:1413`），在 CPU 端等 `shared_fence`（`:1452-1495`，不等對方程式的 GPU fence，對應 `docs/vr_architecture.md:236` 不變式 8），`CopyResource`（`:1610`），把描述符抄進 `vr_frame_meta_t`（`:1622-1633`，欄位定義 `vr_frame_meta.h:49-68`）。
6. 編碼執行緒組 24 B 的 `0x81`。頭盔用 `renderPose ∘ eyeToHead` 做投影層（`xrcontext.cpp:5985-6014`）。`echoSampleId` 是重投影要對回的那一筆樣本。

工廠：`video.h:61` 的 `captureSource == 1` 才建 `display_vr_t`（`display_base.cpp:1215-1233`）。`0` 是桌面 DDA／WGC。

共享貼圖是 **server 建的**。`vr_bridge_win.cpp:2140` 用 `D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE` 建三張，經 `TEXTURES` 把 handle 交進對方行程（`vr_ipc_abi.h:263-276`）。`docs/vr_architecture.md:213` 寫「貼圖和 fence 由 driver 建立」，與這段程式不符。實作以程式為準。

格式只有 `DXGI_FORMAT_B8G8R8A8_UNORM`（`vr_ipc_abi.h:86`）。driver 合成時把 sRGB 視圖解成線性再寫回 sRGB 編碼（`compositor_ps.hlsl:1-6`）。

### 1.2 姿態與畫面怎麼配對

配對鍵是 `sampleId`，不是畫面序號。

- 上行樣本：`vripc_tracking_slot_t.sample_id`（`vr_ipc_abi.h:440`）。
- 下行畫面：`vripc_frame_desc_t.echo_sample_id`（`vr_ipc_abi.h:473`），旗標 `VRIPC_FRM_POSE_VALID`／`ECHO_MATCHED`／`POSE_FALLBACK`（`vr_ipc_abi.h:181-187`）。
- 畫面描述符還帶 `render_pos`／`render_rot`（client 空間）、`present_qpc`、`t_target_qpc`、`fence_value`、`tex_idx`（`vr_ipc_abi.h:466-486`）。

`pose_history` 是幾何猜測：SteamVR 交給遊戲的姿態可能帶 seated／chaperone 偏移，所以 driver 先求一個穩定的 Δ，再把 `mHmdPose` 乘回去（`pose_history.cpp:182-183`）。猜錯時頭盔的 ATW 用錯基準。

Linux 第二版拒絕這種猜測。它要畫面描述符帶「算這一張像素時實際用的 `sample_id` 與 pose」（`docs/specs/linux_vr_backend_v2.md:618-622`），並用擷取環加決定性幀序號，不用 `present_index % 2`（同檔 `:366-387`、`:388-398`）。Windows 的 palvr 介面跟這一套對齊，以後兩邊的元件才吃得進同一份標頭。

### 1.3 動態向量現在跟誰對

遊戲行程裡的元件把 DLSS 的動態向量與深度降採樣後，經具名管線與共享記憶體交給 server。協定是 `vr_mv_ipc_abi.h`，配對純函式是 `vr_mv_pair.cpp`。

- 描述符有 `mv_frame_id`、`game_present_qpc`（雙眼齊後第一次 present）、`gpu_done_qpc`（readback fence 完成）、`pending_mv_frame_id`（`vr_mv_ipc_abi.h:169-191`、`:160-164`）。
- `match_mv_frame` 的錨點是 **driver 的 `present_qpc`**（`display_vr.cpp:1652-1661`）。規則（`vr_mv_pair.cpp:104-124`）：候選是 `gpu_done_qpc ≤ driver Present`、而且不比 `max(6·T, 50 ms)` 舊的那些，取 `mv_frame_id` 最大的一筆。已經配過就是 `already_used`（重送，不把舊向量再送一次）。若有一筆更新的 pending、而且它的 GPU 在 Present 前就做完，整張不配（不能拿上一筆頂）。
- 這個「Present 之前 GPU 已做完」成立，是因為中間還有 SteamVR 合成。遊戲 present 早於 readback 完成，readback 完成又早於 driver Present。錨點若改成遊戲自己的 present，`gpu_done_qpc` 會落在錨點之後，現有規則會把它判成 `too_new`。直接提交必須換錨點，見 §4.4。
- 連線身分：client PID 必須等於 driver 回報的 `scene_pid`，`scene_pid == 0` 直接拒絕（`vr_mv_bridge_win.h:8-9`、`vr_mv_bridge_win.cpp:928-933`）。`scene_pid` 來自 SteamVR 的 `VREvent_SceneApplicationChanged`（`driver_main.cpp:324-328`）。沒有 SteamVR 時這個值維持 0，現有動態向量通道會拒絕連線。

### 1.4 手把、邊界、編排

- 帕魯吃 Xbox 手把。`vr_padmode` 把 `0x5506` 的兩手狀態合成一支虛擬 Xbox 360（`vr_padmode.h:3-8`）。合成發生在 server，`vr_publish_tracking` 之前或之後都只是呼叫順序（`stream.cpp:2572-2587`），不經過 SteamVR 的輸入堆疊。ViGEm 的建立在輸入執行緒（`input.cpp:2522-2526`）。
- 要不要啟用，看「場景程式是誰」。PID 來源是 driver 的 `scene_pid`（`stream.cpp:7921` 一帶把 `vr::bridge::status().scene_pid` 交進去）。捷徑覆寫在商店查詢之前（`vr_padmode.cpp:151-162`）：`pid != 0` 才套用，避免沒有遊戲時插上手把。沒有 driver 就沒有 PID，手把模式不會自己打開。
- 遊戲若走 XInput 震動，ViGEm 的回授走一般手把 rumble（`platform/windows/input.cpp:351` 組訊息，`stream.cpp:1601` 送出），不走 driver 的 haptic ring。頭盔端有沒有把這則 rumble 轉成 OpenXR haptic：未確認。
- chaperone：driver 把邊界標成不由自己畫，實際邊界在頭盔上（`docs/vr_architecture.md:372`）。帕魯以 `-emulatestereo` 跑時不查 OpenVR 的遊玩區。host 上沒有 SteamVR，不影響這款遊戲的邊界。
- 編排器狀態從 `precheck` 走到 `launch_app`（`vr_orchestrator.h:24-42`），中間含部署 driver、啟動 SteamVR、等 HMD。遊戲參數已能走 `steam.exe -applaunch`（`vr_orchestrator.cpp:840-841`，捷徑語法 `vr_shortcuts.h:4-9`）。`-emulatestereo` 可以放進既有的 args，不必新做一個啟動器。要省掉的是 SteamVR 那幾步。

### 1.5 延遲基準（拿來比，不是新量到的數字）

`docs/vr_architecture.md:768-787`，90 Hz、SBS，單位 ms，p50 預算：

| 段 | 預算 p50 | 現況備註 |
|---|---|---|
| 取樣到 server 收到 | 0.2 + 1.5 | 上行，三條路線相同 |
| server 收到 → 遊戲拿到姿態 | 0.1 + 1.0 | 含等遊戲來取 |
| 遊戲算圖 + vrcompositor | 11.1 | 重負載再多約 5–11；`pipeline_frames ≈ 2.1` 時這段加上前一段可到約 23 |
| driver 合成 SBS | 0.6 | |
| IPC、等 fence、複製 | 0.4 | 文件註記有負載時約 2.3（`docs/vr_architecture.md:777`） |
| NVENC | 3.5 | 三條路線相同 |

下面的「預估」都是用這張表加減，不是新的實測。

### 1.6 引擎側已經知道的事實

使用者於 2026-11-29 實測：

- 帕魯（Unreal Engine 5.1）加 `-emulatestereo` 後，在一般視窗裡畫出左右並排的兩個視圖。Windows 的 D3D12 與 Linux Proton 的 D3D11 都看過。
- palvr 元件在遊戲行程裡可以：(a) 每幀從外部取得頭部姿態、每眼投影與眼距，套到這兩個視圖；(b) 知道每幀的呈現時刻。
- 引擎的 2D 介面目前橫跨兩眼只畫一次，已經烘進這張並排顏色緩衝，不是獨立的一層。

視圖是哪一張 render target、呈現掛在哪一個佇列：未確認。介面不依賴這個答案；複製的順序要求寫在 §4.3。

---

## 2. 要補上的兩件事

拿掉第三方注入器之後：

1. 沒有人把兩眼畫面送進 VR 擷取。`display_vr_t` 只認 driver 的 frame ring。
2. 沒有人把頭盔姿態交給遊戲。姿態停在 `publish_tracking` 寫給 driver 的那份 ring。

直接提交要同時補這兩條，而且畫面描述符上的姿態必須是「畫這張圖時用的那一筆」，不是呈現當下最新的一筆。頭盔的 ATW 是 `q_now · inverse(q_render)`（`docs/vr_architecture.md:365`）。`q_render` 錯一幀，旋轉補幀就補錯。

---

## 3. 三條路線

### 3.1 路線 A — palvr 自己當 OpenXR／OpenVR 應用程式

#### 資料流

```
頭盔 0x5506
  → server vr_publish_tracking
  → 現有 driver tracking ring
  → SteamVR
  → palvr：xrWaitFrame / xrLocateViews
  → 把姿態套進引擎的兩個視圖
  → 引擎畫進自己的顏色緩衝
  → palvr 複製進 OpenXR swapchain，xrEndFrame
  → SteamVR 合成器 SubmitLayer / Present
  → 現有 driver 合成 SBS、pose_history 配對
  → 現有 display_vr_t → 編碼 → 0x81
```

server、driver、client 的穩態路徑可以一行都不改。遊戲行程變成 SteamVR 的場景程式之後，`scene_pid` 會更新（`driver_main.cpp:324-328`），動態向量的身分檢查與 padmode 有機會沿用。這點未在這條路徑上實測過。

#### 要改的檔

| 側 | 檔案 | 做什麼 |
|---|---|---|
| palvr | 新元件（本 repo 尚未有目錄） | OpenXR session、D3D12 綁定、每幀複製、`xrWaitFrame` 的執行緒 |
| server | 無 | |
| driver | 無 | |
| client | 無 | |
| 動態向量元件 | 無，若場景 PID 真的是遊戲 PID | 未確認 |

#### 每幀時序與延遲

與 §1.5 同一條管線，再加兩段：

- 複製進 runtime swapchain：SBS `3456×1728` BGRA 約 24 MB，同一張卡上的複製估計 0.3–0.8 ms。
- `xrWaitFrame`：OpenXR 要求每一幀先等。SteamVR 會在這裡把應用程式的步調鎖到頭盔週期，等待可以是 0 到約一個週期（90 Hz 為 11 ms）。掛在遊戲執行緒上，引擎的 tick 就被這段等待拉開。掛在別的執行緒上，`xrWaitFrame`／`xrBeginFrame`／`xrEndFrame` 仍須維持順序，而且 `xrLocateViews` 的 `displayTime` 會和引擎正在畫的那一幀對不上。

淨效果：不會比現有 SteamVR 路徑短，多一次複製，再加 0–1 幀的等待。driver 合成的 0.6 ms 與 vrcompositor 的排程都還在。

#### 姿態與畫面的配對

仍是 `pose_history` 的幾何配對（`direct_mode.cpp:879-900`）。palvr 就算知道自己用了哪一筆 `sampleId`，driver 也看不到，除非另外傳。這正是 Linux 第二版要廢掉的猜法。

#### 動態向量

錨點仍是 driver Present，`match_mv_frame` 不用改。前提是 SteamVR 仍把這個行程當場景程式，否則 `scene_pid == 0`，管線在握手就被拒絕。

#### 手把

與今天相同：padmode 看到場景 PID 後，依捷徑開 ViGEm。VR 手把也還在，只是帕魯不用。

#### HUD

OpenXR 可以另交一張 `XrCompositionLayerQuad`。但現有 driver 會把第 0 層與後面的層都畫進同一張 SBS（`frame_compositor.h:1-6`：第 0 層不透明，其餘 alpha 混合），client 再用一個 `renderPose` 做 ATW（`xrcontext.cpp:5985-6014`）。烘進 SBS 的平面圖層到了頭盔仍會跟世界一起被轉走，不是頭鎖的平面。

而且今天的 2D 介面已經畫進並排顏色緩衝。palvr 若拿不到「還沒疊上介面的兩眼」和「單獨的介面貼圖」，OpenXR 多一層也沒有東西可交。能不能在引擎裡把介面拆開：未確認。

真的要頭鎖平面，client 得另收一張貼圖再交自己的 quad。那是路線 B 第四期的事，路線 A 並沒有少做。

#### 失敗時

- session 建不起來：遊戲繼續以並排視窗跑，頭盔側仍是 driver 沒有場景時的黑幀（`display_vr.cpp:1397-1401`、`push_black` 在 `:887-911`）。
- `xrWaitFrame` 或資源狀態打架把裝置打掉：遊戲畫面中斷。這是這條路線最不好收拾的失敗，因為等待發生在遊戲行程裡面。
- SteamVR 或 driver 掛了：與今天相同，編排器走 `driver_lost`。

#### 工作量

palvr 側約 2–4 週。server／driver／client 為 0。看起來省，但下面的風險不因為少改檔就變小。

#### 最大的風險

在別人的 D3D12 裝置上跑 OpenXR。

- 引擎擁有裝置、佇列與資源狀態。palvr 要嘛把複製錄進引擎的命令列（必須掛在引擎允許的點，未確認有沒有這種點），要嘛用另一條佇列。後者要等引擎那一幀的寫入完成，再把來源轉成可複製的狀態。轉錯狀態，下一幀會花掉或裝置移除。
- `xrWaitFrame` 與引擎自己的呈現節奏互相拉扯。並排視窗的 Present 不會因為 OpenXR 在等就停。
- runtime 是否接受「建立 instance 之前就存在」的 `ID3D12Device`：未確認。轉接器還必須與虛擬頭盔的 LUID 相同（`vr_ipc_abi.h:247-248`）。
- Linux 對不齊。`linux_vr_backend_v2.md:591-595` 的做法是行程內的姿態 runtime，不走桌面上的 SteamVR／Monado。路線 A 的元件在 Linux 得重寫一套。

### 3.2 路線 B — palvr 把畫面直接交給 server（建議）

#### 資料流

```
頭盔 0x5506
  → server vr_publish_tracking
  → 寫入 palvr 姿態環（與寫給 driver 的那份無關）
  → palvr 讀最新一筆，套進兩個視圖，記下 sample_id
  → 引擎畫出並排視圖
  → palvr 複製進 server 建的 3 張共享貼圖之一
  → Signal(shared_fence) → 寫畫面描述符（含這一幀用的 sample_id）→ SetEvent
  → display_palvr（新的擷取來源）CPU 等 fence → CopyResource
  → 填 vr_frame_meta_t（與 display_vr 同一組欄位）→ 既有編碼與 0x81
```

SteamVR 與 driver 不在這條線上。client 看到的仍是帶 `echoSampleId` 與 `renderPose` 的 SBS。

#### 要改或新增的檔

| 側 | 檔案 | 做什麼 |
|---|---|---|
| 共用 | 新增 `Sunshine/src/vr/palvr_abi.h` | §4 的 POD。Windows 與 Linux 都 include 這一個檔 |
| server | 新增 `Sunshine/src/platform/windows/palvr_bridge_win.cpp`（加標頭） | 管線、共享記憶體、三張貼圖、兩支 fence、兩個事件。建置掛進 Windows 的 cmake |
| server | 新增 `Sunshine/src/platform/windows/display_palvr.cpp` | 從 palvr 的 frame ring 擷取。迴圈對齊 `display_vr.cpp:1382-1633`，不要把 `display_vr_t` 改成兩用 |
| server | `Sunshine/src/video.h`、`display_base.cpp:1215` | 新的 `captureSource` 值 `2`。`0` 與 `1` 的分支不改行為 |
| server | `Sunshine/src/stream.cpp` 的 `vr_publish_tracking`（`:2605`） | 直接提交這一場，多寫一份 palvr 姿態環。沒有這場時函式與現在相同 |
| server | `Sunshine/src/vr/vr_orchestrator.cpp` | 直接提交模式跳過部署 driver、啟動 SteamVR、等 HMD。遊戲仍用 `launch_vr_app`（`:841`） |
| server | `vr_mv_bridge_win.cpp:928` | 身分改認 palvr 握手的 PID，不再要求 `scene_pid` |
| server | `vr_padmode` 的 PID 來源（今天是 `vr::bridge::status().scene_pid`） | 改問 palvr 的 PID。決策表（捷徑、ViGEm）不動 |
| server | `vr_mv_pair.cpp` 的呼叫端 | 錨點改為 §4.4。純函式的時間規則可留，呼叫端換時間；幀序號配對是新增的一條路 |
| palvr | 元件本身 | 讀姿態、寫畫面、維護 §4.5 的行程內幀序號。不呼叫 OpenXR |
| 動態向量元件 | 同一行程 | 發布時讀那個幀序號，寫進描述符（§4.4） |
| driver | 無 | |
| client | 第一到三期無 | 第四期的平面 HUD 才要動 `xrcontext.cpp` |
| Linux（後期） | 新的 `palvr_bridge` 平台檔 | 同一份 POD。傳輸改 memfd、eventfd、dma-buf。不在第一期 |

`vrFlags == 0` 的桌面路徑不進這些分支（不變式 5，`docs/vr_architecture.md:231`）。

#### 每幀時序與延遲

相對於 §1.5，拿掉的是：

- 「等遊戲向 SteamVR 取姿態」裡頭、花在 compositor 排程的那一段。
- vrcompositor 本身。
- driver 合成 0.6 ms。
- `pose_history` 對不上時的那一幀錯誤姿態（這不是平均延遲，是錯誤）。

留下的與新增的：

- 上行 1.7 ms 不變。
- server 寫姿態環：與現在寫 driver ring 同一量級（預算 0.1 ms）。
- 引擎算圖。UE 的渲染執行緒通常比遊戲執行緒晚一幀。`-emulatestereo` 實際排了幾幀：未確認。預算先按 1 幀（90 Hz 約 11 ms）計，不按 SteamVR 的 2.1 幀。
- 複製進共享貼圖：估計 0.3–0.8 ms，錄在眼睛畫完之後、同一條佇列上時，會疊在算圖尾端，不一定全額加到牆上時間。
- server 等 fence 與 `CopyResource`：與現在的 0.4–2.3 ms 同一段程式。
- NVENC 3.5 ms 不變。

粗估比現有路徑少約 8–15 ms（少掉 compositor 的那一幀，再少掉 0.6 ms 合成）。SteamVR 跑在 `pipeline_frames ≈ 2.1` 時，差距會更大。這是估計，第一期的探針要量「姿態寫入 → 畫面描述符裡的 `present_ticks`」。

第一期 **不** 在 palvr 裡睡覺等頭盔的預測時刻。遊戲用自己的幀率跑，server 沿用現在的丟幀（`display_vr.cpp:1572-1591` 那類「來不及編就還 slot」）。LATCH 在這期沒有可調的 host 步調。刻意等幀是第四期，而且要做成可關，避免重蹈 `xrWaitFrame` 把遊戲卡住。

#### 姿態與畫面的配對

決定性，不猜測：

1. server 每筆樣本寫一個姿態槽，`sample_id` 就是上行的 `sampleId`。
2. palvr 在動手畫之前讀一筆，把 `sample_id` 記在這幀的本地狀態。引擎若晚一幀才呈現，描述符仍寫當初那一筆，不改寫成呈現當下最新的一筆。姿態環 8 格就是為了這段管線（與 `VRIPC_TRK_SLOTS` 相同，`vr_ipc_abi.h:78`）。
3. 描述符的 `render_pos`／`render_rot` 是 **實際套進視圖的值**。server 把它抄進 `vr_frame_meta_t`，`echoSampleId = sample_id`，旗標 `POSE_VALID | ECHO_MATCHED`。
4. 這一幀還沒套過任何姿態（連一筆 `sample_id != 0` 都沒有）：描述符設 `PALVR_FRM_POSE_NONE`（`0x200`），`sample_id` 與 `render_pos`／`render_rot`／`fov_tan`／`ipd_m` 都是 0。不要填單位四元數。這不是 `POSE_FALLBACK`。`POSE_FALLBACK` 是已經有上一筆，但過期或對不上。server 不把 `POSE_NONE` 當成有效姿態送去重投影，也不把它算成條碼不一致（條碼解出的 sample 是 0、眼別與 `frame_lo` 都對，算命中；條碼壞掉仍算不一致）。
5. 有套過一筆 `sample_id != 0`，但已超過 server 認定的新鮮窗口：`POSE_FALLBACK`，`echoSampleId = 0`。server 側沿用「最近約 2 秒有發布過才留 `ECHO_MATCHED`」的檢查（`vr_bridge.h:705` 附近的說明）。palvr 不可以自己把 `ECHO_MATCHED` 寫成已核對。

recenter（client 的 `0x5507/02`）由 server 在寫入姿態環之前套進姿態，並把 `space_epoch` 加一。palvr 不解釋 recenter。如此就不需要 `pose_history` 的 Δ。client 收到的 `renderPose` 與遊戲用的是同一筆，ATW 的基準一致。

#### 動態向量

見 §4.4。沒有 driver Present。第一期若動態向量元件還沒寫幀序號，錨點改用 palvr 的 `gpu_done_ticks`（複製完成），不用 `present_ticks`。理由是現有 `gpu_done_qpc` 晚於遊戲 present（`vr_mv_pair.cpp:122-124`）。

#### 手把

ViGEm 路徑不用改。要改的只有「誰是這一場的遊戲 PID」：palvr 握手帶來的 PID 代替 `scene_pid`。捷徑裡的 `xbox` 覆寫（`vr_padmode.cpp:151-162`）接著就能生效。

帕魯不需要 SteamVR 裡的 VR 手把裝置。兩手的 6DoF 仍在 `0x5506` 裡，padmode 已經拿去合成搖桿與按鍵。

震動：遊戲 → XInput → ViGEm → 既有 rumble 訊息（`stream.cpp:1601`）。這不依賴 SteamVR。頭盔把 rumble 轉成控制器震動的那一段：未確認，列在待決定問題。

#### 少了 SteamVR 之後還缺什麼

| 今天 SteamVR／driver 提供的 | 帕魯要不要 | 路線 B |
|---|---|---|
| 姿態進遊戲 | 要 | 姿態環 |
| 畫面進編碼 | 要 | 擷取環 |
| `echoSampleId` 與 `renderPose` | 要 | 描述符直接蓋章，比幾何配對準 |
| Xbox 手把 | 要 | padmode，只補 PID |
| XInput 震動 | 要 | 既有 ViGEm 回授。頭盔端轉 haptic：未確認 |
| host chaperone | 不要 | 邊界在頭盔（`docs/vr_architecture.md:372`） |
| SteamVR 儀表板、覆蓋層 | 不要 | 沒有。client 自己的提示圖層還在 |
| 注視點編碼 | 不要（第一期） | 旗標不設。client 走均勻 SBS |
| 虛擬 vsync／LATCH | 以後要 | 第一期遊戲自由跑。第四期才讓 palvr 可選地等 |
| 音訊裝置 | 要聽到遊戲 | 見下方 |
| recenter | 要 | server 寫姿態前套用 |
| 其他 VR 遊戲 | 要留舊路 | `captureSource = 1` 保留 |

音訊：`docs/vr_architecture.md:560` 說 VR session 沿用 WASAPI loopback，driver 指定同一個 endpoint，避免和桌面擷取互搶。沒有 driver 時沒有這場互搶。VR session 若在程式裡強制只開 driver 回報的 endpoint，沒有 driver 就會沒聲音。這點未確認，實作第一期時對一下音訊初始化；若是強制的，直接提交模式改回預設輸出裝置。

#### HUD

第一期做不到頭鎖平面，也不假裝做得到。介面已經烘進並排緩衝。三條路線只要只送一張 SBS，頭盔的 ATW 都會把介面跟世界一起轉。

路線 B 的介面先留 HUD 欄位（§4.2，第一期必須為 0）。第四期若 palvr 拿得到單獨的介面貼圖（未確認做不做得到），再把那張小貼圖送進 client，由 client 已有的 quad 路徑疊上去（`xrcontext.cpp` 裡已有本地 quad，例如提示與鍵盤）。在那之前，介面的錯誤與今天 `-emulatestereo` 的並排視窗相同：橫跨兩眼各出現一半。

client 上已有的「HUD 保護」是動態向量的像素啟發式（`xrvideo.cpp:2543-2562`），不是一層平面。它繼續有效，不解決「只畫一次」。

#### 失敗時

- 遊戲還沒連上：擷取端推黑幀，頻率對齊現在 HMD 還沒呈現時的做法（`display_vr.cpp:1397-1401`）。編排器等握手的上限沿用等 HMD 的 45 秒（`docs/vr_architecture.md:549`）。逾時就進錯誤狀態，不啟動 SteamVR 當退路（避免兩條路徑同時搶畫面）。
- 姿態超過 100 ms 沒有新樣本：server 把最新槽標成 stale。palvr 沿用上一筆並在描述符標 `POSE_FALLBACK`。遊戲繼續畫。client 既有的畫面過期政策（約 500 ms 淡出、2 秒進本地環境，`docs/vr_architecture.md:377-379`）仍然作用在視訊上。
- fence 逾時：與 `display_vr.cpp:1452-1558` 相同。CPU 端等，晚到照收，超過預算才還 slot。絕不在 GPU 上等遊戲的 fence。
- 轉接器 LUID 不符：握手拒絕。palvr 不提交。遊戲的並排視窗還在，頭盔是黑的。log 寫拒絕原因，不寫 handle 值（沿用 `vr_ipc_abi.h:24`）。
- 遊戲結束或管線斷裂：generation 作廢，擷取回到黑幀，編排器結束這一場。server 不得卡在等待裡；`display_vr` 的 keepalive（`display_vr.cpp:1066-1086`）要原樣留著，否則擷取執行緒會把行程的 hang detector 觸發。

#### 工作量

到可以無人驗證的第一期：約 2–2.5 週（介面與 bridge 一週，擷取來源一週，探針數天）。編排器略過 SteamVR、padmode／動態向量的 PID，再約一週。palvr 把姿態套進引擎是元件自己的工作，本文件不估引擎掛點。到能戴頭盔看帕魯：約 4–6 週。粗估。

#### 最大的風險

D3D12 開啟 server 的 D3D11 NT 共享貼圖。同一張卡、`B8G8R8A8_UNORM`、NT handle，Windows 10 以後的 DXGI 允許 D3D11 與 D3D12 互開。動態向量規格曾經把這條列為主路徑，但實作改走 readback（`vr_mv_ipc_abi.h:10-11` 寫明遊戲行程不開 server 的貼圖）。全解析度眼睛不能走 readback（一幀數十 MB）。所以這次必須走共享貼圖，而且這條互開 **還沒有在這個 repo 裡用遊戲的 D3D12 裝置驗證過**。

第二個風險是顏色。遊戲的 render target 是 sRGB 還是 UNORM：未確認。寫進 ring 的必須是與 driver 相同的 sRGB 編碼 UNORM（`compositor_ps.hlsl:1-6`），否則頭盔會雙重 gamma。第一期探針用已知的 UNORM 圖樣，真遊戲接上時要有一張灰階色帶比對（架構文件已有這個驗法，`docs/vr_architecture.md:385`）。

第三是複製與引擎搶資源狀態。規格要求複製發生在兩眼都寫完之後、下一幀覆寫之前，並且由 palvr 自己的 fence 對外出面。做不到這個順序就不準提交。

### 3.3 路線 C — server 擷取並排視窗，palvr 只送姿態

#### 資料流

```
頭盔 0x5506 → server 姿態環 → palvr 套進兩個視圖
引擎 Present 到一般視窗
  → DWM
  → 既有桌面擷取（captureSource 0，預設 ddx：display_base.cpp:1236）
  → 某段新程式把「擷取當下最新的姿態」填進 vr_frame_meta_t
  → 編碼 → 0x81
```

#### 要改的檔

| 側 | 檔案 | 做什麼 |
|---|---|---|
| server | 桌面擷取送到編碼器之前的那一段（`video` 填 meta 之處） | 有 palvr 姿態環時，把最新姿態抄成 `vr_frame_meta_t`。擷取類別本身可以不新增 |
| server | `vr_publish_tracking` | 與路線 B 一樣多寫一份姿態環 |
| palvr | 只讀姿態，不寫貼圖 | |
| driver、client | 無 | |
| 動態向量 | 錨點沒有自然的對應 | 見下 |

#### 每幀時序與延遲

桌面擷取看到的是 DWM 合成後的畫面，不是遊戲 Present 的那個瞬間。視窗化的引擎通常多約 1 個桌面週期，有時 2 個。90 Hz 下約 11–22 ms，而且這段 **加在引擎算圖之後**，不是取代 compositor。加上 DDA 的取得時間，預估比路線 B 長一幀以上，也不比現有 VR 路徑短。

預設擷取是 DXGI desktop duplication（`display_base.cpp:1236` 的 `"ddx"`）。DWM 交出的那一張通常不撕裂，但它是上一張已合成的桌面，時間戳是 `AcquireNextFrame` 的時刻，不是遊戲算圖用的姿態時刻。遊戲若以 blit 呈現、DWM 在更新中途取樣，仍可能切到半幀。`-emulatestereo` 視窗實際是 flip 還是 blit：未確認。

#### 姿態與畫面的配對

對不上。擷取執行緒只能把「現在最新的 `sample_id`」貼到「剛從桌面拿到的那一張」。那張圖是更早的視圖畫的。這就是 `linux_vr_backend_v2.md:366-369` 拒絕用呈現序號猜左右眼的同一類錯誤，只是錯在時間而不是左右眼。

沒有 fence 把「這張桌面影像」和「palvr 記下來的那一筆 sample」鎖在一起。在畫面上烙條碼可以事後發現配錯，但不能在擷取當下修正。

#### 動態向量

`match_mv_frame` 沒有 driver Present 可用。改用桌面擷取時刻會比遊戲的 `gpu_done_qpc` 更晚約一幀，容易配到下一筆，或配到已經舊的一筆。兩種都會讓頭盔把物體往錯的方向推。不建議在這條路線上開動態向量。

#### 手把

與路線 B 相同，PID 仍要從 palvr 握手來。

#### HUD

視窗裡是已經烘好的並排圖，含橫跨兩眼的介面。擷取無法把它拆成平面圖層。

解析度是視窗客戶區，還有 DPI 與邊框，不一定等於協商的 `2 × eye_width`。編碼器會縮放。介面在縮放後更糊。

#### 失敗時

視窗最小化或被擋住時，DDA 可能重複最後一張或給黑的。沒有 generation、沒有 fence 逾時、沒有「遊戲還在但不提交」的區分。姿態仍在更新，ATW 會去轉一張已經不是那個姿態的圖。client 的過期淡出要等視訊真的停才會動，停不了這種「有畫面但配錯」的情況。

#### 工作量

約 3–5 天。小，而且不解決這份規格要解決的配對問題。

#### 最大的風險

配錯姿態還繼續送。比黑畫面更糟：使用者會看到世界在轉，但轉的基準是錯的。

可以留一個除錯開關：監控器上的並排視窗照常被桌面擷取看，用來確認引擎有沒有畫。不把它當成 VR 影像的來源。

### 3.4 並列

| | A. OpenXR 應用程式 | B. 直接交給 server | C. 擷取視窗 |
|---|---|---|---|
| server／driver 改動 | 無 | server 新增擷取來源與 bridge | server 小改 |
| 與 Linux 第二版同一套元件 | 否 | 是（同一份 POD） | 姿態一半可以，畫面不行 |
| 相對現有路徑的延遲 | 多 0–1 幀 + 一次複製 | 估計少 8–15 ms | 估計多 1 幀以上 |
| 姿態配對 | `pose_history` 猜測 | 描述符蓋章 | 擷取時刻猜測 |
| 動態向量錨點 | 維持 driver Present | 幀序號，否則 `gpu_done` | 沒有可靠錨點 |
| 手把 | 現成 | ViGEm 現成，補 PID | 同 B |
| 頭鎖 HUD | 交得出 quad，仍被烘進 SBS | 第一期不行；介面留欄位 | 不行 |
| 失敗形態 | 遊戲執行緒被 `xrWaitFrame` 卡住 | 黑幀、拒絕握手、還 slot | 有畫面但配錯 |
| 粗估 | 2–4 週，風險在遊戲行程 | 4–6 週到可戴 | 3–5 天，不當主路徑 |
| 最大風險 | 跨佇列複製與幀節奏 | D3D11／D3D12 互開尚未實測 | 錯誤的 ATW |

---

## 4. palvr 與外界的介面

這一節是實作契約。標頭檔放 `Sunshine/src/vr/palvr_abi.h`，純 C POD。Windows（MSVC 與 MinGW）與 Linux 都 include 它。規則與 `vr_ipc_abi.h:6-24` 相同，下面只寫差的地方。

1. 版面變了就把 `PALVR_ABI_VERSION` 加 1。
2. 時間是 `int64` 的主機單調 tick，加上標頭裡的 `tick_hz`。Windows 用 QPC，Linux 用 `CLOCK_MONOTONIC`。不傳 `steady_clock`，欄位名稱不寫 QPC。
3. 共享記憶體裡不放 handle、指標、`bool`、列舉、bitfield。handle 只出現在管線訊息，而且是接收方行程內的值。log 不印 handle。
4. seqlock：奇數 seq 用與 `vripc_seq_write_begin` 相同的寫法，偶數 seq 用 release store。讀取方整份複製、前後 seq 相同且為偶數，之後只用本地副本。
5. 不同寫入方的區塊從 64 B 邊界開始。x64 only，與 `vr_ipc_abi.h:32-34` 相同理由。
6. 遊戲行程不可信。server 驗證 generation、`tex_idx`、尺寸、格式、fence 單調、浮點有限，不過就丟這筆、還 slot。

`PALVR_ABI_VERSION` 從 1 起。

### 4.1 常數與旗標

```c
#define PALVR_ABI_VERSION 1u
#define PALVR_MAGIC_PIPE 0x52564C50u /* "PLVR" */
#define PALVR_MAGIC_SHM  0x48564C50u /* "PLVH" */
#define PALVR_PIPE_MAX_MSG 512u
#define PALVR_SHM_SECTION_SIZE 65536u
#define PALVR_POSE_SLOTS 8u
#define PALVR_FRAME_SLOTS 8u
#define PALVR_TEX_COUNT 3u
#define PALVR_DXGI_FORMAT_B8G8R8A8_UNORM 87u /* 與 VRIPC 相同，ring 只允許這個格式 */
#define PALVR_CLOCK_QPC 1u
#define PALVR_CLOCK_MONOTONIC 2u

/* palvr_pose_slot_t.flags，server 寫 */
#define PALVR_POSE_F_VALID     0x01u
#define PALVR_POSE_F_STALE     0x02u /* 沒有新樣本，內容是上一筆 */
#define PALVR_POSE_F_VEL_VALID 0x04u
#define PALVR_POSE_F_FOV_VALID 0x08u
#define PALVR_POSE_F_PREDICTED 0x10u /* predicted_display_ticks 有效 */

/* palvr_frame_desc_t.flags 的低 8 bit 與 VRIPC_FRM_* / VIPLE_VR_FF_* 同值，server 才能原樣抄進 vr_frame_meta_t */
#define PALVR_FRM_POSE_VALID   0x01u
#define PALVR_FRM_ECHO_MATCHED 0x02u /* palvr 不得設置；server 核對過 sample_id 才設 */
#define PALVR_FRM_POSE_FALLBACK 0x04u
#define PALVR_FRM_REPEATED     0x08u /* 引擎沒有新畫面，frame 內容與上一筆相同 */
#define PALVR_FRM_HUD          0x100u /* 另有介面貼圖；第一期禁止，server 看到就當無效 */
#define PALVR_FRM_POSE_NONE    0x200u /* 還沒套過任何姿態。sample_id 必須是 0。不在低 8 bit：0x10 已是 VIPLE_VR_FF_POS_RELATIVE */

/* palvr_frame_desc_t.hud_flags，第一期必須是 0 */
#define PALVR_HUD_NONE         0u
#define PALVR_HUD_HEADLOCKED   1u /* 第四期：client 用視空間 quad，不跟世界 ATW */
```

`ECHO_MATCHED` 不讓 palvr 寫。palvr 負責三種：

- `POSE_VALID`：真的套了一筆 `sample_id != 0` 的姿態。
- `POSE_FALLBACK`：有上一筆，但過期或對不上。這仍是一筆姿態。
- `POSE_NONE`：連一筆都還沒有。`sample_id` 必須是 0，而且不能同時帶 `POSE_VALID` 或 `POSE_FALLBACK`。server 看到那種組合就當無效幀。對方自己寫的 `ECHO_MATCHED` 在其餘欄位都乾淨時會被清掉，不單憑這個旗標判無效。

`POSE_NONE` 不在低 8 bit，所以 `flags & 0xFF` 抄不進 `0x81`。ABI 版次維持 1，結構大小不變。

server 在抄進 `vr_frame_meta_t` 之前，用自己最近發布過的 `sample_id` 集合決定要不要補上 `ECHO_MATCHED`。集合的規則與 driver 回聲那條相同。`POSE_NONE` 不補 `ECHO_MATCHED`，也不改標成 `POSE_FALLBACK`。

為什麼不把四元數填 0 再送 `0x81`：線上格式是 smallest-three（`VipleVrPackQuat48`）。全 0 解開會還原成單位四元數（最大分量被補成 1）。Frame 的 client 只要 `hasMeta` 且 `renderPoseUsable`（單位四元數算合格）就會拿去建 projection。所以沒有姿態的幀改送 8 B short header（`headerType = 0x01`），不帶 render pose。既有 client 的 `requireMeta`（PCVR）會丟掉這一張、不建 projection。`!valid` 時送單位四元數加 `POSE_FALLBACK` 的舊路徑沒有改；`captureSource` 0 與 1 不會設 `pose_none`。

### 4.2 姿態槽

寫入方：server，單一寫入者（與現在 tracking ring 的 writer mutex 同一條臨界區，`stream.cpp:2598-2603` 的說明）。讀取方：palvr。

座標與現有上行相同：Y 上、位置公尺、四元數 `x,y,z,w`、參考空間是 client 已經在用的 STAGE（沒有 STAGE 時的退路沿用 `docs/vr_architecture.md:367-371`，server 在寫入前換算完，palvr 不再換空間）。

`fov_tan[eye][0..3]` 是左、右、上、下四個半角的正切。左與下為負，與 `vripc_session_config_t.fov_tan`（`vr_ipc_abi.h:354`）相同。`eye_to_head_x[2]` 是兩眼在頭座標的 x（公尺），一般是 `±ipd_m/2`。y、z 第一期為 0；client 的 `eyeToHead` 仍以頭盔自己量到的為準（`xrcontext.cpp:5996-6005`），host 這兩欄只供給引擎的兩個視圖。

`predicted_display_ticks` 是 server 要這一筆姿態去對的顯示時刻，演算法與現在的 `target_server_qpc` 相同（`stream.cpp:2633-2639`）。palvr 把這一筆套進「準備去對那個時刻」的視圖，不在第一期自行外插。速度欄位先寫上，第四期才用。

```c
typedef struct palvr_pose_slot_t { /* 192 B，per-slot seqlock */
  uint64_t seq;                    /* 0：奇數寫入中、偶數完成 */
  uint32_t abi_version;            /* 8：必須等於 PALVR_ABI_VERSION */
  uint32_t sample_id;              /* 12：上行 sampleId；0 ＝ 沒有樣本 */
  uint64_t seq_no;                 /* 16：這一筆的單調序號，從 1 起 */
  int64_t  sample_ticks;           /* 24：樣本對到主機時鐘的時刻 */
  int64_t  predicted_display_ticks;/* 32 */
  float    head_pos[3];            /* 40：公尺 */
  float    head_rot[4];            /* 52：x,y,z,w */
  float    lin_vel[3];             /* 68：公尺／秒，世界座標 */
  float    ang_vel[3];             /* 80：弧度／秒，世界座標 */
  float    fov_tan[2][4];          /* 92： [eye][left,right,up,down] */
  float    ipd_m;                  /* 124 */
  float    eye_to_head_x[2];       /* 128 */
  uint32_t flags;                  /* 136：PALVR_POSE_F_* */
  uint32_t space_epoch;            /* 140 */
  uint32_t layout_epoch;           /* 144 */
  uint32_t reserved_u32;           /* 148：0 */
  uint64_t reserved1[5];           /* 152：0 */
} palvr_pose_slot_t;               /* 192 */
```

`static_assert(sizeof == 192)`，`offsetof(head_pos) == 40`，`offsetof(fov_tan) == 92`，`offsetof(eye_to_head_x) == 128`，`offsetof(reserved1) == 152`。

讀取規則：palvr 取 `write_index` 所指的最新完成槽。套用之後把 `sample_id` 留到這一幀呈現。更新的槽可以蓋過環形緩衝，但 8 格在 500 Hz 上行、90 Hz 算圖下足夠蓋過 1–2 幀的引擎管線。palvr 不依事件來的次數計數，事件只是用來醒來；漏事件就再讀 `write_index`。

### 4.3 畫面輸出

#### 誰建資源

與現有 driver 路徑同一方向（以 `vr_bridge_win.cpp:2140` 為準，不是架構文件那句相反的話）：

- server 在編碼器那張卡上建 `PALVR_TEX_COUNT`（3）張 `eye_w*2 × eye_h`、`B8G8R8A8_UNORM`、NT 共享的貼圖。
- 兩支共享 fence：`shared_fence` 由 palvr 的 GPU Signal、server 的 CPU 觀察；`consumed_fence` 由 server 的 GPU Signal、palvr 的 CPU 觀察。初值 0。第一幀的 `fence_value` 必須大於 0，並且嚴格遞增。
- server 用 `DuplicateHandle` 把貼圖與 fence 交進遊戲行程，送 `TEXTURES`。palvr 用 `ID3D12Device::OpenSharedHandle` 打開。打開失敗就拒絕這一場，不改走路線 C。
- Linux 後期：同一組邏輯槽。三張影像與兩支號誌改走 dma-buf／syncobj 的檔案描述符，用 `SCM_RIGHTS` 交一次（對齊 `linux_vr_backend_v2.md:388-398` 的交握形狀）。POD 不變。

server 側打開這些貼圖的方式與 `display_vr_t` 相同，所以後面的 `CopyResource`、capture fence、NVENC 註冊都不用新寫一套。

#### 每幀，palvr 做的事

1. 選一個 `consumed_fence` 已到達該 slot 上一筆 `fence_value` 的 slot。沒有就丟掉這一幀、`frames_dropped_noslot` 加 1、不阻塞遊戲。演算法與 `direct_mode.cpp:567-588` 相同。
2. 在兩眼都寫完、下一幀還不會覆寫來源的前提下，把左眼複製到貼圖左半、右眼複製到右半。左右不得對調。來源的 sRGB 轉換成 ring 的 sRGB 編碼 UNORM。
3. 在複製的那條佇列上 `Signal(shared_fence, ++value)`。
4. 寫描述符（下面的結構），release 偶數 seq，`write_index = frame_seq`，然後設 `evt_frame`。
5. 不在 GPU 上等 server。server 也不在 GPU 上等這支 fence。

`present_ticks` 是引擎這一幀的呈現時刻（元件已能取得）。`gpu_done_ticks` 是 palvr 在 CPU 上觀察到自己的複製 fence 完成的時刻，不是引擎的呈現時刻。`pose_applied_ticks` 是當初把姿態套進視圖的時刻。

```c
typedef struct palvr_frame_desc_t { /* 192 B，per-slot seqlock */
  uint64_t seq;                 /* 0 */
  uint64_t frame_seq;           /* 8：從 1 起，單調；slot = frame_seq % PALVR_FRAME_SLOTS */
  uint64_t generation;          /* 16：必須等於 WELCOME.generation */
  uint64_t fence_value;         /* 24 */
  uint32_t tex_idx;             /* 32：< PALVR_TEX_COUNT */
  uint32_t flags;               /* 36：PALVR_FRM_*，不含 ECHO_MATCHED、不含 HUD */
  uint32_t sample_id;           /* 40：畫這一幀時套用的那一筆；還沒有任何姿態則 0 且 POSE_NONE；有過但過期則 POSE_FALLBACK */
  uint32_t space_epoch;         /* 44：抄自姿態槽 */
  float    render_pos[3];       /* 48：實際套用的頭部位移，公尺 */
  float    render_rot[4];       /* 60：實際套用的旋轉 */
  float    fov_tan[2][4];       /* 76：實際套用的投影；沒套成就全 0 */
  float    ipd_m;               /* 108 */
  uint32_t eye_w;               /* 112：必須等於握手的寬 */
  uint32_t eye_h;               /* 116 */
  int64_t  pose_applied_ticks;  /* 120 */
  int64_t  present_ticks;       /* 128：引擎呈現 */
  int64_t  gpu_done_ticks;      /* 136：複製 fence 完成；尚未觀察到就填 0，server 不採用這種半成品 */
  uint64_t engine_frame_seq;    /* 144：與動態向量共用的幀序號；不知道就 0 */
  uint32_t hud_flags;           /* 152：第一期 0 */
  uint32_t hud_tex_idx;         /* 156：第一期 0 */
  float    hud_width_m;         /* 160：第一期 0 */
  float    hud_distance_m;      /* 164：第一期 0 */
  uint64_t reserved[3];         /* 168：0 */
} palvr_frame_desc_t;           /* 192 */
```

`static_assert(sizeof == 192)`，`offsetof(render_pos) == 48`，`offsetof(present_ticks) == 128`，`offsetof(engine_frame_seq) == 144`，`offsetof(reserved) == 168`。

`gpu_done_ticks == 0` 的描述符 server 視同無效（複製可能還沒完成）。palvr 應在 CPU 觀察到 fence 之後才發布。若觀察會把遊戲執行緒堵住超過 1 ms，就改在元件自己的執行緒上發布，遊戲執行緒只負責把複製錄進佇列並把 `frame_seq` 留好。發布執行緒與遊戲執行緒之間誰是唯一寫入者必須固定為一個；規格要求 **frame ring 只有一個寫入執行緒**。

重送：引擎沒有新畫面時，palvr 可以再交一次上一張 slot 的內容，`flags |= PALVR_FRM_REPEATED`，`engine_frame_seq` 維持上一筆，`frame_seq` 仍要增加（server 用它認每一筆提交）。動態向量看到同一個 `engine_frame_seq` 就走現在的 `already_used`／重送標記，不把舊向量再送一次。

#### server 拿到之後

填 `vr_frame_meta_t` 的方式對齊 `display_vr.cpp:1622-1633`，但 `POSE_NONE` 先岔開：

- 帶 `POSE_NONE`：`pose_none = true`，`valid = false`，`echoSampleId = 0`，`flags = 0`，不複製 `render_pos`／`render_rot`。封包改走 8 B short header，不送 `0x81`／`0x82`。
- 其餘與下面相同（`pose_none` 為 false 時，header 位元組與這欄不存在時相同）：
  - `valid`：有 `POSE_VALID` 且 server 同意這筆 `sample_id`。
  - `echoSampleId`：同意則為 `sample_id`，否則 0。
  - `pos`／`rot`：描述符的 `render_pos`／`render_rot`。
  - `flags`：低 8 bit，再由 server 加上或清掉 `ECHO_MATCHED`。
- `frame_id`：`frame_seq`。
- `present_qpc`：`present_ticks`（Windows 上 tick 就是 QPC，與現在 meta 的時基相同）。
- `layout_epoch`／`space_epoch`：來自描述符。`POSE_NONE` 這兩欄仍照抄，但 short header 帶不出去。

之後的編碼、`0x81`、intra-refresh、半速丟幀都走既有程式。`display_palvr` 不複製 `display_vr.cpp` 裡與 driver generation、HMD presenting、fovea 有關的分支；那些在這條路徑沒有來源。

### 4.4 與動態向量的幀對應

同一行程裡，palvr 與動態向量元件需要一個共同的幀序號，因為時間窗是為「中間還有 compositor」設計的。

行程內序號（不進跨行程的畫面共享記憶體以外的地方）：

- 名稱：Windows 是 `Local\VipleStreamPalvrSeq-<十進位 pid>` 的 8 B 共享區；Linux 用 memfd，不放在檔案系統路徑上。誰先啟動誰建立，權限只給本行程的使用者。
- palvr 在每一幀開始套姿態時，把 `engine_frame_seq` 加 1（從 1 起）並 release store。
- 動態向量元件在它既有的「這一幀 present」點 load-acquire。讀到 0 表示 palvr 不在，行為與今天完全相同。
- 重送的幀不加序號。

寫進既有 MV 描述符，不改 `vrmv_desc_t` 的大小（`vr_mv_ipc_abi.h:191` 已是 128 B，`reserved1[5]` 在尾端）：

- 新旗標 `VRMV_F_FRAME_SEQ = 0x20`。`vr_mv_pair.cpp:14-15` 的 `k_allowed_flags` 今天不包含它，設了會被 `validate_desc` 拒絕。所以這是 `VRMV_ABI_VERSION` 2 的語意：`reserved1[0]` 在此旗標下是 `engine_frame_seq`（uint64，小端）。
- 元件的 HELLO `abi_version` 為 2 時才設這個旗標。server 仍接受版本 1（純時間配對），避免舊元件接不上。
- 版本 2 的 WELCOME 把 `abi_version` 填 2。舊元件送 1，server 用版本 1 的規則回，不要求幀序號。

server 配對順序，在 `display_palvr` 決定要編碼這張之後：

1. 若畫面描述符的 `engine_frame_seq != 0`，在 MV 環裡找 `reserved1[0]` 相同、而且帶 `VRMV_F_FRAME_SEQ`、雙眼齊、`mv_frame_id` 尚未用過的那一筆。找到就命中。這是正規路徑，不看 QPC。
2. 找不到，而且 MV 的 writer 區塊有一筆 `pending_mv_frame_id` 對到同一個序號、GPU 已完成但還沒發布：判 `pending`，這一張視訊不帶向量（沿用 `vr_mv_pair.cpp:136-139` 的理由，不拿舊的頂）。
3. 畫面描述符的序號是 0（元件還沒寫）：退回時間配對。呼叫 `match_mv_frame` 時，原本的 `driver_present_qpc` 參數改傳 **palvr 的 `gpu_done_ticks`**，不要傳 `present_ticks`。這樣「`gpu_done_qpc ≤ 錨點`」仍描述「向量的 readback 在眼睛複製完成前就做完」。`present_ticks` 太早，會把正確的那筆判成 `too_new`。
4. 序號對不上且時間也沒有命中：這一張不帶向量。不重送上一張的向量。

`K_step` 與增益的算法不變（`display_vr.cpp:1694-1732`）。重送幀仍送 12 B 標記，不送 payload。

### 4.5 共享記憶體版面

```c
typedef struct palvr_server_block_t { /* 寫入方 server，64 B */
  uint32_t magic;            /* PALVR_MAGIC_SHM */
  uint32_t abi_version;
  uint32_t shm_size;         /* PALVR_SHM_SECTION_SIZE */
  uint32_t struct_size;      /* sizeof(palvr_shm_t) */
  uint64_t generation;
  int64_t  tick_hz;
  uint32_t clock_id;         /* PALVR_CLOCK_* */
  uint32_t server_pid;       /* 只供 log */
  uint64_t heartbeat_ticks;  /* 每 100 ms，release */
  uint32_t eye_w;
  uint32_t eye_h;
  uint32_t tex_count;        /* PALVR_TEX_COUNT */
  uint32_t format;           /* PALVR_DXGI_FORMAT_B8G8R8A8_UNORM */
} palvr_server_block_t;

typedef struct palvr_writer_block_t { /* 寫入方 palvr，64 B，只供診斷 */
  uint64_t heartbeat_ticks;
  uint64_t frames_published;
  uint64_t frames_dropped_noslot;
  uint32_t writer_pid;
  uint32_t last_applied_sample_id;
  int64_t  last_present_ticks;
  uint64_t reserved[3];
} palvr_writer_block_t;

typedef struct palvr_pose_ring_t {
  uint64_t write_index;      /* 已完成的筆數；下一筆序號。0 ＝ 還沒有 */
  uint8_t  pad[56];
  palvr_pose_slot_t slot[PALVR_POSE_SLOTS];
} palvr_pose_ring_t;

typedef struct palvr_frame_ring_t {
  uint64_t write_index;      /* 最新完成的 frame_seq */
  uint8_t  pad[56];
  palvr_frame_desc_t slot[PALVR_FRAME_SLOTS];
} palvr_frame_ring_t;

typedef struct palvr_consume_block_t { /* 寫入方 server，64 B，只供診斷。palvr 以 consumed_fence 為準 */
  uint64_t last_consumed_fence;
  uint64_t last_consumed_frame_seq;
  uint64_t frames_copied;
  uint64_t frames_skipped_latest;
  uint64_t frames_fence_timeout;
  uint64_t frames_invalid;
  uint64_t reserved[2];
} palvr_consume_block_t;

typedef struct palvr_shm_t {
  palvr_server_block_t server;     /* 0 */
  palvr_writer_block_t writer;     /* 64 */
  palvr_pose_ring_t    poses;      /* 128 */
  palvr_frame_ring_t   frames;     /* 1728 */
  palvr_consume_block_t consume;   /* 3328 */
} palvr_shm_t;                     /* 3392，必須 ≤ PALVR_SHM_SECTION_SIZE */
```

`poses` 的大小是 `64 + 192*8 = 1600`，所以 `frames` 在 128+1600 = 1728，`consume` 在 1728+1600 = 3328，總長 3392。實作時用 `static_assert` 鎖這些位移，不要手算第二次。

### 4.6 管線交握

管線名稱：`\\.\pipe\VipleStreamPALVR-` 後面接十進位 session id。建立旗標、DACL、拒絕遠端、身分檢查，複製 `vr_mv` 那條管線的做法（`vr_mv_bridge_win.h:6-9`），但身分條件改成：同一個主控台 session、同一個使用者、Medium 以上、不是 AppContainer。不要求 `scene_pid`。同時只允許一個 palvr。

訊息種類沿用 MV 的形狀：`HELLO = 1`、`WELCOME = 2`、`REJECT = 3`、`TEXTURES = 4`、`READY = 5`、`BYE = 6`。標頭 16 B 與 `vripc_msg_hdr_t` 相同（magic 改 `PALVR_MAGIC_PIPE`）。`REJECT` 與 `BYE` 的 reason 數字可以沿用 `VRIPC_REJ_*`／`VRIPC_BYE_*` 裡已有的那些（ABI 不符、身分、忙、轉接器不符、貼圖打不開、裝置遺失）。不新增一套同義的數字。

`HELLO`（palvr → server）在標頭之後：`abi_version`、`pid`、`version_packed`、`eye_w`、`eye_h`、`dxgi_format`、`adapter_luid_low`、`adapter_luid_high`、`caps`。`caps` 第一期為 0。全部小端、固定長度，不足的尾端填 0。`sizeof` 由實作 `static_assert`，上限 `PALVR_PIPE_MAX_MSG`。

`WELCOME`（server → palvr）：`abi_version`、`generation`、`tick_hz`、`clock_id`、`section_size`、共享記憶體 handle、`evt_pose` handle、`evt_frame` handle。兩個事件都是自動重置。`evt_pose` 在 server 每寫完一筆姿態後設置。`evt_frame` 在 palvr 每發布一筆畫面後設置。

`TEXTURES`：欄位與 `vripc_textures_t`（`vr_ipc_abi.h:263-276`）相同，magic 用 palvr 的。`width = eye_w * 2`，`height = eye_h`，`tex_count = 3`，格式必須是 `87`。

`READY`：palvr 已在自己的裝置上打開貼圖與 fence，`GetDesc` 的尺寸與格式相符。server 在收到 `READY` 之前不把擷取來源交給編碼器（繼續黑幀）。

LUID 與 server 編碼器的轉接器不同：`REJECT`，reason 用轉接器不符。palvr 不建立第二個裝置去遷就；遷就會變成跨卡複製，第一期明確不做。

斷線、BYE、generation 更換：兩邊都丟掉舊的貼圖與 fence，下一場重新握手。palvr 看到 server heartbeat 超過 1 秒沒更新，停止提交，遊戲視窗繼續。server 看到 writer heartbeat 超過 1 秒，或管線斷了，回到黑幀。

### 4.7 第一期明確不做的欄位

寫入方必須填 0，讀取方必須忽略，這樣以後不用為了它們升版：

- 姿態的 `lin_vel`／`ang_vel` 可以填（有就設 `VEL_VALID`），palvr 第一期不拿來外插。
- `hud_*` 全 0，`PALVR_FRM_HUD` 不設。
- `reserved`、`reserved1`、`caps` 全 0。

---

## 5. 建議

採路線 B。

- 配對是蓋章，不是 `pose_history` 的角度搜尋，也不是桌面擷取的時間猜測。這和 Linux 第二版的決定性幀序號是同一種做法，一份 `palvr_abi.h` 兩邊都能 include。
- 帕魯要的手把是 Xbox。ViGEm 已經在 server 裡，不靠 SteamVR 的手把裝置。缺的只是 PID。
- 邊界本來就畫在頭盔上。
- 延遲上拿掉的是 compositor 那一幀和 driver 合成，不是拿掉引擎算圖。值得做，但不是數量級的差距。
- 路線 A 少改 server，卻把最大的風險（別的行程的 D3D12、`xrWaitFrame`）放進遊戲裡，而且 Linux 還得重寫。server 完全不改這件事，擋不住動態向量在 `scene_pid == 0` 時被拒絕。
- 路線 C 最快，而且會穩定地送出配錯姿態的畫面。不當作 VR 來源。

路線 A 留成退路，不先做：若路線 B 的 D3D11／D3D12 互開在帕魯的裝置上失敗，再評估要不要讓 palvr 改當 OpenXR 應用程式。那個實驗用第一期的探針就能先做（探針自己開 D3D12，不需要遊戲）。互開失敗的證據出來之前，不開始路線 A。

`captureSource = 1` 的 SteamVR 路徑維持現狀，給真的 VR 遊戲。直接提交用 `captureSource = 2`，由這一場的啟動模式選擇，不取代舊路徑。

---

## 6. 分期

每一期的完成條件都可以不戴頭盔、由程式的退出碼判斷。沒有寫「戴上確認」的，就不把體感當門檻。

### 第 0 期 — 介面與 seqlock（約 2–3 天）

- `palvr_abi.h` 進 repo，位移 `static_assert` 在 MSVC 與 MinGW 都過。
- 單元測試：一個寫入者、一個讀取者，姿態槽與畫面槽在撕裂寫入下不讀到混雜的 `sample_id` 與 `render_rot`。既有 `vr_mv_pair` 的測試寫法可以照搬。
- 完成條件：測試行程退出碼 0。沒有 GPU、沒有遊戲、沒有 SteamVR。

### 第 1 期 — 無人的畫面閉環（約 2–2.5 週）

詳細清單在 §7。完成條件：

1. 探針行程（不是帕魯）連上 bridge，收到 server 寫入的合成姿態。
2. 探針把每一幀畫成左右兩色的 SBS，並在固定像素寫上 `frame_seq` 與 `sample_id` 的條碼。
3. `display_palvr` 複製後，在 CPU 讀回條碼。連續 3000 幀：條碼的 `sample_id` 等於準備送進 `0x81` 的 `echoSampleId`，左半與右半沒有對調，`frames_invalid = 0`，fence 逾時為 0。
4. 殺掉探針後 1 秒內擷取回到黑幀，擷取執行緒沒有被 hang detector 中止。
5. `captureSource` 為 0 或 1 的分支沒有被改到行為。這一期不跑完整的桌面畫質回歸；差異只有工廠多一個 `== 2` 的分支。若連那個分支的條件寫錯，既有 VR 自測會立刻失敗，應一併跑一次現有的 VR 自測當保護。

這一期不啟動 SteamVR，不載入帕魯，不接動態向量。

### 第 2 期 — 姿態閉環、手把、動態向量序號（約 1–1.5 週）

仍然可以無人。

- server 的合成姿態用固定公式（例如 yaw 隨 `sample_id` 增加）。探針把套用到的四元數編碼進條碼。3000 幀裡，條碼的四元數與姿態槽一致，而且與「呈現當下最新的一筆」故意差一幀時，描述符仍是套用的那一筆，不是最新的那一筆。這是配對不會退回猜測的證據。
- 動態向量用假的發布者，寫 `engine_frame_seq`。命中率 100%，故意晚一筆發布時判 `pending` 而不是配到上一筆。
- padmode 在探針 PID 上、捷徑設成 xbox 時，ViGEm 有建立；PID 清成 0 後手把釋放。不需要真的按鍵。
- 編排器的直接提交模式：不啟動 `vrserver`。用行程列舉確認這一場沒有把 SteamVR 拉起來。

### 第 3 期 — 帕魯，仍先無人再戴

- 啟動參數帶 `-emulatestereo`，palvr 載入後握手成功，解析度與握手的 `eye_w`／`eye_h` 一致。
- 無人：遊戲在跑、有畫面進編碼、`echoMatched` 比例、fence 逾時、裝置沒有移除。姿態可以用合成的正弦，不必是真頭盔（client 既有的 `--vr-emulate`）。
- 灰階色帶：確認沒有雙重 gamma。可以從擷取貼圖讀，不必戴。
- 戴上才看的：轉頭時世界是否黏、介面橫跨兩眼的程度能不能接受、Xbox 手把與震動。這一段不是前幾期的門檻。震動若沒有進頭盔，記下來，不擋畫面路徑。

### 第 4 期 — 選擇性

- 頭鎖 HUD：只有在 palvr 真的拿得到單獨介面貼圖時才做。client 加一層 quad。拿不到就維持現狀，不在 SBS 裡假做一層。
- palvr 可選的等幀，接上 LATCH 的 ppm。預設關。
- Linux：同一份 `palvr_abi.h`，傳輸改 memfd／eventfd／dma-buf。Proton 的 D3D11 視圖複製進 Vulkan／dma-buf 的做法沿用 Linux 第二版的擷取環，不在本文件重寫。

---

## 7. 第一期工作清單

順序就是建議的實作順序。每一項做完都能單獨驗證。

1. 加入 `Sunshine/src/vr/palvr_abi.h`，內容為 §4 的結構與 `static_assert`。不 include 平台標頭。
2. 單元測試覆蓋姿態槽與畫面槽的 seqlock（第 0 期的完成條件）。
3. `palvr_bridge_win`：建立管線與 64 KB section，寫好 server 區塊。先不建貼圖。測試用第二個行程送 `HELLO`、核對 `WELCOME` 的 `tick_hz` 與 generation，再斷線，確認 server 回到沒有連線。
4. server 在 `vr_publish_tracking` 多寫姿態環，用「這一場是直接提交」的旗標包起來。旗標為假時，現有呼叫路徑的指令數只多一次分支。用現有的合成 tracking 自測寫 1000 筆，讀回的 `sample_id` 單調、四元數與寫入相同。
5. `TEXTURES`：在編碼器的裝置上建 3 張小圖（探針用每眼 64×64 即可，不必先上 2160）。`DuplicateHandle` 進對方程式。探針用 D3D12 `OpenSharedHandle` 打開，清成已知顏色，Signal fence。這一步就是互開風險的實驗。失敗就停，把 HRESULT 記進 log，不往下做擷取。
6. `display_palvr.cpp`：等 `evt_frame`、驗證描述符、CPU 等 fence、`CopyResource`、填 `vr_frame_meta_t`、還 `consumed_fence`。逾時與 keepalive 從 `display_vr.cpp:1066-1086` 與 `:1452-1558` 的策略抄來，不要共享那個類別的狀態。
7. `display()` 在 `captureSource == 2` 時建這個來源（`display_base.cpp:1215` 旁邊）。`video.h:61` 的註解補上 `2`。
8. 探針畫條碼：左半純色 A、右半純色 B，角落若干像素用位元表示 `frame_seq` 與 `sample_id`。server 在複製後 map 讀回，比對 meta。3000 幀的門檻見 §6 第 1 期。
9. 探針在複製途中被殺掉：server 不得 GPU 等待，1 秒內黑幀，行程仍在。
10. 跑一次現有 `captureSource = 1` 的 VR 自測，確認工廠分支沒有把舊路徑帶走。

第一期不做：編排器、padmode、動態向量旗標、帕魯、HUD、等幀、Linux。

探針放在 `Sunshine/tools/` 底下的新目錄，與現有 `vr_probe` 一樣不出貨。

---

## 8. 還要決定的事

1. **直接提交是這一場的模式，還是整台 host 的開關？** 建議：跟捷徑走，只有標成直接提交的遊戲用 `captureSource = 2`。其他 VR 遊戲仍走 SteamVR。預設不改。
2. **第一期探針的互開若失敗，是否同意先停、不立刻改做路線 A？** 建議：同意。先留下 HRESULT 與轉接器，再決定要不要花 2–4 週做 OpenXR。
3. **遊戲自由跑、server 丟多餘的幀，可否當第一到三期的步調？** 建議：可以。等幀做成第四期的開關，預設關。
4. **2D 介面橫跨兩眼，第三期能不能接受？** 建議：第三期接受，與現在的並排視窗相同。頭鎖平面不排進前三期，除非元件確認拿得到單獨的介面貼圖。
5. **recenter 由 server 在寫入姿態前套用，可否？** 建議：可以。palvr 不處理空間事件。
6. **音訊若確認綁死 driver 的 endpoint，直接提交要不要改回預設裝置？** 建議：要。實作時先確認現況（§3.2 標成未確認）。
7. **頭盔端的 Xbox 震動要不要在第三期之前查清楚？** 建議：第三期戴上時一併看。不擋前兩期。若 rumble 訊息有送出但頭盔不動，那是 client 對應，不是這條提交路徑的缺陷。
8. **動態向量的 `VRMV_ABI_VERSION` 升到 2，舊元件只做時間配對，可否？** 建議：可以。幀序號是正規配對，時間是沒有序號時的退路。不要為了這個去改 `vrmv_desc_t` 的大小。

---

## 9. 實作狀態

2026-11-29 寫進第 0、1 期。2026-11-30：server 2.0.340 在 Windows host 上由探針實測過（每眼 1920×1920，D3D12 與 D3D11，連續 3600 幀以上幀序號、眼別、姿態編號一致）。同日補三項：每個 generation 各自統計、還沒有姿態的幀用 `POSE_NONE`、探針改用高精度計時器。這三項在 server 2.0.341 重新建置後於 host 實測：探針每秒 90 幀；D3D12 60 秒 5400 幀、D3D11 與再一次 D3D12 各 45 秒，三次連線各自 `gen=1/2/3`、都到 `pass=1`（mismatch、lost、invalid、timeout 皆 0），開場沒有被算成不一致的第一幀。同版本的 2D 桌面串流（60 fps、音訊正常）與模擬頭盔的 SteamVR 場次（`captureSource = 1`，每 10 秒 900 幀、fence 逾時 0）回歸也正常。`captureSource = 1` 的工廠本體、同步路徑的舊 log 字串、SteamVR 探測快取失效，都沒有改判斷式。 同日再寫進第 2 期的 server 端（動態向量序號、palvr PID、編排器跳過 SteamVR、條碼四元數）。第 2 期在 server 2.0.342 建置並實測：條碼 `--delay-frames 1` 仍 `pass=1 quatMismatch=0`；帕魯場次編排器沒有啟動 SteamVR、動態向量 `abi=2 negotiated=2`、`seqHit` 每 10 秒數百筆、`seqMiss=0 timeFallback=0`。第 3 期的遊戲端用戶端在 `Sunshine/tools/uevr_mv_plugin/palvr_submit_d3d12.cpp`（D3D12 代理 version.dll），2.0.345 起 server 在遊戲每眼尺寸與串流尺寸不同時先 `CopyResource` 到本機貼圖再縮放（直接對跨行程的共享貼圖取樣會讀到 0、還讓擷取 fence 不退休，session 結束時卡住），並加上送出上限；模擬頭盔場次畫面正常、改頭盔 yaw 與高度畫面跟著動、停止不再卡住。沒有人戴頭盔看過。`captureSource = 1` 的工廠本體、`display_vr.cpp` 的配對與那一行 `[VIPLE-VR-MV] 10s`、SteamVR 探測快取失效，都沒有改。

### 已寫進程式

- ABI、seqlock、條碼格式與單元測試：`Sunshine/src/vr/palvr_abi.h`、`Sunshine/src/vr/palvr_barcode.h`、`Sunshine/tests/unit/test_palvr_abi.cpp`。
- Windows bridge 與擷取：`Sunshine/src/platform/windows/palvr_bridge_win.h`、`palvr_bridge_win.cpp`、`display_palvr.cpp`。已列入 `Sunshine/cmake/compile_definitions/windows.cmake`。Linux 不編這些檔；`captureSource != 0` 在 Linux 本來就會被拒。
- 顯示工廠：`captureSource = 2` 且編碼器是 DXGI 時建 `display_palvr_t`，否則記 `[VIPLE-PALVR] captureSource=2 needs a hardware (dxgi) encoder` 並回空。這段在 `= 1` 之前。
- 編碼：`= 2` 與 `= 1` 共用「10 fps 重編、半速抽幀、用擷取端帶來的 `vr_frame_meta_t`」。探測快取失效仍只在 `= 1`。
- 直接提交的送出上限：遊戲不限幀時 Present 可以遠高於 client（實測約 160 fps 對 90 Hz），沒有合成器就會全部進編碼。`display_palvr` 用同一套額度把送出壓在 client 幀率 ÷ `rate_div`（沒有半速時 `rate_div` 為 1）。每張新畫面依影像時間累積額度，上限 2 張，滿 1 張才複製；不夠就還 consumed fence、不進編碼。遊戲比上限慢時每張都送。`client_frame_rate <= 0` 不限，條碼探針維持全收。遊戲端等幀仍是第 4 期；等幀之後畫面本來就不多於 client，這段不再丟，延遲也比 server 抽幀低。10 秒行 `[VIPLE-PALVR] 10s:` 的 `paced=` 是這段丟掉的張數。
- 捷徑：`vr_shortcuts` 可寫 `1623730,direct` 或 `1623730,xbox,direct -emulatestereo`。手把 token 與 `direct` 各最多一個。RTSP 在 `!bench` 且這一場的 Steam app id 有 `direct` 時把 `captureSource` 改成 2、寫 layout、武裝場次。其他 VR 遊戲維持 1。網路測試（`vrClip`）維持 1。
- 姿態：`vr_publish_tracking` 在 Windows 上，`pose_wanted()` 且樣本帶 HMD 時，把頭盔姿態寫進共享記憶體。沒有這個條件時只多一次分支。
- 條碼自測鍵：`vr_dev_palvr_barcode`（0＝關，1–10000＝每隔這麼多幀印一行）。大於 0 時服務起動就開 bridge、不武裝場次，所以沒有頭盔樣本也會寫合成姿態。這個鍵不進設定頁；一致性測試把它列為只存在設定檔、且不要求 `configuration.md` 有條目。說明以本節為準。
- 音訊：對過 Windows 擷取。裝置來自 `audio_sink`／`virtual_sink`，預設是 Steam Streaming Speakers，沒有依 `captureSource` 改去綁 SteamVR driver 的 endpoint。這一期沒有改音訊路徑。
- 探針：`Sunshine/tools/palvr_probe/`（`palvr_probe.cpp`、`CMakeLists.txt`、`build.cmd`）。獨立 MSVC 程式，不進 Sunshine 的 cmake。

### 你要看的那一行

server log（英文）裡搜：

`[VIPLE-PALVR] barcode gen=`

完整形狀：

`[VIPLE-PALVR] barcode gen=<連線代> frames=<總數> mismatch=<不一致> lost=<遺失> invalid=<無效> timeout=<fence 逾時> quatMismatch=<四元數> streak=<連續命中> lastSeq= lastSample= latestPose= pass=`

統計跟著 `WELCOME.generation` 走。新的一連線（generation 變大）先把 `frames`、錯誤、`streak`、上一筆序號清成 0，再記這一幀。較舊的 generation 晚到的幀不寫進新的一輪。`pass=1` 要 `streak>=3000`、`mismatch=0`、`lost=0`、`invalid=0`、`timeout=0`，而且 `quatMismatch=0`。`mismatch` 仍只算眼別、`frame_lo`、sample；四元數另計，任一失敗都把 streak 歸零。週期由 `vr_dev_palvr_barcode` 決定；設 300 時，90 Hz 大約每 3.3 秒一行，跑滿約 34 秒會看到 `frames=3000`。第一筆不一致或第一筆四元數不合也會立刻印同一行。第一筆 fence 逾時另有一行 warning：`[VIPLE-PALVR] barcode fence timeout seq=`。

第二次連線不要重啟服務。log 的 `gen=` 要加 1，`frames` 從這一輪重新數，不能延續上一輪。上一輪若已經有 mismatch，這一輪在四種錯誤都是 0 且 streak 夠的時候仍可以 `pass=1`。

條碼比的是 server 會放進畫面 meta 的 echo（對得上近兩秒姿態才是 `sample_id`，否則是 0），不是描述符上的原樣數字。`POSE_NONE` 的 echo 是 0；探針把條碼也畫成 sample 0，眼別與 `frame_lo` 都對就算命中，不算 mismatch。探針預設 `delay-frames=0`，會去讀 server 剛寫的姿態再畫進條碼，所以這一輪可以過。`delay-frames` 故意留舊姿態，是第 2 期的材料，不拿來當這一期的通過條件。

連線後的第一幀常常還沒有姿態。bridge 的握手把那條執行緒堵住，合成姿態要等 `READY` 之後的 `service_tick` 才寫；探針在 `READY` 之後立刻讀姿態環，當時 `write_index` 仍是 0。這一幀帶 `POSE_NONE`，不計入不一致，也不送去重投影。實測時看到的 `lastSeq=1 lastSample=0` 被算成 mismatch，原因是統計沒有隨 generation 歸零：新連線的 `frame_seq` 從 1 起，小於上一輪留下的序號，被判成倒退。新行程的第一輪連線，條碼 sample 0 對上 echo 0，本來就不會因為「沒有姿態」而 mismatch。

探針的 `--fps` 用高精度可等待計時器（`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`）對到設定值。每秒一行 `[PALVR-PROBE] fps=<實測> frames=<這一秒的幀數>`。舊的 `Sleep(1)` 會被約 15.6 ms 的系統時鐘量化，90 fps 只跑得出約 63 fps；64×64 與 1920×1920 一樣，所以不是貼圖大小，也不是等 fence。建不起高精度計時器時退回一般計時器或有上限的 `Sleep`，不會 `WaitForSingleObject(..., INFINITE)`。

`layout_epoch` 畫面描述符沒有這個欄位。擷取端填 meta 時用的是 server 最後寫進姿態環的 epoch（`published_layout_epoch()`），不是描述符。

管線與現有 VR pipe 同一套限制：必須是 SYSTEM、而且行程的 session 等於作用中的主控台 session。成功時 log 有 `[VIPLE-PALVR] listening session=`。`pipe unavailable reason=not-system` 或 `reason=session-mismatch` 表示這次不是那支服務，不是探針的錯。這一期沒有放寬 DACL。

### 建置與執行（第 1 期，不必開遊戲）

1. `sunshine.conf` 加 `vr_dev_palvr_barcode = 300`（要少一點行可設 `3000`）。存檔後重啟 **以 SYSTEM 跑的** VipleStream 服務。確認 log 出現 `[VIPLE-PALVR] listening session=`。
2. 在 repo 根目錄已有 `build-config.local.cmd`（裡面的 `VCVARS` 與 `uevr_mv_plugin` 同一份）的前提下，執行 `Sunshine\tools\palvr_probe\build.cmd`。產出 `temp\palvr_probe\palvr_probe.exe`。
3. 執行 `temp\palvr_probe\palvr_probe.exe --fps 90 --eye 64 --seconds 40 --api d3d12`。90 Hz 乘 40 秒蓋過 3000 幀。可再跑一次 `--api d3d11`。`--fail-interop` 預期探針以互開失敗結束（exit 2），server 留下 HRESULT，不改走路線 A。
4. 探針自己的行是 `[PALVR-PROBE] pace timer=high-resolution`、每秒的 `[PALVR-PROBE] fps=`、`[PALVR-PROBE] published frames=` 與 `[PALVR-PROBE] done frames=`。`--fps 90` 時 `fps=` 應落在 90 附近（第一秒可能略低）。通過條件看 server 的 `pass=1` 那一行，不是探針的 exit code。不要重啟服務，再跑一次同一條指令：`gen=` 要加 1，`frames` 從 0 附近重新數，第一幀不是 mismatch。
5. 多張顯卡時，探針的 `--adapter` 要與 server 的 `adapter_name` 同一張卡，否則 log 是 `rejected reason=adapter-mismatch` 或 `adapter pick failed`。

直接提交的一場（要有頭盔，第 1 期的接線，不是探針）：捷徑寫成 `<appid>,direct` 或 `<appid>,xbox,direct <參數>`。RTSP 會印 `[VIPLE-PALVR] direct submit app=<appid> captureSource=2`，武裝時印 `[VIPLE-PALVR] session armed`。沒標 `direct` 的 VR 遊戲仍是 `captureSource=1`。

### 第 2 期寫進了什麼（尚未在這台機器建置）

- 動態向量 HELLO 接受 `VRMV_ABI_VERSION_MIN`～`VRMV_ABI_VERSION`（目前 1～2）。WELCOME 與 server 區塊回填對方送的版本。連上時 log 有 `abi=<對方> negotiated=<同一個>`。協商到 2 才允許 `VRMV_F_FRAME_SEQ`；協商到 1 看到這個旗標，描述符照舊丟掉。`vr_mv_ipc_abi.h` 的版面沒有改。
- 直接提交（`captureSource = 2`）的畫面 meta 帶 `engine_frame_seq`（描述符 0 就是不知道）。配對在 `match_mv_direct`：兩邊都有序號時只認 `reserved1[0]` 相同的那一筆；找不到但環裡最新序號較小，或 writer 有尚未發布的 pending，判 pending，不拿上一筆。任一邊沒有序號才呼叫原本的 `match_mv_frame`。時間窗的錨點用 `gpu_done_ticks`。`captureSource = 1` 仍直接呼叫 `match_mv_frame`，`display_vr.cpp` 沒有改。
- 直接提交的 10 秒行（擷取端，外掛連上之後）是 `[VIPLE-VR-MV] 10s: gen= hit= seqHit= seqPending= seqMiss= timeFallback= used= pend= eyeInc= noData= tooOld= tooNew= torn= encBusy=`。SteamVR 那一行的字沒有改。
- 直接提交場次的動態向量身分與拆線改認 palvr 握手成功的 PID（`client_pid()`）。沒有武裝時仍用 `scene_pid`，拒絕字串仍是 `scene-pid-mismatch`／`scene-pid-changed`。直接提交的拒絕字串是 `palvr-pid-mismatch`／`palvr-pid-changed`。
- `stream.cpp` 的手把與前景焦點：這一場 `captureSource = 2` 時遊戲 PID 用 palvr 的；其他照舊。PID 變 0（拆線）之後手把會放開。條碼模式沒有武裝，也不會把探針 PID 交給手把。
- 編排器：捷徑帶 `direct`、不是網路測試、而且有 Steam app id 時，不部署 driver、不開 SteamVR、不等 HMD。第一行是 `[VIPLE-PALVR] orchestrator direct: skip steamvr`。遊戲仍走 `launch_vr_app`（含捷徑參數與啟動後指令）。有注入 hook 而且 palvr 已握手時，收場關的是那個 PID，log 仍是 `[VIPLE-VR-LAUNCH-HOOK] session ending: closing injected game pid=`。沒有 hook 就不關遊戲。不在這裡武裝場次（RTSP 與擷取 init 才武裝）。
- 條碼模式的合成姿態：yaw（繞 +Y）＝ `sample_id × 0.5°`，其餘為 0。四元數是 `(0, sin(yaw/2), 0, cos(yaw/2))`。第一行多了 `yawDeg=0.5*sample`。
- 條碼在第 1 期的 11 個位元組後面加上量化四元數。探針畫的是它套用的那一筆，不是最新一筆。server 跟姿態環裡同一個 `sample_id` 比（容許量化差 1），不是跟最新一筆比。`echo` 為 0 的幀不計四元數。`--delay-frames 1` 時 `lastSample` 應小於 `latestPose`，探針約每 300 幀一行 `[PALVR-PROBE] pose applied=<套用> latest=<最新>`。格子高度從 14 變成 22，server 與探針要一起重編。
- 單元測試：`Sunshine/tests/unit/test_vr_mv_pair.cpp`、`test_palvr_abi.cpp` 的 `PalvrBarcode.*`。

怎麼驗（建置後，在 Windows host）：

1. 條碼：`vr_dev_palvr_barcode = 300`，重啟服務。`palvr_probe.exe --fps 90 --eye 64 --seconds 40 --api d3d12`。預期 `quatMismatch=0` 且 `pass=1`。再跑 `--delay-frames 1`（秒數同樣 40）：仍 `pass=1`，`lastSample` 小於同一行的 `latestPose`，探針有 `pose applied=` 小於 `latest=`。`--delay-frames 0` 時兩者應相同或只差還沒寫進歷史的那一幀。
2. 編排器：捷徑 `<appid>,direct`，從頭盔或 `/launch` 開這一場。log 要有 `[VIPLE-PALVR] orchestrator direct: skip steamvr`，而且這一場沒有把 `vrserver` 拉起來。沒有 `direct` 的 VR 遊戲仍走原本的 PRECHECK／DEPLOY。
3. 動態向量：直接提交場次裡，外掛 HELLO 的 `abi_version=2` 時連線行有 `negotiated=2`。畫面與 MV 都帶同一個 `engine_frame_seq` 時，10 秒行的 `seqHit=` 增加。故意晚一幀才發布時 `seqPending=` 增加，而且不會去配上一筆（`seqHit` 不因為那一幀增加）。任一邊沒有序號時 `timeFallback=` 增加。ABI 1 的描述符若帶 `VRMV_F_FRAME_SEQ`，不會進配對。

### 還沒做（第 3、4 期）

- 第 3 期：帕魯元件（repo 外面）、HUD 先烤進並排、戴上時看 Xbox 震動有沒有送到頭盔。假的動態向量發布器不在 server 這一份裡；序號配對的行為用單元測試蓋，真的命中率要等遊戲端的 `version.dll` 接上。
- 第 4 期（只記，不做）：HUD 平面、可選的等幀、Linux 的 memfd／eventfd／dma-buf。
- 不改 `Sunshine/tools/uevr_mv_plugin/`、`palvr_abi.h`、`vr_mv_ipc_abi.h` 的版面、client、版號檔。`match_mv_frame` 的函式本體沒有改。
- 已知的行為差：SteamVR 場次若外掛協商到 ABI 2，`VRMV_F_FRAME_SEQ` 不再被快照丟掉，那一筆會進入原本的時間窗。配對的呼叫與時間窗規則沒有改。以前 ABI 1 的 HELLO 會被拒，現在 1～2 都接受。
