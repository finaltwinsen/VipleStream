# Chrome 遠端桌面的串流管線研究與借鑑評估

> **日期**：2026-12-03。**性質**：唯讀研究，沒有改產品程式、沒有改協定。
> **對象版本**：Chromium tag `159.0.8154.7` 的 `remoting/`，以及它釘住的 WebRTC `a9a462f`（下文路徑寫成 `chromium/remoting/...` 與 `webrtc/...`）。本機另觀察了同版號的正式安裝（Windows host）。
> **可信度標記**：**【源】**這個版本的原始碼（含原始碼註解）證實；**【二】**公開文件、文章或協定常識；**【測】**本機唯讀觀察（安裝檔字串、行程與效能計數器、事件記錄的分類統計）；**【推】**由前三者推斷，沒有直接證據。原始碼與二手資料衝突時以原始碼為準。
> Web client 與 Google 雲端服務沒有開源，凡是講到它們的地方一律是【推】。
> 研究底稿在 `temp/agents/1203/crd/`（A～G 七個面向）；本文是彙整後的結論。行號是這次讀到的版本，之後可能漂移。

---

## 1. 結論摘要

**一句話**：Chrome 遠端桌面（下稱 CRD）是「SYSTEM 擷取行程以 DXGI 讀回 CPU 共享記憶體 → 另一個低權限行程用**軟體** VP8／VP9／AV1 編碼 → 幾乎原樣的 libwebrtc（GoogCC、NACK、SCTP data channel）」的辦公桌面串流；預設 30 fps，畫面不動就不編，游標不進影像。

**和我們最根本的差別**：它的設計前提是「桌面大多靜止、CPU 夠用、瀏覽器能解」，所以把力氣花在「只處理有變動的區域」和「互動跟手」上；我們的前提是「畫面一直在變、要 60～244 Hz 與 VR」，所以走 GPU 零複製＋硬體編碼＋固定節拍。正式發行版的 CRD **完全沒有硬體編碼**（H.264 GPU 路徑預設沒編進去，`chromium/remoting/remoting_options.gni` L32【源】；安裝檔裡找不到 Media Foundation 或任何 GPU 編碼 SDK 的引用【測】）。它的編碼端技巧（active map、只轉換變動區、top-off）多半只在軟體編碼器上成立，不能直接搬。

**最值得借鑑的**（細節見第 4 節）：

1. **連線層的韌性**：斷線後 client 自動接回（CRD 是 10 秒 ICE 寬限；我們缺的是「所有傳輸都斷之後」的自動 `/resume`）、子行程監管的指數退避與永久錯誤碼、卡住偵測。
2. **把 host 端狀態送到 client 顯示**：CRD 每幀送擷取／編碼分段、碼率估計、RTT、擷取器身分；我們收斂成低頻彙總即可。
3. **桌面模式靜止時降頻出幀**（加上「補畫質收斂後才降」）：靜止 144 fps 桌面的線上底量推估約 5 Mbps【推，2D 沒實測過】，降到 1 fps 只剩幾十 kbps，client 解碼次數少約百倍。
4. **游標與影像分離**：形狀走控制通道、絕對模式由 client 本機畫；機制清楚，但要先量收益。
5. **在途量上限與編碼前跳幀**、**2D 也用逐幀單向延遲**、**換路時重設碼率上下限**、**依上一場起步碼率**。

**明確不適用的**：軟體編碼與速度檔位、固定 30 fps 排程、CPU 讀回加 32×32 差異比對、RDP loopback 簾幕模式、依賴 Google 雲端的訊號與 TURN、雲端逐場下發實驗開關、輸入觸發的擷取加速（我們的擷取本來就由畫面更新事件喚醒）。

---

## 2. Chrome 遠端桌面怎麼串流

### 2.0 全貌

```mermaid
flowchart LR
  subgraph D["remoting_desktop（SYSTEM，使用者 session，uiAccess）"]
    CAP["DXGI Desktop Duplication<br/>失敗單幀退 GDI"] --> STG["staging 讀回 CPU<br/>只複製變動區"]
    STG --> DIFF["32×32 區塊比對<br/>產生 updated_region"]
    CUR["游標監看<br/>形狀 100 Hz 輪詢、位置事件驅動"]
    INJ["SendInput 注入"]
  end
  subgraph N["remoting_network（LocalService，session 0）"]
    WRAP["WebrtcVideoEncoderWrapper<br/>空幀 2 s 保活、top-off"] --> ENC["libvpx / libaom 軟體編碼<br/>active map"]
    ENC --> RTC["libwebrtc：RTP/SRTP、NACK/RTX、GoogCC、pacer"]
    DC["SCTP data channel<br/>control / event / video_stats"]
  end
  DIFF -- "唯讀共享記憶體＋Mojo 中繼資料" --> WRAP
  CUR -- "CursorShapeInfo / HostCursorPosition" --> DC
  DC -- "輸入事件（含 client 時戳）" --> INJ
  RTC --> CL["Web client（未開源）"]
  DC --> CL
```

### 2.1 行程架構

**機制**【源】：Windows host 分三段。daemon（`remoting_host.exe --type=daemon`，SYSTEM、session 0）當 Mojo broker 並監管子行程；network 行程（LocalService、Low 完整性層級、自己的 window station）跑訊號、認證、WebRTC 與**編碼器**；desktop 行程（SYSTEM、`uiAccess="true"`，跑在使用者的主控台或 RDP session）負責擷取、輸入注入、游標、音訊、剪貼簿。架構文件描述的第四段「沙箱化的 peer connection 行程」只在企業版 host 預設啟用：`chromium/remoting/host/remoting_me2me_host.cc` 約 L2134–2151 `enable_peer_connection_process_ = is_corp_host_`；本機也只看到前三個行程【測】。

**畫面怎麼跨行程**【源】：擷取器配置的緩衝本身就是共享記憶體（`chromium/remoting/host/video_memory_utils.cc` `SharedVideoMemoryFactory::CreateSharedMemory()`），唯讀 handle 只在建立時送一次；之後每幀只傳 buffer ID、髒區、擷取時間、DPI（`ipc_video_frame_capturer.cc` `OnCaptureResult()`）。WebRTC 擷取器內部兩張緩衝輪流用（`webrtc/modules/desktop_capture/screen_capture_frame_queue.h` `kQueueLength = 2`）。本機觀察兩個行程各自的 IO 計數都約 12.5 KB/s【測】；把它解讀成「兩者之間只有 Mojo 控制訊息、像素不走管道」是【推】，與上述原始碼一致。

**為什麼這樣切**【源＋推】：network 行程在 session 0 拿不到互動桌面，擷取只能在使用者 session；能碰桌面的 SYSTEM 行程不碰網路，接觸不受信任資料的行程權限壓到最低。附帶好處是 session 切換時只換 desktop 行程（2.8 節）。

**代價**【源＋推】：擷取一定要 GPU→CPU 讀回；D3D 裝置在 desktop 行程、編碼在 session 0 另一個行程，無法共用 GPU 貼圖。這對 1080p30 辦公串流可以接受，對 4K 高幀率是結構性瓶頸。

**其他**：所有執行檔是 32 位元 x86【測】，軟體編碼也跑在 32 位元行程裡。

### 2.2 擷取與游標

**擷取 API 與退回順序**【源】：Windows 用 DXGI Desktop Duplication，外包一層全黑偵測，再和 GDI 組成「主＋備」（`webrtc/modules/desktop_capture/screen_capturer_win.cc` L28–56）。WGC 有編進去但 remoting 從不打開（全目錄沒有 `set_allow_wgc_*` 的呼叫）。`allow_directx_capturer` 由 network 行程先設 true（`remoting_me2me_host.cc` L2126–2133），desktop 行程再用**子行程**跑 `EvaluateD3D()` 覆寫（`chromium/remoting/host/win/evaluate_d3d.cc`、`legacy_interaction_strategy.cc` L236–244）。本機 host 的 debug.log 只有 DXGI 擷取的警告，間接證實實際走 DXGI【測】。

**DXGI 細節**【源】：
- 列舉**所有** adapter，各建一個 D3D11 device，複製自己擁有的輸出；個別失敗只記 log（`webrtc/modules/desktop_capture/win/dxgi_duplicator_controller.cc` `DoInitialize()` L255–314、`d3d_device.cc`）。原始碼對混合顯示卡**沒有任何處理**（grep `hybrid`、`EnumAdapterByGpuPreference` 等皆無）。
- `AcquireNextFrame(timeout=0)` 純輪詢，節拍交給外部排程器（`dxgi_output_duplicator.cc` L44–48、L206）。
- 讀回用一張重複使用的 staging 貼圖：每幀整張 `CopyResource`、阻塞式 `Map`，CPU 端只把變動區複製進共享記憶體（`dxgi_texture_staging.cc` L99–124；`dxgi_output_duplicator.cc` L255–261）。
- 變動區來自 dirty rect 與 move rect（move rect 的來源與目的都算重畫），兩張緩衝各自累積「自己上次之後」的變動（`DoDetectUpdatedRegion()` L321–406、`SpreadContextChange()`）。外層再用 32×32 區塊 memcmp 把提示區縮成真正變了的區塊（`desktop_capturer_differ_wrapper.cc` L202–237）。

**錯誤處理**【源】：`AcquireNextFrame` 出錯或初始化失敗 → 回 `ERROR_TEMPORARY`，這一幀改用 GDI 補；下一幀照樣先試 DXGI，並**整套重新初始化**（列舉 adapter、建 device、`DuplicateOutput`），沒有退避、冷卻或次數上限（`dxgi_duplicator_controller.cc` L165–262；`fallback_desktop_capturer_wrapper.cc` `OnCaptureResult()` L332–352）。`ERROR_PERMANENT`（session 0、錯的螢幕 ID 等）則永久改用 GDI。GDI 每幀檢查 input desktop，必要時 `SetThreadDesktop`（`win/screen_capturer_win_gdi.cc` L150–165）。

**游標**【源】：
- 不合成進影像：`remoting/host` 裡找不到 `DesktopAndCursorComposer`；Linux 的 GNOME／portal 擷取都要求游標以中繼資料提供（`linux/gnome_capture_stream_manager.cc` L207–228、`portal_capture_stream_manager.cc` L78）。
- 形狀：`MouseShapePump::OnMouseCursor()` 把 BGRA 點陣圖、熱點、DPI 包成 `CursorShapeInfo` 走 `control` 通道（`mouse_shape_pump.cc` 約 L58–105；`proto/control.proto` L81）。Windows 用 100 Hz 輪詢 `HCURSOR`，handle 沒變就不載圖（`host/win/mouse_cursor_monitor_win.cc` L34–41；去重在 `webrtc/.../mouse_cursor_monitor_win.cc` `IsSameCursorShape`）。註解說 Windows 11 24H2 起 `EVENT_OBJECT_NAMECHANGE` 不再觸發，所以改輪詢。輪詢間隔之後會被 `SetCursorCaptureInterval(target_framerate)` 改寫（`peer_session_impl.cc` L776）。
- 位置：只在 client 送相對位移（指標鎖定）或 host 本機有人動滑鼠時，才以 `HostCursorPosition` 回傳；切回絕對模式時送空訊息，要 client 回到本機追蹤（`cursor_visibility_notifier.cc` L16–29；`peer_session_impl.cc` L968–972；`control.proto` L280–288）。

**解決了什麼、代價**【推】：絕對模式下游標延遲只剩 client 本機合成，不會糊、只有游標動時也不必重編。代價是游標和遠端內容（拖曳中的視窗）會錯開一個 RTT 加編碼延遲；軟體游標（應用程式自己畫的）若被 DXGI 畫進影像，會出現兩個游標，原始碼裡沒看到處理。

**Linux**【源】：X11 用 XDamage 加 XShm；GNOME 直接打 Mutter 私有 D-Bus 的 `RecordVirtual` 建虛擬螢幕（`cursor-mode=2`、`is-platform=true`），輸入走 `ConnectToEIS` 的 libei（`gnome_remote_desktop_session.cc` L271–306）；其他 Wayland 走 portal。PipeWire 緩衝協商 DMA-BUF 或 MemFd，但 DMA-BUF 仍經 EGL 讀回 CPU（`webrtc/.../linux/wayland/shared_screencast_stream.cc` L430、`egl_dmabuf.cc`）。CRD 的 GNOME 虛擬螢幕是**暫時的**（`gnome_desktop_resizer.cc` L656–668：用 `kTemporary`，註解「For CRD, all the virtual displays are ephemeral」）。

