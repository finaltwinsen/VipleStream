# VipleStream — 功能、架構與安全

[English](features.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。VipleStream 在 Sunshine 與 Moonlight 之上多了什麼、各部分怎麼接起來，以及安全上要知道的事。

## 比上游多的功能

**Steam Frame／VR**
- 從 Windows 主機（自帶 SteamVR driver）以及 2.1.1 起從有 NVIDIA 顯示卡的 Linux 主機（自帶 OpenXR runtime）串流 PC VR；預設用頭盔的最高更新率（2.1.27 起）、姿態預測、依延遲調整的節拍、自動 1／2 格緩衝、眼動注視點串流（每眼兩張畫面，大小可選）、網路不穩時自動半速，以及 VR 補幀：半速串流時由頭盔補出中間的畫面，動態向量來自主機（2.0.417 起）、遊戲本身（UEVR 外掛，要自行建置）或頭盔自己的光流。2.1.28 起，Windows 主機的 NVIDIA 顯示卡能編 AV1 時，用一張卡的 VR 用 AV1；2.1.69 起，HEVC 場次丟失封包後從最後一張好的畫面接下去。
- [雙顯卡 VR 加速](dual_gpu.zh-TW.md)（2.1.1 起）：Windows 或 Linux 主機有兩張 NVIDIA 顯示卡時，每隻眼睛各用一張卡算圖與編碼；頭盔可選「自動」、「啟用」或「關閉」。Windows 上這些場次跑在 VipleStream 自己的 OpenXR runtime（OpenVR 遊戲經 OpenComposite、Direct3D 11 遊戲經 DXVK），OpenXR 遊戲也可以。
- 每次啟動 PC VR 遊戲，某種跑法不行時會自己往下退（兩張卡 → 一張卡 → Windows 的 SteamVR），主機依遊戲與 Steam 版本記住哪種可以；紀錄可以在主機網頁上清除。
- 多連線：每條網路連線（家用 Wi-Fi、頭盔熱點到主機網卡、有線）各送一份完整串流，補包時機跟著實測往返時間走。
- 頭盔全 VR 介面、單一遊戲清單（不用選模式）、影片播放（連線不夠快時自動降低電腦分享影片的畫質）、會說明不順原因的串流狀態面板、Frame 手把以 Frame 手把身分出現（含手部骨架，2.0.68 起）、Xbox 手把模式（含方向盤模擬）、頭盔麥克風、在家用 Wi-Fi 與轉接器之間選擇的網路測試、低電量圖示。
- 與 Steam 內建串流共存：Steam Link 要用 SteamVR 時，主機會讓出來。

**網路**
- 免轉送連接埠的 NAT 穿越（STUN、中繼信令、RTSP 經 WebSocket、UDP 打洞、PSK 驗證）。
- 區域網路內的 2D 串流自動用同一套多連線（Windows 主機、電腦版與 Steam Frame 用戶端）；其他情況可開啟 MP-QUIC 多路徑（Windows 主機，預設關閉），含故障轉移與路徑回歸；對方是上游版本，或串流卡住約 6 秒時退回 ENet。
- 依延遲趨勢與丟包分類的自適應碼率；Tailscale 中繼自動恢復直連。

**畫面**
- 2D 串流的補幀：「主機協力」（主機在編碼前算動態向量，對任何用戶端 GPU 都很輕；Windows 與 Linux 用戶端預設的補幀方式，Android 可另外勾「主機協力補幀」；在 Windows 上，Direct3D 11 與 Vulkan 渲染器都能用），以及用戶端自己算的引擎：Windows（D3D11：通用運算、NVIDIA Optical Flow；Vulkan 繪製器）、Linux（Vulkan）與 Android（OpenGL ES；Vulkan 是實驗性選項）。預設兩倍，90 FPS 以上可選三倍（桌面用戶端的「補幀倍率」、Android 的「三倍補幀」）。
- HDR；4:4:4 色彩，有 NVIDIA 顯示卡的 Linux 主機也支援（HEVC 與 H.264）；PyroWave 小波編碼，給區域網路的超低延遲用（只能手動選，「自動」不會選它；Windows、Linux 與 Steam Frame 用戶端）。

**Steam 與主機**
- 自動匯入 Steam 遊戲庫，可依遊玩時間、最近遊玩排序；從用戶端切換主機的 Steam 帳號。
- 結束程式會正常關閉 Steam 遊戲；Steam Controller 原生 HID 轉發；各平台自動更新（主機、電腦、Android、Steam Frame）；串流中傳檔。
- [用瀏覽器串流](usage.zh-TW.md#用瀏覽器串流車機電視別人的電腦)，給不能裝用戶端的裝置（車機瀏覽器、電視）：預設關閉；用 8 位數配對碼配對，支援觸控、鍵盤與手把，手機可以當遙控器；影像走 HTTPS，能直連時自動改走 WebRTC。
- 串流啟動與重新連線時隨機顯示一條快捷鍵或手勢說明，依手邊的裝置挑選（鍵盤、手把、觸控、眼鏡、頭盔控制器）；頭盔裡會留在載入畫面上（2.1.188 起）。
- 30 種介面語言，含繁體中文。

## 架構

```
┌──────────────────────┐   direct, Tailscale or relay   ┌──────────────────────┐
│  VipleStream client  │ ◄────────────────────────────► │  VipleStream-Server  │
│  PC / Android /      │   1. STUN → public address     │  Windows / Linux     │
│  Steam Frame         │   2. relay lookup              │                      │
│                      │   3. HTTP proxy /launch        │  + SteamVR driver    │
│                      │   4. RTSP over WebSocket       │    (Windows, VR)     │
│                      │   5. UDP hole punch / MP-QUIC  │                      │
└──────────────────────┘                                └──────────────────────┘
                                      ▲
                                      │ WebSocket (wss://; ws:// only on private networks)
                              ┌───────┴────────┐
                              │  Relay server  │
                              │ relay_server.py│
                              └────────────────┘
```

## 安全

- **配對流程不變：** PIN 配對與用戶端憑證信任鏈跟上游相同。2.1.1 起，主機和目前的上游一樣，只接受跟已配對憑證完全相同的用戶端憑證。
- **中繼驗證：** 2.1.27 起，中繼一定要有 PSK 與 TLS 才會啟動（測試用，或前面另有 TLS 代理時的參數除外）。有 PSK 時，每條連線都要提供 `HMAC-SHA256(psk, uuid)[:16]`；原始碼裡沒有任何金鑰或中繼位址。2.1.1 起，經中繼送到主機的請求（App 清單、啟動、繼續、結束、完整的主機資訊）也都要由已配對的用戶端簽章，條件跟直連相同；舊版用戶端經中繼仍看得到主機，但無法開始串流。主機、電腦版用戶端與中繼都是 2.1.139 以上時，UDP 隧道的兩端各有自己的金鑰，重複的封包會被丟掉。
- **中繼 TLS：** 中繼連線先用系統信任庫與主機名稱驗證；自簽的中繼憑證在第一次連線時以 SHA-256 釘選。Android 原本就這樣做；Windows 用戶端從 2.1.1 起也是。2.1.27 起，用戶端拒絕明文 `ws://` 的中繼，除非位址是同一台電腦，或私有網路、Tailscale 的 IP 位址。遊戲串流本身仍是 Moonlight 的憑證綁定；使用 MP-QUIC 時，用戶端也會核對主機的 QUIC 憑證（兩端都要 2.1.27 以上；經中繼啟動的場次除外）。
- **串流（2.1.139）：** 兩端都是 2.1.139 以上時，MP-QUIC 連線要用經配對連線交換的金鑰證明自己屬於哪一場串流；舊版用戶端沒有證明仍可連線。用戶端還在傳送時，控制連線會丟掉從別的位址來的封包。
- **分享資料夾（2.1.139）：** 分享資料夾裡指到外面的連結一律不跟隨，列出、播放、縮圖與轉檔都一樣。
- **上限（2.1.1）：** 主機的 HTTP 埠限制請求大小、每個位址的連線數與總連線數。
- **主機權限（2.1.1）：** Linux server 只在擷取畫面的執行緒保留擷取需要的額外權限；Windows server 不會再自己安裝 Steam Controller 轉發驅動（由安裝程式安裝，或設定 `sc_hid_auto_install = enabled`）。
- **跑在 VipleStream runtime 上的 VR 場次（2.1.1）：** 主機為場次切換的東西（VR runtime 設定、只對那款遊戲生效的 Vulkan layer、Windows 上放在遊戲旁的 DXVK）在場次結束時改回，當掉的話下次啟動時改回；遊戲自己帶的檔案一律不蓋掉。見[雙顯卡 VR 加速](dual_gpu.zh-TW.md)。
- **Steam 帳密：** 主機不會看到 Steam 密碼；切換帳號只執行 `steam.exe -login <帳號>`，靠 Steam 自己記住的登入。
- **熱點金鑰：** 頭盔經加密控制通道把熱點資訊交給主機，金鑰不會寫進任何 log。
- **網頁介面與啟動（2.0.318）：** 第一次設定帳密只接受主機自己連線（2.1.27 起；沒有螢幕的主機用 `--creds`）；拒絕其他網站送來的變更（2.1.27 起）；同一位址連續登入錯誤會暫時鎖住；同時有兩台裝置在等 PIN 時會拒絕、不再猜是哪一台；主機明文 HTTP 的 `/applist`、`/launch`、`/resume`、`/cancel` 只接受主機自己的中繼連線；主機的 `relay_psk` 沒設定時，經中繼開始、接續或結束 App 會被拒絕。
