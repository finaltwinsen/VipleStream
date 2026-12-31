# VipleStream 2.0 VR 協定擴充

> 狀態：**設計定稿（2026-09-23）**；**M1a 協定骨架已實作（2026-09-26）**，實作定案見 §4.9。架構背景見 [`vr_architecture.md`](vr_architecture.md)。
> 所有擴充都在雙方明確協商後才啟用，vanilla Moonlight／Sunshine 與舊版 VipleStream 的行為不變。

**路徑縮寫（repo 相對路徑）**
- `Q/` = `moonlight-qt/moonlight-common-c/moonlight-common-c/src/`
- `A/` = `moonlight-android/app/src/main/jni/moonlight-core/moonlight-common-c/src/`
- `S3/` = `Sunshine/third-party/moonlight-common-c/src/`
- `SS/` = `Sunshine/src/`
- `SW/` = `Sunshine/src/platform/windows/`
- `MQ/` = `moonlight-qt/app/`
- `MQS/` = `moonlight-qt/scripts/`（已進 git）
- 「本機」＝不進 git 的檔案：`build_*.cmd`、`build-tools\`、`CLAUDE.md`（`.gitignore:40-47,172`）

標「（新增）」的是新檔案，其餘路徑都確認過存在。

---

## 協定擴充

### 4.1 新增項目總表（這就是全部）

| 類別 | 新增 | 不做的事 |
|---|---|---|
| HTTP | `/serverinfo` 加 **2 個元素**：`<VipleStreamVR>`、`<VipleStreamVRProto>1`；`/launch` 加 `vr*` 參數；launch 回應加 `<VipleStreamVRSession>`；`/applist?vr=1` | 不擴充 RTSP、SDP |
| Control ptype | 0x5506 TRACKING（C→S）、0x5507 VR_C2S（TLV）、0x5508 VR_S2C（TLV）；0x5509–0x550F 保留 | 不進 IDX 表 |
| ENet | ch 0x07 `CTRL_CHANNEL_VR` | 不走 `IDX_INPUT_DATA` |
| QUIC | 沿用 flow 0x04 | 不新增 flow |
| 視訊 | 0x81 的 24 B header，只在 VR session 送 | 不用 SEI |

### 4.2 能力協商

1. **`/serverinfo`**：`<VipleStreamVR>` 是 bitmask。b0 PROTO_V1、b1 PCVR（只有 Windows）、b2 HAPTICS、b3 GAZE_UPLINK、b4 QP_FOVEATION、b5 RECOVERY_INTRA（encoder 支援 IR）、b7 GAZE_FOVEA (0x80)。
   b8 MIC (0x100)、b9 HOTSPOT_FLAT (0x200，平面場次也收 C2S `HOTSPOT_INFO`)、b10 FLAT_ML (0x400，平面場次的多連線，見下)、
   b11 HOTSPOT_STATUS (0x800，§HOTSPOT-ADAPT：會回報熱點加入狀態 S2C `HOTSPOT_STATUS`、收 C2S `HOTSPOT_STATE`；每個平台都宣告，見 §4.5.1)。
   b12 FLAT_FRUC_SRV (0x1000，平面串流的主機協力補幀)、b13 VR_AV1 (0x2000，VR 場次收 AV1；2.0.417 的 client 也認得)、
   b14 VR_AV1_HOLD (0x4000，§VR-AV1-DEFAULT 2.1.28：意思同 b13，只有丟幀後會停送到關鍵幀的 client 認得；主機預設只宣告這一位，
   `vr_av1 = enabled` 時 b13、b14 都宣告，client 看到任一位就可以送 AV1)。
   下一個空位是 b15 (0x8000)；配新位元以 `VipleVr.h` 的 `VIPLE_VR_SERVER_CAP_*` 為準。
   **§FLAT-ML（2026-11-18）平面（2D）場次的多連線**：client 在「不是 VR、host 有 0x400、這一場連的 host 位址是 IPv4
   而且和這台裝置的某張網卡同網段（2026-11-20 起不再看位址是不是私有網段）、不是經 VPN、而且這台有第二條路
   （兩張以上的網卡和 host 同網段，或是有串流轉接器熱點的頭盔）或這一場不會走 MP-QUIC（§FLAT-REPAIR：單一連線也要求，
   補包掛在 hub 上）」時在 `/launch`／`/resume` 帶 `&flatMl=1`；server 接受
   （`vr_multilink` 沒關、請求沒有 `vr=1`；同時帶 `&flatMlOne=1` 時影像一次只走一條，2.1.310 起，舊 server 忽略）就在回應加根元素 `<VipleStreamFlatMl>1</VipleStreamFlatMl>`。client 看到才設
   `StreamConfig.flatMultilink`：這一場不走 QUIC，影像與音訊走 RTP/UDP，多連線 hub 與 VR 相同（`LINK_HELLO`／`LINK_READY`／
   `LINK_ADDRS`、PING/PONG、熱加入、`auto` 探測），但 VR 的補包（`F_REPAIR`）不協商（§FLAT-REPAIR 2026-11-20 起
   平面場次的補包另由 `VIPLE_VR_LINK_F_REPAIR_FLAT` 協商，連線上的控制訊息只載 NACK／REPAIR_GONE，定義見 `VipleVr.h`）。
   0x5507 在平面場次只認 `HOTSPOT_INFO`、`HOTSPOT_STATE`（§HOTSPOT-ADAPT）與 `LINK_HELLO`（client 的 `LiSendVrMessage()` 也只放行
   這三種，而且必須 reliable）；0x5508 的 `HOTSPOT_STATUS` 由 common-c 自己記下（VR 與平面場次都認），其餘只交給多連線。舊 client 不送 `flatMl`、舊 server 不回元素，
   兩種組合都和以前一樣。
   **§CTRL-TAKEOVER（2026-11-18）**：多連線的場次（VR 或平面）裡，連線識別碼（connect data）相同的新 ENet 連線可以直接接手
   還沒逾時的舊控制連線（client 換路重連時不必等 host 的 ENet 逾時）。
2. **`/launch`**：`&vr=1&vrEye=WxH&vrHz=N&vrPeriodNs=<平均週期>&vrFov=<8 個 tan×10000，逗號分隔>&vrIpd=<mm×100>&vrEyeToHead=<14 個逗號分隔整數：每眼 pos mm×100 ×3、quat×10000 ×4>&vrCaps=<hex>&vrCodecs=<mask>&vrCtrl=touch|index&vrOverscan=<deg×10>&vrForce=0|1`。
   選填 `&vrFovea=<101–250>`（§VR-FOVEA，2026-10-08）：注視點編碼，正前方的像素密度是均勻取樣的幾 %；不帶或 100＝關。
   server 接受而且是真的 driver（`mode=pcvr`）時，在 `<VipleStreamVRSession>` 尾端加 `;fovea=<同一個值>`，client 看到才還原；
   `/resume` 回的是進行中那次編排的值。映射式：每軸以 tangent 0 為中心、每一側各自正規化，`t = a·e + (1−a)·e³`，`a = 100/值`。
   **§VR-FOVEA-TILES（2026-11-10）：每眼兩塊影像**。client 在 `vrCaps` 帶 `0x80`（`VIPLE_VR_CLIENT_CAP_FOVEA_TILES`）、
   有帶 `vrFovea`、server 的 `vr_fovea_tiles` 不是 `disabled`、而且每眼算圖尺寸 ≥ 1.25 倍的 `vrEye` 時，server 不做幾何變形，
   改回 `;foveaTiles=<tw>x<th>;foveaRender=<rw>x<rh>`（這時不回 `fovea=`、`foveaInset=`），`packed` 是 `(2·tw)x(2·th)`：
   上排左、右眼的全視野（整張算圖影像縮到 `tw×th`），下排左、右眼的注視點（每眼 `rw×rh` 的算圖影像裡 `tw×th` 的原生裁切）。
   每一幀一律用 0x82 幀標頭（不論有沒有協商眼動），那四個 u16 改放注視點那塊左上角在算圖影像裡的像素座標
   （左眼 x、y、右眼 x、y），裁切範圍＝`[x/rw, (x+tw)/rw] × [y/rh, (y+th)/rh]`（y 由上往下）。有協商眼動時位置跟著視線
   （偏離超過死區才移、一次移到位），否則固定在正前方。`tw`、`th` 是 32 的倍數，檔位 `small`＝13/18、`medium`＝5/6、
   `large`＝1 倍的 `vrEye`。選填 `&vrFoveaTiles=<0–3>`：client 選的大小（1 small、2 medium、3 large＝設定頁的小／中／大，
   2.0.122 起注視點開著就會帶；0＝這一場不分塊，dev 用），沒帶照 server 的 `vr_fovea_tiles`。server 設成 `disabled` 時
   不論 client 帶什麼都不分塊。
   **§VR-DUAL-TILES（2026-12-07）：一卡一眼＋分塊**。client 另帶 `0x100`（`VIPLE_VR_CLIENT_CAP_DUAL_TILES`，要和 `0x80` 一起）時，
   Linux server 協商出 `dual=1` 也照上面的條件分塊：每張卡編自己那一眼的一欄（`tw×(2·th)`，上全視野、下注視點），
   兩段照 `VIPLE_VR_DUAL_*` 的格式接在同一幀；client 左眼畫左半、右眼畫右半就拼回上面的 packed。遊戲照 `foveaRender` 算圖。
   沒帶 `0x100` 的 client 拿到 `dual=1` 時沒有注視點（跟以前一樣）。Windows 走 SteamVR 的一卡一眼（開發用）不做。
   **§MV-PKT-1024（2026-12-18）：小封包場次的向量**。client 帶 `0x200`（`VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX`）＝影像 socket 的接收緩衝至少
   `VIPLE_VR_MV_DGRAM_MAX`（1200 B），不論影像封包多小。影像封包＋16（影像加密時再＋32）小於 1200 的場次（VPN、公網的 1024），
   server 只對帶了 `0x200` 的 client 送 T_MV（§VR-FRUC-SRV／§VR-GAME-MV）；沒帶的維持整場不送（§VR-MV-TRUNC）。2.1.29 起的 client 一律帶。
   **§VR-DUAL-MV（2026-12-20）：一卡一眼的協力向量**。client 帶 `0x400`（`VIPLE_VR_CLIENT_CAP_DUAL_MV`）＝`dual=1` 的場次也會用 T_MV 補幀。
   server 看到它才在 `dual=1` 時回 `vrSrvFruc=1`（`vrMvHalf` 照舊），其餘條件不變；沒帶的 client 拿到 `dual=1` 時沒有 `vrSrvFruc`、由頭盔自己估。
   T_MV 的格式、旗標與單顯卡相同：兩眼左右並排一張網格，左半左眼、右半右眼；任一眼沒算出來那一張就不送。停用標記（`0x20`）之後，
   `dual=1` 的 client 改由頭盔自己估（單顯卡照舊只留時間扭曲）。
   **§VR-SINGLE-TILES（2026-12-17）：Linux 單卡**。不是一卡一眼的場次由同一個編碼器把兩眼的四塊排成上面那張 packed；回應欄位、0x82 幀標頭與
   版面都和 Windows 單卡相同，只看 `0x80`，client 不用分辨主機。遊戲照 `foveaRender` 算圖。Linux 不做變形曲線：client 沒帶 `0x80`、
   或算圖不到 1.25 倍的 `vrEye`（`vr_render_scale_pct` 預設 100 時就是這樣）時，回應沒有任何注視點欄位、送整張。
   Windows 走自己 runtime 的單卡（`vr_windows_runtime_path=enabled`）自 2026-12-20 起相同：HEVC 與 AV1 都分塊，不成立時也是送整張、
   不做變形曲線；這種場次也回 `vrSrvFruc=1`（§VR-SINGLE-MV，T_MV 格式與其他單顯卡場次相同，不看 `0x400`）。
   **§VR-DUAL-OFFER（2026-12-09）：AV1 的場次另外提 HEVC 的一卡一眼**。一卡一眼（`dual=1`）只用 HEVC（GTX 16 系列沒有 AV1 編碼器）。
   舊 client 只在 `vrCodecs` 是 HEVC 時帶 `&vrDual=1`。新 client 選了 AV1 時 `vrCodecs` 照舊只帶 AV1、不帶 `vrDual`，另帶選填
   `&vrDualCodecs=<十進位遮罩>`（目前只會是 `2`＝HEVC）：「這些格式也解得了，而且解得了一幀兩張」。舊 server 不認得這個鍵、略過，
   收到的 `vrCodecs`／`vrDual` 跟以前一字不差，一定回 `codec=av1`。新 server 先照 `vrCodecs` 挑（PyroWave、AV1、HEVC、H.264），
   挑到 AV1、而改成 HEVC 這一場就會一卡一眼時改回 `codec=hevc;dual=1`（`/resume` 接回一卡一眼的那一場也一樣）；不會一卡一眼就照舊
   `codec=av1`。不認得的位元略過（不回 400）。
   **§VR-AV1-DEFAULT（2026-12-17，2.1.28）**：`vrDualCodecs` 也是「AV1 這次不能用」的退路。client 照較早的 `/serverinfo` 選了 AV1、
   server 這次卻給不了（換了編碼卡、AV1 探測失敗、AV1 剛被關掉）時，有 HEVC 就回 `codec=hevc`（會不會 `dual=1` 照一般規則判斷），
   不回 400；client 沒帶 `vrDualCodecs`、或 server 也沒有 HEVC 時才照舊 400 `CODEC_LIMIT`（2.1.27 以前的 server 一律 400）。
   使用者在 client 強制 AV1 時平常不帶 `vrDualCodecs`；雙顯卡 VR 加速選「啟用」時照樣帶（雙顯卡只能用 HEVC，「啟用」優先）。
   client 看到回應的 `codec` 不是 `vrCodecs` 裡的、而是 `vrDualCodecs` 提的 HEVC 時，在 RTSP 之前把格式換成 HEVC
   （`moonlight-qt/app/streaming/vr/vrcodecoffer.h`、`Sunshine/src/vr/vr_codec_offer.h`）。
   `/resume` 沿用進行中那次編排的尺寸；進行中是分塊而 client 沒帶 `0x80` 時回 503 `VR_BUSY`。
   選填 `&vrDispHz=<60–144>`（§VR-PREDICT，2026-10-10）：頭盔的顯示更新率（Hz，整數）。client 只在它和 `vrHz` 不同時才帶，
   也就是半速串流（§VR-HALF-RATE：`vrHz`、`vrPeriodNs` 是 host 的 SteamVR 與串流跑的更新率與週期，頭盔照樣全速顯示）；
   不帶＝和 `vrHz` 相同。範圍同 `vrHz`；超出範圍或比 `vrHz` 低回 400 `VR_BAD_PARAMS`，等於 `vrHz` 視同沒帶。server 只用它
   決定姿態預測時間（`SecondsFromVsyncToPhotons`）的起始值、以及學到的值存在哪一筆——這兩件事看的是頭盔的顯示週期，不是
   加倍之後的 host 週期（`Sunshine/src/vr/vr_predict.h`）。回應沒有對應的欄位，`/resume` 也不會重設（沿用那次編排開始時的值）。
   不帶這個參數的舊 client：起始值的算法和以前一樣——半速時 host 把它當成 60 Hz 的頭盔，偏大十幾到二十幾毫秒（這個行程學過
   120 Hz 的值時由它換算、約多 20 ms；沒學過時是 host 週期＋30 ms、約多 16 ms），要靠串流中的調整收回來。另外那一場學到的值
   會存成「60 Hz 頭盔」的那一筆：同一個 server 行程之後開全速、而全速的值還沒學過時，起始值由它換算、會偏小約 11 ms，
   約 20 秒才追回來。`/resume` 帶的值和進行中的編排不同時沿用進行中的（log 一行）。舊 server 會略過不認得的 key。
   選填 `&vrDev=<十進位遮罩>`（§VR-DEV-NOLEARN，2026-12-19）：這一場開了哪些開發用的姿態／時序替代（`0x01` `--vr-emulate`、
   `0x02` `--vr-synthetic-hmd`、`0x04` `--vr-puppet`、`0x08` `--vr-synthetic-hands`、`0x10` `--vr-synthetic-toss`、
   `0x20` `--vr-synthetic-menu-at`、`0x40` `--vr-synthetic-uplink-gap`、`0x80` `--vr-test-jitter`、
   `0x100` `--vr-synthetic-uplink-replay`）。一般場次是 0、不帶。
   不是 0 時 server 照常用既有的學到值當姿態預測時間的起點、場次內照常調整，但不寫回（SteamVR 路徑的 `SecondsFromVsyncToPhotons`
   與「採不採用中途改值」的判斷、runtime 路徑的時間提前量），log 一行 `[VIPLE-VR-DEV-NOLEARN]`。看不懂的值不回 400，
   當成不明的開發旗標；不認得的位元照收。回應沒有對應的欄位。舊 server 略過這個 key（照舊學）；舊 client 不帶＝一般場次。
   位元定義在 `Sunshine/src/vr/vr_dev_session.h` 與 `moonlight-qt/app/streaming/vr/vrdevsession.h`，兩邊要一起改。
   選填 &vrPlayArea=<寬mm>x<深mm>（§VR-PLAYAREA，2026-10-30）：頭盔真實遊玩區矩形大小（寬深 500～20000 mm，即 0.5～20 m）。
   client 在選到 STAGE 參考空間且 xrGetReferenceSpaceBoundsRect 成功時送出；不帶、格式錯誤或超出範圍時 server 不讓 launch 失敗，
   退回預設值 10000x10000 mm（10 m × 10 m）並記一行警告。
   選填 &vrSeated=<x_mm>,<y_mm>,<z_mm>,<yaw 毫度>（§VR-PLAYAREA，2026-10-30）：頭盔坐姿零點位置（pos 各分量 ±20000 mm、高度 y 0～3000 mm）
   與繞 +Y 軸偏航角（yaw ±180000 毫度，即 ±180°）。client 在送 /launch 當下能取得有效頭部姿態（VIEW space）時送出；不帶、格式錯誤或
   超出範圍時 server 不讓 launch 失敗，退回預設值 (0, 1200, 0) mm、yaw 0 並記一行警告。
   兩者皆成功解析時 server 記錄 [VIPLE-VR-PLAYAREA] area=<w>x<d>mm seated=<x>,<y>,<z>mm yaw=<deg>。
   - 全部是十進位定點數，不用 base64。
   - 要有 round-trip 單元測試；server 解碼失敗就回非 200。
   - `vrCaps`：b0 RECOVERY_INTRA、b1 TRACK_THREAD、b2 GAZE、b3 SKELETON、b4 MULTILINK (0x10)、b5 GAZE_FOVEA (0x20)。
   - 送這些參數之前，XrContext 必須已經 running。
3. **launch 回應**：`<VipleStreamVRSession>` 內容包括 proto、打包尺寸、Hz、codec、layout=sbs、overscan、`recovery=intra|idr`、`irFrames=N`、`transport=rtp`、`universeId`、sessionGuid。
   - server 做不到時回非 200，附明確錯誤碼：`VR_BUSY`、`VR_TRANSPORT_UNSUPPORTED`、`VR_CODEC_LIMIT`、`VRLINK_ACTIVE`。
   - client 只有收到這個元素時才設 `vrFlags`。

### 4.3 Tracking 上行：0x5506（232 B，加 V2 header 共 236 B，上限 251 B）

```
u8 ver=1 | u8 flags(b0 hmd,b1 L,b2 R,b3 gaze,b4 presence,b5 phaseSample) | u16 spaceEpoch       = 4
u32 sampleId | u64 sampleTimeNs(client 時鐘) | u32 predictNs(target − sample)                   = 16
pose×3（HMD、L、R）：f32 pos[3], f32 rot[4], f32 linVel[3], f32 angVel[3]                        = 156
input×2：u32 buttons, u32 touches, u32 pressCtr(16 鍵 × 2 bit), u16 trigger, u16 grip,
         i16 sx, i16 sy, u8 battery, u8 flags(b0 active,b1 focused), u8 profile, u8 rsv           = 48