### 2.3 幀排程與編碼

**格式**【源＋測】：預設宣告 VP8、VP9 Profile 0/1、AV1 Profile 0/1（`protocol/webrtc_video_encoder_factory.h` L42–46）；H.264（Media Foundation VEA）要 `remoting_enable_h264`，預設 false（`remoting_options.gni` L32、`protocol/BUILD.gn` L229–230）。安裝檔裡有 libvpx 與 libaom 的版本字串，沒有 H.264 GPU 編碼器的任何 log 字串【測】。誰當主要格式由 client 的 SDP 偏好決定，host 自己沒有偏好（`sdp_message.cc` L77–122，沒偏好時是 VP8）；Web client 實際選哪個不可知【推】。

**速度與執行緒**【源】：VP8 `cpu-used=16`、VP9 預設 9（5～9）、AV1 預設 11（7～11），都是最快檔（`codec/webrtc_video_encoder_vpx.h` L34–37、`codec/webrtc_video_encoder_av1.h` L28–30）；執行緒依寬度給，最多用一半邏輯核心（`codec/webrtc_video_encoder.cc` `GetEncoderThreadCount()` L36–56）。

**螢幕內容設定**【源】：VP9 `TUNE_CONTENT=SCREEN`、`AQ_MODE=3`（cyclic refresh，註解直接稱為 top-off）；AV1 `AOM_CONTENT_SCREEN`、palette 開、IntraBC 關、`kf_mode=AOM_KF_DISABLED`、`CDF_UPDATE_MODE=2`（註解：4K 每幀省約 1 ms）。CBR、`lag_in_frames=0`、編碼器內部不丟幀。QP 夾在 10～50（`webrtc_video_encoder.h` L33–35；上限不用 52 是為了保住文字，`webrtc_video_encoder_av1.cc` L313–321 註解）。

**只處理變動區**【源】：VP8／VP9 永遠用 active map（`webrtc_video_encoder_vpx.h` L93 `use_active_map_ = true`；未變的 16×16 區塊直接 skip，`webrtc_video_encoder_vpx.cc` L235–248），並只把變動區做 RGB→YUV（同檔 `PrepareImage()` L436 起、`codec/utils.cc` L61–76）。AV1 的 active map 預設關（`webrtc_video_encoder_av1.h` L70）。GPU 編碼器完全不用 updated region。

**排程**【源】：`WebrtcFrameSchedulerConstantRate` 預設 30 fps（`base/constants.h` L31），一次只有一個擷取在途，上一次擷取完成才排下一次（`webrtc_frame_scheduler_constant_rate.cc` L103–169）；client 可經 `VideoControl.target_framerate` 改，上限 1000。編碼端「一張在編、最多一張待編」，被覆蓋的幀把變動區併進下一張（`webrtc_video_encoder_wrapper.cc` L225–277、L321–354）。

**畫面不動時**【源】：`updated_region` 為空、不在 top-off、沒有關鍵幀請求、距上次編碼不到 2 秒 → 丟掉不編（`webrtc_video_encoder_wrapper.cc` L80 `kKeepAliveInterval`、L356–366）。註解說明保活要小於 client 的 3 秒關鍵幀逾時。Linux PipeWire 另外每 1 秒從擷取端推一張 idle frame，理由寫在註解：在編碼器包裝層合成的幀不經 WebRTC 輸入管線，靜止時 pending 的關鍵幀請求永遠編不出來；也不用 zero-hertz 模式，因為它讓每幀多延遲一個幀間隔（`linux/pipewire_capture_stream.h` L101–117）。

**top-off**【源】：編完一張若 QP 還高於 10，就啟動計時器，以 `max(1.1×幀間隔, 幀間隔+2 ms)` 重編最後一張，active map 累積之前變過的區域，直到 QP 降到 10（`webrtc_video_encoder_wrapper.cc` L509、L625–678）。**限制**：GPU 編碼器回報的 `quantizer` 寫死 0（`codec/webrtc_video_encoder_gpu.cc` L329），所以硬體路徑永遠不會 top-off。VP8 另有「大面積變動且預估傳送時間超過一個幀間隔就把 QP 下限拉到 50」（`ShouldDropQualityForLargeFrame()` L543–570），先求快送到再靠 top-off 補。

**碼率怎麼進編碼器**【源】：GoogCC 目標經 `EncoderBitrateFilter`：0.95 EWMA、33% 遲滯（理由：每次重設編碼器畫質都會掉）、依解析度的下限 2500 kbps/MP（4K 約 20.7 Mbps）（`codec/encoder_bitrate_filter.{h,cc}`）。螢幕分享被標成 `MAINTAIN_RESOLUTION`，頻寬或 CPU 不足時降幀率不降解析度（`webrtc/media/engine/webrtc_video_engine.cc` L963–968、L2036–2047）。

**錯誤復原**【源】：沒有時間分層、LTR、參考幀失效或 intra refresh（`webrtc_video_encoder_wrapper.cc` L415–452）；丟包靠 NACK 重傳，最後是 PLI 加整張關鍵幀。

**4:4:4**【源】：借用 SDP profile（VP9／AV1 Profile 1 = I444），只限軟體編碼（`webrtc_video_encoder_wrapper.cc` L117–160）。真正的無失真編碼沒有實作。

**本機佐證**【測】：network 行程 60 秒取樣平均 15.9%、最高 36% 單核，尖峰與送出流量尖峰同步；畫面沒變時落到 1.5～10%、整機送出約 20 KB/s。network 行程完全沒有 GPU 計數器（不碰 GPU）。這符合「變動驅動的軟體編碼」，但取樣含研究工具自己的負載，只能當量級參考。

### 2.4 傳輸與擁塞控制

**整體**【源】：一條 PeerConnection、max-bundle＋rtcp-mux，影像走 DTLS-SRTP，輸入與控制走同一條 DTLS 上的 SCTP data channel（`protocol/webrtc_transport.cc` L295–307）。remoting 自己只改了少數地方：全域碼率上限 100 Mbps（L75，註解：不設的話直連估計會卡在約 600 kbps）、經 TURN 時改用雲端給的 `maxRateKbps`（`BitratesForConnection()` L1083–1124）、開 `periodic_alr_bandwidth_probing`（L304）、每幀標 `PlayoutDelay::Minimal()` 與 SCREENSHARE（`webrtc_video_encoder_wrapper.cc` L412–413）、Opus 立體聲 160 kbps。**沒有任何 field trial 注入點**：remoting 內沒有 `WebRTC-` 字串，Chromium 橋接只查 `base::FieldTrialList`（`third_party/webrtc_overrides/field_trial.cc` L13–14），安裝檔裡也沒有 `force-fieldtrials`【源＋測】。所以 host 端的 GoogCC 是全預設值【推，依前兩點】。

**GoogCC 預設值**（WebRTC 原始碼，remoting 未覆寫）【源】：
- 延遲梯度：送出時間 5 ms 內為一群；三個條件同時成立才把成批到達併成一群（到達比送出還擠、與群組完成時間相差 ≤5 ms、整群 ≤100 ms）（`inter_arrival_delta.cc` `BelongsToBurst()` L120–133）。trendline 視窗 20 點、自適應門檻 6～600（k_up 0.0087／k_down 0.039）、過載要持續 10 ms（`trendline_estimator.cc` L112–113、L173–174、L311–322）。
- AIMD：過載降到實測吞吐 ×0.85；沒有容量估計時每秒 +8%，有時加性增加；ALR 中不升（`aimd_rate_control.cc`）。
- LossBasedBweV2 預設啟用：15 個觀測窗、每窗至少 250 ms，同時估計「固有丟包」（下限 0.1%），挑似然最高的候選碼率（`loss_based_bwe_v2.cc` L404–470；`send_side_bandwidth_estimation.cc` L449–456）。似然函式本體沒有逐行讀完，演算法意圖是【二】。
- 擁塞窗預設開：`QueueSize:350,MinBitrate:30000,DropFrame:true`（`rate_control_settings.cc` L28–33）。窗 = （近期回饋最大 RTT 再取最小值 + 350 ms）× 目標碼率，與上一個窗取平均，下限兩個封包（`goog_cc_network_control.cc` `UpdateCongestionWindowSize()` L389–405）。超過時**網路目標碼率不變**，改由編碼器每 N 幀丟一幀、最多丟一半，並把交給編碼器的碼率按丟幀比例扣掉（每張幀的位元預算大致不變）（`goog_cc_network_control.cc` L596–633 `cwnd_reduce_ratio`；`video_stream_encoder.cc` `UpdateTargetBitrate()` L2455–2480）。**丟在編碼之前**，被丟幀的變動區由 remoting 併進下一張，參考鏈不受影響（`webrtc_video_encoder_wrapper.cc` L250–253、L321–345）。
- 探測：起始碼率 300 kbps 的 3 倍、6 倍（`probe_controller.cc` L87–88、L308–312）；ALR（送出量長期低於估計 65%）中每 5 秒以 2 倍探測（remoting 有開）。
- pacer：收到第一份 transport-cc 回饋後以目標 ×1.1 送，突發視窗 40 ms，佇列約 2 秒內排空（`pacing_controller.cc`）。transport-cc 回饋每 50～250 ms 一份、約佔 5% 頻寬。

**丟包恢復**【源】：NACK＋RTX（重傳歷史 1 秒，`webrtc_video_engine.cc` L117）。ULPFEC 只對 VP8／VP9 保留；NACK 開著時 H.264／AV1 會關 ULPFEC（`call/rtp_video_sender.cc` `ShouldDisableRedAndUlpfec()` L112）。VP8／VP9 在 RTT ≥20 ms 才進 NACK＋FEC 混合，這部分沿用底稿 D 的引用（`media_opt_util.cc` L105–210），這次沒有重讀。FlexFEC、LNTF、RPSI 都沒開。

**這套做法解決了什麼、代價**【推】：低 RTT 下 NACK 比固定 FEC 便宜；延遲梯度加突發合併能分辨排隊與 Wi-Fi 聚合；擁塞窗讓頻寬驟降時先丟幀、延遲不會無限排隊。代價是：只有單一 ICE 配對（不會同時多送）；上升偏保守（2→20 Mbps 純靠 8%/s 要約 30 秒，實務靠探測縮短）；pacer 1.1 倍讓大幀在發送端排隊；輸入走可靠有序 SCTP（2.6 節）。

### 2.5 接收與顯示

【源】：每幀 playout-delay = 0/0，接收端走低延遲渲染：render time = 0（「盡快顯示」）、不套 jitter 估計；可解碼佇列超過 8 幀時停用解碼節拍、全部盡快送解碼（`kZeroPlayoutDelayMaxDecodeQueueSize`；`webrtc/modules/video_coding/timing/timing.cc` L76–79、L197–212；`video/video_stream_buffer_controller.cc` L54）。等關鍵幀 200 ms、等一般幀 3 秒逾時就要關鍵幀（`video_receive_stream2.h` L73–74）。音訊與影像的 stream id 不同，不做 lip sync【推，依 `sync_group` 的設定方式】。

**代價**【推】：沒有平滑，網路抖動直接變成顯示抖動；對桌面合理，對要均勻節拍的遊戲不夠。Web client 怎麼畫不可知。

### 2.6 輸入與延遲量測

