# VipleStream — 待辦清單

只列**尚待 / 進行中 / 等硬體 / 等驅動**的條目。
已完成項目 → git log。歷史背景 → git log 與 docs/。

## 2026-12-04 §STATE-FILE 配對清單的安全讀寫（Windows 的整機驗證待做）

- `sunshine_state.json` 改成原子寫入並留 `.bak`，主檔壞掉時自動還原（`Sunshine/src/state_file.*`）。單元測試 Linux 18 項、Windows 17 項；Linux 測試實例端到端 29 項全過（`scripts/ut/state_file_e2e.sh`）（截成 0 位元組後重啟、還原後已取消的裝置不復活、寫不進去時回報失敗、讀不到時不覆寫、刪檔重設不還原）。
- **待做**：Windows 測試實例跑同一組（重點是服務身分下 `.bak`／暫存檔的權限）。
- **維持原本行為**：主檔與 `.bak` 都壞時，網頁介面會回到「第一次設定」，`origin_web_ui_allowed` 允許的來源都能設第一組帳密。要不要改成只准本機設定，之後再評估（沒有螢幕的主機會被鎖在外面）。

## 2026-12-03 §VR-AV1-LOSS 頭盔 VR 用 AV1 時丟一張就整場花掉（這一版的 VR 停用 AV1）

- **現象（配戴）**：12-03 晚上桌球與拳擊各一場，AV1、2880×2880@144、全速。兩場都在第一次「整張畫面救不回來」之後畫面花到場次結束（分別在開場後 78 秒與 165 秒），使用者 8～9 秒後用組合鍵退出。
- **證據**：client log 在 `[VIPLE-VR-LOSS] frame N unrecoverable` 的同一秒起，`av1_v4l2m2m` 每秒吐出數十個空的 capture buffer（`outside draining: last=0 bytesused=0`），一路到結束；`[VIPLE-VR-FRAME]` 的 decoded 從每 10 秒 1440 掉到 938、`fifoSkipped` 453。host 有送 `refresh wave … reason=loss`，client 的恢復狀態機也記成 recovered（83 ms），但畫面沒有回來。client 沒有當掉。同樣的丟幀在 HEVC 下靠 intra refresh 波恢復，沒有這個問題。
- **根因（由紀錄推論，還沒做對照實驗）**：AV1 的 inter 幀缺參考時，頭盔的硬體解碼器整張放棄；intra refresh 波裡的每一張仍是 inter 幀，鏈斷了就接不回來，要到完整畫面才行。恢復狀態機只看「wave 送完」，不看解碼器有沒有真的出畫面，所以不會改要 IDR。
- **這一版的處置**：
  - server 不宣告 `VIPLE_VR_SERVER_CAP_VR_AV1`（`nvhttp.cpp` 有註解），新版 client 的 VR 一律走 HEVC，設定選了 AV1 也一樣（log：`host does not advertise VR AV1`）。
  - server 對 AV1 的 VR 場次，LOSS 改用 IDR 當恢復點（`video.cpp` §VR-AV1-LOSS）。這是給還在用舊開發版 client、會自動選 AV1 的頭盔；解碼器收到 IDR 能不能恢復還沒實測。
- **下一步（做完才恢復 VR 的 AV1）**：AV1 的丟幀恢復改用參考幀失效（RFI），或丟幀後停送到完整畫面為止；恢復狀態機加上「解碼器真的恢復出畫面」的確認，沒有就要 IDR；用真頭盔加丟幀注入（client 的 `injectLossSec`／`injectDropEvery`）對 AV1 與 HEVC 各驗一輪；通過後才宣告能力位元。
- **檢討**：12-02 啟用 VR 的 AV1 時只量了碼率、延遲、畫質，沒有做丟幀恢復測試。之後換編碼格式或恢復機制，丟幀注入是必驗項目。

## 2026-12-03 §FIX2 發佈前審查修正波 2

- **已做**：
  - `video.cpp`：`flat_mv_content_paced` 也複製到軟體編碼的備援裝置（portal 走軟體編碼時才有差）。
  - §VR-FRUC-SRV-COMPAT（審查 #48）：VR 補幀在 auto 模式下，host 協商時沒同意送協力向量（v2.0.338、沒有向量的 host、host 關掉、沒有多連線）就允許本地補幀；host 有同意時，**真的收過第一筆向量之後**才只用 server 向量（自動停用時只留時間扭曲）；同意了卻一直送不到（例如在外面不走 VPN、沒有多連線可走）也照舊有本地補幀。`XrVideo::setServerMvAgreed()`，由 `session.cpp` 在 `/launch` 回應後設。
  - `docs/steam_frame_client.md` 的檔名標記清單照 #43 更新；`docs/specs/vr_render_scale_auto.md`（一場只做一次決策）與 `docs/specs/flat_fruc_server_assist.md` §6.7（自動停用只算連續的新畫面）補上 §FIX1 之後的行為。
- **還沒驗**：§VR-FRUC-SRV-COMPAT 只在帶 OpenXR 的建置才會編到（頭盔 arm64；Windows 一般建置不含），要在頭盔建置時確認編得過，並用新 client 對 v2.0.338 的 host 跑一場半速確認有補幀。Windows 的 `build_moonlight.cmd --openxr` 目前編不過，和這次改動無關：`xrbufferauto.h` 與 `xrvideo.h` 的 `std::min`／`std::max` 被 Windows 標頭的同名巨集蓋掉（加括號或定義 `NOMINMAX` 即可），所以這個組態暫時不能拿來驗頭盔相關的程式。
- **這一版不做**：#22（`fps_change` 後平面向量估計器還用舊幀率，要開被動模式才會遇到）、#26（DRM 關閉的建置組合用到 libcap 卻沒連結，發佈建置不受影響）、Linux `vr_fruc_mv_vk.cpp` 的退避與「上一幀的向量可能掛到這一幀」（Linux VR 擷取是預設關閉的實驗功能）。
## 2026-12-03 §FIX1 發佈前審查修正波 1（2.0.414）

來源：靜態審查 v2.0.338..f4d70ace 的驗證後發現（`temp/agents/1203/review_full/findings.md`，編號照該檔）。七個本地 commit（主旨都是 `v2.0.414: …`）：client 補幀與放大（Fix FRUC grid aspect…）、VR AV1 相容（Gate VR AV1…）、問題回報與其他 client（Fix problem report…）、server 平面協力補幀（Stop flat FRUC auto-off…）、server VR（One render-scale decision…）、server log 上傳與其他（Fix prev-log upload…）、設定項文件與網頁（Document FRUC assist options…）。

- **已修**：client #4（協力補幀格寬分水平／垂直，D3D11、Linux Vulkan、Android GLES）、#19（yuv420 bicubic 用真的 texel 大小）、#39、#40＋§VKFIX 三項（放大成本各路徑統一成「一個來源幀內所有放大 draw 加總、不含 overlay 與 Stage 0」；暫停補幀時的 Stage 0 不算；Stage 0 前補 barrier）、#41（VAAPI_VK 暫停補幀不再黑畫面、FRUC 初始化失敗退回純 VAAPI）、#10、#21（平面場次封包也帶 pts，FIFO 對齊開始生效）、LOGFIX-H（收幀間隔用 decode unit 到達時間）；#1／#9（新增 `VIPLE_VR_SERVER_CAP_VR_AV1`，server 沒宣告就不送 VR AV1）、#2、#11～#14、#20、#42、#43、player_format 語料固定種子、LOGFIX-B（當機處理先寫 dump 再寫 log）、無號時間相減（INPUT-STALL 看門狗、common-c 的 vrRec）；server #5（自動停用只算連續新畫面的間隔，portal 事件驅動擷取不看間隔）、#23、#24、F1（portal DMA-BUF 改成協力補幀要 CPU 像素時才懶複製）、#6、#7（§VR-RSCALE-AUTO 一場只做一次決策、試升在下一場確認）、#44、#45（2D 的 AV1 不再套 §VR-AV1-CBR 縮放）、#25＋§VIPLE-WAKE 審查後待修三項（「啟動時也叫醒」維持，理由見 `misc.cpp` 的 `init()`）、#27、#36、#37、#38、設定項文件與網頁（`flat_fruc_srv`、`vr_fruc_srv` 上設定頁，其餘登記成只放設定檔）、`test_vr_fruc_srv` 的 Windows 保護。
- **整合時調整**：`display_vram.cpp` 的 `d3d_base_encode_device` 自己有一份 flat_mv 欄位，補上 `flat_mv_content_paced` 並在兩個 wrapper 的 `convert()` 複製（原本 Windows server 編不過）。本機的 `build-tools/compile_d3d11_shaders.ps1` 補編 `d3d11_yuv420_bicubic_cas_pixel`（`ENABLE_CAS=1`，原本漏編；不入 git）。
- **驗證**：Windows client／server、Android 2.0.414 都用 build script 編過；`--help` 兩次 rc=0；`--viple-test-crash` 與 `=thread` 都產生 `.dmp`，`[VIPLE-CRASH]` 診斷行在 `Minidump written to: VipleStream-<id>.dmp` 之前。單元測試：`test_logdrop_prevlog` 10、`test_vr_render_scale_auto` 13、`test_flat_mv_wire` 10、`test_logdrop_policy` 8、`test_config_consistency` 6（單檔編譯）、desktop_mode QML 13、update_assets 249、xr_hotkeys、player_format（只看畫面 28/30，錯的兩支只差魚眼視角；檔名 90/90；selftest 0；語料兩次產生 40 支逐位元相同）、Android `ReleaseAssetNamesTest`、`xr_guard_scan`（0）全過。`test_logdrop`、`test_vr_fruc_srv` 要 boost，獨立編譯環境編不起來（完整建置的 server 有編到受影響的原始檔）。
- **還沒編過**：Linux client（`vkfruc.cpp` 的 `renderFrameVAAPIImport`、`ffmpeg.cpp` 的 `m_VaapiVkCompositeFailed` 段、`problemreporter.cpp` 的 Linux static_assert）、Linux server（`flat_fruc_mv_vk.cpp`、`portalgrab.cpp`、`misc.cpp`、`graphics.h`；`display_wake.cpp`、`nvenc_cuda.cpp` 只做過 WSL `-fsyntax-only`）、頭盔 arm64。發佈的 Linux 建置要特別看這幾檔。
- **還沒實機驗**（動態驗證階段要做）：
  - 協力補幀在補幀貼圖長寬比和擷取不同時（例如被夾成 1920x1080、串流 16:10）畫面下緣的位移，三個後端都要看。
  - D3D11 串流小於螢幕時 Catmull-Rom／CAS 是否變銳利、`[VIPLE-UPSCALE]` 量到的成本；Linux VkFruc 在 dual／triple 時成本約變原本 2～3 倍，確認開場不會直接降到雙線性。
  - VAAPI_VK（AMD RADV）按 Ctrl+Alt+Shift+F 暫停補幀不黑畫面；FRUC 初始化失敗退回純 VAAPI。
  - 平面 FIFO 對齊生效後 `[VIPLE-FRUC-SRV]` 命中率與延遲不變差。
  - Linux portal＋45 fps 遊戲或靜止桌面不再 `reason=fps` 自動停用；混合 GPU＋螢幕休眠時 `[VIPLE-WAKE]` 2 秒內放棄；Windows VR 用 `vr_fruc_srv_test_delay_ms` 觸發兩次 auto_off，冷卻依序 60 → 180 秒。
  - §VR-RSCALE-AUTO 新行為（一場一次決策、下一場確認試升）在頭盔上跑兩場以上。
  - 網頁設定頁的兩個新開關、問題回報被擋彈出視窗時的提示；Android 問題回報擋下時保留輸入；DesktopLaunchSegue 結束舊 app 再串流後頁面有被銷毀。
- **留給波 2**：
  - server 宣告 VR AV1：**改成這一版不宣告**，原因與重新啟用的條件見上面的 §VR-AV1-LOSS。
  - Linux `vr_fruc_mv_vk.cpp` 有和 #44 一樣的退避問題（`now - first_run > 15 s` 歸零、重試沒清 `prev_tp`），照 Windows 這次的改法。
  - #22（`fps_change` 後平面向量估計器還用舊幀率）、#26（DRM 關閉時 `misc.cpp` 用到 libcap 卻沒連結，`linux.cmake`）。
  - #41 只處理 VAAPI_VK；Vulkan HW／SW 路徑 FRUC 初始化失敗時仍用一般 ycbcr pipeline 畫（不黑），要不要退回別的 renderer 另案。
  - #21 讓平面場次的 FIFO 對齊真的會丟項目，之後改解碼迴圈或吞幀處理要考慮。
- **這一版不改**（統籌裁決）：#28～#34、#47（Linux 可攜安裝與 Linux VR 擷取的安全強化，這一版不附可攜包）、#35（palvr 的 rawdump 配置失敗）、#46（server 安裝包匯入自簽憑證）。文件類 #15～#18 由發佈流程處理。
- **已知弱點**：player_format 的 `cflathtb_A`（平面半高上下）固定種子後判對，但信心 0.65、simTB 0.57，只比門檻 0.5 高一點；`cflathtb_B` 是 0.91。偵測規則沒改。

## 2026-12-03 §LOGFIX 匿名 log 分析後的發佈前修正（client）

來源：`temp/agents/1203/LOGDROP_1203_ANALYSIS.md`（26 份匿名 log）。

- **A §Q-JITTER-CLOCK（QUIC jitter buffer 時間戳下溢）**：`quicJitterInsert()` 先取 now、投遞時把 `lastDeliverUs` 設成更晚，再用舊 now 檢查逾時，無號相減下溢，重排等待變 0（匿名 log：`sinceDeliver=18446744073709551613us`、`timedOut==lateAfterSkip`）。改成飽和相減（`quicElapsedUs`）、檢查開頭把 now 夾到 `lastDeliverUs`；FEC 群組過期窗、resync、`lateAfterSkip` 的 100 ms 窗一併改。另外缺口的等待改成只從「缺口後第一包到達」起算、拿掉「距上次投遞滿 maxWait」的外層閘門：只修下溢時連續丟包會把等待串成一列（模擬丟包 3% 的交付延遲 p99 37 ms，修前 36 ms），改完 14 ms。Qt 與 Android 兩份 `QuicTransport.c` 相同。server 端沒有接收用的 jitter buffer。
  - **量測證實**：把原始碼的插入／投遞／逾時段落抽出來編成獨立測試（`temp/agents/1203/logfix_jbtest/`，`harness.c`＋`sim.c`）。「亂序但都會到」：修前 1000 包跳過 200、`lateAfterSkip=200`，修後 0；真的遺失仍在約 10 ms 後跳過；時鐘倒退 2 ms 不再下溢。
  - **還沒驗**：真實串流裡的 QUIC jitter buffer。開發機有兩張網卡和 host 同網段，平面場次一律走 §FLAT-ML 多連線（log：`MP-QUIC stays off for this session`），根本不經過這段程式；Windows client 對 host 也沒有現成的亂序注入工具（頭盔的 `frame_inject.sh` 只有延遲／丟包）。要在單一路徑的 client（只有 Wi-Fi 的筆電、Android 手機、外部測試者）上看新版的 `§5a Jitter[...]` 10 秒統計：`lateAfterSkip` 應接近 0、`§Q-ACCT skip` 的 `sinceDeliver` 不再是 1.8e19。§FLAT-ML 自己的重排／補包路徑有沒有同類的無號相減沒有查。
- **B §VIPLE-CRASH（結束串流時當掉，根因未知）**：Windows 當機處理常式補上例外碼、出錯位址（模組＋RVA）、執行緒（主／其他）、前 16 格堆疊，同步寫到 `VipleStream-<id>.crash.txt`，下次啟動補進上一輪的 log（logdrop 的 crash 上傳讀那份）。另外修掉 `Minidump written to:` 那行被 QDebug 加引號、logdrop 的 `crashDumpName()` 認不出、三次當機全被標成 `unclean-exit` 的問題。驗證入口：`VipleStream.exe --viple-test-crash`（`=thread` 在別的執行緒當）。
  - **量測證實**：`--viple-test-crash`（主執行緒）與 `=thread` 都印出例外碼、`VipleStream.exe+RVA`、`thread=…(main|other)`、5～6 格堆疊（到 ntdll），旁邊的 `.crash.txt` 有寫；下次啟動補進上一輪 log 與這一輪 log 的兩條路徑都驗過（證據 `temp/agents/1203/logfix_crashtest/`）。
  - **重現沒有成功**：開發機 2.0.410 對 host（2.0.398）開「Remnant: From the Ashes」，用 SendInput 送 Ctrl+Alt+Shift+Q 結束，HEVC／AV1 × 補幀開／關各 5 次，共 20 場：19 場偵測到退出組合鍵、1 場在送鍵前被 host 結束（0x80030023），**0 次當機**，結束碼都是 0（`temp/agents/1203/logfix_runs/`）。開發機的平面場次走 §FLAT-ML，不經過 MP-QUIC 收尾；外部三次當機的安裝都是單一路徑、走 MP-QUIC，所以這裡沒有重現到同一條收尾路徑。
  - 三次當機裡兩次正好在 QUIC 收尾（`§Q.path-recovery: thread exiting` 與 `Transport subsystem cleaned up` 之間），而且當掉的不是主執行緒（主執行緒的收尾 log 還在繼續）；第三次在收尾 3 秒後的設定頁。讀碼沒有找到確定的缺陷（影像／音訊的 QUIC 回呼寫的是靜態 ring，不會 use-after-free）。**根因仍未確認**，要等新版的 `[VIPLE-CRASH]` 堆疊。
- **C §INPUT-STALL-WAKE（止血，根因未確認）**：Windows 串流時主迴圈的 `SDL_WaitEventTimeout` 上限 1000 → 16 ms（其他平台維持 1 秒）。迴圈開頭的定期工作都有自己的計時，不受影響。`recovered` 行補上 `wake=event|timeout`、這次等了多久、SDL 佇列裡的鍵鼠事件數與最舊一筆等了多久、停頓期間第一筆輸入等了多久、relative mouse。**根因（輸入進來了但 SDL 的等待沒被叫醒）仍未確認**；縮短等待只是讓漏叫最多晚 16 ms。
  - **量測**：同一台開發機、同一個遊戲、串流中 30 秒的 client 行程 CPU：2.0.405 13.8%、2.0.410 13.7%（單核百分比，各一場）。串流中畫面每秒 30～60 幀本來就會叫醒主迴圈，16 ms 上限沒有多出可量到的負擔。20 場重複測試都沒有出現 INPUT-STALL，所以新加的 `wake=…` 欄位還沒在真的停頓裡看過。純閒置（沒有影像進來）時的 CPU 沒有另外量。
- **E §AUD-OVFL-RATE**：`Audio packet queue overflow` 每秒最多一行、附這段期間的次數，收尾補一行總數。Qt 與 Android 兩份 `AudioStream.c` 相同。
- **H §FLAT-FRUC-SRV-AUTO-WHY**：client 自動停用協力補幀的原因分成 `host_frames_slow`（收到的幀間隔 p95 超過目標 1.5 倍或幀率不到 80%）、`client_render_slow`（收幀準時但出幀間隔超標）、`client_overload`（補幀 GPU 成本超標）、`host_vectors_missing`；log 與統計浮層用字照原因。匿名 log FMJH8Q（收到約 22 fps／目標 30）以後會標成 `host_frames_slow`。行為（仍會停用、60／180／300 秒再試）沒改；主機送得慢時停用協力其實沒有幫助，要不要改成不停用另案決定。Android 的 `FlatMvStore.java` 沒有改。
- **次要**：`[VIPLE-SRV-VER]` 另印 server 的 VipleStream 版號（GFE 版號的點換成底線，不會被匿名化當 IP 遮掉）；`testAudio` 失敗時印 SDL 錯誤字串、輸出裝置數與預設裝置名稱（`'s` 結尾的字遮掉）。I §OVL-RXLOSS（2.0.410）：統計浮層每條路徑的百分比標成「上行」（那是 client 送出的 ACK 遺失），另加一行「影像下行遺失: x%（FEC 後 y%）」，由 jitter buffer 的計數算（只有走 MP-QUIC 的場次才有這一行；§FLAT-ML 場次沒有）。浮層實際畫面沒有截圖確認。
- **建置**：Windows client 2.0.410（`--help` 兩次 rc=0）、Android 2.0.410 都編過。Linux client 與頭盔這次沒編：改動裡 Windows 專用的 API（當機處理、watchdog 欄位、16 ms 上限）都在 `Q_OS_WIN32` 裡；共用部分只用 SDL2／C 標準函式（`SDL_GetDefaultAudioInfo` 有 2.24 版的條件編譯）。
- **審查要注意**：測試時 CLI 的 `--video-codec`／`--frame-interpolation` 會被 `Session` 的 §K.15 存回設定；這次測完已把開發機的 `videocfg` 與 `frameInterpolation` 改回測前的 2／true。

## 2026-12-03 §CC1 CachyOS client 開機後 Vulkan SIGSEGV

2.0.399 起，Linux client 在 `main()` 裡、Qt／SDL 起執行緒之前，由主執行緒做完 NVIDIA ICD 的 negotiate，並用 `RTLD_NODELETE` 釘住映射（`nvicd_pin.cpp`）。失敗只記日誌，不擋啟動。Windows 這段是空的。

- **還沒做**：重開機後的冷啟動沒有再量（這次驅動已經暖機）。
- **捷徑**：`run-client.sh` 的 `libviple-nvicd-pin.so` 預載留著。2.0.399 起的 client 自己會釘，不需要預載；同一個目錄裡較舊的 AppImage 沒有這段，腳本若退回舊版仍需要。
- **不是這次的範圍**：RIFE native 在這台 1660 Ti 上 `blob alloc failed` 退回 block-match（2.0.399 短串又看到一次，原有現象）。

## 2026-12-03 §VIPLE-WAKE Linux server 螢幕休眠時先叫醒再擷取

2.0.404：KMS 找不到點亮的螢幕時（啟動、client 連線、串流中 plane 失去 framebuffer 超過 500 ms），先用一顆暫時的 uinput 滑鼠左右各移 1 px 叫醒螢幕，1.5 秒還沒好再補 D-Bus（`org.freedesktop.ScreenSaver`、GNOME 的 `PowerSaveMode`）與 KDE 的 `kscreen-doctor --dpms on`，最多等 6 秒，叫不醒就冷卻 15 秒。啟動時找不到螢幕不再是永久失敗，連線時會再探測。原本 output_name 的索引不在時改擷取第一台點亮的螢幕。不會讓螢幕常亮：喚醒只算一次使用者活動，之後照桌面的電源管理休眠。程式在 `Sunshine/src/platform/linux/display_wake.{h,cpp}`、`misc.cpp`、`kmsgrab.cpp`。

- **已在 CachyOS（KDE 6.8.3）實測**：啟動、連線、串流中關螢幕三條路徑都是 uinput 約 0.4～0.65 秒叫醒；`SimulateUserActivity` 在 KDE 叫不醒。
- **還沒做**：GNOME（`PowerSaveMode` 與 uinput）沒有實機驗。實體關機的螢幕（DP 會變成 disconnected）軟體叫不醒；全部螢幕都實體關掉時仍無法串流，要留一台螢幕通電（休眠沒關係）或插 HDMI／DP 假負載。portal／wlr 擷取沒有接喚醒（只有 KMS 與「啟動時沒有任何來源」兩種情況會叫）。
- **已知**：使用者在串流中自己按掉螢幕，0.5 秒後會被叫回來（擷取需要它亮著）。
- **審查後待修（都是小問題，12-03）**：
  - server 啟動時也會叫醒螢幕，所以每次重啟服務（更新、當掉後自動重啟）都會把關著的螢幕點亮一次。啟動時找不到螢幕不是永久失敗（client 連線時會再探測），可以改成只在連線與串流中叫醒；改之前要確認螢幕關著啟動時 `/serverinfo` 回報的編碼能力不會變空。
  - `display_wake.cpp` 的 `kBudget` 寫 6 秒，但備援路徑的 D-Bus 逾時（各 1 秒）與 `kscreen-doctor`（最多 3 秒）不從剩餘預算扣，最壞約 11 秒，而且是握著鎖、卡在 client 連線路徑上。
  - `misc.cpp` 的擷取來源 bitset 在鎖內寫、鎖外讀（`ensure_capture_sources()`、`display()`、`display_names()`），讀取端要拿同一把鎖或改成 atomic 快照。
- **§LX1 的「12:41 起 KMS 起不來」**：當時兩台 HDMI 是 `enabled=disabled`、`dpms=Off`（PowerDevil 關螢幕），Acer DP-2 實體關機；2.0.404 叫醒後 connector 776（HDMI-A-3）可擷取。所以 §LX1 待補的實機項目現在可以做了。

## 2026-12-03 §LX1 斷線時虛擬輸入放開

2.0.400：Linux 在拆 uinput／uhid 之前先送全部放開（滑鼠的相對與絕對兩顆都涵蓋）。Windows 只放開這個行程用 SendInput 按下的按鍵，ViGEm 拔除前送中立。macOS 同一個入口已寫，這次沒編。啟動後清掉 ambient capability，permitted 留給 KMS。

- **還沒做**：CachyOS 現在 HDMI-A-3（connector 776）沒有 encoder，2.0.400 與 2.0.398 都起不了 KMS，所以沒做「按住左鍵後斷線、桌面不卡住」。Acer DP-2 是 disconnected，1920×1080 沒量到。有 CRTC 之後補：`Screencasting with KMS`、左鍵斷線、Windows SendInput 實機。`/dev/input/event*` 的 EVIOCGKEY 這次沒有讀取權限。
- **已知**：子程式 CapPrm／CapEff／CapAmb 已是 0。CapInh 仍是 `0000000000a00000`（父行程 inheritable 的複本）。沒有 permitted 時這組 inheritable 給不了權限。這次沒有再清 CapInh。

---

## 優先級總覽

