# 一卡一眼 Vulkan layer（VK_LAYER_VIPLE_dualgpu）

Linux 主機有兩張 NVIDIA 顯示卡時，讓 PCVR 遊戲的左眼畫在第一張卡、右眼畫在第二張卡，兩張卡各自就地擷取、
各自用 NVENC 編碼，送給頭盔。遊戲本身不需要修改，也不需要知道有第二張卡。

## 原理

- 遊戲只看得到第一張卡（A）。layer 在第二張卡（B）建一份對應的裝置與物件，把 command buffer 的錄製寫成兩份。
- 提交時依眼別決定只送 A、只送 B 或兩邊都送：
  - 單 pass 遊戲：看 OpenXR runtime 寫的眼別狀態（`../runtime/viple_eye_state.h`）。
  - 多 pass 遊戲（每眼各自一張貼圖，例如經 xrizer 的 OpenVR 遊戲）：看「哪張貼圖被複製到 swapchain 的哪一層」，
    逐 pass 判斷眼別（`viple_layer_mp.inc`）。
  - 單一 render pass 畫兩眼的立體繪圖：認得出單眼版才分（`viple_layer_mvs.inc`、`viple_layer_mvx.inc`）。
- 兩張卡的繪圖重疊執行；每張卡把自己那一眼複製進擷取環，經 `../runtime` 的擷取連線交給 server 編碼。
- 第二張卡做不到一致結果的呼叫（產生器分類成「停用分眼」）會讓這個裝置退回單卡直通。

## 建置

```bash
bash build.sh [--test-tools] [輸出目錄]
```

- 需要 g++（C++20）、python3、Vulkan 標頭與 `/usr/share/vulkan/registry/vk.xml`。
- `gen/gen_all.sh` 由 vk.xml 重新產生格式表與函式包裝（`viple_gen_*.inc`、`viple_fmt_gen.inc`），build.sh 每次都會跑。
- `--test-tools` 另建開發驗證用的雙卡接收端 `viple_eye_recv`（逐像素核對、條碼對幀）與 `read_barcode.ptx`。

Windows（§VR-DUALGPU-WIN，DXVK＋OpenComposite＋`../runtime` 的 Windows 版）：`bash build_win.sh [輸出目錄]`（MSYS2 ucrt64 的 g++、
Vulkan SDK 的標頭與 vk.xml），產出 `VkLayer_viple_dualgpu.dll` 與 manifest。作業系統相關的部分在 `viple_layer_os_posix.h`／
`viple_layer_os_win32.h`（namespace `vos`），Linux 專屬的髒頁追蹤與取樣（`viple_layer_dirty.inc`、`viple_layer_prof.inc`）在 Windows 換成
`viple_layer_win32.inc`（寫入監看 `MEM_WRITE_WATCH`＋`GetWriteWatch`）。擷取是 named pipe＋`OPAQUE_WIN32`（handle 由 server 自己
`DuplicateHandle`，layer 留著直到擷取環釋放）；開發驗證的接收端是 `../recv/viple_vr_recv_win.cpp`（`--layer-mode dual --layer-capture`）。
只有一張卡時可用開發用的 `VIPLE_MIRROR_DEV_SAME_GPU=1`（同一張卡開兩個 VkDevice，只驗正確性）。

## 目前的狀態（2026-12-07）

- 在 CachyOS 雙 GTX 1660 Ti 上，用 Eleven Table Tennis（DXVK／D3D11，經 xrizer）由真頭盔配戴驗過：
  每眼 2160@72 兩眼都和單卡逐像素一致。
- 設定由 server 在握手時下發（`viple_layer_cfg.inc`、`../common/viple_vr_ipc.h` 的 LayerProfile）：VR 場次期間 layer 連上
  server 的 abstract 控制 socket，送自己的 SteamAppId；不是這一場的遊戲一律直通，是的話照這款遊戲的已知設定
  （`Sunshine/src/vr/vr_dualgpu_profiles.h` 的 `kProfiles`）；沒有已知設定的遊戲用保守的共同設定。這張表只是設定，不決定能不能用兩張卡
  （§DUAL-RULES，2.1.28）。擷取也改連 server 給的 abstract 名稱（容器裡也連得到）。
  連不上 server（開發腳本）時照舊讀 `VIPLE_MIRROR_*` 環境變數。