**輸入**【源】：`event` data channel 由 client 建立；remoting 內附的 C++ client 以預設 `DataChannelInit`（不設 maxRetransmits／maxRetransmitTime）建立，也就是可靠有序（`protocol/webrtc_connection_to_host.cc` L125、`webrtc_transport.cc` `CreateOutgoingChannel()` L451–454）。Web client 是否同樣可靠有序是【推】。按鍵是 USB HID usage（實體位置碼），滑鼠絕對座標用 0～1 分數加 screen_id，相對位移是整數（`proto/event.proto`）。注入前經過一串過濾器：停用輸入、觀察（觸發擷取加速）、分數座標換算、本機輸入優先、游標可見性、按下狀態追蹤（`host/input_pipeline.cc`）。
- **全部放開**：`InputEventTracker::ReleaseAll()` 放開按鍵、滑鼠按鍵、以 `TOUCH_POINT_CANCEL` 取消觸控點；呼叫點是連線關閉、解構、停用輸入（`protocol/input_event_tracker.cc` L27–69；`peer_session_impl.cc` L228–231、L823–832、L949–954）。
- **Lock 鍵同步**：每個非 lock 鍵按下前，比對 client 帶來的 CapsLock／NumLock 狀態與 `GetKeyState`，不一致就補送一次切換（`host/input_injector_win.cc` L174–194、L420–437）。
- **本機輸入優先**：偵測到本機輸入就全部放開，並在 2 秒內丟掉遠端事件（`remote_input_filter.cc` L28、`LocalInputDetected()`）。Windows 目前把**所有** `hDevice == nullptr` 的鍵盤與滑鼠 Raw Input（軟體注入）一律當成 CRD 自己注入的遠端輸入，只有實體裝置的輸入才算本機；註解說原本檢查 `'CRD0'` 標記的做法會把第三方輸入法以 `SendInput` 重送的按鍵誤判成本機輸入，所以先這樣放寬，留了 TODO（`win/input_extra_info.h` L59–79 `IsCrdInjectedInput()`）。
- **SCTP 的 HOL**：dcSCTP RTO 下限 400 ms、初值 500 ms（`webrtc/net/dcsctp/public/dcsctp_options.h` L113、L120），WebRTC 沒覆寫 `rto_min`。輸入稀疏時一個丟包可能等數百毫秒，而且擋住後面的事件【源（常數）＋推（實際頻率）】。

**擷取加速（FramerateBoost）**【源】：client 開啟後，按鍵、文字、觸控、滾輪或按住按鍵的移動，會在之後的 50 ms 內把擷取間隔降到 5 ms（`peer_session_impl.cc` L109–110、L1480–1509）。單純移動游標不算，因為游標不在影像裡。它存在的理由是擷取為固定頻率輪詢（2.3 節）。

**輸入到畫面的延遲量測**【源】：
1. client 對每個事件蓋自己的單調時鐘時間（取的是送出時刻，`client_event_dispatcher.cc` L25–47）。
2. host 收到時只保留「最後一個事件」的 {client 時間, host 收到時間}；下一次**開始擷取**時取走並清空，掛在那一幀上（`host_event_dispatcher.cc` L34–36；`webrtc_video_stream.cc` L150–158）。
3. 幀送出後在 `video_stats:<stream>` 每幀送一筆 `FrameStatsMessage`：client 時間原樣送回，另帶擷取等待、擷取、跨行程開銷、編碼等待、編碼、RTT、頻寬估計、擷取器 FourCC、QP 換算的品質、變動區大小（`webrtc_video_stream.cc` L374–447；`proto/video_stats.proto`）。
4. client 以 RTP timestamp 配對，`round_trip = time_rendered − latest_event_timestamp`，全是 client 時鐘，不需要對時（`performance_tracker.cc` L69–81）。兩條佇列任一側累積到 200 筆對不上就整場停用（`webrtc_video_renderer_adapter.cc` L34、L141–147）。

**限制**【推】：只取擷取前最後一個事件，量到的是「事件後第一張擷取幀」，不保證已反映該輸入，偏樂觀；client 時間是送出時刻，量不到 client 本機事件迴圈的卡頓。

### 2.7 連線建立

【源】：訊號走 Google 的 FTL 訊息服務（Jingle 包 SDP，ICE 候選 20 ms 合批），SDP 以認證得到的金鑰做 HMAC-SHA256 簽章，讓訊號服務無法換 DTLS fingerprint（`webrtc_transport.cc` L541–562）。STUN／TURN 清單與 TURN 臨時帳密從 Google API 取得（`ice_config.cc`）。host 不產生 TCP host 候選、開 IPv6；`GATHER_ONCE`（`port_allocator.cc` L34–62）。

**開場路徑**【測＋推】：本機事件記錄 299 場連線中，155 場是「先 relay、再換 stun」，切換間隔中位數約 1.1 秒；81 場只有 stun；35 場全程 relay。注意 CRD 的路由型別是「本機與對端候選型別取大」，瀏覽器 client 遮蔽 host candidate，所以區網直連也被歸成 stun，統計裡完全沒有 direct（`webrtc_transport.cc` L129–138、L1051–1069）。「先選最早通的 relay、背景換到較佳配對」是 WebRTC ICE 控制器的一般行為，remoting 原始碼裡沒有任何「先開 relay」的設定【推】。換路時只有「是否經 relay」改變才重設碼率上下限（`webrtc_transport.cc` L1029–1044）。

**斷線**【源】：ICE 進入 disconnected 時 host（offerer）立刻發 ICE restart，同時開 10 秒計時器，到期以 `PEER_IS_OFFLINE` 結束（`webrtc_transport.cc` L88、約 L987–1002、`OnCloseAfterDisconnectTimeout()` L920）。約 2.5 秒判 disconnected 是 WebRTC 預設 receiving timeout（`webrtc/p2p/base/p2p_constants.h`），remoting 沒覆寫【源＋推】。這是傳輸層寬限：PeerConnection 與 session 物件都沒重建，不必重新認證。client 也能經控制通道要求 ICE restart 或只重談 SDP（`control.proto` L262–271）。

### 2.8 其他：可靠性、session 切換、簾幕模式、解析度

**session 切換**【源】：主控台換 session（登入、切換使用者）時，daemon 殺掉舊 desktop 行程、在新 session 起新的；network 行程對每個擷取器重新要一次，WebRTC 連線不中斷（`desktop_session_proxy.cc` `OnDesktopSessionAgentStarted()` 約 L345–365）。30 秒內沒收到 attach 就結束整場（`desktop_session_win.cc` L78）。

**子行程監管**【源】：`WorkerProcessLauncher` 指數退避 100 ms 起、×2、上限 60 秒；結束碼落在永久錯誤範圍就不再重啟（`worker_process_launcher.cc` L17–41、L205–212；`host/base/host_exit_codes.h` L36–37）。hang watchdog 只保護 RDP ActiveX 所在的執行緒：5 秒心跳、30 秒沒更新就主動 crash 留 dump（`win/hang_watchdog.cc`；`win/chromoting_module.cc` L35–40）。D3D 能力在子行程探測；只有「簾幕 session＋3D Display Mode」這一種已知會卡的組合直接跳過（`evaluate_d3d.cc` `BlockD3DCheck()`）。

**簾幕模式**【源】：Windows 用 ActiveX RDP client 連本機回送位址（loopback RDP）另開虛擬 session，前提是關掉 NLA；這時 D3D 受限，幾乎等於放棄 GPU 擷取（`desktop_session_win.cc` `VerifyRdpSettings()`）。另有可選的隱私遮罩：每個螢幕一個 topmost、click-through、`WDA_EXCLUDEFROMCAPTURE` 的視窗，只在 session option 打開且 Windows 10 2004 以上才建（`privacy_overlay_win.cc` 約 L74–98；`me2me_desktop_environment.cc` L230–241）。「DXGI 擷取看得穿遮罩」只有註解這樣寫，沒有測試佐證。

**解析度跟隨**【源】：client 送 `ClientResolution`，host 每螢幕 1 秒節流（只套用最後一個）、依「client 縮小最少 → 面積大 → 長寬比接近」挑候選、斷線還原（`resizing_host_observer.cc` L29、L84–115、L259–280）。Windows 主控台只在單螢幕系統支援，而且非簾幕時預設不改，以免弄亂本機視窗配置（`desktop_resizer_win.cc` L253；`me2me_desktop_environment.cc` L91–96）。

**RTC event log**【源】：建好 PeerConnection 就開始記，記憶體上限 1000 段 × 100 KB，可經 `rtc-log-transfer-*` data channel 傳給 client（`webrtc_transport.cc` L426、L1264–1275；`webrtc_event_log_data.h` L60–77）。

**多螢幕**【源】：每個螢幕一條獨立 WebRTC 串流與編碼器（`peer_session_impl.cc` L479–503、L684–731）。

**桌面功能**【源】：文字剪貼簿、檔案傳輸、網址轉送、WebAuthn 轉送、鍵盤配置回傳，都走各自的 data channel 或 control 通道。屬功能面，本文不展開。

### 2.9 音訊

【源】：Windows 用 WASAPI shared-mode loopback 擷取系統混音，轉成 16-bit PCM，以至少 30 ms 的計時器輪詢取資料（`host/audio_capturer_win.cc` L25–43）。`AudioVolumeFilter` 先過靜音偵測：樣本絕對值都不超過門檻（Windows 為 2，因為閒置時會有 ±1 雜訊）且持續一段時間就整包丟掉不送，否則依主機端點音量縮放（`host/audio_volume_filter.cc`、`host/audio_silence_detector.cc` L34–39）。送進 WebRTC 時切成 10 ms 幀、只收立體聲，編碼只註冊 Opus，SDP 改寫成 `stereo=1; maxaveragebitrate=163840`（160 kbps）（`protocol/webrtc_transport.cc` L99–110）。音訊與影像的 stream id 不同，不在同一個 sync group，所以不做影音同步（`webrtc/media/engine/webrtc_video_engine.cc` `sync_group` 取 `stream_ids()[0]`）；接收端音訊走 NetEq 自己的自適應抖動緩衝【二，WebRTC 一般行為】。

**解決了什麼、代價**【推】：30 ms 輪詢加 NetEq 讓音訊延遲比影像高一截，但音訊不會跟著影像丟幀；對桌面工作夠用，對遊戲的音畫一致性不是它的目標。和我們的取捨（Opus CBR、RESTRICTED_LOWDELAY、RS FEC）沒有值得搬的差異，所以第 4 節沒有音訊項目，只在 4.4 節列了「靜音不送」。

---

## 3. 與我們管線的對照