gaze：f16 yaw, f16 pitch, u8 conf, u8 flags, u16 sampleAgeMs                                    = 8
```

- **input.profile（M4a 收尾，原 u16 rsv 的低位元組）**：client 目前的 OpenXR interaction profile
  （`VIPLE_VR_CTRL_PROFILE_*`：0 未知、1 Touch、2 Index、3 Frame、4 其他）。server 原樣 memcpy 進 IPC
  `vripc_ctrl_input_t.profile`（同位移，不 bump ABI），driver 依此選控制器 render model。舊 client 送 0，driver
  維持 Touch 外觀。
- **IPC ABI 版本（§VR-PLAYAREA，2026-10-30）**：ripc_session_config_t 尾端加入 play_area_m[2]、seated_pos_m[3] 與 seated_yaw_rad（補齊 512 B，VRIPC_ABI_VERSION 升至 2）。

- **頻率**：2×顯示 Hz。b5 相位對齊取樣從 GA **提前到 rc**：每幀依 latch 回授多送 1 個樣本。
- **通道**：ch 0x07 UNSEQUENCED，沿用 C5 的 fallback。
- **ENet throttle**：抽成 helper `configureCtrlThrottle(peer)`，參數 `(5000, 2, 0)`。**首次連線（`:2477-2480` 之後）和 §Q-ENET-RECONNECT（`:1756` 之後）都在 `enetMutex` 內呼叫**。原本只在 VR session 生效，v2.1.196 起連 Sunshine 系列 host 的平面場次也套用（§REVIEW-1224 P5-1）。
- **server handler**：
  - 檢查 size、version、seq，套用時鐘對映，寫 seqlock，SetEvent；
  - 沒有協商 VR 的 session 一律丟棄；
  - 每 10 秒輸出 `[VIPLE-VR-POSE-RX]`。

### 4.4 每幀 metadata：0x81 header（24 B，`static_assert == 24`）

| byte | 欄位 |
|---|---|
| 0 | `0x81` |
| 1–2 | frame_processing_latency |
| 3 | frameType |
| 4–5 | lastPayloadLen（用 24 B 計算） |
| 6 | vrFlags：b0 poseValid、b1 echoMatched、b2 poseFallback、b3 repeated、b4 posRelative、**b5 derivedPose**（原本的 SBS 旗標移除，因為 layout 已經協商過）、b6 foveated（GA）、**b7 refreshDone** |
| 7 | layoutEpoch（涵蓋 recenter、overscan、foveation、**eyeToHead**） |
| 8–11 | echoSampleId |
| 12–17 | render orientation（client 空間），smallest-three 48 bit |
| 18–23 | render position 3×i16，單位 0.1 mm；超出範圍時設 posRelative |

- **client**：`Q/VideoDepacketizer.c:1002-1013` 在 `VrFlags != 0` 時解析；`DECODE_UNIT` 尾端加 `vrMeta` 和 `frameNumber` 的對應。
- **相容**：vanilla 和舊版 client 永遠不會協商 VR，所以看不到這個 header。

### 4.4.1 每幀眼動注視點 metadata：0x82 header（32 B，VIPLE_VR_FRAME_HEADER_GAZE，`static_assert == 32`）

當雙方成功協商眼動注視點（server cap 0x80、client cap 0x20 且 server 配置 `vr_gaze_fovea=true`、回應帶 `;gazeFovea=1`）時，server 逐幀發送 0x82 標頭。

| byte | 欄位 |
|---|---|
| 0 | `0x82`（VIPLE_VR_FRAME_HEADER_TYPE_GAZE） |
| 1–23 | 與 0x81 header 逐位元組相同（lastPayloadLen 改以 32 B 計算；vrFlags 一定含 `VIPLE_VR_FF_FOVEATED 0x40`） |
| 24–25 | foveaCxL（u16，左眼中心 X，0–65535 對應正規化 0–1） |
| 26–27 | foveaCyL（u16，左眼中心 Y，0–65535 對應正規化 0–1，y 由上緣算） |
| 28–29 | foveaCxR（u16，右眼中心 X，0–65535 對應正規化 0–1） |
| 30–31 | foveaCyR（u16，右眼中心 Y，0–65535 對應正規化 0–1，y 由上緣算） |

- **client**：`VideoDepacketizer.c` 0x82 分支解包並正規化填入 `VIPLE_VR_FRAME_META.foveated` 與 `foveaCentre[2][2]`。
- **相容**：未協商成功之 client 永遠只會收到 0x81（24 B）。

### 4.5 VR_C2S（0x5507）與 VR_S2C（0x5508）：TLV 容器

- **格式**：`u8 subtype, u8 len, payload[len]`，總長 ≤ 251 B，不認得的 subtype 依 len 跳過。
- **編號以 `VipleVr.h` 的 `VIPLE_VR_C2S_*`／`VIPLE_VR_S2C_*` 為準**，本表可能落後；配新編號前先看標頭。2026-12-05 時
  C→S 用到 0x11（下一個空號 0x12；0x7F 是舊保留值），S→C 用到 0x0E（下一個空號 0x0F；0x0D 是 `RSCALE`）。

| ptype | subtype | 內容 | 通道 |
|---|---|---|---|
| 0x5507 C→S | 01 CONFIG | IPD、eyeToHead、FoV、Hz、renderScale | reliable |
| | 02 RECENTER | 新 spaceEpoch | reliable |
| | 03 PRESENCE、04 CONTROLLER_STATE | — | reliable |
| | 05 REFRESH_CHANGED | u16 Hz，觸發重開 session | reliable |
| | 06 CLIENT_TIMING | 1 Hz 統計（M4a R3 定義 32 B；§VR-PREDICT 2026-10-03 尾端加 4 B＝36 B，舊 server 只讀前 32 B；§VR-BUFFER-REFILL 2026-10-29 再加 8 B＝44 B，舊 server 只讀前 36 B）：`{framesPresented u32, xrMissed u32, metaMiss u32（三者累計）, displayPeriodNs u32, decodeP50Us u16, decodeP95Us u16, renderP50Us u16, renderP95Us u16, slackP50Us i16, slackP05Us i16, mtpP50_100us u16, mtpP95_100us u16, poseLagP50_100us i16（遊戲算繪姿態相對實際顯示的時間差，正＝落後、負＝超前；樣本不足＝0x7FFF）, poseLagCount u16, bufLag1Total u32, bufLag0Total u32（§VR-BUFFER 開著時累計顯示「最新的前一張」／「最新那張」的次數，沒開＝0；server 看相鄰兩則的差，緩衝連續 2 秒九成以上空著就用 burst 把相位提前一整格，見 `vr_buffer_refill`）}` | ch 0x07 unseq |
| | 07 FRAME_FEEDBACK | §ABR-ADAPT（2026-11-03）：收包報告，有新收齊的幀才送、最快 100 ms 一則（超過 18 筆拆多則）。`{hdr: baseFrame u32, baseTimeUs u32（第一筆「最後一個封包到達」的 client 單調時鐘 µs 低 32 位元）, count u8, flags u8（bit0＝這段期間有放棄的幀）, droppedFrames u16} + count × {frameDelta u16, spreadUs u16（第一到最後一個封包的時間差，夾 65535）, lastArrOffUs u32（相對 baseTimeUs）, bytes u32（收到的 RTP payload，含 FEC、不含重複）}`，12＋12×n B（n ≤ 18）。server 對照自己記的每幀送完時間算單向延遲趨勢（相對值）與收／送速率（都只算 payload），餵 VR 碼率控制器。server 同意 §VR-LINK-CTRL 時和 LATCH 一樣走連線；舊 server 依 len 略過 | ch 0x07 unseq |
| | **08 LATCH** | 10 Hz：`{frameId u32, slackUs i32, displayPeriodNs u32, hostFrame u32}`（hostFrame 2026-12-20 起，§VR-LATCH-ONTIME：slack 量的那張影像的 0x81 幀號，0＝不知道；舊 client 只送前 12 B） | ch 0x07 unseq |
| | **09 LOSS** | `{firstLost u32, lastLost u32, reason u8}`，送 2 次 | ch 0x07 unseq |
| | **0A LINK_HELLO** | 連線宣告（§VR-MULTILINK，見 §7） | reliable |
| | **0B NACK** | 補包請求（§VR-LINK-REPAIR，走連線 DATA，見 §7） | 連線 DATA |
| | **0C HOTSPOT_INFO** | §VR-HOTSPOT-AUTO（2026-10-30，102 B）：頭盔熱點憑證與頻段資訊。`{version u8, authType u8, band u8, channel u8, ssidLen u8, keyLen u8, ssid[32] u8, key[64] u8}`。底層經由已加密的 ENet reliable 控制通道（AES-GCM）傳輸；舊 server 依 TLV len 自動忽略。§HOTSPOT-ADAPT（2026-11-20）：`version` 送 2 表示 client 認得 S2C `HOTSPOT_STATUS`（欄位與長度不變，server 有 0x800 才送 2），見 §4.5.1。 | reliable |
| | 7F | 保留：麥克風 | — |
| 0x5508 S→C | 01 HAPTIC | 28 B（舊版 20 B）：`{device u8, reserved[3] u8, durationUs u32, frequencyHz f32, amplitude f32, eventId u32, timestampNs u64}`（§VR-HAPTIC-REDUNDANT 2026-10-31；`timestampNs` 為 client 單調時鐘 ns，0＝未提供）。client 依 `eventId` 分左右手去重，若 `timestampNs != 0` 且時差超過 `durationUs + 10 ms` 則過期丟棄；server 採 0/8/20 ms 三次冗餘發送，multilink 啟用時鏡像至每條活連線 | ch 0x07 unseq |
| | 02 STATE | `{state, code, progress}`：編排進度、HMD 就緒、safe mode、`VRLINK_ACTIVE`、`ABI_MISMATCH_RESTART_STEAMVR` | reliable |
| | 03 STATS | 1 Hz 統計，含 `clkOffsetJitter`、`staleCount`；§VR-HUD（2026-12-17，2.1.28）尾端加 16 B＝56 B：`{renderW u16, renderH u16, targetKbps u32, qpX10 u16, splitPermille u16（0xFFFF＝不知道）, gpuState u8, gpuReason u8, foveaState u8, statusFlags u8}`，給頭盔的「串流狀態」面板（列舉見 `VipleVr.h` 的 `VIPLE_VR_GPU_*`、`VIPLE_VR_FOVEA_*`、`VIPLE_VR_STATUS_F_*`）。舊 server 送 40 B，client 依 len 判斷 | ch 0x07 unseq |
| | 04 CONFIG_ACK、05 LAYOUT | epoch 對應的 FoV、overscan、foveation、**eyeToHead** | reliable |
| | **06 REFRESH_START** | `{startFrame u32, frameCnt u8, reason u8}`，送 2 次 | ch 0x07 unseq |
| | 0A NOTICE | §VR-PADMODE（2026-11-04）：`{code u8}`，頭盔短暫顯示提示（1＝這款遊戲不使用 VR 手把、已切 Xbox 手把模式；2／3＝手動開／關；4＝host 沒有 ViGEmBus）。舊 client 依 len 跳過 | reliable |
| 0x5506 C→S | input[0].reserved | §VR-WHEEL（2026-11-05）：左手輸入的保留位元組改放方向盤設定：`0x80`＝方向盤模式開、低 7 bit＝轉向總角度／10（0＝預設 180°）。client 的設定頁與快捷鍵（兩支搖桿同時按住 1.5 秒）決定；server 在 Xbox 手把模式時用兩手位置算角度取代左搖桿 X，兩支搖桿同時按下時不送 LS／RS。舊 client 送 0，舊 server 不讀 | 隨 tracking |
| 0x5507 C→S | 0D MIC | §VR-MIC（2026-11-05）：`{seq u16 LE, Opus 封包}`，48 kHz 單聲道、每 20 ms 一則、in-band FEC。server 宣告 `VIPLE_VR_SERVER_CAP_MIC 0x100` 才送；server 寫進 Steam Streaming Microphone，找不到就回 NOTICE 5 | ch 0x07 unseq |
| 0x5507 C→S | 0E RATE | §VR-RATE-AUTO（2026-11-08）：`{div u8, reason u8, seq u16}`，要求串流中途改「每 div 張送一張」（1＝全速、2＝半速；reason 1＝自動降、2＝自動升、3＝手動）。SteamVR 與遊戲照協商的更新率跑，host 只跳過編碼；串流率／div < 45 Hz 或不是 PCVR 時拒絕。舊 host 不認得就不回，client 重送 3 次後放棄、維持全速 | reliable |
| 0x5508 S→C | 0B RATE | §VR-RATE-AUTO：`{div u8, accepted u8, seq u16, firstFrame u32}`，host 已套用（accepted＝1，從幀號 firstFrame 起照新分頻送）或拒絕（div＝原本的值）。client 收到就換分頻：等待閘門、補包等待上限（半速時 14 ms）、緩衝（半速時少一格） | reliable |
| 0x5507 C→S | 11 HZ | §VR-RATE-HZ（2026-12-05，8 B，`VIPLE_VR_TLV_HZ`）：`{hzX10 u16, reason u8, reserved u8, seq u16, reserved2 u16}`，頭盔的面板更新率換了、要 host 的 SteamVR 與串流跟上（例：144 → 90 Hz；reason 0＝只查詢、1＝畫質不足自動降、2＝自動升、3＝面板被使用者或系統換了、4＝換不成退回、5＝重複格太多自動降）。和 0E RATE（分頻：host 照原本的頻率算圖、只送其中幾張）互相獨立。host 只接受 60 Hz 以上、不高於 `/launch` 協商值的更新率，而且要是 PCVR 場次、SteamVR driver（或 host 自己的 OpenXR runtime，§VR-RT-PACE）支援中途換；舊 host 不認得就不回，client 重送 3 次後這一場停用，維持原本的更新率與半速行為 | reliable |
| 0x5508 S→C | 0E HZ | §VR-RATE-HZ（20 B，`VIPLE_VR_TLV_HZ_STATUS`）：`{hzX10 u16, seq u16, result u8, flags u8, codec u8, div u8, qpX10 u16, reserved u16, targetKbps u32, firstFrame u32}`。result 1＝已套用（或查詢的回覆；從幀號 firstFrame 起是新的更新率）、2＝拒絕（hzX10 是 host 現在的值）、0＝每秒一則的狀態（編碼器平均 QP 與碼率目標，client 拿它判斷要不要降一階）；flags b0＝這一場可以中途換更新率，b1（`VIPLE_VR_HZ_F_MV_LIVE`，§VR-MODES 2026-12-05）＝協力向量的時間預算照目前的更新率算（沒有它的 host，client 不用「降面板＋補幀」的模式；舊 client 不看這個 bit），b2（`VIPLE_VR_HZ_F_RUNTIME`，§VR-RT-PACE 2026-12-20）＝這一場走 host 自己的 OpenXR runtime、不是 SteamVR driver：一幀兩張影像的場次 client 要 b0 與 b2 都有才換（更早的 host 在開發用的 SteamVR 雙影像也會給 b0）；有 b2 沒有 b0＝遊戲還沒接上 runtime，之後的每秒狀態可能補上 b0。只對送過 0x11 的 client 送，舊 client 收不到 | 回覆 reliable；狀態 ch 0x07 unseq |
| 0x5507 C→S | 0F NET_SWITCH | §VR-NETSEL-HOLD：頭盔要切網路了（`VIPLE_VR_TLV_NET_SWITCH`，欄位見 `VipleVr.h`）；另在每條連線上各送一份 | reliable |
| 0x5507 C→S | 10 HOTSPOT_STATE | §HOTSPOT-ADAPT（2026-11-20，2 B）：`{version u8 = 1, state u8}`，state 0 CLOSED／1 QUERY。server 有 `0x800` 才送；VR 與平面場次都收。見 §4.5.1 | reliable |
| 0x5508 S→C | 0C HOTSPOT_STATUS | §HOTSPOT-ADAPT（2026-11-20，12 B）：host 這一端加入頭盔熱點的狀態。只對送過 version ≥ 2 的 `HOTSPOT_INFO` 或送過 `HOTSPOT_STATE` 的場次送；VR 與平面場次都送。見 §4.5.1 | reliable |

#### 4.5.1 §HOTSPOT-ADAPT：熱點加入狀態回報（2026-11-20）

定義在 `VipleVr.h`（`VIPLE_VR_TLV_HOTSPOT_STATUS`、`VIPLE_VR_TLV_HOTSPOT_STATE`、`VIPLE_VR_HS_*`、`VIPLE_VR_HOTSPOT_STATE_*`，
三份拷貝逐位元組相同，各有 `static_assert` 釘住大小）。下面是線上格式的摘要，數值有出入時以標頭為準。
三則訊息都不含 BSSID、介面名稱；`HOTSPOT_STATUS`／`HOTSPOT_STATE` 也不含 SSID 與金鑰。

**協商**

| 誰 | 怎麼表示 | 意思 |
|---|---|---|
| server | `<VipleStreamVR>` 的 b11 `HOTSPOT_STATUS` (0x800) | 會送 S2C `HOTSPOT_STATUS`、認得 C2S `HOTSPOT_STATE` |
| client | C2S `HOTSPOT_INFO.version` ＝ 2（`VIPLE_VR_HOTSPOT_VERSION_2`） | 認得 S2C `HOTSPOT_STATUS`。**version 2 的欄位與長度和 version 1 完全相同**（102 B），只多這個語意；server 有 0x800 時 client 才送 2 |
| client | 送過任何一則 C2S `HOTSPOT_STATE` | 同上（不開熱點、只送 QUERY／CLOSED 的場次沒有 `HOTSPOT_INFO` 可以帶 version） |

**C→S `0x5507/10 HOTSPOT_STATE`（2 B，reliable，走 ENet 控制通道）**

| 位移 | 欄位 | 內容 |
|---|---|---|
| 0 | `version` u8 | 1 |
| 1 | `state` u8 | `0 CLOSED`：頭盔的熱點關了或這一場不開，請停手（server 丟掉還沒處理的熱點資訊、停止重試與看門狗、這一輪不再回報；連線設定檔留著）。`1 QUERY`：熱點沒開，只問 host 現在有沒有辦法連（server 不建設定檔、不連線，只回 `READY` 或靜態原因） |

server 以 TLV 的 `len ≥ 2` 接受，只讀前 2 B（之後加欄位要往後加）。server 一律以最後收到的一則（`HOTSPOT_INFO` 或這一則）為準：
`HOTSPOT_INFO` 與 `QUERY` 各開始新的一輪（清掉 CLOSED）。

**S→C `0x5508/0C HOTSPOT_STATUS`（12 B，reliable，走 ENet 控制通道；多位元組欄位 little-endian）**

| 位移 | 欄位 | 內容 |
|---|---|---|
| 0 | `version` u8 | 1 |
| 1 | `state` u8 | `VIPLE_VR_HS_*`，見下表 |
| 2 | `flags` u8 | `0x01 SEEN`（有證據看得到熱點：連線走到關聯階段之後才失敗）、`0x02 RIVAL`（別的程式在連，server 退讓中）、`0x04 RESTARTED`（這一輪重啟過網卡） |
| 3 | `attempts` u8 | 這一輪 server 自己發起的連線次數（飽和在 255） |
| 4 | `restarts` u8 | 這一輪重啟網卡的次數 |
| 5 | `reserved` u8 | 0 |
| 6 | `elapsedDs` u16 LE | 收到熱點資訊到現在，0.1 秒為單位（飽和） |
| 8 | `wlanReason` u32 LE | 最後一次失敗的 `WLAN_REASON_CODE` 原值，只給 log 用；0＝沒有 |

| `state` | 值 | 意思 | 類別 |
|---|---|---|---|
| `UNSUPPORTED` | 1 | 這個平台不會連（Windows 以外的 server 一律回這個） | 靜態 |
| `DISABLED` | 2 | `vr_hotspot_autoconnect` 關掉（server 不主動連；host 上別的程式仍可能自己連） | 靜態 |
| `REMOTE` | 3 | 這一場經 Tailscale，不連 | 不記失敗 |
| `NO_ADAPTER` | 4 | 沒有 wlanapi、沒有閒著的無線介面、設定檔建不起來、網卡被拔掉 | 靜態 |
| `READY` | 5 | 只回答 `QUERY`：有閒著的無線介面 | — |
| `TRYING` | 6 | 正在連（含退讓給別的程式） | 進行中 |
| `JOINED` | 7 | 這張介面連上了這個 SSID | 進行中（不等於多連線已確認） |
| `UNREACHABLE` | 8 | 判定連不到（不在範圍內） | 判定 |
| `FAILED` | 9 | 看得到但連不上 | 判定 |
| `LEFT` | 10 | 連上過、現在斷了，看門狗在處理 | 進行中 |
| `GAVE_UP` | 11 | 重啟次數用完還是沒連回來 | — |

- **什麼時候送**：這一輪的狀態、旗標或次數改變時送一則，之後每 5 秒重送同一則直到再變（server 約每 200 ms 檢查一次）。
  收到 `CLOSED` 之後這一輪不再送。`DISABLED`／`REMOTE`／`UNSUPPORTED` 在收到 `HOTSPOT_INFO`／`QUERY` 當下就能決定，
  其餘要等平台那一端（挑介面、建設定檔、連線）有結果。
- **client 接收**：common-c 在控制接收執行緒認這一則（VR 與平面場次都認；TLV 的 `len ≥ 12` 才收，只讀前 12 B），只記下最新一則，
  app 用 `LiGetVrHotspotStatus(&status, &seq)` 輪詢（還沒收到回 -1；`seq` 每收到一則 +1，重送的同一則也算）。
  VR 場次這一則之後仍照常轉給 app 的 `vrMessage` 回呼。
- **client 怎麼用**（`moonlight-qt/app/streaming/framehotspot.h`）：回報只用來提早關熱點、分類失敗與調整等待期限；
  熱點留不留的依據仍是多連線確認（`LiVrLinkOnDedicated()`）。

**新舊相容**

| 組合 | 行為 |
|---|---|
| 新 client＋新 server | client 送 version 2 的 `HOTSPOT_INFO`（或 `HOTSPOT_STATE`）→ server 回報 |
| 新 client＋舊 server（沒有 0x800） | client 送 version 1、**不送** `HOTSPOT_STATE`（舊 server 在 VR 場次會依 len 跳過，但在平面場次會把整則 0x5507 丟掉並記一行警告，所以一定要先看位元）；等待期限用固定值 |
| 舊 client＋新 server | `HOTSPOT_INFO.version` 是 1、沒有 `HOTSPOT_STATE` → server 一則 `HOTSPOT_STATUS` 都不送；`HOTSPOT_INFO` 照舊處理（server 不檢查 version 的上限，`≥ 2` 才算認得回報） |
| 有 0x800 但 client 收不到回報 | client 5 秒內沒有任何一則就退回固定的等待期限 |

- **client 接收（`Q/ControlStream.c`）**：
  - 新增偽 typeIndex `IDX_VIPLE_VR_S2C = 0x100`（不進 packetTypes 表）；
  - `QUEUED_ASYNC_CALLBACK` 的 union 加 `{uint8_t len; uint8_t *buf;}`，payload 另外配置 buffer 複製（最長 251 B）；
  - 改 `needsAsyncCallback()`（`:1220-1228`）和 `queueAsyncCallback` 開頭的 `LC_ASSERT`（`:1236`）；
  - `asyncCallbackThreadFunc` 的 switch（`:1094-1110`）加分支，並在 async thread 釋放 buffer；
  - 分派點在 `:1548-1550`。
  - `vrMessage` 回呼在 Qt 端一律包成 SDL_USEREVENT。

### 4.6 時鐘與 MTP 量測（D10 修訂：不做完整對時，但 server 端做輕量 offset 對映）

- **offset 對映**：見 §3.5。只用來換算 tracking 的目標時間，不當作跨機 timeline。
- **MTP**：`MTP_content = 顯示該幀的 predictedDisplayTime − sampleTime(echoSampleId)`，全部在 client XrTime 內計算。
  - thread 模式用 `convert_timespec_time`；
  - frameloop 模式的時間戳，全部以 predictedDisplayTime 的差分計算。
- **分段**：
  - server 段由 STATS 下發；
  - client 段用 client 時鐘；
  - 網路段用總數減掉其餘各段推估。
- **L̂**：MTP 的 EWMA（α=0.05）。HMD 和控制器分別設上限。
- 每 10 秒輸出 `[VIPLE-VR-MTP10]`。

### 4.7 相容矩陣

| client ↔ server | 結果 | 保證機制 |
|---|---|---|
| 2.0 Frame ↔ vanilla Sunshine 或 1.5.x VipleStream | 沒有 `<VipleStreamVR>` → 只有平面或 XR 桌面模式 | client 閘門 |
| vanilla Moonlight（含 Flathub 版）或 Android ↔ 2.0 server | 一般 session；標準 `/applist` **不含** `vr` 類 app；帶 `IsVr` 的一般 app 照舊以平面啟動；直接 launch `vr` 類 app 會收到明確錯誤 | `/applist?vr=1`、launch 檢查 |
| 1.5.x client ↔ 2.0 server | 同上 | 閘門不看 `isVipleStreamPeer` |
| Android 2.0（common-c 已對齊）↔ 2.0 server | 一般 session，`vrFlags=0` | — |
| 任何 client ↔ 2.0 **Linux** server | b1=0，不會啟用 VR | stub |
| 2.0 ↔ 2.0，主機沒有 SteamVR 或 `vr_pcvr=disabled` | b1=0 | serverinfo |
| VR session 進行中，其他裝置要 launch 或 resume | 503 busy | VR 獨佔 |
| 2.0 ↔ 2.0，PCVR，直連 | 啟用（rc：RTP） | 兩段協商 |
| 2.0 ↔ 2.0，PCVR，**經 relay** | rc：`VR_TRANSPORT_UNSUPPORTED`；GA：啟用（QUIC VR 政策） | `vrlaunchparams` 共用 |
| Windows 2.0 client ↔ 2.0，啟動 `IsVr` app | 警告後可平面啟動 | §2.8 |

### 4.8 三份 common-c 要改的檔案與同步檢查

| 檔案 | Q | A | S3 |
|---|---|---|---|
| （新增）`VipleVr.h`：ptype、**channel**、旗標、tracking struct、0x81 layout、TLV subtype、LOSS 和 REFRESH 結構；**單一定義來源** | ✔ | ✔ | ✔ byte-identical，由 `SS/stream.cpp` include |
| `Limelight.h`：`vrFlags`、`vrMeta`、`vrMessage`、`LiSendVrTracking`、`LiSendVrMessage`（尾端） | ✔ | ✔ | ✘ |
| `Limelight-internal.h`：**`#include "VipleVr.h"`**（不另外定義 `CTRL_CHANNEL_VR`）、`extern int VrFlags` | ✔ | ✔ | ✘ |
| `ControlStream.c`：送出 API、S→C 偽 typeIndex 與 async 修改（§4.5）、runtime 長度檢查（F2）、throttle helper（首次連線與重連）、`connectionDetectedFrameLoss` 的 VR 分支（LOSS） | ✔ | ✔ | — |
| **`VideoDepacketizer.c`**：0x81 VR 欄位；`strictIdrFrameWait` 和 `dropFrameState` 的 VR recovery 分支 | ✔ | ✔ | — |
| `Connection.c`（VrFlags）、`FakeCallbacks.c` | ✔ | ✔ | — |
| `QuicTransport.c`（GA：VR jitter 政策與 buffer 容量） | ✔ | ✔ | — |
| `SdpGenerator.c`、`RtspConnection.c`、`Input.h`、`InputStream.c` | 不改 | 不改 | 不改 |