| 優先級 | 條目 | 待做事項 |
|---|---|---|
| **Active（M0～M4a 與 2.0.x 已發佈；剩下列尾項）** | **§VR** 2.0 Steam Frame（桌面模式 + PCVR） | 設計見 `docs/vr_architecture.md`、`docs/vr_protocol.md`、`docs/steam_frame_client.md`、`docs/steamvr_driver.md`；完成史在 git log。近期待辦見下方各日期章節與「§VR 補充」。**早期留下、還沒收掉的（多數要核對是否仍成立）**：(1) V4／V5 未解——9 次中 3 次 vrcompositor 自己重畫第 0 層（T4 圖案解不出）；消費端停止／standby 時 vrcompositor `AcquireSync` 逾時、`ReleaseSync 0x887a0001`，根因未明；維護 tick 每 60 s 建 D3D11 device 對串流的影響未量；RTSP dynamicRange 覆寫在現行 client 下觸發不到。(2) V5／V6 延後——註銷 hook／`--steamvr-driver uninstall`、T5／T7、PoC-10、PoC-5a（selftest `--preset` 未實作）；G-DRV 2（T4 不經 manual 的 1 h hold、`reproj` 獨立量測、Present 間隔 p99 要逐幀 log）、3／3'／3''（要 `--probe space` 與 `gdrv:chaperone-offset` preset）、4b／4c、5（空白注入）、6（T7）；`--attach-session`、`--only cleanup`；stub 模式下 guard 不還原；session 結束後 SteamVR 不會自動關（待核對）；上行 tracking 在下行斷線後改走 QUIC 且不回 ENet；GPU copy timestamp 抽樣；S3-09 重定值待確認（vr_architecture §8.2）。(3) XR 桌面——XR 模式平面 backend 仍建 swapchain、開場 shader 預熱；VAAPI 比軟解 R +3 的固定偏移（Frame iris 待實機比對）；Frame 左手面鍵幾何與左 view 開關實機確認。(4) 配戴 A/B——A4 overscan 0 vs 3；錯配若真的發生，再把 release 與 publish 併進同一段 queueMutex；§VR-REARM 的 Frame 實機驗證。(5) Windows CLI 串流行程被強制結束後可能停在結束階段（剩 1 條執行緒、`taskkill` 殺不掉、鎖住 `temp\moonlight`；打包腳本已改成把鎖住的檔案移到 `temp\moonlight.locked-*`），根因未查。(6) 實機 PoC-2b／G-β、PoC-F-pre（要使用者在場）。見下方「§VR 補充」 |
| **Active (已建置，逐項驗證大多還沒做)** | **§PERF-R2** 第二輪效率審查（2026-11-13～14） | A 節 49 項（不需實機就能改的）：47 項完成、2 項做了一半（A15 的 AVCodec／PyroWave 那一半、A21 的設定頁 VR 區 Loader），沒有略過或撤回的。Windows client／server、Android、頭盔 aarch64 都建得出來，Windows client `--help` 連跑兩次 rc=0；頭盔 11-14 兩場無人、三場配戴整場正常（注視點分塊走頂點屬性那條路）。**還沒做**：macOS server 的建置、依總表逐項驗、A25／A39 的畫面逐像素比對。B 節 32 項（要實機量測或配戴才能決定）還沒動。細節見下方「§PERF-R2」一節與本機 `temp/perf_review_1113/r2fix_00_summary.md` |
| **Active (Windows 已實作、驗測中)** | **§VR-RSCALE-AUTO** 依實測自動調整遊戲算圖解析度 | 2026-12-02：driver 的 `GetRecommendedRenderTargetSize`（既有 `vr_render_scale_pct`，下限開到 50）加上每款遊戲的記憶。server 只量 driver timing 的虛擬 vsync：`late ≥5%` 且 `missed ≥3%`（或 `submit/present <97%`）連續 20 秒降一階；乾淨 60 秒升一階；試升 40 秒內失敗退回並把等待加倍（60→600 秒）；下限 50%、上限是使用者設定。**順序：先降算圖（幀率與延遲不變），到下限才交給 client 的 §VR-RATE-AUTO 降幀率。** 每 app 記憶在 `vr_render_scale.json`，下一次遊戲啟動生效；server 也會即時送給 driver。設定頁 VR 分頁多了「自動／固定」與上限；client 有提示與 VR 說明面板的 `Render N%`。設計與量測 `docs/specs/vr_render_scale_auto.md`。**剩**：host 端到端驗測（正常不誤降／人為加大算圖會降／降了撐得住／解除後升回）、Linux VR server 接上同一組樣本（目前沒有 driver／timing 來源）。 |
| **Active (Windows R2 已實作並完成真頭盔與離線驗測；Linux server 已移植、只驗過模擬頭盔)** | **§VR-FRUC-SRV** VR server 協力向量補幀 | Windows host 在編碼前對每眼原始 VR 影像（含注視點分塊）做 D3D11 階層區塊比對，先扣已知頭部旋轉再留殘差；沿用 §VR-GAME-MV 的 `T_MV` 通道（新增 `server_assist`／`host_off`／`head_rot_subtracted` 旗標）。`/launch` 帶 `vrSrvFruc=1`、`vr_fruc_srv` 預設 enabled；`--vr-synth-mode auto`（預設）與 `server` 都只走 server／遊戲 MV，server 不支援或自動停用時安全退回 runtime ATW。**R2 改進（2.0.392）**：(1) D3D11 向量計算與讀回改在 `nvEncEncodePicture` 送出後經 `on_submitted` 與硬體 NVENC 並行執行（不增 1 幀延遲）；(2) 改用 `cs_filter_pack_l3` 1/8 細網格＋頭盔端無深度輕量 4-tap RG16F 前景選格。離線畫質：`tt_still` VMAF **88.25**（贏 Local 88.17 +0.08、贏 R1 87.71 +0.54）、`tt_sine2` **12.70**（贏 Local 11.96 +0.74）、背景假動態 0%；真頭盔實測（Steam Frame 0.5.11、Eleven Table Tennis、144 Hz 半速、tiles）：90s `auto` vs 同日 `local` MTP p50 **46.10 vs 47.10 ms**（−1.00 ms）、頭盔 video GPU **1.35 vs 2.32 ms**（−42%）、synthGpu **3.61 vs 6.07 ms**（−40%）、功耗 **14.64 vs 15.81 W**（−1.17 W）、向量頻寬 **620–633 kbps**（0.84%）；300s 穩態 0 當機、auto_off=0、MTP p50 **47.80 ms**（p95 **49.60 ms**）、host `gpu_q_avg=0.047 ms`。設計與量測 `docs/specs/vr_fruc_server_assist.md`。**Linux（2.0.412，§10）**：Vulkan compute 移植＋in-tree runtime 依 tick 蓋章姿態；向量原本送不出去是 Linux 主機的 ufw 丟掉多連線臨時埠的 PING（`[UFW BLOCK]` 與 link 埠一一對上、`rx ping=0`），改由 server 先從連線 socket 朝 client 送 4 位元組打開狀態防火牆（§VR-LINK-PUNCH，只在 Linux）。CachyOS 1660 Ti＋模擬頭盔：link 553 ms 確認、`MV-TX` 721 幀／10 s、client `MV-RX` 0 遺失、`dec fail=0`、`auto_off=0`、向量 GPU 0.18 ms、host 每幀多約 1.1 ms、幀率不變。已提交版本（2.0.412）在 CachyOS 複驗同樣結果，關掉 Linux VR 擷取時平面場次正常；Windows server 這輪沒有重建與部署（工作樹另有未完成的改動擋住建置），Windows 的 VR 向量沒有複驗。**剩**：Linux 真頭盔＋真遊戲（Eleven Table Tennis 要在 CachyOS 的 Steam 改用 in-tree OpenXR runtime）的 `GAMEMV use` 與畫質、Linux 的 `take()` 讀回改非同步（enc→send +0.57 ms）、單路徑（非 multilink）通道。 |
| **Active (Windows／Linux／Android 已量測)** | **§FLAT-FRUC-SRV** 平面串流 server 協力補幀 | 2.0.379（`4c24a68d`）＋ 2.0.380 支援 AV1：host 在編碼前用原始畫面算 1/8 網格向量（MED＋Exp-Golomb，60 fps 約 1.9～4.7 Mbps；AV1 桌面動態實測 668～680 kbps）包成 SEI（H.264/HEVC）或 `OBU_PADDING`（AV1）隨影像送出；client D3D11 只做位移＋混合（Intel 內顯 2.12～3.54 ms／幀、NVIDIA 0.20 ms）。**Linux 2.0.382 起**以 Vulkan 1.1 compute 後端支援（CPU 解碼 → 8-bit YUV420P/NV12 上傳，GTX 1660 Ti 實測 0.35～0.39 ms／幀、向量 100%，HEVC／AV1／H.264 都通）。設定頁兩個模式（內插／外推）＋CLI `--fruc-backend server\\|server-ll`、能力位元 0x1000、可選 `<VipleStreamFlatFrucSrvReason>`、`sunshine.conf` 的 `flat_fruc_srv`（預設開）；自動選碼維持 AV1 優先、無向量或主機不支援時自動退回 Generic 並顯示原因。離線 VMAF（補幀幀）51.5 對 Generic 40.9；端到端 H.264/HEVC/AV1 皆 120 fps、0 dropped、向量 100%。**2.0.383**：新安裝預設改「主機協力（內插）」；host 依量到的向量成本／出幀間隔自動停用（15 秒遲滯、60/180/300 秒再試，實測模擬 90 ms／幀於 25 秒停用、85 秒恢復並切回），client 另有兩窗口體驗門檻；單幀殘差信心讓 cut +0.24 dB、其他 6 段不變差。**剩**：主觀體感與玻璃到玻璃延遲。Android client 已在 Pixel 5 量過（安裝的是 2.0.400；HEVC／H.264 協力開與關都有畫面，向量整窗收到；這支手機沒有 AV1 解碼器，強制 AV1 改走 HEVC、沒有當掉）。Linux server 已於 2.0.395 做完（CachyOS：先是 portal 上傳，同日 KMS 單螢幕 1920×1080 也量過，見 `docs/specs/flat_fruc_server_assist.md` §6.8）。F1（2026-12-02）已量過、不採用：逐像素遮擋門檻（flick 最好 25.488，仍低於 repeat 26.047）、8 px 當預設（中位向量 7060 kbps、flick 更差）、向量與 NVENC 並行（client host p50 不變、內部 cpu_ms 0.27→2.58）。碼率低於 15 Mbps 維持 32 px。Linux client shader 未改。開發機 Intel 端到端這次沒能量（憑證未配對）；Linux 後端 2.0.384 起優先用 Vulkan 硬解（失敗才退回 CPU），仍固定 8-bit（10-bit／4:4:4 待後續）。設計與量測 `docs/specs/flat_fruc_server_assist.md`、`temp/agents/1201/J_compare.md`、`temp/agents/1201/STATUS_V1.md`。**KMS1（2026-12-02 晚）**：一次性 system unit 已備好、等使用者執行；這次 60 秒 portal 基準沒量。見下方「KMS1」。**NB1（2026-12-02）**：平面 `cs_pack` 在 3×3 中位數之後做鄰格重評分（採用）；文字段補幀幀 VMAF +19.5、host GPU 約 +0.16 ms。中位數之前的做法與 VR 孤立格前後都不採用。見規格 §6.9、VR 規格 §7.4。 |
| **Active (已實作並驗證 Windows；XR 桌面待 Frame 實測)** | **§H.4-AUTO／§H.4-SWITCH** client 解析度／更新率「自動（本機螢幕最佳）」＋host VDD 跟著切 | 2026-10-01：server `/serverinfo` 在 dd 開啟且 `output_name` 對得到已啟用裝置時回報該裝置**可切換的最高模式**＋`<DisplayModeSwitchable>1`（`EnumDisplaySettingsW` 列舉、快取 10 秒；否則退回 primary 目前模式）；client 解析度與 FPS 各加「自動」（新安裝預設；既有設定保留原值），串流時取串流視窗所在螢幕的桌面模式，與 host 可切換最高模式取小，預設位元率跟著重算；CLI `--resolution auto`／`--fps auto`。**已驗**（`<host>` VDD 閒置 1080p180）：serverinfo 回 3840x2160@244；1440p120、4K120 host 都切到要求模式、結束回 1080p180；自動在 1080p180 client 串 1920x1080@180、位元率 35 Mbps。S1（linux-builder x86_64 Flatpak＋無頭 Monado，runtime 20 Hz）：XR 桌面自動解析成 2560x1440@20、位元率 13 Mbps；順帶發現要求的 Hz 不在 VDD 模式表時 Windows 設模式整個失敗（1610）→ 加 §H.4-SNAP（顯示器改設 ≥ 要求值的最小可用 Hz），重測 host 切到 2560x1440@60。設定頁「自動」兩個項目已目視確認並補 zh_TW 翻譯（2026-10-02）。**待做**：XR 桌面自動在 Frame 實測（Frame 實際 72 Hz，預期 host 顯示器 snap 到 90 Hz、串流 72 fps）。 |
| **Active (已實作；之後已發多版，系統匣的真實更新還沒有人走過)** | **§SELF-UPDATE** host 自我更新（tray 兩段式 + CLI） | 2026-09-22 實作：HEAD-302 查版、GitHub asset digest 必驗、Windows 腳本兩段式 rename 回滾／Linux apt 路徑；Windows standalone 與 Linux CLI 皆已端到端驗證。**待做**：release 流程產生 SHA256SUMS 並簽章（目前信任 GitHub asset digest + TLS）；Windows 可對 exe 做 Authenticode 驗證。Linux 系統匣的真實更新已在 2026-11-26 走過一次（2.0.278→2.0.285），那項已刪。 |
| **Active (儀器已上線，待實測歸因)** | **§INPUT-STALL** 鍵鼠斷續（畫面正常、短暫失控後恢復） | 2026-09-21 兩端全管線儀器化後，合成鍵鼠測試四個量測點皆 0；但使用者真實 session（09-21 19:26 場）client 主迴圈 26 次停頓、每次固定 ≈2016 ms、phase 全為 `SDL_WaitEventTimeout`（卡在 SDL 內部，log 前後無觸發事件），host 四種標記皆 0。v1.5.275 起停頓 ≥300 ms 會抄主執行緒堆疊（dbghelp，SDL3.dll 只解到匯出符號）→ 下次發生對照 `[VIPLE-INPUT-STALL] main thread stack` 定位是 hidapi 列舉／DirectInput／WGI／訊息泵。外部嫌疑：client `AsusIMEService.exe` 崩潰迴圈（LL keyboard hook）、host Steam 被 SC-HID feature 風暴卡 10.7 s／輪。候選修法：client SC 無活動裝置時對 feature request 立即回「無裝置」讓 driver 解除 400 ms 閘控、server N 次未回應後停止轉發；§K.14 開機 IDR 重試改用 per-encoder 計數（reinit 後目前永不再觸發）。 |
| **Active (已修並驗證，剩後續項)** | **§M01-D** app 被殺後立刻重開必 -101（殭屍 session） | 2026-09-23 修正並驗證：host 在同一個 client（同憑證 uuid）發起新的 /launch 或 /resume 時先終止舊 session 並退役它的 QUIC 連線（`§M01-D superseded` / `retired QUIC connection of superseded session`），pending launch 由同 client 的新 launch 直接取代；client 在 -101 前多印一行 `§M01-D no decodable frame` 診斷。Pixel 5 與 Windows client「強制關閉後 2 秒重開」各 3/3 在 3.5–5.1 秒出畫面、無 -101；QUIC 場次 host 的 `WSASendMsg failed: 10022` 也從每場數十次降到 0。**後續**：(1) 更深一層的「B 線」防護（relay 路徑、較舊 session 不得接手）已做成 patch 未合入（scratchpad `m01\D_bline.patch`），需使用者同意變更 host 管理設定；(2) 同一 NAT IP 後有多個 QUIC client 時每個 IP 只有一條 QuicSession，需要 per-connection 綁定；(3) 語意改變：同一張憑證同時開第二條串流（GUI＋CLI、兩台裝置共用憑證）會把第一條擠掉，2.0 VR 若要同 client 多 session 須回頭檢討；(4) -101 對話框「網路連線品質不佳」的文字是否改寫（Android `values*/strings.xml`、Qt `session.cpp`）|
| **Active (已修，待有音訊時補驗)** | **§M01-A** debug 版音訊 FEC assert 中止 | 2026-09-23 Pixel 5 debug 版 AudioRecv SIGABRT（`RtpAudioQueue.c` `LC_ASSERT_VT(blockSize 相同)`，前一行 `Audio block size mismatch (got 348, expected 336)`）。已把 `RtpAudioQueue.c`／`AudioStream.c` 對網路輸入的 assert 改成 runtime 防衛（行為對齊 release：丟棄該 block、不 abort），log `[VIPLE-AUDIO] §M01-A …`。驗證那輪 host 沒有音訊流量（遊戲崩潰、靜態桌面），**修正尚未在實機上被觸發**：下次 host 有遊戲音訊時，用 Pixel 5 debug 版做斷線恢復再確認 0 次 abort |
| **Active (verify)** | **§β.11.b** warp edge MV threshold | Settings UI slider (2-20, default 8) 已上線 v1.4.195；setting 實機 confirm 生效 (2026-05-23, registry vkfrucEdgeMvThreshold=8 + ctor log)；剩主觀畫質比較：keep 8 / 試 4（更多邊緣保護）/ 試 12（更 smooth）|
| **Active（剩三項）** | **§FRUC-VALIDATE** FRUC 科學驗測方案（科學數據優先、體感降第二線）| **剩：** D3D11 家族（要互動桌面）、L1 端到端 GT-quality、跨 build σ。完成史在 git log。|
| **Active (verify, hw-blocked)** | **§FRUC-XPLAT** 非-NVIDIA RIFE 跨平台啟用 | **已 ship v1.5.249**（1b213e8f / ca05f64b / e4523449 / 7aa47d62）：非-NVOF 設備直起 RIFE@128 + 非-NVIDIA 自動啟用 native RIFE（vendor-gate 綁 hardware 0x10DE，避開 NV 的 device-lost）+ inferDim cap 128 + overlay 顯示真實補幀引擎名。AMD RADV live stream 已證 RIFE 真 engage（frucMode=1 / rifeNative=1 / T3 穩定）惟當時跑 inferDim=256（cap commit 前）。**剩：** inferDim=128 在 AMD 的經驗驗測（offline + 串流 + fps + 補幀數）卡在 **AMD GPU errno -13**（headless 筆電蓋著→logind seat-ACL 缺→amdgpu ACCEL_WORKING 失敗→llvmpipe）。決定性值已 deterministic+committed。**(B) 啟動瞬態不降階已修（§R2-ζ-3b，v1.5.249）：** extreme-floor 加 3s startup grace（只跳「即時 floor」，保留 `>=20 frame` 漸進 demote）→ 修啟動 decode 尖峰（如首 IDR ~481ms）誤觸 T3→T0、~12s 模糊。build OK；live host 串流（NV_OF=0）確認**無回歸**（T3 全程穩、FRUC active、零 floor）；惟正向冷啟動尖峰未重現（暖機+idle 桌面 decodeMean 8ms<<門檻），grace 擋尖峰屬 code-evident，待冷啟動/AMD 實機正向驗。**(C) Windows AMD/Intel D3D11VA staging bug 仍未做** |
| **Planned (designed, 未動工)** | **§FRUC-GENERIC** 通用 block-match 畫質改良 | plan-mode 計畫已成形：分階段 in-place 改 Vulkan block-match（1A 邊緣不退 crossfade→occlusion-gated 單向 warp／1B in-shader sub-pixel parabolic refine／1C bilinear→Catmull-Rom），每步用 §FRUC-VALIDATE 離線 GT harness 客觀量、贏過 naive blend 即停。根因已讀碼確認（warp 邊緣三層 fade 退回 crossfade＝在邊緣做 naive blend，是輸 blend 主因）。零新 dispatch、binding 不變、純 fp32 跨廠商 |
| **Active (verify + polish)** | **§Q** MP-QUIC 多路徑網路聚合 | 主體與 Fix L–Q.5、ABR（v1.5.133～v1.5.265）都已 ship，完成史見 git log。**待做：** 壓力測試 1440p120。 |
| **Active (shipped v1.5.258, 主線驗畢)** | **§Q-REGAIN** failover 後路徑自動回歸 | 已 ship，五輪 failover 回歸測試驗畢（`scripts\failover_regain_test.ps1`，不入 git）。**剩（不阻塞）：** 乙太瞬斷外因（switch/ARP 層，兩端事件檔無 link 事件）；VPN 路徑持續 loss 機理（原本懷疑 Tailscale MTU 1280 黑洞；2026-11-13 讀碼更正：QUIC socket 沒有要求不分片，client 用 IPv4 Tailscale 位址（100.64/10）時 >1280 B 的封包由本機分片送達、§K.9 的假釋會通過，不是黑洞；會黑洞的只有 client 用 IPv6（fd7a:）位址的路徑，那一種已改成一開始就不 boost（§K.9-TS6，還沒實機驗）。所以這裡的「持續 loss」要另找原因）；ghost-slot 現象（picoquicDeleted slot 的 socket 仍收視訊，§K.10 歸因失真）；server 端 set_path_status 翻轉 client 本地 path_is_backup 而 tracked cache 不知情（Pass 3 既有缺口） |
| **Active (verify)** | **§SLIM** release zip 瘦身 (106→48 MB) | phase 1-4 已 ship。**Lazy fetch 兩路徑皆已接 ModelFetcher（2026-05-29 程式碼確認）：** NCNN (ncnnfruc.cpp → ensureRifeModelDir) + Vulkan Native RIFE (vkfruc.cpp:9324 在 RifeNativeExecutor::initialize 前呼叫 ensureRifeModelDir，回傳 empty→block-match fallback 不 crash)。`ensureRifeModelDir` 已 expose 到 modelfetcher.h 兩端共用。**剩（環境受限）：** 無 VC++ Runtime 的乾淨 Win10 系統實測 missing vcruntime140 提示 |
| **Deferred (hw-bound)** | **§B Phase B** HEVC D3D11VA → Vulkan composite | Code 已 ship v1.4.184-185；阻塞：AMD 780M 測試機 HEVC D3D11VA 本身不可用。需換另一台 D3D11VA HEVC HW decode 可用的 AMD 機器驗 B7 import + B9 FRUC chain |
| **Active (test pending)** | **§B-NVOF autotier** NVOF 成為 NV 最佳 tier | Code 已 ship v1.4.117-138；待使用者 PixArk 20+ 分鐘實測，看 NVOF-PROF drop% 是否接近 0%、chain_mean 是否穩定 < 2ms。若 OK → reapply early-kickoff + NVOF 列 NV best tier；若 drop% 高 → 需 Option E skip 機制 |
| **Active (follow-up)** | **§R2 PASSIVE FRUC** ratio controller | v1.4.169-186 已 ship（T2→T0 跳降、display Hz=0 fallback 都已確認）。剩：進 2x 後 server recv ~180→~140 是否仍有（alignment gate 應已消除，待串流複查）|
| **Active (verify)** | **§M.parity Android** wire/UX | v1.4.160 ship W1-W5+U6+U7。**Pixel 5 v1.5.202 實機驗 (2026-05-29)：** 串流 host 桌面成功，codec 協商正常（c2.qti.avc/hevc.decoder.low_latency 選用）→ **W1 server-cap 交集邏輯確認 live**。`[VIPLE-PARITY]` 遮蔽 log 為條件式（僅當 server SCM 排除 client codec 時才印）；本次 Pixel5 codec ⊆ host caps 故未觸發＝正解（無需遮蔽）。剩 W2-W5/U6-U7 UX 流程主觀驗 |
| **Active (行為決策待定)** | **§K.dd.select** 顯示器選擇 | **2026-09-18 已完成（→ git log）**：host 重設 `output_name` + `dd_configuration_option = ensure_only_display`，實測 12.9s 乾淨重啟、**沒有重演 v1.5.200 的 35 分鐘卡死**（§K.dd.fallback 守衛有效），拓樸成功切到 VDD、`Display refresh rate [180Hz]`。同步修掉 `refresh_displays()` 「舊顯示器消失後不再重試 output_name」的 fall-through，並補上整條路徑的 `[VIPLE-DD] §K.dd.select` 診斷。**剩下的行為決策**：`validate_encoder()`（`video.cpp`）在指定的 `output_name` 映射不到時，目前只警告、仍拿預設顯示器做編碼器探測。要不要改成直接讓探測失敗？好處是不會拿錯螢幕的 HDR／多 GPU 能力當結果，風險是本來能串流的主機會變成「找不到編碼器」 |
| **Active (P0)** | **§N.5.bug** Android 檔案傳輸 SSL 錯誤 | 待使用者在 Android 重現 + 拿 server log，確認錯誤在哪個階段送出。**2026-11-14 起診斷用的行是取樣**：`[VIPLE-VERIFY] OK` 每台 client、`[VIPLE-XFER] poll ENTER／EXIT` 每個來源位址，各自第一次＋每 10 分鐘一組 info；`[VIPLE-VERIFY] enter` 是不分 client 的取樣。預設等級下看得到「這台 client 的握手驗證通過、handler 有進來、有寫完」；要分辨「verify callback 根本沒被呼叫」或逐次比對，**重現前先把 host 的 `min_log_level` 設成 debug**。失敗路徑的行（DENY、401、200_cmd、EXCEPTION）沒變 |
| **Active (verify)** | **§N.5** Android FileTransferClient runtime | 待實機在串流 session 跑 Send/Receive flow，確認 Pixel 5 Android quirks |
| **Active (long-running)** | **§J.3.e.2.i.8 Phase 2.5** FRUC native source | 殘留小 race 等 J.5 整體切換時補完，不擋使用 |
| **Active (β.10)** | **§J.3.e.X Path β.10** Linux/AMD/Intel 覆蓋 | §β.12.fix v1.4.193 PASS；剩：視覺品質主觀確認（tiled Conv vs coopmat）+ Intel iGPU 驗測 |
| **Deferred (driver-bound)** | **§K.4** Wayland portal teardown | `Restart=always` 緩解已 ship；需可重現串流環境（有 GPU 的 Linux 機）才能根治。**§K.4-DESKTOP-ID（2026-07-22 已部署驗證 ✓）**：查證 qtbase/qtwayland 全樹——Qt 從不讀 `QT_DESKTOP_FILE_NAME` env，舊 hygiene fix 是 no-op（desktopFileName 一直為空，`_GTK_APPLICATION_ID` 落到 organizationDomain fallback `com.moonlight-stream.viplestream`，實機 xprop 證實）。已改為 QGuiApplication 建構前 `setDesktopFileName("viplestream")` + Linux desktop id 整組改 `viplestream`（.desktop/.appdata 改名、app.pro 圖示以 viplestream.svg 名稱安裝、SDL WMCLASS 對齊）。AMD 機重建部署後 runtime 驗證：`_GTK_APPLICATION_ID=viplestream` ✓、startup portal register 錯誤 0 筆（spam 根治）✓；箱上另一毒源 stale `icon-theme.cache`（192B）已清。剩：使用者目視 dock/app-grid 圖示；server-side PipeWire portal teardown 是不同層問題，仍 deferred |
| **Medium** | **§K.2** Raspberry Pi 5 client (aarch64) | aarch64 建置阻斷已隨 §VR M2a 解掉（樹莓派 5 現在是 arm64 原生建置機）；Pi 5 當串流 client 本身沒有驗過（待核對）；FRUC 全 disable |
| **Low** | **§J.3.e.Y 4Y.5b** native RIFE activation | 256×256 chain +1.7ms 負收益，revert；重做要先解 §β.5.3 D 全套 |
| **Low** | **§H.4-perf** VkFrucRenderer AMD draw-time | m_FrucMode=false ~13ms 偏高；需使用者提供 GPU-PROF log 才能精準改 |
| **Medium** | **§LINUX-PORTABLE** 通用 Linux server 安裝包 | P0～P2 與托盤 dlopen、可攜自我更新（指定容器）已做。還沒做：§8.1 其餘映像、CachyOS／linux-builder 實機、P4、P5。見下方同名一節 |
| **Low** | **§D** HelpLauncher URL | docs/ 已寫；等 doc site 立起來再換 URL |
| **Done (2.0.376)** | **§VIPLE-REPORT** 全平台問題回報按鈕 | 桌面/VR `AppContent.qml`+`ReportProblemDialog.qml`（含離線 QR 與複製網址）、Android `PcView`+`ProblemReporter.java`、Server Web UI `Navbar.vue`/`ResourceCard.vue`+`ReportProblemModal.vue`、托盤選單、`.github/ISSUE_TEMPLATE/bug_report.yml`。見下方同名一節 |
| **進行中** | **§RELEASE-NAMES** 五個檔兩種名字都上傳 | 已發佈的 v2.0.338 只認舊名，雙名辨識在未發佈的 2.0.339。這一版正規名與舊名都產生。再下一版才能只留正規名。規則在 `docs/building.md` §3.1 |
| **Active** | **§PALVR-DIRECT** 帕魯直接提交 | 第 0～3 期的無人部分做完（2.0.345）：帕魯經代理 `version.dll` 直接把畫面交給 server、頭盔姿態進引擎，模擬頭盔驗過。剩配戴驗與第 4 期。通過條件與第 2、3 期檔案見下方同名一節，設計在 `docs/specs/palvr_direct_submit.md` |

---

## 各章節待辦補充

### 2026-12-02：VR 依實測自動調整算圖解析度（§VR-RSCALE-AUTO）

- **做了什麼**：host 只量 driver timing ring 的虛擬 vsync（`late`＝這一張用掉 >1 格的次數、`missed`＝總共跳過的格數）
  與 `SubmitLayer` 次數，10 秒一個視窗、開場 20 秒不判斷。連續 2 個視窗 `late ≥5%` 且 `missed ≥3%`（或
  `submit/present <97%`）就把「這款遊戲的建議算圖比例」降一階並記住；乾淨 60 秒升一階；試升 40 秒內又撐不住就退回，
  等待加倍（60→120→240→480→600 秒）；下限 50%、上限是 `vr_render_scale_pct`（50–250，經 `vr_render_target_max` 夾住）。
  **先降算圖再降幀率**：算圖不改幀率、延遲、位元率，只讓畫面變柔；到 50% 還撐不住才由 client 的 §VR-RATE-AUTO 降半速。
- **控制點**：SteamVR driver 的 `GetRecommendedRenderTargetSize`（既有 §VR-RENDER-SCALE 放大路徑，下限開到 50）。
  遊戲多半在啟動時讀一次，所以是「記住，下一次啟動生效」；server 也用新的 `VRIPC_ST_SET_RENDER_SCALE` 即時送給
  driver，同一場裡遊戲自己重開就吃得到。SteamVR 的 `resolutionScale` 只能往上、要改使用者設定，不採用。
- **檔案**：`Sunshine/src/vr/vr_render_scale_auto.h`（純判斷）、`vr_render_scale.{h,cpp}`（每 app 記憶、log、S→C 通知）、
  `Sunshine/src/vr/vr_fovea_profile.h`（下限 50）、`Sunshine/src/{config.h,config.cpp,nvhttp.cpp,stream.cpp}`、
  `Sunshine/src/vr/vr_orchestrator.cpp`、`Sunshine/src/vr/vr_ipc_abi.h`、`Sunshine/src/vr/vr_bridge.h`、
  `Sunshine/src/platform/windows/vr_bridge_win.cpp`、`.../steamvr_driver/{driver_context.h,driver_main.cpp,ipc_client.cpp,hmd_device.h,hmd_device.cpp}`、
  `Sunshine/src/platform/linux/vr_stub.cpp`、`VipleVr.h`（兩份）、client `streaming/session.{h,cpp}` 與
  `streaming/xr/{xrhotkeys.cpp,xrhotkeyspanel.h}`、設定頁 `config.html`／`configs/tabs/Vr.vue`／locale、單元測試
  `test_vr_render_scale_auto.cpp`。設定檔與 log 標籤在 `Sunshine/docs/configuration.md`、`docs/log_tags.md`；
  設計在 `docs/specs/vr_render_scale_auto.md`。
- **剩**：host 端到端驗測（正常不誤降／人為加大建議尺寸會降／降了撐得住／解除後升回）；Linux VR server 目前沒有
  driver／timing 樣本，等 §B6 有來源再接上（判斷與記憶都不用改）。

### 2026-12-01 夜：平面串流 server 協力補幀（§FLAT-FRUC-SRV，2.0.379）

- **做了什麼**：server 在編碼前於 GPU 上做階層式區塊比對（L3 窮舉 ±16 → L2／L1 細化 → 次像素 → 3×3 中位數），
  ／16 px 一格、MED 預測＋Exp-Golomb 壓縮，包成一個 SEI（HEVC suffix 40／H.264 6）接在該張影像的 AU 尾端；
  只有 `/launch` 帶 `flatFrucSrv=1`（client 選「server 協力」、server 宣告能力 0x1000、非 VR、`flat_fruc_srv` 開）的場次才做。
  client 在解碼前剝掉 SEI、以 rtpTimestamp 配對，補幀時只做「照向量位移＋混合」（6 候選加權），外推模式先顯示真幀再顯示外推幀。
- **檔案**：`Sunshine/src/platform/windows/flat_fruc_mv.{h,cpp}`、`Sunshine/src_assets/windows/assets/shaders/directx/flat_mv_cs.hlsl`、
  `Sunshine/src/flat_mv_wire.h`（= `moonlight-qt/app/streaming/video/flatmvwire.h`）、`moonlight-qt/app/streaming/video/flatmvstore.{h,cpp}`、
  `.../ffmpeg-renderers/srvfruc.{h,cpp}`、`.../shaders/d3d11_srvfruc_warp.hlsl`、`cli/frucofflined3d11.{h,cpp}`；
  單元測試 `Sunshine/tests/unit/test_flat_mv_wire.cpp`（5/5）。
- **量測**（`scripts/benchmark/results/round-1201-fruc-srv/`、`temp/agents/1201/J_compare.md`）：
  離線 7 段 VMAF（補幀幀）51.5 對 Generic 40.9、NVOF 50.7；client 每幀 Intel 3.15 ms、NVIDIA 0.20 ms；
  host 成本 RTX 3060 2.5 ms／幀、Intel UHD 71 ms／幀（→ host 要 dGPU）；向量 2.3 Mbps 中位數；
  端到端 1080p120 目標、0 dropped、向量 600/600；wire 相容兩個方向都有 log 證據。
- **還沒做**：主觀體感與玻璃到玻璃延遲。Android client 已在 Pixel 5 量過（見上方表格）。Linux server 已於 2.0.395 做完並在 CachyOS 量過（§6.8：portal 上傳、HEVC、30 fps、gpu_ms 約 8.5、prep_ms 約 4.8、cpu_ms 約 1.6、向量約 302 kbps、client 300/300、2 秒沒向量退回、自動停用不誤判。§6.8.1：KMS 改擷 Acer 1920×1080 之後，16 px 格子、gpu_ms 約 4.4、prep_ms 約 1.2、cpu_ms 約 0.7、向量約 535 kbps；不補幀的 60 fps 另有一組 encode 與 CPU）。（AV1 `OBU_PADDING` 向量、自動選碼 AV1 優先與無向量 2 秒退回已於 2.0.380 完成並實測驗證。信心不足退回與 server 太慢自動停用已於 2.0.383 完成。）

### 2026-12-02 清晨：協力補幀預設＋體驗優先自動停用（2.0.383）

- `frucBackend` 新安裝預設「主機協力（內插）」（Windows／Linux）；`defaultver<3` 只把舊預設 Generic 遷移，其他方式保留。
- host 每幀量向量成本（同步讀回＋GPU）與出幀間隔，>40% 每幀預算或 >1.25 倍間隔連續 15 秒 → 停止算向量，帶
  `host_off` 狀態（含量到的 ms／原因）；60/180/300 秒再試，穩定 60 秒重置。client 兩個 10 秒窗口的 gap p95／
  warp GPU／向量可用率超標也會停用並再試。資訊頁與 `[VIPLE-FRUC-SRV]` 都顯示原因與數字。
- 單幀信心：L1 殘差 + 高殘差格比例；cut／遮擋改重複上一張（離線 cut PSNR +0.24 dB，其餘 6 段 -0.08～0 dB）。
- 驗證：host 正常 5.5 分鐘無誤判；模擬慢主機（診斷用 conf 延遲 80 ms／前 25 秒）第 25 秒停用、第 85 秒恢復並切回，
  conf 備份還原 SHA256 一致。flick 仍比 repeat 低（聚合訊號與正常幀重疊）。當日晚間 F1 已量逐像素門檻，不採用（見下一節）。
- 設計與數字：`docs/specs/flat_fruc_server_assist.md` §4.1、§6.7；原始輸出 `temp/agents/1201/d1/`。

### 2026-12-02 晚：平面協力補幀再優化量測（F1，不採用）

- 三條都量過、都不改出貨程式。離線是 RTX 3060 Laptop、同一 7 段、奇數幀 n=29。端到端是 CachyOS GTX 1660 Ti → host Desktop 1920×1080、`--fps 60`（server 30 fps／2x）。開發機 Intel client 沒能量：本機憑證不在 host 已配對清單，HTTPS `chain_verify_fail`，沒有 CSV。
- 逐像素遮擋門檻：flick 最好 25.410→25.488，仍低於 repeat 26.047；拉嚴會讓 particles 掉超過 1 dB。災難幀的前後兩張彼此一致（殘差 0.01～0.03）。shader 維持 6 候選，Linux GLSL 未改。
- 8 px 不改預設：flick 25.293（比 16 px 的 25.410 差）、中位向量 7060 kbps（16 px 是 2311）。碼率低於 15 Mbps 維持既有 32 px。
- 向量與 NVENC 並行：client host p50 仍是 5.10～5.20、0 drop，convert＋encode 加總沒有變小，host `cpu_ms` 0.27→2.58。原始碼已拿掉。host 上的 2.0.395 仍含這次實驗（能看、0 drop），下一版建置才會沒有。退回 host 二進位：部署 `VipleStream-Server-2.0.394.zip`。
- 設計與數字：`docs/specs/flat_fruc_server_assist.md` §6.7。

### 2026-12-02 晚：鄰格向量重評分（NB1，2.0.398）

- 平面採用：`cs_pack` 在 3×3 中位數與併格之後，用鄰輸出格的向量重算本格 L1 亮度誤差，好超過 0.002 才換。沒有執行期開關。Windows HLSL 與 Linux GLSL 都改了。中位數之前的做法不採用（文字段增益較小，host GPU 多 2.7–3.4 ms）。
- 離線（RTX 3060 Laptop，7 段，補幀幀 n＝29）：文字段 VMAF 50.36→69.87、PSNR +3.11 dB、向量 1884→1517 kbps、GPU +0.16 ms。其他 6 段補幀幀 VMAF +0.02～+0.34、PSNR 在 ±0.006 dB、GPU +0.14～+0.17 ms。
- VR 不採用。`tt_still` 加 0.21 VMAF／0.26 dB，向量頻寬多 8.5%～17%，轉頭段 VMAF 差在 0.02 以內。`vr_mv_cs.hlsl` 沒改。
- 數字：`docs/specs/flat_fruc_server_assist.md` §6.9、`docs/specs/vr_fruc_server_assist.md` §7.4。當夜 CachyOS 安裝的仍是 2.0.395。隔天 UP1 換成 2.0.398，見下一節。

### 2026-12-03：CachyOS server 2.0.398 與開發機配對（UP1）

- CachyOS 的 system unit 仍是 `viplestream-server-kms.service`。新二進位放在資料碟上依版號命名的目錄，「目前版本」的 symlink 改指它。2.0.395 目錄留著。沒有 sudo，也沒有 `pkill`。
- 啟動 log：`VipleStream-Server version: 2.0.398`、`output_name = 0`、`capture = kms`、`Screencasting with KMS`、connector 781、cursor plane 195。Wayland 把 DP-2 認成 Acer KG241Y，原點 0,0、1920×1080。`CapPrm`／`CapAmb`＝`0xa00000`，`CapEff`＝0。KMS 與 Wayland 的 monitor 對照清單仍是空的。
- 開發機已安裝的 client 永久配對 host 與 CachyOS，名稱都是 Dev-Laptop。兩邊 `list` 都看得到 Desktop。沒有刪除原本的裝置。host 與 CachyOS 的 `sunshine_state.json` 都先備份。
- host 60 秒 Desktop、HEVC、1920×1080、server 協力：`cs_refine`、`cs_final`、`cs_pack` 都編成。9 個 10 秒窗 `gpu_ms` 0.584887–0.589343、`cpu_ms` 0.0813452–0.114715、格子 16 px、120×68、`auto_off=0`、`zero_cells` 98–99%。client 向量 300/300 或 301/301，`decode_err=0`，client warp `gpu_ms` 0.08–0.09。這組 server log 沒有 `prep_ms`。畫面幾乎靜止，不能拿來代替離線文字段的 VMAF。
- CachyOS 短場（同一支 client、Desktop、HEVC、server 協力）：協商成功，第一個影像封包 300 ms，client 端 1920×1080。server 兩個 10 秒窗 `gpu_ms` 5.43519 與 4.69515、`prep_ms` 1.17542 與 1.13178、`cpu_ms` 0.447329 與 0.427401、格子 32 px、60×34、`path=upload`、`zero_cells` 99%、`auto_off=0`。client 第一個 10 秒窗向量 311/311、warp `gpu_ms` 0.09。啟動時有 `Linux Vulkan compute ready`（GTX 1660 Ti，`dmabuf=1`）。
- 這次 Linux 建置在 CMake 4.5 碰到 Boost 1.89 locale 的 `source_group`：目錄 `locale` 被當成 `locale.hpp` 的前綴。只在解壓後的 build tree 把該行註解，沒有改 repo。

### 2026-12-02 晚：CachyOS KMS 擷取只設定一次（KMS1）