| 環節 | CRD 怎麼做 | 我們怎麼做 | 差異的原因 |
|---|---|---|---|
| 行程模型 | daemon＋network（session 0）＋desktop（使用者 session）；換 session 不斷線 | 服務（`Sunshine/tools/sunshinesvc.cpp`）在主控台 session 起 SYSTEM 主程式；session 變了就重起，串流會斷 | 目標不同：我們要 GPU 零複製，擷取與編碼必須同行程 |
| 擷取 API | DXGI 主、GDI 單幀補；WGC 不用 | DDA 預設、WGC 退路（`display_base.cpp` L1249–1281）；沒有 GDI | 我們以 GPU 路徑為主；GDI 補幀只對轉場空窗有意義（CAP-3） |
| DXGI 失敗處理 | 每幀重建、沒有退避；失敗的那一幀用 GDI 補 | `capture_e::reinit` → `reset_display()` 一輪試 2 次、失敗間隔 200 ms（`video.cpp` L1532–1543），外層 `while` 迴圈**無上限**重試到建起來為止（L1972–2012）；`capture_e::error` 10 秒內前兩次改當 reinit（L1897–1912） | 我們重建頻率上限約每 200 ms 一次，比 CRD 的每幀低，但同樣沒有退避、次數上限與耗時統計 |
| 混合顯示卡 | 不處理 | hook `NtGdiDdDDIGetCachedHybridQueryValue` 避免 output reparenting（`display_base.cpp` L560–706） | 我們已處理，CRD 沒做 |
| 讀回與複製 | staging 整張 GPU 複製＋CPU 複製髒區＋共享記憶體 | GPU 內直接餵硬體編碼器 | 目標不同 |
| 變動區 | dirty／move rect＋32×32 比對，一路帶到編碼器 | 不取 dirty rect；DDA 只在有新畫面時返回，等於精確的「有沒有變」訊號 | 硬體編碼器沒有對應的 active map；我們沒需要 |
| 游標 | 不進影像；形狀走控制通道，絕對模式由 client 畫 | server 合成進影像（`display_vram.cpp`）；client 本機游標只在影像外 | 我們沒做（CAP-1） |
| 節拍 | 30 fps 輪詢、一張在途；輸入觸發加速 | 依 client fps 定錨的節拍群組＋§CAP-PHASE 相位追蹤 | 目標不同 |
| 靜止畫面 | 不編，2 秒保活；top-off 補畫質 | 2D 照滿幀率重編上一張（§ENC-DUP）；event-driven 來源 1 fps、VR 10 fps | 我們沒做 2D 的降頻（ENC-1） |
| 編碼器 | 軟體 VP8／VP9／AV1，最快速度檔 | NVENC／QSV／AMF／VAAPI，ULL、CBR、無限 GOP、一幀＋20% VBV | 目標不同 |
| 螢幕內容設定 | screen tune、palette、QP 10～50、active map | 沒有專用設定；4:4:4 由 client 選 | 我們沒做；4:4:4 預設策略見 ENC-5 |
| 錯誤復原 | NACK＋RTX，PLI→關鍵幀；無 RFI、無 intra refresh | RS FEC（自適應）＋2D RFI／IDR；VR intra refresh；多連線 hub 有 NACK 補包 | 目標不同；單路徑沒有補包見 NET-6 |
| 擁塞控制 | GoogCC：逐封包回饋、延遲梯度、LossBasedBweV2、擁塞窗、探測 | server 端 AIMD＋延遲趨勢（2D 吃 ping RTT、VR 吃逐幀單向延遲）＋壅塞等級＋QP 閘門 | 我們沒有逐幀回饋（2D）、在途量上限、探測 |
| 多路徑 | 單一 ICE 配對，只切換 | MP-QUIC、多連線 UDP hub 同時多送 | 我們較強 |
| 換路時碼率 | relay 與否改變才重設上下限 | VR 有中繼→直連的處理；2D 沒有 | 我們只做了一半（NET-5） |
| 接收端 | playout-delay 0、不平滑 | Pacer 最多 2 張、flip model、補幀 | 目標相同（最低延遲）；我們多了節拍控制與補幀 |
| 輸入傳輸 | 可靠有序 SCTP，RTO 下限 400 ms | ENet；相對滑鼠在 host 支援時改送不可靠的累計位移（`InputStream.c` L499–512）；按鍵與手把仍可靠（L1390，重傳約 1～2×RTT） | 我們的 HOL 小得多；手把可再改（INP-4） |
| 輸入狀態 | 全部放開、Lock 同步、本機輸入優先 | 斷線全部放開已有（`input.cpp` L2533–2553）；沒有 Lock 同步與本機優先 | 部分沒做（INP-3） |
| 延遲量測 | 輸入時戳隨幀回傳，client 算 round trip；每幀分段統計 | 每幀 host 處理時間＋client 分段 p50/p95；沒有輸入到畫面 | 部分沒做（INP-1、INP-2） |
| 連線建立 | ICE（STUN／TURN）統一流程；先通先用 | STUN、打洞、自架中繼、WS 隧道、Tailscale 分散；循序嘗試 | 不依賴雲端是我們的選擇；平行嘗試見 ARC-4 |
| 斷線寬限 | ICE restart＋10 秒 | ENet 在 session 內重連、QUIC 路徑復原、多連線撐住；全斷後 client 結束 | 缺最後一段（ARC-3） |
| 子行程監管 | 指數退避、永久錯誤碼、hang watchdog | 服務固定約 3 秒重起；主程式以 `ERROR_SHUTDOWN_IN_PROGRESS` 結束時服務會自己停（`sunshinesvc.cpp` L323、L380–390）；client 有 §INPUT-STALL watchdog；server 沒有 | 部分沒做（ARC-2） |
| 解析度 | 串流中跟隨 client 視窗（有限制） | 只在開場決定（§H.4-AUTO） | 我們沒做，收益範圍小（CAP-2） |
| 簾幕／隱私 | loopback RDP；可選 WDA 遮罩 | 沒有；主要情境是 VDD 或實體螢幕關閉 | 需求不同 |
| 音訊 | WASAPI loopback、30 ms 輪詢；靜音整包不送；Opus 160 kbps 立體聲；NetEq 抖動緩衝；不做影音同步 | Opus multistream CBR、RESTRICTED_LOWDELAY＋RS FEC（`audio.cpp` L100–131） | 沒有值得搬的差異 |
| 診斷 | RTC event log 常開；每幀 stats 傳 client | 10 秒彙總 log；logdrop 上傳 | 我們缺逐幀事件（ARC-5） |

---

## 4. 借鑑建議

每項依「做法／適用情境／預期收益與量法／成本／風險／和既有設計的關係／新舊版互通」整理。同一等級內依收益÷成本排序。所有自動行為都依量到的訊號啟用並帶遲滯，不綁硬體類別，也不開環境變數。

### 4.1 值得直接做

#### ARC-3　所有傳輸都斷之後，client 自動 `/resume`
- **做法**：client 結束碼屬於傳輸類（控制連線中斷、無影像逾時），而且不是使用者主動結束時，背景以退避（1、2、4 秒…，總期限 30～60 秒）重跑 serverinfo → `/resume`，畫面顯示「重新連線中」可取消。先看 serverinfo 的 `currentgame` 與 `SessionOwnedByCaller`（`nvhttp.cpp` L1583），不是自己的就停。
- **適用**：VR 頭盔漫遊或熱點搶無線電造成的數秒全斷、筆電換 Wi-Fi、外部單一路徑使用者、桌面工作。
- **收益與量法**：每次超過寬限的斷線省掉一次手動重連（戴著頭盔時尤其難操作）。用回歸框架在單一路徑場次製造 3／8／15／30 秒全斷，量 session 是否結束、從斷到第一張畫面的時間、恢復後 IDR 與 ABR 爬升；用 logdrop 的結束碼統計真實頻率。
- **成本**：低到中，只改 client（Qt、Android、頭盔各一次）。
- **風險**：把使用者想離開的串流拉回來；搶走別人剛接手的 session（§M01-D 會取代舊 session）；host 睡眠時重試風暴。都靠上述條件與總期限擋住。
- **關係**：session 內的寬限（ENet 重連、§Q.path-recovery、§VR-LINK-GRACE）已經比 CRD 的單一 ICE restart 細，不照抄；只補「session 結束後」這段。server 延長保留 session 狀態等第一步量完再評估。
- **互通**：`/resume` 是既有 API，對已發佈的 server 也有效；不改 wire。
- 依據：CRD `webrtc_transport.cc` L88、約 L987–1002【源】；我們 `moonlight-common-c/src/ControlStream.c` `controlGraceAvailable()`、`session.cpp` 沒有重連程式【源，我們的碼】。

#### ARC-2　server 端卡住偵測＋服務重起退避與永久錯誤碼
- **做法**：(1) server 加 watchdog 執行緒，擷取、編碼、送出迴圈各寫 atomic 心跳；停滯超過門檻就記所有執行緒堆疊（Windows 沿用 client §INPUT-STALL 的 SuspendThread＋StackWalk 做法，Linux 先只記心跳缺口與最後相位），**不 crash**。(2)（次要）`sunshinesvc.cpp` 改指數退避（100 ms 起、上限 30～60 秒、跑滿一段時間歸零），並比照現有的 `ERROR_SHUTDOWN_IN_PROGRESS`（主程式要求服務停止，L380–390）再定一個「設定錯誤」結束碼，遇到就停止重起並寫事件記錄；Linux 用 `RestartPreventExitStatus` 對應。
- **適用**：所有情境；外部測試者設定錯誤、驅動偶發卡住。
- **收益與量法**：沒有延遲或畫質收益，收益在找根因，主要來自 (1)：卡住時目前只看得到「沒有輸出」，看不到卡在哪。(2) 的收益較小：設定錯誤時服務每約 3 秒重起一次，但 log 輪替已經把「很短的一輪」（不到 64 KB）接到 `sunshine.log.0`、上限 1 MB，不會擠掉 `.1` 裡上一場串流的證據（`Sunshine/src/logging.cpp` `short_run_bytes()`、`parked_max_bytes()` L287–295）；(2) 省下的是無謂的重起、`.0` 被反覆的啟動失敗灌滿，以及讓「設定錯誤」在事件記錄裡一眼可見。量法：測試路徑注入擷取 sleep 500 ms，確認寫出堆疊且正常串流 0 誤報、幀時間 p95 不退步；放錯 `output_name` 看重起間隔與 log 是否保住。
- **成本**：低到中，不動 wire。
- **風險**：在卡住的行程裡抓堆疊可能撞 loader／heap lock，要用不配置記憶體的方式（client 已有前例）；dump 含記憶體內容，預設只上傳堆疊文字。
- **關係**：CRD 的「主動 crash 留 dump」不照抄，我們的 server 卡住常會自己恢復，crash 會中斷串流。client 端已有心跳＋抄堆疊，不重做。
- **互通**：無影響。
- 依據：CRD `worker_process_launcher.cc` L17–41、L205–212；`win/hang_watchdog.cc`【源】；我們 `sunshinesvc.cpp` L323、L380–390【源，我們的碼】。

#### INP-3　輸入狀態一致性（範圍收斂）
- **做法**：(1) 補完「全部放開」的實機驗證（按住左鍵拖曳、按住 Shift、觸控按住時斷網或強制關 client），並讓 client 失焦時連滑鼠按鍵也放開（目前 `notifyFocusLost` 只放開按鍵）。(2) Lock 鍵同步：client 在每個非 lock 鍵按下時，在鍵盤封包的 flags 加「狀態有效／CapsLock／NumLock」三個位元，server 比對 `GetKeyState`（Linux 比對 LED）不一致就補送切換。**一定要在記錄按下狀態之前遮掉這些位元**：Windows 以 `(modcode | flags << 16)` 記錄按下的鍵（`platform/windows/input.cpp` L879–886），位元混進去會讓按下與放開對不上而卡鍵。
- **適用**：桌面工作（client 在串流外切了 CapsLock，回來大小寫顛倒）；遊戲幾乎無影響；VR 不適用。
- **收益與量法**：消除一類偶發的打字錯誤；量法是上述實機項目加新舊版交叉測試不卡鍵。
- **成本**：低到中。
- **風險**：host 輸入法若把 CapsLock 當中英切換（§IME 有相關經驗），補送切換會改變輸入法狀態，先限桌面模式或確認不衝突。
- **關係**：全部放開已具備（`Sunshine/src/input.cpp` L2533–2553；Windows `release_all_buttons` 含滑鼠按鍵與觸控），不照抄 CRD。本機輸入優先**暫緩**：host 多半無人，而且 Steam Input、ViGEm、輸入法都是 `hDevice == null` 的軟體注入，CRD 自己在這裡踩過誤判。
- **互通**：Lock 位元只在 serverinfo 的 `<VipleStreamInput>` 宣告新 bit 時才送；上游與舊 server 照舊。
- 依據：CRD `input_injector_win.cc` L174–194、L420–437；`input_event_tracker.cc`【源】。

#### INP-2　server 狀態低頻送到 client 統計浮層與 log
- **做法**：server 每 250 ms～1 秒彙總一次：ABR 目標與套用碼率、壅塞等級、QP 平均與最大、FEC 比例、擷取等待／擷取／編碼 p50/p95、重複幀比例；擷取器與編碼器名稱只在變更時送。用新的 S2C 控制封包（比照 0x5510 §AUD-MON）或 0x5508 平面路徑的 TLV。client 統計浮層與 `[VIPLE-2D-PERF]` 各加一段。只顯示與記錄，不回授。
- **適用**：三種情境都有用，用途是除錯與驗測。
- **收益與量法**：驗測迴圈第 5 步不必再跨機 grep 對時；ABR 反應慢、收包報告送不過來的情況（`docs/TODO.md` L643，VR 的例子）client 端也看得到 server 的狀態；外部使用者的 logdrop 也帶 server 端資訊。量法：同一場比對浮層數值與 `sunshine.log` 同一個 10 秒窗；量上行成本（約 2 kbps）；舊 client 連新 server、新 client 連舊 server 與上游都不出錯。
- **成本**：中。
- **風險**：不可塞進 short header（會破壞上游 wire 相容）；欄位要有長度或版本以便擴充；小螢幕與頭盔上浮層要能收合。
- **關係**：不照抄 CRD 的「每幀、可靠通道、兩條佇列對齊」，240 fps 下沒必要，而且 CRD 一對不齊就整場停用。
- **互通**：舊 client 依 0x5510 先例會略過未知 type；新 ptype 由能力位元宣告。
- 依據：CRD `webrtc_video_stream.cc` L374–447、`webrtc_video_renderer_adapter.cc` L34、L141–147【源】。