- layer 匯出 `viple_dualgpu_layer_state()`，OpenXR runtime 在 xrCreateSession 問它分眼是否成立，不成立就自己擷取並排。
- 中途停分眼（§VR-DUALGPU B5）：第一張卡改畫兩眼，多 pass 的兩條擷取連線換新的擷取環立即重連、右眼也從第一張卡送（server 把
  右眼的編碼器搬到第一張卡），畫面不斷；停之前就開始錄的 command buffer 在第一張卡上只有左眼，含有它們的幀不送（通常 1～2 幀；擋過 10 幀而且滿 0.5 秒還有才放行）。
  layer 在控制連線送 `LayerReport{DualDegraded, reason}`，server 通知頭盔並決定要不要記失敗紀錄。
- 第二張卡自己壞掉（§DUAL-BFAIL 2026-12-17，`viple_layer_bfail.h`／`viple_layer_bfail.inc`）：配置失敗、提交或等待回錯誤、同一筆在
  第一張卡做完 3 秒後還沒做完（卡住），都走上面的停分眼。後兩種不等第二張卡、也不再呼叫它的驅動（函式表換成立刻返回的空函式），
  它的物件、裝置與 instance 留到行程結束。卡在驅動呼叫裡面的救不了，要等驅動的逾時機制。
  例外（§DUAL-BFAIL-RING，12-18）：layer 自己的擷取環與縮放暫存圖配不到記憶體時會再試，要持續 10 秒、失敗 5 次才算故障
  （`viple_layer_ring_policy.h` 的 `ring_fail_is_fault`；遊戲剛載入時常常只是瞬間吃滿）。遊戲自己的資源配不到照舊當場算（那塊資源在第二張卡上就缺了）。
  發現之後就不再送東西給第二張卡（包括配置失敗：綁在那塊記憶體上的影像一用到就是 MMU fault），下一次送出的開頭就停分眼並回報，
  載入畫面沒有交 XR 幀時也一樣。
- server 可以命令 layer（`LayerCommand`，每個擷取幀不等待地讀一次）：`StopSplit` 停分眼；`VerifyNow` 記在 `g_mp.verify_req`。
- 開發用注入 `VIPLE_MIRROR_DEV_FAULT=<種類>:<秒>`（server 的 `vr_dual_gpu_dev_fault` 下發）：`degrade` 自己停分眼、`stall` 停送擷取幀
  （驗 server「第二條擷取連線 2 秒沒有幀」的後備判斷）、`blost` 第二張卡裝置遺失、`bhang` 第二張卡卡住、`balloc` 第二張卡配置失敗、
  `badeye` 第二張卡的右眼每 3 筆 draw 少 1 筆（驗 §DUAL-VERIFY 抓得到）、`stale` 核對時第一張卡的右眼每 3 筆少 1 筆（驗不會誤判）。
  注入過的場次回報的原因一律是 `DevInjected`，server 不留下影響之後場次的失敗紀錄。
  `vr_dual_gpu_dev_fault` 的完整清單：`degrade:<秒>`｜`stall:<秒>`｜`badeye:<秒>`｜`stale:<秒>`｜`blost:<秒>`｜`bhang:<秒>`｜`balloc:<秒>`
  （以上下發給 layer）、`gpu:<秒>`（server 當成第二張卡收到 Xid）、`stopcmd:<秒>`（server 送 `StopSplit` 命令給 layer，驗命令那條路）。
- 兩張實體卡的驗證小程式：`../../../tests/linux_vr/layer_fail_it.sh <layer 輸出目錄>`（不用遊戲、不碰常駐的 server）。
- 執行中核對第二張卡畫得對不對（§DUAL-VERIFY）：A 短暫也畫右眼，同一幀和 B 那份縮成 256×256 分塊比；A 追不上時用左眼當裁判。
  規則與門檻在 `viple_layer_verify.h`（單元測試 `tests/unit/test_vr_dual_verify.cpp`），Vulkan 部分在 `viple_layer_verify.inc`。
  有內容後 8 秒、換場景、每 3～10 分鐘、server 要求時各一次；連續兩輪判 B 畫錯才算確定。內容不同（粒子、只畫在右眼的 HUD、少幾筆 draw）只記 log；
  B 的右眼空白（整片單色、A 有內容）或凍住（A 的右眼整個畫面在動、B 的一塊都沒變）是明確故障，連續兩輪就停分眼、由 A 畫兩眼（§DUAL-VERIFY-HARD，不看 `kVerifyContentActs`）。
  直接用 Vulkan 的引擎還不能核對。開發用：`VIPLE_MIRROR_VERIFY_SCHED`（0＝關；開場:定期:第二輪:換場景，毫秒）、注入 `badeye`／`stale`／`bblank`／`bfreeze`（後兩個只改核對看到的縮圖）；
  實體卡驗證 `tests/linux_vr/dual_verify/dual_verify.sh`。