- **選法**：system unit `viplestream-server-kms.service`（以登入的使用者執行、`AmbientCapabilities=CAP_SYS_ADMIN CAP_SYS_NICE`）。`ExecStart` 指一支使用者可改的啟動腳本，再 exec 一個指向目前版本的 symlink。換二進位只改 symlink 再 `systemctl restart`，不用再 `setcap`。polkit 只允許那位使用者對這一個 unit 做 start/stop/restart。
- **不選**：每次換檔 `setcap`（權限綁 inode）；user unit 的 `AmbientCapabilities`（systemd 不允許，上游 issue 5170）；世界可執行的特權 launcher（誰 exec 誰就有 cap）；pacman hook（正在跑的 2.0.395 不是套件）。只傳 DRM fd 的 helper 不夠：`DRM_IOCTL` 檢查的是呼叫行程的 `CAP_SYS_ADMIN`。
- **主螢幕**：KDE 設定裡 DP-2（Acer KG241Y P3，1920×1080，原點 0,0，priority 1）。KMS1 當時把 `output_name = 1` 寫進 `sunshine.conf`（沿用 2026-11 單卡時 Monitor 1 是 Acer 的紀錄）。portal 不理這個鍵。`capture = kms` 放在一次性腳本裡。KMS2 量到這個索引在兩張 NVIDIA 卡上是 Philips 720×480，已改成 `0`（Acer）。見下一節。
- **使用者已執行**一次性腳本。portal 的 60 秒基準仍然沒有另量：§6.8 的兩個 10 秒窗是 LS1 的紀錄。nvidia-drm modeset 與 fbdev 已是 Y，不用為這個重開機。

### 2026-12-02 晚：KMS 擷取實測（KMS2）

- 已安裝 server 留 2.0.395。`output_name = 0`、`capture = kms`、connector 781、1920×1080、cursor plane 195。`CapPrm`／`CapAmb`＝`0xa00000`。向量路徑仍是 `path=upload`（沒有 dmabuf）。monitor 清單是空的，沒有改對應程式。
- 內容是 Acer 上 720×405 的循環 `testsrc2`（小塊動態，zero_cells 97%）。client 2.0.392。協力補幀：格子 16 px、gpu_ms 4.38–4.50、cpu_ms 0.70–0.74、prep_ms 1.08–1.40、encodeMs p50 約 2.8、行程 CPU 101%×1 核心。不補幀 60 fps：encodeMs p50 約 2.07、行程 CPU 180%×1 核心。`total(recv->present)` 這支 client 印 n/a。音訊兩場都在 300 ms 收到第一個封包。
- 和 portal 基準不是同一組像素與格子，不能把 gpu_ms 下降讀成 KMS 比較快。滑鼠移動沒有證實（本機防火牆遮罩蓋住串流視窗；evdev 讀不到）。沒有改程式。細節 `docs/specs/flat_fruc_server_assist.md` §6.8.1。

### 2026-12-02 上午：修 Linux Vulkan 硬解／VkFruc 當機（2.0.384，§V1）

- **症狀**：CachyOS（NVIDIA 620.73.04、GTX 1660 Ti）用 `--renderer vulkan` 且走 FFmpeg Vulkan
  hwaccel 時，約 1 秒內 SIGSEGV 在 `libnvidia-glcore`；`coredumpctl` 堆疊為
  `libnvidia-glcore → vkfrucWrappedQueueSubmit2+0x41 → libavutil.so.61(ff_vk_exec_submit)`。
  2.0.382 之前 N2 看到的無補幀也當、以及 AMD 回報，都是同一條 VkFrucRenderer 包裝路徑。
- **根因（量測證實）**：`VkFrucRenderer::populateAvHwDeviceCtx()` 把 `AVVulkanDeviceContext::qf[i].num`
  填成「實體 queueCount」（NVIDIA graphics=16、compute=8、transfer=2），但
  `createLogicalDevice()` 每個 family 只建立 1 條 queue。FFmpeg 9.1 的
  `ff_vk_exec_pool_init()` 用 `qf->num` 輪替 index 並呼叫 `vkGetDeviceQueue2()`；
  index > 0 時回 `VK_NULL_HANDLE`，下一個 `vkQueueSubmit2(NULL, …)` 就在驅動內
  `mov 0x100(%rdi)` 空指標。coredump 的 `s_RealQueueSubmit2` 指向有效的 NV dispatch
  wrapper、`rdi=0`，不是跨 device 的 use-after-free。以獨立 C 測試（建 1 條 graphics queue、
  查 index 0..5）證實 index 1 以上皆 NULL。
- **第二個潛在 bug（順手修）**：舊 `VKFRUC_PROC_WRAP_CACHE` 把
  `vkGetDeviceProcAddr(device, …)` 的結果快取在行程層級 static；NVIDIA 對不同 device 剛好回同一個
  指標，但 Mesa/RADV 的 device dispatch 是 per-device，device 銷毀後重開（每場串流／解析度變更）
  會是 use-after-free。改成每次 `prepareDecoderContext()` 用
  `vkGetInstanceProcAddr(instance, …)` 重取 loader trampoline（拿不到才退回當前 live device），
  並拿掉跨 device 快取。獨立 C 測試證實 instance trampoline 在 device 銷毀、重建後仍可 submit。
- **修法**：只揭露真的有建 queue 的 family（graphics／decode／compute／optical-flow），
  `qf[i].num=1`；舊的 deprecated `nb_*_queues` 也改成 1。`ffmpeg.cpp` 移除 N2 的
  「Linux server 協力強制 CPU 解碼」，恢復硬解優先；硬解全失敗時仍會落到軟體解碼迴圈並用
  `VkFrucRenderer(swUpload=true)`，即「失敗才退回 CPU」。
- **量測**（CachyOS、GTX 1660 Ti、1920x1080、host 60 fps → client 120 fps）：
  - 修前（2.0.383，hardware、無補幀）：1 秒內 SIGSEGV（coredump `1123294`）。
  - 修後（2.0.384，Vulkan 硬解）：無補幀 3 分鐘 decode p50 `0.14 ms`；一般補幀 3 分鐘
    decode p50 `0.18～0.19 ms`、FRUC chain `~3.45 ms`；主機協力 3 分鐘 decode p50
    `0.20 ms`、向量 `602/602`、`gpu_ms 0.46～0.47`。三者皆 0 dropped、client 全存活。
  - 對照 2.0.382 的 CPU 解碼（同機、同來源）：H.264 decode p50 `3.7～5.2 ms`、
    HEVC `7.1～7.7 ms`、AV1 `5.8～6.7 ms`。硬解約快 20～40 倍。
  - 同一 client 行程啟動期間實際重建 VkDevice 13～14 次（AV1 探測失敗→HEVC fallback），
    另加 5 次開流／關流循環，皆未當機。
- **證據**：`temp/agents/1201/v1/`（coredump 堆疊、qtest、client log、建置／smoke log）、
  上游資料：FFmpeg `n9.1` `libavcodec/vulkan_decode.c` `ff_vk_exec_pool_init`、
  `libavutil/vulkan.c` `ff_vk_exec_submit`；FFmpeg issue #23368（Vulkan hwaccel + internally
  synchronized queues 的 segfault）、Vulkan-ValidationLayers #12151（NV QueueSubmit2 崩潰）、
  gamescope #2261（libplacebo/Mesa 26.1 的 queue flag 崩潰，另一條路徑）。
- **限制**：AMD 測試機連線逾時，未實機驗 AMD；但 qf->num 與跨 device 快取
  兩個修正都是廠商中立。Linux server 協力仍只要求 8-bit 4:2:0（10-bit／4:4:4 未驗）。


- **做了什麼**：把 Windows 的 `d3d11_srvfruc_warp.hlsl` 演算法（6 候選加權內插、靜止／一致運動快路徑、
  低延遲外推）1:1 移植成 Vulkan 1.1 GLSL 450 compute shader，接進 `VkFrucRenderer`。Linux 選「主機協力」時
  2.0.382 先固定走 CPU 解碼＋8-bit YUV420P／NV12 上傳（當時 Vulkan 硬解會在 QueueSubmit2 崩潰；
  VAAPI→Vulkan 在 nvidia-vaapi-driver 無法匯出 DMA-BUF），2.0.384 §V1 修好後改回硬解優先、
  失敗才退回 CPU（見上一節）。
- **檔案**：`moonlight-qt/app/streaming/video/ffmpeg-renderers/vkfruc.{h,cpp}`（shader、pipeline、
  `prepareSrvAssistField`、統計）、`streaming/video/ffmpeg.cpp`（Linux 路由與強制 SW 上傳）、
  `streaming/session.cpp`（協商與 8-bit 請求）、`gui/SettingsView.qml`（Windows-only 提示）。
- **量測**（CachyOS、GTX 1660 Ti、driver 620.73.04、1920x1080、host 60 fps→client 120 fps）：
  - H.264（自動選到）：向量 `600/600`、`1294～1349 kbps`、補幀 `591～600/600` 用向量、`gpu_ms 0.35～0.38`、
    decode p50 `3.7～5.2 ms`、render p50 `1.16～1.50 ms`。
  - 強制 HEVC（8-bit）：向量 `600/600`、`1207～1351 kbps`、`591～601/600` 用向量、`gpu_ms 0.37～0.39`、
    decode p50 `7.1～7.7 ms`、render p50 `0.72～0.97 ms`。
  - 強制 AV1（8-bit，M2 的 `OBU_PADDING`）：向量 `599～601/600`、`986～1095 kbps`、`590～601/600` 用向量、
    `gpu_ms 0.36～0.39`、decode p50 `5.8～6.7 ms`、render p50 `1.19～1.47 ms`。
  - host `[VIPLE-FRUC-SRV] server 10s`：`gpu_ms 0.519～0.523`、`kbps 1006～1096`、`zero_cells 95～99%`。
  - 主機 `flat_fruc_srv = disabled`：client 立即顯示 `reason=server_unsupported` 並切回
    `VkFruc-block-match`（Generic），overlay 顯示「已改用一般補幀（主機不支援或設定已停用）」、`120.2` 輸出、
    每幀 GPU `4.37 ms`。
- **證據**：`temp/agents/1201/n2/`（client log、截圖、host log 摘要）、`temp/agents/1201/J_compare.md`。
- **限制**：Linux 後端目前只吃 8-bit 4:2:0；10-bit／4:4:4 會主動改要求 8-bit。CPU 解碼在 1080p60 足夠
  （HEVC 約 7 ms／幀），4K 尚未量測。2 秒「已協商但完全沒向量」的 timeout 這次沒有獨立觸發
  （需要一個會接受協商卻不送向量的 server），只驗到主機不支援／停用的立即退回與原因顯示。

### 2026-12-01 夜：全平台「問題回報」按鈕（§VIPLE-REPORT）

- **§VIPLE-REPORT 直接回報 GitHub Issue**（`finaltwinsen/VipleStream`，`labels=bug`；無內嵌 token）。
  - **各平台入口**：
    - Windows／Linux 桌面 client 與 Steam Frame VR 介面（`moonlight-qt` `AppContent.qml`）：工具列 `helpButton` 旁加 `reportButton`（`bug_report.svg`），點擊開啟 `ReportProblemDialog.qml`。桌面端開啟系統瀏覽器至預填 `/issues/new` 網址（實測 GitHub `/issues/new` 經未登入 `/login?return_to=` 二次編碼在 6582 B 回 200、7082 B 回 500、8274 B 回 414；瀏覽器 URL 安全上限 2000 字元、逐段 UTF-16 安全截斷）；VR／無瀏覽器端顯示純 C++ ISO/IEC 18004 離線 QR code（`qrcodegen` + `qrcodeprovider`，超過 450 字元精簡為平台＋版本＋log 代碼）與「複製網址」。
    - Android（`moonlight-android`）：`activity_pc_view.xml`（直向按鈕寬度調整為 48dp 防標題重疊）與 `layout-land/activity_pc_view.xml` 的 `helpButton` 旁加 `reportButton`，開啟 `ProblemReporter.java` 對話框；無瀏覽器環境提供「複製網址」與 `HelpLauncher` fallback。
    - Server Web UI（`Sunshine/src_assets/common/assets/web/`）：無獨立說明鈕，放置於全站導覽列 `Navbar.vue` `Troubleshooting` 旁及首頁 `ResourceCard.vue` GitHub 鈕旁，點擊開啟 `ReportProblemModal.vue`，向後端 `GET /api/report-info`（需驗證）取得去識別摘要。
    - Server 常駐圖示選單（`Sunshine/src/system_tray.cpp`）：在 `Check for updates...`（`k_update_idx = 7`）後新增 `Report a problem...`，開啟 `launch_ui("/troubleshooting?report=1")` 直接彈出 Web 回報對話框。
  - **隱私去識別化與單次 log 上傳同意**：預填平台、client／server 版本、OS、GPU、串流設定摘要（解析度、幀率、編碼器、HDR/YUV444、碼率、FRUC 補幀、VR 與否）、語系；經 `LogRedactor` 與規則遮罩 IP／MAC／Email／含帳號路徑／UUID／配對憑證序號欄位／GitHub token／已知主機與帳號字串，絕不含帳號或配對資訊。對話框「附上最近的 log」**預設不勾選**，單次明確同意後僅呼叫單次上傳（不更動常駐同意設定），失敗時仍照開／更新 issue 並註明失敗原因。log 標籤：`[VIPLE-REPORT]`（只記動作）。
  - **已驗**：
    - `--vr-shell noxr` 實機截圖、`zxingcpp` 實測解碼離線 QR code、Mock LogDrop 本機 HTTP server 上傳（`v=1`、`trigger="manual"`、`code="MOCK99"`）及 Registry `logdrop/consent` 維持 `('no', 1)` 不變；`build_moonlight.cmd --no-bump`（`v2.0.376`）、`VipleStream.exe --help` 雙次、30 語系 `trtools.py validate` (`missing=0 bad=0`) 與 `xr_guard_scan.py` (`unguarded uses: 0`)。
    - Pixel 5 實機升級 `VipleStream-Android-2.0.376.apk`（`adb install -r`），截圖與 `uiautomator`／logcat 驗證及 Android JVM `ProblemReporter.java` 單元測試（0 PII、截斷 ≤ 2000）。
    - 開發機隔離埠測試 `viplestream-server.exe`（port 49200 / HTTPS 49201）實測抓回 `/troubleshooting` HTML、JS bundle、locale JSON 及 `/api/report-info` 0 PII；Node.js `ReportProblemModal.vue` 單元測試通過。
  - **沒驗／待使用者決定**：(1) 後續補加之 `ActionRole`（防止 VR 上傳後對話框提前關閉）與 `ghp_` token 遮罩於 Qt 桌面視窗截圖／`--dev-report-dump` 因平行任務 `PID 64116` 佔住 `VipleStream_SingleInstance_Mutex` 尚未重開 GUI 複測；(2) 常駐圖示右鍵選單僅驗證編譯與索引未實際點擊彈出；(3) 需使用者確認 GitHub repo `finaltwinsen/VipleStream` 是否有 `bug` 標籤並決定是否開啟 issue template。

### 2026-12-01 晚：問題回報防濫用（§VIPLE-REPORT-ABUSE）

- **Issue 端**：`/issues/new` 改用 GitHub issue form 預填（`template=bug_report.yml`＋各欄位 `id` 的值，`title`、`labels=bug,from-app`），`.github/ISSUE_TEMPLATE/config.yml` 關閉空白 issue（`blank_issues_enabled: false`）；表單將平台、版本、問題描述、重現步驟設為必填，隱私確認 checkbox 必勾，並自動套 `bug`／`from-app` 標籤。程式仍只開瀏覽器，由使用者自己的 GitHub 帳號送出，**不內嵌任何 token、不自動建立 issue**。網址上限維持瀏覽器 2000 字元、VR QR 450 字元（超長依「描述 → 環境 → 步驟」順序截斷，最後只留標題／平台／版本）。
- **各平台本機節流**（Qt `QSettings`、Android `SharedPreferences`、Web UI `localStorage`；互不影響常駐 log 上傳同意）：
  - 開啟 issue 頁：每 60 秒 1 次。
  - 附 log 上傳：每 10 分鐘 1 次、每日 5 次；超限顯示原因與剩餘秒數，不靜默失敗。
  - 問題描述少於 10 個字先提醒（Qt／Android／Web 一致）。
- **log 上傳限制**：沿用 logdrop 既有尾端擷取上限（手動／crash 4 MB、串流結束 512 KB），只讀本程式自己的 log（Qt 自己的 log 檔、Android 本程序 pid 的 logcat）；沿用既有 SHA-1 內容雜湊去重（各平台記最近 8 筆，重複內容不重打收件端，直接帶回上次的代碼）。收件端 `tools/logdrop/Code.gs` 未改。
- **Server `/api/report-info`**：與其他 `/api` 相同需登入（未登入 401）；另加每來源 IP 每分鐘 30 次節流（429＋`Retry-After: 60`，最多追蹤 1024 個來源）。
- **已驗（本輪）**：Qt `build_moonlight.cmd --no-bump`（`v2.0.379`，`BUILD_RC=0`）＋`--help` 雙次 `rc=0`；`build_sunshine.cmd --no-bump`（`v2.0.379`，`SUNSHINE_RC=0`）；Android `build_android.cmd` 簽章成功並 `adb install -r`（Pixel 5，`versionName=2.0.379`）。桌面實機截圖顯示冷卻訊息「已達回報上限，請在 52 秒後再試」與新版欄位；`--dev-report-dump` 攔截 URL 含 `template=bug_report.yml` 且 IP／MAC／Email／帳號路徑／Steam／序號掃描 0 命中。Web UI（測試 server 49200/49201）：Playwright 開啟冷卻 59 秒、上傳冷卻 600 秒、每日上限 17908 秒皆顯示原因；`/api/report-info` 未登入 401、登入 29 次 200 後 429、等 60 秒恢復 200；回傳摘要 PII 0 命中。Android logcat `[VIPLE-REPORT] blocked short description`。`xr_guard_scan.py`：`unguarded uses: 0`。
- **沒驗**：Android 的 10 分鐘／每日 5 次冷卻沒有端到端跑到（自動輸入文字到對話框失敗，只驗到短描述阻擋與 UI／logcat）；常駐圖示選單仍只驗編譯與索引，未實際點擊；VR 介面的新版 QR code 沒有重新離屏截圖（沿用 L2 的離線 QR 解碼與 450 字元上限，URL 產生器同一支）。
- **待使用者決定（repo／收件端設定）**：(1) 是否在 GitHub repo 開啟 interaction limits（例如新帳號或非成員限時互動）與 issue 濫用防護；(2) 建立 `bug`、`from-app` 標籤（表單與預填網址會用到，缺少時 GitHub 會忽略該標籤）；(3) 是否把 issue form 的平台下拉與版本欄位設為唯讀提示、或再加 `needs-triage` 自動標籤；(4) 收件端 `tools/logdrop/Code.gs` 建議加伺服器端限制（見 `temp/agents/1201/STATUS_L.md`）：每 IP／每日上傳次數、單檔大小、重複內容拒絕、全域速率與告警。

### 2026-12-01 夜：平面串流的右鍵選單誤開（§UI-MENU-1201）與「桌面模式」（§UI-DESKTOP-MODE）

- **§UI-MENU-1201 左鍵會開出右鍵選單、選單關閉時機不對**（client：`PcView.qml`、`AppView.qml`、`NavigableMenu.qml`、`computermodel.cpp`）。
  原因：(1) 主機卡片與遊戲卡片用 ItemDelegate 的 `pressAndHold` 開選單，**滑鼠左鍵也算**——按住約 0.8 秒（慢一點的點擊、按著想拖曳）就在游標下開出選單，那一下點擊也被吞掉；(2) 離線、或剛啟動狀態還是「未知」的主機，左鍵**直接開右鍵選單**（上游的設計，主機輪詢一時問不到也會這樣）；(3) 選單不是 modal，點選單外面那一下除了關選單還會穿透到底下的卡片（關選單的同時打開另一台主機）；(4) 主機清單結構一變（區網找到新主機）整個 model reset，開著的選單跟著卡片被拆掉；視窗失焦、換頁時選單不關。
  修法：長按只留給觸控（`TapHandler` 限觸控；頭盔 VR 介面的雷射是模擬滑鼠，維持可以長按），長按後放開那一次 clicked 不算點擊；右鍵、鍵盤 Menu 鍵、手把 X 照舊；左鍵點主機一律走 `activateHost`，離線／未知改成「等它上線」對話框（能喚醒的先送喚醒封包，上線後照常進入；不能喚醒的說明離線）；選單改 modal（不變暗），點外面只關選單；同一時間只開一個，清單增刪／重排、換頁、視窗失焦（頭盔 VR 介面除外）即關；ComputerModel 只有增刪時逐列增刪，真的重排才 reset。log：`[VIPLE-UI-MENU] open … via=…`／`close … reason=…`／`closed …`、`[VIPLE-UI-HOST] activate …`。
- **§UI-DESKTOP-MODE 桌面模式**（原「點擊直接進入桌面：開／關」，改成右鍵選單的勾選項「桌面模式」，每台主機各自記住，沿用 `NvComputer::directLaunchDesktop`）：平面視窗點主機（滑鼠、觸控、Enter、手把 A、Bold 橫幅）推 `DesktopLaunchSegue.qml`（連線畫面），在背景用不顯示的 AppModel 找 Desktop（沒有快取清單時等輪詢抓回來，最多 20 秒），再用 replace 換成 StreamSegue；串流結束 pop 回主機清單——**導覽堆疊裡從來沒有 App 清單**。例外：主機上已有別的 app 在跑→對話框「繼續 X／結束 X 並串流桌面／取消」；被別台裝置佔用→接管確認；找不到 Desktop→換成 App 清單並提示；離線→先喚醒、上線後直接進桌面；未配對→照常配對。頭盔（融合清單）、VR 介面、舊 VR 模式維持原本「進 App 清單自動開 Desktop」。桌面模式下要進 App 清單用右鍵「檢視所有應用程式」。log：`[VIPLE-UI-DESKTOP] …`；App 清單每次建立記 `[VIPLE-UI-NAV] app list opened …`（驗「沒經過 App 清單」用）。
- 已驗（開發機，可攜模式的測試複本，滑鼠用 PostMessage 直接送到測試視窗、觸控用 InjectTouchInput，修前／修後同一套腳本）：按住左鍵 1 秒 修前 40/40 開選單（點擊被吞）→ 修後 0/40、40/40 正常進入；離線主機左鍵 修前 40/40 開選單 → 修後 0/40（改顯示離線對話框）；選單開著時點另一台主機 修前 20/20 穿透（關選單同時進入那台）→ 修後 0/20；真的切換前景視窗 修後 10/10 關閉；快速點擊、600 ms、拖曳、雙擊離線主機 修前修後都 0 次誤開；右鍵 40/40 開、Esc 20/20 關；觸控點按 10/10 進入、長按 10/10 開選單且不誤進入。桌面模式的勾選與存檔（INI 來回切兩次）、「檢視所有應用程式」在桌面模式下仍可進 App 清單。
- 桌面模式端到端（開發機上另開一個使用者模式 server 當主機，之後 host 空出來時對真正的 host 再跑一輪：快取清單、清掉快取、server 端結束、host 先開 Steam Big Picture 四種都過）：點主機到串流開始逐幀錄影，App 清單 0 張、log 沒有任何一次建立 App 清單；關串流視窗、server 端結束 app 都回到主機清單；server 已有別的 app 在跑→「繼續／結束並串流桌面／取消」對話框，選結束後直接串流桌面；server 關著時點下去→等待對話框→開 server 後自動上線並直接進桌面；server 沒有 Desktop→換成 App 清單並提示。第一次端到端時抓到連線畫面銷毀後串流頁 context 跟著失效（串流沒開始），已改由 PcView 建下一頁。
- 雙擊主機的保護：雙擊時第二下會落在剛推進來的 App 清單上、直接開了游標下的 app（修前 gap 350 ms 時重現）；PcView 推 App 清單時帶點主機的時間，一個系統雙擊間隔內的磚／繼續／結束／橫幅點擊不算，桌面模式連線畫面的取消鈕與對話框同理（對話框延到雙擊間隔後才開）。修後 30 次 0 次誤開。
- 連線畫面的決策另有 QML 測試 `moonlight-qt/tests/desktop_mode/qml/tst_desktop_launch.qml`（AppModel 用替身；13 項：等清單後串流、Desktop 已在跑就繼續、別的 app 在跑的三個選項、接管的是／否、找不到 Desktop、離線、取消鈕的雙擊保護、清單 20 秒逾時）。實機上「沒有快取清單」那條沒跑到（點下去時清單都已經抓回來），由這組測試補。
- **還沒驗**：被別台裝置佔用時的接管對話框（只有 QML 測試）；清單重排時選單關閉（讀碼）；英文以外 28 個語系的譯文是外部模型翻的，只檢查過佔位符與字數；使用者實際操作的手感（選單改 modal 後，選單開著時右鍵別台要按兩下）。

### §PALVR-DIRECT 帕魯直接提交（2026-11-29）

設計與「實作狀態」在 `docs/specs/palvr_direct_submit.md`。第 0、1 期在 2.0.341 由探針實測通過，2D 與 SteamVR 場次回歸正常。

- [x] 第 0 期：`palvr_abi.h`、條碼格式、seqlock 單元測試（`test_palvr_abi` 3 項、`test_vr_shortcuts` 13 項以 MSVC 獨立編譯跑過）
- [x] 第 1 期：Windows bridge、`display_palvr_t`、`captureSource=2` 工廠與編碼分支、捷徑 `direct`、姿態寫入共享記憶體、`vr_dev_palvr_barcode`、探針 `Sunshine/tools/palvr_probe/build.cmd`。自測看 server log 的 `[VIPLE-PALVR] barcode gen=`，`pass=1` 要 `streak>=3000` 且 `mismatch=lost=invalid=timeout=0`。每個 generation 各自統計；還沒有姿態的幀是 `POSE_NONE`，不計入不一致、不送去重投影
- [x] 第 2 期（2.0.342）：編排器 direct 場次不啟動 SteamVR；動態向量與手把身分改認 palvr 握手的 PID；MV ABI 2（`VRMV_F_FRAME_SEQ`，server 接受 1～2）與幀序號配對；條碼加四元數、`--delay-frames 1` 仍配到畫那一幀的姿態。探針與帕魯場次都驗過（`seqHit`、`seqMiss=0`）
- [x] 第 3 期（無人部分）：遊戲端用戶端在 D3D12 代理 `version.dll`（`Sunshine/tools/uevr_mv_plugin/palvr_submit_d3d12.cpp`），Present 前把 backbuffer（帕魯是 R10G10B10A2，走 pixel shader）複製進共享貼圖、server 姿態轉 UE 尤拉角寫給 palvr.dll；version.dll 順便載入同目錄的 palvr.dll（不用外部注入程式——host 的 Defender 會隔離它）。模擬頭盔場次：帕魯畫面到 client、改 yaw 畫面跟著轉
- [x] 第 3 期（2.0.345，無人）：遊戲每眼尺寸≠串流尺寸時 server 縮放（先複製到本機貼圖再畫；直接取樣跨行程共享貼圖會讀到 0 並讓 session 結束卡住）、送出上限＝client 幀率（原本遊戲 160 fps 全送）、頭盔位置以第一筆為原點、收場關掉遊戲
- [x] 固定兩倍補幀（2.0.348，真頭盔無人場次）：頭盔半速 72 Hz、每張串流幀都補一張；約六成的補幀用到遊戲向量（傾印 120 張中 76 張），畫面正確。direct 場次關掉注視點（遊戲交的是一般並排）
- [ ] 第 3 期（要配戴）：世界是否黏（姿態是上一次 Present 的近似配對；palvr 已有「實際套用的姿態編號」可做精確配對）、介面橫跨兩眼、Xbox 手把與震動、補幀體感；約三成五的色幀送出時向量還沒發布（seq_pending），那些補幀退回區塊比對
- [ ] 審查修正（2026-11-30）：server 端四項已做（2.0.346：shared fence 沒到不還 slot、序號 pending 最多再等 2 ms、收場用握手時拿住的 process handle 結束遊戲、palvr 重握空窗不拆動態向量）。遊戲端四項（複製只排到 swapchain 的 present queue、allocator 要自己的 fence 也完成才重用、FreeLibrary 時 DllMain 不 Join、拆場逾時不釋放 GPU 物件）的初版讓 client 畫面全黑而且結束時 server 卡住，**沒有提交**，要重做；後來的保守版（2.0.348）只收拆場與 allocator 修正並加 `pq_match` 診斷：帕魯實測 Present 前最後提交的 queue 100% 就是 present queue
- [ ] **編碼端等擷取 fence 沒有上限**（2026-11-30）：`display_vram.cpp` 的 `convert()` 在 GPU 上 `Wait` 擷取端 fence，值永遠不到時編碼器佇列卡死、結束時 Hang detected（違反 `docs/specs/vr_game_motion_vectors.md` 不變式 8）。2.0.356 已修掉已知的觸發（重建貼圖後位址重用＝ABA，log `[VIPLE-ENC-FENCE]`），上限本身沒加：改成 CPU 端有上限的等待會讓 2D 的 GPU 管線變同步，要量過延遲再決定。另一個小洞：`stream::session::stop()` 在 state 仍是 STOPPED 時不舉 shutdown。
- [ ] **必做：Steam Frame 動作手把映射到帕魯**（使用者 11-30 決議；目前 direct 場次先用虛擬 Xbox 手把）。設計在 `docs/specs/palvr_motion_controllers.md`（瞄準、投擲帕魯球、選單雷射；分 P0～P3，第 6 節有要決定的事）。**P0（盤點 log）、P1（按鍵維持＋按住右手握把用手的方向推右搖桿 X）已做（2.0.354，模擬頭盔無人驗證：server 送出的手把狀態逐步正確，帕魯畫面上方的指北針隨手的方向轉）**，預設值見設計 §7，待戴頭盔確認手感；剩 P2 手部瞄準（要逆向寫入點）、P3 投擲方向與選單雷射
- [ ] **帕魯 direct 第二輪真頭盔回饋（2026-11-30 夜：「很流暢但很糊、字看不清楚」「做第一人稱；第三人稱要以角色為中心、固定距離、歪頭不可側轉」）**。(1) **視角**：palvr `view_mode` 1＝第三人稱繞角色（預設）／2＝第一人稱／0＝舊行為，**兩手握把同時按住 1 秒切換 1↔2**（server 2.0.362 §PALVR-VIEW-TOGGLE，計數經姿態槽 `reserved_u32` → `version.dll` → palvr）、按住 LT 瞄準時漸變回遊戲相機。CachyOS 合成姿態量測：第三人稱轉頭 ±30°／60°、點頭 −25°／+20° 角色位置差 <0.005 畫面寬，歪頭 ±20° 場景轉 ±19.9°（世界水平固定）；第一人稱正前／低頭 25° 看不到自己的頭。行為與限制寫在 `docs/specs/palvr_motion_controllers.md` §8。**12-01 H2 已端到端驗過（模擬頭盔、替代驗證）**：兩手握把 1.6 秒 server→version.dll→palvr 15 ms 內切換、單手 2 秒與兩手 400 ms 不切；LT 瞄準漸變；P1 不受影響。**繞行中心改讀角色位置**（palvr B1201bk §PALVR-CENTER，`docs/specs/palvr_motion_controllers.md` §8.5）：不寫死 UE 位移，GEngine 廣度搜尋＋角色走動兩次確認；相機掃過石牆時舊反推中心偏 215 cm、新中心不動，彈簧臂被擋時繞行半徑跟著縮短。還沒驗：騎乘、死亡重生／換地圖後重新搜尋、真頭盔手感。**桌面解析度**：正常結束與強制結束 Windows 都會還原；但遊戲中途被平面串流 /resume 接手會讓桌面與登錄模式停在 2560×1440（12-01 實際發生），server 2.0.366 §PALVR-DESKTOP-RESTORE 改成記下場次開始的模式、遊戲結束後不同就還原（連登錄一起；12-01 觸發驗過：遊戲中把桌面連登錄改成 2560×1440@244，收場後 server 還原成 1920×1200@60）。效能（2560×1440）：DLSS Performance 70～81、Quality 約 64.5 幀/秒（GPU 88～95％）→ 維持 Performance。(2) **解析度**：根因＝host 帕魯是無邊框全螢幕，backbuffer＝桌面 1920×1200 → 每眼 960×1200；palvr `desktop_mode`（遊戲建視窗前 CDS_FULLSCREEN 暫切桌面，行程結束自動還原；VDD 只有 1920×1200／2560×1440／3840×2160）。量測（模擬頭盔、server `10s: scaled`）：1920×1200＋DLSS Quality 約 82、4K＋Quality 43、4K＋Performance 52、4K＋UltraPerformance 56 幀/秒，4K 都不到 72；**2560×1440＋Performance 71～73（0 閃）＝建議預設**（每眼 1280×1440），量到時使用者剛用過 host，沒有部署。介面字高約 5～6 px（串流每眼 1440），只跟串流每眼解析度與 `hud_scale` 有關，要 ≥10 px 得 client 每眼 ≥2304 或面板 ±50°（要使用者決定 client 設定）。細節 帕魯 VR mod 專案 `tools/own/REPORT7.md` G1130 節
- [ ] **帕魯 direct 每眼改正方形（2026-12-01 I 軌，模擬頭盔帶真頭盔 FOV 的替代驗證，沒人戴過）**：`-emulatestereo` 把視窗左右對半當兩眼，桌面 2560×1440 時每眼 1280×1440，頭盔每眼視野近正方形（tan 3.23×3.26）。**量測證實不是幾何拉伸**：palvr 投影直接用頭盔 tan（`slot 12 proj` m00＝2/(L+R)、m11＝2/(U+D)），轉頭 10° 擬合的每眼水平／垂直視野與預期差 <1％（1280×1440、1280×1280、1440×1440、1600×1600 都是）；問題只是水平像素少（server 再橫向放大 1.125 倍）。host 的虛擬顯示器（VDD `vdd_settings.xml`，備份 `.bak-I1201`）加了 2880×1440／2560×1280／3200×1600。同一處量 server `[VIPLE-VR-TX] 10s` 送出幀數：2560×1440 約 73、**2880×1440 約 70～72（每眼 1440×1440，跟 client 一比一、server 不縮放）**、2560×1280 約 83、3200×1600 約 64；四種都 0 閃、兩眼介面一致、選單可用手把、正常與強制結束桌面都回 1920×1200@60。**host 預設改成 `desktop_mode=2880x1440`＋`hud_scale=43`**（2:1 時同一個 hud_scale 介面會小 11％，43 剛好補回）；退回＝遊戲目錄 `palvr_cfg.txt.bak-I1201` 蓋回。要再省效能就改 `desktop_mode=2560x1280`。其他遊戲（原生 SteamVR、PixARK、平面串流螢幕、client 每眼要求、Linux 後端）檢查過沒有同樣的拉伸，細節 帕魯 VR mod 專案 `tools/own/REPORT7.md` I1201 節。待配戴：2880×1440 的清晰度與 70 幀左右的流暢度、介面字大小（43）。
- [ ] VR 交叉驗證矩陣（client：開發機模擬頭盔／真頭盔 × server：host／CachyOS）：host 兩格已跑；**CachyOS × 模擬頭盔已通（2.0.357，替代驗證）**：帕魯（DXVK）＋present layer → `vr_linux_capture` 測試 server → client，頭盔姿態經 `/dev/shm` 回到遊戲相機。剩：真頭盔 × CachyOS、遊戲每眼 1920 在 1660 Ti 只有約 22 fps、沒有 FSR 向量與手把
- [ ] **帕魯 direct 真頭盔三個問題（2026-11-30 晚，模擬頭盔帶真頭盔 FOV 的替代驗證，沒人戴過）**：(1) **右眼用了左眼的非對稱視野**——已修（2.0.359：`palvr_submit_d3d12.cpp` 把右眼 tan 放進 `head_quat`＋旗標 0x8，palvr B1130al 起認得），轉頭擬合每眼 tan 誤差 <1％、兩眼垂直差≈0；client 加 dev 參數 `--vr-fov frame|八個 tan×10000`（只給 `--vr-emulate`）。(2) **介面同像素複製到右眼＋切左半**＝選單兩眼無法融合、世界選單「開始遊戲」在視野外——palvr B1130ao 改成整個視窗版面＋兩眼各自用自己的 tan 把介面縮成正前方 2 m 的平面（`hud_scale` 預設 ±30°、`hud_depth_m`），沒快照時選單模式／重送；虛擬手把從標題一路進 Palpagos Islands 驗過，host 已常駐。(3) **約 1～4％ 的幀閃全尺寸介面**（縮放模式兩眼、舊模式右眼缺介面）——已修（palvr B1130ax，host 已常駐）：真正的原因是快照點用的 bind 計數在 Present 歸零，而 host 每遊戲幀兩次 Present、在別的執行緒，歸零落在一幀的 bind 之間就把快照推到介面畫完之後（介面層是空的）；改成在遊戲側 bb 的 final 歸零、快照一幀一份。順帶：合成 list 接在遊戲那批 ECL 一起送、Streamline 另一條 queue 的複製先 Wait 合成的 fence、沒快照時重用上一張介面層。量測（模擬頭盔帶真頭盔 FOV、144 Hz）：`F_flicker2.py` 兩種判準在縮放 3445 幀、舊模式 3409 幀都是 0（ar 時 160／3759）；整場沒有 device removed／堆疊溢位；介面處理約耗 8％ 幀率（縮放 82 vs 關閉 89.5 幀/秒）。(4) 介面預設改 ±40°（ring 每眼 960×1200 中央約 5.2 px/°，17 px 的中文在 ±30° 只剩 3.8 ring px、±40° 5.5），縮小改面積平均。(5) 載入畫面最前段（遊戲直接畫進原生 swapchain）由 `version.dll` 在複製時整張縮成平面（§PALVR-PANEL，看 palvr 匯出的 final 序號連續 8 個 Present 沒前進才做；2.0.360）。CachyOS（vkd3d）舊模式／縮放模式回歸 599/600、1199/1200。剩：戴頭盔確認融合、焦距感、±40° 字夠不夠大（要更清楚只能加大每眼渲染解析度）。細節在 帕魯 VR mod 專案 `tools/own/REPORT7.md` 的 E1130／F1130 節
- [ ] 第 4 期（不擋）：HUD 平面、等幀、Linux memfd／eventfd／dma-buf

