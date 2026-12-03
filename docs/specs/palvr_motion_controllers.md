# 帕魯動作手把（Steam Frame 6DoF → 遊戲）

日期：2026-11-30。狀態：P0（盤點 log）與 P1（按鍵維持＋手的方向推右搖桿）已實作，見 §7；P2 以後仍是設計。本文件接在 `docs/specs/palvr_direct_submit.md` 之後：直接提交已經把頭盔姿態送進遊戲並取出左右並排畫面；這一張要補的是 **Steam Frame 的 6DoF 手把**（瞄準、投擲帕魯球、選單）。

一句話：**P1 先用已經在主機上的按鍵與手的方向去驅動現有的虛擬 Xbox 手把；真正的手部瞄準與投擲要等 palvr 介面多帶兩手，並且在遊戲行程裡找到瞄準的寫入點。** 選單雷射走頭盔端，不進遊戲記憶體。

帕魯是 Steam app id `1623730`，Unreal Engine 5.1。直接提交的捷徑寫法已經是 `1623730,xbox,direct -emulatestereo`（`Sunshine/src/vr/vr_shortcuts.h`）。

---

## 0. 範圍與不在範圍

在範圍：

- 盤點手把資料從頭盔到主機的路徑，以及直接提交場次現在怎麼變成 Xbox 手把。
- 比較四種對應（按鍵與視角、手部瞄準、投擲、選單雷射），含難度、風險、要改的層。
- `palvr_abi.h` 怎麼加兩手而不弄壞現在的頭部姿態環。
- 分期與每一期的無人驗證。
- 要使用者拍板的選擇。

不在範圍：

- 這一期不改任何程式。標頭裡的結構是契約草案，要等拍板後才寫進 `palvr_abi.h`。
- 不移動 Pawn、不做房間尺度移動、不改角色移動速度。另一個專案（帕魯 VR mod）的 `docs\own_vr_injector_research.md` 第 6.1 節已寫：第一版只改本地視圖。
- 不處理官方線上伺服器，也不寫任何繞過、關閉或偵測規避。允許的範圍只有單機與自架伺服器。見 §2.5。
- 不改 `0x5506` 的前 232 位元組。那則訊息已經帶兩手的 grip 姿態；塞不下的 aim 姿態用遊戲內的固定修正或另議，見 §1.4。
- 震動。ViGEm 的 XInput 回授已存在，頭盔端有沒有轉成 OpenXR haptic 仍是 `palvr_direct_submit.md` 標成未確認的那一段，本文件不排進四期。
- Linux 的實作。介面仍是同一份標頭；直接提交的程式今天只在 Windows。

未在這次讀碼裡量到的事寫「未確認」，不拿推測當結論。

---

## 1. 現況

### 1.1 頭盔怎麼把手把放進 0x5506

PCVR 的手把由 `XrVrControllers`（`moonlight-qt/app/streaming/xr/xrvrcontrollers.h`）讀 OpenXR，再由 tracking 送出執行緒呼叫 `fill()`，寫進 `VIPLE_VR_TRACKING`（`VipleVr.h` 的 `0x5506`，232 位元組）。

| 欄位 | 內容 | 單位與空間 |
|---|---|---|
| `pose[1]`、`pose[2]` | 左手、右手的 **grip** 位置、旋轉、線速度、角速度 | 公尺、四元數 `x,y,z,w`、m/s、rad/s。參考空間與頭部相同（client 的 STAGE；沒有 STAGE 時的退路與頭部同一套） |
| `input[0]`、`input[1]` | 按鍵、觸碰、`pressCtr`、扳機、握把、搖桿、電量、`flags`、`profile` | 扳機與握把 0–65535；搖桿 ±32767；`profile = 3` 表示 Frame |
| `flags` 的 bit1、bit2 | 這一筆帶有左手、右手姿態 | `VIPLE_VR_TRK_LEFT`、`VIPLE_VR_TRK_RIGHT` |

`fill()` 寫的是 grip，註解寫明 client 不套 `raw_from_grip`（那個修正只存在 SteamVR driver）。`flags.active` 表示 grip 定位有效，`flags.focused` 表示這場 session 有輸入焦點。沒有焦點時按鍵與類比值全部放開，姿態仍可能送出。

Frame 的面鍵（`xrvrcontrollers.cpp` 的 `frame_controller_valve` 綁定）：

| 手 | OpenXR | `buttons` 位元 |
|---|---|---|
| 右 | a、b、x、y、shoulder、menu | A、B、C、D、BUMPER、MENU |
| 左 | dpad 下、右、左、上、shoulder、view | A、B、C、D、BUMPER、MENU |

同一手 menu＋trigger 按住 1 秒會改送 SYSTEM，期間遮掉 MENU 與 TRIGGER。同一手 menu＋grip 按住 1 秒是虛擬鍵盤，鍵盤開著時按鍵不送給主機。這兩個組合在手把映射裡要留著，不能當成遊戲按鍵。

**aim 姿態沒有進這則訊息。** `XrVrControllers` 另有 `m_AimPose`，只用在虛擬鍵盤的射線。2D 串流的射線滑鼠（`xrinput.h`）是另一組 action set，PCVR 場次不會同時 attach。所以主機看得到「手握在哪、指向哪個 grip 軸」，看不到 OpenXR 定義的指標軸。

封包走 ENet VR channel，UNSEQUENCED。比 232 位元組長的尾端，主機只讀前 232 位元組（`stream.cpp` 的 `vr_handle_tracking`：「比 232 B 長的部分是之後版本的欄位」）。控制通道 payload 上限 251 位元組，尾端只剩 19 位元組，放不進兩手各一個四元數。

### 1.2 主機收到之後

`vr_handle_tracking`（`Sunshine/src/stream.cpp`）把最新一筆交給兩件事，順序是先發布姿態、再更新虛擬手把：

1. `vr_publish_tracking`。
2. 若這一場有 `vr::padmode::controller_t`，呼叫 `on_sample(input, 左手位置, 右手位置, now_ms)`。位置只有在該手的 tracking 旗標有設時才傳；**速度、旋轉、握把類比值、觸碰、`pressCtr` 都沒有傳進 padmode。**

`vr_publish_tracking` 在 Windows 上做兩次寫入，彼此獨立：

- **palvr 姿態環（直接提交會寫）。** `pose_wanted()` 且樣本帶 HMD 時，只複製 `pose[HMD]` 的位置、旋轉、線速度、角速度，加上 `sample_id` 與時間，呼叫 `vr::palvr::publish_pose`。`pose_in_t`（`palvr_bridge_win.h`）沒有手的欄位。
- **SteamVR driver 的 tracking ring（直接提交不會寫）。** `tracking_wanted()` 為真才把三個 pose 與兩份 input 整份 memcpy 給 driver。這個旗標要等 driver 握手且 session config 已寫入（`vr_bridge_win.cpp` 在 WELCOME 之後）。直接提交的編排器跳過部署 driver、啟動 SteamVR、等 HMD（`palvr_direct_submit.md` 實作狀態：log `[VIPLE-PALVR] orchestrator direct: skip steamvr`）。driver 沒連上，`tracking_wanted()` 維持假，手的 6DoF 不會進 driver ring。