- **SdpGenerator.c 不改**：server 在 vrProfile 下強制開 IR，不依賴 SDP 的 `intraRefresh`（附錄 A 第 1 項）。
- **同步檢查**：（新增，進 git）`moonlight-qt/moonlight-common-c/check_commonc_sync.ps1`。
  - ① Q 對 A 的 **`src/` 加上 `enet/`** 全部 byte-identical；白名單只有 `PlatformNetIf.h`，以及 F1 評估後列入的 `enet/` 平台檔（寫明理由）；
  - ② Q 對 S3 的指定檔案必須一致；
  - ③ 其他漂移檔只列為警告。
  - 本機 `build_*.cmd` 各加一行呼叫，漂移時 `exit /b 1`。

### 4.9 M1a 實作定案（2026-09-26）

設計稿沒有寫死、實作時才定下來的細節。**線上格式的權威來源是 `Q/VipleVr.h`**（三份 byte-identical）。
本節只做說明；兩者不一致時以 `VipleVr.h` 為準，並回頭修這份文件。

**`<VipleStreamVRSession>` 的格式**：單一元素，內容是 `;` 分隔的 `key=value`，client 用既有的
`getXmlString` 讀出後自己切開（`MQ/streaming/vr/vrlaunchparams.cpp`）。不認得的 key 一律略過，
server 可以往後加欄位。`mode=stub` 表示 M1a 的 stub 回聲（見下），M1b 有 SteamVR driver 之後改為
`mode=pcvr`。