### §RELEASE-NAMES 發行檔名：這一版兩種名字都上傳

2026-12-03 核對：GitHub 最新是 v2.0.338，那個 tag 的 client／server／Android／頭盔腳本只認舊名。同時認新舊名的程式在 v2.0.339（`39204f02`）進 git，沒有發佈。所以不能只上傳正規名。

這一版（第一個會發佈的雙名版本）：五個檔正規名與舊名都產生，內容相同。更新程式先正規名、沒有才舊名。Linux 四個檔名不變。細則在 `docs/building.md` §3.1。

- [x] 產生處寫正規名並複製舊名（Server／Client zip、Android apk、頭盔 `.run`、頭盔安裝腳本）。`-debug` 與 `-unpublished` 不改成會被更新程式接受的名字。
- [x] `update_e2e.sh` 與兩個 deploy 腳本先找正規名，沒有才用舊名。
- [x] README、CLAUDE.md、`docs/building.md`、`docs/steam_frame_client.md`、`docs/vr_architecture.md` 改成與現況一致。已發佈的 `docs/releases/` 與 `release-notes.md` 歷史段落沒有改。
- [ ] **再下一版**（這一版已是 GitHub latest 之後）：停止產生與上傳舊名。沒裝過這一版、仍停在 v2.0.338 或更早的人要手動裝一次。
- [ ] **再再下一版**：刪掉程式裡的舊名比對。在「只上傳正規名」的那一版也發佈之前不要刪，否則新程式讀不到只有舊名的 release。

### 2026-12-01 夜（V 軌）：影片格式自動判斷、虛擬螢幕大小、快捷鍵說明、從主機進影片模式（說明在 steam_frame_client.md §13）
- **待使用者配戴確認**：①2D 串流的螢幕大小（按住選單鍵＋搖桿上下、虛擬鍵盤 Ctrl+Alt+Shift＋「+」／「-」、設定頁的滑桿）與提示；
  ②螢幕下方的快捷鍵說明（位置、字的大小與清楚度、串流開始 10 秒後收起、按住選單鍵時出現、選單鍵＋按下搖桿常駐／收起）；
  ③影片模式從主機的「影片」磚進去直接是那台主機的分享資料夾、B 回主機頁；④真的 VR 影片（180°／360°／魚眼）自動判斷的結果與提示。
- **沒有實機驗的輸入**：Xbox 手把（Back+LB+RB＋↑／↓／A／Y）、Steam Controller 直通（View+L1+R1＋…，按鍵位元照 SDL 的 Triton 定義）、
  頭盔控制器的 Xbox 手把模式、實體鍵盤（頭盔上本來就收不到；Windows S2 才有）——只有單元測試與程式碼審視。說明面板在這幾種輸入工具之間
  的切換也只驗了單元測試（遲滯邏輯）。
- 魚眼的視角只能靠檔名或中繼資料（畫面看不出 180° 還是 200°）；MV-HEVC（Apple 空間影片）只播左眼。可以做：解碼器輸出兩個 view 再當左右並排。
- 畫面分析的參數是用合成語料調的（測試圖樣，不是真的拍攝）：使用者回報誤判時，把那支片（或它的幾張畫面）加進 `moonlight-qt/tests/player_format/`
  再調；`[VIPLE-PLAYER-DETECT]` 那一行就是調參要的特徵。
- 頭盔上的實體（藍牙）鍵盤在 2D 串流收不到（既有限制：子行程沒有平面視窗）。要的話得在子行程讀 evdev 或改回有視窗。
- 翻譯：這一批 51 句 30 語系都補了（繁中自己翻；其他 29 語系 deepseek 翻、只做了佔位符檢查與幾個語系的抽查），母語者看過的只有繁中。

### §LINUX-PORTABLE 通用 Linux server 安裝包（2026-11-27 設計；P0～P3 程式與指定容器已做）

設計見 `docs/linux_portable_server.md`。目標：一份 `-linux-x64.tar.zst`（自帶函式庫、glibc ≥ 2.35）加 `install.sh`。
範圍：主流桌面（Ubuntu／Mint／Pop!_OS／Debian／Fedora／openSUSE／Arch），以及玩 Steam 效果好的（SteamOS 3、Bazzite、CachyOS、Nobara）。
P0～P3 已完成並提交（2026-11-29，`39204f02`「通用 Linux server 安裝包」）。基準是 Ubuntu 22.04（glibc 最高 2.35）。設計 §9 的完成條件還沒達到（§8.1 全矩陣、實機串流）。

- [ ] **P4 發佈整合**：`.deb` 改成包同一份目錄的薄殼（舊版 server 只認 .deb，不能拿掉）；更新 CLAUDE.md 必備 asset 表、`docs/building.md`、README；`update_e2e.sh` 的 `test_linux_server` 改跑容器矩陣，並保留「舊 .deb → 新 .deb」一項。
- [ ] **P5 實機**：CachyOS（NVIDIA、KDE）、linux-builder（AMD、GNOME、無螢幕 KMS）串流 REMNANT；SteamOS／Bazzite 實機要先跟使用者確認怎麼安排（另外開機、VM 只能驗安裝）。狀態：卡在實機與使用者排程，容器安裝不能代替。
- [ ] 相關：Linux client AppImage 仍是 glibc 2.43。P0 基準已定（Ubuntu 22.04），這項還沒改到同一個容器。 Linux x64 的 release 建置從 2026-11-03 起在 CachyOS 的 Ubuntu 26.04 容器，不要再指回舊的建置機。

### §PERF-R3 待量測（會改時序或輸出，要實機量過才改；依預期效益排序）

- **頭盔**：拿下頭盔滿 1 秒請 host 暫停影像、戴回要 IDR（待機功耗／戴回出畫時間）；姿態上行由顯示率 ×4 降為 ×2（MTP、快速轉頭誤差）；
  XR session 狀態接 `setXrSessionState`（先確認 Frame 取下時的狀態變化）；全景影片 500 µs 輪詢改等 semaphore。
- **桌面 client**：串流全程 1 ms 系統計時器改成只給 Pacer／解碼用高精度計時器（節拍抖動、整機功耗）；解碼執行緒 100 µs 輪詢；
  D3D11 在 NVIDIA／AMD 每幀多拷一張解碼紋理（加 fence 後直接綁解碼 SRV）；GenericFRUC 靜態畫面跳過 ME。
- **server**：畫面靜止仍照幀率重編（`minimum_fps_target`）；
  有 QUIC session 時的 1 ms 輪詢（音訊沒有 wake）；Linux 擷取改事件喚醒。
- **server §NVENC-SPLIT**（實驗鍵 `nvenc_split_encode`，預設 disabled；2.0.289 已在 host 5060 Ti（1 顆 NVENC）驗過：預設路徑三種 codec 正常、`two` 在 HEVC／AV1 套用＋失敗退回）：
  剩在 2 顆 NVENC 的卡（如 5070 Ti）上量 `[VIPLE-VR-LAT10]` enc 與 presentToFirstPkt（對照組用 `native_off` 分開 API 13.0 本身的影響）。
- **Android**：解碼輸入少一次 memcpy（JNI 直寫 input buffer）；operating rate；VR 追蹤取樣率；眼鏡 warp 的 `glGetError`（attach 依賴它清旗標）。
- **common-c（三份同步）**：QUIC 佇列空時不再每 1 ms 空轉（事件叫醒）；多連線重複影像封包不重複解密；封包緩衝池取代每包 malloc；
  補包決策快取；RTT 穩定時放寬 reliable ping。

### 2026-11-26：省電、喚醒 App、todo 純程式項目、第三輪效能審查（2.0.286～2.0.289 已提交）

- **各機省電**（本機工具，不入 git）：Windows 自己的閒置計時整晚沒觸發 → host 與開發機的守護改成
  連續 15 分鐘沒工作、沒鍵鼠、沒 power request 就自己 `SetSuspendState`；host 的鍵鼠閒置由使用者工作階段的 `VipleStreamInputIdle` 回報；
  CachyOS 守護記錄擋住 PowerDevil 的 inhibitor。**待驗**：三台第一次自然睡眠的 log（`sleep:`／`resume:`）。
  頭盔 11-25 晚的追蹤斷續＝Wi-Fi 睡眠實驗後沒重開機，重開後恢復；**待配戴**再玩一場確認。
- **喚醒 App 1.1**：醒著／睡著多久、自動補送、全部喚醒、桌面捷徑、快速設定方塊；中繼背景監看。**待做**：裝到 Pixel 9。
- **todo 的純程式項目**：§LOGDROP-ASYNC、§ENC-KBPS（`video.cpp` 對 AVCodec／PyroWave 也 `abr_signals::reset`）、§UPDATE-NOFILE（`updater.cpp` 的 `-EncodedCommand`，不落地）都已做並提交（`4902afb6`）。**待驗**：真的走一次 client 更新（含 UAC）。卡在要有人在機器上按更新。
- **使用者 log 分析（11-25 晚～11-26 早那 9 場）**：已修並提交（2.0.289、2.0.290；D2-1 回歸通過，見 git `869b4852`、`ce0fc6cb`）。**待驗**：Beast 3D 倒數要朋友實機確認。卡在眼鏡在別人那邊。
- **§PERF-R3-B23 DDA 游標只存還原底下那一塊（2.0.295）**：有游標要畫時新畫面只整張複製一次到影像池、畫之前存游標底下的小塊，只有游標動時貼回舊位置再畫新位置（grok 實作、我審過）。開發機 server＋頭盔 2D 無人場次、程式畫圓移動游標 30 秒：`[VIPLE-CURSOR-COPY] frames=600 small=600 full=0` 連續 7 段、沒有錯誤。**待驗**：目視（殘影、I 形游標、螢幕邊緣、旋轉、HDR）。
- **§VR-FRUC-SRV VR server 協力向量補幀（2026-12-02 定案）**：設計與量測見 `docs/specs/vr_fruc_server_assist.md`。Windows host 對每眼原始影像算 1/16 網格殘差（先扣頭部旋轉），沿用 §VR-GAME-MV 通道送給頭盔；`vr_fruc_srv` 預設 enabled、client `--vr-synth-mode auto` 預設，server 不支援時只做 runtime ATW。已驗：真實頭盔 90／120／600 秒（Eleven Table Tennis），頭盔 GPU 與功耗明顯下降、MTP 在誤差內、600 秒穩定；離線轉頭 +1.04 VMAF、靜止 −0.46（誤差內）。**Linux VR server 已移植（2026-12-03，規格 §10）**，只驗過模擬頭盔。**還沒做**：Linux 真頭盔與真遊戲驗測、單路徑（非 multilink）向量通道、靜止區零向量死區調校、非同步讀回把 +0.7 ms 再壓低、使用者配戴主觀體感確認（Eleven Table Tennis 實打）。
- **§VR-GAME-MV 遊戲動態向量補幀**：設計 `docs/specs/vr_game_motion_vectors.md`；外掛 `Sunshine/tools/uevr_mv_plugin/`（UEVR＋D3D12 版 `plugin_main.cpp`、原生 VR＋D3D11 版 `native_d3d11_main.cpp`→`version.dll`）。已完成到 M-MV3（深度選前景）、§SYNTH-FOV-FOLD（注視點交界摺痕）、§VR-GAMEMV-HOLD（重送幀續推）、原生 D3D11（ACC）——細節在 git log。驗過：Palworld（UEVR）與 ACC（原生 VR，主選單與開場）無人場次；`check_mv8.py` 方向與跨眼。**還沒做**：(1) 配戴體感——ACC 賽道上（座艙靜止＋外景高速）沒驗，VR 選單不在桌面鏡像上、無人操作進不了賽道；(2) 分塊版（renderTilesSynth）的續推；(3) 位移場隨重送幀的頭部轉動修正（現在靠累積 7° 門檻）；(4) §8.4 頭部平移視差（相機位移重建，近景每幀 10～40 px 殘差的來源）；(5) F6 HUD 保護在平坦大面積把靜止吻合區歸零（像方框，最近兩場沒重現）；(6) 續推時深色物體邊緣偶有碎點；(7) 原生外掛怎麼隨 server 安裝到遊戲目錄（現在手動放）、進出賽道重建 DLSS handle 的過渡、log 有幾行中文要改英文；(8) server 收尾時 `sockErr=20` 未查；(9) 外掛讀回一律要用自己的 device——D3D11 原生版已改成自己的 device（背景執行緒碰遊戲的 context 會讓遊戲在驅動裡當掉）。帕魯改走直接提交後不再需要：UEVR 版外掛的握手重試 30 秒。工具（本機、不入 git）：`scripts/vr/mv_ab_run.sh`、`acc_mv_run.sh`、`burst_video.py`、`burst_hold_check.py`、`ngx_probe/`。
- **§VR-UNIFY 頭盔介面融合（2026-11-28）**：頭盔不再選模式，一份清單；server `/applist` 的 `<VrKind>only|optional`（商店分類 54＝VR Only）。頭盔上無人驗過（`scripts/vr/shell_run.sh`）：沒有模式對話框、融合清單、Video 磚（第二格、同 Desktop 的封面樣式）、點 optional 遊戲的選項對話框→「在 VR 中遊玩」走完整 VR 流程、Desktop 開虛擬螢幕、上傳同意對話框（VR 介面原本從不詢問）。**還沒做**：使用者配戴確認；hi／hu／it／ja／ko 五個語系的新字串仍是 unfinished（每語系約 21 句，含 AppView「Play in VR」；這五個語系舊的 VideoBrowser「Play in VR」已有譯文。翻譯額度用完，要另找人或手翻）；接續別人開的 optional 遊戲時分不出是 VR 還是虛擬螢幕（會再問一次）；第一次清單商店分類還沒查到時 only 先當 optional；虛擬螢幕子行程失敗的訊息仍寫「VR 串流因錯誤而結束」；開發機離屏測試腳本的 `key:` 指令按不到對話框的預設按鈕（改用 click）。
- **§VR-LAUNCH-HOOK／平面遊戲靠注入器變 VR（2026-11-28；REFramework 這類注入器，帕魯已不走這條）**：`vr_launch_hooks = <appid>|exe:<執行檔>[+秒]|<指令>`（程序一出現就執行注入器；純秒數的寫法保留但不建議）、`vr_shortcuts` 的 pad 新增 `touch`（這一場手把以 Oculus Touch 型別出現——REFramework 這類注入器的綁定清單沒有 Steam Frame 手把，按鍵完全進不去；型別不同時重啟 SteamVR）、場次期間關掉 `dashboard.autoShowGameTheater`（Steam 的桌面遊戲劇院會和注入後的 VR 畫面輪流送給合成器＝中間一塊平面畫面交替閃爍，host 也因此九成畫面來不及）、場次結束先關被注入的遊戲（否則 HMD 進 standby 的瞬間遊戲當掉，Unreal 當機視窗留在主機上擋住下一次啟動）。網頁設定的 VR 頁可以填 `vr_launch_hooks`，`vr_shortcuts` 的說明也包含 `touch`（兩項仍可寫在 sunshine.conf）。**還沒做**：以 Touch 出現時握持位置修正用的是 Touch 的 11 cm、外觀卻是 Frame 的模型（差約 1 cm 與 2.8°，見 `temp/agents/uevr_frame_report.md`）；client 斷線到遊戲被關掉之間有約 56 秒（等接回）；使用者配戴確認手感與選單操作。帕魯改走直接提交後不再需要：注入器視窗場次結束後沒關、UEVR 版向量外掛握手重試 30 秒。
- **§LOGDROP（2026-11-28，v2.0.336）**：收件端加 `op=delete`（丟垃圾桶）、list 的 `total`／`before`／`code`、`purgeOld()` 保存期限、異常報告分開計配額；三個上傳端：異常報告不受間隔與每日上限、失敗進 `logdrop_spool` 補送（10 分鐘內第 4 份起的異常報告改排隊）；摘要修正（`@60160`、client 的 loss 改算影像丟幀）；VR build id 比對不看 dirty。**還沒做**：使用者要在 Apps Script 部署新版本（刪除、新配額才生效）；頭盔上傳的端到端驗測（同意對話框、串流結束、VR 介面子行程、異常結束、連續異常、斷網補送）；單元測試 `test_logdrop.cpp`／`test_vr_kind.cpp` 沒跑過；Qt 的 spool 放在 log 目錄（Windows 是暫存目錄）；分析工具（`scripts/logdrop/`，本機）要補：開場被截掉的 client 報告、INPUT-STALL 堆疊行折疊。串流編號已提交（`f7bc5c56`，log 有 `[VIPLE-STREAM-ID]`）。外部報告看到待查：遠端 VR 的動顯延遲 105～125 ms、少量隨機丟包就把碼率砍到四分之一、`[VIPLE-VR-CLK]` 偏移 13 小時的警告是否人人都有。
- **Linux VR 後端第二版規格** `docs/specs/linux_vr_backend_v2.md`（依審查 18 項改寫；11-26 使用者決定：每眼 1920、P1 先單路並排、VR 獨立音訊 sink）。P0 雙卡探針已通過（capture-replay、external memory、NVENC，一卡一眼各自編碼）。**下一步**：P1，server 端 Linux VR 後端把單路並排送到頭盔。狀態：卡在要改 server，還沒有人接。
- **§PAIR-BG Android 配對中切到別的 App 就失敗（2.0.293）**：使用者手機開 Chrome 遠端桌面去電腦輸入 PIN →
  PcView.onStop 關掉 PIN 對話框、行程被凍結 → server 回的憑證收不到（server log 停在 `getservercert`、沒有 `clientchallenge`）。
  改：配對期間掛 shortService 前景服務（通知顯示 PIN）、回前景時重新顯示 PIN、通知授權後重送、getservercert 讀取逾時 170 s
  （原本無限，卡住後只會顯示「已在配對中」）。Pixel 5 驗過：背景 40 s 不凍結、通知有 PIN、對話框回來、背景 171 s 乾淨逾時。
  **待驗**：使用者 Pixel 9 實際用遠端桌面輸入 PIN 完成配對。
- **§VRDUAL 借鑑 vrdual 的五項（grok 實作、我審過並修正；2.0.290 已提交）**：
  4A ABI 表改由 `Sunshine/scripts/gen_vr_ipc_abi_table.py` 產生、建置時 `--check`（腳本原本把表頭的巨集定義也當成資料列，
  檢查永遠失敗，已修；找不到 Python 改成只警告）；7A server／driver build id 經握手的 reserved 欄位比對，不一致只印
  `[VIPLE-VR-BUILDID]`；1A layer 0 缺一眼 SRV 改畫另一眼（`[VIPLE-VR-MONO]`）；11A 頭盔 xrWaitFrame／BeginFrame／EndFrame 看門狗
  （審查時改成只在 VISIBLE／FOCUSED 判、門檻 5 秒，免得拿下頭盔待機就斷線）；2B／5A 上傳雙槽＋VR 介面只上傳變動列
  （`[VIPLE-XR-SHELLUP]`）。無人場次 v290a：144 fps 全收、FOCUSED、看門狗與 build id 都沒誤報。**待驗**：VR 介面增量上傳
  （`scripts/vr/shell_run.sh`，那時 host 主控台有人在用沒跑）、配戴時拿下頭盔 >10 秒再戴回串流不斷。
- **帕魯改走直接提交後不再需要**：UEVR／AFW 的交替幀、半速基準與同步模式那些量測。遊戲動態向量的設計與接線已提交（見上面 §VR-GAME-MV）。一卡一眼見上面的 Linux VR 後端，P0 已過。
- **§VR-SYNTH-AUTO（還沒做；SteamVR 擷取路徑，不是 §PALVR-DIRECT 的固定兩倍補幀）**：`session.cpp` 仍把 `xo.pcvrSynth` 綁在手動半速（`m_XrPcvr && vrHalfRate && vrSynth`）。要做的是新影像穩定在顯示率一半（cadence divisor 2 或 rate div 2）時自動開補幀。舊路徑的幀數與 MTP 不要當基準，也不追。

### §QUEST Meta Quest 原生 OpenXR client（2026-11-24 開工；**OpenXR 那一端沒有實機、從未執行**）

做在 `moonlight-android`：native 模組 `jni/viple-openxr/`（只建 arm64）＋`com.limelight.vr`。分期 Q0 2D 面板、Q1 浮空螢幕、Q2 PCVR、Q3 節拍與注視點、Q4 VR 介面與 release。

- **在手機上驗過**：PCVR 協定（`--ez vr_emulate true`：協商、追蹤上行 288/s、0x81 配對 99%、1 Hz 回報，兩端計數一致）；影像路徑（`--ez qxr_video_test true`：AImageReader→AHardwareBuffer→Vulkan YCbCr→renderTo，方向、色彩、裁切、sRGB 正確，匯入快取 100% 命中）。
- **寫完、編譯過、外部審查兩輪並修正，待 Quest 實機**：OpenXR 手把（Touch／Touch Plus、按鍵、haptic）、頭手姿態來源與 predictAhead、projection layer（0x81 render pose＋眼睛偏移、stale 政策）、LATCH 與 CLIENT_TIMING 實測值、自動半速（直接 include Frame 的 `xrrateauto.h`）、坐姿零點、`VrStreamActivity` 的 PCVR 流程（`--ez vr_pcvr true`；Quest 上 app／主機長按選單也有入口）。Q0 的 Quest 2D 分支同樣待實機。
- **待做**：Touch Plus 的 proximity 元件綁定（路徑沒把握，先沒綁）；Quest 3 的 AV1 協商；`xrbufferauto.h`／`xrflight.h` 等其餘 Frame 標頭；注視點；VR 內的介面（目前從 2D 面板選主機與 app）。
- `xrphase.h` 的 vblank 常數只在 Frame 120 Hz 量過，Quest 不可套用。

### §VITURE Beast 眼鏡（2.0.285 發佈；實機在使用者朋友那邊，Galaxy S25＋巨龍 RTX 5070 Ti）

走開源 V2 HID 協定（`elasticjava/viture-v2`，MIT），不用官方 SDK。

- **實機確認過**：Beast 的 2D＝1920×1080、3D＝3840×1080；`SET_DISPLAY_MODE 0x32` 會讓 Beast 黑屏，一律不送（以寬度 ≥3000 判斷 3D）；原始 IMU 240 Hz、序號是約 1 kHz 的裝置 tick（每筆跳 4～5）；軸向 `+x,-y,-z`（配戴確認）；眼鏡 VR 60 fps、延遲中位數 11～14 ms；DeoVR 可用；扳機按鈕（手把朝上 40°）可用。
- **2.0.285 新做、還沒配戴驗**：§VITURE-PREDICT 姿態往前預測（量到的畫面延遲＋16 ms，夾 15～45 ms）；§VITURE-WARP 時間扭曲（`GlassesWarpRenderer`，設定頁可關；算圖姿態優先用 header 的 renderRot，跟上傳那筆差 >15° 改用上傳那筆）。驗法：看 `warp 10s`、`warp pose source`、`predict aheadMs` 三行；請使用者比較開關，注意轉頭停下時有沒有「多轉再彈回」。
- **待做**：沒有磁力計時的長時間 yaw 漂移量測；亮度、調光等只有 SDK 做得到的功能。

### 2026-11-22：頭盔 2D 串流的兩個輸入問題（2.0.270，已發佈；host 與頭盔都是 2.0.270）

- **§STREAM-MENU-HOOK**：頭盔上的 Steam Controller 經 §SC-HID 變成 host 的虛擬手把，host 的 Steam 把它轉成滑鼠，不經我們的注入路徑，
  點電源圖示出現的是 Windows 的電源選單。串流期間加裝 `WH_MOUSE_LL`，任何來源的左鍵點到電源圖示都出串流控制選單（我們自己注入的
  用 `dwExtraInfo` 標記放行）。無人驗：在 host 桌面模擬未標記的點擊有攔到、斷線時 hook 卸除。**待配戴**：用真的 Steam Controller 點一次。
  行為變更：2D 串流期間 host 本機的實體滑鼠點電源圖示也會出串流控制選單。
- **§KBD-IME-STATE**：「中/英」原本送左 Shift 單擊，host 的輸入法把切換設在別的鍵時無效。改成 host 讀寫輸入法狀態
  （鍵盤事件 flags 的 0x80；舊 host 與讀不到狀態時退回左 Shift）。無人驗：兩次切換 host log 都是 `result=ok`，但當時前景是工作列。
  **待配戴**：在一般的輸入框按「中/英」後實際打字確認；全螢幕遊戲內讀不到狀態時的退路。Linux／macOS host 不處理（清掉位元照舊注入）；
  Android 那份 common-c 只同步標頭。

### 2026-11-21 上午：外部模型細部審查與修正（2.0.263；11-22 回歸框架已驗大部分，見「2026-11-22 凌晨」一節）

審查由多個外部模型做，修正逐項看過 diff；報告在本機 `temp/review_1121/`。Windows 兩件與頭盔版建得過，
單元測試 41＋81 項（含新增 2 項）全過，client `--help` 兩次 rc=0。11-22 回歸已驗過的（開場 IDR 同一毫秒送出、只帶解析度或幀率時手動碼率不變、回歸框架真的跑過場次）已從這裡刪掉。**下面仍要等 host 或配戴才驗得到**：

- 平面補包拒補加上新鮮度（等級超過 2 秒沒更新就不拒補）。
- VR 補包量判定：判定「跟碼率無關」時另外記住當下的量（不受 10% 上限限制），平常補包量 13% 以上的線路放行才真的有效。
- 熱點 host 端：世代號在排程當下取得並一路傳進查詢／連線；看門狗三處重啟網卡前確認仍是同一輪；場次結束時取消還沒啟動看門狗的連線；
  執行緒跨輪重用時重設停滯與失蹤狀態。**沒做**：三條 detach 的背景執行緒改成可匯合（server 關閉時仍可能存取已解構的靜態物件）。
- 熱點頭盔端：App 與串流行程的「查狀態＋改標記檔＋呼叫 softapmanager」加跨行程鎖（`hotspot.lock`，等 2 秒拿不到就照舊並印一行）；
  host 連上後短暫 LEFT 不再把期限縮回 45 秒；75 秒上限對每條路徑成立；放棄查詢時不再把 QUERY 送出；同一種靜態原因不重複累加次數；
  判斷擁有者還活著時多比對程式名稱。**沒採納**：沒有多連線的場次逾時記入退避（無從得知 host 有沒有加入）。
  **待判斷**：可靠的熱點訊息在控制連線送不出去時會改走不保證送達的 QUIC datagram（審查第 6 項，grok 核對後認為成立；牽涉所有可靠 VR 訊息，
  要另外設計），以及 server 端 `session->hotspot` 由兩條執行緒寫、沒有鎖。
- 頭盔輸入：用 ✕ 關掉鍵盤後再點同一個欄位會重開；失焦回來與離開手把模式的第一格不把壓著的扳機當成新按下（切手照常算點擊）。
- Linux 更新 helper：複製安裝檔不跟隨符號連結、版本字串先驗語法、降版判斷改成不合法也拒絕；Windows 下載更新也限制只走 https。狀態：程式已提交，實際走一次更新要在 Linux 主機輸入密碼，等使用者。
- 偵錯建置下讀子連線名稱不再對共享字串做 strlen（Q／A 兩份同步）。


### 2026-11-20 深夜：瘦身第一期、Linux 更新加固、審查收尾（2.0.261）

- 瘦身第一期（`temp/specs/2026-11-20/slim_phase01_patches.md`）：Windows server 39.1 → 21.7 MiB、client 52 → 44 MiB；server 執行檔沒有除錯資訊、
  `dxgi-info.exe` 37 → 4.9 MB 且實跑列得出顯示卡；未剝的原檔放不發佈的 `-debug.zip`（**不可解到同一個資料夾**，會蓋回未剝版）。Linux AppImage 剝主程式、
  Linux 與頭盔不內附 `flownet.bin`、web UI 建置前清空輸出：**沒建過**（下次 CachyOS 建 client 時看 `[VIPLE-SIZE]`）。瘦身其餘六項等使用者決定。
- Linux 更新 helper 短期加固（`security_linux_self_update.md`）：CachyOS 容器建得過、.deb 裡的 helper 與內嵌腳本逐位元組相同。**沒驗**：實際走一次更新
  （對話框文字、降版被拒、暫存目錄清空、`--force` 同版重裝）——要在 CachyOS 輸入密碼，等使用者。拒絕降版的代價：開發版比正式版新時 `--force` 會被拒。
- 頭盔銳化改用兩次 `textureGather`（逐位元相同、不支援時退回），新增 dev 參數 `--vr-sharpen on|offset|off`。Turnip 上 gather 已在 11-22 桌球場次確認在用（144 fps、零漏幀）。**還沒做**：on 與 offset 傾印是否逐位元相同（要 VR 場次＝要 host）。

### 2026-11-20 一整天（2.0.245～2.0.260，已提交；host 的 server 已是 2.0.260）：彙整

今天 10 個 commit（`git log --oneline ddcde13b..ed47f9be`）：§IDR-FAST、§P2 第 1／2 期、§HOTSPOT-ADAPT 第 1／3 步、§FLAT-REPAIR、
頭盔鍵盤 Caps／數字鍵盤、§VR-QP-ROOM、§VR-SHARPEN，接著三輪審查修正（2.0.258／259／260）。審查全文在本機
`temp/specs/2026-11-20/review_1120.json`、`review_1120_r2.json`、`review_1120_r3.json`，設計文件在同目錄。2.0.260 只過了單元測試
（80＋37＋6＋13）、三端建置與 Windows `--help` 冷熱各一次。2D 注入丟包已由 11-22 回歸驗過，從下面刪掉。11-22 另外通過的開場 IDR 與熱點開關也不在這份清單。下面的待無人驗證 1～10，在 11-22 之後的 commit 裡沒有被記成通過，仍待 host 空閒時跑。

現行規則速記（後面各項以此為準）：
- §IDR-FAST（`video.cpp`，桌面 session）：10 秒內送出的 IDR 不到 3 張時間隔 250 ms，已送 3 張起間隔 1500 ms；兩種情況落在間隔內的
  請求都**到期補送**，不再丟（35 ms 成對請求的規則已拿掉）；同一幀只記一張。壅塞（L2 以上且 RTT ≥ 150 ms，100 ms 解除）時改用
  §P2 的提示間隔（L2 1500 ms、L3 最多 6 秒）。log：`[VIPLE-QLOG] IDR-DEFER f=… (… calm|burst|congested, gap … ms)`。VR 不走這裡。
- §VR-QP-ROOM（`vr_abr_fast.h`）：回收門檻固定 QP 6；停止回升平常 QP 10，剛塞過車 30 秒或接近塞車點時 QP 20；接近塞車點的界線
  夾在原始塞車點九成以內、有遲滯，150 秒沒再塞就失效，同一點重撞時有效期加倍（最多 600 秒）。「有餘裕」不看遠近。
