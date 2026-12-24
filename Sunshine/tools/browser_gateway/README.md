# 瀏覽器串流閘道（viplestream-browser）

server 啟動的獨立行程。對外是一個 HTTPS／WSS＋WebRTC 埠，對內是 127.0.0.1 上的一般串流 client。
協定、檔案格式與分工以 `docs/specs/browser_streaming.md` 為準，這裡只寫這個資料夾自己的事。

## 相依

| 套件 | 來源 | 用途 |
|---|---|---|
| Boost（只用標頭）：`asio`、`beast`、`property_tree` | 主專案的 `cmake/dependencies/Boost_Sunshine.cmake` | HTTP、WebSocket、解 server 的 XML |
| OpenSSL | 系統（MinGW 靜態連結 `.a`） | TLS、雜湊、亂數 |
| nlohmann_json | 主專案 | 設定與控制訊息 |
| libopus | 主專案的 `cmake/dependencies/FindOpus.cmake`（跟 server 同一份，優先靜態） | 替沒有 Opus 解碼器的瀏覽器解開聲音 |
| moonlight-common-c | `moonlight-qt/moonlight-common-c`（client 那份，不編 `VIPLE_MPQUIC`） | 串流 client |
| enet | 主專案既有的目標 | common-c 的控制通道 |
| libdatachannel（MPL-2.0）＋libjuice、usrsctp、libsrtp、plog | FetchContent，釘在 `a782fe7d2863baa2c1221801e61476c6c2e4f6cf` | WebRTC |

`Boost_Sunshine.cmake` 走 FetchContent 時（系統的 Boost 版本不合，多半是 Linux），「只下載標頭」那段清單一定要有 `beast`，
少了它 configure 會直接說明並停下來。

## 建置

正式的：主專案的 `cmake/targets/browser_gateway.cmake` 會 `add_subdirectory` 這裡，跟 server 一起建。

只試編與測試（在 repo 根目錄，MSYS2 ucrt64 或 Linux）：

```bash
cmake -S Sunshine/tools/browser_gateway -B temp/browser_gateway -G Ninja
ninja -C temp/browser_gateway viplestream-browser
```

沒有網路時加 `-DFETCHCONTENT_SOURCE_DIR_LIBDATACHANNEL=<已含子模組的原始碼>`、`-DFETCHCONTENT_SOURCE_DIR_JSON=<…>`。

## 檔案

| 檔案 | 內容 |
|---|---|
| `src/main.cpp` | 讀設定、起主執行緒、stdin 關閉就結束 |
| `src/config.*` | stdin 那行 JSON |
| `src/http_server.*` | TCP 埠：分辨 TLS／明文、靜態檔、API、WebSocket 交握、換憑證 |
| `src/http_rules.*` | 靜態檔路徑、Origin、轉址、cookie 的判斷（純函式） |
| `src/admission.*` | 誰可以連進來：每個來源的連線數與速率、滿了請誰走、代理標頭要不要信（純邏輯） |
| `src/auth.*` | 配對碼、裝置檔、限次（以來源計）。驗證器的 6 位數只在這裡算次數，對不對問 server |
| `src/host_client.*` | 對 server 的 HTTP 與回應解析 |
| `src/controller.*` | 場次主控：觀看者、遙控器、接管、斷線寬限、WebRTC 切換與退回、碼率 |
| `src/audio_convert.*`、`src/adpcm.h` | Opus → ADPCM，給沒有 Opus 解碼器的瀏覽器 |
| `src/backend.h` | 串流來源的介面 |
| `src/moonlight_session.*` | 正式的串流來源（moonlight-common-c） |
| `src/ws_transport.*` | WebSocket：控制＞聲音＞影像的佇列 |
| `src/control_queue.h` | 還沒送出的控制訊息：上限、同一種只留最新的、哪些不可以丟（純邏輯） |
| `src/rtc_peer.*` | 一次 WebRTC 連線 |
| `src/rate_control.*` | 碼率規則、排隊延遲、丟包率、丟幀閘門、WebRTC 斷線判斷（純邏輯） |
| `src/input.*` | 輸入解析、按住狀態、手把編號、WebRTC 接通前後的順序 |
| `src/input_queue.*` | common-c 收不下時的佇列：文字分批送、放開一定送到（純邏輯） |
| `src/codec_info.*` | 從關鍵幀讀出 WebCodecs 的 codec 字串 |

執行緒：HTTP、WebSocket、場次邏輯全部在一條主執行緒；對 server 的 HTTP 在兩條工作執行緒；common-c 的啟動與停止在場次自己的執行緒，
還沒送完的輸入在另一條；common-c 與 libdatachannel 的回呼一律先轉回主執行緒。

## 碼率怎麼判斷

- WebSocket：看前端 `fb.at`，換算成排隊延遲與送達量。
- WebRTC：看瀏覽器的 RTCP 接收報告（平常 0.2 秒一份）。最高序號對回那一幀的送出時間，算法和 WebSocket 相同；丟包用累計值，
  湊滿 200 個封包或 3 秒才算。`fb.rtt`、`fb.loss` 只拿來顯示：前者兩三秒才更新一次，後者一次只有十幾個封包。
- 塞住要持續 400 毫秒才降，正在消化時不降。`tests/test_rate_sim.cpp` 用線路模型跑正式的規則，改門檻時先看它。

## 沒登入的人能做什麼