- §DUAL-QUAD：遊戲有在交 OpenXR 平面層時，擷取的複製照常送出，但等 runtime 在 xrEndFrame 交來清單、兩張卡各自畫上去之後才送 server。
  順序、混色與介面在 `../common/viple_xr_quads.h`（單元測試 `tests/unit/test_vr_xr_quads.cpp`），Vulkan 部分在 `viple_layer_quad.inc`；
  shader 共用 `../runtime/quad.vert`、`quad.frag`，改了要重產 `viple_layer_quad_spv.h`（指令在檔頭）。

## 不對稱：弱卡那隻眼只降周邊的著色密度（開發中，預設關）

設計見 `docs/specs/odd_eye_asymmetric.md`（§2.1、§4）。兩張卡速度不同時，讓第二張卡（B，畫右眼）那隻眼的**周邊**用
variable rate shading（`VK_KHR_fragment_shading_rate` 的密度附件）少算一點，中央維持 1×1；第一張卡（A）那隻眼不動。
程式在 `viple_layer_vrs.inc`。

| 設定（server 的 layer 設定或環境變數） | 值 | 說明 |
|---|---|---|
| `VIPLE_MIRROR_ASYM_VRS` | `off`（預設）｜`2x1`｜`2x2`｜`4x4`｜`auto` | 周邊最粗到哪一級（§4.4 的 1～3 級）。`off` 時不開擴充、不改 pipeline、不掛附件，行為和沒有這項功能完全一樣。`auto` 依兩張卡每幀畫完那隻眼的 busy 時間自動升降級數：0＝不省（不掛附件）、1＝2×2／清晰 0.75、2＝4×4／清晰 0.6（開場）、3＝4×4／清晰 0.45；每幀開頭選一次，所有繪圖層同一級，附件一次把各級×中心建好 |
| `VIPLE_MIRROR_ASYM_VRS_CENTER` | 預設 `0.6` | 中央 1×1 區的半徑，以「半寬、半高＝1」的橢圓座標量（方形眼睛約占面積 28%）；`auto` 時取代第 2 級，第 1／3 級按 1.25／0.75 倍比例，低於 0.45 以 0.45 計 |
| `VIPLE_MIRROR_ASYM_VRS_RING` | 預設 `0.15` | 往外每一圈過渡的寬度（同上座標）：中央 → 2×1 → 2×2 → 4×4，做到設定的那一級為止 |

- 只在 B 的裝置開擴充；B 的 graphics pipeline 帶「pipeline 密度 1×1、附件密度取代」的 combiner。
- 只有多 pass 分眼（`VIPLE_MIRROR_MP=1`）判定「只送第二張卡」、而且有深度附件的繪圖層，在 B 的 `vkCmdBeginRendering` 掛密度附件。
  陰影與共用的中間貼圖（兩張卡都畫）、旁觀鏡頭、沒有深度附件的後製都維持 1×1。viewport 分眼、一次畫兩眼（MVS）第一版不支援。
- 附件依眼睛尺寸與 sample 數各建一張（R8_UINT，一格 = 裝置的 `minFragmentShadingRateAttachmentTexelSize`，NVIDIA 是 16×16）；
  每一級填「這個 sample 數支援、面積不超過這一級的最大密度」。GTX 1660 Ti 在 8× MSAA 只支援 1×2，所以 Eleven Table Tennis
  （眼睛是 8× MSAA）的 `2x2`、`4x4` 周邊實際都是 1×2，`2x1` 那一圈也是 1×2。
- log：`[VIPLE-VR-DUAL] asym-vrs ...`（開了沒有、裝置支援的密度、附件建好沒有、每幀掛了幾個繪圖層）。

## 另一眼的前置繪圖層不在第二張卡畫（`VIPLE_MIRROR_SKIP_OTHER_EYE_PRE`，預設關；桌球的已知設定開）

多 pass 遊戲每一眼前面常有自己的前置繪圖層（深度 prepass、陰影圖、螢幕空間陰影）。它們沒有眼別，所以兩張卡都畫，但左眼那一組
只給左眼的場景層用，B 白畫了。程式在 `viple_layer_ep.inc`。

- 規則：一個兩張卡都畫、沒有眼別的繪圖層，如果它的每個輸出在 B 下一次讀之前都會被 B 自己在同一條 command buffer 裡整張蓋掉
  （loadOp 不是 LOAD、renderArea 滿版），而且讀它的只有同樣可以跳的繪圖層，就是「另一眼的前置繪圖層」，B 不 begin。
  B 的讀包括 descriptor 取樣（含深度格式）、以 LOAD 當 attachment、copy 的來源與目的、push descriptor、產生的包裝。
  綁了 storage 類 descriptor 的繪圖層一律不跳。