- VR 補包量擋加碼：看 3 秒平均，比這條線路平常多 3 個百分點才擋；擋滿 25 秒碼率沒動、補包沒變少就放行（擋之前剛加過碼則 90 秒）。
  舊的 RTT 延遲降碼由快速控制器處理，單向延遲沒升高＝只有上行塞、不降。
- §VR-SHARPEN：周邊 0.3、注視點 0.6，依影像黑白位準計算，補幀那條路也有。

#### 等使用者決定（每項一行）

1. **計量線路（手機熱點）**：§VR-QP-ROOM 之後頻寬夠的線路都加到 QP 10，流量約之前的 2～3 倍。跟系統計量旗標（頭盔由 netmode 服務代讀）、
   只給手動開關、還是先不處理；計量時回到 QP 20／15 或再加硬上限；iPhone 熱點要不要「記住這個網路」——`temp/specs/2026-11-20/metered_signal.md`、`rate_unified.md` 第 1 期。
2. **VR 單一連線 75 Mbps 上限**（`stream.cpp` 的 `kVrSingleLinkCapKbps`；同樣寬的線路只因有沒有頭盔轉接器，上限差一倍）：改成「有證據才上調」的
   上限、維持固定 75，或照 `rate_unified.md` 2-a；要不要等計量一起上——`temp/specs/2026-11-20/vr_single_link_cap.md`。
3. **其餘遠近代理與碼率分期**：VR 起始碼率（快爬／記住上一場／不動）、封包大小改由 MTU 推導（取代 VPN → 1024／1184）、2D 的 FEC 從影像扣、
   第 4 期共用估計器、刪掉預設關的 `vr_abr_experimental`（11-13 那四組規則仍在程式裡、預設關，量測已推翻前提，不是現行碼率路徑）——`temp/specs/2026-11-20/rate_unified.md`。
4. **VPN 場次的 2D 補包**（現在經 VPN 不要求多連線 hub，所以沒有補包）：先做 P0＋P1 或 P0～P2、補失敗時 IDR 最多晚 80 ms 可否、在家用 tailnet
   位址連時影像改走區網、開 MP-QUIC 的 VPN 場次怎麼處理——`temp/specs/2026-11-20/vpn_flat_repair.md`。
5. **瘦身六項**（Aftermath、ORT／ncnn 改用到才下載、Android 壓縮存放、AppImage 的 CJK 字型、server 軟體編碼器、頭盔影片模式瀏覽器拆成選用）——
   `temp/specs/2026-11-20/slim_all_platforms.md` §10。
6. **host 不可切換模式時，自動 fps 要不要夾到 host 目前的更新率**——`temp/specs/2026-11-20/xr2d_bitrate_recompute.md`（第 3 期、決定事項第 4 點）。
7. **`vr_pcvr` 不是 enabled 時 `--steamvr-driver uninstall` 做不到**（disabled 沒有 admin pipe、stub 回 orchestrator not running；目前要先在 enabled 下
   執行再改設定，或用 `Install-VipleSteamVR.ps1 -Remove`）：要不要讓 disabled／stub 也能註銷；uninstall 從沒執行過，第一次在 host 上跑要使用者同意——
   `temp/specs/2026-11-20/review_1120_r3.json`（爭議項）。
8. **自動半速遇到 host 掉格**：目前只是不降（方案 A）；要不要做方案 B（重度持續時也降）、頭盔提示「主機忙碌」、第二期 `presentMissed` 欄位——
   `temp/specs/2026-11-20/vr_rate_auto_cause.md`。
9. **VR 畫質與耗電**：銳化要不要進設定頁（關／弱／中／強）、低電量自動降畫質（含「碼率沒有耗電回饋」的爭議項）、塞車後要不要自動退回省流量畫質、
   耗電門檻（建議小檔位比 Steam 多 0.5 W 以內）、第 3 期做不做——`temp/specs/2026-11-20/vr_quality_power.md`。
10. **熱點生命週期**：App 啟動時開的熱點有裝置連上後就開到 App 結束，要不要「沒有場次連續 N 分鐘就關」（S2）——`temp/specs/2026-11-20/hotspot_adaptive.md` §5.2、§8。
11. **無人回歸測試框架**：框架已做，11-22 跑過真場次。還要決定的是 host 自動播測試畫面與加負載的時段、Pixel 5 當第二台 client、頭盔能不能用 ifb、2D 對「只有上行慢」也降碼
    要不要改成分得出來——`temp/specs/2026-11-20/net_regression_harness.md`。

#### 待無人驗證（要 host 空閒；2.0.260 之後沒有被記成通過，行為已進後續版本，預期以現行程式為準）

開工前：VR 場次先跑 `bash scripts/vr/precheck_updates.sh`；頭盔沒戴才跑（`t2d.sh` 會自己擋）；在 host 開的程式（ffplay、負載程式）測完要在 host 上
確認真的結束；`scripts/net/host_throttle.sh` 跑完一定 `off`。server 證據看 host 的 `sunshine.log.1`＋`.0`。

1. **§P2 真的限速**（到目前只驗過「單純加延遲」）：`host_throttle.sh on <Mbps>` 壓到低於碼率，2D 用 REMNANT。看 `[VIPLE-ABR] cong level` 的升降、
   2.0.260 的 L3 門檻（壅塞前的抖動）是否 1～2 秒內介入、排空期間有沒有再追加降碼、`emergency-cut` 與 IDR 間隔；再用頭盔端延遲讓 RTT 停在
   100～150 ms 附近，看收斂速度。真實 Wi-Fi 場次另外數 L1 的行數（L1 太容易進的話要調）。
2. **§IDR-RETRY 與 §FRZ-WD-RTT**：頭盔端注入讓 RTT > 750 ms 的延遲，看 client 的 300／600／1200 ms 計時重試與 `[VIPLE-FREEZE]` 門檻放寬
   （§FRZ-WD-RTT 從沒觸發過）；RTT 樣本被擋住時（連丟 ping）維持最多 5 秒、ENet 失效時改用多連線或 QUIC 的 RTT。
3. **2D 碼率重算**：頭盔從 VR 介面點擊連線 1080p 的 host（2.0.259 看過 31000→20000→31000，2.0.260 又改了存回邏輯），看 client `[VIPLE-RES] final`；
   設定頁自動估計改看旗標後的行為；CLI 的 `--resolution`／`--fps`／`--bitrate` 不再存檔、只切 4:4:4 或補幀時存回的碼率跟著重算（跑前後比對設定檔）；
   「碼率看起來像預設值」改嚴格後，舊設定檔的行為。
4. **VR 無人場次**（`scripts/vr/hs_run.sh`，`HS_HOST_NO_DASH=1`＋`HS_HIDE_DASH=1`）：開場載入記到 `[VIPLE-VR-RATE] host is not producing frames`、
   不降半速；host 回應 IDR 重編上一張不算 host 沒出畫格。碼率看 `[VIPLE-VR-ABR-FAST] repair load`、`rtt-severe:`、10 秒行的 `repair=`／`rttSevere=`
   （補包擋加碼的 3 秒平均與 25／90 秒放行）。用 `host_throttle.sh` 短暫限速做出塞車：塞過之後的 §VR-QP-ROOM 界線、同一點重撞時有效期加倍；
   限在中等頻寬時 `quality-trim`／`quality-restore` 不在八成附近來回。目前只有靜止場景的結果（23 Mbps、QP 6、沒有擺盪）。
5. **VR 半速相關**：(a) host 真的掉格時不降半速——在 host 製造 GPU 負載，看 client `lateHost=`、host `VR-DRV timing 10s … missed=`，測完在 host
   確認負載程式已結束；(b) 網路真的不穩讓它降半速（限速）時，控制器上限＝設定碼率除以分頻、每刀都有效，升回全速從實際送出量逐步爬、不翻倍。
6. **熱點兩條時間軸與邊界**（client `[VIPLE-VR-HOTSPOT]`、host `sunshine.log` 的熱點行）：連得上的 host 約 8 秒加入、熱點保留；掃不到熱點的 host
   （開發機）第 23 秒關（2.0.260 加了請求世代號與看門狗只為送過熱點資訊的那一場續命）；host 沒有無線介面的靜態原因與下一場的 QUERY；
   回報遺失時退回 45 秒；連開兩場時上一輪的判定有沒有漏給新場次；新舊 client／server 混用；DISABLED 紀錄過期後重試；多台 host 的 App 啟動判斷；
   host 重啟網卡後才連上、介面晚回來時快速加入期延長（最多第 60 秒）與 §HOTSPOT-MISSING——這兩項要網卡閒置約一小時才走得到。每 2 秒重試只在這段快速加入窗，不是整場；host 回報連不上時 client 立刻關。
7. **§FLAT-REPAIR 的邊界**：RTT 超過門檻的連線應自動不用（頭盔端加延遲）、補傳額度用完（高丟包率）、host 分批送一幀時尾端誤報；Android 與
   CachyOS client 還沒跑過（Linux host 沒有這條路）。看 `[VIPLE-FLAT-REPAIR] first refusal`／`10s:`。
8. **兩台 2D client 同時連**：多場並存時壅塞提示應停用；`abr_signals.h` 的訊號是全域一份，順便看會不會混。
9. **頭盔鍵盤**：`--xr-dump-keyboard <png>`＋`--xr-test-keyboard "a{caps}ab{num}5+{close}"` 無人跑一次（Caps 與數字頁只在關鍵盤時清）；
    host 端 numpad 鍵碼的掃描碼對應沒讀過。
10. web 設定頁的「串流控制選單」開關、找不到頭盔時 `xrGetSystem` 的重試（只在頭盔上等）：沒實測。

#### 待配戴或使用者日常使用

- §IDR-FAST 的實際體感；單網卡的區網 2D 場次現在都改走多連線 hub，日常串流要留意有沒有異狀。
- §VR-SHARPEN：注視點的觀感（limited range 時中間調約少 5%）；碼率階梯對頭盔耗電（`vr_quality_power.md` 第 0 期，要拔線用電池電流量）。
- 頭盔鍵盤的版面與 Caps 的視覺提示。

#### 要等 release 或別台機器

- host 常駐圖示的更新摘要（下一次 release 才看得到）、Windows 通知的中文標題長度；Linux 更新的 polkit 對話框要在 Linux host 上實際走一次更新。
- QUIC `SO_RCVBUF`（2.0.260 已考慮 Linux 核心加倍）只確認建得過。
- Linux x64：2.0.252 的 AppImage 與 .deb 在 CachyOS 容器建得過，沒有裝起來跑過。

#### 還沒做（不需決定，未排）

- §P2 第 3 期：即時延遲下界、2D 用 FRAME_FEEDBACK、QUIC-only 的 RTT。
- 有 hub 時推測式丟幀回報被關掉（`RtpVideoQueue.c` 的 `!queue->multiLink`，要改 common-c；也是 `vpn_flat_repair.md` P0 的前置）。
- `abr_signals.h` 的 QP／碼率訊號是全域一份（多場並存會混）。
- Linux 更新 helper 信任呼叫端給的 sha、各步驟各自開檔（爭議項 1／2，判定影響很小，見 `review_1120.json`）。
- STUN 重量：探測 socket 綁在控制埠上會和串流搶埠，乾淨的做法是由控制埠的 ENet socket 自己送 STUN（要動 `stream.cpp`）。
- §HOTSPOT-ADAPT 設計 §5.2 的 S1／S4／S6／S7（S2 在上面決定事項）。
- §INPUT-STALL：`input-stall.log`、兩次堆疊與等待鏈還沒看到實際輸出（要等使用者平常使用時自然發生）；2 秒停頓來源未找到（嫌疑見 `small_items.md` A 節）。
- `scripts/benchmark/pace_run.sh`：`-autoexit -t` 對 lavfi 沒效（改用 `duration=`），SSH 的 `Stop-Process` 沒關掉 host 的 ffplay，收尾要驗證。

### 2026-11-19 凌晨～上午：第三輪審查、今晚驗證、§STREAM-MENU（已提交 v2.0.242；client 2.0.239／server 2.0.240）

**11-19 中午補：Neon 剩下 12 個單位審完（49 個全數完成），第三輪修正（client 2.0.241）**

- 沒驗到：`vrnetmode.h` 的目錄權限與狀態檔讀取（要「只用適配器」模式的場次）、放生路徑（要讓解碼器卡住）、H.264 SPS 改寫路徑。

**11-19 下午：第二、三輪留下的 88 項未處理全數查證，需設計的一併處理（client 2.0.242）**

- **待實機確認**：提權安裝的更新後重開是不是一般權限（下次真的更新時看）；mDNS 探索與 App 清單排序；解碼器卡住時的放生（要讓硬體解碼器卡住才走得到）。
- **待量測再決定**：等 `REFRESH_START` 期間每個新掉幀都立刻重送 LOSS（每幀兩份、重送計數不累加，500 ms 才退回 IDR）。改成只擴大範圍、照 2×RTT+20 ms 重送會把退回 IDR 提前到約 3 個重送間隔，要用丟包場次比較。
處置逐項記在本機 `temp/review_1119/TRIAGE.md`，各批的判定表在 `temp/review_1119/fix/<批>.md`，報告在 `reports/`。
- **已修（要配戴或實機確認的行為改變）**：
  - 自動半速（`xrrateauto.h`）：視窗切換時進行中的斷流沒算、切換後 4 秒穩定期的重複被算進判斷、試升失敗的退避沒加倍。**要在不穩的網路上看升降。**
  - PCVR 送出前重建 projection（relatch／補幀防護）時眼睛位置、注視點 quad 沒跟著重算（`xrcontext.cpp`）。穩態 `mismatch=0` 走不到。11-19 晚配戴：頭部平移時注視點與周邊沒有錯開（該場整場 `mismatch=0`，重建路徑仍沒走到）。
  - 控制串流（`ControlStream.c`）：VR API 閘門改到 `startControlStream` 成功才開；停止時在鎖內銷毀連線；恢復狀態機不再重送已被涵蓋的 LOSS；重連目標位址的切換條件。無人場次開場與穩態正常；**拔線、換網卡的情境沒重測**（11-18 那三台的測試要再跑一次）。
  - client 主機管理（`computermanager.cpp`／`nvcomputer.cpp`）：已配對主機只採用釘選憑證的 HTTPS；憑證不符只換下一個位址、不降級配對；serverinfo 的位址只收單播 IP 字面值；喚醒只對使用者自己填的位址做 DNS。**手動加入「uuid 相同但憑證換了」的主機會失敗，要先重新配對或刪掉再加。**
  - Linux／macOS 單一實例鎖改放 `$XDG_RUNTIME_DIR`，開不到鎖檔會直接結束（原本靜默跳過）；log 檔改用 `O_NOFOLLOW` 開（`main.cpp`）。**Linux x64 client 還沒實際啟動過這一版。**
  - 頭盔安裝腳本：`--no-steam` 會留到自動更新、熱點名稱以位元組計長、`--hidden` 要是獨立欄位、netmode 狀態檔跳脫控制字元、交還家用 Wi-Fi 後 20 秒內每圈查網卡。**新腳本還沒裝到頭盔上跑。**
  - Android：配對流程（連點、等 PIN 時的輪詢、主機被移除）、解碼器輸入長度檢查、更新下載的轉址。Pixel 5 上 2.0.237 可連線；之後的版本沒重測。
- **新發現、沒處理**：
  - 半速＋補幀的無人場次每 10 秒有 0～10 次 `mismatch`（補幀防護有處理到，但仍計入）；11-15 的 2.0.202 紀錄是 0。用今晚修改前的建置重跑也有，**不是今晚造成的**，是 2.0.203～2.0.234 之間的變化或無人場次的條件，待查。
  - `§CTRL-REGAIN` 只在強制綁網卡的重連後才會啟動（`ctrlLocalValid = forceBind`）。審查建議改成一律啟動，但路由沒指回原網卡時會每 15 秒重連一次，沒採用；要改得先讓移回去的那次重連強制綁原網卡。重連後重設計時這點核對後不成立（`ControlStream.c` 已重設）。
  - NVENC 改幀率的路徑（被動補幀調整才會走）、Steam Controller 停用重試（要實體手把）、§VR-EDGE-HOLD、跨磁碟區移動與外接儲存，今晚驗不到。
- **需設計（成立、沒動）**，細節在各批 `fix/*.md` 的「需設計的項目」：`vrApiReady` 與刪 mutex 之間的窗口（要改 `Platform.c` 的計數或加 in-flight 計數）；追蹤走 ENet 時每筆配置＋持鎖；控制通道沒有重放視窗；`sendC2S` 整段持鎖；xrvideo 繪製失敗仍 release；relay proxy 的 XML 沒有憑證驗證、`relaylookup.cpp` 不驗憑證；刪除主機時不等其他任務；`relayPsk` 明文存在設定裡；定位失敗時沿用上一筆頭位。提權腳本落地與 rikey 寫進 log 這兩項核對後不成立（`updater.cpp` 的 `-EncodedCommand`、`main.cpp` 的 log 出口已遮）。
- **§STREAM-MENU（新功能，server）**：2D 串流期間，遠端點開始選單的電源圖示、或在桌面按 Alt+F4，不出現 Windows 的電源選單，改顯示 host 畫的「串流控制」選單（中斷串流、結束 App 並中斷、鎖定、睡眠、關機、重新啟動、取消）。設定 `stream_menu`（預設開）。另有每 300 ms 的保險，看到「關閉 Windows」對話框就取消它。
  **還沒測**：鎖定、睡眠、關機、重新啟動、保險那條（本機叫出對話框）、選單的鍵盤操作、英文介面。Ctrl+Alt+Del 畫面不處理（安全桌面）。
- **頭盔電源鍵（另一件事，還沒做）**：頭盔上 `steamos-powerbuttond` 讀 `/dev/input/event0`，一般使用者可以 `EVIOCGRAB` 獨占（實測成功）、Flatpak 有 `devices=all`，所以串流期間把頭盔電源鍵長按換成串流選單是做得到的；短按要不要保留睡眠、怎麼把按鍵還給 Steam 還沒定。

### 2026-11-18 晚：§REVIEW-1111 的 19 項「需設計」實作（client 2.0.229／server 2.0.230，已提交 v2.0.234）
逐項結果在 `temp/grok_review_1111/FIXLOG.md` 最後一節（已修 16、不修 3）。還沒驗到、要補的：
- **實體 Steam Controller（CachyOS 接手把、裝新版 client）**：短按不被 keepalive 蓋掉、feature 握手成對、
  場次結束後 host log 有沒有 `disabled on retry N`（§SC-HID-GATE 停用被拒絕的背景重試；失敗時會印 CONFIGRET）。
- **影片模式播 host 分享的檔案**（憑證只給已配對電腦）：從媒體庫播一支 host 分享的檔案；瀏覽器把來源指到別的主機時
  log 要有 `not presenting the client certificate`。
- **頭盔無人 VR 場次＋第二條連線熱插拔**（`pendMutex`）。
- **桌面改幀率**（NVENC `reconfigure_framerate`＋擷取節拍）：要 client 補幀判定吃緊才會送，無人狀態沒觸發到；
  看 host log `[VIPLE-FPS] NVENC frame rate updated` 與 `Capture frame pacing updated`。

### 2026-11-18 下午：遠端 2D 糊清循環＋PyroWave 提示（host／client 2.0.226～227，已提交 v2.0.234）
§Q-STALE-DGLEN（經 VPN 的 2D 串流每 14 秒糊清一輪）已修並經使用者確認。剩下：
- PyroWave 碼率過低的提示（`[VIPLE-PYROWAVE] bitrate … is below …`）用的建議值 `getPyroWaveRecommendedBitrate()`
  （1080p60≈60 Mbps、4K60≈235 Mbps）**沒有用畫質量測驗過**。
- 經 WARP 時剩下的降碼率（16 分鐘 31 次 cut、stale 共 1681）都伴隨真的丟包（`lostB` 382 KB），大約每 30～40 秒在 17 Mbps
  附近發生一次——像是 WARP 路徑的上限，還沒細查。
- **§QUIT-HANG（client 2.0.227）**：退出串流後按「結束遊戲」卡在「結束 Desktop...」。串流結束時已經送過 `/cancel`，
  清單還顯示執行中的那幾秒按下去，`PendingQuitTask` 看到 `currentGameId==0` 就什麼都不做，而完成通知只在狀態有變時才發。
  改成工作自己通知完成（`[VIPLE-QUIT] nothing is running …`）。**修正後沒有實際重現驗過**（要在 UI 上搶那幾秒）。
- **還沒處理**：client 把自己送出的 ACK 封包算成「send loss 30～60%」（`§Q-LOSS-RXCHECK` 有擋住換路，但浮層上的丟包率是假的）。靜止桌面只送 36～46 fps 已由 §ENC-PACE（v2.0.311，`bd3113b2`）修掉。

### 2026-11-18 VR 遊戲可用性（host 2.0.224／client 2.0.225，已提交 v2.0.234）
做法是開發機當模擬頭盔
（`--vr-emulate`），頭與手把由新的 dev 參數 `--vr-puppet <檔案>` 控制（格式在 `moonlight-qt/app/streaming/vr/vrsynthetic.h`），
從 client 視窗截圖判斷——**沒有人戴著玩過**，下面「通過」只代表啟動、畫面、追蹤與選單輸入都對。

**這一輪修掉的（§SC-HID-GATE、§VR-PADMODE 誤判、§VR-FOCUS 擴充，都在 host）裡還沒驗的與限制**
- **§SC-HID-GATE**（service 啟動就把虛擬 Steam Controller 停用，這一場的 client 送來實體手把的 feature 回應或 input report 才啟用，
  場次結束再停用）。**待驗（重要）**：用真的 Steam Controller（醒著、睡著各一次）串流一場，確認 Steam 仍然認得手把、按鍵與震動正常——
  開發機的接收器上沒有連著的手把，這條路徑完全沒有實測。
- **§VR-PADMODE**（商店沒有分類 52 時再看 `<Steam>\config\openxr\steam.app.<id>_<手把類型>_N_binding.json` 有沒有）：
  限制——遊戲第一次執行、檔案還沒產生的那一場仍會判成手把模式。

**19 款的結果**
| 遊戲 | 結果 |
|---|---|
| Assetto Corsa Competizione、GRIP | 通過：VR 主選單顯示、自動切 Xbox 手把模式（手把按鍵這次沒有逐一驗） |
| Moss、Dance Dash、Toy Trains | 部分：啟動、追蹤、按鍵都對，但開場的手勢（翻書／踩按鈕／拉燈繩）用模擬手把沒做出來，**要配戴確認** |
| Tilt Brush | 不能用，和串流無關：遊戲啟動時呼叫 `wmic.exe`，見下 |
| CarX Drift Racing Online | 要在遊戲裡手動開 VR 模式，見下 |
| Assetto Corsa | 未解：見下 |

**還沒解的**
- **host 的 SteamVR 主控台**：11-18 中午依使用者決定改回啟用（`steamvr.vrsettings` 拿掉 `dashboard.enableDashboard=false` 與
  `arcadeMode=true`，備份 `steamvr.vrsettings.bak-1118-dash-reenable`）。無人場次開場時它是開著的（疊在遊戲前面）；
  **配戴時開場會不會自己關、對延遲有沒有影響還沒有人看過**。
- **CarX**：`-steamxr`（`steam://launch/635260/VR`）只是讓它連上 SteamVR，VR 畫面要在遊戲裡「設定 → 繪圖 → VR 模式」打開才開始
  （打開後場景程式立刻出現、選單變成 VR 裡的一塊虛擬螢幕、自動切 Xbox 手把模式）。**這個設定不會保留**：正常結束再開還是平面，
  每次都要在 host 桌面（或 SteamVR 主控台的桌面檢視）手動開一次；要不要由 server 代為處理還沒決定。
  另外 CarX 收到關閉要求 10 秒內關不完，`[VIPLE-STEAM-QUIT]` 會強制結束它。
- **Assetto Corsa**（`steam://launch/244210/VR`）：Steam 把它的 2D 啟動器當成非 VR 程式，啟動前在 SteamVR 主控台跳一次性的
  「VR 劇院螢幕」說明等人按確定（11-18 用 Steam 的除錯介面代按了，之後不會再出現）；啟動器起來了，但頭盔裡的劇院螢幕整片綠色
  （Steam 的桌面串流沒有畫面），沒辦法操作啟動器。要查：綠色是不是和我們的擷取或編碼衝突；主控台改回啟用之後有沒有重試過待核對。
  AC 要先過 2D 啟動器、進賽道（acs.exe）才是 VR 場景程式，手把模式在那之後才會開。
- **Tilt Brush／WMIC**：用 SYSTEM 身分的排程工作跑 DISM 裝好了（`WMIC~~~~` Installed；SSH 下 `Add-WindowsCapability` 回 Access is denied），
  但 `System32\wbem\WMIC.exe` 還沒出現（有待處理的檔案搬移），Tilt Brush 仍然失敗；host 下次重新啟動後再驗。
- 這一輪的 dev 工具：`temp/vrgames/vg.sh`（start／set／click／shot／stop）、`sweep.py`、`clicksweep.py`；每款的截圖與紀錄在
  `temp/vrgames/out/`、`temp/vrgames/results.md`（本機，不入 git）。

### VR 手把相容性（§VR-PADMODE、§VR-SKELETON，2.0.68）
- **§VR-PADMODE**：不使用 VR 手把的遊戲（商店沒有 Tracked Controller Support）自動插虛擬 Xbox 360 手把；ACC、GRIP 用模擬頭盔
  端到端驗過（XInput 對照、手動長按切換、結束移除）。**待驗**：配戴實玩 ACC／GRIP 的操控手感；頭盔 dev 版的切換提示圖層（還沒人看過）。
- **§VR-SKELETON**：driver 補手部骨架（由扳機、握把、拇指觸碰推彎曲程度）；ACC 的 `invalid device path for skeleton output` 已消失。
  **待驗**：配戴時遊戲裡的手指動作（Alyx、Moss 這類會顯示手的遊戲）。
- **§VR-WHEEL（2.0.72，v2.0.75 已提交）**：手把模式時兩支手把像握方向盤一樣轉＝左搖桿 X；設定頁開關＋轉向角度（180／270／360／540／900°），
  串流中兩支搖桿同時按住 1.5 秒切換（結果寫回設定）。開關與角度放在 0x5506 左手輸入的保留位元組，舊版兩端忽略。host 單元測試 14 項過；
  **待驗**：配戴 ACC／GRIP 試手感、快捷鍵提示、轉超過 90 度與轉身時的穩定度。

### §AUTO-UPDATE 各平台自動更新（2.0.73，v2.0.75 已提交；預設自動安裝）
- **待驗**：2.0.122 是第一個帶自動更新的正式版，要等它之後的下一次發佈才驗得到實際的下載＋驗證＋安裝（四個平台各一次）；Android 第一次的「安裝未知應用程式」授權流程；
  頭盔的 `auto-update.sh` 還沒在頭盔上跑過。

### §LAT 延遲與體驗改善路線（2026-11-05 定案，依序做、做完一項更新一項）
現況（10-07 頭盔，未逐段量）：延遲 41～45 ms ≈ 主機 SteamVR 管線約 2 格 14～16＋擷取編碼 3＋網路 2＋解碼 3＋延後挑影像 3～4＋頭盔合成到顯示約 1.3 格 9～11。
最大兩塊是兩端 SteamVR 的管線；換語言（C、組合語言）不會改善（等待時間不是 CPU 指令，編解碼在硬體）。
3b. **ABR 塞車反應太慢（11-05 從 LAT10 發現）**：模擬頭盔 75 Mbps 時送 84.8／收 58.6 Mbps（收到的少三成＝在排隊），單向延遲 p95 83 ms、max 172 ms，ABR 要等 owd 趨勢累積到 overuse（約 10 s）才降。改法：收／送速率比連續低於門檻就直接降（不等趨勢），並檢查開場直接用上限 75 Mbps 起跳是否合理。**狀態：已加規則、待頭盔驗（host 2.0.81）**——`vr_abr_fast.h` 的 on_rates：送 ≥ 收 × 1.15 連續 2 次（約 1 s）就降（rate-shortfall+delay，降幅照收／送比），單元測試 27 項過（新增兩項）。模擬頭盔 90 s 這條規則沒觸發：塞車時是 owd-trend 先降；而且收送速率只在處理收包報告時更新，**整段卡住時報告也送不過來，速率停在舊值**——下一步補「超過 N ms 收不到收包報告＝塞住」直接降。開發機這條 Wi-Fi 本身會整段卡 1.7 s，不能拿來判斷效果。
4. **A2 主機畫面節拍對齊頭盔顯示＋A4 依實測動態調整延後挑影像**。**狀態：調查完（11-05），全部要頭盔驗**——`--vr-emulate` 不跑 OpenXR 迴圈、不送 LATCH，模擬頭盔量不到。候選（依序）：① 延後挑影像依顯示週期比例縮放（144 Hz 一格 6.94 ms，固定延後佔比太大）；② 依實測 GPU 完成時間（tail max、heldMiss）在 3～6 ms 間動態調。死路（不要重做）：host 目標餘裕 40%（撞頭盔合成器 GPU 忙碌段，重複幀 3.39%）、依晚到比例自動調餘裕（底噪讓積分器一路推到上限）、延後挑影像 > 6.5 ms（`kLatchSpanMaxUs`，7 ms 時 runtime 重投影 71 格）。調查報告：`temp/lat_a2/survey_out.md`。
5. **A5 送深度圖層讓頭盔做位置修正＋D1 依實測延遲與頭部動作調整預測量**。**狀態：未開始**
6. **A1 分片編碼與傳輸、A3 研究讓 SteamVR 少排一格**。**狀態：未開始**
其他候選（排在後面、依量測決定）：B3 AV1（**2026-12-02 已支援：頭盔 0.5.11 起 iris 有 AV1 stateful 硬解，見 §VR-AV1；剩實機對照**）、B4 影像封包 Wi-Fi 優先權、B5 批次收送（USO／RIO、sendmmsg）、
E1 頭盔效能等級（注意電池保護斷電）、E2 熱路徑即時優先權、E3 熱路徑去鎖去配置。

### §LAT-2D 2D 串流延遲與體驗（Windows／Linux／Android 用戶端，2026-11-05 使用者：不是只有頭盔）
VR 的 [VIPLE-VR-LAT10] 與 §ABR-SHORTFALL 只在 VR session 生效；2D 走另一套 ABR（AIMD）與另一條呈現路徑。依序：
2. **2D ABR 塞車反應**：限速工具（`scripts/net/host_throttle.sh`、`scripts/net/ab_2d_throttle.sh`）與三項修正（延遲趨勢與絕對門檻任一成立、`abr_cut_idr` 預設 disabled、延遲回到基線時加快回升）已做（host 2.0.85）；Android 對照 11-12 跑過（`temp/lat_2d/ab_and_1112/`）。**待看**：host 處理時間有幾個 10 s 從 3.9 跳 7.9 ms（與這些修改無關）；Linux client 與 Tailscale 遠端路徑也要跑同一組。
3. **呈現路徑排隊**：Windows（D3D11 flip model、waitable swapchain、V-Sync 關時的節拍）、Linux（Vulkan／EGL present mode）、Android（MediaCodec 低延遲旗標 KEY_LOW_LATENCY 與廠商選項、Surface 直出、Choreographer 節拍）。**狀態：部分查明（11-05）**——Windows 已是 flip model＋最大排隊 1 格＋waitable＋允許撕裂，用戶端解碼＋排隊＋算圖合計約 2.4 ms；Android 預設「最低延遲」直接 release、排隊 1.1 ms。剩下：Exynos 的低延遲鍵只套 H.264（要擴到 HEVC／AV1，沒有 Exynos 手機可驗）、Choreographer 執行緒優先權（只影響「平衡」模式）。設定頁應註明補幀會多約 13 ms 延遲。
4. **解碼端**：各平台硬體解碼的輸出延遲（Android 解碼器常多緩衝 1～2 張）、零複製。**狀態：未開始**
5. **輸入延遲**：相對滑鼠完成（2.0.89；client `--input-test`、host `[VIPLE-INPUT10]`、累計位移封包 `SS_MOUSE_MOVE_REL_CUM_MAGIC 0x5500000A`，host 宣告 `<VipleStreamInput>1` 才用）。剩下：按鍵／鍵盤／手把按鈕仍是可靠傳送（漏一個按下或放開會錯，要另外設計）；Android client 用同一份 common-c，重建就會用新封包（還沒在手機上驗）。

### 2026-11-15～16 回到家：區網位址與熱點自動啟閉（2.0.205～2.0.219，已提交）

- **頭盔熱點＋host 無線網卡的區網雙路徑（v2.0.209，11-17 配戴五場確認；§FRAME-HOTSPOT-AUTO／EARLY、§VR-HOTSPOT-YIELD、§VR-HOTSPOT-PROFILE）**：
  host 的熱點設定檔名稱要與熱點名稱相同（手動）。名稱對不上時，host 的 Steam 會當成錯的設定檔而切斷，甚至整個停止連線。
  配戴的其中一場家用 Wi-Fi 那條斷了約 70 秒，原因沒查到（頭盔、host、路由器都沒有紀錄）。查法：host 的 Steam 紀錄
  `logs/remote_connections.txt`、無線事件紀錄 `Microsoft-Windows-WLAN-AutoConfig/Operational`（約 12 分鐘就被洗掉）。
  **沒實測**：Steam 沒在連時 server 自己連上的那條（只用 netsh 手動驗過 Steam 會接受）；換另一台 host 的路徑；熱點本來就開著但
  沒有裝置連上的區網場次仍然不動。不要用關 host 的 `WifiAPEnabled` 當解法（Steam 反而會切斷我們的連線）。
- **§FLAT-ML 補洞（2.0.219）**：要求多連線的判斷原本沒有排除「經 VPN」。頭盔有熱點憑證，經由剛好用私有網段的 VPN
  （自架 WireGuard 的 10.x）連回來時會誤要求多連線，那一場只有一條連線又不走 QUIC。現在路徑是 VPN 就不要求
  （log：`flat (2D) session: the host is reached through a VPN - multi-link not requested`）。**沒有實機驗**（手邊沒有這種 VPN）。