因此在直接提交場次，兩手的完整樣本只活在 `vr_handle_tracking` 的堆疊複本裡。用掉的只有：頭部（進 palvr）、按鍵與搖桿與扳機（進 ViGEm）、兩手位置（僅方向盤模式）。

### 1.3 虛擬 Xbox 手把怎麼來

`map_frame`（`vr_padmode_map.h`）把兩手合成一支 Xbox 360：

| Frame | Xbox | 有沒有進遊戲 |
|---|---|---|
| 右 A／B／C／D | A／B／X／Y | 有 |
| 左 A／B／C／D（Frame 的十字鍵） | 十字鍵下／右／左／上 | 有 |
| 左右 bumper | LB／RB | 有 |
| 左右扳機類比 | LT／RT（取 `uint16` 的高 8 bit） | 有 |
| 左右搖桿與搖桿按下 | LS／RS 與 L3／R3 | 有 |
| 右 menu、左 view | Start、Back | 有；兩顆一起長按 2 秒時暫停，用來切換手把模式 |
| 握把（數位與類比）、SYSTEM、觸碰、`pressCtr` | 無對應 | 留在封包裡，padmode 不讀 |
| 手的旋轉與速度 | 無對應 | 同上 |

`flags` 沒有 `VIPLE_VR_CTRL_ACTIVE` 的那一手當成全放。

這一場要不要插上手把（`stream.cpp` 的 `start()`）：

- 設定 `vr_padmode` 開著，而且是 PCVR session。
- **PID**：`captureSource == 2` 時用 `vr::palvr::client_pid()`（palvr 握手成功的遊戲行程）。拆線後 PID 變 0，手把釋放。`captureSource == 1` 仍用 SteamVR 的 `scene_pid`。
- **捷徑**：`vr_shortcuts` 的 `xbox` 在商店查詢之前就定案（`pad_for`）。帕魯的直接提交捷徑帶 `xbox` 時，不看商店有沒有 Tracked Controller Support。
- 虛擬手把由 ViGEm 建立（`input::vr_pad_alloc`／`vr_pad_update`）。遊戲走 XInput，不經過 SteamVR 輸入堆疊。

方向盤模式（兩手位置換成左搖桿 X）與帕魯無關。兩支搖桿同時按下時，現有程式會停送 LS／RS。P1 的視角映射不要跟這個快捷鍵疊在同一軸上，見 §6。

### 1.4 主機上「已經有」與「遊戲行程裡還沒有」

`vr_handle_tracking` 看到的每一筆最新樣本，下面這些 **都在**，而且模擬頭盔可以把它們填滿（§5）：

- 兩手 grip 的位置、旋轉、線速度、角速度。
- 扳機、握把的類比值。
- 面鍵、肩鍵、選單鍵、搖桿、搖桿按下、系統鍵。
- `pressCtr`（每鍵 2 bit，用來補 UNSEQUENCED 丟掉的短按）。
- `profile`、active、focused。

下面這些 **不在** 主機上：

- OpenXR aim 姿態。握持軸與指標軸差一個固定的位移加旋轉；Frame 的數字這次沒有量到，文件不寫死。SteamVR 那條路的 `raw_from_grip` 是給 Touch 外觀用的，不能拿來當 Frame 的瞄準軸。
- 遊戲內的瞄準向量、帕魯球初速、選單焦點。那些在 `Palworld-Win64-Shipping.exe` 裡，不在這則封包裡。

### 1.5 遊戲行程今天拿頭部做什麼

直接提交的畫面路徑：

```
0x5506 的頭部
  → palvr 姿態環（palvr_pose_slot_t，只有頭）
  → 遊戲行程裡的 palvr_submit（Sunshine/tools/uevr_mv_plugin/palvr_submit_d3d12.cpp）
  → 同一行程的 Local\PalVR_Pose_v1（PalVRPoseV1，168 位元組，也只有頭）
  → palvr.dll 掛上假立體裝置的 slot 11
```

`palvr.dll` 的能力（帕魯 VR mod 專案的 `tools\own\REPORT.md`、`REPORT2.md`，對象是 2026-09-11 的 shipping 執行檔，ImageBase `0x140000000`）：

- 假立體裝置是 `FFakeStereoRendering`，掛在 `GEngine+0xD50`。`-emulatestereo` 讓引擎畫左右並排。
- slot 11（VA `0x145814EE0`，`CalculateStereoViewOffset`）原本 **只改 `ViewLocation`、不改 `ViewRotation`**。DLL 在呼叫原函式之後，把頭部旋轉疊進這一幀的 `FRotator`，並用頭部位置與眼距改 `ViewLocation`。
- slot 8 管每眼矩形，slot 12 管投影。`hud_mode` 另處理介面（`REPORT5.md`、`REPORT6.md`）。
- 姿態來源順序是：`palvr_submit_get_pose()`，其次共享記憶體，其次 DLL 旁邊的 `palvr_pose.txt`。

這條路徑改的是 **這一幀的場景視圖**。它讓轉頭時世界跟著動。它沒有寫 `APlayerController`，也沒有讀手把。`REPORT5.md` 只在 HUD 物件上看到 `PlayerOwner` 這個關係（`APalHUDInGame` 的分析），**沒有** `ControlRotation` 的位移。瞄準用的函式與偏移：未確認。

`palvr_submit_d3d12.cpp` 的 `write_pvr_pose` 只轉換 `head_pos`／`head_rot`（OpenXR Y 朝上 → UE 相機座標）。兩手若要進 DLL，轉換必須跟這一段用同一套，不能在 DLL 再寫一套公式。

`palvr.dll` 本身沒有掃描反作弊模組。同目錄的 `tools/fsrmv/palfsrmv.c` 有：行程裡出現 Easy Anti-Cheat 或 BattlEye 的模組名就放棄，遊戲繼續跑。那是「偵測到就停工」，不是繞過。

### 1.6 座標（實作時只能有一份轉換）

| 段 | 座標 |
|---|---|
| `0x5506` 與 palvr 姿態槽 | Y 朝上、公尺、四元數 `x,y,z,w`。server 寫入前已換成 client 的參考空間（`palvr_direct_submit.md` §4.2） |
| `PalVRPoseV1` | `write_pvr_pose` 轉成 UE。頭部四元數在 `palvr.c` 裡還有一組軸對調（`quat[0]=rot[2]` 等），那是文字檔／舊共享記憶體那條；submit 路徑已經轉過 |
| slot 11 的 `FRotator` | Pitch、Yaw、Roll，三個 double，單位是度 |

手的位置減頭的位置、手的旋轉乘頭的反旋轉，得到「相對頭」的指向。P1 的視角與 P2 的瞄準都應該吃這個相對量：場景視圖已經跟頭走，再把世界座標的手直接寫進相機，頭一轉手的瞄準會被加兩次。P0 要同時把世界座標與相對頭的 yaw／pitch 印出來，正負號用 puppet 轉 90 度對，不在本文件先定。

---

## 2. 帕魯要的動作，與四種對法