```
<VipleStreamVRSession>proto=1;packed=3456x1728;hz=90;codec=hevc;layout=sbs;overscan=0;recovery=intra;irFrames=8;transport=rtp;universeId=0;session=<guid>;mode=stub</VipleStreamVRSession>
```

**launch 錯誤**：沿用 Sunshine 慣例，放在 XML root 的 `status_code`（非 200）與 `status_message`，
HTTP 狀態本身仍是 200。`status_message` 以錯誤碼開頭，後接 `: 說明`。§4.2 的四個之外，另外定了三個：
- `VR_BAD_PARAMS`：參數解析失敗；
- `VR_DISABLED`：`vr_pcvr=disabled`，或平台不支援；
- `VR_NEEDS_VR_CLIENT`：一般 launch 指到 vr 類 app（M1b）。

server 的檢查順序：relay 路徑、停用、參數解析，這三項在任何副作用之前；之後是 VR 獨佔（在 §M.1
擁有權判斷之前，admin 或 takeover 也不能搶走進行中的 VR session），接著收掉同一 client 的殘留
session（§M01-D）、`session_count()==0`、codec 交集（放在 `probe_encoders` 之後）。VR session 進行中，
**任何**其他 client 的 launch 或 resume，不論有沒有帶 VR，都會拿到 503 `VR_BUSY`。

**`STREAM_CONFIGURATION.vrFlags`（`VIPLE_VR_SF_*`）**：b0 `ENABLED`、b1 `RECOVERY_INTRA`（之後加的位元見各節：
0x04／0x08 多連線、0x10 `REPAIR_RTT`、0x20 `LOSS_HOLD`）。client 只在
收到 `<VipleStreamVRSession>` 時才設（不變式 1）。common-c 在 `LiStartConnection` 把它存成全域
`VrFlags`，`LiStopConnection` 結束時清零。大端平台一律 0。

**TLV payload 大小**（`static_assert` 鎖定）：LOSS 9 B、LATCH 16 B（2026-12-20 前 12 B，server 兩種都收）、REFRESH_START 6 B、STATE 4 B、
HAPTIC 20 B、STATS 56 B（2.1.27 以前 40 B）、CLIENT_TIMING 44 B（舊 client 送 36 B；server 讀姿態欄位時比的是 `offsetof(bufLag1Total)`，不是整個結構）。

**LATCH 與頻率鎖（M4a R3）**：client 在 XR frame thread 記下每張新串流影像第一次被 latch 進 projection layer 的時刻，`slackUs`＝latch 時刻 − 影像就緒時刻，正值＝幀比 latch 早到；就緒時刻是影像 render thread 等到這張影像的 GPU 工作做完的那一刻（`xrvideo.cpp` 的 `tGpuEnd`，在 release swapchain image **之前**取，不是 release 的時刻——release 還要再晚一小段）；`frameId` 是 client 的影像發布序號（legacy 只記錄；v2 用它認出重送的舊值，v3 另外拿它當節拍，見後）；10 Hz 送最近一張。server 以 EMA（α 0.2）平滑 slack，目標＝顯示週期 / 4（夾 1～4 ms），PI 控制（Kp 0.05 ppm/µs、Ki 0.004、積分上限 150）算出週期修正 ppm（legacy 整個夾 ±200；v2／v3 只夾比例項 ±200，加上積分後總和 ±350；正值＝週期變長），pcvr 模式以 `bridge::set_pacing_ppm` 寫 driver pacing（epoch 不變、不重新對齊）；ppm 變化 ≥ 2 或距上次 ≥ 1 s 才更新；超過 2 s 沒 LATCH 每秒減半回到 0。stub 模式只記錄。**§VR-LATCH-ONTIME（2026-12-20）**：LATCH 尾端的 `hostFrame`（共 16 B；v3 說明裡的 12 B 是當時的長度）讓 server 查那張影像有沒有趕上虛擬 vsync 的格線；沒趕上的（只有走自己 runtime 的場次知道）不採用，細節在 `docs/log_tags.md`。**`slackUs` 是取模一個週期的相位**（2026-10-05 Frame 實測確認）：只在新幀第一次被 latch 時量，晚到 δ 的幀會被下一個 latch 接走、量成「週期 − δ」，實際上不會出現負值；沒有新幀時 client 每 100 ms 重送同一個 `frameId` 的舊值。wire 格式不變，server 的 `vr_latch_mode = v2`（§VR-LATCH-V2，2.0.30 起為預設；2026-12-20 §VR-LATCH-CENTER 改相位估計）依此處理：`slackUs` 取模到 0～模數、相位取最近 7 筆的環狀中位數、誤差為相位到目標的最短路徑（±半個模數）再過方向鎖存（同 v3，取代舊的各筆折返再 EMA）、丟掉重複 `frameId` 與 |slack| > 1.5 週期的樣本、輸出飽和時不積分、目標＝模數（host 虛擬 vsync 週期與顯示週期的較小值）× `vr_latch_target_pct`（預設 55%，可設 25～65%）、Kp 0.12、Ki 0.008。v2 另有 `vr_buffer_refill`（§VR-BUFFER-REFILL，2026-10-29，預設 enabled）：CLIENT_TIMING 顯示 client 的緩衝連續 2 秒都有九成以上是空的（顯示的是最新那張），就在下一則新幀的 LATCH 把週期暫時改成「目前輸出 − 4500 ppm」，走「一個串流週期 ÷ 4500 ppm」那麼久（最長 2 s），相位提前一整格、host 多送一張，client 在同一個 latch 收到兩張，緩衝補回來；期間與之後 500 ms 不取樣本、不寫 pacing，誤差的平滑值與積分照舊，補過之後 5 s 內不再補、緩衝沒回來就加倍退避（上限 60 s）。`vr_latch_mode = v3`（§VR-LATCH-V3，2026-10-08；wire 格式同樣不變，LATCH 仍是 12 B，舊 client 也適用）：`slackUs` 先取模到 0～模數，相位＝最近 7 筆的環狀中位數（參考點取到其他樣本的環狀距離總和最小的那一筆），誤差＝相位到目標的最短路徑（±半個模數）；|誤差| 超過 0.35 個模數時鎖住方向、回到 0.15 內才放開（反相點附近不來回翻）；PI 的增益、anti-windup、ppm 上限與 v2 相同。`frameId` 在 v3 另外當節拍用：最近 5 個 LATCH 間隔裡 `frameId` 前進的張數不到協商幀率的七成、或其中一個間隔超過 300 ms（黑幀每 100 ms 一張、host 沒在出幀、LATCH 中斷），就不取樣本、輸出只留積分項；閘門開了先收 5 筆才開始追蹤。重複 `frameId` 與 |slack| > 1.5 個模數的樣本照樣丟棄；重複的 LATCH 仍然記成「前進 0 張」的間隔，所以影像停住、只剩重複的 LATCH 時，兩三則之後閘門關上，同樣把比例項拿掉、只留積分項（閘門還開著時單獨一則重複的只是不當樣本）。超過 2 s 沒 LATCH 只把比例項歸零，停滿 60 s 積分才每秒減半；連續追蹤滿 60 s 的積分（兩台機器的時鐘差）記在 server 行程內，下一個 session 當起點。v3 的目標可用 `vr_latch_target_v3_pct` 另外設（25～65%，0＝沿用 `vr_latch_target_pct`）。`vr_latch_acquire = enabled`（只在 v3）時，量到的誤差超過 0.15 個模數就把週期暫時改成「積分 ± `vr_latch_acquire_ppm`（預設 4000）」一段 |誤差| ÷ ppm 的時間（`bridge::set_pacing_step`；driver 與 IPC ABI 不變，走的是同一個週期欄位），結束後改回積分、再等 250 ms 才重新量 5 筆；還差超過 0.12 個模數就再補一步（一輪最多兩步），走完仍在 0.15 外記一次失敗並退避（5 s 起加倍、上限 60 s），任何 60 s 內最多 8 步；burst 期間與之後 250 ms 不取樣本、不寫 pacing。一步之後、量完之前閘門關了或 LATCH 停了，那一步不評估（log 的結果是 void，不算成敗），之後量到的相位算新的一輪。每步最長 1.5 s，所以一輪最多移 3 µs／ppm：`vr_latch_acquire_ppm` 低於 0.35 個模數 ÷ 3（120 Hz 972、90 Hz 1296、72 Hz 1620）時，從反相點起步的那一輪走不完，會記一次失敗，剩下的交給退避期間的 PI 與退避之後的下一輪。相位還沒穩定（不在追蹤狀態、或進入追蹤未滿 3 s）時，§VR-PREDICT 不採用 CLIENT_TIMING 的姿態落後視窗。**MTP_content**＝顯示該幀的 predictedDisplayTime（換成 client steady 時鐘）− echoSampleId 的 sampleTime；沒有時間換算擴充的 runtime 以 ≈2 週期估 predictedDisplayTime。**STATS 的計數欄位一律是 session 累計值**：STATS 走 UNSEQUENCED，掉一筆也不會
漏算，client 以相鄰兩筆相減得到區間值。欄位只往後加，client 依 len 能讀多少算多少。2026-12-30 起 v3 與 legacy 已刪，只剩 v2（`vr_latch_mode`、`vr_latch_target_v3_pct`、`vr_latch_ab` 設定已移除）；上文 v3 的節拍閘門、跨場沿用積分、第二步／退避／void 與把 v2 寫成選項的敘述是刪之前的規格，現在開場對準只有一步、沒有輪次與退避。