- **§FLAT-ML 2D 區網多路徑（host／client 2.0.218，11-18 無人驗過三台）**：平面場次在區網、雙方新版、這台有第二條路時不走 QUIC，
  改用和 VR 相同的多連線 hub。
  **限制／沒驗**：只有 Windows host 宣告（Linux host 的 hub 沒跑過）；新 client 對舊 host 只用「host 關掉 vr_multilink」代替驗過；
  控制連線換路的約 1.2 秒內輸入會斷；CachyOS 那台螢幕關著時解碼佇列會滿（每 7 秒要一次 IDR，
  單一路徑也一樣，和多連線無關）；沒有配戴實際玩。

### 2026-11-13～15 外地經 VPN 這一輪（2.0.176～2.0.204）待驗與待做

**待配戴確認**
- **球的軌跡、拋球、手把與畫面同步（§VR-CTRL-PREDICT 2.0.201、§VR-EDGE-HOLD `vr_edge_hold_ms` 預設 12）**。
  無人量測用 host 端 `vr_probe --mode swing|toss`（真頭盔＋合成揮拍與拋球）。
  11-15 配戴（host 2.0.202）：「球拍判斷更跟手」。**還沒回報的**：拋球、揮拍反彈的手感；拿球的手按著扳機時會比畫面晚一段，
  放開後約 0.3 秒回到同步。
  **還沒驗的**：4 只有單元測試與一場線路極差的無人場次；`--vr-synthetic-uplink-gap <週期>:<空窗>` 可以固定重現
  「放開訊號晚到」（`temp/linetest/probe_run.sh toss …`）。真的控制器（速度有雜訊）下加速度修正的表現只能靠配戴判斷——
  覺得拍子抖就設 `vr_ctrl_extrap_ms = unlimited`（SteamVR 自己外插）或數值（固定上限）。放開訊號晚超過約 75 ms 的救不回來。
- **§VR-REPAIR-WAN 外地補包（2.0.202；`vr_multilink_repair_far`，連線功能位元 0x20，只在原本規則不補的路徑上生效）**。
  11-15 配戴（補包開著的 34 個半速視窗）：丟幀→刷新波 1.1 次／10 秒、MTP p95 110 ms，「注視點範圍內無可挑剔」。
  **還沒做的配套**（審查報告
  `temp/perf_review_1113/repair_wan_*.md`）：補包放行那一批的排隊時間被 host 當成解碼時間（全速時可能擋碼率回升）、
  補包吃掉 LOSS 之後 FEC 少了往上調的訊號、連續幾幀都缺時逐幀各等一輪、整場都開著補包（不是 30 秒一段）時的長測。
- 攤開送（§VR-PACE-AUTO）多出來的延遲值不值得：同場對照 72 fps 多 7～9 ms、144 fps 多 3.6 ms，換到丟包事件少四到六成。
- `coast`：上行有空檔時頭與拍子不往回跳（只在上行超過 25 ms 沒有新樣本時才有差別）。
- 注視點分塊的邊緣（A25、A39 改過那一趟 shader，數學上每通道最多差 1／255）。

**待做**
- **§FRAME-HOTSPOT-PAUSE 待配戴確認**（已實作）：經 VPN 的場次，頭盔的串流轉接器熱點開著而上面沒有任何裝置時，串流開始自動暫停、
  結束還原（和 Steam 設定頁的開關同一個控制通道；使用者自己關掉的不碰）。熱點開著時每約 30 秒搶走無線電 3～16 秒；11-14 手動關掉的
  對照：週期消失、整場全速、碼率目標 2～4 → 9 Mbps。要確認：在外面開著熱點直接串流的體感、回家後 Steam 內建串流照常連得上熱點、
  串流行程被強制結束之後熱點有被補回來。
- **§M.2-SELF 接管提示寫的是自己的名字（已修，2.0.192）**：待使用者在筆電上確認——用熱鍵離開串流（session 留在 host）再進來，
  不應再跳「<自己> 正在使用這台電腦，接管會使其斷線」（`/serverinfo` 在憑證對得上擁有者時回 `SessionOwnedByCaller=1`）。
- **弱訊號鏈路停擺時的送出量**：全速 144 fps 時碼率目標降到 2 Mbps 下限，線上仍約 5.5 Mbps（每張至少兩個補滿的資料封包＋FEC）。
  鏈路只剩幾 Mbps 時這個底本身就塞得住。11-14 晚上同一場的對照（目標都在下限附近）：144 fps 線上 6～20 Mbps、整幀收不到 2.1～6.1%；
  降到半速之後線上 3.5～3.7 Mbps、0.3～3.9%（平均 1.6%）——約每 1～3 秒一次，就是使用者說的「定一下、伴隨破圖」。
  可以試的方向：小張的影像用比較小的封包（線上的量跟著目標走）、外地也開補包（§VR-REPAIR-WAN，連同配套）、半速時刷新波照時間而不是照張數。
- **開場碼率**：經 VPN 時也從 75 Mbps 起步，弱線路頭 10 秒丟包 13～41%、20 秒內被砍到 4 Mbps 上下。要有依線路的起點。
- 攤開送自動切換的那一刻，幀到齊的時刻移大半個幀週期，頭盔的顯示相位要十幾秒才追上：切換時給 latch 一個前饋。
- 頭盔的錯誤回報入口：client 在頭盔上當掉時只有 systemd 的 core，沒有任何提示（11-14 的 §XR-FEATCHAIN 是靠無人場次才發現）。

### §PERF-R2 第二輪效率審查（2026-11-13～14；A 節 49 項已改並建置，逐項驗證大多還沒做）

審查彙整在本機 `temp/perf_review_1113/r2_00_summary.md`（A 節＝不需實機就能改的 49 項、B 節＝要實機量測或配戴才能決定的 32 項）；
修正總表在同目錄的 `r2fix_00_summary.md`（每一項的狀態、動到的檔、預設行為有沒有變、驗證方式、殘留風險），各組的完整報告是 `r2fix_*.md`。

**建置狀態（2026-11-14）**
- macOS 的 server 沒有建置機，改到的共用檔先靠 Linux 那一次把關。

**待驗（細節與預期的 log 在總表每一列）**
- **上頭盔之前先在開發機做**：A25（注視點分塊邊緣漸層的色彩換算）與 A39（分塊取樣座標改由頂點屬性內插）改的是 PCVR 預設每格都跑的那一趟。模擬頭盔、注視點「小」，`--xr-dump-frame` 改前改後比整張：亮度相同、每通道差 ≤1／255、上排逐位元相同；client log 要有 `tiles: sampling positions come from vertex attributes`。萬一畫面上下顛倒或兩排對調，把 `xrvideo.h` 的 `m_TilesVaFailed` 初值改成 true 就整個關掉 A39。
- **開發機＋host，開場與閒置**：A4（nvprefs 改背景，開場約 −0.4 秒）、A8（開場第一個 IDR 請求不再被冷卻壓掉）、A18（VR 編碼器探測快取，要同形狀連跑 3 場才看得到 hit）、A30（PRECHECK 沿用預先探測）、A9／A41（閒置時編排器與 bridge 的喚醒次數）、A7（開場降碼真的進編碼器，看 10 秒行的 `enc=`）、A19（RTSP 每場 5 個請求）、A5＋A44（`[VIPLE-STARTUP]` 各行、`decoder props src=probe`）。
- **開發機＋host，log 量**：A1（SC-HID）、A2（網卡列舉）、A12（/serverinfo 與輪詢的每請求行）、A13（送出失敗洪水）、A14（log 輪替：`.1`／`.0`、icacls、服務模式的 svc log）、A15（ABR 每步一行）、A28（client log：`rikey=REDACTED`、上限只出一行）、A32（逐筆丟失行限流）。
- **開發機＋host，行為**：A3（2D FEC 回降，clumsy 打丟包）、A27（結束自訂 app 的等待）、A29（疑難排解頁只抓 4 MB、Copy Logs；Safari 也要點一次）、A42（UPnP 退避）、A26（主機輪詢每 3 秒只剩 47984）、A10（封面與右鍵選單的七個開啟點，平面視窗與 `--vr-shell noxr` 各一次）、A21＋A31（`--vr-shell noxr` 啟動與設定頁、ViGEm 虛擬手把導覽）。
- **頭盔無人場次**：A6（過場頁不跑轉場之後 XR 交接正常）、A33（`[VIPLE-VR-VIEWS]`、`[VIPLE-VR-RATE] request`、`[VIPLE-VR-BUFFER] 10s` 三種行都還在、沒有 `[VIPLE-VR-LOGASYNC] dropped`、`latch2end` 沒變差）、A31（子行程的 `Loaded N` 行數）、A45（`instance attempts` 裡 1.1 被拒那次的毫秒數；超過約 20 ms 才值得記住可用版本）、A46（兩條連線、沒有故障時 `dup10s` 的 `uniq`／`solo` 接近 0）、A21（VR 模式與桌面模式各開一次設定頁）、A11（影片模式的 EAC 片）、A36／A38（非預設路徑：`vr_fovea_tiles=disabled`、半速＋補幀）。
- **遠端（Tailscale）**：A22（影像封包 1184：同碼率下包數少約一成、沒有新增掉包；先確認 host 端的 Tailscale MTU 是預設值）、A34（開場就在中繼時兩端第一輪就 restun＋ping）、A35（DERP 中繼且單連線時姿態上行降到 1 倍，`relay thinning on／off`）、A40（client 用 fd7a: 位址連線時不 boost MTU；「fd7a: 上大包會黑洞」這個前提還沒有實機證實）、A47（FEC 升高期間的 `VR episode` 行）、A48（單連線的 `[VIPLE-VR-FECGAP]`）。
- **Linux 桌面（CachyOS、Ubuntu）**：A16（zh_TW 介面中文正常、log 是 `CJK font found on the system`）、A24（AppImage＋`QT_QPA_PLATFORM=offscreen`＋軟解，啟動警告不再多等 3.5 秒）、A14 的鎖檔（同時跑兩個 server 行程時第二個不輪替）。
- **Android 手機**：A17（冷啟動沒有 `VIPLE-VK-PROBE`、開 Vulkan 補幀時仍有）、A20（靜置 60 秒每台主機只有一次 `[VIPLE-PCLIST] shortcut confirmed`、沒有 `saved`；`dumpsys shortcut` 三種情況）、A37（GLES 與 Vulkan 補幀三個品質等級都編得過）、A22 的 Android 那一半（要手機＋Tailscale）。

**做了一半、刻意延後或要人決定的**
- A21 的另一半：設定頁 VR 區包進 `Loader { active: VrLauncher.available }` 沒做（會動到頭盔上那一頁的焦點邏輯，要能實際操作才做），建議和「2D 專用區塊包進 Loader」同一輪。
- A10 延後的三件：佔位圖判斷搬到 C++ 之後再設 `sourceSize`、封面快取改存原始位元組、XrShell 自己的 incubation controller。
- 能建置、能跑一場之後再考慮的選做：A8「前 8 幀剛回應過請求就不送 §K.14 重送」、A18「VR 擷取用啟動時存的 adapter LUID」（服務重開後第 1、2 場也能命中快取）、A9 改用 `NtQuerySystemInformation`、A13 的 macOS、A14 的時間戳與 formatter 快取、A45「行程內記住可用的 OpenXR API 版本」。
- A22＋A40：MP-QUIC 場次經 Tailscale 仍用 1024 B 影像封包；A40 只處理了 IPv6 路徑，放寬到 1168 之前要先確認 IPv4 Tailscale 路徑的實際行為。
- A32：`RtpvLossLogDropped()` 的原型現在在兩個 `.c` 各寫一份，要搬進 `Limelight-internal.h`；`tests/vr_repair_sim/sim.c` 可能缺 `VrFlags` 與 mutex 的替身而連結不過（v2.0.59 起的既有狀況，沒有建過、不確定）。
- 本機腳本要跟著改：抓 host log 的腳本（`scripts/vr/watch_host_sessions.sh`）連 `sunshine.log.1`、`.0` 一起抓；`scripts/diag/viple_display_probe.ps1` 的 `-LogTail` 加大；`scripts/benchmark/results/round-m0-game-20260923/tools/analyze_round.py` 靠行數算丟失與送出失敗的地方要改讀彙總行。
- 要人決定：VR 介面啟動時的「未對應手把」對話框要不要留（現在保留）；UPnP「找到過閘道之後就不退避」這個多加的保守條件要不要留；疑難排解頁的省略提示要不要寫成完整句子（要加翻譯 key）；舊 client 才會走的 `IDX_LOSS_STATS` 要不要併進 2D FEC 的共用規則。

**B 節：要實機量測或配戴才能決定的（編號與做法見 `temp/perf_review_1113/r2_00_summary.md` 的 B 節；前置的量測都已在 A 節上線）**
- B26　自動半速把掉幀當成晚到：RTT ≥22 ms 的單連線場次都降到半速、升不回來。要在同一條遠端線路 A/B。
- B27　遠端單連線補包的 RTT 門檻（把約 160 ms 破圖換成約 40～50 ms 凍結）。前置 B26。
- B25　refresh wave 長度改依時間算（半速時每波少約 55 ms 破圖）。前置 B26。
- B24　中繼（DERP）開場的碼率上限，少掉開場最糟的 8～12 秒。和 B21 連動。
- B10　VR FEC 升到 40% 後依實效提早回降。前置量測 A47（`VR episode`、`elevatedUse`／`nearMiss`）。
- B28　parity 延後送（§VR-FEC-SPREAD）。前置量測 A48（`[VIPLE-VR-FECGAP]`）；只有缺口延伸進 parity 區佔多數才做。
- B1　注視點 QP 差分圖在位元流裡看不到效果、ABR 看到的 QP 卻照扣（以為 14、實際約 27）。兩種修法都會大幅改變碼率與畫質，要使用者決定並配戴。影響 B3、B4。
- B4　quality-trim 被單一樣本雜訊重設（平台期停在 QP≈14 收不下來）。前置 B1。
- B3　VR 編碼加 QP 下限 12（只省開場與載入）。前置 B1。
- B5　週期性 intra refresh 安全網 2 秒對 5 秒 A/B（不改程式，先做 B4）。
- B2　XR bring-up 每次約 2.1 秒來自 Steam app 身分（拿掉三個環境變數後 0.19 秒）；要配戴確認 SteamVR 的 per-app 設定、儀表板、輸入綁定沒變。前置量測 A45。
- B13　XR bring-up 與解碼器探測、音訊測試並行（/launch 早約 0.3～0.45 秒）。前置量測 A44。
- B15　無頭 XR 在 drSetup 就建解碼器（影像是關鍵路徑時每場 −0.27～0.4 秒）。前置量測 A44；效益和 B14 不可相加。
- B14　LiStartConnection 之後的串行雜項（Wi-Fi 掃描擋板、麥克風、播放裝置；約 0.1～0.2 秒）。前置量測 A44。
- B16　探測到真解碼器之間的負面快取（頭盔省 10～40 ms）。
- B19　2D 靜止畫面不再以完整幀率重編（靜止時 NVENC 約 49 次／秒降到約 10 次）。要驗 client 補幀與畫質收斂；粗略 A/B 可先把 host 的 `minimum_fps_target` 設 20（也會影響 VR）。文件已改成實際行為。
- B20　2D 第一張重複幀的期限。前置量測 A49（`[VIPLE-ENC-DUP]` 的 `lateBehindDup` 每秒超過 1 次才考慮）。
- B6　2D QUIC 影像固定 4+2 FEC 改成 0／2 兩級（乾淨區網線上量可省約 1/3）。
- B7　VR 音訊 512 kbps 降到 256 kbps（兩條連線合計少約 0.77 Mbps；音質要配戴聽過才定預設）。
- B8　每幀最後一個 data shard 不補零（144 fps 時每條連線約 0.79 Mbps；只在 VR＋多連線）。
- B9　兩條連線的 parity 各減半（省約 3.2 Mbps，但單條空檔時保護也減半）。前置量測 A46（`dup10s`）。
- B12　driver 提供 hidden area mesh（預設分塊下頻寬只省 0.5～1.2%，主要是 host GPU 少著色 15～20% 像素）。
- B17　影片模式全景投影沒有新影像就沿用上一張（30 fps 片源 GPU 約省 3～11%）。
- B21　Tailscale 狀態輪詢在直連穩定時放寬到 15 秒（不要 30 秒，會漏掉短的中繼段）。
- B31　沒有 client 的 Steam Controller 時，Steam 對虛擬裝置每秒數十到兩百多次的查詢（A1 只壓了 log，省不到這段；要實體 SC／Puck 驗）。
- B32　server 行程重啟後自己開的 SteamVR 留著不關、也擋住 Steam Link（由程式碼推得，要先在 host 重現再立項）。
- B18　（低優先）解碼輸出改 UBWC 零複製匯入：約 20～80 mW，照原審查的做法做不出正確畫面。
- B29　（低優先）relay 的 WS 隧道整批送：只影響經 relay 的 2D 場次，線上約省 2.3～2.6%。

### 2026-11-11 這一批（2.0.126～134）待驗與待做
- **§VR-ABR-TRIM-PROP**（品質過剩時調降幅度隨 QP 落差加大、畫質不足時補回調降前的碼率）：頭盔無人實測開場 84 → 23 Mbps 約 30 秒、QP 穩在 15～18、每條鏈路 28.6 Mbps。**待驗**：載入畫面把碼率收過頭之後的回補只有單元測試驗過；配戴看畫質。
- **§CAP-PHASE**（`capture_phase_lock`）與 `steam_switch` 已加進 Web UI（Advanced／Network 頁，英文與繁中；其他語系顯示英文）：只建置驗過，沒有開 Web UI 目視。
- **`vr_gpu_priority` 預設改 realtime**（使用者 11-11 定案）：桌球一場 host 端 3.95 → 3.15 ms、MTP 44.5 → 43.1 ms。**待驗**：GPU 吃滿的遊戲、配戴。
- **半速＋補幀支援分塊**（2.0.129）、**§DEC-STUCK-RESET／FFmpeg v4l2m2m LAST 緩衝區補丁**（2.0.126～129）：無人驗過，待配戴。

### §REVIEW-1111 grok 審查（2026-11-11；索引在本機 `temp/grok_review_1111/INDEX.md`）
逐項紀錄（已修／不修附原因）在本機 `temp/grok_review_1111/FIXLOG.md`。下面只留還沒驗到、還沒做、要人決定的。

**修了但沒有實際觸發過的**
- 2.0.135（bugs-G003#3／#4、G005#1、G007#1／#2）：只跑過 2D「連線→斷線→2 秒內重連→斷線→結束」三輪與頭盔一場，各項沒有逐一做觸發測試。
- 2.0.136 配對工作階段（sec-G003#3：加鎖、最多 8 筆、180 秒過期、同 uniqueid 以新的為準）：沒有實際配對驗過（要有人輸入 PIN）。
- 2.0.137：D3D11 `m_RenderLock`（bugs-G024#1）的視窗改大小、PCVR 直連 `/launch` 失敗不再改走 relay（bugs-G023#1）的 relay 路徑，都沒有實際觸發。
- 2.0.138：更新等 UAC 逾時（bugs-G008#2）、系統匣選單（bugs-G010#1）要有人在 host 桌面操作才驗得到。
- 2.0.139：NCNN 補幀晚到（perf-G024#1）在開發機沒跑到（NCNN 被自動判定不可用）；
  Android 的備份排除金鑰、憑證與主機資料庫（bugs-G015#1／sec-G015#2，換手機要重新配對）與解碼器重建失敗路徑（bugs-G017#1）只確認 APK 建得出來，沒有實機驗。
- 2.0.140：異常輸入（短 rikey、壞掉的狀態檔、未閉合的 `$(`）沒有逐一餵過；bugs-G009#3（ENet 斷線、多連線還活著時呼叫 `vr_drain_s2c_ctrl_down`）要頭盔。
- 2.0.141：影片模式的載入遮罩（perf-G019#1，轉圈最多 20 秒）與 helper 自己交還家用 Wi-Fi 時通知 host（bugs-G026#2）沒有實際觸發（要播影片、要等 helper 交還）。
- 2.0.142～149：ANNOUNCE 範圍檢查等各項的異常輸入沒有逐一餵過，個別項目沒有逐一觸發。
- 2.0.150 第五批（perf-G019#2「啟動中」遮罩不轉圈、bugs-G026#3「只用轉接器」的存檔過期、bugs-G018#4 Linux 更新腳本等 90 秒、bugs-G007#8、perf-G002#3）：沒有個別觸發過。
- **§SERVERINFO-MIN／§STEAM-SWITCH-ACL（server 2.0.160；`steam_switch = paired｜admin｜disabled`，預設 paired）沒驗**：全新裝置實際走一次 PIN 配對（只對過兩個 client 的必要欄位都在）、Admin 裝置放行、409 那條、client 介面上 403 訊息的呈現。
- **§UPDATE-DIGEST（2.0.161～162）沒驗**：client 端下載＋核對的 C++ 路徑（要有比目前新的 release 才觸發得了，**下一次 release 後第一件事是在舊版上按一次更新**）、Linux AppImage 的更新、Android 的更新下載。
- 頭盔 2D 串流狀態條的字「Waiting for video from the host」（§Q-SOCK-SNDBUF 那一輪加的）沒有目視。
- Android 更新摘要（`UpdateNotes.java`）的對話框要等下一次 release 才看得到。

**還沒做**
- **高**（對過 11-18 FIXLOG 與現行程式；11-27 沒有重開這些編號）：perf-G025#2（v4l2m2m 仍整包比對參數集，一變就重建解碼器；哪些欄位會讓 iris 報 source change 沒逐項列出）；sec-G003#2（沒有配對身分的 `/launch` 不能搶正在串的 session，沒人在串時仍可啟動；根治要 relay 帶配對身分。11-27 只擋了沒設 PSK 的 relay）；Android：perf-G016#1（仍把面板更新率寫進 `clientRefreshRateX100`）、perf-G017#2（平衡節拍仍從 Choreographer 叫 `onFrameAvailable()`，`eglSwapInterval` 仍是 1）、sec-G015#1（`ShortcutTrampoline` 仍對所有 App 匯出，沒有權限、沒有 token）。
- 做了一半的：bugs-G018#1 的 `session.cpp` 3928 附近的讀寫還沒改；bugs-G013#2 的「`start()` 撞上 STOPPING 回 503」；sec-G012#1 的「偽造 PING 影響統計」；bugs-G026#4 的應有幀數仍寫死 144；bugs-G007#8 沒有加 Flush；perf-G024#1 正常路徑的同步讀回（共用貼圖那條路在 NVIDIA 上會 device lost）；perf-G011#1 的「同一則只算一次」（會讓無線停頓那一批判不出來，`OwdWifiStallIsNotCongestion` 擋下）。
- 看過、還沒做的（中；同上對過）：sec-G014#2（`reserve()` 仍直接覆寫預約，不是先看有沒有人）、perf-G002#4（模擬 Home 的延遲工作在工作執行緒睡 100 ms；`back_button_timeout` 預設 -1，功能關著）。
- host 常駐圖示的更新摘要還沒做。
- VR 鍵盤記住上次拖到的位置；2D 手把模式下開鍵盤（左手選單鍵是 Back，現在不能開）。

**待配戴**
- 核心繪製路徑的體感（2.0.163 用模擬輸入處置過：`xrWaitSwapchainImage` 逾時改成再等、注視點／分塊參數加一致性序號等；無人場次可用 `hs_run.sh` 的 `HS_TARGET`，預設 pcvr，可給 xr-desktop）；影片模式進片與離開時的按鍵（G029-02#2、#5）。
- **§XR-PADMODE（2D 串流的 Xbox 手把模式與方向盤，client 2.0.171）**：兩支選單鍵同時按住 2 秒＝切換手把模式、兩支搖桿同時按下 1.5 秒＝切換方向盤；對應同 host 的 `vr_padmode_map.h`，方向盤算法在 `xrwheel.h`（與 host 那份同一套，改一邊要改另一邊）；只支援 Frame 控制器（Touch／Index 只有一顆選單鍵，切不進去）。頭盔上 SteamVR 接受整組綁定（29 個）。**沒驗到**：實際按鍵切換、按鍵對應、方向盤手感、host 上遊戲有沒有吃到手把。
- **§VR-KBD（VR 串流的虛擬鍵盤，同一手選單鍵＋握把按住 1 秒開關）**：11-13 配戴可用（在 ACC 輸入姓名成功）；§VR-KBD-DRAG（鍵盤下緣白條，指著按住扳機拖動）有沒有配戴回報，待核對。
- **§XR-HUD-ORDER**（2D 串流的手把模式提示與低電量圖示改在螢幕 quad 之後送出）：只確認編得過，沒有配戴看過。

**其他**
- **ACC**：兩場遊戲只出約 57 fps（合成器統計 2051 張對 2948 張掉幀），144 Hz 下是規律的頓挫，原因沒查。ACC 的手把要在遊戲「選項 → 控制 → DRIVING CONTROL」切到「手柄」（`Assetto Corsa Competizione/Config/controls.json` 的 `carControllerMode`＝1；host 上已改，備份 `controls.json.bak-1113`），VR 場次沒有重驗（ACC 的 VR 選單不出現在 host 鏡像畫面，無人操作不了）；ACC 手把模式有轉向輔助、速度靈敏度、轉向伽馬 3.0 等濾波，用我們的方向盤模式時手感會不線性。
- **NCNN（RIFE）後端輸出全黑**：還在，但有防護——啟動時的自我檢測偵測到輸出全零就退回一般補幀（`probe REJECTED — RIFE output all-zero`）。根因（ncnn 與驅動）沒查。
- **觀察到一次、沒重現**：2.0.135 部署後第一輪回歸，host 服務在 17:31:37 當掉一次（0xc0000005，位置是送封包用的 `thread_local std::vector<WSABUF>` 解構，也就是某條送封包的執行緒結束時；一秒後系統記了一筆 NDIS 的 LiveKernelEvent 15e）。同樣的順序再跑六輪沒有再發生；前三天也沒有這種當機。原因未明，再遇到要留 dump。
- **要使用者決定的**：sec-G001#1 還沒設 Web UI 密碼時區網內任何人可搶先設定（上游行為）；Android 配對狀態信任明文 HTTP 的回報（上游行為）。

### §VR-FOVEA-TILES 注視點＝每眼兩塊影像（2.0.121；設定頁「關／小／中／大」2.0.122）
- **待驗**：設定頁選 medium／large 的配戴比較（只做過無人量測）；
  同位置同遊戲和 Steam 內建串流的配戴對照（使用者）。
- **「半速＋補幀」也用分塊（client 2.0.129）**：頭盔無人驗過（`temp/launchertest/ml/tsynth_1111/`，模擬手部擺動＋模擬視線），
  **沒有配戴看過**（補幀的殘影、注視點那塊邊緣只有戴上才看得出來）。dev 的 `--vr-fovea-single-layer`、`--vr-unwarp-rgb` 仍然不宣告分塊。
  存畫面（`--xr-dump-frame`）每次會讓繪製停約 0.7 秒，量流暢度時不要帶。
- **§VR-FOVEA-QP 周邊那塊量化加粗（`vr_fovea_periph_qp`；11-11 使用者指定預設 26＝Steam 同級，已部署 host）**：**配戴還沒看過**
  （Steam 注視點那塊佔視野 53%，我們「小」只有 38%，周邊露出來比較多，太糊就調低）。量測在 `temp/launchertest/ml/qp_1111/`、`buf_1111/`；
  同場的結論：顯示緩衝維持 1 格、「沒人收音就不送」不做；「大」剩下比 Steam 多的約 1.1 W 不是位元造成的。
- **§DEC-STUCK-RESET＋FFmpeg v4l2m2m LAST 緩衝區補丁（client 2.0.126～128；
  `moonlight-qt/scripts/steamframe/flatpak/ffmpeg-v4l2m2m-last-buffer.patch`）**：補丁實際生效的樣本只有一次（連續 14 場短場次
  `scripts/vr/startup_soak.sh` 的第 14 場，log `capture buffer 0 outside draining: last=1 bytesused=0 -> decoder START sent`）；
  自動重建留著當保險，可用 `--vr-inject-dec-stuck 30` 模擬。
- **之後可選**：三層金字塔（同像素量下交界更淡）、NVENC 外部移動向量提示（注視點那塊跳動時幾乎不花碼率）、周邊銳化。

### §VR-NETBENCH 設定頁「測試網路」（2.0.107；頭盔兩輪實測的結論：保留家用 Wi-Fi）
- **待查**：頭盔硬體解碼器（v4l2m2m／iris）偶爾整階 0 張解出（in=2 out=0）。收尾卡住已繞過（§DEC-JOIN-TIMEOUT，2.0.109：
  等 3 秒就放生解碼執行緒），原因未知，再遇到要抓 dmesg。
- **待驗**：§VR-ABR-SATURATED-NO-RESTORE（2.0.110）——碼率爬到上限附近時有沒有再出現「拉回→再斷」；§VR-RATE-CAUSE（2.0.106）——
  實機還沒遇到頭盔端降速；§VR-BUFFER-SHED（2.0.115，斷線後多壓的一格 3 秒內讓掉）的配戴體感。
- 每眼 2304 是頭盔端上限（網路 0 丟失仍跳格），階梯上限定在 2016。
- 重錄母片的注意事項：host 傾印 4608×2304 會暫存約 57 GB；NVENC 轉 4608×2304 的 `-maxrate` 要 ≤ 600M；
  頭盔解析度改成 2304 後平常的遊戲解不開，錄完要改回。

### 頭盔家用 Wi-Fi 的空檔（§WIFI-SCANBLOCK 2.0.114 之後剩下的）
- **仍有另一種空檔（待查）**：11-09 的 8 場中 4 場有 156／250～290 ms、一次 5.5 s——wlan0 沒斷線、beacon loss 0，host 端看到
  那條連線前 20 秒就開始掉追蹤封包，頭盔系統 log 沒有任何事件、跟掃描無關（可能在路由器端）。畫面都靠轉接器那條接住。
- host 的轉接器網卡偶爾連著但收不到：§VR-HOTSPOT-RXSTALL（2.0.108）連著但 20 秒只送不收就重啟網卡。11-09 有一次是收、送計數
  都不動，手動重啟網卡才恢復——看門狗有沒有涵蓋這種情況待確認。

### §VR-NETSEL 網路狀態選擇＋§VR-MIC 頭盔麥克風（v2.0.75；選網路 2.0.107 起由設定頁「測試網路」決定）
- **§VR-NETSEL**：`viplestream-netmode.service` 代為暫停／接回家用 Wi-Fi（心跳 5 秒沒更新、轉接器沒連線、6 小時上限都會交還）。
  遊戲中的自動比較已拿掉（暫停再接回會讓頭盔 Steam 登出再登入、觸發 steamwebhelper 崩潰），「自動」只套用設定頁「測試網路」
  存下的結果。11-08 頭盔實測過：服務可以暫停 wlan0、區網優先（§LAN-PREF）、轉接器直連不套單連線上限、暫停時不降碼（§VR-NETSEL-HOLD）。
  **待驗**：§VR-CTRL-DOWN-S2C（控制通道斷線期間震動改走連線）與 §VR-CTRL-ROUTE 的 PONG 判斷（2.0.100）還沒在實際切換時驗到；
  斷訊後拉回沒拉（§VR-ABR-OUTAGE）那次的原因——10 秒行已加 `outage=` 欄位，再遇到時看。

- **§VR-MIC（11-05 模擬頭盔端到端通過：client 每 10 s 送 500 則、host 收 501 則、0 掉包、緩衝 50～70 ms、開場 1 次 underrun；host 裝置 float32／48 kHz／2 ch）**：頭盔 SDL 錄音＋Opus（48 kHz 單聲道、20 ms、24 kbps、in-band FEC）→ C2S MIC 0x0D（VR 控制通道 unsequenced）→ host 解碼寫進
  「Steam Streaming Microphone」播放端（做法同 Apollo PR #1428）；`vr_mic`（預設開）、能力位元 `VIPLE_VR_SERVER_CAP_MIC 0x100`、找不到裝置回 NOTICE 5；
  設定頁「把頭盔麥克風送到電腦」（預設開）。兩個模組 gemini 寫、我核對並修過（COM 物件全在播放執行緒、SDL 子系統釋放）。
  頭盔實機 11-11 驗過背景開啟與送達（每 10 秒 500 則、drops=0）。**待驗**：host 上的裝置名稱與格式、實際收音品質與延遲、掉包時有沒有嗡嗡聲（WiVRn #1012 的教訓）。

### §VR-RADIO 頭盔單一無線電輪流用的掉包（2026-11-05 討論；11-08～09 量過）
- 頭盔只有一個無線電，家用 Wi-Fi 與轉接器熱點兩條連線輪流用；離開熱點頻道的那段是整段連續掉包（20～30 ms＝144 Hz 的 3～4 張），
  FEC 救不回，現在靠「每條各送一份」接住（同一個無線電多搬一倍）。
- **未做**：多連線改成「主路完整＋備路 FEC、不穩才雙送」（省空中流量）；讓頭盔經熱點由主機分享上網（要改頭盔路由／DNS）。

### 2.0.59 待驗（§ABR-ADAPT、§TS-PATH、§VR-BUFFER-AUTO、§REVIEW-1104）
- **頭盔 Tailscale operator**：頭盔端 rebind 要 `sudo tailscale set --operator=steamos` 一次（使用者執行），沒做的話頭盔只能 ping、中繼恢復較慢。
- **§VR-RATE-AUTO（2.0.96，自動半速，不重開 session）**：11-08 配戴一場（144 Hz）升降時機正確、半速節奏鎖有效（3 格以上重複每 10 s 0～1）。
  2.0.97 起長凍結（每 5 s 視窗 ≥3 次）＝中斷，不算降速理由；11-08 下午在家兩場開場短重複 63／71 被擋下、整場全速（`temp/launchertest/ml/worn_1108_lan/`）。
  **還沒做**：降解析度那一半（第 4 期另一半）。