使用者點名三件事：瞄準、投擲帕魯球、選單。帕魯預設 Xbox 的哪一顆鍵對哪一個動作，這次沒有從執行檔核對，**P0 用逐鍵對出來，本文件不寫死**。下面的方案不依賴那張表。

四種可以疊加，不是四選一。建議的順序就是 §5 的 P1 → P2 → P3。

### 2.1 (a) 純按鍵，加上用手的方向驅動右搖桿

**做法。** 面鍵、肩鍵、扳機、搖桿、選單鍵維持 `map_frame`。另外把慣用手（預設右手）相對頭的 yaw／pitch，轉成右搖桿的 X／Y。左搖桿仍是拇指搖桿，走路不要跟瞄準搶。握把繼續不進 Xbox。

右搖桿在遊戲裡是「視角角速度」，不是「手指向哪裡畫面就停在那裡」。手持平應該讓搖桿回中，視角停住；手往右偏，視角才持續往右轉。這是手把遊戲的視角，不是光槍。

**難度：低。** 資料已經在 `on_sample` 的呼叫端，只是今天沒把旋轉傳進去。對應可以做成與 `map_frame` 一樣的純函式，單元測試不必開遊戲。

**風險。**

- 手會抖。要有死區與平滑，否則視角自己漂。死區幾度、偏多少度算推到底，是手感參數，P1 先給一組可改的常數，戴上頭盔再調。
- 與方向盤快捷鍵：兩支搖桿按下時現有程式停送搖桿。視角映射若寫進同一份 `xpad_t`，要在那個分支之後覆寫右搖桿，或在帕魯這場關掉方向盤。建議這場不開方向盤。
- 投擲仍沿角色朝向，不沿手的速度。瞄準的手感是「推搖桿」，不是「指著丟」。
- 兩顆選單鍵長按 2 秒的切換要保持。視角映射不得把 MENU 吃掉。
- 防作弊面：這條只產生合法的 XInput，與玩家插一支真的 Xbox 手把相同。單機與自架都適用。不碰遊戲記憶體。

**要改的層。**

| 層 | 改什麼 |
|---|---|
| client | 不改 |
| server | `vr_publish_tracking` 把兩手旋轉（以及 P3 才需要的速度）傳進 padmode；新增純函式。`map_frame` 的按鍵表不動 |
| `palvr_abi.h` | 不改 |
| `palvr.dll`、`palvr_submit` | 不改 |

### 2.2 (b) 用手的姿態寫遊戲的瞄準

**做法。** 慣用手相對頭的指向，寫進 **玩法上的瞄準**，讓準星或投擲方向跟著手指。場景視圖繼續只跟頭部（slot 11），兩者不要寫進同一個 `FRotator`。

候選寫入點，都還沒在這份 build 上定位：

1. 本地 `PlayerController` 的視角旋轉（社群通常叫 `ControlRotation`）。角色會跟著轉，自架伺服器看得到朝向。
2. 只改瞄準射線或武器／帕魯球的生成方向，身體朝向仍由左搖桿與 (a) 的右搖桿決定。

建議先做 2，確認射線跟得上手，再決定要不要做 1。`own_vr_injector_research.md` 第 6.1 節寫過：把瞄準寫進控制旋轉，伺服器看得到角色朝向；帕魯伺服器的移動檢查做到什麼程度，那份研究沒有讀伺服器程式，標成未確認。

**找寫入點的方法。** 在 CachyOS 用 Ghidra MCP，對同一份 shipping 執行檔（linker timestamp 2026-09-11）。`REPORT5.md` 記過：headless 分析若佔著 `projects/Palworld.lock`，MCP 開不了同一個專案。開工前先確認鎖已放掉。

找的時候用執行檔裡的行為，不貼引擎原始碼、不把 UESDK 標頭抄進 repo（同研究文件第 6.2 節）。可用的錨點是已經證實的：`GEngine`、`+0xD50` 的假立體裝置、slot 11 的呼叫端（`REPORT2.md` 列了 `0x1456B5407` 與 `0x1453F885D`）。從那些呼叫端往回看「誰把 `FRotator` 填進來」，再與本地玩家分開。位移只對這一個 build 有效；遊戲更新要重跑，不能寫死在沒有版本檢查的常數裡。

**難度：高。** 介面擴充是小的（§4）。時間花在逆向與「寫錯位址會弄壞那一幀」的保護。

**風險。**

- 寫錯偏移會改到別的物件。DLL 必須先讀回、對簽名或虛表，對不上就只記 log、不寫。
- 與 slot 11 雙重旋轉：若瞄準讀的就是視圖旋轉，手的角度會被頭再加一次。P0 的 log 要能看出準星跟的是頭還是手。
- 防作弊：見 §2.5。這條會改遊戲記憶體，只允許單機與自架。官方伺服器不進。寫入的是玩家本來就能用滑鼠改的朝向或射線，不改速度上限、不改傷害、不生成額外投射物。
- 每次遊戲更新，偏移可能全倒。P2 的啟用條件要綁 build 識別（檔案大小或 linker timestamp），對不上就退回 (a)。

**要改的層。**

| 層 | 改什麼 |
|---|---|
| client | 預設不改。若 P0 證明 grip 軸與準星差一個穩定角度，修正放在 server 或 DLL 的常數。只有修正不穩定時才另議 aim 姿態怎麼送（§1.1：232 位元組後面只剩 19 位元組） |
| server | `publish_pose` 同一臨界區寫 §4 的手把環 |
| `palvr_abi.h` | §4 的尾端結構。既有 `palvr_pose_slot_t` 的位移與 `PALVR_ABI_VERSION` 維持 1 |
| `palvr_submit` | 把兩手用與頭部相同的 `xr_to_ue` 抄給 DLL。建議新映射 `Local\PalVR_Hands_v1`，不要把 `PalVRPoseV1` 從 168 位元組加長（現有 DLL 用 `sizeof` 去 map） |
| `palvr.dll` | 讀手、在通過版本檢查後寫瞄準。slot 11 的頭部路徑維持 |

### 2.3 (c) 投擲帕魯球用手的速度與方向

**做法。** 慣用手扳機從按下到放開的那一刻（用 `pressCtr` 的邊緣，不只看電平；封包是 UNSEQUENCED），取該手的指向當方向、線速度的大小當快慢，交給遊戲的投擲。

帕魯的帕魯球是玩法動作還是可改初速的投射物：未確認。在確認之前，P3 只做兩段，第二段可以不做：

1. **方向。** 放開扳機時，把 (b) 的瞄準設成該手的指向，然後讓遊戲自己的投擲鍵生效（扳機已經經由 (a) 進了 RT 或之後對到的那顆鍵）。速度不寫進遊戲。
2. **快慢。** 只有在逆向找到「遊戲自己的速度參數」而且能讀到它的合法範圍時，才把手速夾進那個範圍。找不到就不做。不另寫一個生成投射物的路徑。

**難度：高，而且疊在 (b) 上。** 方向那一段的額外工作是邊緣偵測與時序。快慢那一段取決於找不找得到參數。

**風險。**