### 4.2 先做實驗

#### ENC-1＋ENC-2　桌面靜止時降頻出幀，降之前先補畫質到收斂
- **做法**：連續 0.5～1 秒沒有新影像（DDA 沒返回新畫面）時，把 `max_frametime` 從 `config.framerate` 降到低頻保活（≤1 秒一張）；一有新影像立刻回到原幀率。進入低頻前，繼續以滿幀率送重複幀直到 NVENC 回報的 `frameAvgQP` 不再下降（或到最大張數），拿不到 QP 的編碼器退回固定 N 張。
- **適用**：桌面工作，特別是 120～244 Hz 桌面、筆電／手機／頭盔 client、弱線路。遊戲用訊號觸發等同不生效；VR 不適用（已有 10 fps REPEATED）。
- **收益與量法**：每張重複幀至少一個補滿的資料封包加 `minRequiredFecPackets`（client 送 2，`SdpGenerator.c` L210）個 parity 封包，144 fps 推估約 5 Mbps【推，依封包大小估算，2D 沒實測過】；可對照的實測只有 VR：`docs/TODO.md` L700 記錄 144 fps、目標在 2 Mbps 下限時線上仍約 5.5 Mbps（VR 每張至少兩個資料封包）；降到 1 fps 約幾十 kbps，client 解碼與顯示次數少約百倍，靜止時也不再有 `enc_dup_late`（真畫面等重複幀編完）。**第一步零程式成本**：在實驗用 `sunshine.conf` 設 `minimum_fps_target=1`（注意它是全域設定，也會蓋掉 VR 的 10 fps 重編與 event-driven 來源的預設，`video.cpp` L2873–2875；實驗期間只跑 2D、測完還原），A/B 量線上碼率、`[VIPLE-ENC-DUP]`、client 功耗、靜止到第一次輸入的回應延遲；開關 30 次看有沒有 QUIC INACTIVE、IDR 風暴、ABR 或 FEC 誤調。另用 `frameAvgQP` log 量現行滿幀率下停下後多久收斂，決定 ENC-2 要不要另外處理。
- **成本**：小到中，只改 server `video.cpp`（client 中途改幀率（補幀開關）時已會重算 `max_frametime`，是中途改等待間隔的先例，L3359–3369），不改 wire。
- **風險**：保活間隔不得碰到 QUIC 3 秒 stall 判斷；ABR／FEC 在沒流量時要凍結估計；client 補幀不能在相隔 1 秒的兩張之間內插；統計浮層的 fps 要標示 idle。兩項必須一起上，否則靜止後畫質會停在最後一張大變動幀的高 QP。
- **關係**：CRD 的 top-off 在它自己的 GPU 編碼路徑上根本不生效（quantizer 寫死 0），所以不照抄它的單幀重編計時器，只取「收斂才停」的條件。我們要 IDR 時本來就不等影像（`video.cpp` L3412），所以不需要 CRD Linux 那種「從擷取端推 idle frame 讓關鍵幀請求被處理」的配套。
- **互通**：上游 client 本來就習慣 event-driven 來源的 1 fps，風險低；但我們自己加的 QUIC、ABR、FEC、補幀要逐一驗。
- 依據：CRD `webrtc_video_encoder_wrapper.cc` L76–80、L356–366、L509、L625–640；`webrtc_video_encoder_gpu.cc` L329【源】。

#### CAP-3　先量 DDA reinit 的空窗，有實證再做 GDI 補幀
- **做法**：第一步只加 `[VIPLE-REINIT]` log：每次 reinit 的原因 HRESULT、從偵測到第一張新幀的耗時、連續失敗次數、當時的 input desktop 名稱。實測 UAC、Win+L、Ctrl+Alt+Del、登入畫面各 10 次。p95 超過 1 秒或有建不起來的情況，才評估在重建期間以低頻送 GDI 幀。
- **適用**：桌面工作與遠端管理；遊戲只在切獨佔全螢幕時遇到；VR 不適用。
- **收益與量法**：不確定。reinit 若 200～500 ms 就好，GDI 補幀收益小；若安全桌面上長時間建不起來，GDI 讓使用者看得到 UAC／鎖定畫面，從「以為斷線」變成可操作。
- **成本**：第一步低（只改 log）；第二步中高（BitBlt→上傳 GPU、HDR／DPI／多螢幕、與 reinit 狀態機整合）。
- **風險**：GDI 在 HDR 下拿到 SDR 映射、色彩會跳；4K BitBlt 每幀數十毫秒 CPU，只能低頻；補幀與 DDA 的格式或尺寸不同會多觸發一次重建。
- **關係**：不照抄 CRD「每幀重建 DXGI」的做法，那正是第 5 節那次變卡的可能成因之一。我們的重建是每次失敗間隔 200 ms、**沒有次數上限**（`video.cpp` L1532–1543 加外層 L1972–2012），所以建不起來時也會每秒重建約 5 次；現有的 `[VIPLE-CAP-ERR]`、`[VIPLE-REINIT-WAIT]` 只涵蓋擷取錯誤與等舊 display 釋放，量不到重建本身的耗時與連續失敗次數，這就是第一步要補的。若量到長時間反覆失敗，再考慮加退避。
- **互通**：不動 wire。
- 依據：CRD `fallback_desktop_capturer_wrapper.cc` L332–352、`screen_capturer_win_directx.cc` L175–196【源】；我們 `display_base.cpp` L138–163、`video.cpp` L1897–2012【源，我們的碼】。

#### CAP-1　游標與影像分離
- **做法**：先零程式量測：用現有的「server 關合成（Ctrl+Alt+Shift+N）＋client 顯示本機游標」組出粗略版本，量本機游標與合成游標的延遲差、只動游標時的碼率。差距夠大再做：server 在形狀變時送新的 S2C 控制封包（寬、高、熱點、BGRA，過大就分段或縮小），絕對模式且 client 宣告支援時停止合成；client 收到就 `SDL_CreateColorCursor` 套在影像區，Android 用 PointerIcon；host 端游標隱藏狀態與「host 程式主動移游標」時要回傳位置。Linux portal 改 metadata 模式、KMS 取游標平面。
- **適用**：桌面工作（絕對滑鼠）收益最大；平面遊戲多為相對模式或遊戲自畫游標，維持合成；VR 不適用。
- **收益與量法**：游標視覺延遲從整條影像延遲（區網推估約 15～40 ms，外網再加 RTT）降到 client 本機約 1 幀；游標不經編碼，低碼率下不糊。用高速攝影或光感測器量「本機滑鼠移動→螢幕游標移動」；靜止桌面只移游標 30 秒比碼率與編碼幀數；記錄 host 形狀變更到 client 套用的延遲。
- **成本**：中；需要能力協商。
- **風險**：host 隱藏游標（全螢幕影片、遊戲）時 client 多一顆；軟體游標重複；`SetCursorPos` 造成不同步；縮放時游標大小與熱點換算；安全桌面上 DDA 給的形狀可能不同。
- **關係**：DDA 已在 `display_vram.cpp` 取 pointer shape；server→client 自訂控制封包可延伸（`stream.cpp` L267–269）。
- **互通**：client 在 launch 參數或能力位元宣告；舊 client 照收合成游標，舊 server 不送形狀時 client 保持現行行為。
- 依據：CRD `mouse_shape_pump.cc`、`cursor_visibility_notifier.cc`、`host/win/mouse_cursor_monitor_win.cc`【源】。

#### NET-5　換路時依路徑重設 ABR 上下限（快速回升另議）
- **做法**：在 Tailscale 降級／升級、§Q failover、§TS-PATH、UDP 隧道啟用等事件呼叫一個 ABR 入口：把套用與目標碼率夾到「這條路徑上次量到的穩態碼率」並記 `[VIPLE-ABR] path-change`。往較差的路徑換時先夾上限（主體）；往較好的路徑換時的快速回升，要等查清 VR 那條規則為何被關（見「關係」）再決定。學到的上限 30 秒後失效（比照塞車點 TTL）。
- **適用**：外網、Tailscale DERP、WS 隧道；直連↔中繼切換時最明顯。
- **收益與量法**：直連掉到中繼時不必靠丟包潮慢慢砍（現在要經過幾輪 2 秒冷卻）。在 Tailscale 場次擋 UDP 直連觸發切換，量切換後 10 秒的丟包、RFI／IDR、收斂時間、延遲 max，與反向切換回到原碼率的時間。
- **成本**：低，純 server ABR。
- **風險**：學到的值過時或太保守；路徑型別判斷錯誤套錯上限；沒有歷史資料時維持現行。
- **關係**：CRD 只分 relay／非 relay、上限來自雲端；我們用量到的每路徑上限。現有的換路處理只在 VR 場次作用：Tailscale 從中繼轉成直連時，外地碼率規則把舊路徑上學到的塞車點與上限作廢、照外地規則的速度重新探頂（`vr_abr_fast.h` 的 `on_path_upgraded`，log `[VIPLE-VR-ABR-FAST] path upgraded (relay -> direct)`）；區網規則下呼叫了沒有作用。11-13 加的四組規則（含 §ABR-PATH-UPGRADE 的「換路後 30 秒快速回升」，原本由 `vr_abr_experimental` 開關控制、預設關）前提被當晚的逐封包量測推翻（那條線路的丟包隨碼率上升，不是與碼率無關的頻繁長斷訊），已在 2.0.438 連同開關一起刪除，說明在 `vr_abr_fast.h` 檔頭。所以「中繼→直連快速回升」這一半**不能直接比照 VR 延伸到 2D**；比較站得住的是另一半「直連→中繼時先夾上限」。
- **互通**：不改 wire。
- 依據：CRD `webrtc_transport.cc` L1029–1044、L1083–1124；`ice_config.cc` L115–124【源】。

#### ENC-5　桌面模式在條件成立時自動開 4:4:4
- **做法**：先量，再決定預設策略。候選條件是「桌面模式＋client 實測能硬解 4:4:4＋量到的頻寬足夠」；使用者明確設定時以使用者為準。
- **適用**：桌面文字（彩色文字、ClearType、細線）；遊戲收益小且會失去補幀；VR 不適用。
- **收益與量法**：桌面文字場景同碼率比較 4:2:0 與 4:4:4 的 VMAF 與文字區 PSNR、達到同品質需要的碼率、client 解碼時間與幀時間 p95、功耗；逐一列出各 client 平台能否真的選到 4:4:4。
- **成本**：小，只改 client 預設；協商與退回已完整（`session.cpp` L2644–2657、L3073–3085）。
- **風險**：4:4:4 走 libplacebo、沒有補幀（§FRUC-444-FULLFPS）；碼率需求上升，弱線路可能更糊；依 UI 旗標切換和「看訊號」原則有張力，所以要搭量到的條件。
- **關係**：CRD 的 4:4:4 是軟體 VP9／AV1 加瀏覽器軟解，不能證明硬體路徑划算。
- **互通**：不改 wire；舊 server 不支援時本來就會退回。

#### NET-4　開場碼率依同路徑上一場的收斂值起跳
- **做法**：第一步不做探測封包，而是記住「同一 client、同一路徑型別」上一場收斂的碼率當起點，配合現有的快速下降。量完再決定要不要做真正的探測（填充 FEC 封包＋client 回報到達速率；VR 可用 FRAME_FEEDBACK 的收送比，2D 要先完成 NET-3）。
- **適用**：外網、VPN、熱點開場；區網開場幾乎無收益。
- **收益與量法**：`docs/TODO.md` L704 記錄 VR 經 VPN 時也從 75 Mbps 起步，頭 10 秒丟包 13～41%、20 秒內被砍到約 4 Mbps；2D 有沒有同樣的現象還沒量過。重複開場 10 次以上，比頭 10 秒丟包率、RFI／IDR 次數、收斂時間、主觀破圖；區網開場的起始碼率不可因此變低。
- **成本**：低到中；需要路徑識別（與 NET-5 共用）。
- **風險**：換了網路但路徑型別相同時，記住的值過時；多路徑要分路徑。
- **關係**：週期 ALR 探測在我們固定幀率下沒有作用，**暫緩**到 ENC-1 落地後再談。
- **互通**：第一步不改 wire。
- 依據：CRD `probe_controller.cc` L87–97、L308–312；`webrtc_transport.cc` L304【源】。