- **§ABR-LOSSRATE-VERIFY／§ABR-RESTORE-STABLE（2.0.94～95）**：11-08 配戴看到兩者都有動作（撤銷 3 次、不拉回沒撐住的碼率）；再看幾場遠端的碼率曲線。
- **補幀畫面目視**：vkfruc_interp 4-tap shader 第一次真的生效（5 月 24e98950 的 .frag 從沒重編）。NCNN（RIFE）後端輸出全黑見「§REVIEW-1111」一節。
- **沒有環境驗的**：relay 打洞改用 STUN 實際埠（Qt＋Android，要沒有 Tailscale 的外網）；Android 開 MP-QUIC 時行動網路保活與 Wi-Fi→行動網路接手（要有 SIM 的手機、host 可從外網連）；Linux VAAPI 實機。
- **2.0.63 發佈後可驗**：host 常駐圖示走一次真實的「Check for updates」（§SELF-UPDATE）、電腦版 client 更新對話框的摘要（§UPDATE-NOTES）、Windows 更新等 90 s 不覆蓋的提示視窗。

### Linux 安裝包與更新摘要（2.0.33）

- **§PKG-SYSTEMD 待做**：使用者撤銷授權後重登入，目視對話框顯示「VipleStream-Server」。setcap 改由通用安裝包負責，實機見 §LINUX-PORTABLE P5。
- **字型**：串流 overlay 先用 AppImage 內建 Noto CJK、補 Arch 路徑——待串流中目視。
- **§UPDATE-NOTES**：電腦版 client 更新對話框的摘要實際流程要等下一版發佈才看得到；host 常駐圖示的更新檢查還沒有摘要。

### §VR-AV1 VR 串流 AV1 硬體解碼（2026-12-02）

> **2.0.415 起 VR 停用 AV1**：丟一張救不回來的畫面之後，頭盔的 AV1 解碼器恢復不了，畫面會一直花到場次結束（見上面的 §VR-AV1-LOSS）。這一節記錄的是 AV1 解碼與碼率的量測，重新啟用前 VR 一律用 HEVC；下面寫「VR 優先 AV1」的地方都以這一段為準。

- **平台**：SteamOS 0.5.11（BUILD 20261201、kernel 7.2.0）起 iris `/dev/video-dec0` 有 `AV01` stateful（Main、level 6.1），
  但 Flatpak 的上游 FFmpeg 沒有 `av1_v4l2m2m`。manifest 已加 `ffmpeg-v4l2m2m-av1.patch` 與
  `--enable-decoder=av1_v4l2m2m`；頭盔實測 2880x1440@90 約 488 fps、4320x2160@90 約 265 fps（`-benchmark`，含輸出）。
  Flatpak `decode-bench --fps 90`：AV1 2880x1440 p50 1.97／p99 5.05 ms、4320x2160 p50 3.39／p99 8.67 ms；
  同解析度 HEVC 2880x1440 p50 1.44／p99 5.57 ms（不同編碼器樣本，只當量級）。
- **協商**：client 有 AV1 硬解且 host 宣告 AV1 時，VR「自動」優先 AV1（`vrCodecs` 帶 `0x4`），否則 HEVC、最後 H.264；
  server 端 `vr_session` 新增 `codec_e::av1`（videoFormat 2）並沿用 AV1 的 intra refresh／forced IR。明確選 AV1
  （設定頁或 `--video-codec AV1`）也會進 VR，沒有硬解才退回 HEVC。
- **level／tier 固定（2.0.393）**：AV1 比照 HEVC 在 encoder 初始化後讀回 sequence header，把 `seq_level_idx`／
  `seq_tier` 寫進 reconfigure 設定（`av1_seq_header.h`＋單元測試）。實機 ABR 83.3→42.45 Mbps 再拉回，頭盔
  `av1_v4l2m2m` 沒有重建解碼器、0 error。
- **Eleven Table Tennis 對照（2.0.393，2026-12-02）**：同為 2880x1440@72、cap 83.3 Mbps 時，AV1 MTP 47.8／54.8 ms、
  decode 4.74 ms、10.77 W；HEVC 46.6／53.5 ms、decode 3.85 ms、10.65 W；兩邊 0 dropped／0 error。判定**維持 AV1
  優先**。離線 VMAF：VMAF 95～98 區間 AV1 省約 20～65% 碼率（靜止畫面 20～39%、快速移動 36～65%），83 Mbps
  附近兩者畫質幾乎相同。細節與證據在 `temp/agents/1201/STATUS_AV1.md`。
- **碼率控制（2.0.394 `aefe590f`，2.0.396 再校準）**：畫質閘不再跳過 AV1。qindex 換成 HEVC QP
  （2.0.396 起 `* 4 / 31`：62→8、47→6）。AV1 CBR 的 average 乘 1000/1090、VBV 不加 20%。
  Eleven Table Tennis、2.0.396、預設天花板 150 Mbps：AV1 停在 target 75 Mbps、link 76.1、閘門 QP 7.75、
  raw qindex 62.3（block=quality），MTP 47.1／54.0 ms、decode 4.30 ms、missed 0；同場 HEVC link 81.0、
  MTP 47.6／53.65、decode 3.90、missed 2。天花板釘在 83.3 Mbps 時畫質閘先綁住，AV1 link 81.1（低於上限；
  2.0.393 的 +9%／90.6 Mbps 與預設爬到 168 Mbps 都不再出現）、MTP +0.4 ms、decode +0.44 ms、功耗 +0.23 W。
  離線 VMAF 曲線在這個碼率內插後 AV1 不低於 HEVC（`av1b/offline` 的舊擷取，不是這次重編）。
  **維持 AV1 優先**。解碼差約 0.4 ms，不做 tile／佇列微調。細節 `temp/agents/1201/STATUS_AV1c.md`。
  舊頭盔（0.5.11 以前）仍只有 HEVC。

### §PYROWAVE 小波編碼（2.0.23 起；只能手動選，不進 Auto）
- **Steam Frame（2026-10-28，2.0.23，2D 桌面模式 1080p60 80 Mbps、家用 Wi-Fi）待查**：頭盔上主機處理延遲只在暖機回報一次、之後都是 n/a（Linux 有持續回報，所以是頭盔端的問題）。
- **Linux qt（2026-10-28 主路徑已驗）待查**：有一段約 6 秒解碼升到 14～24 ms 後自行恢復，原因未明。
- 未驗證（需實機）：Android 手機（bridge 已建置）。

### §Q 雲端審查（2026-10-23，PR #4～#7）延後項目
- **QUIC FEC 不滿 4 片的群組**（審查 #6，nit）：server 的 §5b FEC 每 4 片資料才產生 parity、群組跨幀累積，一幀結尾 1～3 片要等下一幀才有保護（靜態畫面時可能很久）。修法要在幀尾補發不滿群組的 parity，client 需能辨識不滿 4 片的群組＝**兩端線上格式要一起改**，要先規劃相容性（舊 client 對新 server）。
- **failover 實測**：2.0.18 server 的 §Q-REINJECT-CNXQ／§Q-VIDEOPATH-ID／§Q-SINGLE-SURVIVOR／§Q-GRACE-CAP 還沒用 `scripts/failover_regain_test.ps1` 跑過（要按 UAC）；審查 #5 的 VR 相關修正要戴頭盔驗。

### §VR 補充（2.0 Steam Frame）

- **§VR-HOTSPOT-WATCHDOG（2.0.32，已做）**：VR 串流中，host 連頭盔熱點的網卡斷線 30 s 就重啟驅動，每場最多
  `vr_hotspot_restart_max` 次（預設 2）、間隔 ≥2 min，用完就在 log 提示實體重插。10-31 用 WLAN 封鎖過濾器模擬卡死，
  無人場次驗過完整流程。待做：真的卡住時（8002 不斷重複、收送計數歸零）看重啟能不能救回；網路上還沒有 Windows 端同類回報，
  再發生就存 WLAN-AutoConfig 事件 log（約 40 分鐘會被洗掉），考慮回報 Valve。

- **§VR-MULTILINK 多連線（2026-10-06 起）**：實測與設計見 `docs/steam_frame_client.md` §8.7、線上格式見
  `docs/vr_protocol.md` §4.10。待做：
  - 還沒驗的：§VR-LINK-FRESH（`always` 模式）在真頭盔弱訊號位置；§VR-LINK-REHOME 沒有路由的那條分支；VR 設定頁的版面待使用者看；
    §VR-HOST-LOCKED（host 停在登入／鎖定畫面時回明確的錯誤）鎖定狀態下的實測。
    已知：SteamVR 在 Frame 上不給眼動取樣時間（noTime 100%），sampleAge 永遠 0，非我們的 bug；Frame 的 iris 解碼只給 8-bit 輸出、
    Main10 會讓 client 崩潰（頭盔上已擋掉）。
  - 遊玩位置的連線量測（`scripts/vr/vlpt_run.sh`，需要使用者把頭盔放在遊玩位置約 10 分鐘）。
  - 被退回探測的連線，條件恢復後的重新放行（第二次實測沒有回來：探測量到 20～198 Mbps、門檻約 225～285）。
  - **10-08 晚配戴三輪的結論（`steam_frame_client.md`「10-08 晚配戴實測」）**：不夠流暢的主因是 repeat／skip。待做（要配戴）：
    和 Steam 內建串流同位置同遊戲對照。
  - **10-09／10：頭盔的 GPU 忙碌期定案＝SteamVR 合成器每格一筆高優先權的 GPU 工作（`steam_frame_client.md`「頭盔的「GPU 忙碌期」
    定案」）**。接下來的 client 改動做過一輪設計（2026-10-10；一次一項、都先放在開關後面、預設關），剩下的：
    - 等在途的幀（§VR-LATCH-FLIGHT）：挑影像時有影像已經送進 GPU 還沒做完，就多等最多 0.5 ms。已實作、預設關（保存鍵 `vrlatchflightms`、
      `--vr-latch-flight <ms>`），沒有配戴過。判斷條件與驗收場次在 `steam_frame_client.md`「頭盔端管線下一輪」。
      下一步：驗收指標改成同場的 `rescBy` 前兩格與 `events`；補跑全速／半速 A/B、整場開／關、
      驗閘門、XR 桌面與結束路徑；無人過了才配戴（每眼 1152）。
    - **頭盔影片模式（§VR-PLAYER）與全 VR 介面（§VR-SHELL）**：§VR-SHELL-SCROLL、§VR-SHELL-LAUNCHING 的配戴確認沒有紀錄（待核對）。
    - **§VPN-ADDR（10-21）**：server 在 `/serverinfo` 廣告 VPN 介面位址（`VipleStreamVpnAddress`），client 只收 100.64.0.0/10、
      存成 `vpnaddress`、當最後的候選位址。原寫「待在外面實測」；11-13～15 外地場次用過 Tailscale 位址，是否算驗過待核對。
    - 解碼輸出改成 100 µs 短輪詢（§VR-DEC-POLL，少 0.1～0.15 ms）；補幀那一批少一次色彩轉換（§VR-SYNTH-LEAN，少約 0.32 ms）。
      其中「上一張的小圖每次都被宣告成無效」是未定義行為（補幀的客觀檢查都過了，表示目前的驅動上內容還在），
      要不要不設開關直接修，**待使用者決定**。
    - 條件式：送出就發布（§VR-PUB-EARLY）要先做「故意把 GPU 工作拖長」的實驗，那會把頭盔的合成器推到期限邊緣，
      要使用者在場；補幀那一批避開合成器（§VR-SYNTH-DEFER）要先在配戴場次重現重投影。色彩轉換併進注視點還原只對全速有用，選做。
    - 「延後挑影像」目前是固定毫秒數，換到 90／144 Hz 時不會跟著週期變；之後要改成依顯示週期或 runtime 的回饋。
  - 頭盔的 Flatpak 裡執行緒升不了優先權、runtime 寫不出我們的 `xrclient` log（沙箱看不到 Steam 的 log 目錄）還沒處理。
  - 經網際網路（Tailscale）串流（`steam_frame_client.md`「第一次經網際網路（Tailscale）串流」與 2026-10-10 的兩段對照）：
    - **全速時救不回的幀（每 3 秒左右一次、每次約 90 ms 的局部破圖）**：§VR-REPAIR-RTT（門檻、等待、重報都跟著量到的往返時間走，
      只在單一連線時啟用、server 開關 `vr_multilink_repair_rtt` 預設關）已實作。剩下：
      - 60 fps 時兩種規則的回報都偏多（每 10 秒約 75 份、用得上的不到 2 份）：「多久沒有新封包就回報」在 60 fps 是固定 3 ms，
        這條路徑的幀內停頓常超過它。改成跟著量到的到達間隔走（`--vr-repair-idle learned` 已經有、還沒驗）可以省 `<host>` 白送的補包。
      - 60 Hz 重度成串掉包時新規則比現行規則差一些（已知的限制）：評估改成「現行規則的門檻不成立時才換新規則」，
        讓半速維持現行規則。
      - 每幀封包數的估法（前一張是大幀時會把後面一兩張的空白判成補不完）、預先報過的整幀在輪到之前不重報、保險對一次事件
        記好幾筆失敗——都只寫進已知限制，還沒改。
    - **`<host>` 到頭盔的 VPN 直連閒置後會掉到中繼（往返約 100 ms，串流不能用），有時兩個小時以上回不來**：2026-10-10 五次。
      原因查到了，在兩端的 NAT（同一個 NAT 後面有兩三台 VPN 節點共用同一個 UDP 埠，對外埠對不上；同一個網路的另一台節點
      連著 `<host>` 時頭盔就一直建立不起來，見 `steam_frame_client.md` 的實測）。**待使用者決定**：家用路由器加一條把 VPN 的
      UDP 埠固定轉給 `<host>` 的規則（治本）。程式這邊：開始 VR 串流前先量往返時間，超過 60 ms 就在頭盔上明講「連線太慢、
      通常是 VPN 走中繼」，繼續量、變快了自己開始，也可以選「仍要開始」或取消（§VR-PREFLIGHT，2026-10-11）——
      **已實作，還沒在頭盔上驗**（`steam_frame_client.md`「開 VR 串流前先量到主機的往返時間」；本機測試在
      `moonlight-qt/tests/vr_preflight/`）。待做：在頭盔上看對話框與雷射／手把的操作（dev 旗標 `--vr-test-preflight 150*8,30`
      不必等 VPN 真的掉到中繼）、VPN 在中繼時實際量到的值；自動開始要不要有時間上限、25–60 ms 要不要提示，待使用者決定。
      **更正：家用路由器前面還有一層 NAT。** 2026-10-11 使用者同意後在路由器加了那條轉埠，加完才查到路由器的對外位址是私有位址；
      從頭盔實測，外面主動進來的封包到不了路由器（原本那三條串流的轉埠也一樣不通）。要在上游那台裝置處理（轉埠、DMZ 或橋接），
      **待使用者處理**；路由器上的規則留著，上游打通後就會生效。
    - **VR 的位元率放進設定頁**：頭盔上「自動位元率關、位元率 50 Mbps」對 VR 沒有作用（VR 用自己的預設，全速 88.9 Mbps、
      實際送出 104 Mbps）。50 Mbps 實測：流量少四成、延遲少 4 ms、救不回的幀少約兩成半，重複顯示不變。要不要做、預設值待使用者決定。
    - 自動位元率被區網用的規則釘在下限（使用者說以後再處理）。
    - **設定頁用控制器操作（§UI-SCROLL，2026-10-11，使用者回報在頭盔上用雷射指標捲不下去）**：已改——右搖桿與 LB／RB 捲頁、
      Frame 上捲軸常駐可以用雷射拖、VR 模式下設定頁一打開就在 VR 那一區、下拉選單用手把可以上下選；Windows 上用虛擬手把驗過。
      **待使用者在頭盔上確認。** 還是不行的話先看介面行程 log 的 `[VIPLE-UI-NAV]`（手把有沒有被看到、輸入有沒有進來）。
  - **10-09 已實作、待頭盔驗證（都在開關後面、預設關；`steam_frame_client.md`「依這三輪做的改動」有下次配戴的順序）**：
    client 量測 `[VIPLE-VR-LDIAG]`（一律開）、host `vr_latch_mode = v3`＋`vr_latch_acquire`（Monado 上驗過：一步到位、約 3 s 進入追蹤、
    driver 沒有多漏格）、client `vrtrackrelock`／`vrlatchrelatch`／`vrlatchwaitms`／`vrlatchabsec`、dev `--vr-test-jitter`。
    頭盔已裝新版（10-09 起的無人場次用它收 LDIAG）；各開關的配戴驗證還沒做。
  - **§VR-FENCE-LATE（2026-10-09 事故：遊戲的 GPU 負載一重 → 擷取端每一張等 fence 都逾時 → 每 1.5 s 拆線重連、頭盔全黑；
    `steam_frame_client.md`「host 擷取端的 fence 晚到」）**：server 端已實作（`vr_capture_late`），`<host>` 的設定是 enabled。待做：
    - **過載旗標改成表達「Present 鎖不住虛擬 vsync」：已實作（§VR-CADENCE；`vr_capture_overload = late | cadence`，預設 `late`＝
      舊定義，偵測器照算照印）**。細節在 `steam_frame_client.md`「已知的限制」。待做：
      - **配戴驗證**（300% 上下、AA 3 或換一個比較重的遊戲）；驗過才把 `vr_capture_overload` 與 `vr_capture_late` 的預設一起改。
      - 340／350% 的頭盔場次（`lockR`）、中途負載回落（B1）與重負載下重新載入（B2）兩場還沒跑。
      - 臨界負載：由鎖得住升上來時有 1～7 秒照常取樣的空窗；不到約 1.7 秒的短過載每次要 12 秒才清；locked 與
        unsure(fraction) 之間沒有黏性。
      - v3 的節拍閘門吃 divisor；§VR-PREDICT 改看 host 延遲的層級變化；進 hold 時把積分退回樣本變壞之前的值；
        把狀態放進 STATS 給頭盔顯示。
      - `vr_capture_late_max_ms` 的預設 100 一併檢討（遊戲載入之後量到的 `presentToFence` 最大約 10.7 ms；SteamVR 剛啟動的頭幾張
        到 16～26 ms，其中一張等滿了 25 ms 的預算下限）。
    - **負載重時 `<host>` 編碼段的雙峰（§VR-GPU-PRIO）**：原因是 VR 擷取期間 server 行程的 GPU 優先權只有 HIGH；
      `vr_gpu_priority` 預設已於 11-11 改 realtime（使用者定案；數字在 `steam_frame_client.md`）。還缺：配戴驗證、第二個比較重的遊戲、
      更長的耐久（只有 340%、整場 realtime 連續 10 分鐘一場）。
    - §VR-PREDICT 在過載時的兩個小洞：旗標設起來之前的那一個 CLIENT_TIMING 視窗仍會被採計（追蹤階段最多改 3 ms，也會寫進
      下一場的起點）；探測走到一半遇到過載時，前後的視窗會隔著過載相比。要補的話由 `stream.cpp` 把旗標由關變開的那一刻通知
      `vr_predict`（探測中就退回重量、追蹤中就把最近那一次修正退回）。
    - 開關關著的舊路徑有兩個本來就有的洞沒有動（開關開著時已經補上）：ring 開不起來一直重試、以及每一張 descriptor 都過期時，
      擷取迴圈不會呼叫任何回呼，session 結束時擷取執行緒停不下來。改預設、拿掉舊路徑時一起收掉。
    - 頭盔端顯示「host 的 GPU 過載」與「host 的 VR 連線中斷」；黑幀、姿態無效的幀不算 live（現在拆線期間頭盔只看到黑畫面，
      沒有任何提示）。把過載狀態放進 STATS TLV 送給 client。
    - `vr_probe ipcpeer --peer-gpu-hold-ms`（目前只有參數、沒有實作）與 selftest 的 T2.gpu-hold；`selftest_consume()`
      （T2 的消費者，仍是固定 2 ms＋1 秒規則）改用 `vr_capture_health.h` 的同一份判定，T2.stop-signal 的預期時間跟著改。
      有了假 driver 之後要實測的一項：停止 Signal、等到 `teardown deferred … allowedInMs` 大於 10000 的那一段結束串流，
      `sunshine.log` 不應出現 `Hang detected`（目前只用模型推演過）。
    - 還沒用第二個遊戲驗（推論：畫質調到剛好跑滿更新率的遊戲，在開關關著時一進去就會丟幀或全黑；也還沒有量過任何遊戲
      實際的 GPU 時間）。
    - 累計統計裡 `late`／`over_period`／`fence_wait_ms`／`present_to_fence_ms` 四個欄位只寫不讀（10 s 行用的是視窗那一份）：
      拿掉，或讓 selftest 的結果行用它。
    - 依完成順序取用（改 `read_latest()`）：`presentToFence` 已量到（見實測）；等 `skipped` 與 driver 的 `noslot` 整理出來
      再決定要不要做。
    - 讓合成器固定自己合成（與遊戲的幀脫鉤；儀表板開著時就是這個狀態，代價是遊戲幀率再低一些、多一次重新取樣）：只評估。
    - driver 的 `Present()` 等合成器同步貼圖也是寫死的 5 ms（第二個固定門檻，這次沒有踩到）。
  - STUN 的公開位址只在啟動時量一次：要週期性更新得先換一種不佔用控制埠的探測方式（現在用 SO_REUSEADDR 綁在控制埠上）。
  - `Sunshine/tests/integration/test_config_consistency.cpp` 的 AllConfigOptionsExistInAllFiles 在 vr_* 的設定鍵上本來就會失敗
    （這些鍵沒有進 web UI 的 config.html／en.json）；要嘛把 vr_* 列進該測試的 internalOptions，要嘛補進 web UI。
  - 開場 30～40 s 的重複，七到九成是 host 在 SteamVR 啟動與遊戲載入時沒出幀（每場 200～250 張），需要 host 給「遊戲開始出幀
    且穩定」的訊號才能遮住，還沒做。
  - 配戴實玩時 host 的 evtToPush 由 0.97 變 2.38 ms（擷取要多等 GPU），連同遊戲算圖變久讓 MTP 多約 4.5 ms。
    原因在 10-09 查到了：配戴時儀表板關著、遊戲貼圖直接當第 0 層（直通），driver 的合成排在遊戲這一幀的 GPU 工作之後，
    等 fence 就是在等遊戲算完（見上面的 §VR-FENCE-LATE）；無人場次儀表板多半開著所以量不到。能不能省（例如讓合成器自己合成）還沒評估。
  - **半速串流＋補幀（2026-10-10 第一次配戴之後；`steam_frame_client.md`「半速串流與補幀」「2026-10-10 配戴後查到的另外兩個問題」）**：
    使用者回報畫面整個不對、一直閃。已修並在頭盔上用存圖驗過：(1) 注視點＋補幀時先發布的那一張畫錯；(2) 合成那一格偶爾顯示成
    下一張沒畫過的下半（加了防護）；(3) 注視點還原右眼的垂直中心用了左眼的值（實測右眼中央偏 0.57°，全速也有）。
    (4) 半速時 `<host>` 的 §VR-PREDICT 不調整、起始值算錯（整場姿態超前約 23 ms；`/launch` 新增選填的 `vrDispHz`）：已修，
    2026-10-10 中午用新加的量測在頭盔無人場次整條驗過（`--vr-synthetic-hmd` 的姿態落後改對合成軌跡量；半速落後收斂到
    −0.2～+0.7 ms、全速 −0.6～−0.9 ms）。補幀另外加了客觀檢查（在動的東西被往對的方向推、推了九成多；`synth-check/flow_check.py`）。
    **待使用者重新配戴**（要特別看：快速揮動的球拍邊緣、桌球這種小東西在半速時會不會一頓一頓）。還沒做的：
    - 無人場次的量測工具：合成基準仍綁在頭盔真的 locate 成功之後（locate 失敗的那幾格會拿凍結的基準去比）；合成的手與 MENU
      仍用取樣當下的時間（相對於頭的相位落後一個預測長度）；dev 合成場次會改到 `<host>` 學到的預測時間——現在靠腳本在收尾重啟
      server，根治是 client 在 `/launch` 標示 dev 合成場次、`<host>` 照樣調整但不存。
    - 60 Hz（半速）時 `<host>` 落在多一格的時序會一直留著（2026-10-10 中午之後六場無人半速場次有兩場，MTP 約 71 對 53～58 ms）。
      **已做成自動（§VR-DIRECT-KICK，`<host>` 的 `vr_direct_kick = enabled`，預設關）**：讓 driver 的 PostPresent 立刻返回約 20 ms
      把它推回去。2026-10-10 在模擬頭盔（60 Hz 兩次都在 3～4 秒內推回、120 Hz 不動作）與真頭盔半速（3 秒後推回，MTP 55.6 ms；
      不處理是 70.5～71.8 ms；10 分鐘、開場就不多一格的那一場 0 次誤推）驗過。待做：
      - **配戴驗證**，驗過才改預設。
      - **載入畫面的誤判（2026-10-11 在實際的場次看到：遊戲還在載入、第 0 層是合成器自己的畫面時連推三次都沒有變化）已改**：
        判定多一個條件——擷取端交過來的回聲年齡至少 24 筆、中位數 ≥ 5.5 ms＋半個週期（60 Hz 13.8 ms；真的多一格是
        17.7～20.7 ms）；不推時每 60 秒印一行 `[VIPLE-VR-KICK] not kicking: …`。已部署到 `<host>` 並用模擬頭盔驗過（2026-10-11）。
        沒有重現到的只剩「client 已經斷線、SteamVR 還在出
        合成器的畫面」那一種（模擬頭盔做不出那個 `presentPhase`），以及真頭盔與配戴。原本寫的驗法（細節在
        `steam_frame_client.md` 自動化那一段的「還沒做的」）：遊戲還沒出幀時把 client 斷線 30 秒以上，不可以有 kick、要有
        `not kicking … n/a over 0 frames`；連回來做出真的多一格，3～4 秒內推回而且編號是 #1（無人場次要讓頭動起來——頭部
        靜止時回聲年齡無效，真的多一格也可能不推）。
      - 回聲年齡這個條件已知的三個弱點，都先靠 log 收數據再決定要不要改：(1) 只比中位數的下限——追蹤樣本一陣一陣到、
        相鄰兩批隔 22 ms 以上時形同不存在（kick 與 `not kicking` 行印了第 10 百分位來分辨）；(2) 門檻是照「多一格＝多整個
        週期」定的，量到的只多 13 ms：60 Hz 離多一格的下緣 3.9 ms，72／90 Hz 外推只剩約 2.4／1.0 ms（要置中就把式子裡的
        5.5 ms 換成約 4.3 ms）；(3) 對到姿態的影像不到四成（60 Hz）時真的多一格也推不出去。
      - 推回成功時 `<host>` 的姿態預測要約 15 秒才追回少掉的那一格：成功當下直接把預測時間減一個週期。
      - 偵測器的狀態跟著 driver 的連線走（橫跨待機、重新 arm、換遊戲），而且兩個「不再推」（20 次上限、重負載）都不可逆；
        成功的判定用絕對值 2 ms、判定落在多一格的門檻 1.15 ms 兩邊各只有約 0.05 ms 的餘裕；72／90 Hz 會動作但沒有量測
        （回聲年齡的門檻在這兩個更新率是照公式算的）。
    - 不帶 `vrDispHz` 的舊 client 開半速時，`<host>` 把那一場學到的姿態預測時間存成「60 Hz 頭盔」的那一筆，之後同一個 server
      行程開全速會由它換算（偏小約 11 ms、約 20 秒追回）。只發生在新 server 配舊 client；根治：收到 CLIENT_TIMING 的顯示週期
      之後把這一場的鍵改對。
    - 補幀的防護觸發後記帳沒有跟著改：下一格會再顯示一次真的那一張、合成那一格晚一格才出現，LDIAG 也多記一次 lateShift
      （穩態每 10 秒 0～1 次）。
    - 半速時 `<host>` 的 v2 LATCH 會吃到「晚一格才顯示」的影像的折返樣本、往反方向修（slips 每分鐘 9～16 次，全速 3～5 次）：
      client 認出這種影像不回報，或半速改用 v3，擇一評估。
    - 補幀那幾個 pass 的 GPU 工作正好跨過頭盔合成器的那一段：配戴的兩場 runtime 重投影 0.11～0.23%（全速 0.01%）。
      合成那一張不急，可以等合成器那一筆做完再開始。
    - 半速的驗收不能看 `[VIPLE-VR-MTP10]` 的 repeat／skip（晚一格才顯示的影像看不出來），要看 LDIAG 的
      `lateShift + 2×late + 2×gap + early`；補幀開著時 `mismatch` 大多是同一張影像的第二次發布、`heldMiss` 與 `age` 的意義也不同。
    - 小洞：顯示 90 Hz 時半速不生效但補幀照開（白做 GPU 工作）；判斷前後兩張連不連續的基準是函式層級的 static、開場第一筆
      間隔異常時整場不合成也沒有警告；第二張 render 失敗時仍然 release。
    - 注視點**關著**時，補幀估位移的 pass 把「正前方」當成影像正中央（這台頭盔實際在左眼 (0.582, 0.398)、右眼 (0.415, 0.408)），
      轉頭時頭部轉動的位移預測最多差到 2 格，靜止的景物可能被估出不存在的位移。目前使用者都開著注視點、沒有踩到。
      做法：不論注視點開關都把真的中心傳下去，只用斜率表示開關；改完要另外在頭盔上存圖驗。
    - 審查提的其他小項：client 第一次用到注視點時印一行還原用的中心（左右眼各一組），之後不必靠存圖就能核對；補幀估位移
      兩眼共用左眼的視角總和（差 0.2～0.5%，不到一格）；還原時每眼靠鼻側最外面一欄的雙線性取樣會混到另一隻眼（補幀的下半有夾、
      上半與單獨還原的 pass 沒有）；`vrlaunchparams.h` 檔頭說 relay 共用 `toQuery()`，實際 relay 不要求 VR。
    - 經 Tailscale 時半速的自動位元率下限跟著減半（約 2.5 Mbps，每張影像的位元數和全速在下限時差不多）；位移估計在這種
      畫質下會不會把壓縮雜訊當成位移，沒有驗過。
    - 合成那一半在快速移動的物體邊緣有碎塊與鋸齒（位移場是 1/8 解析度）；配戴看起來如何、要不要再處理，等使用者看過。
  - **`<host>` 直通時的兩種時序（等遊戲這一格／多一格；`steam_frame_client.md`「host 直通時的兩種時序」）**：10-08 記的
    「一場半速串流整場 MTP 高 13 ms、原因未查」就是落在多一格的那一種。結構已查清，進出的規則還沒有直接觀察到。待做：
    不改程式的實驗（儀表板開著啟動、用合成的 MENU 鍵關掉確定進入多一格，再依序暫停遊戲行程 35 ms／150 ms／1.5 秒）；
    server 把 timing ring 裡已經有的節流參數、傳入旗標、預測秒數印出來；之後每一場的紀錄都記狀態（`presentPhase` 中位數
    約 3.5 或約 0.77 ms）；無人頭盔場次的腳本收尾改成先結束遊戲再結束 SteamVR（才拿得到 SteamVR 自己量的遊戲 CPU／GPU 時間）。
    要不要把那一格拿回來（60 Hz 輕負載約 12 ms；120 Hz 重負載時留著反而沒有 fence 晚到的問題）等同場對照再定。
  - 頭盔端 dmabuf 匯入失敗會讓 client 崩潰（目前只有 10-bit 會觸發，已擋掉）：要有除錯版才能定位崩潰點。
  - LATCH 帶線上的幀號（補過包的幀不該進相位量測）；CLIENT_TIMING 仍只走 ENet（不急）。
  - 單一路徑的影像送出也改成非阻塞＋過期丟棄（Windows 對送不動的 Wi-Fi 網卡一次會卡 10 秒；多連線沒啟用時仍是舊行為）。
  - USB 網路（頭盔 NCM gadget ↔ Windows UsbNcm）一有 UDP 流量就卡死，觸發條件未定位；`pnputil /restart-device` 不可靠
    （第二次留下 Port Reset Failed，要實體重插）。
- **下次 release notes 要寫一次**（`docs/releases/` 的 v2.0.318、v2.0.338 都還沒寫）：Android 自 2.0 起 release 套件是 `com.piinsta`，先前出貨的 debug 套件是 `com.piinsta.debug`（「VipleStream (Debug)」）。兩者是不同 app，不會原地升級：要安裝新版、重新配對，再自行移除舊的 Debug 版。簽章金鑰遺失就無法再發可覆蓋升級的版本（位置見 `docs/building.md` §2.4，這裡不寫路徑）。
- **M1a 後續（不擋 M2a）**：
  - `encode_run_sync` 沒有 VR 標記（Windows 全走 async，暫不影響）。
  - recovery=intra 的協商依據是「probe 選到 Windows NVENC」，不是 `NV_ENC_CAPS_SUPPORT_INTRA_REFRESH`；沒有 IR 的 NVENC 會退回 IDR（已處理 cooldown 內的補送），M1b 改看實際能力。
  - STATS 的 `staleCount` 等 M1b 時鐘對映。
  - **觀察（非 M1a，stream-quality 範疇）**：一般 session 的 QUIC 視訊在開場幾秒有丟包爆發，ABR 從 30–35 Mbps 連砍到約 5 Mbps（reset+IDR）再回升；22:38 與 23:40 兩次對照模式相同，屬既有行為，值得另開一輪查 BBR 起步。
- **M1b 過程發現的既有問題（非 VR）**：
  - 服務執行檔：zip 自我更新會在服務停掉之後換掉 `tools\viplestream-svc.exe`。NSIS 安裝現在把 ImagePath 寫成有引號，重跑安裝也會改正舊的沒引號路徑；自我更新不會改登錄裡的引號。
  - client CLI 對「已存在但輪詢中」的 host 發 `stream`：輪詢執行緒被停掉時印 `Aborting timed out request`（其實是 QThread::exit 結束巢狀 QEventLoop，非逾時）；配對遺失時 CLI 停在需要配對、沒有明確錯誤。
- **M2a 後續**：
  - Linux 的 `-O3 -flto` 從未生效（Ubuntu／KDE SDK 的 qmake 開 `force_debug_info`，release 用 `QMAKE_CXXFLAGS_RELEASE_WITH_DEBUGINFO`，實際 `-O2 -g`；x64 AppImage 也是）。要改就得動已出貨 AppImage 的程式碼產生，另案評估；`CONFIG+=disable-lto` 目前在 Linux 沒作用。
  - **錄動態內容的 decode-bench 樣本**給 PoC-3b：靜態桌面的 P 幀幾乎是空的，掉幀／破損後的恢復不具代表性，要改錄持續變動的內容（影片、遊戲、移動的視窗）。