- 手速的雜訊。`--vr-puppet` 還會在手上加約 ±1.5 mm 的晃動（`vrsynthetic.cpp`），對應的速度大約是每秒一公分，遠小於投擲。真的手更吵。快慢若啟用，低於門檻就用遊戲的預設速度。
- 放開的瞬間手會急停，速度樣本可能已經是停下來的那一筆。既有 `--vr-synthetic-toss` 的註解就是在寫這件事：桌球發球讀到負的垂直速度，球就往下掉。帕魯這邊要在「速度最大的那一格」或「放開前最後一格超過門檻的速度」取值，並在 log 裡把候選都印出來。取值規則等 P0 的曲線出來再定。
- 防作弊：方向是玩家用手指出去的，與用右搖桿瞄準後按扳機相同。快慢若超過遊戲自己的上限，就變成自架伺服器上也說不過去的加速，所以必須夾限。不改封包、不改伺服器。

**要改的層。** 與 (b) 相同。速度已經在 §4 的 `lin_vel`。client 與 `0x5506` 不改。server 的 padmode 不必懂投擲，邊緣由 DLL 看 `press_ctr` 與速度。

### 2.4 (d) 選單用雷射指標

**做法。** 頭盔自己畫射線（合成器上的一條線，不進遊戲畫面）。射線用 client 本地的 aim 姿態（鍵盤那組已經能定位），打在「遊戲畫面所在的那一塊」上，命中點換成遊戲視窗的像素，用現成的滑鼠事件送主機。主機本來就會把 Moonlight 的滑鼠注入前景視窗；直接提交場次的前景焦點已經跟 palvr 的 PID（`vr_scene_focus`）。

這條 **不需要** 遊戲偏移，也 **不需要** 擴充 `palvr_abi.h`。aim 姿態留在頭盔上，正好避開 §1.1 的 19 位元組限制。

**難度：中。** 射線與滑鼠通道都有現成的 2D 版本（`xrinput.h`：命中點 → `LiSendMousePositionEvent`）。PCVR 場次今天沒有把遊戲畫面當成那塊 quad。要新接的是：對哪一塊畫面求交、像素落在並排的哪一側、射線開著時 (a) 的右搖桿要不要暫停。

**風險。**

- 介面在畫面上的位置跟 `hud_mode` 有關。`hud_mode=1`／`3` 把玩家層介面排進左眼（`REPORT6.md`）。滑鼠座標是整張視窗的。射線若打在右眼那一半，點下去會點在沒有介面的像素上。映射必須跟當時的 `hud_mode` 一致。`hud_mode` 今天是 DLL 旁邊的設定，頭盔不知道。這是 §6 要決定的事。
- 虛擬 Xbox 手把插著時，UE 常常把介面切成手把焦點，滑鼠要動一下才把游標叫出來，之後搖桿又可能把焦點搶回去。射線按住握把才出現時，同一段時間右搖桿視角應送 0。
- 射線畫在頭盔上，遊戲截圖看不到線。無人驗證看的是送出去的滑鼠座標，不是截圖裡的線。
- 防作弊面：這是滑鼠輸入，與 (a) 相同，不寫遊戲記憶體。

**要改的層。**

| 層 | 改什麼 |
|---|---|
| client | PCVR 場次加一條可開關的射線；命中換成既有滑鼠事件。2D 的 `XrInput` 路徑不改行為 |
| server | 不新增協定。射線期間若要暫停右搖桿，是 (a) 的開關，用現有按鍵（建議握把）在 server 判斷 |
| `palvr_abi.h`、`palvr.dll`、`palvr_submit` | 不改 |

### 2.5 防作弊（四種方案共用的界線）

允許：

- 單機。
- 自架（專用）伺服器，而且只讓自己人進。研究文件提到專用伺服器有 `bAllowClientMod`；那是伺服器設定，本文件不改它的預設。
- (a) 與 (d) 這種「主機送出 XInput 或滑鼠」。
- (b)(c) 這種「在本地行程寫玩家本來就能用滑鼠改的瞄準」，且遊戲更新對不上版本就停用。

不允許，也不在任何一期實作：

- 連上官方伺服器。
- 偵測、關閉、卸載或規避反作弊。
- 改移動速度、傷害、物品、生成遊戲沒有的投射物。

`own_vr_injector_research.md` 第 6.1 節（2026-11-26）的查證：Steam 公告沒有寫產品名稱；SteamDB 的技術清單摘要沒有 Easy Anti-Cheat 或 BattlEye；二手文章說官方伺服器另有強制措施，該文件不採信。本文件維持同一立場：官方伺服器不進，單機與自架才做。

P2 開始，DLL 沿用 `palfsrmv.c` 的做法：行程模組名出現 `easyanticheat`、`start_protected_game`、`beclient`、`beservice`、`battleye` 就記一行 log 並不安裝掛勾。遊戲繼續跑，手把退回 (a)。這是拒絕啟動，不是對抗。

### 2.6 並列

| | (a) 按鍵＋右搖桿視角 | (b) 手部瞄準 | (c) 投擲方向／速度 | (d) 選單雷射 |
|---|---|---|---|---|
| 玩家感受到的 | 手把遊戲，手偏一下視角就轉 | 準星跟著手指 | 放開扳機時沿手指出去 | 射線點選單 |
| 難度 | 低 | 高 | 高，疊在 (b) | 中 |
| 遊戲記憶體 | 不寫 | 要寫，且要版本檢查 | 方向沿用 (b)；速度未確認 | 不寫 |
| 自架伺服器看得到 | 與真手把相同 | 若寫控制旋轉，看得到朝向 | 看得到投擲結果 | 與滑鼠相同 |
| client | 不改 | 預設不改 | 不改 | 要畫射線並送滑鼠 |
| server | 擴充 padmode 的輸入 | 抄手把環 | 不另做 | 不改協定 |
| `palvr_abi.h` | 不改 | §4 | 用 §4 的速度欄 | 不改 |
| `palvr.dll` | 不改 | 要 | 要 | 不改 |
| 沒做成就退回 | 維持今天的 Xbox 按鍵 | 退回 (a) | 只做方向，或整段退回 (a) 的扳機 | 選單繼續用十字鍵與面鍵 |

---

## 3. 為什麼不把兩手塞進現有的姿態槽

`palvr_pose_slot_t` 是 192 位元組。`reserved1` 從位移 152 起只有 40 位元組。一手的 grip 姿態是 13 個 float（52 位元組），再加按鍵（`VIPLE_VR_CONTROLLER_INPUT` 24 位元組）。兩手放不進去。

把槽加長會移動 `palvr_shm_t` 裡畫面環的位移（現在 `frames` 在 1728、`consume` 在 3328、整份 3392）。`palvr_submit_d3d12.cpp` 用 `PALVR_ABI_VERSION` 全等才接受 WELCOME 與 server 區塊。版本號加 1 而代理沒一起換，頭部追蹤會在握手被拒。

現有契約（`palvr_abi.h` 檔頭，與 `palvr_direct_submit.md` §4 相同）裡跟這次有關的是：

1. 版面變了才把 `PALVR_ABI_VERSION` 加 1。
2. 共享記憶體不放 handle、指標、`bool`、列舉、bitfield。
3. seqlock 的寫法與讀法沿用 `palvr_seq_write_begin`／`palvr_seq_read`。
4. 不同寫入方從 64 位元組邊界開始。這份尾端的寫入方仍是 server，與頭部同一個 `publish_pose` 臨界區；獨立 seqlock，所以只讀頭部的舊程式不會讀到寫到一半的手。
5. x64 only。