- 學習：繪圖層的鍵＝attachment 與 loadOp、renderArea 的雜湊＋這個雜湊在這條 command buffer 第幾次出現；每條 command buffer
  結束時結算，連續 30 次乾淨才開始跳。
- 安全網：跳過之後 B 在蓋掉之前讀到它的輸出、輸出到 command buffer 結束都沒被蓋掉、或被別條 command buffer 蓋掉，這個鍵就
  永遠改回 B 照畫（那一次 B 讀到舊內容）。舊式 render pass 出現時，還在追蹤的輸出一律當成被讀。
- log：`[VIPLE-VR-DUAL] ep-skip ...`（學到哪些繪圖層、安全網改回、每 5 秒 B 跳過幾層幾個 draw）。

## 中間貼圖往回推是哪一眼（`VIPLE_MIRROR_INTER`，2.1.187 起；2.1.196 起預設開）

有些遊戲先把一眼畫進中間貼圖、做完後處理，最後才用一兩筆 draw 貼到眼睛貼圖。眼別只在最後那一步看得到，前面全部兩張卡都畫，
等於沒有分工。這一項從最後那一步往回推。純邏輯在 `viple_layer_inter.h`（單元測試 `tests/unit/test_vr_dual_inter.cpp`），接線在
`viple_layer_inter.inc`。

- 值：不設或 `2` 分眼加量測式切斷、`1` 分眼（只用證明得出來的判斷）、`probe` 只學與統計、`0` 關。只在 `VIPLE_MIRROR_MP=1`、DXVK、兩眼用複製交給 XR swapchain 時作用。
- 猜：節點＝一次繪圖層或一次影像複製，鍵＝附件與載入方式＋這一幀畫到哪一眼＋第幾次出現（左右眼共用一張貼圖也分得開）。
  記下誰讀了誰的輸出，連續 30 幀沒有新的讀者才推論；只有一眼用得到才只給那張卡。很少出現的層也是等 30 幀，不是等它出現 30 次
  （不然它讀到的整串永遠當成兩眼都要）；900 幀沒再發生的讀取會忘掉。
- 核對：每張影像記「內容在哪張卡是對的」，經過兩張都畫的繪圖層與複製也會往下傳。那一眼的眼睛貼圖、桌面視窗、CPU 讀回、compute 或看不懂的
  用途讀到不對的內容＝猜錯：這一對與下一對不送（§DUAL-TAINT），那個節點永遠改回兩張都畫。滿 16 次整場停用。
- 當成兩眼都要：compute 用到、拷到 buffer、陣列或 mipmap 的貼圖、會寫 storage 或 transform feedback 的繪圖層、沒清就接著畫在另一眼上面的。
- 「第二眼用不到第一眼留下的內容」只採用能證明的：`loadOp` 不是 `LOAD` 且滿版、整張 clear、barrier 的 `oldLayout` 是 `UNDEFINED`、第一筆 draw
  之前就用 `vkCmdClearAttachments` 整張清掉、整層沒有 draw、綁了深度但每一筆 draw 都沒開深度／模板／depth bounds 測試。唯讀的深度只算讀、不算寫。
- 會不會寫 storage、讀了哪幾個 set 看 pipeline 的 SPIR-V（`viple_layer_inter_spv.h`），看不懂的 shader 才看 set layout 的型別
  （DXVK 把唯讀的 StructuredBuffer 也翻成 `STORAGE_BUFFER`）。
- `probe` 另外列出還是兩張都要的 draw 是被哪一層要去的（`why both`）、每一張要兩眼的貼圖與原因，並用 occlusion query 量「接著畫的那一層，第一筆 draw 有沒有蓋滿整張」，估計多會這個判斷能多分多少。
  這是量測、不是判斷，`1` 不會拿來用。
- `2`（量測式切斷，純邏輯在 `viple_layer_inter_cut.h`）：第一筆 draw 蓋滿整張的層，保留的舊內容不算讀。蓋不蓋得滿錄製當下證明不了，所以先量滿 16 次才相信，
  之後**每一次**都在畫它的那張卡用 precise occlusion query 量，送出那一對之前全部核對。沒蓋滿：那一對與已經錄好還沒送的都不送、兩張卡重畫兩幀、那一層不再切（15 秒內接連錯 8 次才整場不切）。
  隔很多幀才重畫的內容不切，兩張卡都畫。
  query 看不出來的（混合、discard、沒寫到某張附件、開著深度測試）錄製時就不切。剩下的風險與理由見 `docs/specs/linux_vr_backend_v2.md` §4.5.1。