**STATE.state**：0 IDLE、1 ORCHESTRATING、2 HMD_ACTIVE、3 **STUB_ECHO**（M1a）、0xFF ERROR。

**控制器按鍵 bit**：buttons 與 touches 共用同一套，pressCtr 每鍵 2 bit、順序相同。b0 SYSTEM、b1 MENU、
b2 A/X、b3 B/Y、b4 THUMBSTICK、b5 TRIGGER、b6 GRIP、b7 TRACKPAD、b8 THUMBREST、b9 C、b10 D、b11 BUMPER；
b12–b15 保留。§VR-FRAME-CTRL（2.0.25）：Steam Frame 手把每手四個面鍵依 SteamVR frame_controller 的鏡像對應——
A／B／C／D＝右 a／b／x／y、左 dpad_down／dpad_right／dpad_left／dpad_up；BUMPER＝shoulder。舊 client 不送 b9–b11。

**0x81 header 的 renderRot**：smallest-three 編碼，2 bit 最大分量索引加 3×15 bit，以 48 bit little-endian
存放，最大分量取正號。往返誤差實測最差 0.007°（20 萬組隨機四元數）。

**M1a 的 server stub 回聲**：
- 沒有 SteamVR driver，VR session 直接跑在一般的桌面擷取上；由 server config `vr_pcvr=stub` 開啟
  （預設 `disabled`），這時不呼叫 `configure_display`。
- server 在每幀 encode 前，取**最新收到的 tracking 樣本**，把 sampleId 和 HMD pose 填進 0x81 header，
  旗標設 `POSE_VALID|ECHO_MATCHED`。沒有樣本時設 `POSE_FALLBACK`、echoSampleId=0。
- client 據此量 echo 命中率，以及 echo age（取樣到解出該幀的時間）。

**VR 視訊的傳輸（rc 以前）**：兩端都強制走 RTP/UDP：server `stream.cpp` 的 `use_quic`，client
`VideoStream.c` 的 `useQuicVideo`，兩邊必須一致。client 的接收執行緒在 `useQuicVideo` 時只讀 QUIC ring。
QUIC 連線保留給控制與 tracking 當 fallback。這時 QUIC 上平常沒有流量，而 client 的路徑 stall 偵測
「3 秒沒收到封包」會誤判主路徑死掉，觸發 failover。所以 VR session 期間，client 每 500 ms 在 QUIC
stream #0 送一個 `'P'`，靠它的 ACK 讓路徑保持活躍；server 端只會刷新 pingTimeout，ABR tick 已節流。

**恢復協定**：
- **server**：接受 LOSS 的**當下**就回 `REFRESH_START`（2 份，第二份延到下一個 control tick，
  避免兩份被 ENet 打包進同一個 datagram）。startFrame 用 encoder「下一個會開始 wave 的幀號」：encode
  迴圈檢查完 `vr_refresh` 之後就設成 frame_nr+1，所以估計值幾乎總是精確；偶爾實際晚一幀也安全（見
  client 的 waveEnd 下界）。wave 的最後一幀標 `REFRESH_DONE`，wave 內的幀 frameType=4。encoder 做不到
  IR 時改送 IDR；IDR 若還在 VR cooldown（300 ms）內，就等 cooldown 一到補送（不放棄，client 已經收到
  REFRESH_START）。改送 IDR 時，打包端另外補一則 `reason=IDR` 的 REFRESH_START。
- **server 端 wave 狀態**：wave 還沒開始時收到的 LOSS 一律吸收。wave 進行中，`lastLost < waveStart`
  的吸收；更晚的會重啟 wave。完全相同的第二份 LOSS 只在 50 ms 內視為重複；**RESEND 一律不去重**
  （每次重送的內容都相同，去重會吞掉第 2、3 次重送）。吸收的 RESEND 會觸發重送 REFRESH_START。
- **client**（`Q/ControlStream.c`，只在 recovery=intra）：VideoRecv 與 decoder 執行緒只登記掉幀、
  不碰 `enetMutex`（§M01-C），由專用的 VrSend 執行緒（每 2 ms 一輪）送 LOSS：第一份立刻送，第二份延
  5 ms（UNSEQUENCED，分開兩個 datagram）。2×RTT+20 ms 內沒收到涵蓋 lastLost 的 REFRESH_START 就重送；
  重送 3 次或等了 500 ms 就退回 IDR。收到 REFRESH_START 之後，等帶 `REFRESH_DONE` 而且幀號 ≥
  `startFrame + frameCnt − 1` 的那一幀（下界用 waveEnd：被重啟的舊 wave 的最後一幀也帶 REFRESH_DONE）；
  1 秒沒等到，就視為沒回應，重新要一波。任何晚於 lastLost 的 IDR 都會結束 degraded。
- **depacketizer**：recovery=intra 時不等 RFI 幀；網路掉幀之後不丟棄下一個完整幀，交給 intra refresh 自癒。
  第一個 IDR 之前仍然嚴格等 IDR。
- Qt decoder 的解碼錯誤改報 LOSS（`LiReportVrLoss`），連續 3 次才要 IDR。
- **§VR-AV1-LOSS：確認 decoder 真的出畫面（2026-12-04，Qt client，`MQ/streaming/vr/vrdecodeverify.h`）**：上面的狀態機在
  「組好」恢復點（IDR，或帶 `REFRESH_DONE` 的那一幀）時就結束 degraded，不看 decoder。Qt decoder 另外拿輸出核對：
  恢復點送進 decoder 之後，還有送進去的幀被吞（後面的幀出來了、它沒有），或連續 12 張一張都沒出來，就以
  `reason=DECODE_ERROR` 再報一次 LOSS（host 再給一個恢復點）；同一個恢復點只報一次，連續 3 個恢復點都沒用就直接要 IDR。
  丟幀之後、恢復點之前被吞的幀是預期內的（HEVC 每次丟幀 1 張），不算。協定沒有新增訊息。
- **§VR-AV1-LOSS：`lossHold=1`（2026-12-04；2.1.28 起一張卡的 VR 預設用 AV1，所以是常態）**：協商成 AV1、
  `recovery=intra`，而且 host 的 `vr_av1_recovery` 是 `rfi_hold`（2.1.232 起的預設）或 `idr_hold` 的場次出現。`<VipleStreamVRSession>` 多一項 `lossHold=1`，client 據此設 `VIPLE_VR_SF_LOSS_HOLD`（0x20，只在本機用）。
  LOSS 的回報、重送、逾時完全照上面的協定（每條連線各送一份、host 丟幀時調高 FEC 都保留），差別只在 depacketizer：
  第一張 IDR 之後只要丟幀（網路掉幀、傳輸層通知救不回來、`LiReportVrLoss` 回報的解碼錯誤），之後收齊的幀一律扣下、
  不送進 decoder，直到一張 IDR 到達；停送期間又丟幀（丟的可能就是那張 IDR）再回報一次 LOSS。host 對 AV1 場次的 LOSS
  以 IDR 回應：照樣先回一則 `reason=LOSS` 的 REFRESH_START，IDR 那一幀再補一則 `reason=IDR`、同時帶 `REFRESH_DONE`；
  client 以「晚於 lastLost 的 IDR」結束 degraded。背景：2026-12-03 配戴時，AV1 的 VR 場次丟一張之後畫面一路花到場次結束，
  之後幾輪 intra refresh 波都洗不掉。不認得這個 key 的 client 照常送幀（等同 `vr_av1_recovery = idr_feed`）。
  log：`[VIPLE-VR-LOSS] hold begin f=…`、`hold end: IDR f=… after … ms, … frames withheld`、`(final) hold events=…`。
- **§VR-AV1-RFI：`holdRfi=1`（2.1.187 起；2.1.232 起是 host 的預設）**：停送不等 IDR，改由作廢參考（NVENC reference frame invalidation）
  的那一張結束。條件：host 的 `vr_av1_recovery = rfi_hold`、client 在 `vrCaps` 帶 `0x1000`（`VIPLE_VR_CLIENT_CAP_HOLD_RFI`）、
  `lossHold` 成立，而且這條路徑的編碼器做得到（條件同 HEVC 的 §VR-RFI）。`<VipleStreamVRSession>` 在 `lossHold=1` 後面多
  `holdRfi=1`、`irFrames=1`，client 據此設 `VIPLE_VR_SF_HOLD_RFI`（0x40，只在本機用）。丟幀後 host 從 LOSS 的第一張起把編碼過的
  參考全部作廢，下一張只參考丟幀之前那張，幀標頭 `frameType = 5`、同時帶 `REFRESH_DONE`；client 收到就結束停送與 degraded，
  不必等 REFRESH_START。這張參考得到的一定是 client 解過的：LOSS 的第一張不會晚於這一輪停送的第一張丟幀（degraded 期間
  `firstLost` 不變），那張自己丟了的話 host 會把兩段作廢範圍接起來。範圍超過參考緩衝、或作廢失敗就送 IDR，client 兩種都認。
  NVENC 的 AV1 只留得住最近約 4 張參考：作廢 4 張以上時編碼器自己把那一張改成 IDR（`frameType = 2`），延遲高的線路幾乎都是這種。
  **只認 IDR 的情況**：decoder 自己回報錯誤（LOSS 的 `reason=DECODE_ERROR`，host 也直接送 IDR）、decoder 重新來過
  （`DR_NEED_IDR`）、佇列溢位——decoder 手上的參考不能算數。沒帶 `0x1000` 的 client 拿不到 `holdRfi`，行為同 `idr_hold`。
  HEVC 的作廢參考恢復幀從這一版起也標 `frameType = 5`（以前標 4；client 對這兩個值的處理相同）。

**幀與 metadata 配對**（`MQ/streaming/vr/vrframemeta.*`）：
- 設 `m_Pkt->pts = frameNumber`、`pkt_timebase = 1/1000000`。
- decoder 吞幀時，`m_FrameInfoQueue` 依 pts 跳過較早的項目並補計 `m_FramesOut`，維持既有的佇列不變式。
- VR session 關閉 FRUC。renderer 端以 `LiGetVrFlags()` 判斷，不改偏好設定。

**client 退回平面**：relay 路徑在套用 VR 串流形狀之前就判斷（事後才退回，平面串流會留著 2W×H@Hz 的 VR 形狀）。
偏好強制 AV1 不會退回平面（2.0.393 起）：裝置沒有 AV1 硬體解碼，或 host 沒有宣告收 VR 的 AV1 時，改用 HEVC 照樣進 VR。

**M1a 的 client CLI**（值不寫入 QSettings）：
- `--display-target window|pcvr`、`--vr-emulate`、`--vr-synthetic-motion still|sine|yaw30`（dev 另有 `tilt30yaw`、`fast`）、
  `--vr-eye WxH`、`--vr-hz N`；