`PALVR_SHM_SECTION_SIZE` 是 65536。握手時整段清成 0（`palvr_bridge_win.cpp`）。server 區塊的 `struct_size` 今天等於 `sizeof(palvr_shm_t)`，也就是 3392。3392 可以被 64 整除，尾端可以從這裡開始接。

---

## 4. ABI 草案：頭部槽不動，尾端加手把環

`PALVR_ABI_VERSION` 維持 1。`palvr_pose_slot_t`、`palvr_frame_desc_t`、`palvr_shm_t` 的大小與位移維持現有 `static_assert`。舊的 `palvr_submit`、探針、只讀頭部的 DLL 不重新編譯也能連。

尾端不放進 `palvr_shm_t`，避免 `sizeof` 改變讓舊編譯單元對不齊。讀寫雙方用常數位移。檔頭加：

```c
#define PALVR_HANDS_MAGIC   0x48444E48u /* "HNDH" */
#define PALVR_HANDS_VERSION 1u
#define PALVR_HANDS_OFFSET  3392u /* ABI 1 的 sizeof(palvr_shm_t)；尾端從這裡開始 */
#define PALVR_HANDS_SLOTS   8u    /* 與 PALVR_POSE_SLOTS 相同 */

#define PALVR_HAND_F_ACTIVE    0x01u /* 對應 VIPLE_VR_CTRL_ACTIVE */
#define PALVR_HAND_F_FOCUSED   0x02u
#define PALVR_HAND_F_VEL_VALID 0x04u
#define PALVR_HAND_F_TRACKED   0x08u /* 0x5506 的 TRK_LEFT 或 TRK_RIGHT */
```

`static_assert(sizeof(palvr_shm_t) == PALVR_HANDS_OFFSET)`。以後若真的把欄位插進 `palvr_shm_t`，這個斷言會先失敗，強迫同一筆變更改位移。在那之前禁止把新手把環放在 3392 以外的地方。

```c
typedef struct palvr_hand_t { /* 80 B。grip，與 head_pos 同一參考空間 */
  float    pos[3];     /* 0：公尺 */
  float    rot[4];     /* 12：x,y,z,w */
  float    lin_vel[3]; /* 28：公尺／秒 */
  float    ang_vel[3]; /* 40：弧度／秒 */
  uint32_t buttons;    /* 52：與 VIPLE_VR_BTN_* 同值 */
  uint32_t touches;    /* 56 */
  uint32_t press_ctr;  /* 60：每鍵 2 bit，鍵 i 在 bit 2i..2i+1 */
  uint16_t trigger;    /* 64：0–65535 */
  uint16_t grip;       /* 66 */
  int16_t  stick_x;    /* 68 */
  int16_t  stick_y;    /* 70 */
  uint8_t  flags;      /* 72：PALVR_HAND_F_* */
  uint8_t  profile;    /* 73：與 VIPLE_VR_CTRL_PROFILE_* 同值 */
  uint16_t reserved0;  /* 74：0 */
  uint32_t reserved1;  /* 76：0 */
} palvr_hand_t;

typedef struct palvr_hands_slot_t { /* 192 B，per-slot seqlock。寫入方：server */
  uint64_t seq;         /* 0 */
  uint32_t version;     /* 8：PALVR_HANDS_VERSION */
  uint32_t sample_id;   /* 12：與同一筆頭部相同；0＝沒有樣本 */
  uint64_t seq_no;      /* 16 */
  uint32_t trk_flags;   /* 24：抄 0x5506 的 flags（含 TRK_LEFT／TRK_RIGHT） */
  uint32_t space_epoch; /* 28：與頭部相同 */
  palvr_hand_t hand[2]; /* 32：[0] 左、[1] 右，與 input[2] 同序 */
} palvr_hands_slot_t;

typedef struct palvr_hands_ring_t { /* 1600 B，起點 PALVR_HANDS_OFFSET */
  uint32_t magic;       /* 0：PALVR_HANDS_MAGIC。0＝這版 server 沒寫手把 */
  uint32_t version;     /* 4 */
  uint32_t slot_count;  /* 8：PALVR_HANDS_SLOTS */
  uint32_t reserved0;   /* 12：0 */
  uint64_t write_index; /* 16：已完成的筆數。0＝還沒有。與頭部環同一筆樣本各加 1 */
  uint8_t  pad[40];     /* 24：補到 64 */
  palvr_hands_slot_t slot[PALVR_HANDS_SLOTS]; /* 64 */
} palvr_hands_ring_t;
```

`static_assert`：`sizeof(palvr_hand_t) == 80`、`sizeof(palvr_hands_slot_t) == 192`、`offsetof(palvr_hands_slot_t, hand) == 32`、`sizeof(palvr_hands_ring_t) == 1600`、`PALVR_HANDS_OFFSET + sizeof(palvr_hands_ring_t) <= PALVR_SHM_SECTION_SIZE`（4992 ≤ 65536）。

寫入規則：

- 與頭部同一筆 `sample_id`、同一個 `publish_pose` 臨界區。先寫手把槽的 seqlock，再寫頭部槽，最後兩個 `write_index` 一起發布。讀取方以 `sample_id` 配對，不假設兩個環的索引永遠相同。
- 手沒被追蹤：該手 `flags` 清掉 `ACTIVE` 與 `TRACKED`，位置與旋轉填 0，按鍵填 0。不要沿用上一筆，免得 DLL 拿鬆開的手繼續瞄準。
- 速度非有限值：不設 `VEL_VALID`，速度填 0，姿態仍可有效。
- `space_epoch` 與頭部不同的槽，DLL 丟掉。
- server 不因為手把環寫入失敗而丟掉頭部。手把是附加的。

讀取規則：

- `magic != PALVR_HANDS_MAGIC` 或 `version` 不認得：當成沒有手把，頭部路徑與今天相同。舊 server 整段是 0，自然走這條。
- 新 server、舊 DLL：舊 DLL 不讀 3392 以後，頭部不受影響。
- 新 DLL、舊 server：magic 為 0，退回 (a)。(a) 不依賴這份環。

`palvr_hello_t.caps` 今天 server 不讀（檔頭寫「第一期 0；server 忽略不認得的 bit」）。手把環不靠這個 bit 才寫，避免舊代理送 0 時主機就靜音。代理若要少一次轉換，可以之後用 `caps` 的 bit0 表示「我自己會讀尾端，請不要再抄 `PalVR_Hands_v1`」。那是最佳化，不是握手條件。

`test_palvr_abi.cpp` 加尾端的 `static_assert` 與一次 seqlock 來回。既有「pose slot 192、shm 3392」的斷言不改預期值。

遊戲行程內的第二份複本（`PalVRPoseV1`）不升版。`palvr_submit` 另寫 `Local\PalVR_Hands_v1`：magic、version、`struct_size`、與上面 `palvr_hand_t` 相同的兩手，但位置與旋轉已是 `xr_to_ue` 之後的值，並帶 `sample_id`。DLL 對 `sample_id` 與頭部那份不一致時不用這一筆。這份映射的版面寫在 DLL 與代理兩邊，**不**放進 `palvr_abi.h`，免得遊戲內的 UE 座標污染跨行程介面。