- 整個停用：繪圖層在一條以上的執行緒錄、command buffer 會重複送、次級 command buffer、兩眼並排在同一張貼圖（那個另有做法）。
- 已知限制：只在一張卡畫過、之後不再畫、突然給另一眼用的貼圖，會抓到並停送兩對，但那張卡上的內容要等遊戲重畫才會對。
  隔很多幀才重畫一次、而另一眼第一次讀得比較晚的貼圖也是。
- log：`[VIPLE-DUAL-INTER]`（見 `docs/log_tags.md`）。

## 每條執行緒在等什麼（THREAD-WAIT，跟 `VIPLE_MIRROR_RPTIME` 同一個開關）

雙卡時兩張卡可能都只忙六成、卻只有約 49 fps：時間花在執行緒互相等，但原本的統計看不出是
哪條執行緒在等哪個呼叫。`VIPLE_MIRROR_RPTIME=1`（server 設定檔或環境變數，讀法和逐 pass
GPU 計時相同）開著時，layer 會多量這一項；沒開就只多一個布林判斷，不查表、不取時間。

- 純邏輯在 `viple_layer_thread_wait.h`：固定表 32 格專用列加最後一格 `other`
  （超過 32 條執行緒都記到 `other`，格子不回收），每格記累計奈秒、次數、單次最大值。
  熱路徑只有兩次取時間、一次查表與 relaxed 原子累加，不拿鎖、不配置記憶體；
  TLS 只多一個指標（指向自己那一列），沒有解構時要等人的靜態物件。
- 分兩層，各自互斥、可以重疊：外層是應用程式的 API 呼叫（巢狀只算最外層），
  內層是 layer 內部的原因——等外層鎖 `g.mu.lock_outer()`、等第二張卡錄製佇列
  `Bq::wait`、等第二張卡做完 `s1b_wait_b`／`s1b_drain_b`。所以「submit 6 ms 裡有
  2 ms 在等鎖」會同時出現在外層的 submit 與內層的 lock。
- 外層掛在這些進入點的最外層：`vkQueueSubmit`／`vkQueueSubmit2`（submit）、
  `vkQueuePresentKHR`（present）、`vkWaitForFences`（fence）、`vkWaitSemaphores`（sem）、
  `vkAcquireNextImage(2)KHR`（acquire）、`vkQueueWaitIdle`／`vkDeviceWaitIdle`（idle）、
  `vkMapMemory` 家族含 Map2／Unmap2（map）。`vkGetQueryPoolResults` 特殊：
  帶 `WAIT` 旗標、或 layer 自己在 `s2b_get_query` 裡等第二張卡才計時到 query；
  純輪詢只記呼叫次數 `n` 與回 `NOT_READY` 的次數 `notready`。
- 每 5 秒跟 MP-STAT 同一個視窗（`viple_layer_mp.inc` 的 `mp_stats_tick`）印一行
  （第一個視窗只建基準快照、不印）：

  ```
  THREAD-WAIT 5.0s frames=N tid=… name=… | per_frame ms: submit=… present=… fence=… sem=… query=…(n=…,notready=…) acquire=… idle=… map=… | inside: lock=… bq=… waitB=…
  ```

  依總等待時間取前 8 條，只印不為零的欄，每幀總計不到 0.05 ms 的執行緒不印。
  執行緒名稱只在列印時讀（Linux 的 `/proc/self/task/<tid>/comm`、Windows 的
  `GetThreadDescription`，經 `vos::thread_name`），讀不到就空白；`other` 列沒有
  單一執行緒，tid 印 0、name 印 `other`。
- 沒掛的：內層鎖（只量外層鎖的等待）、其他 mutex／condition variable、以及
  `s1b_wait_oldest_unlocked`、背壓、`wait_fly` 這類等第二張卡的幫手函式——
  它們的時間仍算在最外層 API 裡，但不會進 `waitB`。純邏輯的單元測試是
  `tests/unit/test_dualgpu_thread_wait.cpp`（巢狀、兩層分類、33 條以上、
  快照相減、並行加總）。

## 授權

GPL-3.0，與 VipleStream server 相同。`gen/` 的產生器讀 Khronos 的 `vk.xml`（Apache-2.0）。

同類的開源專案 [vrdual](https://github.com/adderek/vrdual)（Apache-2.0）也用「Vulkan layer 把繪圖鏡像到第二張卡、
每張卡畫一眼」的做法；本 layer 是獨立實作，進 repo 前做過程式碼相似度比對。