#### NET-3　2D 也用逐幀單向延遲做延遲趨勢
- **做法**：把現成的 FRAME_FEEDBACK（每 100 ms 回報每幀最後封包到達時間與位元組）放寬到平面場次；server 讓 2D 也寫 `abrTx`，`abrTrend` 改吃單向延遲。不照抄逐封包 transport-cc，也不另做突發合併（逐幀量測已經把一幀的封包當一群）。第一步只在單一路徑啟用。
- **適用**：平面遊戲；VR 已有；桌面意義小。
- **收益與量法**：2D 偵測排隊的時間從 ping 週期級（約 0.5～1.5 秒、要湊滿 6 個樣本）縮短到約 100～300 ms，不再受上行壅塞與 ping 被重傳擋住影響【推】。回歸框架注入下行頻寬階梯，量從注入到第一次降碼的時間、`total(recv->present)` p95／max、只注入上行壅塞或抖動時的誤降次數。
- **成本**：低到中；Qt 與 Android 兩份 common-c 都要改。
- **風險**：長場次時鐘漂移形成假趨勢（2D 要確認有沒有和 VR 同等的時鐘服務）；未攤開送時大幀會像延遲上升（`stream.cpp` L2930–2937 註解記過）；`abr_congestion.h` 的門檻要重新校準。
- **互通**：新增能力位元；舊 client 不送就維持 ping RTT；要先確認舊 server 收到不認得的 TLV 會忽略。
- 依據：CRD `inter_arrival_delta.cc` L120–133、`trendline_estimator.cc`【源】。

#### NET-1　在途量上限，超過就在編碼前跳幀（先在 VR 試）
- **做法**：用 `abrTx`（送出位元組＋時間）與 FRAME_FEEDBACK（已收位元組）算在途量，在編碼迴圈加閘門，超過「RTT＋預算」對應的量就不呼叫 encode（參考鏈不受影響）。回饋逾時要有上限與遲滯，並和 §Q-STALE、local-sat 統一帳本。
- **適用**：VR 最有意義（跳幀由 client 半速補幀或重投影接手）；平面遊戲要先有 NET-3；桌面意義小。
- **收益與量法**：把頻寬驟降時的最壞延遲從「排隊秒級」限在約「RTT＋預算」，並把幀中丟包（隨後的 RFI／IDR）換成乾淨的跳幀。能壓低多少沒有任何量測依據，要先量現行的尖峰基準（第 6 節的實驗表）再判斷。用回歸框架或頭盔 `tc` 注入 100→20 Mbps 階梯 5 秒，比 `[VIPLE-VR-LAT10]` 單向延遲 max、netDrop、RFI／IDR、`dgramDroppedStale`、跳幀與補出的幀數。
- **成本**：中；VR 不改 wire。
- **風險**：回饋本身被塞住時高估在途量、過度跳幀；與 ABR 降碼疊加砍過頭；intra refresh 波進行中跳幀會延長刷新。
- **關係**：我們現在的 §Q-STALE 與 hub 逾期是**編碼後**丟封包，丟了要走恢復；CRD 是編碼前、按比例跳幀。
- **互通**：VR 不改 wire；延伸到 2D 時隨 NET-3 的能力位元。
- 依據：CRD `rate_control_settings.cc` L28–33、`goog_cc_network_control.cc` L389–400、L596–633、`video_stream_encoder.cc` L2455–2480【源】。

#### INP-4　手把改成「完整狀態、不可靠、重複送＋定期補送」
- **做法**：手把封包本來就是完整狀態快照；改成 ENet 不可靠有序，狀態改變時連送兩份，靜止時每 50～100 ms 補送最新狀態，確保最後一次放開一定送到。鍵盤沒有完整狀態、要新協定，**暫緩**。
- **適用**：平面遊戲加手把、Wi-Fi 或外網有丟包時；區網有線幾乎量不到；VR 已是這種做法。
- **收益與量法**：單次丟包時按鈕到達延遲從多等一次 ENet 重傳（約 1～2×RTT）降到下一份重複。外網 RTT 40 ms、丟包 1～3% 時 p99 推估少數十毫秒【推】。擴充 `--input-test` 加手把按鈕交替，用 `host_throttle.sh` 注入 0／1／3% 丟包與 0／40 ms 延遲做 A/B，並檢查 host 端有沒有重複或倒退的狀態。
- **成本**：低到中。
- **風險**：沒有定期補送時最後一份遺失會卡按鈕（卡住比晚到嚴重）；上游與舊 server 對高頻重複封包的處理（ViGEm 送出、體感、觸控板）未驗。
- **關係**：CRD 在這裡是反面教材，但它 400 ms 的 RTO 下限對我們不成立；我們 ENet 重傳約 1～2×RTT（`enet/protocol.c` L1383–1388），收益只在丟包時明顯。上游 `InputStream.c` 也在這裡留了改成不可靠的 TODO。
- **互通**：理論上不必改 server，但仍以能力位元控制。

#### NET-6　單一路徑場次的 NACK 補包
- **做法**：先試「做法 A」：讓 §FLAT-ML hub 在單一連線、單一路徑時也能啟用補包（`VrRepairRtt.h` 的單連線 RTT 規則已存在），和現行 MP-QUIC 比較。確認收益再考慮在 QUIC datagram 上加 NACK（新 wire 能力）。
- **適用**：只有一張網卡的區網 client（筆電、Android、外部測試者）與低 RTT 外網；高 RTT 外網重傳趕不上，沒意義。
- **收益與量法**：FEC 救不回的幀改由補包救回，減少 RFI／IDR 與碼率尖峰；若補包可靠，FEC 基準有機會從 10% 再降。單網卡 client 注入 1～3% 隨機丟包與小突發，比 RFI／IDR、netDrop、補包成功率、`total(recv->present)` p95、FEC 實際比例。§VR-REPAIR-WAN 的經驗（刷新波 4.9→0.3 次／10 秒）只能當上限參考。
- **成本**：做法 A 中（啟用條件與協商）；做法 B 中到高。
- **風險**：讓 FLAT-ML 接管單一路徑，等於這些場次不再有 MP-QUIC 的 failover 與 BBR 保護，影響面大。
- **關係**：缺口是單一路徑的 MP-QUIC 與純 RTP，不是「2D RTP」整體；§FLAT-ML 區網雙網卡已有補包（`stream.cpp` L8518–8540）。
- **互通**：做法 A 的 wire 已有，舊 client 不提位元就退回原路。

#### INP-1　輸入時間戳隨幀回傳，在 client 量「輸入到首個擷取幀上屏」
- **做法**：C2S 用 0x5507 TLV 帶「最近一次輸入的 client 時間」，每個顯示週期最多一次；server 收到記 host 時間，在擷取節拍點取走、只掛在有新內容的幀；S2C 用新的控制訊息送回 {frame_index, client_ts, host_wait_us}；client 以 frame_index 對到 Pacer 的 present 時刻。時間戳盡量取 SDL 事件本身的時間，而不是像 CRD 取送出時刻，才抓得到 client 主迴圈卡住。只寫 log 與浮層，不接 ABR 或補幀。
- **適用**：平面遊戲與桌面；VR 已有 MTP。
- **收益與量法**：這是量測，不是降延遲。新資訊是上行單向延遲加 host 擷取等待（含輸入注入佇列），量級約 RTT/2 加 0～1 個擷取間隔。用 REMNANT＋`--input-test` 跑 30～60 秒，和 `[VIPLE-2D-PERF]` 各段加總比較；再用 `host_throttle.sh` 注入上行延遲或丟包，確認新指標會變、舊加總不變。
- **成本**：中低；能力位元在 `<VipleStreamInput>`。
- **風險**：數值偏樂觀，命名要寫明「輸入到首個擷取幀上屏」；補幀開啟時只算真幀；C2S 與輸入走不同 ENet channel，量不到輸入 channel 的 HOL。
- **互通**：舊 server 不送、client 顯示 n/a；舊 client 不送，server 什麼都不做。

#### ARC-5　逐幀與控制事件的常駐環形緩衝，異常時自動存檔
- **做法**：server 與 Windows client 各加一個固定大小、二進位格式的無鎖環形緩衝（約 120 秒），只記逐幀時間、大小、序號、旗標與控制事件（ABR 決策、換路、IDR 請求、FEC 回報），不記位址或內容；延遲尖峰、IDR 風暴、INPUT-STALL、非正常結束時自動存檔（限流），另有手動熱鍵；附離線解析腳本。
- **適用**：無法現場重現的事件（外部測試者、VR 外地連線、IDR 風暴、換路瞬間）。
- **收益與量法**：過去數次是 10 秒彙總看不出順序而推出錯誤結論，要另跑逐封包量測才推翻。先量開銷（REMNANT 30 秒、VR 桌球 90 秒的幀時間 p95、CPU、頭盔功耗無可量差異），再注入 1～3 秒斷流看存下的檔能否重建逐幀時間線。逐幀一筆約 32～64 bytes，VR 120 秒約數 MB。
- **成本**：中。
- **風險**：熱路徑多一次寫入（per-thread 緩衝可壓到可忽略）；頭盔與 Android 記憶體要有上限；觸發太頻繁。
- **關係**：不照抄 CRD 記到 100 MB、逐封包的整段 RTC event log，對頭盔與手機太重。
- **互通**：第一步不跨機；之後若要 client 觸發 server 存檔，新訊息需版本協商。

### 4.3 暫緩

| 項目 | 暫緩理由 | 重新評估的條件 |
|---|---|---|
| CAP-2 串流中跟隨 client 視窗改解析度 | 收益只落在「桌面模式＋視窗化 client」；要新協定、依賴 VDD、每次切換有 IDR 與數百 ms 中斷；Linux 沒有對應的虛擬螢幕。CRD 自己在 Windows 也只在單螢幕且非簾幕時才不改，說明實體主控台上不划算 | 桌面模式視窗化的使用量或抱怨證實有需求，且 VDD／CAP-5 能提供任意模式 |
| CAP-4 本機隱私遮罩（WDA_EXCLUDEFROMCAPTURE） | 隱私功能，不在延遲主軸；「DXGI 看得穿」只有 CRD 註解，NVFBC 更不確定；topmost 視窗可能讓本機 DWM 改走合成、全螢幕遊戲退出獨佔；我們主要情境是 VDD 或實體螢幕關閉 | 有使用者明確需要「實體螢幕開著當遠端工作機」；先做 DDA／NVFBC 看不看得穿的小實驗 |
| CAP-5 GNOME Mutter RecordVirtual＋libei＋GDM 遠端登入 | 能力補強、只限 GNOME；私有 D-Bus 介面會變；「任意 Hz」原始碼證實不了，「虛擬螢幕跨 session 保留」與原始碼相反（CRD 的是暫時的）；使用者層級服務與登入前串流互相矛盾 | Linux 無人值守需求變大，或 KMS 路徑的 DP 斷開成為主要抱怨；先用獨立小程式量 PipeWire 虛擬螢幕的節拍與 DMA-BUF 零複製 |
| ENC-3 DDA dirty rect 轉成硬體編碼器 QP map | 這不是 CRD 的做法（CRD 是軟體編碼器的 active map，自己的 GPU 路徑不用）；NVENC CBR 下未變區塊本來就 skip；正 QP delta 會妨礙靜止區補畫質；會和 VR 注視點的 QP map 搶同一欄位 | ENC-1／ENC-2 做完後仍量到局部變動時文字明顯糊 |
| NET-2 移植 LossBasedBweV2 的固有丟包估計 | 「隨機丟包不降碼」已由延遲啟發式＋§ABR-LOSSRATE-VERIFY 試驗撤銷涵蓋；我們回饋粒度不足以完整移植；碼率長期固定時會把擁塞丟包學成固有 | 先查 `docs/TODO.md` L373 外部報告的「遠端 VR 少量隨機丟包就把碼率砍到四分之一」的 log，確認是基線問題再升為實驗；2D 有沒有同樣現象另外確認 |
| ARC-1 擷取與注入拆到 session 綁定的子行程 | 要跨行程共享 D3D 貼圖（NT handle＋keyed mutex）才保得住零複製，成本高；Session 0 拿不到 user32 顯示 API；受益情境（桌面模式換 session）頻率很低 | ARC-3 自動 `/resume` 做完後，換 session 的斷線仍常被抱怨 |
| ARC-4 平行嘗試路徑、先通先用、背景升級 | 這多半是 WebRTC ICE 的一般行為；非 QUIC 路徑沒有中途換對端的能力；收益只在外網打洞失敗的開場省幾秒，不影響延遲 | logdrop 顯示外網打洞失敗比例高時，先做低成本版本（打洞與中繼隧道同時開始、先好先用、不中途升級），升級交給 MP-QUIC |
| INP-3 的本機輸入優先 | host 多半無人，收益小；CRD 自己的辨識也只是權宜：把所有 `hDevice == null` 的軟體注入都當成遠端（留了 TODO），等於本機的軟體輸入工具不會觸發。我們若照做，要另外確認 ViGEm、Steam Input、輸入法的注入不會被當成本機輸入而擋掉遠端 2 秒 | 有人在 host 前操作的使用情境成為需求 |
| INP-4 的鍵盤不可靠化 | 鍵盤是事件不是狀態，要新協定；文字正確性比即時性重要 | 手把版本量到明顯收益之後 |
| NET-4 的週期 ALR 探測 | 我們固定幀率出幀，幾乎沒有應用受限區間 | ENC-1 落地、靜止時降頻之後 |