---

## 5. 分期與無人驗證

模擬頭盔：client 加 `--vr-emulate`。`--vr-puppet <檔案>` 只在這條合成路徑生效（`vrtracking.cpp` 在沒有 XR 來源時才呼叫 `vrSyntheticPuppet`）。真頭盔不會讀那個檔案。

檔案每 50 ms 重讀一次，每行 `鍵 = 值`（`vrsynthetic.h`）：

| 鍵 | 意義 |
|---|---|
| `head` | `x y z yaw pitch`，公尺、度。預設 `0 1.6 0 0 0` |
| `left`、`right` | `x y z yaw pitch roll`。`-Z` 是檔案註解裡的前方。預設在頭的前下方 |
| `lbtn`、`rbtn` | `trigger,grip,a,b,menu,system,stick,trackpad,c,d,bumper`。沒寫＝全放 |
| `ltrig`、`rtrig`、`lgrip`、`rgrip` | 0..1。沒寫時跟著按鍵，按著＝1 |
| `lstick`、`rstick` | `x y`，−1..1 |
| `tau` | 秒。姿態追上目標的時間常數，預設 0.12。投擲測試調小 |

姿態用指數平滑去追目標，線速度是平滑後的導數。puppet 會把兩手標成 active、focused、profile＝Frame，並設上 `TRK_HMD|LEFT|RIGHT`。它 **不** 遞增 `pressCtr`，手上還有大約 ±1.5 mm 的晃動。所以：

- 驗「按住」與「搖桿數值」可以用 puppet。
- 驗「短按不漏」不能只用 puppet，那要等 `pressCtr` 補上或改用真頭盔。P1 的門檻不包含短按。
- `--vr-synthetic-toss` 在 puppet **之前**跑。兩者同時開，puppet 會蓋掉左手。投擲曲線的無人測試不要同時開 puppet；手的指向測試不要同時開 toss。

直接提交場次與模擬頭盔是否已經一起跑過：這次沒有新的實測。P0 的第一個通過條件就是這組合的 log。捷徑仍是 `1623730,xbox,direct -emulatestereo`。client 用 `--vr-emulate --vr-puppet <檔案>` 去連，不必戴頭盔。

每一期的門檻都是 log 或單元測試。截圖只在「遊戲畫面理應改變」的那一期當附加證據。沒有人戴頭盔的體感不進門檻。

### P0 — 盤點與 log，不改行為

目的：把 §1 的「封包裡有、遊戲裡沒有」印成可以 diff 的行，並對出帕魯的鍵。

server 在直接提交場次，每秒一行（有變化才印的那類，避免 500 Hz 洗版），英文 tag 沿用現有風格，例如 `[VIPLE-PALVR] hands`。內容至少：左右手 active、grip 位置、相對頭的 yaw／pitch（正負號在這一期量）、扳機、握把、`buttons`、合成後的 Xbox 按鍵與搖桿。手把環還沒做，所以這行讀的是 `vr_handle_tracking` 的樣本，不是共享記憶體。

`palvr.dll` 每秒一行，確認它仍只有頭部：`sample_id`、套用的 yaw、以及「hands=absent」。

無人驗證：

1. 單元測試不需要新程式也可以先跑現有的 `map_frame` 測試，確認 P0 沒改對應。
2. puppet 檔依序寫：雙手 `a`、右扳機 `rtrig=1`、右搖桿 `rstick = 1 0`、`right` 的 yaw 改 90 度再改回、`tau=0.12`。
3. 主機 log 要看到對應的 Xbox A、RT 非 0、右搖桿 X 非 0，以及 yaw 變化時 **遊戲視角沒有因為手而轉**（這一期手的方向還不進搖桿）。頭部 `head` 的 yaw 改 30 度時，畫面仍要跟著頭，用來確認直接提交沒被這次 log 弄壞。
4. 對鍵：同一份檔案逐個送 `rbtn`／`lbtn` 的名字，另開一輪只按一顆。遊戲裡實際發生的事（跳躍、投擲、開選單）用現有的無人截圖記到表上。這一張表是 P1 的輸入，不在 P0 猜。

通過：log 裡兩手的 6DoF 與按鍵齊全；palvr 姿態環仍只有頭；捷徑 `xbox` 的 ViGEm 行為與今天相同。

### P1 — 按鍵維持，視角用手的方向

目的：做出 §2.1。不寫遊戲記憶體。

無人驗證：

1. 純函式單元測試：頭朝 `-Z`、右手在頭的右邊偏一個已知 yaw，右搖桿 X 的符號與大小符合 P0 定下的軸；死區內為 0；超過滿量程飽和；左手搖桿仍來自 `lstick`；MENU 長按的抑制還在；握把不產生 Xbox 鍵。
2. puppet：`head` 固定，`right` 的 yaw 在死區外停 2 秒。log 的右搖桿應穩定在非 0。yaw 回到與頭相同，右搖桿回到 0。
3. puppet：`rbtn=a` 按住。log 的 Xbox A 為 1，與 P0 的對鍵表一致。
4. 遊戲畫面：頭固定、手 yaw 轉開時，無人截圖的場景應比「只有頭在轉」的舊場次多一個持續的視角變化。這一條依賴帕魯真的吃右搖桿。若 P0 的對鍵表顯示視角不在右搖桿，P1 改映射到表上的那一軸，測試的預期跟著改。

通過：單元測試與 log。截圖不一致就停在 P1，不把錯誤的軸帶進 P2。

### P2 — 手部瞄準

目的：做出 §2.2 的射線（預設不寫控制旋轉，除非 §6 選擇要寫）。ABI 用 §4。

無人驗證：

1. `test_palvr_abi` 的新斷言，以及一個寫入者／讀取者的 seqlock 測試：寫到一半的槽不會被讀成成功。
2. 舊代理（不重編）對新 server：頭部條碼或現有的 pose applied log 仍前進。這是「尾端不破壞 ABI 1」的回歸。
3. puppet：頭固定，右手 yaw 步進 0°／30°／−30°。DLL log 印出讀到的 `sample_id`（與頭部相同）、相對頭的 yaw、以及寫入前讀回的瞄準角度。寫入後的角度與手的 yaw 同向。版本對不上時 log 是 `hands refused`，畫面退回 P1 的搖桿視角。
4. 反作弊模組存在時（可以用一個檔名含測試字樣的假模組做單元測試，不必安裝真的反作弊）：掛勾不安裝，log 有一行拒絕。
5. 附加：無人截圖。準星或投擲預覽跟著三個 yaw，頭部畫面的地平線不動（證明沒有寫進 slot 11）。

通過：3 的 log 同向，且 5 的地平線不動。5 若失敗，瞄準寫進了視圖旋轉，必須拆開才能進 P3。

### P3 — 投擲方向，以及選單雷射

兩件事互不阻塞，可以並行。快慢（手速寫進遊戲）預設不做，等 §6。

投擲的無人驗證：

