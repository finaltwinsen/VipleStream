# VipleStream — 使用

[English](usage.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。配對、串流、Steam Frame、雙顯卡 VR 加速，以及從外面連回家。

## 第一次配對

1. 在用戶端加入主機。同一個網路通常會自動出現；沒有的話按 **+**（手動新增電腦）輸入主機位址。
2. 用戶端會顯示 4 位數 PIN 碼，到主機的 Web UI（`https://<主機>:47990`）的 **PIN** 頁輸入。
3. 主機和它的程式會出現，已安裝的 Steam 遊戲會自動列出。每台裝置只要配對一次。

## 開始串流

選主機、再選程式（**Desktop** 是整個桌面）。主機睡著時，桌面與 Steam Frame 用戶端會說明並提供「**喚醒電腦**」（2.1.27 起；主機要開啟網路喚醒）。解析度、更新率、碼率、編碼格式與補幀在**設定**裡，預設值就能用。

| 輸入 | 結束串流 |
|---|---|
| 鍵盤 | `Ctrl+Alt+Shift+Q` |
| 手把 | 按住 `Start+Select+L1+R1` |
| Steam Frame 手把 | 按住 `A+X+扳機+握把`（A 與 X 都在右手） |

## 在 Steam Frame 上

VipleStream 會開在自己的 VR 介面裡（雷射指標：扳機＝點選、握把＝右鍵、B＝返回）。不用先選模式：選好主機後只有一份清單，裡面有它的遊戲、**Desktop**、**SteamVR Home** 和一塊「**影片**」。點哪一個，就決定怎麼開。

各種項目點下去會怎樣、影片的操作、Xbox 手把模式、VR 捷徑、方向盤、虛擬鍵盤、VR 設定與低電量提示，都在 [Steam Frame 使用說明](steam_frame_usage.zh-TW.md)。

要離開桌面或 VR 串流，按住 **A+X+扳機+握把**，會回到 VipleStream 介面。新場次開始時如果 SteamVR 的 Steam 選單蓋在上面，按 Steam 鍵關掉即可。

更多：[`docs/setup_guide.md`](setup_guide.md)（設定與疑難排解）· [`docs/steam_frame_client.md`](steam_frame_client.md)（頭盔用戶端）· [`docs/steamvr_driver.md`](steamvr_driver.md)（主機端 VR） · [`docs/steam_frame_usage.md`](steam_frame_usage.zh-TW.md)（頭盔的使用說明）· [`docs/install.md`](install.zh-TW.md)（安裝細節）。

## 雙顯卡 VR 加速（異色瞳驅動 ODD-EYE DRIVE，2.1.1 起）

Windows 或 Linux 主機有兩張 NVIDIA 顯示卡時，可以讓每隻眼睛各用一張卡算圖與編碼。在 Steam Frame 上選**設定 →「VR 串流（Steam Frame）」→「雙顯卡 VR 加速」**：**「自動」**（預設）在主機的兩張卡合適時使用（目前只用在主機有已知設定的遊戲），**「啟用」**一律用兩張卡，任何遊戲、任何兩張 NVIDIA 卡都用，**「關閉」**一律用一張卡。「自動」與「啟用」只有在主機做不到、或這一場偵測到真的有問題（第二張卡出錯、沒有畫面、遊戲分不開兩眼）時才改回一張卡，不會因為幀率或顯示卡溫度改，頭盔會說明原因。失敗會記住：「自動」下次略過，「啟用」每次啟動都再試兩張卡，除非遊戲根本起不來。主機網頁設定的 VR 頁在「**VR 遊戲相容性**」列出這些遊戲，按「**清除**」可以讓遊戲再試一次。規則、我們測過的遊戲、主機需要什麼與實測幀數在 [`docs/dual_gpu.md`](dual_gpu.zh-TW.md)。

## 從外面連回家

- **Tailscale（建議）：** 主機和用戶端都裝 Tailscale。主機會公告自己的 Tailscale 位址，用戶端記下來當備用，在家和出門用同一組配對。連線退到 Tailscale 中繼（DERP）時，串流不中斷，有直連路徑時會自動換回直連；2.1.27 起，你在看主機清單或看影片時主機也會試。
- **中繼伺服器（不用 VPN）：** 在一台有公網位址、常開的機器跑 `tools/viplestream-relay/relay_server.py`（TLS 可交給 Cloudflare Tunnel 或 nginx）。把它的位址填到主機（`relay_url`，網頁設定 Network 頁的「Signaling Relay URL」）和用戶端的設定（電腦版：「NAT 穿透 (訊令中繼)」；Android：「中繼伺服器 URL」）。位址請用 `wss://`：2.1.27 起，用戶端只在中繼在同一台電腦，或填的是家用網路、Tailscale 的 IP 位址時才接受 `ws://`。之後用戶端經中繼找到主機，RTSP 握手走一條 WebSocket，影音與輸入再用 UDP 打洞直連。自己架中繼：
  - 2.1.27 起，中繼一定要有預先共享的金鑰（`--psk`）和 TLS 才會啟動。TLS 可以直接給憑證（`--tls 憑證 私鑰`），或讓中繼只聽本機（`--host 127.0.0.1`），由同一台機器上的 TLS 代理（Cloudflare Tunnel、nginx）接外面的連線。主機（`relay_psk`）和用戶端（「中繼 PSK」）都填同一把金鑰。指令範例在 `tools/viplestream-relay/README.md`。
  - `--allow-open` 讓中繼不帶金鑰啟動；`--allow-plaintext` 讓中繼在本機以外的位址接受未加密的 `ws://`（只給 TLS 代理在另一台機器的情況）。`--allow-open` 只能拿來測試：沒有金鑰時，知道主機 UUID 的人都能連上它，主機也不會經這種中繼啟動 App。
  - `--udp-host` 另外指定 UDP 隧道連接埠（`--udp-port`，預設 9998）要聽的位址，跟 WebSocket 連接埠（`--port`，預設 9999）分開。UDP 連接埠只收驗證過的隧道封包，可以留在公網，WebSocket 連接埠則只聽本機、放在代理後面。UDP 不通時，用戶端會自己改走 WebSocket 連線，這時碼率從 1.5 Mbps 起跑，再照那條連線撐得住的量往上調，最多到你設定的碼率（任一邊是舊版時停在 1.5 Mbps）；走 UDP 時用完整碼率（2.1.27 起）。
  - 同一個主機 UUID 一次只能由一條連線註冊；同一個 UUID 再來註冊會被拒絕，別人就沒辦法頂替主機在中繼上的位置。主機重新連線時，用註冊時中繼給的 `resume_token` 證明是同一台主機。這個憑證只存在記憶體裡，所以主機重新啟動時，如果它跟中繼的舊連線沒有正常關閉（例如網路斷過），要等舊連線 60 秒沒有動靜，中繼才會讓主機重新註冊：主機可能要約一分鐘才會經中繼出現。
  - 中繼的 log 只記訊息類型和 UUID 的前 8 個字元（不記串流金鑰、金鑰雜湊與隧道資料）。
  - 2.1.1 起，經中繼送到主機的請求（App 清單、啟動、繼續、結束、完整的主機資訊）都要用已配對用戶端的金鑰簽章，所以要先在區網配對，用戶端也要和主機一起更新；舊版用戶端經中繼仍看得到主機，但無法開始串流。
- **外網玩 VR：** 可以，但走中繼會增加延遲；進 VR 前用戶端會先量往返時間，太慢時會明確告訴你。