- dev 用：`--vr-inject-drop N`（每 N 個解出的幀丟一幀）、`--vr-inject-loss N`（每 N 秒注入一次 LOSS）；
  `--vr-synthetic-hmd`（2026-10-07）：真的 XR 連線（頭盔）上，頭的姿態改送 `--vr-synthetic-motion` 的合成運動
  （另有 `fast`：左右 ±30° @1.2 Hz、上下 ±15° @1.7 Hz，接近實際遊玩的量級），取樣時機、`predictNs`、控制器仍來自
  XR runtime。無人配戴的場次用來跑「頭在動」才走得到的路徑；畫面會在頭盔裡甩動，不可以戴著用。
  2026-10-10 起，合成姿態（位置、方向、速度）算的是 `sampleTimeNs + predictNs` 那一刻——和真的樣本同一個語意
  （runtime 預測到那一刻的姿態；server 也把樣本當成那一刻的姿態再外插）。之前送的是取樣當下的姿態，server 少外插
  一個 `predictNs`，算繪姿態在合成軌跡上固定落後這麼多。同時 client 的姿態誤差／落後（`[VIPLE-VR-POSEERR]`、
  CLIENT_TIMING 的 poseLag）改拿同一條合成軌跡在該幀顯示時刻的姿態當基準（runtime 要有 XrTime 換算；沒有就維持
  拿頭盔真的姿態比），無人場次才量得到落後、驗得到 §VR-PREDICT 的調整。

---


### 4.10 §VR-MULTILINK：多連線（2026-10-06，預設關閉）

client 的每張網卡各開一條連線，影像、音訊、追蹤在每條連線各送一份，接收端去重。背景與實測見
`docs/steam_frame_client.md` §8.7。單一定義來源是 `VipleVr.h` 的「§VR-MULTILINK」段落。

**協商**（任何一邊不支援，行為與單一路徑完全相同）

| 位置 | 內容 |
|---|---|
| `/serverinfo` `<VipleStreamVR>` | bit `0x40` `VIPLE_VR_SERVER_CAP_MULTILINK`：`vr_multilink` 不是 `disabled` |
| `/serverinfo` `<NetworkInterface>` | `mpquic_enabled` 或 `vr_multilink` 開啟時列出 server 的每個介面位址（client 用來替每張網卡找同子網路的 server 位址） |
| `/launch` `vrCaps` | bit `0x10` `VIPLE_VR_CLIENT_CAP_MULTILINK` |
| `<VipleStreamVRSession>` | 多一項 `multilink=1`（雙方都支援才有）；client 據此設 `VIPLE_VR_SF_MULTILINK` |

**連線清單**（走既有的加密控制通道，reliable）

| 方向 | TLV | 本體 |
|---|---|---|
| C→S | `0x5507/0A LINK_HELLO` | `u8 count`＋`VIPLE_VR_LINK_DESC[count]`（14 B：linkId、flags、client 影像埠、client 音訊埠、client IPv4、server IPv4） |
| S→C | `0x5508/07 LINK_READY` | `u8 count`＋`VIPLE_VR_LINK_PORTS[count]`（6 B：linkId、status、server 影像埠、server 音訊埠）＋選用的 `u8 hubCaps` |

- 只支援 IPv4；最多 4 條（`VIPLE_VR_LINK_MAX`）；linkId 從 1 起。
- server 把每條連線的 socket 綁在 client 配對到的 server 位址（不是本機位址就拒絕），埠由系統配。
- client 重送 `LINK_HELLO`（2 s 沒收到 `LINK_READY`，最多 5 次）時，描述相同的連線回原來的埠，不重建。
- **連線層功能的協商**（2026-10-07）：client 在每個 `VIPLE_VR_LINK_DESC.flags` 填它支援的 `VIPLE_VR_LINK_F_*`
  （`0x01 CTRL`、`0x02 REPAIR`、`0x04 REPAIR_RTT`；舊 server 不讀這一欄），server 把同意啟用的放在 `LINK_READY`
  陣列之後的 `hubCaps`（沒有任何功能時不附這個 byte；舊 client 本來就只讀陣列）。`REPAIR` 要同時有 `CTRL`，
  `REPAIR_RTT` 要同時有 `REPAIR`。三者的內容見本節最後三段。

**連線上的資料報**

| socket | 方向 | 內容 |
|---|---|---|
| 影像 | S→C | 影像 RTP 封包，位元組與單一路徑時完全相同（含加密前綴）；長度 < 64 B 的是連線控制（PONG、T_S2C） |
| 影像 | C→S | PING（每 250 ms）、DATA（加密的 0x5506；協商了 CTRL 之後也載 0x5507） |
| 音訊 | S→C | 音訊 RTP 封包（資料與 FEC），位元組與單一路徑時完全相同 |
| 音訊 | C→S | PING（只有標頭；維持中間設備的狀態用，server 不看內容） |

連線控制資料報的標頭是 `VIPLE_VR_LINK_HDR`（12 B）：`magic 'V','L'`、`type`、`linkId`、`u32 seq`、`u32 arg`。

| type | 方向 | 說明 |
|---|---|---|
| 1 PING | C→S | `seq`＝ping 序號、`arg`＝client 微秒時戳的低 32 bit；後接 `VIPLE_VR_LINK_PING`（16 B：flags、burstSeq、最近量到的 RTT、這條連線收到／被採用的影像封包累計數、上一個 PING 以來的最大到達間隔、burstMbps） |
| 2 PONG | S→C | 原樣帶回 `seq`、`arg`（client 用來算 RTT） |
| 3 DATA | C→S | `seq`＝每個 session 遞增的訊息序號（同一則訊息在每條連線的 `seq` 相同）；後接 `tag[16]`＋密文，明文＝`u16 ptype`（LE）＋payload。`0x5506`；協商了 CTRL 之後還有 `0x5507`（一則一個 TLV：LOSS、LATCH、NACK） |
| 4 T_S2C | S→C | `seq`＝server 每個 session 遞增的訊息序號（每條連線各送一份、`seq` 相同）；後接 `tag[16]`＋密文，明文＝`u16 0x5508`＋TLV。整個資料報必須 < 64 B（`VIPLE_VR_LINK_CTRL_MAX_LEN`，client 靠長度和影像封包區分）。只在協商了 CTRL 之後出現 |

- **存活**：client 最近 1 s 內在這條連線收過 PONG，才在 PING 帶 `CONFIRMED`；server 最近 2 s 內收過帶 `CONFIRMED` 的
  PING，才把這條連線當成可用（兩個方向都通）。只要有一條可用，server 就不再走原本的單一路徑送影像與音訊；
  全部不可用時自動退回。client 一律同時收原本的 socket 與所有連線的 socket。
- **來源檢查**：server 只接受來源位址與埠等於 `LINK_HELLO` 宣告值的資料報；影像與音訊只送往宣告的端點。
- **DATA 的加密**：AES-GCM，金鑰與控制通道相同；IV＝`seq`（LE32）＋6 個 0＋`'C'`＋`'L'`（控制通道是 `'C','C'`／`'H','C'`、
  影像是 `'V'`，不會重複）。server 以 64 格滑動視窗對 `seq` 去重並防重放：先查視窗、解密成功才登記。
- **追蹤的三個來源**：連線（每條一份）與 ENet。client 在有已確認的連線時只走連線；沒有時走 ENet。server 端
  `on_tracking()` 另外以 `sampleId` 去重，哪一份先到就用哪一份。
- **到達速率量測（`vr_multilink = auto` 用）**：client 把「同一幀在這條連線到達的影像封包」（至少 32 個）當成一次量測，
  速率＝位元組數÷從第一個到最後一個的時間（Linux 用核心的接收時戳），放在 PING 的 `burstMbps`（每量到一次 `burstSeq` 加一）。
  整幀在 300 µs 內到（一個聚合框就送完）時回報 **65535**＝快到量不出來，server 當成合格。
  server 對探測中的連線每秒只送一次探測（6 ms 內的所有批次，約一整幀）；`burstSeq` 有變才算新的量測，連續 2 次
  ≥ max(50, 影像位元率 × 1.5) Mbps 才開始在這條連線送影像。送不動（飽和偵測）的連線退回探測。
- 沒有協商 CTRL 時，LOSS／LATCH／CLIENT_TIMING 與 S→C 的 VR 訊息只走 ENet（session 本身那個位址）。

**§VR-LINK-CTRL：時間敏感的控制訊息走連線**（2026-10-07，server `vr_multilink_ctrl`；2026-10-29 起預設開啟，`vr_multilink` 預設 `auto`）

ENet 只走 session 開啟時的那個位址。那條鏈路變差時（實測：使用者走到適配器收訊差的位置），影像已經改由另一條連線
送，LOSS 與 REFRESH_START 卻還困在差的那條上——一筆 LOSS 等了 832 ms 才退回 IDR，另一筆根本沒送到。

- C→S：`LOSS`（0x5507/09）與 `LATCH`（0x5507/08）改放進 DATA，在每條已確認的連線各送一份；連線送得出去時不再走
  ENet。server 以 DATA 的 64 格視窗去重後，交給和 ENet 相同的處理函式。
- S→C：server 一接受 LOSS 就經 T_S2C 回 `REFRESH_START`（0x5508/06），被進行中或已排定的 wave 吸收的 LOSS 也回
  （內容是那一波的描述；已排定、第一幀還沒編時回排定當下記下的估計值，一定不晚於實際起點；排定期間又回報了
  不在估計值之前的掉幀時往後推到 `lastLost＋1`）。
  ENet 那一份照送，client 以 wave 的起點去重。
- T_S2C 的加密：AES-GCM，金鑰與 DATA 相同；IV＝`seq`（LE32）＋6 個 0＋`'H'`＋`'L'`。client 以 64 格視窗對 `seq`
  去重並防重放（先查視窗、解密成功才登記）。
- client 重送 LOSS 的門檻（2×RTT＋20 ms）改用連線量到的最短 RTT。
- 相容：舊 client 的 `flags` 是 0 → `hubCaps` 沒有 CTRL → 兩邊都照舊走 ENet。

**§VR-LINK-REPAIR：補包**（2026-10-07，server `vr_multilink_repair`，要同時開 `vr_multilink_ctrl`；2026-10-29 起預設開啟）

FEC 補不回來的 block（掉的比 parity 多）原本只能整幀放棄、報 LOSS、等一波 intra refresh。server 留著原封包、
也看得到每條鏈路的狀況，所以改成：頭盔只描述現況，補哪些、走哪條、補不補由 server 決定。

| 方向 | TLV | 本體 |
|---|---|---|
| C→S（DATA） | `0x5507/0B NACK` | `VIPLE_VR_TLV_NACK`（9 B：`u32 frame`、`u8 block`、`u8 flags`（沒協商 `REPAIR_RTT` 時恆為 0，協商了見 §VR-REPAIR-RTT）、`u8 need`、`u8 total`、`u8 attempt`）＋`have[(total+7)/8]`（bit i＝第 i 個 shard 已收到）。`total＝0`＝這個 block 一個封包都沒收到，不帶位元圖 |
| S→C（T_S2C） | `0x5508/08 REPAIR_GONE` | `VIPLE_VR_TLV_REPAIR_GONE`（6 B：`u32 frame`、`u8 block`、`u8 reason`）：補不了，不必再等。reason 1＝太舊、2＝額度用完、3＝沒有這個 block 的紀錄 |

- **server**（`vr_multilink.cpp` 的 `on_nack`、純邏輯在 `vr_multilink_logic.h`）
  - 封包倉：最近 24 個 FEC block **已加密**的封包（只存 shard 總數 ≤ 255 的 block）。補包是原樣重送——同一個 IV、
    同一份密文，client 的接收路徑不必知道它是補的。絕不能改任何位元組後沿用原 IV 重新加密。
  - 補多少（`plan_repair`）：「還差幾個才夠還原」＋ max(2, 八分之一) 的餘裕，照 shard 序號挑（data 在前）。
    client 一湊滿 data 個 shard 就做 Reed-Solomon 還原並往下走，多送的都是浪費。只挑倉裡有的（還沒送出的不算缺）。
  - 上一輪補的還在路上（距上一輪不到「送影像的連線裡最短的 RTT＋3 ms」，夾在 4～12 ms）：那些當成 client 會收到。
  - 上限：同一個 block 最多 5 輪；block 第一批送出超過三個幀週期 → `GONE(EXPIRED)`（鏈路斷一小段、連續兩幀
    整個沒到時，client 要等第三幀的封包到了才知道缺，第一幀這時已經兩個週期多一點；再長的空檔交給 refresh）；
    補包額度（每秒＝影像封包率的 15%，最多累積 600 個——兩個最大的 block 各補一次）用完 → `GONE(BUDGET)`。補滿輪數還缺時不回 GONE
    （前幾輪可能還在路上，client 自己有上限）。
  - 走哪條：和影像相同的連線（`primary` 模式下待命的連線不送）；都不在送時（保底中）每條可用的都送。每條連線一個
    補包佇列，tx 執行緒優先處理、送影像批次的途中也插隊；在佇列裡等超過 8 ms 的整批不送。