- **Frame 實機（2026-09-28 到手；Day 0／Day 1 結果與 G-α 凍結根因見 `steam_frame_client.md` §7.4／§7.5）後續**：
  - **NVENC level／tier 固定**（`nvenc_base.cpp` `pin_level_for_reconfigure()`，ABR 降碼不再改 VPS/SPS；Windows 已部署，下列驗證項有沒有逐一做過待核對）：驗 `[VIPLE-ABR] NvEnc: pinned …` 出現、ABR 降碼後 `--dump-bitstream` 的參數集不變、Frame 不再出現 `parameter sets changed`；另確認 NvEncReconfigureEncoder 接受明確的 level／tier（被拒時退回自動選擇重試一次，log `reconfigure rejected with pinned level/tier`）。AMF／QSV 與 AV1 的 level 固定未做。**Linux host（FFmpeg `hevc_nvenc`／`h264_nvenc`）沒有覆蓋**：審查實測（RTX 3060）tier 同樣隨碼率翻轉，而且 FFmpeg nvenc 在 CBR 下 SPS 的 VUI 帶 HRD（`bit_rate_value_minus1`、`cpb_size_value_minus1`），**每一次** ABR 調整都改 SPS → Frame 的 client 每步都重建 decoder；要在 avcodec 路徑給明確 level／tier 並拿掉 HRD（或 client 改成只比對會影響解碼器的欄位，但哪些欄位會觸發 iris source change 要先驗）。
  - **§SF-PARAMSETS 的已知競態**：client 丟掉參數集改變的 IDR 後向 server 要 IDR，若落在 §S.19 IDR cooldown（1500 ms）內會被壓掉，要等 §FRZ-WATCHDOG／連續丟幀上限（1.3–2 s）才恢復。server 固定參數集後就不會觸發；要徹底解，可讓 ABR 降碼的 forced IDR 也更新 `last_idr_emit` 並豁免降碼後第一個 client 請求，或把被拒的 IDR 暫存給新 decoder。
  - **FFmpeg v4l2m2m 的 source change**：解析度不變時只送 `DEC_CMD_START`，iris 需要 capture 重新 STREAMON；capture 的 dequeue 用 `timeout -1`，driver 停住時 decoder 執行緒永遠出不來（連 session 都結束不了）。client 已用 §SF-PARAMSETS 繞開；長期考慮在 manifest 對 cgutman FFmpeg 補 patch（完整的 capture 重建＋有限 timeout）。
  - **β／rc 的 OpenXR 包裝形態**（2.0.2 起先以 `install-steamframe.sh` 的不隔 PID 啟動器上線，見 `steam_frame_client.md` §5.1；
    下面是長期方向）：Flatpak 內 SteamVR IPC 因 PID namespace 出錯，曾讓 Frame 的 SteamVR 重啟（`finish-args.md` §6）。`xr-probe` 要在 `FORM_FACTOR_UNAVAILABLE` 時依規格重試、退出前給 runtime 收尾。manifest 的 SteamVR 路徑（`xdg-data/Steam/…/SteamVR`、`~/.steam`）在 Frame 上都不對（實際在 `/opt/steamvr`），M3a 一起收窄。
  - **Linux 的 `[VIPLE-INPUT-STALL]` 誤報**：非 Windows 一律當作有輸入，PlVk 在 Pacer 執行緒繪製時主迴圈閒置就被記成停頓；要改成用 SDL 事件時間判斷或只在 Windows 啟用。
  - **多路徑（使用者 2026-09-29 指示：G-α 後再精進）**：量測式選路（§MP-MEASURE、§MP-SINGLE-AVAIL、client §MP-FAST-STALL 等）已上線，picoquic 多 available 時 per-path queue 餓死的根因已修（fork 4abcb195 §MP-PERPATH-WAKE／DG）。**待做**：在此基礎上恢復探測式品質換路（§MP-PROBE）並評估是否拿掉 §MP-SINGLE-AVAIL；standby 路徑的活性訊號（保活／探測）讓 §MP-FAST-STALL 每次都成立；接手後偶發 §Q-FAILOVER-PROMOTE 來回；使用者指示判斷一律看連線狀態、不綁特定硬體。另觀察：復原後 §Q-FAILOVER-PROMOTE 與 client REGAIN 駐留互拉造成影像在兩路徑間來回（既有行為）。待做：上述三項實測、接手偵測、Android（Pixel 5）回歸。
  - **msm 核心錯誤回報 Valve**：`drm_gem_prime_fd_to_handle` → `msm_gem_import` 失敗的清理路徑 `drm_gem_put_pages` NULL deref（SteamOS 6.18，trace 在 `galpha-20260929-r2b\B2b-kernel-oops.txt`）；client 已用 §SF-DMABUF-CACHE 避開。**2026-10-03 PCVR 第三輪再踩一次**（XR 影像路徑當時沒用快取、每幀匯入；這次整台頭盔卡死、只能強制重開），快取已改成 PlVk／XrVideo 共用的 `PlvkCommon::DrmTexCache`。核心這邊：上游 `e6863b085606`「drm/msm/gem: Fix dma_buf import error paths」（v7.3-rc1 起，沒有 stable 標記）已修，回報資料與 6.18 回移 patch 在本機 `scripts/benchmark/results/frame-msm-oops-report/`，由使用者回報 Valve。
  - **CLI 參數會被存成設定**：`Session` 開始時 `save()`，`stream --quic` 等覆寫會留在設定檔（上游行為）；是否改成 CLI 覆寫不寫回，待決。

### §B-NVOF autotier 判斷標準

PixArk 20+ 分鐘測試後看 log：
- `[VIPLE-VKFRUC-NVOF-PROF]` 每 60s 一筆 → `drop%` 接近 0 且 `chain_mean` < 2ms → **OK**
- `[VIPLE-VKFRUC-TIER]` tier 穩定在 T3-T5 → **OK**
- 若 `drop%` 高或 tier 頻繁 demote → 需 Option E (NVOF skip 機制)

### §B Phase B 下一步（需換測試機）

需要一台「D3D11VA HEVC HW decode 可用、Vulkan video decode HEVC 不支援」的 AMD 機器：
1. 串流 HEVC → log 出現 `initializeCompositeD3D11 OK` + `B7 first frame imported`
2. 連續 60 秒不出錯 → 進 B9 (FRUC chain + present)

### §Q MP-QUIC 剩餘待做（主體已 ship v1.5.202，完成史見 git log + memory）

| # | 項目 | 優先級 | 狀態 |
|---|---|---|---|
| Q.r5 | Android 多路徑實機驗測 | **P2 (hw-bound)** | ⚠️ 阻塞。Pixel 5 無 SIM (gsm.sim.state=ABSENT) → cellular 不可用；gnirehtet v2.5.1 在 Android 15 (API 35) VPN 建立失敗。**單路徑已驗 OK (v1.5.202 Pixel 5 實機 adb)**。需 ①插 SIM 走 WiFi+cellular 或 ②換 Android 12-13 裝置 |
| Q.r11 | 遠端高碼率 ABR | **P3** | 遠端 WARP/Tailscale 單路徑碼率須 ≤ 路徑可承載 (~8-15 Mbps)。若要更高碼率穩定 → 評估自適應 bitrate（client 偵測持續丟包 → server 動態降碼，兩端工程量中大）|
| Q.r12 | §Q-PERF 殘餘候選 | **P3** | v1.5.233 盤點留存：server 送端 fromAddr 來源綁定（WSASendMsg+PKTINFO，多介面送端成立）、audio failover 冗餘（scheduler 死碼活化或移除）、FEC parity 自適應（4+0/4+1/4+2 依 loss）、lossStatsThread 退出後不重生、session map 純 IP key 衝突、UDP socket SO_RCVBUF/non-blocking |
| Q.r13 | 驗測基礎設施 | **P2** | failover_test_auto.ps1 加 log 收集、斷言、位址參數化；host 端丟包注入改經 SSH 在 host 操作 |
| §SC-ID | §SC-HID Steam Controller 轉發 Round 2 收尾 | **P3 (hw-bound)** | Round 1 四根因修復已隨 v1.5.270／v1.5.271 發佈（Windows Puck、Linux 藍牙／USB、Android USB-C 皆驗過；完成史見 git log）。**Round 2 剩**：feature 回應改 RELIABLE（三份 common-c 同步）、控制器直連時 0x87 SET_SETTINGS 的 ack 由 client 合成（現在 host Steam 每次多等 400 ms 閘控逾時）、session 起始 ring backlog 延後 flush（host 在 client passthrough 就緒前不 flush，現在會有約 10 行 `forwardFeatureRequest: no device open`）、Steam Virtual Gamepad 抑制只在實機看到多一支 X360 才做；`write stats` 的 `drvVer` 位元組順序（source 已修，是否已隨建置生效待核對）；串流 B（本機 Steam 退出）未跑（選配）。Android 藍牙 SC 不可行（HOGP，平台限制），可再探 gen-2 是否另有 Valve 自訂 GATT 服務（SDL `HIDDeviceBLESteamController` 走 `100F6C32-…`）。diag 腳本在 `Sunshine/src/platform/windows/sc_hid_driver/diag/`（`sc_hid_probe.ps1`、`sc_hid_host_check.ps1`）；driver 簽章與 build 防呆（`check_schid_driver_fresh.ps1`）已完成 |
| Q.r16 | review batch 2 已知殘留（驗測觀察項） | **P3** | **驗測 PASS (2026-06-16)**：L1 30s smoke ✅、L2 R.3 firewall ✅、L3 kill+reconnect×3 ✅。殘留觀察項（不阻 commit）：①S5 stats 快取 idle 凍結（§K.10 log 顯示舊值，診斷限定）②invokeRecvHandler heap alloc per datagram（可改 shared_ptr+atomic swap）③LiGetEstimatedRttInfo 無鎖讀 peer（pre-existing TOCTOU）④A1 tick 在 video 全死但 control 活時仍 ramp（既有假設）|

備註：standalone cmake configure picoquic（除錯 picoquic 本身）需 pkg-config + OpenSSL dev headers；一般走 build script 不需。

### §SLIM Vulkan Native RIFE fix

lazy fetch 兩條路徑都已接 ModelFetcher（見總覽 §SLIM）。還沒做過的驗測（待核對）：清 `%LOCALAPPDATA%\\VipleStream\\fruc_models\\` → registry vkfrucEnableNativeRife=true → stream → 預期看 [VIPLE-MODELFETCH] download flownet.bin 5-10s + SHA-256 OK + RIFE init success

### §M.2 Session Ownership（已完成 → git log；僅存 deferred 驗測）

四項修復已 ship（b83c9807 + d56d2e8a / v1.5.246），L1/L2(R.3)/L3 驗測 2026-06-16 全過。**唯一 deferred（低）：** 雙使用者並發 VM 驗測 — 雙 user account + per-user service（不同 port）+ Xdummy per user + 兩 client 同連確認 display/audio/input 不串擾。

### §N.5 Android 檔案傳輸驗測

- Send 小檔 → 看 `[VIPLE-XFER]` server log 確認 chunk 正確收到
- Receive listing UI 路徑是否需要調整

---

### 2026-11-22 凌晨：v2.0.263 無人驗證＋回歸框架首輪（v2.0.265）

回歸框架第一次真的跑場次的結果已核過，通過的項目從這裡刪掉（開場 IDR、熱點開關、2D 丟包與 IDR 間隔、幾場 VR、Linux x64 在容器編得過）。

還沒做完的：
- §VR-ABR-RESTORE-STEP 的分步拉回這場沒走到（被既有的 6 秒規則先擋下），只有單元測試驗過。配戴確認體感（連同 §VR-ABR-CUT-NO-RAISE）。
- 開場少送的那張 IDR 只改了 `encode_run`；`encode_run_sync` 沒有對應狀態，未改。
- BW2-1 的「unrecoverable ≤ 5」門檻不現實（兩條各送一份、共用程序限速）。host 送出端降碼已做成 §ABR-LOCAL（`42e460f2`）。門檻等用 `--baseline` 量過再定。
- V-1b（兩條各丟 1/3）整場放棄 30 張、注入期間 0 張，門檻待基準。
- 開發機當 server 的案例（H-2、H-3、*-dev）這一輪沒跑。
- 頭盔輸入（鍵盤重開、失焦多按一下）測試腳本點不到，**要配戴確認**。

### §LOGDROP 匿名 log 收集（2026-11-25，v2.0.278 已提交）
收件端 `tools/logdrop/Code.gs`（Apps Script → 使用者雲端硬碟），同意制＋匿名安裝 ID。已做：Android 眼鏡（首次詢問、設定頁開關、診斷完成與眼鏡串流結束自動上傳、診斷頁「立即上傳」）、server（`log_upload=ask|enabled|disabled`、首頁詢問卡、疑難排解頁、串流結束與異常結束後自動上傳）。
- 已驗：Pixel 5 首次詢問／設定頁／診斷自動上傳（遮罩讀回確認）；host 2.0.278 的 upload-status、consent、手動上傳、串流結束自動上傳。
- 未驗：server 首頁詢問卡與疑難排解頁的畫面、異常結束（`crash`）觸發、眼鏡串流結束（要眼鏡）、Linux server。
- 待做：其他平台（Windows／Linux client、Steam Frame、Android 一般串流）。
- 2026-11-26 §LOGDROP-ASYNC：手動上傳改在背景執行緒、完成才回應（網頁介面不再卡住；重複按回 busy）。**未驗**：host 上實際按一次。
- 2026-11-27 匿名 log 分析（73 份，報告 `temp/logdrop_1127/ANALYSIS.md`）。已提交（v2.0.307 起），還沒驗：Linux client 上傳只有 `log unavailable`（log 路徑另存 `s_LoggerFilePath`，不靠 fd 開檔後的 `fileName()`）；遮罩漏掉不到 3 字的配對裝置名稱（`owner=`／`prior_owner=` 欄位一律遮）、熱點名稱改只印長度。第二批（v2.0.307）：NVENC／VR-DRV／多連線狀態等統計降頻或改摘要、顯示器查詢失敗每 60 秒最多一行、503 分「沒有顯示器」與「沒有 encoder」、新增 2D `[VIPLE-CAP] 10s`、音訊初始化失敗的端點診斷、cwnd LOW 改相對門檻、時鐘偏移過大時 oneway=n/a、探測失敗改 info、系統錯誤字串轉 UTF-8；client：輸入停頓堆疊只印第一次、WoL 一行、EXTDISP 只在真的變更時處理、NET10 加 dups、VITURE renderRot 加夾角統計；logdrop：檔頭 `# summary`／裝置 GPU／crash 原因、session-end 上限 512 KB、Android logcat 白名單、client crash 後 flush 並記 .dmp 檔名、收件端標 invalid（`tools/logdrop/Code.gs` 要部署才生效）。VR 場次已在 host 確認新格式；2D 的 `[VIPLE-CAP]`、Android、logdrop 上傳內容未驗。§ENC-PACE 與短輪詢已做並量過（v2.0.311／v2.0.312，`bd3113b2`、`41bdce10`）：靜態 2D 能跟上要求的幀率。**待使用者決定**：多路徑慢路徑降級、顯示器還原失敗的 fallback、RESTORE_PENDING 非同步、QSV（§QSV-ABR 已進程式，還沒有裝了 QSV 的主機 log 能驗；要在開發機驗得先同意把虛擬顯示器暫時改綁到有 QSV 的那張卡）。

### §REVIEW-1127 全面審查（2026-11-27，v2.0.314／v2.0.318 已提交）
報告與核實在 `temp/review_1127/`（不入 git）；修正內容看 git log。11-27 已逐項實機驗證（手法見記憶 reference_verify_toolkit_1127）。
- **下次 release notes 要寫**：client 自我更新自 v2.0.285 一律失敗（已修，裝了 2.0.285 的人要手動更新一次）；沒設 PSK 的 relay 不能遠端 /launch／/resume／/cancel；首次設定依 origin_web_ui_allowed（預設 lan＝區網可、外網不行）；同時兩筆待配對時網頁 PIN 會被拒；Android dev 更新改用 `CliStreamActivity --es dev_update_url`。
- **沒驗到**：Android 9～12 的 USB 權限廣播（手邊只有 Android 14，系統本來就擋）；Steam Controller 閒置放慢輪詢（開發機沒有實體 SC）；正式版自我更新的網址檢查（要有比目前更新的 release 才走得到）；只在故障時才走的路徑（NVENC 拆除卡住逾時、擷取錯誤有限次重試、RTSP 越界／大小上限、JNI 配置失敗）。
- **觀察中**：Windows client「連線不佳」提示 11-27 有兩輪沒出現（事件沒送到處理函式），之後 7 輪都正常、重現不出來；留了診斷 log（推送失敗才印、處理端一行）。
- **原有行為，要不要改另議**：client 異常斷線後，閒置看門狗 60 秒只釋放 server 狀態、不關遊戲（/cancel 才關）；log 遮罩對 3 字以上的名稱會遮到含有該名稱的較長單字的一部分（多遮、不外洩）。
- **沒做（要協定兩端或實機）**：配對 PIN 位數／明文、密碼雜湊升級、relay PSK challenge 與 client 驗 relay 憑證、經 relay 的 /serverinfo 收斂、QUIC 收包改通知、頭盔補幀拆兩段、DirectML 補幀同步。

### §VK-MULTIQ client 端多條解碼佇列＋多顆 NVDEC 平行解碼（2026-12-02 記，暫緩）
- 現況：VkFrucRenderer 每個 queue family 只建 1 條佇列並照實回報 `qf[i].num=1`（2.0.384 修 FFmpeg 9.x 輪替佇列取到 NULL 的當機）。
- 想法：client 同時要解兩路影像時（例如一卡一眼若改成每眼一路送出），在有 2 顆 NVDEC 的卡（RTX 5080／5090；5070 Ti／5070 只有 1 顆）上建出多條解碼佇列、正確回報條數並處理鎖，讓兩路平行解碼縮短延遲。
- 待確認：一個 VkDevice 開多條解碼佇列時驅動是否真的分到兩顆 NVDEC（需 5080 以上實機量）；一卡一眼目前兩眼是否合成一路送出。單路串流沒有收益，不做。

## 舊小節的剩餘項目

- （2026-11-18 深夜，§MEDIA-FILEOPS）檔案管理（host 端 `/viple/media/op`、`opstatus`、`opcancel`，要 server 設定 `media_write`（預設關）才可寫）。**沒驗**：外接儲存裝置、跨磁碟區移動、Linux server。
- （2026-11-18 深夜，§VIDEO-LASTPLAYED）對使用者一律稱「播放項目的選取狀態」。

### §UPSCALE-2D client 端空間放大（2026-12-02，2.0.386）

- **做了什麼**：串流解析度低於視窗／螢幕時，Linux Vulkan（`plvk.cpp`）品質模式改用 3-tap Spline36＋對比自適應 CAS（獨立顯卡）或 Catmull-Rom＋CAS（內顯）；平衡模式用 Catmull-Rom、不掛 CAS；關閉＝原本雙線性。**開補幀時 Linux 走 VkFrucRenderer 自己的 present**，因此 `vkfruc.frag`／`vkfruc_interp.frag` 也依同一個設定改成 Catmull-Rom／Catmull-Rom+CAS（push constant 第三格）。Windows D3D11 未開補幀時用 Catmull-Rom YUV shader，FRUC 最終 blit 用 Catmull-Rom（品質再加 CAS）。只有來源 < 目標才啟用，等比／縮小仍走原本線性路徑。設定頁「放大品質：品質／平衡／關閉」（預設品質），效能浮層多一行「放大: …」。
- **量測**（本機、`temp/u4/`）：REMNANT 720p→1080p @8 Mbps，離線 VMAF 雙線性 51.40 → Spline36+CAS（抗振鈴 0.8）62.99、Catmull-Rom+CAS 62.29。每幀 GPU 成本（libplacebo 同參數、1440p）：CachyOS GTX 1660 Ti 雙線性 0.082 → Spline36+CAS 0.525 ms（+0.44，達 <1 ms 目標）；開發機 Intel UHD 雙線性 0.55 → Catmull-Rom+CAS 2.65 ms（+2.1，未達 <1 ms，但仍在 60 fps 預算內）。EWA Lanczos 在 Intel 要 16.8 ms、Spline36 4.8 ms，因此內顯改用 Catmull-Rom。
- **實機**：CachyOS 2.0.387 連 host，1280x720 串流到 1920x1080 全螢幕（REMNANT 主選單）；效能浮層顯示「放大: Catmull-Rom + CAS」，關閉模式顯示「bilinear」；client log 有 `[VIPLE-UPSCALE] Vulkan FRUC present: mode=2/0`。Windows 2.0.386 同一畫面顯示「Catmull-Rom + CAS」。截圖 `temp/u4/u4cachy3_full.png`、`u4cachy_off2_full.png`、`win_quality_menu_window.png`。
- **還沒做**：Windows 2.0.387 的第二次實機（host 重啟後連線被舊 session 擋住）、EGL／DRM（非 Vulkan fallback）仍為雙線性、Android client、macOS。VR 的 `xrvideo.cpp` 原本就是 Catmull-Rom（注視點路徑另有 CAS），這次沒有改。

### §UPSCALE-AUTO 依實測成本選放大檔位（2026-12-02，2.0.392）

- **為什麼**：§UPSCALE-2D 的 `15afb724` 用「獨立顯卡／內顯」挑放大器，違反「功能依量到的訊號自動調整，不可用硬體類型判斷」的原則；而且 Intel 內顯的 Catmull-Rom＋CAS 實測 2.65 ms 未達 <1 ms 目標。
- **做了什麼**：新增 `upscale_auto.h` 的共用 Selector。串流開始或解析度改變時，從最高畫質檔位往下，每檔實際跑 10 幀（丟掉前 2 幀暖機）並用 GPU timestamp 量成本，選「≤ 預算」的最高檔位。預算＝幀間隔 6%（60 fps 1.0 ms、120 fps 0.5 ms）；理由是放大只是一個後處理 pass，留 94% 給解碼／FRUC／present。之後持續監看：連續 90 幀超過預算 1.15 倍就往下調；連續 900 幀低於 55% 才試著往上，失敗退回並冷卻 60 秒。
- **量測方式**：libplacebo（`plvk.cpp`）用 Vulkan timestamp 夾住 `pl_render_image`，因 render pass 含 tone map／dither 固定成本，先量雙線性基線再相減；VkFruc present（`vkfruc.cpp`）在每個放大 render pass 前後寫 timestamp 並加總；D3D11（`d3d11va.cpp`）用 `D3D11_QUERY_TIMESTAMP` 夾住放大 draw。量不到 timestamp 時不用顯卡型號猜，退回保守的 Catmull-Rom（無 CAS）並在 log 說明。
- **檔位**：libplacebo EWA Lanczos＋CAS → Spline36＋CAS → Catmull-Rom＋CAS → Catmull-Rom → 雙線性；VkFruc 與 D3D11 這兩個後端只實作後三檔。設定頁「品質」＝自動（上限最高）、「平衡」＝上限 Catmull-Rom、「關閉」＝雙線性；效能浮層顯示檔位與「量到的成本／預算」。
- **實機**：
  - 開發機 Intel UHD（D3D11 直繪，720p→1080p 全螢幕 60 fps，`temp/u5/win_direct4.log`）：預算 1.00 ms；Catmull-Rom＋CAS 量到 0.497 ms，直接選用；steady 0.494～0.496 ms。FRUC 在這台被自動停用（`RATIO10 mode=OFF`），所以 D3D11 FRUC blit 分支只驗到編譯、沒有實機量測。
  - CachyOS GTX 1660 Ti（VkFruc present，720p→1080p 全螢幕，FRUC 開、來源 30 fps，`VipleStream-1796197421.log`）：預算 2.00 ms；Catmull-Rom＋CAS 5.15 ms 超過預算 → 退到 Catmull-Rom 0.992 ms 選用，steady 1.49～1.53 ms。浮層截圖 `temp/u5/cachy_fruc9.png`。
  - CachyOS 同一台、FRUC 關（來源 60 fps，`VipleStream-1796197478.log`）：預算 1.00 ms；CAS 初次 0.657 ms 選用，steady 升到 1.583 ms 後自動往下調到 Catmull-Rom 0.759 ms，steady 0.71～0.73 ms。浮層截圖 `temp/u5/cachy_plvk.png`（檔名沿用，實際仍是 VkFruc present 路徑）。
- **沒實機走到的分支**：libplacebo（`plvk.cpp`）的 Vulkan timestamp 量測只驗到編譯與共用選擇邏輯，CachyOS 與開發機的預設 renderer 都沒走這條；D3D11 FRUC blit 也因 Intel 內顯自動停用 FRUC 而未實測。
- **還沒做**：EGL／DRM fallback、Android client、macOS 仍固定雙線性；VkFruc 與 D3D11 沒有 EWA Lanczos／Spline36 檔位。

### §VK2 VkFruc present 的放大＋CAS 改成 compute（2026-12-03，2.0.406）

- **為什麼**：開補幀時 Linux 走 VkFruc 自己的 present。U5 在 GTX 1660 Ti、720p→1080p、補幀開，Catmull-Rom＋CAS 量到 5.15 ms，選檔器退到 Catmull-Rom 0.992 ms。`cas()` 呼叫 5 次 `catmullRom()`，buffer 路徑每次又是 4 次軟體雙線性。負權重會讓那組 4-tap 塌成雙線性，並不是 4×4 Catmull-Rom。
- **做了什麼**：新增 `vkfruc_upscale.comp`。workgroup 16×16，32×32 shared tile 做真的 4×4 Catmull-Rom；CAS 的中心與上下左右各算一次，五次共用同一組小數權重，寫進 RGBA16F，再用 `vkfruc_blit.frag` nearest 貼上 swapchain。tile 蓋不住或裝置不支援時退回原本的 fragment shader。fragment 的 `cas()` 改成 5 次 `sampleBilinear`，與塌掉的舊公式像素相同。D3D11 shader 沒改。
- **畫質**（合成圖 160×90→240×135，numpy，不是實機截圖）：舊 4-tap 與雙線性像素相同（PSNR 99 dB）。fallback 的 5 次雙線性 CAS 與舊 5 次 4-tap CAS 像素相同。compute 的真 CR＋CAS 對舊畫面：高頻圖 PSNR 29.99 dB、SSIM 0.989、平均絕對差 0.023；柔化後 PSNR 33.14 dB、SSIM 0.991。RGBA16F 相對 fp32：PSNR 79.73 dB。分數 0.3 的單點：一維立方權重 0.8155；二維真 CR 0.665，舊 shader 與雙線性都是 0.490。
- **實機**（CachyOS GTX 1660 Ti，AppImage 2.0.404，borderless，1280×720→swapchain 1920×1080，補幀開，預算 4.00 ms）：選到 Catmull-Rom + CAS。probe 0.492 ms，steady 0.600 ms。浮層同一行。第一輪 exclusive fullscreen 的 swapchain 是 1280×720，沒有放大，不算。桌面截圖寬 2640，串流視窗在左側；遠端 Desktop 畫面是黑的，不能拿來比畫質。
- **Windows**：`--no-bump` 編成 2.0.406，`VipleStream.exe --help` 兩次結束碼 0。這台預設 D3D11，這次沒有在 Windows 上量 VkFruc。
- **還沒做**：沒有實機畫面可做 PSNR。EGL／DRM、Android、macOS 不走這條 compute。

### §VKFIX 補幀幀與真實幀放大一致（2026-12-03，2.0.408）

- **為什麼**：§VK2 審查。SW single-cmd（`renderFrameSw`）補幀幀走 compute 真 Catmull-Rom＋CAS，真實幀固定走 `vkfruc.frag`（CAS 塌成近似雙線性），串流小於視窗、檔位 ≥ Catmull-Rom 時 [補幀, 真實] 一銳一軟交替；SW async（partC）同樣真實幀固定 fragment。另外 `m_UpscaleMode<=0`（1:1、縮小、雙線性檔、關閉放大）時 compute 照跑，白做一次 RGBA16F 讀寫＋blit。SW single-cmd 也完全沒寫放大 timestamp，選檔器停在試探、量不到成本（2.0.404 實測 log 只有 `probing tier=Catmull-Rom + CAS`，沒有 `selected`）。
- **做了什麼**：`fastUpscaleUsable()` 每個 present 週期開頭算一次（含 `m_UpscaleMode<=0` 直接 false），補幀幀與真實幀共用。SW（single-cmd 與 async）真實幀在 chain 寫好 `m_FrucCurrRgbBuf` 時改走同一套 compute；HW 維持「`useCrgbForReal` 才可 compute，否則兩張都 fragment」。SW 補幀暫停時另錄 chain 的 Stage 0（NV12→RGB）再走 compute，開關補幀時放大數學不變。SW single-cmd 補上放大 timestamp（dual 時兩張都量，加總才是一個來源幀間隔內的放大成本；暫停時 Stage 0 也算進去）。新 log `[VIPLE-UPSCALE-PATH]` 每 5 秒印真實／補幀各走 compute、fragment 幾次與 `mixed_cycles`（同週期走不同路的次數）。shader 沒改；既有 .spv 與 Vulkan SDK 1.4.341.1 `glslc -O` 重編逐位元相同、.spv.h 內容相同。
- **實機**（CachyOS GTX 1660 Ti，AppImage 2.0.408，REMNANT，1280×720→borderless 1920×1080，主機協力補幀，host 2.0.398）：
  - HW 路徑（HEVC 硬解，使用者目前設定 `videodec=1` 走這條）：`real compute=150 | interp compute=150 | mixed_cycles=0`，持續 55 秒；選到 Catmull-Rom + CAS，probe 0.600 ms，steady 0.77～2.26 ms（只量真實幀那一張）。
  - SW 路徑（`--video-decoder software`）：`real compute=150～153 | interp compute=同數 | mixed_cycles=0`；選檔器現在量得到：一次 probe 1.201 ms 選 CAS（steady 1.23～1.98 ms，兩張加總），另一次開場 probe 14.48 ms（開場尖峰）退到 Catmull-Rom 0.873 ms。舊版 2.0.404 同條件沒有任何 `selected`。
  - 補幀暫停（Ctrl+Alt+Shift+F）：`VkFruc paused real frame: NV12->RGB only, compute upscale kept`；暫停後量到 2.49 ms（Stage 0＋compute，GPU 在低負載時降頻，雙線性 fragment 也量到 0.64～1.40 ms）超過 2.00 ms 預算 → 選檔器自動退到雙線性，之後 `real fragment=151, mode=0`。
  - 1:1（1920×1080→1920×1080）：`mode=0`，`real fragment=151 | interp fragment=151 | mixed_cycles=0`，compute 被略過，浮層「放大 bilinear」。
  - 補幀關閉（`--no-frame-interpolation`）：仍是 VkFruc SW、`frucMode=0`，沒有 FRUC buffer → `fast_ready=0`，全部 fragment；CAS 0.76～0.86 ms（預算 1.00 ms）。
- **已知差異（沒改）**：
  - 補幀關閉（`frucMode=0`）與 HW 路徑補幀暫停／單張 present 時，真實幀走 fragment（`vkfruc.frag` 的 5 次雙線性 CAS），開補幀時是 compute 真 Catmull-Rom＋CAS，所以開關補幀時清晰度會不同。前者沒有 RGB buffer 可讀；後者要在 HW 單張 present 也跑 NV12→RGB，牽動 VAAPI／ffmpeg Vulkan frame 的 layout 與 queue 交接，風險較高，這次沒做。SW 路徑暫停已一致。
  - SW 暫停＋native decode（只有 `VIPLE_VKFRUC_NATIVE_DECODE` 環境變數開才會走）時沒有 NV12 鏡像，真實幀退回 fragment。
  - 選檔器開場的 probe 會碰到尖峰（量到 14.48 ms），可能先退一檔，要等 900 幀＋60 秒冷卻才往上試；這是 §UPSCALE-AUTO 既有規則，HW 路徑也一樣。
- **沒驗**：呈現幀逐張畫質比對（client 沒有 swapchain 傾印；spectacle 截圖在 REMNANT 動態選單上被內容變化蓋過，高頻能量不能分出補幀／真實）；Steam Frame arm64（讀碼：裝置不支援時 `createFastUpscale` 失敗、`fastUpscaleUsable` 回 false，全部走原本 fragment）。

### 已排除（驗證後不再重查）

- **串流底部撕裂（最下一排像素重複好幾排、間歇）** — 2026-06-18 雙來源讀碼確認 **HEAD（6f2411f9）無此機制**。FRUC 整條（NV12→RGB buffer／warp `frameHeight`／interp 輸出 buffer／libplacebo override 貼圖／present crop／原生 `vkfruc_interp.frag`）高度全鎖同一個 `frame->height`（`vkfruc.cpp:6972-73 / 11394 / 8556`，`plvk.cpp:5421 / 6300-02 / 6331`）；warp `clamp(y,0,frameHeight-1)`（`plvk.cpp:2522-39`）+ interp.frag 正規化 UV 取樣 + `clamp(y,0,srcH-1)`→ 顯示高度永不超過 buffer 高度，無從複製。y-clamp 自 **v1.3.113** 就在；FRUC renderer 無任何 commit 在修此 artifact（「23X 後變少」非 code fix，推測係 §FRUC-XPLAT 後 block-match 不再是主力引擎）。唯一理論殘餘（某解碼器把 `frame->height` 報成 coded 1088）會是**每幀穩定**、非間歇，與症狀不符故排除。實修代價：無（不需改）。

## 鐵律（任何改動都不能破壞）

1. **Fallback 機制保留** — renderer cascade 失敗不能讓使用者 crash
2. **D3D11 renderer 是穩定主線** — Vulkan 仍標實驗性，J.5 切換前不改預設
3. **每個 Phase 都要有 baseline 對比** — 改動前量好基準
4. **build script 不能無聲帶舊 binary** — staging step 必須做 errorlevel-check
5. **版號唯一來源** — `version.json` + `build-tools/version.ps1`，不手改子專案