- 從公網直接連來的每個來源（IPv4 一個位址、IPv6 一個 /64）最多 16 條 HTTP 連線、每秒約 5 條新的，全體每秒 40 條；中間還有兩層較大的範圍
  （IPv6 的 /48 每秒 10 條，IPv6 的 /32 與 IPv4 的 /24 每秒 20 條）。內網與本機來的可能是反向代理，只看每秒 100 條。全部加起來 48 條，滿了請佔最多的那個來源走，
  不是拒絕新的。登入過的來源不受範圍與全體的速率限制。WebSocket 另有 16 條。
- 記憶體：每條 HTTP 連線的讀取緩衝最多 24 KB、一個要求總共最多收 64 KB（含分塊傳輸的框架），超過就斷線或回 413；WebSocket 的讀取緩衝最多 260 KB。
  連線全滿時讀取這一側合計約 8 MB。
- 沒帶有效 cookie 的 keep-alive 最多 30 秒或 20 個要求。
- 配對碼：每個來源錯 5 次就要等新的、每分鐘 10 次，全體每分鐘 120 次。較大的範圍也有每分鐘的上限（/48 是 20 次，/32 與 IPv4 的 /24 是 40 次），
  但不會讓配對碼作廢。內網對端沒有代理標頭時分不出是一個人還是很多人：每分鐘 60 次，猜錯不作廢。
- 驗證器的 6 位數：密鑰不在這裡，每次都問 server（`/viple/browser/otp`）。每個來源與範圍的次數跟配對碼合算，全體另外算 120 次；連續錯 30 次由 server 停用。
  失敗一律滿 0.5 秒才回，看不出主機有沒有啟用。

## 結束碼

`0` 正常；`3` 設定、憑證或 assets 有錯（重啟也不會好）；其他（例如埠被佔用是 `1`）可以重試。

## 測試

- `tests/build.sh`：單元測試（碼率與線路模擬、輸入、配對與裝置檔、連線限額、HTTP 規則、server 回應解析、
  WebSocket 的佇列與收尾、配對與收要求的 HTTP 介面、聲音轉換、聲音封包的夾帶）。只需要編譯器、Boost 標頭、OpenSSL、nlohmann_json、libopus。
- `tests/test_pointer_policy.mjs`：前端鎖住與放開滑鼠的規則，用假的瀏覽器跑正式的 `input.js`。`node test_pointer_policy.mjs`，`build.sh` 有 node 時也會跑。
- `tests/test_rtc_worker.mjs`：WebRTC 的影像軌交給 worker（Safari）、交不過去時留在 WebSocket、手機切到背景再回來。用假的瀏覽器跑正式的
  `rtc.js`、`video.js`、`link.js`，跑法同上。
- `tests/test_browser_logic.mjs`：前端其他不靠畫面的規則：畫面的節拍與抖動緩衝、輸入的開關、手把、解碼失敗怎麼退、補幀停用、文字分段、兩條路的先後、聲音格式。
  參數給 `test_audio_convert` 的輸出資料夾時，連 ADPCM 解出來跟閘道算的是否一致也對，`build.sh` 會給。
- `tests/test_audio_playout.mjs`：聲音從封包到放出來，跑正式的 `audio-pipe.js`、`audio-worklet.js`。先印各種線路（掉包、一批一批到、停住）的斷點、補了多少、延遲，
  再查規則；`BROWSER_DIR` 指到舊版的資料夾時只印表，改緩衝的規則前後各跑一次對照。
- `tests/page_harness.cpp`＋`tests/page_check.mjs`：端到端。harness 用預先編好的 H.264 檔代替主機，聲音是左右不同頻率的純音（每張補到要求的碼率，壓低線路時才量得出反應），其他全是正式的程式；
  page_check 用 headless Chrome 跑真正的前端，涵蓋配對、清單、WebSocket 與 WebRTC 的畫面、退回、輸入。需要一個會回
  `/serverinfo`、`/applist`、`/appasset` 的 HTTP 伺服器。設定裡的 `bindAddress` 填 `127.0.0.1` 就只綁迴路，也不會去問 STUN。
- `tests/compat_check.mjs`：用真的 Firefox（Marionette 協定，TCP 上的「長度:JSON」訊息，不裝 npm 套件）跑相容版頁面。
  用法 `node compat_check.mjs <firefox> [<openh264-dir>|-] <page_harness> <h264> <cert> <key> <start-port> <assets-dir>`；
  OpenH264 外掛資料夾省略或寫 `-` 就跳過直連那段，起始埠會用到連續三個。H.264 檔要 1280x720、60 張，憑證與私鑰是 PEM 檔。
  涵蓋配對、清單、第一張畫面、5 秒內換到 WebRTC 且張數與播放速度正常、`pc.close()` 後 3 秒內退回 MSE 且在動、沒有
  `RTCPeerConnection` 時全程 MSE 正常，以及合成的 TouchEvent 直接觸控與觸控板（看 harness 的 `[input]`）。測試會把 assets
  複製到暫存資料夾，每個非內部的 IPv4 各開一個 UDP 轉送（轉到迴路上的 harness）並改寫 `compat.js` 收到的候選位址；
  Firefox 57 走 WebRTC 時不回報張數，直連那段在 57 上一定不過，要用 98 以上。找不到要改的字串就失敗。每一步都有期限，整支約 20 秒，結束一定關掉 Firefox、harness、轉送並刪暫存資料夾。