- **client**（common-c `RtpVideoQueue.c` 的 `nk*`）
  - 回報的對象永遠是佇列正在等的那個（幀, block）；每一份都是完整的狀態，掉了或重複都無妨。
  - 往返時間太長就不回報（`VideoStream.c`）：連線量到的最短 RTT＋2 ms 超過一個半幀週期（90 Hz 時約 RTT > 14 ms）
    時補包來不及，回報只會在已經很擠的鏈路上加碼。（缺一段的幀在尾端到的時候就回報，離期限還有將近兩個週期，
    所以門檻比等待上限寬；頭盔實測適配器那條的 RTT 中位數 3 ms、最大 13 ms。）
  - 第一份回報的時機——只有一條連線在送影像：這個 block 的最後一個 shard 到了還不夠→立刻；3 ms 沒有新封包；
    下一幀的封包到了→立刻。
  - 兩條以上在送：看每條連線各自送到哪裡了。每條都「走過」這個 block（送到它的最後一個 shard 或更後面的封包）
    還是不夠→立刻；只有一部分走過→從第一條走過起算，等「還沒走過的那幾條平常比已經走過的晚多久，再多八分之一
    ＋1 ms」（至少 2 ms、最多一個幀週期；還沒走過的若是平常比較快的那條，只等下限），而且還沒走過的連線正在送
    這個 block（2 ms 內還有它的封包）時不算逾時；都還沒走過→「3 ms＋其餘連線裡最慢那條的時間差」沒有新封包
    （送來最後一個封包的那條不算）。
    每條連線平常晚多久由連線層量：每一幀比各條連線第一個封包的到達時刻，往最近 4 個樣本的第二大靠（比它小就立刻
    升、比它大每次降十六分之一）；只有一條在送的幀不取樣，探測中的連線不當比較基準。印在 10 s 行的 `lagMs`。
    太早回報的代價是 server 白送一輪：S0 實測（一條落後 8 ms、另一條每 100 ms 斷 25 ms）舊規則每 10 秒回報數十次，
    全是多餘的；新規則 30 秒 0 次。
  - 「一段時間沒有新封包」只在接收真的閒下來（等封包逾時）時判定：手上還有封包在處理時，同一批裡排在後面的
    可能就是這個 block 的。
  - 之後每隔 clamp(2×RTT＋3 ms, 4, 10 ms) 還沒補齊就再報一次，最多 3 次。鏈路整個斷一小段時，空檔裡送的那幾次
    不算——恢復後退還（每個 block 最多 2 次）、馬上再報。判斷「落空」：回報送出後一路沒有任何封包、而第一個到的是
    後面的封包（不是補包）；或隔了一個幀週期以上才又有封包。（只看後者不夠：真實鏈路上量到的靜默比空檔本身短。）
  - 等待（§VR-MULTILINK-HOLD）：可以補包時，只有一條在送也會等（等的是補包）。等待期間前面的 block 收齊過
    （有進展）就從那一刻起再給一個幀週期，從後面的封包到達起算不超過兩個幀週期——連續兩幀都沒到時第二幀才趕得上。
    有後面的封包在排隊時，第一份回報最晚在「期限減一個重報間隔」送出（整個 block 都沒到時靠這一條；代價是一幀
    有兩個以上的 block、或落後量接近幀週期時，可能在落後那條送到之前多補一輪——寧可多補，不賭落後那條）。
    收到 `REPAIR_GONE`、或該報的都報了也等過一輪，就不必等到上限（一個幀週期）；兩條以上在送時，要每條都走過這個 block 才適用這條（否則還在等另一條
    的那一份），而且之前補過一輪時 `REPAIR_GONE` 不立刻放行——它是從快的那條先到的，慢的那條上前一輪的補包可能
    還在路上，等到「上一份回報＋最慢那條的時間差」。`REPAIR_GONE` 要等和它同一批收進來的影像封包都處理完才生效；
    收到它（或等待到期）要返回之前，接收端先把各 socket 上已經到的資料報收完。
  - shard 總數 > 255 的 block（不做 FEC 的超大幀）不回報。
- **ABR**（`stream.cpp`）：補包救回來的缺包（「補之前還差幾個」那部分）不算丟包、不降碼；佔影像封包 3% 以上的視窗
  不回升（`kVrAbrRepairHoldPct`）。補完還剩的洞由 client 的 FEC status 照常回報；補不回來的走 LOSS 與原本的降碼。
  會走到補包的是成串掉包（Wi-Fi 的短暫空檔），和位元率高低無關——S0 實測照丟包算會把位元率砍到下限。
  收到 NACK 會延後 FEC 百分比的回降（和 LOSS 相同的 30 秒）。
- LATCH 的相位量測不排除補過包的幀：`frameId` 是 client 的發布序號、不是線上的幀號，server 認不出來；每秒只取
  10 個樣本，補過包的幀佔極少數。（照 §VR-REPAIR-RTT 的規則等過的幀改由 client 自己排除，見下一段。）
- 相容：任何一邊沒有 REPAIR → 不存封包、不回報，行為與只有多連線時相同。

**§VR-REPAIR-RTT：補包的時間預算跟著往返時間走**（2026-10-10，server `vr_multilink_repair_rtt`，要同時開
`vr_multilink_repair`，2.1.310 起預設開）

上一段的三道上限都用幀週期訂：門檻（最近一筆往返＋2 ms ≤ 一個半幀週期）、等待（下一幀到了之後一個幀週期，有進展
時兩個）、server 的年齡（三個幀週期）。往返 10 ms 上下、全速 120 Hz 時三道都剛好卡在邊上，補包多半在放棄之後才到：
實測這種路徑上補包開與關，救不回的幀數幾乎一樣，八成是「沒回報過就放棄」。這一段把「值不值得報、等多久、多久
重報」改成由量到的往返時間決定。**只在一條連線送影像時適用**；兩條以上在送時上一段的規則原封不動。

純邏輯在 `VrRepairRtt.h`（Q／A／S3 三份 byte-identical，同步檢查會擋）：估計、門檻、等待上限、重報、保險，以及每個
封包的決定 `vrrrDecide()`——接收迴圈、佇列模擬器、單元測試呼叫同一份。佇列那一側在 `RtpVideoQueue.c`
（`queue->mlRttMode`）。

| 位置 | 內容 |
|---|---|
| `STREAM_CONFIGURATION.vrFlags` | `0x10 VIPLE_VR_SF_REPAIR_RTT`：本機用，client 願意用（決定 `LINK_HELLO` 帶不帶下一列的位元） |
| `VIPLE_VR_LINK_DESC.flags`／`hubCaps` | `0x04 VIPLE_VR_LINK_F_REPAIR_RTT`：server 的主開關開著、補包成立、client 有帶，`hubCaps` 才有 |
| `VIPLE_VR_LINK_DESC.flags`／`hubCaps` | `0x20 VIPLE_VR_LINK_F_REPAIR_FAR`（§VR-REPAIR-WAN，2026-11-15）：client 提出＝認得「RTT 規則只用在原本規則不補的路徑上」這個限制（提 `0x04` 的同時一律帶）。server 的 `vr_multilink_repair_rtt` 關著、`vr_multilink_repair_far` 開著（預設）、而且 client 有提時，`hubCaps` 回 `0x04｜0x20`：client 只在原本規則的門檻關著（往返＋2 ms > 一個半 hold）時用 RTT 規則，其餘照原本的規則逐位元不變。`vr_multilink_repair_rtt` 開著時只回 `0x04`。沒提 `0x20` 的舊 client 在預設設定下拿不到 `0x04`，行為不變 |
| `VIPLE_VR_LINK_DESC.flags`／`hubCaps` | `0x40 VIPLE_VR_LINK_F_REPAIR_FLAT`（§FLAT-REPAIR，2026-11-20）：**只在平面（2D）場次**。client 在平面場次的 `LINK_HELLO` 提出＝它的 2D 接收路徑會補包；server 的平面 hub 回 `F_CTRL｜F_REPAIR｜F_REPAIR_FLAT`（`0x01｜0x02｜0x40`）三個一起才成立，少任何一個 client 就整組不用（不等、不回報）。連線上的控制訊息只載 NACK 與 REPAIR_GONE，server 收到 LOSS／LATCH 等一律忽略；`0x04`／`0x20` 的 RTT 規則在平面場次不給。VR 場次兩邊都不提、不回；舊 client 不提、舊 server 不回，行為和以前相同。規則與數值見 `docs/log_tags.md` 第 4 節「2D 丟包後的恢復」 |
| `VIPLE_VR_TLV_NACK.flags` | bit7 `VIPLE_VR_NACK_F_RTT`＝這份回報照這一段的規則送出；低 7 bit（`VIPLE_VR_NACK_ETA_MASK`）＝client 的 `eta`，毫秒、無條件進位、1～127。只有協商了 `REPAIR_RTT` 才看 |

`VIPLE_VR_TLV_NACK` 仍是 9 B，`LINK_HELLO`／`LINK_READY` 的長度不變；預先回報用既有的 `total＝0` NACK。

- **適用**（每個影像封包判斷一次）：協商了 `REPAIR` 與 `REPAIR_RTT`、只有一條連線在送影像、有已確認的連線、
  正在送影像的那條連線有往返樣本——四項都成立才照這一段，否則照上一段的規則（開發用的同場 A/B 輪到上一段那
  一邊時也是）。照這一段時，門檻關著或保險暫停中就整個不回報、不等（不是退回上一段的門檻）。已經照這一段回報、還在等的 block（與它後面預先報過的幀）沿用到
  結束——門檻剛關、保險剛暫停、第二條連線剛開始送都不回頭砍，這段期間佇列不套用「兩條在送」的規則。
- **往返時間**：每條連線留最近 8 筆 PONG 樣本（250 ms 一筆；超過 1 秒沒有 PONG 之後的第一筆先清空）。`lo`＝最小、
  `mid`＝中位數（偶數筆取較大的）、`hi`＝第二大（不到 3 筆取最大）。只看正在送影像的連線（補包只從那幾條回來）；
  還不知道哪條在送時看全部有樣本的；在送的那條沒有樣本就不適用。
- **三個估計**：`eta`＝hi×1.25＋2 ms（補包「該到了」：多久重報、等待上限多大）；`etaTry`＝mid＋2 ms（第一份回報
  值不值得送、再報一輪趕不趕得上）；`etaFast`＝lo＋2 ms（補包不可能比它更早到：放棄之後的暫停用）。
  往返 8.1／9.6／10.9 ms 時是 15.6／11.6／10.1 ms。
- **等待上限 `cap`**（後面的封包最多被壓住多久）＝clamp(eta＋etaTry＋2 ms, 2×hold, 80 ms)，`hold`＝上一段的
  clamp(幀週期, 4, 14 ms)——所以不會比上一段「等待中有進展」時短。上例是 29.2 ms；區網往返 3 ms、120 Hz 時是
  16.7 ms；外地實測的路徑（往返 23.5／26.7／28.2 ms）是 68 ms。client 可以指定（`--vr-repair-hold`，8～100 ms）。
  一張完整到達的幀最多被壓住 `cap`。
- **門檻**：etaTry ≤ min(cap, 52 ms) 才開，關掉之後要 etaTry＋2 ms ≤ 才再開——往返的中位數超過 50 ms 就整個不
  回報、不等。
- **§VR-REPAIR-WAN（2026-11-15）改了上面三項**：`cap` 的封頂 33 → 80 ms、門檻 25 → 52 ms（原本的值是照區網訂的，
  往返 25 ms 上下的遠端路徑整個被擋在門外）；`cap` 的第二輪與重報的可行性由 `etaFast` 改成 `etaTry`（照最短往返算
  趕得上、照實際往返差幾毫秒錯過期限的情況佔多數：白送一輪、白等到上限）；第一份回報的「多久沒有新封包」在
  etaTry ≥ 幀週期（遠端）時改用一個幀週期（3 ms 的規則在那種路徑上誤報是真事件的 4～30 倍）。server 的年齡上限
  `kRepairRttMaxAgeNs` 100 → 160 ms。預設只在遠端路徑生效（`VIPLE_VR_LINK_F_REPAIR_FAR`，見上表）。
- **第一份回報**：時機和上一段相同（最後一個 shard 到了還不夠；一段時間沒有新封包；下一幀的封包到了），改兩件事。
  一、「多久沒有新封包」：幀週期 ≤ 10 ms 時，shard 總數 ≤ 32 的 block 3 ms、其餘等一個幀週期（等於交給「下一幀
  到了」那一條——實驗建置裡大的 block 用 3 ms 時，回報幾乎都是幀內停頓造成的，補包流量是鏈路丟包的十倍）；
  幀週期更長時維持 3 ms。二、先看值不值得：在時刻 t 回報，要 t＋etaTry ≤ 期限才報；期限＝（有後面的封包在
  排隊 ? 它到達的時刻 : max(t, 這個 block 第一個封包到達＋幀週期)）＋cap。不值得時，還沒有後面的封包就先不報；
  已經有、這個 block 又沒報過，就照原本的方式立刻放棄。
- **重報**：上一份＋eta 才重報，而且「那一刻＋etaFast ≤ 期限」才報；最多 3 次。上一份之後一個封包都沒到（鏈路還是
  靜默的）就不重報，次數不會在空檔裡用完，所以不用上一段的「退還」。
- **等到什麼時候**：`REPAIR_GONE`、回報送不出去、後面缺太多幀 → 不等；沒報過 → 現在報還值得試就等到「後面的封包
  到達＋cap」（馬上會報），不值得就不等；報過了 → 等到「後面的封包到達＋cap」。
- **後面整幀沒到的幀**：排著的封包裡最小的幀號比目前這一幀大超過 1，中間那幾幀就是整幀沒到。只看正在送影像的
  那條連線送來的封包（同一條路徑上封包才照順序到；另一條連線剛開始送、或探測中的連線偶爾送來的一幀可能先到，
  它前面的幀還在原本那條路上）。缺的幀數超過 min(3, 34 ms÷幀週期)（90 Hz 以上 3 幀、60～72 Hz 2 幀、半速的
  45／36 fps 1 幀），或照量到的到達間隔那麼多封包在期限前到不齊 → 全部不補、不等，立刻放棄（一定要走 intra
  refresh，越早越好）。否則目前這一幀報過之後，替每一個還沒報過的缺幀各送一份 `total＝0` 的 NACK；輪到那一幀時當成已經報過
  一次，預先報的那一幀若收到 `REPAIR_GONE`，輪到時直接不等。