1. 只用 `--vr-emulate --vr-synthetic-toss`，不要加 puppet。既有曲線是：左手按住扳機、在最快時放開、向上約 2.0 m/s。DLL log 在放開的那一格印出採用的速度向量與指向。
2. 方向應朝上（這支合成手的定義），並且只發生在放開的邊緣，不是按住的整段。
3. 附加截圖：投擲預覽或球的初速方向與 log 一致。做不到截到球，就以 log 為門檻，截圖標成未取得。

選單雷射的無人驗證：

1. puppet 把右手放到一個已知的指向，握把按住（射線的開關用 §6 定的那顆鍵；建議握把）。
2. client log 印出送出的滑鼠座標。同一指向重複讀檔，座標要穩在幾個像素以內。
3. 主機 log 或前景視窗的游標與該座標一致。遊戲在標題畫面時，附加一張無人截圖，游標落在預期的那一側（左眼或全視窗，跟 `hud_mode`）。
4. 射線按住期間，P1 的右搖桿 log 為 0。放開握把後恢復。

通過：投擲看 1 與 2；雷射看 2 與 4。任一項失敗只退該項，不退 P1／P2。

---

## 6. 要使用者決定的事

1. **P1 的視角軸。** 建議右搖桿，因為這場已經是 Xbox 手把，遊戲的選單與走路都建立在手把上。若 P0 的對鍵表顯示帕魯把視角放在滑鼠，再改成滑鼠增量。請確認接受「手持平＝視角停、手偏離＝視角持續轉」，而不是「指哪裡準星就黏在那裡」。後者是 P2。
2. **哪一隻手瞄準與投擲。** 建議右手。左手維持十字鍵與左搖桿。沒有第二套動作。
3. **P2 寫哪裡。** 建議只寫瞄準射線，不寫會讓角色轉身的控制旋轉。自架伺服器若必須讓身體跟手轉，再加控制旋轉，並接受伺服器看得到朝向。官方伺服器兩種都不進。
4. **grip 軸與準星的差。** 建議 P0 量到穩定角度就放常數，不改 `0x5506`。量不穩定再回來議 aim 姿態；現有尾端只有 19 位元組，放不下兩手各一個四元數。
5. **投擲的快慢做不做。** 建議 P3 只做方向。速度參數找到且能夾在遊戲自己的範圍內，再加一期。
6. **選單雷射的命中範圍。** 請指定 `hud_mode`：介面在左眼時，射線只映射左半視窗；介面仍橫跨整張視窗時，映射整張。建議與現在實際在用的 `hud_mode` 一致，並把這個值放進 client 看得到的地方（今天它只在 DLL 旁邊）。
7. **射線的開關。** 建議按住握把才送滑鼠並暫停右搖桿。握把今天沒有 Xbox 對應，不會多觸發遊戲動作。
8. **P3 的兩項能否對調。** 雷射不依賴 DLL 與 ABI，若選單比投擲急，可以排在 P2 之前。建議仍維持 P0 → P1 → P2 → P3，因為 P1 的十字鍵與 Start 已經能開選單。
9. **自架的範圍。** 請確認這一條功能只在單機與自架使用，官方伺服器不啟動手部寫入（P2 的模組檢查失敗時退回 P1，連線本身不斷）。

---

## 7. 實作狀態（2026-11-30）

### P0（2.0.353）
`[VIPLE-PALVR] hands` 每秒最多一行。純函式在 `Sunshine/src/vr/vr_palvr_hands_core.h`（不含 logging，單元測試 `tests/unit/test_vr_palvr_hands.cpp` 可用 `scripts/ut/ut_build.cmd` 獨立編譯），寫 log 的 `log_tracking` 在 `vr_palvr_hands.h`。

### P1（2.0.354）
- 按鍵：`map_frame` 的對應表不變（§1.3）。
- 視角：`vr_padmode_map.h` 的 `apply_hand_view`。只有帕魯直接提交場次（`palvr::session_armed()`）會把右手方向交給 `controller_t::on_sample`；其他 PCVR 場次與 2D 行為不變。
- 實際送進 ViGEm 的狀態有變化時記 `[VIPLE-VR-PADMODE] pad sent id=… xbtn=… LT RT LS RS hand_view= clutch= aim=yaw,pitch`（每秒最多一行，只有直接提交場次）。`hands` 行的 xbox 欄位與送出的值用同一個函式算。

§6 待決事項，在使用者戴頭盔確認前採用的預設（都選最保守的一邊）：

| 項目 | 預設 | 理由 |
|---|---|---|
| 6.1 視角軸 | 右搖桿 X（視角角速度），**不做 pitch** | 頭部追蹤已經管上下；手推上下容易暈 |
| 6.2 哪一隻手 | 右手 | 左手維持十字鍵與左搖桿 |
| 6.7 開關 | **按住右手握把才生效**（數位握把或類比值過半） | 手垂著或放腿上時 grip 軸朝下、yaw 在極點附近亂跳，不按住會讓畫面自己轉。握把沒有 Xbox 對應。之後若選單雷射也要用握把，兩者要再分 |
| 死區／滿量程 | 相對頭 12 度內為 0，40 度推到底，線性 | 蓋過手抖與 puppet 的晃動；手感參數，戴上再調 |
| 真的搖桿 | 右搖桿 X 或 Y 推過約 25%（8000）時以搖桿為準 | 不跟玩家的拇指搶 |
| 極點保護 | 手對頭的 pitch 超過 55 度不轉 | 指向太上或太下時 yaw 不可靠 |
| 6.3～6.5、6.8、6.9 | 不在 P1 範圍，維持原建議 | P2／P3 才需要 |
| 6.6 雷射命中範圍 | 未做 | P3 |

無人驗證用模擬頭盔 `--vr-puppet` 改右手 yaw 與按住握把，看 server 的 `pad sent` 行；帕魯畫面上方的指北針在「沒按握把」時不動、按住右偏與左偏時往相反兩個方向持續轉，確認帕魯的右搖桿就是視角。左手 d（十字鍵上）在帕魯會開建造選單。要戴頭盔確認的是：握把離合器的手感、死區與速度、帕魯的右搖桿是否就是視角。


## 8. 視角模式（2026-12-01，palvr B1201bf／server 2.0.362）

使用者 11-30 戴頭盔的回饋：視野跟著頭擺動，但第三人稱時「轉頭應該以角色為中心旋轉、與角色保持固定距離、歪頭不可以讓視野側轉」；也問能不能做第一人稱。視角由遊戲行程裡的 `palvr.dll` 在 slot 11（`CalculateStereoViewOffset`）決定，server 只多傳一個切換計數。

### 8.1 三種模式（`palvr_cfg.txt` 的 `view_mode`）

