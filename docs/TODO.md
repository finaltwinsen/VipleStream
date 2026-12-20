# VipleStream — 待辦清單

只列**還沒做完**的事。已完成的項目與歷史背景看 git log 與 `docs/`；這份檔案在 2026-12-05 依 2.0.427 整份重寫過，
更早的章節（§A～§N、§Q、各日期小節）都已結案或併入下面的條目。

每一條的寫法：**要做什麼** — 為什麼；驗：怎麼確認做好了。完成就整條刪掉，不留「已完成」。

清單：[A 進行中](#a-進行中) · [B 要寫程式](#b-要寫程式) · [C 只差驗證](#c-只差驗證程式已在) · [D 等使用者](#d-等使用者) ·
[E 缺硬體](#e-缺硬體) · [F 值得做、還沒排](#f-值得做還沒排)

## A. 進行中

- **Windows 更新被 Defender 誤判（2.1.1 發佈後第一優先）** — 三次都是「執行自我更新的那一版」約一小時後被判成 Bearfoos.A!ml（結尾的 `!ml`＝機器學習模型判的）。
  推測是沒簽章的程式下載 zip、用編碼過的 PowerShell 覆蓋自己再重開。client 的更新 2.0.428 起已不用 PowerShell（§UPDATE-SELF），2.1.1 就是這版；server 的 self_update.ps1（腳本檔、不是編碼指令）四個版本從沒被判，host 也連續自我更新多次沒事，改寫風險大於效益，暫不改，有被判再處理。12-12 已用未發佈的 2.0.571 端到端驗過新流程（2.0.571 → 2.1.1 PASS）。程式碼簽章使用者 12-12 決定先觀察：2.1.1 更新到下一版後用 av_probe 看會不會被判。
  做好之前，閘門的 win-client 每跑一次都可能讓上一版再被判。
- **Quest 版改成移植 Frame 版（12-11 決定）** — moonlight-qt 用 Qt for Android 建給 Quest，跟 Frame 一模一樣、列入正式發佈；影片模式只留播放器。
  P0 設計初稿（本機）：行程模型（PCVR 在子行程）、SDL、AHardwareBuffer 影像匯入、Vulkan 1.2 門檻、Android 上 Q_OS_LINUX 也成立。P1 做完是檢查點。
  P6（12-13）：影片模式只留播放器（MediaStore 本機影片庫＋READ_MEDIA_VIDEO、MediaCodec 硬解）、Quest 3 沒有眼動仍固定送正前方的注視點分塊、
  更新下載檔清理都做完並在 Quest 實機驗過；自動半速門檻 Quest 不依更新率縮放（縮小會更容易誤判降速，見 xrcontext.cpp）。
  剩：配戴看注視點位置與接縫、影片庫雷射操作；區網影片庫實測；AHB 零拷貝；VideoView 兩句權限提示沒進 .ts。
- **異色瞳研究借鑒六項（12-12 起）** — 依序：弱卡編一隻眼（§VR-ENC-OFFLOAD，M1 量完、暫不做 M2：host 的 1660 Ti 鎖在 600 MHz，單眼 HEVC p95 約 9 ms，強卡自己編兩眼只要 3.1 ms；D3D12 跨卡搬 NV12 在這版驅動做不到，只能搬 BGRA，約 3 ms。量測程式在 `Sunshine/tools/enc_offload_probe/`，弱卡解除降頻或換卡後再重測）、
  PCIe 鏈路檢查（§VR-PCIE-LINK，2.1.8 已做：門檻 3.0 GB/s，host 與 CachyOS 實機都合格；Windows 判斷不了晶片組）、
  依 swapchain 的 LUID 選卡、1660 Ti 的 NVOF 光流、Quest 照 WiVRn 的行為（無 layer 送黑、姿態全零不送、cylinder 退 quad）、
  無頭 Monado 進到 FOCUSED。PCIe 門檻之後依一卡一眼實測的跨卡流量再調。
- **The Forest 在 Linux 主機的 VR 畫面上下顛倒（12-10 遊戲庫全測發現，使用者決定 2.1.1 之後再處理）** — 自動（單卡）與啟用（雙卡）都一樣；可能是遊戲送的紋理方向（OpenGL 原點或 VRTextureBounds 的 vMin>vMax）在轉換層或我們的 runtime 沒有翻回來。驗：方向正確、其他 Unity OpenVR 遊戲（The Thrill of the Fight、Pixel Dungeon VR）不受影響。
- **一卡一眼做成常駐 server 的正式功能（Linux 先，之後 Windows）** — 雙路編碼／解碼、雙卡 layer 都已能用（12-06 CachyOS 雙 1660 Ti
  真頭盔配戴桌球）。12-07 進 repo 的：layer 原始碼（`Sunshine/tools/linux_vr/dualgpu/`，開源前做過相似度比對）、server 握手時下發
  每款遊戲的 layer 設定與遊戲過濾（白名單 `Sunshine/src/vr/vr_dualgpu_profiles.h`）、場次期間切換 OpenXR／OpenVR／implicit layer 設定檔
  並在收場與 server 啟動時還原（`vr_linux_guard`）、發佈包帶 PTX／runtime／layer／xrizer（`lib/viplestream/vr/`）、server 經 Steam
  開關遊戲與 Linux Steam 收藏庫掃描、雙卡自動判斷＋網頁設定、退路（中途停分眼改第一張卡畫兩眼；第二張卡出錯結束並記失敗紀錄）。
  CachyOS 常駐 server 從 App 清單開桌球的端到端（模擬頭盔）與退路注入都驗過。剩：
  - 真頭盔配戴：從 App 清單選桌球，確認一卡一眼與延遲；退路的頭盔提示文字（模擬頭盔沒有提示面板，沒驗到）。
    一卡一眼＋注視點分塊在模擬頭盔驗過（2.0.472：每眼 1056x2112 兩張圖、90 對／秒、單邊 0、解碼 p95 < 0.8 ms），
    頭盔上的合成（全視野＋注視點兩塊疊回去）要配戴看。
  - 網頁「清除失敗紀錄」實際按一次（需要網頁帳密）；Android／Quest client 的 notice 6（中途改一張卡）——Android 目前沒有任何
    notice 的顯示管道（狀態碼 23／24／25 的提示 2.0.471 已補）。
  - xrizer 原始碼鏡像放 GitHub 固定 tag（發佈時由使用者決定上傳）；IPC 拆跨平台（Windows：DXVK＋OpenComposite＋自己的 runtime）。
  - 12-08 逐款冒煙測試（模擬頭盔，每眼 1440@90）之後白名單多了六款 `smoke` 級（Moss、Moss: Book II、PowerBeatsVR、Toy Trains、
    Tiny Flock、Sword Trip），用保守設定。要升級的話每款做逐像素核對（`VIPLE_MIRROR_MP_VERIFY`）再調顯示記憶體三項；真頭盔每款戴一次。
  - Moss、Moss: Book II：12-08 測試主機兩次整機斷線，後來查明是那台的電源（兩張卡同時滿載的瞬間功耗），與遊戲無關；
    2.0.564 起放回清單，但只限 Linux（Windows 兩張卡沒有分工，見下面）。
  - 兩眼並排的遊戲（Unreal：Moss 兩款）目前幾乎所有 draw 兩張卡都畫（viewport 跨中線，多半是 instanced stereo），第二張卡只分擔
    右眼的擷取與編碼。要省到算圖得認出它的單眼版（像 Unity 那條的 shader 改寫）。先量：`dual-test.conf` 的
    `layer_extra = VIPLE_MIRROR_MVS=2` 看 `MVS-STAT` 的 draw 分類。
  - 有 EULA 的遊戲第一次要使用者自己在主機上接受（All-In-One Sports VR、Pixel Dungeon VR 還沒測到遊戲本體）。
  - **Windows 雙卡（12-10 host 實測，5060 Ti＋降頻的 1660 Ti）**：
    - Moss 兩款裁切正確，但兩張卡沒有分工（`notSplitting`），fps 很低；
    - Assetto Corsa Competizione 右眼明顯比左眼暗（平均亮度約 27 對 51），推測是遊戲的自動曝光在兩張卡上算得不一樣；
    - Sword Trip 在遊戲卸載 OpenXR 時當掉，下一場會自動退回 SteamVR；
    - Tilt Brush 只看到黑底和控制器（使用者 12-11：先不處理）；
    - 頭盔裡的協商提示（notice 7）要戴上才看得到，還沒有人看過。2.0.571 起提示框會自動縮字（原本英文多數要三行、
      超出框被切掉），用 `xr-toast-preview` 把 30 個語系都畫過、全部放得下；實際頭盔畫面等使用者戴上看。
  - 「自動」之後要對所有遊戲走相容階梯（12-10 使用者決定；2.1.1 先只對清單上的遊戲開雙卡）。兩眼一致性檢查（§VR-DUAL-CONSIST）
    與匿名 log 的相容結果（`vrCompat=…:<consist>`）12-13 已做，目前**只記錄、不退回單卡**；CachyOS 兩款遊戲各約 90 秒、0 誤判。
    2.1.68 起驅動層連續兩次確認第二張卡畫錯也寫成 `bad`（原本可能只寫 `warn`）。使用者 12-18 決定：`bad` 只記錄並提示，不改回一張卡。
    對清單外遊戲開放（§AUTO-ALL）2.1.63 已做。
  - CachyOS 12-10 在 2.0.562 出現過一次 Xid 31，之後沒再出現，原因沒查。
  驗：使用者從頭盔的 App 清單選桌球、CachyOS 常駐 server 自動一卡一眼，兩眼同步、延遲不高於單路。
- **§VR-RFI 丟張後作廢參考（Linux host，2.0.482）** — 恢復從等 8 張的波降到一兩張；12-08 配戴「停頓確實縮短，但還感覺得到輕微的停頓」。剩：
  - 參考緩衝 7 張偏緊：真實丟包下回報晚到時 `span` 常落在 5～6，再多就退回 IDR（12-08 一場 110 秒有 2 次）。評估加深
    （每眼 2160 在 HEVC level 5.2 的上限是 8 張含目前這張；要更深得升 level，頭盔硬體解碼器要先驗）或讓 client 更早回報
    （丟張後不等補包逾時就送 LOSS）。
  - Windows host 還是 8 張的波：同一套（`nvenc_base` 已有 `invalidate_ref_frames`）可以接上，要先在 Windows 驗「恢復點起逐點相同」。
  - §FRAME-HOTSPOT-LAN-IDLE（頭盔 2.0.483：host 不會連熱點就暫停熱點）還沒有實際場次驗過；它應該讓連 Linux host 的丟張大幅減少。
  驗：頭盔連 Linux host 每眼 2160 全速，`[VIPLE-VR-HOTSPOT] … paused for this session` 出現、`[VIPLE-VR-LOSS] 10s` 的 lossEvents 明顯少於
  12-08 的每 10 秒 2～5 次、`recover avg` 在 30 ms 內；使用者不再感覺到停頓。

## B. 要寫程式

依優先順序。標「等一卡一眼」的會動到同一批檔案（`session.cpp`、`streaming/xr/`、`video.cpp`），要等那一段提交後再開始。

### §REVIEW-1215 評估後沒修、但判定為關鍵的項目（12-16 分類）

全專案審查留下約 750 條「不修／不成立」，12-16 逐條依影響重新分類（每條讀程式碼判定，再由另一個代理複核）：
絕大多數不修也無所謂（只留程式碼裡的 `§REVIEW-1215` 註解，下次審查不再回報）；下面幾項是確認成立、影響夠大、只是當時沒有條件修的（SV-R015、R047、R073、R076 已在 2.1.29 修掉）。
括號裡是審查批次；每項的說明在程式碼該處的 `§REVIEW-1215 <批次>：不修——` 註解。先列容易做的。

**Qt client**
- **Quest 版：影像轉換等待逾時後，結束串流或換格式可能在 GPU 還在用時釋放資源（R075）** — Quest 正式發佈前處理；要 Quest 實機。

### 主機（Sunshine）

- **喚醒後馬上開 VR 時自動挑卡（§PROBE-SLEEP 沒涵蓋）** — 桌面串流的探測已處理「剛醒來、顯示器還沒回來」（2.1.53）；VR 的探測不開桌面顯示器，
  但自動挑卡會看哪張卡接著顯示器，剛醒來時可能挑錯。另查：VR 串流超過 15 分鐘時，一般使用者的 Windows 會不會因為閒置睡著（現在只有開始的 5 分鐘有防睡要求）。
- **Steam Controller 的震動沒有轉送** — 控制器的震動走 output report（0x80～0x89），host 的虛擬裝置沒有宣告這些編號，也沒有往 client 的路徑（讀程式碼得到，
  要先用實機確認 Steam 的震動測試確實沒感覺）。要改驅動描述符（驅動升版、重簽）、server 轉送、能力位元與 client 寫入。
  同一次改驅動時一起做：驅動收到 feature 回應時不比對是不是目前這個請求的，逾時也會把上一個請求的回應交給 Steam。
- **Linux 同場自救待實機觸發（§CAP-HEAL，2.1.55）** — KMS 擷取連續 4 張匯入失敗就重建：先重選來源與螢幕，第二次改由擷取端讀回記憶體；最多 2 次，滿 120 秒且成功 60 張才歸零。
  單元測試與 Linux 編譯通過，正常場次沒有誤觸；真的匯入失敗還沒遇過。驗：內顯接螢幕＋NVENC 的主機，8-bit 場次在 `step=cpu-copy` 之後有畫面，10-bit 場次重建 2 次後停止。
  已知限制：CUDA 的記憶體路徑只收 8-bit 4:2:0（10-bit、4:4:4 與 Vulkan 編碼沒有讀回可用）；切成讀回之後整場不切回。
- **平面向量選卡提示跟著場次走，待實機驗（§FLAT-MV-HINT-SESSION，2.1.55）** — 提示改記在這一場自己的編碼裝置上。驗：同一場中途有別的 client /launch，再改幀率或碼率，不出現 `Vulkan compute device moves to`。

### client 共用網路程式（moonlight-common-c，Qt 與 Android 兩份要同步）

- **MP-QUIC 送出丟包率已改算法（§Q-LOSS-ACKONLY，2.1.55），剩真的丟包時會不會換路** — picoquic 把等不到確認的純 ACK 封包也記成遺失。
  Pixel 5 區網 60 秒：`lost=1835` 裡 `ackOnly=1825`、`spur=11`，扣掉後是 0，不再印 `§Q-LOSS-RXCHECK`。
  驗：兩條路徑都在時，對載影像的那條注入約 80% 丟包仍會換路，並記下秒數（模擬：與舊算法幾乎相同，約 4～5 秒）。
- **picoquic fork 分開計數純 ACK 逾時** — 現在由 client 在 prepare 前後數待確認清單（`QuicAckOnlyWatch.h`）。下次本來就要動 fork 並重建 Android 程式庫時，改由 picoquic 直接提供計數。
  server 端 §Q-STICKY-ESCAPE 用同一組含純 ACK 的計數，影響沒量，屆時一起改。

### Qt client（Windows／Linux／頭盔）

- **雙顯卡補齊單顯卡有的功能（12-20 使用者決定：單顯卡有的雙顯卡都要做，不以測試機的顯卡強弱決定）** — 2.1.55～2.1.62 做完並上真頭盔的：補幀、主機協力向量（§VR-DUAL-MV）、
  算圖比例與自動調整（§VR-RSCALE-RT）、相位鎖定與中途換更新率（§VR-RT-PACE）、平面層兩眼各畫（§DUAL-QUAD）、非分塊直讀 YUV（§VR-YUV-DIRECT）。還沒做的，依序：
  - Windows 雙卡時遊戲內影片不見（§VR-DXVK-SHARE 程式已在，差主機實測）；Quest 的一幀兩張。
  - 雙顯卡 AV1（§VR-DUAL-AV1）：2.1.68 已併入，兩張卡都能編、頭盔也能開兩個 AV1 解碼器時才用。真頭盔驗過條件不成立時與之前相同；
    測試機沒有兩張都能編 AV1 的組合，真正用 AV1 的場次沒驗到。
  - 遊戲自己提供的向量（DLSS）在雙顯卡做不到：雙顯卡場次的 Direct3D 11 一律由 DXVK 轉成 Vulkan，遊戲因此不會載入 DLSS，沒有向量可拿。
    單顯卡走 SteamVR 的場次照舊可用。ACC 對照過：換成 DXVK 後遊戲選單只剩一般抗鋸齒。
- **2.1.63 做完並上真頭盔的（12-20）**
  - §VR-LATCH-ONTIME（只用準時的影像修相位）：Windows 主機桌球 11 分鐘，`lockR` 中位 0.50 → 0.84、最低 0.09 → 0.61、滑拍 447 → 64 次。
    前後各一場，而且這場影像幾乎都準時，改善不能全歸給濾掉晚到樣本；要再跑一場確認。
  - §VR-CUDA-TUNE（`nvenc_*` 傳進 CUDA 編碼器＋編碼時間把關）：`nvenc_preset = 4` 時只有較慢的那張降到 P1；P7＋full_res 兩張都降到 P1，整場維持雙顯卡。
  - §VR-SINGLE-TILES／§VR-SINGLE-MV（Windows 單顯卡 runtime）：HEVC、AV1 各一場 72 fps、沒有遲到的影像；頭盔用主機向量時補幀運算中位 2.95 ms（自己估約 5～7 ms）；
    注入延遲後停用、60 秒冷卻後恢復。
  - §AUTO-ALL（自動開放給所有遊戲）：Windows 主機桌球注入 `bblank:3`、`bfreeze:20` 改用一張卡、`badeye:3` 只提示 `EYES-DIFFER` 並繼續用兩張，注入都不留失敗紀錄；
    CachyOS 用「自動」開 Real VR Fishing（清單外）選了兩張卡，反作弊掃描 51 ms、沒有發現。
    注入 `bblank`、`badeye` 的秒數要小於 8：驅動層開場 8 秒核對一次，之後每 180 秒一次，晚於 8 秒就等不到。
    剩：有反作弊的遊戲在 Linux 自動用一張卡，沒有實機驗到。
  - Linux 完整單元測試：2728 項通過、16 項略過；只剩 `ValidateEncoder/software` 失敗（容器沒有 `/dev/dri`，12-18 就這樣）。
    順手修了 relay 測試的假伺服器：關閉順序讓新 socket 拿到同一個 fd 編號，偶爾整個測試程式停住不結束。
- **2.1.63 上機看到、還沒處理的**
  - 相位鎖定有時不穩（`host=ontime`，桌球 `lockR`：CachyOS 0.07～0.76、Windows 單連線 0.69～0.88、Windows 多連線 0.40～0.85、單顯卡全速 0.92～0.97；每種條件只有一場）。不是作業系統或線路造成。
    兩個重置時機的錯 2.1.68 已修（載入期的積分帶進遊戲；單格週期跳動被當成換更新率）。
    **主因是估相位的方法**：v2 把每一筆樣本各自折返再平均，兩成左右的影像剛好錯過取用時機時，平均值正好等於目標，控制器停在假的平衡點。
    雙顯卡半速補幀（Windows 主機、每場 130 秒）：v2 目標 40% 三場晚到 19.6～22.2%、每 10 秒補不到 93～109 張；v3 目標 50% 兩場 5.7～5.8%、24～25 張。
    同一場每 60 秒切換（2.1.68）：半速 27.2% → 11.9%、114 → 26 張；雙顯卡全速 4.6% → 0.3%、80 → 7.5 張，延遲中位多 2.1 ms（目標較大）。
    進行中：v2 改用最近 7 筆的環狀中位數（v3 的估法），保留 v2 的補緩衝與過場重置；目標值用同場切換的結果決定。
    驗：新 v2 與 v3 同目標同場比較不輸；單顯卡全速不退步；補一場 CachyOS 半速（先前 `lockR` 最差）。
  - 開場約 10～20 秒內，Windows 雙顯卡桌球每場有 3～17 張左右眼內容差一張（GRIP 0 張、CachyOS 0～1 張），進遊戲後就沒有。正在錄位元流逐張比對找原因。
  - ACC 雙顯卡會因第二張卡顯示記憶體不足（6 GB）改由第一張卡畫兩眼，照設計運作、有提示；先觀察，不處理。
  - 單顯卡補幀的傾印：球網上緣與桌面中線有斷續。傾印時頭盔不走直接使用主機向量的路徑，要先確認正式路徑是否也有。
- **2.1.64～2.1.65 做完的（12-20）**
  - §VR-SRVMV-PAUSE：「自動」模式主機停用向量的 60 秒，單顯卡也改回頭盔自己估。真頭盔驗過：暫停期間補滿 98～100%（原本 0），每張約 5.75 ms；恢復後馬上改回用主機的。`server` 模式照舊只有重投影，也驗過。
  - §DUAL-CONSIST-CLEARED：縮圖比對誤判、驅動層核對為相同時 outcome 寫 `consist=cleared`。真頭盔驗過（把相關門檻調到必定誤判，核對相同後寫 `cleared`；`badeye` 注入仍是 `warn`，不會被排除）。
- **雙顯卡補齊：上機還沒驗到的**
  - §VR-DUAL-MV：主機向量與頭盔自己估的畫質比對（含分塊與 1/8 格、左右眼交界）；和 `vr_fruc_srv = disabled` 同場對照編碼時間。
  - §VR-RSCALE-RT：顯示卡真的撐不住的設定連跑三場，看 `down` 之後停住不來回。CPU 瓶頸的情形 2.1.62 已驗（GRIP 先前被誤降到 90%，現在判成 `hold-not-gpu` 並升回 100%）。
  - §VR-RT-PACE：GRIP（Windows、約 40 fps）用 2.1.63 重驗；遊戲跟不上時要維持格線、積分不可再漂。
  - 中途換更新率：這支頭盔的面板不跟著 SteamVR 設定換，client 正確退回半速補幀；主機端實際切換沒驗到。
  - §DUAL-QUAD（GRIP 在 Windows 主機兩眼都有選單與標誌、視差一致，每張 CPU 約 0.7 ms；注入第二張卡裝置遺失後由第一張卡接手，選單照樣兩眼都在、補幀不中斷）：沒驗的是一款 Vulkan 遊戲、Linux 主機。已知不畫：圓柱／天空盒／equirect、第二個投影層、只有平面層的幀、未預乘 alpha 又墊在投影層下面、
    Vulkan 遊戲從別的 queue 複製眼睛。看 `[VIPLE-XR-QUAD]` 的 `other layers` 統計再決定。
- **VR 啟動的其他幾段（12-13 量測）** — 依省下秒數：
  - 介面保留 XrInstance、同行程串流直接沿用：§XR-APPKEY 之後只剩約 1.0～1.1 秒可省（保留 instance 約 0.25 秒，其餘是子行程 0.35 秒＋SteamVR 換 app 轉場 0.52 秒，要 Frame 改同一行程才拿得到；12-14 評估）。
    要整個改掉子行程模型（單一實例鎖、熱點還原、當掉隔離、action set 只能綁一次、READY→FOCUSED 判斷、跨場解碼緩衝洩漏靠行程結束清），風險高，降優先。點遊戲到能玩約 10 秒，主要卡 host 起遊戲 6.4～7 秒。
  - host 起遊戲分段（12-14，冷啟動 3 場，`[VIPLE-VR-LAUNCHT]` 一行列出）：接受→遊戲成為 active 7.9 秒，其中 steam:// 之後 Steam 啟動步驟 1.4～1.7 秒＋遊戲自己 4.1～4.3 秒改不了；
    WAIT_HMD 前先送 steam:// 試過只省 0.1 秒（Steam 等 SteamVR 介面），已拿掉。/launch 先回應改背景探測評估後不做（VR 回應的 codec／recovery／irFrames 要探測結果、2D 的 RTSP DESCRIBE 也讀它，能平行的只有 0.07 秒）。
    12-14 §PROBE-CACHE-2D：2D 改沿用探測快取＋一次複驗，host 探測 0.96～1.65→0.23～0.55 秒、ServerCodecModeSupport 與改前相同。
    沒驗：複驗失敗退回完整探測的實機路徑、開機 300 秒閘門、Linux 的其他擷取後端（2.1.47 起 KMS 擷取會存也會命中，CachyOS 桌機已驗，見 C 節「12-19 夜～12-20」那一條；其餘後端仍不快取，見上面「主機」）。
  - host 編碼器探測（§LAUNCH-FAST，12-13 做了）：選卡改用硬體指紋快取、探測結果落地 `config\vr_probe_cache.txt`（鍵含 GPU／驅動／
    server 版本／編碼設定，命中仍同步複驗一次），服務重啟後第一場 `/launch`→接受 1605→約 500 ms。剩：Linux 沒建沒測、Frame 上沒量。
  - client 解碼器探測快取：開發機本來就只要 74～90 ms；兩次探測都有用到（AV1 串流、HEVC 給 §VR-DUAL-OFFER），跨場快取又違反
    §REVIEW-1204，要做只存硬解成功的結果、鍵含偏好，並在 Frame 上驗。serverinfo 與 XR 並行要改架構（Launcher 先建 XrContext）。
  - 另案：上一場收掉約 40 秒後再開，host 送了 steam://launch 但 46 秒遊戲都沒起來（`result=aborted`、`streamed=0`）。

### Android

- **§RELEASE-GATE 剩下沒驗的（2.1.56；Pixel 5 結束後 0.4～1.1 秒點一次就開場 3/3，等 0.5 秒）** — 別台裝置在跑時仍開選單、等待時按返回、主機延後處理 /cancel 超過 30 秒、Quest、Qt 結束後馬上再開。
- **狀態面板「補幀暫停」的譯文寬度還沒看過** — 在 Linux 或頭盔上跑 `xr-status-preview`，確認 30 語系放得下。
- **Android 未翻譯的英文訊息（2.1.65 已改成字串資源，56 句、28 個語系）** — 剩：實機看一次各訊息；Android 12 以下若 app 內選的語系跟系統不同，用 application context 取的訊息可能是系統語系。
- **Quest 的雙顯卡** — 2.1.65 起 AhbImporter 每眼一組目標，右眼不再蓋掉左眼；實機還沒驗。驗過才能拿掉 Android「不提一卡一眼」的限制（§REVIEW-1213 H14）。
- **下一版 release notes 寫明：舊的 Debug 版 Android app 不會原地升級，要重裝重配對** — 套件名稱不同。

### Linux 安裝與建置


### 測試工具

- **網路回歸框架改用 host 端注入** — 12-13：開發機當 client 的 2D 案例已改成 host 注入（`run_devclient.sh`、`lib/hostblock.sh`
  排程計時一定移除；FG-1/2/3、SF-1/2、SAN-1），使用者使用狀態的守衛拿掉、改成 agent 之間看 `/serverinfo` 協調。剩：頭盔案例還是舊流程
  （改完只做過語法檢查）；Windows host 做不出「只擋出口」（防火牆擋不到進行中的 UDP、QoS 會漏包），要撐大 RTT 的案例改用 Linux host 的 tc。

## C. 只差驗證（程式已在）

無人場次就能做；驗完整條刪掉，發現問題改開成 B 的條目。VR 一律用桌球（Eleven Table Tennis），2D 用 REMNANT。

### 2.1.29 第四批（12-18 夜，小米平板回報，程式已在）
- **補幀跳格（§DISP-RATE-WATCH＋§FRUC-HZ-MULT）** — 平板（Android 16、144 Hz 面板）log：串流中螢幕實際 120 Hz、補幀照 144 fps 輸出；
  host 那邊 72 fps 找不到 72 Hz 挑了 90 Hz。client 改成串流中看實際更新率、跟不上就請主機降幀率並記住給下一場；host 改挑整數倍。
  host 已部署並驗過（36 fps → 144 Hz）。**差：平板裝 2.1.29 APK 後，第一場應看到 `host 72 -> 60`，第二場開場就是 60＋顯示器 60 的整數倍。**
  中途降幀率時 host 的顯示器模式不會跟著換（144 Hz 配 60 fps 仍不均），只有下一場才完全對；要不要讓 host 中途也換顯示器模式另議。
  12-19 Pixel 5（90 Hz 螢幕，2.1.46；host 2.1.44）驗到：監看有啟動（`watching display rate: host 30 fps, output 60 fps`，每 10 秒量到 58～60 fps，沒有誤判降幀）；
  host 對 30 fps 找不到模式時挑 60 Hz（`dd mode snap … @ 60Hz`、擷取 `verdict=ok_dup`）。仍沒驗：串流中降幀率並記住給下一場——Pixel 5 的螢幕更新率高於補幀輸出，觸發不了，要平板。
- **Ctrl+Alt+Shift+S（§STATS-TOGGLE）** — Android 原本沒有這組快捷鍵，補上（按下就切換）。使用者說「一開始可以」的部分程式碼解釋不了，
  看新版 log 的 `[VIPLE-OVERLAY]` 判斷。
  12-19 找到一個會讓它「一陣子後失靈」的機制並改掉（未建置、未在實機驗）：按過一次組合鍵後程式進入「等修飾鍵全放開」的狀態，期間 S 一律被吃掉不切換；
  修飾鍵的放開事件只要被系統攔走一次（系統快捷鍵、切視窗），自己記的修飾鍵就一直是按著，等待狀態永遠不解除，之後每次按 S 都沒反應、其他按鍵的按下也送不到主機。
  改法：S 按下就切換、不進等待狀態（按住三個修飾鍵連按 S 每次都切換）；每個按鍵事件用系統回報的 metaState 清掉殘留的修飾鍵（`[VIPLE-OVERLAY] modifier resync: …`，
  裝置的 metaState 不可信時印 `metaState lacks the modifier being pressed` 並停用）；失去焦點時一併取消等待中的組合鍵。
  已驗（12-19，Pixel 5、2.1.35，adb 注入按鍵）：連按兩次組合鍵開、關各一次（舊版第二次會被吃掉）；Ctrl+Alt+Shift+Q 照常結束串流。adb 注入的按鍵不帶 metaState，
  程式正確判成不可信並停用校正（`metaState lacks the modifier being pressed`），所以**「清掉殘留修飾鍵」那條路要實體鍵盤才驗得到**。
  **差：平板裝 2.1.35 實機確認。** 是不是使用者遇到的那個原因仍要靠平板的 log（`modifier resync` 有沒有出現）。
  12-19 夜 Pixel 5（2.1.46）再驗：連按三次各切換一次（`perf overlay visible=1`→`0`→`1`），後面三場各按一次也都切換。
  仍沒驗：清掉殘留修飾鍵與「按住三個修飾鍵連按 S」（都要實體鍵盤）、平板實機。
- **勾延展仍上下留白（§ASPECT-1610）** — 程式三條畫面路徑都有遵守延展；加了 `[VIPLE-ASPECT]` 版面紀錄、外接觸控板頁留下的長寬比在
  延展時清掉、GLES 補幀沒勾延展時只畫左下角的 viewport 修正。等新版 log 定案。遊戲下方破圖：host 擷取與編碼都是 1920x1200，
  是遊戲自己用 1920x1080 畫（請使用者改遊戲內解析度）。
  12-19 Pixel 5（19.5:9）驗到：延展開／關 × 補幀開／關四種組合的版面都對（延展開填滿螢幕、延展關 16:9 置中；GLES 補幀沒勾延展時是完整畫面，不再只畫左下角）。
  仍沒驗：平板 16:10「勾延展仍上下留白」本身（要平板的 log）、外接觸控板頁殘留長寬比那條。

### 2.1.37（12-19，先前代理發現、還沒處理的五項；五個代理調查＋五個獨立複核）

- **傳輸 token 改用密碼學亂數** — 原本 16 個位元組全由一個 31 bit 的種子決定。影響小（七個傳輸端點都要配對憑證、也核對 token 所屬的 client），屬縱深防禦；
  改成 16 位元組 `RAND_bytes`、外觀不變（client 當不透明字串）。2.1.38 起 log 裡的 token 一律只留前 8 碼（原本有兩行印完整的）。單元測試通過；實機要從托盤發起傳輸，沒驗（新舊 client 各傳一次）。
- **Linux 平面串流的 Vulkan 運算選卡對齊擷取／編碼器** — 原本同類型裡取 Vulkan 列舉的第一張。改成只在類型並列最高的裝置之間對齊：先擷取、再編碼器的 DRM 節點，對不上照舊；
  每次建立平面擷取先清掉舊提示。CachyOS 2.1.37 實測（兩張同型獨顯；螢幕接在第二張、KWin 與編碼器在第一張）：
  啟動探測走 KMS，運算先跟著擷取選到第二張（`pick=capture-drm-node`）；場次改用 KWin 虛擬螢幕（這條擷取不發布提示），運算靠編碼器提示移回第一張
  （`moves to the encoder-drm-node GPU`），第二場起不再換。也就是**這台的穩定狀態和改前相同**，只多了重啟後第一場開場重建一次運算裝置（約 0.8 秒，期間本來就在送黑畫面）。
  「先對齊擷取」只在啟動探測看到，真正用 KMS 擷取的場次沒跑；KWin 虛擬螢幕擷取沒有發布提示（它的畫面來自 KWin 的主卡）。單卡機器的回歸沒有機器可跑。
  一獨一內的機器刻意維持原行為（內顯算向量幾乎必定超支），要不要讓內顯也能被對齊等有那種機器量過再決定。
  12-19 夜 CachyOS 桌機：2.1.46 在意外跑到的 KMS 場次沒有重選卡（對齊在一個行程內只做一次，整份 log 沒有新的 `pick=`／`moves to`）。
  2.1.47 改成每個場次建立前照當下的提示重判（§FLAT-MV-SESSION，見「12-19 夜～12-20」那一條），虛擬螢幕三場都印 `session device check: act=keep`
  （重啟後第一場是 `moves to the encoder-drm-node GPU for this session`）。仍沒驗：真正走 KMS 擷取的場次會不會搬到螢幕那張卡、搬過去後匯入成不成功（沒有 KMS 場次可跑）。
- **網頁帳密的跨執行緒讀寫：重查不成立** — 寫入與 `nvhttp::save_state` 的讀取都在同一把鎖內，其餘全在網頁介面唯一的 io 執行緒；程式碼留 `§REVIEW-1219` 註解寫明前提，登記簿更正。
- 上傳殘留檔見「2.1.29 網路與審查修正」那一節；FFmpeg nvenc 升碼率送 IDR 是下一條（程式已做完，12-20 從 B 節移來）。
- **Linux 的 FFmpeg nvenc 升碼率也送 IDR：回升在控制端合併成較少次（§NVENC-FF-RAMP，2.1.38 起程式已在；12-20 從 B 移來）** — FFmpeg 的 `*_nvenc` 改碼率一律重設編碼器並強制 IDR（寫死、Linux 用預編譯 FFmpeg 改不了），
  升、降各一張；Windows 原生 NVENC 預設不送。調降不能延後。12-19 一版在 `video.cpp` 留值的修補被複核擋下（控制端以為已套用的值和編碼器實際值會分開，壅塞時降碼基準偏高）。
  程式已寫（§NVENC-FF-RAMP，規則在 `Sunshine/src/nvenc_ff_ramp_policy.h`、測試 `test_nvenc_ff_ramp_policy`）：編碼端經 `abr_signals` 發布「改碼率會強制 IDR」旗標，
  `stream.cpp` 的 `run_abr_aimd` 對平面場次的回升多一層合併（距上次送出不到 2 秒不送、到 1.5 倍或滿 5 秒才送；調降與頂到上限的最後一步照舊），
  所有送出碼率事件的地方都更新「上次送出時刻」，`applied` 維持真的送出過的值。**還沒驗**：要 Linux NVIDIA 主機＋會塞的線路，看 `[VIPLE-ABR] linux nvenc: ramp held` 與回升期間的 IDR 張數；
  回升一步變大（最多 1.5 倍）會不會更容易升過頭也要在那裡看。經 relay WebSocket 的場次與 Tailscale 中繼還原不走這層。根治是 Linux 平面串流改走原生 NVENC。
  2.1.39 複核修正：丟包但不降碼的分支原本會把 target 收回 applied，合併時等於把好幾秒沒送出的回升整段清掉（模擬：零星掉包的 Wi-Fi 上回到上限從約 21 秒變 37～61 秒，送出次數卻沒少）；合併中改成不收回（`loss_hold_target`），旗標為假與 VR 逐位元不變。
  單元測試 19 項＋`test_session_rules` 15 項在開發機通過；開發機 server 2.1.39 啟動沒有 `linux nvenc` 字樣（Windows 旗標為假）。
  12-19 晚起 Linux 容器建置通過；CachyOS 桌機 2.1.46、2.1.47 每場開場都印 `[VIPLE-ABR] linux nvenc: <codec>_nvenc forces an IDR on every bitrate change; ramp-ups are merged on the control side`（HEVC 與 H.264 都有），`ramp held` 0 筆（區網 RTT 1 ms、丟包 0，沒有任何降碼）。
  **只差會塞的線路**：外網或 Tailscale 中繼串一場，看 `ramp held` 與回升期間的 IDR 張數、回升一步變大會不會升過頭。

### 2.1.35（12-19，匿名 log 登記簿未修的六個問題；六個代理調查＋六個獨立複核，程式已在）

線上的 89 份報告 12-19 已刪（本機 archive 照留）。登記簿現況：LD-014 併入已修的 LD-013；其餘五個改了程式但都**維持未結案**，等新版的 log 回來才能定案。

- **LD-020 結束串流後馬上再點同一個 app 失敗（§RESUME-STALE）** — client 照快取的執行中 app 送 `/resume`，主機已經沒有 app 在跑、回 503，client 沒有退路直接顯示錯誤。
  改成收到 503「No running app to resume」就自動改送 `/launch` 一次（`[VIPLE-RESUME] … retrying as /launch`）。單元測試 37 項通過。
  另一種模式（`/launch` 立刻 UnknownNetworkError）定不出原因，錯誤行加了 `[VIPLE-HTTP] httpStatus／encrypted／detail`。12-19：開發機 2.1.35 client 對 host 正常啟動不受影響；**新分支沒重現到**——命令列的 `stream` 每次都先重新查主機狀態、client 又只能開一個，製造不出快取過期，要從介面操作（結束後 3 秒內再點同一個 app）才會遇到。
  2.1.36 補上另外三條路徑：Qt 經 relay（最容易遇到：只能走 relay 時 12 秒才問一次主機狀態，而且 2.1.35 的直連修正改送 `/launch` 失敗掉到 relay 時又會照快取送 `/resume`）、Android 直連、Android 經 relay。
  Android 單元測試 12-19 跑過（`build_android.cmd --unit-test`，137 項全過，含這次的 17 項）；**三條都沒有實機重現**（relay 要在主機只能經 relay 連到的網路下測）。
  回歸（12-19，2.1.36）：開發機 client 對 host 與 CachyOS、Pixel 5 對 host 的正常啟動都沒壞。
  12-19 夜 Pixel 5（2.1.46）：Android 直連的新分支仍沒重現——返回鍵結束後 0～0.3 秒內再點同一個 app 三次，點擊都沒有開出場次
  （場次結束到送出 `/cancel` 只有約 0.55 秒，app 清單剛回來時的點擊又沒反應，見 B 節「Android」），沒有任何 `[VIPLE-RESUME]` 行；約 12 場正常啟動沒壞。
  這條分支以單元測試為準，或做 host 端延後處理 `/cancel` 的注入才驗得到；經 relay 的兩條仍沒驗。
- **LD-019 nvprefs「打不開上次異常結束留下的 undo 檔」** — 程式把「檔案被別的行程開著」也當成打不開並印 Error，而且不印錯誤碼。
  改成被開著只記 Info（`[VIPLE-NVPREFS] undo file is open in another process`），其他錯誤多印 CreateFileW 錯誤碼。現場那次的錯誤碼未知。已驗（12-19，host 2.1.35）：服務執行中另跑 `--restore-nvprefs-undo`，印的是新的 Info 行、沒有 Error。
- **LD-011 查詢顯示路徑失敗（ERROR_INVALID_PARAMETER）** — 系統當下沒有任何顯示路徑時仍用數量 0 去查，Windows 固定回這個錯誤（開發機實測）。
  0 條路徑改印 warning（`[VIPLE-RES] Windows reports no display paths`），其他失敗多印 `paths=N modes=M`。只是分類＋診斷。12-19 第二輪查過：**VipleStream 的 VR 開場與收場沒有任何一步會動螢幕**（VR 不套用顯示設定、SteamVR driver 不向 Windows 宣告螢幕、開場只寫 SteamVR 的三個設定值）；
  那台是實體電視，螢幕可能在開場前後就不見（開場取不到預設音訊端點等三個跡象），原因仍未定。2.1.36 起 VR 場次在開場前、進串流前、之後每 10 秒讀一次啟用中的顯示路徑數，
  有變才印 `[VIPLE-RES] vr session: active display paths A -> B phase=… idleS=…`。已驗（12-19，host 2.1.36，開發機模擬頭盔 60 秒）：開場印一行 `-1 -> 1 phase=precheck … idleS=2686`，之後數量不變沒有再印；路徑數變動的那一支在虛擬螢幕的主機上測不到。
  2.1.37：基準值改在各路徑分岔之前取（`phase=start`），雙顯卡（Windows runtime）路徑也加了每 10 秒的取樣；host 驗過 `phase=start` 那一行，雙顯卡路徑沒跑場次。另一個發現：平面擷取會要求螢幕保持開啟、VR 擷取沒有——要不要讓 VR 場次也保持螢幕亮著是取捨（整場 VR 螢幕都亮），**等使用者決定**。
- **LD-012 顯示拓撲還原失敗** — 存檔的拓撲指到已經不在的螢幕，每次還原（啟動、開場、結束）都失敗並印兩筆 Error。改成先比對裝置清單、缺裝置就不呼叫，印一行
  `[VIPLE-DD] revert: saved initial|modified topology … not present now`。**存檔殘留本身沒解**：裝置永久消失時何時放棄存檔會改變「螢幕回來後要不要還原」，待決定。
  同一筆裡另一件（1280x720 套不上 VDD）可能已被 2.0.434 的解析度對齊修掉，未證實：目前 main 在有指定裝置、裝置已啟用、列舉得到模式時會先對齊到模式表（那一場符合），但沒指定裝置、裝置還沒啟用、模式表空、模式在表裡仍被拒這四種仍會原樣送出或失敗。
  開發機正式 server 換 2.1.36 後看過 log：這台沒有殘留的顯示存檔，A 的新分支在自己的機器上碰不到。
  2.1.36 起套用顯示模式失敗時印 `[VIPLE-RES] dd mode apply failed …`（要求的解析度與更新率在不在表裡、最接近的 4 個）；單元測試 19 項通過。
- **LD-018 關閉時 10 秒沒結束被強制終止** — 定位不到單一原因，範圍縮到 VR 服務收尾與三個 join（nvhttp／confighttp／rtsp）。
  收尾每一步加 `[VIPLE-SHUTDOWN] step=…`，強制結束時印 `forced: main thread stuck at step=…`。只有診斷，沒有改收尾行為。已驗（12-19，host 2.1.35）：重啟服務時處理常式四行、三個模組的 join 行、main 的九個步驟依序都有，整段 0.4 秒。CachyOS（SIGTERM）也驗過：七個步驟齊全、0.2 秒結束；啟動途中被停的那種只有處理常式四行（走的是啟動中斷的提早返回，正常）。
  順帶看到 CachyOS 的 server 從 systemd 啟動到第一行 log 固定約 5 秒：查到是那台本機的包裝腳本自己有一行 `sleep 5`（等桌面工作階段就緒），不是程式的問題，不改。
  12-19 夜再看 CachyOS 桌機既有的 log（2.1.38 跑約 6 小時、多場串流後的停止）：收尾步驟齊全、約 2 毫秒走完，`forced: main thread stuck` 0 筆。

### 2.1.29 第五批（12-19，匿名 log 分析，程式已在）
- **協力補幀嚴重超標快速停用（§FRUC-SRV-SEVERE）** — 平板 22:07 那場（連的不是 host／CachyOS／開發機）：協力補幀一開，主機向量成本 28～65 ms
  （72 fps 預算 13.9 ms），主機出幀從 69 掉到 30～50 fps、主機延遲 p50 13→50～68 ms，每次要 15 秒以上才停、重試又卡約 20 秒，是「補幀跳格」的另一個來源。
  成本超過整幀預算連續 3 秒就停（其餘照舊 15 秒）。單元測試 17 項通過。驗：`flat_fruc_srv_test_delay_ms` 設大於一幀預算，停用應在開場約 6 秒（暖機 3＋3）出現。
  已驗（12-19，Windows host）：診斷延遲 40 ms、預算 33.3 ms（137%）時，就緒後 6.3 秒停用（`retry in 60 s`）；原本要約 18 秒。
- **匿名 log 登記簿整理** — LD-044／LD-010 的「復發」都是誤判：前者是自己筆電的 WARP 真的走通道（MTU 1280），警告行 2.1.29 起帶介面 MTU，
  規則只比 MTU≥1400（2.1.14 修的 PPPoE 那類）；後者是 403 session 屬於另一台（對話框已顯示原因）與連線中途切出 App。拆出 LD-046～053（多為 benign）。
- **平板 2.1.29 實測（12-19 早上，37 分鐘）** — 主機 60 fps、顯示器 60 Hz，平板補到 120 fps 配 120 Hz 螢幕（實測 119～120），每 10 秒 600 張、pacerDrop 0、主機延遲 p50 約 5 ms，協力補幀全程開著（每 10 秒 600/600 張都用主機向量）。之前 72 fps 那場是 pacerDrop 與主機開關協力補幀輪流出現。
  但上傳的 log 只剩最後 6 分鐘：小米的系統 logcat 緩衝區小，開場（`[VIPLE-ASPECT]`、`[VIPLE-REFRESH]`、記憶值）都被蓋掉，延展留白與效能視窗仍無法判斷。
- **長場次的 log 整場保留（§LOGDROP-REC，2.1.30）** — 串流畫面一開就用 `logcat --pid` 把自己的 log（同上傳的過濾規則）寫進私有資料夾：開頭 256 KB 固定保留、後段兩個 512 KB 檔輪替（丟掉的寫一行 `recorder dropped N bytes`）。場次結束上傳時讀這份再接上結束當下的 logcat（重疊只留一份）；當機的話下次啟動上傳時一起帶上一個行程錄的檔案。取代同日稍早只存開場 20 秒的快照。單元測試 11 項通過。
  **差：平板裝 2.1.30 串一場長的，上傳的 log 應從開場的 `[VIPLE-ASPECT]` 一路到結束；log 裡要有 `[VIPLE-LOGDROP] recorder started`。**
  12-19 Pixel 5：這支手機的「自動傳送匿名 log」是關的，約 12 場下來整個行程沒有任何 `[VIPLE-LOGDROP]` 行（沒同意就不錄、不傳，成立）。
  仍沒驗：整場錄製與上傳時機——要使用者同意在 Pixel 5 開這個開關串一場（D 節），或平板的長場次。

- **Linux client 按下開始要等十幾秒（§AV1-HW-GATE，2.1.32）** — GTX 1660 Ti 沒有 AV1 硬解，client 每場卻把各種硬解路徑整套建起來試二十幾次才放棄：
  實測開場 15.7 秒裡 13.5 秒花在這裡（主機啟動只要 0.5 秒），最後用的是 HEVC。改成先查 Vulkan 擴充，確定沒有就跳過（只限全部是 NVIDIA、驅動 560 以上，
  其他情況照舊實測）；FFmpeg 內建的 `av1` 沒有軟體解碼，也不再拿它當軟體解碼器試。單元測試 14 項通過，判斷程式在該機器上單獨執行結果正確（0.18 秒）。
  已驗（12-19，CachyOS 2.1.32 實際串流）：準備階段 14.3→0.86 秒，按下到解碼器就緒約 15→2.1 秒，HEVC 仍是硬解。沒量過：Windows 的 Vulkan 優先路徑在沒有 AV1 硬解的卡上會不會同樣慢。
- **沒有 ReBAR 的顯示卡 RIFE 補幀永遠載入失敗（§RIFE-SMALLBAR，2.1.33）** — 中間緩衝共 250.8 MB 全放在 CPU 可寫的顯示記憶體，沒有 ReBAR 時那塊只有約 246 MB，
  每次都退回 block-match。改成只有 GPU 會碰的放一般顯示記憶體（248.6 MB），CPU 可寫的剩 2.3 MB；有 ReBAR 照舊。開發機兩種配置各跑一次 vs-ncnn 比對，輸出相同、都 PASS。
  同時：只解測試幀的實例不再載入 RIFE。**差：CachyOS（1660 Ti）補幀後端選 RIFE 串一場，log 要有 `BufferPool … small BAR` 與 `init OK`，並看幀率撐不撐得住。**

### 2.1.29 第二批（12-18 晚，程式已在，差實機）
- **MP-QUIC 場次證明（R020，§Q-SESSION-TOKEN）** — server 在 RTSP DESCRIBE 給 nonce（`a=x-viple-quic-proof:`），client 在 ANNOUNCE 宣告支援，
  QUIC 握手後在 stream #0 送 HMAC(rikey, nonce)；server 驗過才把連線綁到場次、才送影像，失敗或 10 秒沒送就關（0x5150）。舊 client／舊 server 照舊、log 標 `unverified`。
  單元測試兩端通過。驗：Pixel 9 或開發機 client 開 MP-QUIC 連 host，server log 依序出現 `negotiated`→`waiting`→`verified`；多路徑、§Q-STALL-FALLBACK、同一台重開照舊。
  已驗（12-18）：開發機 client `--quic` 區網、Pixel 9 經 Tailscale 各一場，host 依序 `negotiated`→`waiting`→`verified`、串流正常。剩：舊 client 對新 host 的 `unverified` 路徑沒實跑。
  剩：同一個 NAT 後兩台都通過驗證仍以 IP 為 key 互蓋（SV-R020）；host 沒給憑證指紋時證明沒有綁 TLS。
  12-19 Pixel 5（2.1.46，區網開 MP-QUIC 約 28 秒；host 2.1.44）驗到：host 依序 `negotiated`→`waiting`→`verified`、`QUIC connection bound to its RTSP session`，
  client `session proof sent on stream #0 (server certificate pinned)`、影像走 QUIC；沒開 MP-QUIC 的場次 host 印 `did not negotiate`。
  真頭盔的 PCVR 場次固定關 MP-QUIC（帶 `--quic` 也一樣，影像走多連線 RTP），VR 走不到這條。仍沒驗：舊 client 對新 host 的 `unverified`。
- **12-19 晚的實機驗證（host 2.1.44、CachyOS 2.1.46、頭盔 2.1.46）** — 這一天下午因為 host 與 CachyOS 有人用而沒驗的項目，補驗結果：
  - §VR-DEV-NOLEARN：真頭盔三場（一般 → `--vr-synthetic-hmd` → 一般），都走雙顯卡路徑、144 Hz、有焦點。開發場次 client 印 `vrDev=2`、host 印
    `runtime lead: dev session … does not save`，場次內提前量照常調整（47944→46943）；下一場一般場次起點仍是 47944。開發機 `--vr-emulate` 對 host 的 SteamVR 路徑也印出。
  - LD-011 顯示取樣：SteamVR 路徑與雙顯卡路徑都印 `phase=start`。
  - Linux：容器建置通過（之前沒被編過的 POSIX 改名分支、`flat_fruc_mv_vk.cpp` 吃新的自動停用規則都編得過）；完整單元測試 2511 通過、16 略過、
    1 失敗（原本就失敗的軟體編碼器）。新加的幾組在 Linux 都過（FrucSrvAutoOff 22、NvencFfRamp 19、VrMicDecode 7、VrDevSession 6、MediaMovePolicy 2、MediaShareXvol 3）。
    `MediaShareXvol` 跨檔案系統的兩項在容器裡被略過（容器的 /dev/shm 不夠）；12-19 夜改在 CachyOS 桌機上直接跑同一個測試程式，5 項全過、沒有略過，Linux 跨掛載點的移動與取消補驗完成。
  - CachyOS 2.1.46 平面串流正常；啟動時印出 `[VIPLE-ABR] linux nvenc: … ramp-ups are merged`。合併回升在會塞的線路上的實際行為仍沒驗。
  - 仍沒驗：頭盔鍵盤記住位置（要有人戴著拖）、媒體庫在介面上的實際操作、檔案傳輸（要從托盤發起）、§FRUC-SRV-HOPELESS 的實際串流（等平板連開發機）、KMS 擷取場次的選卡。
- **12-19 夜～12-20 的實機驗證與 Linux 修補（2.1.47～2.1.52，已提交）** — 四條驗證線：真頭盔＋host（頭盔 2.1.46、host 2.1.44，9 場無人場次）、
  Pixel 5（正式版 2.1.46 對 host，約 12 場）、CachyOS 桌機常駐 server（2.1.46）＋開發機 client、實體 Steam Controller。Linux 線驗出一串連鎖問題，
  做了三組修補（2.1.47）；另有兩個小改動在 2.1.48。既有條目各自的結果寫在該條目尾端，這裡是總表。
  - **驗過的**
    - 真頭盔（桌球 2160×2160@144，每場都有焦點）：雙顯卡「啟用＝強制」、開場核對、第二張卡故障當場接手、單卡 AV1 預設、狀態面板的資料來源、
      §VR-LATCH-HZ／§VR-SYNTH-EYE-CENTRE、§MV-PKT-1024（熱點路徑）。沒有失敗項。順帶量到：client 開場各段合計 2.8～3.1 秒，host 雙卡路徑從送出啟動到遊戲成為 active 約 6.9 秒，
      頭盔過場 9.3～10.3 秒；多連線故障注入（第二條每 28 秒斷 8 秒）整場只有 1 次丟張、救回、最長停 42 ms。
    - Pixel 5：設定頁收納（值照樣生效、依賴項變灰、不當機）、Ctrl+Alt+Shift+S、延展與補幀四種組合、非 Samsung 暫停只記一行（§LOG-SEM-QUIET，已結案刪除）、
      MP-QUIC 場次證明與憑證釘選、收主機向量、host 對 30 fps 挑 60 Hz、捷徑不帶碼或帶錯碼先詢問、403 原因對話框。沒有失敗項。
    - CachyOS 桌機（2.1.46）：`MediaShareXvol` 5 項、HEVC 與 H.264 平面串流（30 fps、丟包 0）、降碼用的 level／tier 固定、收尾步驟的 log；
      指定 AV1 時 client 自己改送 HEVC（1660 Ti 不能編 AV1，功能正確）。
    - 2.1.47 建置與部署：Linux 容器建置通過（三組修補第一次在 Linux 真的編譯，沒有錯誤）；host 部署 2.1.47（執行檔版本核對過）；開發機 client 2.1.47 `--help` 兩次 rc=0。
      Linux 完整單元測試（容器，2.1.47）：2582 通過、16 略過、1 失敗（原本就失敗的軟體編碼器）；比前一輪多 71 項，是這次四組新測試。
    - CachyOS 桌機常駐 server 換 2.1.47 後連三場平面串流（開發機 client、HEVC、各 30 秒、場次間隔約 10 秒）：
      - 探測快取：啟動時 `full probe ms=604 stored=1 … adapter=kms|mem=3|cap=…`（字串含兩張卡與 NVIDIA 驅動版本），之後三場都是
        `hit encoder=nvenc revalidate=hevc-10bit … savedMs=397／541／525`，那幾場沒有 av1_nvenc 的 Error。
      - 虛擬螢幕：每場都有 `setup phases … created-wait=7394／6351／7158 ms`，第二場起 `limit 16788 ms (slowest of last N: 7394 ms)`。
        也就是「等 created」本身就佔了約 7 秒，原本固定的 10 秒上限確實只差一點。
      - 補幀向量：每場 `session device check: act=keep …`（第一場是 `moves to the encoder-drm-node GPU for this session`）、`dmabuf imported`、
        `server 10s … pipe=after-encode … path=dmabuf`、`session end: verdict=ok … import_ok=3 import_fail=0 device_fail=0`、`30s tx … withVectors=665/665`；client `vectors=300/300`。
    - 實體 Steam Controller（Puck 接在 CachyOS 桌機）：Linux client 2.1.47 對 Windows host 2.1.47 兩場，轉發全程正常，細節在 E 節那一條。
  - **驗出來並修掉的**
    - **Linux 每次 /launch 都完整探測編碼器（§PROBE-CACHE-2D，2.1.47）** — Linux 的擷取不回報卡的身分，探測結果永遠存不進快取，每場多 0.2～0.4 秒並各留三行 av1_nvenc 的 Error。
      KMS 擷取改成回報「擷取卡 PCI 位址＋全部顯示卡的型號與核心驅動版本」（`Sunshine/src/platform/linux/probe_identity.h`）；已驗，見上。
    - **虛擬螢幕建立逾時一次＝10 分鐘不能串流（§LINUX-VDISP-FALLBACK，2.1.47）** — 12-19 夜一場等 KWin 的 created 逾時（固定 10 秒），之後固定 10 分鐘改用 KMS 擷取，
      而這台的 KMS 擷取沒有影像（見 B 節「主機」）。改成：等 created 的上限依最近 8 次量到的時間放寬（max(10 秒, 最慢 × 2＋2 秒)，最多 25 秒）；
      逾時就收乾淨再建一次（只有逾時才重試，上限最多 30 秒）；退回時間照連續失敗次數 1 → 3 → 10 分鐘，虛擬螢幕接上才歸零；
      退回期間一般擷取匯入成功 0 張、失敗至少 8 張且過了最短間隔（20、40、60… 秒）就提早結束；等待期間 server 停止會立刻放棄。
      規則在 `kwin_vdisplay_policy.h`、匯入計數在 `capture_import_diag.h`，說明在 `docs/linux_virtual_display.md`。上限放寬已驗（見上），其餘路徑見下面「沒驗到」。
    - **Linux 平面主機向量跨場次壞掉（§FLAT-MV-SESSION，2.1.47）** — 虛擬螢幕逾時退回 KMS 兩場之後，回到虛擬螢幕的場次整場沒有向量（`withVectors=0`），
      client 約 2.6 秒後退回自己補幀，要重啟 server 才恢復。已證實的一半：運算裝置的選卡在行程內只對齊一次，KMS 場次的裝置留在編碼器那張卡。
      **沒找到的一半**：回到虛擬螢幕後同一個 Vulkan 裝置為什麼連自己的影像都建不起來（原程式把 VkResult 全丟掉，log 沒有線索）。
      改成：每個場次建立前照當下的提示重選卡；一場結束時結算，裝置自身的失敗跨場次連續累計到 3 次、中間沒有任何一張成功，下一場開始前重建 device，再不行重建 instance，再不行等 60 秒；
      只有匯入失敗或沒有畫面來源不重建；匯入失敗後隔 0／1／3／7…最多 255 張才再試；每個失敗點印哪一步與 VkResult（init 的各步也有）；
      這一場開不了裝置只影響這一場（拿掉「到重啟前都停用」）。規則在 `Sunshine/src/flat_mv_session_policy.h`。正常場次已驗（見上）。
    - **`server 10s` 的 `pipe=` 與 TX 行對不起來（2.1.47）** — 改成照實際取用時機印，已驗（`pipe=after-encode`）；規格文件還沒同步（B 節「主機」）。
    - **指定的影像編碼被換掉時 log 沒有說明（§CODEC-LOG，2.1.47）** — 指定 AV1 連到編不出 AV1 的主機時 client 安靜地改送 HEVC。Qt 與 Android 都補了 `[VIPLE-CODEC]`
      （原因、最後用哪個、協商結果與指定的不同），只加 log、不改選擇。
    - **實體 Steam Controller 開場丟 feature 請求（2.1.48）** — 佇列 8 → 24 格，見 E 節。
    - **雙顯卡場次半速時 log 一律印「each frame shown twice」（2.1.48）** — `[VIPLE-VR-RATE] host applied div=2 …` 分成三種文字（每張顯示兩格／雙顯卡不補幀／中間那一格是補出來的）。
    - **頭盔無人場次腳本兩項（本機腳本）** — 帶多連線故障注入時收尾沒有重啟 service（注入留在 server 行程裡，下一場的第二條連線會每 28 秒斷 8 秒）、
      host log 的過濾不收 `[VIPLE-DUAL-VERIFY]`；兩個都已改。
  - **修了但沒驗到的**
    - 虛擬螢幕：等 created 逾時後的重試、提早結束退回這兩條路沒有被觸發（階梯退回已驗，見下面 2.1.51），逾時無法人為製造，只能等它自己發生；到時依序看
      `no created event within … virtual output listed=`、`create timed out on attempt 1/2; retrying once`、`fallback ended early`、`consecutive failures reset`。
      建立途中停止 server 試過（2.1.51）：三個實體螢幕約 1.5 秒內還原、沒有殘留標記檔；那次 KWin 剛好很快就建好，`not created: aborted (server stopping)` 這一行仍沒看到。重試讓最壞情況的黑畫面可超過 60 秒，client 撐不撐得住沒驗。
      虛擬螢幕一直建不起來、而一般擷取正常的機器，現在是 1、3 分鐘後各再試一次才回到 10 分鐘一次，每次逾時的黑畫面也更久。
    - 補幀向量：裝置連續失敗後重建的階梯（`rebuilding the Vulkan compute device`）沒被觸發；每場重新選卡與來回搬卡已驗（見下面 2.1.51）。
    - 探測快取：虛擬螢幕還沒關時重連的那條路（B 節「主機」）、`linux adapter identity unavailable` 的各種原因、單顯卡或其他桌面環境走 KMS 擷取的機器。
    - `[VIPLE-CODEC]`：開發機 client 2.1.48 帶 `--video-codec AV1` 連 CachyOS 桌機已看到三行（`AV1 requested but the host does not offer it (host codec modes 0xf000301, AV1 bits 0x0)`、`not usable for this session; using HEVC`、`AV1 was requested, but the stream is HEVC`），串流正常。Android 那一側已建置（2.1.48 裝到 Pixel 5），實際的 log 還沒看。
      仍沒驗：選自動時一行都沒有；Android 選 AV1 時 logcat 有對應的兩行。
    - 2.1.48 的兩項：Steam Controller 佇列加大後再跑的那一場（Linux client 2.1.48）控制器已經睡著，沒有 feature 請求可看，12-20 控制器改插 USB 直連再跑一場 `qdrop=0`，加大有效；直連時 48 個 feature 請求只有 6 個有回應（經接收器是 44 個有 43 個）：
      查清是設定類請求裝置直連時只回「收到」、本來就沒有資料，經接收器時是接收器另外送一筆。真正的問題是 client 每次空等 100 ms 又不讀輸入，開場手把輸入斷續將近 2 秒；
      2.1.53（§SC-HID-NOREPLY）改成等待時照樣讀取與轉發、沒有回應的種類學到後只短等。直連實跑 60 秒：每 5 秒都收到約 1243 份、包含開場（舊版那一段 945 份），
      host 寫入失敗 0、`qdrop=0`。仍沒驗：經接收器（只有模擬）、Android 實機、改一個設定後有沒有真的生效；`[VIPLE-VR-RATE]` 的新文字已在真頭盔雙顯卡場次看到（頭盔 2.1.48、host 2.1.47，144 Hz，用多連線注入觸發半速）。
    - Steam Controller 睡著時開場（2.1.48，CachyOS 桌機 → host）：client 印 `Feature req (warm-up) … no response`、3 秒後 `No input report from any of 5 dev(s) in 3002 ms — controller asleep (press the Steam button)`，整場 `total=0`、正常結束；host 沒有啟用虛擬控制器（沒有 `client has a Steam Controller`），串流照常。確認過不是新版造成：直接讀控制器的裝置節點 2 秒是 0 個位元組，舊版 2.1.46 緊接著跑也一樣。仍沒驗：串流中途按 Steam 鍵叫醒後會不會接上。
    - Steam Controller 要人操作的項目、開發機（Windows client）那條：見 E 節與 D 節。
  - **KMS 擷取跨卡沒有影像：找到原因並修掉（§CUDA-CAPTURE-GPU，2.1.49～2.1.51）** — 暫時關掉虛擬螢幕確定性重現（40 次匯入失敗、0 次成功）：
    `[VIPLE-CAP-IMPORT] … fourcc=AB30 … capture-drm=226:1 encoder-drm=226:2 same-device=no`，而同一個 dmabuf 在擷取那張卡上匯入成功，所以原因是跨卡、不是格式。
    編碼裝置改成跟著擷取那張卡（原本固定 CUDA 第 0 個；規則在 `cuda_device_pick.h`，擷取端直接傳自己的卡，不讀全域提示）。
    2.1.49 帶出一個錯誤：啟動探測用過第二張卡後，虛擬螢幕場次在第一張卡上開編碼器被 FFmpeg 拒絕（`Primary context already active with incompatible flags`），整場沒影像；
    2.1.50 改成這時用自己的 context 再試一次（`[VIPLE-CUDA-GPU] … retrying with a private context`，每個虛擬螢幕場次都會印一次 Error＋這一行，屬正常）。
    驗過（CachyOS 桌機 2.1.49～2.1.51，開發機 client）：KMS 擷取三場都有影像（30 fps、匯入錯誤 0、向量每張都有）；虛擬螢幕場次正常；
    真的遇到一次虛擬螢幕失敗（`kscreen-doctor` 逾時）：同一場退回 KMS 且有影像、只退回 60 秒，運算裝置搬到擷取的卡，1 分鐘後下一場回到虛擬螢幕、向量照送、`consecutive failures reset`。
    Linux 完整單元測試再跑一次：2588 通過、16 略過、1 失敗（同樣是軟體編碼器）。Windows 2.1.52 建置通過、已部署 host，平面串流正常。
    仍沒驗：AMD／Intel 內顯接螢幕＋NVIDIA 編碼、Linux 主機的 VR 場次、三張以上的卡。
  - **Windows 主機服務剛重啟就開場時 /launch 拖了 28 秒：是主機睡著了（2.1.53，§PROBE-SLEEP）** — 自己的省電守護腳本在服務重啟後 6 秒把主機送進睡眠（約 24 秒），
    剛好撞上 /launch；不是虛擬螢幕壞掉，當時 client 斷線是測試腳本 24 秒到就收掉。守護腳本已改（服務啟動 5 分鐘內不睡，本機工具）。
    server 端同時改成：探測期間睡過或剛醒來時，等顯示器回來再探測、不清掉快取；/launch 與 /resume 之後 5 分鐘擋住閒置睡眠。
    驗過：重新部署後 10 秒開場一次就成功、快取命中 466 ms、沒有多等；主機真的睡著後用網路喚醒、約 7 秒後開場，也是一次成功（顯示器已經回來、快取命中 474 ms）。仍沒驗：顯示器還沒回來或探測途中睡著時的等待與重探（`[VIPLE-PROBE-SLEEP]` 沒有出現過）。
  - **新發現還沒處理的**
    - 要寫程式的幾項 2.1.55 都處理了，見下一條。
    - 觀察（F 節最後四條）：虛擬螢幕等 created 為什麼要 7 秒；雙顯卡場次掉半速的時間點；host 虛擬螢幕沒有 1280x720 模式；Adreno 的 timer query 不可用。
    - 仍缺條件：§NVENC-FF-RAMP 的合併回升與降碼後參數集相同，都要會塞的線路。
- **12-20（2.1.54～2.1.55）雙顯卡補幀與一批收尾** — Windows、Android、Linux 容器、頭盔都建過；Linux 完整單元測試 2632 通過、1 失敗（原本就失敗的軟體編碼器）。已部署 host 與 CachyOS。
  - **雙顯卡半速補幀（§VR-SYNTH-DUAL）** — 一幀兩張影像的場次半速時，中間那一格由頭盔補出來，不再每張顯示兩格。真頭盔（桌球、144 Hz、有焦點）：
    - 手動半速每 5 秒補滿 99～100%；自動半速（注入斷線）觸發後自動開、補 97%，面板 0 漏格。
    - 存下補幀前後的畫面比對：左右眼沒有對調、中線沒有互相污染、真幀那一半與原本發布的完全相同（不分塊 4 組、分塊 6 組）。
    - 分塊場次每眼一趟，4.75 ms；第二張卡在第 45 秒故障時第一張卡接手，補幀沒斷；單顯卡回歸正常。
    - 頭盔負載過高時會自動暫停補幀並顯示在狀態面板；判斷以「格子有沒有補成」為準，時間只超出一點但都補得出來就不關。仍沒驗：真的過載時的暫停與恢復、Linux 主機、實際配戴的感受。
  - **Windows runtime 路徑的擷取健康（§VR-RUNTIME-HEALTH）** — host 一般場次 5 分鐘內過載 0、沒有時間戳 0、延後的張數每 10 秒 0～1 張，沒有誤觸；真的過載還沒觸發過。
  - **CUDA 編碼器的周邊加粗（§VR-FOVEA-QP）** — 分塊場次兩張卡都套上（`periphery qp delta=+26 …`），沒有編碼失敗；Linux 沒跑 VR 場次。
  - **Linux 探測快取每個擷取來源各留一筆（§PROBE-CACHE-2D）** — CachyOS 驗到：虛擬螢幕還在時重連第一次 `miss (not cached for this capture source)` 並存起來，之後 KMS 那一筆照樣 `hit`，不再被清掉。
    Wayland（wlroots）、X11、portal、NvFBC 只編過。
  - **Android 設定頁切「解鎖所有可用影格速率」後留在原處（§SETTINGS-SCROLL）** — Pixel 5 觸控驗過，開與關前後每一列的位置都相同；方向鍵的焦點沒驗。
  - **`pipe=` 的語意已同步到 `docs/specs/flat_fruc_server_assist.md` §6.8**，附新舊對照表。
    - 其他要知道的：頭盔線每場開頭都重啟 host 的 service（共約 12 次），回報稱 server 學到的 VR 預測值因此歸零；CachyOS 桌機每場平面串流期間三個實體螢幕會被虛擬螢幕獨佔約 30 秒，每場結束都確認已還原。
- **Android 設定頁重新排序與收納（2.1.46）** — 12-19 使用者：「設定頁看起來非常雜亂，要重新排序並收納，相關的項目放在一起，仿造桌面版的排序」。
  分類順序照桌面版並連號：基本 → 外接顯示器與 XR 眼鏡 → 音訊 → 主機 → 介面 → 輸入 → 手把 → 螢幕控制按鈕 → 網路 → 進階 → 匿名 log；
  「顯示進階與實驗性選項」移到最上面。補幀、編碼、MP-QUIC、匿名 log 從進階區搬回各自的分類。
  收納：除了原本的 8 項，再把 11 項不常調的收到進階開關後面（允許減小重新整理率、系統等化器、停用錯誤訊息、搖桿死區、模擬震動兩項、
  動態感測器兩項、Xbox USB 驅動兩項、串流後顯示延時資訊），收起時 62 項剩 43 項；已存的值照樣生效。設定項的 key、預設值都沒動。
  Pixel 5 實機看過：收起與展開的項目與順序都對、沒有當機。
  剩：三個新分類標題（`category_external_display_settings`、`category_network_settings`、`category_logdrop_settings`）其他 26 個語系還沒翻，會顯示英文；
  「Bold editorial design」是寫死的英文；沒有 USB host／沒有觸控／沒設定 log 收件端的裝置上整類消失的情況沒實機看；收哪些項目等使用者看過再調。
  12-19 夜 Pixel 5 逐列再驗：收起後存過的值照樣生效（被收納的「串流後顯示延時資訊」開著 → 收起 → 強制停止後重開，串流結束仍顯示延時資訊；主機協力補幀同樣）；
  依賴項變灰（螢幕控制按鈕、補幀、模擬震動、MP-QUIC 四組）；切「解鎖所有可用影格速率」不當機（影格速率清單 30/60/90 ↔ 30/60/90/120）；全部還原後與基準逐列相同。
  這支手機是 61 項、收起 42 項，比上面寫的各少一項，推測是依裝置隱藏的項目，沒查是哪一項。切那個開關後設定頁會捲回最上面（B 節「Android」）。
- **主機協力補幀在撐不住的內顯上每場開頭與每次重試都掉幀（§FRUC-SRV-HOPELESS，2.1.44）** — 12-19 使用者用平板串流到開發機（內顯擷取與編碼）覺得滑鼠跳格。
  開發機 server 的 log：每一場開頭約 10 秒只有 15～23 fps（向量工作每幀 30～50 ms、預算 16.7 ms，拖到編碼），自動停用後回到 57～59 fps；
  60 秒後重試又掉約 6 秒（59→44 fps），之後第 4、9 分鐘與每 5 分鐘各一次，而且每一場都從頭再測。
  改法（`fruc_srv_auto_off.h`，Windows 與 Linux 平面共用）：成本超過整幀預算時不先加粗格子（實測 32→64 px 是 51→47 ms，沒用）；
  這種停用的重試間隔改成 300／900／1800 秒，重試只暖機 1 秒、連續 2 秒超標就再停；server 行程記住結果，同尺寸同幀率的下一場直接從停用開始
  （只接到 Windows 的估計器）。單元測試 22 項通過。
  沒驗到：那幾場量測都跟我在開發機上的建置重疊，內顯在機器閒置時撐不撐得住沒有乾淨的數據；改完後的實際串流還沒跑（開發機 server 已換成 2.1.44；本機 client 沒跟它配對，要等平板下一次連開發機，看 log 有沒有 `severe=1`、`retry in 300 s` 與下一場的 `earlier session on this host`）；
  Linux 平面版（`flat_fruc_mv_vk.cpp`）吃得到新規則但沒接「記住結果」，也還沒編過。
  同一場 log 的輸入封包有多次 1～3 秒的空檔，要等平板端那一場的 log 才能分辨是手沒動還是卡住。
- **主機端動態向量五項（平面）** — NVENC 在硬體編碼期間先取向量（§FLAT-MV-OVERLAP，線上格式與所在 AU 不變；AVCodec 照舊）、
  Linux 讀回改有上限的等待（§FRUC-SRV-READBACK，等不到送 reset 並算成本）、改幀率通知估計器（§FRUC-SRV-FPS）、
  成本超標與來源慢分開記且停用只看成本（§FRUC-SRV-AUTO-SPLIT）、退避改 60／180／300 秒並修 Linux VR 每次歸零（§FRUC-SRV-STREAK）。單元測試 13 項通過。
  驗：sunshine.log 的 `[VIPLE-FRUC-SRV-TX] 10s:` 中 NVENC 場次 `after_encode≈0`；`flat_fruc_srv_test_delay_ms` 觸發停用兩次看 `retry in 60 s`→`180 s`；改幀率出現 `server frame rate changed`。
  已驗（12-18，Windows host）：靜態桌面 NVENC 每 10 秒 300 張全在編碼期間取好、`after_encode=0`；診斷延遲 40 ms 時兩次停用分別 `retry in 60 s`、`180 s`，
  來源慢另記一行不算進停用。Remnant 2 分鐘同樣全部提前取好（每張省約 0.12 ms）。CachyOS（1660 Ti）：有上限的等待正常，60 秒只有 1 張超過 13.3 ms 改送 reset；
  Linux 走 FFmpeg 編碼、沒有提前取，見本節「2.1.37」的 §NVENC-FF-RAMP 那一條（根治是 Linux 平面串流改走原生 NVENC）。剩：改幀率。
  沒做：VR 向量的壓縮移後與 Linux VR 讀回同步等待（要改 `display_linux_vr.cpp`）、Linux VR 改幀率通知。
  12-19 夜：Pixel 5 當 client 收 Windows host 的向量正常（`negotiated=true`，每 10 秒 `vectors=300/300 interp_used=300`，host `30s tx … frames=902 withVectors=902`；
  畫面是靜止桌面，只證明協商與收送）；開發機 client 收 CachyOS 桌機的向量也正常（2.1.47 三場 `withVectors=665/665`、client `vectors=300/300`）。仍沒驗：改幀率。
- **VR：延後挑影像照更新率換算（§VR-LATCH-HZ）、介面看不到停止重畫（§VR-SHELL-VIS）、補幀正前方用眼睛中心（§VR-SYNTH-EYE-CENTRE）** —
  144 Hz 時 3.0→2.5 ms、120 Hz 以下不變；介面在視野外或 runtime 不要畫持續 1 秒就停、看得到立刻恢復並補最新一張；注視點關時用每眼 fov 算中心。
  §VR-SYNTH-AUTO（自動半速自動補幀）12-05 已做；「90 Hz 不做」不改：模式表的 90/45＋補幀那一階是刻意設計。單元測試通過。
  驗：要有 XrContext 的場次（`--vr-emulate`、`noxr` 看不到這些 log）；看 `[VIPLE-VR-LATCH-HZ]`、`[VIPLE-SHELL-VIS]`、`[VIPLE-VR-SYNTH] eye centre`。
  12-19 真頭盔驗到：`[VIPLE-VR-LATCH-HZ] latch delay 2.50 ms at 144.0 Hz (… was 3.00 ms)`、`[VIPLE-VR-SYNTH] eye centre (fovea off): L=(0.5823,0.3978) R=(0.4146,0.4076)`。
  仍沒驗：§VR-SHELL-VIS（PCVR 場次不經 VR 介面，沒有 `[VIPLE-SHELL-VIS]`）、120 Hz 以下不變。

### 2.1.29 第三批（12-18 晚，程式已在）

- **封包 1024 的場次也送 VR 向量（§MV-PKT-1024）** — 擋住的是 VR 的 §VR-MV-TRUNC（向量資料報固定 1200 B，封包 1024 時舊 client 收不下）；
  新 client 在 vrCaps 宣告 `0x200`（接收緩衝至少 1200 B）就照送，舊 client 照舊不送。平面補幀本來就不限封包大小，只加每 30 秒的 `[VIPLE-FRUC-SRV] 30s tx:` 統計。
  單元測試在開發機通過，Linux 沒編。驗：`--packet-size 1024` 的 VR 補幀場次看 `[VIPLE-VR-MV-TX] … client declares room for them`、client `[VIPLE-VR-GAMEMV]` 的 rx／hit＞0；
  要在真的非 Tailscale VPN 或公網跑一次（1200 B 資料報約 1228 B 的 IP 封包，比 1024 這個保守值大，MTU 更小的路徑向量會整批丟、退回 client 自己補幀）。
  12-19 真頭盔（熱點路徑，單卡半速＋補幀＋封包 1024）驗到：host 印 `… the client declares room for them (vrCaps 0x200): sending them this session`、
  每 10 秒 `frames=721 … tooBig=0 sockErr=0`，client `[VIPLE-VR-GAMEMV] 10s: rx=721 dec=721 fail=0 hit=721`。仍沒驗：真的非 Tailscale VPN 或公網。
- **Linux（FFmpeg nvenc）降碼時固定 level／tier（§SF-PARAMSETS-AVC）** — FFmpeg 每次改碼率都 reset＋IDR，level 是自動選，降碼可能換 level／tier、參數集跟著變。
  改成開編碼器前依整場最高碼率明確給 level（HEVC／AV1 加 tier），驅動拒絕就退回自動。單元測試 11 項在開發機通過，Linux 沒編沒驗。
  驗：CachyOS 平面串流看 `[VIPLE-ABR] linux: pinned …`，`--dump-bitstream` 錄一段含降碼與回升，比對前後 IDR 的 VPS／SPS 位元組相同、實際碼率有降。
  順帶發現沒改：vaapi 的 ABR 改碼率完全沒生效（log 照印 updated）；FFmpeg nvenc 回升也送 IDR。
  12-19（2.1.34）：用 server 連結的同一份 FFmpeg 在 GTX 1660 Ti 上照 `video.cpp` 的設定編 270 張、中途降碼再回升。沒固定時 HEVC 的 tier 由 high 變 main、
  H.264 的 level 由 5.0 變 4.2；固定後兩者不變，實際碼率有降（H.264 80→21 Mbps、HEVC 27.5→12.7 Mbps）。但 VPS／SPS 仍差在 HRD 的碼率與緩衝大小，
  所以加了 **§SF-PARAMSETS-HRD**（`param_set_keep.h`）：之後的 IDR 若 profile／tier／level 與第一張相同，送出前把 VPS／SPS 換回第一份；換過的 270 張用 `ffmpeg -xerror` 全部解得開，三張 IDR 的參數集位元組相同。單元測試 6 項。
  CachyOS 常駐 server 換 2.1.34 後平面 HEVC 串流 80 秒正常（2341 張、丟包 0、`pinned` 有印）。**還沒驗到**：真實場次的降碼——區網太好，TCP 與 UDP 灌流量都逼不出 ABR 降碼，
  `[VIPLE-ABR] linux: IDR f=… keeps the session's first parameter sets` 這一行還沒在實機出現；要在會降碼的線路（外網、Tailscale 中繼）串一場再看。AV1 沒有能編的卡，沒驗。
  12-19 夜 CachyOS 桌機（2.1.46）：HEVC、H.264 各一場開場都印 `pinned`（HEVC level 4.0 tier=high、H.264 level 4.0），探測 AV1 時走「驅動拒絕就退回自動」那條。
  仍沒驗：真實降碼後參數集相同（`keeps the session's first parameter sets` 仍是 0 筆，區網逼不出降碼）。
- **Linux 主機協力補幀送出前多等約 8 ms（§FLAT-MV-READBACK-CACHED、§FLAT-MV-DEDUP／BOX／GATHER）** — 成因：讀回放在不可快取的記憶體（約 2 ms）＋1660 Ti 在 P8 時脈下 refine 重複取樣（約 6 ms）。讀回改可快取記憶體、shader 跳過重複中心＋一次算 9 個候選＋textureGather，
  輸出逐位元不變（NVIDIA 三種畫面 60 張比對）。CachyOS 實測台 `take` 6.2～7.4 → 1.8～1.9 ms。驗：CachyOS 串流看 `server motion field … readback=cached`、
  `server 10s` 的 `pack_ms≈0.3～0.6`、`[VIPLE-FRUC-SRV-TX]` 的 `after_encode_ms` 從約 8 降到 1.5～3。12-18 CachyOS 換上後 `readback=cached`、靜態桌面 `after_encode_ms` 0.15 ms（畫面有動的那種對照還沒跑到）。12-19 開發機→CachyOS、封包 1024、75 秒：向量每張都帶（761/761、899/899，每張約多 2.1 個封包）、`pack_ms` 0.14～0.18、`after_encode_ms` 0.15～0.18、沒有自動停用；但 `zero_cells` 98～99%，畫面幾乎沒動，大範圍動態的對照仍沒跑到。剩：AMD／Intel 沒驗逐位元；VR 路徑的讀回 12-19（2.1.34）照同樣方式改了（`[VIPLE-VR-FRUC-SRV] grid configured: … readback=cached|uncached`），Linux 容器編得過、還沒跑過 VR 場次量前後差；
  `pick_device` 只挑第一張獨顯；Windows HLSL 可套同樣寫法。
  12-19 夜 CachyOS 桌機（2.1.46，HEVC 與 H.264 各一場）：`readback=cached`、`path=dmabuf`、`gpu_ms` 約 0.5、`pack_ms` 0.16～0.21、`after_encode_ms` 約 0.2；
  畫面仍是幾乎靜止的桌面（`zero_cells=99%`），有動的對照仍沒跑到。同場 `server 10s` 印 `pipe=overlap`、TX 行卻全是 `after_encode`，是欄位撞名，
  2.1.47 已改成照取用時機印（這台是 `pipe=after-encode`，原本的意思另列 `gpu_pending=`）。
- **檔案上傳改分段（§XFER-CHUNK）** — host 在 `pick_upload` 命令帶 `chunk_size`，新 client 改送 8 MiB 一段（`/transfer/chunk`、`/transfer/chunk/finish`），
  先寫亂數暫存檔、收完不覆寫地改名；斷線從 `next` 續傳、取消／失敗／閒置 120 秒刪暫存檔。舊 client／舊 server 照舊整檔。（整檔進記憶體與 300 秒逾時 12-13 §REVIEW-1213 H7 已修。）
  單元測試三邊通過。驗（要從 host 托盤發起、client 會跳選檔視窗，留給使用者）：上傳 3 GB 檔看 server 記憶體不漲、`[VIPLE-XFER] chunk done`；中途斷網 10～20 秒看 `resync` 後完成；Pixel 9 上傳一個檔。
  2.1.37（§XFER-LEFTOVER）：行程結束時還沒收完的暫存檔都會留下（不只當掉：沒有托盤時串流結束也不清、閒置清理要有 client 請求才觸發）；
  下一次分段上傳開始時，清掉收檔資料夾裡檔名完全符合、不在使用中、最後寫入超過 24 小時的暫存檔。清殘留的本體有單元測試（2.1.38，用真的資料夾放 8 個項目，只刪該刪的那一個）；Linux 容器完整單元測試 2.1.38：2477 項裡 2462 通過、14 略過，唯一失敗的仍是本來就失敗的軟體編碼器測試；實機要從托盤發起上傳，沒驗。
  整檔上傳（舊 client）、Qt 與 Android 的下載是直接寫最終檔名，當掉留下的半個檔和使用者的檔分不出來，不自動清（程式碼留 `§REVIEW-1219`）。
  剩：服務正常結束時主動收掉進行中的上傳（目前只靠 24 小時後補清）；client 網路整個斷掉時舊連線佔住約 300 秒，期間 client 約 31 秒就放棄。
- **網頁密碼改 scrypt（§WEB-PW-SCRYPT）** — `$scrypt$ln=15,r=8,p=3$鹽$金鑰`，每次驗證約 230 ms，驗證結果快取 5 分鐘（每個請求都驗 Basic Auth）；
  舊格式登入成功時就地升級，`--creds` 與網頁改密碼寫新格式；降回舊版 server 會登入失敗但不會當掉，用舊版 `--creds` 重設。單元測試 13 項通過。
  驗（網頁帳密是使用者的，留給使用者）：下次登入後 sunshine.log 出現 `[VIPLE-AUTH] stored Web UI password upgraded to scrypt`，之後換頁不卡。發佈說明要寫降版要重設。

### 2.1.29 網路與審查修正（12-18，程式已在）

- [ ] **ENet 控制連線檢查來源位址（§ENET-SRC-CHECK，審查 R076）**：CachyOS 單元測試（ASan／UBSan）過：冒充位址的封包 30 個全丟、合法流量照收、
  NAT 重綁定 0.9 秒後採用、解密失敗退回原位址；12-18 Pixel 9 經 Tailscale 串流正常。12-18 晚 Pixel 9 串流中關 Wi-Fi 30 秒（Tailscale 改走行動網路）：ENet 3 秒後斷、5.4 秒內重新連上，是新連線不是位址改變，所以沒走到 `[VIPLE-CTRL-ADDR]`，串流沒斷。
  剩：同一條 ENet 連線的來源位址真的改變（NAT 重綁定、Tailscale 中繼切直連）時 log `[VIPLE-CTRL-ADDR]`。
- [ ] **MP-QUIC 由失敗紀錄重建替代路徑（§Q-RECOVER-DEADIF）**：同一張網卡往兩個替代位址的路徑輪流斷線時不再漏掉其中一條。要一場能讓替代路徑反覆斷線的多網卡場次。
- [ ] **媒體庫跨磁碟區移動（審查 R047）**：`.lnk` 捷徑當一般檔複製、樹裡有真的符號連結或 junction 時事先拒絕並說出是哪一個。要一次 client 端跨磁碟區移動含捷徑的資料夾。
- [ ] **QUIC 停住時提早退回 UDP（§Q-STALL-FALLBACK）**：12-18 Pixel 9 經 Tailscale、靜止桌面：host 單向擋 QUIC 入口 20 秒，host 6.2 秒、client 約 7 秒退回 UDP，
  影像接著走 UDP；修掉 host 收包時間 8 秒才更新的誤判（§Q-STALL-RXFRESH）後 2 分鐘正常串流沒有誤判。12-18 晚桌面版 client（區網 `--quic`）：
  只擋開發機位址時走另一條路徑正常換路、不退回；擋所有來源時 host 6.3 秒、client 再 6 秒退回，影像約 31 fps 到場次結束。Remnant 主選單畫面 2 分鐘沒有誤判。剩：反方向（client 收不到；Windows host 擋不住進行中的出口 UDP、開發機不能動防火牆）；host 影像本身停 6 秒以上（換解析度、編碼器重建）時會退回 UDP，看一次實際會不會發生。
- 12-18 已驗、不用再排：
  §Q-VPN-ONLY-PEER（Pixel 9 不再建行動網路到 100.x 的路徑）、Android Tailscale 介面認成 VPN（`Interface: tun1 type=4`）、
  Android picoquic 預編檔重建（兩個 ABI、標頭與程式庫同版，Pixel 9 MP-QUIC 串流 2 分鐘正常）。
  SV-R015（半精度轉換 65536 個值全對）與 R073 依使用者決定不做頭盔實測。

### 2.1.28 三項功能（12-17，程式已合併，差實機）

- [ ] **雙顯卡「啟用＝強制」（§DUAL-RULES）**：三份遊戲名單、速度判斷、單卡基準、過熱退回、`vr_dual_gpu_try_unlisted`／`vr_compat_perf_fallback`／`vr_compat_record_baseline` 都拿掉。
  「啟用」只因做不到（不到兩張 NVIDIA、任一張沒有 HEVC 編碼器、頭盔解不了、主機關掉、反作弊、只用 D3D12／自帶 D3D11、使用者自己開著 SteamVR）、遊戲根本跑不起來（同一個 server 版本內）、或這一場偵測到真的故障才用一張；
  「自動」另外要兩張卡合適，而且在 `kDualVerifyActs` 打開之前只給有已知設定的遊戲。兩眼一起停改 120 秒。驗：「啟用」＋沒有已知設定的遊戲有 `decision dual … code=0`；
  帶著舊的過熱／速度紀錄升級仍用兩張；dual-test.conf `fail_open = 4` 走「先都開在第一張卡→改一張重開」；`vr_dual_gpu_dev_fault = gpu:20` 改一張重開且下一場仍兩張；Linux /resume 沿用。
  12-18 host（Windows，5060 Ti＋1660 Ti）模擬頭盔桌球 2160×2160@144：「啟用」照用兩張（`decision dual code=0`，log 註明自動模式不會選這組、速度比 0.23）、分眼 75%、144 fps、整場 0 掉幀、配對 0 丟；開場核對 `result=same`、左右眼比對 0 bad。
  12-19 真頭盔（host 2.1.44，桌球 2160×2160@144）驗到：「啟用」照用兩張（`decision dual … code=0`，速度比 0.23）、分眼 80%、144 fps、配對 12340 對單邊 0、lossEvents 0；
  `gpu:20` 注入改一張卡重開（NOTICE reason=129、不留紀錄），下一場仍用兩張（`ladder … choice=dual`、`consist=ok`）。重開期間頭盔約 8～10 秒沒有新影像（XR 幀照出、missed=0）。
  仍沒驗：dual-test.conf `fail_open = 4`、帶舊的過熱／速度紀錄升級、Linux /resume 沿用。
- [ ] **第二張卡故障時第一張卡當場接手（§DUAL-BFAIL）**：CachyOS 兩張實體卡用注入驗過（blost／bhang／balloc，0.03～0.14 秒接手、0 錯幀）。第二張卡的 Xid 先等 6 秒讓 layer 接手。
  12-18 CachyOS 正式安裝的 server＋模擬頭盔（桌球）：blost、bhang 都在 0.3 秒內由第一張卡接手、場次不斷、沒留紀錄；`gpu:20` 改一張卡重開成功（NOTICE 0x81）。
  balloc 在遊戲穩定後不會再配置，2 分半的場次沒觸發（要換場景才驗得到）；模擬 Xid 直接走重開、不經 6 秒等待（設計如此，真的 Xid 才等）。剩：頭盔上看 NOTICE 6 原因 7～9 的文字。
  12-18 host（Windows，5060 Ti＋1660 Ti，模擬頭盔雙卡桌球、各場 0 掉幀）：`blost:30`、`bhang:30`（3 秒沒做完）由第一張卡當場接手；`stopcmd:30` 0.1 秒停分眼；`gpu:30` 改一張卡重開（NOTICE 0x81）；都沒留紀錄。
  12-19 真頭盔驗到：`blost:30` 由第一張卡當場接手（host `stopped splitting the eyes mid-session … the first GPU now renders both eyes`、NOTICE reason=5、不留紀錄），
  場次不斷，之後每 10 秒 1441 幀、missed=0、144 fps（接手耗時沒量）。仍沒驗：頭盔上 NOTICE 6 原因 7～9 的文字（這次的原因碼是 5 與 129，文字要有人戴著看）、bhang／balloc 在真頭盔。
- [ ] **執行中核對第二張卡（§DUAL-VERIFY）**：第一張卡短暫也畫右眼，同一幀比；只記 log（`kDualVerifyActs=false`）。
  剩：(1) 各款遊戲收資料確認沒有誤判再調門檻（`viple_layer_verify.h`）；(2) badeye／stale 注入在 host 與 CachyOS 各驗；(3) ~~只出現在右眼的東西算不算要改回一張~~ 12-18 使用者決定：不算（「只出現在右眼就是右眼算」），內容不同只記 log；
  (4) 通過後 `kDualVerifyActs=true`，同時改 `test_vr_dualgpu_exclude.cpp` 的 ShippedSwitchStillRecordsOnly；(5) 原生 Vulkan 引擎還不能核對、只驗得到右眼；(6) 吃滿顯示卡的遊戲核對期間幀間隔約 1.7 倍，兩次後定期核對自動停。
  **§DUAL-VERIFY-HARD（12-18）**：第二張卡的右眼空白（整片單色、第一張卡有內容）或凍住（第一張卡的右眼至少 1/4 的塊在變、第二張卡一塊都沒變）是明確故障，
  連續兩輪就停分眼，不看 `kDualVerifyActs`；裁判分不出來時這兩種也算第二張卡畫錯。新注入 `bblank`／`bfreeze`（只改核對看到的縮圖；bfreeze 同時把定期核對縮成 20 秒）。
  凍住＝第一張卡的右眼和這次核對的第一幀比至少 2 塊在變、而且不是往第二張卡收斂（TAA 剛開始畫右眼），第二張卡跟它的第一幀一塊都沒差；上一輪懷疑凍住時，第二輪不可以前 3 幀就判一樣。
  單元測試空白、凍住（轉頭、只有對手在動、第二輪等動作）、少畫不動的東西、只有右眼的 HUD、TAA 收斂、靜止場景。
  host 12-18（模擬頭盔雙卡桌球，各 110 秒、整場 0 掉幀）：`bblank:3` 20 秒內改一張卡、`bfreeze:3` 約 70 秒（兩輪）改一張卡，都沒留紀錄；不注入照用兩張；`badeye:3` 連續兩輪判第二張卡畫錯但只記 log、照用兩張。
  CachyOS 12-18（常駐 server 換成 f1d5a5c6 的建置，兩張 1660 Ti，模擬頭盔雙卡桌球各 110 秒）：不注入照用兩張、核對 same、0 掉幀；`bblank:3` 約 22 秒改一張卡；
  `bfreeze:3` 兩輪後改一張卡（第一輪 converged、第二輪起判凍住）；`stale:3` 判「first GPU stale」照用兩張；都沒留紀錄。host `stale:3` 判 unsure、照用兩張。
  stale 場次兩邊的模擬頭盔面板都顯示每 10 秒掉約 486 幀，但 server 每 10 秒照送 1440 幀、layer 的 present 是 6.94 ms，掉的是開發機上的模擬 client，不是 server：14:06 起開發機另有一個用獨顯的程式（獨顯使用率約 86%），模擬 client 只解得出約 84 fps（`Video decode unit queue overflow`）。14:06 以後在開發機量的掉幀（含 Hellsweeper、Dance Dash 那幾場）都受它影響。CachyOS 常駐 server 已換成 b1129b21 的建置。
  （2）badeye／stale 在 host 與 CachyOS 都驗過了，這一項剩各款遊戲的誤判資料（上面的白名單重跑核對都是 same／converged，沒有誤判）。
  模擬頭盔帶 `--vr-puppet` 時頭的姿態跟 puppet 檔（預設不動），`--vr-synthetic-motion` 不會轉頭。
  2.1.29：左右眼比對的不一致次數增加時送一次 `VerifyNow`，連續兩次 `SecondWrong` 設 `EYES_DIFFER`（只提示、不留紀錄）。12-18 的 badeye 場次兩眼比對每 10 秒 2～3 個 bad，但 2.1.28 沒送 `VerifyNow`、定期核對 3 分鐘以後才輪到，所以沒抓到；2.1.29 第一版只在「連續 5 個不一致」才送，好壞交錯仍抓不到，已改成最近 10 個樣本 3 個 bad 也送（§DUAL-VERIFY-MIXED）。12-18 重驗通過：注入後約 30 秒送出核對、連續兩次判「second GPU wrong」（54.7%／47.7% 塊不同）、面板標出兩眼不同、照用兩張卡。stopcmd 注入 12-18 驗過（0.01 秒停分眼、沒留紀錄）。
  12-19 真頭盔：三場雙卡桌球的開場核對都是 `result=same … bad_blocks=0%`，沒有誤判；定期核對在 60～110 秒的場次輪不到，四種注入這次沒在真頭盔重跑。
- [ ] **一張卡的 VR 預設 AV1（§VR-AV1-DEFAULT）**：`vr_av1 = auto`，新能力位元 0x4000（2.0.417 頭盔照舊 HEVC）、只限 NVENC、AV1 臨時不能用時退 HEVC 而不是 400、`--vr-10bit` 走 HEVC Main10、強制 AV1＋雙顯卡啟用照樣提 HEVC。
  驗（要 host）：`av1 mode=auto`、舊頭盔 HEVC、雙顯卡改回 `codec=hevc;dual=1`。Quest 版要用 `build-quest.sh` 編一次（ffmpeg.cpp 新用 `av_jni_get_java_vm`）。
  12-18 host 已驗：雙顯卡關＋編碼自動 → `codec=av1`（av1_nvenc），144 fps、0 掉幀、面板 `video=AV1`；雙顯卡開 → `codec=hevc dual=1`。舊頭盔 HEVC 沒驗。
  12-19 真頭盔驗到：`vr_av1 = auto`＋雙顯卡關 → `av1 mode=auto`、`codec=av1`、面板 `video=AV1 fps=144/144`、lossEvents 0；雙顯卡啟用 → `codec=hevc dual=1`（client `switching to HEVC`）。
  host 的設定檔實際寫的是 `enabled`，`auto` 是那一場暫時改的，跑完已還原。仍沒驗：舊頭盔（2.0.417）退 HEVC、`--vr-10bit` 走 Main10、AV1 臨時不能用時退 HEVC。
- [ ] **頭盔「串流狀態」面板（§VR-HUD）**：client 完成（左上角五列、自動／一律顯示／關閉、同一手選單鍵＋按下搖桿 1 秒開關）；2.1.29 server 每秒填 STATS（渲染解析度：runtime 路徑看擷取、Windows SteamVR 路徑由 driver 量場景層；分工比例、碼率、QP、注視點、顯示卡狀態），server 每 10 秒一行 `[VIPLE-VR-HUD] server`。
  12-18 CachyOS 2.1.29：render 實測、分工、碼率目標都有值（模擬頭盔沒有 XR，幀數與延遲照設計顯示「?」）；30 語系翻譯完成，`xr-status-preview` 30×26 狀態全部放得下。剩：host、真頭盔確認位置與可讀性。
  12-19 真頭盔＋host 驗到資料來源：host 每 10 秒 `[VIPLE-VR-HUD] render=2160x2160(measured) … gpu=two … split=80.3% | target=… qp=…`，client 的幀數與延遲是實值
  （`fps=144/144 … latency=61 ms link=hotspot-6GHz`），狀態一變立刻印（改一張卡、半速、AV1）。仍沒驗：面板位置與可讀性（要有人戴著看）。
  小瑕疵：有一場 `changed (graphics cards)` 在同一秒印了兩行。
- [ ] **Windows 遊戲影片不見的根治（§VR-DXVK-SHARE）**：自建 DXVK 已寫好、開發機小程式全過，**預設關閉**。12-20 改成 3.1.1-viple2：修掉建立共用貼圖時清零晚到、把另一個裝置剛寫的第一張蓋成全黑（上游的等待沒有真的等到，小程式約 3/4 的機會重現；修後 20 輪全過）。剩：host 用 Pixel Dungeon、PowerBeats、Rise of the Tomb Raider、CarX 實測，白名單各跑一場、跑滿一小時查 Defender；通過後在 build_sunshine_inner.sh 加 `-DVIPLE_DXVK_SELF_BUILD=ON`。名單拿掉之後，Windows 選「啟用」的這幾款現在會沒有影片。
- [ ] **DXVK log 偵測＋代碼 26 自動改走 SteamVR（§VR-DXVK，2.1.29）**：讀遊戲旁 `<exe>_d3d11.log` 的新增部分，同一行程匯出與開啟共用貼圖都失敗才成立；「自動」還沒記成可用就結束這次、回 26，頭盔自動重開一次（`[VIPLE-VR-COMPAT-RETRY]`）；「啟用」照用兩張、送 NOTICE 8 提示影片看不到；換了 DXVK 版本舊紀錄失效。
  剩（要 host）：Pixel Dungeon、PowerBeats、Tomb Raider、CarX 的整套流程；layer 當第二個偵測來源（可後做）。
- [ ] **網頁 VR 分頁三態＋退役設定鍵（§CFG-RETIRED，2.1.29）**：網頁顯示「自動會用／只有選啟用才用／做不到」與原因、Windows 的 `vr_av1` 下拉；舊設定檔的 `vr_dual_gpu_try_unlisted` 等三個鍵改印一行 `[VIPLE-CFG-RETIRED]` info，網頁存一次設定就從設定檔消失。
  待驗：CachyOS 啟動 log、網頁存設定後設定檔；host 與 CachyOS 各開一次 VR 分頁。
  12-18 CachyOS 已驗啟動 log：設定檔還有 `vr_dual_gpu_try_unlisted`，每次啟動只印一行 `[VIPLE-CFG-RETIRED]` info、照常啟動；host 設定檔沒有退役鍵。網頁存設定與 VR 分頁要網頁帳密，留給使用者。
- [ ] **影片自動調整畫質（§MEDIA-QUALITY／§MEDIA-XCODE，2.1.29）**：client 緩衝加大到約 2 分鐘（暫停照樣下載）、「畫質：自動／原始畫質」；自動在緩衝不到 10 秒且往下掉時改播主機轉檔串流（實測速度 × 0.8），夠快再換回原檔；原始畫質提示「先暫停約 X 分鐘就能一路看完」。
  主機附 LGPL 的 viple-ffmpeg（獨立子行程，軟體編碼用 SVT-AV1），`/viple/media/stream`，roots 回 `<Transcode>`。純邏輯測試 client 156 項、server 15 項通過；CachyOS 實測轉檔起點、字幕平移、場次上限。
  剩：頭盔實機換來源（畫面不停、影音同步、跳轉、兩個硬體解碼器同時開）；Windows 以使用者身分啟動與 QSV／AMF 實機；120 秒沒讀就斷線（暫停很久緩衝滿時）與 client 重開一起驗；Windows client 沒有影片播放器。
  `play --test-script` 新增開發用的 `xcode=<kbps>`（不等連線變慢，直接改播主機轉檔；0＝換回原檔），用來在區網上驗轉檔串流。Windows client 沒有播放器，要用 Linux client。
  Windows 轉檔串流還沒實際播過：影片播放器只在帶 OpenXR 的 Linux 建置（頭盔的 Flatpak）裡，x64 AppImage 刻意不帶 OpenXR、Windows client 沒有播放器，開發機與 CachyOS 都播不了。
  12-18 host 使用者登入後重啟 server：`probe: binary=bundled encoders=hevc_nvenc,av1_nvenc,libsvtav1,h264_nvenc transcode=hevc,av1,h264`（以使用者身分啟動成立）；實際轉檔串流在 Windows 還沒跑。沒有使用者時的 60 秒重試只在 client 查媒體清單時才觸發（設計如此）。
  `docs/third_party/patches/sunshine-simple-web-server.patch` 已從上游 546895a 重新產生（含 `set_timeout`），套回上游與目前檔案逐位元一致。
- [ ] **GitHub API 回 403 也能自動更新（§UPDATE-SUMS，2.1.29）**：使用者在外部 Windows 電腦用 2.1.16 更新失敗（`releases/latest` 403：VPN 共用 IP 的 API 配額被用光）。
  release 改附 `VipleStream-X.Y.Z-SHA256SUMS.txt`；桌面 client、server、Android 的 API 失敗時改下載它，用同一套選檔規則與 sha256 核對（Android 另照驗 APK 簽章；大小未知時套 512 MB 上限）。
  純邏輯測試：client 271 項、Android 16 項、server `ServerSha256Sums`。發佈腳本 `scripts/release/make_sha256sums.py`，閘門 pre 核對與 `release/` 一致、post 核對與 API digest 一致。
  剩：下一次發佈後在 API 被擋的環境實際更新一次（三端）；舊版（2.1.28 以前）沒有這條備援。Quest（Qt for Android）走同一份 updater.cpp。
- [ ] **relay 斷線不再讓 Linux server 被 SIGPIPE 結束（§RELAY-SIGPIPE，2.1.29）**：TLS 的 SSL_* 呼叫期間擋下該執行緒的 SIGPIPE、`relay.cpp` 直接寫 TCP 的三處帶 `MSG_NOSIGNAL`。
  合併後在 CachyOS 容器跑完整 Sunshine 單元測試才發現（`RelayTls.PlainTcpPeerFailsHandshake` 讓整個測試程式結束）；同一輪也修了 Linux 測試連不起來（`vr_mv_pair.cpp`）、
  RelayTls 測試互相干擾、Windows 路徑語意的測試在 Linux 改成略過、設定一致性（補文件、豁免清單、VR 分頁順序）。現在 2342 過，只剩容器沒有顯示裝置的軟體編碼器那項。
  剩：Linux host 經 relay 連線時 relay 中途斷線，server 留著、重連得上。12-18 查過：host 與 CachyOS 的 server 都沒設 `relay_url`（不走 relay），現在沒有環境可以實測；不去動使用者的 relay 設定。
- [ ] **新版 Steam 的分片 appinfo（§APPINFO-V30，2.1.29）**：12-18 host 的 Steam 用戶端更新後，`appcache/appinfo.vdf` 換成 `appcache/appinfo/appinfo_00.vdf`～`appinfo_ff.vdf`
  （magic 0x0756442A；44 位元組檔頭＋每筆 80 位元組索引＋字串表＋資料，每筆資料是 20 位元組 SHA-1 之後接 v29 同樣的二進位 VDF；appid 落在哪一片看不出規則）。
  舊程式讀不到就沒有 VR 啟動設定：The Forest 被判「Unity 有多個執行檔」改一張卡（白名單原本是兩張卡 143 fps），OpenXR 遊戲（Hellsweeper、Toy Trains）的 OpenXR 標記也遺失。
  parser 加 v30、Windows 先讀舊檔、沒有就逐片找；新 log `[VIPLE-VR-WINRT] appinfo appid=… found=… v30_shards_read=…`。單元測試 `SteamAppinfo.ParsesV30Shard`（含越界與長度不符），
  再用 host 實際 256 片全部解析成功（The Forest 選 TheForestVR.exe、Hellsweeper 與 Toy Trains 標 OpenXR）。Linux 不讀 appinfo，不受影響。
- [ ] **OpenComposite 共用 log 裡別的行程的錯誤不算遊戲失敗（§VR-OC-APPTYPE，2.1.29）**：Steam 的背景行程（apptype 6）也會載入 OpenComposite、被拒時在共用 log 寫
  `OpenComposite Error`＋`Cannot init VR: unsupported apptype 6`；舊判斷當成遊戲放棄，12-18 host Dance Dash 因此 3.6 秒就以代碼 26 結束並留了失敗紀錄。
  現在前一行是 `OpenComposite Error`、下一行是 Scene（1）／Overlay（2）以外的 apptype 就不算，另記一行 info；之後遊戲自己真的放棄照樣算。單元測試 `VrCompatShim.OpenCompositeOtherProcessApptypeIsNotTheGame`。
- [ ] **第二張卡暫時配不到記憶體不再當場退回一張卡（§DUAL-BFAIL-RING，2.1.29）**：layer 的擷取環與縮放暫存圖在第二張卡配不到記憶體時，第一次就判故障停分眼；
  host 12-18 Hellsweeper（遊戲這次的渲染尺寸是 2376，6 GB 的 1660 Ti 開場 26 秒瞬間吃滿）第一次 VkResult -2、1 秒後重試就成功，卻已經改成一張卡並留了紀錄。
  照使用者的規則（只有明確故障才退回），改成持續 10 秒、失敗 5 次才算；DEVICE_LOST 照樣當場算；遊戲自己的資源配不到照舊（那塊資源在第二張卡上就缺了）。單元測試 `VrRetryPolicy.RingOomNeedsToPersist`。
- [ ] **12-18 host 白名單逐款重跑（2.1.29，模擬頭盔、選「啟用」、每款 3 分鐘）**：Toy Trains、Tiny Flock、All-In-One Sports、Thrill of the Fight 整場兩張卡、0 掉幀，核對都是 same、沒有誤判。
  Hellsweeper 開場 26 秒第二張卡擷取貼圖配置失敗（VkResult -2，記憶體不足）改一張卡並留紀錄（上面 §DUAL-BFAIL-RING）；The Forest、Dance Dash 分別是上面兩個問題；
  Moss 沒連上是測試腳本的名字不對（Steam 改名成「Moss VR」），不是程式問題。修正後：The Forest 兩張卡、0 掉幀（`appinfo … v30_shards_read`）；Toy Trains 照樣兩張卡、OpenXR 標記讀回來。
  三個修正都部署後：Hellsweeper（第二張卡連續 4 次配不到、約 4 秒後配到，沒有退回）、Dance Dash（舊判斷那筆紀錄自動不算）、Moss VR 都整場兩張卡、記下 `works step=dual`。
  幀率是 1660 Ti 的上限：Dance Dash 約 120 fps（12-17 是 127）；Hellsweeper 這次遊戲自己選 2376 的渲染尺寸（12-17 是 1944），約 95 fps；Moss VR 大多 144。

### 2.1.28 第一批（12-17，程式已合併，差實機）

- [ ] **外網 VR 碼率爬回來（§VR-ABR-WAN-CLIMB）**：補包次數擋著回升 20 秒、沒有救不回的幀，就一步 ×1.2 往上試；撞到容量或掉幀退回，間隔加倍（40→80→160 秒，掉幀最多 10 分鐘）。模型從 10 Mbps 起 75 秒到容量八成五。驗：頭盔經 VPN 跑桌球雙卡 144 Hz 5 分鐘以上，host log 有 `ramp reason=hitch-try`、`hitch try passed`，碼率回到線路容量附近。模型參數是假設的。
- [ ] **影片播放器緩衝與說明（§VR-PLAYER-BUF）**：連線比影片慢時存夠再播，畫面下緣說明需要與收到的速率；音軌缺口補靜音。驗：頭盔經外網播 12 Mbps 以上的片（含 180°／360°）、跳轉照舊快、音軌有缺口的檔影音一致。離開後主機一度顯示離線還沒處理。
- [ ] **Linux 單卡注視點分塊（§VR-SINGLE-TILES）**：算圖比例 125% 以上才啟動（預設 100 不分塊）。驗：CachyOS 算圖比例 150、`--vr-dual-gpu off`，log 有 `[VIPLE-VR-FOVEA] single encoder tiles: … encodes`，戴頭盔看接縫與跟隨。
- [ ] **中繼 WebSocket 碼率依實測調整（§RELAY-WS-RATE）**：不再固定 1.5 Mbps；只用塞車模型驗過。驗：host 的 `[VIPLE-RELAY-RATE]`（climb、queue max、dropped、cuts）與 client 的停格、延遲。QuickSync 主機仍停在起跑值。
- [ ] **client 小項**：log 遮掉配對的 salt、憑證與挑戰值（R047）；影片模式固定驗證主機憑證（§VR-PLAYER-PIN，log `[VIPLE-PLAYER-PIN] the PC proved it holds its saved certificate`）；命令列 `list`／`pair`／`quit` 結束不再當掉（§CM-TASK-GATE）；刪掉程式裡的舊發佈檔名比對（§RELEASE-NAMES）。測試：`moonlight-qt/tests/player_pin`、`tests/cli_exit`。
  12-18 在 CachyOS 本機跑（release 容器沒有 `ip`，不往裡面加套件）：`tests/cli_exit` 的 task_gate 兩種 sanitizer 各 12 項、六個命令列結束情境全過；`tests/player_pin` 用合成的 24 MB 測試影片跑 37 項全過（同名冒充、CA 簽的冒充、時鐘不對都拒絕）。系統 FFmpeg 一種後端，頭盔的 GnuTLS 版沒單獨跑。
- [ ] **補幀 renderer 五項（R059／R064／R067）**：低延遲模式不倒退、黑邊時向量對齊影片區域、NVIDIA 光流失敗不卡死、swapchain 失效自動重建（`[VIPLE-VKFRUC-SWAPCHAIN]`）、RIFE 三倍的 descriptor pool。差實機，RIFE 三倍要在 AMD 跑一次。
- [ ] **主機端四項（R022／R086／SV-R078／R002）**：VR 單一路徑送出有期限（`[VIPLE-BCAST-STALL] … vr … frame(s) cut`）；控制訊息重放保護（`[VIPLE-CTRL-REPLAY]` 一般場次不該出現）；重連時放開斷線前按著的鍵（`[VIPLE-INPUT] control reconnect: released`）；服務以登入使用者身分寫上傳檔（`as=signed-in user`）。
  12-18 host 當天約 20 場（雙卡、單卡、注入）的 log 都沒有 `[VIPLE-CTRL-REPLAY]` 與 `[VIPLE-BCAST-STALL]`（一般場次本來就不該出現）。重連放開按鍵要「按著鍵時斷線再重連」、`as=signed-in user` 要開 log 上傳（host 目前關閉），都還沒驗。
  12-19 真頭盔九場（雙卡、單卡 AV1、半速、三種注入）這兩個標籤仍是 0 行，同樣只證明沒有誤報；那兩條路本身與重連放開按鍵、`as=signed-in user` 仍沒驗。
- **順帶發現、還沒做**：
  - 控制連線重連後要補送目前按著的鍵（主機現在會放開一次）；relay 的 UDP 隧道送出沒有期限；主機送檔給 client 時以服務身分讀檔；加密控制訊息解密失敗一則就收掉整場。
  - Windows runtime 單卡也做注視點分塊（把 `dual_tiles::plan()` 最後一個參數改 `true`，等主機驗）；沒有注視點時協力補幀用錯中心（左眼約 4% 假向量）。
  - 主機即時轉成較低碼率（評估：要自建精簡 ffmpeg，跳轉多 0.5～1.2 秒）；影片最後一包損壞時不判定播完。
  - 主機自己加黑邊時協力補幀向量沒對齊；RIFE 建了沒啟用擴充的合作矩陣 shader（沒有症狀）。
  - Quest 的相依套件升到 OpenSSL 4 時，影片模式的憑證驗證要重新設計（`certscope.h` 的 `verifyNameOf`）。

### 12-13 待辦批次（程式已在，差實機）

- [ ] **【關鍵】Windows 雙卡（與不經 SteamVR 的單卡）：遊戲裡的影片不見（12-17）**：DXVK 在原生 Windows 開不了另一個 D3D11 裝置的共用貼圖，Unity 影片兩眼都是空的。
  Pixel Dungeon VR、PowerBeatsVR 先在 Windows 改走單卡；白名單其他遊戲沒有看到第二個解影片的裝置。治本要補 DXVK（現在用官方預建檔，得自己建）。
  不在清單的遊戲選「啟用」仍可能遇到；想法：layer 看到另一個裝置在做影片貼圖就記下來，下一場改走 SteamVR。
- [ ] **HITMAN 在 host 只有聲音（12-17）**：遊戲開在主機桌面，依序等人按 Enter、接受隱私權政策，之後才會問要不要切到 VR；頭盔只看得到 SteamVR 空場景。
  政策要使用者自己接受一次；之後的「按 Enter」與「偵測到 VR 裝置」還沒走到。要做：VR 遊戲開著卻一直沒送畫面給 SteamVR 時，在頭盔上說明要在主機桌面操作。
- [ ] **影片模式看到一半主機睡著（12-17）**：§MEDIA-AWAKE 已做（Windows），差實機：看片超過 2 分鐘主機不睡、停 10 分鐘後恢復可睡。Linux 主機沒做（影片模式不會擋桌面的閒置睡眠）。
- [ ] **外網走中繼時全時打洞（§TS-ALWAYS，12-17）**：沒有串流時，已配對的 client 開著主機清單或看影片就會檢查路徑、中繼就打洞。差實機：掉到中繼後自己回直連。打不通的線路（行動網路＋家裡雙層 NAT、沒有 IPv6）仍然只能走中繼。
- [ ] **CachyOS 核心當機（12-16 13:34:11）**：雙卡場次收場、無線網卡從熱點切回原本連線後不到 1 秒，`BUG: unable to handle page fault`，整台停住、沒有堆疊。
  只發生一次；要留得住堆疊得開 pstore 或 kdump（要管理權限）。
- [ ] **一卡一眼遊戲庫全測與相容修正（2.1.18～2.1.24，12-16～17）**：真頭盔 144 Hz、無人操作，Windows host 26 款、CachyOS 22 款。修正後在 host 重測：
  - 修好並驗過：Eleven Table Tennis 只送一半的幀；Sword Trip、The Forest、Little Nightmares VR 開場當掉；The Thrill of the Fight 開場中止；Moss 兩款、GRIP、Arizona Sunshine Remake 不分眼；
    Unreal 遊戲只有 20～30 fps（§NVAPI-PIN，Moss: Book II 20→92 fps）；The Forest 與 Tilt Brush 上下顛倒（§RECT-FLIP）；The Light Brigade 載入時被誤判停幀；兩眼一致性的誤報。
  - **兩個平台的白名單各 16 款，都跑滿 5 分鐘、整場雙卡、兩眼一致**（數字在 `docs/dual_gpu.zh-TW.md`）。CachyOS 全程模擬頭盔；host 多數真頭盔，
    4 款因頭盔外網不穩改用模擬頭盔。多數停在開場或選單，沒進關卡。
  - 還差實機：頭盔回到家用區網後的配戴感受，以及各款進到關卡裡的幀率。
  - GRIP 進關當掉：遊戲在兩條執行緒同時用 D3D11 context（SetOverlayTexture），OpenComposite 加鎖。雙卡 36～48 fps 比單卡 70 慢，瓶頸在 CPU，不列白名單。
  - 沒驗：Premium Bowling 的 OpenComposite 中止修正（這款已列為不適合雙卡，走不到那條路）；
    Windows 上 runtime 縮放擷取時的亮度（實際格式是 UNORM，原本當 sRGB 會偏亮）。
  - **原生 Vulkan 的 Unity 遊戲分眼（§DUAL-NVK，2.1.22）**：Little Nightmares VR 在 5060 Ti＋1660 Ti 分眼 87%、144 fps、兩眼一致，進到關卡
    並與 SteamVR 單卡的畫面對過；兩張 1660 Ti（Linux）5 分鐘 144 fps。2.1.23 起在白名單。傳統 render pass 帶 multiview viewMask 的遊戲仍是兩張卡都畫兩眼。
  - **transform feedback（§DUAL-XFB，2.1.20）**：The Forest、Tilt Brush 不再退回單卡；第二張卡的命令沒有疊 validation layer 檢查過。
  - 已知誤判：Dance Dash 在真頭盔上兩眼一致性會報 `bad`／`warn`（structure），截圖兩眼都正確——地板是重複的六角格，視差讓圖案對不齊。只寫 log、不退單卡。
  - 還沒做：先畫進中間貼圖、最後才貼到眼睛貼圖的遊戲（Premium Bowling、Tilt Brush）分不開兩眼，現在列為不適合雙卡；要能從最後那筆貼圖往回推中間貼圖的眼別。
  - 還沒做：Assetto Corsa Competizione 的右眼少陰影；擷取環在遊戲貼圖之後才配置，第二張卡記憶體用完時建不起來，server 只看到沒有第一幀；
    runtime 這條路失敗時 server 不會在同一場退到 SteamVR；遊戲有待更新時 `/launch` 幾秒內就失敗，沒有等 Steam 更新。
- **§ENC-REBUILD-CARRY＋QuickSync 回升少重建（2.1.17）** — Intel 內顯主機經 VPN 串流，丟包後畫面反覆全黑：QuickSync 每次改碼率都重建
  編碼器，重建後先編全黑佔位圖、桌面靜止就一直黑。改成沿用上一張擷取影像，回升到 2 倍才重建（不到的等 10 秒）。
  12-16 使用者從外面連回實測 17 分鐘：重建 11 次、11 次都沿用成功，「感覺沒問題」。沒驗到：桌面改幀率（0x5504）重建的同一條路、
  AMF（AMD）主機、重建當下剛好顯示器重新初始化。
- [ ] **第二意見審查的新發現（12-16，2.1.16，§REVIEW-1215 SV-R0xx）**：另一個模型對同一批檔案獨立審出 528 條，對照修正後的程式碼：272 條先前已處理、129 條不成立、127 條是新的而且仍成立（1 高、19 中、107 低）。
  其中約 66 條修掉、其餘留 `§REVIEW-1215 SV-<批>：不修——理由`（十組修正各由另一個代理獨立審過；修法動到 VR 丟包記帳、自動更新檢查、VR 狀態發布、SteamVR driver、兩處 QML 的又改回原樣）。
  - 比較值得知道的修正：媒體庫刪除與搬移遇到 Windows junction 不再走進目標把內容刪掉；絕對座標滑鼠快速連點左鍵後右鍵長按失效；檔案上傳收尾時寫入失敗不再回報成功；Web UI 儲存應用程式時索引超出範圍不再假裝成功；擷取後端的邏輯尺寸成員沒有初值；KMS 擷取的 fd 不再被子行程繼承。
  - 已驗：Windows server／client 與 Android 建置、Linux x64 容器與頭盔 arm64 建置；server 單元測試 93 個測試檔 1652 項、狀態檔 e2e 36 項、安全性 e2e 19 項；Qt 純邏輯測試與 common-c 兩個模擬程式；host 部署後 Windows client 與 Pixel 9 各兩場串流正常。
  - 12-16 補驗：Vulkan 補幀渲染器在開發機暫時切過去跑（2.1.15 與 2.1.16 各一輪），一般 60 fps、補幀模式真實幀與補幀各九百多張、沒有 shader 或初始化錯誤；Web UI 編輯應用程式（合法索引 200、超出範圍 400、不寫檔）與已配對 client 取封面（200）加進安全性 e2e（26 項）；手機串流時送點擊與滑動，主機沒有尺寸錯誤的警告。
  - 沒驗（程式已改）：Linux 實機的 KMS／portal 擷取與 EGL 設定檢查；媒體庫 junction 的處理（只讀過程式碼，沒有實際刪除或搬移）；RIFE 與 pyramid 的 shader 修改（預設不啟用的選項，沒跑到）；絕對座標滑鼠快速連點後的右鍵長按；檔案上傳收尾寫入失敗的回應；雙卡 layer 的 `MapMem` 長度與 shader 銷毀；Linux 可攜版更新切換失敗的分支；QUIC 憑證產生失敗時的清理；relay UDP 隧道握手改在累積緩衝區找結尾；媒體庫 junction 的處理只靠讀程式碼。
  - 順手修了一個落後的測試建置：`vr_loss_hold_sim` 在 Linux 少連數學函式庫（12-05 起就建不起來）。`tests/vr_preflight` 的 `check` 一項從 12-07 起連結失敗（缺 `VrHostHold`、`BrowserAllowlist`、`HostActionFlow` 的替身），還沒修。
  - 第二意見當初沒有產出報告的 4 批（R019、R035、R067、R089）補跑中，跑完要再比一次。
  - 看過但修法看起來正確、等頭盔場次驗過再收：SteamVR driver 的 `half_to_float` 次正規數、重連後 `server_stale` 歸零。
- [ ] **全盤審查的 medium／low 修正：client 與 Android 56 批（12-15，2.1.15，§REVIEW-1215 R034～R085、R089～R092）**：
  30 批先由 DeepSeek 修、六組 Claude 逐段審 diff 後收尾（一個模型的月額度用完，其餘 26 批由 Claude 代理直接「查證→安全才修」）；提交前再由九組獨立驗證看最終 diff，又收掉 11 項。
  和伺服器那一波同一條規則：沒查證又動到調校數值、握手、狀態機、對外契約的一律不修，原處留 `§REVIEW-1215 <批>：不修——理由`。DeepSeek 的修正留下 6 個編譯錯誤與約 60 項回歸，都已修對或改回。
  - 已驗：Windows client 建置、兩次 `--help`、對 host 兩場 4K 串流（一般與補幀）丟幀 0；Android 建置（Java＋NDK）、Pixel 9 正式版直接升級後一般串流 120 fps 與「補幀＋QUIC」一場，都以返回鍵正常結束；Ubuntu 26.04 容器的 Linux x64 建置。
  - 沒驗（程式已改）：
    - Linux 實機：`vkfruc.cpp` 的初始化回傳值檢查、overlay 重新配置失敗的處理、submit 失敗補記 device lost（開發機的 Windows client 走 D3D11，沒跑到這個渲染器）；DRM 直接輸出與 VAAPI 的小修正。
    - 頭盔（XR）：`xrcontext.cpp`／`xrvideo.cpp` 的 swapchain 列舉檢查、放生後不刪物件（`[VIPLE-XR-WATCHDOG] XR context destroyed while its frame thread is detached` 正常場次不該出現）、播放器三處同樣的判斷、更新率還原標記讀到一半出錯不再誤刪、影片模式換畫質途中結束時的續播位置。
    - Quest（Qt for Android 與原生 OpenXR client）：`qxr_jni.cpp` 的 bridge 改成兩張表各一把讀寫鎖（新寫的）、handle 改用登記表、`sdllite_audio.cpp` 關閉裝置時的喚醒。
    - 經 relay 的連線（三個 client 的 WebSocket 握手都只看 101；明文 `ws://` 拒收有前導零的私有位址）。
    - 主機協力補幀因「收幀偏慢」自動停用後，現在 60／180／300 秒會重試（以前永遠不重試）。
    - common-c：錯誤路徑上的釋放、空的音訊封包、`quicSendOnPath` 的序號配發移進鎖內；要跑一場會走 QUIC 送輸入的場次確認 host 的 `[VIPLE-INPUT-*]` 沒有遺失或亂序。`tests/vr_repair_sim`、`vr_loss_hold_sim` 的 `run_tests.sh` 還沒重跑。
    - 封面抓取（改成先寫暫存檔再改名）、縮圖快取、log 上傳的收尾：要在沒有快取的主機上看一次。
    - `tools/logdrop/Code.gs` 改了要重新部署 Apps Script 才生效。
  - 測試手機連主機間歇逾時（12-15～16 共三次：配對第二步、兩次起串流）：做過對照，冷啟動 app 起串流六次、同時從手機 shell 每秒獨立連主機——app 逾時的三次 shell 探測同一時間也連不上，shell 全通的三次 app 零失敗；app 完全停止時量也會掉。是手機與主機之間的網路，不是 app。
  - ~~既有問題：Android 15 以上警告原生程式庫沒有對齊 16 KB 分頁~~ 12-18 已處理：自己建的 `libmoonlight-core.so`、`libviple-openxr.so` 早就是 0x4000，只剩 Khronos 預編譯的 `libopenxr_loader.so`（1.1.36 是 0x1000）；loader 升到 1.1.65（LOAD 0x4000，Maven 的 sha1 核對過），新 APK 三個 arm64 程式庫都是 16 KB。Pixel 9 正式版 `install -r` 升級後正常啟動、沒有分頁警告。32 位元不在這條規定內。Quest／VITURE 實機的 OpenXR 還沒用新 loader 跑過。
  - 審查工具與登記簿移到 `scripts/review/`（本機）：登記簿 5374 筆，其中 700 筆是不修或不成立；下次審查的提示會自動附上各批檔案的已知項目。
- [ ] **全盤審查的 medium／low 修正：伺服器 36 批（12-15，§REVIEW-1215 R001～R033、R086～R088）**：
  DeepSeek 依審查報告修、六組 Claude 逐段審 diff 後收掉回歸（約 40 項會壞的修改修對或改回原樣；沒有查證過又動到調校數值、握手、狀態機、驅動的一律不修，原處留 `§REVIEW-1215 <批>：不修——理由`）。
  - 已驗：Windows server 建置；Ubuntu 26.04 容器的 Linux server 建置（含 dualgpu layer 與 OpenXR runtime）；單元測試約 95 個測試檔通過；狀態檔 e2e 36 項與安全性 e2e 19 項；host 部署後 nvprefs 正常（啟動建 undo 檔、停止還原並刪檔、資料夾權限不可信的殘檔被丟棄後重建）、log 照常輪替、Steam 清單 80 款、兩場 4K 短串流正常（開發機連續兩場時，第一場沒有 `CLIENT DISCONNECTED`、每場各一次 `[VIPLE-BCAST-HOLD] multi-link still not usable`，舊版同一個測試也是這樣，不是這一批造成的，原因還沒查）。
  - 沒驗（程式已改）：Linux 實機（portal 擷取缺 `size`、Vulkan 編碼選卡與 descriptor 環、PulseAudio 改 threaded mainloop、托盤選檔、螢幕喚醒逾時、經 relay 的 tunnel 結束不卡住）；macOS 完全沒編過（改動已盡量改回）；QUIC-only 場次的控制串流合併；檔案傳輸雙向與超過 30 秒才收完的上傳；PrintScreen；熱點同名設定檔對不上時沿用；nvprefs 的 0 byte／解析失敗改名 `.bad`、未提權執行後再以服務執行；雙卡 layer 的 route A／B 與 `vkGetFenceStatus` 鎖；頭盔場次（HOLD 重連、定位呼叫等 `xrEndFrame` 的 frame time）。
  - 沒跑的單元測試：需要整個 server 相依的約 20 個（`test_stream`、`test_state_file`、`test_media_share`、`test_logging`、`test_confighttp` 等）。`test_vr_refresh` 原本有一項失敗，是測試落後：2.0.434 起每則更新率狀態都帶 `MV_LIVE` 旗標，測試還照 2.0.433 的期望值，已補上（13 項通過）。
  - 新行為要留意：log 旁邊多一個 `<log>.lock`（輪替用的獨佔鎖，用萬用字元讀 `sunshine.log*` 的腳本要跳過）；`ProgramData` 下的 nvprefs 資料夾改成只有 SYSTEM／Administrators 可存取。
  - 還沒做：client 與 Android 的 56 批（29 批已修未審、27 批沒修）；subq-savant 的報告比對；審查登記簿併入各組「仍未修」表；因代價不修的清單回報。
- [ ] **全盤審查的五條 high（12-15，§REVIEW-1215；DeepSeek 審 92 批，101 條 high／critical 核對後只剩這五條；Windows server 與 client 建置通過）**：
  - H1 Web UI 首次設定帳密只收主機自己：開發機的測試實例已驗（走區網位址回 403、走 loopback 可設定，狀態檔 e2e 36 項全過）。Linux 沒驗。
  - H2 輸入統計加鎖、H3 場次閘門先解鎖再釋放：只靠靜態核對，競態沒有重現過；host 部署後跑兩場短串流正常、server 沒有重啟。
  - H4 經 relay 接回遊戲時不再先送 `/cancel`：沒有 relay 環境實測；要測「遊戲留在主機上 → 經 relay 重連」遊戲還在、畫面接回。
  - H5 補幀渲染器不畫比配置尺寸大的解碼幀（`[VIPLE-VKFRUC-SIZE]`）：正常串流沒有誤丟（開補幀跑 25 秒 0 次）；主機中途送較大畫面的情況沒辦法重現，解碼器是否真的會輸出較大的幀也沒證實。
  - 還沒處理：核對後成立的 medium／low（各組的逐條判定在審查紀錄裡），以及約 780 條沒核對的 medium／low。
- [ ] **匿名 log 五項修正（12-15，§LOGFIX-1215；三個平台都建置通過、單元測試通過；12-15 在 host 與頭盔無人驗過一部分，剩下的見各項）**：
  - LD-005 server 啟動途中被停掉不再當成當機：host 已驗：啟動後 40 ms、0.45 秒、編碼器探測中三個時間點停服務，下一輪都判 `kind=stop-requested … upload=no`，正常停再啟沒有 unclean 行。還沒驗：換主控台工作階段、自我更新。探測中被停時 server 約 5.6 秒後才結束（探測跑完還註冊 mDNS、跑 UPnP），可以再縮短。Linux 沒有包裝程式，分不出原因的會以 `startup-interrupted` 上傳。
  - LD-010 Android 啟動失敗顯示主機給的原因：對話框（手機、眼鏡）與 Quest 的提示沒在實機看過；Quest 沉浸模式下 Toast 看不看得到要確認。
    12-19 Pixel 5 驗到手機的對話框：別台裝置佔住 host 的 app 時，手機顯示「無法啟動 … (error 403)」加主機回覆的原因與說明，
    log `[VIPLE-LAUNCH-FAIL] code=403`、`[VIPLE-LAUNCH-FAIL-UI] dialog shown code=403 hasReason=true hint=true`；按確定回 app 清單，佔用的那一場不受影響。仍沒驗：眼鏡與 Quest。
  - LD-042 Qt 版 Android（Quest）寫 log 檔＋背景被收掉不算當機：Android 那一支還沒編過（要 `build-quest.sh`），`applicationStateChanged` 在 VR 沉浸模式的實際行為沒驗。
  - LD-040 輸入停頓看門狗改判定（原本多數是誤報）＋`[VIPLE-INPUT-WAKE] late=`：要實際串流一場看新的行，並從下一批匿名 log 的 `late=` 判斷 SDL 有沒有真的漏叫。
  - LD-038／LD-007 音訊：主機每 2 秒送狀態（0x5512）、client 印 `[VIPLE-AUDIO-HB] class=`、擷取遇錯自動重建。頭盔已驗（多連線＋ENet）：有聲音＝`ok`、靜止桌面＝`silent`、裝舊 client 連新主機兩場都正常。還沒驗（頭盔走不到 QUIC，要用 Windows 或 Linux client）：QUIC 上的 `lost` 分類（頭盔的 `clientRecv` 是 n/a）、靜音時 `[VIPLE-AUDIO-RX]` 不再警告、已發佈的 2.1.1 client 連新主機、Linux 主機重啟音訊服務後能恢復。「佇列卡住時自救」沒做，等新狀態的外部資料。
- [ ] **每週第三方弱點檢查（third-party-osv）第一次排程就失敗**（12-15，7ac268ef）：雲端沒有 `Sunshine/package-lock.json`（不入 git），腳本直接丟例外。已改成工作流程先產生鎖定檔；本機用重新解析的鎖定檔跑過（結束碼 0、沒有不在基準裡的新項目）。**push 之後要手動觸發一次 workflow 確認變綠**。

- [ ] **§VR-POSE-FB／§VR-STAMP-EARLY 雙卡開場物件閃到別處**（12-14 使用者回報：Tiny Flock 讀取畫面的羊偶爾閃到別的位置，
  CachyOS 較常見）。已證實的機制：server 對不到某一幀的算圖姿態時送 POSE_FALLBACK（原點姿態），client 照樣拿原點投影，
  那一張被擺到差了整個頭位置與朝向的地方。修法：client 在 100 ms 內有過有效姿態就沿用它（`[VIPLE-VR-POSE-FB]`）；
  runtime 在雙卡模式 release 時先蓋姿態戳記；Linux server 對不到姿態時最多等 3 ms 並分類計數。
  驗收：使用者實玩雙卡 Tiny Flock（CachyOS 與 host）開場不再閃；頭盔 log 的 `[VIPLE-VR-POSE-FB] (final)` 與 server pairing 行的分類計數。
  目前 100 ms 版的頭盔 client 還沒實際跑過一場；無人場次沒重現「擷取比遊戲結束這一幀早」的推測，mono／hold 狀態切換也還沒排除。

- [ ] **§DUAL-WD／§DUAL-TAINT／§DUAL-CONSIST-JUMP 雙卡開場卡死與一幀錯位**（12-14 使用者回報：Tiny Flock 雙卡偶爾卡在第一幀；
  雙卡幾乎每場開場都有一幀兩眼嚴重錯位，CachyOS 比 host 嚴重）。已做：layer 看門狗（進入點或等鎖超過 2 秒記 `[VIPLE-WD]`，
  含鎖的持有者、第二張卡錄製佇列狀態，Windows 另抓堆疊）；B 讀到沒同步內容的那一幀兩眼都不送（`[VIPLE-DUAL-TAINT]`，
  連續最多不送 2 幀）；server 開場 20 秒逐對比對並抓「單眼時間離群」（`opening one-eye jump`、摘要 `one_eye_jumps`）。
  兩個根因都還沒定論：host 無人 11 場、CachyOS 5 場都沒重現卡死，也沒抓到單眼離群。
  驗收：使用者實玩再遇到時，卡死要有 `[VIPLE-WD]` 段落指出卡在哪；錯位要對到 `one_eye_jumps` 的幀，再看同一幀有沒有 TAINT。

- [ ] **§VR-HOLD-CLOUD-1214 雲端存檔對話框要請使用者處理**（12-14 Tiny Flock 單卡、雙卡都開不起來）：Steam 啟動時卡在
  `SynchronizingCloud "pendingcloudsessions"`（別台裝置還有沒結束的雲端存檔），server 把它當成 Steam 自己在同步、一直等，
  頭盔沒收到提示；第二次啟動被還沒回答的那一次擋住。現在引號裡有內容就當成對話框（`needs_user`）。
  驗收：再遇到雲端存檔衝突時，SteamVR 路徑會請頭盔開桌面，雙卡路徑 90 秒後回「要在主機上處理」，log 有 `SynchronizingCloud_pendingcloudsessions`。
- [ ] §VR-RADIO-BUDGET-SETTLE-1214（host 已部署，待實機）：兩條連線合計上限的四個修正。
  - 上一刀的驗證出結果前不再砍。
  - 影像開始流動後 15 秒內不砍。
  - 升速改看最近 20 秒的壞秒比例：低於起始值時容許 10%，起始值以上容許 5%。
  - 只有單條變差的那刀，保留後是暫定的，升速條件第一次成立時直接回到砍前預算。
  - 起因：12-14 無人雙卡場次被開場連砍兩刀，之後被熱點約每 10 秒一次的小尖峰擋住，整場只到每份約 40 Mbps。
  - 驗收：host 雙卡 HEVC 桌球。log 要有 `settle:` 兩行；開場不連砍；穩態每份回到 70 Mbps 以上。

- **12-14 §VR-ABR-UNDERUSE-1214 VR 碼率被壓在 30～40 Mbps 回不去** — 家用 Wi-Fi 每 20～60 秒停頓一次就砍碼率，塞車點記在壓低處、每秒只回升 0.5%；
  區網另記快爬用確認值，低於它且確認值 ≥ 塞車點 1.25 倍時每秒回升 8%，快爬後 5 秒內被砍就下修確認值。
  驗：真頭盔單卡與雙卡；host 10s 行 `provenRamp=` 有成立、延遲刀後回到刀前碼率的秒數；定格與救不回的幀不可比 rb4 差。loss-rate 60 秒上限沒動（未結）。
- **12-14 §RATE-CAUSE-HOST-DRIFT 等 VR 半速升不回全速＋半速時 runtime lead 不學** — 遊戲 143 fps 的慢被記成網路重複、升速要求 30 秒零斷流；
  改成累計滑動記 host、升速每 15 秒容許 1 次斷流、MTP10 行印 upBlock。server 端 lead 樣本不足的秒加權累積、全速／半速分開存。
  驗：CachyOS 雙卡半速後 60 秒出現 `request div=1`；單卡 `[VIPLE-VR-PREDICT] runtime 10s` 的 `pooled` > 0、頭盔 POSEERR lag p50 從約 17 降到 2～3 ms；Windows 雙卡 lead 沒回歸。
- **12-14 Linux 補齊** — nvenc_cuda 的 AV1 也用兩幀 VBV（Windows runtime 路徑才會出 AV1）；頭盔腳本寫穩定的熱點頻道（§VR-HOTSPOT-CH-STABLE-1214）；
  client VrMultiLink log 改正。驗：Windows 雙卡 AV1 的 IDR 大小；頭盔版本建好後熱點頻道在兩種 host 上的行為。
- **12-14 §VR-RADIO-BUDGET-1214 同一顆無線電兩條都送的合計預算（＋STICKY、EVIDENCE）** — 兩條全複製時每條 117～140 Mbps 塞爆頭盔無線電；
  改成合計預算（起始 160 Mbps、算空中總量含 FEC），壞秒才降、降後要湊到 8 個兩條都送的秒驗證有改善才保留，否則回復＋遲滯；
  hub 暫停轉接器時狀態延續不歸零；盲目恢復的 strikes 改 10 秒內失敗才加、撐過 60 秒才歸零。熱點關閉對照顯示家用那條丟包主因不是分時。
  驗：使用者戴頭盔、轉接器在；host `[VIPLE-VR-RADIO-BUDGET]` 的 cut／revert／keep 與 10s 行 budget、flips；碼率不應長期停在 80000。
  「降後保留」路徑與遲滯中的強證據例外還沒在實機出現過。
  12-19 真頭盔無人場次：`raise` 兩次、`cut (L2 rtt +132 ms)` 後 3 秒 `verify: cut undone 130636 -> 186624 kbps`，碼率沒有長期停在 80000；「降後保留」仍沒出現。缺有人配戴、有上行負載的場次。
- **12-14 §VR-LINKCAP-DUP-1214 兩條都送時單條短暫變差不壓碼率** — 另一條在送同一份影像而且好時，輕微變差的那條最多寬限 3 秒仍算數；
  同無線電退回只走一條時轉接器例外不適用（走單連線規則）。驗：host `blip tolerated` 行、`counted` 多半是 2。
  12-19 真頭盔無人場次看到 `link 1 blip tolerated while L2 carries the same video (… still counts unless it lasts over 3 s)`、`no extra cap: two good links (2 counted links)`；缺有人配戴的場次。
- **12-14 §VR-HOTSPOT-6G-HIDDEN-1214 Linux 加入頭盔 6 GHz 熱點** — CachyOS 的 AX210 四場都加不進（6135 MHz 從沒收到 beacon，較像距離／隔牆，
  未確認）；client 送合法頻道時 NM 釘 band＋channel、連不到時印只讀的 scan view。頭盔腳本送頻道的修改還沒進頭盔版本。
  驗：頭盔與 CachyOS 同房間跑一場；看 `[VIPLE-VR-HOTSPOT]` 是否加入、`scan view` 內容。12-14 13:02 驗證場次開跑 4 秒頭盔整台斷網（待頭盔 journal）。
- **12-14 §VR-FOVEA-SANE-1214＋§VR-AV1-IDR-QUALITY** — 算圖不大於串流（頭盔每眼 2160）時不做注視點（原本退回三次曲線、中央 200% 沒細節、邊緣 50%）；
  VR＋AV1 的 VBV 1→2 幀，恢復 IDR 46→約 96 KB（離線 PSNR 掉幅 8.3→3.5 dB）。
  驗：使用者戴頭盔單卡；host 出現 `§VR-FOVEA-SANE-1214 curve … foveation off`、`[VIPLE-QLOG] … IDR sz=` 約 90～100 KB；**IDR 變大後定格有沒有回來（變差就改回 1.5 幀）**。
  沒改：Windows runtime 路徑與 Linux AV1（nvenc_cuda）、場次中自動降算圖比例時曲線不跟著變、分塊小中檔周邊本來就低。
- **12-14 §VR-ML-ADAPTER-1214 轉接器在時影像兩條都送** — 同一顆無線電＋轉接器熱點原本只走家用 Wi-Fi、轉接器那條 0 影像、量不到所以永遠不切，碼率上限也因此卡 75 Mbps。
  改成兩條都送、HOLD 停變差的那條；兩條都送 10 秒內 6 秒上行空檔 ≥50 ms 或最好那條 <90% 才暫時只走一條（60 秒後再試、退避到 480 秒）；轉接器活著沒變差就不設單連線上限。
  驗：使用者戴頭盔；host `[VIPLE-VR-LINK] 10s:` L1／L2 都有 Mbps 與 deliv、`linkcap=multi`、cap > 75000；看有沒有 `shared radio fallback`。新 hub 程式碼還沒在任何場次跑過。
  12-19 真頭盔無人場次（host 2.1.44）log 條件成立：`[VIPLE-VR-LINK] 10s` 兩條各約 76 Mbps、deliv 99～100%，`linkcap=multi`，cap 爬到 82358 kbps（> 75000），`shared radio fallback` 0 行。
  頭沒動、沒有遊玩的上行負載，驗收仍要使用者戴頭盔。
- **12-14 §VR-AV1-IDR-FAST 單卡 AV1 定格** — 丟包落在上一張 IDR 的 300 ms 冷卻內會延後補 IDR，造成 215～318 ms 定格；改成最小間隔 50 ms、1 秒內第 3 張起退回 300 ms。
  驗：使用者戴頭盔單卡 AV1 桌球，client `hold end … after N ms` 最長應 <80 ms；host `refresh-fallback` 行的 gap=50、只有持續丟包才 burst。開發機無法注入丟包，沒有前後量測。
  另待使用者決定：單卡改 HEVC、共用無線電時碼率上限（目前卡 75 Mbps）、遊戲算圖＝傳輸解析度時關注視點編碼。
- **12-14 §DUAL-CTRL-LAG-1214 雙卡（runtime 路徑）手把浮、球拍錯位** — 我們的 runtime predictedDisplayTime 只往前約 7 ms，畫面約 50 ms 後才顯示，
  頭有重投影、手沒有，手落後約 48 ms（頭盔 POSEERR lag p50 47～52 ms，host 與 CachyOS 都一樣）。server 端閉迴路 lead（vr_runtime_lead.h）把姿態時間標籤往前挪。
  驗：使用者戴頭盔玩雙卡桌球（試拋球）；看頭盔 POSEERR lag p50 降到 0 附近、host `[VIPLE-VR-PREDICT] runtime 10s` lead 45～55 ms、`[VIPLE-VR-RT-LEAD]`；CachyOS 常駐 server 換版前仍是舊行為；90 Hz／半速沒驗。
  12-19 真頭盔無人場次只看到 lead 起點 47944 us（在 45～55 ms 內）；頭沒動，client `lag n=0`、host `updates=0`，量不到落後。缺有人戴著揮拍或拋球的場次。
- **12-14 今晚提交的獨立審查修正（§REVIEW-1214）** — 改幀率建不起編碼器退回上一個幀率（FPS-FALLBACK）、VR 擋法統一 vrProfile、
  中繼重連統計、TCP 半開（abort＝shutdown＋CancelIoEx，送出鎖改 timed 25 秒，allocate／close_flow 只等 2 秒）、探測降級不存（同鍵最佳結果）、probe_encoders 加鎖。
  驗：改幀率退回路徑、非 pcvr VR 場次、relay 執行緒自己卡 send、TLS 半開、Linux 建置都沒跑。（Android 模擬器 RTSP 截斷已查明是模擬器虛擬 Wi-Fi 丟資料，改走 eth0 後 5/5 成功，不是回歸。）
- **12-14 翻譯補齊** — Qt 30 語系 `qstr_gap.py --gate` PASS（ja／ko／de／nl 的 VR 卡住句改寫）；Android 26 語系補 `vr_launch_*` 10 句與 summary_enable_fruc。
  驗：非中英語系與 Android 新字串沒在介面上看過；`script_check.py` 在這種用法下沒輸出（工具問題）。
- **12-14 §NO-DML 拿掉 DirectML 補幀** — 後端、shader、onnxruntime（release zip 48.8→42.7 MB）、命令列 `--fruc-backend directml` 都拿掉；
  舊設定 2 自動遷移（Vulkan→Generic、其他→主機協力，`[VIPLE-FRUC-MIGRATE]`，frucbackendmigrate.h 84 項測試）。host 兩場 REMNANT 正常。
  驗：設定頁實際開來看（下拉、品質選單顯示、中文 tooltip、QML 錯誤）；遷移的 Vulkan 分支實機；Linux 建置。主機協力那場 24 秒 client_render_slow
  退回 Generic，是否既有沒對照。
- **12-14 §FRUC-FULLFPS-ANDROID** — Android 補幀確定起不來（GLES<3.1 或之前在 /launch 後失敗過，3 天內）就向 host 要全幀；/launch 後才失敗的
  當場送 0x5504 改全幀並記 FrucFailureMemo。模擬器三種情況驗過。host 跟進已做（§FPS-CHANGE，12-14：模擬器
  第 2 層 CAP 600 dup=0）；剩 Linux 沒建、VR 半速沒跑、Qt 被動補幀改幀率現在會重建編碼器（v4l2m2m 換參數集風險）。驗：Pixel 5；眼鏡／QXR／PyroWave 的補救。
  12-19 Pixel 5 只走到正常路徑（`pre-launch check: GLES=0x30002 … -> try interpolation`，補幀正常啟動）。這支手機是 GLES 3.2、注入不了失敗，
  「起不來改要全幀」與「/launch 後才失敗送 0x5504」要 GLES 低於 3.1 的實機，或能注入失敗的方法。
- **12-14 12-04 靜態審查第三輪修正（§REVIEW-1213 Uxxx）** — 托盤死結改成排隊給專用執行緒（tray_apply_queue.h）、
  中文電腦名稱 mDNS 保留 UTF-8＋雜湊後綴（mdns_name.h）、vr_fruc_mv_vk 每步檢查、xr_capture 逾時不釋出 slot、網頁認證／asset 路徑例外、/pair 參數進 log、
  rtsp isdigit 等約 25 項。host REMNANT 與重啟正常。驗：串流開始／結束瞬間點托盤（SSH 點不到）、Linux 托盤、test_network.cpp 期望值沒編譯。
  12-14 補完 xr_capture 重新連上的 COPYING slot（連線世代）與 NVENC 裝置遺失偵測（U047#4，等待有上限約 17 秒），都沒實機觸發。12-14 修了 relay unique_id 競態（U092#4，published_value.h）與 portal 開／Wayland 關的建置（容器建過，沒跑真 portal；部署到設了 relay_url 的 host 時看 `[RELAY] Server UUID`）。U405 路徑列按鈕改自訂 contentItem Label（PlainText，樣式逐像素相同）與搜尋鈕 enabled 綁定 12-14 已修（網址框 Enter 現在只在可播放時觸發）。剩：`rand_alphabet` 失敗改丟例外（行為改變）。
- **12-14 §VR-GAME-STUCK-NOTIFY** — host 判定遊戲離開 VR 後卡住、收場前隨 IDLE 送 code 28；Qt（xrendnotice.h）、Quest／Android 顯示
  「遊戲沒有正常關閉，已幫你關掉」，Quest 上 IDLE＋23（遊戲當掉）也改成會顯示並結束（行為改變）。host 模擬頭盔假遊戲 CPU 0（10 秒）與忙迴圈
  （60 秒）都送出 28、舊 client 只記 log。驗：Frame、Quest 上實際顯示；桌球從選單正常離開不觸發（這次只驗了強制結束）；非 zh 語系譯文沒人審。
- **12-13 經中繼串流三項（§RELAY-PLAN）** — RTSP／影音埠改從 /launch 的 sessionUrl0 推、只能經中繼時 quit 改走中繼送 /cancel（3.9 秒）、
  碼率只在 client 走 WebSocket 時壓 1.5 Mbps、走 UDP 時每 20 秒 ping 免 relay 閒置登出。開發機第二個 server＋本機 relay 150 秒 60 fps 0 丟幀。
  12-14：server 走 WebSocket 也壓 1.5 Mbps、CLI quit 失敗印 stderr 以 1 結束不開對話框、Android 埠從 sessionUrl0 推。server WebSocket 丟包根因是
  send_tunnel_binary 的 try_lock（12-14 改送出佇列＋專用執行緒，本機迴路 0 丟 60 fps）；剩：外網 WebSocket（Cloudflare）與動態畫面高碼率實測；沒對 host 驗。
- **12-13 §REVIEW-1213 L-ROOT／L-BUILD（Linux 套件）** — postinst／postrm 對使用者家目錄的動作改成降權執行（runuser／setpriv）、
  setcap 只對 /usr/bin 的套件執行檔且整條路徑 root 擁有；關 DRM＋Wayland 的組合補找 libdrm。容器內舊腳本 5 種符號連結攻擊全中、新腳本 19 項全過。
  沒驗：真機 sudo／pkexec 自我更新、RPM。剩：關 Wayland 但開 portal 的組合 portalgrab.cpp 用到 wl::display_t 編不過；舊版留下的 root 擁有 ~/.config 沒修復。
  閘門現在任何語系有缺都擋，要不要改成只擋 zh_TW 待使用者決定。
- **12-13 §PW-FD-INIT** — Linux server 走 KWin 虛擬螢幕擷取時，編碼器探測丟掉的 display 會 close(0)，每次 /launch 後 fd 0 上的 HTTPS 連線
  被關（client 看到「Server certificate mismatch (401)」、只有重啟後第一場連得上）；2.0.464 起就有。CachyOS 測試實例修正前後對照 10／10 正常。
  沒驗：Linux --quic、真正的 resume；外部 KDE host 的實際回報。
- **12-13 §QUIC-PIN（審查 H4）＋M20 補完** — host 在已驗身分的 /launch、/resume 回 `VipleStreamQuicCertSha256`；client（Qt、Android、common-c 兩份）
  有指紋就比對葉憑證、不符回 -105 不退 UDP，沒指紋放行並記 `[VIPLE-QUIC-PIN] no fingerprint`（使用者 12-13 決定）；有指紋的場次不用 0-RTT ticket。
  Windows 實測：舊 host not verified、新 host verified 兩場、假指紋 mismatch。Quest testMap 改用一次性 AhbImporter。批次 D 的 XR／播放器檔已在 Frame
  Flatpak 與 Quest debug 編過。**沒驗**：Android 手機（logcat 沒看到 `verified` 就是預建 picotls 不吃 override）、Quest（指定 HEVC 才走得到 M20）、
  relay 啟動路徑不讀指紋。
  12-19 Pixel 5（2.1.46）已驗 Android 手機：`[VIPLE-QUIC-PIN] verified: the server certificate matches the fingerprint from the host`（預建的 picotls 有吃到釘選）。仍沒驗：Quest。
- **12-13 審查修正批次 D（§REVIEW-1213：Qt client 與 XR）** — 刪除主機 UAF（假主機刪除重加 14 次不當機）、放生解碼執行緒後不刪 Pacer／PyroWave、
  播放器不再 Quit 音訊子系統、換畫質狀態歸零、Android 不提 dual、relay WS 訊框跨呼叫緩衝（relaywsframe.h／relaywsio.h）、明文 ws:// 只准私網字面位址、
  ~RelayTcpTunnel 不 qFatal、HMD 姿態要 valid 才送（xrposeguard.h）、relay proxy 不覆寫位址、HTTP 回應 16 MiB 上限、log 句點遮罩、重建憑證清 TLS 快取、
  鎖外 emit、AppImage 更新先複製再 rename、7 個 QML 改純文字。REMNANT 2D 正常。**沒編譯過**：xrcontext.cpp、xrvideo.cpp、mediapipeline.cpp（不在 Windows 建置）；
  Quest 的 testMap 共用 targetTex 沒修；SettingsView 的 ws:// 範例字串要走翻譯流程。
- **12-13 審查修正批次 A（§REVIEW-1213：host 網路與 relay）** — relay 同 UUID 在線拒絕（resume_token 接手）、預設要 PSK＋TLS 才啟動
  （`--allow-open`／`--allow-plaintext`，**行為改變**）、log 不記 rikey／psk_hash／隧道資料、UDP 隧道換邊、proxy 回應比對請求、flow 上限；
  host 端 WS 半框續讀（relay_ws_frame.h）、tcp_tunnel_open 要 60 秒內有簽章的 /launch、RTSP 重用限制、CSRF 同源（csrf_origin.h）、
  被拒的 /launch 不再先拉回主控台、session_clear 不阻塞、/transfer/blob 邊收邊寫（中途拒絕會斷線，client 要把 reset 當失敗）。
  本機第二個 server＋relay 全項實測、host REMNANT 75 秒正常。**待做**：
  H6 已改成 handle 相對開檔（media_share_at.h，Windows NtCreateFile＋POSIX openat，16 項競態測試；同磁碟 rename、計數、resolve、讀檔與 mkdir 端點仍用路徑）；Linux 容器建置已過；M17 真正的回滾在 stream.cpp；relay 每 peer 憑證
  challenge 與 UDP side token（要改協定，設計在報告）；relay 代理 /cancel 5 秒逾時回 500（既有）。
- **12-13 審查修正批次 B（§REVIEW-1213：host 場次與平台）** — 收場後廣播執行緒仍用場次（閘門＋等放手 3 秒）、start() 先 RUNNING 才登記
  QUIC 閘門與計數、SYSTEM 對使用者路徑的存在檢查改在 as_user 內並拒 reparse point、Linux 虛擬手把 -1 索引、雙卡 layer 舊路徑 VK_TIMEOUT、
  同影像兩層 layout、PyroWave 快取 incarnation、hole punch ACK 位址、RAM 擷取旋轉、擷取 socket 權限、driver 卸載 UAF、proc_t 鎖、
  guard 讀不到原檔不切換、收場不殺開場前就在跑的遊戲、logging 不清掉別人的 log。host 5 場開場即結束＋179 秒長場次正常。
  沒驗：Linux 實機串流（M9／M23／M24／H13／H15／H16 只有容器建置與 195 項單元測試）、旋轉螢幕、GPU B 逾時、driver 卸載。
  H15 只修 OUT=local 以外的舊路徑；廣播閘門用位址識別有理論上的 ABA。
- **12-13 審查修正批次 E（§REVIEW-1213：renderer 與腳本）** — plvk 在 swapchain 鎖內 colorspace_hint（Linux 推測每場第一幀自鎖，
  依 libplacebo 原始碼，出貨版本未查證）；DirectML 首幀 Reset 前等 fence；vkfruc 雙張 acquire 失敗改重建 renderer；RIFE triple 兩張都用
  2/3 的 timestep；DRM 不每幀帶 ALLOW_MODESET；AV1 重建 session params 前等 fence；DRM overlay 重複釋放；macOS HDR／麥克風（未編譯）；
  install-steamframe.sh 熱點檔防符號連結。12-13 晚 Windows 實機補驗：vkfruc（frucBackend=0）、H20 注入第二張 acquire 失敗 1 秒內重建、RIFE triple timestep 0.333／0.667（`[VIPLE-RIFE-TS]`）、
  DirectML skip 分支都正常；RIFE triple 預設 180／60 撐不住、要 90／30。剩：Linux plvk 場次、DRM 直出、VAAPI／SW 的 H20。預設碼率已排除主機協力（12-13 修，沒實機比對碼率數字）。另：Windows 補幀後端設 server 協力時選 Vulkan renderer 會落到 D3D11（既有行為）。
- **12-13 審查修正批次 C（§REVIEW-1213：common-c、Android、sdl-lite）** — FEC 解碼越界寫入（nanors，critical）修好並有 7944 組
  測試＋ASan；MP-QUIC 第二次 failover 把 slot 0 降回 backup；Android Vulkan 補幀三個失敗路徑；Android 解析 /serverinfo 的例外；relay
  網址集中解析、明文 ws:// 只准私網（行為改變）；log 備註遮罩；Quest 音訊層六項（3～5 聲道改成直接失敗）。開發機 MP-QUIC 一場正常。
  沒驗：Pixel 5、Quest 不在線；失敗路徑無法注入。H4 已另做（見 §QUIC-PIN）：host 的 QUIC 用另一張 ECDSA 憑證，要 server 經
  /launch 回傳指紋、client 填 peerCertFingerprint；**使用者 12-13 決定：舊 host 沒回指紋就放行並記 log，有回就一定要對上**（之後多數升級再改強制）。
- **12-13 log 分析第三批（§SRV-CAP、§STARTUP-SUM、§TLS-IDENTITY-LOCK、VR 遊戲 400、補幀 fps 下限）** — host 每 10 秒送供幀判定
  （0x5511：ok／ok_dup／content_slow／encode_slow／host_stall），client 記 `[VIPLE-SRV-CAP]`、摘要加 srvCap；收場印 `[VIPLE-STARTUP-SUM]`
  （各階段毫秒＋IDR 請求／收到）；IdentityManager 金鑰與 SSL 設定加鎖；平面開純 VR 遊戲改成清楚說明並在清單標 VR；補幀砍半會低於
  30 fps 且螢幕夠快時改要完整 fps。開發機對 host 三場已驗新 log 與識別碼。剩：Android 沒建（common-c 兩份都改了）；外部那台 Linux
  host 的 SERVER_LIMITED 根因要在 portalgrab 數 PipeWire 交付／實取張數（推測是事件驅動擷取不補重複幀）；頭盔子行程的錯誤訊息沒驗。
- **Frame 開場省 2.1 秒（§XR-APPKEY）** — SteamVR 看到 `SteamAppId` 就在 xrCreateInstance 裡等 app key 逾時；client 改設
  `STEAMVR_APPKEY=steam.app.<id>`、拿掉 `SteamAppId`（命令列、VR 介面與它開的子行程都套用；`--no-xr-appkey` 關閉）。12-13 頭盔
  測試版 7 場：instance 2120→15～23 ms、144 Hz、per-app 設定照套。風險：未公開變數，instance 超過 1500 ms 會記 warning。
  驗：下一個 stable 裝上頭盔後看 `[VIPLE-XR-APPKEY]` 與開場時間；留意收場時合成器卡 InitCVPOpticalFlow（12-13 一次、未歸因）。
- **Linux 主機借用無線網卡加入頭盔熱點（§HOTSPOT-BORROW，使用者 12-13 決定）** — 沒有閒著的無線網卡時，借已連線的那張
  （設定 `vr_hotspot_borrow_wifi`，預設開；client 路徑在那張卡上就不借），借用期間暫停它的 autoconnect、省電關、鎖 BSSID，
  結束時明確接回原連線（server 被 kill 由下次啟動接回）。polkit 規則隨 .deb 裝到 /etc/polkit-1/rules.d/（只給 server 的 system unit）。
  12-13 CachyOS（AX210）實測：polkit（改讀 cgroup 後）放行，借用、收場接回（0.5～2 秒）、kill 後下次啟動接回都正常；但 3 場都
  加不進熱點——AX210 的掃描從沒看到 6135 MHz（看得到家用路由器 5975 MHz），每 25 秒 association took too long。12-13 晚 sudo iw
  診斷：6135 單頻被動／萬用／帶 SSID 各 25 次全 0（同時 host 的 Valve 適配器連在 ch37、RSSI −62），所以不是隱藏 SSID 的問題，
  是 AX210 根本收不到 beacon。可能：距離／隔間（6 GHz 衰減大）、頭盔無線電和家用 Wi-Fi（5745）分時、iwlwifi 在沒有 RNR 的 PSC
  頻道停留太短。使用者說 CachyOS 跟頭盔在不同房間，最可能是穿牆衰減。驗：頭盔拿到 CachyOS 同房間時重掃並開一場 VR。
- **VR 連線上限改看實測品質（§VR-LINKCAP，使用者 12-13 決定）** — 原本只數連線條數：有線單連線被誤壓在 75 Mbps、「有線＋很差的
  Wi-Fi」反而放寬到 179。現在：兩條都好開場就不設上限（約 2.5 秒），量到變差（送達率 <90%、RTT 多 30 ms）才不算數；單連線 75→100→135→
  不設上限逐級放寬（有負載且乾淨，壓回後時間加倍）；頭盔轉接器熱點保留例外；差的那條（送達率 <80% 或 RTT 多 100 ms、另一條好，滿 10 秒）
  停送、留探測，另一條一出事立刻恢復雙送。單元測試 30 項；CachyOS 驗了開場規則與停送／緊急恢復（同一張網卡模擬）。
  驗（要配戴）：有線單連線有負載時逐級放寬到不設上限；真的差 Wi-Fi 停送與乾淨恢復；熱點例外。已知：開場兩條都算數，有線＋很差的
  Wi-Fi 會先衝高約 10 秒才壓回。跨場比 VR 碼率要註明連線數。
- **匿名 log 兩批的 client／server 修正（12-12～13）** — 連線檢查與檔案傳輸輪詢的重試、音訊裝置重開退避、Android 解碼統計與縮圖快取、
  主機補幀在內顯（UMA）上的 GPU 選擇、server 版本回報。開發機 REMNANT 串流正常（122 fps、無 qml 錯誤）。驗：log 上傳關著，
  逐項的觸發條件要另外製造（拔音訊裝置、內顯主機開補幀）。
- **切換顯示模式不卡主執行緒（§MODESET）** — 12-13 兩場都只有 `queued … (fallback-desktop)`，沒有真的切換。驗：開一場要換解析度／
  更新率的串流，看 `[VIPLE-MODESET]` 沒有 blocked 警告、畫面不凍。
- **Linux 一卡一眼開擷取失敗時重試＋重建 log 分類** — 擷取 socket 最多重試 6 次（收場即放棄）、兩眼編碼器在 VR 場次中最多 4 次；
  server 把兩眼恢復分成 planned ring rebuild／reconnect／new process。CachyOS 用 `fail_open=2` 驗過重試成功。剩：收場打斷重試、
  socket 重試、重試用完放棄三條沒實測；編碼器重試收場時打不斷（訊號在 video.cpp，最多慢 1.75 秒）；**Windows pipe**：layer 計畫內重建
  「前 3 次不等」在 4 個 pipe 編號都占用時最壞可能讓遊戲算圖執行緒卡約 150 ms（只讀碼），host 雙卡跑一次抖動模式看算圖時間。
- **兩條連線同時短暫不通時，一次送不出去不結束整場（§CTRL-SENDFAIL-GRACE）** — 關鍵幀／RFI／LTR 請求、FEC 狀態與定期 ping、
  輸入送不出去時，影像或多連線 PONG 最近 10 秒內還有進來就只丟這一則；控制接收執行緒的 socket 錯誤在寬限內改走重連迴圈。
  第一張畫面前影像停住的逾時（§FIRST-FRAME-STALL）2.0.428 就已實作，這次補了時間軸測試。common-c 測試過。
  12-13 從 host 端丟包注入碰不到這條（client 的 sendto 不會失敗）；同斷 1.7 秒不斷、斷 30 秒 9.7 秒收場，但舊版很可能也一樣。
  驗：要讓 client 的 sendto 真的失敗——頭盔換頻道或熱點搶無線電時看 client log 的 `transient outage grace`。
- **Android 捷徑帶隨機碼（§SCUT-TOKEN，2.0.434 已實作，12-13 查證沒有缺口）** — 驗：`adb shell am start` 不帶 `ScutToken`
  要先詢問；同意後同一捷徑可直接開；帶錯碼不可直接開。
  12-19 Pixel 5 驗到：不帶碼與帶錯碼都先跳「要從捷徑開啟嗎？」（`[VIPLE-SCUT] no valid token (present=false|true app=true): asking the user`），取消後不開場。
  仍沒驗：同意後同一捷徑可直接開（按確定會重發使用者手機上的捷徑，沒有替使用者同意）。
- **單一路徑 2D 場次的遲到 RTT 防護（§ABR-RTT-GUARD）** — §CTRL-FLAT-GRACE 12-13 實機六場全過（出口掐 7 秒 ×3 不斷線、約 1.9 秒重連；
  雙向斷 30 秒 ×3 約 10 秒收場、下一場連得上）。RTT 防護沒走到：Windows host 擋不出「只擋出口、ACK 遲到」的狀況（防火牆擋不到進行中的
  UDP、QoS 限速每秒還漏約 1 包），ENet 4.5 秒就重連了。驗：找得到真正撐大 ENet RTT 的注入（例如 Linux host 的 tc netem 延遲 5 秒）再驗。
- **一卡一眼的第二張卡出錯歸屬（§XID-ATTRIB）** — Xid 事件那張卡的 PCI 位址（nvmlDeviceGetPciInfo）對照右眼編碼器那張卡
  （cuDeviceGetPCIBusId），只有第二張卡的 Xid 才記成這款遊戲的失敗；查不到 PCI 時照舊。單元測試過。驗：實際出現 Xid 時看
  `[VIPLE-VR-DUAL]` 記的卡與失敗紀錄（Xid 不能刻意製造，等自然發生；CachyOS 12-10 有過一次 Xid 31）。
- **runtime 單卡路徑的擷取環尺寸政策（§VR-XR-RING）** — 跟 layer 2.0.569 相同：新尺寸連續 30 幀不變才重建，前 2 次立即、
  之後每 10 秒最多一次，其餘時間縮放進現有的環。單元測試過。驗：開動態解析度的遊戲，log 裡重建次數有上限、沒有連續黑畫面。
- **主機自我更新的提權強化** — 提權的子行程改跑命令列裡的開機程式，把腳本複製到 `config\update\elevated-*` 驗過雜湊才執行；
  zip 不在受保護目錄時先複製再驗；逾時只結束還在 `starting` 的腳本；服務路徑補引號。開機程式已在開發機不提權實跑過（含空白與單引號路徑、雜湊不符、清理）。
  驗：`update_e2e.sh pre` 通過；standalone 不按 UAC 會在換檔前取消；含空白的服務路徑更新後仍 Running。
- **頭盔安裝程式只動自己建的那一個 Steam 捷徑（§SHORTCUT-OWN）** — 第一次建立時把 appid 記進 `steam-shortcuts`，之後只更新記錄裡那筆的封面，
  vdf 不寫；離線測試 `test_shortcut_scope.py` 14 項過。驗：頭盔上有另一個指向同啟動器的捷徑時更新一次，那個捷徑不變。
- **場次啟動中收到結束不可卡住** — `start()` 變成 RUNNING 後補查停止要求（stream.cpp）。驗：啟動中送 `/cancel` 20 次，沒有 `Hang detected`、下一場連得上
  （12-13 開發機上的暫存 server 沒跑完）。
- **`[VIPLE-VR-CLK]` 時鐘差誤報已拿掉、兩場以上畫質訊號當成不知道** — 單元測試已過。驗：正常開關 20 次 log 沒有誤報。
- **常駐鎖（`enetMutex`、`vrRecMutex`、VrMultiLink 兩把）改用 `PltCreatePersistentMutex`** — 驗：Quest 建置連開關 20 場不中止後，
  拿掉 `moonlight-qt/moonlight-common-c/moonlight-common-c.pro` 的 `android: DEFINES -= LC_DEBUG`。

### 頭盔（外地線路）
- 補幀兩條 swapchain（§VR-SYNTH-RING，2.0.439）：12-06 晚區網配戴已確認（不再整幀跳動；reuse*／synthGuard 全 0、synth drawn 720）。
  剩外地（Tailscale 成批到達）一場；順便查 `synthGpu` p50 從 2.5 升到 3.8～4.2 ms、半速長場 chain sum／MTP 會不會一直往上爬。
- 外地碼率（2.0.439～2.0.446）：短斷訊深砍後約 6～7 秒拉回、上界以上每秒最多 0.1%；配戴外地 Arizona／桌球 30 分鐘以上看
  20 Mbps 以上的出事次數、QP 是否還長時間 30 以上。

- 桌球 20 分鐘：補包、FEC 升降、自動半速升降次數合理，沒有來回震盪。
- 主機中途停送向量（`vr_fruc_srv_test_delay_ms`）：畫面平順退回、冷卻後恢復。
- 「連線太慢」對話框（`--vr-test-preflight`）、VR 介面只上傳變動的部分、虛擬鍵盤 Caps 與數字頁。
- 在外面開著熱點直接串流（§FRAME-HOTSPOT-PAUSE）：開始時暫停熱點，正常結束與被強制結束都要補回。先確認頭盔不是靠熱點上網。
- 頭盔桌面串流「自動」解析度；用 host 名稱連線會用 VPN 位址；影片模式播 host 分享的檔、指到別台時不送憑證。
- 頭盔 log 上傳（指向本機假收件端，測完關回去）。

### 模擬頭盔＋Windows 主機

- 半速時的碼率上限；host 掉格時不誤降半速（模擬頭盔不走 XR，要真頭盔）。區網的限速、斷訊拉回已在 2.0.443～2.0.446 驗過。
- 控制連線斷掉時震動走影像連線（模擬頭盔做不到，要真頭盔或注入震動的開關）。
- 注視點周邊的加粗有沒有進編碼器：周邊 +26 與 0 各錄一場比畫面位元組。量出事實就好，改不改另外決定。

### 2D 串流（開發機＋Windows 主機）

- 補幀幀與真實幀放大一致。
- 游標的 I 形、螢幕邊緣、HDR；頭盔鍵盤中英切換；改幀率路徑（無人場次觸發不了）。
- 等待中 client 就退出時主機不留殘存啟動。
- ~~`build_moonlight.cmd --openxr` 建得過~~ — 12-19 實際建置：**原本編不過**（`xrrate::PanelSetting` 只在非 Windows 定義，`xrcontext.h` 卻無條件持有）。補上 Windows 用的同介面空殼（`probe()` 一律回不可用；這條途徑本來就是在頭盔上執行 vrcmd）後 2.1.40 建置通過、0 個 `[ERROR]`、`--help` 兩次 rc=0；之後已用一般設定重建，`release\` 是一般版。OpenXR 版沒有跑過串流。

### 開發機（測試 server、單元測試）

- `test_vr_kind` 12-19 在開發機建起來跑過（9 項通過）。`test_logdrop` 在 MSVC 編不過（gtest 把巨集引數字串化，raw string 裡的 `\x` 被當成跳脫），已改寫那一行；它要整個 server 的相依，12-19 在 CachyOS 容器跑完整單元測試（2.1.35）：2456 項裡 2441 通過、14 略過、1 失敗（`EncoderTest.ValidateEncoder/software`，容器裡沒有可用的軟體編碼器，改動前就失敗）；`Logdrop*` 與 `ParamSetKeep*` 都通過。
- 網頁：新開關能存、詢問卡、手動上傳連按兩次不卡、疑難排解頁、問題回報被擋彈出視窗時的提示、常駐圖示的回報選單。
- ~~麥克風解碼在掉包 5%／10%／連掉 3 則時沒有嗡嗡聲（離線）~~ — 12-19 做完（2.1.39）：解碼與補包邏輯原樣抽到 `Sunshine/src/vr/vr_mic_decode.h`（200 組隨機序列逐取樣比對與原程式相同），
  離線測試 `test_vr_mic_decode` 用 libopus 編合成訊號、三種掉包各 3 組：補出的格子能量最大 1.61 倍、與上一格相關最大 0.52、沒有整格靜音，**沒有嗡嗡聲**；
  對照組（重複上一格、補靜音）會被抓到。補完後 20 ms 內回到正常誤差做不到（Opus PLC 之後要 40～100 ms 收斂），門檻改 160 ms。
  開發機用 MSYS2 的 g++＋libopus 跑過 7 項通過（`ut_build.cmd` 的 MSVC 沒有 opus）；Linux 完整單元測試還沒跑。可能聽到斷續的是播放端緩衝見底（`[VIPLE-VR-MIC] Stats` 的 underruns），不是解碼。
- 檔案管理跨磁碟區複製、移動、取消（§MEDIA-XVOL，2.1.43）— 12-19 在開發機兩個磁碟機之間用真的檔案系統測過 client 本機與 host 的程式路徑，**找到錯並修掉**；實際在介面上操作還沒做。
  client 本機修正前有五個錯：跨磁碟區移動單一檔案時取消沒有作用（1 GB 的檔案按取消照樣搬完、回報成功，也沒有進度與空間檢查）；
  任何原因的改名失敗都退回複製再刪（來源被別的程式開著時，同磁碟區也會在目的多留一份完整複本）；唯讀檔、唯讀資料夾讓來源刪到一半；
  複製完成後刪不掉來源時目的留下兩份；資料夾裡的檔案複製後修改時間變成現在時間。host 只有「複製途中來源被鎖」會留下兩份。
  修法：client 只做系統改名（Windows `MoveFileExW` 不帶旗標、Linux `renameat2`），只有跨磁碟區才走可取消的複製再刪；唯讀屬性清掉再刪，
  刪不掉就把屬性加回去；單一檔案刪不掉時清掉目的的複本；複製時保留修改時間。host 補同一條規則，log `[VIPLE-MEDIA] op=move source could not be removed and is intact; removing the copy`。
  行為改變：本機刪除唯讀檔現在會成功；來源被佔用時本機移動的錯誤由 remove error 變成 rename error，目的不再留複本。
  測試：`moonlight-qt/tests/media_move`（policy 29 項、檔案系統 30 項，帶 `-SecondVolumeDir` 測跨磁碟區，開發機通過）、`test_media_move_policy`（開發機通過）、
  `test_media_share_xvol`（要 boost，開發機獨立編譯跑不了，等 Linux 完整單元測試）。進 repo 的測試只驗決策與改名，`runLocal` 整段的端到端是用 repo 外的測試架驗的。
  剩：Linux 建置（POSIX 的改名分支還沒被任何編譯器編過）；在 client 介面實際操作（大檔跨磁碟區移動途中取消、含唯讀檔的資料夾、被播放器開著的影片）；
  host 在兩個磁碟機的分享資料夾之間移動與取消；Linux 跨掛載點移動。
  已知沒改：資料夾跨磁碟區移動、刪來源時第一個檔就被鎖住，來源其實沒被動到，但目的那份仍留著（兩份都完整，不會掉資料）——刪除計數分不出空檔與空資料夾，誤判會刪掉唯一完整的一份。
  12-19 夜：Linux 容器建置已編過 POSIX 的改名分支；`MediaShareXvol` 改在 CachyOS 桌機上直接跑，5 項全過、沒有略過（tmpfs→tmpfs、ext4→tmpfs 各一次，取消的兩項再重跑 3 次），
  host 端分享資料夾的 Linux 跨掛載點移動與中途取消已驗。仍沒驗：client 的 `renameat2` 分支實際執行、client 介面上的操作、Windows host 在兩個磁碟機之間的移動與取消。
- ~~桌面版問題回報：token 有遮掉、QR 掃得出來~~ — 12-19 離線驗完（2.1.41）。**token 有缺口並修掉**：遮罩原本不處理 `token=`、`"token":"…"`、Bearer、Authorization、access_token、api_key，
  開了傳輸除錯的 log、2.1.37 以前主機 log 裡完整的 token、使用者貼進描述的文字都會原樣進公開的 GitHub issue。LogRedactor 加 §REPORT-TOKEN（`token=`／`query_id=` 截成前 8 碼加「…」，
  其餘整個值換掉，也認得 qDebug 跳脫過的與單引號的寫法），問題回報另加 §REPORT-OWNER（配對裝置名稱，照主機端規則）；`sanitizeForIssue` 抽成 `issuesanitizer.cpp`，
  新測試 `tests/problem_report` 66 項通過（用新測試跑舊程式 12 項失敗）。
  **QR 編碼正確**（zxing-cpp 與 OpenCV 都解回原文）；桌面有瀏覽器時根本不顯示 QR，只在 VR 介面或沒有桌面環境時出現。
  剩一個待決定：顯示框 156 px、最近鄰縮放，450 字元的網址（V14）在 DPR 1 每模組只有約 1.93 px，模擬拍螢幕掃不太出來；要不要把框放大到約 228 px，要用實體手機確認。
- ~~Windows client 更新：舊程式 90 秒沒結束時不覆蓋；更新視窗照介面語系顯示摘要~~ — 12-19 做完（2.1.39）：90 秒逾時路徑讀程式碼確認不建暫存、不覆蓋、不重開，回 2 並刪掉下載檔，既有測試有涵蓋，另補逾時後再套用的案例。
  **找到一個錯並修掉**：GitHub release 內文的語言切換列 2026-11-27 起改成完整網址，摘要過濾只認頁內錨點，切換列（有時連 `<a id>`）會留在摘要開頭；英文介面會多一行「繁體中文」連結。
  `updatenotes.h` 補上完整網址的切換列與行首錨點；`update_apply` 測試帶三份真實 notes 跑過 PASS（拿掉修補會有 21 項失敗）。已發佈的 client 要等下一版才會帶到這個修正。

### Android 模擬器

- 檔案傳輸收送小檔與 200 MB（以前有 SSL 錯誤沒有重現；server 用 debug 等級）。
- 有聲音時斷線恢復 10 次，debug 版不可中止。
- 全新裝置 PIN 配對；未配對、一般、管理員三種憑證呼叫 `/steamswitch` 的回應碼。
- 問題回報的冷卻與被擋時保留輸入（不要真的上傳）；滑鼠累計封包有計數；冷啟動與捷徑寫入次數。

### Linux

- 可攜安裝：sudo 安裝後的檔案擁有者、換版失敗後可重試；指定發行版以外的容器各跑安裝、啟動、移除。
- Linux 桌機當 client／server：按住左鍵斷線、KMS 擷取的游標位置、螢幕清單是否空白。
- AppImage 按一次更新（隔離的 HOME）；中文 overlay 不是方框；放大器 libplacebo 路徑。
- 主機被別台佔用時桌面模式的接管對話框；Linux 兩端 log 上傳各一份；2D 補包協商。

## D. 等使用者

1. **發佈新版** — 目前最新的發佈是 2.1.27；之後累積的修正都還沒發佈。要使用者明確下令。
2. **配戴測「Steam 跳對話框時自動切到主機桌面」（§VR-HOST-ACTION，`docs/specs/vr_host_action.md`）** — server（host 2.0.461、CachyOS
   2.0.462）與頭盔（2.0.461）都已部署，提示面板離屏截圖驗過。用 CachyOS 的 All-In-One Sports VR（1514840；有 Steam EULA、這個帳號
   沒用 Steam 開過）：頭盔從 App 清單點它 → 提示倒數 → 主機桌面 → 使用者自己按接受 → 自動回 VR。授權合約只能本人按。
3. （已完成）host 裝第二張卡：5060 Ti＋1660 Ti 已裝好並用於 Windows 雙顯卡驗證。
4. **配戴 15 分鐘桌球** — 三組比較：AV1 丟幀恢復（A 節）、補幀、注視點分塊；中途拿下頭盔 20 秒再戴回。影片模式那批改動
   （`docs/steam_frame_client.md` §13）與外地 VPN 的體感也在這一次看。
5. **頭盔終端機執行一次 `sudo tailscale set --operator=$USER`** — 要密碼；之後在外面連線變慢時 client 能自己修路徑。
6. **向 Microsoft 送 Windows client 的誤判檔案** — 要本人登入；材料已備好。程式碼簽章先不買，等新的更新方式上線後再看。
7. **家裡最外層的數據機改橋接，或把 UDP 41641 轉給路由器** — 雙層 NAT 讓外地連線走中繼，變慢。
8. **回到家時解鎖 Pixel 5 接上開發機、頭盔放在平常玩的位置 10 分鐘** — E 節手機與熱點的項目會自動跑完。
9. **log 收件端換新版（擋垃圾上傳）** — 程式已提交，部署會動到線上服務。
10. **安裝主機程式時 Steam 手把驅動改成預設不裝？** — 它會讓電腦信任我們自簽的憑證；現在預設勾選。
11. **確認以下維持現狀、不再追蹤** — 手機熱點省流量、家用 Wi-Fi 碼率上限 75、安裝檔再縮小、熱點閒置自動關、第一次設密碼限本機。
12. **GitHub 專案建 `bug` 與 `from-app` 兩個標籤** — App 內的問題回報才會自動分類。
13. **喚醒 App 1.1 裝到日常用的手機了嗎** — 沒裝的話要傳安裝檔。
14. **戴頭盔拖一次虛擬鍵盤（§VR-KBD-REMEMBER）** — PCVR 串流中開鍵盤、拖到別處、關掉再開，正常結束場次後再開一場；無人場次打不開鍵盤，只有本人戴著才驗得到。
15. **平板裝新版後連開發機串一場** — 驗內顯主機的協力補幀修正（§FRUC-SRV-HOPELESS）：log 要有 `severe=1`、`retry in 300 s`，下一場有 `earlier session on this host`；順便確認滑鼠不再跳格。
16. **從 host 托盤發起一次檔案傳輸** — 分段上傳（3 GB 檔、中途斷網 10～20 秒）、傳輸 token、殘留暫存檔清理都要從托盤發起、client 會跳選檔視窗，新舊 client 各傳一次。
17. **看過 Android 設定頁的新排序與收納後給回饋** — 哪些項目該收進進階、哪些該放回來；Pixel 5 上是 61 項、收起 42 項。
18. **實體 Steam Controller 動手的部分** — 串流中短按任一鍵再放開、握著確認震動有感覺、控制器睡著時開一場、不經 Puck 直連一場（細節在 E 節）。
19. **同意在 Pixel 5 開「自動傳送匿名 log」串一場** — 這是使用者的同意設定，沒有替他開；開了才驗得到整場錄製（§LOGDROP-REC）與上傳時機，會真的上傳一份。

## E. 缺硬體

有那個硬體時才做得了；每條是「硬體 — 要驗什麼」。

- **能解鎖的 Android 實體手機** — §FRUC-RATE 串流中的實際更新率（`dumpsys display` 的 `renderFrameRate`、補幀的 `present period`）；
  行動網路接手；「平衡」節拍在真實面板；PyroWave。已知的洞：系統自己把上限壓在 60 的面板會被判成 `game-default`。
- **AMD 顯示卡** — RADV 暫停補幀不黑畫面、硬解加補幀、VAAPI、AMF 的 level。
- **Meta Quest（§QUEST）** — OpenXR 那一端從未執行：手把、姿態、projection layer、自動半速。程式在 `moonlight-android` 的
  `jni/viple-openxr/` 與 `com.limelight.vr`；PCVR 協定與影像路徑已在手機上驗過。`xrphase.h` 的 vblank 常數不可套用到 Quest。
- **VITURE 眼鏡（§VITURE）** — 姿態預測、時間扭曲（`GlassesWarpRenderer`）、3D 倒數的配戴確認；看 `warp 10s`、`predict aheadMs`，
  注意轉頭停下時有沒有「多轉再彈回」。走開源 V2 HID 協定，不用官方 SDK；`SET_DISPLAY_MODE 0x32` 會黑屏，不可送。
- **兩顆以上 NVENC／NVDEC 的顯示卡** — 分割編碼；client 多條解碼佇列平行解兩路（§VK-MULTIQ）。
- **實體 Steam Controller（目前 Puck 接在 CachyOS 桌機）** — 12-20 已驗 Linux client 對 Windows host 的轉發（兩端 2.1.47，兩場：60 秒、28 秒）：
  client 經 hidraw 開到 5 個 vendor 介面（`[SC-HID] Opened 5 Steam Controller vendor interface(s)`）、所有 hidapi 呼叫都在 SC-HID 執行緒、第一份報告 id=0x42、
  feature 請求往返 1～14 ms，收尾統計收 14097 份、轉 13976 份、`sendErr=0`、feature 請求 44 個成功 43 個；結束時讀取執行緒 2 ms 收掉，再啟動一次 client 正常（沒有卡住）。
  host 開了虛擬裝置（第一次被拒 CONFIGRET=23、背景重試第 1 次成功；`28DE:1302 MATCH openRW`）、寫入失敗 0（場次結束時 `okS=13801 failedS=0`）、場次結束後虛擬裝置停用。
  發現並改掉（2.1.48，還沒再驗）：每場開頭 Steam 在約 100 ms 內連送二十多個 feature 請求，其中一個（type=0xc1）等滿 100 ms 沒回應，8 格的佇列被擠滿，
  兩場各丟 9、7 個（`feature queue full (8) - dropped oldest request`）；佇列改成 24 格。
  剩：短按、震動感受、控制器睡著時開場、直連（不經 Puck）時的確認回應——都要人操作（D 節）；閒置輪詢這次沒有單獨確認；
  佇列加大後再跑一場看 `qdrop=0`；0xc1 那個請求為什麼沒回應沒查；Windows client（開發機）那條因為控制器不在開發機整條沒跑。
- **頭盔在家、靠近 host** — 熱點邊界案例（熱點開著但沒有裝置連上、server 自己連上的那條）、第二條連線熱插拔、斷訊後多排的一格會讓掉。
  熱點設定的注意事項在 `docs/steam_frame_client.md` §14。
- **有螢幕的 GNOME 桌面** — Linux server 螢幕休眠時先叫醒再擷取（§VIPLE-WAKE）。
- **不在家裡、也沒有 Tailscale 的 client** — relay 打洞；非 Tailscale 的私有網段 VPN 不要求多連線。

## F. 值得做、還沒排

- **可攜目錄做成薄殼 .deb、AppImage 支援舊發行版** — 設計在 `docs/linux_portable_server.md`。
- **Linux 主機的多連線：實機驗證與 client 端開關** — server 端已做（§ML-LINUX，未建置）：Linux 也宣告平面多連線、非主連線同網段時綁網卡、
  設定頁「網路」分頁有「多連線：自動／關閉」與網卡清單。剩：CachyOS 常駐 server 換新版後，開發機當 client 跑平面與 VR 各一場
  （兩條連線都 confirmed、`vr_multilink_fault` 斷一條不中斷、單網卡 client 回歸）；client（Qt、頭盔、Android）的「多連線」開關；
  注意：同網段的雙網卡 client 兩條都配到 server 的 session 位址，
  server 的第二張卡不會被用到——綁網卡只在 client 配到第二張卡的位址時才有作用。
  12-19（CachyOS 常駐 server 2.1.34／2.1.35）：單網卡 client 回歸通過——開發機平面串流 80 秒，兩端都印 `flat (2D) session: multi-link negotiated`、server 宣告 2 個位址、2341 張丟包 0。
  **兩條連線的場次還沒跑**：開發機在區網只有一張網卡，要用有兩張網卡的 client（頭盔，或接上 Wi-Fi 的筆電）；VR 那一場同樣沒跑。
- **頭盔顯示「主機忙不過來／連線中斷」的原因** — 自動半速遇到 host 掉格時目前只是不降，使用者看不出是主機還是線路的問題。
- **Linux client 的 `-O3 -flto` 從未生效** — qmake 的 `force_debug_info` 讓 release 實際是 `-O2 -g`；改了會動到已出貨 AppImage 的
  程式碼產生，要先量效益。背景在 `docs/steam_frame_client.md` §4。
- **頭盔虛擬鍵盤記住位置**（§VR-KBD-REMEMBER，2.1.43 已做，頭盔上沒驗）：只做 PCVR 串流那條鍵盤（下緣有白條可拖的那個）。以前一關鍵盤就忘記，下次一定回預設位置。
  記的是相對「打開那一刻頭部水平朝向」的右／上／前偏移（拖動時也相對同一個朝向算；打開後轉了身才拖則改用當下朝向，`streaming/xr/xrkbplace.h` 的 `learn`），
  存在 client 設定的 `vrkbplace`。因為是相對頭部，recenter、換頭盔、轉椅子都不必特別處理；朝向一律轉成正對頭部。
  不合理就回預設並刪存檔：離眼睛不到 12 cm 或超過 2 m、偏離正前方 75° 以上——所以把鍵盤拖到背後就等於重設。偏一點的值夾回範圍
  （水平 0.30～1.00 m、比眼睛低 0.70 m 到高 0.15 m、左右 ±45°）。場次正常結束時才寫存檔；開發用場次不寫。
  單元測試 `moonlight-qt/tests/xr_kbplace` 559 項通過；Windows `--openxr` 版編得過。
  剩：頭盔 aarch64 建置（GCC 還沒編過）；頭盔上依序看 `[VIPLE-VR-KBD]` 的 `placed at the remembered spot`、`keyboard position saved`、`cleared`。
  12-19 真頭盔 2.1.46 無人場次：`VIPLE-VR-KBD` 0 行（沒人開鍵盤，連載入位置那一行也不會印）。要有人戴著開鍵盤、拖動、關掉再開，並正常結束場次（D 節）。
  另：XR 桌面／VR 介面的鍵盤每格跟著螢幕面板擺、不能拖，要做「可拖動」得加白條與射線命中，範圍較大，沒做。
  （「開發用無人場次不寫進 host 學到的預測時間」已做，§VR-DEV-NOLEARN：client 開了開發用的姿態／時序替代時在 /launch 帶 `vrDev=<遮罩>`，
  host 照常用、場次內照常調，但不寫回 §VR-PREDICT 與 runtime 時間提前量學到的值。剩實機驗：開發機 `--vr-emulate` 與頭盔
  `--vr-synthetic-hmd`／`--vr-puppet` 各一場，host log 要有 `[VIPLE-VR-DEV-NOLEARN]`，下一場一般場次的 `session start` 起點不變。）
  補充：`--vr-emulate` 本來就不送姿態落後（不會污染），真正會污染的是真頭盔上的合成姿態類參數。遮罩還沒涵蓋 `--vr-test-pose-offset` 與 `--vr-inject-*`（影響屬推測，之後要的話保留位元）；
  `/resume` 沿用 `/launch` 那一場的決定。單元測試（Sunshine 四組 87 項、client 政策）在開發機通過；新 client 對舊 server 的實際串流沒跑。
- **VR 的 AV1 之後可評估** — 參考幀失效交給 NVENC（不必送關鍵幀的恢復幀）、解碼器長時間沒進展時重建解碼器。
- **觀察：CachyOS 桌機開虛擬螢幕時有時會停 6～7 秒（12-20 查到卡在哪）** — KWin 關掉實體螢幕的那一刻，主執行緒卡在顯示驅動裡（行程狀態 D）約 6 秒，
  這段時間 created、`kscreen-doctor`、PipeWire 都不回應，音訊也一起晚 6 秒。時有時無：同樣的操作有時 0.8 秒、有時 6～7 秒；
  和「上一個虛擬螢幕剛關掉」「螢幕休眠」都無關（兩個假設都測過、不成立）。驅動裡的停頓我們改不了，只能撐過去。
  要省掉這段等待，得不關實體螢幕（鏡像或只把虛擬螢幕設成主螢幕），行為會變，先不做。
  待驗（下一版）：`kscreen-doctor` 的上限由 5 秒放寬到 12 秒。之前卡頓落在 created 之後時會誤判成失敗（`Virtual-VipleStream not listed by kscreen-doctor` → 退回一般擷取 60 秒），
  12-20 約 10 場遇到 3 場。驗：連開 10 場都沒有 `setup gave up`。
- **觀察：雙顯卡場次掉到半速的時間點不在注入的斷線窗內（12-19 真頭盔，只有一場）** — 多連線故障注入那一場降半速時兩條連線都在送（`short repeats last 15 s=80`、`lateNet` 51→142）。
  可能是注入恢復後的殘餘影響，也可能是同一顆無線電兩條都送時的重複幀就足以觸發自動半速。原因沒查；再看到同樣情況才追。
- **觀察：host 的虛擬螢幕沒有 1280x720 模式（12-19 Pixel 5）** — 手機要 1280x720 時 host 改設 1366x768（`dd mode snap: 1280x720 … not in … mode list (55 modes); setting display to 1366x768`），
  編碼仍是 1280x720，桌面等於被非等比縮放（差很小）。可評估在虛擬螢幕的模式表加 1280x720。那幾場結束後 host 的顯示模式有沒有還原沒確認。
- **觀察：Android 補幀在 Adreno 上 timer query 不可用（12-19 Pixel 5）** — `timer query returned no usable time - using glFinish samples`，`client 10s` 是 `gpu_sample=stall gpu_p95=-1`；
  這支手機的 GPU 成本只有 glFinish 取樣、沒有 p95，判讀補幀成本時要知道。

## 程式註解裡提到的舊章節

程式與其他文件裡還有「見 `docs/TODO.md` §X」的註解指到已刪的章節（§A.6、§H、§I、§J、§K.dd.select、§M.1.f、§N.5、§B-DUMP、
§INPUT-STALL-WAKE、§VKFIX 等）。這些都已結案或不做，背景看該檔的 `git log`／`git blame`；HEVC 1440p120 的解碼上限說明在
`docs/troubleshooting.md`。日後改到那些檔時順手把註解改掉。