- **放棄之後的暫停**：放棄一個 block 之後的 lo＋幀週期＋2 ms 內，還沒報過的 block 不回報、不等。這段時間 LOSS
  已經送出、intra refresh 還沒到，後面的幀本來就帶著壞掉的參考解碼，為了補它們壓住更後面的幀只是把停頓拉長。
  **這一段只算一次**：從這一輪第一次放棄起算，中間再放棄的（因為暫停才跳過的、預先報過等到期限的）都不重新起算。
  暫停比一個幀週期長，每放棄一次就重來的話，受損的幀一幀接一幀來時（成串掉包）第一次放棄之後整段不再回報，
  連 intra refresh 那一波裡的幀也被跳過，而 server 對那一波裡的掉幀會重開一波（`on_loss`）。暫停結束之後受損的
  幀照常回報；補不回來再放棄，才開始下一輪。
- **保險**：ok＝回報過、補包真的用上、收齊；bad＝回報過、等到期限還是放棄（缺太多幀而放棄的不算）。連續 3 次
  bad，或最近 8 個結果裡 5 個 bad → 暫停 2 秒（等同門檻關著）；暫停結束後第一個結果是 bad 就再暫停、時間加倍
  （最多 16 秒），是 ok 就歸零。結果以 block 為單位：一次空白裡預先報過的那幾幀各算一筆（補回來各一筆 ok，
  都沒補回來就各一筆 bad——連三幀的空白整個沒救回時，一次事件就會觸發暫停）。
- **server**（`on_nack`、`vr_multilink_logic.h`）：帶 `VIPLE_VR_NACK_F_RTT` 的回報，年齡上限是 100 ms（取代三個
  幀週期），「上一輪還在路上」的視窗是 clamp(eta×0.75, 4, 60 ms)（取代 clamp(往返＋3, 4, 12) ms）。其餘不變：
  每輪補「還差的＋max(2, 八分之一)」、最多 5 輪、額度 15%／600 個、送出佇列的期限不動。沒帶旗標的回報（例如
  同場 A/B 在上一段規則那一邊送出的）照上一段處理。
- **LATCH**：被補包拖晚的幀（補包用上才收齊的、等待結束才放行的）放行後 60 ms 內，client 不拿新影像更新要送給
  host 的 LATCH 樣本，上一筆照送（host 的 v2／v3 相位控制器本來就丟重複的 `frameId`）。那幾張的到達時刻反映的是
  補包花的時間，不是節拍。報了、補包沒用上就自己收齊的 block 不算（那是幀內停頓，它本來就這時候到）：60 Hz
  高位元率時這種誤報每幾幀就有一次，算進去的話沒有任何掉包 LATCH 也有一大半的時間不取樣。
- **不動的**：自動位元率與 FEC 百分比的規則（上一段的 ABR 那一條照舊）；只是救不回的幀變少、補包變多，訊號的量
  會跟著變。
- **client 的選項**：設定 `vrrepairrtt`（預設開＝跟著 host）與 `--vr-repair-rtt on|off`、設定 `vrrepairholdms`
  （0＝自動）與 `--vr-repair-hold <ms>`；開發用、不存的 `--vr-repair-ab <秒>`（同一場每隔這麼久在兩套規則之間
  切換，從上一段的規則開始）、`--vr-repair-idle auto|fixed|frame|size|learned`、`--vr-repair-ahead on|off`。
- **相容**：舊 client × 新 server：沒帶 `0x04` → `hubCaps` 沒有 → 不變。新 client × 舊 server：`hubCaps` 沒有
  `0x04` → NACK 的 `flags` 恆為 0 → 不變（線上唯一的差別是 `LINK_HELLO` 的 `flags` 由 `0x03` 變 `0x07`，舊 server
  只挑它認得的位元）。server 的主開關關著時也一樣，佇列的每一步都和之前相同——這一點由
  `moonlight-qt/moonlight-common-c/tests/vr_repair_sim` 的 golden 守著（2,844 個情境的時間軸逐字相同；「協商了、
  輪到上一段規則那一邊」與「server 沒同意」兩種狀態各比一次）。
- **已知限制**：補回來的那一幀一定晚「發現缺的時間＋一個往返＋約 1 ms」，120 Hz 至少多 1 格重複顯示——換掉的是
  每次約 90 ms 的破圖，不是重複格數。估計值遠低於事件當下的實際往返時，比上一段多停一個上限才放棄（最多 33 ms）；
  保險只擋得住連續的失敗。部分收到的後續幀不預先回報。60 Hz（半速）的「多久沒有新封包」維持 3 ms。
  - 預先報過的整幀在輪到之前不重報：它的那一輪補包掉了一部分時，要等前面的幀補完、輪到它才會再報，多半已經
    來不及。
  - 「補不補得完」用最近收齊的那個 block 的 shard 總數估每幀的封包數（data＋parity，比 server 實際補的多約四分之一）：
    前一張剛好特別大時，一兩張的空白也可能被判成補不完而整段放棄——區網上（上一段的規則補得回）要留意
    `tooMany`。
  - 成串掉包（連續好幾幀各缺一部分）而補包也跟著掉的時候，每一輪是「等到上限 → 放棄 → 暫停裡的兩三幀不補」；
    上一段的規則每一幀都試、每 10 ms 重報一次。模型（`tests/vr_repair_sim` 的 `fuzz.py burst`，400 個情境）裡沒收齊
    的幀數整體少三成，但 60 Hz、往返 12～17 ms 那一組多 15%（74 → 85 張）。驗收半速與區網的場次時看 `hold 10s`
    的 `afterLoss`：成串出現就是這種掉包。
  - 另一條連線先送來較新的幀時，「下一幀到了就回報」對輪到的每一幀仍會誤報一次（和上一段相同）。

**§VR-MULTILINK-HOTADD：多連線中途加入（2026-10-31，server `vr_multilink_hotadd`，預設開啟）**

session 開始時才建立連線，之後插上的網卡（或主機後來才連上的頭盔熱點）原本不會被使用；四條 slot 用滿、其中一條死亡時
也加不回來。這一段補上「client 定期掃描、同 id 重綁、死亡 slot 回收」，wire 只往後加三樣，兩端都支援才啟用。

| 位置 | 內容 |
|---|---|
| `VIPLE_VR_LINK_DESC.flags`／`hubCaps` | bit `0x08 VIPLE_VR_LINK_F_HOTADD`：client 每條都填，server 的開關（`config::vr.multilink_hotadd`）開著才放進 `hubCaps`。不依賴 CTRL／REPAIR，可獨立成立 |
| `LINK_HELLO` 本體 | `{u8 count, VIPLE_VR_LINK_DESC[count], [u8 epoch[count]]}`：尾端是每個 link 一個 byte 的防重放值 |
| S→C `0x5508/09 LINK_ADDRS` | `VIPLE_VR_LINK_ADDRS`（33 B：`u8 count`＋最多 8 個 IPv4），reliable、走 ENet |

- **硬性條件**：client 只有在 `hubCaps & F_HOTADD` 時才掃描、才重綁；server 的開關關著時完全不做（可當回滾開關）。
  舊 client 的 `flags` 沒有 `0x08` → `hubCaps` 也沒有 → 不推 `0x09`、不重綁；新 client 對舊 server 也一樣。
  舊 server 的 `parse_hello()` 只檢查 `1 + count*14`，HELLO 尾端多出的 epoch 自然被忽略。

**觸發**

- client：ping 執行緒每 8 圈（約 2 s）呼叫一次 `lcEnumNetInterfaces()`。介面要 `up`、IPv4、非 loopback、非 Linux 的
  `usb*`／`rndis*`／`ncm*`，而且能在 server 位址清單裡找到同子網路的位址，才是候選。同一組候選要**連續兩次**掃描
  （約 4 s）都成立才動手（USB 列舉的瞬間會冒出假介面）；一次最多新增或重綁一條。
- 介面消失或 IP 變了：該條標記 `ifGone`、停止送 PING（server 的 2 s 存活判定自然讓它變不可用）。同一個 IP 回來時
  只要重送 HELLO；換了 IP 就帶著新描述與 `epoch+1` 重綁。
- host：control 迴圈的 1 Hz tick 比對 `platf::enum_net_interfaces()`；client 協商出 `F_HOTADD` 後的第一個 tick
  無條件送一次，之後位址集合變動才送。`LINK_ADDRS` 是**完整快照**，client 直接覆蓋候選清單，掉一份或亂序都不會累積錯誤。
  不在 `vr_hotspot_connect` 裡直接送：那是 worker 執行緒，`send_vr_s2c()` 限定 control 執行緒。

**同 id 重綁與 slot 回收**（server 的 `on_hello()`；沿用同一個 `link_t` 物件與索引，client 的索引＝`linkIdx`）

| 情況 | server 行為 |
|---|---|
| 新 id、slot 未滿 | 建線（和原本相同） |
| 新 id、slot 已滿、有死亡 ≥ 10 s 的非主連線 slot | 回收該 slot 就地重建（同一索引；`rebinds` 加一） |
| 新 id、slot 已滿、沒有可回收 | `REFUSED`；client 10 s 後重試，最多 3 次 |
| 同 id、desc 完全相同 | `OK` ＋原埠（epoch 只用來把防重放值往前推） |
| 同 id、desc 不同、`epoch <= 上次接受的值` | `REFUSED`（重播或亂序） |
| 同 id、desc 不同、該條仍 `alive()` 或 2 s 內有 PING | `REFUSED`（防搶佔；log 會寫死亡幾秒） |
| 同 id、desc 不同、已死亡 ≥ 2 s | 就地重綁，`OK` ＋新埠 |

「死亡」以最後一次 `CONFIRMED`／PING 的較大值起算，所以合法連線還活著時不會被別人的 HELLO 搶走；重綁一定要
`epoch` 嚴格遞增，舊 HELLO 重播不會把 endpoint 拉回上一個位址。`epoch` 不列入「描述相同」的比較。

server 的重綁順序（不能讓兩條接收鏈並存）：`retire` 單條 tx 並 join → `asio::post` 到 io 執行緒，在同一個 lambda
內 `++rx_gen`、關舊 socket、開新 socket（綁 client 配對到的 server 位址）、換端點與埠、重設確認／探測／佇列狀態、
用新的 `rx_gen` 重新 arm → 等 promise（上限 500 ms）→ 起新的 tx → 回 `OK`。`arm_video`／`arm_audio` 在第一行比對
`rx_gen`，舊 socket 的 completion 直接作廢；`send_audio()` 也在 `sock_mtx` 下送出，不和 `close()` 搶同一個物件。

**client 的 fd 交換**（不要在 ping 執行緒直接關接收執行緒正在 poll 的 fd）

1. ping 執行緒用既有的 `openLinkSocket()` 在新位址開一組 socket，放進該條的 `pending`，先不動 `videoSock`／`audioSock`。
2. `epoch++`，送整份 `LINK_HELLO`（重綁那條用 pending 的埠與位址）。
3. control 接收執行緒收到該 id 的 `OK`：只記下新埠並設 `activateGen`，`ready` 還是 false（PING 暫停）。
4. 影像／音訊接收執行緒在迴圈頂端、且沒有暫存封包時，把 pending fd 換進自己的 poll set，再寫 `ackVideo`／`ackAudio`。
5. ping 執行緒等到兩邊都 ack 才關舊 fd、換上新的位址與埠、`ready = true`，並把確認、RTT 窗、到達速率與 lag 樣本重來。
   等超過 1 s 只記一則 log、繼續等（寧可留著兩組 fd，也不要讓 `poll` 拿到已關閉的 handle）。
   PING、追蹤與控制訊息的 `sendto` 和這個 fd 交換共用 `sockMutex`，避免關閉時還有別條執行緒在送舊 socket。

新增連線（append）不需要 ack：ping 執行緒先把 `links[linkCount]` 寫好，再以 release 屏障公開 `linkCount`；兩條接收
執行緒在迴圈頂端看到 `set->count < 1 + linkCount` 時自行 append。`refused` 不再是永久：hot-add 開啟時記
`refusedAtMs`／`refuseTries`，10 s 後再試、最多 3 次，之後等介面狀態改變。HELLO 重送也改成每條連線自己計數
（初始與重綁共用，最多 5 次），否則熱插拔後全域計數早已用完。

**相容性與已知限制**

| client ＼ server | 舊 server | 新 server（`hotadd` 開） |
|---|---|---|
| 舊 client | 完全不變 | `flags` 沒有 `0x08` → `hubCaps` 沒有 → 不推 `0x09`、不重綁 |
| 新 client | `hubCaps` 沒有 `0x08` → 完全不做熱插拔；epoch trailer 被忽略 | 全功能 |

1. **ENet 先死就來不及**：`LINK_ADDRS` 與 `LINK_HELLO` 都走 ENet。使用者若在「Wi-Fi 已切換、ENet 已斷」之後才插
   適配器，要等 ENet 重連；本階段不把 HELLO 改走已確認連線的 `T_DATA`。
2. 一次重綁的可觀察中斷：`automatic` 約 3～5 s（新連線先探測），`all`／`always` 約 0.5～1 s（等第一次 CONFIRMED）。
3. `prefixLen == 0`（例如 Android JNI 未填）無法配對同子網路，該介面會被跳過。
4. 全場最多 4 條；四條都活著時，第 5 個介面只能等，或被明確拒絕。
5. **主連線（session 位址那條）不參與重綁**：換掉它會讓 ENet 與 `primary` 模式失去意義；它的介面消失時由 session
   既有的重連機制處理。
6. 重綁後 `alive_count()` 要等第一次 CONFIRMED 才回到 2，ABR 的單連線 75 Mbps 上限也到那時才解除（之後照
   `fast_controller_t` 的 ramp 爬升）。連線數在 1↔2 抖動時的 ABR 上限遲滯（設計 §2.7 標為可選）尚未實作。

log：`[VIPLE-VR-LINK] hot-add ...`（新增、rebind、refused 的原因、slot 回收、fd 交換）；server 的 10 s 統計行尾多
`epoch=`／`rebinds=`（重綁時間另見事件行的 `rebindMs=`），client 的 10 s 統計在協商了 HOTADD 時多
`hotadd scans=… rebinds=… refused=…`。