| 值 | 名稱 | 相機位置 | 相機旋轉 |
|---|---|---|---|
| 0 | 舊行為（B1130ax 以前） | 遊戲相機原地＋頭部位移 | `Rgame × Rhead`＝頭部旋轉套在世界框：遊戲 yaw 不是 0 時點頭混成歪頭、歪頭只轉約 15°（g2 量測） |
| **1（預設）** | 第三人稱繞角色 | 以角色為中心、固定距離 `tp_dist_cm`（235）繞行：繞行 yaw＝遊戲 yaw＋頭 yaw，繞行 pitch＝遊戲 pitch＋頭 pitch（夾在 `tp_pitch_min/max`，−80～60）；肩膀偏移 `tp_sock_y_cm`（61）照遊戲原本的構圖 | `Rhead × Ryaw(遊戲)`：頭部旋轉在「只帶遊戲 yaw 的水平框」套用，地平線跟真實頭部一致；遊戲 pitch 只改相機高度，不讓地平線傾斜 |
| 2 | 第一人稱 | 角色頭部：繞行中心＋往上 `fp_up_cm`（8）＋沿遊戲 yaw 往前 `fp_fwd_cm`（20）；近裁切面改 `fp_near_cm`（20）切掉自己的頭 | 同模式 1 |

- 角色位置（繞行中心）：**palvr B1201bi 起預設讀角色位置**（`tp_center=1`，§8.5）。還沒找到角色之前、或 `tp_center=0`，由遊戲相機反推：`C = L0 − Rgame·(0, sock_y, sock_z) + D·forward(遊戲)`——遊戲相機被牆擋住拉近、把遊戲 pitch 壓到地面時反推的中心會偏（12-01 h2_a1 量測：掃過岩壁約 195 cm、pitch +60° 約 75 cm）。
- 繞行半徑：`tp_follow_arm=1`（預設，讀到角色位置時才生效）跟著遊戲彈簧臂目前的長度（被牆擋住時一樣縮短），方向仍以角色為中心，不會把相機放到牆後。
- 頭部位移（公尺）轉到遊戲 yaw 框後乘 `tp_pos_gain_pct`（100）加到相機，只是小幅視差，不把相機甩離角色。
- 左搖桿：`move_follow_head=1`（預設）時 palvr 掛主程式 IAT 裡 `XINPUT1_3!XInputGetState`，把左搖桿向量轉「−頭部 yaw」，推前＝往視線方向走；選單模式不轉。右搖桿、P1 的握把轉視角（§7）都是改遊戲 yaw，繞行 yaw 直接加上，疊加正確。
- **瞄準**（按住 LT 超過 64/255）：`aim_game_cam=1`（預設）時在 `aim_blend_ms`（200 ms）內漸變回「遊戲相機＋頭部旋轉（在遊戲相機框）」。瞄準鏡頭的臂長與肩膀偏移跟平常不同，用固定距離反推會跳；而且準心在遊戲相機的正前方。放開 LT 再漸變回模式 1／2。

### 8.2 手把切換（§PALVR-VIEW-TOGGLE）

- **兩手握把同時按住 1 秒** → server 計數加一（`[VIPLE-PALVR] view toggle n=`），放開才能再觸發。握把沒有 Xbox 對應，不會觸發遊戲動作；兩手握把都按住的期間，右手握把的「手的方向轉視角」（§7）暫停。
- 傳遞：`palvr_pose_slot_t.reserved_u32`（`palvr_pack_reserved`：bit31 標記、bit24..27 計數、bit12..23／0..11 每眼寬高÷2）→ `version.dll` 原樣放進 `PalVRPoseV1.reserved` → palvr 看到計數變化就在 1 與 2 之間切換（從 0 切到 2）。手把切換的結果維持到 `palvr_cfg.txt` 的 `view_mode` 值被改掉為止；遊戲重開回到設定檔的值。
- 舊 palvr（bc 以前）不認新編法，忽略；舊 server 送 0，新 palvr 不會切換。

### 8.3 量測（替代驗證，沒有人戴過）

- CachyOS g3（palvr bb、合成頭部姿態，`temp/agents/1130/g2/view_g3/`）：模式 1 角色頭髮位置 x 0.503～0.506、y 0.385～0.388（正前、轉頭 ±30°、60°、點頭 −25°／+20°）；歪頭 ±20° 場景整張轉 19.95°／−19.89°（世界水平固定），角色只跟著影像繞光學中心轉、沒有側移；頭往右 15 cm 角色 x −0.02（視差）。舊模式同組姿態轉頭 30° 角色 x 0.28～0.67、歪頭只轉 15°。
- host g2_h1（模擬頭盔帶真頭盔 FOV，puppet 只能轉頭與點頭）：轉頭 ±30°／60°、點頭 −25°／+20° 角色都在畫面中央（`temp/vrgames/out/g2_h1/v_*.jpg`）。

### 8.4 已知限制

- 讀到角色位置之前（每次開遊戲後角色要先走動兩次、每次離上一個取樣點 ≥3 m），繞行中心仍是反推的，相機被擋時會偏。
- 遊戲只沿遊戲相機方向做碰撞；頭轉出去或點頭時，相機可能進到旁邊的牆或岩石裡（舊做法一樣）。
- 騎乘沒有驗過（中心會是玩家角色本身的位置＋校正量）。
- 第一人稱的身體朝向是遊戲決定的（跟移動方向），低頭會看到自己的身體與手；騎乘時相機在坐騎前方的推算位置不保證在角色頭部。
- 準心（介面）固定在頭的正前方，瞄準方向是遊戲相機方向：瞄準時轉頭偏離中央，準心與實際彈道會錯開。

### 8.5 讀角色位置（§PALVR-CENTER，palvr B1201bi／bj，2026-12-01）

- 不寫死任何 UE 位移。palvr 的搜尋執行緒在「反推中心 1 秒內動不到 3 cm、遊戲 pitch 在 ±12° 內、沒在瞄準、不在標題畫面（相機在原點）」時，由 GEngine 沿物件指標做廣度搜尋：只跟虛表落在遊戲映像裡的物件，以及指標陣列（TArray）的前 8 個元素；深度 ≤7、最多 12 萬個物件，約 2.5 秒。找「三個連續 double 落在反推中心水平 ±80 cm、垂直 −220～+60 cm」的欄位，記下指標路徑。
- 確認：角色離上一個取樣點 ≥3 m 且又穩定時，沿每條路徑重讀，仍在反推中心附近的才留下；三個樣本後挑選。**跟反推中心完全相等（三次校正量 <3 cm）的排除**——那是遊戲用相機算出來的量（h2_c4 量測：轉相機時跟反推中心一起移動 25 cm、pitch +60° 時 z +54 cm）；剩下的依校正量分群，取成員最多的一群（角色本身的元件都在同一點），群內取路徑最短者。中心＝角色位置＋三次校正量的中位數（遊戲 yaw 框；host 量到 (−15,−1,60) cm）。
- 每幀沿路徑讀（約 5 次 SEH 保護的讀取）；讀不到或跟反推中心差 >8 m 連續約 3 秒＝失效，退回反推並在 10 秒後重新搜尋。log：`center: scan …`、`candidate …`、`confirm …`、`ADOPTED player path GEngine+… @+…`、`center pass=-1 … |player-est|=… arm=…`。
- 量測（host、模擬頭盔，h2_c5）：採用 `GEngine+0x9A0+0x78+0x168 @+0x1F8`；相機掃過石牆時角色位置不動、反推中心偏 215 cm、臂長縮到 57 cm；遊戲 pitch ±60°、頭 yaw ±30°、點頭 −25°／+20° 全程中心固定。