### 4.4 不採用

| 項目 | 理由 |
|---|---|
| ENC-4 輸入觸發擷取加速（FramerateBoost） | CRD 需要它是因為擷取為固定頻率輪詢；我們的 DDA 閒置時以 200 ms 逾時阻塞在 `AcquireNextFrame`，畫面一變就返回；每次逾時後會不握鎖睡 10 ms（MinGW 下實際約 16 ms）讓編碼執行緒拿得到 D3D 鎖（`display_base.cpp` L368–404），只有變動剛好落在這段時才會晚到最多約 16 ms。Linux portal 也是事件驅動。降低輸出幀率不會延後第一張回應，加 boost 只會多無謂喚醒與 D3D 鎖競爭。ENC-1 實驗時順便量一次靜止到按鍵回應延遲確認即可 |
| 軟體 VP8／VP9／AV1、速度檔位、active map | 為相容瀏覽器與 CPU 編碼而設計，與硬體編碼零複製、4K 高幀率衝突；「只處理變動區」的想法已在 ENC-3 評估（暫緩） |
| 固定 30 fps 擷取排程 | 只適合辦公桌面；與 60～244 Hz、VR 72～144 Hz 衝突 |
| CPU 雙緩衝＋每緩衝累積更新區、32×32 memcmp | 只對 CPU 讀回或軟體編碼有意義；我們的主路徑在 GPU，軟體編碼只是最後退路 |
| 大面積變動時單幀強制高 QP 快送 | NVENC CBR＋約一幀＋20% VBV（`nvenc_base.cpp` L547–556）已等效限制單幀大小與傳送時間；補畫質的部分併入 ENC-2 |
| 依解析度碼率下限＋0.95 EWMA＋33% 遲滯 | 用來避免軟體編碼器頻繁重設；NVENC 可平滑 `reconfigure_bitrate`（L1286），且已有 `abr_floor_kbps` 與壅塞等級冷卻 |
| 分數座標＋screen_id | 絕對滑鼠已帶 refW／refH 由 server 換算（`input.cpp` L800–842），效果等同；一次只串一個螢幕 |
| 滾輪同時送像素量與格數 | 效益低；CRD 在 Windows 上還把小數截斷（`input_injector_win.cc` L141–165），是反例 |
| 靜音時整包不送音訊 | Opus CBR 立體聲約百 kbps，省下很少；要處理恢復延遲與 RS FEC、client 插靜音的互動 |
| 鍵盤配置回傳 client | 只幫助 Android／頭盔螢幕鍵盤，屬 UI 功能，另案處理 |
| 剪貼簿、檔案傳輸 data channel、網址轉送、WebAuthn 轉送 | 桌面功能面，不是串流技術；雙向剪貼簿值得另開功能需求 |
| 多螢幕每台一條獨立串流與編碼器 | 頻寬與編解碼負載成倍；現有切螢幕快速鍵足夠 |
| 簾幕模式走 loopback RDP | 必須關 NLA、放棄 D3D／GPU 擷取；隱私需求改由 CAP-4 評估 |
| Google FTL 訊號、雲端取 STUN／TURN 帳密、SDP 以 HMAC 簽章 | 依賴 Google 雲端；我們的串流金鑰經已配對的 HTTPS 交換，自架中繼只轉送，目前沒有不受信任訊號服務的需求 |
| 雲端逐場下發 session option 做 A/B | 依賴服務端，CRD 實際下發內容也不可知；我們偏好設定介面與依環境自動生效 |
| 每幀標 playout-delay 0/0 | client 已以最低延遲顯示為優先（Pacer 最多 2 張、flip model）；那只是 WebRTC 需要的明示旗標 |
| ULPFEC | 只用於 VP8／VP9 且固定混合模式；我們的 RS FEC 已依丟包自適應（`desktop_fec.h`、§VR-FEC-LOSS） |
| Windows 擷取改用 WGC | CRD 自己也不用；我們 SYSTEM 身分下 WGC 多半不可用，DDA 已是預設 |
| D3D 能力子行程探測（單獨做） | 單獨價值有限；併入 ARC-2 作為次要項目，真的觀察到探測卡死再做 |
| 擷取器身分隨幀上報（單獨做） | 併入 INP-2 的彙總統計 |

---

## 5. 混合顯示卡筆電上 Chrome 遠端桌面變卡的程式路徑

**現象**（研究當天在一台混合顯示卡筆電上量到）：桌面由內顯輸出（唯一的螢幕是綁在內顯上的虛擬螢幕），CRD 的擷取行程沒有指定圖形偏好、預設落在獨顯。該行程吃滿一個核心（約 89%）、有效幀率約 15 fps、每秒約 3 萬次分頁錯誤；把這支執行檔的圖形偏好指定成內顯之後，降到 6～11% CPU、分頁錯誤趨近 0【測】。擷取行程以 SYSTEM 執行，所以偏好要寫在 SYSTEM 帳號的設定（`HKU\S-1-5-18\Software\Microsoft\DirectX\UserGpuPreferences`）才有效，寫在登入使用者底下無效【測】。

**已知事實**：
- Microsoft 文件明文說明：Microsoft Hybrid 系統上，Desktop Duplication 不支援跑在獨顯上的程式，`DuplicateOutput` 依設計回 `DXGI_ERROR_UNSUPPORTED`，解法是讓程式跑在內顯【二】。原因是螢幕接在內顯，獨顯經內顯輸出【二】。
- CRD 的擷取與 D3D 能力探測子行程是同一支 `remoting_desktop.exe`（`evaluate_capability.cc` `BuildHostBinaryPath()`），所以 Windows「每個執行檔的圖形偏好」同時作用在兩者【源＋推】。
- CRD／WebRTC 對混合顯示卡沒有任何處理（2.2 節）【源】。
- 排程器一次只有一張在途；擷取若花 66 ms，幀率就是 15 fps，與目標 30 fps 無關（`webrtc_frame_scheduler_constant_rate.cc` L118–129、L149–158）【源】。
- 本機 host 平常的 debug.log 有大量「Failed to initialize DxgiAdapterDuplicator on adapter 1」，每場連線一輪：多張 adapter 中沒接輸出的那張初始化失敗、其餘繼續，屬正常情形【測＋推】。

**當天的對照量測**【測】（同一台機器，用 FFmpeg 的 `ddagrab` 以一般使用者身分擷取同一個輸出，分別指定圖形偏好；每次擷取 6 秒、目標 30 fps）：
- 偏好獨顯或不指定：`DuplicateOutput` 成功，但第一次 `AcquireNextFrame` 就回 `DXGI_ERROR_ACCESS_LOST`（0x887A0026），6 次都是 0 張。這台機器上看到的不是文件說的 `DXGI_ERROR_UNSUPPORTED`。
- 偏好內顯：CRD 不在線時穩定 30 fps（180 張）；CRD 還沒修好、連線中的時候，每次約 0.2 秒（約 7 張）就被 `ACCESS_LOST` 中斷，10 次都一樣；CRD 修好之後同時擷取也穩定。
- CRD 的探測子行程每場連線在 debug.log 留一輪訊息。壞掉期間與修好之後的訊息相同：只有沒接輸出的 adapter 初始化失敗，接著輸出的那張沒有失敗訊息。也就是說，只做到 `DuplicateOutput` 的探測在兩種狀態下都判定 DXGI 可用。

**最可能的程式路徑**：對照上面的量測，H2 型最符合，H1 與量測不符。沒有抓 ETW，所以這仍是由量測加原始碼推出來的，不是直接看到的。

1. **H2（最符合）：DXGI 每幀失敗後重新初始化，當幀用 GDI 補。** 探測通過（`DuplicateOutput` 成功），所以擷取器的組成仍是 DXGI 為主、GDI 為備【測＋源】。實際擷取時 `AcquireNextFrame` 回 `ACCESS_LOST`：`DxgiOutputDuplicator::Duplicate()` 失敗 → `DxgiDuplicatorController` 整套 `Deinitialize()` 並回 `DUPLICATION_FAILED`（`webrtc/modules/desktop_capture/win/dxgi_duplicator_controller.cc` L222–223）→ `ScreenCapturerWinDirectx` 回報 `ERROR_TEMPORARY`（`screen_capturer_win_directx.cc` L194–197）→ fallback 這一幀改用 GDI，而且不把 DXGI 標成永久失敗（`fallback_desktop_capturer_wrapper.cc` L339–351）→ 下一幀又重新 `CreateDXGIFactory1`、對每張 adapter `D3D11CreateDevice`、`DuplicateOutput`，再失敗、再拆掉（`dxgi_duplicator_controller.cc` L165–262）【源】。沒有退避也沒有冷卻時間，所以每一幀的成本是一次完整的 D3D 裝置建立與銷毀，加上一次整張 `BitBlt(CAPTUREBLT)` 從 DWM 合成結果同步讀回系統記憶體（GDI 的 updated region 永遠是整張，`screen_capturer_win_gdi.cc` L105–106），再加外層 32×32 differ 整張比對兩張 1080p BGRA 緩衝（`desktop_capturer_differ_wrapper.cc` L220–226）。這些都是純 CPU 工作，足以讓一核吃滿、每張約 60 ms。它每一幀都重新呼叫 `DuplicateOutput`，也解釋了同時段別的程式對同一個輸出的擷取為什麼每約 0.2 秒就被中斷【測＋推】。分頁錯誤數約等於「每秒 15 張幀的頁數」，可能來自 GDI 讀回時核心對共享記憶體 DIB 的重新對映，也可能來自驅動反覆配置釋放記憶體，確切來源要 ETW 才能定【推】。
2. **H1（與量測不符）：整場退到 GDI。** 這條路徑的前提是探測子行程判定 D3D 不可用：`EvaluateD3D()` 裡 `IsSupported()` 失敗 → 印 `No-DirectX-Capturer` → `IsD3DAvailable()` 回 false → `allow_directx_capturer=false`，擷取器只剩 `ScreenCapturerWinGdi`（`legacy_interaction_strategy.cc` L236–244）【源】。但量測顯示探測在壞掉期間仍判定可用；而且整場只用 GDI 的話，不會反覆干擾別的程式的擷取。在 `DuplicateOutput` 直接回 `DXGI_ERROR_UNSUPPORTED` 的系統上（Microsoft 文件描述的情況），走的才會是這一條【推】。
3. **H3（可能性較低）：跨卡路徑成功但每幀走系統記憶體。** 若某版 Windows 允許獨顯 duplicate 內顯輸出，可能走 `MapDesktopSurface` 或 staging 跨卡搬運，每幀對映新記憶體也會讓分頁錯誤數約等於幀大小。

**改到內顯為何恢復**【源推論】：`DuplicateOutput` 成功後，staging 貼圖只建一次、目標緩衝只在解析度改變時重配、CPU 只複製變動區、differ 只比提示區；靜止或局部變動的桌面工作量趨近 0。

**怎麼分辨（不需改程式）**：擷取器身分會隨每幀以 FourCC 送到 client（`'GDI '` 或 `'DXGI'`，`video_stats.proto` 欄位 12）；H1 的 host log 會有 `IsD3DAvailable()` 的「falling back to GDI capturer」，H2 會每幀出現 DXGI 初始化失敗與 `DXGI_ERROR_UNSUPPORTED`；ETW 看 `D3D11CreateDevice`／`DuplicateOutput` 每秒呼叫次數可直接分辨 H2。

**對我們的意義**：
- 同樣的坑在任何以 DDA 擷取的程式都會出現。我們已經 hook `NtGdiDdDDIGetCachedHybridQueryValue` 回報「未指定偏好」，避免 output reparenting，讓 DDA 能在接著顯示器的 GPU 上抓（`Sunshine/src/platform/windows/display_base.cpp` L560–706）。
- 我們的 reinit 每次失敗間隔 200 ms，重建頻率比 H2 的「每幀」低，但**沒有次數上限與退避**，建不起來時會一直以每秒約 5 次重建（`video.cpp` L1532–1543、L1972–2012）；也沒有「連續失敗 N 次」的統計。CAP-3 第一步的 `[VIPLE-REINIT]` log 就是為了把這種狀態量出來。
- CRD 每幀回報擷取器身分這件事，併入 INP-2：讓 client 看得到 server 目前用的是哪個擷取與編碼路徑。
- 量測裡「壞掉的擷取程式讓同一個輸出上別的擷取每約 0.2 秒收到 `ACCESS_LOST`」這件事，對我們的 server 同樣成立【推】：同一台機器上有這種程式在跑時，我們每次 `ACCESS_LOST` 都要走一次 reinit，串流會跟著一頓一頓。這次沒有兩者同時在線的紀錄可以對照；`[VIPLE-REINIT]` log 做出來之後，這種情況在 log 裡會直接看得到。

---

## 6. 沒查清楚的問題與後續實驗

**CRD 側沒查清楚的**：
1. 第 5 節：量測指向 H2 型（每幀重建 DXGI、當幀用 GDI 補），但沒有 ETW 的直接證據；每秒約 3 萬次分頁錯誤的確切來源也還沒確定。
2. Web client 的實際設定：codec 偏好、`target_framerate`、是否開 FramerateBoost、`Av1-Active-Map`、`preferred_*_bitrate`、何時送 `request_ice_restart`。這些由未開源的 client 或雲端決定。
3. 線上實際有沒有送 ULPFEC：要看 Web client 的 answer 是否保留 RED／ULPFEC，以及實際選的 codec。
4. WDA_EXCLUDEFROMCAPTURE 的遮罩對 DXGI 是否真的看得穿：只有原始碼註解。
5. 軟體游標被畫進影像時，CRD 是否避免 client 再畫一次。
6. GoogCC 在這套設定下的實際收斂時間、LossBasedBweV2 似然函式的細節：只從常數與函式結構推估。
7. HDR（`R16G16B16A16_FLOAT`）下 CRD 的下游假設 4 bytes/pixel，實際行為未驗。
8. CRD 送到 client 的 host attributes 裡的 `DirectX-Capturer` 是在 session 0 算的，可能不反映使用者 session 的實況。

**我們這邊可以接著做的實驗**（多數零程式或只加 log）：

| 實驗 | 對應項目 | 成本 |
|---|---|---|
| 實驗用設定 `minimum_fps_target=1`，桌面靜止 A/B 碼率、功耗、回應延遲、QUIC／ABR／FEC 誤判 | ENC-1、ENC-4 | 零程式 |
| 用現有 `frameAvgQP` log 量停下後的 QP 收斂曲線 | ENC-2 | 零程式 |
| 「server 關合成＋client 本機游標」與合成游標的延遲差、只動游標的碼率 | CAP-1 | 零程式 |
| `[VIPLE-REINIT]` log，量 UAC／鎖定／登入畫面的空窗分布 | CAP-3 | 只加 log |
| 從 logdrop 統計：傳輸類結束碼比例、外網打洞失敗比例與開場等待 | ARC-3、ARC-4 | 離線 |
| 查 TODO L373「少量隨機丟包砍到四分之一」的 ABR log | NET-2 | 離線 |
| VR 頻寬階梯注入，量現行 §Q-STALE／hub 逾期造成的延遲尖峰基準 | NET-1 | 零程式 |
| `--input-test` 加手把按鈕＋throttle 丟包，量 ENet 重傳造成的 p99 | INP-4 | 小 |
| 桌面文字場景同碼率 4:2:0 對 4:4:4 的 VMAF／碼率／解碼時間 | ENC-5 | 零程式 |

---

## 7. 來源清單

**原始碼（參考目錄 `chromium/` 為 tag 159.0.8154.7、`webrtc/` 為 a9a462f）**

- 架構與行程：`chromium/remoting/docs/architecture.md`；`chromium/remoting/host/remoting_me2me_host.cc`；`host/daemon_process_win.cc`；`host/desktop_session_win.cc`；`host/desktop_session_proxy.cc`；`host/win/wts_session_process_delegate.cc`；`host/video_memory_utils.cc`；`host/ipc_video_frame_capturer.cc`；`host/mojo_video_capturer.cc`；`host/worker_process_launcher.cc`；`host/base/host_exit_codes.h`；`host/win/hang_watchdog.cc`；`host/win/chromoting_module.cc`；`host/win/evaluate_d3d.cc`；`host/evaluate_capability.cc`；`host/me2me_desktop_environment.cc`；`host/privacy_overlay_win.cc`；`host/base/desktop_environment_options.cc`；`base/session_options.cc`
- 擷取與游標：`webrtc/modules/desktop_capture/screen_capturer_win.cc`；`.../fallback_desktop_capturer_wrapper.cc`；`.../blank_detector_desktop_capturer_wrapper.cc`；`.../desktop_capturer_differ_wrapper.cc`；`.../differ_block.h`；`.../screen_capture_frame_queue.h`；`.../win/dxgi_duplicator_controller.cc`；`.../win/dxgi_output_duplicator.cc`；`.../win/dxgi_adapter_duplicator.cc`；`.../win/dxgi_texture_staging.cc`；`.../win/d3d_device.cc`；`.../win/screen_capturer_win_directx.cc`；`.../win/screen_capturer_win_gdi.cc`；`.../mouse_cursor_monitor_win.cc`；`.../desktop_capture_types.h`；`.../linux/wayland/shared_screencast_stream.cc`；`chromium/remoting/host/legacy_interaction_strategy.cc`；`host/mouse_shape_pump.cc`；`host/win/mouse_cursor_monitor_win.cc`；`host/cursor_visibility_notifier.cc`；`host/linux/gnome_capture_stream_manager.cc`；`host/linux/portal_capture_stream_manager.cc`；`host/linux/gnome_desktop_resizer.cc`；`host/linux/gnome_remote_desktop_session.cc`；`host/linux/pipewire_capture_stream.{h,cc}`
- 編碼與排程：`chromium/remoting/remoting_options.gni`；`protocol/BUILD.gn`；`protocol/webrtc_video_encoder_factory.{h,cc}`；`protocol/webrtc_video_encoder_wrapper.cc`；`protocol/webrtc_frame_scheduler_constant_rate.cc`；`protocol/desktop_capturer_wrapper.cc`；`protocol/webrtc_video_stream.cc`；`protocol/sdp_message.cc`；`codec/webrtc_video_encoder.{h,cc}`；`codec/webrtc_video_encoder_vpx.{h,cc}`；`codec/webrtc_video_encoder_av1.{h,cc}`；`codec/webrtc_video_encoder_gpu.cc`；`codec/video_encoder_active_map.cc`；`codec/utils.cc`；`codec/encoder_bitrate_filter.{h,cc}`；`base/constants.h`
- 傳輸與擁塞控制：`chromium/remoting/protocol/webrtc_transport.cc`；`protocol/ice_config.cc`；`protocol/port_allocator.cc`；`protocol/transport_context.cc`；`protocol/webrtc_event_log_data.h`；`proto/control.proto`；`third_party/webrtc_overrides/field_trial.cc`；`webrtc/modules/congestion_controller/goog_cc/{goog_cc_network_control.cc, inter_arrival_delta.cc, trendline_estimator.cc, loss_based_bwe_v2.cc, send_side_bandwidth_estimation.cc, probe_controller.cc, alr_detector.h}`；`webrtc/modules/remote_bitrate_estimator/aimd_rate_control.cc`；`webrtc/rtc_base/experiments/rate_control_settings.cc`；`webrtc/video/video_stream_encoder.cc`；`webrtc/modules/pacing/pacing_controller.cc`；`webrtc/media/engine/webrtc_video_engine.cc`；`webrtc/call/rtp_video_sender.cc`；`webrtc/modules/video_coding/timing/timing.cc`；`webrtc/video/video_stream_buffer_controller.cc`；`webrtc/p2p/base/p2p_constants.h`；`webrtc/net/dcsctp/public/dcsctp_options.h`
- 輸入與量測：`chromium/remoting/proto/{event.proto, video_stats.proto}`；`protocol/client_event_dispatcher.cc`；`protocol/host_event_dispatcher.cc`；`protocol/input_event_tracker.cc`；`protocol/webrtc_video_renderer_adapter.cc`；`protocol/performance_tracker.cc`；`host/input_pipeline.cc`；`host/input_injector_win.cc`；`host/remote_input_filter.cc`；`host/win/input_extra_info.h`；`host/peer_session_impl.cc`；`host/resizing_host_observer.cc`；`host/desktop_resizer_win.cc`
- 參考目錄缺檔、改為單檔抓取（公開網址）：`https://webrtc.googlesource.com/src/+/a9a462f4232b49f63ed3b22b0ff57725c82625ec/media/sctp/dcsctp_transport.cc`、`.../media/base/codec.cc`

**公開原始碼網址**
- Chromium remoting：https://chromium.googlesource.com/chromium/src/+/refs/tags/159.0.8154.7/remoting/
- WebRTC（a9a462f）：https://webrtc.googlesource.com/src/+/a9a462f4232b49f63ed3b22b0ff57725c82625ec/
- libaom `aomcx.h`（CDF update mode 等參數意義）：https://aomedia.googlesource.com/aom/+/refs/heads/main/aom/aomcx.h

**公開文件與文章**
- Desktop Duplication 在混合顯示卡上的限制：https://learn.microsoft.com/en-us/troubleshoot/windows-client/shell-experience/error-when-dda-capable-app-is-against-gpu
- Desktop Duplication on hybrid graphics systems：https://www.freemancw.com/2020/11/desktop-duplication-on-hybrid-graphics-systems/
- `SetWindowDisplayAffinity`／`WDA_EXCLUDEFROMCAPTURE`：https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowdisplayaffinity
- `MOUSEINPUT`（相對 SendInput 會套用指標加速）：https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-mouseinput
- RTP playout-delay header extension：http://www.webrtc.org/experiments/rtp-hdrext/playout-delay
- GoogCC 演算法草案（概念參考）：https://datatracker.ietf.org/doc/html/draft-ietf-rmcat-gcc-02
- GNOME 遠端登入設計（GDM remote display，原始碼註解引用）：https://blogs.gnome.org/joantolo/2025/12/23/remote-login-design/

**本專案底稿**：`temp/agents/1203/crd/A_architecture.md`～`G_our_pipeline.md`。
